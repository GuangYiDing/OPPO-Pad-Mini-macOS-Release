// SPDX-License-Identifier: BSD-2-Clause-Patent
import Carbon.HIToolbox
import Cocoa
import Combine
import CoreWLAN
import IOKit.ps
import Network

@MainActor
private final class SideDockResources {
    var idleDimTimer: Timer?
    var minuteTimer: Timer?
    var minuteTimerGen: UInt64 = 0
    var statusRefreshTimer: Timer?
    var wifiMonitor: NWPathMonitor?

    func invalidateMinuteTimer() {
        minuteTimerGen &+= 1
        minuteTimer?.invalidate()
        minuteTimer = nil
    }

    func invalidateTimers() {
        idleDimTimer?.invalidate()
        idleDimTimer = nil
        invalidateMinuteTimer()
        statusRefreshTimer?.invalidate()
        statusRefreshTimer = nil
    }

    func cancelWifi() {
        wifiMonitor?.cancel()
        wifiMonitor = nil
    }

    func cleanupAll() {
        invalidateTimers()
        cancelWifi()
    }

    isolated deinit {
        cleanupAll()
    }
}

// MARK: - Hardware Camera-Side Duo Bar Controller

@MainActor
protocol DuoContextKeys: AnyObject {
    var onChange: (() -> Void)? { get set }
    var scene: DuoBarScene { get }
    func refresh()
    func stop()
    func perform(index: Int, revision: UInt64)
}

@MainActor
struct DuoDesktopServices {
    let cancelMenu: @MainActor () -> Void
    let setMenuAutoHide: @MainActor (Bool) -> Void
    let retireLegacyApps: @MainActor () async -> [DuoRetirementIssue]
}

@MainActor
final class OPDSideDockController: ObservableObject {
    private let isLoginWindowSession: Bool
    private let resources = SideDockResources()
    private let desktopServices: DuoDesktopServices?
    private let hardwareDuo = OPDHardwareDuoBarClient()
    private let morePanel = OPDSideDockMorePanel()
    private let modifiers = DuoModifierPanel()
    private let focus = DuoFocusMonitor()
    private let contextKeys: (any DuoContextKeys)?

    private var status = DuoDockStatus()
    private var lastSnapshot: FullScreenSnapshot = .none
    private var onConsoleSession = true
    private var screensAsleep = false
    private var hardwareScreenOff = false
    private var desktopRunning = false
    private var lockScreenHosted = false
    private var lockScreenSuspended = false
    private var lockScreenShowKeyboardButton = false
    private var activeMode: DuoHardwareBarMode?
    private var isDimmed = false
    private var hardwareDuoOverlayVisible = false
    private var lastPresentFailed = false
    private var retryConnection: DispatchWorkItem?
    private var retryDelay: TimeInterval = 1
    private let retirement = DuoLegacyRetirement()
    private var burnInMinuteTick = 0
    private var lastReportedLockToggleSuppressed = false
    private var lastDisplayTopology: DuoDisplayTopologySignature?

    private let wifiQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.dock.wifi", qos: .utility)

    private static let timeFormatter: DateFormatter = {
        let f = DateFormatter()
        f.dateFormat = "HH:mm"
        return f
    }()

    @Published private(set) var retirementFailures: [DuoRetirementIssue] = []

    @Published private(set) var barStatus: OPDDuoBarStatus?
    private var requests = DuoBarRequestState()
    private var authorization: OPDBarAuthorization?
    private var retryStatus: DispatchWorkItem?
    @Published private(set) var barRequestPending = false
    @Published private(set) var barRequestError: String?

    // Older daemons do not know about the switch. Keep their existing hardware discovery.
    private var barEnabled: Bool { requests.enabled }

    var desktopRequested: Bool { barEnabled && (desktopEnabled || isEnabled) }

    @Published var isEnabled: Bool {
        didSet {
            guard !isLoginWindowSession else { return }
            UserDefaults.standard.set(isEnabled, forKey: OPDSideDockDefaults.dockEnabled)
            settingsChanged?()
        }
    }

    @Published var desktopEnabled: Bool {
        didSet {
            guard !isLoginWindowSession else { return }
            UserDefaults.standard.set(desktopEnabled, forKey: OPDSideDockDefaults.desktopEnabled)
            settingsChanged?()
        }
    }

    @Published var lockScreenEnabled: Bool {
        didSet {
            guard oldValue != lockScreenEnabled else { return }
            if !isLoginWindowSession {
                UserDefaults.standard.set(lockScreenEnabled, forKey: OPDSideDockDefaults.lockScreenEnabled)
            }
            settingsChanged?()
            reconcile()
        }
    }

