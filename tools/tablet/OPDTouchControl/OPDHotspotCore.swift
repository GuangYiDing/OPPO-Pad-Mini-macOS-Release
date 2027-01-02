// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-Foundation hotspot protocol core: hex encoding, Wi-Fi QR payload escaping, channel tables,
// sensitive QR/password display session state machine, status decoding, bilingual status/tunnel/error
// sentences, and input validation.
// Kept free of AppKit/SwiftUI so Gate C can compile and test the exact production file standalone.

import Foundation

// MARK: - Hex Codec

enum OPDHotspotHex {
    private static let digits: [UInt8] = Array("0123456789abcdef".utf8)

    static func encode(_ text: String) -> String {
        var out: [UInt8] = []
        out.reserveCapacity(text.utf8.count * 2)
        for byte in text.utf8 {
            out.append(digits[Int(byte >> 4)])
            out.append(digits[Int(byte & 0x0F)])
        }
        return String(decoding: out, as: UTF8.self)
    }

    static func decode(_ text: String) -> String {
        let raw = Array(text.utf8)
        guard !raw.isEmpty, raw.count % 2 == 0 else { return "" }
        var bytes: [UInt8] = []
        bytes.reserveCapacity(raw.count / 2)
        for i in stride(from: 0, to: raw.count, by: 2) {
            guard let hi = nibble(raw[i]), let lo = nibble(raw[i + 1]) else { return "" }
            bytes.append((hi << 4) | lo)
        }
        return String(decoding: bytes, as: UTF8.self)
    }

    private static func nibble(_ c: UInt8) -> UInt8? {
        switch c {
        case 48...57: return c - 48          // '0'...'9'
        case 65...70: return c - 65 + 10     // 'A'...'F'
        case 97...102: return c - 97 + 10    // 'a'...'f'
        default: return nil
        }
    }
}

// MARK: - Wi-Fi QR Payload (ZXing Format)

enum OPDHotspotQR {
    /// Escapes ZXing Wi-Fi QR special characters (\, ;, ,, :, ") with a leading backslash.
    /// Iterates Unicode scalars (matching byte-level C escaping) so combining marks cannot hide a delimiter.
    static func escape(_ text: String) -> String {
        var out = String.UnicodeScalarView()
        out.reserveCapacity(text.unicodeScalars.count + 4)
        for scalar in text.unicodeScalars {
            switch scalar {
            case "\\", ";", ",", ":", "\"":
                out.append("\\")
                out.append(scalar)
            default:
                out.append(scalar)
            }
        }
        return String(out)
    }

    static func payload(ssid: String, password: String) -> String {
        "WIFI:T:WPA;S:\(escape(ssid));P:\(escape(password));;"
    }

    /// Prefers the daemon's `qr` hex field when present; falls back to `pass` (+ `name` or fallbackSSID)
    /// for compatibility with older daemons that omit `qr`.
    static func resolvedPayload(from answer: [String: String], fallbackSSID: String) -> String? {
        if let qrHex = answer["qr"], !qrHex.isEmpty {
            let decoded = OPDHotspotHex.decode(qrHex)
            if !decoded.isEmpty { return decoded }
        }
        guard let passHex = answer["pass"], !passHex.isEmpty else { return nil }
        let password = OPDHotspotHex.decode(passHex)
        guard !password.isEmpty else { return nil }
        let daemonSSID = (answer["name"].flatMap { $0.isEmpty ? nil : OPDHotspotHex.decode($0) }) ?? ""
        let ssid = daemonSSID.isEmpty ? fallbackSSID : daemonSSID
        guard !ssid.isEmpty else { return nil }
        return payload(ssid: ssid, password: password)
    }
}

// MARK: - Band & Channel Table

enum OPDHotspotChannel: Int, CaseIterable, Identifiable {
    case auto = 0
    // 5 GHz UNII-1 (80 MHz)
    case ch36 = 5180
    case ch40 = 5200
    case ch44 = 5220
    case ch48 = 5240
    // 5 GHz UNII-3 (80 MHz)
    case ch149 = 5745
    case ch153 = 5765
    case ch157 = 5785
    case ch161 = 5805
    // 5 GHz UNII-3 (20 MHz only)
    case ch165 = 5825
    // 2.4 GHz (non-overlapping)
    case ch1 = 2412
    case ch6 = 2437
    case ch11 = 2462

