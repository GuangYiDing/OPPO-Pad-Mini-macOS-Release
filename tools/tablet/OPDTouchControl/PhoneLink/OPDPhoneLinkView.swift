// SPDX-License-Identifier: BSD-2-Clause-Patent
// MainWindow "手机互联" tab (docs/38 PL1.3/PL1.4/PL3.3):
//   - Paired devices & multi-device switcher + one-click Phone Network Sharing toggle
//   - Zero-account X25519 QR pairing + 6-digit SAS confirmation sheet
//   - Mode I-A (iPhone native Continuity readiness check) & Mode I-B (2 iOS Shortcuts setup)
//   - In-memory recent notifications (50-item cap, zero disk persistence) + dismiss sync + clipboard push
//   - 100% native macOS SF Symbols, zero Emoji

import AppKit
import CoreImage
import CoreImage.CIFilterBuiltins
import SwiftUI

@available(macOS 26.0, *)
struct OPDPhoneLinkView: View {
    @ObservedObject var linkStore: OPDPhoneLinkStore
    @State private var selectedPlatformTab: Int = 0 // 0=总览与配对, 1=iPhone, 2=通知与隐私
    @State private var copiedFeedback: String? = nil
    @State private var expandedDeviceId: String? = nil
    @State private var newDenylistPkg: String = ""

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                headerCard
                Picker("模式", selection: $selectedPlatformTab) {
                    Text("设备与配对").tag(0)
                    Text("iPhone 互通").tag(1)
                    Text("通知与隐私").tag(2)
                }
                .pickerStyle(.segmented)

                if let req = linkStore.pendingPairRequest {
                    pendingSasCard(req)
                }

                if let err = linkStore.lastError, !err.isEmpty {
                    HStack(spacing: 8) {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .foregroundStyle(.orange)
                        Text(err)
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        Spacer()
                        Button("清除") { linkStore.lastError = nil }
                            .controlSize(.mini)
                    }
                    .padding(10)
                    .background(Color.orange.opacity(0.10), in: RoundedRectangle(cornerRadius: 10))
                }

