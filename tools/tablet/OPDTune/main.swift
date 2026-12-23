// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// OPDTune — Toggleable Menu-Bar Speaker Calibration & Optional Display Profile Switcher.
// Zero kernel changes, zero system partition edits, 100% OTA-proof, instant ON/OFF &
// automatic headphone/DAC bypass. Loads user-extracted `speaker_calib.json` at runtime.

import AppKit
import AudioToolbox
import CoreAudio
import Foundation

// MARK: - Runtime Speaker Calibration JSON Loader

private struct OPDBiquadJSON: Decodable {
    let b0: Double
    let b1: Double
    let b2: Double
    let a1: Double
    let a2: Double

    func toC() -> OpdBiquadCoeffs {
        OpdBiquadCoeffs(b0: b0, b1: b1, b2: b2, a1: a1, a2: a2)
    }
}

private struct OPDBankJSON: Decodable {
    let left: [OPDBiquadJSON]
    let right: [OPDBiquadJSON]
}

private struct OPDBanksJSON: Decodable {
    let media: OPDBankJSON
    let vocal: OPDBankJSON?
}

private struct OPDSpeakerCalibJSON: Decodable {
    let schema_version: Int
    let sample_rate: Double?
    let source_file: String?
    let banks: OPDBanksJSON
}

enum OPDCalibrationStatus: Equatable {
    case loaded(mediaStages: Int, vocalStages: Int, source: String)
    case missing(path: String)
    case invalid(reason: String)
}

enum OPDCalibrationLoader {
    static var supportDirURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/OPDTune", isDirectory: true)
    }

    static var calibFileURL: URL {
        supportDirURL.appendingPathComponent("speaker_calib.json")
    }

    @discardableResult
    static func loadIntoDsp() -> OPDCalibrationStatus {
        let url = calibFileURL
        guard FileManager.default.fileExists(atPath: url.path) else {
            opd_dsp_clear_filter_banks()
            return .missing(path: url.path)
        }

        do {
            let data = try Data(contentsOf: url)
            let doc = try JSONDecoder().decode(OPDSpeakerCalibJSON.self, from: data)
            guard doc.schema_version == 1 else {
                opd_dsp_clear_filter_banks()
                return .invalid(reason: "不支持的 schema_version=\(doc.schema_version)")
            }

            let mediaL = doc.banks.media.left.map { $0.toC() }
            let mediaR = doc.banks.media.right.map { $0.toC() }
            guard !mediaL.isEmpty || !mediaR.isEmpty else {
                opd_dsp_clear_filter_banks()
                return .invalid(reason: "media 滤波器组为空")
            }

            let okMedia = mediaL.withUnsafeBufferPointer { lp in
                mediaR.withUnsafeBufferPointer { rp in
                    opd_dsp_set_filter_bank(
                        Int32(OPD_BANK_MEDIA.rawValue),
                        lp.baseAddress, Int32(lp.count),
                        rp.baseAddress, Int32(rp.count)
                    )
                }
            }
            guard okMedia else {
                opd_dsp_clear_filter_banks()
                return .invalid(reason: "media 滤波器包含不稳定或超限系数")
            }

            let vocalBank = doc.banks.vocal ?? doc.banks.media
            let vocalL = vocalBank.left.map { $0.toC() }
            let vocalR = vocalBank.right.map { $0.toC() }
            let okVocal = vocalL.withUnsafeBufferPointer { lp in
                vocalR.withUnsafeBufferPointer { rp in
                    opd_dsp_set_filter_bank(
                        Int32(OPD_BANK_VOCAL.rawValue),
                        lp.baseAddress, Int32(lp.count),
                        rp.baseAddress, Int32(rp.count)
                    )
                }
            }
            guard okVocal else {
                opd_dsp_clear_filter_banks()
                return .invalid(reason: "vocal 滤波器包含不稳定或超限系数")
            }

            return .loaded(
                mediaStages: mediaL.count + mediaR.count,
                vocalStages: vocalL.count + vocalR.count,
                source: doc.source_file ?? url.lastPathComponent
            )
        } catch {
            opd_dsp_clear_filter_banks()
            return .invalid(reason: error.localizedDescription)
        }
    }
}

// MARK: - Optional Display ColorSync Switcher

enum OPDColorProfileChoice: String, CaseIterable {
    case colorOSCalibrated = "coloros_xn254"
    case colorOSWarm       = "coloros_warm"
    case displayP3         = "display_p3"
    case systemDefault     = "system_default"

