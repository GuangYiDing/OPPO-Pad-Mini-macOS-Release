// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import ApplicationServices
import Carbon.HIToolbox

/// Shared by fixed shortcuts and contextual keys, including when no scenes are installed.
@MainActor
enum TouchBarContext {
    static func showWindows(desktop: Bool) {
        if let notify = Self.notifyDock {
            notify((desktop ? "com.apple.showdesktop.awake" : "com.apple.expose.awake") as CFString, nil)
            return
        }
        // Fall back to the standard system hotkeys when CoreDock is absent.
        let key = CGKeyCode(desktop ? kVK_F11 : kVK_UpArrow)
        guard let source = CGEventSource(stateID: .privateState),
              let down = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: false) else { return }
        for event in [down, up] {
            event.flags = desktop ? [] : .maskControl
            event.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            event.post(tap: .cghidEventTap)
        }
    }

    // Use the same CoreDock entry point as the trackpad gesture in OPDHidBridge.
    private typealias DockNotification = @convention(c) (CFString, UnsafeMutableRawPointer?) -> Void
    private static let notifyDock: DockNotification? = {
        guard let handle = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY),
              let function = dlsym(handle, "CoreDockSendNotification") else { return nil }
        return unsafeBitCast(function, to: DockNotification.self)
    }()
}