    @Published var hideDuplicates: Bool {
        didSet {
            guard !isLoginWindowSession else { return }
            UserDefaults.standard.set(hideDuplicates, forKey: OPDSideDockDefaults.hideDuplicateIcons)
            syncDesktopIntegrations(desktopPresentation())
        }
    }

    @Published var desktopRail: DuoDesktopRail {
        didSet {
            guard !isLoginWindowSession, desktopRail != oldValue else { return }
            morePanel.hide()
            desktopRail.save(in: .standard)
            reconcile()
        }
    }

    @Published var indicators: OPDDockIndicators {
        didSet {
            guard !isLoginWindowSession, indicators != oldValue else { return }
            indicators.save(in: .standard)
            reconcile()
        }
    }

    @Published var autoHideMenuBarInLandscape: Bool {
        didSet {
            guard !isLoginWindowSession, oldValue != autoHideMenuBarInLandscape else { return }
            UserDefaults.standard.set(autoHideMenuBarInLandscape, forKey: OPDSideDockDefaults.autoHideMenuBarInLandscape)
            syncDesktopIntegrations(desktopPresentation())
        }
    }

    @Published var autoDimEnabled: Bool {
        didSet {
            guard !isLoginWindowSession, oldValue != autoDimEnabled else { return }
            UserDefaults.standard.set(autoDimEnabled, forKey: OPDSideDockDefaults.autoDim)
            if !autoDimEnabled {
                resources.idleDimTimer?.invalidate()
                resources.idleDimTimer = nil
                isDimmed = false
                if hardwareDuoOverlayVisible { reconcile() }
            } else if hardwareDuoOverlayVisible {
                scheduleIdleDimTimer()
            }
        }
    }

    @Published var burnInShiftEnabled: Bool {
        didSet {
            guard !isLoginWindowSession, oldValue != burnInShiftEnabled else { return }
            UserDefaults.standard.set(burnInShiftEnabled, forKey: OPDSideDockDefaults.burnInShift)
            if !burnInShiftEnabled {
                burnInMinuteTick = 0
            }
            reconcile()
        }
    }

    var settingsChanged: (() -> Void)?
    var onAction: ((DuoDesktopButton) -> Void)?
    var onSystemMenu: ((DuoSystemMenu) -> Void)?
    var onLockKeyboardToggle: (() -> Void)?
    var onLockBarSuppressionChanged: ((Bool) -> Void)?
    var onCoverageChanged: ((OPDSideDockCoverage) -> Void)?
    private var coverage = OPDSideDockCoverage()

    init(isLoginWindowSession: Bool, desktopServices: DuoDesktopServices?,
         makeContextKeys: (@MainActor (DuoFocusMonitor, DuoModifierPanel) -> any DuoContextKeys)?) {
        self.isLoginWindowSession = isLoginWindowSession
        self.desktopServices = isLoginWindowSession ? nil : desktopServices
        contextKeys = isLoginWindowSession ? nil : makeContextKeys?(focus, modifiers)
        if isLoginWindowSession {
            self.isEnabled = false
            self.desktopEnabled = false
            self.lockScreenEnabled = true
            self.hideDuplicates = false
            self.desktopRail = DuoDesktopRail(selected: [])
            self.indicators = OPDDockIndicators(clock: true, wifi: true, battery: true)
            self.autoHideMenuBarInLandscape = false
            self.autoDimEnabled = false
            self.burnInShiftEnabled = true
        } else {
            let ud = UserDefaults.standard
            self.isEnabled = ud.bool(forKey: OPDSideDockDefaults.dockEnabled)
            self.desktopEnabled = ud.bool(forKey: OPDSideDockDefaults.desktopEnabled)
            self.lockScreenEnabled = ud.object(forKey: OPDSideDockDefaults.lockScreenEnabled) == nil
                ? true
                : ud.bool(forKey: OPDSideDockDefaults.lockScreenEnabled)
            self.hideDuplicates = ud.bool(forKey: OPDSideDockDefaults.hideDuplicateIcons)
            self.desktopRail = OPDSideDockDefaults.desktopRail(in: ud)
            self.indicators = OPDDockIndicators.load(from: ud)
            self.autoHideMenuBarInLandscape = ud.bool(forKey: OPDSideDockDefaults.autoHideMenuBarInLandscape)
            self.autoDimEnabled = ud.bool(forKey: OPDSideDockDefaults.autoDim)
            self.burnInShiftEnabled = ud.bool(forKey: OPDSideDockDefaults.burnInShift)
        }
        hardwareDuo.focusRevision = { [weak focus] in focus?.revision ?? 0 }
        hardwareDuo.modifiers = modifiers
        hardwareDuo.onAction = { [weak self] action in
            self?.handleHardwareAction(action)
        }
        hardwareDuo.onInteraction = { [weak self] in
            self?.wakeFromIdleDim()
        }
        hardwareDuo.onPresentedTargetsChanged = { [weak self] in
            self?.syncPresentedLayout(notify: true)
        }
        hardwareDuo.onPresentFailed = { [weak self] in
            self?.handleHardwarePresentFailure()
        }
        // Reconcile a pending shutdown even when Touch Control restarts before the tablet.
        syncBarStatus()
    }

