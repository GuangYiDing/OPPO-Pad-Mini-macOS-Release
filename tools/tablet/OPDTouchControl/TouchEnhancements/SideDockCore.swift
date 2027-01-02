// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-AppKit preferences, shortcut ordering, menu-item matching, and
// menu-bar integration state for the hardware camera-side Duo bar.

import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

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
}

/// A frame binds each symbol to a slot and a single focus revision. The controller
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

/// Pure orientation math shared by renderer and touch hit-testing.
enum DuoHardwareOrientation {
    /// Physical (1680 x barPx) -> logical bar canvas size in pixels.
    static func logicalSize(panelW: Int, barPx: Int, rotationDeg: Int) -> (width: Int, height: Int) {
        if duoIsLandscapeRotation(rotationDeg) {
            return (barPx, panelW) // vertical bar on left (270) or right (90)
        }
        return (panelW, barPx) // horizontal bar on top (0) or bottom (180)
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

    init(rail: DuoDesktopRail? = nil, hideDuplicates: Bool = true) {
        let buttons = hideDuplicates ? (rail?.buttons ?? []) : []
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

    // Import only active hardware-bar preferences, once per Aqua user.
    static func prepare(
        _ defaults: UserDefaults,
        readDomain: (String) -> [String: Any]? = UserDefaults.standard.persistentDomain(forName:)
    ) {
        let migrated = "Dock.ImportedStandaloneSettings"
        if !defaults.bool(forKey: migrated) {
            let current = readDomain(OPDLegacyDock.standalone.identifier) ?? [:]
            let dock = readDomain(OPDLegacyDock.original.identifier) ?? [:]
            let values: [String: Any?] = [
                desktopEnabled: nil,
                hideDuplicateIcons: nil,
                dockEnabled: dock["OPDDuoDock.Enabled"],
                autoDim: dock["OPDDuoDock.AutoDimV3"]
            ]
            for (key, value) in values where defaults.object(forKey: key) == nil {
                if let imported = current[key] ?? value { defaults.set(imported, forKey: key) }
            }
            defaults.set(true, forKey: migrated)
        }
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
