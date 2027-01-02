// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-AppKit preferences, shortcut ordering, menu-item matching, and
// menu-bar integration state for the hardware camera-side Duo bar.

import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

// Camera-side corners mirror the panel's opposite (native bottom) corners.
// A scaled macOS mode can have a 2x backing store and 2.5 panel pixels per point.
struct DuoCornerMask: Equatable {
    enum Corner { case topLeft, bottomLeft, topRight, bottomRight }

    let frame: CGRect
    let rotation: Int

    var corners: [Corner] {
        switch rotation {
        case 270: return [.topLeft, .bottomLeft]
        case 90:  return [.topRight, .bottomRight]
        case 180: return [.bottomLeft, .bottomRight]
        default:  return [.topLeft, .topRight]
        }
    }

    private var pixelsPerPoint: CGFloat { 1680 / min(frame.width, frame.height) }
    var span: CGFloat { ceil(180 / pixelsPerPoint) }

    func rect(for corner: Corner) -> CGRect {
        let left = corner == .topLeft || corner == .bottomLeft
        let top = corner == .topLeft || corner == .topRight
        return CGRect(x: left ? frame.minX : frame.maxX - span,
                      y: top ? frame.maxY - span : frame.minY, width: span, height: span)
    }

    // Row zero is the top of the image. Mirror first, then recover the two
    // native panel axes before choosing the asymmetric ColorOS contour.
    func pixels(for corner: Corner, side: Int) -> [UInt32] {
        let left = corner == .topLeft || corner == .bottomLeft
        let top = corner == .topLeft || corner == .topRight
        let landscape = rotation == 90 || rotation == 270
        let step = Double(span * pixelsPerPoint) / Double(side)
        var result = [UInt32](repeating: 0, count: side * side)
        for row in 0..<side {
            let dy = (Double(top ? row : side - 1 - row) + 0.5) * step - 0.5
            for col in 0..<side {
                let dx = (Double(left ? col : side - 1 - col) + 0.5) * step - 0.5
                let level = Self.transmission(x: landscape ? dy : dx, y: landscape ? dx : dy)
                result[row * side + col] = UInt32(((16 - level) * 255 + 8) / 16) << 24
            }
        }
        return result
    }

    // panel_mask.py scanline(bottom=True), with pixel indices measured from
    // the outside edge. The RC hardware uses 17 levels from black to clear.
    private static let edge = [47.56, 35.72, 27.02, 20.35, 15.18, 11.15, 8.00, 5.57, 3.72,
                               2.36, 1.35, 0.77, 0.24, -0.24, -0.56, -1.06, -1.63, -2.0, -3.0]
    private static let bottom = [47.56, 35.72, 27.02, 20.35, 15.18, 11.22, 8.14, 5.78, 4.02,
                                 2.68, 1.69, 1.10, 0.59, 0.12, -0.27, -0.56, -1.06, -1.3, -2.0]

    static func transmission(x: Double, y: Double) -> Int {
        guard x < 180, y < 170 else { return 16 }
        let along = max(x, y)
        guard along >= 35 else { return 0 }
        let samples = x > y ? bottom : edge
        let position = (along - 25) / 10
        let i = Int(position)
        let t = position - Double(i)
        let start = samples[i], end = samples[i + 1]
        let m0 = (end - samples[i - 1]) / 2
        let m1 = (samples[i + 2] - start) / 2
        let contour = start + (end - start) * t * t * (3 - 2 * t)
            + t * (1 - t) * ((1 - t) * m0 - t * m1)
        let sigma = 0.68 + 0.29 * exp(-(along - 35) / 20)
        let distance = (contour - min(x, y) - 0.5) / sigma
        let alpha = Int(127.5 * erfc(-distance / sqrt(2)) + 0.5)
        return (255 - alpha + 8) / 16
    }
}

// MARK: - Shortcuts & Menu Item Matching

#if canImport(ApplicationServices)
import ApplicationServices

// After dispatch, AX cannot distinguish a tracking menu from a lost reply.
// Never retry the press or report a definite failure for that case.
func opdMenuActionFailed(_ result: AXError) -> Bool {
    result != .success && result != .cannotComplete
}
#endif

/// Reserve taps in event order, before creating a Task. A later tap or a lock,
/// rotation or sleep invalidates even work that has not started running yet.
final class OPDSerialLatestTaskGate: @unchecked Sendable {
    final class Ticket: Sendable {
        fileprivate init() {}
    }

    private let lock = NSLock()
    private var pending: Ticket?
    private var active: (ticket: Ticket, task: Task<Void, Error>)?

    func reserve() -> Ticket {
        let ticket = Ticket()
        replacePending(with: ticket)
        return ticket
    }

    func cancelAll() {
        replacePending(with: nil)
    }

    /// Synchronously cancel reserved and in-flight operations when the hardware
    /// panel turns off, even if Aqua remains unlocked without workspace sleep.
    func handleHardwareScreenEdge(screenOff: Bool) {
        if screenOff {
            cancelAll()
        }
    }

    private func replacePending(with ticket: Ticket?) {
        let previous = lock.withLock {
            pending = ticket
            return active?.task
        }
        // Cancellation handlers may re-enter the gate.
        previous?.cancel()
    }

    func run(ticket: Ticket? = nil, _ operation: @escaping @Sendable () async throws -> Void) async throws {
        try Task.checkCancellation()
        let request = ticket ?? reserve()
        let previous = try lock.withLock {
            guard pending === request else { throw CancellationError() }
            return active?.task
        }

        // Only the pending ticket can install a task. Wait for cursor, overflow
        // and auto-hide cleanup, then re-check ownership after the suspension.
        _ = await previous?.result
        // Register cancellation before creating the child. It can begin work
        // immediately, even while the creator is still publishing its handle.
        try await withTaskCancellationHandler {
            let task = try lock.withLock {
                try Task.checkCancellation()
                guard pending === request else { throw CancellationError() }
                pending = nil
                let task = Task<Void, Error> { [weak self] in
                    defer { self?.clearActive() }
                    try Task.checkCancellation()
                    try await operation()
                }
                active = (request, task)
                return task
            }
            try await task.value
        } onCancel: {
            let task = self.lock.withLock {
                self.active?.ticket === request ? self.active?.task : nil
            }
            task?.cancel()
        }
    }

    private func clearActive() {
        lock.withLock { active = nil }
    }
}

struct DuoDisplayTopologySignature: Equatable, Sendable {
    let displayID: UInt32
    let bounds: CGRect
    let rotationDeg: Int

    init(displayID: UInt32, bounds: CGRect, rotationDeg: Int) {
        self.displayID = displayID
        self.bounds = bounds
        self.rotationDeg = DuoDisplayTopologySignature.normalizeQuadrant(rotationDeg)
    }

    static func normalizeQuadrant(_ rotationDeg: Int) -> Int {
        let mod = ((rotationDeg % 360) + 360) % 360
        return (((mod + 45) / 90) % 4) * 90
    }

    /// Returns `true` only when the built-in display identity, full display bounds, or
    /// rotation actually changed — NOT when `visibleFrame` shifts from toggling menu-bar
    /// auto-hide or when an unrelated touch gesture cancels.
    static func shouldCancelMenuBarOperation(
        previous: DuoDisplayTopologySignature?,
        current: DuoDisplayTopologySignature
    ) -> Bool {
        guard let previous else { return false }
        return previous != current
    }
}

