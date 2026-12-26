// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import OSLog
import Carbon.HIToolbox

let OPDTouchLog = Logger(subsystem: OPDTouchConstants.bundleID, category: "TouchEnhancements")

enum OPDTouchConstants {
    static let syntheticEventTag: Int64 = 0x4F504453 // "OPDS"
    static let bundleID = Bundle.main.bundleIdentifier ?? "org.unixnu.OPDTouchControl"
}

/// Captured on the main thread before AX reads run on a worker queue.
struct DisplayGeometry {
    let frames = NSScreen.screens.map(\.frame)
    var primaryHeight: CGFloat { frames.first?.height ?? 0 }

    func visibleRect(_ quartzRect: CGRect) -> NSRect? {
        var rect = opdQuartzToAppKitRect(quartzRect, primaryScreenMaxY: primaryHeight)
        rect.size.width = max(rect.width, 1)
        let center = NSPoint(x: rect.midX, y: rect.midY)
        return frames.contains { $0.insetBy(dx: -8, dy: -8).contains(center) } ? rect : nil
    }
}

enum CoordHelper {
    /// Primary display height used to convert between Cocoa (bottom-left) and Quartz (top-left) Y coordinates.
    static var primaryScreenHeight: CGFloat {
        NSScreen.screens.first?.frame.height ?? 0
    }

    static func quartzToCocoa(_ pt: CGPoint) -> NSPoint {
        NSPoint(x: pt.x, y: primaryScreenHeight - pt.y)
    }

    static func cocoaToQuartz(_ pt: NSPoint) -> CGPoint {
        CGPoint(x: pt.x, y: primaryScreenHeight - pt.y)
    }

    static func screenContaining(cocoaPoint pt: NSPoint) -> NSScreen {
        for screen in NSScreen.screens {
            if screen.frame.contains(pt) {
                return screen
            }
        }
        return NSScreen.main ?? NSScreen.screens[0]
    }
}

enum KeySender {
    static func copy() { sendKey(CGKeyCode(kVK_ANSI_C), flags: .maskCommand) }
    static func cut() { sendKey(CGKeyCode(kVK_ANSI_X), flags: .maskCommand) }
    static func paste() { sendKey(CGKeyCode(kVK_ANSI_V), flags: .maskCommand) }
    static func selectAll() { sendKey(CGKeyCode(kVK_ANSI_A), flags: .maskCommand) }

    /// Native macOS Toggle Full Screen (Control + Command + F)
    static func toggleFullScreen(for pid: pid_t) {
        sendKey(CGKeyCode(kVK_ANSI_F), flags: [.maskControl, .maskCommand], targetPid: pid)
    }
    /// Escape key fallback for borderless / HTML5 video full screen
    static func escape(for pid: pid_t) { sendKey(CGKeyCode(kVK_Escape), flags: [], targetPid: pid) }

    /// Returns modifier flags for any genuinely pressed hardware keyboard keys (empty when using touch only).
    private static func physicalModifierFlags() -> CGEventFlags {
        var held: CGEventFlags = []
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Command)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightCommand)) {
            held.insert(.maskCommand)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Control)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightControl)) {
            held.insert(.maskControl)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Shift)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightShift)) {
            held.insert(.maskShift)
        }
        if CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_Option)) ||
           CGEventSource.keyState(.hidSystemState, key: CGKeyCode(kVK_RightOption)) {
            held.insert(.maskAlternate)
        }
        return held
    }

    private static func sendKey(_ keyCode: CGKeyCode, flags: CGEventFlags, targetPid: pid_t? = nil) {
        guard !IsSecureEventInputEnabled() else { return }
        if let targetPid, NSWorkspace.shared.frontmostApplication?.processIdentifier != targetPid { return }
        func post(_ event: CGEvent) {
            event.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            if let targetPid {
                event.postToPid(targetPid)
            } else {
                event.post(tap: .cgSessionEventTap)
            }
        }

        guard let source = CGEventSource(stateID: .privateState) else { return }
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: keyCode, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: keyCode, keyDown: false) else {
            return
        }
        down.flags = flags
        up.flags = flags
        post(down)
        post(up)

        if !flags.isEmpty, let clear = CGEvent(source: source) {
            clear.type = .flagsChanged
            clear.flags = physicalModifierFlags()
            post(clear)
        }
    }

    static func searchWeb(selectedText: String) {
        guard !IsSecureEventInputEnabled() else { return }
        let trimmed = selectedText.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return }
        let clipped = String(trimmed.prefix(240))
        var comps = URLComponents(string: "https://www.google.com/search")
        comps?.queryItems = [URLQueryItem(name: "q", value: clipped)]
        if let url = comps?.url {
            NSWorkspace.shared.open(url)
        }
    }
}
