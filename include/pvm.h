/*
 * pvm.h — PocketVM rv64 全系统模拟器 · 嵌入式（iOS/macOS）C 接口
 *
 * 线程模型：Pvm 实例本身不是线程安全的。约定用法是「一个实例、一个后台线程」，
 * 由该线程独占调用 pvm_step / pvm_send_input / pvm_get_output，主线程只读
 * pvm_output() 拿到的缓冲区前，先在同一把锁里 copy 出来（见 Swift 示例）。
 *
 * 生命周期：pvm_create() 一次性分配 ~256MB guest RAM（RAM_SIZE），整个 App
 * 只应创建一次；pvm_destroy() 释放。
 */
#ifndef PVM_H
#define PVM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Pvm Pvm;

/* 镜像描述：全部从内存传入，方便直接读 App Bundle 里的文件 */
typedef struct {
    const void *kernel;        /* 必需：Linux raw Image（非 ELF） */
    size_t      kernel_size;
    const void *disk;          /* 可选：ext2 根文件系统镜像 */
    size_t      disk_size;
    const char *cmdline;       /* 可选，默认 "root=/dev/vda rw console=hvc0 init=/init" */
} PvmImage;

/* 返回值约定 */
#define PVM_OK          0
#define PVM_ERR        (-1)
#define PVM_HALTED      1      /* guest 已关机（shutdown / init 退出） */

/* ---------- 生命周期 ---------- */

Pvm *pvm_create(void);
void pvm_destroy(Pvm *vm);

/* 装载镜像并复位 CPU。返回 PVM_OK / PVM_ERR */
int pvm_init(Pvm *vm, const PvmImage *img);

/* 便捷版：从文件装载（macOS 命令行 / CI 冒烟测试用；iOS 上沙盒路径亦可） */
int pvm_init_from_files(Pvm *vm, const char *kernel_path,
                        const char *disk_path, const char *cmdline);

/* 重新上电（保留已装载的镜像） */
int pvm_reset(Pvm *vm);

/* ---------- 执行 ---------- */

/*
 * 执行至多 max_insns 条指令；若输出缓冲达到 out_limit 字节则提前返回，
 * 便于 UI 及时取走文本。
 * 返回：PVM_OK 仍在运行 / PVM_HALTED 已关机 / PVM_ERR 未初始化
 */
int pvm_step(Pvm *vm, uint64_t max_insns, size_t out_limit);

/* ---------- 终端输出（guest → 宿主） ---------- */

/* 取走输出（drain）：写入 dst，自动补 '\0'，返回写入字节数 */
size_t pvm_get_output(Pvm *vm, char *dst, size_t cap);

/* 零拷贝读取：返回内部缓冲区指针（不 drain），长度写入 *len（可为 NULL） */
const char *pvm_output(Pvm *vm, size_t *len);

/* 当前待取字节数 */
size_t pvm_output_pending(Pvm *vm);

/* ---------- 键盘输入（宿主 → guest） ---------- */

/* 把宿主键入的字节推入 guest 控制台接收队列，返回接收字节数 */
size_t pvm_send_input(Pvm *vm, const void *bytes, size_t n);

/* ---------- 状态 ---------- */

int      pvm_is_running(Pvm *vm);
uint64_t pvm_pc(Pvm *vm);
uint64_t pvm_insn_count(Pvm *vm);
int      pvm_exit_code(Pvm *vm);

#ifdef __cplusplus
}
#endif

#endif /* PVM_H */