    var title: String {
        switch self {
        case .colorOSCalibrated: return "ColorOS 原厂校色 (BOE XN254 · D65)"
        case .colorOSWarm:       return "ColorOS 柔和暖白 (护眼)"
        case .displayP3:         return "Display P3 (macOS 标准 · 性能优先)"
        case .systemDefault:     return "系统默认 (未校准)"
        }
    }

    var iccPath: String? {
        switch self {
        case .colorOSCalibrated: return "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-ColorOS.icc"
        case .colorOSWarm:       return "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-Warm.icc"
        case .displayP3:         return "/System/Library/ColorSync/Profiles/Display P3.icc"
        case .systemDefault:     return nil
        }
    }

    var isAvailable: Bool {
        guard let path = iccPath else { return true }
        return FileManager.default.fileExists(atPath: path)
    }
}

final class OPDDisplayColorManager {
    static func apply(_ choice: OPDColorProfileChoice) -> Bool {
        let did = CGMainDisplayID()
        guard let uuidRef = CGDisplayCreateUUIDFromDisplayID(did)?.takeRetainedValue() else {
            return false
        }
        let dict = NSMutableDictionary()
        if let path = choice.iccPath {
            guard FileManager.default.fileExists(atPath: path) else { return false }
            let url = URL(fileURLWithPath: path) as CFURL
            dict[kColorSyncDeviceDefaultProfileID.takeUnretainedValue()] = url
        } else {
            dict[kColorSyncDeviceDefaultProfileID.takeUnretainedValue()] = kCFNull
        }
        return ColorSyncDeviceSetCustomProfiles(
            kColorSyncDisplayDeviceClass.takeUnretainedValue(),
            uuidRef,
            dict as CFDictionary
        )
    }
}

// MARK: - Real-Time CoreAudio ProcessTap DSP Host (Split Tap-In + Direct Speaker Out)

final class OPDAudioTapHost {
    enum State: Equatable {
        case disabled
        case active
        case bypassedExternal(deviceName: String)
        case awaitingPermission
        case error(String)
    }

    private(set) var state: State = .disabled {
        didSet {
            if state != oldValue {
                DispatchQueue.main.async { [weak self] in
                    guard let self else { return }
                    self.onStateChange?(self.state)
                }
            }
        }
    }

    var onStateChange: ((State) -> Void)?

    private let speakerUID = "Speaker"
    private var spkDevID: AudioDeviceID = kAudioObjectUnknown
    private var spkIOProcID: AudioDeviceIOProcID?
    private var tapID: AudioObjectID = kAudioObjectUnknown
    private var aggID: AudioObjectID = kAudioObjectUnknown
    private var tapIOProcID: AudioDeviceIOProcID?
    private var isRunning = false
    private var wantEnabled = false
    private var watchdogTimer: DispatchSourceTimer?
    private var defaultListenerInstalled = false

    init() {
        opd_dsp_init(48000.0)
        opd_ring_reset()
        installDefaultDeviceListener()
    }

    deinit {
        stopTap(setState: false)
    }

    func setEnabled(_ enabled: Bool) {
        wantEnabled = enabled
        if !enabled {
            stopTap(setState: true)
        } else {
            evaluateAndStartIfNeeded()
        }
    }

    func retryIfWaiting() {
        guard wantEnabled else { return }
        stopTap(setState: false)
        evaluateAndStartIfNeeded()
    }

    private func installDefaultDeviceListener() {
        guard !defaultListenerInstalled else { return }
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectAddPropertyListenerBlock(
            AudioObjectID(kAudioObjectSystemObject),
            &addr,
            DispatchQueue.main
        ) { [weak self] _, _ in
            guard let self, self.wantEnabled else { return }
            self.evaluateAndStartIfNeeded()
        }
        if st == noErr {
            defaultListenerInstalled = true
        }
    }

