// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-Foundation core for OPDTouchControl "音效设置" (OplusAudioX scene switcher,
// bypass A/B toggle, CoreAudio output routing, and optional read-only Smart PA status).
// Compiled into both OPDTouchControl.app and Gate C host test (tests/audio_settings_core_swift_test.swift).

import Foundation

public enum OPDAudioXConstants {
    public static let ctlBinaryPath = "/usr/local/bin/opd-audiox-ctl"
    public static let statusFilePath = "/tmp/opd-audiox.status"
    public static let controlFilePath = "/tmp/opd-audiox.conf"
    public static let audioxPluginUID = "org.unixnu.opd2515.audiox.speaker"
    public static let audioxPluginName = "OPPO Pad Mini Speakers (OplusAudioX)"
    public static let rawSpeakerUID = "Speaker"
    public static let rawSpeakerName = "OPPO Pad Mini Speakers"
}

public enum OPDAudioXScene: String, CaseIterable, Identifiable, Equatable, Sendable {
    case music
    case movie
    case common
    case game1
    case game2
    case voice

    public var id: String { rawValue }

    public var title: String {
        switch self {
        case .music:  return "音乐模式"
        case .movie:  return "电影模式"
        case .common: return "通用模式"
        case .game1:  return "游戏模式 1"
        case .game2:  return "游戏模式 2"
        case .voice:  return "人声模式"
        }
    }

    public var subtitle: String {
        switch self {
        case .music:  return "Music · 均衡细腻听感"
        case .movie:  return "Movie · 影院空间声场"
        case .common: return "Common · 日常全场景"
        case .game1:  return "Game1 · 空间定位增强"
        case .game2:  return "Game2 · 震撼低频沉浸"
        case .voice:  return "Voice · 清晰对话与播客"
        }
    }

    public var symbol: String {
        switch self {
        case .music:  return "music.note"
        case .movie:  return "film"
        case .common: return "sparkles"
        case .game1:  return "gamecontroller"
        case .game2:  return "gamecontroller.fill"
        case .voice:  return "waveform"
        }
    }

    public init?(wireValue: String) {
        let normalized = wireValue.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.init(rawValue: normalized)
    }
}

public enum OPDAudioXOutputRoute: Equatable {
    case audiox
    case rawSpeaker
    case other(String)
    case unknown

    public var isAudioX: Bool {
        if case .audiox = self { return true }
        return false
    }

    public var isRawSpeaker: Bool {
        if case .rawSpeaker = self { return true }
        return false
    }

    public var displayName: String {
        switch self {
        case .audiox:
            return "OplusAudioX 虚拟扬声器"
        case .rawSpeaker:
            return "原生直通扬声器"
        case .other(let name):
            return name.isEmpty ? "其他输出设备" : name
        case .unknown:
            return "未检测到输出设备"
        }
    }

    public static func classify(uid: String?, name: String?) -> OPDAudioXOutputRoute {
        let cleanUID = (uid ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanName = (name ?? "").trimmingCharacters(in: .whitespacesAndNewlines)

        if cleanUID == OPDAudioXConstants.audioxPluginUID || cleanName == OPDAudioXConstants.audioxPluginName {
            return .audiox
        }
        if cleanUID == OPDAudioXConstants.rawSpeakerUID || cleanName == OPDAudioXConstants.rawSpeakerName {
            return .rawSpeaker
        }
        if !cleanName.isEmpty {
            return .other(cleanName)
        }
        if !cleanUID.isEmpty {
            return .other(cleanUID)
        }
        return .unknown
    }
}

public struct OPDAudioXStatus: Equatable {
    public var alive: Bool = false
    public var version: String = ""
    public var hwDevice: String = ""
    public var ioRunning: Bool = false
    public var scene: OPDAudioXScene? = nil
    public var bypass: Bool = false
    public var volLevel: Int? = nil
    public var equalizer: OPDAudioEQConfig? = nil
    public var eqPreampDB: Double? = nil
    public var eqConfigError: Bool = false
    public var sceneConfigError: Bool? = nil
    public var nativeEQSupported: Bool = false
    public var effectiveVolumeMapping: String? = nil