enum DuoSystemMenu: String, Sendable {
    case clock = "com.apple.menuextra.clock"
    case wifi = "com.apple.menuextra.wifi"
    case battery = "com.apple.menuextra.battery"
}

/// Pre-dispatch guard for desktop system-menu AX operations.
struct DuoSystemMenuDispatchGuard: Equatable, Sendable {
    var secureInputEnabled: Bool = false
    var curtainLocked: Bool = false
    var hardwareScreenOff: Bool = false
    var onConsoleUnlocked: Bool = true

    var allowsDispatch: Bool {
        !secureInputEnabled && !curtainLocked && !hardwareScreenOff && onConsoleUnlocked
    }
}

enum DuoDesktopButton: String, CaseIterable, Hashable, Sendable {
    case keyboard, touchMode, layouts, controlCenter, notifications, systemSettings, spotlight
    case missionControl, showDesktop, switchApp, dock, menuBar, previousSpace, nextSpace
    case modifiers, escape, tab, enter, backspace, space
    case copy, paste, cut, undo, redo, selectAll
    case screenshot, captureArea, recordScreen
    case playPause, previousTrack, nextTrack, mute, volumeDown, volumeUp
    case brightnessDown, brightnessUp, rotationLock, more, settings

    static let builtins = allCases.filter { $0 != .more && $0 != .settings }

    var holdAction: Self? {
        switch self {
        case .escape: return .showDesktop
        case .keyboard: return .modifiers
        default: return nil
        }
    }

    /// Shortcuts that send keystrokes to the focused input target must revalidate
    /// live AX focus before dispatch.
    var requiresFocusRevalidation: Bool {
        switch self {
        case .escape, .tab, .enter, .backspace, .space,
             .copy, .paste, .cut, .undo, .redo, .selectAll:
            return true
        default:
            return false
        }
    }
}

/// Workspace/AX notifications invalidate a press immediately, even if both
/// destinations are unknown. A fallback poll only invalidates on a change.
struct DuoFocusState<Snapshot: Equatable> {
    private(set) var revision: UInt64 = 0
    private(set) var snapshot: Snapshot?

    mutating func invalidate() {
        revision &+= 1
        snapshot = nil
    }

    mutating func update(_ next: Snapshot?) -> Bool {
        guard snapshot != next else { return false }
        revision &+= 1
        snapshot = next
        return true
    }

    /// Revalidate a focus-sensitive dispatch right before sending input.
    /// Rejects dispatch if the revision moved, no target was captured, the live AX
    /// read failed (`nil`), or the live target differs from the captured snapshot.
    /// On a target mismatch or read failure at the expected revision, invalidates
    /// the stale cached snapshot.
    mutating func revalidate(expectedRevision: UInt64, liveSnapshot: Snapshot?) -> Bool {
        guard revision == expectedRevision else { return false }
        guard let captured = snapshot, let liveSnapshot, liveSnapshot == captured else {
            invalidate()
            return false
        }
        return true
    }

    mutating func validateDispatch(
        for button: DuoDesktopButton,
        expectedRevision: UInt64,
        readLiveSnapshot: () -> Snapshot?
    ) -> Bool {
        guard revision == expectedRevision else { return false }
        guard button.requiresFocusRevalidation else { return true }
        return revalidate(expectedRevision: expectedRevision, liveSnapshot: readLiveSnapshot())
    }
}

/// A frame binds each symbol to a slot and a single scene revision. The controller
/// alone owns the actual commands and revalidates the revision at dispatch.
struct DuoBarScene: Equatable, Sendable {
    static let maxActions = 3
    let revision: UInt64
    let symbols: [String]

    var actions: [DuoHardwareBarAction] {
        symbols.indices.prefix(Self.maxActions).map { .scene(index: $0, revision: revision) }
    }
}

enum DuoHardwareBarAction: Hashable, Sendable {
    case scene(index: Int, revision: UInt64)
    case shortcut(DuoDesktopButton)
    case statusClock
    case statusWifi
    case statusBattery

    /// Popup-opening desktop actions release the virtual pointer back to the main screen
    /// so the user can interact with the newly opened menu or popover immediately.
    var exitsMousePointerModeOnDesktop: Bool {
        switch self {
        case .scene, .statusClock, .statusWifi, .statusBattery:
            return true
        case .shortcut(let btn):
            switch btn {
            case .keyboard, .touchMode:
                return false
            default: return true
            }
        }
    }
}

struct DuoHitTarget: Equatable {
    let rect: CGRect // logical pixel coordinates (top-left origin)
    let action: DuoHardwareBarAction

    var shortcut: DuoDesktopButton? {
        guard !rect.isEmpty, case .shortcut(let button) = action else { return nil }
        return button
    }

    static func actionsChanged(from previous: [DuoHitTarget], to next: [DuoHitTarget]) -> Bool {
        previous.map(\.action) != next.map(\.action)
    }
}

enum DuoHardwareBarMode: Equatable, Sendable {
    case desktop
    case lockScreen
}

/// Only valid CGSession samples advance the poller's lock history.
struct DuoNativeUnlockWatch {
    private(set) var wasLocked = false

    mutating func shouldReconcile(onConsole: Bool, locked: Bool, nativeHosted: Bool) -> Bool {
        defer { wasLocked = onConsole && locked }
        // A notification can mount the keyboard between polls. Retry until the
        // host leaves, even if a second CGSession read rejected the first edge.
        return onConsole && !locked && (wasLocked || nativeHosted)
    }
}

/// Pure evaluation of a live `OPDSessionLockSnapshot` for the hardware Duo bar.
/// Separates foreground console ownership (required for both desktop and
/// lock-screen hosting) from desktop-session protection (which blocks `.desktop`
/// mode and mouse edge bridge without breaking `.lockScreen` hosting while
/// locked or unreadable).
struct DuoSessionLockEvaluation: Equatable, Sendable {
    let onConsoleSession: Bool
    let desktopSessionProtected: Bool

    static func evaluate(
        _ snapshot: OPDSessionLockSnapshot,
        consoleSessionActive: Bool = true,
        isLoginWindowSession: Bool = false
    ) -> DuoSessionLockEvaluation {
        guard consoleSessionActive else {
            return DuoSessionLockEvaluation(onConsoleSession: false, desktopSessionProtected: true)
        }
        guard !isLoginWindowSession else {
            return DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: false)
        }
        switch snapshot {
        case .valid(onConsole: true, screenIsLocked: false):
            return DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: false)
        case .valid(onConsole: true, screenIsLocked: true):
            return DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: true)
        case .valid(onConsole: false, screenIsLocked: _):
            return DuoSessionLockEvaluation(onConsoleSession: false, desktopSessionProtected: true)
        case .unknown:
            return DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: true)
        }
    }
}

/// Pure mapping from Hot Curtain Lock state onto the hardware Duo bar's lock-screen
/// hosting contract (`OPDSideDockController.syncLockScreenHost`). Mirrors the native
/// Aqua lock-screen path: while curtain-locked the bar hosts the lock screen
/// (keyboard-only, fail-closed); hosting is released completely on every unlock,
/// dismiss, or teardown path so the desktop Duo bar can never stay suppressed.
struct DuoCurtainLockHostPolicy: Equatable {
    let active: Bool
    let suspended: Bool
    let showKeyboardButton: Bool
    let keyboardVisible: Bool

    static func sync(
        curtainLocked: Bool,
        hardwareScreenOff: Bool,
        keyboardButtonAvailable: Bool
    ) -> DuoCurtainLockHostPolicy {
        DuoCurtainLockHostPolicy(
            active: curtainLocked,
            suspended: curtainLocked && hardwareScreenOff,
            showKeyboardButton: curtainLocked && keyboardButtonAvailable,
            keyboardVisible: false
        )
    }
}

