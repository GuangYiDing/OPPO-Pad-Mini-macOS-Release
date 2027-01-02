// SPDX-License-Identifier: BSD-2-Clause-Patent
// The tablet's own hotspot: section "个人热点" of the page "性能与硬件", and its switch in the menu bar panel.
//
// The service opd-hotspot (../opd-hotspot) does the work and keeps name and passphrase in a file for root only. Here they are asked for over its
// socket; the passphrase and Wi-Fi QR code only when the user wants to see them, and both are forgotten as soon as the sheet/page goes, the app
// resigns active, config changes, or the 60-second timer expires.

import AppKit
import CoreImage
import Darwin
import Foundation
import SwiftUI
import SystemConfiguration
import notify

// MARK: - The service's socket

enum OPDHotspotClient {
    static let path = "/var/run/org.unixnu.opd-hotspot.sock"

    /// One line there, one line back as "key=value" words. If nothing came back, "error" says why: missing (no service), rights (the socket is for
    /// root and administrators), silent. Blocks for seconds: never on the main thread.
    static func ask(_ line: String) -> [String: String] {
        let silent = ["error": "silent"]
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return silent }
        defer { Darwin.close(fd) }
        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var most = timeval(tv_sec: 25, tv_usec: 0)   // it may just be waiting for macOS's address server
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &most, socklen_t(MemoryLayout<timeval>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &most, socklen_t(MemoryLayout<timeval>.size))

        var to = sockaddr_un()
        to.sun_family = sa_family_t(AF_UNIX)
        let bytes = path.utf8CString
        let room = MemoryLayout.size(ofValue: to.sun_path)
        guard bytes.count <= room else { return silent }
        withUnsafeMutablePointer(to: &to.sun_path) { p in
            p.withMemoryRebound(to: CChar.self, capacity: room) { c in
                for i in 0..<bytes.count { c[i] = bytes[i] }
            }
        }
        let why = withUnsafePointer(to: &to) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0 ? 0 : errno }
        }
        guard why == 0 else { return ["error": why == ENOENT ? "missing" : why == EACCES || why == EPERM ? "rights" : "silent"] }

        let out = Array((line + "\n").utf8)
        var sent = 0
        while sent < out.count {
            let n = out.withUnsafeBytes { Darwin.write(fd, $0.baseAddress!.advanced(by: sent), out.count - sent) }
            if n <= 0 { return silent }
            sent += n
        }
        var answer: [UInt8] = []
        var buffer = [UInt8](repeating: 0, count: 1024)
        while !answer.contains(10), answer.count < 4096 {
            let n = Darwin.read(fd, &buffer, buffer.count)
            if n <= 0 { return silent }
            answer.append(contentsOf: buffer[0..<n])
        }
        var words: [String: String] = [:]
        for word in String(decoding: answer, as: UTF8.self).split(whereSeparator: { $0 == " " || $0 == "\n" }) {
            let pair = word.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            if pair.count == 2 { words[String(pair[0])] = String(pair[1]) }
        }
        return words
    }

    static func hex(_ text: String) -> String { OPDHotspotHex.encode(text) }
    static func unhex(_ text: String) -> String { OPDHotspotHex.decode(text) }
}

// MARK: - QR Image & Network Interface Helpers

private enum OPDHotspotQRRenderer {
    /// Generates a razor-sharp integer-scaled QR code image in memory only (never written to disk).
    static func makeImage(payload: String, targetPoints: CGFloat = 220) -> NSImage? {
        guard let data = payload.data(using: .utf8),
              let filter = CIFilter(name: "CIQRCodeGenerator") else { return nil }
        filter.setValue(data, forKey: "inputMessage")
        filter.setValue("M", forKey: "inputCorrectionLevel")
        guard let output = filter.outputImage else { return nil }
        let extent = output.extent.integral
        guard extent.width > 0, extent.height > 0 else { return nil }

        let ciContext = CIContext(options: nil)
        guard let rawCG = ciContext.createCGImage(output, from: extent) else { return nil }
        let pixelTarget = max(targetPoints * 2.0, extent.width)
        let scale = max(1, Int((pixelTarget / extent.width).rounded(.down)))
        let width = Int(extent.width) * scale
        let height = Int(extent.height) * scale

        guard let cgContext = CGContext(
            data: nil,
            width: width,
            height: height,
            bitsPerComponent: 8,
            bytesPerRow: 0,
            space: CGColorSpaceCreateDeviceGray(),
            bitmapInfo: CGImageAlphaInfo.none.rawValue
        ) else { return nil }
        cgContext.interpolationQuality = .none
        cgContext.draw(rawCG, in: CGRect(x: 0, y: 0, width: width, height: height))
        guard let sharpCG = cgContext.makeImage() else { return nil }
        return NSImage(cgImage: sharpCG, size: NSSize(width: targetPoints, height: targetPoints))
    }
}

