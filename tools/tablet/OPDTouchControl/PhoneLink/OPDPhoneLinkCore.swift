// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure value types, protocol contract, 8-byte BLE fragment codec/reassembler,
// dual-channel power-saving state machine, in-memory notification ring buffer,
// and daemon IPC models for OPDLink v1 (zero UI/system dependencies).

import Foundation

public enum OPDLinkConstants {
    public static let protocolVersion: UInt8 = 1
    public static let serviceUUID = "8A3E0001-4F9C-4E12-9B31-0D2515000001"
    public static let telemetryCharUUID = "8A3E0002-4F9C-4E12-9B31-0D2515000001"
    public static let controlCharUUID = "8A3E0003-4F9C-4E12-9B31-0D2515000001"
    public static let eventStreamCharUUID = "8A3E0004-4F9C-4E12-9B31-0D2515000001"
    public static let bonjourServiceType = "_opdlink._tcp"
    public static let daemonSocketPath = "/var/run/opd-linkd.sock"
    public static let daemonSupportDir = "/Library/Application Support/org.unixnu.OPDLink"
    public static let trustedClientBundleID = "org.unixnu.OPDTouchControl"
    public static let expectedTeamID = "NCZGHKR266"
    public static let defaultLocalPort: UInt16 = 18615
    public static let maxNotificationRingCount = 50
    public static let defaultClipboardClearSeconds: TimeInterval = 30.0
    public static let defaultOtpSuggestionTTL: TimeInterval = 60.0
    public static let shortcutRateLimitPerMinute = 10
    public static let fragmentHeaderSize = 8
    public static let maxFragmentCount: UInt8 = 32
    public static let defaultNetIdleTimeoutSec = 600
}

// MARK: - Wire Message Types (docs/38 §3.2)

public enum OPDLinkMsgType: UInt8, Codable, Equatable, Sendable {
    case hello = 0x01
    case ctrlReq = 0x02
    case ctrlRsp = 0x03
    case otp = 0x10
    case notif = 0x11
    case notifDismiss = 0x12
    case clipboard = 0x13
}

// MARK: - BLE 8-Byte Fragmentation Codec & Reassembler

public struct OPDBleFragmentHeader: Equatable, Sendable {
    public let version: UInt8
    public let msgType: OPDLinkMsgType
    public let msgId: UInt16
    public let fragIdx: UInt8
    public let fragCnt: UInt8
    public let fragLen: UInt16

    public init(version: UInt8 = OPDLinkConstants.protocolVersion,
                msgType: OPDLinkMsgType,
                msgId: UInt16,
                fragIdx: UInt8,
                fragCnt: UInt8,
                fragLen: UInt16) {
        self.version = version
        self.msgType = msgType
        self.msgId = msgId
        self.fragIdx = fragIdx
        self.fragCnt = fragCnt
        self.fragLen = fragLen
    }

    public func serialize() -> Data {
        var out = Data(capacity: OPDLinkConstants.fragmentHeaderSize)
        out.append(version)
        out.append(msgType.rawValue)
        out.append(UInt8(msgId & 0xFF))
        out.append(UInt8((msgId >> 8) & 0xFF))
        out.append(fragIdx)
        out.append(fragCnt)
        out.append(UInt8(fragLen & 0xFF))
        out.append(UInt8((fragLen >> 8) & 0xFF))
        return out
    }

