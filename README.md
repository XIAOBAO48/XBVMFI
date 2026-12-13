# PocketVM rv64 · iOS 静态库方案

把已经跑通的 RISC-V64 全系统模拟器核心（`rv64.c` / `machine.c`）剥离成一个
纯 C 静态库 `libpvm.a`，用 `pvm.h` 提供稳定的 C ABI，SwiftUI 侧一条后台
`DispatchQueue` 循环调用 `pvm_step()` 就能跑起真实 Linux。

已在宿主验证：`pvm_init_from_files` → `pvm_step` 分片执行 → `pvm_get_output`
取文本 → `pvm_send_input` 喂键盘，完整跑到 shell 并执行 `uname -a`（见
`cli/` 冒烟测试与 `boot-ok.log`）。

---

## 1. 工程结构

```
PocketVM-iOS/
├── include/
│   ├── pvm.h                 # 唯一的公开头文件（Swift 桥接头只 include 它）
│   └── module.modulemap      # 可选：用 `import libpvm` 时使用
├── src/
│   ├── rv64.c / rv64.h       # CPU、MMU(Sv39)、RVC、F/D、A/M 扩展、trap、SBI
│   ├── machine.c             # RAM、CLINT、PLIC、virtio-blk、virtio-console、DTB
│   └── pvm_api.c             # ★ 封装层：句柄、输出/输入缓冲、分片执行
├── cli/
│   ├── main.c                # 命令行驱动（CI/本机冒烟测试，走同一套 API）
│   └── debug.c
├── ios/PocketVM/
│   ├── PocketVMApp.swift
│   ├── ContentView.swift
│   ├── TerminalView.swift
│   ├── PvmEngine.swift       # 后台队列 + 定时步进 + 文本缓冲
│   └── PocketVM-Bridging-Header.h
├── scripts/build-libpvm.sh   # 本地/CI 编译 arm64 + 模拟器 → xcframework
├── .github/workflows/build-libpvm.yml
└── Makefile                  # 宿主构建 + make check 冒烟测试
```

---

## 2. 公开 API（`include/pvm.h`）

```c
Pvm *pvm_create(void);                                  /* 一次性分配 256MB guest RAM */
void pvm_destroy(Pvm *vm);

int  pvm_init(Pvm *vm, const PvmImage *img);            /* 内存镜像（iOS 推荐） */
int  pvm_init_from_files(Pvm *vm, const char *kernel, const char *disk, const char *cmdline);
int  pvm_reset(Pvm *vm);

int  pvm_step(Pvm *vm, uint64_t max_insns, size_t out_limit);
     /* 0=继续 1=guest 关机 -1=错误；输出攒够 out_limit 也提前返回 */

size_t      pvm_get_output(Pvm *vm, char *dst, size_t cap);  /* drain，自动补 '\0' */
const char *pvm_output(Pvm *vm, size_t *len);                /* 零拷贝，不 drain */
size_t      pvm_output_pending(Pvm *vm);

size_t pvm_send_input(Pvm *vm, const void *bytes, size_t n); /* 键盘 → 控制台 */

int      pvm_is_running(Pvm *vm);
uint64_t pvm_pc(Pvm *vm);
uint64_t pvm_insn_count(Pvm *vm);
int      pvm_exit_code(Pvm *vm);
```

`PvmImage` 三个字段：`kernel`(必需, raw Image) / `disk`(可选, ext2) / `cmdline`(可选)。

**线程约定**：一个实例只在一条线程上驱动；跨线程只通过 `@Published` 文本传值。
`pvm_step` 是阻塞调用，所以必须放在后台队列（见 `PvmEngine.swift`）。

---

## 3. 在 Xcode 里合成（5 步）

1. 新建 iOS App（SwiftUI，Swift 5.9+）。
2. 把 `ios/PocketVM/*.swift` 拖进 target。
3. **Build Settings → Objective-C Bridging Header** 填
   `$(SRCROOT)/PocketVM/PocketVM-Bridging-Header.h`（文件内容就是 `#import "pvm.h"`）。