private enum OPDNetworkInterfaceNames {
    static func lookup() -> [String: String] {
        guard let list = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] else { return [:] }
        var map: [String: String] = [:]
        for iface in list {
            if let bsd = SCNetworkInterfaceGetBSDName(iface) as String?,
               let localized = SCNetworkInterfaceGetLocalizedDisplayName(iface) as String?,
               !bsd.isEmpty, !localized.isEmpty {
                map[bsd] = localized
            }
        }
        return map
    }

    static func label(for bsd: String, names: [String: String], offline: Bool) -> String {
        let base: String
        if let friendly = names[bsd], !friendly.isEmpty {
            base = "\(friendly) (\(bsd))"
        } else {
            base = bsd
        }
        return offline ? base + OPDL10n.s(en: " (Offline)", zh: "（已断开）") : base
    }
}

// MARK: - Store

@MainActor
final class OPDHotspotStore: ObservableObject {
    static let shared = OPDHotspotStore()

    @Published private(set) var installed = false
    @Published private(set) var status = OPDHotspotStatus()
    @Published private(set) var trouble: String?
    @Published private(set) var busy = false
    @Published private(set) var qrImage: NSImage?
    @Published var qrPresented = false
    private static let queue = DispatchQueue(label: "org.unixnu.OPDTouchControl.hotspot", qos: .userInitiated)
    private var asking = false, again = false
    private var token: Int32 = 0
    private var resignObserver: NSObjectProtocol?
    private var sensitiveAutoClearTask: Task<Void, Never>?
    private var secretSession = OPDHotspotSecretSession()
    private var observedApStarts = 0