    public static func parse(_ data: Data) -> OPDBleFragmentHeader? {
        guard data.count >= OPDLinkConstants.fragmentHeaderSize else { return nil }
        let ver = data[data.startIndex]
        guard ver == OPDLinkConstants.protocolVersion else { return nil }
        guard let mt = OPDLinkMsgType(rawValue: data[data.startIndex + 1]) else { return nil }
        let mid = UInt16(data[data.startIndex + 2]) | (UInt16(data[data.startIndex + 3]) << 8)
        let fidx = data[data.startIndex + 4]
        let fcnt = data[data.startIndex + 5]
        let flen = UInt16(data[data.startIndex + 6]) | (UInt16(data[data.startIndex + 7]) << 8)
        guard fcnt >= 1 && fcnt <= OPDLinkConstants.maxFragmentCount else { return nil }
        guard fidx < fcnt else { return nil }
        guard Int(flen) == data.count - OPDLinkConstants.fragmentHeaderSize else { return nil }
        return OPDBleFragmentHeader(version: ver, msgType: mt, msgId: mid, fragIdx: fidx, fragCnt: fcnt, fragLen: flen)
    }
}

public enum OPDBleFragmentError: Error, Equatable {
    case payloadTooLarge
    case invalidMTU
}

public enum OPDBleFragmentCodec {
    public static func encode(msgType: OPDLinkMsgType,
                              msgId: UInt16,
                              payload: Data,
                              maxPacketSize: Int = 244) throws -> [Data] {
        guard maxPacketSize > OPDLinkConstants.fragmentHeaderSize else {
            throw OPDBleFragmentError.invalidMTU
        }
        let maxSlice = maxPacketSize - OPDLinkConstants.fragmentHeaderSize
        let total = payload.count
        let fragCount = max(1, (total + maxSlice - 1) / maxSlice)
        guard fragCount <= Int(OPDLinkConstants.maxFragmentCount) else {
            throw OPDBleFragmentError.payloadTooLarge
        }

        var packets: [Data] = []
        packets.reserveCapacity(fragCount)
        for idx in 0..<fragCount {
            let start = idx * maxSlice
            let end = min(total, start + maxSlice)
            let slice = start < end ? payload.subdata(in: start..<end) : Data()
            let hdr = OPDBleFragmentHeader(
                msgType: msgType,
                msgId: msgId,
                fragIdx: UInt8(idx),
                fragCnt: UInt8(fragCount),
                fragLen: UInt16(slice.count)
            )
            var pkt = hdr.serialize()
            pkt.append(slice)
            packets.append(pkt)
        }
        return packets
    }
}

public struct OPDBleAssembledMessage: Equatable, Sendable {
    public let msgType: OPDLinkMsgType
    public let msgId: UInt16
    public let payload: Data
}

public final class OPDBleFragmentReassembler {
    private struct Slot {
        let msgType: OPDLinkMsgType
        let fragCnt: Int
        var received: [Int: Data]
        var createdAt: TimeInterval
    }

    private var slots: [UInt16: Slot] = [:]
    private let maxActiveSlots: Int
    private let staleTTL: TimeInterval

    public private(set) var droppedInvalidCount: Int = 0
    public private(set) var expiredSlotCount: Int = 0

    public init(maxActiveSlots: Int = 16, staleTTL: TimeInterval = 10.0) {
        self.maxActiveSlots = max(1, maxActiveSlots)
        self.staleTTL = staleTTL
    }

