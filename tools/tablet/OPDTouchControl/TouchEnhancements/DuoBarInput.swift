// SPDX-License-Identifier: BSD-2-Clause-Patent

import Carbon
import Cocoa
import CoreGraphics
import Darwin

/// Routes touch snapshots and desktop edge events through the same visible hit map.
@MainActor
final class DuoBarInput {
    private weak var client: OPDHardwareDuoBarClient?
    private let hardware: DuoHardwareSession
    private var lastTouchSeq: UInt32 = 0
    private(set) var interactiveStatus = true
    private(set) var allowMouseEdgeBridge = true

    private(set) var hitTargets: [DuoHitTarget] = []
    private var touchPress = DuoBarTouchPress()
    private var holdFireGeneration = 0

    // Virtual mouse/trackpad pointer inside the hardware Duo bar
    private var eventTap: CFMachPort?
    private var eventTapSource: CFRunLoopSource?
    private var terminateObserver: NSObjectProtocol?
    private var mouseInBar: Bool = false
    private var cursorHiddenByUs: Bool = false
    private var virtualPointer: CGPoint = .zero
    private var mouseState = DuoBarMousePressState()
    private var mouseCapture = DuoMouseCapture()
    private var edgePushAccum: CGFloat = 0
    private var edgePushTime: TimeInterval = 0
    private var lastMouseRenderTime: TimeInterval = 0
    private var pendingMouseRender: Bool = false

    init(client: OPDHardwareDuoBarClient, hardware: DuoHardwareSession) {
        self.client = client
        self.hardware = hardware
    }

    var isInteracting: Bool { mouseInBar || touchPress.hasContact || mouseState.hasContact }
    var pointerTip: CGPoint? { mouseInBar ? virtualPointer : nil }
    var hoveredAction: DuoHardwareBarAction? { mouseInBar ? mouseState.hoverAction : nil }
    var pressedActions: Set<DuoHardwareBarAction> {
        var pressed = Set<DuoHardwareBarAction>()
        if let action = touchPress.action { pressed.insert(action) }
        if let action = mouseState.action { pressed.insert(action) }
        return pressed
    }

    func connect(enableMouseBridge: Bool) -> Bool {
        guard cancelPendingPresses() else { return false }
        setMouseEdgeBridgeEnabled(enableMouseBridge)
        return true
    }

    /// Dynamically installs or removes the session-level `CGEventTap` mouse edge
    /// bridge so lock-screen and secure-input modes hold zero `.defaultTap` hooks.
    func setMouseEdgeBridgeEnabled(_ enabled: Bool) {
        allowMouseEdgeBridge = enabled
        guard hardware.isConnected else { return }
        if enabled {
            installMouseEdgeBridge()
        } else if eventTap != nil || mouseInBar || cursorHiddenByUs {
            removeMouseEdgeBridge()
        }
    }

    func disconnect() {
        removeMouseEdgeBridge()
        cancelHoldFire()
        pendingMouseRender = false
        touchPress = DuoBarTouchPress()
        hitTargets.removeAll()
        interactiveStatus = true
        allowMouseEdgeBridge = true
    }

    func disableOverlay() {
        pendingMouseRender = false
        exitMousePointerMode(warpToDesktop: false, rerender: false)
        cancelPendingPresses()
        hitTargets.removeAll()
    }

    func prepareForFrame(
        rotated: Bool,
        layoutChanged: Bool,
        interactiveStatus: Bool,
        allowMouseEdgeBridge: Bool
    ) -> Bool {
        if rotated || !allowMouseEdgeBridge {
            client?.modifiers?.hide()
            exitMousePointerMode(warpToDesktop: false, rerender: false)
        }
        if layoutChanged {
            guard cancelForLayoutChange() else { return false }
        }
        self.interactiveStatus = interactiveStatus
        self.allowMouseEdgeBridge = allowMouseEdgeBridge
        return true
    }