    /// The service posts this when its state or the number of clients has changed: no polling here.
    private init() {
        notify_register_dispatch("org.unixnu.opd.hotspot", &token, DispatchQueue.main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.refresh() }
        }
        resignObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.willResignActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in self?.clearSensitiveDisplay() }
        }
    }

    /// What is typed on the page and not saved. It lives here, for the page to clear it: a Section hands onDisappear down to its rows.
    struct Draft {
        var name: String?          // nil: not touched, the service's name is shown
        var password = ""
        var known = ""             // the passphrase as the service told it, empty while it has not been asked for
        var visible = false
    }
    @Published var draft = Draft()

    var newName: String? { draft.name == status.name ? nil : draft.name }
    var newPassword: String? { draft.password.isEmpty || draft.password == draft.known ? nil : draft.password }
    var hasUnsavedCredentials: Bool { newName != nil || newPassword != nil }
    private var isPasswordEdited: Bool { newPassword != nil }
    var wrong: String? { newName.flatMap { OPDHotspotValidation.wrong(name: $0) } ?? newPassword.flatMap { OPDHotspotValidation.wrong(password: $0) } }

    /// For the panel, where a sentence has no room
    var hint: String? { status.menuBarHint(trouble: trouble) }

    func refresh() {
        let there = FileManager.default.fileExists(atPath: OPDHotspotClient.path)
        if there != installed { installed = there }
        guard installed else { return }
        if asking { again = true; return }
        send("status", quiet: true)
    }

    func turn(_ on: Bool) {
        if !on { closeQR() }
        send(on ? "on" : "off")
    }

    func setKeep(_ keep: Bool) { send("set keep=\(keep ? 1 : 0)") }
    func setIdle(_ minutes: Int) { send("set idle=\(minutes)") }
    func setChan(_ mhz: Int) { closeQR(); send("set chan=\(mhz)") }
    func setUplink(_ name: String) { closeQR(); send("set uplink=\(name)") }
    func setIPv6(_ enabled: Bool) { send("set ipv6=\(enabled ? 1 : 0)") }
    func setTunnel(_ enabled: Bool) { closeQR(); send("set tunnel=\(enabled ? 1 : 0)") }

    func updateDraftName(_ value: String) {
        guard draft.name != value else { return }
        draft.name = value
        noteCredentialDraftEdited()
    }

    func updateDraftPassword(_ value: String) {
        guard draft.password != value else { return }
        draft.password = value
        noteCredentialDraftEdited()
    }

    func noteCredentialDraftEdited() {
        let edited = isPasswordEdited
        secretSession.noteCredentialDraftEdited()
        syncDisplayAndTimer(wasPasswordEdited: edited)
    }

    func save() {
        clearSensitiveDisplay()
        var line = "set"
        if let newName { line += " name=" + OPDHotspotHex.encode(newName) }
        if let newPassword { line += " pass=" + OPDHotspotHex.encode(newPassword) }
        send(line) { if $0 != nil { self.forget() } }
    }

    func forget() {
        draft = Draft()
        clearSensitiveDisplay()
    }

    func closeQR() {
        let edited = isPasswordEdited
        secretSession.closeQr()
        syncDisplayAndTimer(wasPasswordEdited: edited)
    }

    func clearSensitiveDisplay() {
        let edited = isPasswordEdited
        secretSession.clearSensitiveDisplay()
        syncDisplayAndTimer(wasPasswordEdited: edited)
    }

    private func syncDisplayAndTimer(wasPasswordEdited: Bool) {
        if !secretSession.qrOpen {
            if qrImage != nil { qrImage = nil }
            if qrPresented { qrPresented = false }
        }
        if !secretSession.passwordVisible {
            if draft.visible { draft.visible = false }
            let nextPassword = OPDHotspotSecretSession.passwordFieldAfterClear(
                currentDraft: draft.password,
                isEdited: wasPasswordEdited
            )
            if draft.password != nextPassword { draft.password = nextPassword }
            if !draft.known.isEmpty { draft.known = "" }
        }
        rescheduleSecretTimer()
    }

    private func rescheduleSecretTimer() {
        sensitiveAutoClearTask?.cancel()
        sensitiveAutoClearTask = nil
        guard let nextExpiry = secretSession.nextExpiryUptime else { return }
        let delay = max(0.05, nextExpiry - ProcessInfo.processInfo.systemUptime)
        let nanos = UInt64(delay * 1_000_000_000)
        sensitiveAutoClearTask = Task { [weak self] in
            try? await Task.sleep(nanoseconds: nanos)
            guard !Task.isCancelled else { return }
            self?.expireSensitiveIfNeeded()
        }
    }

    private func expireSensitiveIfNeeded() {
        let edited = isPasswordEdited
        let nowUptime = ProcessInfo.processInfo.systemUptime
        if secretSession.expireIfNeeded(nowUptime: nowUptime) {
            syncDisplayAndTimer(wasPasswordEdited: edited)
        } else {
            rescheduleSecretTimer()
        }
    }

    func requestQR() {
        guard !busy, let gen = secretSession.beginQrFetch(hasUnsavedCredentialEdits: hasUnsavedCredentials) else { return }
        send("show") { [weak self] answer in
            guard let self, let answer else { return }
            let wasCurrent = (self.secretSession.qrPendingGen == gen)
            let payload = OPDHotspotQR.resolvedPayload(from: answer, fallbackSSID: self.status.name)
            guard self.secretSession.completeQrFetch(
                gen: gen,
                payload: payload,
                hasUnsavedCredentialEdits: self.hasUnsavedCredentials,
                nowUptime: ProcessInfo.processInfo.systemUptime
            ) else {
                if wasCurrent && payload == nil && !self.hasUnsavedCredentials {
                    self.trouble = OPDL10n.s(en: "Could not generate Wi-Fi QR code.", zh: "无法生成 Wi-Fi 二维码。")
                }
                self.rescheduleSecretTimer()
                return
            }
            guard let validPayload = self.secretSession.qrPayload,
                  let image = OPDHotspotQRRenderer.makeImage(payload: validPayload) else {
                self.closeQR()
                self.trouble = OPDL10n.s(en: "Could not generate Wi-Fi QR code.", zh: "无法生成 Wi-Fi 二维码。")
                return
            }
            self.qrImage = image
            self.qrPresented = true
            self.rescheduleSecretTimer()
        }
    }

    func showOrHide() {
        if draft.visible {
            let edited = isPasswordEdited
            secretSession.hidePassword()
            syncDisplayAndTimer(wasPasswordEdited: edited)
        } else if draft.password.isEmpty {
            let gen = secretSession.beginPasswordFetch()
            send("show") { [weak self] answer in
                guard let self else { return }
                let decoded = answer?["pass"].flatMap { $0.isEmpty ? nil : OPDHotspotHex.decode($0) }
                guard let revealed = self.secretSession.completePasswordFetch(
                    gen: gen,
                    password: decoded,
                    hasUnsavedPasswordDraft: !self.draft.password.isEmpty,
                    nowUptime: ProcessInfo.processInfo.systemUptime
                ) else {
                    self.rescheduleSecretTimer()
                    return
                }
                self.draft.known = revealed
                self.draft.password = revealed
                self.draft.visible = true
                self.rescheduleSecretTimer()
            }
        } else {
            secretSession.showDraftPassword(nowUptime: ProcessInfo.processInfo.systemUptime)
            draft.visible = true
            rescheduleSecretTimer()
        }
    }

    private func send(_ line: String, quiet: Bool = false, done: (([String: String]?) -> Void)? = nil) {
        asking = true
        if !quiet { busy = true }
        Self.queue.async {
            let answer = OPDHotspotClient.ask(line)
            Task { @MainActor in
                self.asking = false
                if !quiet { self.busy = false }
                let good = answer["ok"] == "1" ? answer : nil
                if let good {
                    let now = OPDHotspotStatus(good)
                    if now.apStarts > 0 {
                        self.observedApStarts = now.apStarts
                    } else if self.status.state == "up" && now.state != "up" {
                        self.observedApStarts += 1
                    }
                    let effectiveStarts = now.apStarts > 0 ? now.apStarts : self.observedApStarts
                    let edited = self.isPasswordEdited
                    if self.secretSession.noteExternalStatusChange(name: now.name, apStarts: effectiveStarts, credGen: now.credGen) {
                        self.syncDisplayAndTimer(wasPasswordEdited: edited)
                    }
                    if now != self.status { self.status = now }
                    if self.trouble != nil { self.trouble = nil }
                } else {
                    self.trouble = OPDHotspotStatus.errorSentence(answer["error"])
                    if answer["error"] == "missing" { self.installed = false }
                }
                done?(good)
                if self.again { self.again = false; self.refresh() }
            }
        }
    }
}

