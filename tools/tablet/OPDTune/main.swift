// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// OPDTune — Toggleable Menu-Bar Speaker Calibration Host (Audio-Only Single Responsibility).
// Zero kernel changes, zero system partition edits, 100% OTA-proof, instant ON/OFF,
// automatic headphone/DAC bypass, and L-19-compliant idle auto-standby (zero active
// Speaker IOProc or CoreAudio power assertions when idle or uncalibrated).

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

// MARK: - Real-Time CoreAudio ProcessTap DSP Host (L-19 Idle-Standby + Split Two-IOProc)

final class OPDAudioTapHost {
    enum State: Equatable {
        case disabled
        case missingCalibration
        case standby // Armed & listening passively on Speaker; 0 active IOProcs / 0 power assertions (L-19)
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
    private var hardVolumeCapEnabled = false
    private let hardVolumeCapScalar: Float32 = 0.8125 // 13/16 (-12.0 dB clean threshold)

    private var monitorTimer: DispatchSourceTimer?
    private var silentSeconds = 0
    private let idleStandbyThresholdSeconds = 10
    private var standbyCooldownUntil: Date = .distantPast

    private var defaultListenerInstalled = false
    private var watchedSpkDevID: AudioDeviceID = kAudioObjectUnknown
    private var runningListenerBlock: AudioObjectPropertyListenerBlock?
    private var volumeListenerDevID: AudioDeviceID = kAudioObjectUnknown
    private var volumeListenerBlock: AudioObjectPropertyListenerBlock?

    init() {
        opd_dsp_init(48000.0)
        opd_ring_reset()
        installDefaultDeviceListener()
    }

    deinit {
        stopTap(keepStandbyWatcher: false)
    }

    func setEnabled(_ enabled: Bool) {
        wantEnabled = enabled
        if !enabled {
            stopTap(keepStandbyWatcher: false)
            state = .disabled
        } else {
            evaluateAndStartIfNeeded()
        }
    }

    func setHardVolumeCap(_ enabled: Bool) {
        hardVolumeCapEnabled = enabled
        if watchedSpkDevID != kAudioObjectUnknown {
            syncSpeakerHardwareVolume(devID: watchedSpkDevID)
        }
    }

    func retryIfWaiting() {
        guard wantEnabled else { return }
        stopTap(keepStandbyWatcher: false)
        evaluateAndStartIfNeeded()
    }

    private func installSpeakerActivityWatcher(devID: AudioDeviceID) {
        if watchedSpkDevID == devID && runningListenerBlock != nil {
            return
        }
        removeSpeakerActivityWatcher()
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceIsRunningSomewhere,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            guard let self, self.wantEnabled, opd_dsp_has_calibration() else { return }
            if !self.isRunning && Date() >= self.standbyCooldownUntil && self.isDeviceRunningSomewhere(devID) {
                self.startTap(speakerDeviceID: devID)
            }
        }
        if AudioObjectAddPropertyListenerBlock(devID, &addr, DispatchQueue.main, block) == noErr {
            watchedSpkDevID = devID
            runningListenerBlock = block
        }
        installSpeakerVolumeListener(devID: devID)
    }

