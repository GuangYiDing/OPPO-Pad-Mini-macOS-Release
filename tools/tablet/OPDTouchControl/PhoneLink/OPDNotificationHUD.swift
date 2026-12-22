// SPDX-License-Identifier: BSD-2-Clause-Patent
// Top-center Liquid Glass Fluid Cloud Notification & OTP HUD for OPDLink (docs/38 PL1.2).
// Aligned with OPDPenBridge/PenHUD.m & OPDGlassHUDView:
//   - Non-activating NSPanel (never steals focus from active text fields!)
//   - Interactive pill buttons: 一键填入 (HID, zero clipboard pollution) / 复制 (30s auto-erase) / 忽略 (sync dismiss)
//   - 100% native SF Symbols, zero Emoji

import AppKit
import SwiftUI

// MARK: - 30s Safe Clipboard Guard (only clears if changeCount still matches what we wrote)

@MainActor
final class OPDClipboardSafetyGuard {
    static let shared = OPDClipboardSafetyGuard()
    private var eraseTimer: Timer?
    private var guardedChangeCount: Int?
    private(set) var lastWrittenHashPrefix: String?

    func copyTemporarily(_ text: String, clearAfter seconds: TimeInterval = OPDLinkConstants.defaultClipboardClearSeconds) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(text, forType: .string)
        let cc = pb.changeCount
        guardedChangeCount = cc
        lastWrittenHashPrefix = OPDLinkCrypto.sha256HexPrefix(text)

        eraseTimer?.invalidate()
        guard seconds > 0 else { return }
        eraseTimer = Timer.scheduledTimer(withTimeInterval: seconds, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, let expected = self.guardedChangeCount else { return }
                let cur = NSPasteboard.general
                if cur.changeCount == expected {
                    cur.clearContents()
                }
                self.guardedChangeCount = nil
                self.eraseTimer = nil
            }
        }
    }

    func copyPermanent(_ text: String) {
        eraseTimer?.invalidate()
        eraseTimer = nil
        guardedChangeCount = nil
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(text, forType: .string)
        lastWrittenHashPrefix = OPDLinkCrypto.sha256HexPrefix(text)
    }

    func cancelPendingErase() {
        eraseTimer?.invalidate()
        eraseTimer = nil
        guardedChangeCount = nil
    }
}

// MARK: - Non-Activating Interactive HUD Panel

private final class OPDPhoneLinkHUDPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

// MARK: - HUD Payload & SwiftUI View

enum OPDPhoneLinkHUDItem: Equatable {
    case otp(OPDOtpMessage, autoCopied: Bool, clearSec: Int)
    case notification(OPDPhoneNotification, redacted: Bool)
    case statusBanner(icon: String, title: String, subtitle: String, accent: String)
}

@available(macOS 26.0, *)
private struct OPDPhoneLinkHUDView: View {
    let item: OPDPhoneLinkHUDItem
    let onTypeOtp: (String) -> Void
    let onCopyOtp: (String) -> Void
    let onDismissNotif: (String?) -> Void
    let onHoverChanged: (Bool) -> Void

    var body: some View {
        content
            .padding(.horizontal, 14)
            .padding(.vertical, 10)
            .frame(minWidth: 320, maxWidth: 430, minHeight: 58)
            .glassEffect(.clear.tint(kCCGlassTint), in: Capsule())
            .padding(8)
            .environment(\.colorScheme, .dark)
            .onHover { onHoverChanged($0) }
    }

    @ViewBuilder
    private var content: some View {
        switch item {
        case .otp(let otp, let autoCopied, let clearSec):
            HStack(spacing: 11) {
                ZStack {
                    Circle()
                        .fill(kCCBlue.opacity(0.92))
                        .frame(width: 38, height: 38)
                    Image(systemName: "key.radiowaves.forward.fill")
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundStyle(.white)
                }

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 6) {
                        Text(otp.code)
                            .font(.system(size: 17, weight: .bold, design: .monospaced))
                            .foregroundStyle(.white)
                            .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                        Text(otp.sender.isEmpty ? otp.app : otp.sender)
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.82))
                            .lineLimit(1)
                    }
                    Text(autoCopied ? "验证码已自动复制（\(clearSec)s 自动擦除）" : "收到手机验证码 · 点击一键填入")
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(.white.opacity(0.75))
                        .lineLimit(1)
                }

                Spacer(minLength: 6)

                HStack(spacing: 5) {
                    Button {
                        onTypeOtp(otp.code)
                    } label: {
                        Label("填入", systemImage: "keyboard.fill")
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 10)
                            .frame(height: 28)
                            .background(kCCBlue, in: Capsule())
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)

                    Button {
                        onCopyOtp(otp.code)
                    } label: {
                        Image(systemName: "doc.on.doc")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.9))
                            .frame(width: 28, height: 28)
                            .background(Color.white.opacity(0.16), in: Circle())
                            .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .help("复制验证码")

                    Button {
                        onDismissNotif(nil)
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10.5, weight: .bold))
                            .foregroundStyle(.white.opacity(0.75))
                            .frame(width: 24, height: 24)
                            .background(Color.white.opacity(0.12), in: Circle())
                            .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .help("关闭")
                }
            }

        case .notification(let notif, let redacted):
            HStack(spacing: 11) {
                ZStack {
                    Circle()
                        .fill(Color.white.opacity(0.16))
                        .frame(width: 36, height: 36)
                    Image(systemName: notif.has_otp ? "key.fill" : "bell.badge.fill")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(notif.has_otp ? kCCBlue : .white)
                }

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 5) {
                        Text(notif.app)
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.78))
                            .lineLimit(1)
                        if !notif.title.isEmpty {
                            Text("· \(notif.title)")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .lineLimit(1)
                        }
                    }
                    Text(redacted || notif.sensitive ? "收到一条受保护的手机通知" : notif.body)
                        .font(.system(size: 11, weight: .medium))
                        .foregroundStyle(.white.opacity(0.84))
                        .lineLimit(1)
                }

                Spacer(minLength: 6)

                HStack(spacing: 5) {
                    if let code = notif.extractedCode, !code.isEmpty, !redacted {
                        Button {
                            onTypeOtp(code)
                        } label: {
                            Text("填 \(code)")
                                .font(.system(size: 11, weight: .semibold, design: .monospaced))
                                .foregroundStyle(.white)
                                .padding(.horizontal, 9)
                                .frame(height: 26)
                                .background(kCCBlue, in: Capsule())
                                .contentShape(Capsule())
                        }
                        .buttonStyle(.plain)
                    }

                    Button {
                        onDismissNotif(notif.key)
                    } label: {
                        Text("忽略")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.88))
                            .padding(.horizontal, 9)
                            .frame(height: 26)
                            .background(Color.white.opacity(0.16), in: Capsule())
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                }
            }

        case .statusBanner(let icon, let title, let subtitle, let accent):
            let tint: Color = (accent == "green") ? .green : (accent == "orange" ? .orange : kCCBlue)
            HStack(spacing: 11) {
                ZStack {
                    Circle()
                        .fill(tint.opacity(0.24))
                        .frame(width: 36, height: 36)
                    Image(systemName: icon)
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(tint)
                }
                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundStyle(.white)
                        .lineLimit(1)
                    Text(subtitle)
                        .font(.system(size: 11, weight: .medium))
                        .foregroundStyle(.white.opacity(0.78))
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
            }
        }
    }
}