    public init(
        alive: Bool = false,
        version: String = "",
        hwDevice: String = "",
        ioRunning: Bool = false,
        scene: OPDAudioXScene? = nil,
        bypass: Bool = false,
        volLevel: Int? = nil
    ) {
        self.alive = alive
        self.version = version
        self.hwDevice = hwDevice
        self.ioRunning = ioRunning
        self.scene = scene
        self.bypass = bypass
        self.volLevel = volLevel
    }

    /// Parses key=value lines produced by `opd-audioxd` (`/tmp/opd-audiox.status`) or `opd-audiox-ctl status`.
    /// Returns `nil` when no recognized key=value fields exist (e.g., error message text or empty file).
    public static func parse(_ text: String) -> OPDAudioXStatus? {
        var result = OPDAudioXStatus()
        var recognized = 0
        var eqFields: [String: String] = [:]

        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = String(line[..<eq]).trimmingCharacters(in: .whitespaces)
            let val = String(line[line.index(after: eq)...]).trimmingCharacters(in: .whitespaces)

            if key.hasPrefix("eq_") { eqFields[key] = val }
            switch key {
            case "volume_mapping":
                result.effectiveVolumeMapping = val
            case "alive":
                result.alive = (val == "1" || val.lowercased() == "true")
                recognized += 1
            case "version":
                result.version = val
                recognized += 1
            case "hw_device":
                result.hwDevice = val
                recognized += 1
            case "io_running":
                result.ioRunning = (val == "1" || val.lowercased() == "true")
                recognized += 1
            case "scene":
                result.scene = OPDAudioXScene(wireValue: val)
                recognized += 1
            case "bypass":
                result.bypass = (val == "1" || val.lowercased() == "true" || val.lowercased() == "on")
                recognized += 1
            case "vol_lvl":
                if let lvl = Int(val), lvl >= 1 && lvl <= 5 {
                    result.volLevel = lvl
                } else {
                    result.volLevel = nil
                }
                recognized += 1
            default:
                break
            }
        }
        result.equalizer = OPDAudioEQConfig.fromStatus(eqFields)
        if let preamp = eqFields["eq_preamp_db"].flatMap(Double.init), preamp.isFinite {
            result.eqPreampDB = preamp
        }
        result.eqConfigError = eqFields["eq_config_error"] == "1"
        result.sceneConfigError = eqFields["eq_scene_error"].map { $0 != "0" }
        result.nativeEQSupported = eqFields["eq_native_supported"] == "1"
        return recognized > 0 ? result : nil
    }
}

public enum OPDAudioXControlFile {
    public struct State: Equatable {
        public var scene: OPDAudioXScene?
        public var bypass: Bool

        public init(scene: OPDAudioXScene?, bypass: Bool) {
            self.scene = scene
            self.bypass = bypass
        }
    }

    public static func parse(_ text: String) -> State {
        var scene: OPDAudioXScene? = nil
        var bypass = false
        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = String(line[..<eq]).trimmingCharacters(in: .whitespaces)
            let val = String(line[line.index(after: eq)...]).trimmingCharacters(in: .whitespaces)
            if key == "scene" {
                scene = OPDAudioXScene(wireValue: val)
            } else if key == "bypass" {
                bypass = (Int(val) ?? 0) != 0 || val.lowercased() == "on" || val.lowercased() == "true"
            }
        }
        return State(scene: scene, bypass: bypass)
    }

    public static func serialize(scene: OPDAudioXScene, bypass: Bool) -> String {
        "scene=\(scene.rawValue)\nbypass=\(bypass ? 1 : 0)\n"
    }
}

public enum OPDAudioXAvailability: Equatable {
    case ready
    case daemonStopped
    case notInstalled

    public static func resolve(ctlInstalled: Bool, status: OPDAudioXStatus?) -> OPDAudioXAvailability {
        if let st = status, st.alive {
            return .ready
        }
        if ctlInstalled || status != nil {
            return .daemonStopped
        }
        return .notInstalled
    }

    public var summaryLabel: String {
        switch self {
        case .ready:         return "服务运行中"
        case .daemonStopped: return "服务未运行"
        case .notInstalled:  return "未安装 OPDAudioX"
        }
    }
}

/// Match daemon-reported state, not the desired control file. A successful
/// ctl exit only means the request was written; the backend polls separately.
public struct OPDAudioXControlExpectation: Equatable, Sendable {
    public var scene: OPDAudioXScene?
    public var bypass: Bool?
    public var useAudioX: Bool?

