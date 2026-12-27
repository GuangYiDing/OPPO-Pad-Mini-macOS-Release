// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDLockScreenKeyboardCore.swift:
//   1. Lock-screen mode mapping (docked preference falls back to split, floating is kept)
//   2. Lock-screen toggle geometry (above the split band, inside the screen, rotation-safe)
//   3. Direct-touch rects: split keeps the central password channel clear and
//      keeps the toggle tappable even when it sits 8 pt above the wing
//   4. Floating mode publishes keyboard + toggle as primary/secondary
//   5. Hidden state publishes only the toggle
//   6. Repeated lock notification never collapses an expanded keyboard
//   7. Failed lock-space attach never publishes visible state

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect, _ b: CGRect, tol: CGFloat = 1.0, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    let ok = abs(a.minX - b.minX) <= tol
        && abs(a.minY - b.minY) <= tol
        && abs(a.width - b.width) <= tol
        && abs(a.height - b.height) <= tol
    if !ok {
        fputs("FAIL [\(file):\(line)]: \(msg) — got \(a), expected \(b)\n", stderr)
        failures += 1
    }
}

@main
struct LockScreenKeyboardSwiftTest {
    static func main() {
        testModeMapping()
        testToggleGeometry()
        testDirectTouchSplit()
        testDirectTouchFloating()
        testHiddenTouchRects()
        testNotificationActions()
        testAttachVisibilityPolicy()
        testHostReconcile()
        testLoginWindowAutoPopupPolicy()

        if failures > 0 {
            fputs("FAILED: lock_screen_keyboard_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_keyboard_swift_test (9/9 suites: mode-mapping + toggle-geometry + split-touch + floating-touch + hidden-touch + notifications + host-reconcile + attach-visibility + loginwindow-auto-popup)")
    }

    private static func testModeMapping() {
        // OPDKeyboardPresentationMode raw values: docked = 0, floating = 1, split = 2.
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 0) == .split,
              "docked desktop preference must fall back to split in the lock screen")
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 1) == .floating,
              "floating desktop preference is kept in the lock screen")
        check(OPDLockScreenKeyboardMode.resolved(desktopMode: 2) == .split,
              "split desktop preference stays split in the lock screen")
    }

    private static func testToggleGeometry() {
        let landscape = CGRect(x: 0, y: 0, width: 1008, height: 672)
        let toggle = OPDLockScreenKeyboardGeometry.toggleRect(in: landscape)
        check(toggle.width == 48 && toggle.height == 48, "toggle must be 48x48")
        check(landscape.contains(toggle), "toggle must be fully inside the screen")
        // Split band: y 4 .. 4 + 269; toggle stacks 8 pt above it.
        check(toggle.minY == 4 + 269 + 8, "toggle sits 8 pt above the split band, got \(toggle.minY)")

        let portrait = CGRect(x: 0, y: 0, width: 672, height: 1008)
        let pToggle = OPDLockScreenKeyboardGeometry.toggleRect(in: portrait)
        check(portrait.contains(pToggle), "portrait toggle must be inside the screen")
        // Portrait split band: min(344, 1008*0.40=403.2) = 344.
        check(pToggle.minY == 4 + 344 + 8, "portrait toggle sits above the 344 pt band, got \(pToggle.minY)")
    }

    private static func testDirectTouchSplit() {
        let screen = CGRect(x: 0, y: 0, width: 1008, height: 672)
        let keyboard = CGRect(x: 0, y: 4, width: 1008, height: 269)
        // Wings with the 260 pt lock-screen channel: 0..374 and 634..1008.
        let left = CGRect(x: 0, y: 4, width: 374, height: 269)
        let right = CGRect(x: 634, y: 4, width: 374, height: 269)
        let toggle = OPDLockScreenKeyboardGeometry.toggleRect(in: screen)
        // The toggle is 8 pt above the wing, so it does not intersect it.
        check(!toggle.intersects(left), "precondition: toggle sits above the wing")

        let rects = OPDLockScreenKeyboardGeometry.directTouchRects(
            keyboardFrame: keyboard, mode: .split, wings: (left, right), toggleFrame: toggle)
        check(rects.primary.contains(toggle), "toggle must be tappable while the split keyboard is shown")
        check(rects.primary.contains(left), "left wing must remain tappable")
        checkRect(rects.secondary, right, "right wing must be published as the secondary rect")
        // The password channel stays clear: no rect covers the screen center.
        let center = CGPoint(x: 504, y: 140)
        check(!rects.primary.contains(center) && !rects.secondary.contains(center),
              "central password channel must not be covered by a direct-touch rect")
    }

    private static func testDirectTouchFloating() {
        let keyboard = CGRect(x: 666, y: 40, width: 334, height: 334)
        let toggle = CGRect(x: 8, y: 281, width: 48, height: 48)
        let rects = OPDLockScreenKeyboardGeometry.directTouchRects(
            keyboardFrame: keyboard, mode: .floating, wings: nil, toggleFrame: toggle)
        checkRect(rects.primary, keyboard, "floating keyboard is the primary rect")
        checkRect(rects.secondary, toggle, "toggle must stay tappable in floating mode")
    }

    private static func testHiddenTouchRects() {
        let toggle = CGRect(x: 8, y: 281, width: 48, height: 48)
        let rects = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: toggle)
        checkRect(rects.primary, toggle, "hidden keyboard publishes only the toggle")
        check(rects.secondary.isEmpty, "hidden keyboard clears the secondary rect")

        let none = OPDLockScreenKeyboardGeometry.hiddenDirectTouchRects(toggleFrame: nil)
        check(none.primary.isEmpty && none.secondary.isEmpty,
              "no toggle means no direct-touch rects at all")
    }

    private static func testNotificationActions() {
        check(OPDLockScreenNotificationAction.onLocked(alreadyActive: false) == .enter,
              "first lock notification enters the lock space")
        check(OPDLockScreenNotificationAction.onLocked(alreadyActive: true) == .alreadyActive,
              "repeated lock notification must not collapse the expanded keyboard")
        check(OPDLockScreenNotificationAction.onUnlocked(alreadyActive: true) == .leave,
              "unlock leaves the lock space")
        check(OPDLockScreenNotificationAction.onUnlocked(alreadyActive: false) == .alreadyActive,
              "unlock without an active lock space is a no-op")
    }

    private static func testHostReconcile() {
        // A wake without a lock must never keep the desktop keyboard hosted in the
        // private lock space: that silently swallows double-tap summoning.
        check(OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: true, screenIsLocked: false),
              "an on-console unlocked session must tear a stale lock-space host down")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: true, screenIsLocked: true),
              "a still-locked session keeps the lock-space host")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: true, onConsole: false, screenIsLocked: false),
              "an off-console session must not be treated as unlocked desktop")
        check(!OPDLockScreenHostReconcile.shouldLeave(lockActive: false, onConsole: true, screenIsLocked: false),
              "desktop sessions without a lock host are untouched")
    }

    private static func testAttachVisibilityPolicy() {
        check(OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: true, attach: .attached),
              "attached lock keyboard may become visible")
        check(!OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: true, attach: .failed),
              "failed lock-space attach must never publish visible state")
        check(OPDLockScreenVisibilityPolicy.shouldCommitVisible(lockActive: false, attach: .failed),
              "desktop path is unaffected by the lock-space attach result")
    }

    private static func testLoginWindowAutoPopupPolicy() {
        // Root login-window host: no focus, SecureEventInput or double-tap auto-summon.
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: true),
              "root login-window session must never auto-summon the keyboard")
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: false, isLoginWindowSession: true),
              "root login-window session stays off even if configured off")
        check(OPDLockScreenAutoPopupPolicy.effective(configured: true, isLoginWindowSession: false),
              "logged-in session keeps the user's auto-popup preference")
        check(!OPDLockScreenAutoPopupPolicy.effective(configured: false, isLoginWindowSession: false),
              "logged-in session keeps an explicit opt-out")
        check(!OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: true),
              "root session overrides must not be written to the user's defaults domain")
        check(OPDLockScreenAutoPopupPolicy.shouldPersist(isLoginWindowSession: false),
              "logged-in session persists its preferences normally")
    }
}