4. **Build Phases → Link Binary With Libraries** 拖入 `libpvm.xcframework`；
   **Build Settings → Header Search Paths** 加 `$(SRCROOT)/include`。
5. 把 `kernel-riscv64.bin` 和 `disk.img` 加入 target（**Copy Bundle Resources** 里勾选）。

`libpvm.a` 里没有 C++/Objective-C，也不需要 `-lstdc++`；只依赖 libSystem
（`malloc` / `memcpy` / `clock_gettime` / `math`）。不需要开 Bitcode。

`Info.plist` 建议加一条，避免在 iPad 上被当成多任务 App 压缩内存：

```xml
<key>UIApplicationSupportsMultipleScenes</key><false/>
```

---

## 4. 构建 libpvm.a

本地（macOS）：

```bash
./scripts/build-libpvm.sh
# build/libpvm-ios.a       arm64, iphoneos
# build/libpvm-sim.a       arm64 + x86_64, iphonesimulator
# build/libpvm.xcframework 两者打包，Xcode 直接拖
```

Linux/macOS 上跑宿主版做冒烟测试：

```bash
make            # 产出 pvm-cli
make check      # 用真实内核 + disk.img 启动，期望看到 "~ #"
```

GitHub Actions：推上去即触发 `.github/workflows/build-libpvm.yml`，
`macos-14` runner 上编出 xcframework 并作为 artifact 上传，同时用 `nm` 打印
导出的 `_pvm_*` 符号做校验。

---

## 5. 性能与内存（实测数据）

| 项目 | 数值 |
|---|---|
| guest RAM | 256 MB（`RAM_SIZE`，`pvm_create` 一次 malloc） |
| 磁盘镜像 | 40 MB（一次性读入内存） |
| 启动到 shell | 宿主 x86 上约 1.4 s，≈ 7.6 亿条指令 |
| 指令吞吐 | 约 3–5 亿条/秒（-O2，单线程） |
| 每 8ms 一轮的步进预算 | 200 万条指令，UI 无卡顿 |

真机 A 系列芯片单核性能大致是宿主 x86 的 60–80%，启动约 2–3 s，可接受。
如果嫌慢，把 `PvmEngine.stepBudget` 提到 500 万，代价是 UI 刷新变稀疏。

**功耗**：`DispatchSourceTimer` 8ms 定时器在空闲 shell 下仍会持续空转。
建议后续加「无输出且无输入时降到 50ms」的自适应间隔，或用
`pvm_step` 返回值控制忙等——当前版本为了简单没有做。

---

## 6. 已知边界

- **单核**：只模拟 1 个 hart，`a0=0`；`SMP` 相关内核配置无法利用多核。
- **无网络**：DTB 里没有 virtio-net 节点，guest 内 `ip` 不可用。
- **无 RTC 芯片**：时间来自宿主 `clock_gettime(CLOCK_MONOTONIC)`，重启不清零。
- **无 FPU 状态跨进程保存**：本内核 `CONFIG_FPU=y`，`fld/fsd` 已实现；
  但 `fcsr` 的舍入模式仅存储不参与运算（默认 RNE 精度足够）。
- **不支持热插拔/多控制台**：virtio-console 只有 1 个 port。
- **App Store**：全部是解释执行，不含 JIT / 动态代码生成，符合 2.5.2 条款。

---

## 7. 下一步可做

1. 把 `pvm_step` 改成「跑到有输出或 N 条指令」之外的**外部中断注入**，
   让 iOS 的键盘事件在 guest 空闲时也能立刻唤醒（现在是 8ms 轮询）。
2. 给 `Pvm` 加 snapshot/restore（RAM + CPU + 设备状态 memcpy），
   实现「秒开」和后台恢复。
3. 换成 QCOW2 稀疏盘，把 40MB rootfs 压到几 MB，减小 App 体积。