    private func defaultOutputDeviceInfo() -> (id: AudioDeviceID, uid: String, name: String)? {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var devID: AudioDeviceID = kAudioObjectUnknown
        var sz = UInt32(MemoryLayout<AudioDeviceID>.size)
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &sz, &devID) == noErr,
              devID != kAudioObjectUnknown else {
            return nil
        }
        let uid = getStringProperty(devID, selector: kAudioDevicePropertyDeviceUID) ?? ""
        let name = getStringProperty(devID, selector: kAudioDevicePropertyDeviceNameCFString) ?? "外接设备"
        return (devID, uid, name)
    }

    private func getStringProperty(_ objID: AudioObjectID, selector: AudioObjectPropertySelector) -> String? {
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var cfStr: Unmanaged<CFString>?
        var sz = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let st = AudioObjectGetPropertyData(objID, &addr, 0, nil, &sz, &cfStr)
        guard st == noErr, let str = cfStr?.takeRetainedValue() else { return nil }
        return str as String
    }

    private func getSelfProcessObjectID() -> AudioObjectID {
        var pid = getpid()
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyTranslatePIDToProcessObject,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var objID: AudioObjectID = kAudioObjectUnknown
        var sz = UInt32(MemoryLayout<AudioObjectID>.size)
        let st = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &addr,
            UInt32(MemoryLayout<pid_t>.size),
            &pid,
            &sz,
            &objID
        )
        return (st == noErr) ? objID : kAudioObjectUnknown
    }

    func evaluateAndStartIfNeeded() {
        guard wantEnabled else {
            stopTap(setState: true)
            return
        }
        guard let info = defaultOutputDeviceInfo() else {
            stopTap(setState: false)
            state = .error("未检测到默认音频输出设备")
            return
        }
        // Auto-bypass whenever headphones / AirPods / USB-C DAC / DisplayPort audio is active.
        if info.uid != speakerUID {
            stopTap(setState: false)
            state = .bypassedExternal(deviceName: info.name)
            return
        }
        if isRunning {
            return
        }
        startTap(speakerDeviceID: info.id)
    }

    private func startTap(speakerDeviceID: AudioDeviceID) {
        guard #available(macOS 14.2, *) else {
            state = .error("需要 macOS 14.2+")
            return
        }

        // Query Speaker nominal sample rate & re-init DSP (preserving loaded calibration banks)
        var rateAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var sr: Float64 = 48000.0
        var srSz = UInt32(MemoryLayout<Float64>.size)
        _ = AudioObjectGetPropertyData(speakerDeviceID, &rateAddr, 0, nil, &srSz, &sr)
        if sr < 8000.0 { sr = 48000.0 }
        let curParams = opd_dsp_get_params()
        opd_dsp_init(sr)
        opd_dsp_set_params(curParams)
        opd_ring_reset()

        // 1. Start direct Speaker hardware output IOProc first.
        //    Unlike a single combined AggregateDevice (which can fail Float32->Int16 conversion
        //    on Speaker's native 16-bit PCM stream), a direct Speaker IOProc always receives
        //    CoreAudio's built-in Float32 HAL converter cleanly.
        var newSpkProc: AudioDeviceIOProcID?
        let stOutProc = AudioDeviceCreateIOProcID(speakerDeviceID, opdSpeakerOutIOProc, nil, &newSpkProc)
        guard stOutProc == noErr, let outProc = newSpkProc else {
            state = .error("注册扬声器输出回调失败 (\(stOutProc))")
            return
        }
        let stOutStart = AudioDeviceStart(speakerDeviceID, outProc)
        guard stOutStart == noErr else {
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("启动扬声器输出流失败 (\(stOutStart))")
            return
        }

        let selfObj = getSelfProcessObjectID()
        guard selfObj != kAudioObjectUnknown else {
            AudioDeviceStop(speakerDeviceID, outProc)
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("无法定位当前音频进程对象")
            return
        }

        // 2. Create ProcessTap excluding our own process (prevents feedback loop & self-muting)
        let desc = CATapDescription(stereoGlobalTapButExcludeProcesses: [selfObj])
        desc.name = "OPDTune Speaker DSP Tap"
        desc.isPrivate = true
        desc.muteBehavior = .mutedWhenTapped

        var newTapID: AudioObjectID = kAudioObjectUnknown
        let stTap = AudioHardwareCreateProcessTap(desc, &newTapID)
        guard stTap == noErr, newTapID != kAudioObjectUnknown else {
            AudioDeviceStop(speakerDeviceID, outProc)
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("创建音频 Tap 失败 (\(stTap))")
            return
        }

        let tapUID = getStringProperty(newTapID, selector: kAudioTapPropertyUID) ?? desc.uuid.uuidString

        // 3. Create tap-only private AggregateDevice locked to Speaker hardware clock (zero drift)
        let aggUID = "org.unixnu.opdtune.agg.\(UUID().uuidString)"
        let aggDict: [String: Any] = [
            kAudioAggregateDeviceNameKey: "OPDTune Tap Bridge",
            kAudioAggregateDeviceUIDKey: aggUID,
            kAudioAggregateDeviceIsPrivateKey: NSNumber(value: 1),
            kAudioAggregateDeviceIsStackedKey: NSNumber(value: 0),
            kAudioAggregateDeviceTapAutoStartKey: NSNumber(value: 0),
            kAudioAggregateDeviceClockDeviceKey: speakerUID,
            kAudioAggregateDeviceTapListKey: [
                [
                    kAudioSubTapUIDKey: tapUID,
                    kAudioSubTapDriftCompensationKey: NSNumber(value: 1)
                ]
            ]
        ]

        var newAggID: AudioObjectID = kAudioObjectUnknown
        let stAgg = AudioHardwareCreateAggregateDevice(aggDict as CFDictionary, &newAggID)
        guard stAgg == noErr, newAggID != kAudioObjectUnknown else {
            AudioHardwareDestroyProcessTap(newTapID)
            AudioDeviceStop(speakerDeviceID, outProc)
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("创建聚合音频桥接失败 (\(stAgg))")
            return
        }

        // 4. Attach pure C-convention IOProc to the Tap AggregateDevice
        var newTapProc: AudioDeviceIOProcID?
        let stTapProc = AudioDeviceCreateIOProcID(newAggID, opdTapInIOProc, nil, &newTapProc)
        guard stTapProc == noErr, let tapProc = newTapProc else {
            AudioHardwareDestroyAggregateDevice(newAggID)
            AudioHardwareDestroyProcessTap(newTapID)
            AudioDeviceStop(speakerDeviceID, outProc)
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("注册 Tap 回调失败 (\(stTapProc))")
            return
        }

        let stTapStart = AudioDeviceStart(newAggID, tapProc)
        guard stTapStart == noErr else {
            AudioDeviceDestroyIOProcID(newAggID, tapProc)
            AudioHardwareDestroyAggregateDevice(newAggID)
            AudioHardwareDestroyProcessTap(newTapID)
            AudioDeviceStop(speakerDeviceID, outProc)
            AudioDeviceDestroyIOProcID(speakerDeviceID, outProc)
            state = .error("启动音频 Tap 失败 (\(stTapStart))")
            return
        }

        spkDevID = speakerDeviceID
        spkIOProcID = outProc
        tapID = newTapID
        aggID = newAggID
        tapIOProcID = tapProc
        isRunning = true
        state = .active

        startWatchdog()
    }

    private func startWatchdog() {
        watchdogTimer?.cancel()
        var rs0 = OpdRingStats()
        opd_ring_get_stats(&rs0)
        let startTapCB = rs0.tap_callbacks
        var checks = 0

        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: .now() + 1.0, repeating: 1.0)
        timer.setEventHandler { [weak self] in
            guard let self, self.isRunning else { return }
            var rs = OpdRingStats()
            opd_ring_get_stats(&rs)
            checks += 1

            if rs.tap_callbacks > startTapCB {
                self.state = .active
                self.watchdogTimer?.cancel()
                self.watchdogTimer = nil
            } else {
                self.state = .awaitingPermission
                if checks >= 30 {
                    self.watchdogTimer?.cancel()
                    self.watchdogTimer = nil
                }
            }
        }
        watchdogTimer = timer
        timer.resume()
    }

    private func stopTap(setState: Bool) {
        watchdogTimer?.cancel()
        watchdogTimer = nil
        if let tapProc = tapIOProcID, aggID != kAudioObjectUnknown {
            AudioDeviceStop(aggID, tapProc)
            AudioDeviceDestroyIOProcID(aggID, tapProc)
        }
        tapIOProcID = nil
        if aggID != kAudioObjectUnknown {
            AudioHardwareDestroyAggregateDevice(aggID)
            aggID = kAudioObjectUnknown
        }
        if tapID != kAudioObjectUnknown {
            AudioHardwareDestroyProcessTap(tapID)
            tapID = kAudioObjectUnknown
        }
        if let spkProc = spkIOProcID, spkDevID != kAudioObjectUnknown {
            AudioDeviceStop(spkDevID, spkProc)
            AudioDeviceDestroyIOProcID(spkDevID, spkProc)
        }
        spkIOProcID = nil
        spkDevID = kAudioObjectUnknown
        opd_ring_reset()
        isRunning = false
        if setState {
            state = .disabled
        }
    }
}

