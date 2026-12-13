/*
 * rv64.h — 自研 RISC-V64 全系统模拟器（PocketVM v0.2 核心）
 *
 * 目标：在无 Hypervisor、无 JIT 的 iOS 上用纯解释执行跑起真实 Linux。
 * 硬件模型（兼容 Linux 4.15-era RISC-V 内核，参考 UCB/RISCVEMU 布局）：
 *   RAM     0x80000000..0x8fffffff  (256MB)
 *   LOWRAM  0x00000000..0x0001ffff  (DTB 等)
 *   CLINT   0x02000000
 *   PLIC    0x40100000
 *   virtio  0x40010000 (virtio-blk)
 * 特权级：Sv39 分页，S 模式启动，SBI v0.1 由模拟器原生实现（无固件）。
 */
#ifndef RV64_H
#define RV64_H

#include <stdint.h>
#include <stdio.h>

#define RAM_BASE      0x80000000ULL
#define RAM_SIZE      (256ULL << 20)
#define LOWRAM_BASE   0x00000000ULL
#define LOWRAM_SIZE   0x00020000ULL
#define CLINT_BASE    0x02000000ULL
#define CLINT_SIZE    0x000c0000ULL
#define PLIC_BASE     0x40100000ULL
#define PLIC_SIZE     0x00400000ULL
#define VIRTIO_BASE   0x40010000ULL
#define VIRTIO_SIZE   0x00001000ULL
#define VIRTIO_CON_BASE 0x40020000ULL
#define VIRTIO_CON_SIZE 0x00001000ULL
#define VIRTIO_CON_IRQ  2
#define KERNEL_BASE   0x80200000ULL
/* DTB 必须落在内核早期页表覆盖的区间内（>= _start 0x80200000）。
 * Linux 的 setup_vm 只映射 [_start, +128G)，放 0x1040 会让内核读 DTB 时 page fault。 */
#define DTB_ADDR      0x8f000000ULL
#define RTC_FREQ      10000000ULL
#define VIRTIO_IRQ    1

typedef struct RV64 RV64;
typedef struct RVMachine RVMachine;

struct RV64 {
    uint64_t x[32];
    uint64_t f[32];              /* F/D 浮点寄存器（值按 NaN-box 存放） */
    uint32_t fcsr;               /* fflags[4:0] | frm[7:5] */
    uint64_t pc;
    int priv;                    /* 3=M, 1=S, 0=U */
    /* S 模式 CSR */
    uint64_t sstatus, sie, stvec, sscratch, sepc, scause, stval, satp, scounteren;
    uint64_t sip_w;              /* SSIP 可写位 */
    /* M 模式 CSR（最小集） */
    uint64_t mstatus, medeleg, mideleg, mie, mip, mtvec, mscratch, mepc, mcause, mtval, mcounteren;
    uint64_t cycle, instret;
    int timer_masked;
    int lr_valid; uint64_t lr_addr; int lr_size;
    int debug;
};

struct RVMachine {
    uint8_t *ram;
    uint8_t *lowram;
    /* CLINT */
    uint64_t mtime, mtimecmp;
    uint32_t msip;
    /* PLIC */
    uint32_t plic_priority[32];
    uint32_t plic_pending;             /* 供 S 模式 sip.SEIP 使用 */
    uint32_t plic_pend_actual;         /* 设备实际 pending 位图 */
    uint32_t plic_enable[2][1];        /* ctx0=M, ctx1=S */
    uint32_t plic_threshold[2];
    uint32_t plic_claim[2];
    /* virtio-blk（legacy mmio） */
    uint8_t *disk;
    uint64_t disk_size;
    uint32_t virtio_queue_sel, virtio_queue_num, virtio_queue_pfn, virtio_queue_ready;
    uint32_t virtio_intr_status, virtio_intr_ack, virtio_status;
    uint32_t virtio_vendor, virtio_config_gen, virtio_capacity;
    /* virtio-console（legacy mmio, device id 3, q0=recv q1=xmit） */
    uint32_t vcon_sel, vcon_num[2], vcon_align[2], vcon_pfn[2];
    uint32_t vcon_status, vcon_intr;
    /* 启动信息 */
    char cmdline[256];
    uint64_t kernel_size, initrd_addr, initrd_size;
    /* 运行状态 */
    int want_exit;
    int trace; uint64_t trace_count;
    int exit_code;
    RV64 cpu;
};

/* machine.c */
void rv64_machine_init(RVMachine *m, const char *kernel_path, const char *initrd_path,
                       const char *disk_path, const char *append);
int  rv64_machine_init_mem(RVMachine *m, const void *kernel, size_t ksz,
                           const void *disk, size_t dsz, const char *append);
void rv64_machine_free(RVMachine *m);

/* 物理内存与 MMIO 访问（PTE 遍历、CPU 访存等内部使用） */
uint64_t rv64_load(RVMachine *m, uint64_t pa, int size);
void     machine_poll_input(RVMachine *m);
void     rv64_store(RVMachine *m, uint64_t pa, int size, uint64_t val);
int      rv64_phys_valid(RVMachine *m, uint64_t pa, int size);

/* rv64.c */
void rv64_run(RVMachine *m);
void rv64_run_some(RVMachine *m, uint64_t n);

/* 宿主钩子：由 libpvm（pvm_api.c）实现，也可被宿主覆盖 */
void pvm_out_byte(int ch);      /* 核心输出一个字节（控制台） */
int  pvm_in_byte(void);         /* 取一个输入字节，无输入返回 -1 */

#endif