    func syncBarStatus(change: OPDDuoBarChange? = nil) {
        guard onConsoleSession, !barRequestPending else { return }
        let session = requests.generation
        retryStatus?.cancel()
        retryStatus = nil
        let prompt = OPDBarAuthorization()
        if change != nil {
            requests.beginWrite()
            authorization = prompt
        }
        barRequestPending = true
        barRequestError = nil
        Task {
            guard session == requests.generation else {
                if change != nil {
                    _ = requests.finishWrite(started: session)
                    authorization = nil
                    barRequestPending = false
                    syncBarStatus()
                }
                return
            }
            let reply = await Task.detached {
                OPDUpdaterDaemonClient.requestDuoBar(change: change, authorization: prompt)
            }.value
            if change != nil {
                authorization = nil
                if requests.finishWrite(started: session) {
                    barRequestPending = false
                    syncBarStatus()
                    return
                }
            }
            guard session == requests.generation else { return }
            defer { if session == requests.generation { barRequestPending = false } }
            if let reply, reply.ok, let status = reply.data {
                applyBarStatus(status)
                return
            }
            if reply?.error == "unknown_command" {
                requests.confirm(enabled: true)
                settingsChanged?()
                reconcile()
            }
            if reply?.error == "busy" {
                barRequestError = OPDL10n.s(en: "System Update is busy. Please retry.", zh: "系统更新正忙，请稍后重试。")
            } else if reply?.error == "unauthorized" {
                barRequestError = OPDL10n.s(en: "Administrator approval is required to save this change.",
                                            zh: "需要管理员授权才能保存这项更改。")
            } else if reply?.error == "unknown_command" || (reply == nil && change == nil) {
                barRequestError = OPDL10n.s(en: "Install or upgrade the background service in System Update, then retry.",
                                            zh: "请在「系统更新」中安装或升级后台更新服务，然后重试。")
            } else {
                barRequestError = reply?.detail ?? OPDL10n.s(en: "Could not confirm the camera-side bar setting.",
                                                           zh: "无法确认摄像头侧边栏设置。")
            }
            // The write can succeed before the reply or the final unmount fails.
            if change != nil {
                let check = await Task.detached { OPDUpdaterDaemonClient.requestDuoBar(change: nil) }.value
                guard session == requests.generation else { return }
                if let check, check.ok, let status = check.data { applyBarStatus(status); return }
            }
            if reply?.error != "unknown_command" {
                let delay = requests.readFailed()
                let retry = DispatchWorkItem { [weak self] in
                    guard let self, self.requests.generation == session else { return }
                    self.syncBarStatus()
                }
                retryStatus = retry
                DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(delay), execute: retry)
            }
        }
    }

    private func leaveBarSession() {
        authorization?.cancel()
        requests.changeSession()
        barStatus = nil
        barRequestError = nil
        retryStatus?.cancel()
        retryStatus = nil
        barRequestPending = requests.writing
    }

    private func applyBarStatus(_ status: OPDDuoBarStatus) {
        if status.checkedWrites != true {
            barRequestError = OPDL10n.s(en: "Update the background service to change this setting.",
                                        zh: "请升级后台更新服务后再更改此设置。")
        }
        let wasEnabled = barEnabled
        requests.confirm(enabled: status.enabled && status.active)
        barStatus = status
        retireLegacyAppsIfReady()
        guard wasEnabled != barEnabled else { return }
        settingsChanged?()
        reconcile()
    }

    private func scheduleConnectionRetry() {
        guard retryConnection == nil, DuoSideDockLifecyclePolicy.evaluate(makeLifecycleInput()).wantsHardwareConnection else { return }
        let retry = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.retryConnection = nil
            self.reconcile()
        }
        retryConnection = retry
        DispatchQueue.main.asyncAfter(deadline: .now() + retryDelay, execute: retry)
        retryDelay = min(retryDelay * 2, 30)
    }

    func setHardwareScreenOff(_ off: Bool) {
        guard hardwareScreenOff != off else { return }
        hardwareScreenOff = off
        if off {
            desktopServices?.cancelMenu()
        }
        if !lockScreenHosted { reconcile() }
    }

    func setScreensAsleep(_ asleep: Bool) {
        guard screensAsleep != asleep else { return }
        screensAsleep = asleep
        if !lockScreenHosted { reconcile() }
    }

    private func handleHardwarePresentFailure(notify: Bool = true) {
        syncFocusMonitoring(enabled: false)
        hardwareDuo.disconnect()
        scheduleConnectionRetry()
        lastPresentFailed = true
        activeMode = nil
        hardwareDuoOverlayVisible = false
        isDimmed = false
        resources.cleanupAll()
        hardwareDuo.setMouseEdgeBridgeEnabled(false)
        syncDesktopIntegrations(nil)
        notifyLockBarSuppression(false, emitCallback: notify)
    }

    func start(with snapshot: FullScreenSnapshot) {
        guard !isLoginWindowSession else { return }
        lastSnapshot = snapshot
        desktopRunning = true
        lastPresentFailed = false
        lastDisplayTopology = currentDisplayTopology()
        reconcile()
    }

    func stop() {
        guard desktopRunning else { return }
        desktopRunning = false
        lastSnapshot = .none
        desktopServices?.cancelMenu()
        reconcile()
    }

    /// Updates whether this session owns the foreground console display.
    /// Off-console sessions immediately disconnect from `Opd2515DuoBarService`
    /// so background timers can never overwrite the foreground console's shared
    /// pixel buffer or steal touch routing (`activeClient`).
    func setConsoleSessionActive(_ active: Bool) {
        guard onConsoleSession != active else { return }
        onConsoleSession = active
        leaveBarSession()
        if active {
            settingsChanged?()
            syncBarStatus()
            lastPresentFailed = false
        } else {
            desktopServices?.cancelMenu()
        }
        reconcile()
    }

    /// Synchronizes native lock-screen hosting (Aqua native lock screen or cold-boot
    /// root LoginWindow). Returns `true` when the hardware Duo bar is armed/active
    /// with the keyboard toggle so the caller should suppress the legacy floating
    /// left lock-screen toggle capsule.
    @discardableResult
    func syncLockScreenHost(
        active: Bool,
        suspended: Bool,
        showKeyboardButton: Bool,
        keyboardVisible: Bool
    ) -> Bool {
        lockScreenHosted = active
        lockScreenSuspended = active ? suspended : false
        lockScreenShowKeyboardButton = active ? showKeyboardButton : false
        status.keyboardVisible = keyboardVisible
        if active {
            desktopServices?.cancelMenu()
            if !suspended {
                lastPresentFailed = false
            }
        }
        reconcile(notifySuppressionChange: false)
        return lastReportedLockToggleSuppressed
    }

    func restoreSystemStateOnShutdown() {
        onConsoleSession = false
        leaveBarSession()
        retryConnection?.cancel()
        retryConnection = nil
        desktopRunning = false
        lockScreenHosted = false
        lockScreenSuspended = false
        lockScreenShowKeyboardButton = false
        activeMode = nil
        hardwareDuoOverlayVisible = false
        lastPresentFailed = false
        isDimmed = false
        lastReportedLockToggleSuppressed = false
        resources.cleanupAll()
        hardwareDuo.disconnect()
        syncFocusMonitoring(enabled: false)
        desktopServices?.cancelMenu()
        syncDesktopIntegrations(nil)
    }

    func update(for snapshot: FullScreenSnapshot) {
        lastSnapshot = snapshot
        reconcile()
    }

    private func currentDisplayTopology() -> DuoDisplayTopologySignature {
        let did = opdResolveBuiltinDisplayID()
        return DuoDisplayTopologySignature(
            displayID: did,
            bounds: CGDisplayBounds(did),
            rotationDeg: Int(CGDisplayRotation(did).rounded())
        )
    }

    func syncBuiltinRotation(_ rotation: Int) {
        guard hardwareDuoOverlayVisible, hardwareDuo.lastRotationDeg != rotation else { return }
        handleScreenParametersChanged()
    }

    func handleScreenParametersChanged() {
        let current = currentDisplayTopology()
        if !isLoginWindowSession,
           DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: lastDisplayTopology, current: current) {
            desktopServices?.cancelMenu()
            morePanel.hide()
        }
        lastDisplayTopology = current
        guard desktopRunning || lockScreenHosted else { return }
        lastPresentFailed = false
        reconcile(rotationDeg: current.rotationDeg)
    }

    // MARK: - Hardware Duo Bar Reconciliation

    private func liveSessionLockEvaluation() -> DuoSessionLockEvaluation {
        guard onConsoleSession else {
            return DuoSessionLockEvaluation.evaluate(
                .unknown, consoleSessionActive: false, isLoginWindowSession: isLoginWindowSession
            )
        }
        guard !isLoginWindowSession else {
            return DuoSessionLockEvaluation.evaluate(
                .unknown, consoleSessionActive: true, isLoginWindowSession: true
            )
        }
        let snapshot = OPDSessionLockSnapshot.fromCGSessionDictionary(
            CGSessionCopyCurrentDictionary() as? [String: Any]
        )
        return DuoSessionLockEvaluation.evaluate(
            snapshot, consoleSessionActive: true, isLoginWindowSession: false
        )
    }

    private func makeLifecycleInput() -> DuoSideDockLifecycleInput {
        let sessionEval = liveSessionLockEvaluation()
        return DuoSideDockLifecycleInput(
            barEnabled: barEnabled,
            onConsoleSession: sessionEval.onConsoleSession,
            desktopRunning: desktopRunning,
            desktopEnabled: desktopEnabled,
            fullScreenEnabled: isEnabled,
            isFullScreen: lastSnapshot.isFullScreen,
            secureInputProtected: IsSecureEventInputEnabled()
                || sessionEval.desktopSessionProtected
                || (!isLoginWindowSession && OPDCurtainLockController.shared.isLocked),
            lockScreenHosted: lockScreenHosted,
            lockScreenEnabled: lockScreenEnabled,
            lockScreenSuspended: lockScreenSuspended,
            lockScreenShowKeyboardButton: lockScreenShowKeyboardButton,
            isLoginWindowSession: isLoginWindowSession,
            hardwareConnected: hardwareDuo.isConnected,
            lastPresentFailed: lastPresentFailed,
            screensAsleep: screensAsleep,
            hardwareScreenOff: hardwareScreenOff
        )
    }

    private func notifyLockBarSuppression(_ suppressed: Bool, emitCallback: Bool) {
        let changed = (suppressed != lastReportedLockToggleSuppressed)
        lastReportedLockToggleSuppressed = suppressed
        if changed && emitCallback {
            onLockBarSuppressionChanged?(suppressed)
        }
    }

    private func syncFocusMonitoring(enabled: Bool) {
        guard enabled != (focus.onChange != nil) else { return }
        if enabled {
            // Start/stop invalidate synchronously within this reconciliation.
            focus.start()
            focus.onChange = { [weak self] in
                guard let self else { return }
                self.morePanel.hide()
                self.modifiers.hide()
                self.contextKeys?.refresh()
                self.reconcile()
            }
            // Playback changes invalidate scene actions, but the panel still owns the same focus.
            contextKeys?.onChange = { [weak self] in self?.reconcile() }
        } else {
            focus.onChange = nil
            focus.stop()
            contextKeys?.onChange = nil
            contextKeys?.stop()
        }
    }

    private func reconcile(notifySuppressionChange: Bool = true, rotationDeg: Int? = nil) {
        var plan = DuoSideDockLifecyclePolicy.evaluate(makeLifecycleInput())
        if !plan.wantsHardwareConnection {
            retryConnection?.cancel()
            retryConnection = nil
            retryDelay = 1
        } else if !hardwareDuo.isConnected && retryConnection == nil {
            if !hardwareDuo.connectIfAvailable(enableMouseBridge: plan.allowMouseEdgeBridge) {
                scheduleConnectionRetry()
            }
            plan = DuoSideDockLifecyclePolicy.evaluate(makeLifecycleInput())
        }

        syncFocusMonitoring(enabled: plan.activeMode == .desktop)

        guard plan.wantsHardwareConnection else {
            activeMode = nil
            hardwareDuoOverlayVisible = false
            isDimmed = false
            resources.cleanupAll()
            if hardwareDuo.isConnected {
                hardwareDuo.disconnect()
            }
            syncDesktopIntegrations(nil)
            notifyLockBarSuppression(false, emitCallback: notifySuppressionChange)
            return
        }

        hardwareDuo.setMouseEdgeBridgeEnabled(plan.allowMouseEdgeBridge)

        guard plan.shouldPresentOverlay, let mode = plan.activeMode else {
            let wasVisible = hardwareDuoOverlayVisible
            activeMode = plan.activeMode
            hardwareDuoOverlayVisible = false
            isDimmed = false
            resources.cleanupAll()
            if wasVisible {
                hardwareDuo.disableOverlay()
            }
            if !hardwareDuo.isConnected {
                scheduleConnectionRetry()
            }
            syncDesktopIntegrations(nil)
            notifyLockBarSuppression(
                hardwareDuo.isConnected && plan.suppressesFloatingLockToggle,
                emitCallback: notifySuppressionChange
            )
            return
        }

        let modeChanged = (activeMode != mode)
        let becameVisible = !hardwareDuoOverlayVisible
        let previousDimmed = isDimmed
        if modeChanged {
            isDimmed = false
            resources.idleDimTimer?.invalidate()
            resources.idleDimTimer = nil
        }

        let rotDeg = rotationDeg ?? Self.currentBuiltinRotationDeg()

        if indicators.clock {
            status.timeString = Self.timeFormatter.string(from: Date())
        }
        if indicators.battery && (becameVisible || !status.batteryKnown), let bat = readInternalBattery() {
            status.batteryPct = bat.pct
            status.batteryKnown = true
            status.isCharging = bat.charging
        }

        let effectiveButtons = DuoHardwareBarModePolicy.buttons(
            mode: mode,
            desktopButtons: desktopRail.buttons,
            showLockKeyboardButton: lockScreenShowKeyboardButton
        )
        let interactiveStatus = DuoHardwareBarModePolicy.statusSlotsInteractive(mode: mode)
        let desiredMouseBridge = DuoHardwareBarModePolicy.allowsMouseEdgeBridge(
            mode: mode, isLoginWindowSession: isLoginWindowSession)

        var frameStatus = status
        if mode == .desktop {
            frameStatus.scene = contextKeys?.scene
        }
        let presented = hardwareDuo.renderAndPresent(
            status: frameStatus,
            buttons: effectiveButtons,
            indicators: indicators,
            rotationDeg: rotDeg,
            dimmed: isDimmed,
            burnInStep: burnInShiftEnabled ? burnInMinuteTick : nil,
            interactiveStatus: interactiveStatus,
            allowMouseEdgeBridge: desiredMouseBridge
        )
        guard presented else {
            handleHardwarePresentFailure(notify: notifySuppressionChange)
            return
        }

        lastPresentFailed = false
        activeMode = mode
        hardwareDuoOverlayVisible = true
        if modeChanged && previousDimmed {
            isDimmed = false
        }

        if indicators.clock || burnInShiftEnabled {
            if resources.minuteTimer == nil {
                scheduleMinuteTimer()
            }
        } else {
            resources.invalidateMinuteTimer()
        }

        if indicators.wifi {
            if resources.wifiMonitor == nil {
                startNetworkMonitor()
            }
        } else {
            resources.cancelWifi()
        }

        if indicators.showsGauge {
            if resources.statusRefreshTimer == nil {
                startVisibleStatusPolling()
            }
        } else {
            resources.statusRefreshTimer?.invalidate()
            resources.statusRefreshTimer = nil
        }

        if (becameVisible || modeChanged) && autoDimEnabled {
            scheduleIdleDimTimer()
        }

        syncPresentedLayout(notify: notifySuppressionChange)
    }

    private func syncPresentedLayout(notify: Bool) {
        let finalPlan = DuoSideDockLifecyclePolicy.evaluate(makeLifecycleInput())
        let ready = hardwareDuo.hasPresentedLayout
        // The tap drains captured releases while the next layout latches. Input
        // checks hasPresentedLayout before accepting any new desktop gesture.
        hardwareDuo.setMouseEdgeBridgeEnabled(finalPlan.allowMouseEdgeBridge)
        syncDesktopIntegrations(desktopPresentation(plan: finalPlan))
        let hidesToggle = finalPlan.hidesLockToggle(layoutReady: ready, targets: hardwareDuo.presentedTargets)
        notifyLockBarSuppression(hidesToggle, emitCallback: notify)
        if ready {
            retryDelay = 1
            retireLegacyAppsIfReady()
        }
    }

    private func desktopPresentation(plan: DuoSideDockLifecyclePlan? = nil) -> DuoDesktopPresentation {
        DuoDesktopPresentation(
            plan: plan ?? DuoSideDockLifecyclePolicy.evaluate(makeLifecycleInput()),
            layoutReady: activeMode == .desktop && hardwareDuoOverlayVisible && hardwareDuo.hasPresentedLayout,
            serviceEnabled: barStatus?.enabled == true,
            serviceActive: barStatus?.active == true
        )
    }

    private func syncDesktopIntegrations(_ presentation: DuoDesktopPresentation?) {
        if presentation?.keepsPanels != true {
            morePanel.hide()
            modifiers.hide()
        }
        guard let desktopServices else { return }
        let visible = presentation?.visible == true
        let next = OPDSideDockCoverage(targets: visible ? hardwareDuo.presentedTargets : [], hideDuplicates: hideDuplicates)
        if next != coverage {
            coverage = next
            onCoverageChanged?(next)
        }
        let shouldHideMenu = visible && !lastSnapshot.isFullScreen && desktopEnabled
            && autoHideMenuBarInLandscape && duoIsLandscapeRotation(Self.currentBuiltinRotationDeg())
        desktopServices.setMenuAutoHide(shouldHideMenu)
    }

    private static func currentBuiltinRotationDeg() -> Int {
        opdNormalizeRotationDeg(Int(CGDisplayRotation(opdResolveBuiltinDisplayID()).rounded()))
    }

    private var canUseDesktopActions: Bool {
        guard hardwareDuoOverlayVisible, activeMode == .desktop, desktopRunning,
              !isLoginWindowSession, onConsoleSession, !lockScreenHosted,
              !hardwareScreenOff, !screensAsleep,
              !IsSecureEventInputEnabled(), !OPDCurtainLockController.shared.isLocked else { return false }
        return OPDSessionLockSnapshot.fromCGSessionDictionary(
            CGSessionCopyCurrentDictionary() as? [String: Any]
        ) == .valid(onConsole: true, screenIsLocked: false)
    }

    func retireLegacyAppsIfReady(retry: Bool = false) {
        guard let desktopServices else { return }
        retirement.schedule(
            retry: retry,
            presentation: { self.desktopPresentation() },
            canUseDesktopActions: { self.canUseDesktopActions },
            retire: desktopServices.retireLegacyApps,
            report: { self.retirementFailures = $0 }
        )
    }

    func performShortcut(_ button: DuoDesktopButton) {
        guard canUseDesktopActions else { return }
        guard button.requiresFocusRevalidation else {
            DuoShortcutSender.perform(button, modifiers: modifiers)
            return
        }
        let expectedRevision = focus.revision
        focus.revalidate(expectedRevision: expectedRevision) { [weak self] snapshot in
            guard let self, self.canUseDesktopActions else { return }
            DuoShortcutSender.perform(button, modifiers: self.modifiers, expectedPid: snapshot.app.pid)
        }
    }

    func toggleModifiers() {
        guard canUseDesktopActions else { return }
        morePanel.hide()
        modifiers.toggle(rotation: hardwareDuo.lastRotationDeg)
    }

    func toggleMore() {
        guard canUseDesktopActions else { return }
        modifiers.hide()
        let revision = focus.revision
        morePanel.toggle(buttons: desktopRail.moreButtons, rotation: hardwareDuo.lastRotationDeg) { [weak self] button in
            guard let self, self.canUseDesktopActions, self.focus.revision == revision,
                  self.desktopRail.moreButtons.contains(button) else { return }
            self.onAction?(button)
        }
    }

    private func handleHardwareAction(_ action: DuoHardwareBarAction) {
        guard hardwareDuoOverlayVisible, let mode = activeMode else { return }
        guard DuoHardwareBarModePolicy.isActionAllowed(action, mode: mode) else { return }
        switch mode {
        case .lockScreen:
            guard lockScreenHosted, lockScreenEnabled, !lockScreenSuspended,
                  lockScreenShowKeyboardButton, action == .shortcut(.keyboard) else { return }
            wakeFromIdleDim()
            onLockKeyboardToggle?()
        case .desktop:
            guard canUseDesktopActions else { return }
            if action != .shortcut(.more) { morePanel.hide() }
            wakeFromIdleDim()
            switch action {
            case .scene(let index, let revision):
                guard let contextKeys, contextKeys.scene.actions.contains(action) else { return }
                desktopServices?.cancelMenu()
                contextKeys.perform(index: index, revision: revision)
            case .shortcut(let btn):
                onAction?(btn)
            case .statusClock:
                onAction?(.controlCenter)
            case .statusWifi:
                onSystemMenu?(.wifi)
            case .statusBattery:
                onSystemMenu?(.battery)
            }
        }
    }

    // MARK: - Optional Idle Dimming

    private func wakeFromIdleDim() {
        resources.idleDimTimer?.invalidate()
        resources.idleDimTimer = nil
        if isDimmed {
            isDimmed = false
            if hardwareDuoOverlayVisible { reconcile() }
        }
        if hardwareDuoOverlayVisible && autoDimEnabled {
            scheduleIdleDimTimer()
        }
    }

    private func scheduleIdleDimTimer() {
        resources.idleDimTimer?.invalidate()
        guard autoDimEnabled, hardwareDuoOverlayVisible else { return }
        resources.idleDimTimer = Timer.scheduledTimer(withTimeInterval: 4.5, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.autoDimEnabled, self.hardwareDuoOverlayVisible else { return }
                self.isDimmed = true
                self.reconcile()
            }
        }
    }

    // MARK: - System Status

    private func handleMinuteTick() {
        var needsSync = false
        if indicators.clock {
            let nextTime = Self.timeFormatter.string(from: Date())
            if nextTime != status.timeString {
                status.timeString = nextTime
                needsSync = true
            }
        }
        // Pause shift progression while user is actively interacting so leaving never jumps > 1 px.
        if burnInShiftEnabled && !hardwareDuo.isInteracting {
            burnInMinuteTick &+= 1
            needsSync = true
        }
        if needsSync && hardwareDuoOverlayVisible {
            reconcile()
        }
    }

    private func scheduleMinuteTimer() {
        resources.invalidateMinuteTimer()
        guard hardwareDuoOverlayVisible, indicators.clock || burnInShiftEnabled else { return }
        let gen = resources.minuteTimerGen
        let now = Date()
        let sec = Calendar.current.component(.second, from: now)
        let delay = max(1.0, TimeInterval(60 - sec) + 0.15)
        resources.minuteTimer = Timer.scheduledTimer(withTimeInterval: delay, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.resources.minuteTimerGen == gen,
                      self.hardwareDuoOverlayVisible,
                      self.indicators.clock || self.burnInShiftEnabled else { return }
                self.resources.minuteTimer = nil
                self.handleMinuteTick()
                self.scheduleMinuteTimer()
            }
        }
    }

    private func startVisibleStatusPolling() {
        resources.statusRefreshTimer?.invalidate()
        resources.statusRefreshTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.hardwareDuoOverlayVisible else { return }
                self.refreshSystemStatusNow()
            }
        }
        resources.statusRefreshTimer?.tolerance = 0.5
    }

    func updateControls(mode: UInt32, keyboardVisible: Bool, chargeLimitOn: Bool) {
        var next = status
        next.touchMode = mode
        next.keyboardVisible = keyboardVisible
        next.chargeLimitOn = chargeLimitOn
        applyStatus(next)
    }

    private func refreshSystemStatusNow() {
        var next = status
        if indicators.battery, let bat = readInternalBattery() {
            next.batteryPct = bat.pct
            next.batteryKnown = true
            next.isCharging = bat.charging
        }
        if indicators.wifi {
            let rssi = CWWiFiClient.shared().interface()?.rssiValue() ?? 0
            next.wifiSignalBars = duoWifiSignalBars(connected: next.wifiConnected, rssiDbm: rssi)
        }
        applyStatus(next)
    }

    private func startNetworkMonitor() {
        resources.cancelWifi()
        let monitor = NWPathMonitor(requiredInterfaceType: .wifi)
        monitor.pathUpdateHandler = { [weak self, weak monitor] path in
            let connected = (path.status == .satisfied)
            Task { @MainActor [weak self] in
                guard let self, let monitor, self.resources.wifiMonitor === monitor else { return }
                var next = self.status
                let rssi = CWWiFiClient.shared().interface()?.rssiValue() ?? 0
                next.wifiSignalBars = duoWifiSignalBars(connected: connected, rssiDbm: rssi)
                self.applyStatus(next)
            }
        }
        resources.wifiMonitor = monitor
        monitor.start(queue: wifiQueue)
    }

    private func readInternalBattery() -> (pct: Int, charging: Bool)? {
        guard let snapshot = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let list = IOPSCopyPowerSourcesList(snapshot)?.takeRetainedValue() as? [CFTypeRef] else {
            return nil
        }
        for ps in list {
            guard let desc = IOPSGetPowerSourceDescription(snapshot, ps)?.takeUnretainedValue() as? [String: Any],
                  (desc[kIOPSTypeKey] as? String) == kIOPSInternalBatteryType,
                  let cur = desc[kIOPSCurrentCapacityKey] as? Int,
                  let maxCap = desc[kIOPSMaxCapacityKey] as? Int,
                  maxCap > 0 else {
                continue
            }
            let pct = min(max(Int(round(Double(cur) * 100.0 / Double(maxCap))), 0), 100)
            let isCharging = (desc[kIOPSIsChargingKey] as? Bool) == true
            return (pct, isCharging)
        }
        return nil
    }

    private func applyStatus(_ next: DuoDockStatus) {
        guard next != status else { return }
        status = next
        if hardwareDuoOverlayVisible {
            reconcile()
        }
    }
}
