//
//  ContentView.swift
//  PocketVM
//
//  极简终端：上方滚动文本 + 下方输入行。
//

import SwiftUI

struct ContentView: View {
    @StateObject private var engine = PvmEngine()
    @State private var command = ""

    var body: some View {
        VStack(spacing: 0) {
            TerminalView(text: engine.terminalText)
                .background(Color(red: 0.07, green: 0.07, blue: 0.09))
                .overlay(alignment: .topTrailing) {
                    Text(engine.isRunning ? "RUNNING" : "IDLE")
                        .font(.system(size: 10, weight: .bold, design: .monospaced))
                        .padding(6)
                        .foregroundColor(engine.isRunning ? .green : .gray)
                }

            HStack(spacing: 8) {
                Text("~ #")
                    .font(.system(.body, design: .monospaced))
                    .foregroundColor(.green)
                TextField("输入命令（回车执行）", text: $command)
                    .font(.system(.body, design: .monospaced))
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .onSubmit {
                        guard !command.isEmpty else { return }
                        engine.send(command)
                        command = ""
                    }
                Button {
                    engine.sendControl(0x03)       // Ctrl-C
                } label: {
                    Image(systemName: "stop.circle")
                }
            }
            .padding(10)
            .background(Color(red: 0.12, green: 0.12, blue: 0.15))
        }
        .ignoresSafeArea(.keyboard, edges: .bottom)
        .onAppear { engine.boot() }
    }
}

#Preview {
    ContentView()
}