    public init(scene: OPDAudioXScene? = nil, bypass: Bool? = nil, useAudioX: Bool? = nil) {
        self.scene = scene
        self.bypass = bypass
        self.useAudioX = useAudioX
    }

    public func matches(status: OPDAudioXStatus?, route: OPDAudioXOutputRoute) -> Bool {
        if scene != nil || bypass != nil {
            guard let status, status.alive else { return false }
            if let scene, status.scene != scene || (status.sceneConfigError ?? status.eqConfigError) { return false }
            if let bypass, status.bypass != bypass { return false }
        }
        if let useAudioX {
            if useAudioX ? !route.isAudioX : !route.isRawSpeaker { return false }
        }
        return true
    }
}

public enum OPDAudioXCommandBuilder {
    /// Matches `OplusAudioX音效切换.command`: selecting a scene when currently bypassed
    /// automatically turns bypass off before switching scene.
    public static func forSceneSelection(_ scene: OPDAudioXScene, currentBypass: Bool) -> [[String]] {
        var cmds: [[String]] = []
        if currentBypass {
            cmds.append(["bypass", "off"])
        }
        cmds.append(["scene", scene.rawValue])
        return cmds
    }

    public static func forBypass(_ bypass: Bool) -> [[String]] {
        [["bypass", bypass ? "on" : "off"]]
    }

    public static func forOutputRoute(useAudioX: Bool) -> [[String]] {
        [[useAudioX ? "select-audiox" : "select-raw"]]
    }
}

public struct OPDSmartPAKernelStatus: Equatable {
    public var available: Bool
    public var enabled: Bool
    public var rawSummary: String

    public init(available: Bool = false, enabled: Bool = false, rawSummary: String = "") {
        self.available = available
        self.enabled = enabled
        self.rawSummary = rawSummary
    }

