// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import IOKit.hid
import SwiftUI

@MainActor
final class OPDTouchEnhancements: NSObject, ObservableObject {
    private enum Keys {
        static let selection = "OPDSelectionMode"
        static let handles = "OPDSelectionHandles"
        static let tiling = "OPDThreeFingerWindowPull"
    }

    @Published var selectionMode = OPDSelectionMode(rawValue: UserDefaults.standard.string(forKey: Keys.selection) ?? "") ?? .off {
        didSet {
            UserDefaults.standard.set(selectionMode.rawValue, forKey: Keys.selection)
            reconcile()
        }
    }
    @Published var tilingEnabled = UserDefaults.standard.bool(forKey: Keys.tiling) {
        didSet {
            UserDefaults.standard.set(tilingEnabled, forKey: Keys.tiling)
            reconcile()
        }
    }
    @Published var showHandles = UserDefaults.standard.object(forKey: Keys.handles) as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(showHandles, forKey: Keys.handles)
            if !showHandles { handlesController.hide() }
        }
    }
    @Published private(set) var source: OPDPointerSource = .unknown
    @Published private(set) var trusted = AXIsProcessTrusted()
    @Published private(set) var pointerUnavailable = false
    private var protected = true
    private var lastListenAccess = false
    private var started = false
    private var directTouch = false
    private var observingSelection = false
    private var screenFrame: NSRect = .zero
    private var waitForLift = false
    private let bridge: OPDTouchBridge
    private let fullScreenManager = FullScreenManager()
    private lazy var fullScreenHandle = FullScreenHandleController()
    @Published private(set) var previewTarget: NSRunningApplication?
    private var previewObserver: NSObjectProtocol?
    weak var keyboard: OPDKeyboardController?
    private let inputMonitor = InputSourceMonitor()
    private let touchDetector = OPDSelectionTouchTracker()
    private let selectionMonitor = SelectionMonitor()
    private lazy var actionBar = ActionBarController()
    private lazy var handlesController = SelectionHandlesController()

    init(bridge: OPDTouchBridge) {
        self.bridge = bridge
        super.init()
    }

    func start() {
        guard !started else { return }
        started = true
        fullScreenManager.onStateChanged = { [weak self] snapshot in
            self?.fullScreenHandle.update(for: snapshot)
        }
        fullScreenHandle.onPlacementSelected = { [weak self] placement, pid, frame in
            self?.fullScreenManager.perform(placement: placement, preferredPid: pid, preferredScreenFrame: frame)
        }
        directTouch = bridge.mode == 1
        NotificationCenter.default.addObserver(self, selector: #selector(screenChanged),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
        let session = OPDSessionLockSnapshot.fromCGSessionDictionary(CGSessionCopyCurrentDictionary() as? [String: Any])
        protected = IsSecureEventInputEnabled() || session != .valid(onConsole: true, screenIsLocked: false)
        reconcile()
    }

    func stop() {
        started = false
        reconcile()
        NotificationCenter.default.removeObserver(self)
    }

    func syncMode() {
        let direct = bridge.mode == 1
        guard started, directTouch != direct else { return }
        directTouch = direct
        cancelTouches()
        reconcile()
    }

    func updateProtection(_ value: Bool) {
        guard started else { return }
        let protectionChanged = value != protected
        protected = value
        guard selectionMode != .off || tilingEnabled else { return }
        let allowed = AXIsProcessTrusted()
        let listenAccess = selectionMode == .automatic && CGPreflightListenEventAccess()
        guard protectionChanged || allowed != trusted || listenAccess != lastListenAccess else { return }
        lastListenAccess = listenAccess
        if allowed != trusted { trusted = allowed }
        reconcile()
    }

    func requestAccessibility() {
        let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    func requestInputMonitoring() {
        _ = CGRequestListenEventAccess()
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_ListenEvent") {
            NSWorkspace.shared.open(url)
        }
    }

    private func reconcile() {
        let available = started && !protected && trusted
        let wantsSelection = available && selectionMode != .off
        let wantsTiling = available && tilingEnabled && directTouch
        if wantsTiling != fullScreenManager.isEnabled {
            fullScreenManager.isEnabled = wantsTiling
            if !wantsTiling {
                cancelPreview()
                fullScreenHandle.hideImmediately()
            }
        }
        if wantsSelection != observingSelection {
            observingSelection = wantsSelection
            if wantsSelection {
                wireControllers()
                selectionMonitor.start()
            } else {
                selectionMonitor.setEnabled(false, skipExistingSelection: false)
                selectionMonitor.stop()
                touchDetector.reset()
                actionBar.hideImmediately()
                handlesController.hide(pointerTakeover: true)
            }
        }
        let detectPointer = wantsSelection && directTouch && selectionMode == .automatic
        if detectPointer {
            inputMonitor.start()
        } else {
            inputMonitor.stop()
        }
        pointerUnavailable = detectPointer && !inputMonitor.isRunning
        if wantsSelection { applySelectionMode() }
        let needsFrames = directTouch && (wantsSelection || wantsTiling)
        if needsFrames {
            screenFrame = opdBuiltinNSScreen(displayID: bridge.builtinDisplayID)?.frame ?? .zero
            bridge.onDirectTouchFrame = { [weak self] contacts, count, cancelled in
                guard let self else { return }
                if cancelled || self.waitForLift || IsSecureEventInputEnabled() {
                    if !self.waitForLift { self.cancelTouches() }
                    self.waitForLift = count > 0
                    return
                }
                let points = UnsafeBufferPointer(start: contacts, count: Int(count)).map { contact in
                    OPDTouchPoint(id: contact.contactID, position: CGPoint(
                        x: self.screenFrame.minX + contact.x * self.screenFrame.width,
                        y: self.screenFrame.maxY - contact.y * self.screenFrame.height))
                }
                self.receive(points)
            }
        } else {
            bridge.onDirectTouchFrame = nil
            waitForLift = false
        }
    }

    private func receive(_ points: [OPDTouchPoint]) {
        if fullScreenManager.isEnabled {
            fullScreenHandle.handleTouches(points, screenFrame: screenFrame)
        }
        if observingSelection { touchDetector.update(points) }
    }

    private func cancelTouches() {
        touchDetector.reset()
        inputMonitor.resetMotion()
        fullScreenHandle.cancelPull()
        if observingSelection { selectionMonitor.dismissSelection() }
    }

    @objc private func screenChanged() {
        cancelTouches()
        fullScreenHandle.hideImmediately()
        fullScreenManager.refreshNow()
        reconcile()
    }

    func rememberFrontWindow() {
        cancelPreview()
        guard fullScreenManager.isEnabled,
              let app = NSWorkspace.shared.frontmostApplication,
              app.processIdentifier != ProcessInfo.processInfo.processIdentifier else { return }
        previewTarget = app
    }

    private func cancelPreview() {
        previewTarget = nil
        if let previewObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(previewObserver)
            self.previewObserver = nil
        }
    }

    func presentWindowPanel() {
        guard fullScreenManager.isEnabled, let app = previewTarget, !app.isTerminated else { return }
        cancelPreview()
        let target = app.processIdentifier
        guard app.activate(options: []) else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22) { [weak self] in
            guard let self, self.fullScreenManager.isEnabled, !IsSecureEventInputEnabled(),
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == target,
                  let screen = opdBuiltinNSScreen() else { return }
            self.selectionMonitor.dismissSelection()
            self.fullScreenManager.refreshNow()
            self.fullScreenHandle.showPreview(for: target, on: screen)
            self.previewObserver = NSWorkspace.shared.notificationCenter.addObserver(
                forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main
            ) { [weak self] _ in
                MainActor.assumeIsolated {
                    self?.fullScreenHandle.hideImmediately()
                    self?.cancelPreview()
                }
            }
        }
    }

    private func applySelectionMode() {
        let current = directTouch ? inputMonitor.source : .pointer
        if current != source { source = current }
        let enabled = observingSelection && selectionMode.enablesSelection(source: current, directTouch: directTouch)
        guard enabled != selectionMonitor.isEnabled else { return }
        selectionMonitor.setEnabled(enabled, skipExistingSelection: selectionMode == .automatic)
        if !enabled {
            actionBar.hideImmediately()
            handlesController.hide(pointerTakeover: current == .pointer)
        }
    }

    private func wireControllers() {
        touchDetector.onTouchBegan = { [weak self] in
            guard let self, self.selectionMode == .automatic else { return }
            self.inputMonitor.touchBegan()
        }
        inputMonitor.onChange = { [weak self] in self?.applySelectionMode() }
        selectionMonitor.onPointerAction = { [weak self] event in
            guard let self else { return }
            let detector = self.touchDetector
            self.inputMonitor.trackpadAction(event, touchActive: detector.isAnyFingerDown,
                                             lastTouch: detector.lastTouchUptime)
        }
        handlesController.onSyntheticPointerMove = { [weak self] in self?.inputMonitor.resetMotion() }
        selectionMonitor.isPointInsideOwnUI = { [weak self] pt in
            guard let self else { return false }
            return self.actionBar.contains(cocoaPoint: pt)
                || self.handlesController.contains(cocoaPoint: pt)
                || self.fullScreenHandle.contains(cocoaPoint: pt)
                || (self.keyboard?.containsScreenPoint(pt) ?? false)
        }
        selectionMonitor.isDraggingHandle = { [weak self] in
            (self?.handlesController.isDragging ?? false) || (self?.fullScreenHandle.isInteracting ?? false)
        }
        selectionMonitor.isBarVisible = { [weak self] in self?.actionBar.isVisible ?? false }
        selectionMonitor.isWaitingForScroll = { [weak self] in
            self?.handlesController.isWaitingForScrollSettle ?? false
        }
        handlesController.canRestoreAfterScroll = { [weak self] in
            self?.selectionMonitor.canRestoreAfterScroll ?? false
        }
        selectionMonitor.hardwareTouchAnchorProvider = { [weak self] in
            guard let det = self?.touchDetector else {
                return (.zero, 0, false)
            }
            return (det.lastTouchAnchorCocoa, det.lastTouchUptime, det.isAnyFingerDown)
        }
        touchDetector.onSingleTouchLift = { [weak self] anchorCocoa, dragDist, duration, wasVertScroll in
            self?.selectionMonitor.handleDirectTouchLift(
                anchorCocoa: anchorCocoa,
                dragDist: dragDist,
                duration: duration,
                wasVerticalScroll: wasVertScroll
            )
        }
        touchDetector.onSingleFingerVerticalScroll = { [weak self] in
            self?.selectionMonitor.handleSingleFingerVerticalScroll()
        }
        touchDetector.onTwoFingerTouchBegan = { [weak self] in
            self?.selectionMonitor.handleTwoFingerTouchBegan()
        }
        selectionMonitor.onDismissRequested = { [weak self] in
            self?.actionBar.hideImmediately()
            self?.handlesController.hide()
        }
        selectionMonitor.onScrollPauseRequested = { [weak self] in
            self?.actionBar.hideImmediately()
            self?.handlesController.pausePanelsForScroll()
        }
        selectionMonitor.onSelectionDetected = { [weak self] barPt, isExact, snap in
            self?.presentSelectionUI(at: barPt, isExactBounds: isExact, snapshot: snap)
        }

        actionBar.onScrollOrGestureInterrupt = { [weak self] in
            self?.selectionMonitor.notifyScrollOrGesture()
        }
        handlesController.onScrollStarted = { [weak self] in
            self?.selectionMonitor.notifyScrollOrGesture()
        }
        handlesController.onScrollSettled = { [weak self] midTopPt in
            self?.selectionMonitor.refreshAfterScrollSettled(fallbackCocoaPt: midTopPt)
        }

        handlesController.onDragStarted = { [weak self] in
            self?.selectionMonitor.invalidateReads()
            self?.actionBar.hideImmediately()
        }
        handlesController.onDragFinished = { [weak self] midTopPt in
            self?.selectionMonitor.refreshAfterHandleDrag(fallbackCocoaPt: midTopPt)
        }
    }

    private func presentSelectionUI(at cocoaPt: NSPoint, isExactBounds: Bool, snapshot: SelectionSnapshot) {
        if showHandles, let geom = snapshot.handleGeometry {
            handlesController.show(geometry: geom)
        } else {
            handlesController.hide()
        }

        let copyAction = MenuAction(title: OPDL10n.s(en: "Copy", zh: "拷贝"), symbol: "doc.on.doc", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.copy)
        }
        let cutAction = MenuAction(title: OPDL10n.s(en: "Cut", zh: "剪切"), symbol: "scissors", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.cut)
        }
        let pasteAction = MenuAction(title: OPDL10n.s(en: "Paste", zh: "粘贴"), symbol: "doc.on.clipboard", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, action: KeySender.paste)
        }
        let searchAction = MenuAction(title: OPDL10n.s(en: "Search Web", zh: "搜索网页"), symbol: "magnifyingglass", keepOpenAfterTap: false) { [weak self] in
            self?.selectionMonitor.performAction(snapshot) { _ in KeySender.searchWeb(selectedText: snapshot.selectedText) }
        }
        let selectAllAction = MenuAction(title: OPDL10n.s(en: "Select All", zh: "全选"), symbol: "selection.pin.in.out", keepOpenAfterTap: true) { [weak self] in
            self?.selectionMonitor.performAction(snapshot, keepOpen: true, action: KeySender.selectAll)
        }

        var pillActions: [MenuAction] = []
        if snapshot.hasSelection {
            pillActions.append(copyAction)
            if snapshot.canCut { pillActions.append(cutAction) }
            if snapshot.canPaste { pillActions.append(pasteAction) }
            pillActions.append(selectAllAction)
            if let identity = snapshot.identity, !identity.text.isEmpty {
                pillActions.append(searchAction)
            }
        } else {
            if snapshot.canPaste { pillActions.append(pasteAction) }
            pillActions.append(selectAllAction)
        }

        actionBar.showPill(
            nearCocoaPoint: cocoaPt,
            isExactSelectionBounds: isExactBounds,
            pillActions: pillActions
        )
    }
}