    public func ingest(_ packet: Data, now: TimeInterval = Date().timeIntervalSince1970) -> OPDBleAssembledMessage? {
        pruneStale(now: now)
        guard let hdr = OPDBleFragmentHeader.parse(packet) else {
            droppedInvalidCount += 1
            return nil
        }
        let slice = packet.subdata(in: OPDLinkConstants.fragmentHeaderSize..<packet.count)

        if hdr.fragCnt == 1 {
            slots.removeValue(forKey: hdr.msgId)
            return OPDBleAssembledMessage(msgType: hdr.msgType, msgId: hdr.msgId, payload: slice)
        }

        if var existing = slots[hdr.msgId] {
            if existing.msgType != hdr.msgType || existing.fragCnt != Int(hdr.fragCnt) {
                droppedInvalidCount += 1
                slots.removeValue(forKey: hdr.msgId)
                return nil
            }
            existing.received[Int(hdr.fragIdx)] = slice
            slots[hdr.msgId] = existing
            if existing.received.count == existing.fragCnt {
                var full = Data()
                for i in 0..<existing.fragCnt {
                    guard let part = existing.received[i] else {
                        droppedInvalidCount += 1
                        slots.removeValue(forKey: hdr.msgId)
                        return nil
                    }
                    full.append(part)
                }
                slots.removeValue(forKey: hdr.msgId)
                return OPDBleAssembledMessage(msgType: existing.msgType, msgId: hdr.msgId, payload: full)
            }
            return nil
        } else {
            if slots.count >= maxActiveSlots {
                if let oldest = slots.min(by: { $0.value.createdAt < $1.value.createdAt })?.key {
                    slots.removeValue(forKey: oldest)
                    expiredSlotCount += 1
                }
            }
            slots[hdr.msgId] = Slot(
                msgType: hdr.msgType,
                fragCnt: Int(hdr.fragCnt),
                received: [Int(hdr.fragIdx): slice],
                createdAt: now
            )
            return nil
        }
    }

    public func pruneStale(now: TimeInterval) {
        let expiredKeys = slots.compactMap { (k, v) -> UInt16? in
            (now - v.createdAt) > staleTTL ? k : nil
        }
        for k in expiredKeys {
            slots.removeValue(forKey: k)
            expiredSlotCount += 1
        }
    }

    public func reset() {
        slots.removeAll()
    }

    public var activeSlotCount: Int { slots.count }
}

// MARK: - Device, Telemetry & Protocol Payloads

public enum OPDPhonePlatform: String, Codable, Equatable, Sendable {
    case iphoneNative = "iphone_native"
    case iphoneShortcut = "iphone_shortcut"
    case android = "android"

    public var displayName: String {
        switch self {
        case .iphoneNative: return "iPhone (原生互通)"
        case .iphoneShortcut: return "iPhone (快捷指令)"
        case .android: return "Android"
        }
    }
}

public enum OPDPhoneNetType: String, Codable, Equatable, Sendable {
    case none = "none"
    case cellular4G = "4G"
    case cellular5G = "5G"
    case wifi = "wifi"

    public var badgeText: String {
        switch self {
        case .none: return "无网络"
        case .cellular4G: return "4G"
        case .cellular5G: return "5G"
        case .wifi: return "Wi-Fi"
        }
    }
}

public enum OPDHotspotMode: String, Codable, Equatable, Sendable {
    case off = "off"
    case localProxy = "local_proxy"
    case nativeL3 = "native_l3"
}

public struct OPDPhoneCapabilities: OptionSet, Codable, Equatable, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let bleTelemetry    = OPDPhoneCapabilities(rawValue: 1 << 0)
    public static let localOnlyHotspot = OPDPhoneCapabilities(rawValue: 1 << 1)
    public static let nativeL3Tether  = OPDPhoneCapabilities(rawValue: 1 << 2)
    public static let notifSync       = OPDPhoneCapabilities(rawValue: 1 << 3)
    public static let notifDismiss    = OPDPhoneCapabilities(rawValue: 1 << 4)
    public static let clipboardSync   = OPDPhoneCapabilities(rawValue: 1 << 5)
    public static let localTls        = OPDPhoneCapabilities(rawValue: 1 << 6)
}

public struct OPDPhoneTelemetry: Codable, Equatable, Sendable {
    public var batteryPct: Int
    public var charging: Bool
    public var netType: OPDPhoneNetType
    public var signalBars: Int // 0..4
    public var hotspotMode: OPDHotspotMode
    public var capabilities: UInt32

    public init(batteryPct: Int = -1,
                charging: Bool = false,
                netType: OPDPhoneNetType = .none,
                signalBars: Int = 0,
                hotspotMode: OPDHotspotMode = .off,
                capabilities: UInt32 = 0) {
        self.batteryPct = batteryPct
        self.charging = charging
        self.netType = netType
        self.signalBars = min(max(signalBars, 0), 4)
        self.hotspotMode = hotspotMode
        self.capabilities = capabilities
    }