    private func removeSpeakerActivityWatcher() {
        if watchedSpkDevID != kAudioObjectUnknown, let block = runningListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceIsRunningSomewhere,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            _ = AudioObjectRemovePropertyListenerBlock(watchedSpkDevID, &addr, DispatchQueue.main, block)
        }
        watchedSpkDevID = kAudioObjectUnknown
        runningListenerBlock = nil
        removeSpeakerVolumeListener()
    }

    private func isDeviceRunningSomewhere(_ devID: AudioDeviceID) -> Bool {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceIsRunningSomewhere,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var running: UInt32 = 0
        var sz = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(devID, &addr, 0, nil, &sz, &running) == noErr else {
            return false
        }
        return running != 0
    }

    private func installSpeakerVolumeListener(devID: AudioDeviceID) {
        if volumeListenerDevID == devID && volumeListenerBlock != nil {
            syncSpeakerHardwareVolume(devID: devID)
            return
        }
        removeSpeakerVolumeListener()
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            guard let self else { return }
            self.syncSpeakerHardwareVolume(devID: devID)
        }
        if AudioObjectAddPropertyListenerBlock(devID, &addr, DispatchQueue.main, block) == noErr {
            volumeListenerDevID = devID
            volumeListenerBlock = block
        }
        syncSpeakerHardwareVolume(devID: devID)
    }

    private func removeSpeakerVolumeListener() {
        guard volumeListenerDevID != kAudioObjectUnknown, let block = volumeListenerBlock else { return }
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        _ = AudioObjectRemovePropertyListenerBlock(volumeListenerDevID, &addr, DispatchQueue.main, block)
        volumeListenerDevID = kAudioObjectUnknown
        volumeListenerBlock = nil
    }

    private func syncSpeakerHardwareVolume(devID: AudioDeviceID) {
        if hardVolumeCapEnabled {
            var scAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyVolumeScalar,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            )
            var sc: Float32 = 0
            var scSz = UInt32(MemoryLayout<Float32>.size)
            if AudioObjectGetPropertyData(devID, &scAddr, 0, nil, &scSz, &sc) == noErr,
               sc > hardVolumeCapScalar + 0.005 {
                var capped = hardVolumeCapScalar
                _ = AudioObjectSetPropertyData(devID, &scAddr, 0, nil, scSz, &capped)
            }
        }
        var dbAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeDecibels,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var db: Float32 = -12.0
        var dbSz = UInt32(MemoryLayout<Float32>.size)
        if AudioObjectGetPropertyData(devID, &dbAddr, 0, nil, &dbSz, &db) == noErr {
            opd_dsp_set_hw_volume_db(db)
        }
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
            stopTap(keepStandbyWatcher: false)
            state = .disabled
            return
        }
        // L-19 & standby power guard: never hold an active Speaker IOProc without valid calibration JSON!
        guard opd_dsp_has_calibration() else {
            stopTap(keepStandbyWatcher: false)
            state = .missingCalibration
            return
        }
        guard let info = defaultOutputDeviceInfo() else {
            stopTap(keepStandbyWatcher: false)
            state = .error("未检测到默认音频输出设备")
            return
        }
        // Auto-bypass whenever headphones / AirPods / USB-C DAC / DisplayPort audio is active.
        if info.uid != speakerUID {
            stopTap(keepStandbyWatcher: false)
            state = .bypassedExternal(deviceName: info.name)
            return
        }
        installSpeakerActivityWatcher(devID: info.id)
        if isRunning {
            return
        }
        // Only start Speaker IOProc when another process is actually playing audio on Speaker;
        // otherwise remain in passive zero-power standby (0 active IOProcs, 0 power assertions).
        if isDeviceRunningSomewhere(info.id) {
            startTap(speakerDeviceID: info.id)
        } else {
            state = .standby
        }
    }

    private func startTap(speakerDeviceID: AudioDeviceID) {
        guard #available(macOS 14.2, *) else {
            state = .error("需要 macOS 14.2+")
            return
        }
        guard opd_dsp_has_calibration() else {
            stopTap(keepStandbyWatcher: false)
            state = .missingCalibration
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
        syncSpeakerHardwareVolume(devID: speakerDeviceID)

        // 1. Start direct Speaker hardware output IOProc first.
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

        // 3. Create tap-only private AggregateDevice locked to Speaker hardware clock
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
        silentSeconds = 0
        state = .active

        startActivityAndPermissionMonitor()
    }

    private func startActivityAndPermissionMonitor() {
        monitorTimer?.cancel()
        var rs0 = OpdRingStats()
        opd_ring_get_stats(&rs0)
        let startTapCB = rs0.tap_callbacks
        var ticks = 0

        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: .now() + 2.0, repeating: 2.0)
        timer.setEventHandler { [weak self] in
            guard let self, self.isRunning else { return }
            var rs = OpdRingStats()
            opd_ring_get_stats(&rs)
            ticks += 1

            if rs.tap_callbacks == startTapCB {
                self.state = .awaitingPermission
                if ticks >= 15 {
                    // Release Speaker IOProc if TCC permission wasn't granted (L-19);
                    // user can re-arm via menu "重新连接" after granting TCC.
                    self.stopTap(keepStandbyWatcher: false)
                    self.state = .awaitingPermission
                }
                return
            }

            self.state = .active
            // Idle auto-standby: if tapped system audio stays silent (<= -80 dBFS) continuously,
            // stop both IOProcs to release Speaker's CoreAudio power assertion cleanly (L-19).
            if rs.tap_rms_db <= -80.0 {
                self.silentSeconds += 2
                if self.silentSeconds >= self.idleStandbyThresholdSeconds {
                    self.standbyCooldownUntil = Date().addingTimeInterval(1.5)
                    self.stopTap(keepStandbyWatcher: true)
                    self.state = .standby
                }
            } else {
                self.silentSeconds = 0
            }
        }
        monitorTimer = timer
        timer.resume()
    }

    private func stopTap(keepStandbyWatcher: Bool) {
        monitorTimer?.cancel()
        monitorTimer = nil
        silentSeconds = 0
        if !keepStandbyWatcher {
            removeSpeakerActivityWatcher()
        }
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

// MARK: - Menu-Bar App Controller (Minimal Flat Audio-Only UI)

final class OPDTuneAppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var statusItem: NSStatusItem!
    private let audioHost = OPDAudioTapHost()
    private let ud = UserDefaults.standard

    private let kAudioEnabledKey = "OPDTuneAudioEnabled"
    private let kSubBassKey      = "OPDTuneSubBass2nd"
    private let kLoudnessKey     = "OPDTuneGentleLoudness"
    private let kAntiDistortKey  = "OPDTuneAntiDistort"
    private let kHardCapKey      = "OPDTuneHardVolCap"

    private var calibStatus: OPDCalibrationStatus = .missing(path: OPDCalibrationLoader.calibFileURL.path)
    private var audioEnabled: Bool = true
    private var subBassEnabled: Bool = true
    private var gentleLoudness: Bool = false
    private var antiDistortEnabled: Bool = true
    private var hardVolCap: Bool = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)

        // Load user-extracted speaker_calib.json at runtime (does not start Speaker IOProc if absent!)
        calibStatus = OPDCalibrationLoader.loadIntoDsp()

        if ud.object(forKey: kAudioEnabledKey) != nil {
            audioEnabled = ud.bool(forKey: kAudioEnabledKey)
        }
        if ud.object(forKey: kSubBassKey) != nil {
            subBassEnabled = ud.bool(forKey: kSubBassKey)
        }
        if ud.object(forKey: kLoudnessKey) != nil {
            gentleLoudness = ud.bool(forKey: kLoudnessKey)
        }
        if ud.object(forKey: kAntiDistortKey) != nil {
            antiDistortEnabled = ud.bool(forKey: kAntiDistortKey)
        }
        if ud.object(forKey: kHardCapKey) != nil {
            hardVolCap = ud.bool(forKey: kHardCapKey)
        }
        audioHost.setHardVolumeCap(hardVolCap)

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
            self.updateStatusIcon()
        }

        updateStatusIcon()
    }

    func applicationWillTerminate(_ notification: Notification) {
        audioHost.setEnabled(false)
    }

    private func pushDspParams() {
        let p = OpdDspParams(
            preset: Int32(OPD_PRESET_NATURAL_MUSIC.rawValue),
            comp_level: Int32((gentleLoudness ? OPD_COMP_LIGHT : OPD_COMP_OFF).rawValue),
            bass_level: Int32((subBassEnabled ? OPD_BASS_MEDIUM : OPD_BASS_OFF).rawValue),
            bypass: 0,
            protect_level: Int32((antiDistortEnabled ? OPD_PROTECT_STANDARD : OPD_PROTECT_OFF).rawValue)
        )
        opd_dsp_set_params(p)
        ud.set(audioEnabled, forKey: kAudioEnabledKey)
        ud.set(subBassEnabled, forKey: kSubBassKey)
        ud.set(gentleLoudness, forKey: kLoudnessKey)
        ud.set(antiDistortEnabled, forKey: kAntiDistortKey)
        ud.set(hardVolCap, forKey: kHardCapKey)
    }

    private func updateStatusIcon() {
        guard let btn = statusItem.button else { return }
        let symName: String
        switch audioHost.state {
        case .active:
            symName = "hifispeaker.2.fill"
        case .standby:
            symName = "hifispeaker.2"
        case .bypassedExternal:
            symName = "headphones"
        case .missingCalibration, .awaitingPermission, .error:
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
            let protTag = m.active_ceiling_db < -1.0 ? " · 防破音生效中" : ""
            statusLine = "● 外放校准运行中\(protTag)"
        case .standby:
            statusLine = "◐ 已就绪待机（播放时自动唤醒 · 零空载功耗）"
        case .missingCalibration:
            statusLine = "⚠️ 未启动：缺少 speaker_calib.json"
        case .disabled:
            statusLine = "○ 外放校准已关闭（裸放直通）"
        case .bypassedExternal(let dev):
            statusLine = "◐ 已自动旁路（当前：\(dev)）"
        case .awaitingPermission:
            statusLine = "⚠️ 等待授权「系统音频录制」权限"
        case .error(let msg):
            statusLine = "✕ 异常：\(msg)"
        }
        let header = NSMenuItem(title: statusLine, action: nil, keyEquivalent: "")
        header.isEnabled = false
        menu.addItem(header)

        // Surface calibration reload actions when missing/invalid
        switch calibStatus {
        case .loaded:
            break
        case .missing:
            let hint = NSMenuItem(title: "请先运行 scripts/extract_speaker_acdb.py 提取本机配置", action: nil, keyEquivalent: "")
            hint.isEnabled = false
            menu.addItem(hint)
            let reload = NSMenuItem(title: "重新加载校准文件 (speaker_calib.json)", action: #selector(onReloadCalibration), keyEquivalent: "")
            reload.target = self
            menu.addItem(reload)
            let openDir = NSMenuItem(title: "打开校准文件目录", action: #selector(onOpenCalibDir), keyEquivalent: "")
            openDir.target = self
            menu.addItem(openDir)
        case .invalid(let reason):
            let warn = NSMenuItem(title: "✕ speaker_calib.json 无效：\(reason)", action: nil, keyEquivalent: "")
            warn.isEnabled = false
            menu.addItem(warn)
            let reload = NSMenuItem(title: "重新加载校准文件", action: #selector(onReloadCalibration), keyEquivalent: "")
            reload.target = self
            menu.addItem(reload)
        }

        if case .awaitingPermission = audioHost.state {
            let retry = NSMenuItem(title: "↻ 已点允许，立即重新连接", action: #selector(onRetryTap), keyEquivalent: "")
            retry.target = self
            menu.addItem(retry)
            let openPrivacy = NSMenuItem(title: "打开「系统设置 → 录屏与系统录音」", action: #selector(onOpenAudioPrivacy), keyEquivalent: "")
            openPrivacy.target = self
            menu.addItem(openPrivacy)
        }

        menu.addItem(.separator())

        // 2. Flat One-Tap Audio Controls
        let toggleItem = NSMenuItem(
            title: audioEnabled ? "关闭外放校准（切回裸放）" : "开启外放校准",
            action: #selector(onToggleAudio),
            keyEquivalent: ""
        )
        toggleItem.target = self
        menu.addItem(toggleItem)

        let vbItem = NSMenuItem(title: "虚拟低音增强（45–130 Hz 纯净倍频）", action: #selector(onToggleSubBass), keyEquivalent: "")
        vbItem.target = self
        vbItem.state = subBassEnabled ? .on : .off
        menu.addItem(vbItem)

        let loudItem = NSMenuItem(title: "轻柔响度增强（宽带微压缩）", action: #selector(onToggleLoudness), keyEquivalent: "")
        loudItem.target = self
        loudItem.state = gentleLoudness ? .on : .off
        menu.addItem(loudItem)

        let protItem = NSMenuItem(title: "满格防破音保护（-12 dB 纯线性限幅）", action: #selector(onToggleAntiDistort), keyEquivalent: "")
        protItem.target = self
        protItem.state = antiDistortEnabled ? .on : .off
        menu.addItem(protItem)

        let hardCapItem = NSMenuItem(title: "锁定系统音量上限（≤ 13/16 格）", action: #selector(onToggleHardCap), keyEquivalent: "")
        hardCapItem.target = self
        hardCapItem.state = hardVolCap ? .on : .off
        menu.addItem(hardCapItem)

        menu.addItem(.separator())

        // 3. Autostart & Quit
        let autoItem = NSMenuItem(title: "开机自动启动", action: #selector(onToggleAutostart), keyEquivalent: "")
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

    @objc private func onToggleSubBass() {
        subBassEnabled.toggle()
        pushDspParams()
    }

    @objc private func onToggleLoudness() {
        gentleLoudness.toggle()
        pushDspParams()
    }

    @objc private func onToggleAntiDistort() {
        antiDistortEnabled.toggle()
        pushDspParams()
    }

    @objc private func onToggleHardCap() {
        hardVolCap.toggle()
        audioHost.setHardVolumeCap(hardVolCap)
        pushDspParams()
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
        audioHost.evaluateAndStartIfNeeded()
        updateStatusIcon()
    }

    @objc private func onOpenCalibDir() {
        let dir = OPDCalibrationLoader.supportDirURL
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(dir)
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
