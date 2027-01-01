// SPDX-License-Identifier: BSD-2-Clause-Patent
// Layer 1 iPadOS-style Auto-Popup / Auto-Dismiss Focus Monitor powered by
// event-driven AXObserver + NSWorkspace + early mouseDown/mouseUp monitors (ZERO polling!).
//
// Graceful Layer 0 degradation: if AXIsProcessTrusted() == false, stays completely
// idle (0% CPU, 0 permission popups) while Layer 0 manual keyboard stays 100% functional.

import AppKit
@preconcurrency import ApplicationServices
import Carbon
import Foundation
import QuartzCore

// M13: OPDInputContextKind + the pure suppression/tracker/observe seams live in
// Keyboard/OPDFocusPolicy.swift so the host tests compile the same source.

@available(macOS 26.0, *)
struct OPDFocusPerfContext {
    let trigger: String
    let pid: pid_t
    let role: String
    let tTapDown: CFTimeInterval
    let tEventStart: CFTimeInterval
    let tAxFetchMs: Double
    let tEditableMs: Double
    var focusedFrameInScreen: NSRect = .zero
    var inputContextKind: OPDInputContextKind = .normal
}

/// Pure off-main-thread AX inspection result (Sendable across axQueue -> MainActor).
private struct OPDAXInspectionResult: @unchecked Sendable {
    let editable: Bool
    let role: String
    let pid: pid_t
    let elemHash: UInt
    let tAxMs: Double
    let tEditMs: Double
    let focusedFrameTopLeft: CGRect
    let inputContextKind: OPDInputContextKind
    let element: AXUIElement?
}

@available(macOS 26.0, *)
@MainActor
final class OPDFocusMonitor {
    private weak var keyboard: OPDKeyboardController?
    private weak var bridge: OPDTouchBridge?

    private var activePID: pid_t = 0
    private var observer: AXObserver?
    private var observedApp: AXUIElement?
    private let systemWideElement: AXUIElement = AXUIElementCreateSystemWide()
    // Stage 1 (P0): Dedicated high-priority serial background queue for all AXUIElement Mach IPC
    // so slow foreground apps (Electron/Safari/etc.) NEVER stall @MainActor / 120 Hz UI rendering!
    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.axfocus", qos: .userInteractive)
    private var evalGeneration: UInt64 = 0
    private var lastFocusedElement: AXUIElement?
    private var lastFocusedPID: pid_t = 0
    private var lastTapScreenLoc: NSPoint?
    private(set) var lastFocusedFrameInScreen: NSRect = .zero
    // M13 (audit item 5): the focus tracker is the authoritative observation
    // state (input-context kind). The phone / external-keyboard peer gates
    // DISPLAY only, never this bookkeeping. `lastInputContextKind` mirrors it
    // for external readers (OPDKeyboardPanel).
    private var focusTracker = OPDFocusTracker()
    var lastInputContextKind: OPDInputContextKind { focusTracker.contextKind }
    var onFocusedElementChanged: ((OPDInputContextKind) -> Void)?
    /// Side-channel broadcast (M7, §7): fires when the tablet's focus identity
    /// has SETTLED on a different field, independent of the single-slot
    /// `onFocusedElementChanged` consumer (OPDKeyboardPanel owns it). The store
    /// bumps the phone page's focus token from here so the phone buffer clears
    /// when the tablet switches input field. M17: the fire is deferred behind a
    /// settle re-inspection (`scheduleTokenConfirmation`) — value changes inside
    /// one field (e.g. the remote paste) make WebKit's AX state flicker, and an
    /// immediate fire would clear the phone buffer mid-typing.
    var onAnyFocusChanged: (() -> Void)?
    /// The focus identity the phone token last confirmed (M17): the settle probe
    /// compares against this, so same-field churn never re-fires the token.
    private var confirmedFocusHash: UInt = 0
    private let focusConfirmation = OPDFocusConfirmation()

    private func notifyFocusedElementChanged(_ kind: OPDInputContextKind) {
        onFocusedElementChanged?(kind)
        scheduleTokenConfirmation()
    }

    /// M17: re-inspect the system-wide focused element 200 ms after a notify
    /// candidate and fire `onAnyFocusChanged` only when the settled identity
    /// differs from the last confirmed one (a real field switch / departure).
    private func scheduleTokenConfirmation() {
        focusConfirmation.schedule { [weak self] in
            self?.evaluateSystemFocusedElementAsync(trigger: "tokenSettle", allowHide: false)
        }
    }
    var onScreenLockedDetected: (() -> Void)?
    var onScreenUnlockedDetected: (() -> Void)?
    var onInputProtectionChecked: ((Bool) -> Void)?
    /// Double tap on the native lock-screen password field while the session is
    /// locked: the moment the floating PIN pad should surface. The kernel
    /// GT9966 touch-edge feed drives this path — no AX queries against
    /// SecurityAgent (unsafe/hang-prone at lock).
    var onLockFieldDoubleTap: (() -> Void)?
    private var wasScreenLocked: Bool = false
    private var wasSessionScreenLocked: Bool = false
    // Lock-screen field-tap tracking for OPDLockFieldGesture classification.
    private var lockFieldLastTapAt: CFTimeInterval?
    private var lockFieldLastTapLoc: NSPoint?

    private var hideWork: DispatchWorkItem?
    private var opaqueHideCheckWork: DispatchWorkItem?
    private var deactivateFocusWorks: [DispatchWorkItem] = []
    private var mouseDownCheckWork: DispatchWorkItem?
    private var tapFollowupWorks: [DispatchWorkItem] = []
    private var doubleTapUpWork: DispatchWorkItem?
    private var doubleTapBurstWorks: [DispatchWorkItem] = []
    private var secureCheckWorks: [DispatchWorkItem] = []
    private var secureWatchTimer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var mouseDownMonitor: Any?
    private var mouseUpMonitor: Any?
    private var localMouseDownMonitor: Any?
    private var directTouchMonitor: Any?
    private var lastTouchOrMouseDownTime: CFTimeInterval = -1.0
    private var lastHidTouchDownTime: CFTimeInterval = -1.0
    private var hidSingleFingerDownActive: Bool = false
    private var lastExternalTapUpEvalTime: CFTimeInterval = -1.0
    private var lastPointerDownWasInsideKeyboard: Bool = false
    private var openedManuallyInPID: pid_t = 0
    private var openedByIBeamInPID: pid_t = 0
    private var manualAxEnabledPIDs: Set<pid_t> = []
    private var manualAxInFlightPIDs: Set<pid_t> = []
    private var manualAxAttempts: [pid_t: Int] = [:]
    private var cachedIBeamTiffs: [Data]?
    private var lastCursorProbeLoc: NSPoint = .zero
    private var lastCursorProbeTime: CFTimeInterval = -10.0
    var debugLogging: Bool = false
    private var doubleTapDetector = OPDDoubleTapDetector()
    private var pendingDoubleTapUpCheck: Bool = false
    private var pendingDoubleTapIsLocal: Bool = false
    private var pendingDoubleTapGestureID: UInt64 = 0
    private var doubleTapGeneration: UInt64 = 0
    private var doubleTapProbeGate = OPDDoubleTapProbeGate()
    private var startEpoch: UInt64 = 0
    private var appEpoch: UInt64 = 0
    private var focusCommitSeq: UInt64 = 0
    private var overlayEvalGeneration: UInt64 = 0
    private var passiveSyncGeneration: UInt64 = 0
    private var nextTapProbeID: UInt64 = 0
    private var inFlightTapProbeIDs: Set<UInt64> = []

    // Tracks manual dismissal on the current focused element so keyboard keeps the caret
    // alive, ignores taps outside the dismissed input, and re-pops when user re-taps the field.
    private var currentFocusedHash: UInt = 0
    private var lastFocusedRole: String = ""
    private var lastShownPID: pid_t = 0
    private var lastShownHash: UInt = 0
    private var lastShownRole: String = ""
    private var lastShownFrame: CGRect = .zero
    private var suppression = OPDFocusSuppressionState()
    private var isStarted: Bool = false

    /// M20 (maintainer review, P1): the phone listener is the second reason to
    /// keep the RESIDENT cross-process observation mounted (the M7 focus token
    /// lives off it). The store is the source of truth; the app delegate injects
    /// it. No provider (host fixtures / pre-wiring) → observe as before, so the
    /// gate never changes display behaviour on its own.
    var remoteEnabledProvider: (() -> Bool)?
    private var shouldObserve: Bool {
        OPDFocusObservePolicy.shouldObserve(
            autoPopupEnabled: keyboard?.autoPopupEnabled ?? false,
            remoteKeyboardEnabled: remoteEnabledProvider?() ?? true)
    }

    /// M13 (audit item 5): the single DISPLAY-suppression decision (pure seam in
    /// OPDFocusPolicy.swift, host-tested). Consulted by every show/hide site only —
    /// the focus observation bookkeeping never asks this. `hasKeyboardPeer` =
    /// external hardware keyboard OR an active phone session (bridge), a strict
    /// superset of the pre-refactor inline `hasExternalHardwareKeyboard` checks.
    private var isDisplaySuppressed: Bool {
        guard let kbd = keyboard else { return false }
        return OPDFocusSuppressionPolicy.shouldSuppressAutoShow(
            silenceOnExternalKeyboard: kbd.silenceOnExternalKeyboard,
            hasKeyboardPeer: bridge?.hasKeyboardPeer ?? false)
    }

    // Zero-TCC Secure Event Input rising-edge detector (catches SecurityAgent password
    // sheets & NSSecureTextField dialogs automatically even without Accessibility!).
    private var wasSecureInputActive: Bool = false
    private var openedBySecureInput: Bool = false

    // Latency measurement & deduplication timestamps (CACurrentMediaTime seconds)
    private var lastTapDownTime: CFTimeInterval = 0
    private var lastAutoShowTime: CFTimeInterval = 0

    nonisolated private static let editableRoles: Set<String> = [
        "AXTextField",
        "AXSecureTextField",
        "AXTextArea",
        "AXSearchField",
        "AXTextView",
    ]

    nonisolated private static let textContainerRoles: Set<String> = [
        "AXGroup",
        "AXGenericElement",
        "AXUnknown",
        "AXParagraph",
        "AXHeading",
        "AXCell",
        "AXLayoutArea",
        "",
    ]

    private static let batchAttributes: CFArray = [
        kAXEnabledAttribute as CFString,
        kAXRoleAttribute as CFString,
        "AXEditable" as CFString,
        kAXSubroleAttribute as CFString,
    ] as CFArray

    init(keyboard: OPDKeyboardController, bridge: OPDTouchBridge) {
        self.keyboard = keyboard
        self.bridge = bridge
        AXUIElementSetMessagingTimeout(systemWideElement, 0.08)
    }

    /// Asynchronously reads up to 64 characters before the text caret from the currently focused AX element
    /// (used by Stage 2 QuickType prediction bar without ever blocking @MainActor).
    func readTextBeforeCursorAsync(completion: @escaping @MainActor (String) -> Void) {
        guard AXIsProcessTrusted(), let elem = lastFocusedElement else {
            completion("")
            return
        }
        axQueue.async {
            AXUIElementSetMessagingTimeout(elem, 0.025)
            var valRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(elem, kAXValueAttribute as CFString, &valRef) == .success,
                  let fullStr = valRef as? String, !fullStr.isEmpty else {
                Task { @MainActor in completion("") }
                return
            }
            var caretEnd = fullStr.utf16.count
            var rangeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(elem, kAXSelectedTextRangeAttribute as CFString, &rangeRef) == .success,
               let rv = rangeRef, CFGetTypeID(rv) == AXValueGetTypeID() {
                var cfRange = CFRange(location: 0, length: 0)
                if AXValueGetValue(rv as! AXValue, .cfRange, &cfRange), cfRange.location >= 0 {
                    caretEnd = min(fullStr.utf16.count, cfRange.location)
                }
            }
            let startIdx = max(0, caretEnd - 64)
            let ns = fullStr as NSString
            let slice = ns.substring(with: NSRange(location: startIdx, length: max(0, caretEnd - startIdx)))
            Task { @MainActor in completion(slice) }
        }
    }

