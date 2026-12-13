/*
 * pvm_api.c — libpvm 对外封装层
 *
 * 职责：
 *   1. 把 RVMachine 藏在 Pvm 句柄里，暴露稳定的 C ABI（Swift 可直接调）；
 *   2. 提供输出环形缓冲区与输入队列，替代 CLI 版的 stdout / stdin；
 *   3. 分片执行（pvm_step），让 UI 线程有机会渲染。
 */
#include "pvm.h"
#include "rv64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUT_CAP   (1u << 17)      /* 128KB 输出缓冲 */
#define IN_CAP    2048u
#define STEP_CHUNK 20000ULL       /* 每次内部切片：20k 指令，兼顾响应与开销 */

/* 核心只输出到一个控制台，因此进程内约定「一个 owner 实例」 */
static void *g_pvm_owner;

struct Pvm {
    RVMachine m;
    int inited;

    char   obuf[OUT_CAP];
    size_t olen;

    unsigned char ibuf[IN_CAP];
    size_t ihead, itail;          /* ihead=读位置 itail=写位置 */
};

/* ------------------------------------------------------------------ */
/* 宿主钩子：核心（rv64.c / machine.c）通过这些函数访问控制台         */
/* ------------------------------------------------------------------ */

void pvm_out_byte(int ch)
{
    Pvm *vm = (Pvm *)g_pvm_owner;
    if (!vm) return;
    if (vm->olen >= OUT_CAP) return;          /* 满则丢弃（pvm_step 会提前返回） */
    vm->obuf[vm->olen++] = (char)(unsigned char)ch;
}

int pvm_in_byte(void)
{
    Pvm *vm = (Pvm *)g_pvm_owner;
    if (!vm || vm->ihead == vm->itail) return -1;
    int ch = vm->ibuf[vm->ihead];
    vm->ihead = (vm->ihead + 1) % IN_CAP;
    return ch;
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                           */
/* ------------------------------------------------------------------ */

Pvm *pvm_create(void)
{
    Pvm *vm = (Pvm *)calloc(1, sizeof(Pvm));
    if (!vm) return NULL;
    g_pvm_owner = vm;
    return vm;
}

void pvm_destroy(Pvm *vm)
{
    if (!vm) return;
    if (vm->inited) rv64_machine_free(&vm->m);
    if (g_pvm_owner == vm) g_pvm_owner = NULL;
    free(vm);
}

static void pvm_soft_reset(Pvm *vm)
{
    vm->olen = 0;
    vm->ihead = vm->itail = 0;
}

int pvm_init(Pvm *vm, const PvmImage *img)
{
    if (!vm || !img || !img->kernel || img->kernel_size == 0) return PVM_ERR;
    if (vm->inited) {
        rv64_machine_free(&vm->m);
        vm->inited = 0;
    }
    const char *cmd = img->cmdline ? img->cmdline
                                   : "root=/dev/vda rw console=hvc0 init=/init";
    int rc = rv64_machine_init_mem(&vm->m, img->kernel, img->kernel_size,
                                   img->disk, img->disk_size, cmd);
    if (rc != 0) return PVM_ERR;
    vm->inited = 1;
    pvm_soft_reset(vm);
    return PVM_OK;
}

static int read_whole_file(const char *path, void **out, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long n = ftell(f);
    if (n <= 0) { fclose(f); return -1; }
    rewind(f);
    void *buf = malloc((size_t)n);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return -1; }
    fclose(f);
    *out = buf;
    *out_len = (size_t)n;
    return 0;
}

int pvm_init_from_files(Pvm *vm, const char *kernel_path,
                        const char *disk_path, const char *cmdline)
{
    if (!vm || !kernel_path) return PVM_ERR;
    void *k = NULL, *d = NULL;
    size_t ksz = 0, dsz = 0;
    if (read_whole_file(kernel_path, &k, &ksz) != 0) return PVM_ERR;
    if (disk_path && read_whole_file(disk_path, &d, &dsz) != 0) { free(k); return PVM_ERR; }

    PvmImage img = { k, ksz, d, dsz, cmdline };
    int rc = pvm_init(vm, &img);
    free(k);
    free(d);
    return rc;
}