    public static func fromSysctl(enableValue: Int32?, statusText: String?) -> OPDSmartPAKernelStatus {
        guard let en = enableValue else {
            return OPDSmartPAKernelStatus(available: false, enabled: false, rawSummary: "")
        }
        let trimmed = (statusText ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        return OPDSmartPAKernelStatus(available: true, enabled: en != 0, rawSummary: trimmed)
    }

    public var modeLabel: String {
        if !available { return "当前内核未暴露" }
        return enabled ? "闭环 Smart PA（SpeakerBoost 7.0）" : "开环直推（默认）"
    }
}

// MARK: - Versioned live equalizer and local user presets
public enum OPDAudioEQProfile: String, Codable, CaseIterable, Identifiable, Sendable {
    case stock, warm, custom, native
    public var id: String { rawValue }
    public var usesVendorDSP: Bool { self == .stock || self == .native }
    public var hasUserGains: Bool { self == .custom || self == .native }
    public var title: String {
        switch self {
        case .stock: return "原厂"
        case .warm: return "暖声"
        case .custom: return "独立 EQ"
        case .native: return "场景＋EQ"
        }
    }
}
public enum OPDAudioVolumeCurve: String, Codable, Sendable {
    case stock, responsive
}
public struct OPDAudioEQConfig: Codable, Equatable, Sendable {
    public static let frequencies = ["31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]
    public static let measuredGains: [Double] = [0, 0, 0, 0, 0, 0, 0, -10, -6, -3]
    public static let warmGains: [Double] = [0.5, 2, 0, -0.5, 1, -3, -5.5, -8.5, -9, -8]
    public static let flatGains = Array(repeating: 0.0, count: 10)
    public var profile: OPDAudioEQProfile
    public var curve: OPDAudioVolumeCurve
    public var gains: [Double]

    public init() {
        self.init(profile: .native, gains: Self.measuredGains)
    }
    public init(profile: OPDAudioEQProfile, curve: OPDAudioVolumeCurve = .responsive,
                gains: [Double] = OPDAudioEQConfig.flatGains) {
        self.profile = profile; self.curve = curve; self.gains = gains
    }
    public static func validGains(_ gains: [Double]) -> Bool {
        gains.count == frequencies.count && gains.allSatisfy { $0.isFinite && (-12...12).contains($0) }
    }
    public var isValid: Bool { Self.validGains(gains) }
    public var displayGains: [Double] {
        switch profile {
        case .stock: return Self.flatGains
        case .warm: return Self.warmGains
        case .custom, .native: return isValid ? gains : Self.flatGains
        }
    }
    // Keep reported state literal for acknowledgements. Normalize only requests.
    public var migrated: Self {
        Self(profile: profile == .warm ? .native : profile, gains: displayGains)
    }
    public func selecting(_ profile: OPDAudioEQProfile) -> Self {
        var next = self
        next.gains = profile == .warm ? Self.warmGains : profile == .stock ? Self.flatGains : displayGains
        next.profile = profile
        return next.migrated
    }
    public func adjusting(band: Int, gain: Double) -> Self? {
        guard (0..<Self.frequencies.count).contains(band), gain.isFinite, (-12...12).contains(gain) else { return nil }
        var next = selecting(migrated.profile == .native ? .native : .custom); next.gains[band] = gain
        return next
    }
    public var command: [String]? {
        guard isValid else { return nil }
        let config = migrated
        var args = ["tuning", config.profile.rawValue, config.curve.rawValue]
        if config.profile.hasUserGains {
            args += config.gains.map { String(format: "%.6g", locale: Locale(identifier: "en_US_POSIX"), $0) }
        }
        return args
    }
    public static func fromStatus(_ fields: [String: String]) -> Self? {
        guard fields["eq_config_version"] == "1",
              let profile = fields["eq_profile"].flatMap(OPDAudioEQProfile.init(rawValue:)),
              let curve = fields["eq_volume_curve"].flatMap(OPDAudioVolumeCurve.init(rawValue:)),
              let raw = fields["eq_gains"] else { return nil }
        let parts = raw.split(separator: ",", omittingEmptySubsequences: false)
        let gains = parts.compactMap { Double($0) }
        guard parts.count == 10, validGains(gains) else { return nil }
        let expected = profile == .stock ? flatGains : warmGains
        guard profile.hasUserGains || gains == expected else { return nil }
        return Self(profile: profile, curve: curve, gains: gains)
    }
}
public enum OPDAudioBuiltInPreset: String, CaseIterable {
    // The original beta used the displayed name as its identifier.
    case measured = "ColorOS 调音校准（实测）"
    case warm = "暖声"
    public var title: String { self == .measured ? "ColorOS 调音校准" : rawValue }
    public var configuration: OPDAudioEQConfig {
        self == .measured ? OPDAudioEQConfig() : OPDAudioEQConfig().selecting(.warm)
    }
}
public struct OPDAudioEQPreset: Codable, Identifiable, Equatable {
    public var id: UUID
    public var name: String
    public var gains: [Double]
    public init(id: UUID = UUID(), name: String, gains: [Double]) {
        self.id = id; self.name = name; self.gains = gains
    }
    public var isValid: Bool {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return !trimmed.isEmpty && trimmed == name && name.count <= 64 && name.utf8.count <= 1024 &&
            !name.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }) &&
            OPDAudioEQConfig.validGains(gains)
    }
}
public struct OPDAudioEQExport: Codable, Equatable {
    public var version: Int = 1
    public var name: String
    public var configuration: OPDAudioEQConfig
    public static let maxSize = 64 * 1024
    public var isValid: Bool {
        version == 1 && OPDAudioEQPreset(name: name, gains: configuration.gains).isValid &&
            configuration.isValid
    }
    public static func decode(_ data: Data) -> Self? {
        guard data.count <= maxSize, let v = try? JSONDecoder().decode(Self.self, from: data), v.isValid else { return nil }
        return v
    }
    public func encode() -> Data? {
        guard isValid else { return nil }
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        var document = self
        document.configuration = configuration.migrated
        return try? encoder.encode(document)
    }
}
public enum OPDAudioEQPresetLibrary {
    public static func canAppend(_ document: OPDAudioEQExport, to presets: [OPDAudioEQPreset]) -> Bool {
        document.configuration.profile.hasUserGains && presets.count < 100 &&
            !presets.contains { $0.name == document.name }
    }
    public static func decode(_ data: Data?) -> [OPDAudioEQPreset] {
        guard let data, data.count <= 512 * 1024,
              let values = try? JSONDecoder().decode([OPDAudioEQPreset].self, from: data) else { return [] }
        var seen = Set<UUID>()
        return Array(values.filter { $0.isValid && seen.insert($0.id).inserted }.prefix(100))
    }
}