    var isTrusted: Bool {
        AXIsProcessTrusted()
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true
        startEpoch &+= 1

        let wsnc = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let pid = app?.processIdentifier ?? 0
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                self.checkSecureInputTransition(trigger: "activate_secure")
                self.scheduleSecureInputBurst(trigger: "activate_secure")
                self.handleFrontAppChanged(pid: pid)
            }
        })
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didTerminateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let pid = app?.processIdentifier ?? 0
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                if pid != 0 {
                    self.manualAxEnabledPIDs.remove(pid)
                    self.manualAxInFlightPIDs.remove(pid)
                    self.manualAxAttempts.removeValue(forKey: pid)
                }
            }
        })
        // SecurityAgent password prompts deactivate the foreground app without activating
        // a normal NSRunningApplication; checking Secure Event Input here catches them with 0 polling!
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didDeactivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                self.scheduleSecureInputBurst(trigger: "deactivate_secure")
                // Non-activating overlays (Spotlight, XPC sheets) deactivate the front app
                // without firing didActivateApplicationNotification; probe system-wide focus!
                for w in self.deactivateFocusWorks { w.cancel() }
                self.deactivateFocusWorks.removeAll()
                for delay in [0.08, 0.25, 0.50] {
                    let work = DispatchWorkItem { [weak self] in
                        guard let self, self.isStarted, let kbd = self.keyboard, !kbd.isInNativeLockScreen, kbd.autoPopupEnabled, !kbd.isVisible, AXIsProcessTrusted() else { return }
                        self.evaluateSystemFocusedElementAsync(trigger: "deactivate_focus", allowHide: false, overlayOnly: true)
                    }
                    self.deactivateFocusWorks.append(work)
                    DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
                }
            }
        })

        // Event-driven click monitors (ZERO polling):
        // 1) leftMouseDown clears manual-dismiss suppression immediately, detects double-tap on
        //    focused inputs (even when autoPopupEnabled == false), and fires an early probe so
        //    clicks into Spotlight, sheets, or already-focused fields pop BEFORE finger lift.
        mouseDownMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            guard ev.cgEvent?.getIntegerValueField(.eventSourceUserData) != OPDTouchConstants.syntheticEventTag else { return }
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                self.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: false)
            }
        }
        localMouseDownMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            guard ev.cgEvent?.getIntegerValueField(.eventSourceUserData) != OPDTouchConstants.syntheticEventTag else { return ev }
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                self.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: true)
            }
            return ev
        }

        // 1b) Direct MultiTouch global monitor: in kModeTouch (native macOS 27 direct touch),
        //     some apps/sheets (TextEdit Save sheet, Safari, Electron/WebKit) consume direct
        //     touch without synthesizing a global .leftMouseDown event. Listen to .directTouch
        //     began/ended (deduplicated against .leftMouseDown within 40 ms) so double-tap works!
        directTouchMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.directTouch]) { [weak self] ev in
            let began = ev.touches(matching: .began, in: nil)
            let ended = ev.touches(matching: .ended, in: nil)
            let loc = NSEvent.mouseLocation
            let tNow = CACurrentMediaTime()
            if !began.isEmpty && ev.touches(matching: .touching, in: nil).count == 1 {
                Task { @MainActor [weak self] in
                    guard let self, self.isStarted else { return }
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] directTouch began loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    // Deduplicate if .leftMouseDown already fired for this exact tap
                    if (tNow - self.lastTouchOrMouseDownTime) < 0.04 { return }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: false)
                }
            } else if !ended.isEmpty && ev.touches(matching: .touching, in: nil).isEmpty {
                Task { @MainActor [weak self] in
                    guard let self, self.isStarted, let kbd = self.keyboard else { return }
                    guard !self.lastPointerDownWasInsideKeyboard else {
                        self.pendingDoubleTapUpCheck = false
                        return
                    }
                    let effectiveLoc: NSPoint = {
                        if let tloc = self.lastTapScreenLoc, (tNow - self.lastTapDownTime) < 0.8 {
                            return tloc
                        }
                        return loc
                    }()
                    if self.pendingDoubleTapUpCheck && kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        let isLocal = self.pendingDoubleTapIsLocal
                        let gestureID = self.pendingDoubleTapGestureID
                        self.pendingDoubleTapUpCheck = false
                        self.scheduleDoubleTapUpFollowup(at: effectiveLoc, allowSelfPid: isLocal, gestureID: gestureID)
                    }
                }
            }
        }

        // 1c) Zero-TCC kernel TouchScreen HID edge observer (0x27c6:0x9966): in macOS 27
        //     kModeTouch, global NSEvent monitors do NOT receive direct-touch events consumed
        //     by other apps/sheets. Observing 0->1 / 1->0 transitions straight from our driver
        //     guarantees reliable double-tap summoning across ALL apps (0 CPU while dragging).
        bridge?.onTouchScreenEdge = { [weak self] isDown, normX, normY in
            Task { @MainActor [weak self] in
                guard let self, self.isStarted, let scr = opdBuiltinNSScreen()?.frame else { return }
                let loc = NSPoint(x: scr.minX + normX * scr.width, y: scr.maxY - normY * scr.height)
                let tNow = CACurrentMediaTime()
                if isDown {
                    self.hidSingleFingerDownActive = true
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] hidTouch down loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: true)
                } else if let kbd = self.keyboard {
                    // Ignore simultaneous multi-finger pinch/scroll/swipe starts (where all
                    // fingers appear in the first report); staggered 0->1->2->0 releases are
                    // handled only by duration guard below since OPDHidBridge emits 0->1/N->0.
                    guard self.hidSingleFingerDownActive else {
                        self.pendingDoubleTapUpCheck = false
                        return
                    }
                    self.hidSingleFingerDownActive = false
                    guard !kbd.isInNativeLockScreen else {
                        self.pendingDoubleTapUpCheck = false
                        return
                    }
                    if self.lastPointerDownWasInsideKeyboard {
                        self.pendingDoubleTapUpCheck = false
                        return
                    }
                    guard !kbd.containsScreenPoint(loc) else {
                        self.pendingDoubleTapUpCheck = false
                        return
                    }
                    if self.pendingDoubleTapUpCheck && kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        let isLocal = self.pendingDoubleTapIsLocal
                        let gestureID = self.pendingDoubleTapGestureID
                        self.pendingDoubleTapUpCheck = false
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal, gestureID: gestureID)
                        return
                    }
                    guard kbd.autoPopupEnabled else { return }
                    // Ignore long scroll/drag releases starting inside an input box (onTouchScreenEdge
                    // reports finger-down coordinates on release).
                    if !kbd.isVisible && (tNow - self.lastHidTouchDownTime) > 0.45 {
                        return
                    }
                    guard (tNow - self.lastExternalTapUpEvalTime) >= 0.05 else { return }
                    self.lastExternalTapUpEvalTime = tNow
                    self.mouseDownCheckWork?.cancel()
                    self.mouseDownCheckWork = nil
                    self.scheduleSecureInputBurst(trigger: "tap_secure")
                    if kbd.isVisible && (tNow - self.lastAutoShowTime) < 0.35 {
                        return
                    }
                    self.reevaluateAfterExternalTap(at: loc, trigger: "hidTouchUp")
                }
            }
        }

        // 2) leftMouseUp catches focus changes finalized on release (e.g., web inputs or
        //    controls that focus on mouseUp), SecurityAgent password sheets, double-tap
        //    follow-up when focus settled on release, and auto-hide.
        mouseUpMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] ev in
            guard ev.cgEvent?.getIntegerValueField(.eventSourceUserData) != OPDTouchConstants.syntheticEventTag else { return }
            let mouseLoc = NSEvent.mouseLocation
            Task { @MainActor [weak self] in
                guard let self, self.isStarted, let kbd = self.keyboard else { return }
                guard !kbd.isInNativeLockScreen else {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                if self.lastPointerDownWasInsideKeyboard {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                let tNow = CACurrentMediaTime()
                // In macOS 27 kModeTouch, NSEvent.mouseLocation can lag behind the actual finger
                // coordinate from hidTouch; prefer lastTapScreenLoc when recorded < 0.8s ago.
                let usedLastTapLoc = (self.lastTapScreenLoc != nil) && (tNow - self.lastTapDownTime) < 0.8
                let loc: NSPoint = usedLastTapLoc ? self.lastTapScreenLoc! : mouseLoc
                guard !kbd.containsScreenPoint(loc) else {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                if self.pendingDoubleTapUpCheck {
                    let isLocal = self.pendingDoubleTapIsLocal
                    let gestureID = self.pendingDoubleTapGestureID
                    self.pendingDoubleTapUpCheck = false
                    if kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal, gestureID: gestureID)
                        return
                    }
                }
                guard kbd.autoPopupEnabled else { return }
                if usedLastTapLoc && !kbd.isVisible && (tNow - self.lastTapDownTime) > 0.45 {
                    return
                }
                guard (tNow - self.lastExternalTapUpEvalTime) >= 0.05 else { return }
                self.lastExternalTapUpEvalTime = tNow
                self.mouseDownCheckWork?.cancel()
                self.mouseDownCheckWork = nil
                self.scheduleSecureInputBurst(trigger: "tap_secure")
                // Avoid duplicate AX IPC or premature autoHide right after show() from this same tap
                if kbd.isVisible && (tNow - self.lastAutoShowTime) < 0.35 {
                    return
                }
                self.reevaluateAfterExternalTap(at: loc, trigger: "mouseUp")
            }
        }

        wasSecureInputActive = IsSecureEventInputEnabled()
        startSecureInputWatcher()
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
        opdKbdPerfLog("[kbd-focus] started trusted=\(isTrusted ? 1 : 0) activePID=\(activePID) secure=\(wasSecureInputActive ? 1 : 0)")
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        startEpoch &+= 1
        appEpoch &+= 1
        evalGeneration &+= 1
        overlayEvalGeneration &+= 1
        doubleTapGeneration &+= 1
        passiveSyncGeneration &+= 1
        focusCommitSeq &+= 1
        stopSecureInputWatcher()
        cancelPendingDebounces()
        detachObserver()
        let wsnc = NSWorkspace.shared.notificationCenter
        for o in workspaceObservers { wsnc.removeObserver(o) }
        workspaceObservers.removeAll()
        if let m = mouseDownMonitor {
            NSEvent.removeMonitor(m)
            mouseDownMonitor = nil
        }
        if let m = localMouseDownMonitor {
            NSEvent.removeMonitor(m)
            localMouseDownMonitor = nil
        }
        if let m = mouseUpMonitor {
            NSEvent.removeMonitor(m)
            mouseUpMonitor = nil
        }
        if let m = directTouchMonitor {
            NSEvent.removeMonitor(m)
            directTouchMonitor = nil
        }
        bridge?.onTouchScreenEdge = nil
        doubleTapDetector.reset()
        pendingDoubleTapUpCheck = false
        lockFieldLastTapAt = nil
        lockFieldLastTapLoc = nil
        pendingDoubleTapGestureID = 0
        inFlightTapProbeIDs.removeAll()
        suppression.resetAll()
        openedManuallyInPID = 0
        openedByIBeamInPID = 0
        lastFocusedElement = nil
        lastFocusedPID = 0
        lastFocusedRole = ""
        lastFocusedFrameInScreen = .zero
        currentFocusedHash = 0
        focusTracker.adoptContext(.normal)
        confirmedFocusHash = 0
        lastShownPID = 0
        lastShownHash = 0
        lastShownRole = ""
        lastShownFrame = .zero
        lastPointerDownWasInsideKeyboard = false
        lastExternalTapUpEvalTime = -1.0
        lastTapDownTime = 0
        lastTapScreenLoc = nil
        lastAutoShowTime = 0
        lastTouchOrMouseDownTime = -1.0
        lastHidTouchDownTime = -1.0
        hidSingleFingerDownActive = false
        openedBySecureInput = false
        wasSecureInputActive = false
        lastCursorProbeLoc = .zero
        lastCursorProbeTime = -10.0
        cachedIBeamTiffs = nil
        doubleTapProbeGate.reset()
        manualAxEnabledPIDs.removeAll()
        manualAxInFlightPIDs.removeAll()
        manualAxAttempts.removeAll()
    }

    func noteManualShow() {
        evalGeneration &+= 1
        overlayEvalGeneration &+= 1
        doubleTapGeneration &+= 1
        focusCommitSeq &+= 1
        pendingDoubleTapUpCheck = false
        pendingDoubleTapGestureID = 0
        doubleTapProbeGate.reset()
        cancelPendingDebounces()
        lastShownPID = 0
        lastShownHash = 0
        lastShownRole = ""
        lastShownFrame = .zero
        suppression.clear()
        focusTracker.clearSuppression()
        openedBySecureInput = false
        openedByIBeamInPID = 0
        openedManuallyInPID = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID
    }

    func noteManualDismiss() {
        focusTracker.markManuallyDismissed()
        let now = CACurrentMediaTime()
        let useLastShown = (currentFocusedHash == 0 || lastFocusedRole.isEmpty) && lastShownPID != 0
        let dismissPid: pid_t = useLastShown
            ? lastShownPID
            : (lastFocusedPID != 0
                ? lastFocusedPID
                : (NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID))
        let dismissHash: UInt = useLastShown ? lastShownHash : currentFocusedHash
        let dismissRole: String = useLastShown ? lastShownRole : lastFocusedRole
        let dismissFrame: CGRect = useLastShown ? lastShownFrame : lastFocusedFrameInScreen
        lastPointerDownWasInsideKeyboard = true
        openedManuallyInPID = 0
        openedByIBeamInPID = 0
        openedBySecureInput = false
        evalGeneration &+= 1
        overlayEvalGeneration &+= 1
        doubleTapGeneration &+= 1
        passiveSyncGeneration &+= 1
        focusCommitSeq &+= 1
        doubleTapProbeGate.reset()
        suppression.noteManualDismiss(
            pid: dismissPid,
            focusedHash: dismissHash,
            role: dismissRole,
            focusedFrame: dismissFrame,
            timestamp: now
        )
        if debugLogging {
            opdKbdPerfLog(String(
                format: "[kbd-focus] manualDismiss pid=%d role=%@ hash=%lu frame=(%.0f,%.0f,%.0f,%.0f)",
                dismissPid, dismissRole.isEmpty ? "none" : dismissRole,
                dismissHash,
                dismissFrame.minX, dismissFrame.minY,
                dismissFrame.width, dismissFrame.height
            ))
        }
        cancelPendingDebounces()
    }

    /// Zero-TCC I-beam system cursor check used ONLY as a controlled fallback on real user taps
    /// inside AX-opaque apps (such as Qt 6 WeChat) that return empty AXFocusedUIElement & hit-test.
    private func isCurrentSystemCursorIBeam() -> Bool {
        if cachedIBeamTiffs == nil {
            var refs: [Data] = []
            if let d1 = NSCursor.iBeam.image.tiffRepresentation { refs.append(d1) }
            if let d2 = NSCursor.iBeamCursorForVerticalLayout.image.tiffRepresentation { refs.append(d2) }
            if !refs.isEmpty {
                cachedIBeamTiffs = refs
            }
        }
        guard let refs = cachedIBeamTiffs, !refs.isEmpty,
              let curData = NSCursor.currentSystem?.image.tiffRepresentation else {
            return false
        }
        return refs.contains(curData)
    }

    @MainActor
    private func screenFrameContaining(point: NSPoint? = nil, rect: CGRect = .zero) -> CGRect {
        if !rect.isEmpty {
            if let hit = NSScreen.screens.first(where: { $0.frame.intersects(rect) }) {
                return hit.frame
            }
        }
        if let pt = point {
            if let hit = NSScreen.screens.first(where: { $0.frame.contains(pt) }) {
                return hit.frame
            }
        }
        return opdBuiltinNSScreen()?.frame ?? NSScreen.screens.first?.frame ?? NSScreen.main?.frame ?? .zero
    }

    /// Click-free synthetic `.mouseMoved` probe for macOS 27 `kModeTouch`: direct finger
    /// touches do not move the WindowServer pointer, so AX-opaque apps (WeChat, Soda Music)
    /// leave `NSCursor.currentSystem` as Arrow unless we move the pointer to the tap point.
    @MainActor
    @discardableResult
    private func probeCursorAtTapIfNeeded(_ pt: NSPoint, now: CFTimeInterval) -> Bool {
        guard !isSessionScreenLocked() else { return false }
        if (now - lastCursorProbeTime) < 0.16 &&
            hypot(pt.x - lastCursorProbeLoc.x, pt.y - lastCursorProbeLoc.y) < 12.0 {
            return false
        }
        guard let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY,
              primaryMaxY > 0 else {
            return false
        }
        lastCursorProbeLoc = pt
        lastCursorProbeTime = now
        let qPt = CGPoint(x: pt.x, y: primaryMaxY - pt.y)
        let nudgePt = CGPoint(x: qPt.x + 1.0, y: qPt.y)
        if let ev1 = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved, mouseCursorPosition: nudgePt, mouseButton: .left) {
            ev1.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            ev1.post(tap: .cghidEventTap)
        }
        if let ev2 = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved, mouseCursorPosition: qPt, mouseButton: .left) {
            ev2.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            ev2.post(tap: .cghidEventTap)
        }
        return true
    }

    /// Event-driven burst (+120ms / +350ms / +750ms) for instant response after user tap or app switch.
    private func scheduleSecureInputBurst(trigger: String) {
        cancelSecureChecks()
        for delay in [0.12, 0.35, 0.75] {
            let work = DispatchWorkItem { [weak self] in
                guard let self, self.isStarted else { return }
                self.checkSecureInputTransition(trigger: trigger)
            }
            secureCheckWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func cancelSecureChecks() {
        for w in secureCheckWorks { w.cancel() }
        secureCheckWorks.removeAll()
    }

    /// Coalesced ultra-low-cost (0.5s, tolerance 0.25s, ~15us, ZERO AX IPC) watcher for
    /// IsSecureEventInputEnabled() transitions. Required because EnableSecureEventInput() blocks
    /// global NSEvent monitors and SecurityAgent XPC password sheets can appear without firing
    /// NSWorkspace.didActivateApplicationNotification.
    private func startSecureInputWatcher() {
        stopSecureInputWatcher()
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isStarted else { return }
                self.checkSecureInputTransition(trigger: "secure_watch")
            }
        }
        t.tolerance = 0.25
        RunLoop.main.add(t, forMode: .common)
        secureWatchTimer = t
    }

    private func stopSecureInputWatcher() {
        secureWatchTimer?.invalidate()
        secureWatchTimer = nil
    }

    private func currentSessionLockSnapshot() -> OPDSessionLockSnapshot {
        guard geteuid() >= 500 else {
            return .valid(onConsole: true, screenIsLocked: false)
        }
        let dict = CGSessionCopyCurrentDictionary() as? [String: Any]
        return OPDSessionLockSnapshot.fromCGSessionDictionary(dict)
    }

    private func isSessionScreenLocked() -> Bool {
        if case .valid(_, let screenIsLocked) = currentSessionLockSnapshot() {
            return screenIsLocked
        }
        return false
    }

    /// Zero-TCC detection of macOS password dialogs (SecurityAgent / NSSecureTextField):
    /// pops keyboard on Secure Event Input rising edge (false -> true) and auto-hides when
    /// the password prompt closes (true -> false). Also monitors CGSSessionScreenIsLocked
    /// rising AND falling edges (plus verified unlocked reconciliation) as a fallback when
    /// distnoted delays or drops notifications, while remaining conservative on `.unknown`.
    private func checkSecureInputTransition(trigger: String) {
        let nowSecure = IsSecureEventInputEnabled()
        let snapshot = currentSessionLockSnapshot()
        let prevCGLocked = wasSessionScreenLocked
        let isValidOnConsole: Bool
        let isCGLocked: Bool
        switch snapshot {
        case .valid(let onConsole, let screenIsLocked):
            isValidOnConsole = onConsole
            isCGLocked = screenIsLocked
            if onConsole {
                wasSessionScreenLocked = screenIsLocked
                if prevCGLocked && !screenIsLocked {
                    onScreenUnlockedDetected?()
                }
            } else {
                // Session switched off-console (e.g. Path 2B LoginWindow); do not synthesize an
                // Aqua unlock here—returning to console resets via sessionDidBecomeActiveNotification.
                wasSessionScreenLocked = false
            }
            // Reconcile any timed-out `.pending` native cycle (after an `.unknown` 1.5 s check)
            // or stale `.confirmed` native cycle (fast unlock between 500 ms polls + dropped unlock).
            _ = OPDUnlockDaemonClient.reconcileNativeLockCycle(
                snapshot: snapshot,
                source: "secure_watch_poll"
            )
        case .unknown:
            // Failed/incomplete CGSession query: NEVER treat as unlocked or synthesize a falling edge.
            isValidOnConsole = false
            isCGLocked = prevCGLocked
        }

        onInputProtectionChecked?(nowSecure || !isValidOnConsole || isCGLocked)
        let locked = nowSecure && isCGLocked
        let prevLocked = wasScreenLocked
        wasScreenLocked = locked
        // If native LockScreen (e.g. Ctrl+Cmd+Q / SACLockScreenImmediate) is active, notify on
        // rising edge (fallback in case distnoted delayed com.apple.screenIsLocked) and skip
        // showing the hidden Aqua keyboard.
        if locked || isCGLocked {
            wasSecureInputActive = nowSecure
            if (!prevLocked && locked) || (isValidOnConsole && !prevCGLocked && isCGLocked) {
                // Fresh lock cycle: stale double-tap history from the previous
                // desktop session (or lock cycle) must not leak into the new
                // one — the very first tap after locking could otherwise pair
                // with a tap recorded seconds ago.
                lockFieldLastTapAt = nil
                lockFieldLastTapLoc = nil
                onScreenLockedDetected?()
            }
            // Do NOT auto-summon the lock surface from the 0.5 s watcher:
            // locked stays true for the entire lock session, so auto-summoning
            // whenever !kbd.isVisible would immediately re-open any surface
            // the user just dismissed. Summoning on the native lock screen is
            // strictly explicit (double-tap on the native password field or
            // tapping the floating toggle capsule).
            return
        }
        let prev = wasSecureInputActive
        wasSecureInputActive = nowSecure

        // A manually opened keyboard stays visible across field changes. Restore
        // the input context even when automatic pop-up and AX observation are off.
        if prev && !nowSecure && keyboard?.isVisible == true {
            notifyFocusedElementChanged(lastInputContextKind == .password ? .normal : lastInputContextKind)
        }

        if !prev && nowSecure {
            // Even if the keyboard is already visible (or autoPopup is off), immediately enforce
            // password context so candidates/predictions are hidden and Shift one-shot is cleared.
            notifyFocusedElementChanged(.password)
            guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
            cancelSecureChecks()
            if isDisplaySuppressed { return }
            guard !kbd.isVisible else { return }
            openedBySecureInput = true
            lastShownPID = 0
            lastShownHash = 0
            lastShownRole = ""
            lastShownFrame = .zero
            let now = CACurrentMediaTime()
            let ctx = OPDFocusPerfContext(
                trigger: trigger,
                pid: 0,
                role: "SecureEventInput",
                tTapDown: lastTapDownTime,
                tEventStart: now,
                tAxFetchMs: 0.0,
                tEditableMs: 0.0,
                inputContextKind: .password
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
        } else if prev && !nowSecure && openedBySecureInput {
            openedBySecureInput = false
            if let kbd = keyboard, kbd.isVisible && currentFocusedHash == 0 {
                scheduleAutoHide()
            }
        }
    }

    func refreshSettingAndTrust() {
        guard isStarted else { return }
        // M17: the auto-popup setting gates DISPLAY only (every show/hide site
        // self-gates); keep the observer and front-app evaluation mounted so the
        // M7 focus token keeps moving with the setting off. M20: with BOTH
        // settings off the resident observation is unmounted instead.
        if !shouldObserve {
            appEpoch &+= 1
            evalGeneration &+= 1
            overlayEvalGeneration &+= 1
            doubleTapGeneration &+= 1
            pendingDoubleTapUpCheck = false
            pendingDoubleTapGestureID = 0
            inFlightTapProbeIDs.removeAll()
            doubleTapProbeGate.reset()
            cancelPendingDebounces()
            detachObserver()
            suppression.resetAll()
            focusTracker.clearSuppression()
            openedManuallyInPID = 0
            openedByIBeamInPID = 0
            lastFocusedElement = nil
            lastFocusedPID = 0
            lastFocusedRole = ""
            lastFocusedFrameInScreen = .zero
            currentFocusedHash = 0
            focusTracker.adoptContext(.normal)
            confirmedFocusHash = 0
            lastShownPID = 0
            lastShownHash = 0
            lastShownRole = ""
            lastShownFrame = .zero
            return
        }
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
    }

    /// Lazily enables Chromium/Electron/custom-view accessibility trees once per PID
    /// (off-main on axQueue with short timeout so slow apps never stall 120 Hz UI).
    @discardableResult
    private func ensureManualAccessibilityAsync(for pid: pid_t) -> Bool {
        guard isStarted, pid != 0, pid != ProcessInfo.processInfo.processIdentifier,
              !manualAxEnabledPIDs.contains(pid), !manualAxInFlightPIDs.contains(pid),
              (manualAxAttempts[pid] ?? 0) < 3,
              AXIsProcessTrusted() else { return false }
        let sEpoch = startEpoch
        manualAxInFlightPIDs.insert(pid)
        manualAxAttempts[pid] = (manualAxAttempts[pid] ?? 0) + 1
        axQueue.async { [weak self] in
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.04)
            let setRC = AXUIElementSetAttributeValue(appElem, "AXManualAccessibility" as CFString, kCFBooleanTrue)
            let ok = (setRC == .success || setRC == .attributeUnsupported)
            Task { @MainActor [weak self] in
                guard let self, self.isStarted, self.startEpoch == sEpoch else { return }
                self.manualAxInFlightPIDs.remove(pid)
                if ok {
                    self.manualAxEnabledPIDs.insert(pid)
                }
            }
        }
        return true
    }

    private func handleFrontAppChanged(pid: pid_t) {
        guard isStarted else { return }
        let myPID = ProcessInfo.processInfo.processIdentifier
        if pid == 0 || pid == myPID { return }

        // M17/M20: the resident observation is gated by shouldObserve (auto-popup
        // OR the phone listener), not by the display setting alone.
        guard shouldObserve else {
            detachObserver()
            return
        }
        guard AXIsProcessTrusted() else {
            detachObserver()
            return
        }

        let switched = (pid != activePID)
        let decision = opdDecideFrontAppSwitch(
            newPID: pid,
            lastFocusedPID: lastFocusedPID,
            lastShownPID: lastShownPID,
            openedByIBeamInPID: openedByIBeamInPID,
            now: CACurrentMediaTime(),
            lastTapDownTime: lastTapDownTime,
            hasInFlightDoubleTap: pendingDoubleTapUpCheck || !doubleTapBurstWorks.isEmpty || doubleTapUpWork != nil,
            hasInFlightTapProbe: mouseDownCheckWork != nil || !tapFollowupWorks.isEmpty || !inFlightTapProbeIDs.isEmpty
        )
        if switched {
            if !decision.preserveCommittedState {
                suppression.resetAll()
                focusTracker.clearSuppression()
                openedManuallyInPID = 0
                openedByIBeamInPID = 0
                lastFocusedElement = nil
                lastFocusedPID = 0
                lastFocusedRole = ""
                lastFocusedFrameInScreen = .zero
                currentFocusedHash = 0
                focusTracker.adoptContext(.normal)
                confirmedFocusHash = 0
                lastShownPID = 0
                lastShownHash = 0
                lastShownRole = ""
                lastShownFrame = .zero
                notifyFocusedElementChanged(.normal)
                hideWork?.cancel()
                hideWork = nil
                opaqueHideCheckWork?.cancel()
                opaqueHideCheckWork = nil
                for w in deactivateFocusWorks { w.cancel() }
                deactivateFocusWorks.removeAll()
                if !decision.preserveInFlightTapProbes {
                    appEpoch &+= 1
                    overlayEvalGeneration &+= 1
                    doubleTapGeneration &+= 1
                    pendingDoubleTapUpCheck = false
                    pendingDoubleTapGestureID = 0
                    doubleTapProbeGate.reset()
                    cancelPendingDebounces()
                }
            } else if openedManuallyInPID != pid {
                openedManuallyInPID = 0
            }
        }
        _ = ensureManualAccessibilityAsync(for: pid)

        // Passive sync ONLY on real cross-app switch: never clobber same-app manual dismiss
        // cooldown on Mission Control/Spotlight return, and use a separate generation counter
        // so an in-flight first tap into the newly activated app is never cancelled.
        if switched {
            if !decision.preserveCommittedState {
                evaluateFocusedElementAsync(for: pid, trigger: "activate", allowHide: true, passiveSyncOnly: true)
            }
            attachObserver(to: pid)
        }
    }

    private func attachObserver(to pid: pid_t) {
        guard isStarted else { return }
        // M20: the AXObserver IS the resident cross-process observation — same
        // policy gate as the front-app evaluation (auto-popup OR phone listener).
        guard shouldObserve else { return }
        detachObserver()
        activePID = pid
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, element, notif, refcon in
            guard let refcon else { return }
            let monitor = Unmanaged<OPDFocusMonitor>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            let elemCopy = element
            // AXObserver source is scheduled on CFRunLoopGetMain(), so invoke directly
            // on the main thread with zero Task deferral hops.
            MainActor.assumeIsolated {
                monitor.handleAXNotification(name: notifName, element: elemCopy)
            }
        }, &obs)

        guard err == .success, let obs else { return }
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        AXObserverAddNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        observer = obs
        observedApp = appElem
    }

    private func detachObserver() {
        if let obs = observer {
            if let appElem = observedApp {
                AXObserverRemoveNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString)
            }
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
            observer = nil
        }
        observedApp = nil
        activePID = 0
    }

    private func handleAXNotification(name: String, element: AXUIElement) {
        // M17: with the auto-popup setting off the M7 focus token must keep
        // moving — the observer mount itself is already gated by shouldObserve.
        guard keyboard != nil, AXIsProcessTrusted() else { return }
        let t0 = CACurrentMediaTime()
        if name == (kAXFocusedUIElementChangedNotification as String) {
            // If a non-activating overlay (e.g. Spotlight) currently owns keyboard focus,
            // don't let the underlying frontmost app's stale AX notification hide the keyboard.
            let allowHide = (lastFocusedPID == 0 || lastFocusedPID == activePID)
            evaluateElementAsync(element, pid: activePID, trigger: "ax_focus", tStart: t0, allowHide: allowHide)
        } else {
            evaluateFocusedElementAsync(for: activePID, trigger: "ax_win", allowHide: true)
        }
    }

    private func handleMouseDown(at loc: NSPoint, timestamp: CFTimeInterval, clickCount: Int, isLocal: Bool, fromHidTouch: Bool = false) {
        if debugLogging {
            opdKbdPerfLog(String(format: "[kbd-focus] mouseDown loc=(%.0f,%.0f) cc=%d local=%d hid=%d vis=%d dt=%.3f", loc.x, loc.y, clickCount, isLocal ? 1 : 0, fromHidTouch ? 1 : 0, (keyboard?.isVisible ?? false) ? 1 : 0, timestamp - lastTouchOrMouseDownTime))
        }
        // When GT9966 direct-touch HID just fired, suppress macOS's delayed/synthesized
        // leftMouseDown / directTouch (including clickCount==2) so stale NSEvent.mouseLocation
        // cannot poison doubleTapDetector or cancel the in-flight AX double-tap query.
        if !fromHidTouch && !isLocal && (timestamp - lastHidTouchDownTime) < 0.14 {
            return
        }
        if (timestamp - lastTouchOrMouseDownTime) < 0.035 && clickCount == 1 {
            if fromHidTouch {
                lastHidTouchDownTime = timestamp
            }
            return
        }
        lastTouchOrMouseDownTime = timestamp
        if fromHidTouch {
            lastHidTouchDownTime = timestamp
        }
        guard let kbd = keyboard else { return }
        // Native Aqua lock screen is up: our own surfaces (toggle / PIN pad /
        // QWERTY) still go through containsScreenPoint below, but taps on the
        // native password field / avatar / wallpaper run the pure field-gesture
        // classifier instead — the desktop AX double-tap machinery must never
        // query SecurityAgent at lock.
        if kbd.isInNativeLockScreen {
            if kbd.containsScreenPoint(loc) {
                doubleTapDetector.reset()
                pendingDoubleTapUpCheck = false
                lockFieldLastTapAt = nil
                lockFieldLastTapLoc = nil
                return
            }
            let scr = opdBuiltinNSScreen(displayID: bridge?.builtinDisplayID ?? 0)?.frame
                ?? (NSScreen.screens.first ?? NSScreen.main)?.frame
                ?? NSRect(x: 0, y: 0, width: 1008, height: 672)
            let fieldRect = OPDLockUnlockSurfaceGeometry.nativePasswordFieldHitRect(in: scr)
            guard fieldRect.contains(loc) else {
                lockFieldLastTapAt = nil
                lockFieldLastTapLoc = nil
                return
            }
            let gesture = OPDLockFieldGesture.classify(
                lastTapAt: lockFieldLastTapAt,
                now: timestamp,
                lastPoint: lockFieldLastTapLoc,
                point: CGPoint(x: loc.x, y: loc.y)
            )
            if gesture == .doubleTap {
                lockFieldLastTapAt = nil
                lockFieldLastTapLoc = nil
                opdKbdPerfLog(String(format: "[kbd-lock-tap] field double-tap loc=(%.0f,%.0f) hid=%d",
                                     loc.x, loc.y, fromHidTouch ? 1 : 0))
                onLockFieldDoubleTap?()
            } else {
                lockFieldLastTapAt = timestamp
                lockFieldLastTapLoc = loc
            }
            return
        }
        if kbd.containsScreenPoint(loc) {
            lastPointerDownWasInsideKeyboard = true
            opaqueHideCheckWork?.cancel()
            opaqueHideCheckWork = nil
            doubleTapDetector.reset()
            cancelDoubleTapBurst()
            pendingDoubleTapUpCheck = false
            return
        }
        lastPointerDownWasInsideKeyboard = false
        opaqueHideCheckWork?.cancel()
        opaqueHideCheckWork = nil
        lastTapDownTime = timestamp
        lastTapScreenLoc = loc

        let maxInterval = min(max(NSEvent.doubleClickInterval, 0.25), 0.60)
        let isDoubleTap = kbd.doubleTapToShowEnabled && doubleTapDetector.recordMouseDown(
            timestamp: timestamp,
            location: loc,
            clickCount: clickCount,
            maxInterval: maxInterval,
            maxDistance: 52.0
        )
        if isDoubleTap && !kbd.isVisible {
            hideWork?.cancel()
            hideWork = nil
            mouseDownCheckWork?.cancel()
            mouseDownCheckWork = nil
            cancelTapFollowups()
            cancelDoubleTapBurst()
            evalGeneration &+= 1
            overlayEvalGeneration &+= 1
            let gestureID = doubleTapProbeGate.beginNewGesture()
            pendingDoubleTapUpCheck = !isLocal
            pendingDoubleTapIsLocal = isLocal
            pendingDoubleTapGestureID = gestureID
            evaluateDoubleTapShowAsync(at: loc, allowSelfPid: isLocal, isFollowup: false, gestureID: gestureID)
            // Safety-net staggered burst: catches cross-app / WebKit / Electron / SwiftUI focus
            // shifts (and lazy AXManualAccessibility activation) that finalize after mouseDown.
            scheduleDoubleTapBurst(at: loc, allowSelfPid: isLocal, gestureID: gestureID, delays: [0.055, 0.16, 0.32, 0.52])
            return
        }

        if pendingDoubleTapUpCheck || !doubleTapBurstWorks.isEmpty || doubleTapUpWork != nil {
            cancelDoubleTapBurst()
            pendingDoubleTapUpCheck = false
            pendingDoubleTapGestureID = 0
            doubleTapGeneration &+= 1
            doubleTapProbeGate.reset()
        }
        cancelTapFollowups()
        if !kbd.isVisible {
            evalGeneration &+= 1
        }

        // If the user taps outside the keyboard while composing (e.g. blank area inside TextEdit
        // where the focused AXTextArea hash does not change), immediately clear active composition.
        if !isLocal && kbd.isVisible && kbd.isComposing {
            kbd.clearCompositionOnExternalTap()
        }

        guard !isLocal, kbd.autoPopupEnabled, !kbd.isVisible else { return }
        scheduleEarlyMouseDownCheck(at: loc)
    }

    private func cancelDoubleTapBurst() {
        doubleTapUpWork?.cancel()
        doubleTapUpWork = nil
        for w in doubleTapBurstWorks { w.cancel() }
        doubleTapBurstWorks.removeAll()
    }

    private func scheduleDoubleTapBurst(at loc: NSPoint, allowSelfPid: Bool, gestureID: UInt64, delays: [TimeInterval]) {
        for delay in delays {
            weak var weakWork: DispatchWorkItem?
            let work = DispatchWorkItem { [weak self] in
                guard let self else { return }
                if let w = weakWork {
                    self.doubleTapBurstWorks.removeAll(where: { $0 === w })
                }
                guard self.isStarted, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
                self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true, gestureID: gestureID)
            }
            weakWork = work
            doubleTapBurstWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func scheduleDoubleTapUpFollowup(at loc: NSPoint, allowSelfPid: Bool, gestureID: UInt64) {
        doubleTapUpWork?.cancel()
        weak var weakWork: DispatchWorkItem?
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            if let w = weakWork, self.doubleTapUpWork === w {
                self.doubleTapUpWork = nil
            }
            guard self.isStarted, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
            self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true, gestureID: gestureID)
        }
        weakWork = work
        doubleTapUpWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.035, execute: work)
    }

    /// Returns the visible interactive window belonging to OPDTouchControl that contains `pt`
    /// (AppKit screen coordinates), if any. Calling AXUIElement* against our own PID from
    /// a background queue causes HIServices to short-circuit in-process and invoke AppKit/SwiftUI
    /// hit-testing off the main thread (data race / SIGSEGV / _MovableLock deadlock).
    private func ownWindowContaining(_ pt: NSPoint) -> NSWindow? {
        for win in NSApp.windows where win.isVisible && !win.ignoresMouseEvents {
            if win.frame.contains(pt) {
                return win
            }
        }
        return nil
    }

    private func handleLocalOwnWindowDoubleTap(at clickLoc: NSPoint, window: NSWindow, isFollowup: Bool) {
        guard let kbd = keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
        guard let textView = window.firstResponder as? NSTextView else {
            return
        }
        let rectInWin = textView.convert(textView.bounds, to: nil)
        let rectOnScreen = window.convertToScreen(rectInWin)
        guard opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: rectOnScreen, tolerance: 48.0) else {
            return
        }
        pendingDoubleTapUpCheck = false
        cancelDoubleTapBurst()
        hideWork?.cancel()
        hideWork = nil
        suppression.clear()
        lastFocusedElement = nil
        currentFocusedHash = 0
        lastFocusedPID = ProcessInfo.processInfo.processIdentifier
        lastFocusedRole = "AXTextField"
        lastFocusedFrameInScreen = rectOnScreen
        lastShownPID = ProcessInfo.processInfo.processIdentifier
        lastShownHash = 0
        lastShownRole = "AXTextField"
        lastShownFrame = rectOnScreen
        focusTracker.adoptContext(.normal)
        let now = CACurrentMediaTime()
        let ctx = OPDFocusPerfContext(
            trigger: isFollowup ? "doubleTap_local_up" : "doubleTap_local",
            pid: ProcessInfo.processInfo.processIdentifier,
            role: "AXTextField",
            tTapDown: lastTapDownTime,
            tEventStart: now,
            tAxFetchMs: 0.0,
            tEditableMs: 0.0,
            focusedFrameInScreen: rectOnScreen,
            inputContextKind: .normal
        )
        lastAutoShowTime = now
        kbd.show(animated: true, perfContext: ctx)
    }

    private func evaluateDoubleTapShowAsync(at clickLoc: NSPoint, allowSelfPid: Bool, isFollowup: Bool, gestureID: UInt64) {
        guard let kbd = keyboard, !kbd.isInNativeLockScreen, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
            pendingDoubleTapUpCheck = false
            return
        }
        // M13: an external hardware keyboard OR an active phone session owns
        // typing — the double-tap show yields (single suppression seam).
        if isDisplaySuppressed {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: keyboard peer")
            return
        }
        if isSessionScreenLocked() {
            pendingDoubleTapUpCheck = false
            return
        }
        if IsSecureEventInputEnabled() {
            pendingDoubleTapUpCheck = false
            openedBySecureInput = false
            lastShownPID = 0
            lastShownHash = 0
            lastShownRole = ""
            lastShownFrame = .zero
            let now = CACurrentMediaTime()
            let ctx = OPDFocusPerfContext(
                trigger: isFollowup ? "doubleTap_secure_up" : "doubleTap_secure",
                pid: 0,
                role: "SecureEventInput",
                tTapDown: lastTapDownTime,
                tEventStart: now,
                tAxFetchMs: 0.0,
                tEditableMs: 0.0
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
            return
        }
        let selfPid = ProcessInfo.processInfo.processIdentifier
        if let ownWin = ownWindowContaining(clickLoc) {
            handleLocalOwnWindowDoubleTap(at: clickLoc, window: ownWin, isFollowup: isFollowup)
            return
        }
        if NSWorkspace.shared.frontmostApplication?.processIdentifier == selfPid {
            if let keyWin = NSApp.keyWindow {
                handleLocalOwnWindowDoubleTap(at: clickLoc, window: keyWin, isFollowup: isFollowup)
            }
            return
        }
        guard AXIsProcessTrusted() else {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: not trusted")
            return
        }

        doubleTapGeneration &+= 1
        let gen = doubleTapGeneration
        let dAppEpoch = appEpoch
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        let allScreenFrames = NSScreen.screens.map(\.frame)
        let screenFrame = screenFrameContaining(point: clickLoc)
        if !isFollowup && fallbackPid != 0 && fallbackPid != selfPid {
            _ = ensureManualAccessibilityAsync(for: fallbackPid)
        }

        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.12
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                if allowSelfPid || elemPid != selfPid {
                    targetElem = el
                }
            } else if fallbackPid != 0 && (allowSelfPid || fallbackPid != selfPid) {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, axTimeout)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }

            // Walk up to 8 ancestors on the focused element too: WebKit/Electron/Notes/SwiftUI
            // frequently report a leaf AXStaticText or inline wrapper as AXFocusedUIElement.
            var res = Self.inspectElementWithAncestorsOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout, maxDepth: 8, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
            var matchedByHitTest = false
            var hitRoleForLog = ""
            var hitStopRole = ""

            // Always hit-test the exact element under the user's finger (matching single-tap
            // `evaluateSystemFocusedElementAsync`) so `AXButton` / nested non-editable controls
            // near a compact composer are rejected even when `res.editable` is true, and empty
            // `focusedFrame` never blocks discovering another editable field under the finger.
            if primaryMaxY > 0 {
                let qx = Float(clickLoc.x)
                let qy = Float(primaryMaxY - clickLoc.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for depth in 0..<10 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        guard allowSelfPid || hPid != selfPid else { break }
                        let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
                        if depth == 0 { hitRoleForLog = hRes.role }
                        if hRes.editable {
                            res = hRes
                            matchedByHitTest = true
                            break
                        }
                        if opdShouldStopHitTestAncestorWalk(role: hRes.role, stopRoles: opdAncestorWalkStopRoles, nonEditableControlRoles: opdNonEditableInteractiveRoles) {
                            hitStopRole = hRes.role
                            break
                        }
                        var pRef: CFTypeRef?
                        if AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                           let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() {
                            cur = (pRef as! AXUIElement)
                        } else {
                            break
                        }
                    }
                }
            }

            Task { @MainActor [weak self] in
                guard let self, self.isStarted, self.doubleTapGeneration == gen, self.appEpoch == dAppEpoch else { return }
                guard let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
                    self.pendingDoubleTapUpCheck = false
                    self.cancelDoubleTapBurst()
                    return
                }
                // Controlled I-beam cursor fallback for AX-opaque apps (e.g., Qt 6 WeChat, Soda Music)
                let isAxOpaque = opdIsAxOpaqueFallbackCandidate(
                    effectiveEditable: res.editable,
                    focusedRole: res.role,
                    hitRole: hitRoleForLog
                )
                if isAxOpaque {
                    switch self.doubleTapProbeGate.nextOpaqueAction(
                        gestureID: gestureID,
                        isFollowup: isFollowup,
                        isPostLift: !self.pendingDoubleTapUpCheck
                    ) {
                    case .ignoreInitialDown:
                        return
                    case .probeNow:
                        _ = self.probeCursorAtTapIfNeeded(clickLoc, now: CACurrentMediaTime())
                        // Ensure a post-probe followup fires even if the original 2nd tap was held > 520 ms.
                        self.scheduleDoubleTapBurst(at: clickLoc, allowSelfPid: allowSelfPid, gestureID: gestureID, delays: [0.065])
                        return
                    case .evaluateFreshCursor:
                        if self.isCurrentSystemCursorIBeam() {
                            if self.isSessionScreenLocked() { return }
                            let opaquePid = res.pid != 0 ? res.pid : fallbackPid
                            self.pendingDoubleTapUpCheck = false
                            self.cancelDoubleTapBurst()
                            self.hideWork?.cancel()
                            self.hideWork = nil
                            self.focusCommitSeq &+= 1
                            self.suppression.clear()
                            self.focusTracker.clearSuppression()
                            self.openedManuallyInPID = 0
                            self.openedByIBeamInPID = opaquePid
                            self.lastFocusedElement = nil
                            self.currentFocusedHash = 0
                            self.focusTracker.adoptContext(.normal)
                            self.lastFocusedPID = opaquePid
                            self.lastFocusedRole = "IBeamFallback"
                            self.lastFocusedFrameInScreen = .zero
                            self.lastShownPID = opaquePid
                            self.lastShownHash = 0
                            self.lastShownRole = "IBeamFallback"
                            self.lastShownFrame = .zero
                            self.notifyFocusedElementChanged(.normal)
                            let ctx = OPDFocusPerfContext(
                                trigger: "doubleTap_ibeam_up",
                                pid: opaquePid,
                                role: "IBeamFallback",
                                tTapDown: self.lastTapDownTime,
                                tEventStart: t0,
                                tAxFetchMs: res.tAxMs,
                                tEditableMs: 0
                            )
                            self.lastAutoShowTime = CACurrentMediaTime()
                            kbd.show(animated: true, perfContext: ctx)
                            return
                        }
                    }
                }
                guard res.editable else {
                    if isFollowup || self.debugLogging {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss editable=0 pid=%d role=%@ hit=%@ pt=(%.0f,%.0f)",
                            res.pid, res.role.isEmpty ? "none" : res.role,
                            hitRoleForLog.isEmpty ? "none" : hitRoleForLog,
                            clickLoc.x, clickLoc.y
                        ))
                    }
                    return
                }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                let hitScreenFrame = self.screenFrameContaining(point: clickLoc, rect: focusedAppKit)
                let hitRect = opdVisibleInputHitRect(focusedFrame: focusedAppKit, screenFrame: hitScreenFrame)
                let pointInValidRect = !hitRect.isEmpty && hitRect.contains(clickLoc)
                let inRect = opdResolveTapHitEditable(
                    axHitEditable: matchedByHitTest,
                    axHitRole: hitRoleForLog,
                    axStopRole: hitStopRole,
                    pointInValidRect: pointInValidRect,
                    nonEditableControlRoles: opdNonEditableInteractiveRoles
                )
                guard inRect else {
                    // Do NOT clear pendingDoubleTapUpCheck on the initial mouseDown probe:
                    // AXFocusedUIElement may still point to the previous field until mouseUp!
                    if isFollowup {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss outside role=%@ pt=(%.0f,%.0f) rect=(%.0f,%.0f,%.0f,%.0f)",
                            res.role, clickLoc.x, clickLoc.y,
                            focusedAppKit.minX, focusedAppKit.minY, focusedAppKit.width, focusedAppKit.height
                        ))
                    }
                    return
                }

                self.pendingDoubleTapUpCheck = false
                self.cancelDoubleTapBurst()
                self.hideWork?.cancel()
                self.hideWork = nil
                self.suppression.clear()
                // M13: the double-tap show adopts the confirmed field WITHOUT a
                // notify (the show itself already happened); the phone token is
                // confirmed against the shown field so the next settle probe
                // does not re-fire.
                self.focusTracker.adoptFocusedHash(res.elemHash)
                self.confirmedFocusHash = res.elemHash
                self.openedByIBeamInPID = 0
                self.currentFocusedHash = res.elemHash
                self.lastFocusedElement = res.element
                self.lastFocusedPID = res.pid
                self.lastFocusedRole = res.role
                self.lastFocusedFrameInScreen = focusedAppKit
                self.lastShownPID = res.pid
                self.lastShownHash = res.elemHash
                self.lastShownRole = res.role
                self.lastShownFrame = focusedAppKit
                self.focusTracker.adoptContext(res.inputContextKind)
                self.focusCommitSeq &+= 1

                let ctx = OPDFocusPerfContext(
                    trigger: isFollowup ? "doubleTap_up" : "doubleTap",
                    pid: res.pid,
                    role: res.role,
                    tTapDown: self.lastTapDownTime,
                    tEventStart: t0,
                    tAxFetchMs: res.tAxMs,
                    tEditableMs: res.tEditMs,
                    focusedFrameInScreen: focusedAppKit,
                    inputContextKind: res.inputContextKind
                )
                self.lastAutoShowTime = CACurrentMediaTime()
                kbd.show(animated: true, perfContext: ctx)
            }
        }
    }

    private func scheduleEarlyMouseDownCheck(at loc: NSPoint? = nil) {
        mouseDownCheckWork?.cancel()
        weak var weakWork: DispatchWorkItem?
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            if let w = weakWork, self.mouseDownCheckWork === w {
                self.mouseDownCheckWork = nil
            }
            guard self.isStarted, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "mouseDown", allowHide: false, scheduleFollowupIfMiss: true, clickLoc: loc)
        }
        weakWork = work
        mouseDownCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.006, execute: work)
    }

    private func reevaluateAfterExternalTap(at loc: NSPoint? = nil, trigger: String = "mouseUp") {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        var freshlyEnabled = false
        if let front = NSWorkspace.shared.frontmostApplication {
            let pid = front.processIdentifier
            if pid != 0 && pid != ProcessInfo.processInfo.processIdentifier {
                freshlyEnabled = ensureManualAccessibilityAsync(for: pid)
                if pid != activePID {
                    attachObserver(to: pid)
                }
            }
        }
        evaluateSystemFocusedElementAsync(
            trigger: trigger,
            allowHide: true,
            scheduleFollowupIfMiss: true,
            clickLoc: loc,
            freshlyEnabledAxHint: freshlyEnabled
        )
    }

    private func cancelTapFollowups() {
        for w in tapFollowupWorks { w.cancel() }
        tapFollowupWorks.removeAll()
    }

    private func scheduleShortFollowupCheck(at loc: NSPoint? = nil, delays: [TimeInterval] = [0.035, 0.14]) {
        cancelTapFollowups()
        let tapLoc = loc ?? lastTapScreenLoc
        for delay in delays {
            weak var weakWork: DispatchWorkItem?
            let work = DispatchWorkItem { [weak self] in
                guard let self else { return }
                if let w = weakWork {
                    self.tapFollowupWorks.removeAll(where: { $0 === w })
                }
                guard self.isStarted, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
                guard AXIsProcessTrusted() else { return }
                self.evaluateSystemFocusedElementAsync(trigger: "followup", allowHide: false, clickLoc: tapLoc)
            }
            weakWork = work
            tapFollowupWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func evaluateSystemFocusedElementAsync(
        trigger: String,
        allowHide: Bool,
        scheduleFollowupIfMiss: Bool = false,
        clickLoc: NSPoint? = nil,
        overlayOnly: Bool = false,
        freshlyEnabledAxHint: Bool = false
    ) {
        let selfPid = ProcessInfo.processInfo.processIdentifier
        if NSWorkspace.shared.frontmostApplication?.processIdentifier == selfPid {
            return
        }
        if let pt = clickLoc, ownWindowContaining(pt) != nil {
            return
        }
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID
        let freshlyEnabledAx = ensureManualAccessibilityAsync(for: frontPid) || freshlyEnabledAxHint

        let oGen: UInt64
        let gen: UInt64
        let aEpoch = appEpoch
        if overlayOnly {
            overlayEvalGeneration &+= 1
            oGen = overlayEvalGeneration
            gen = 0
        } else {
            evalGeneration &+= 1
            gen = evalGeneration
            oGen = 0
        }
        let t0 = CACurrentMediaTime()
        let capturedTapTime = lastTapDownTime
        let sysElem = systemWideElement
        let fallbackPid = frontPid != 0 ? frontPid : activePID
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        let allScreenFrames = NSScreen.screens.map(\.frame)
        let screenFrame = screenFrameContaining(point: clickLoc)
        let probeID: UInt64?
        if clickLoc != nil && !overlayOnly {
            nextTapProbeID &+= 1
            if nextTapProbeID == 0 { nextTapProbeID = 1 }
            let id = nextTapProbeID
            inFlightTapProbeIDs.insert(id)
            probeID = id
        } else {
            probeID = nil
        }
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.08
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                if elemPid != selfPid {
                    targetElem = el
                }
            } else if fallbackPid != 0 && fallbackPid != selfPid {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.05)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }
            // Walk up to 8 ancestors (stopping at AXWebArea/AXScrollArea/AXWindow):
            // Electron/WebKit/Antigravity frequently report an inline leaf node inside an
            // editable AXTextArea/AXGroup without falsely walking up into whole-page AXWebArea.
            let focusedRes = Self.inspectElementWithAncestorsOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout, maxDepth: 8, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)

            // When triggered by a real user tap (`clickLoc != nil`), ALWAYS hit-test the exact
            // element under the finger so we know with 100% certainty whether the user tapped an
            // editable input (e.g. re-tapping the blinking caret after dismiss!) vs blank space!
            var hitRes: OPDAXInspectionResult?
            var hitRoleForLog = ""
            var hitStopRole = ""
            if let pt = clickLoc, primaryMaxY > 0 {
                let qx = Float(pt.x)
                let qy = Float(primaryMaxY - pt.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for depth in 0..<8 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        guard hPid != selfPid else { break }
                        let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
                        if depth == 0 { hitRoleForLog = hRes.role }
                        if hRes.editable {
                            hitRes = hRes
                            break
                        }
                        if opdShouldStopHitTestAncestorWalk(role: hRes.role, stopRoles: opdAncestorWalkStopRoles, nonEditableControlRoles: opdNonEditableInteractiveRoles) {
                            hitStopRole = hRes.role
                            break
                        }
                        var pRef: CFTypeRef?
                        if AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                           let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() {
                            cur = (pRef as! AXUIElement)
                        } else {
                            break
                        }
                    }
                }
            }
            let effectiveRes: OPDAXInspectionResult = (hitRes?.editable == true) ? hitRes! : focusedRes
            let hitEditable = (hitRes?.editable == true)
            let hitHash = hitRes?.elemHash ?? 0
            let isAxOpaque = opdIsAxOpaqueFallbackCandidate(
                effectiveEditable: effectiveRes.editable,
                focusedRole: focusedRes.role,
                hitRole: hitRoleForLog
            )
            let focusedRoleForLog = focusedRes.role
            Task { @MainActor [weak self] in
                guard let self else { return }
                if let id = probeID {
                    self.inFlightTapProbeIDs.remove(id)
                }
                guard self.isStarted else { return }
                if overlayOnly {
                    guard self.overlayEvalGeneration == oGen, self.appEpoch == aEpoch else { return }
                } else {
                    guard self.evalGeneration == gen, self.appEpoch == aEpoch else { return }
                }
                let found = self.applyInspectionResult(
                    effectiveRes,
                    trigger: trigger,
                    tStart: t0,
                    allowHide: allowHide,
                    tapLoc: clickLoc,
                    hitEditable: hitEditable,
                    hitElementHash: hitHash,
                    hitRoleForLog: hitRoleForLog,
                    hitStopRole: hitStopRole,
                    isAxOpaque: isAxOpaque,
                    focusedRoleForLog: focusedRoleForLog,
                    fallbackPid: fallbackPid,
                    capturedTapTime: capturedTapTime,
                    overlayOnly: overlayOnly
                )
                // For AX-opaque apps, `applyInspectionResult` already owns its post-lift
                // `[0.05, 0.13]` cursor-probe followup; do not overwrite it here.
                if scheduleFollowupIfMiss && !found && !isAxOpaque && self.keyboard?.isVisible == false && !self.suppression.isSuppressed {
                    self.scheduleShortFollowupCheck(
                        at: clickLoc,
                        delays: freshlyEnabledAx ? [0.05, 0.16, 0.36] : [0.035, 0.14]
                    )
                }
            }
        }
    }

    private func evaluateFocusedElement(for pid: pid_t, trigger: String, allowHide: Bool, passiveSyncOnly: Bool = false) -> Bool {
        evaluateFocusedElementAsync(for: pid, trigger: trigger, allowHide: allowHide, passiveSyncOnly: passiveSyncOnly)
        return false
    }

    private func evaluateFocusedElementAsync(for pid: pid_t, trigger: String, allowHide: Bool, passiveSyncOnly: Bool = false) {
        let pGen: UInt64
        let gen: UInt64
        let aEpoch = appEpoch
        let cSeq = focusCommitSeq
        if passiveSyncOnly {
            passiveSyncGeneration &+= 1
            pGen = passiveSyncGeneration
            gen = 0
        } else {
            evalGeneration &+= 1
            gen = evalGeneration
            pGen = 0
        }
        let t0 = CACurrentMediaTime()
        let selfPid = ProcessInfo.processInfo.processIdentifier
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        let allScreenFrames = NSScreen.screens.map(\.frame)
        let screenFrame = screenFrameContaining(point: nil)
        guard pid != 0 && pid != selfPid else { return }
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.04)
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                targetElem = (focusedRef as! AXUIElement)
            }
            let res = Self.inspectElementWithAncestorsOffMain(targetElem, pid: pid, tAxMs: tAxMs, timeout: 0.04, maxDepth: 8, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
            Task { @MainActor [weak self] in
                guard let self, self.isStarted, self.appEpoch == aEpoch else { return }
                if passiveSyncOnly {
                    guard self.passiveSyncGeneration == pGen, self.focusCommitSeq == cSeq else { return }
                } else {
                    guard self.evalGeneration == gen else { return }
                }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: t0, allowHide: allowHide, passiveSyncOnly: passiveSyncOnly)
            }
        }
    }

    private func evaluateElementAsync(_ element: AXUIElement, pid: pid_t, trigger: String, tStart: CFTimeInterval, allowHide: Bool) {
        evalGeneration &+= 1
        let gen = evalGeneration
        let aEpoch = appEpoch
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        let allScreenFrames = NSScreen.screens.map(\.frame)
        let screenFrame = screenFrameContaining(point: nil)
        axQueue.async { [weak self] in
            let res = Self.inspectElementWithAncestorsOffMain(element, pid: pid, tAxMs: 0.0, timeout: 0.04, maxDepth: 8, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
            Task { @MainActor [weak self] in
                guard let self, self.isStarted, self.evalGeneration == gen, self.appEpoch == aEpoch else { return }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: tStart, allowHide: allowHide)
            }
        }
    }

    @discardableResult
    private func applyInspectionResult(
        _ res: OPDAXInspectionResult,
        trigger: String,
        tStart: CFTimeInterval,
        allowHide: Bool,
        tapLoc: NSPoint? = nil,
        hitEditable: Bool = false,
        hitElementHash: UInt = 0,
        hitRoleForLog: String = "",
        hitStopRole: String = "",
        isAxOpaque: Bool = false,
        focusedRoleForLog: String = "",
        fallbackPid: pid_t = 0,
        capturedTapTime: CFTimeInterval = 0,
        passiveSyncOnly: Bool = false,
        overlayOnly: Bool = false
    ) -> Bool {
        guard let kbd = keyboard else { return false }
        // M13 (audit item 5): the phone/external-keyboard peer gates DISPLAY only.
        // Pre-refactor this early-returned ABOVE the bookkeeping, so while a phone
        // session was active the focused hash / context kind froze and the M7
        // focus-token side channel (onAnyFocusChanged) stopped firing — exactly
        // when the phone was typing. Now the observation always runs; only the
        // show/hide offers are screened. Pending hides are cancelled while
        // suppressed so a visible keyboard keeps its state (as before).
        // M17: the auto-popup setting likewise gates DISPLAY only — with
        // KbdAutoPopupEnabled=0 this guard used to early-return ABOVE the
        // bookkeeping, freezing the M7 focus token on same-app field switches.
        let suppressDisplay = isDisplaySuppressed
        if suppressDisplay {
            cancelPendingDebounces(displayOnly: true)
        }
        let now = CACurrentMediaTime()
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0

        // Controlled I-beam cursor fallback for AX-opaque apps (e.g., Qt 6 WeChat, Soda Music) that
        // expose zero AXFocusedUIElement and zero editable hit-test nodes on real user taps.
        if !res.editable && isAxOpaque, let pt = tapLoc {
            let opaquePid = res.pid != 0 ? res.pid : (fallbackPid != 0 ? fallbackPid : activePID)
            // Wait until finger lift (`hidTouchUp` / `mouseUp`) before probing: macOS/Qt
            // ignores `.mouseMoved` during active touch-down, and reading `iBeam` on `mouseDown`
            // sees a stale cursor from the previous tap.
            if trigger == "mouseDown" {
                return false
            }
            if trigger == "hidTouchUp" || trigger == "mouseUp" {
                if isSessionScreenLocked() { return false }
                let needsShowProbe = !kbd.isVisible
                let needsHideProbe = kbd.isVisible && allowHide && openedByIBeamInPID == opaquePid && openedManuallyInPID == 0
                guard needsShowProbe || needsHideProbe else { return false }
                _ = probeCursorAtTapIfNeeded(pt, now: now)
                if needsShowProbe {
                    scheduleShortFollowupCheck(at: pt, delays: [0.05, 0.13])
                } else {
                    // Cancel any stale pending hideWork before re-checking the new tap coordinate.
                    hideWork?.cancel()
                    hideWork = nil
                    opaqueHideCheckWork?.cancel()
                    let hidePid = opaquePid
                    let tapTime = lastTapDownTime
                    weak var weakHideWork: DispatchWorkItem?
                    let work = DispatchWorkItem { [weak self] in
                        guard let self else { return }
                        if let w = weakHideWork, self.opaqueHideCheckWork === w {
                            self.opaqueHideCheckWork = nil
                        }
                        guard self.isStarted, self.lastTapDownTime == tapTime,
                              let kbd = self.keyboard, kbd.isVisible,
                              self.openedByIBeamInPID == hidePid, self.openedManuallyInPID == 0 else { return }
                        if self.isCurrentSystemCursorIBeam() {
                            self.hideWork?.cancel()
                            self.hideWork = nil
                            return
                        }
                        self.scheduleAutoHide(skipAxRecheck: true)
                    }
                    weakHideWork = work
                    opaqueHideCheckWork = work
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.065, execute: work)
                }
                return false
            }
            let iBeam = isCurrentSystemCursorIBeam()
            if debugLogging {
                opdKbdPerfLog(String(
                    format: "[kbd-focus] opaque tap trigger=%@ pid=%d fRole=%@ hRole=%@ iBeam=%d sup=%d vis=%d",
                    trigger, opaquePid,
                    focusedRoleForLog.isEmpty ? "none" : focusedRoleForLog,
                    hitRoleForLog.isEmpty ? "none" : hitRoleForLog,
                    iBeam ? 1 : 0, suppression.isSuppressed ? 1 : 0, kbd.isVisible ? 1 : 0
                ))
            }
            if iBeam {
                if isSessionScreenLocked() { return false }
                let tapTs = capturedTapTime > 0 ? capturedTapTime : (lastTapDownTime > 0 ? lastTapDownTime : now)
                let allowShow = suppression.evaluateUserTap(
                    tapHitEditable: true,
                    pid: opaquePid,
                    hitElementHash: 0,
                    hitRole: "IBeamFallback",
                    hitFrame: .zero,
                    timestamp: now,
                    tapTimestamp: tapTs,
                    autoPopupEnabled: kbd.autoPopupEnabled
                ) && !suppressDisplay
                if allowShow {
                    guard !kbd.isVisible else { return true }
                    openedManuallyInPID = 0
                    openedByIBeamInPID = opaquePid
                    lastFocusedElement = nil
                    currentFocusedHash = 0
                    focusTracker.adoptContext(.normal)
                    lastFocusedPID = opaquePid
                    lastFocusedRole = "IBeamFallback"
                    lastFocusedFrameInScreen = .zero
                    lastShownPID = opaquePid
                    lastShownHash = 0
                    lastShownRole = "IBeamFallback"
                    lastShownFrame = .zero
                    notifyFocusedElementChanged(.normal)
                    let ctx = OPDFocusPerfContext(
                        trigger: "\(trigger)_ibeam",
                        pid: opaquePid,
                        role: "IBeamFallback",
                        tTapDown: lastTapDownTime,
                        tEventStart: tStart,
                        tAxFetchMs: res.tAxMs,
                        tEditableMs: 0
                    )
                    triggerImmediateAutoShow(perfContext: ctx)
                }
                return true
            } else {
                let hitWasInteractive = opdNonEditableInteractiveRoles.contains(hitRoleForLog) ||
                    opdNonEditableInteractiveRoles.contains(hitStopRole)
                _ = suppression.evaluateUserTap(
                    tapHitEditable: false,
                    pid: opaquePid,
                    hitElementHash: 0,
                    hitRole: "",
                    hitFrame: .zero,
                    timestamp: now,
                    hitWasInteractiveControl: hitWasInteractive,
                    autoPopupEnabled: kbd.autoPopupEnabled
                )
                return false
            }
        }

        if res.editable {
            // Never pop the Aqua-session virtual keyboard over macOS's native LockScreen
            // (whether staying on Native Aqua LockScreen or switching to OPDUnlock).
            if isSessionScreenLocked() {
                return false
            }
            if overlayOnly {
                let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
                if res.pid == 0 || res.pid == frontPid {
                    return false
                }
            }
            let prevHash = currentFocusedHash
            let prevPID = lastFocusedPID
            let prevRole = lastFocusedRole
            let prevFrame = lastFocusedFrameInScreen
            let isNewFocusedElement = (res.elemHash != 0 && res.elemHash != prevHash)
            lastFocusedElement = res.element
            lastFocusedPID = res.pid
            lastFocusedRole = res.role
            focusTracker.adoptContext(res.inputContextKind)
            if !res.focusedFrameTopLeft.isEmpty, primaryMaxY > 0 {
                // Convert Quartz top-left AX coordinates -> AppKit bottom-left screen coordinates
                lastFocusedFrameInScreen = opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
            } else {
                lastFocusedFrameInScreen = .zero
            }
            let screenFrame = screenFrameContaining(point: tapLoc, rect: lastFocusedFrameInScreen)
            let isGenuineNewFocusOnButton = opdIsGenuineNewFocusOnButton(
                prevHash: prevHash, prevPID: prevPID, prevRole: prevRole, prevFrame: prevFrame,
                newHash: res.elemHash, newPID: res.pid, newRole: res.role, newFrame: lastFocusedFrameInScreen
            )

            if res.elemHash != currentFocusedHash {
                currentFocusedHash = res.elemHash
                // M17: the settle probe must not cascade a panel notify; it only
                // reconciles the phone token below.
                if trigger != "tokenSettle" {
                    notifyFocusedElementChanged(res.inputContextKind)
                }
            }
            if trigger == "tokenSettle", res.elemHash != confirmedFocusHash {
                // M17: focus settled on a different field → the phone buffer
                // clears (fires regardless of the hash-change notify above).
                confirmedFocusHash = res.elemHash
                onAnyFocusChanged?()
            }

            if passiveSyncOnly {
                // On real cross-app switch, arm suppression with timestamp in the past (now - 1.0)
                // ONLY when keyboard is currently hidden and user did not just tap, so spontaneous
                // stale focus notifications stay quiet while an immediate tap pops with 0 cooldown.
                if !kbd.isVisible && (now - lastTapDownTime) >= 0.30 {
                    suppression.noteManualDismiss(
                        pid: res.pid,
                        focusedHash: res.elemHash,
                        role: res.role,
                        focusedFrame: lastFocusedFrameInScreen,
                        timestamp: now - 1.0
                    )
                }
                return true
            }

            let allowShow: Bool
            if let pt = tapLoc {
                // Tap-triggered probe: ONLY show/re-show when the tap actually landed on an
                // editable control (via live AX hit-test OR within its visible padded hit rect).
                let hitRect = opdVisibleInputHitRect(focusedFrame: lastFocusedFrameInScreen, screenFrame: screenFrame)
                let ptInValidRect = !hitRect.isEmpty && hitRect.contains(pt)
                let tapHitEditable = opdResolveTapHitEditable(
                    axHitEditable: hitEditable,
                    axHitRole: hitRoleForLog,
                    axStopRole: hitStopRole,
                    pointInValidRect: ptInValidRect,
                    nonEditableControlRoles: opdNonEditableInteractiveRoles
                )
                let tapHash = hitEditable ? hitElementHash : res.elemHash
                let tapTs = capturedTapTime > 0 ? capturedTapTime : (lastTapDownTime > 0 ? lastTapDownTime : now)
                let hitWasInteractive = opdNonEditableInteractiveRoles.contains(hitRoleForLog) ||
                    opdNonEditableInteractiveRoles.contains(hitStopRole)
                allowShow = suppression.evaluateUserTap(
                    tapHitEditable: tapHitEditable,
                    pid: res.pid,
                    hitElementHash: tapHash,
                    hitRole: res.role,
                    hitFrame: lastFocusedFrameInScreen,
                    timestamp: now,
                    tapTimestamp: tapTs,
                    hitWasInteractiveControl: hitWasInteractive,
                    isNewFocusedElement: isGenuineNewFocusOnButton,
                    autoPopupEnabled: kbd.autoPopupEnabled
                ) && !suppressDisplay
                if !allowShow && !kbd.isVisible && debugLogging {
                    opdKbdPerfLog(String(
                        format: "[kbd-focus] skip tap trigger=%@ pid=%d role=%@ hit=%@ tapHitEd=%d pt=(%.0f,%.0f) rect=(%.0f,%.0f,%.0f,%.0f) sup=%d",
                        trigger, res.pid, res.role, hitRoleForLog.isEmpty ? "none" : hitRoleForLog,
                        tapHitEditable ? 1 : 0, pt.x, pt.y,
                        lastFocusedFrameInScreen.minX, lastFocusedFrameInScreen.minY,
                        lastFocusedFrameInScreen.width, lastFocusedFrameInScreen.height,
                        suppression.isSuppressed ? 1 : 0
                    ))
                }
            } else {
                let suppressed = suppression.shouldSuppressNonTapAutoShow(
                    pid: res.pid,
                    elemHash: res.elemHash,
                    role: res.role,
                    elemFrame: lastFocusedFrameInScreen,
                    isNewFocusedElement: isNewFocusedElement,
                    timestamp: now,
                    lastTapPoint: lastTapScreenLoc,
                    lastTapTime: lastTapDownTime,
                    screenFrame: screenFrame
                )
                // M17: with the entry guard gone, both settings self-gate the
                // show offer here (the non-tap seam does not screen them).
                allowShow = !suppressed && kbd.autoPopupEnabled && !suppressDisplay
                if suppressed && !kbd.isVisible && debugLogging {
                    opdKbdPerfLog(String(
                        format: "[kbd-focus] suppress non-tap trigger=%@ pid=%d role=%@ hash=%lu",
                        trigger, res.pid, res.role, res.elemHash
                    ))
                }
            }

            if !allowShow {
                return true
            }
            if !kbd.isVisible {
                openedManuallyInPID = 0
                openedByIBeamInPID = 0
            }
            focusCommitSeq &+= 1
            lastShownPID = res.pid
            lastShownHash = res.elemHash
            lastShownRole = res.role
            lastShownFrame = lastFocusedFrameInScreen
            let ctx = OPDFocusPerfContext(
                trigger: trigger,
                pid: res.pid,
                role: res.role,
                tTapDown: lastTapDownTime,
                tEventStart: tStart,
                tAxFetchMs: res.tAxMs,
                tEditableMs: res.tEditMs,
                focusedFrameInScreen: lastFocusedFrameInScreen,
                inputContextKind: res.inputContextKind
            )
            triggerImmediateAutoShow(perfContext: ctx)
            return true
        } else {
            // M17: focus settled off every editable field → real departure. The
            // fire sits BEFORE the allowHide gate because the settle probe passes
            // allowHide: false.
            if trigger == "tokenSettle", confirmedFocusHash != 0 {
                confirmedFocusHash = 0
                onAnyFocusChanged?()
            }
            if overlayOnly {
                return false
            }
            // Preserve focus snapshot during the post-show Electron AXWebArea blink grace
            // so manualDismiss() always captures the real focused element, AND defer the
            // hide check past the grace window instead of dropping it silently!
            if kbd.isVisible && (now - lastAutoShowTime) < 0.80 && tapLoc == nil {
                if allowHide && !IsSecureEventInputEnabled() && !kbd.isTypingRecently &&
                    opdShouldAllowAutoHideForActiveApp(
                        openedManuallyInPID: openedManuallyInPID,
                        openedByIBeamInPID: openedByIBeamInPID,
                        activePID: activePID,
                        hasTapLocation: false,
                        skipAxRecheck: false
                    ) {
                    scheduleAutoHide(skipAxRecheck: false)
                }
                return false
            }
            if tapLoc != nil {
                let hitWasInteractive = opdNonEditableInteractiveRoles.contains(hitRoleForLog) ||
                    opdNonEditableInteractiveRoles.contains(hitStopRole)
                _ = suppression.evaluateUserTap(
                    tapHitEditable: false,
                    pid: res.pid,
                    hitElementHash: 0,
                    hitRole: "",
                    hitFrame: .zero,
                    timestamp: now,
                    hitWasInteractiveControl: hitWasInteractive,
                    autoPopupEnabled: kbd.autoPopupEnabled
                )
            }
            if allowHide {
                // Never auto-hide while Secure Event Input is active (Safari/WebKit password
                // fields transiently fail AX editable checks while typing), right after a
                // keystroke on the virtual keyboard, or in an AX-opaque app opened manually/iBeam.
                if IsSecureEventInputEnabled() || kbd.isTypingRecently {
                    return false
                }
                if !opdShouldAllowAutoHideForActiveApp(
                    openedManuallyInPID: openedManuallyInPID,
                    openedByIBeamInPID: openedByIBeamInPID,
                    activePID: activePID,
                    hasTapLocation: tapLoc != nil,
                    skipAxRecheck: false
                ) {
                    return false
                }
                lastFocusedElement = nil
                lastFocusedPID = 0
                lastFocusedRole = ""
                lastFocusedFrameInScreen = .zero
                focusTracker.adoptContext(.normal)
                currentFocusedHash = 0
                suppression.noteNonEditableFocus(timestamp: now)
                notifyFocusedElementChanged(.normal)
                scheduleAutoHide(skipAxRecheck: false, hasTapLocation: tapLoc != nil)
            }
            return false
        }
    }

    private nonisolated static func inspectElementWithAncestorsOffMain(
        _ element: AXUIElement?,
        pid: pid_t,
        tAxMs: Double,
        timeout: Float,
        maxDepth: Int,
        screenFrame: CGRect = .zero,
        allScreenFrames: [CGRect] = [],
        primaryMaxY: CGFloat = 0
    ) -> OPDAXInspectionResult {
        let first = inspectElementOffMain(element, pid: pid, tAxMs: tAxMs, timeout: timeout, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
        if first.editable || element == nil || opdAncestorWalkStopRoles.contains(first.role) {
            return first
        }
        var cur = element
        for _ in 1..<maxDepth {
            guard let el = cur else { break }
            var pRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                  let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() else {
                break
            }
            let parent = pRef as! AXUIElement
            var pPid: pid_t = pid
            AXUIElementGetPid(parent, &pPid)
            let pRes = inspectElementOffMain(parent, pid: pPid, tAxMs: tAxMs, timeout: timeout, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
            if pRes.editable {
                return pRes
            }
            if opdAncestorWalkStopRoles.contains(pRes.role) {
                break
            }
            cur = parent
        }
        return first
    }

    /// Ultra-fast off-main-thread AX inspection: checks kAXRoleAttribute FIRST (1 single ~0.4ms IPC
    /// for standard AXTextField/AXTextArea instead of 4-6 fallback calls that caused 277ms stalls!).
    private nonisolated static func inspectElementOffMain(_ element: AXUIElement?, pid: pid_t, tAxMs: Double, timeout: Float = 0.025, screenFrame: CGRect = .zero, allScreenFrames: [CGRect] = [], primaryMaxY: CGFloat = 0) -> OPDAXInspectionResult {
        guard let element else {
            return OPDAXInspectionResult(editable: false, role: "", pid: pid, elemHash: 0, tAxMs: tAxMs, tEditMs: 0, focusedFrameTopLeft: .zero, inputContextKind: .normal, element: nil)
        }
        let tEditStart = CACurrentMediaTime()
        AXUIElementSetMessagingTimeout(element, timeout)
        let elemHash = (CFHash(element) &* 31) ^ UInt(bitPattern: Int(pid))

        let role = copyStringAttrStatic(element, attr: kAXRoleAttribute) ?? ""
        let subrole = copyStringAttrStatic(element, attr: kAXSubroleAttribute) ?? ""
        var isEditable = false
        var matchedByContainerHeuristic = false

        if editableRoles.contains(role) || subrole == "AXSearchField" || subrole == "AXSecureTextField" || subrole == "AXTextField" || subrole == "AXTextArea" {
            // Fast path: verify not explicitly disabled (1 quick check)
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else {
                isEditable = true
            }
        } else if role == "AXComboBox" {
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else {
                let axEd = copyBoolAttrStatic(element, attr: "AXEditable")
                let hasPopup: Bool? = {
                    if let b = copyBoolAttrStatic(element, attr: "AXHasPopup") {
                        return b
                    }
                    if let s = copyStringAttrStatic(element, attr: "AXHasPopup")?.lowercased(), !s.isEmpty {
                        return s != "false" && s != "0" && s != "none"
                    }
                    return nil
                }()
                var insLine: Int? = nil
                var lineRef: CFTypeRef?
                if AXUIElementCopyAttributeValue(element, kAXInsertionPointLineNumberAttribute as CFString, &lineRef) == .success,
                   let lineNum = lineRef as? NSNumber {
                    insLine = lineNum.intValue
                }
                isEditable = opdIsComboBoxEditable(
                    axEditable: axEd,
                    hasPopup: hasPopup,
                    insertionPointLineNumber: insLine
                )
            }
        } else if !opdNonEditableControlRoles.contains(role) {
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else if copyBoolAttrStatic(element, attr: "AXEditable") == true {
                isEditable = true
            } else if !opdAncestorWalkStopRoles.contains(role) && textContainerRoles.contains(role) {
                var rangeSettable = DarwinBoolean(false)
                if AXUIElementIsAttributeSettable(element, kAXSelectedTextRangeAttribute as CFString, &rangeSettable) == .success,
                   rangeSettable.boolValue {
                    var valSettable = DarwinBoolean(false)
                    var selTextSettable = DarwinBoolean(false)
                    if AXUIElementIsAttributeSettable(element, kAXValueAttribute as CFString, &valSettable) == .success,
                       valSettable.boolValue {
                        isEditable = true
                        matchedByContainerHeuristic = true
                    } else if AXUIElementIsAttributeSettable(element, kAXSelectedTextAttribute as CFString, &selTextSettable) == .success,
                              selTextSettable.boolValue {
                        // Electron/Chromium contenteditable & rich-text compose views often
                        // reject full AXValue replacement while allowing AXSelectedText edits.
                        isEditable = true
                        matchedByContainerHeuristic = true
                    }
                }
            }
        }

        var frameTopLeft = CGRect.zero
        var kind: OPDInputContextKind = .normal
        if isEditable {
            // Read element position & size for Stage 3 Viewport Avoidance & oversized-container guard
            var posRef: CFTypeRef?
            var sizeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(element, kAXPositionAttribute as CFString, &posRef) == .success,
               AXUIElementCopyAttributeValue(element, kAXSizeAttribute as CFString, &sizeRef) == .success,
               let pr = posRef, let sr = sizeRef,
               CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() {
                var pt = CGPoint.zero
                var sz = CGSize.zero
                if AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
                   AXValueGetValue(sr as! AXValue, .cgSize, &sz) {
                    frameTopLeft = CGRect(origin: pt, size: sz)
                }
            }
            // Reject full-window or full-width Chromium/Electron AXGroup wrapper views
            // (e.g. 1260x728 or 1260x46 toolbar) that advertise settable text attributes,
            // as well as Chromium nodes reporting AXInsertionPointLineNumber == Int.max.
            if matchedByContainerHeuristic {
                let targetScreen: CGRect = {
                    if !frameTopLeft.isEmpty, primaryMaxY > 0, !allScreenFrames.isEmpty {
                        let appKitRect = opdQuartzToAppKitRect(frameTopLeft, primaryScreenMaxY: primaryMaxY)
                        if let hit = allScreenFrames.first(where: { $0.intersects(appKitRect) }) {
                            return hit
                        }
                    }
                    return screenFrame
                }()
                if opdIsOversizedContainerGroup(frame: frameTopLeft, screenFrame: targetScreen) {
                    isEditable = false
                    frameTopLeft = .zero
                } else {
                    var lineRef: CFTypeRef?
                    if AXUIElementCopyAttributeValue(element, kAXInsertionPointLineNumberAttribute as CFString, &lineRef) == .success,
                       let lineNum = lineRef as? NSNumber, lineNum.intValue == Int.max {
                        isEditable = false
                        frameTopLeft = .zero
                    }
                }
            }
        }
        if isEditable {
            let bundleID = NSRunningApplication(processIdentifier: pid)?.bundleIdentifier?.lowercased() ?? ""
            let terminalBundles: Set<String> = [
                "com.apple.terminal", "com.googlecode.iterm2", "com.mitchellh.ghostty",
                "org.alacritty", "net.kovidgoyal.kitty", "com.github.wez.wezterm",
                "dev.warp.warp-stable", "com.microsoft.vscode", "com.todesktop.230313mzl4w4u92",
                "com.apple.dt.xcode", "dev.zed.zed", "com.sublimetext.4",
            ]
            let messagingBundles: Set<String> = [
                "com.apple.mobilesms", "com.tencent.xinwechat", "com.tinyspeck.slackmacgap",
                "com.hnc.discord", "ru.keepcoder.telegram", "com.apple.mail",
            ]
            if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
                kind = .password
            } else if role == "AXSearchField" || subrole == "AXSearchField" {
                kind = .search
            } else {
                let desc = ((copyStringAttrStatic(element, attr: kAXDescriptionAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXPlaceholderValueAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXTitleAttribute) ?? "")).lowercased()
                if desc.contains("url") || desc.contains("address") || desc.contains("地址") || desc.contains("网址") || desc.contains("http") || desc.contains("website") {
                    kind = .url
                } else if desc.contains("email") || desc.contains("e-mail") || desc.contains("邮箱") {
                    kind = .email
                } else if desc.contains("search") || desc.contains("搜索") || desc.contains("查找") {
                    kind = .search
                } else if terminalBundles.contains(bundleID) || role == "AXTextArea" && (desc.contains("terminal") || desc.contains("shell") || desc.contains("editor")) {
                    kind = .terminal
                } else if messagingBundles.contains(bundleID) || desc.contains("message") || desc.contains("发送") || desc.contains("回复") {
                    kind = .messaging
                }
            }
        }

        let tEditMs = (CACurrentMediaTime() - tEditStart) * 1000.0
        return OPDAXInspectionResult(
            editable: isEditable,
            role: role.isEmpty ? subrole : role,
            pid: pid,
            elemHash: elemHash,
            tAxMs: tAxMs,
            tEditMs: tEditMs,
            focusedFrameTopLeft: frameTopLeft,
            inputContextKind: kind,
            element: isEditable ? element : nil
        )
    }

    private nonisolated static func copyStringAttrStatic(_ el: AXUIElement, attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private nonisolated static func copyBoolAttrStatic(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        if let n = ref as? NSNumber { return n.boolValue }
        return nil
    }

    /// Zero-delay show once an editable text input is confirmed.
    private func triggerImmediateAutoShow(perfContext: OPDFocusPerfContext) {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        cancelTapFollowups()
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
        if isDisplaySuppressed { return }
        if kbd.isVisible { return }
        lastAutoShowTime = CACurrentMediaTime()
        kbd.show(animated: true, perfContext: perfContext)
    }

    private func scheduleAutoHide(skipAxRecheck: Bool = false, hasTapLocation: Bool = false) {
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        cancelTapFollowups()
        if keyboard?.isVisible == false { return }
        if IsSecureEventInputEnabled() { return }
        // M13: while a phone/external peer owns typing the virtual keyboard
        // yields — every hide offer self-gates (M17 invariant).
        if isDisplaySuppressed { return }
        if !opdShouldAllowAutoHideForActiveApp(
            openedManuallyInPID: openedManuallyInPID,
            openedByIBeamInPID: openedByIBeamInPID,
            activePID: activePID,
            hasTapLocation: hasTapLocation,
            skipAxRecheck: skipAxRecheck
        ) { return }
        let delay = opdAutoHideDelay(
            now: CACurrentMediaTime(),
            lastAutoShowTime: lastAutoShowTime,
            skipAxRecheck: skipAxRecheck
        )
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.isStarted, let kbd = self.keyboard, kbd.autoPopupEnabled, kbd.isVisible else { return }
            if IsSecureEventInputEnabled() || kbd.isTypingRecently { return }
            if !opdShouldAllowAutoHideForActiveApp(
                openedManuallyInPID: self.openedManuallyInPID,
                openedByIBeamInPID: self.openedByIBeamInPID,
                activePID: self.activePID,
                hasTapLocation: hasTapLocation,
                skipAxRecheck: skipAxRecheck
            ) { return }
            if skipAxRecheck || !AXIsProcessTrusted() {
                self.performAutoHide(on: kbd)
                return
            }
            // Final off-main AX sanity check before hiding: abort if Electron/WebKit focus
            // settled back onto an editable input during the 280 ms debounce window.
            let sysElem = self.systemWideElement
            let selfPid = ProcessInfo.processInfo.processIdentifier
            let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
            let allScreenFrames = NSScreen.screens.map(\.frame)
            let screenFrame = self.screenFrameContaining(point: nil)
            let hideGen = self.evalGeneration
            let hideAppEpoch = self.appEpoch
            self.axQueue.async { [weak self] in
                var fRef: CFTypeRef?
                var restored: OPDAXInspectionResult?
                if AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &fRef) == .success,
                   let fRef, CFGetTypeID(fRef) == AXUIElementGetTypeID() {
                    let el = fRef as! AXUIElement
                    var p: pid_t = 0
                    AXUIElementGetPid(el, &p)
                    if p != selfPid {
                        let check = Self.inspectElementWithAncestorsOffMain(el, pid: p, tAxMs: 0, timeout: 0.04, maxDepth: 8, screenFrame: screenFrame, allScreenFrames: allScreenFrames, primaryMaxY: primaryMaxY)
                        if check.editable {
                            restored = check
                        }
                    }
                }
                Task { @MainActor [weak self] in
                    guard let self, self.isStarted, let kbd = self.keyboard, kbd.autoPopupEnabled, kbd.isVisible else { return }
                    guard self.evalGeneration == hideGen, self.appEpoch == hideAppEpoch else { return }
                    if !opdShouldAllowAutoHideForActiveApp(
                        openedManuallyInPID: self.openedManuallyInPID,
                        openedByIBeamInPID: self.openedByIBeamInPID,
                        activePID: self.activePID,
                        hasTapLocation: hasTapLocation,
                        skipAxRecheck: skipAxRecheck
                    ) { return }
                    if let check = restored {
                        self.lastFocusedElement = check.element
                        self.lastFocusedPID = check.pid
                        self.lastFocusedRole = check.role
                        self.focusTracker.adoptContext(check.inputContextKind)
                        if !check.focusedFrameTopLeft.isEmpty, primaryMaxY > 0 {
                            self.lastFocusedFrameInScreen = opdQuartzToAppKitRect(check.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                        } else {
                            self.lastFocusedFrameInScreen = .zero
                        }
                        self.lastShownPID = check.pid
                        self.lastShownHash = check.elemHash
                        self.lastShownRole = check.role
                        self.lastShownFrame = self.lastFocusedFrameInScreen
                        if check.elemHash != self.currentFocusedHash {
                            self.currentFocusedHash = check.elemHash
                            self.notifyFocusedElementChanged(check.inputContextKind)
                        }
                        return
                    }
                    if IsSecureEventInputEnabled() || kbd.isTypingRecently { return }
                    self.performAutoHide(on: kbd)
                }
            }
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work) // anti-flicker debounce + deferred post-show grace + final AX recheck
    }

    private func performAutoHide(on kbd: OPDKeyboardController) {
        let prevPid = lastFocusedPID
        openedByIBeamInPID = 0
        lastFocusedElement = nil
        lastFocusedPID = 0
        lastFocusedRole = ""
        lastFocusedFrameInScreen = .zero
        currentFocusedHash = 0
        focusTracker.adoptContext(.normal)
        lastShownPID = 0
        lastShownHash = 0
        lastShownRole = ""
        lastShownFrame = .zero
        notifyFocusedElementChanged(.normal)
        opdKbdPerfLog("[kbd-focus] autoHide firing activePID=\(activePID) lastFocusedPID=\(prevPid)")
        kbd.hide(animated: true, manual: false)
    }

    private func cancelPendingDebounces(displayOnly: Bool = false) {
        hideWork?.cancel()
        hideWork = nil
        opaqueHideCheckWork?.cancel()
        opaqueHideCheckWork = nil
        for w in deactivateFocusWorks { w.cancel() }
        deactivateFocusWorks.removeAll()
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        cancelTapFollowups()
        // M17: display-only cancellations (peer suppression) keep the token
        // confirmation alive; structural resets (stop/refresh/switch) cancel it.
        focusConfirmation.cancel(displayOnly: displayOnly)
        cancelDoubleTapBurst()
        pendingDoubleTapUpCheck = false
        cancelSecureChecks()
    }
}
