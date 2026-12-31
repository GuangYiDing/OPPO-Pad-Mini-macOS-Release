// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit

@MainActor
final class NativeBrightnessMonitor: NSObject {
    private let session = BrightnessSession()
    private var track = NativeTrajectory()
    private var counters = MonitorStats()
    private var published: MonitorStats?
    private var writeTime: TimeInterval = 0
    private var monitor: Any?
    private var loop: Task<Void, Never>?
    private var callback: (@MainActor (BrightnessState) -> Void)?
    private var since = ProcessInfo.processInfo.systemUptime
    private var blockedUntil: TimeInterval = 0
    private var inactive = false
    private let diagnostics = CommandLine.arguments.contains("--diagnostics")
    private(set) var epoch: UInt64 = 0
    private var enabled = false
    private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }

    // Fast signal for a conventional mouse drag. Touch-only systems may send
    // no NSEvents at all, so the trajectory path operates independently.
    @discardableResult
    func start(restored: Bool, onCommit: @escaping @MainActor (BrightnessState) -> Void) -> Bool {
        stop()
        inactive = false
        callback = onCommit
        counters = MonitorStats(login: CommandLine.arguments.contains("--login"), running: true, restored: restored)
        monitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .leftMouseDragged, .leftMouseUp]) {
            [weak self] event in MainActor.assumeIsolated { self?.consume(event) }
        }
        counters.eventTap = monitor != nil
        let center = NSWorkspace.shared.notificationCenter
        for event in [NSWorkspace.willSleepNotification, NSWorkspace.screensDidSleepNotification,
                      NSWorkspace.sessionDidResignActiveNotification] {
            center.addObserver(self, selector: #selector(pause), name: event, object: nil)
        }
        for event in [NSWorkspace.didWakeNotification, NSWorkspace.screensDidWakeNotification,
                      NSWorkspace.sessionDidBecomeActiveNotification] {
            center.addObserver(self, selector: #selector(resume), name: event, object: nil)
        }
        let distributed = DistributedNotificationCenter.default()
        distributed.addObserver(self, selector: #selector(pause), name: .init("com.apple.screenIsLocked"), object: nil)
        distributed.addObserver(self, selector: #selector(resume), name: .init("com.apple.screenIsUnlocked"), object: nil)
        clearMotion(cooldown: 8)
        flush(force: true)
        loop = Task { @MainActor [weak self] in
            while !Task.isCancelled, let delay = self?.poll() {
                do { try await Task.sleep(nanoseconds: delay) } catch { break }
            }
        }
        return true
    }

    func stop() {
        clearMotion(cooldown: 0)
        loop?.cancel()
        loop = nil
        if let monitor { NSEvent.removeMonitor(monitor) }
        monitor = nil
        callback = nil
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        DistributedNotificationCenter.default().removeObserver(self)
        if published != nil { counters.running = false; flush(force: true) }
    }
    private func clearMotion(cooldown: TimeInterval) {
        epoch &+= 1
        enabled = false
        track.reset()
        blockedUntil = max(blockedUntil, now + cooldown)
        since = now
    }
    @objc private func pause(_ note: Notification) {
        inactive = true
        clearMotion(cooldown: 12)
    }
    @objc private func resume(_ note: Notification) {
        inactive = false
        clearMotion(cooldown: 12)
    }
    func discardGesture() { clearMotion(cooldown: 0.4) }

    func result(saved: Bool, unstable: Bool = false) {
        if saved { counters.accepted += 1 }
        else if unstable { counters.unstable += 1 }
        else { counters.failures += 1 }
        flush(force: true)
    }
    private func flush(force: Bool = false) {
        guard diagnostics else { return }
        if !force && (now - writeTime < 1.0 || track.tracking) { return }
        guard published != counters else { return }
        writeTime = now
        do {
            try session.storage.diagnostic(counters)
            published = counters
        } catch { /* Diagnostics must never block or change learning. */ }
    }
    private func consume(_ event: NSEvent) {
        let time = now
        switch event.type {
        case .leftMouseDown:
            epoch &+= 1
            let blocked = !enabled || inactive || time < blockedUntil
            track.mouseDown(at: blocked ? nil : event.cgEvent?.location, time: time, protected: blocked)
        case .leftMouseDragged: track.mouseDragged(to: event.cgEvent?.location)
        case .leftMouseUp: track.mouseUp(at: event.cgEvent?.location, time: time)
        default: break
        }
    }

    private func poll() -> UInt64 {
        let time = now
        if time - since > 2.0 { clearMotion(cooldown: 8) }
        since = time
        if inactive { return 1_000_000_000 }
        defer { flush() }
        guard let live = try? session.read() else {
            clearMotion(cooldown: 0.4)
            if counters.readsFailed < 5 { counters.readsFailed += 1 }
            return 1_000_000_000
        }
        if !live.enabled && enabled { clearMotion(cooldown: 0.4) }
        enabled = live.enabled
        let protected = time < blockedUntil
        let candidate = track.consume(live, time: time, protected: protected, stats: &counters,
                                      leftButtonDown: { NSEvent.pressedMouseButtons & 1 != 0 },
                                      context: Self.displayContext)
        if candidate {
            callback?(live)
        }
        if !live.enabled || protected { return 650_000_000 }
        return track.tracking ? 55_000_000 : 135_000_000
    }
    var canCommit: Bool {
        enabled && !inactive && now >= blockedUntil && !track.held && !track.tracking &&
        track.source?.eligible == true && Self.displayContext() == track.source
    }
    private static func onDesktop() -> Bool {
        guard let d = CGSessionCopyCurrentDictionary() as? [String: Any] else { return false }
        if d["CGSSessionScreenIsLocked"] as? Bool == true { return false }
        if d[kCGSessionOnConsoleKey as String] as? Bool == false { return false }
        if d[kCGSessionLoginDoneKey as String] as? Bool == false { return false }
        let owner = NSWorkspace.shared.frontmostApplication?.bundleIdentifier?.lowercased()
        return owner != "com.apple.loginwindow" && owner != "com.apple.screensaver.engine"
    }

    // Called only for a real native request trajectory or an explicit --probe.
    // Ignore a permanent menu-bar strip and a background System Settings window.
    static func displayContext() -> DisplayContext {
        guard onDesktop() else { return .inactive }
        guard let rows = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements],
                                                   kCGNullWindowID) as? [[String: Any]],
              !rows.isEmpty else { return .noMetadata }
        let settings: Set<String> = ["com.apple.systempreferences", "com.apple.systemsettings",
                                     "com.apple.displays-settings.extension"]
        let panels: Set<String> = ["com.apple.controlcenter", "com.apple.systemuiserver"]
        let front = NSWorkspace.shared.frontmostApplication?.bundleIdentifier?.lowercased() ?? ""
        var appIDs = [Int32: String]()
        for app in NSWorkspace.shared.runningApplications {
            if let bid = app.bundleIdentifier?.lowercased(), panels.contains(bid) || settings.contains(bid) {
                appIDs[app.processIdentifier] = bid
            }
        }
        var result: DisplayContext = .noWindow
        for w in rows {
            guard let pid = (w[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value,
                  let r = w[kCGWindowBounds as String] as? [String: Any],
                  let box = CGRect(dictionaryRepresentation: r as CFDictionary),
                  (w[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1 > 0.01 else { continue }
            let bundle = appIDs[pid] ?? NSRunningApplication(processIdentifier: pid)?.bundleIdentifier?.lowercased()
            guard let bundle else { continue }
            if panels.contains(bundle) {
                if box.width >= 126 && box.width <= 820 && box.height >= 52 { return .control }
                result = .menuOnly
            }
            if settings.contains(front), settings.contains(bundle), box.width >= 220, box.height >= 180 {
                return .settings
            }
        }
        return result
    }
}