/// Pure session-mode policy for the hardware camera-side Duo bar.
/// Enforces the lock-screen security boundary: on the lock screen, only
/// display-only status indicators and the virtual keyboard toggle are allowed;
/// all desktop shortcuts, menu-bar AX triggers, mouse edge bridge, and system
/// menu-bar auto-hide are strictly disabled.
enum DuoHardwareBarModePolicy {
    static func buttons(
        mode: DuoHardwareBarMode,
        desktopButtons: [DuoDesktopButton],
        showLockKeyboardButton: Bool
    ) -> [DuoDesktopButton] {
        switch mode {
        case .desktop:
            return desktopButtons
        case .lockScreen:
            return showLockKeyboardButton ? [.keyboard] : []
        }
    }

    static func statusSlotsInteractive(mode: DuoHardwareBarMode) -> Bool {
        mode == .desktop
    }

    static func isActionAllowed(_ action: DuoHardwareBarAction, mode: DuoHardwareBarMode) -> Bool {
        switch mode {
        case .desktop:
            return true
        case .lockScreen:
            return action == .shortcut(.keyboard)
        }
    }

    static func allowsMouseEdgeBridge(mode: DuoHardwareBarMode, isLoginWindowSession: Bool) -> Bool {
        mode == .desktop && !isLoginWindowSession
    }

    static func suppressesFloatingLockToggle(
        mode: DuoHardwareBarMode,
        lockBarActive: Bool,
        showLockKeyboardButton: Bool
    ) -> Bool {
        mode == .lockScreen && lockBarActive && showLockKeyboardButton
    }
}

struct DuoSideDockLifecycleInput: Equatable, Sendable {
    var barEnabled: Bool = true
    var onConsoleSession: Bool = true
    var desktopRunning: Bool = false
    var desktopEnabled: Bool = true
    var fullScreenEnabled: Bool = true
    var isFullScreen: Bool = false
    var secureInputProtected: Bool = false
    var lockScreenHosted: Bool = false
    var lockScreenEnabled: Bool = true
    var lockScreenSuspended: Bool = false
    var lockScreenShowKeyboardButton: Bool = true
    var isLoginWindowSession: Bool = false
    var hardwareConnected: Bool = false
    var lastPresentFailed: Bool = false
    var screensAsleep: Bool = false
    var hardwareScreenOff: Bool = false
}

struct DuoSideDockLifecyclePlan: Equatable, Sendable {
    let activeMode: DuoHardwareBarMode?
    let wantsHardwareConnection: Bool
    let shouldPresentOverlay: Bool
    let suppressesFloatingLockToggle: Bool
    let allowMouseEdgeBridge: Bool
    let allowDesktopIntegrations: Bool

    func hidesLockToggle(layoutReady: Bool, targets: [DuoHitTarget]) -> Bool {
        layoutReady && suppressesFloatingLockToggle && targets.contains { $0.shortcut == .keyboard }
    }
}

/// Pure lifecycle reconciliation policy deciding desktop vs. lock-screen ownership
/// for `OPDSideDockController`.
/// - Off-console sessions (Fast User Switching, background Aqua, resigning LoginWindow)
///   must immediately drop hardware ownership (`wantsHardwareConnection == false`) so
///   they never overwrite the foreground console's shared pixel buffer or hijack touch.
/// - Lock-screen hosting always takes precedence over desktop state (fail-closed) so
///   transient lock/unlock notification ordering races can never expose desktop shortcuts.
/// - Floating lock-toggle suppression requires both a live hardware connection and no
///   present failure, guaranteeing automatic fallback whenever DPU overlay is unavailable.
enum DuoSideDockLifecyclePolicy {
    static func evaluate(_ input: DuoSideDockLifecycleInput) -> DuoSideDockLifecyclePlan {
        guard input.barEnabled, input.onConsoleSession else {
            return DuoSideDockLifecyclePlan(
                activeMode: nil,
                wantsHardwareConnection: false,
                shouldPresentOverlay: false,
                suppressesFloatingLockToggle: false,
                allowMouseEdgeBridge: false,
                allowDesktopIntegrations: false
            )
        }

        if input.lockScreenHosted {
            guard input.lockScreenEnabled else {
                return DuoSideDockLifecyclePlan(
                    activeMode: nil,
                    wantsHardwareConnection: false,
                    shouldPresentOverlay: false,
                    suppressesFloatingLockToggle: false,
                    allowMouseEdgeBridge: false,
                    allowDesktopIntegrations: false
                )
            }
            let hardwareReady = input.hardwareConnected && !input.lastPresentFailed
            let shouldPresent = input.hardwareConnected && !input.lockScreenSuspended
            let suppressesToggle = DuoHardwareBarModePolicy.suppressesFloatingLockToggle(
                mode: .lockScreen,
                lockBarActive: hardwareReady,
                showLockKeyboardButton: input.lockScreenShowKeyboardButton
            )
            return DuoSideDockLifecyclePlan(
                activeMode: .lockScreen,
                wantsHardwareConnection: true,
                shouldPresentOverlay: shouldPresent,
                suppressesFloatingLockToggle: suppressesToggle,
                allowMouseEdgeBridge: false,
                allowDesktopIntegrations: false
            )
        }

        // Native and curtain hosts reconcile workspace/panel sleep via their own suspension state.
        // Desktop mode keeps independent gates on both workspace sleep and hardware panel power.
        guard !input.isLoginWindowSession, input.desktopRunning,
              !input.screensAsleep, !input.hardwareScreenOff else {
            return DuoSideDockLifecyclePlan(
                activeMode: nil,
                wantsHardwareConnection: false,
                shouldPresentOverlay: false,
                suppressesFloatingLockToggle: false,
                allowMouseEdgeBridge: false,
                allowDesktopIntegrations: false
            )
        }

        let modeEnabled = input.isFullScreen ? input.fullScreenEnabled : input.desktopEnabled
        let shouldPresent = input.hardwareConnected && !input.secureInputProtected && modeEnabled
        let presentedCleanly = shouldPresent && !input.lastPresentFailed
        return DuoSideDockLifecyclePlan(
            activeMode: shouldPresent ? .desktop : nil,
            wantsHardwareConnection: true,
            shouldPresentOverlay: shouldPresent,
            suppressesFloatingLockToggle: false,
            allowMouseEdgeBridge: presentedCleanly && DuoHardwareBarModePolicy.allowsMouseEdgeBridge(
                mode: .desktop, isLoginWindowSession: input.isLoginWindowSession),
            allowDesktopIntegrations: presentedCleanly
        )
    }
}

/// Menu-bar ownership waits for the hardware latch. Legacy app retirement
/// additionally requires explicit confirmation from a switch-aware daemon.
struct DuoDesktopPresentation {
    let visible: Bool
    let keepsPanels: Bool
    let canRetireLegacyApps: Bool

    init(plan: DuoSideDockLifecyclePlan, layoutReady: Bool, serviceEnabled: Bool, serviceActive: Bool) {
        visible = layoutReady && plan.allowDesktopIntegrations
        // A pending media frame changes button availability, not the panel target.
        keepsPanels = plan.allowDesktopIntegrations
        canRetireLegacyApps = visible && serviceEnabled && serviceActive
    }
}

struct DuoRetirementIssue: Hashable {
    let name: String
    let reason: String
}

