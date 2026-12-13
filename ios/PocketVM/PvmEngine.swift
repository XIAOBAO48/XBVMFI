//
//  PvmEngine.swift
//  PocketVM
//
//  用一条串行后台队列驱动 libpvm，把控制台输出以 @Published 文本抛给 SwiftUI。
//  关键点：Pvm 句柄非线程安全，所有 C 调用都必须在 engineQueue 上完成。
//

import Foundation
import Combine

final class PvmEngine: ObservableObject {

    /// 终端文本（主线程可读）。只保留最近 maxChars 个字符，避免无限增长。
    @Published private(set) var terminalText: String = ""
    @Published private(set) var isRunning: Bool = false
    @Published private(set) var insnCount: UInt64 = 0

    private var vm: OpaquePointer?            // Pvm *
    private let engineQueue = DispatchQueue(label: "pvm.engine", qos: .userInitiated)

    /// 每次 pvm_step 的指令预算。数值越大越快，但 UI 更新间隔变长。
    private let stepBudget: UInt64 = 2_000_000
    /// 输出缓冲到多少字节就返回给 UI
    private let outLimit: Int = 8 * 1024
    private let maxChars = 60_000

    private var buffer = [CChar](repeating: 0, count: 32 * 1024)
    private var timer: DispatchSourceTimer?

    // MARK: - 生命周期

    init() {
        vm = pvm_create()
    }

    deinit {
        timer?.cancel()
        if let vm { pvm_destroy(vm) }
    }

    /// 从 App Bundle 装载内核与根文件系统镜像
    func boot() {
        guard let vm else { return }

        guard let kernelURL = Bundle.main.url(forResource: "kernel-riscv64", withExtension: "bin"),
              let diskURL   = Bundle.main.url(forResource: "disk", withExtension: "img") else {
            append("\r\n[PocketVM] 缺少镜像：请把 kernel-riscv64.bin / disk.img 加入 Copy Bundle Resources\r\n")
            return
        }

        engineQueue.async { [weak self] in
            guard let self else { return }
            let ok = kernelURL.path.withCString { kptr in
                diskURL.path.withCString { dptr in
                    "root=/dev/vda rw console=hvc0 init=/init".withCString { cptr in
                        pvm_init_from_files(vm, kptr, dptr, cptr)
                    }
                }
            }
            guard ok == PVM_OK else {
                self.append("\r\n[PocketVM] pvm_init 失败\r\n")
                return
            }
            DispatchQueue.main.async { self.isRunning = true }
            self.startTimer()
        }
    }

    /// 可选：直接把 Data 交给库（镜像来自下载或解压时用这个）
    func boot(kernel: Data, disk: Data, cmdline: String = "root=/dev/vda rw console=hvc0 init=/init") {
        guard let vm else { return }
        engineQueue.async { [weak self] in
            guard let self else { return }
            let ok: Int32 = kernel.withUnsafeBytes { kb in
                disk.withUnsafeBytes { db in
                    var img = PvmImage(kernel: kb.baseAddress,
                                       kernel_size: kernel.count,
                                       disk: db.baseAddress,
                                       disk_size: disk.count,
                                       cmdline: nil)
                    return cmdline.withCString { c in
                        img.cmdline = c
                        return pvm_init(vm, &img)
                    }
                }
            }
            guard ok == PVM_OK else { return }
            DispatchQueue.main.async { self.isRunning = true }
            self.startTimer()
        }
    }

    // MARK: - 执行循环

    private func startTimer() {
        let t = DispatchSource.makeTimerSource(queue: engineQueue)
        // 每 8ms 跑一轮，约等于 120fps 上限，足够顺滑且省电
        t.schedule(deadline: .now(), repeating: .milliseconds(8), leeway: .milliseconds(2))
        t.setEventHandler { [weak self] in self?.tick() }
        t.resume()
        timer = t
    }

    private func tick() {
        guard let vm else { return }
        let rc = pvm_step(vm, stepBudget, outLimit)

        var chunk = ""
        while true {
            let n = pvm_get_output(vm, &buffer, buffer.count)
            if n == 0 { break }
            chunk += String(decoding: buffer[0..<Int(n)].map { UInt8(bitPattern: $0) }, as: UTF8.self)
        }
        let insns = pvm_insn_count(vm)

        if !chunk.isEmpty || insns != insnCount {
            let text = sanitize(chunk)
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if !text.isEmpty { self.append(text) }
                self.insnCount = insns
            }
        }

        if rc == PVM_HALTED || rc == PVM_ERR {
            timer?.cancel(); timer = nil
            DispatchQueue.main.async { [weak self] in self?.isRunning = false }
        }
    }

    // MARK: - 键盘输入

    func send(_ text: String) {
        guard let vm else { return }
        var payload = Array(text.utf8)
        payload.append(0x0A)                       // 回车
        engineQueue.async {
            payload.withUnsafeBytes { raw in
                _ = pvm_send_input(vm, raw.baseAddress, raw.count)
            }
        }
    }

    func sendControl(_ byte: UInt8) {              // 例如 Ctrl-C = 0x03
        guard let vm else { return }
        engineQueue.async {
            var b = byte
            withUnsafeBytes(of: &b) { _ = pvm_send_input(vm, $0.baseAddress, 1) }
        }
    }

    // MARK: - 文本处理

    private func append(_ s: String) {
        var text = terminalText + s
        if text.count > maxChars {
            text = String(text.suffix(maxChars))
        }
        terminalText = text
    }

    /// 去掉 ANSI 颜色/控制序列，保留 \r\n，让 Text 渲染干净
    private func sanitize(_ s: String) -> String {
        guard !s.isEmpty else { return s }
        var out = String()
        out.reserveCapacity(s.count)
        var it = Array(s.unicodeScalars)
        var i = 0
        while i < it.count {
            let c = it[i]
            if c == "\u{1B}" {                     // ESC
                i += 1
                guard i < it.count else { break }
                if it[i] == "[" {                  // CSI ... 到 @-~
                    i += 1
                    while i < it.count, !(it[i].value >= 0x40 && it[i].value <= 0x7E) { i += 1 }
                    i += 1
                    continue
                }
                continue
            }
            if c == "\r" { i += 1; continue }      // 丢弃 CR，保留 LF
            if c.value < 0x09 || (c.value > 0x0A && c.value < 0x20) { i += 1; continue }
            out.unicodeScalars.append(c)
            i += 1
        }
        return out
    }
}