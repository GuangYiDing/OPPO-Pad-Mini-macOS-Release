// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import ApplicationServices
import Carbon.HIToolbox

struct DuoFocusApp: Equatable, Sendable {
    let pid: pid_t
    let bundleID: String
}

struct DuoFocusSnapshot: Equatable {
    let app: DuoFocusApp
    let selection: SelectionFocus
    let role: String?
    let subrole: String?
    let editable: Bool?
    let enabled: Bool?
}

/// Shared by fixed shortcuts, panels and optional context keys. A focus change
/// invalidates the press before any coalesced AX lookup can finish.
@MainActor
final class DuoFocusMonitor {
    var onChange: (() -> Void)?
    private var state = DuoFocusState<DuoFocusSnapshot>()
    var revision: UInt64 { state.revision }
    var snapshot: DuoFocusSnapshot? { state.snapshot }

    private let queue = DispatchQueue(label: "org.unixnu.OPDTouchControl.duoFocusAX", qos: .userInitiated)
    private var workspaceObservers: [NSObjectProtocol] = []
    private var observation: Observation?
    private var refresh: DispatchWorkItem?
    private var retry: Timer?
    private var asleep = false
    private var inactive = false

    isolated deinit {
        onChange = nil
        stop()
    }

    func start() {
        guard workspaceObservers.isEmpty else { return }
        let center = NSWorkspace.shared.notificationCenter
        for name in [NSWorkspace.didActivateApplicationNotification, NSWorkspace.activeSpaceDidChangeNotification,
                     NSWorkspace.sessionDidResignActiveNotification, NSWorkspace.sessionDidBecomeActiveNotification,
                     NSWorkspace.screensDidSleepNotification, NSWorkspace.screensDidWakeNotification] {
            workspaceObservers.append(center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    switch name {
                    case NSWorkspace.screensDidSleepNotification: self.asleep = true
                    case NSWorkspace.screensDidWakeNotification: self.asleep = false
                    case NSWorkspace.sessionDidResignActiveNotification: self.inactive = true
                    case NSWorkspace.sessionDidBecomeActiveNotification: self.inactive = false
                    default: break
                    }
                    self.focusChanged()
                }
            })
        }
        focusChanged()
    }

    func stop() {
        guard !workspaceObservers.isEmpty else { return }
        let center = NSWorkspace.shared.notificationCenter
        for token in workspaceObservers { center.removeObserver(token) }
        workspaceObservers.removeAll()
        inactive = false
        asleep = false
        refresh?.cancel()
        refresh = nil
        retry?.invalidate()
        retry = nil
        observe(nil)
        invalidate()
    }

    private func frontApp() -> DuoFocusApp? {
        guard !workspaceObservers.isEmpty, !IsSecureEventInputEnabled(), !OPDCurtainLockController.shared.isLocked,
              AXIsProcessTrusted(), CGPreflightPostEventAccess(),
              OPDSessionLockSnapshot.fromCGSessionDictionary(CGSessionCopyCurrentDictionary() as? [String: Any])
                == .valid(onConsole: true, screenIsLocked: false),
              let app = NSWorkspace.shared.frontmostApplication, app.processIdentifier > 0, !app.isTerminated,
              app.processIdentifier != getpid(), app.activationPolicy == .regular else { return nil }
        let bundleID = app.bundleIdentifier ?? ""
        guard bundleID != "com.apple.loginwindow", bundleID != "com.apple.SecurityAgent" else { return nil }
        return DuoFocusApp(pid: app.processIdentifier, bundleID: bundleID)
    }

    private func invalidate() {
        state.invalidate()
        onChange?()
    }

    private func focusChanged() {
        guard !workspaceObservers.isEmpty else { return }
        refresh?.cancel()
        retry?.invalidate()
        invalidate()
        guard !workspaceObservers.isEmpty, !asleep, !inactive else { observe(nil); return }
        let expected = revision
        // Coalesce the window and element notifications from a single focus transition.
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.revision == expected else { return }
            self.inspect()
        }
        refresh = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.04, execute: work)
    }

    private func inspect() {
        guard !asleep, !inactive, !workspaceObservers.isEmpty else { return }
        guard let app = frontApp() else {
            observe(nil)
            if snapshot != nil { invalidate() }
            scheduleRetry()
            return
        }
        observe(app.pid)
        let expected = revision
        queue.async { [weak self] in
            let result = DuoFocusAX.read(app)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.revision == expected else { return }
                guard self.confirmFrontApp(app) else { return }
                if self.state.update(result) { self.onChange?() }
                if result == nil || self.observation?.observer == nil || self.observation?.needsFallback == true {
                    self.scheduleRetry()
                }
            }
        }
    }

    // Recover from a transient AX timeout, permission change or an app without AX notifications.
    private func scheduleRetry() {
        guard !asleep, !inactive, !workspaceObservers.isEmpty else { return }
        retry?.invalidate()
        retry = Timer.scheduledTimer(withTimeInterval: 2, repeats: false) { [weak self] _ in
            MainActor.assumeIsolated { self?.inspect() }
        }
        retry?.tolerance = 0.4
    }

    // AX callbacks can arrive late. Look up the live observer on the main actor without
    // passing an unretained Swift object through the notification's refcon.
    private static var focusHandlers: [ObjectIdentifier: () -> Void] = [:]

    private func observe(_ pid: pid_t?) {
        guard observation?.pid != pid else { return }
        if let observer = observation?.observer {
            Self.focusHandlers.removeValue(forKey: ObjectIdentifier(observer))
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
        }
        observation = nil
        guard let pid else { return }
        let request = Observation(pid: pid)
        observation = request
        queue.async { [weak self, weak request] in
            guard let request else { return }
            let result = Self.register(pid)
            // Transfer the observer only after all synchronous AX calls have finished.
            Task { @MainActor [weak self] in
                guard let self, self.observation === request else { return }
                guard let observer = result.observer else {
                    self.observation = nil
                    self.scheduleRetry()
                    return
                }
                request.observer = observer
                request.needsFallback = result.needsFallback
                Self.focusHandlers[ObjectIdentifier(observer)] = { [weak self] in self?.focusChanged() }
                CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
                if result.needsFallback { self.scheduleRetry() }
            }
        }
    }

    // Each registration has its own identity, even after stopping and restarting on the same PID.
    @MainActor
    private final class Observation {
        let pid: pid_t
        var observer: AXObserver?
        var needsFallback = false

        init(pid: pid_t) { self.pid = pid }
    }

    nonisolated private static func register(_ pid: pid_t) -> (observer: AXObserver?, needsFallback: Bool) {
        var created: AXObserver?
        let status = AXObserverCreate(pid, { observer, _, _, _ in
            let key = ObjectIdentifier(observer)
            MainActor.assumeIsolated { DuoFocusMonitor.focusHandlers[key]?() }
        }, &created)
        guard status == .success, let created else { return (nil, true) }

        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.08)
        var needsFallback = false
        for name in [kAXFocusedUIElementChangedNotification, kAXFocusedWindowChangedNotification,
                     kAXMainWindowChangedNotification] {
            if AXObserverAddNotification(created, app, name as CFString, nil) != .success {
                needsFallback = true
            }
        }
        return (created, needsFallback)
    }

    func confirmFrontApp(_ app: DuoFocusApp) -> Bool {
        guard frontApp() == app else {
            focusChanged()
            return false
        }
        return true
    }

    /// Re-read AX before dispatch. Ignore a late reply once the monitor
    /// has stopped or another notification has superseded the request.
    func revalidate(expectedRevision: UInt64? = nil, _ perform: @escaping @MainActor (DuoFocusSnapshot) -> Void) {
        let expected = expectedRevision ?? revision
        guard revision == expected, let app = snapshot?.app, confirmFrontApp(app) else { return }
        queue.async { [weak self] in
            let current = DuoFocusAX.read(app)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.revision == expected else { return }
                guard self.frontApp() == app,
                      self.state.revalidate(expectedRevision: expected, liveSnapshot: current),
                      let current else {
                    self.focusChanged()
                    return
                }
                perform(current)
            }
        }
    }
}

