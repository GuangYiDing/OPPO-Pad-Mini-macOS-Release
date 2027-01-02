// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 26/27 Liquid Glass "音效设置" tab for OPDTouchControl.
// Integrates OplusAudioX scene switching, real-time A/B bypass toggle, CoreAudio
// output route switching (OplusAudioX virtual speaker vs raw speaker), and
// read-only Smart PA kernel status into the OPD Control Center sidebar.

import AppKit
import Combine
import CoreAudio
import Darwin
import Foundation
import SwiftUI
import UniformTypeIdentifiers

// MARK: - Live CoreAudio & opd-audiox-ctl Bridge

struct OPDAudioXCommandOutcome {
    let ok: Bool
    let output: String
}

// Testable bridge: production still uses the same ctl, files and CoreAudio;
// store tests can simulate delayed or failed acknowledgements without playback.
protocol OPDAudioXControlBridge: Sendable {
    func ctlBinaryURL() -> URL?
    func readStatusFile() -> OPDAudioXStatus?
    func readControlFile() -> OPDAudioXControlFile.State?
    func runCtl(args: [String]) -> OPDAudioXCommandOutcome
    func currentDefaultOutputRoute() -> OPDAudioXOutputRoute
    func readSmartPAKernelStatus() -> OPDSmartPAKernelStatus
}

private struct OPDAudioXSystemBridge: OPDAudioXControlBridge {

    func ctlBinaryURL() -> URL? {
        let candidates = [
            OPDAudioXConstants.ctlBinaryPath,
            "/opt/homebrew/bin/opd-audiox-ctl",
        ]
        for path in candidates where FileManager.default.isExecutableFile(atPath: path) {
            return URL(fileURLWithPath: path)
        }
        return nil
    }

    func readStatusFile() -> OPDAudioXStatus? {
        guard let text = try? String(contentsOfFile: OPDAudioXConstants.statusFilePath, encoding: .utf8) else {
            return nil
        }
        return OPDAudioXStatus.parse(text)
    }

    func readControlFile() -> OPDAudioXControlFile.State? {
        guard let text = try? String(contentsOfFile: OPDAudioXConstants.controlFilePath, encoding: .utf8) else {
            return nil
        }
        return OPDAudioXControlFile.parse(text)
    }

    func runCtl(args: [String]) -> OPDAudioXCommandOutcome {
        guard let url = ctlBinaryURL() else {
            return OPDAudioXCommandOutcome(ok: false, output: "未找到 \(OPDAudioXConstants.ctlBinaryPath)")
        }
        let proc = Process()
        proc.executableURL = url
        proc.arguments = args
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        do {
            try proc.run()
            let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
            let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
            proc.waitUntilExit()
            let stdout = String(data: outData, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let stderr = String(data: errData, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let merged = stderr.isEmpty ? stdout : (stdout.isEmpty ? stderr : "\(stdout)\n\(stderr)")
            return OPDAudioXCommandOutcome(ok: proc.terminationStatus == 0, output: merged)
        } catch {
            return OPDAudioXCommandOutcome(ok: false, output: error.localizedDescription)
        }
    }

    func currentDefaultOutputRoute() -> OPDAudioXOutputRoute {
        var devID = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devID)
        guard st == noErr, devID != kAudioObjectUnknown else {
            return .unknown
        }

        let uid = readCoreAudioStringProperty(deviceID: devID, selector: kAudioDevicePropertyDeviceUID)
        let name = readCoreAudioStringProperty(deviceID: devID, selector: kAudioObjectPropertyName)
        return OPDAudioXOutputRoute.classify(uid: uid, name: name)
    }

    private func readCoreAudioStringProperty(deviceID: AudioDeviceID, selector: AudioObjectPropertySelector) -> String? {
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let st = AudioObjectGetPropertyData(deviceID, &addr, 0, nil, &size, &value)
        guard st == noErr, let cfStr = value?.takeRetainedValue() else {
            return nil
        }
        return cfStr as String
    }

    func readSmartPAKernelStatus() -> OPDSmartPAKernelStatus {
        var en: Int32 = 0
        var enSize = MemoryLayout<Int32>.size
        guard sysctlbyname("kern.opd2515_smartpa", &en, &enSize, nil, 0) == 0 else {
            return OPDSmartPAKernelStatus.fromSysctl(enableValue: nil, statusText: nil)
        }

        var strLen: size_t = 0
        var statusStr: String? = nil
        if sysctlbyname("kern.opd2515_smartpa_status", nil, &strLen, nil, 0) == 0, strLen > 0, strLen < 4096 {
            var buf = [CChar](repeating: 0, count: strLen + 1)
            var outLen = strLen
            if sysctlbyname("kern.opd2515_smartpa_status", &buf, &outLen, nil, 0) == 0 {
                statusStr = String(cString: buf)
            }
        }
        return OPDSmartPAKernelStatus.fromSysctl(enableValue: en, statusText: statusStr)
    }
}

// MARK: - Observable Store

@available(macOS 26.0, *)
@MainActor
final class OPDAudioSettingsStore: ObservableObject {
    @Published private(set) var availability: OPDAudioXAvailability = .notInstalled
    @Published private(set) var ctlInstalled: Bool = false
    @Published private(set) var status: OPDAudioXStatus? = nil
    @Published private(set) var activeScene: OPDAudioXScene = .music
    @Published private(set) var bypass: Bool = false
    @Published private(set) var outputRoute: OPDAudioXOutputRoute = .unknown
    @Published private(set) var smartPA: OPDSmartPAKernelStatus = OPDSmartPAKernelStatus()
    @Published private(set) var isBusy: Bool = false
    @Published private(set) var feedbackMessage: String? = nil
    @Published private(set) var feedbackIsError: Bool = false

