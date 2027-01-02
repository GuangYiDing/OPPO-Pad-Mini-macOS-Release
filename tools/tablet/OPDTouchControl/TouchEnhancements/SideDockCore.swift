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