// Pure C-convention Tap Input IOProc: reads tapped system audio -> lock-free ring buffer
private let opdTapInIOProc: AudioDeviceIOProc = { _, _, inInputData, _, _, _, _ in
    let inABL = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: inInputData))
    guard !inABL.isEmpty else { return noErr }

    if inABL.count == 1 && inABL[0].mNumberChannels == 2,
       let inPtr = inABL[0].mData?.assumingMemoryBound(to: Float.self) {
        let frames = inABL[0].mDataByteSize / UInt32(2 * MemoryLayout<Float>.size)
        opd_ring_push_interleaved_f32(inPtr, frames)
        return noErr
    }

    if inABL.count >= 2,
       let inL = inABL[0].mData?.assumingMemoryBound(to: Float.self),
       let inR = inABL[1].mData?.assumingMemoryBound(to: Float.self) {
        let bytes = min(inABL[0].mDataByteSize, inABL[1].mDataByteSize)
        let frames = bytes / UInt32(MemoryLayout<Float>.size)
        opd_ring_push_planar_f32(inL, inR, frames)
        return noErr
    }

    if inABL.count == 1 && inABL[0].mNumberChannels == 1,
       let inM = inABL[0].mData?.assumingMemoryBound(to: Float.self) {
        let frames = inABL[0].mDataByteSize / UInt32(MemoryLayout<Float>.size)
        opd_ring_push_planar_f32(inM, inM, frames)
    }
    return noErr
}