    @Published var presetName = ""
    @Published var removePreset: OPDAudioEQPreset? = nil
    @Published private(set) var equalizer: OPDAudioEQConfig? = nil
    @Published private(set) var presets: [OPDAudioEQPreset] = []
    @Published private(set) var eqApplying = false
    @Published private(set) var eqFeedback: String? = nil
    @Published private(set) var eqFeedbackError = false
    private var pendingEQ: OPDAudioEQConfig?
    private var eqDebounce: Task<Void, Never>?
    private var controlRevision: UInt64 = 0
    private let bridge: any OPDAudioXControlBridge
    private let presetKey = "OPDAudioX.equalizer.presets.v1"
    private let workQueue = DispatchQueue(label: "org.unixnu.opd.audiox", qos: .userInitiated)

    init(bridge: any OPDAudioXControlBridge = OPDAudioXSystemBridge()) {
        self.bridge = bridge
        presets = OPDAudioEQPresetLibrary.decode(UserDefaults.standard.data(forKey: presetKey))
    }

    func updateEQ(_ requested: OPDAudioEQConfig, debounce: Bool = false) {
        guard equalizer != nil, availability == .ready, ctlInstalled, requested.isValid else { return }
        var next = requested.migrated
        guard next.profile != .native || status?.nativeEQSupported == true else {
            eqFeedback = "当前 DSP 或后台版本不支持原厂场景 EQ"; eqFeedbackError = true; return
        }
        // Match wire precision so an imported arbitrary decimal can receive an
        // exact acknowledgement; stock/warm use canonical targets.
        next.gains = requested.displayGains.map { Double(String(format: "%.6g", locale: Locale(identifier: "en_US_POSIX"), $0)) ?? 0 }
        equalizer = next
        pendingEQ = next
        eqFeedback = nil
        eqFeedbackError = false
        // Throttle the start of a slider gesture, rather than delaying until
        // the gesture ends. While a command is awaiting acknowledgement, keep
        // one newest value; never enqueue every mouse event.
        if debounce {
            guard !eqApplying, eqDebounce == nil else { return }
            eqDebounce = Task { @MainActor [weak self] in
                try? await Task.sleep(nanoseconds: 100_000_000)
                guard !Task.isCancelled, let self else { return }
                self.eqDebounce = nil
                self.dispatchEQ()
            }
        } else {
            eqDebounce?.cancel()
            eqDebounce = nil
            dispatchEQ()
        }
    }

    private func dispatchEQ() {
        guard !eqApplying, let config = pendingEQ, let args = config.command else { return }
        pendingEQ = nil
        eqApplying = true
        let bridge = self.bridge
        workQueue.async { [weak self] in
            let res = bridge.runCtl(args: args)
            var actual = bridge.readStatusFile()
            // Daemon polls every 100 ms and reports every 500 ms.
            // Report success only when the desired configuration is observed.
            if res.ok {
                for _ in 0..<12 {
                    if actual?.equalizer == config && actual?.eqConfigError != true { break }
                    usleep(150_000)
                    actual = bridge.readStatusFile()
                }
            }
            let verified = res.ok && actual?.equalizer == config && actual?.eqConfigError != true
            let result = actual
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.eqApplying = false
                if self.pendingEQ == nil {
                    self.equalizer = result?.equalizer ?? self.status?.equalizer
                    self.eqFeedback = verified ? "均衡器设置已生效并保存" :
                        (res.ok ? "后台未确认设置，请刷新后重试" : res.output)
                    self.eqFeedbackError = !verified
                }
                if let result { self.status = result }
                if self.pendingEQ != nil { self.dispatchEQ() }
            }
        }
    }