// MARK: - HUD Window Controller

@available(macOS 26.0, *)
@MainActor
final class OPDNotificationHUDController {
    private var panel: OPDPhoneLinkHUDPanel?
    private var hosting: NSHostingView<OPDPhoneLinkHUDView>?
    private var hideTimer: Timer?
    private var hovered: Bool = false
    private var currentDuration: TimeInterval = 5.0

    var onTypeOtp: ((String) -> Void)?
    var onCopyOtp: ((String) -> Void)?
    var onDismissNotif: ((String?) -> Void)?

    func showOtp(_ otp: OPDOtpMessage, autoCopied: Bool, clearSec: Int) {
        present(.otp(otp, autoCopied: autoCopied, clearSec: clearSec), duration: 9.0)
    }

    func showNotification(_ notif: OPDPhoneNotification, redacted: Bool) {
        present(.notification(notif, redacted: redacted), duration: 5.5)
    }

    func showStatus(icon: String, title: String, subtitle: String, accent: String = "blue", duration: TimeInterval = 3.2) {
        present(.statusBanner(icon: icon, title: title, subtitle: subtitle, accent: accent), duration: duration)
    }

    private func present(_ item: OPDPhoneLinkHUDItem, duration: TimeInterval) {
        currentDuration = duration
        hovered = false
        let rootView = OPDPhoneLinkHUDView(
            item: item,
            onTypeOtp: { [weak self] code in
                self?.onTypeOtp?(code)
                self?.hide()
            },
            onCopyOtp: { [weak self] code in
                self?.onCopyOtp?(code)
                self?.hide()
            },
            onDismissNotif: { [weak self] key in
                self?.onDismissNotif?(key)
                self?.hide()
            },
            onHoverChanged: { [weak self] isHover in
                guard let self else { return }
                self.hovered = isHover
                if isHover {
                    self.hideTimer?.invalidate()
                } else {
                    self.scheduleHide(after: 2.5)
                }
            }
        )

        if panel == nil {
            let p = OPDPhoneLinkHUDPanel(
                contentRect: NSRect(x: 0, y: 0, width: 390, height: 76),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false
            p.ignoresMouseEvents = false
            p.level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 3)
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle]
            let hv = NSHostingView(rootView: rootView)
            p.contentView = hv
            panel = p
            hosting = hv
        } else {
            hosting?.rootView = rootView
        }

        guard let p = panel, let hv = hosting else { return }
        let fit = hv.fittingSize
        let w = min(max(fit.width, 336), 446)
        let h = max(fit.height, 74)
        let scr = NSScreen.main ?? NSScreen.screens.first
        let vf = scr?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1008, height: 672)
        let targetX = round(vf.midX - w * 0.5)
        let targetY = round(vf.maxY - h - 10)
        p.setFrame(NSRect(x: targetX, y: targetY, width: w, height: h), display: true)
        p.alphaValue = 0.0
        p.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.22
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            p.animator().alphaValue = 1.0
        }
        scheduleHide(after: duration)
    }

    private func scheduleHide(after sec: TimeInterval) {
        hideTimer?.invalidate()
        hideTimer = Timer.scheduledTimer(withTimeInterval: sec, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, !self.hovered else { return }
                self.hide()
            }
        }
    }

    func hide() {
        hideTimer?.invalidate()
        hideTimer = nil
        guard let p = panel, p.isVisible else { return }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.18
            p.animator().alphaValue = 0.0
        }, completionHandler: { [weak p] in
            Task { @MainActor in
                p?.orderOut(nil)
            }
        })
    }
}
