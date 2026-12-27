// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit lock-screen keyboard state decisions shared by:
//   - OPDKeyboardController (native Aqua lock-screen keyboard, toggle and direct-touch rects)
//   - Host-side Gate C unit tests (tests/lock_screen_keyboard_swift_test.swift)

import CoreGraphics
import Foundation

/// Presentation modes a keyboard may take while hosted in the native Aqua lock screen.
/// The full-width docked keyboard is never offered there; any docked preference falls
/// back to split so the password field stays visible.
public enum OPDLockScreenKeyboardMode: Int, Equatable, Sendable {
    case split = 0
    case floating = 1

    /// Maps a desktop preference to the lock-screen mode.
    public static func resolved(desktopMode: Int) -> OPDLockScreenKeyboardMode {
        // OPDKeyboardPresentationMode raw values: docked = 0, floating = 1, split = 2.
        desktopMode == 1 ? .floating : .split
    }
}

/// Pair of direct-touch rects published to the kernel. The kernel accepts exactly two:
/// `primary` and `secondary` (zero-sized secondary clears it).
public struct OPDDirectTouchRects: Equatable, Sendable {
    public let primary: CGRect
    public let secondary: CGRect

    public init(primary: CGRect, secondary: CGRect) {
        self.primary = primary
        self.secondary = secondary
    }
}

/// Pure geometry for the lock-screen keyboard toggle and its direct-touch region.
public enum OPDLockScreenKeyboardGeometry {
    /// Side length of the square glass toggle button.
    public static let toggleSide: CGFloat = 48
    /// Distance between the toggle and the screen edge / keyboard top.
    public static let toggleMargin: CGFloat = 8

    /// Frame of the toggle button: bottom-left of the screen, stacked just above the
    /// split keyboard band so it never overlaps a wing or the central password channel.
    public static func toggleRect(in screenFrame: CGRect) -> CGRect {
        let splitHeight = min(344, screenFrame.height * 0.40).rounded()
        let x = (screenFrame.minX + toggleMargin).rounded()
        let y = (min(screenFrame.maxY - toggleSide - toggleMargin,
                     screenFrame.minY + 4 + splitHeight + toggleMargin)).rounded()
        return CGRect(x: x, y: y, width: toggleSide, height: toggleSide)
    }

    /// Builds the two direct-touch rects published to the kernel while the keyboard is
    /// visible in the lock screen. The toggle stays tappable in both layouts and the
    /// central channel between split wings is never covered:
    /// - split: the toggle is unioned into the left wing (same left side of the channel).
    /// - floating: primary is the floating keyboard, secondary is the toggle.
    public static func directTouchRects(
        keyboardFrame: CGRect,
        mode: OPDLockScreenKeyboardMode,
        wings: (left: CGRect, right: CGRect)?,
        toggleFrame: CGRect?
    ) -> OPDDirectTouchRects {
        let toggle: CGRect? = (toggleFrame.map { $0.isEmpty } ?? true) ? nil : toggleFrame
        if mode == .split, let wings {
            var left = wings.left
            if let t = toggle { left = left.union(t) }
            return OPDDirectTouchRects(primary: left, secondary: wings.right)
        }
        return OPDDirectTouchRects(primary: keyboardFrame, secondary: toggle ?? .zero)
    }

    /// Direct-touch rects while the keyboard is hidden: only the toggle button.
    public static func hiddenDirectTouchRects(toggleFrame: CGRect?) -> OPDDirectTouchRects {
        let toggle: CGRect? = (toggleFrame.map { $0.isEmpty } ?? true) ? nil : toggleFrame
        return OPDDirectTouchRects(primary: toggle ?? .zero, secondary: .zero)
    }

    /// Folds a lock-screen popover frame into the published direct-touch rects. The
    /// popover sits above the keyboard with a 4 pt gap, so it intersects neither
    /// wing; the kernel only accepts two rects and the central password channel
    /// between split wings must never be covered. Rules:
    /// - intersects a wing: union into that wing (unchanged behaviour);
    /// - touches neither wing: join whichever wing is nearer (by horizontal centre),
    ///   so the union stays on one side of the channel;
    /// - no secondary wing (floating keyboard): join the primary rect.
    public static func mergingPopover(
        into rects: OPDDirectTouchRects,
        popoverFrame: CGRect
    ) -> OPDDirectTouchRects {
        var primary = rects.primary
        var secondary = rects.secondary
        let pf = popoverFrame
        if primary.intersects(pf) {
            primary = primary.union(pf)
        } else if secondary.intersects(pf) {
            secondary = secondary.union(pf)
        } else if secondary.isEmpty {
            primary = primary.union(pf)
        } else {
            let primaryIsNearer = abs(pf.midX - primary.midX) < abs(pf.midX - secondary.midX)
            if primaryIsNearer {
                primary = primary.union(pf)
            } else {
                secondary = secondary.union(pf)
            }
        }
        return OPDDirectTouchRects(primary: primary, secondary: secondary)
    }
}