    public var capabilitySet: OPDPhoneCapabilities { OPDPhoneCapabilities(rawValue: capabilities) }

    /// Compact 8-byte binary encoding for BLE TELEMETRY characteristic (zero JSON overhead).
    /// [0]=ver(1) [1]=batteryPct(0..100 or 0xFF) [2]=flags(bit0=chg, bits1..3=netType, bits4..6=signalBars)
    /// [3]=hotspotMode(0=off,1=local_proxy,2=native_l3) [4..7]=capabilities u32 LE
    public func encodeBinary() -> Data {
        var d = Data(capacity: 8)
        d.append(OPDLinkConstants.protocolVersion)
        let bat: UInt8 = (batteryPct >= 0 && batteryPct <= 100) ? UInt8(batteryPct) : 0xFF
        d.append(bat)
        let netCode: UInt8
        switch netType {
        case .none: netCode = 0
        case .cellular4G: netCode = 1
        case .cellular5G: netCode = 2
        case .wifi: netCode = 3
        }
        let flags: UInt8 = (charging ? 1 : 0) | ((netCode & 0x7) << 1) | ((UInt8(min(max(signalBars, 0), 4)) & 0x7) << 4)
        d.append(flags)
        let hsCode: UInt8
        switch hotspotMode {
        case .off: hsCode = 0
        case .localProxy: hsCode = 1
        case .nativeL3: hsCode = 2
        }
        d.append(hsCode)
        d.append(UInt8(capabilities & 0xFF))
        d.append(UInt8((capabilities >> 8) & 0xFF))
        d.append(UInt8((capabilities >> 16) & 0xFF))
        d.append(UInt8((capabilities >> 24) & 0xFF))
        return d
    }

    public static func decodeBinaryOrJSON(_ data: Data) -> OPDPhoneTelemetry? {
        if data.count == 8 && data[data.startIndex] == OPDLinkConstants.protocolVersion {
            let b = data[data.startIndex + 1]
            let flags = data[data.startIndex + 2]
            let hs = data[data.startIndex + 3]
            let cap = UInt32(data[data.startIndex + 4])
                | (UInt32(data[data.startIndex + 5]) << 8)
                | (UInt32(data[data.startIndex + 6]) << 16)
                | (UInt32(data[data.startIndex + 7]) << 24)
            let net: OPDPhoneNetType
            switch (flags >> 1) & 0x7 {
            case 1: net = .cellular4G
            case 2: net = .cellular5G
            case 3: net = .wifi
            default: net = .none
            }
            let mode: OPDHotspotMode
            switch hs {
            case 1: mode = .localProxy
            case 2: mode = .nativeL3
            default: mode = .off
            }
            return OPDPhoneTelemetry(
                batteryPct: b <= 100 ? Int(b) : -1,
                charging: (flags & 1) != 0,
                netType: net,
                signalBars: min(Int((flags >> 4) & 0x7), 4),
                hotspotMode: mode,
                capabilities: cap
            )
        }
        return try? JSONDecoder().decode(OPDPhoneTelemetry.self, from: data)
    }
}

public struct OPDPairedPhoneDevice: Codable, Equatable, Identifiable, Sendable {
    public var id: String
    public var name: String
    public var platform: OPDPhonePlatform
    public var blePeripheralUUID: String?
    public var peerPublicKeyB64: String?
    public var sasCode: String?
    public var pairedAt: TimeInterval
    public var preferNativeL3: Bool
    public var autoTetherOnOffline: Bool
    public var allowClipboardSync: Bool
    public var allowUtunTunnel: Bool
    public var packageDenylist: [String]