    private func persistPresets() {
        if let data = try? JSONEncoder().encode(presets) { UserDefaults.standard.set(data, forKey: presetKey) }
    }

    func savePreset(name: String) {
        guard let config = equalizer else { return }
        let clean = name.trimmingCharacters(in: .whitespacesAndNewlines)
        let preset = OPDAudioEQPreset(name: clean, gains: config.displayGains)
        guard preset.isValid else { eqFeedback = "请输入 1–64 字的有效预设名称"; eqFeedbackError = true; return }
        if let i = presets.firstIndex(where: { $0.name == clean }) {
            presets[i].gains = preset.gains
        } else {
            guard presets.count < 100 else { eqFeedback = "最多保存 100 个预设"; eqFeedbackError = true; return }
            presets.append(preset)
        }
        persistPresets()
        eqFeedback = "已保存预设：\(clean)"
        eqFeedbackError = false
    }

    func selectPreset(_ preset: OPDAudioEQPreset) {
        guard var config = equalizer, preset.isValid else { return }
        config.profile = config.migrated.profile == .native ? .native : .custom; config.gains = preset.gains
        updateEQ(config)
    }

    func deletePreset(_ id: UUID) {
        presets.removeAll { $0.id == id }
        persistPresets()
    }

    func exportEQ(name: String) {
        guard let config = equalizer else { return }
        let document = OPDAudioEQExport(name: name.isEmpty ? config.profile.title : name, configuration: config)
        guard let data = document.encode() else { eqFeedback = "无效配置"; eqFeedbackError = true; return }
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.json]
        panel.nameFieldStringValue = "OPDAudioX-EQ.json"
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do { try data.write(to: url, options: .atomic); eqFeedback = "已导出配置"; eqFeedbackError = false }
        catch { eqFeedback = error.localizedDescription; eqFeedbackError = true }
    }

    func importEQ() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.json]
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let handle = try FileHandle(forReadingFrom: url)
            defer { try? handle.close() }
            let data = try handle.read(upToCount: OPDAudioEQExport.maxSize + 1) ?? Data()
            guard let document = OPDAudioEQExport.decode(data) else {
                eqFeedback = "配置格式、版本或增益范围无效"; eqFeedbackError = true; return
            }
            let imported = document.configuration.migrated
            guard imported.profile != .native || status?.nativeEQSupported == true else {
                eqFeedback = "当前 DSP 不支持该配置"; eqFeedbackError = true; return
            }
            updateEQ(imported)
            // Only the explicit Save / Update action may overwrite a user preset.
            if OPDAudioEQPresetLibrary.canAppend(document, to: presets) {
                savePreset(name: document.name)
            }
        } catch { eqFeedback = error.localizedDescription; eqFeedbackError = true }
    }

    func refresh() {
        // A snapshot queued before a click must not undo the optimistic
        // switch position while the command is awaiting acknowledgement.
        guard !isBusy else { return }
        let revision = controlRevision
        let bridge = self.bridge
        workQueue.async { [weak self] in
            let snap = Self.collectSnapshot(bridge: bridge)
            Task { @MainActor [weak self] in
                guard let self, !self.isBusy, self.controlRevision == revision else { return }
                self.apply(snapshot: snap)
            }
        }
    }

    func selectScene(_ scene: OPDAudioXScene) {
        let cmds = OPDAudioXCommandBuilder.forSceneSelection(scene, currentBypass: bypass)
        execute(
            commands: cmds,
            expected: OPDAudioXControlExpectation(scene: scene, bypass: false),
            successMessage: "已切换到\(scene.title)（实时生效）"
        )
    }

    func setEffectEnabled(_ enabled: Bool) {
        let wantBypass = !enabled
        let cmds = OPDAudioXCommandBuilder.forBypass(wantBypass)
        execute(
            commands: cmds,
            expected: OPDAudioXControlExpectation(bypass: wantBypass),
            successMessage: wantBypass ? "已开启旁路对比（关闭 OplusAudioX 音效）" : "已恢复 OplusAudioX 音效处理"
        )
    }

    func selectOutput(useAudioX: Bool) {
        let cmds = OPDAudioXCommandBuilder.forOutputRoute(useAudioX: useAudioX)
        execute(
            commands: cmds,
            expected: OPDAudioXControlExpectation(useAudioX: useAudioX),
            successMessage: useAudioX ? "已切换到 OplusAudioX 虚拟扬声器" : "已切回原生直通扬声器"
        )
    }

    private struct Snapshot {
        let ctlInstalled: Bool
        let status: OPDAudioXStatus?
        let controlState: OPDAudioXControlFile.State?
        let route: OPDAudioXOutputRoute
        let smartPA: OPDSmartPAKernelStatus
    }

    private nonisolated static func collectSnapshot(bridge: any OPDAudioXControlBridge) -> Snapshot {
        let ctlInstalled = (bridge.ctlBinaryURL() != nil)
        var status = bridge.readStatusFile()
        if status == nil && ctlInstalled {
            let res = bridge.runCtl(args: ["status"])
            if res.ok {
                status = OPDAudioXStatus.parse(res.output)
            }
        }
        let controlState = bridge.readControlFile()
        let route = bridge.currentDefaultOutputRoute()
        let smartPA = bridge.readSmartPAKernelStatus()
        return Snapshot(
            ctlInstalled: ctlInstalled,
            status: status,
            controlState: controlState,
            route: route,
            smartPA: smartPA
        )
    }

    private func apply(snapshot: Snapshot) {
        self.ctlInstalled = snapshot.ctlInstalled
        self.status = snapshot.status
        self.availability = OPDAudioXAvailability.resolve(ctlInstalled: snapshot.ctlInstalled, status: snapshot.status)
        if let sc = snapshot.status?.scene ?? snapshot.controlState?.scene {
            self.activeScene = sc
        }
        if let st = snapshot.status {
            self.bypass = st.bypass
        } else if let ctrl = snapshot.controlState {
            self.bypass = ctrl.bypass
        }
        if !eqApplying && pendingEQ == nil { equalizer = snapshot.status?.equalizer }
        self.outputRoute = snapshot.route
        self.smartPA = snapshot.smartPA
    }

    private func execute(commands: [[String]], expected: OPDAudioXControlExpectation, successMessage: String) {
        guard !isBusy else { return }
        controlRevision &+= 1
        isBusy = true
        let priorBypass = bypass
        // SwiftUI Toggle's binding must update on the first click. Keep the
        // requested position visible while the serialized command is pending;
        // roll back to observed state if it cannot be confirmed.
        if let requested = expected.bypass { bypass = requested }
        feedbackMessage = nil
        feedbackIsError = false

        let bridge = self.bridge
        workQueue.async { [weak self] in
            var failedMsg: String? = nil
            for args in commands {
                let res = bridge.runCtl(args: args)
                if !res.ok {
                    failedMsg = res.output.isEmpty ? "opd-audiox-ctl \(args.joined(separator: " ")) 执行失败" : res.output
                    break
                }
            }
            // The status file is emitted only every 500 ms, independent of
            // command polling. Re-read until the real daemon/route matches
            // (bounded ~1.5 s); never report success on a stale snapshot.
            var snap = Self.collectSnapshot(bridge: bridge)
            if failedMsg == nil {
                for _ in 0..<12 {
                    if expected.matches(status: snap.status, route: snap.route) { break }
                    usleep(125_000)
                    snap = Self.collectSnapshot(bridge: bridge)
                }
                if !expected.matches(status: snap.status, route: snap.route) {
                    failedMsg = "后台未确认此次切换，请刷新后重试"
                }
            }
            let result = snap
            let failure = failedMsg
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.apply(snapshot: result)
                if failure != nil && result.status?.alive != true {
                    self.bypass = priorBypass
                }
                self.isBusy = false
                if let err = failure {
                    self.feedbackIsError = true
                    self.feedbackMessage = err
                } else {
                    self.feedbackIsError = false
                    self.feedbackMessage = successMessage
                }
            }
        }
    }
}