    @discardableResult
    func cancelForLayoutChange() -> Bool {
        pendingMouseRender = false
        edgePushAccum = 0
        hitTargets.removeAll()
        return cancelPendingPresses()
    }

    func setHitTargets(_ targets: [DuoHitTarget]) {
        hitTargets = targets
        mouseState.applyPresentedTargets(targets, pointer: pointerTip)
    }

    // MARK: - Touch Ring

    func drainTouches() {
        guard let client else { return }
        hardware.drainNotifications()
        let currentSession = client.sessionGeneration
        for _ in 0..<DuoHardwareSession.touchRingCapacity {
            guard currentSession == client.sessionGeneration, hardware.isConnected else { return }
            guard let sample = hardware.readTouch(after: UInt64(lastTouchSeq)) else {
                client.disconnect()
                client.onPresentFailed?()
                return
            }
            guard sample.seq != lastTouchSeq else { return }
            lastTouchSeq = sample.seq
            if sample.cancelled || sample.count > 1 {
                let pressed = touchPress.action != nil
                touchPress.cancelForLayoutChange(contactDown: sample.count > 0)
                cancelHoldFire()
                if pressed && client.overlayVisible { client.rerenderForPressState() }
            } else if sample.count == 0 {
                handleBarTouchLift(at: sample.timestamp)
            } else {
                handleBarTouchPoint(id: sample.id, px: sample.x, py: sample.y, at: sample.timestamp)
            }
        }
        DispatchQueue.main.async { [weak self] in
            guard let self, self.client?.sessionGeneration == currentSession else { return }
            self.drainTouches()
        }
    }

    @discardableResult
    func cancelPendingPresses() -> Bool {
        cancelHoldFire()
        // Invalidate any logical mouse press & stale hover while keeping physical
        // button capture intact so the matching release never leaks to the desktop.
        mouseState.cancelForLayoutChange(contactDown: mouseCapture.isHeld(.left) || mouseState.hasContact)
        guard let latest = hardware.readTouch(after: .max) else { return false }
        lastTouchSeq = latest.seq
        touchPress.cancelForLayoutChange(contactDown: latest.count > 0)
        return true
    }

    private func handleBarTouchPoint(id: Int32, px: Int, py: Int, at timestamp: TimeInterval) {
        guard let client, client.hasPresentedLayout else {
            touchPress.cancelForLayoutChange(contactDown: true)
            cancelHoldFire()
            return
        }
        if mouseInBar {
            exitMousePointerMode(warpToDesktop: false, rerender: true)
        }
        let currentSession = client.sessionGeneration
        client.onInteraction?()
        guard currentSession == client.sessionGeneration, client.hasPresentedLayout, hardware.isConnected else { return }
        let pt = DuoHardwareOrientation.physicalToLogical(
            px: px, py: py, panelW: hardware.panelW, barPx: hardware.barPx, rotationDeg: client.lastRotationDeg
        )
        let hit = hitTargets.first { $0.rect.contains(pt) }?.action
        if touchPress.update(id: id, hit: hit, revision: client.focusRevision(), now: timestamp) {
            client.rerenderForPressState()
        }
        scheduleHoldFireIfPending()
    }

    private func handleBarTouchLift(at timestamp: TimeInterval) {
        cancelHoldFire()
        guard let client else { return }
        let wasPressed = touchPress.action != nil
        let fired = touchPress.lift(revision: client.focusRevision(), allowHold: interactiveStatus, now: timestamp)
        guard wasPressed, client.overlayVisible else { return }
        client.rerenderForPressState()
        if let fired, client.overlayVisible { client.onAction?(fired) }
    }