    public init(id: String,
                name: String,
                platform: OPDPhonePlatform,
                blePeripheralUUID: String? = nil,
                peerPublicKeyB64: String? = nil,
                sasCode: String? = nil,
                pairedAt: TimeInterval = Date().timeIntervalSince1970,
                preferNativeL3: Bool = true,
                autoTetherOnOffline: Bool = false,
                allowClipboardSync: Bool = true,
                allowUtunTunnel: Bool = false,
                packageDenylist: [String] = []) {
        self.id = id
        self.name = name
        self.platform = platform
        self.blePeripheralUUID = blePeripheralUUID
        self.peerPublicKeyB64 = peerPublicKeyB64
        self.sasCode = sasCode
        self.pairedAt = pairedAt
        self.preferNativeL3 = preferNativeL3
        self.autoTetherOnOffline = autoTetherOnOffline
        self.allowClipboardSync = allowClipboardSync
        self.allowUtunTunnel = allowUtunTunnel
        self.packageDenylist = packageDenylist
    }
}

// MARK: - Control & Event Payloads (docs/38 §3.2)

public struct OPDCtrlEnvelope: Codable, Equatable, Sendable {
    public var cmd: String
    public var prefer: String?
    public var idle_timeout_s: Int?
    public var reason: String?
    public var key: String?
    public var mode: String?
    public var ssid: String?
    public var psk: String?
    public var gw: String?
    public var socks_port: Int?
    public var http_port: Int?
    public var tls_port: Int?
    public var ok: Bool?
    public var error: String?

    public init(cmd: String,
                prefer: String? = nil,
                idle_timeout_s: Int? = nil,
                reason: String? = nil,
                key: String? = nil,
                mode: String? = nil,
                ssid: String? = nil,
                psk: String? = nil,
                gw: String? = nil,
                socks_port: Int? = nil,
                http_port: Int? = nil,
                tls_port: Int? = nil,
                ok: Bool? = nil,
                error: String? = nil) {
        self.cmd = cmd
        self.prefer = prefer
        self.idle_timeout_s = idle_timeout_s
        self.reason = reason
        self.key = key
        self.mode = mode
        self.ssid = ssid
        self.psk = psk
        self.gw = gw
        self.socks_port = socks_port
        self.http_port = http_port
        self.tls_port = tls_port
        self.ok = ok
        self.error = error
    }

    public static func startNet(prefer: String = "auto", idleTimeoutSec: Int = OPDLinkConstants.defaultNetIdleTimeoutSec) -> OPDCtrlEnvelope {
        OPDCtrlEnvelope(cmd: "CMD_START_NET", prefer: prefer, idle_timeout_s: idleTimeoutSec)
    }

    public static func stopNet(reason: OPDStopNetReason) -> OPDCtrlEnvelope {
        OPDCtrlEnvelope(cmd: "CMD_STOP_NET", reason: reason.rawValue)
    }

    public static func dismissNotif(key: String) -> OPDCtrlEnvelope {
        OPDCtrlEnvelope(cmd: "CMD_DISMISS_NOTIF", key: key)
    }
}

public enum OPDStopNetReason: String, Codable, Equatable, Sendable {
    case user = "user"
    case sleep = "sleep"
    case wifiRestored = "wifi_restored"
    case idle = "idle"
}

public struct OPDNetReadyConfig: Codable, Equatable, Sendable {
    public var mode: OPDHotspotMode
    public var ssid: String
    public var psk: String
    public var gw: String
    public var socksPort: Int
    public var httpPort: Int
    public var tlsPort: Int

    public init(mode: OPDHotspotMode,
                ssid: String,
                psk: String,
                gw: String,
                socksPort: Int,
                httpPort: Int,
                tlsPort: Int) {
        self.mode = mode
        self.ssid = ssid
        self.psk = psk
        self.gw = gw
        self.socksPort = socksPort
        self.httpPort = httpPort
        self.tlsPort = tlsPort
    }