int pvm_reset(Pvm *vm)
{
    if (!vm || !vm->inited) return PVM_ERR;
    RVMachine *m = &vm->m;
    /* 重新拷入内核镜像（RAM 已被 guest 改写过） */
    /* 注意：kernel 内容在 init 时已拷入 RAM，此处只需复位 CPU/设备状态，
       并重新生成 DTB —— 简化实现：清空 RAM 后由 pvm_init 重来不可行，
       因此这里只复位 CPU 与 PLIC/virtio 寄存器，保留 RAM。 */
    RV64 *c = &m->cpu;
    memset(c, 0, sizeof(*c));
    c->pc = KERNEL_BASE;
    c->x[10] = 0;
    c->x[11] = DTB_ADDR;
    c->priv = 1;
    m->mtimecmp = UINT64_MAX;
    m->msip = 0;
    m->want_exit = 0;
    m->exit_code = 0;
    m->plic_pend_actual = 0;
    m->plic_pending = 0;
    m->virtio_intr_status = 0;
    m->virtio_queue_sel = m->virtio_queue_ready = 0;
    m->vcon_intr = 0;
    pvm_soft_reset(vm);
    return PVM_OK;
}

/* ------------------------------------------------------------------ */
/* 执行                                                               */
/* ------------------------------------------------------------------ */

int pvm_step(Pvm *vm, uint64_t max_insns, size_t out_limit)
{
    if (!vm || !vm->inited) return PVM_ERR;
    if (out_limit == 0 || out_limit > OUT_CAP) out_limit = 8192;
    if (vm->m.want_exit) return PVM_HALTED;

    uint64_t done = 0;
    while (done < max_insns) {
        uint64_t slice = max_insns - done;
        if (slice > STEP_CHUNK) slice = STEP_CHUNK;
        rv64_run_some(&vm->m, slice);
        done += slice;
        if (vm->m.want_exit) return PVM_HALTED;
        if (vm->olen >= out_limit) break;
    }
    return PVM_OK;
}

/* ------------------------------------------------------------------ */
/* 输出 / 输入                                                        */
/* ------------------------------------------------------------------ */

size_t pvm_get_output(Pvm *vm, char *dst, size_t cap)
{
    if (!vm || !dst || cap == 0) return 0;
    size_t n = vm->olen < cap - 1 ? vm->olen : cap - 1;
    memcpy(dst, vm->obuf, n);
    dst[n] = '\0';
    if (n < vm->olen) memmove(vm->obuf, vm->obuf + n, vm->olen - n);
    vm->olen -= n;
    return n;
}

const char *pvm_output(Pvm *vm, size_t *len)
{
    if (!vm) { if (len) *len = 0; return NULL; }
    if (len) *len = vm->olen;
    return vm->obuf;
}

size_t pvm_output_pending(Pvm *vm) { return vm ? vm->olen : 0; }

size_t pvm_send_input(Pvm *vm, const void *bytes, size_t n)
{
    if (!vm || !bytes || n == 0) return 0;
    const unsigned char *p = (const unsigned char *)bytes;
    size_t i = 0;
    for (; i < n; i++) {
        size_t next = (vm->itail + 1) % IN_CAP;
        if (next == vm->ihead) break;          /* 队列满 */
        vm->ibuf[vm->itail] = p[i];
        vm->itail = next;
    }
    return i;
}

/* ------------------------------------------------------------------ */
/* 状态                                                               */
/* ------------------------------------------------------------------ */

int pvm_is_running(Pvm *vm) { return vm && vm->inited && !vm->m.want_exit; }
uint64_t pvm_pc(Pvm *vm) { return vm ? vm->m.cpu.pc : 0; }
uint64_t pvm_insn_count(Pvm *vm) { return vm ? vm->m.cpu.instret : 0; }
int pvm_exit_code(Pvm *vm) { return vm ? vm->m.exit_code : -1; }