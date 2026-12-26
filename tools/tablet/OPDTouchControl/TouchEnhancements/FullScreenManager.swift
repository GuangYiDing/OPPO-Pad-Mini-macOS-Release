// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import Carbon.HIToolbox
import ApplicationServices

// MARK: - Full-Screen State & Window Placement

enum WindowPlacement: String {
    case exitOnly
    case enterFullScreen
    case leftHalf
    case rightHalf
    case topHalf
    case bottomHalf
    case fill
    case arrangeLeftRight
    case arrangeLeftRightQuarters
    case arrangeQuarters
    case centered
}

struct FullScreenSnapshot: Equatable {
    let isFullScreen: Bool
    let isNativeAXFullScreen: Bool
    let targetPid: pid_t
    let bundleID: String
    let screenFrame: NSRect

    static let none = FullScreenSnapshot(
        isFullScreen: false,
        isNativeAXFullScreen: false,
        targetPid: 0,
        bundleID: "",
        screenFrame: .zero
    )
}

// MARK: - Full-Screen State Inspector & Window Layout Controller

final class FullScreenManager {
    private var pollTimer: Timer?
    private let inspectionQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.fullscreen", qos: .utility)
    private var inspectionGeneration = 0
    private var inspectionInFlight = false
    private var workspaceObservers: [NSObjectProtocol] = []
    private var pendingRechecks: [DispatchWorkItem] = []
    private var layoutRetryWork: DispatchWorkItem?
    private var exitFallbackWork: DispatchWorkItem?

    private(set) var currentState: FullScreenSnapshot = .none
    var isEnabled = false {
        didSet {
            guard oldValue != isEnabled else { return }
            if isEnabled {
                start()
            } else {
                stop()
            }
        }
    }

    var onStateChanged: ((FullScreenSnapshot) -> Void)?

    private static let ignoredBundleIDs: Set<String> = [
        OPDTouchConstants.bundleID,
        "com.apple.SecurityAgent",
        "com.apple.dock",
        "com.apple.controlcenter",
        "com.apple.notificationcenterui",
        "com.apple.Spotlight",
        "com.apple.loginwindow",
        "com.apple.ScreenSaver.Engine",
        "com.apple.WindowManager"
    ]

    func start() {
        stop()
        guard isEnabled else { return }

        let wsNC = NSWorkspace.shared.notificationCenter
        let spaceObs = wsNC.addObserver(
            forName: NSWorkspace.activeSpaceDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.scheduleBurstRefresh()
        }
        let appObs = wsNC.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.cancelPendingActions()
            self?.scheduleBurstRefresh()
        }
        let unhideObs = wsNC.addObserver(
            forName: NSWorkspace.didUnhideApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.scheduleBurstRefresh()
        }
        workspaceObservers = [spaceObs, appObs, unhideObs]