// Direct-touch swipes can reach the enclosing Form without producing a
// mouse drag. Claim the sequence only on the slider where it began.
private final class OPDEQTouchRecognizer: NSGestureRecognizer {
    private var slider: OPDVerticalEQControl? { view as? OPDVerticalEQControl }

    override func touchesBegan(with event: NSEvent) {
        guard state == .possible, let slider,
              let finger = event.touches(matching: .began, in: slider).first,
              finger.type == .direct,
              slider.beginFinger(finger.identity, at: finger.location(in: slider))
        else {
            if state == .possible { state = .failed }
            return
        }
        state = .began
    }

    override func touchesMoved(with event: NSEvent) {
        guard let slider, state == .began || state == .changed else { return }
        for finger in event.touches(matching: .moved, in: slider) where slider.owns(finger.identity) {
            slider.moveFinger(finger.identity, to: finger.location(in: slider))
            state = .changed
            break
        }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let slider, state == .began || state == .changed else { return }
        for finger in event.touches(matching: .ended, in: slider) where slider.owns(finger.identity) {
            slider.endFinger(finger.identity)
            state = .ended
            break
        }
    }

    override func touchesCancelled(with event: NSEvent) {
        slider?.cancelFinger()
        state = state == .possible ? .failed : .cancelled
    }