// Pure C-convention Direct Speaker Output IOProc: pops from ring buffer -> runs DSP -> writes to Speaker
private let opdSpeakerOutIOProc: AudioDeviceIOProc = { _, _, _, _, outOutputData, _, _ in
    let outABL = UnsafeMutableAudioBufferListPointer(outOutputData)
    guard !outABL.isEmpty else { return noErr }

    if outABL.count == 1 && outABL[0].mNumberChannels == 2,
       let outPtr = outABL[0].mData?.assumingMemoryBound(to: Float.self) {
        let frames = outABL[0].mDataByteSize / UInt32(2 * MemoryLayout<Float>.size)
        opd_ring_pop_and_process_interleaved_f32(outPtr, frames)
        return noErr
    }

    if outABL.count >= 2,
       let outL = outABL[0].mData?.assumingMemoryBound(to: Float.self),
       let outR = outABL[1].mData?.assumingMemoryBound(to: Float.self) {
        let bytes = min(outABL[0].mDataByteSize, outABL[1].mDataByteSize)
        let frames = bytes / UInt32(MemoryLayout<Float>.size)
        opd_ring_pop_and_process_planar_f32(outL, outR, frames)
        return noErr
    }

    for buf in outABL {
        if let p = buf.mData { memset(p, 0, Int(buf.mDataByteSize)) }
    }
    return noErr
}

// MARK: - LaunchAgent Helper (Safe Post-Login Autostart)

enum OPDLaunchAgentHelper {
    static let label = "org.unixnu.opdtune"
    static var plistURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/LaunchAgents/\(label).plist")
    }

    static var isEnabled: Bool {
        FileManager.default.fileExists(atPath: plistURL.path)
    }

    static func setEnabled(_ enable: Bool) {
        let fm = FileManager.default
        if !enable {
            try? fm.removeItem(at: plistURL)
            return
        }
        let dir = plistURL.deletingLastPathComponent()
        try? fm.createDirectory(at: dir, withIntermediateDirectories: true)
        let appExec = Bundle.main.executablePath ?? "/Applications/OPDTune.app/Contents/MacOS/OPDTune"
        let plist: [String: Any] = [
            "Label": label,
            "ProgramArguments": [appExec, "--autostart"],
            "RunAtLoad": true,
            "KeepAlive": false,
            "LimitLoadToSessionType": "Aqua"
        ]
        if let data = try? PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0) {
            try? data.write(to: plistURL, options: .atomic)
        }
    }
}

// MARK: - Menu-Bar App Controller