    /// Fire a hold-capable button's secondary action while the finger is still down.
    /// A still finger produces no touch frames, so the 0.5s threshold needs a timer.
    private func scheduleHoldFireIfPending() {
        guard interactiveStatus, let deadline = touchPress.holdDeadline else { return }
        holdFireGeneration += 1
        let generation = holdFireGeneration
        let delay = max(0, deadline - ProcessInfo.processInfo.systemUptime)
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, let client = self.client, self.holdFireGeneration == generation else { return }
            self.drainTouches()
            guard self.holdFireGeneration == generation, client.overlayVisible,
                  let fired = self.touchPress.holdElapsed(allowHold: self.interactiveStatus, revision: client.focusRevision()) else { return }
            client.rerenderForPressState()
            if client.overlayVisible { client.onAction?(fired) }
        }
    }

    private func cancelHoldFire() {
        holdFireGeneration += 1
    }

    /// Same as `scheduleHoldFireIfPending()` but for the virtual mouse pointer press.
    private func scheduleMouseHoldFireIfPending() {
        guard interactiveStatus, let deadline = mouseState.holdDeadline else { return }
        holdFireGeneration += 1
        let generation = holdFireGeneration
        let delay = max(0, deadline - ProcessInfo.processInfo.systemUptime)
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, let client = self.client, self.holdFireGeneration == generation else { return }
            guard client.overlayVisible, self.mouseInBar,
                  let fired = self.mouseState.holdElapsed(allowHold: self.interactiveStatus, revision: client.focusRevision()) else { return }
            self.finishMouseAction(fired)
        }
    }

    // MARK: - Seamless Mouse / Trackpad Edge-Cross Pointer Bridge

    private static var bgCursorEnabled = false

    private static func enableBackgroundCursorControl() {
        guard !bgCursorEnabled else { return }
        bgCursorEnabled = true
        typealias MainConnFn = @convention(c) () -> Int32
        typealias SetPropFn = @convention(c) (Int32, Int32, CFString, CFTypeRef) -> Int32
        guard let h = dlopen(nil, RTLD_NOW),
              let mainSym = dlsym(h, "CGSMainConnectionID"),
              let propSym = dlsym(h, "CGSSetConnectionProperty") else { return }
        let getConn = unsafeBitCast(mainSym, to: MainConnFn.self)
        let setProp = unsafeBitCast(propSym, to: SetPropFn.self)
        let cid = getConn()
        _ = setProp(cid, cid, "SetsCursorInBackground" as CFString, kCFBooleanTrue)
    }

    private func installMouseEdgeBridge() {
        guard eventTap == nil else { return }
        let types: [CGEventType] = [
            .mouseMoved, .leftMouseDown, .leftMouseUp, .leftMouseDragged,
            .rightMouseDown, .rightMouseUp, .rightMouseDragged, .keyDown,
        ]
        var mask: CGEventMask = 0
        for t in types { mask |= (1 << t.rawValue) }

        let callback: CGEventTapCallBack = { _, type, event, userInfo in
            guard let userInfo else { return Unmanaged.passUnretained(event) }
            let input = Unmanaged<DuoBarInput>.fromOpaque(userInfo).takeUnretainedValue()
            return MainActor.assumeIsolated {
                input.handleMouseTapEvent(type: type, event: event)
            }
        }
        let selfPtr = Unmanaged.passUnretained(self).toOpaque()
        guard let tap = CGEvent.tapCreate(
            tap: .cgSessionEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: selfPtr
        ) else { return }

        let src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0)
        CFRunLoopAddSource(CFRunLoopGetMain(), src, .commonModes)
        CGEvent.tapEnable(tap: tap, enable: true)
        eventTap = tap
        eventTapSource = src

        terminateObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.willTerminateNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.removeMouseEdgeBridge()
            }
        }
    }

    private func removeMouseEdgeBridge() {
        mouseCapture = DuoMouseCapture()
        exitMousePointerMode(warpToDesktop: false, rerender: false)
        if let obs = terminateObserver {
            NotificationCenter.default.removeObserver(obs)
            terminateObserver = nil
        }
        if let tap = eventTap {
            CGEvent.tapEnable(tap: tap, enable: false)
            if let src = eventTapSource {
                CFRunLoopRemoveSource(CFRunLoopGetMain(), src, .commonModes)
            }
            CFMachPortInvalidate(tap)
            eventTap = nil
            eventTapSource = nil
        }
    }

    private func hasExternalDisplayAt(_ probePt: CGPoint, excluding builtinID: CGDirectDisplayID) -> Bool {
        var count: UInt32 = 0
        guard CGGetActiveDisplayList(0, nil, &count) == .success, count > 1 else { return false }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetActiveDisplayList(count, &ids, &count) == .success else { return false }
        for id in ids where id != builtinID {
            if CGDisplayBounds(id).contains(probePt) { return true }
        }
        return false
    }

    private func mouseButtonPhase(_ type: CGEventType) -> (DuoMouseCapture.Button, DuoMouseCapture.Phase)? {
        switch type {
        case .leftMouseDown: return (.left, .down)
        case .leftMouseDragged: return (.left, .drag)
        case .leftMouseUp: return (.left, .up)
        case .rightMouseDown: return (.right, .down)
        case .rightMouseDragged: return (.right, .drag)
        case .rightMouseUp: return (.right, .up)
        default: return nil
        }
    }

    private func handleMouseTapEvent(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        guard let client else { return Unmanaged.passUnretained(event) }
        if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
            client.modifiers?.hide()
            exitMousePointerMode(warpToDesktop: false, rerender: true)
            if let tap = eventTap { CGEvent.tapEnable(tap: tap, enable: true) }
            return Unmanaged.passUnretained(event)
        }
        if event.getIntegerValueField(.eventSourceUserData) == OPDTouchConstants.syntheticEventTag {
            return Unmanaged.passUnretained(event)
        }
        let desktopActive = hardware.isConnected && allowMouseEdgeBridge && !IsSecureEventInputEnabled()
        let enabled = desktopActive && client.hasPresentedLayout
        let wasInBar = mouseInBar
        // A hold, rotation, drag, tap timeout, or pending layout latch can end
        // pointer mode before the physical release. Resolve ownership before exiting.
        let decision = mouseCapture.resolveEvent(
            button: mouseButtonPhase(type),
            inBar: wasInBar,
            desktopActive: desktopActive,
            layoutReady: client.hasPresentedLayout
        )
        if decision.exitPointerMode {
            exitMousePointerMode(warpToDesktop: false, rerender: decision.clearPointerFrame)
        }
        if !desktopActive {
            client.modifiers?.hide()
        } else if !wasInBar, type == .keyDown || type == .leftMouseDown || type == .rightMouseDown {
            client.modifiers?.apply(to: event, type: type)
        }
        let route = decision.route
        if route == .swallow { return nil }
        guard enabled, route != .desktop else { return Unmanaged.passUnretained(event) }
        let rot = ((client.lastRotationDeg % 360) + 360) % 360
        let builtinID = opdResolveBuiltinDisplayID()
        let bounds = CGDisplayBounds(builtinID)
        guard bounds.width > 100, bounds.height > 100 else {
            exitMousePointerMode(warpToDesktop: false, rerender: false)
            return route == .bar ? nil : Unmanaged.passUnretained(event)
        }

        if !mouseInBar {
            guard type == .mouseMoved, event.getIntegerValueField(.mouseEventSubtype) == 0 else {
                return Unmanaged.passUnretained(event)
            }
            let loc = event.location
            let dx = CGFloat(event.getDoubleValueField(.mouseEventDeltaX))
            let dy = CGFloat(event.getDoubleValueField(.mouseEventDeltaY))
            guard let push = DuoHardwareOrientation.edgePush(
                at: loc, delta: CGPoint(x: dx, y: dy), bounds: bounds, rotationDeg: rot,
                hasExternalDisplay: { hasExternalDisplayAt($0, excluding: builtinID) }
            ) else {
                edgePushAccum = 0
                return Unmanaged.passUnretained(event)
            }

            let now = ProcessInfo.processInfo.systemUptime
            if now - edgePushTime > 0.25 { edgePushAccum = 0 }
            edgePushTime = now
            edgePushAccum += push
            guard edgePushAccum >= 3.5 else {
                return Unmanaged.passUnretained(event)
            }

            edgePushAccum = 0
            enterMousePointerMode(entryLocation: loc, bounds: bounds, rotationDeg: rot, builtinID: builtinID)
            return nil
        }

        // Currently driving virtual pointer inside the hardware Duo bar
        switch type {
        case .keyDown:
            if event.getIntegerValueField(.keyboardEventKeycode) == 53 { // Escape
                exitMousePointerMode(warpToDesktop: true, rerender: true)
            }
            return Unmanaged.passUnretained(event)

        case .rightMouseDown:
            exitMousePointerMode(warpToDesktop: true, rerender: true)
            return nil

        case .mouseMoved, .leftMouseDragged:
            let dx = CGFloat(event.getDoubleValueField(.mouseEventDeltaX))
            let dy = CGFloat(event.getDoubleValueField(.mouseEventDeltaY))
            let (logW, logH) = DuoHardwareOrientation.logicalSize(panelW: hardware.panelW, barPx: hardware.barPx, rotationDeg: rot)
            let isVertical = (rot == 90 || rot == 270)
            let scale = isVertical ? (CGFloat(hardware.panelW) / bounds.height) : (CGFloat(hardware.panelW) / bounds.width)
            let move = DuoHardwareOrientation.movePointer(
                virtualPointer, delta: CGPoint(x: dx * scale, y: dy * scale),
                width: logW, height: logH, rotationDeg: rot)
            virtualPointer = move.position
            if move.exited {
                exitMousePointerMode(warpToDesktop: true, rerender: true)
                return nil
            }
            let hit = hitTargets.first { $0.rect.contains(virtualPointer) }?.action
            mouseState.updateHover(hit)
            if mouseState.hasContact && mouseState.action == nil { cancelHoldFire() }
            client.onInteraction?()
            scheduleMouseRender()
            return nil

        case .leftMouseDown:
            let hit = hitTargets.first { $0.rect.contains(virtualPointer) }?.action
            mouseState.beginPress(hit: hit, revision: client.focusRevision(), now: Double(event.timestamp) / 1e9)
            client.onInteraction?()
            client.rerenderForPressState()
            scheduleMouseHoldFireIfPending()
            return nil

        case .leftMouseUp:
            cancelHoldFire()
            let fired = mouseState.lift(revision: client.focusRevision(), allowHold: interactiveStatus, now: Double(event.timestamp) / 1e9)
            finishMouseAction(fired)
            return nil

        default:
            return Unmanaged.passUnretained(event)
        }
    }

    private func finishMouseAction(_ fired: DuoHardwareBarAction?) {
        guard let client else { return }
        if let fired, fired.exitsMousePointerModeOnDesktop {
            exitMousePointerMode(warpToDesktop: true, rerender: true)
        } else {
            client.rerenderForPressState()
        }
        if let fired, client.overlayVisible { client.onAction?(fired) }
    }

    private func enterMousePointerMode(entryLocation loc: CGPoint, bounds: CGRect, rotationDeg rot: Int, builtinID: CGDirectDisplayID) {
        guard let client else { return }
        let (logW, logH) = DuoHardwareOrientation.logicalSize(panelW: hardware.panelW, barPx: hardware.barPx, rotationDeg: rot)
        switch rot {
        case 270:
            let relY = min(max((loc.y - bounds.minY) / bounds.height, 0), 1)
            virtualPointer = CGPoint(x: CGFloat(logW - 8), y: relY * CGFloat(logH - 1))
        case 90:
            let relY = min(max((loc.y - bounds.minY) / bounds.height, 0), 1)
            virtualPointer = CGPoint(x: 8, y: relY * CGFloat(logH - 1))
        case 180:
            let relX = min(max((loc.x - bounds.minX) / bounds.width, 0), 1)
            virtualPointer = CGPoint(x: relX * CGFloat(logW - 1), y: 8)
        default:
            let relX = min(max((loc.x - bounds.minX) / bounds.width, 0), 1)
            virtualPointer = CGPoint(x: relX * CGFloat(logW - 1), y: CGFloat(logH - 8))
        }
        Self.enableBackgroundCursorControl()
        mouseInBar = true
        cancelHoldFire()
        mouseState.reset()
        mouseState.updateHover(hitTargets.first { $0.rect.contains(virtualPointer) }?.action)
        CGAssociateMouseAndMouseCursorPosition(0)
        if !cursorHiddenByUs {
            CGDisplayHideCursor(builtinID)
            cursorHiddenByUs = true
        }
        client.onInteraction?()
        client.rerenderForPressState()
    }

    private func exitMousePointerMode(warpToDesktop: Bool, rerender: Bool) {
        guard mouseInBar || cursorHiddenByUs else { return }
        let builtinID = opdResolveBuiltinDisplayID()

        mouseInBar = false
        cancelHoldFire()
        mouseState.reset()
        edgePushAccum = 0

        let bounds = CGDisplayBounds(builtinID)
        if warpToDesktop, let client, bounds.width > 100, bounds.height > 100 {
            let rot = ((client.lastRotationDeg % 360) + 360) % 360
            let (logW, logH) = DuoHardwareOrientation.logicalSize(panelW: hardware.panelW, barPx: hardware.barPx, rotationDeg: rot)
            let exitPt: CGPoint
            switch rot {
            case 270:
                let relY = min(max(virtualPointer.y / CGFloat(max(1, logH - 1)), 0), 1)
                exitPt = CGPoint(x: bounds.minX + 5, y: bounds.minY + relY * bounds.height)
            case 90:
                let relY = min(max(virtualPointer.y / CGFloat(max(1, logH - 1)), 0), 1)
                exitPt = CGPoint(x: bounds.maxX - 5, y: bounds.minY + relY * bounds.height)
            case 180:
                let relX = min(max(virtualPointer.x / CGFloat(max(1, logW - 1)), 0), 1)
                exitPt = CGPoint(x: bounds.minX + relX * bounds.width, y: bounds.maxY - 5)
            default:
                let relX = min(max(virtualPointer.x / CGFloat(max(1, logW - 1)), 0), 1)
                exitPt = CGPoint(x: bounds.minX + relX * bounds.width, y: bounds.minY + 5)
            }
            CGWarpMouseCursorPosition(exitPt)
        }
        CGAssociateMouseAndMouseCursorPosition(1)
        if cursorHiddenByUs {
            CGDisplayShowCursor(builtinID)
            cursorHiddenByUs = false
        }
        if rerender, let client, (client.overlayVisible || client.hasPendingPresentation), hardware.isConnected {
            client.rerenderForPressState()
        }
    }

    private func scheduleMouseRender() {
        guard let client else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let minInterval: TimeInterval = 1.0 / 120.0
        if now - lastMouseRenderTime >= minInterval {
            lastMouseRenderTime = now
            pendingMouseRender = false
            client.rerenderForPressState()
            return
        }
        guard !pendingMouseRender else { return }
        pendingMouseRender = true
        let currentSession = client.sessionGeneration
        let delay = max(0.002, minInterval - (now - lastMouseRenderTime))
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, let client = self.client, client.sessionGeneration == currentSession, self.pendingMouseRender else { return }
            self.pendingMouseRender = false
            self.lastMouseRenderTime = ProcessInfo.processInfo.systemUptime
            if client.overlayVisible && self.hardware.isConnected {
                client.rerenderForPressState()
            }
        }
    }
}