@MainActor
final class DuoLegacyRetirement {
    private enum State { case waiting, running, attempted }
    private var state = State.waiting

    @discardableResult
    func schedule(
        retry: Bool,
        presentation: @escaping @MainActor () -> DuoDesktopPresentation,
        canUseDesktopActions: @escaping @MainActor () -> Bool,
        retire: @escaping @MainActor () async -> [DuoRetirementIssue],
        report: @escaping @MainActor ([DuoRetirementIssue]) -> Void
    ) -> Task<Void, Never>? {
        guard state != .running, retry || state == .waiting,
              presentation().canRetireLegacyApps else { return nil }
        // Reserve the attempt before another retry can queue a second task.
        state = .running
        return Task { @MainActor in
            // A lock, session change or replacement layout can intervene before this task starts.
            guard canUseDesktopActions(), presentation().canRetireLegacyApps else {
                state = .waiting
                return
            }
            report(await retire())
            state = .attempted
        }
    }
}

struct DuoStatusSlot: Equatable, Sendable {
    let action: DuoHardwareBarAction
    let center: CGPoint
    let hitRect: CGRect
    let haloSize: CGSize
    let isCapsuleHalo: Bool
}

struct DuoButtonSlot: Equatable, Sendable {
    let action: DuoHardwareBarAction
    let center: CGPoint
    let hitRect: CGRect
}

/// Pure OLED burn-in pixel-shift generator for the hardware Duo camera-side strip.
/// Uses two coprime odd-period triangle waves (1 px per minute) so consecutive steps never
/// jump by more than 1 px along either axis while visiting every 2D lattice point.
struct DuoBurnInShift: Equatable, Sendable {
    static let maxCrossPx: Int = 6
    static let maxAlongPx: Int = 8

    /// Maximum safe pixel-shift amplitude along the short axis for a given bar breadth.
    static func safeCrossAmplitude(forBreadth breadth: CGFloat) -> Int {
        min(maxCrossPx, max(0, Int(floor((breadth - 68) / 8.0))))
    }

    /// Maximum safe pixel-shift amplitude along the long axis for a given bar length.
    static func safeAlongAmplitude(forLength length: CGFloat) -> Int {
        length >= 1000 ? maxAlongPx : 0
    }

    /// Triangle wave of amplitude `amplitude` with odd period `4 * amplitude + 1`
    /// centered so step 0 starts at 0 and |wave(n+1) - wave(n)| <= 1 for all n.
    static func wave(step: Int, amplitude: Int) -> Int {
        guard amplitude > 0 else { return 0 }
        let span = amplitude * 2
        let period = span * 2 + 1
        // Reduce `step` modulo `period` first so Int.max / Int.min never overflow.
        let m = ((step % period) + amplitude + period) % period
        let idx = m <= span ? m : (period - m)
        return idx - amplitude
    }

    /// Returns the logical (dx, dy) pixel offset for the given minute step and canvas size.
    static func offset(step: Int, width: CGFloat, height: CGFloat) -> CGPoint {
        let vertical = height > width
        let crossAmp = safeCrossAmplitude(forBreadth: min(width, height))
        let alongAmp = safeAlongAmplitude(forLength: max(width, height))
        let cross = CGFloat(wave(step: step, amplitude: crossAmp))
        let along = CGFloat(wave(step: step, amplitude: alongAmp))
        return vertical ? CGPoint(x: cross, y: along) : CGPoint(x: along, y: cross)
    }
}

/// A departing console must cancel queued writes before notification delivery returns.
func duoObserveConsoleSession(
    _ name: Notification.Name, in center: NotificationCenter, perform: @escaping @MainActor () -> Void
) -> NSObjectProtocol {
    center.addObserver(forName: name, object: nil, queue: .main) { _ in
        MainActor.assumeIsolated { perform() }
    }
}

/// Cancel the local authorization prompt if its console session ends.
final class OPDBarAuthorization: @unchecked Sendable {
    private let lock = NSLock()
    private var process: Process?
    private var cancelled = false

    func cancel() {
        lock.lock()
        defer { lock.unlock() }
        cancelled = true
        if let process, process.isRunning { process.terminate() }
    }

    // Serialize cancellation with one nonblocking socket write, never with the reply.
    func sendIfActive(_ send: () -> Int) -> Int {
        lock.lock()
        defer { lock.unlock() }
        return cancelled ? -1 : send()
    }

    func start(_ prompt: Process) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !cancelled else { throw CancellationError() }
        try prompt.run()
        process = prompt
    }
}

/// A returning console must observe a pending write before issuing its next read.
struct DuoBarRequestState {
    private(set) var generation: UInt64 = 0
    private(set) var writing = false
    private(set) var retryDelay = 0
    private(set) var enabled = false

    mutating func confirm(enabled: Bool) {
        self.enabled = enabled
        retryDelay = 0
    }

    mutating func changeSession() {
        generation &+= 1
        enabled = false
        retryDelay = 0
    }

    mutating func beginWrite() { writing = true }

    mutating func finishWrite(started: UInt64) -> Bool {
        writing = false
        return started != generation
    }

    mutating func readFailed() -> Int {
        retryDelay = min(30, max(2, retryDelay * 2))
        return retryDelay
    }
}

/// Only the current presentation window may release a pending redraw.
struct DuoPresentationQueue {
    private(set) var generation: UInt64 = 0
    private(set) var scheduled = false
    private(set) var layoutChanged = false
    private var busyRetries = 0
    private(set) var waitingForLatch = false

    mutating func submitted() {
        busyRetries = 0
        waitingForLatch = layoutChanged
    }

    mutating func retryBusyFrame() -> Bool {
        guard busyRetries < 4 else { return false }
        busyRetries += 1
        return true
    }

    mutating func enqueue(layoutChanged: Bool) {
        if layoutChanged { waitingForLatch = false }
        self.layoutChanged = self.layoutChanged || layoutChanged
    }

    mutating func schedule() -> UInt64 {
        scheduled = true
        return generation
    }

    mutating func dequeue(_ ticket: UInt64) -> Bool {
        guard scheduled, ticket == generation else { return false }
        scheduled = false
        return true
    }

    mutating func invalidate() {
        generation &+= 1
        scheduled = false
        busyRetries = 0
        waitingForLatch = false
        layoutChanged = false
    }
}

/// Only one uninterrupted contact on a stable layout can issue a command.
struct DuoBarTouchPress {
    private var id: Int32?
    private var waitingForLift = false
    private var pressedRevision: UInt64 = 0
    private var pressedAt: TimeInterval = 0
    private(set) var action: DuoHardwareBarAction?

    var hasContact: Bool { id != nil || waitingForLift }

    static let holdInterval: TimeInterval = 0.5

    /// Earliest time at which `holdElapsed(allowHold:now:)` could fire if the contact
    /// stays put, so the host can arm one timer per press instead of polling.
    var holdDeadline: TimeInterval? {
        guard id != nil, !waitingForLift,
              case .shortcut(let key)? = action, key.holdAction != nil else { return nil }
        return pressedAt + Self.holdInterval
    }

    /// Fire the secondary action of a hold-capable button while the finger is still down.
    /// Marks the press as consumed so the later `lift()` stays quiet (fires exactly once).
    mutating func cancelIfDraggedOutside(_ hit: DuoHardwareBarAction?) {
        if hasContact && action != hit { cancelForLayoutChange(contactDown: true) }
    }