                switch selectedPlatformTab {
                case 0:
                    devicesAndPairingSection
                case 1:
                    iphoneContinuitySection
                default:
                    notificationsAndPrivacySection
                }
            }
            .padding(18)
        }
        .onAppear {
            linkStore.refreshAllOnDemand()
            if linkStore.pairingURIString.isEmpty {
                linkStore.regeneratePairingQR()
            }
        }
    }

    // MARK: - Top Status & One-Click Network Header

    private var headerCard: some View {
        HStack(spacing: 14) {
            ZStack {
                RoundedRectangle(cornerRadius: 14, style: .continuous)
                    .fill(linkStore.isPhoneNetworkActive ? Color.green.opacity(0.18) : Color.accentColor.opacity(0.14))
                    .frame(width: 48, height: 48)
                Image(systemName: linkStore.isPhoneNetworkActive ? "antenna.radiowaves.left.and.right" : "iphone.radiowaves.left.and.right")
                    .font(.system(size: 22, weight: .semibold))
                    .foregroundStyle(linkStore.isPhoneNetworkActive ? Color.green : Color.accentColor)
            }

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 8) {
                    Text("手机互联（OPDLink）")
                        .font(.headline)
                    statusBadge(
                        text: linkStore.shortStatusSummary,
                        color: linkStore.isPhoneNetworkActive ? .green : (linkStore.bleConnectedDeviceId != nil ? .blue : .secondary)
                    )
                }
                Text("零账号本地 X25519 + AES-256-GCM 加密 · 覆盖普通 iPhone 与免 Root Android")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                HStack(spacing: 10) {
                    Label(
                        linkStore.serverListening ? "本地接收 :\(String(linkStore.serverPort))" : "本地接收未启动",
                        systemImage: linkStore.serverListening ? "checkmark.circle.fill" : "xmark.circle"
                    )
                    .font(.caption2)
                    .foregroundStyle(linkStore.serverListening ? .green : .secondary)

                    Label(
                        linkStore.daemonStatus.daemonRunning ? "opd-linkd Watchdog 就绪" : "opd-linkd 未运行",
                        systemImage: linkStore.daemonStatus.daemonRunning ? "shield.checkered" : "shield.slash"
                    )
                    .font(.caption2)
                    .foregroundStyle(linkStore.daemonStatus.daemonRunning ? .green : .orange)

                    if !linkStore.daemonStatus.daemonRunning {
                        Button(linkStore.isInstallingDaemon ? "安装中…" : "安装并启动") {
                            linkStore.installLinkDaemon()
                        }
                        .controlSize(.mini)
                        .disabled(linkStore.isInstallingDaemon)
                    }
                }
            }

            Spacer()

            VStack(alignment: .trailing, spacing: 6) {
                Button {
                    linkStore.togglePhoneNetwork(enable: !linkStore.isPhoneNetworkActive)
                } label: {
                    Label(
                        linkStore.isPhoneNetworkActive ? "断开手机网络" : "一键借用手机网络",
                        systemImage: linkStore.isPhoneNetworkActive ? "wifi.slash" : "personalhotspot"
                    )
                }
                .buttonStyle(.borderedProminent)
                .tint(linkStore.isPhoneNetworkActive ? .orange : .accentColor)
                .disabled(linkStore.pairedDevices.isEmpty && !linkStore.isPhoneNetworkActive)

                Button {
                    linkStore.simulateSampleOtp()
                } label: {
                    Label("测试验证码 HUD", systemImage: "key.radiowaves.forward")
                        .font(.caption)
                }
                .controlSize(.small)
            }
        }
        .padding(14)
        .background(Color.secondary.opacity(0.08), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
    }

    // MARK: - Pending SAS Confirmation Banner

    private func pendingSasCard(_ req: OPDPendingPairRequest) -> some View {
        HStack(spacing: 12) {
            Image(systemName: "lock.shield.fill")
                .font(.title2)
                .foregroundStyle(.blue)
            VStack(alignment: .leading, spacing: 2) {
                Text("确认新设备配对：\(req.name)")
                    .font(.subheadline.weight(.semibold))
                Text("请核对手机屏幕显示的 6 位安全码是否一致：\(req.sasCode)")
                    .font(.system(.callout, design: .monospaced).weight(.bold))
                    .foregroundStyle(.blue)
            }
            Spacer()
            Button("拒绝") { linkStore.rejectPendingPairing() }
            Button("安全码一致，配对") { linkStore.confirmPendingPairing() }
                .buttonStyle(.borderedProminent)
        }
        .padding(12)
        .background(Color.blue.opacity(0.10), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
    }

    // MARK: - Tab 0: Paired Devices & QR Pairing (Android A-1/A-2 + Multi-Device)

    private var devicesAndPairingSection: some View {
        VStack(alignment: .leading, spacing: 14) {
            GroupBox {
                VStack(alignment: .leading, spacing: 10) {
                    HStack {
                        Label("已配对手机", systemImage: "iphone.gen3")
                            .font(.subheadline.weight(.semibold))
                        Spacer()
                        Button {
                            if linkStore.pushCurrentClipboardToActivePhone() {
                                flashCopied("已推送平板剪贴板至手机")
                            } else {
                                flashCopied("剪贴板为空或手机未在线")
                            }
                        } label: {
                            Label("发送剪贴板", systemImage: "doc.on.clipboard")
                        }
                        .controlSize(.small)
                        .disabled(linkStore.activeDevice == nil)
                    }

                    if linkStore.pairedDevices.isEmpty {
                        Text("尚未配对 Android 手机。请在手机端打开开源 OPDLink Android 扫描下方二维码（免 Root / 免 Shizuku），或切至「iPhone 互通」标签页。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .padding(.vertical, 6)
                    } else {
                        ForEach(linkStore.pairedDevices) { dev in
                            deviceRow(dev)
                        }
                    }
                }
                .padding(6)
            }

            GroupBox {
                HStack(alignment: .top, spacing: 16) {
                    if let img = Self.generateQRImage(from: linkStore.pairingURIString) {
                        Image(nsImage: img)
                            .interpolation(.none)
                            .resizable()
                            .scaledToFit()
                            .frame(width: 148, height: 148)
                            .padding(8)
                            .background(Color.white, in: RoundedRectangle(cornerRadius: 12))
                    }

                    VStack(alignment: .leading, spacing: 8) {
                        Label("扫码本地配对（Android 免 Root / 免账号）", systemImage: "qrcode")
                            .font(.subheadline.weight(.semibold))
                        Text("1. 安装并打开 OPDLink Android，授予「通知使用权」与「附近设备」权限。\n2. 扫描左侧二维码完成 X25519 密钥协商与 6 位 SAS 安全码核对。\n3. 平时 0 Wi-Fi 开销走 BLE 静默保活，无网时一键拉起 5 GHz 热点（含 Shizuku/Root 自动升格真 L3 热点）。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        HStack(spacing: 8) {
                            Button("刷新二维码") { linkStore.regeneratePairingQR() }
                                .controlSize(.small)
                            Button("复制配对 URI") {
                                NSPasteboard.general.clearContents()
                                NSPasteboard.general.setString(linkStore.pairingURIString, forType: .string)
                                flashCopied("已复制配对 URI")
                            }
                            .controlSize(.small)
                            if let msg = copiedFeedback {
                                Text(msg)
                                    .font(.caption2)
                                    .foregroundStyle(.green)
                            }
                        }
                    }
                }
                .padding(6)
            }
        }
    }

    private func deviceRow(_ dev: OPDPairedPhoneDevice) -> some View {
        let isActive = (linkStore.activeDevice?.id == dev.id)
        let isExpanded = (expandedDeviceId == dev.id)
        let tel = linkStore.telemetryByDevice[dev.id] ?? OPDPhoneTelemetry()
        let bleLive = (linkStore.bleConnectedDeviceId == dev.id)
        let tcpLive = linkStore.localServer.hasActiveTcpSession(for: dev.id)

        return VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 10) {
                Image(systemName: dev.platform == .android ? "iphone.gen3" : "iphone")
                    .font(.title3)
                    .foregroundStyle(isActive ? Color.accentColor : Color.secondary)
                    .frame(width: 28)

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 6) {
                        Text(dev.name)
                            .font(.subheadline.weight(.semibold))
                        if isActive {
                            statusBadge(text: "当前主力", color: .blue)
                        }
                        if bleLive {
                            statusBadge(text: "BLE 在线", color: .green)
                        } else if tcpLive {
                            statusBadge(text: "LAN 加密在线", color: .mint)
                        }
                    }
                    let bat = tel.batteryPct >= 0 ? "电量 \(tel.batteryPct)%\(tel.charging ? " 充电中" : "")" : "等待遥测"
                    let l3 = tel.capabilitySet.contains(.nativeL3Tether) ? " · 支持真 L3" : " · 免 Root 转发"
                    Text("\(dev.platform.displayName) · \(tel.netType.badgeText) · \(bat)\(l3)")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }

                Spacer()

                if !isActive {
                    Button("设为当前") { linkStore.activeDeviceId = dev.id }
                        .controlSize(.small)
                }
                Button {
                    expandedDeviceId = isExpanded ? nil : dev.id
                } label: {
                    Image(systemName: isExpanded ? "chevron.up" : "slider.horizontal.3")
                }
                .controlSize(.small)
                .help("设备网络与隐私策略")

                Button(role: .destructive) {
                    linkStore.removePairedDevice(id: dev.id)
                } label: {
                    Image(systemName: "trash")
                }
                .controlSize(.small)
                .help("解除配对并删除 Keychain 密钥")
            }

            if isExpanded {
                Divider()
                VStack(alignment: .leading, spacing: 6) {
                    Toggle("使用透明隧道（utun + opd-tun2socks，接管终端/非代理 App）", isOn: Binding(
                        get: { dev.allowUtunTunnel },
                        set: { val in linkStore.updateDeviceSettings(id: dev.id) { $0.allowUtunTunnel = val } }
                    ))
                    .font(.caption)

                    Toggle("优先使用真 L3 热点（手机已 Root 时自动升格）", isOn: Binding(
                        get: { dev.preferNativeL3 },
                        set: { val in linkStore.updateDeviceSettings(id: dev.id) { $0.preferNativeL3 = val } }
                    ))
                    .font(.caption)

                    Toggle("允许加密双向剪贴板同步", isOn: Binding(
                        get: { dev.allowClipboardSync },
                        set: { val in linkStore.updateDeviceSettings(id: dev.id) { $0.allowClipboardSync = val } }
                    ))
                    .font(.caption)

                    Toggle("平板断网时自动向该手机借网（需 BLE 在线）", isOn: Binding(
                        get: { dev.autoTetherOnOffline },
                        set: { val in linkStore.updateDeviceSettings(id: dev.id) { $0.autoTetherOnOffline = val } }
                    ))
                    .font(.caption)

                    HStack(spacing: 6) {
                        TextField("屏蔽通知包名（如 com.example.app）", text: $newDenylistPkg)
                            .textFieldStyle(.roundedBorder)
                            .font(.caption)
                        Button("屏蔽") {
                            let pkg = newDenylistPkg.trimmingCharacters(in: .whitespacesAndNewlines)
                            guard !pkg.isEmpty else { return }
                            linkStore.updateDeviceSettings(id: dev.id) {
                                if !$0.packageDenylist.contains(pkg) { $0.packageDenylist.append(pkg) }
                            }
                            newDenylistPkg = ""
                        }
                        .controlSize(.mini)
                    }

                    if !dev.packageDenylist.isEmpty {
                        HStack(spacing: 6) {
                            Text("已屏蔽：").font(.caption2).foregroundStyle(.secondary)
                            ForEach(dev.packageDenylist, id: \.self) { pkg in
                                Button {
                                    linkStore.updateDeviceSettings(id: dev.id) {
                                        $0.packageDenylist.removeAll { $0 == pkg }
                                    }
                                } label: {
                                    Label(pkg, systemImage: "xmark.circle.fill")
                                        .font(.caption2)
                                }
                                .buttonStyle(.bordered)
                                .controlSize(.mini)
                            }
                        }
                    }
                }
                .padding(.top, 2)
            }
        }
        .padding(8)
        .background(Color.secondary.opacity(0.06), in: RoundedRectangle(cornerRadius: 10))
    }

    // MARK: - Tab 1: iPhone Mode I-A (Native Continuity) & Mode I-B (Shortcuts)

    private var iphoneContinuitySection: some View {
        let r = linkStore.iphoneReadiness
        let host = r.preferredShortcutHost
        let port = linkStore.serverPort > 0 ? linkStore.serverPort : OPDLinkConstants.defaultLocalPort
        let endpoint = OPDiPhoneNativeObserver.otpShortcutEndpointURL(host: host, port: port)

        return VStack(alignment: .leading, spacing: 14) {
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Label("模式 I-A：同 Apple ID 原生互通（零 App 主力）", systemImage: "apple.logo")
                            .font(.subheadline.weight(.semibold))
                        Spacer()
                        Button("重新检测") { linkStore.refreshAllOnDemand() }
                            .controlSize(.small)
                    }
                    Text(r.summaryText)
                        .font(.caption)
                        .foregroundStyle(r.nativeInstantHotspotReady ? .green : .secondary)

                    HStack(spacing: 12) {
                        readinessChip("Apple ID", ok: r.appleIdSignedIn)
                        readinessChip("BLE / 蓝牙", ok: r.bluetoothActive)
                        readinessChip("sharingd", ok: r.sharingdActive)
                        readinessChip("awdl0", ok: r.awdlPresent)
                        readinessChip("USB-C 有线", ok: r.usbNcmDetected)
                    }
                }
                .padding(6)
            }

            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Label("模式 I-B：异账号 / 无账号 iPhone（2 条原生快捷指令，零 App）", systemImage: "command.square")
                            .font(.subheadline.weight(.semibold))
                        Spacer()
                        Button("轮换 Token") {
                            linkStore.rotateShortcutBearerToken()
                            flashCopied("已生成新 Bearer Token")
                        }
                        .controlSize(.small)
                    }

                    Text("本地接收地址：\(endpoint)（已开启 Bearer Token 鉴权与 10 次/分钟限流）")
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)

                    Text(OPDiPhoneNativeObserver.otpShortcutGuideText(host: host, port: port, token: linkStore.shortcutBearerToken))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                        .padding(10)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(Color.secondary.opacity(0.07), in: RoundedRectangle(cornerRadius: 8))

                    HStack(spacing: 8) {
                        Button("复制接收 URL") {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(endpoint, forType: .string)
                            flashCopied("已复制 URL")
                        }
                        .controlSize(.small)
                        Button("复制 Bearer Token") {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(linkStore.shortcutBearerToken, forType: .string)
                            flashCopied("已复制 Token")
                        }
                        .controlSize(.small)
                        Button("复制联调 curl") {
                            let cmd = OPDiPhoneNativeObserver.testCurlCommand(host: host, port: port, token: linkStore.shortcutBearerToken)
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(cmd, forType: .string)
                            flashCopied("已复制测试命令")
                        }
                        .controlSize(.small)
                        if let msg = copiedFeedback {
                            Text(msg).font(.caption2).foregroundStyle(.green)
                        }
                    }
                }
                .padding(6)
            }
        }
    }

    // MARK: - Tab 2: In-Memory Notifications & Privacy Settings

    private var notificationsAndPrivacySection: some View {
        VStack(alignment: .leading, spacing: 14) {
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    Label("隐私与省电策略（通知仅存内存 50 条，绝不落盘）", systemImage: "hand.raised.fill")
                        .font(.subheadline.weight(.semibold))
                    Toggle("收到验证码时显示灵动岛胶囊 HUD", isOn: $linkStore.showNotificationHUD)
                    Toggle("收到验证码后自动复制至剪贴板，并在 \(linkStore.clipboardClearSec) 秒后安全擦除", isOn: $linkStore.autoCopyOtp)
                    Toggle("锁屏时自动隐藏敏感通知正文", isOn: $linkStore.redactWhenLocked)
                    Toggle("启用本地加密接收服务（Bonjour _opdlink._tcp）", isOn: $linkStore.localServerEnabled)
                }
                .padding(6)
            }

            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Label("最近收到的通知（内存缓冲 \(linkStore.notifications.count)/\(OPDLinkConstants.maxNotificationRingCount)）", systemImage: "bell.badge")
                            .font(.subheadline.weight(.semibold))
                        Spacer()
                        Button("清空") { linkStore.clearAllNotifications() }
                            .controlSize(.small)
                            .disabled(linkStore.notifications.isEmpty)
                    }
                    if linkStore.notifications.isEmpty {
                        Text("暂无实时通知。收到手机验证码或通知后将在此展示，点击「忽略」可双向清除手机通知栏。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .padding(.vertical, 6)
                    } else {
                        ForEach(linkStore.notifications.prefix(15)) { n in
                            HStack(spacing: 10) {
                                Image(systemName: n.has_otp ? "key.fill" : "app.badge")
                                    .foregroundStyle(n.has_otp ? .blue : .secondary)
                                VStack(alignment: .leading, spacing: 2) {
                                    HStack(spacing: 6) {
                                        Text(n.app).font(.caption.weight(.semibold))
                                        if !n.title.isEmpty {
                                            Text(n.title).font(.caption).foregroundStyle(.secondary)
                                        }
                                    }
                                    Text(n.sensitive ? "受保护内容" : n.body)
                                        .font(.caption)
                                        .foregroundStyle(.secondary)
                                        .lineLimit(2)
                                }
                                Spacer()
                                if let code = n.extractedCode {
                                    Button("填入 \(code)") {
                                        linkStore.onTypeOtp?(code)
                                    }
                                    .controlSize(.mini)
                                    .buttonStyle(.borderedProminent)
                                }
                                Button("忽略") {
                                    linkStore.dismissNotification(key: n.key, syncToPhone: true)
                                }
                                .controlSize(.mini)
                            }
                            .padding(6)
                            .background(Color.secondary.opacity(0.05), in: RoundedRectangle(cornerRadius: 8))
                        }
                    }
                }
                .padding(6)
            }
        }
    }

    private func readinessChip(_ label: String, ok: Bool) -> some View {
        HStack(spacing: 4) {
            Image(systemName: ok ? "checkmark.circle.fill" : "circle")
                .font(.caption2)
                .foregroundStyle(ok ? .green : .secondary)
            Text(label)
                .font(.caption2)
                .foregroundStyle(ok ? .primary : .secondary)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .background(Color.secondary.opacity(0.08), in: Capsule())
    }

    private func statusBadge(text: String, color: Color) -> some View {
        Text(text)
            .font(.caption2.weight(.semibold))
            .foregroundStyle(color)
            .padding(.horizontal, 7)
            .padding(.vertical, 2)
            .background(color.opacity(0.14), in: Capsule())
    }

    private func flashCopied(_ msg: String) {
        copiedFeedback = msg
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.2) {
            if copiedFeedback == msg { copiedFeedback = nil }
        }
    }

    private static func generateQRImage(from string: String) -> NSImage? {
        guard !string.isEmpty else { return nil }
        let filter = CIFilter.qrCodeGenerator()
        filter.message = Data(string.utf8)
        filter.correctionLevel = "M"
        guard let output = filter.outputImage else { return nil }
        let scaled = output.transformed(by: CGAffineTransform(scaleX: 8, y: 8))
        let rep = NSCIImageRep(ciImage: scaled)
        let img = NSImage(size: rep.size)
        img.addRepresentation(rep)
        return img
    }
}