    override func reset() {
        slider?.cancelFinger()
        super.reset()
    }
}

final class OPDVerticalEQControl: NSSlider {
    private var trackingEQ = false
    private var fingerID: (any NSObjectProtocol & NSCopying)?
    private var pendingTap: NSPoint?
    private var ignoreMouseUntil: TimeInterval = 0

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        trackingEQ = false
        cancelFinger()
        guard window != nil, !gestureRecognizers.contains(where: { $0 is OPDEQTouchRecognizer }) else { return }
        allowedTouchTypes = [.direct]
        let gesture = OPDEQTouchRecognizer(target: nil, action: nil)
        gesture.allowedTouchTypes = [.direct]
        gesture.delaysPrimaryMouseButtonEvents = false
        addGestureRecognizer(gesture)
    }

    override var isEnabled: Bool {
        didSet {
            if !isEnabled {
                trackingEQ = false
                cancelFinger()
            }
        }
    }

    func owns(_ id: any NSObjectProtocol & NSCopying) -> Bool {
        fingerID?.isEqual(id) == true
    }

    func beginFinger(_ id: any NSObjectProtocol & NSCopying, at point: NSPoint) -> Bool {
        guard isEnabled, !trackingEQ, fingerID == nil, bounds.contains(point) else { return false }
        fingerID = id
        pendingTap = point
        return true
    }

    func moveFinger(_ id: any NSObjectProtocol & NSCopying, to point: NSPoint) {
        guard owns(id), isEnabled, point.y.isFinite else { return }
        pendingTap = nil
        applyPosition(point)
    }

    func endFinger(_ id: any NSObjectProtocol & NSCopying) {
        guard owns(id) else { return }
        // A lift can carry stale coordinates. Commit taps at touchdown and
        // keep the last actual move for a drag.
        let tap = pendingTap
        cancelFinger()
        if let tap, isEnabled { applyPosition(tap) }
    }

    func cancelFinger() {
        guard fingerID != nil else { return }
        fingerID = nil
        pendingTap = nil
        // WindowServer may synthesize a click immediately after lifting.
        ignoreMouseUntil = ProcessInfo.processInfo.systemUptime + 0.12
    }

    private func applyPosition(_ point: NSPoint) {
        let inset = max(1, (cell as? NSSliderCell)?.knobThickness ?? 16) / 2
        let span = max(1, bounds.height - 2 * inset)
        let y = isFlipped ? bounds.maxY - point.y : point.y - bounds.minY
        let fraction = min(1, max(0, (y - inset) / span))
        let gain = ((minValue + fraction * (maxValue - minValue)) * 2).rounded() / 2
        if gain != doubleValue {
            doubleValue = gain
            sendAction(action, to: target)
        }
    }
    override func mouseDown(with event: NSEvent) {
        guard isEnabled, fingerID == nil, event.timestamp >= ignoreMouseUntil else { return }
        trackingEQ = true
        window?.makeFirstResponder(self)
        applyPosition(convert(event.locationInWindow, from: nil))
    }
    override func mouseDragged(with event: NSEvent) {
        if trackingEQ && isEnabled { applyPosition(convert(event.locationInWindow, from: nil)) }
    }
    override func mouseUp(with event: NSEvent) {
        if trackingEQ && isEnabled { applyPosition(convert(event.locationInWindow, from: nil)) }
        trackingEQ = false
    }
    override func scrollWheel(with event: NSEvent) {
        // Scrolling outside an active drag still scrolls the enclosing Form.
        // Never let scroll events adjust the EQ or scroll the page mid-drag.
        if !trackingEQ && fingerID == nil { nextResponder?.scrollWheel(with: event) }
    }
}

private struct OPDVerticalEQSlider: NSViewRepresentable {
    @Binding var value: Double
    let enabled: Bool
    let label: String

    final class Coordinator: NSObject {
        var parent: OPDVerticalEQSlider
        init(_ parent: OPDVerticalEQSlider) { self.parent = parent }
        @objc func changed(_ sender: NSSlider) {
            let gain = (sender.doubleValue * 2).rounded() / 2
            if sender.doubleValue != gain { sender.doubleValue = gain }
            if parent.value != gain { parent.value = gain }
        }
    }