    var id: Int { rawValue }
    var mhz: Int { rawValue }
    var is20MHzOnly: Bool { self == .ch165 }
    var channelNumber: Int? { Self.channelNumber(forMhz: rawValue) }

    var label: String {
        switch self {
        case .auto:
            return OPDL10n.s(en: "Auto (5 GHz preferred)", zh: "自动（优先 5 GHz）")
        case .ch165:
            return OPDL10n.s(en: "5 GHz · Ch 165 (5825 MHz, 20 MHz)", zh: "5 GHz · 信道 165 (5825 MHz，仅 20 MHz)")
        case .ch36, .ch40, .ch44, .ch48, .ch149, .ch153, .ch157, .ch161:
            let ch = channelNumber ?? 0
            return OPDL10n.s(en: "5 GHz · Ch \(ch) (\(rawValue) MHz)", zh: "5 GHz · 信道 \(ch) (\(rawValue) MHz)")
        case .ch1, .ch6, .ch11:
            let ch = channelNumber ?? 0
            return OPDL10n.s(en: "2.4 GHz · Ch \(ch) (\(rawValue) MHz)", zh: "2.4 GHz · 信道 \(ch) (\(rawValue) MHz)")
        }
    }

    /// Maps IEEE 802.11 2.4 GHz / 5 GHz / 6 GHz center frequency in MHz to channel number.
    static func channelNumber(forMhz mhz: Int) -> Int? {
        if mhz == 2484 { return 14 }
        if (2412...2472).contains(mhz), (mhz - 2407) % 5 == 0 {
            return (mhz - 2407) / 5
        }
        if (5035...5895).contains(mhz), (mhz - 5000) % 5 == 0 {
            return (mhz - 5000) / 5
        }
        if mhz == 5935 { return 2 }
        if (5955...7115).contains(mhz), (mhz - 5950) % 5 == 0 {
            return (mhz - 5950) / 5
        }
        return nil
    }

    static func bandLabel(forMhz mhz: Int) -> String {
        if mhz < 3000 { return "2.4 GHz" }
        if mhz < 5925 { return "5 GHz" }
        return "6 GHz"
    }

    static func label(forMhz mhz: Int) -> String {
        if let preset = OPDHotspotChannel(rawValue: mhz) { return preset.label }
        let band = bandLabel(forMhz: mhz)
        if let ch = channelNumber(forMhz: mhz) {
            return OPDL10n.s(en: "\(band) · Ch \(ch) (\(mhz) MHz)", zh: "\(band) · 信道 \(ch) (\(mhz) MHz)")
        }
        return "\(mhz) MHz"
    }

    static func shortDescription(forMhz mhz: Int) -> String {
        guard mhz > 0 else { return "5 GHz" }
        let band = bandLabel(forMhz: mhz)
        if let ch = channelNumber(forMhz: mhz) {
            return OPDL10n.s(en: "\(band) · Ch \(ch)", zh: "\(band) · 信道 \(ch)")
        }
        return band
    }

    static func choices(including currentMhz: Int) -> [Int] {
        var list = allCases.map(\.rawValue)
        if currentMhz > 0, !list.contains(currentMhz) {
            list.append(currentMhz)
        }
        return list
    }
}

// MARK: - Validation

enum OPDHotspotValidation {
    /// Returns nil when valid; otherwise a localized reason. The daemon validates both again.
    static func wrong(name: String) -> String? {
        if name.isEmpty || name.allSatisfy({ $0 == " " }) {
            return OPDL10n.s(en: "Enter a hotspot name.", zh: "请输入热点名称。")
        }
        if name.unicodeScalars.contains(where: { $0.value < 0x20 || ($0.value >= 0x7F && $0.value <= 0x9F) }) {
            return OPDL10n.s(en: "Hotspot name cannot contain control characters.", zh: "热点名称不能包含控制字符。")
        }
        return name.utf8.count > 32
            ? OPDL10n.s(en: "Name too long: at most 32 English letters or 10 Chinese characters.", zh: "名称太长：最多 32 个英文字母，或 10 个汉字。")
            : nil
    }

    static func wrong(password: String) -> String? {
        if password.utf8.contains(where: { $0 < 32 || $0 > 126 }) {
            return OPDL10n.s(en: "The password may only contain English letters, digits and ASCII symbols.", zh: "密码只能用英文字母、数字和英文符号。")
        }
        return (8...63).contains(password.utf8.count)
            ? nil
            : OPDL10n.s(en: "The password must have 8 to 63 characters.", zh: "密码要 8 到 63 个字符。")
    }
}

