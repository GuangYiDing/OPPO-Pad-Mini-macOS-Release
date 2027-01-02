// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import SwiftUI

struct SafariVideoSettings: View {
    private enum Status { case checking, off, on, unavailable, denied, failed }
    @State private var status = Status.checking
    @State private var checking = false

    private var label: String {
        switch status {
        case .checking: return OPDL10n.s(en: "Checking…", zh: "正在检查…")
        case .off: return OPDL10n.s(en: "Off", zh: "未开启")
        case .on: return OPDL10n.s(en: "On", zh: "已开启")
        case .unavailable: return OPDL10n.s(en: "No Safari page", zh: "未打开 Safari 网页")
        case .denied: return OPDL10n.s(en: "Automation denied", zh: "未获自动化授权")
        case .failed: return OPDL10n.s(en: "Check failed", zh: "操作失败")
        }
    }

    private func check() {
        guard !checking else { return }
        checking = true
        SafariVideoBridge.checkScripting { error in
            checking = false
            switch error {
            case nil: status = .on
            case .noDocument: status = .unavailable
            case .scriptingDisabled: status = .off
            case .permissionDenied: status = .denied
            case .failed: status = .failed
            }
        }
    }

    var body: some View {
        Section {
            LabeledContent(OPDL10n.s(en: "Safari Video Controls", zh: "Safari 视频控制"), value: label)
            HStack {
                Button(OPDL10n.s(en: "Allow Safari Webpage Scripting…", zh: "允许 Safari 网页脚本…")) {
                    checking = true
                    SafariVideoBridge.enableScripting { success in
                        checking = false
                        if success { check() } else { status = .failed }
                    }
                }
                .disabled(checking || status == .denied)
                Button(OPDL10n.s(en: "Check Again", zh: "重新检查")) { check() }
                    .disabled(checking)
            }
        } footer: {
            switch status {
            case .off:
                Text(OPDL10n.s(en: "Safari's webpage scripting is off. Click Allow Safari Webpage Scripting to turn it on once — the change is permanent — then reopen Safari and check again.",
                               zh: "Safari 的网页脚本权限未开启。点击「允许 Safari 网页脚本」一次性开启（永久生效），重启 Safari 后点「重新检查」。"))
            case .on:
                Text(OPDL10n.s(en: "Video controls follow the front Safari tab. Only media playback state is read; no page content is accessed.",
                               zh: "视频控制跟随 Safari 最前台的标签页。仅读取媒体播放状态，不访问任何网页内容。"))
            case .denied:
                Text(OPDL10n.s(en: "In Privacy & Security → Automation, allow Touch Control to control Safari.",
                               zh: "请在「隐私与安全性 → 自动化」中允许触控中心控制 Safari。"))
            case .failed:
                Text(OPDL10n.s(en: "Could not confirm Safari settings. Try again.", zh: "无法确认 Safari 设置，请重试。"))
            case .unavailable:
                Text(OPDL10n.s(en: "Open Safari with a webpage, then check again.", zh: "请打开 Safari 浏览器并加载网页，再点「重新检查」。"))
            case .checking:
                Text(OPDL10n.s(en: "Checking whether Safari allows webpage scripting…",
                               zh: "正在检查 Safari 是否允许网页脚本…"))
            }
        }
        .onAppear { check() }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in check() }

    }
}