    func makeCoordinator() -> Coordinator { Coordinator(self) }
    func makeNSView(context: Context) -> NSSlider {
        let slider = OPDVerticalEQControl(value: value, minValue: -12, maxValue: 12,
                              target: context.coordinator, action: #selector(Coordinator.changed(_:)))
        slider.frame = NSRect(x: 0, y: 0, width: 24, height: 132)
        slider.isVertical = true
        slider.isContinuous = true
        slider.setAccessibilityLabel(label)
        return slider
    }
    func updateNSView(_ slider: NSSlider, context: Context) {
        context.coordinator.parent = self
        slider.isEnabled = enabled
        if slider.doubleValue != value { slider.doubleValue = value }
    }
}

// MARK: - SwiftUI Grouped Settings Page

@available(macOS 26.0, *)
struct OPDAudioSettingsView: View {
    @ObservedObject var audioStore: OPDAudioSettingsStore

    private var canControlDaemon: Bool {
        audioStore.ctlInstalled && !audioStore.isBusy
    }

    private var effectEnabledBinding: Binding<Bool> {
        Binding(
            get: { !audioStore.bypass },
            set: { audioStore.setEffectEnabled($0) }
        )
    }

    var body: some View {
        Form {
            statusSection
            effectAndRouteSection
            equalizerSection
            sceneSelectionSection
            if audioStore.smartPA.available {
                smartPASection
            }
        }
        .formStyle(.grouped)
        .onAppear {
            audioStore.refresh()
        }
        .confirmationDialog("删除此自定义预设？", isPresented: Binding(
            get: { audioStore.removePreset != nil },
            set: { if !$0 { audioStore.removePreset = nil } }
        ), titleVisibility: .visible) {
            if let preset = audioStore.removePreset {
                Button("删除「\(preset.name)」", role: .destructive) {
                    audioStore.deletePreset(preset.id); audioStore.removePreset = nil
                }
            }
            Button("取消", role: .cancel) { audioStore.removePreset = nil }
        }
    }