final class OPDTuneAppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var statusItem: NSStatusItem!
    private let audioHost = OPDAudioTapHost()
    private let ud = UserDefaults.standard

    private let kAudioEnabledKey = "OPDTuneAudioEnabled"
    private let kPresetKey       = "OPDTunePreset"
    private let kCompKey         = "OPDTuneCompLevel"
    private let kBassKey         = "OPDTuneBassLevel"
    private let kColorKey        = "OPDTuneColorProfile"

    private var calibStatus: OPDCalibrationStatus = .missing(path: OPDCalibrationLoader.calibFileURL.path)
    private var audioEnabled: Bool = true
    private var preset: OpdAudioPreset = OPD_PRESET_NATURAL_MUSIC
    private var compLevel: OpdCompLevel = OPD_COMP_LIGHT
    private var bassLevel: OpdBassLevel = OPD_BASS_MEDIUM
    private var colorChoice: OPDColorProfileChoice = .displayP3

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)

        // Load user-extracted speaker_calib.json at runtime (safe flat fallback if absent)
        calibStatus = OPDCalibrationLoader.loadIntoDsp()

        if ud.object(forKey: kAudioEnabledKey) != nil {
            audioEnabled = ud.bool(forKey: kAudioEnabledKey)
        }
        if ud.object(forKey: kPresetKey) != nil {
            preset = OpdAudioPreset(rawValue: UInt32(ud.integer(forKey: kPresetKey)))
        }
        if ud.object(forKey: kCompKey) != nil {
            compLevel = OpdCompLevel(rawValue: UInt32(ud.integer(forKey: kCompKey)))
        }
        if ud.object(forKey: kBassKey) != nil {
            bassLevel = OpdBassLevel(rawValue: UInt32(ud.integer(forKey: kBassKey)))
        }
        if let rawC = ud.string(forKey: kColorKey), let c = OPDColorProfileChoice(rawValue: rawC) {
            colorChoice = c
        }

        pushDspParams()

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        let menu = NSMenu()
        menu.delegate = self
        statusItem.menu = menu

        audioHost.onStateChange = { [weak self] _ in
            self?.updateStatusIcon()
        }

        let isAutostart = CommandLine.arguments.contains("--autostart")
        let delay: TimeInterval = isAutostart ? 12.0 : 0.4

        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self else { return }
            if self.audioEnabled {
                self.audioHost.setEnabled(true)
            }
            if self.ud.object(forKey: self.kColorKey) != nil, self.colorChoice.isAvailable {
                _ = OPDDisplayColorManager.apply(self.colorChoice)
            }
            self.updateStatusIcon()
        }

        updateStatusIcon()
    }

    func applicationWillTerminate(_ notification: Notification) {
        audioHost.setEnabled(false)
    }

    private func pushDspParams() {
        let p = OpdDspParams(
            preset: Int32(preset.rawValue),
            comp_level: Int32(compLevel.rawValue),
            bass_level: Int32(bassLevel.rawValue),
            bypass: 0
        )
        opd_dsp_set_params(p)
        ud.set(audioEnabled, forKey: kAudioEnabledKey)
        ud.set(Int(preset.rawValue), forKey: kPresetKey)
        ud.set(Int(compLevel.rawValue), forKey: kCompKey)
        ud.set(Int(bassLevel.rawValue), forKey: kBassKey)
        ud.set(colorChoice.rawValue, forKey: kColorKey)
    }

    private func updateStatusIcon() {
        guard let btn = statusItem.button else { return }
        let symName: String
        switch audioHost.state {
        case .active:
            symName = opd_dsp_has_calibration() ? "hifispeaker.2.fill" : "hifispeaker.2"
        case .bypassedExternal:
            symName = "headphones"
        case .awaitingPermission, .error:
            symName = "speaker.badge.exclamationmark"
        case .disabled:
            symName = "speaker.slash"
        }
        if let img = NSImage(systemSymbolName: symName, accessibilityDescription: "OPDTune") {
            img.isTemplate = true
            btn.image = img
            btn.title = ""
        } else {
            btn.title = audioEnabled ? "OPD♪" : "OPD×"
        }
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()

        // 1. Live Engine Status
        let statusLine: String
        switch audioHost.state {
        case .active:
            var m = OpdDspMeters()
            opd_dsp_get_meters(&m)
            let grStr = m.gain_reduction_db < -0.1 ? String(format: " · 压限 %.1f dB", m.gain_reduction_db) : ""
            if case .loaded(let mediaN, _, _) = calibStatus {
                statusLine = "● 外放声学校准运行中（\(mediaN) 段 EQ\(grStr)）"
            } else {
                statusLine = "● 外放引擎运行中（未加载校准 JSON，仅动态/低音）"
            }
        case .disabled:
            statusLine = "○ 外放声学校准已关闭（纯直通）"
        case .bypassedExternal(let dev):
            statusLine = "◐ 已自动旁路（当前输出：\(dev)）"
        case .awaitingPermission:
            statusLine = "⚠️ 等待授权「系统音频录制」权限（点弹窗允许）"
        case .error(let msg):
            statusLine = "✕ 异常：\(msg)"
        }
        let header = NSMenuItem(title: statusLine, action: nil, keyEquivalent: "")
        header.isEnabled = false
        menu.addItem(header)

        // 2. Calibration File Status
        let calibLine: String
        switch calibStatus {
        case .loaded(let mediaN, let vocalN, let src):
            calibLine = "✓ 校准文件已加载：\(src)（Media \(mediaN) / Vocal \(vocalN) 段）"
        case .missing:
            calibLine = "⚠️ 未找到 speaker_calib.json（请运行 extract_speaker_acdb.py 提取）"
        case .invalid(let reason):
            calibLine = "✕ speaker_calib.json 无效：\(reason)"
        }
        let calibHeader = NSMenuItem(title: calibLine, action: nil, keyEquivalent: "")
        calibHeader.isEnabled = false
        menu.addItem(calibHeader)

        if case .awaitingPermission = audioHost.state {
            let retry = NSMenuItem(title: "↻ 已点允许，立即重新连接外放引擎", action: #selector(onRetryTap), keyEquivalent: "")
            retry.target = self
            menu.addItem(retry)
            let openPrivacy = NSMenuItem(title: "打开「系统设置 → 隐私与安全性 → 录屏与系统录音」", action: #selector(onOpenAudioPrivacy), keyEquivalent: "")
            openPrivacy.target = self
            menu.addItem(openPrivacy)
        }

        menu.addItem(.separator())

        // 3. Master Audio Toggle
        let toggleItem = NSMenuItem(
            title: audioEnabled ? "关闭外放校准（切回裸放直通）" : "开启外放校准",
            action: #selector(onToggleAudio),
            keyEquivalent: ""
        )
        toggleItem.target = self
        menu.addItem(toggleItem)

        menu.addItem(.separator())

        // 4. Audio Presets
        let presetTitle = NSMenuItem(title: "外放调音模式", action: nil, keyEquivalent: "")
        presetTitle.isEnabled = false
        menu.addItem(presetTitle)

        let presets: [(OpdAudioPreset, String)] = [
            (OPD_PRESET_NATURAL_MUSIC, "自然音乐（推荐 · 轻压限保留动态）"),
            (OPD_PRESET_PURE_HIFI,     "纯净原声（零压限 · 纯频响校准）"),
            (OPD_PRESET_CINEMA_FULL,   "影院饱满（高响度与轻度声场）"),
            (OPD_PRESET_VOCAL_CLEAR,   "人声清晰（播客 · 网课）"),
        ]
        for (pVal, label) in presets {
            let item = NSMenuItem(title: label, action: #selector(onSelectPreset(_:)), keyEquivalent: "")
            item.target = self
            item.tag = Int(pVal.rawValue)
            item.state = (preset == pVal) ? .on : .off
            menu.addItem(item)
        }

        // Fine-tuning submenus
        let compSub = NSMenu()
        for (cVal, label) in [
            (OPD_COMP_OFF,   "关闭（0% 压限，仅防削波限幅）"),
            (OPD_COMP_LIGHT, "轻柔（推荐，保留人声与鼓点动态）"),
            (OPD_COMP_FULL,  "饱满（接近原厂响度）")
        ] {
            let it = NSMenuItem(title: label, action: #selector(onSelectComp(_:)), keyEquivalent: "")
            it.target = self
            it.tag = Int(cVal.rawValue)
            it.state = (compLevel == cVal) ? .on : .off
            compSub.addItem(it)
        }
        let compItem = NSMenuItem(title: "压限强度微调", action: nil, keyEquivalent: "")
        compItem.submenu = compSub
        menu.addItem(compItem)

        let bassSub = NSMenu()
        for (bVal, label) in [
            (OPD_BASS_OFF,    "关闭"),
            (OPD_BASS_GENTLE, "柔和"),
            (OPD_BASS_MEDIUM, "适中（推荐）"),
            (OPD_BASS_STRONG, "澎湃")
        ] {
            let it = NSMenuItem(title: label, action: #selector(onSelectBass(_:)), keyEquivalent: "")
            it.target = self
            it.tag = Int(bVal.rawValue)
            it.state = (bassLevel == bVal) ? .on : .off
            bassSub.addItem(it)
        }
        let bassItem = NSMenuItem(title: "低音增强（PowerBass 谐波）", action: nil, keyEquivalent: "")
        bassItem.submenu = bassSub
        menu.addItem(bassItem)

        let reloadCalib = NSMenuItem(title: "重新加载校准文件 (speaker_calib.json)", action: #selector(onReloadCalibration), keyEquivalent: "")
        reloadCalib.target = self
        menu.addItem(reloadCalib)

        let openCalibDir = NSMenuItem(title: "打开校准文件目录", action: #selector(onOpenCalibDir), keyEquivalent: "")
        openCalibDir.target = self
        menu.addItem(openCalibDir)

        menu.addItem(.separator())

        // 5. Optional Display Color Profile Switcher
        let colorTitle = NSMenuItem(title: "屏幕色彩描述文件（可选）", action: nil, keyEquivalent: "")
        colorTitle.isEnabled = false
        menu.addItem(colorTitle)

        for choice in OPDColorProfileChoice.allCases {
            let avail = choice.isAvailable
            let label = avail ? choice.title : "\(choice.title) [未安装]"
            let item = NSMenuItem(title: label, action: avail ? #selector(onSelectColor(_:)) : nil, keyEquivalent: "")
            item.target = self
            item.representedObject = choice.rawValue
            item.isEnabled = avail
            item.state = (colorChoice == choice && avail) ? .on : .off
            menu.addItem(item)
        }

        menu.addItem(.separator())

        // 6. Autostart & Quit
        let autoItem = NSMenuItem(title: "开机自动启动 OPDTune", action: #selector(onToggleAutostart), keyEquivalent: "")
        autoItem.target = self
        autoItem.state = OPDLaunchAgentHelper.isEnabled ? .on : .off
        menu.addItem(autoItem)

        let quitItem = NSMenuItem(title: "退出 OPDTune", action: #selector(onQuit), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)
    }

    @objc private func onToggleAudio() {
        audioEnabled.toggle()
        pushDspParams()
        audioHost.setEnabled(audioEnabled)
        updateStatusIcon()
    }

    @objc private func onRetryTap() {
        audioHost.retryIfWaiting()
    }

    @objc private func onOpenAudioPrivacy() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_AudioCapture") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func onReloadCalibration() {
        calibStatus = OPDCalibrationLoader.loadIntoDsp()
        updateStatusIcon()
    }

    @objc private func onOpenCalibDir() {
        let dir = OPDCalibrationLoader.supportDirURL
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(dir)
    }

    @objc private func onSelectPreset(_ sender: NSMenuItem) {
        let p = OpdAudioPreset(rawValue: UInt32(sender.tag))
        preset = p
        switch p {
        case OPD_PRESET_NATURAL_MUSIC:
            compLevel = OPD_COMP_LIGHT
            bassLevel = OPD_BASS_MEDIUM
        case OPD_PRESET_PURE_HIFI:
            compLevel = OPD_COMP_OFF
            bassLevel = OPD_BASS_GENTLE
        case OPD_PRESET_CINEMA_FULL:
            compLevel = OPD_COMP_FULL
            bassLevel = OPD_BASS_STRONG
        case OPD_PRESET_VOCAL_CLEAR:
            compLevel = OPD_COMP_LIGHT
            bassLevel = OPD_BASS_GENTLE
        default:
            break
        }
        if !audioEnabled {
            audioEnabled = true
            audioHost.setEnabled(true)
        }
        pushDspParams()
        updateStatusIcon()
    }

    @objc private func onSelectComp(_ sender: NSMenuItem) {
        compLevel = OpdCompLevel(rawValue: UInt32(sender.tag))
        pushDspParams()
    }

    @objc private func onSelectBass(_ sender: NSMenuItem) {
        bassLevel = OpdBassLevel(rawValue: UInt32(sender.tag))
        pushDspParams()
    }

    @objc private func onSelectColor(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let choice = OPDColorProfileChoice(rawValue: raw),
              choice.isAvailable else { return }
        colorChoice = choice
        _ = OPDDisplayColorManager.apply(choice)
        pushDspParams()
    }

    @objc private func onToggleAutostart() {
        OPDLaunchAgentHelper.setEnabled(!OPDLaunchAgentHelper.isEnabled)
    }

    @objc private func onQuit() {
        audioHost.setEnabled(false)
        NSApp.terminate(nil)
    }
}

let app = NSApplication.shared
let delegate = OPDTuneAppDelegate()
app.delegate = delegate
app.run()