    public static func from(envelope: OPDCtrlEnvelope) -> OPDNetReadyConfig? {
        guard envelope.cmd == "RSP_NET_READY",
              let modeStr = envelope.mode,
              let mode = OPDHotspotMode(rawValue: modeStr),
              let ssid = envelope.ssid, !ssid.isEmpty,
              let psk = envelope.psk,
              let gw = envelope.gw, !gw.isEmpty else {
            return nil
        }
        return OPDNetReadyConfig(
            mode: mode,
            ssid: ssid,
            psk: psk,
            gw: gw,
            socksPort: envelope.socks_port ?? 10808,
            httpPort: envelope.http_port ?? 10809,
            tlsPort: envelope.tls_port ?? 10810
        )
    }
}

public struct OPDOtpMessage: Codable, Equatable, Identifiable, Sendable {
    public var id: String
    public var code: String
    public var sender: String
    public var app: String
    public var pkg: String
    public var preview: String
    public var ts: TimeInterval
    public var ttl_s: Int

    public init(id: String = UUID().uuidString,
                code: String,
                sender: String,
                app: String = "信息",
                pkg: String = "",
                preview: String = "",
                ts: TimeInterval = Date().timeIntervalSince1970,
                ttl_s: Int = 120) {
        self.id = id
        self.code = code
        self.sender = sender
        self.app = app
        self.pkg = pkg
        self.preview = preview
        self.ts = ts
        self.ttl_s = ttl_s
    }

    public func isExpired(at now: TimeInterval = Date().timeIntervalSince1970) -> Bool {
        now > ts + TimeInterval(max(1, ttl_s))
    }
}

public struct OPDPhoneNotification: Codable, Equatable, Identifiable, Sendable {
    public var id: String { key }
    public var key: String
    public var app: String
    public var pkg: String
    public var title: String
    public var body: String
    public var ts: TimeInterval
    public var sensitive: Bool
    public var has_otp: Bool
    public var extractedCode: String?
    public var deviceId: String?

    public init(key: String = UUID().uuidString,
                app: String,
                pkg: String = "",
                title: String,
                body: String,
                ts: TimeInterval = Date().timeIntervalSince1970,
                sensitive: Bool = false,
                has_otp: Bool = false,
                extractedCode: String? = nil,
                deviceId: String? = nil) {
        self.key = key
        self.app = app
        self.pkg = pkg
        self.title = title
        self.body = body
        self.ts = ts
        self.sensitive = sensitive
        self.has_otp = has_otp
        self.extractedCode = extractedCode
        self.deviceId = deviceId
    }
}

public struct OPDClipboardSyncPayload: Codable, Equatable, Sendable {
    public var text: String
    public var ts: TimeInterval
    public var originDeviceId: String
    public var sha256Prefix: String

    public init(text: String,
                ts: TimeInterval = Date().timeIntervalSince1970,
                originDeviceId: String,
                sha256Prefix: String) {
        self.text = text
        self.ts = ts
        self.originDeviceId = originDeviceId
        self.sha256Prefix = sha256Prefix
    }
}

// MARK: - Dual-Channel Power-Saving State Machine (docs/38 §3.3)

public enum OPDLinkSessionState: String, Codable, Equatable, Sendable {
    case disconnected = "DISCONNECTED"
    case bleIdle = "BLE_IDLE"
    case netStarting = "NET_STARTING"
    case netActive = "NET_ACTIVE"
    case netStopping = "NET_STOPPING"
}

public enum OPDLinkStateEvent: Equatable, Sendable {
    case bleConnected
    case bleDisconnected
    case requestStartNet(prefer: String)
    case netReady(OPDNetReadyConfig)
    case netStartFailed(String)
    case requestStopNet(OPDStopNetReason)
    case netStopped
    case systemWillSleep
    case knownWifiRestored
    case idleTimeout
}

