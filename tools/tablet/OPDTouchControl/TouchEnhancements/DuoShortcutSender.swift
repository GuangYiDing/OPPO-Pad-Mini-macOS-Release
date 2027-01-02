// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import IOKit.hidsystem

@MainActor
enum DuoShortcutSender {
    static func perform(_ button: DuoDesktopButton, modifiers: DuoModifierPanel, expectedPid: pid_t? = nil) {
        guard !IsSecureEventInputEnabled(), !OPDCurtainLockController.shared.isLocked,
              let app = NSWorkspace.shared.frontmostApplication,
              expectedPid == nil || app.processIdentifier == expectedPid else { return }
        let latched = modifiers.consume(for: app.processIdentifier, escape: button == .escape)
        func key(_ code: Int, _ flags: CGEventFlags = []) {
            KeySender.sendKey(CGKeyCode(code), flags: flags.union(latched), targetPid: app.processIdentifier)
        }
        switch button {
        case .escape: key(kVK_Escape)
        case .tab: key(kVK_Tab)
        case .enter: key(kVK_Return)
        case .backspace: key(kVK_Delete)
        case .space: key(kVK_Space)
        case .copy: key(kVK_ANSI_C, .maskCommand)
        case .paste: key(kVK_ANSI_V, .maskCommand)
        case .cut: key(kVK_ANSI_X, .maskCommand)
        case .undo: key(kVK_ANSI_Z, .maskCommand)
        case .redo: key(kVK_ANSI_Z, [.maskCommand, .maskShift])
        case .selectAll: key(kVK_ANSI_A, .maskCommand)
        case .systemSettings:
            if let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.apple.systempreferences") {
                NSWorkspace.shared.open(url)
            }
        case .missionControl, .showDesktop: TouchBarContext.showWindows(desktop: button == .showDesktop)
        case .spotlight: shortcut(kVK_Space, .maskCommand)
        case .switchApp: shortcut(kVK_Tab, .maskCommand)
        case .dock: shortcut(kVK_F3, .maskControl)
        case .menuBar: shortcut(kVK_F2, .maskControl)
        case .previousSpace: shortcut(kVK_LeftArrow, .maskControl)
        case .nextSpace: shortcut(kVK_RightArrow, .maskControl)
        case .screenshot: shortcut(kVK_ANSI_3, [.maskCommand, .maskShift])
        case .captureArea: shortcut(kVK_ANSI_4, [.maskCommand, .maskShift])
        case .recordScreen: shortcut(kVK_ANSI_5, [.maskCommand, .maskShift])
        case .playPause: mediaKey(NX_KEYTYPE_PLAY)
        case .previousTrack: mediaKey(NX_KEYTYPE_PREVIOUS)
        case .nextTrack: mediaKey(NX_KEYTYPE_NEXT)
        case .mute: mediaKey(NX_KEYTYPE_MUTE)
        case .volumeUp: mediaKey(NX_KEYTYPE_SOUND_UP)
        case .volumeDown: mediaKey(NX_KEYTYPE_SOUND_DOWN)
        case .brightnessUp: mediaKey(NX_KEYTYPE_BRIGHTNESS_UP)
        case .brightnessDown: mediaKey(NX_KEYTYPE_BRIGHTNESS_DOWN)
        case .keyboard, .touchMode, .layouts, .more, .settings, .rotationLock, .notifications, .modifiers,
             .controlCenter: break // Handled by the control center.
        }
    }

    private static func shortcut(_ code: Int, _ flags: CGEventFlags) {
        guard let source = CGEventSource(stateID: .privateState),
              let down = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(code), keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(code), keyDown: false) else { return }
        down.flags = flags
        up.flags = []
        for event in [down, up] {
            event.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
            event.post(tap: .cghidEventTap)
        }
    }

    private static func mediaKey(_ type: Int32) {
        for state in [0xA00, 0xB00] {
            let event = NSEvent.otherEvent(with: .systemDefined, location: .zero,
                modifierFlags: NSEvent.ModifierFlags(rawValue: UInt(state)), timestamp: 0,
                windowNumber: 0, context: nil, subtype: 8, data1: Int(type) << 16 | state, data2: -1)
            event?.cgEvent?.post(tap: .cghidEventTap)
        }
    }
}