    private var statusSection: some View {
        Section("OplusAudioX 运行状态") {
            HStack(spacing: 10) {
                Circle()
                    .fill(statusDotColor)
                    .frame(width: 9, height: 9)
                Text(audioStore.availability.summaryLabel)
                    .fontWeight(.medium)
                if let st = audioStore.status, st.alive {
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(st.ioRunning ? "播放中" : "空闲（0% 占用）")
                        .foregroundStyle(st.ioRunning ? .green : .secondary)
                }
                Spacer()
                Button {
                    audioStore.refresh()
                } label: {
                    Label("刷新", systemImage: "arrow.clockwise")
                }
                .disabled(audioStore.isBusy)
            }

            if let st = audioStore.status, st.alive {
                HStack {
                    Text("当前生效模式")
                    Spacer()
                    Text(audioStore.bypass ? "已旁路（关闭音效）" :
                         (st.equalizer?.profile == .warm ? "暖声 EQ" : st.equalizer?.profile == .custom ? "独立 EQ" : (st.scene?.title ?? audioStore.activeScene.title) + (st.equalizer?.profile == .native ? "＋自定义 EQ" : "")))
                        .foregroundStyle(audioStore.bypass ? .orange : .primary)
                }
                if let lvl = st.volLevel {
                    HStack {
                        Text("动态音量档位")
                        Spacer()
                        Text("lvl\(lvl)")
                            .monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
                if !st.version.isEmpty {
                    HStack {
                        Text("DSP 算法版本")
                        Spacer()
                        Text(st.version)
                            .monospaced()
                            .foregroundStyle(.secondary)
                    }
                }
            } else if audioStore.availability == .notInstalled {
                Text("未检测到 `/usr/local/bin/opd-audiox-ctl`。请先在宿主机提取本机原厂 OplusAudioX 文件（`bash scripts/extract_vendor_fw.sh --audiox`），并在平板构建安装 `tools/tablet/OPDAudioX`。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else {
                Text("已检测到 `opd-audiox-ctl`，但 `opd-audioxd` 服务当前未回报在线状态。请检查 `/tmp/opd-audioxd.log` 或重新执行 `tools/tablet/OPDAudioX/install.sh`。")
                    .font(.caption)
                    .foregroundStyle(.orange)
            }

            if let msg = audioStore.feedbackMessage, !msg.isEmpty {
                Label(msg, systemImage: audioStore.feedbackIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                    .font(.caption)
                    .foregroundStyle(audioStore.feedbackIsError ? .orange : .green)
            }
        }
    }

    private var effectAndRouteSection: some View {
        Section("音效开关与输出设备") {
            Toggle("启用 OplusAudioX 音效处理", isOn: effectEnabledBinding)
                .disabled(!canControlDaemon)

            Text(audioStore.bypass
                 ? "当前处于旁路对比（Bypass ON）：音频经虚拟设备透明直通，便于实时 A/B 对比开启前后的听感差异。"
                 : "实时生效，无需停止播放。关闭开关可立即切入旁路直通进行 A/B 听感对比。")
                .font(.caption)
                .foregroundStyle(.secondary)

            HStack {
                Text("当前系统默认输出")
                Spacer()
                Text(audioStore.outputRoute.displayName)
                    .foregroundStyle(audioStore.outputRoute.isAudioX ? .green : .secondary)
            }

            HStack(spacing: 10) {
                Button {
                    audioStore.selectOutput(useAudioX: true)
                } label: {
                    Label("OplusAudioX 虚拟扬声器", systemImage: "hifispeaker.2.fill")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent)
                .tint(audioStore.outputRoute.isAudioX ? .accentColor : .secondary.opacity(0.35))
                .disabled(!canControlDaemon)

                Button {
                    audioStore.selectOutput(useAudioX: false)
                } label: {
                    Label("原生直通扬声器", systemImage: "speaker.wave.2")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.bordered)
                .disabled(!canControlDaemon)
            }

            if case .other(let devName) = audioStore.outputRoute {
                Text("当前默认输出为外部设备「\(devName)」。点击上方按钮可一键切回平板扬声器链路。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else if audioStore.outputRoute.isRawSpeaker {
                Text("当前系统音频走原生直通扬声器（已停用 AudioX 虚拟设备），点击上方「OplusAudioX 虚拟扬声器」可立即启用音效链路。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private var equalizerSection: some View {
        Section("十段均衡器") {
            if let config = audioStore.equalizer {
                Picker("音效配置", selection: Binding(
                    get: { audioStore.equalizer?.profile ?? .native },
                    set: { profile in if let current = audioStore.equalizer { audioStore.updateEQ(current.selecting(profile)) } }
                )) {
                    ForEach(OPDAudioEQProfile.allCases.filter { profile in
                        if profile == .warm { return config.profile == .warm } // older daemon
                        return profile != .native || audioStore.status?.nativeEQSupported == true
                    }) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                .disabled(!canControlDaemon)

                GeometryReader { proxy in
                    let bandWidth = proxy.size.width / 10.0
                        HStack(spacing: 0) {
                            ForEach(0..<10, id: \.self) { i in
                                VStack(spacing: 6) {
                                    Text(String(format: "%+.1f", config.displayGains[i]))
                                        .font(.caption.monospacedDigit())
                                    OPDVerticalEQSlider(value: Binding(
                                        get: { audioStore.equalizer?.displayGains[i] ?? 0 },
                                        set: { gain in
                                            if let next = audioStore.equalizer?.adjusting(band: i, gain: gain) {
                                                audioStore.updateEQ(next, debounce: true)
                                            }
                                        }
                                    ), enabled: canControlDaemon, label: "\(OPDAudioEQConfig.frequencies[i]) Hz")
                                    .frame(width: min(36, bandWidth), height: 132)
                                    Text(OPDAudioEQConfig.frequencies[i])
                                        .font(.caption.monospaced()).foregroundStyle(.secondary)
                                }.frame(width: bandWidth)
                            }
                        }
                }.frame(height: 180)
                HStack {
                    Text("±12 dB · 拖动立即调整")
                        .font(.caption).foregroundStyle(.secondary)
                    Spacer()
                    if let db = audioStore.status?.eqPreampDB, config.profile != .stock {
                        Text(String(format: "自动余量 %.1f dB", db))
                            .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                    }
                    Button("归零") {
                        var next = config.selecting(config.profile == .native ? .native : .custom); next.gains = OPDAudioEQConfig.flatGains
                        audioStore.updateEQ(next)
                    }.disabled(!canControlDaemon)
                }
                Text(config.profile == .native
                     ? "场景＋EQ：替换原厂场景的十段 GEQ，保留动态压缩、空间音效与扬声器校准。选择下方场景后仍使用你的 EQ。"
                     : config.profile == .stock
                     ? "原厂：使用完整 OplusAudioX DSP。若想保留场景并调整 EQ，请选择「场景＋EQ」。"
                     : "独立 EQ 使用本地十段 EQ，替代原厂 DSP；自动预留增益余量。")
                    .font(.caption).foregroundStyle(.secondary)
                if audioStore.bypass || !audioStore.outputRoute.isAudioX {
                    Label("配置会保存，但只有启用音效并选择 OplusAudioX 虚拟扬声器才会听到 EQ。", systemImage: "info.circle")
                        .font(.caption).foregroundStyle(.orange)
                }

                if audioStore.status?.effectiveVolumeMapping == "stock" {
                    Text("当前设备不支持所需的原生 dB 转换，已安全回退为原厂音量曲线。")
                        .font(.caption).foregroundStyle(.orange)
                }

                Text("内置预设 · 场景＋EQ").font(.caption).foregroundStyle(.secondary)
                ForEach(OPDAudioBuiltInPreset.allCases, id: \.self) { preset in
                    Button {
                        audioStore.updateEQ(preset.configuration)
                    } label: {
                        Label(preset.title, systemImage: config == preset.configuration ? "checkmark.circle.fill" : "slider.horizontal.3")
                    }
                    .disabled(!canControlDaemon || audioStore.status?.nativeEQSupported != true)
                }
                HStack {
                    TextField("预设名称", text: $audioStore.presetName)
                    Button("保存 / 更新") {
                        audioStore.savePreset(name: audioStore.presetName)
                    }.disabled(audioStore.presetName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                }
                ForEach(audioStore.presets) { preset in
                    HStack {
                        Button {
                            audioStore.selectPreset(preset); audioStore.presetName = preset.name
                        } label: {
                            Label(preset.name, systemImage: config.profile.hasUserGains && preset.gains == config.gains ? "checkmark.circle.fill" : "slider.horizontal.3")
                        }.buttonStyle(.plain).disabled(!canControlDaemon)
                        Spacer()
                        Button(role: .destructive) { audioStore.removePreset = preset } label: {
                            Image(systemName: "trash")
                        }.buttonStyle(.borderless).help("删除预设")
                    }
                }
                HStack {
                    Button("导入配置…") { audioStore.importEQ() }.disabled(!canControlDaemon)
                    Button("导出配置…") { audioStore.exportEQ(name: audioStore.presetName.trimmingCharacters(in: .whitespacesAndNewlines)) }
                    Spacer()
                    if audioStore.eqApplying { ProgressView().controlSize(.small) }
                }
                if let feedback = audioStore.eqFeedback {
                    Text(feedback).font(.caption).foregroundStyle(audioStore.eqFeedbackError ? .orange : .green)
                }
            } else {
                Text("需更新 OPDAudioX 后台服务与控制工具才能使用实时均衡器；旧版音效仍可正常使用。")
                    .font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private var sceneSelectionSection: some View {
        Section("音效模式（实时切换）") {
            ForEach(OPDAudioXScene.allCases) { scene in
                let isSelected = (audioStore.activeScene == scene && !audioStore.bypass && (audioStore.equalizer?.profile ?? .stock).usesVendorDSP)
                Button {
                    audioStore.selectScene(scene)
                } label: {
                    HStack(spacing: 12) {
                        Image(systemName: scene.symbol)
                            .font(.system(size: 15, weight: .medium))
                            .foregroundStyle(isSelected ? Color.accentColor : Color.secondary)
                            .frame(width: 22)

                        VStack(alignment: .leading, spacing: 2) {
                            Text(scene.title)
                                .foregroundStyle(.primary)
                                .fontWeight(isSelected ? .semibold : .regular)
                            Text(scene.subtitle)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }

                        Spacer()

                        if isSelected {
                            Image(systemName: "checkmark.circle.fill")
                                .foregroundStyle(Color.accentColor)
                        }
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .disabled(!canControlDaemon || !(audioStore.equalizer?.profile ?? .stock).usesVendorDSP)
            }

            Text(!(audioStore.equalizer?.profile ?? .stock).usesVendorDSP ?
                 "原厂 DSP 场景仅在「原厂」或「场景＋EQ」配置下生效。" :
                 "点选任意模式将立即生效并自动关闭旁路状态，无需停止当前播放的音乐或视频。")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }

    private var smartPASection: some View {
        Section("底层功放链路（只读）") {
            HStack {
                Text("TFA9866 功放模式")
                Spacer()
                Text(audioStore.smartPA.modeLabel)
                    .foregroundStyle(audioStore.smartPA.enabled ? .green : .secondary)
            }
            if !audioStore.smartPA.rawSummary.isEmpty {
                Text(audioStore.smartPA.rawSummary)
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
            }
        }
    }

    private var statusDotColor: Color {
        switch audioStore.availability {
        case .ready:         return audioStore.bypass ? .orange : .green
        case .daemonStopped: return .orange
        case .notInstalled:  return .secondary
        }
    }
}