public enum OPDLinkStateAction: Equatable, Sendable {
    case sendBleStartNet(prefer: String, idleTimeoutSec: Int)
    case applyDaemonNetwork(OPDNetReadyConfig)
    case upgradeLocalTls(host: String, port: Int)
    case clearDaemonNetworkAndRestoreWifi
    case sendBleStopNet(OPDStopNetReason)
    case closeLocalTls
}

public struct OPDLinkStateMachine: Equatable, Sendable {
    public private(set) var state: OPDLinkSessionState = .disconnected
    public private(set) var activeNetConfig: OPDNetReadyConfig? = nil
    public private(set) var lastError: String? = nil

    public init(initialState: OPDLinkSessionState = .disconnected) {
        self.state = initialState
    }

    @discardableResult
    public mutating func handle(_ event: OPDLinkStateEvent) -> [OPDLinkStateAction] {
        switch (state, event) {
        case (.disconnected, .bleConnected):
            state = .bleIdle
            lastError = nil
            return []

        case (.bleIdle, .bleDisconnected):
            state = .disconnected
            return []

        case (.bleIdle, .requestStartNet(let prefer)):
            state = .netStarting
            lastError = nil
            return [.sendBleStartNet(prefer: prefer, idleTimeoutSec: OPDLinkConstants.defaultNetIdleTimeoutSec)]

        case (.netStarting, .netReady(let cfg)):
            state = .netActive
            activeNetConfig = cfg
            var acts: [OPDLinkStateAction] = [.applyDaemonNetwork(cfg)]
            if cfg.tlsPort > 0 {
                acts.append(.upgradeLocalTls(host: cfg.gw, port: cfg.tlsPort))
            }
            return acts

        case (.netStarting, .netStartFailed(let reason)):
            state = .bleIdle
            activeNetConfig = nil
            lastError = reason
            return [.clearDaemonNetworkAndRestoreWifi]

        case (.netStarting, .bleDisconnected):
            state = .disconnected
            activeNetConfig = nil
            return [.clearDaemonNetworkAndRestoreWifi]

        case (.netStarting, .requestStopNet(let reason)):
            state = .netStopping
            activeNetConfig = nil
            return [.clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(reason)]

        case (.netStarting, .systemWillSleep):
            state = .netStopping
            activeNetConfig = nil
            return [.clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.sleep)]

        case (.netActive, .requestStopNet(let reason)):
            state = .netStopping
            activeNetConfig = nil
            return [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(reason)]

        case (.netActive, .systemWillSleep):
            state = .netStopping
            activeNetConfig = nil
            return [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.sleep)]

        case (.netActive, .knownWifiRestored):
            state = .netStopping
            activeNetConfig = nil
            return [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.wifiRestored)]

        case (.netActive, .idleTimeout):
            state = .netStopping
            activeNetConfig = nil
            return [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.idle)]

        case (.netActive, .bleDisconnected):
            // Fail-safe: immediately tear down proxy/utun and restore Wi-Fi when BLE link drops unexpectedly
            state = .disconnected
            activeNetConfig = nil
            return [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi]

        case (.netStopping, .netStopped):
            state = .bleIdle
            return []

        case (.netStopping, .bleDisconnected):
            state = .disconnected
            return []

        default:
            return []
        }
    }
}

// MARK: - In-Memory Notification Ring Buffer (Zero Disk Persistence)

public struct OPDNotificationRingBuffer: Equatable, Sendable {
    public let capacity: Int
    public private(set) var items: [OPDPhoneNotification] = []

    public init(capacity: Int = OPDLinkConstants.maxNotificationRingCount) {
        self.capacity = max(1, capacity)
    }

    public mutating func push(_ notif: OPDPhoneNotification) {
        items.removeAll { $0.key == notif.key }
        items.insert(notif, at: 0)
        if items.count > capacity {
            items.removeLast(items.count - capacity)
        }
    }

    @discardableResult
    public mutating func dismiss(key: String) -> OPDPhoneNotification? {
        guard let idx = items.firstIndex(where: { $0.key == key }) else { return nil }
        return items.remove(at: idx)
    }