// MARK: - Sensitive QR & Password Display Session

/// Pure-Foundation state machine guarding sensitive QR code and revealed passphrase display.
/// Uses monotonic uptime (`ProcessInfo.processInfo.systemUptime`) with independent QR and password
/// 60-second TTLs so NTP/wall-clock jumps never break auto-clear and QR actions never extend password
/// visibility. Tracks generation tokens to reject stale in-flight `show` callbacks and invalidates
/// sensitive display on local edits or external SSID/AP-restart/credential-generation changes.
struct OPDHotspotSecretSession: Equatable {
    static let ttlSeconds: TimeInterval = 60

    private(set) var qrPayload: String? = nil
    private(set) var qrPendingGen: UInt64 = 0
    private(set) var qrOpen: Bool = false
    private(set) var qrExpiresUptime: TimeInterval? = nil

    private(set) var passwordVisible: Bool = false
    private(set) var fetchedPassword: String? = nil
    private(set) var passwordPendingGen: UInt64 = 0
    private(set) var passwordExpiresUptime: TimeInterval? = nil

    private(set) var lastCredentialFingerprint: String = ""

    private var qrPending: Bool = false
    private var passwordPending: Bool = false

    init(name: String = "", apStarts: Int = 0, credGen: Int? = nil) {
        if !name.isEmpty || apStarts != 0 || credGen != nil {
            self.lastCredentialFingerprint = Self.fingerprint(name: name, apStarts: apStarts, credGen: credGen)
        }
    }

    var nextExpiryUptime: TimeInterval? {
        switch (qrExpiresUptime, passwordExpiresUptime) {
        case let (q?, p?): return min(q, p)
        case let (q?, nil): return q
        case let (nil, p?): return p
        case (nil, nil): return nil
        }
    }

    static func fingerprint(name: String, apStarts: Int, credGen: Int? = nil) -> String {
        if let credGen {
            return "\(name)|\(apStarts)|\(credGen)"
        }
        return "\(name)|\(apStarts)"
    }

    /// Returns the text the password field should keep when sensitive display is cleared:
    /// preserves unsaved user edits, scrubs unedited server-fetched plaintext.
    static func passwordFieldAfterClear(currentDraft: String, isEdited: Bool) -> String {
        isEdited ? currentDraft : ""
    }

    mutating func beginQrFetch(hasUnsavedCredentialEdits: Bool) -> UInt64? {
        guard !hasUnsavedCredentialEdits else { return nil }
        qrPendingGen &+= 1
        qrPending = true
        return qrPendingGen
    }