/// Only role, protection and identity metadata are needed. Read each group in one AX round trip.
private enum DuoFocusAX {
    static func read(_ app: DuoFocusApp) -> DuoFocusSnapshot? {
        guard AXIsProcessTrusted(), !IsSecureEventInputEnabled() else { return nil }
        let application = AXUIElementCreateApplication(app.pid)
        guard let pair = attributes(application, [kAXFocusedWindowAttribute, kAXFocusedUIElementAttribute]) else {
            return nil
        }
        let window = element(pair[kAXFocusedWindowAttribute])
        let focused = element(pair[kAXFocusedUIElementAttribute])
        let focus = SelectionFocus(window: window, focused: focused, webArea: nil)
        var details: [String: AnyObject] = [:]
        if let focused {
            guard let values = attributes(focused, [kAXRoleAttribute, kAXSubroleAttribute, kAXEnabledAttribute,
                                                     "AXEditable", "AXProtectedContent", kAXWindowAttribute]),
                  values[kAXRoleAttribute] is String else { return nil }
            if let owner = element(values[kAXWindowAttribute]), let window, !CFEqual(window, owner) { return nil }
            details = values
        }
        let role = details[kAXRoleAttribute] as? String
        let subrole = details[kAXSubroleAttribute] as? String
        guard role != "AXSecureTextField", subrole != "AXSecureTextField",
              details["AXProtectedContent"] as? Bool != true else { return nil }
        return DuoFocusSnapshot(app: app, selection: focus, role: role, subrole: subrole,
                                editable: details["AXEditable"] as? Bool,
                                enabled: details[kAXEnabledAttribute] as? Bool)
    }

    private static func element(_ value: AnyObject?) -> AXUIElement? {
        guard let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
        return (value as! AXUIElement)
    }

    private static func attributes(_ element: AXUIElement, _ keys: [String]) -> [String: AnyObject]? {
        AXUIElementSetMessagingTimeout(element, 0.08)
        var array: CFArray?
        guard AXUIElementCopyMultipleAttributeValues(element, keys as CFArray, [], &array) == .success,
              let values = array as? [AnyObject], keys.count == values.count else { return nil }
        var result: [String: AnyObject] = [:]
        for (key, value) in zip(keys, values) {
            if value is NSNull { continue }
            if CFGetTypeID(value) == AXValueGetTypeID() {
                // Unsupported optional properties are normal. A failed read must never look like the desktop.
                var error = AXError.success
                guard AXValueGetValue(value as! AXValue, .axError, &error) else { return nil }
                if error == .noValue { continue }
                // Safari can return a per-item error for WebKit focus in a batch
                // while the same attribute read individually resolves the web element.
                if key == kAXFocusedUIElementAttribute {
                    var focused: CFTypeRef?
                    guard AXUIElementCopyAttributeValue(element, key as CFString, &focused) == .success,
                          let focused, CFGetTypeID(focused) == AXUIElementGetTypeID() else { return nil }
                    result[key] = focused
                    continue
                }
                guard error == .attributeUnsupported, key != kAXFocusedWindowAttribute else { return nil }
                continue
            }
            result[key] = value
        }
        return result
    }
}