/// Pure decision for what a lock-screen notification does when the lock screen is
/// already active. A repeated notification must never collapse a keyboard the user
/// already expanded.
public enum OPDLockScreenNotificationAction: Equatable, Sendable {
    case enter
    case alreadyActive
    case leave

    public static func onLocked(alreadyActive: Bool) -> OPDLockScreenNotificationAction {
        alreadyActive ? .alreadyActive : .enter
    }

    public static func onUnlocked(alreadyActive: Bool) -> OPDLockScreenNotificationAction {
        alreadyActive ? .leave : .alreadyActive
    }
}

/// Pure decisions for where the keyboard lives while the screen is locked.
/// Shared by the desktop lock-notification handler, the root login-window
/// launch path and the Gate C unit tests.
public enum OPDLockScreenKeyboardEntryPolicy {
    /// - `true`: host the keyboard in the native lock space.
    /// - `false`: OPDUnlock is on, so the lock switches to its login window and our
    ///   keyboard must stay out of the native lock space.
    /// - `nil`: the AuthDB state is unknown (cache not warmed). The caller resolves it
    ///   with a daemon lookup first; an unreachable daemon counts as "off".
    public static func shouldEnterNativeLockSpace(preferNativeAqua: Bool, authdbEnabled: Bool?) -> Bool? {
        if preferNativeAqua { return true }
        guard let enabled = authdbEnabled else { return nil }
        return !enabled
    }

    /// Root (login-window) session: the boot login window is itself a lock screen, so
    /// the keyboard is hosted in the native lock space unless OPDUnlock AuthDB is
    /// active. With AuthDB on, `OPDUnlockPlugin` draws its own keyboard over it and
    /// our capsule + direct-touch region must not be layered on top.
    /// Unknown (`nil`) is treated as off: an unreachable daemon means no OPDUnlock
    /// plugin is running to cover the login window keyboard.
    public static func shouldHostInLoginWindowSession(authdbEnabled: Bool?) -> Bool {
        !(authdbEnabled ?? false)
    }
}

/// Pure guard deciding whether the keyboard view may publish/show state after the
/// lock-screen window failed to attach. Showing a keyboard that is not on screen
/// would publish touch rects the user cannot see.
public enum OPDLockScreenAttachOutcome: Equatable, Sendable {
    case attached
    case failed
}

/// Reconciles a lock-space keyboard host with the real session lock state.
/// An unlock notification can be dropped (sleep/wake, off-console switch), which
/// would otherwise leave the controller permanently hosted in the private
/// lock-screen space and silently break desktop summoning (double-tap/toggle).
public enum OPDLockScreenHostReconcile {
    /// True when a lock-space host must be torn down because the session is
    /// verifiably on-console and unlocked.
    public static func shouldLeave(lockActive: Bool, onConsole: Bool, screenIsLocked: Bool) -> Bool {
        lockActive && onConsole && !screenIsLocked
    }
}

public enum OPDLockScreenVisibilityPolicy {
    /// Commits visible state only when the keyboard is actually attached in the lock space.
    public static func shouldCommitVisible(lockActive: Bool, attach: OPDLockScreenAttachOutcome) -> Bool {
        if !lockActive { return true }
        return attach == .attached
    }
}

/// Root (login-window) sessions host the keyboard in the native lock space and must
/// never auto-summon it: focus tracking, SecureEventInput and double-tap summoning are
/// all gated off, so only the 48 pt lock-screen toggle can expand the keyboard.
/// Overrides are in-memory only — the logged-in user's defaults domain must stay untouched.
public enum OPDLockScreenAutoPopupPolicy {
    public static func effective(configured: Bool, isLoginWindowSession: Bool) -> Bool {
        isLoginWindowSession ? false : configured
    }

    public static func shouldPersist(isLoginWindowSession: Bool) -> Bool {
        !isLoginWindowSession
    }
}