private extension OPDPointerSource {
    var title: String {
        switch self {
        case .unknown: return OPDL10n.s(en: "Waiting for input", zh: "等待输入")
        case .touch: return OPDL10n.s(en: "Touchscreen", zh: "触摸屏")
        case .pointer: return OPDL10n.s(en: "Mouse / Trackpad", zh: "鼠标 / 触控板")
        }
    }
}

private extension OPDSelectionMode {
    var title: String {
        switch self {
        case .off: return OPDL10n.s(en: "Off", zh: "关闭")
        case .automatic: return OPDL10n.s(en: "Automatic", zh: "自动识别")
        case .always: return OPDL10n.s(en: "Always On", zh: "始终启用")
        }
    }
}

struct OPDTouchEnhancementSettings: View {
    @ObservedObject var enhancements: OPDTouchEnhancements

    var body: some View {
        Section(OPDL10n.s(en: "Touch Enhancements", zh: "触屏增强")) {
            Picker(OPDL10n.s(en: "Selection Toolbar", zh: "选字浮条"), selection: $enhancements.selectionMode) {
                ForEach(OPDSelectionMode.allCases, id: \.self) { mode in
                    Text(mode.title).tag(mode)
                }
            }
            if enhancements.selectionMode != .off {
                Toggle(OPDL10n.s(en: "Show Selection Handles", zh: "显示选区拉杆"), isOn: $enhancements.showHandles)
                if enhancements.selectionMode == .automatic {
                    LabeledContent(OPDL10n.s(en: "Current Input", zh: "当前输入"), value: enhancements.source.title)
                }
            }
            Toggle(OPDL10n.s(en: "Three-Finger Swipe Down in Full Screen", zh: "全屏三指下滑"), isOn: $enhancements.tilingEnabled)
            if enhancements.tilingEnabled {
                Text(OPDL10n.s(
                    en: "In direct touch mode, pull down to show window layouts. Pull farther to exit full screen.",
                    zh: "直触模式下，轻拉显示窗口排版，继续下拉退出全屏。"))
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            if (enhancements.selectionMode != .off || enhancements.tilingEnabled) && !enhancements.trusted {
                Button(OPDL10n.s(en: "Allow Accessibility Access…", zh: "开启设备控制和数据访问…")) {
                    enhancements.requestAccessibility()
                }
            }
            if enhancements.pointerUnavailable {
                Button(OPDL10n.s(en: "Allow Input Monitoring to Detect a Mouse…", zh: "开启输入监控以识别外接鼠标…")) {
                    enhancements.requestInputMonitoring()
                }
            }
        }
    }
}