    mutating func holdElapsed(allowHold: Bool, revision: UInt64 = 0,
                              now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> DuoHardwareBarAction? {
        guard allowHold, revision == pressedRevision, let deadline = holdDeadline, now >= deadline,
              case .shortcut(let key) = action, let held = key.holdAction else { return nil }
        waitingForLift = true
        return .shortcut(held)
    }

    /// Return true when the pressed highlight needs to be redrawn.
    mutating func update(id: Int32, hit: DuoHardwareBarAction?, revision: UInt64 = 0,
                         contactCount: UInt32 = 1, now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> Bool {
        guard !waitingForLift else { return false }
        // A replacement finger can appear without an intervening empty frame.
        guard contactCount == 1, self.id == nil || self.id == id else {
            let wasPressed = action != nil
            cancelForLayoutChange(contactDown: true)
            return wasPressed
        }
        let started = self.id != nil
        if !started { pressedRevision = revision }
        self.id = id
        guard action != hit else { return false }
        // Sliding between fixed controls remains supported. A scene command
        // must be pressed and released on the same slot and revision.
        if started {
            switch (action, hit) {
            case (.scene?, _), (_, .scene?):
                cancelForLayoutChange(contactDown: true)
                return true
            default: break
            }
        }
        pressedAt = now
        action = hit
        return true
    }

    mutating func cancelForLayoutChange(contactDown: Bool) {
        id = nil
        action = nil
        waitingForLift = contactDown
    }

    mutating func lift(revision: UInt64 = 0, allowHold: Bool = false,
                      now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> DuoHardwareBarAction? {
        defer { self = Self() }
        guard pressedRevision == revision, !waitingForLift else { return nil }
        if allowHold, now - pressedAt >= Self.holdInterval, case .shortcut(let key) = action, let held = key.holdAction {
            return .shortcut(held)
        }
        return action
    }
}

/// Tracks virtual-pointer hover and logical press state independently of
/// physical button capture (`DuoMouseCapture`).
struct DuoBarMousePressState {
    private(set) var press = DuoBarTouchPress()
    private(set) var hoverAction: DuoHardwareBarAction?

    var hasContact: Bool { press.hasContact }
    var action: DuoHardwareBarAction? { press.action }
    var holdDeadline: TimeInterval? { press.holdDeadline }

    mutating func updateHover(_ hit: DuoHardwareBarAction?) {
        hoverAction = hit
        press.cancelIfDraggedOutside(hit)
    }

    mutating func beginPress(
        hit: DuoHardwareBarAction?,
        revision: UInt64 = 0,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) {
        hoverAction = hit
        _ = press.update(id: 0, hit: hit, revision: revision, now: now)
    }

    mutating func holdElapsed(
        allowHold: Bool,
        revision: UInt64 = 0,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> DuoHardwareBarAction? {
        guard press.action == hoverAction else { return nil }
        return press.holdElapsed(allowHold: allowHold, revision: revision, now: now)
    }

    mutating func cancelForLayoutChange(contactDown: Bool) {
        hoverAction = nil
        press.cancelForLayoutChange(contactDown: contactDown)
    }

    mutating func applyPresentedTargets(_ targets: [DuoHitTarget], pointer: CGPoint?) {
        guard let pointer else {
            hoverAction = nil
            return
        }
        hoverAction = targets.first { $0.rect.contains(pointer) }?.action
        press.cancelIfDraggedOutside(hoverAction)
    }

    mutating func lift(
        revision: UInt64 = 0,
        allowHold: Bool = false,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> DuoHardwareBarAction? {
        let inside = press.action == hoverAction
        let down = press.lift(revision: revision, allowHold: allowHold, now: now)
        return inside ? down : nil
    }

    mutating func reset() {
        hoverAction = nil
        press = DuoBarTouchPress()
    }
}

/// Routing for a single physical mouse gesture, independent of the visual press.
struct DuoMouseCapture {
    enum Button { case left, right }
    enum Phase { case down, drag, up }
    enum Route { case desktop, bar, swallow }

    struct EventDecision: Equatable {
        let route: Route?
        let exitPointerMode: Bool
        let clearPointerFrame: Bool
    }

    private var held: Set<Button> = []

    func isHeld(_ button: Button) -> Bool {
        held.contains(button)
    }

    mutating func route(_ button: Button, _ phase: Phase, inBar: Bool, barReady: Bool = true) -> Route {
        switch phase {
        case .down:
            // A disabled tap may have missed the previous release.
            if inBar {
                held.insert(button)
                return barReady ? .bar : .swallow
            }
            held.remove(button)
            return .desktop
        case .drag:
            guard held.contains(button) else { return .desktop }
        case .up:
            guard held.remove(button) != nil else { return .desktop }
        }
        return inBar && barReady && button == .left ? .bar : .swallow
    }

    /// Determine button ownership before leaving virtual pointer mode so a click
    /// during a pending layout latch is swallowed as a full down/drag/up pair
    /// instead of leaking to the desktop window.
    mutating func resolveEvent(
        button: (Button, Phase)?,
        inBar: Bool,
        desktopActive: Bool,
        layoutReady: Bool
    ) -> EventDecision {
        let barReady = desktopActive && layoutReady
        let route = button.map { self.route($0.0, $0.1, inBar: inBar, barReady: barReady) }
        let exitPointerMode = !barReady && inBar
        return EventDecision(
            route: route,
            exitPointerMode: exitPointerMode,
            clearPointerFrame: exitPointerMode && desktopActive
        )
    }
}

/// Pure orientation math shared by renderer and touch hit-testing.
enum DuoHardwareOrientation {
    /// Physical (1680 x barPx) -> logical bar canvas size in pixels.
    static func logicalSize(panelW: Int, barPx: Int, rotationDeg: Int) -> (width: Int, height: Int) {
        if duoIsLandscapeRotation(rotationDeg) {
            return (barPx, panelW) // vertical bar on left (270) or right (90)
        }
        return (panelW, barPx) // horizontal bar on top (0) or bottom (180)
    }

    static func edgePush(
        at loc: CGPoint, delta: CGPoint, bounds: CGRect, rotationDeg rot: Int,
        hasExternalDisplay: (CGPoint) -> Bool
    ) -> CGFloat? {
        guard bounds.contains(loc) else { return nil }
        let onEdge: Bool
        let push: CGFloat
        let probeOutside: CGPoint
        switch rot {
        case 270: // Camera on LEFT
            onEdge = loc.x <= bounds.minX + 1.5
            push = -delta.x
            probeOutside = CGPoint(x: bounds.minX - 4, y: loc.y)
        case 90: // Camera on RIGHT
            onEdge = loc.x >= bounds.maxX - 1.5
            push = delta.x
            probeOutside = CGPoint(x: bounds.maxX + 4, y: loc.y)
        case 180: // Camera on BOTTOM
            onEdge = loc.y >= bounds.maxY - 1.5
            push = delta.y
            probeOutside = CGPoint(x: loc.x, y: bounds.maxY + 4)
        default: // 0° Camera on TOP
            onEdge = loc.y <= bounds.minY + 1.5
            push = -delta.y
            probeOutside = CGPoint(x: loc.x, y: bounds.minY - 4)
        }

        guard onEdge, push > 0, !hasExternalDisplay(probeOutside) else { return nil }
        return push
    }

    static func movePointer(_ point: CGPoint, delta: CGPoint, width: Int, height: Int,
                            rotationDeg: Int) -> (position: CGPoint, exited: Bool) {
        let x = point.x + delta.x
        let y = point.y + delta.y
        let maxX = CGFloat(width - 1)
        let maxY = CGFloat(height - 1)
        // Exit at the edge we clamp to. Even a sub-pixel step can cross it.
        let exit: Bool
        switch rotationDeg {
        case 270: exit = x > maxX
        case 90:  exit = x < 0
        case 180: exit = y < 0
        default:  exit = y > maxY
        }
        return (CGPoint(x: min(max(x, 0), maxX), y: min(max(y, 0), maxY)), exit)
    }

    /// Physical panel (px, py) inside y < barPx -> logical bar coordinates (lx, ly) with top-left origin.
    static func physicalToLogical(px: Int, py: Int, panelW: Int, barPx: Int, rotationDeg: Int) -> CGPoint {
        switch DuoDisplayTopologySignature.normalizeQuadrant(rotationDeg) {
        case 270: // Landscape CCW: camera on LEFT (lx = py, ly = panelW - 1 - px)
            return CGPoint(x: py, y: (panelW - 1) - px)
        case 90:  // Landscape CW: camera on RIGHT (lx = barPx - 1 - py, ly = px)
            return CGPoint(x: (barPx - 1) - py, y: px)
        case 180: // Portrait upside-down: camera on BOTTOM
            return CGPoint(x: (panelW - 1) - px, y: (barPx - 1) - py)
        default:  // Portrait 0: camera on TOP
            return CGPoint(x: px, y: py)
        }
    }

    /// Rotate-copy a top-left-origin BGRA logical canvas into the physical (panelW x barPx) BGRA buffer.
    static func blitLogicalToPhysical(
        src: UnsafePointer<UInt32>,
        dst: UnsafeMutablePointer<UInt32>,
        panelW: Int,
        barPx: Int,
        rotationDeg: Int
    ) {
        switch DuoDisplayTopologySignature.normalizeQuadrant(rotationDeg) {
        case 270:
            // logical (lx in 0..<barPx, ly in 0..<panelW) -> physical px = panelW-1-ly, py = lx
            let maxX = panelW - 1
            for ly in 0..<panelW {
                let srcRow = src.advanced(by: ly * barPx)
                let px = maxX - ly
                for lx in 0..<barPx {
                    dst[lx * panelW + px] = srcRow[lx]
                }
            }
        case 90:
            // logical (lx in 0..<barPx, ly in 0..<panelW) -> physical px = ly, py = barPx-1-lx
            let maxY = barPx - 1
            for ly in 0..<panelW {
                let srcRow = src.advanced(by: ly * barPx)
                for lx in 0..<barPx {
                    dst[(maxY - lx) * panelW + ly] = srcRow[lx]
                }
            }
        case 180:
            let maxX = panelW - 1
            let maxY = barPx - 1
            for ly in 0..<barPx {
                let srcRow = src.advanced(by: ly * panelW)
                let dstRow = dst.advanced(by: (maxY - ly) * panelW)
                for lx in 0..<panelW {
                    dstRow[maxX - lx] = srcRow[lx]
                }
            }
        default:
            dst.update(from: src, count: panelW * barPx)
        }
    }
}

/// Pure geometry for the hardware Duo camera-side strip shared by the renderer,
/// touch/pointer hit-testing, and host unit tests.
/// Keeps Time, Wi-Fi, and Battery as independent non-overlapping status slots,
/// while reserving safe margins for OLED burn-in pixel shifting.
struct DuoHardwareBarLayout: Equatable, Sendable {
    // Physical BOE XN254 front camera punch-hole sits at 840 px (radius 33 px -> 804..876 px).
    // Reserve 840 +/- 82 px (164 px total) completely clear of icons and touch targets.
    static let cameraKeepOutHalfPx: CGFloat = 82
    static let batteryPointSize: CGFloat = 38

    let isVertical: Bool
    let wifiScale: CGFloat
    let batteryScale: CGFloat
    let buttonHaloRadius: CGFloat
    let appliedShift: CGPoint
    let clock: DuoStatusSlot?
    let wifi: DuoStatusSlot?
    let battery: DuoStatusSlot?
    let buttons: [DuoButtonSlot]

    var statusSlots: [DuoStatusSlot] {
        [clock, wifi, battery].compactMap { $0 }
    }

    init(
        width: CGFloat,
        height: CGFloat,
        indicators: OPDDockIndicators,
        buttons: [DuoDesktopButton],
        scene: DuoBarScene? = nil,
        pixelShift: CGPoint = .zero
    ) {
        let vertical = height > width
        let breadth = max(1, min(width, height))
        let length = max(1, max(width, height))
        let crossLimit = CGFloat(DuoBurnInShift.safeCrossAmplitude(forBreadth: breadth))
        let alongLimit = CGFloat(DuoBurnInShift.safeAlongAmplitude(forLength: length))
        let shiftCross = min(max(vertical ? pixelShift.x : pixelShift.y, -crossLimit), crossLimit)
        let shiftAlong = min(max(vertical ? pixelShift.y : pixelShift.x, -alongLimit), alongLimit)
        let shift = vertical ? CGPoint(x: shiftCross, y: shiftAlong) : CGPoint(x: shiftAlong, y: shiftCross)

        let maxHalo = max(1, breadth - 12 - crossLimit * 2)
        var btnHaloR = min(44, max(12, maxHalo * 0.5))
        let iconScale = min(1.0, max(0.60, (breadth - 24 - crossLimit * 2) / 84.0))
        self.isVertical = vertical
        self.wifiScale = iconScale
        self.batteryScale = max(0, min(1, (breadth - 12 - crossLimit * 2) / 68))
        self.appliedShift = shift

        // A nil scene denotes the lock screen. Its sole optional keyboard
        // stays after the camera. An empty desktop scene still keeps More above.
        let fixed = buttons.map(DuoHardwareBarAction.shortcut)
        let upperCount = buttons.firstIndex(of: .more).map { $0 + 1 } ?? buttons.count
        let beforeCamera = scene == nil ? [] : Array(fixed.prefix(upperCount))
        let bottom = scene == nil ? [] : Array(fixed.dropFirst(upperCount))
        let afterCamera = scene?.actions ?? fixed
        var buttonSlots: [DuoButtonSlot] = []
        func place(_ actions: [DuoHardwareBarAction], from start: CGFloat, to end: CGFloat,
                   before: Bool, maxSpan: CGFloat = 124) {
            guard !actions.isEmpty, end > start else { return }
            let span = floor(min(maxSpan, (end - start) / CGFloat(actions.count)))
            guard span > 0 else { return }
            let slack = end - start - span * CGFloat(actions.count)
            let inset = vertical ? (before ? slack : 0) : slack * 0.5
            for (index, action) in actions.enumerated() {
                let origin = floor(start + inset) + CGFloat(index) * span + shiftAlong
                let rect = vertical
                    ? CGRect(x: 0, y: origin, width: width, height: span)
                    : CGRect(x: origin, y: 0, width: span, height: height)
                let center = vertical
                    ? CGPoint(x: rect.midX + shiftCross, y: rect.midY)
                    : CGPoint(x: rect.midX, y: rect.midY + shiftCross)
                buttonSlots.append(DuoButtonSlot(action: action, center: center, hitRect: rect))
            }
        }
        let nearEdge = length * 0.5 - Self.cameraKeepOutHalfPx - alongLimit
        let farEdge = length * 0.5 + Self.cameraKeepOutHalfPx + alongLimit
        func placeLowerGroups(endingAt end: CGFloat) {
            // Size for a full scene even when empty, so fixed keys never move or resize.
            let gap: CGFloat = bottom.isEmpty ? 0 : (vertical ? 64 : 40)
            let capacity = CGFloat(DuoBarScene.maxActions + bottom.count)
            let span = min(vertical ? 122 : 100, floor((end - farEdge - gap) / capacity))
            if !vertical && !bottom.isEmpty {
                // Keep 5 px on each side of the pressed halo inside its touch target.
                btnHaloR = min(btnHaloR, max(12, floor(span * 0.5) - 5))
            }
            let bottomStart = end - max(0, span) * CGFloat(bottom.count)
            place(afterCamera, from: farEdge, to: bottomStart - gap, before: false,
                  maxSpan: bottom.isEmpty ? 124 : 110)
            place(bottom, from: bottomStart, to: end, before: true)
        }
        if vertical {
            let cx = width * 0.5 + shiftCross
            let topSafe: CGFloat = 72
            let bottomSafe: CGFloat = 72
            var cursor = topSafe

            var clockSlot: DuoStatusSlot?
            if indicators.clock {
                let cy = cursor + 22 + shiftAlong
                clockSlot = DuoStatusSlot(
                    action: .statusClock,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: CGRect(x: 0, y: cy - 30, width: width, height: 60),
                    haloSize: CGSize(width: min(maxHalo, 96), height: 52),
                    isCapsuleHalo: true
                )
                cursor += 60
            }

            var wifiSlot: DuoStatusSlot?
            if indicators.wifi {
                let cy = cursor + 36 + shiftAlong
                let haloD = min(maxHalo, 76)
                wifiSlot = DuoStatusSlot(
                    action: .statusWifi,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: CGRect(x: 0, y: cy - 38, width: width, height: 76),
                    haloSize: CGSize(width: haloD, height: haloD),
                    isCapsuleHalo: false
                )
                cursor += 76
            }

            var batterySlot: DuoStatusSlot?
            if indicators.battery {
                let cy = cursor + 38 + shiftAlong
                let haloW = min(maxHalo, 96)
                let haloH: CGFloat = 62
                batterySlot = DuoStatusSlot(
                    action: .statusBattery,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: CGRect(x: 0, y: cy - 34, width: width, height: 68),
                    haloSize: CGSize(width: haloW, height: haloH),
                    isCapsuleHalo: true
                )
                cursor += 76
            }

            self.clock = clockSlot
            self.wifi = wifiSlot
            self.battery = batterySlot

            let hasStatus = clockSlot != nil || wifiSlot != nil || batterySlot != nil
            place(beforeCamera, from: cursor + (hasStatus ? 64 : alongLimit), to: nearEdge,
                  before: true, maxSpan: 102)
            placeLowerGroups(endingAt: height - bottomSafe - alongLimit)
        } else {
            let cy = height * 0.5 + shiftCross
            // Reclaim the outer margins for portrait shortcuts. Shallower bars put
            // the status capsules closer to the rounded corners and need more inset.
            let sideSafe: CGFloat = bottom.isEmpty ? 136 : max(80, 132 - height * 0.5)

            var clockSlot: DuoStatusSlot?
            if indicators.clock {
                let cx = sideSafe + 60 + shiftAlong
                clockSlot = DuoStatusSlot(
                    action: .statusClock,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: CGRect(x: cx - 66, y: 0, width: 132, height: height),
                    haloSize: CGSize(width: 124, height: min(maxHalo, 64)),
                    isCapsuleHalo: true
                )
            }

            var rightEdge = width - sideSafe - alongLimit
            var batterySlot: DuoStatusSlot?
            if indicators.battery {
                let slotW: CGFloat = 112
                let baseCx = rightEdge - slotW * 0.5 + 8
                let cx = baseCx + shiftAlong
                let rect = CGRect(x: cx - slotW * 0.5, y: 0, width: slotW, height: height)
                batterySlot = DuoStatusSlot(
                    action: .statusBattery,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: rect,
                    haloSize: CGSize(width: slotW - 8, height: min(maxHalo, 64)),
                    isCapsuleHalo: true
                )
                rightEdge = (baseCx - slotW * 0.5) - 8
            }

            var wifiSlot: DuoStatusSlot?
            if indicators.wifi {
                let baseCx = rightEdge - 40
                let cx = baseCx + shiftAlong
                let haloD = min(maxHalo, 76)
                let rect = CGRect(x: cx - 40, y: 0, width: 80, height: height)
                wifiSlot = DuoStatusSlot(
                    action: .statusWifi,
                    center: CGPoint(x: cx, y: cy),
                    hitRect: rect,
                    haloSize: CGSize(width: haloD, height: haloD),
                    isCapsuleHalo: false
                )
                rightEdge = (baseCx - 40) - 8
            }

            self.clock = clockSlot
            self.wifi = wifiSlot
            self.battery = batterySlot

            let leftStart = indicators.clock ? sideSafe + 144 : sideSafe + 12 + alongLimit
            place(beforeCamera, from: leftStart, to: nearEdge, before: true)
            placeLowerGroups(endingAt: rightEdge - 12)
        }
        self.buttonHaloRadius = btnHaloR
        self.buttons = buttonSlots
    }
}

struct DuoBatteryIndicatorSpec: Equatable, Sendable {
    enum Tone: Sendable { case normal, charging, low, critical, unknown }
    let symbolName: String
    let tone: Tone
    let labelText: String
    let fraction: CGFloat
    /// Whether the renderer clips a bright fill layer to `fraction` on top of a
    /// dimmed base. True for every known charge level (charging or not) so the
    /// battery body visually tracks the real level; false only for the unknown
    /// placeholder, which stays flat.
    let showsProportionalFill: Bool

    init(batteryPct: Int, batteryKnown: Bool, isCharging: Bool) {
        let level = min(100, max(0, batteryPct))
        fraction = batteryKnown ? CGFloat(level) / 100 : 0
        labelText = batteryKnown ? "\(level)" : "–"
        showsProportionalFill = batteryKnown
        if isCharging {
            tone = .charging
            symbolName = "battery.100percent"
            return
        }
        guard batteryKnown else {
            tone = .unknown
            symbolName = "battery.0percent"
            return
        }
        switch level {
        case 0...15: tone = .critical
        case 16...25: tone = .low
        default: tone = .normal
        }
        // A solid SF Symbol keeps the percentage legible at all charge levels.
        symbolName = "battery.100percent"
    }
}

/// Visual representation for the standalone Wi-Fi status slot from 0..4 signal bars.
struct DuoWifiIndicatorSpec: Equatable, Sendable {
    let symbolName: String
    let variableValue: Double?
    let alphaScale: CGFloat

    init(signalBars: Int) {
        switch min(max(signalBars, 0), 4) {
        case 0:
            symbolName = "wifi.slash"
            variableValue = nil
            alphaScale = 0.38
        case 1:
            symbolName = "wifi"
            variableValue = 0.25
            alphaScale = 0.96
        case 2:
            symbolName = "wifi"
            variableValue = 0.55
            alphaScale = 0.96
        default:
            symbolName = "wifi"
            variableValue = 1.0
            alphaScale = 0.96
        }
    }
}

struct OPDDockIndicators: Equatable, Sendable {
    var clock = true
    var wifi = true
    var battery = true

    var showsGauge: Bool { wifi || battery }

    private static let key = "Dock.FullScreen.Indicators"

    static func load(from defaults: UserDefaults = .standard) -> Self {
        let values = defaults.dictionary(forKey: key)
        return Self(clock: values?["clock"] as? Bool ?? true,
                    wifi: values?["wifi"] as? Bool ?? true,
                    battery: values?["battery"] as? Bool ?? true)
    }

    func save(in defaults: UserDefaults) {
        defaults.set(["clock": clock, "wifi": wifi, "battery": battery], forKey: Self.key)
    }
}

enum DuoButtonGroup: String, CaseIterable, Identifiable, Sendable {
    case upper, lower, menu
    var id: Self { self }
    var limit: Int {
        switch self {
        case .upper: return 3
        case .lower: return 2
        case .menu: return 6
        }
    }
}

struct DuoDesktopRail: Equatable, Sendable {
    private var groups: [DuoButtonGroup: [DuoDesktopButton]] = [:]
    var pinned: [DuoDesktopButton] { items(.upper) }
    // More is the permanent divider between the two banks of shortcuts.
    var buttons: [DuoDesktopButton] { pinned + [.more] + items(.lower) }
    var moreButtons: [DuoDesktopButton] { items(.menu) + [.settings] }

    init(selected: [DuoDesktopButton], lower: [DuoDesktopButton] = [], menu: [DuoDesktopButton] = []) {
        for (group, selection) in [(DuoButtonGroup.upper, selected), (.lower, lower), (.menu, menu)] {
            for button in selection where !contains(button) { setPinned(button, true, in: group) }
        }
    }

    func items(_ group: DuoButtonGroup) -> [DuoDesktopButton] { groups[group] ?? [] }
    func contains(_ button: DuoDesktopButton) -> Bool { groups.values.contains { $0.contains(button) } }

    mutating func setPinned(_ button: DuoDesktopButton, _ enabled: Bool, in group: DuoButtonGroup = .upper) {
        guard button != .more, button != .settings else { return }
        if enabled {
            guard !contains(button), items(group).count < group.limit else { return }
            groups[group, default: []].append(button)
        } else {
            groups[group]?.removeAll { $0 == button }
        }
    }

    mutating func move(_ button: DuoDesktopButton, to target: DuoDesktopButton, in group: DuoButtonGroup = .upper) {
        var ordered = items(group)
        guard button != target, let source = ordered.firstIndex(of: button),
              let destination = ordered.firstIndex(of: target) else { return }
        ordered.remove(at: source)
        ordered.insert(button, at: destination)
        groups[group] = ordered
    }

    func save(in defaults: UserDefaults) {
        defaults.set(pinned.map(\.rawValue), forKey: OPDSideDockDefaults.pinnedBuiltins)
        defaults.set(items(.lower).map(\.rawValue), forKey: OPDSideDockDefaults.bottomBuiltins)
        defaults.set(items(.menu).map(\.rawValue), forKey: OPDSideDockDefaults.menuBuiltins)
    }
}

struct OPDSideDockCoverage: Equatable {
    let keyboard: Bool
    private let coversMainActions: Bool

    init(targets: [DuoHitTarget] = [], hideDuplicates: Bool = true) {
        let buttons = hideDuplicates ? targets.compactMap(\.shortcut) : []
        keyboard = buttons.contains(.keyboard)
        coversMainActions = buttons.contains(.touchMode) && buttons.contains(.controlCenter)
    }

    func showMainItem(metricsEnabled: Bool) -> Bool {
        metricsEnabled || !coversMainActions
    }

    func showKeyboard(external: Bool) -> Bool {
        !external && !keyboard
    }
}

// MARK: - Hardware Duo Bar Helpers & Menu Bar Auto-Hide State

func duoIsLandscapeRotation(_ rotationDeg: Int) -> Bool {
    let norm = DuoDisplayTopologySignature.normalizeQuadrant(rotationDeg)
    return norm == 90 || norm == 270
}

/// Returns 0 when disconnected, or a Wi-Fi signal level from 1 to 4 based on CoreWLAN RSSI.
func duoWifiSignalBars(connected: Bool, rssiDbm: Int) -> Int {
    guard connected else { return 0 }
    // If CoreWLAN momentarily reports 0 while NWPathMonitor confirms Wi-Fi is up, default to full bars.
    if rssiDbm == 0 { return 4 }
    switch rssiDbm {
    case (-55)...:    return 4
    case (-68)..<(-55): return 3
    case (-78)..<(-68): return 2
    default:          return 1
    }
}

/// Pure lifecycle state machine for temporarily enabling system menu bar auto-hide
/// while the landscape hardware Duo bar is active, restoring the user's original
/// preference cleanly on portrait rotation, disable, or app shutdown.
struct DuoMenuBarAutoHideState: Equatable, Sendable {
    private(set) var isManaging = false
    private var savedUserAutoHide = false

    mutating func reconcile(shouldAutoHide: Bool, currentSystemAutoHide: Bool) -> Bool? {
        guard shouldAutoHide != isManaging else { return nil }
        isManaging = shouldAutoHide
        if shouldAutoHide { savedUserAutoHide = currentSystemAutoHide }
        let target = shouldAutoHide || savedUserAutoHide
        return currentSystemAutoHide == target ? nil : target
    }

    mutating func apply(shouldAutoHide: Bool, current: Bool, write: (Bool) -> Bool) {
        var next = self
        if let target = next.reconcile(shouldAutoHide: shouldAutoHide, currentSystemAutoHide: current),
           !write(target) { return }
        self = next
    }

    mutating func restoreOnShutdown(currentSystemAutoHide: Bool) -> Bool? {
        reconcile(shouldAutoHide: false, currentSystemAutoHide: currentSystemAutoHide)
    }
}

enum OPDSideDockDefaults {
    static let dockEnabled = "Dock.Enabled"
    static let desktopEnabled = "Dock.Desktop.Enabled"
    static let lockScreenEnabled = "Dock.LockScreen.Enabled"
    static let pinnedBuiltins = "Dock.Desktop.PinnedBuiltins"
    static let bottomBuiltins = "Dock.Desktop.BottomBuiltins"
    static let menuBuiltins = "Dock.Desktop.MenuBuiltins"
    private static let defaultPins = ["touchMode", "layouts", "controlCenter"]
    static let hideDuplicateIcons = "Dock.Desktop.HideDuplicateIcons"
    static let autoDim = "Dock.AutoDim"
    static let burnInShift = "Dock.BurnInShift"
    static let autoHideMenuBarInLandscape = "Dock.LandscapeAutoHideMenuBar"

    static func desktopRail(in defaults: UserDefaults = .standard) -> DuoDesktopRail {
        let keys = defaults.stringArray(forKey: pinnedBuiltins) ?? defaultPins
        let lower = defaults.stringArray(forKey: bottomBuiltins) ?? ["escape", "keyboard"]
        let menu = defaults.stringArray(forKey: menuBuiltins) ?? ["spotlight", "missionControl", "captureArea", "rotationLock"]
        return DuoDesktopRail(selected: keys.compactMap(DuoDesktopButton.init(rawValue:)),
                              lower: lower.compactMap(DuoDesktopButton.init(rawValue:)),
                              menu: menu.compactMap(DuoDesktopButton.init(rawValue:)))
    }

    static func register(in defaults: UserDefaults) {
        defaults.register(defaults: [
            dockEnabled: true,
            desktopEnabled: true,
            lockScreenEnabled: true,
            hideDuplicateIcons: true,
            pinnedBuiltins: defaultPins,
            autoHideMenuBarInLandscape: true,
            autoDim: false,
            burnInShift: true
        ])
    }
}