    @discardableResult
    mutating func completeQrFetch(
        gen: UInt64,
        payload: String?,
        hasUnsavedCredentialEdits: Bool,
        nowUptime: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> Bool {
        guard qrPending, gen == qrPendingGen else { return false }
        qrPending = false
        guard !hasUnsavedCredentialEdits, let payload, !payload.isEmpty else { return false }
        qrPayload = payload
        qrOpen = true
        qrExpiresUptime = nowUptime + Self.ttlSeconds
        return true
    }

    mutating func beginPasswordFetch() -> UInt64 {
        passwordPendingGen &+= 1
        passwordPending = true
        return passwordPendingGen
    }

    mutating func completePasswordFetch(
        gen: UInt64,
        password: String?,
        hasUnsavedPasswordDraft: Bool,
        nowUptime: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> String? {
        guard passwordPending, gen == passwordPendingGen else { return nil }
        passwordPending = false
        guard !hasUnsavedPasswordDraft, let password, !password.isEmpty else { return nil }
        passwordVisible = true
        fetchedPassword = password
        passwordExpiresUptime = nowUptime + Self.ttlSeconds
        return password
    }

    mutating func showDraftPassword(nowUptime: TimeInterval = ProcessInfo.processInfo.systemUptime) {
        passwordVisible = true
        passwordExpiresUptime = nowUptime + Self.ttlSeconds
    }

    mutating func hidePassword() {
        passwordPendingGen &+= 1
        passwordPending = false
        passwordVisible = false
        fetchedPassword = nil
        passwordExpiresUptime = nil
    }

    mutating func closeQr() {
        qrPendingGen &+= 1
        qrPending = false
        qrPayload = nil
        qrOpen = false
        qrExpiresUptime = nil
    }

    /// Cancels any in-flight QR fetch and closes an active QR code when local SSID/password edits occur,
    /// without touching the user's unsaved password draft or password expiry.
    mutating func noteCredentialDraftEdited() {
        closeQr()
    }

    /// Invalidates both QR and revealed password (plus any in-flight `show` callbacks) if the hotspot
    /// SSID, AP start count, or credential generation changed externally.
    @discardableResult
    mutating func noteExternalStatusChange(name: String, apStarts: Int, credGen: Int? = nil) -> Bool {
        let fp = Self.fingerprint(name: name, apStarts: apStarts, credGen: credGen)
        let changed = !lastCredentialFingerprint.isEmpty && fp != lastCredentialFingerprint
        lastCredentialFingerprint = fp
        let hasSensitiveState = qrOpen || qrPending || passwordVisible || passwordPending || fetchedPassword != nil
        guard changed && hasSensitiveState else { return false }
        clearSensitiveDisplay()
        return true
    }

    /// Clears both QR and revealed password display and invalidates all in-flight `show` callbacks,
    /// without touching unsaved user text field drafts.
    mutating func clearSensitiveDisplay() {
        closeQr()
        hidePassword()
    }

    @discardableResult
    mutating func expireIfNeeded(nowUptime: TimeInterval = ProcessInfo.processInfo.systemUptime) -> Bool {
        var expired = false
        if let qrExp = qrExpiresUptime, nowUptime >= qrExp {
            closeQr()
            expired = true
        }
        if let pwExp = passwordExpiresUptime, nowUptime >= pwExp {
            hidePassword()
            expired = true
        }
        return expired
    }
}

// MARK: - Wire Status Model

struct OPDHotspotStatus: Equatable {
    var on = false, keep = false, joined = false
    var state = "off", ended = "none", name = ""
    var idle = 10, clients = 0, most = 0, mhz = 0
    var apStarts = 0
    var credGen: Int? = nil
    var chan = 0
    var chanBad = false
    var uplink = "auto"
    var uplinks: [String] = []
    var ipv6 = true
    var ipv6Prefix: String? = nil
    var tunnel = false
    var tunnelState = "off"
    var tunnelIf: String? = nil
    var supportsTravelRouter = false

    init() {}

    init(_ a: [String: String]) {
        func number(_ key: String) -> Int { Int(a[key] ?? "") ?? 0 }
        on = number("on") == 1
        keep = number("keep") == 1
        joined = number("joined") == 1
        state = a["state"] ?? "off"
        ended = a["ended"] ?? "none"
        name = OPDHotspotHex.decode(a["name"] ?? "")
        idle = number("idle")
        clients = number("clients")
        most = number("most")
        mhz = number("mhz")
        apStarts = number("starts")
        if let rawCred = a["cred"], let parsedCred = Int(rawCred) {
            credGen = parsedCred
        } else {
            credGen = nil
        }

        supportsTravelRouter = (a["chan"] != nil)
        chan = number("chan")
        chanBad = number("chanbad") == 1
        if let u = a["uplink"], !u.isEmpty {
            uplink = u
        } else {
            uplink = "auto"
        }
        if let raw = a["uplinks"], !raw.isEmpty, raw != "none" {
            uplinks = raw.split(separator: ",").map(String.init).filter { !$0.isEmpty }
        } else {
            uplinks = []
        }
        if let v6 = a["ipv6"] {
            ipv6 = (Int(v6) ?? 0) == 1
        } else {
            ipv6 = true
        }
        if let pfx = a["ipv6pfx"], !pfx.isEmpty, pfx != "none" {
            ipv6Prefix = pfx
        } else {
            ipv6Prefix = nil
        }
        tunnel = number("tunnel") == 1
        if let ts = a["tunstate"], !ts.isEmpty {
            tunnelState = ts
        } else {
            tunnelState = "off"
        }
        if let tif = a["tunif"], !tif.isEmpty, tif != "none" {
            tunnelIf = tif
        } else {
            tunnelIf = nil
        }
    }

    /// What it does, or why it does not, in one sentence. The words are those of ../opd-hotspot/hotspot-core.h.
    var sentence: String {
        switch state {
        case "starting": return OPDL10n.s(en: "Turning on…", zh: "正在打开……")
        case "stopping": return OPDL10n.s(en: "Turning off…", zh: "正在关闭……")
        case "no-wifi": return OPDL10n.s(en: "Wi-Fi is off, so the hotspot cannot work. It resumes automatically when Wi-Fi is turned on.", zh: "Wi-Fi 已关闭，热点用不了。打开 Wi-Fi 后热点会自动恢复。")
        case "not-ready": return OPDL10n.s(en: "Wi-Fi is not ready yet. The hotspot turns on automatically once it is.", zh: "Wi-Fi 还没有准备好，准备好后热点会自动打开。")
        case "bad-channel": return OPDL10n.s(en: "The Wi-Fi network the tablet is connected to uses a radar channel (or another channel the hotspot cannot use), so the hotspot cannot turn on. Switch to another network or disconnect, and it turns on automatically.", zh: "平板连接的 Wi-Fi 在雷达信道（或热点不能用的信道）上，热点开不了。换一个 Wi-Fi，或断开它，热点会自动打开。")
        case "no-uplink": return OPDL10n.s(en: "Waiting for the selected network.", zh: "等待所选网络连上。")
        case "up":
            let band = OPDHotspotChannel.shortDescription(forMhz: mhz)
            let base = OPDL10n.s(en: "On (\(band)), \(clients) device(s) connected, up to \(most).", zh: "已打开（\(band)），已连接 \(clients) 台设备，最多 \(most) 台。")
            if joined || (supportsTravelRouter && (tunnel || !uplinks.isEmpty)) {
                return base
            }
            return base + OPDL10n.s(en: " The tablet is not connected to Wi-Fi; without another network, these devices have no internet access.", zh: "平板没有连接 Wi-Fi，如果也没有别的网络，这些设备上不了网。")
        default: break
        }
        switch ended {
        case "idle": return OPDL10n.s(en: "No device was connected for a long time, so the hotspot turned off automatically.", zh: "很久没有设备连接，热点已自动关闭。")
        case "kernel": return OPDL10n.s(en: "This system version does not support the hotspot. Please update the system first.", zh: "当前系统版本不支持热点，请先更新系统。")
        case "share": return OPDL10n.s(en: "The hotspot did not turn on: macOS Internet Sharing failed to start. Try again; if it still fails, restart the tablet.", zh: "热点没有打开：macOS 的网络共享启动失败。请再试一次，还不行就重启平板。")
        case "bridge": return OPDL10n.s(en: "The hotspot did not turn on: it could not join macOS Internet Sharing. Please try again.", zh: "热点没有打开：没能接入 macOS 的网络共享。请再试一次。")
        case "refused": return OPDL10n.s(en: "The hotspot did not turn on: the Wi-Fi chip refused. Try again later; if it still fails, restart the tablet.", zh: "热点没有打开：Wi-Fi 芯片拒绝了。请稍后再试，还不行就重启平板。")
        case "restarts": return OPDL10n.s(en: "The Wi-Fi chip kept restarting, so the hotspot was turned off. You can turn it on again later.", zh: "Wi-Fi 芯片连续重启，热点已关闭。可以稍后再打开。")
        case "stuck": return OPDL10n.s(en: "The Wi-Fi chip has not released the previous hotspot yet. Restart the tablet, then turn it on again.", zh: "Wi-Fi 芯片还没有放开上一次的热点。重启平板后再打开。")
        case "interface": return OPDL10n.s(en: "The hotspot did not turn on: macOS did not create its network interface. Restart the tablet and try again.", zh: "热点没有打开：系统没有建好热点的网络接口。请重启平板后再试。")
        case "outside": return OPDL10n.s(en: "Another program turned off the hotspot.", zh: "热点被其他程序关闭了。")
        default: return OPDL10n.s(en: "When on, other devices can go online through the tablet.", zh: "打开后，其他设备可以通过平板上网。")
        }
    }

    var tunnelSentence: String {
        switch tunnelState {
        case "active":
            if let tunnelIf {
                return OPDL10n.s(en: "Active via \(tunnelIf).", zh: "已走隧道（\(tunnelIf)）。")
            }
            return OPDL10n.s(en: "Active.", zh: "已走隧道。")
        case "waiting":
            return OPDL10n.s(en: "Waiting for tunnel; direct access paused.", zh: "等待隧道连接，已暂停直连。")
        case "error":
            if tunnel {
                return OPDL10n.s(en: "Rules failed; direct access paused, retrying.", zh: "规则未生效，已暂停直连，正在重试。")
            }
            return OPDL10n.s(en: "Firewall cleanup failed; retrying.", zh: "防火墙规则清理失败，正在重试。")
        case "unavailable":
            return OPDL10n.s(en: "System firewall unavailable.", zh: "系统防火墙不可用。")
        case "off":
            return OPDL10n.s(en: "Off", zh: "已关闭")
        default:
            return OPDL10n.s(en: "Off", zh: "已关闭")
        }
    }

    /// Compact summary shown on the collapsed "Advanced Network" disclosure header when any non-default option is active.
    var advancedSummary: String? {
        var parts: [String] = []
        if chan != 0 {
            parts.append(OPDHotspotChannel.shortDescription(forMhz: chan))
        }
        if !tunnel && uplink != "auto" {
            parts.append(uplink)
        }
        if !ipv6 {
            parts.append(OPDL10n.s(en: "IPv4 only", zh: "仅 IPv4"))
        }
        if tunnel {
            parts.append(OPDL10n.s(en: "Tunnel", zh: "虚拟隧道"))
        }
        return parts.isEmpty ? nil : parts.joined(separator: " · ")
    }

    /// Whether an advanced-network warning or failure needs visibility even while the disclosure group is collapsed.
    var hasCollapsedAdvancedAlert: Bool {
        chanBad || tunnelState == "error" || (tunnel && ["waiting", "unavailable"].contains(tunnelState))
    }

    /// Compact menu bar badge text where a full sentence has no room.
    func menuBarHint(trouble: String?) -> String? {
        if state == "up" {
            if tunnelState == "error" {
                return OPDL10n.s(en: "Error, see Performance & Hardware", zh: "出错，见「性能与硬件」")
            }
            if tunnel && tunnelState == "active" {
                return OPDL10n.s(en: "\(clients) device(s) · Tunnel", zh: "\(clients) 台 · 隧道")
            }
            return OPDL10n.s(en: "\(clients) device(s)", zh: "\(clients) 台")
        }
        if trouble != nil || !["none", "idle"].contains(ended) || tunnelState == "error" {
            return OPDL10n.s(en: "Error, see Performance & Hardware", zh: "出错，见「性能与硬件」")
        }
        if state == "no-uplink" {
            return OPDL10n.s(en: "Waiting for network", zh: "等待网络来源")
        }
        return ["no-wifi", "not-ready", "bad-channel"].contains(state)
            ? OPDL10n.s(en: "Waiting for Wi-Fi", zh: "等待 Wi-Fi")
            : nil
    }

    static func errorSentence(_ error: String?) -> String {
        switch error {
        case "missing": return OPDL10n.s(en: "The hotspot service is not installed.", zh: "热点服务没有安装。")
        case "silent": return OPDL10n.s(en: "The hotspot service did not answer. Please try again later.", zh: "热点服务没有回答，请稍后再试。")
        case "rights": return OPDL10n.s(en: "Only administrators can use the hotspot settings.", zh: "只有管理员可以使用热点设置。")
        case "name": return OPDL10n.s(en: "Invalid hotspot name.", zh: "热点名称无效。")
        case "pass": return OPDL10n.s(en: "Invalid hotspot password.", zh: "热点密码无效。")
        case "keep": return OPDL10n.s(en: "Invalid auto-resume setting.", zh: "重启恢复设置无效。")
        case "idle": return OPDL10n.s(en: "Invalid auto-off timeout.", zh: "自动关闭时间设置无效。")
        case "chan": return OPDL10n.s(en: "Invalid hotspot channel selection.", zh: "热点信道设置无效。")
        case "uplink": return OPDL10n.s(en: "Invalid shared network source.", zh: "共享网络来源设置无效。")
        case "ipv6": return OPDL10n.s(en: "Invalid IPv6 setting.", zh: "IPv6 设置无效。")
        case "tunnel": return OPDL10n.s(en: "Invalid shared tunnel setting.", zh: "共享虚拟隧道设置无效。")
        case "leaving": return OPDL10n.s(en: "The hotspot service is restarting. Try again in a few seconds.", zh: "热点服务正在重新启动，请过几秒再打开。")
        default: return OPDL10n.s(en: "The hotspot service does not know this request; it may be an older version.", zh: "热点服务不认识这个请求，它可能是旧版本。")
        }
    }
}