    public mutating func clearAll() {
        items.removeAll()
    }
}

// MARK: - Sliding-Window Rate Limiter (10 req/min for iPhone Shortcuts)

public struct OPDTokenBucketRateLimiter: Sendable {
    public let maxRequests: Int
    public let windowSeconds: TimeInterval
    private var timestamps: [TimeInterval] = []

    public init(maxRequests: Int = OPDLinkConstants.shortcutRateLimitPerMinute,
                windowSeconds: TimeInterval = 60.0) {
        self.maxRequests = max(1, maxRequests)
        self.windowSeconds = max(1.0, windowSeconds)
    }

    public mutating func allow(at now: TimeInterval = Date().timeIntervalSince1970) -> Bool {
        let cutoff = now - windowSeconds
        timestamps.removeAll { $0 <= cutoff }
        if timestamps.count >= maxRequests {
            return false
        }
        timestamps.append(now)
        return true
    }

    public var currentWindowCount: Int { timestamps.count }
}

// MARK: - Daemon IPC Shared Contract (OPDTouchControl <-> opd-linkd)

public struct OPDLinkDaemonStatus: Codable, Equatable, Sendable {
    public var daemonRunning: Bool
    public var proxyActive: Bool
    public var utunActive: Bool
    public var utunInterface: String?
    public var activeHotspotSSID: String?
    public var savedWifiSSID: String?
    public var proxyHost: String?
    public var httpPort: Int?
    public var socksPort: Int?
    public var activeClients: Int
    public var watchdogRecoveries: Int

    public init(daemonRunning: Bool = false,
                proxyActive: Bool = false,
                utunActive: Bool = false,
                utunInterface: String? = nil,
                activeHotspotSSID: String? = nil,
                savedWifiSSID: String? = nil,
                proxyHost: String? = nil,
                httpPort: Int? = nil,
                socksPort: Int? = nil,
                activeClients: Int = 0,
                watchdogRecoveries: Int = 0) {
        self.daemonRunning = daemonRunning
        self.proxyActive = proxyActive
        self.utunActive = utunActive
        self.utunInterface = utunInterface
        self.activeHotspotSSID = activeHotspotSSID
        self.savedWifiSSID = savedWifiSSID
        self.proxyHost = proxyHost
        self.httpPort = httpPort
        self.socksPort = socksPort
        self.activeClients = activeClients
        self.watchdogRecoveries = watchdogRecoveries
    }
}

public struct OPDLinkDaemonRequest: Codable, Equatable, Sendable {
    public var cmd: String
    public var ssid: String?
    public var psk: String?
    public var http_host: String?
    public var http_port: Int?
    public var socks_host: String?
    public var socks_port: Int?
    public var socks_addr: String?
    public var gw: String?

    public init(cmd: String,
                ssid: String? = nil,
                psk: String? = nil,
                http_host: String? = nil,
                http_port: Int? = nil,
                socks_host: String? = nil,
                socks_port: Int? = nil,
                socks_addr: String? = nil,
                gw: String? = nil) {
        self.cmd = cmd
        self.ssid = ssid
        self.psk = psk
        self.http_host = http_host
        self.http_port = http_port
        self.socks_host = socks_host
        self.socks_port = socks_port
        self.socks_addr = socks_addr
        self.gw = gw
    }
}

public struct OPDLinkDaemonResponse: Codable, Equatable, Sendable {
    public var ok: Bool
    public var cmd: String
    public var error: String?
    public var detail: String?
    public var status: OPDLinkDaemonStatus?

    public init(ok: Bool,
                cmd: String,
                error: String? = nil,
                detail: String? = nil,
                status: OPDLinkDaemonStatus? = nil) {
        self.ok = ok
        self.cmd = cmd
        self.error = error
        self.detail = detail
        self.status = status
    }
}
