//
//  TerminalView.swift
//  PocketVM
//
//  用 UITextView 渲染终端（等宽、可选中、自动滚到底）。
//  比 SwiftUI Text 在大文本量下流畅得多。
//

import SwiftUI
import UIKit

struct TerminalView: UIViewRepresentable {
    let text: String

    func makeUIView(context: Context) -> UITextView {
        let tv = UITextView()
        tv.isEditable = false
        tv.isSelectable = true
        tv.backgroundColor = .clear
        tv.textColor = UIColor(red: 0.85, green: 0.90, blue: 0.85, alpha: 1)
        tv.font = UIFont.monospacedSystemFont(ofSize: 12, weight: .regular)
        tv.textContainerInset = UIEdgeInsets(top: 12, left: 8, bottom: 12, right: 8)
        tv.keyboardDismissMode = .interactive
        return tv
    }

    func updateUIView(_ tv: UITextView, context: Context) {
        guard tv.text != text else { return }
        tv.text = text
        let end = NSRange(location: (text as NSString).length, length: 0)
        tv.scrollRangeToVisible(end)
    }
}