        pollTimer = Timer.scheduledTimer(withTimeInterval: 0.95, repeats: true) { [weak self] _ in
            self?.refreshState()
        }
        refreshState()
        OPDTouchLog.debug("FullScreenManager started")
    }

    func stop() {
        inspectionGeneration += 1
        pollTimer?.invalidate()
        pollTimer = nil
        cancelPendingRechecks()
        cancelPendingActions()

        let wsNC = NSWorkspace.shared.notificationCenter
        for obs in workspaceObservers {
            wsNC.removeObserver(obs)
        }
        workspaceObservers.removeAll()

        if currentState != .none {
            currentState = .none
            onStateChanged?(.none)
        }
    }

    func refreshNow() {
        guard isEnabled else { return }
        refreshState()
    }

    private func cancelPendingRechecks() {
        for item in pendingRechecks {
            item.cancel()
        }
        pendingRechecks.removeAll()
    }

    private func scheduleBurstRefresh() {
        cancelPendingRechecks()
        refreshState()
        for delay in [0.18, 0.55, 0.95] {
            let item = DispatchWorkItem { [weak self] in
                self?.refreshState()
            }
            pendingRechecks.append(item)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: item)
        }
    }

    private func refreshState() {
        guard isEnabled else { return }
        guard !IsSecureEventInputEnabled(), AXIsProcessTrusted(),
              let front = NSWorkspace.shared.frontmostApplication,
              !Self.ignoredBundleIDs.contains(front.bundleIdentifier ?? "") else {
            publish(.none)
            return
        }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        if currentState.targetPid != pid { publish(.none) }
        guard !inspectionInFlight else { return }
        inspectionInFlight = true
        let generation = inspectionGeneration
        let displays = DisplayGeometry()
        let mainFrame = NSScreen.main?.frame ?? displays.frames.first
        inspectionQueue.async { [weak self] in
            guard let self else { return }
            let result = self.inspect(pid: pid, bundleID: bundleID, displays: displays, mainFrame: mainFrame)
            DispatchQueue.main.async {
                self.inspectionInFlight = false
                guard self.isEnabled, generation == self.inspectionGeneration,
                      NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
                self.publish(result)
            }
        }
    }

    private func publish(_ next: FullScreenSnapshot) {
        if next != currentState {
            currentState = next
            OPDTouchLog.debug("FullScreen state changed: isFS=\(next.isFullScreen) native=\(next.isNativeAXFullScreen) app=\(next.bundleID)")
            onStateChanged?(next)
        }
    }

    // MARK: - Inspection

    private func inspect(pid: pid_t, bundleID: String, displays: DisplayGeometry, mainFrame: NSRect?) -> FullScreenSnapshot {
        guard let win = primaryWindow(of: AXUIElementCreateApplication(pid)) else { return .none }
        let native = readBoolAttribute(win, attribute: "AXFullScreen") == true
        let rect = readWindowQuartzRect(win)
        let frame = rect.flatMap { rect in
            let center = NSPoint(x: rect.midX, y: displays.primaryHeight - rect.midY)
            return displays.frames.first { $0.contains(center) }
        } ?? mainFrame
        guard let frame else { return .none }
        if !native {
            guard bundleID != "com.apple.finder", let rect,
                  isBorderlessFullScreen(window: win, quartzRect: rect, frame: frame,
                                         primaryHeight: displays.primaryHeight) else { return .none }
        }
        return FullScreenSnapshot(isFullScreen: true, isNativeAXFullScreen: native, targetPid: pid,
                                  bundleID: bundleID, screenFrame: frame)
    }

    private func isBorderlessFullScreen(window: AXUIElement, quartzRect: CGRect, frame: NSRect, primaryHeight: CGFloat) -> Bool {
        let screenQuartzLeft = frame.minX
        let screenQuartzTop = primaryHeight - frame.maxY

        let coversFullFrame =
            abs(quartzRect.origin.x - screenQuartzLeft) <= 2.0 &&
            abs(quartzRect.origin.y - screenQuartzTop) <= 2.0 &&
            quartzRect.width >= frame.width - 2.0 &&
            quartzRect.height >= frame.height - 2.0

        guard coversFullFrame else { return false }

        if let subrole = readStringAttribute(window, attribute: kAXSubroleAttribute),
           subrole == "AXDesktop" || subrole == "AXSystemDialog" || subrole == "AXFloatingWindow" {
            return false
        }

        // Avoid false positives on ordinary maximized windows when user hides menu bar + Dock
        var minBtn: CFTypeRef?
        let hasMinimizeBtn = AXUIElementCopyAttributeValue(window, kAXMinimizeButtonAttribute as CFString, &minBtn) == .success && minBtn != nil
        var zoomBtn: CFTypeRef?
        let hasZoomBtn = AXUIElementCopyAttributeValue(window, kAXZoomButtonAttribute as CFString, &zoomBtn) == .success && zoomBtn != nil
        return !(hasMinimizeBtn && hasZoomBtn)
    }

    // MARK: - Actions (Exit Full Screen & Tile)

    private func cancelPendingActions() {
        exitFallbackWork?.cancel()
        exitFallbackWork = nil
        layoutRetryWork?.cancel()
        layoutRetryWork = nil
    }

    private func isCurrentWindow(_ window: AXUIElement, pid: pid_t) -> Bool {
        guard isEnabled, !IsSecureEventInputEnabled(), NSWorkspace.shared.frontmostApplication?.processIdentifier == pid,
              let focused = primaryWindow(of: AXUIElementCreateApplication(pid)) else { return false }
        return CFEqual(window, focused)
    }

    func perform(placement: WindowPlacement, preferredPid: pid_t, preferredScreenFrame: NSRect?) {
        cancelPendingActions()
        guard isEnabled, !IsSecureEventInputEnabled(), AXIsProcessTrusted(),
              let front = NSWorkspace.shared.frontmostApplication,
              !Self.ignoredBundleIDs.contains(front.bundleIdentifier ?? "") else { return }
        let targetPid = front.processIdentifier
        guard preferredPid == targetPid else { return }

        let appElem = AXUIElementCreateApplication(targetPid)
        guard let win = primaryWindow(of: appElem) else {
            scheduleBurstRefresh()
            return
        }

        let isNativeFS = readBoolAttribute(win, attribute: "AXFullScreen") == true
        let winRect = readWindowQuartzRect(win)
        guard let targetScreen: NSScreen = {
            if let sf = preferredScreenFrame,
               let matched = NSScreen.screens.first(where: { $0.frame.equalTo(sf) }) {
                return matched
            }
            return screenForQuartzRect(winRect)
        }() else {
            return
        }

        OPDTouchLog.debug("FullScreen perform=\(placement.rawValue) pid=\(targetPid) nativeFS=\(isNativeFS)")

        if isNativeFS {
            if placement == .enterFullScreen {
                return
            }
            requestExitNativeFullScreen(window: win, pid: targetPid)
            if placement == .exitOnly {
                scheduleBurstRefresh()
            } else {
                waitForFullScreenExitThenLayout(
                    pid: targetPid,
                    window: win,
                    placement: placement,
                    preferredScreenFrame: targetScreen.frame,
                    attempt: 0
                )
            }
            return
        }

        if placement == .enterFullScreen {
            guard isCurrentWindow(win, pid: targetPid) else { return }
            let setErr = AXUIElementSetAttributeValue(win, "AXFullScreen" as CFString, kCFBooleanTrue)
            if setErr != .success, isCurrentWindow(win, pid: targetPid) {
                KeySender.toggleFullScreen(for: targetPid)
            }
            scheduleBurstRefresh()
            return
        }

        let bundleID = NSRunningApplication(processIdentifier: targetPid)?.bundleIdentifier ?? ""
        let isBorderless = (bundleID != "com.apple.finder") &&
            (winRect.map { isBorderlessFullScreen(window: win, quartzRect: $0, frame: targetScreen.frame,
                                                   primaryHeight: CoordHelper.primaryScreenHeight) } ?? false)

        if isBorderless {
            guard isCurrentWindow(win, pid: targetPid) else { return }
            KeySender.escape(for: targetPid)
            if placement == .exitOnly {
                scheduleBurstRefresh()
            } else {
                // Exit borderless fullscreen first, then apply requested half/centered layout
                let work = DispatchWorkItem { [weak self] in
                    guard let self, self.isCurrentWindow(win, pid: targetPid) else { return }
                    _ = self.applyLayout(placement, to: win, appElem: appElem, primaryPid: targetPid, preferredScreenFrame: targetScreen.frame)
                    self.scheduleBurstRefresh()
                }
                layoutRetryWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
            }
            return
        }

        // Already windowed (e.g., preview mode or manual tiling)
        if placement != .exitOnly && placement != .enterFullScreen {
            _ = applyLayout(placement, to: win, appElem: appElem, primaryPid: targetPid, preferredScreenFrame: targetScreen.frame)
        }
        scheduleBurstRefresh()
    }

    private func requestExitNativeFullScreen(window: AXUIElement, pid: pid_t) {
        guard isCurrentWindow(window, pid: pid) else { return }
        let setErr = AXUIElementSetAttributeValue(window, "AXFullScreen" as CFString, kCFBooleanFalse)
        if setErr != .success {
            var fsBtnRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(window, "AXFullScreenButton" as CFString, &fsBtnRef) == .success,
               let fsBtn = fsBtnRef {
                _ = AXUIElementPerformAction(fsBtn as! AXUIElement, kAXPressAction as CFString)
            } else {
                if isCurrentWindow(window, pid: pid) { KeySender.toggleFullScreen(for: pid) }
                return
            }
        }

        // Safety fallback: if the app ignored AXFullScreen=false (some Electron/custom players), send Ctrl+Cmd+F
        let fallback = DispatchWorkItem { [weak self] in
            guard let self, self.isCurrentWindow(window, pid: pid),
                  self.readBoolAttribute(window, attribute: "AXFullScreen") == true else { return }
            OPDTouchLog.debug("AXFullScreen still true after 0.32s; sending Ctrl+Cmd+F fallback")
            KeySender.toggleFullScreen(for: pid)
        }
        exitFallbackWork = fallback
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.32, execute: fallback)
    }

    private func waitForFullScreenExitThenLayout(
        pid: pid_t,
        window: AXUIElement,
        placement: WindowPlacement,
        preferredScreenFrame: NSRect,
        attempt: Int
    ) {
        guard attempt < 22 else {
            scheduleBurstRefresh()
            return
        }

        let work = DispatchWorkItem { [weak self] in
            guard let self, self.isEnabled, !IsSecureEventInputEnabled(),
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { return }
            if self.readBoolAttribute(window, attribute: "AXFullScreen") != false {
                self.waitForFullScreenExitThenLayout(
                    pid: pid,
                    window: window,
                    placement: placement,
                    preferredScreenFrame: preferredScreenFrame,
                    attempt: attempt + 1
                )
                return
            }

            // Give macOS a brief beat after Space transition finishes so visibleFrame & AXSize settle cleanly
            let applyWork = DispatchWorkItem { [weak self] in
                guard let self else { return }
                let app = AXUIElementCreateApplication(pid)
                if self.isCurrentWindow(window, pid: pid) {
                    let expected = self.applyLayout(placement, to: window, appElem: app, primaryPid: pid, preferredScreenFrame: preferredScreenFrame)
                    // Some apps (Safari/Electron) finish restoring their pre-fullscreen frame slightly late;
                    // verify once after 0.35s and re-apply if the window drifted away.
                    if let expectedRect = expected {
                        let verifyWork = DispatchWorkItem { [weak self] in
                            guard let self else { return }
                            let verifyApp = AXUIElementCreateApplication(pid)
                            guard self.isCurrentWindow(window, pid: pid),
                                  self.readBoolAttribute(window, attribute: "AXFullScreen") == false,
                                  let current = self.readWindowQuartzRect(window) else {
                                return
                            }
                            let drifted = abs(current.origin.x - expectedRect.origin.x) > 24
                                || abs(current.origin.y - expectedRect.origin.y) > 24
                                || abs(current.width - expectedRect.width) > 24
                                || abs(current.height - expectedRect.height) > 24
                            if drifted {
                                self.setWindowQuartzFrame(expectedRect, on: window, appElem: verifyApp)
                            }
                        }
                        self.layoutRetryWork = verifyWork
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: verifyWork)
                    }
                }
                self.scheduleBurstRefresh()
            }
            self.layoutRetryWork = applyWork
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.24, execute: applyWork)
        }
        layoutRetryWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12, execute: work)
    }

    @discardableResult
    private func applyLayout(
        _ placement: WindowPlacement,
        to window: AXUIElement,
        appElem: AXUIElement,
        primaryPid: pid_t,
        preferredScreenFrame: NSRect
    ) -> CGRect? {
        guard let screen = NSScreen.screens.first(where: { $0.frame.equalTo(preferredScreenFrame) })
            ?? screenForQuartzRect(readWindowQuartzRect(window)) else {
            return nil
        }
        let vf = screen.visibleFrame
        let primaryH = CoordHelper.primaryScreenHeight

        let x0 = round(vf.minX)
        let y0 = round(primaryH - vf.maxY)
        let w = round(vf.width)
        let h = round(vf.height)
        let leftW = floor(w / 2.0)
        let rightW = w - leftW
        let topH = floor(h / 2.0)
        let bottomH = h - topH

        let leftRect = CGRect(x: x0, y: y0, width: leftW, height: h)
        let rightRect = CGRect(x: x0 + leftW, y: y0, width: rightW, height: h)
        let topRect = CGRect(x: x0, y: y0, width: w, height: topH)
        let bottomRect = CGRect(x: x0, y: y0 + topH, width: w, height: bottomH)
        let fillRect = CGRect(x: x0, y: y0, width: w, height: h)

        let tlRect = CGRect(x: x0, y: y0, width: leftW, height: topH)
        let trRect = CGRect(x: x0 + leftW, y: y0, width: rightW, height: topH)
        let blRect = CGRect(x: x0, y: y0 + topH, width: leftW, height: bottomH)
        let brRect = CGRect(x: x0 + leftW, y: y0 + topH, width: rightW, height: bottomH)

        let slots: [CGRect]
        switch placement {
        case .exitOnly, .enterFullScreen:
            return nil
        case .leftHalf:
            slots = [leftRect]
        case .rightHalf:
            slots = [rightRect]
        case .topHalf:
            slots = [topRect]
        case .bottomHalf:
            slots = [bottomRect]
        case .fill:
            slots = [fillRect]
        case .arrangeLeftRight:
            slots = [leftRect, rightRect]
        case .arrangeLeftRightQuarters:
            slots = [leftRect, trRect, brRect]
        case .arrangeQuarters:
            slots = [tlRect, trRect, blRect, brRect]
        case .centered:
            let cw = round(w * 0.78)
            let ch = round(h * 0.82)
            slots = [CGRect(x: round(x0 + (w - cw) / 2.0), y: round(y0 + (h - ch) / 2.0), width: cw, height: ch)]
        }

        let primaryRect = slots[0]
        setWindowQuartzFrame(primaryRect, on: window, appElem: appElem)

        if slots.count > 1 {
            let companions = findCompanionWindows(excluding: window, primaryPid: primaryPid, maxCount: slots.count - 1)
            for (idx, comp) in companions.enumerated() {
                let slotRect = slots[idx + 1]
                setWindowQuartzFrame(slotRect, on: comp.window, appElem: comp.appElem)
                _ = AXUIElementPerformAction(comp.window, kAXRaiseAction as CFString)
            }
            _ = AXUIElementPerformAction(window, kAXRaiseAction as CFString)
            NSRunningApplication(processIdentifier: primaryPid)?.activate(options: [])
        }

        OPDTouchLog.debug("Applied window layout \(placement.rawValue) -> (\(Int(primaryRect.origin.x)), \(Int(primaryRect.origin.y)), \(Int(primaryRect.width))x\(Int(primaryRect.height)))")
        return primaryRect
    }

    private func setWindowQuartzFrame(_ rect: CGRect, on window: AXUIElement, appElem: AXUIElement) {
        // Chromium / Electron apps resize much more reliably if AXEnhancedUserInterface is temporarily disabled
        let hadEnhancedUI = readBoolAttribute(appElem, attribute: "AXEnhancedUserInterface") == true
        if hadEnhancedUI {
            _ = AXUIElementSetAttributeValue(appElem, "AXEnhancedUserInterface" as CFString, kCFBooleanFalse)
        }

        var size = rect.size
        var pos = rect.origin
        if let sv = AXValueCreate(.cgSize, &size) {
            _ = AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sv)
        }
        if let pv = AXValueCreate(.cgPoint, &pos) {
            _ = AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, pv)
        }
        if let sv2 = AXValueCreate(.cgSize, &size) {
            _ = AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sv2)
        }

        if hadEnhancedUI {
            _ = AXUIElementSetAttributeValue(appElem, "AXEnhancedUserInterface" as CFString, kCFBooleanTrue)
        }
    }

    private func findCompanionWindows(
        excluding primaryWindow: AXUIElement,
        primaryPid: pid_t,
        maxCount: Int
    ) -> [(window: AXUIElement, appElem: AXUIElement)] {
        guard maxCount > 0,
              let infoList = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }

        var results: [(window: AXUIElement, appElem: AXUIElement)] = []
        var visitedPids = Set<pid_t>()

        // Walk front-to-back in desktop z-order to grab the most recently used companion windows
        for info in infoList {
            if results.count >= maxCount { break }
            let layer = (info[kCGWindowLayer as String] as? NSNumber)?.intValue ?? -1
            guard layer == 0 else { continue }
            let alpha = (info[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1.0
            guard alpha > 0.1 else { continue }
            guard let pidNum = info[kCGWindowOwnerPID as String] as? NSNumber else { continue }
            let pid = pid_t(pidNum.int32Value)
            guard pid > 0, !visitedPids.contains(pid) else { continue }

            if let boundsDict = info[kCGWindowBounds as String] as? [String: Any],
               let bw = (boundsDict["Width"] as? NSNumber)?.doubleValue,
               let bh = (boundsDict["Height"] as? NSNumber)?.doubleValue,
               bw < 220 || bh < 140 {
                continue
            }

            if let app = NSRunningApplication(processIdentifier: pid),
               Self.ignoredBundleIDs.contains(app.bundleIdentifier ?? "") {
                continue
            }

            let appElem = AXUIElementCreateApplication(pid)
            var windowsRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &windowsRef) == .success,
                  let axWindows = windowsRef as? [AXUIElement] else {
                visitedPids.insert(pid)
                continue
            }

            for w in axWindows {
                if results.count >= maxCount { break }
                if pid == primaryPid && CFEqual(w, primaryWindow) { continue }
                if readBoolAttribute(w, attribute: "AXFullScreen") == true { continue }
                if readBoolAttribute(w, attribute: kAXMinimizedAttribute) == true { continue }
                if let subrole = readStringAttribute(w, attribute: kAXSubroleAttribute),
                   subrole != "AXStandardWindow" {
                    continue
                }
                if let r = readWindowQuartzRect(w), r.width < 220 || r.height < 140 { continue }

                results.append((window: w, appElem: appElem))
                if pid != primaryPid {
                    visitedPids.insert(pid)
                    break
                }
            }
            if pid == primaryPid {
                visitedPids.insert(pid)
            }
        }

        return results
    }

    // MARK: - AX Helpers

    private func primaryWindow(of appElem: AXUIElement) -> AXUIElement? {
        var winRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXFocusedWindowAttribute as CFString, &winRef) == .success,
           let w = winRef {
            return (w as! AXUIElement)
        }
        if AXUIElementCopyAttributeValue(appElem, kAXMainWindowAttribute as CFString, &winRef) == .success,
           let w = winRef {
            return (w as! AXUIElement)
        }
        var windowsRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &windowsRef) == .success,
           let list = windowsRef as? [AXUIElement],
           let first = list.first {
            return first
        }
        return nil
    }

    private func readBoolAttribute(_ elem: AXUIElement, attribute: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(elem, attribute as CFString, &ref) == .success,
              let val = ref else {
            return nil
        }
        if let b = val as? Bool {
            return b
        }
        if CFGetTypeID(val) == CFBooleanGetTypeID() {
            return CFBooleanGetValue((val as! CFBoolean))
        }
        if let num = val as? NSNumber {
            return num.boolValue
        }
        return nil
    }

    private func readStringAttribute(_ elem: AXUIElement, attribute: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(elem, attribute as CFString, &ref) == .success else {
            return nil
        }
        return ref as? String
    }

    private func readWindowQuartzRect(_ window: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(window, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(window, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let pv = posRef, CFGetTypeID(pv) == AXValueGetTypeID(),
              let sv = sizeRef, CFGetTypeID(sv) == AXValueGetTypeID() else {
            return nil
        }
        var pos = CGPoint.zero
        var size = CGSize.zero
        guard AXValueGetValue(pv as! AXValue, .cgPoint, &pos),
              AXValueGetValue(sv as! AXValue, .cgSize, &size) else {
            return nil
        }
        return CGRect(origin: pos, size: size)
    }

    private func screenForQuartzRect(_ rect: CGRect?) -> NSScreen? {
        if let r = rect {
            let centerQuartz = CGPoint(x: r.midX, y: r.midY)
            let centerCocoa = CoordHelper.quartzToCocoa(centerQuartz)
            return CoordHelper.screenContaining(cocoaPoint: centerCocoa)
        }
        return NSScreen.main ?? NSScreen.screens.first
    }
}