// MARK: - Section of the page

@available(macOS 26.0, *)
struct OPDHotspotSection: View {
    @ObservedObject private var hotspot = OPDHotspotStore.shared
    @State private var interfaceNames: [String: String] = [:]
    @State private var showAdvanced = false

    var body: some View {
        Section(OPDL10n.s(en: "Personal Hotspot", zh: "个人热点")) {
            if hotspot.installed {
                Toggle(OPDL10n.s(en: "Turn on hotspot", zh: "打开热点"), isOn: Binding(get: { hotspot.status.on }, set: { hotspot.turn($0) }))
                    .disabled(hotspot.busy)
                note(hotspot.trouble ?? hotspot.status.sentence)
                TextField(
                    OPDL10n.s(en: "Name", zh: "名称"),
                    text: Binding(
                        get: { hotspot.draft.name ?? hotspot.status.name },
                        set: { hotspot.updateDraftName($0) }
                    )
                )
                    .autocorrectionDisabled()
                passwordRow
                if hotspot.hasUnsavedCredentials { saveRow }
                qrRow
                settings
                if hotspot.status.supportsTravelRouter {
                    DisclosureGroup(isExpanded: $showAdvanced) {
                        advancedNetworkControls
                    } label: {
                        HStack {
                            Text(OPDL10n.s(en: "Advanced Network", zh: "高级网络选项"))
                            if !showAdvanced, let summary = hotspot.status.advancedSummary {
                                Spacer()
                                Text(summary)
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                    if !showAdvanced && hotspot.status.hasCollapsedAdvancedAlert {
                        if hotspot.status.chanBad {
                            chanBadRow
                        }
                        if hotspot.status.tunnelState == "error" || (hotspot.status.tunnel && ["waiting", "unavailable"].contains(hotspot.status.tunnelState)) {
                            tunnelStatusRow
                        }
                    }
                }
            } else {
                note(OPDL10n.s(
                    en: "The hotspot service is not installed. See tools/tablet/opd-hotspot/install.sh for how to install it.",
                    zh: "热点服务没有安装。安装方法见 tools/tablet/opd-hotspot/install.sh。"
                ))
            }
        }
        .onAppear { interfaceNames = OPDNetworkInterfaceNames.lookup() }
        .onChange(of: hotspot.status.uplinks) { _, _ in interfaceNames = OPDNetworkInterfaceNames.lookup() }
        .onDisappear { hotspot.clearSensitiveDisplay() }
        .sheet(
            isPresented: Binding(
                get: { hotspot.qrPresented && hotspot.qrImage != nil },
                set: { if !$0 { hotspot.clearSensitiveDisplay() } }
            ),
            onDismiss: { hotspot.clearSensitiveDisplay() }
        ) {
            OPDHotspotQRSheet(
                image: hotspot.qrImage,
                ssid: hotspot.status.name,
                bandCaption: qrBandCaption,
                onClose: { hotspot.clearSensitiveDisplay() }
            )
        }
    }

    private var hasUnsavedCredentials: Bool {
        hotspot.hasUnsavedCredentials
    }

    private var qrRow: some View {
        HStack {
            Button {
                hotspot.requestQR()
            } label: {
                Label(OPDL10n.s(en: "Join via QR Code", zh: "扫码入网"), systemImage: "qrcode")
            }
            .disabled(hotspot.busy || hasUnsavedCredentials || hotspot.status.name.isEmpty)
            .help(hasUnsavedCredentials
                ? OPDL10n.s(en: "Save name or password changes before showing the QR code.", zh: "请先保存名称或密码修改，再查看二维码。")
                : OPDL10n.s(en: "Show a scannable Wi-Fi QR code for other devices.", zh: "显示可供其他设备扫描连接的 Wi-Fi 二维码。"))
            if hasUnsavedCredentials {
                Spacer()
                note(OPDL10n.s(en: "Save changes first", zh: "请先保存修改"))
            }
        }
    }

    private var qrBandCaption: String {
        if hotspot.status.state == "up" && hotspot.status.mhz > 0 {
            return OPDHotspotChannel.shortDescription(forMhz: hotspot.status.mhz) + " · WPA2"
        }
        if hotspot.status.chan > 0 {
            return OPDHotspotChannel.label(forMhz: hotspot.status.chan) + " · WPA2"
        }
        return OPDL10n.s(en: "WPA2 Personal", zh: "WPA2 加密")
    }

    private var passwordRow: some View {
        let passwordBinding = Binding(
            get: { hotspot.draft.password },
            set: { hotspot.updateDraftPassword($0) }
        )
        return HStack {
            if hotspot.draft.visible {
                TextField(OPDL10n.s(en: "Password", zh: "密码"), text: passwordBinding).autocorrectionDisabled()
            } else {
                SecureField(OPDL10n.s(en: "Password", zh: "密码"), text: passwordBinding, prompt: Text(OPDL10n.s(en: "Set, tap the icon on the right to view", zh: "已设置，点右边查看")))
            }
            Button { hotspot.showOrHide() } label: { Image(systemName: hotspot.draft.visible ? "eye.slash" : "eye") }
                .buttonStyle(.borderless)
                .accessibilityLabel(hotspot.draft.visible ? OPDL10n.s(en: "Hide password", zh: "隐藏密码") : OPDL10n.s(en: "Show password", zh: "显示密码"))
        }
    }

    private var saveRow: some View {
        HStack {
            note(hotspot.wrong ?? (hotspot.status.on ? OPDL10n.s(en: "Saving restarts the hotspot; connected devices have to reconnect.", zh: "保存后热点会重新打开，已连接的设备要重新连接。") : OPDL10n.s(en: "Name or password changed, not saved yet.", zh: "名称或密码已修改，还没有保存。")))
            Spacer()
            Button(OPDL10n.s(en: "Save", zh: "保存")) { hotspot.save() }
                .disabled(hotspot.wrong != nil || hotspot.busy)
        }
    }

    private var chanBadRow: some View {
        Label(
            OPDL10n.s(
                en: "Channel unavailable here; using Auto.",
                zh: "当前地区不支持此信道，已改回自动。"
            ),
            systemImage: "exclamationmark.triangle"
        )
        .font(.caption)
        .foregroundStyle(.orange)
        .fixedSize(horizontal: false, vertical: true)
    }

    private var advancedNetworkControls: some View {
        Group {
            Picker(
                OPDL10n.s(en: "Band & channel", zh: "频段与信道"),
                selection: Binding(get: { hotspot.status.chan }, set: { hotspot.setChan($0) })
            ) {
                ForEach(OPDHotspotChannel.choices(including: hotspot.status.chan), id: \.self) { mhz in
                    Text(OPDHotspotChannel.label(forMhz: mhz)).tag(mhz)
                }
            }
            .disabled(hotspot.busy)

            if hotspot.status.joined && hotspot.status.chan != 0 {
                note(OPDL10n.s(
                    en: "Follows Wi-Fi while connected; applies when disconnected.",
                    zh: "连接 Wi-Fi 时跟随其信道，断开后生效。"
                ))
            }
            if hotspot.status.chanBad {
                chanBadRow
            }

            Picker(
                OPDL10n.s(en: "Share connection from", zh: "共享网络来源"),
                selection: Binding(get: { hotspot.status.uplink }, set: { hotspot.setUplink($0) })
            ) {
                Text(OPDL10n.s(en: "Auto (System Default)", zh: "自动（跟随系统）")).tag("auto")
                ForEach(uplinkChoices, id: \.bsd) { item in
                    Text(OPDNetworkInterfaceNames.label(for: item.bsd, names: interfaceNames, offline: item.offline))
                        .tag(item.bsd)
                }
            }
            .disabled(hotspot.busy || hotspot.status.tunnel)

            if hotspot.status.tunnel {
                note(OPDL10n.s(
                    en: "Follows the active tunnel while enabled.",
                    zh: "已启用虚拟隧道，自动跟随隧道接口。"
                ))
            }

            Toggle(
                OPDL10n.s(en: "Enable IPv6", zh: "启用 IPv6"),
                isOn: Binding(get: { hotspot.status.ipv6 }, set: { hotspot.setIPv6($0) })
            )
            .disabled(hotspot.busy)

            if hotspot.status.ipv6, let pfx = hotspot.status.ipv6Prefix {
                Text(OPDL10n.s(en: "IPv6 prefix: \(pfx)", zh: "IPv6 前缀：\(pfx)"))
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }

            Toggle(
                OPDL10n.s(en: "Shared Virtual Tunnel", zh: "共享虚拟隧道"),
                isOn: Binding(get: { hotspot.status.tunnel }, set: { hotspot.setTunnel($0) })
            )
            .disabled(hotspot.busy)

            tunnelStatusRow
        }
    }

    @ViewBuilder
    private var tunnelStatusRow: some View {
        switch hotspot.status.tunnelState {
        case "active":
            Label(hotspot.status.tunnelSentence, systemImage: "checkmark.shield")
                .font(.caption)
                .foregroundStyle(.green)
                .fixedSize(horizontal: false, vertical: true)
        case "waiting":
            Label(hotspot.status.tunnelSentence, systemImage: "hourglass")
                .font(.caption)
                .foregroundStyle(.orange)
                .fixedSize(horizontal: false, vertical: true)
        case "error":
            Label(hotspot.status.tunnelSentence, systemImage: "exclamationmark.triangle")
                .font(.caption)
                .foregroundStyle(.red)
                .fixedSize(horizontal: false, vertical: true)
        case "unavailable":
            Label(hotspot.status.tunnelSentence, systemImage: "exclamationmark.triangle")
                .font(.caption)
                .foregroundStyle(.orange)
                .fixedSize(horizontal: false, vertical: true)
        default:
            note(OPDL10n.s(
                en: "Route hotspot traffic through an active utun / ipsec tunnel.",
                zh: "通过本机 utun / ipsec 隧道转发热点流量。"
            ))
        }
    }

    private struct UplinkItem: Hashable {
        let bsd: String
        let offline: Bool
    }

    private var uplinkChoices: [UplinkItem] {
        var seen = Set<String>(["auto"])
        var items: [UplinkItem] = []
        for bsd in hotspot.status.uplinks where !bsd.isEmpty && seen.insert(bsd).inserted {
            items.append(UplinkItem(bsd: bsd, offline: false))
        }
        let current = hotspot.status.uplink
        if !current.isEmpty && seen.insert(current).inserted {
            items.append(UplinkItem(bsd: current, offline: true))
        }
        return items
    }

    private var settings: some View {
        Group {
            Picker(OPDL10n.s(en: "Turn off automatically when no device is connected", zh: "没有设备连接时自动关闭"), selection: Binding(get: { hotspot.status.idle }, set: { hotspot.setIdle($0) })) {
                ForEach(idleChoices, id: \.self) { Text($0 == 0 ? OPDL10n.s(en: "Never", zh: "从不") : OPDL10n.s(en: "After \($0) min", zh: "\($0) 分钟后")).tag($0) }
            }
            Toggle(OPDL10n.s(en: "Keep on after restarting the tablet", zh: "重启平板后保持打开"), isOn: Binding(get: { hotspot.status.keep }, set: { hotspot.setKeep($0) }))
            note(hotspot.status.supportsTravelRouter
                ? OPDL10n.s(
                    en: "The hotspot uses WPA2 encryption and follows the tablet's Wi-Fi channel while Wi-Fi is connected. While it is on, the tablet does not sleep automatically and uses more power. Administrators of this tablet can see the hotspot password.",
                    zh: "热点采用 WPA2 加密，平板连接 Wi-Fi 时会跟随该 Wi-Fi 信道。热点打开时平板不会自动睡眠，更耗电。这台平板的管理员能看到热点密码。"
                )
                : OPDL10n.s(
                    en: "The hotspot uses the same channel as the Wi-Fi network the tablet is connected to, with WPA2 encryption. While it is on, the tablet does not sleep automatically and uses more power. Administrators of this tablet can see the hotspot password.",
                    zh: "热点和平板连接的 Wi-Fi 用同一个信道，加密方式是 WPA2。热点打开时平板不会自动睡眠，更耗电。这台平板的管理员能看到热点密码。"
                ))
        }
        .disabled(hotspot.busy)
    }

    private var idleChoices: [Int] { Array(Set([5, 10, 30, 60, 0, hotspot.status.idle])).sorted { ($0 == 0 ? Int.max : $0) < ($1 == 0 ? Int.max : $1) } }

    private func note(_ text: String) -> some View {
        Text(text).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
    }
}

// MARK: - Wi-Fi QR Code Sheet

@available(macOS 26.0, *)
private struct OPDHotspotQRSheet: View {
    let image: NSImage?
    let ssid: String
    let bandCaption: String
    let onClose: () -> Void

    var body: some View {
        VStack(spacing: 16) {
            Text(OPDL10n.s(en: "Join Hotspot via QR Code", zh: "扫码连接热点"))
                .font(.headline)

            if let image {
                Image(nsImage: image)
                    .interpolation(.none)
                    .resizable()
                    .scaledToFit()
                    .frame(width: 220, height: 220)
                    .padding(20)
                    .background(Color.white, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 16, style: .continuous)
                            .stroke(Color.black.opacity(0.08), lineWidth: 1)
                    )
            }

            VStack(spacing: 4) {
                Text(ssid)
                    .font(.title3.weight(.semibold))
                    .multilineTextAlignment(.center)
                Text(bandCaption)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Text(OPDL10n.s(
                en: "Scan with a phone camera to join. Hides automatically after 60 seconds.",
                zh: "手机扫码即可连接，60 秒后自动关闭。"
            ))
            .font(.caption)
            .foregroundStyle(.secondary)
            .multilineTextAlignment(.center)
            .fixedSize(horizontal: false, vertical: true)

            Button(OPDL10n.s(en: "Close", zh: "关闭"), action: onClose)
                .buttonStyle(.borderedProminent)
                .keyboardShortcut(.cancelAction)
        }
        .padding(24)
        .frame(width: 340)
    }
}
