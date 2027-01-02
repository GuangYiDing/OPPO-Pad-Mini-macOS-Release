// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif
#if canImport(ApplicationServices)
import ApplicationServices
#endif

private var failures = 0

private extension Result where Success == Void, Failure == Error {
    var isCancelled: Bool {
        if case .failure(is CancellationError) = self { return true }
        return false
    }

    var succeeded: Bool {
        if case .success = self { return true }
        return false
    }
}

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct SideDockCoreTest {
    static func main() async throws {
        testImport()
        testCameraCornerMask()
        testHardwareBarRotation()
        testHardwareBarSplitStatusLayout()
        testScenePress()
        testMediaRefresh()
        testFocusWithoutScenes()
        testConsoleNotification()
        testHardwareScreenPower()
        testNativeUnlockWatch()
        testCurtainLockHostPolicy()
        testSessionLockSnapshotProtection()
        testLockScreenModeAndLifecyclePolicy()
        testBurnInPixelShift()
        testRetiredFloatingPreferences()
        testLandscapeAndWifiHelpers()
        testMenuBarAutoHideStateMachine()
        testMouseEntryBounds()
        testMouseCapture()
        testPointerRelease()
        await testSerialLatestTaskGate()
        testDisplayTopology()
        testPresentedShortcuts()
        testCoveragePolicy()
        testDesktopPresentation()
        await testLegacyRetirementScheduling()
        testSystemMenus()
        testFreshBuiltInPins()
        testShortcutOrderAndIndicators()
        try testLegacyIdentity()
        try await testLegacyRetry()

        if failures > 0 {
            fputs("FAILED: SideDockCoreTest (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: SideDockCoreTest (all checks passed)")
    }

    private static func testCameraCornerMask() {
        // Mirror the physical bottom corners on the uncut side (panel_mask.py, bottom=True).
        for (x, y, transmission) in [(0, 0, 0), (35, 35, 7), (85, 7, 3), (7, 85, 4),
                                     (155, 0, 11), (0, 155, 14), (179, 0, 15), (180, 0, 16),
                                     (0, 169, 15), (0, 170, 16), (70, 18, 16)] {
            check(DuoCornerMask.transmission(x: Double(x), y: Double(y)) == transmission,
                  "panel transmission at \(x),\(y)")
        }
        for (short, long) in [(840, 1200), (672, 960), (640, 914)] {
            for rotation in [0, 90, 180, 270] {
                let landscape = rotation == 90 || rotation == 270
                let frame = CGRect(x: -100, y: 30, width: landscape ? long : short,
                                   height: landscape ? short : long)
                let mask = DuoCornerMask(frame: frame, rotation: rotation)
                let extent = mask.span * 1680 / CGFloat(short)
                check(extent >= 180 && extent < 183, "physical corner span is independent of HiDPI")
                let rects = mask.corners.map { mask.rect(for: $0) }
                check(rects.count == 2 && !rects[0].intersects(rects[1]), "two distinct corners")
                if short == 840 {
                    // At 2x every backing pixel maps to one native sample.
                    for (corner, rect) in zip(mask.corners, rects) {
                        let pixels = mask.pixels(for: corner, side: 180)
                        let column = landscape ? 7 : 85
                        let row = landscape ? 85 : 7
                        let x = rect.minX == frame.minX ? column : 179 - column
                        let y = rect.maxY == frame.maxY ? row : 179 - row
                        check(pixels[y * 180 + x] == 0xcf000000, "mirrored bottom contour, 3/16 transmission")
                        check(pixels[90 * 180 + 90] == 0, "interior remains clear")
                    }
                }
                for rect in rects {
                    check(frame.contains(rect), "mask fits the built-in screen")
                    switch rotation {
                    case 0: check(rect.maxY == frame.maxY, "top")
                    case 90: check(rect.maxX == frame.maxX, "right")
                    case 180: check(rect.minY == frame.minY, "bottom")
                    default: check(rect.minX == frame.minX, "left")
                    }
                }
            }
        }
    }

    private static func testHardwareBarRotation() {
        // The panel-to-desktop edge must also work with small, high-DPI deltas.
        for (angle, x, y, dx, dy) in [(0, 40, 112, 0, 1), (90, 8, 40, -1, 0),
                                      (180, 40, 8, 0, -1), (270, 112, 40, 1, 0)] {
            var point = CGPoint(x: x, y: y)
            let size = DuoHardwareOrientation.logicalSize(panelW: 1680, barPx: 120, rotationDeg: angle)
            var exited = false
            for _ in 0..<24 {
                let next = DuoHardwareOrientation.movePointer(
                    point, delta: CGPoint(x: CGFloat(dx) * 0.5, y: CGFloat(dy) * 0.5),
                    width: size.width, height: size.height, rotationDeg: angle)
                point = next.position
                if next.exited { exited = true; break }
            }
            check(exited, "small steps return the pointer to the desktop at \(angle) degrees")
        }

        // Native panel is 3 x 2 here. Label the upright canvas in reading order.
        // Camera edges follow Opd2515DuoBarProto.h and the touch driver's axes.
        let pixels: [UInt32] = [1, 2, 3, 4, 5, 6]
        let cases: [(Int, Int, Int, [UInt32])] = [
            (0,   3, 2, [1, 2, 3, 4, 5, 6]),
            (90,  2, 3, [2, 4, 6, 1, 3, 5]),
            (270, 2, 3, [5, 3, 1, 6, 4, 2]),
            (180, 3, 2, [6, 5, 4, 3, 2, 1])
        ]
        for (deg, width, height, expected) in cases {
            let size = DuoHardwareOrientation.logicalSize(panelW: 3, barPx: 2, rotationDeg: deg)
            check(size == (width, height), "upright canvas at \(deg)°")
            var panel = [UInt32](repeating: 0, count: pixels.count)
            pixels.withUnsafeBufferPointer { src in
                panel.withUnsafeMutableBufferPointer { dst in
                    DuoHardwareOrientation.blitLogicalToPhysical(
                        src: src.baseAddress!, dst: dst.baseAddress!, panelW: 3, barPx: 2, rotationDeg: deg)
                }
            }
            check(panel == expected, "component reading order at \(deg)°")
            for (index, label) in expected.enumerated() {
                let hit = DuoHardwareOrientation.physicalToLogical(
                    px: index % 3, py: index / 3, panelW: 3, barPx: 2, rotationDeg: deg)
                let offset = Int(label) - 1
                check(hit == CGPoint(x: offset % width, y: offset / width), "tap \(label) at \(deg)°")
            }
        }

        var press = DuoBarTouchPress()
        check(press.update(id: 7, hit: .statusWifi), "Wi-Fi press before rotation")
        press.cancelForLayoutChange(contactDown: true)
        check(press.action == nil, "remove the old highlight on rotation")
        check(!press.update(id: 7, hit: .shortcut(.keyboard)), "held finger cannot select the new button")
        check(press.lift() == nil, "lifting across a rotation performs no action")
        check(press.update(id: 7, hit: .statusBattery), "finger ID can be reused after lifting")
        check(press.lift() == .statusBattery, "new tap fires in the rotated layout")
        press.cancelForLayoutChange(contactDown: false)
        check(press.update(id: 8, hit: .statusClock), "rotating without a contact accepts the first tap")
        check(press.update(id: 9, hit: .statusWifi) && press.action == nil, "a replacement finger clears the old press")
        check(!press.update(id: 8, hit: .statusClock) && press.lift() == nil, "a changed ID requires a full lift")
        check(press.update(id: 8, hit: .statusClock), "a fresh touch after replacement is accepted")
        check(press.update(id: 8, hit: .statusWifi) && press.lift() == .statusWifi,
              "sliding to another button within one orientation still works")
    }

    private static func testScenePress() {
        var hold = DuoBarTouchPress()
        for (key, held) in [(DuoDesktopButton.keyboard, DuoDesktopButton.modifiers), (.escape, .showDesktop)] {
            _ = hold.update(id: 1, hit: .shortcut(key), now: 1)
            check(hold.lift(allowHold: true, now: 1.49) == .shortcut(key), "tap fires only primary action")
            _ = hold.update(id: 1, hit: .shortcut(key), now: 2)
            check(hold.lift(allowHold: true, now: 2.5) == .shortcut(held) && hold.lift() == nil, "hold fires once")
            _ = hold.update(id: 1, hit: .shortcut(key), now: 4)
            check(hold.lift(allowHold: false, now: 5) == .shortcut(key), "no secondary action on lock screen")
        }
        let old = DuoHardwareBarAction.scene(index: 0, revision: 4)
        let next = DuoHardwareBarAction.scene(index: 0, revision: 5)
        var press = DuoBarTouchPress()
        check(press.update(id: 5, hit: old), "scene press begins")
        check(press.update(id: 5, hit: next) && press.lift() == nil, "a held finger cannot pick a new revision")
        check(press.update(id: 6, hit: old), "second scene press begins")
        check(press.update(id: 6, hit: .scene(index: 1, revision: 4)) && press.lift() == nil,
              "a drag cannot substitute another scene command")
        check(press.update(id: 6, hit: .shortcut(.keyboard)), "fixed press begins")
        press.cancelForLayoutChange(contactDown: true)
        check(!press.update(id: 6, hit: next) && press.lift() == nil, "focus change cancels all old touches")
        check(press.update(id: 6, hit: next) && press.lift() == next, "fresh contact takes new revision")
        check(press.update(id: 6, hit: next), "one finger presses a scene button")
        check(press.update(id: 6, hit: next, contactCount: 2) && press.action == nil,
              "a second finger cancels the command even when the first contact is unchanged")
        check(!press.update(id: 6, hit: next) && press.lift() == nil, "the remaining finger cannot fire the command")
        check(!press.update(id: 8, hit: next, contactCount: 2) && !press.update(id: 9, hit: next),
              "a two-finger landing cannot turn into a single tap")
        check(press.lift() == nil && press.update(id: 9, hit: next) && press.lift() == next,
              "a new tap works after both fingers lift")
        check(press.update(id: 7, hit: .shortcut(.more), revision: 6) && press.lift(revision: 7) == nil,
              "a focus change without scene keys still cancels a held fixed action")
        check(press.update(id: 7, hit: .statusWifi, revision: 7) && press.lift(revision: 7) == .statusWifi,
              "a new status tap remains available at the same focus revision")
        testHoldElapsed()
    }

    private static func testMediaRefresh() {
        var focus = DuoFocusState<Int>()
        _ = focus.update(81)
        let openedAt = focus.revision
        var input = DuoSideDockLifecycleInput(desktopRunning: true, hardwareConnected: true)
        func presentation(ready: Bool) -> DuoDesktopPresentation {
            DuoDesktopPresentation(plan: DuoSideDockLifecyclePolicy.evaluate(input), layoutReady: ready,
                                   serviceEnabled: true, serviceActive: true)
        }
        let playing = DuoBarScene(revision: 1, symbols: ["pause.fill"])
        let paused = DuoBarScene(revision: 2, symbols: ["play.fill"])
        check(playing.actions != paused.actions && !focus.update(81), "media changes actions at the same target")
        let pending = presentation(ready: false)
        check(!pending.visible && pending.keepsPanels && focus.revision == openedAt,
              "More and selected modifiers survive a media redraw awaiting its latch")
        check(presentation(ready: true).keepsPanels, "a latched media redraw also preserves panels")
        input.secureInputProtected = true
        check(!presentation(ready: false).keepsPanels, "secure input still dismisses the panels")
        input.secureInputProtected = false
        input.lastPresentFailed = true
        check(!presentation(ready: false).keepsPanels, "a failed redraw dismisses the panels")
        focus.invalidate()
        check(focus.revision != openedAt, "a different destination invalidates the previous panel")
    }

    private static func testFocusWithoutScenes() {
        var focus = DuoFocusState<Int>()
        var press = DuoBarTouchPress()
        let opened = focus.revision
        _ = press.update(id: 1, hit: .shortcut(.escape), revision: opened, now: 0)
        focus.invalidate()
        check(opened != focus.revision, "a focus notification invalidates More even between two empty AX reads")
        check(press.holdElapsed(allowHold: true, revision: focus.revision, now: 1) == nil &&
              press.lift(revision: focus.revision, allowHold: true, now: 1) == nil,
              "Esc cannot show the desktop or type after focus changes")

        check(focus.update(41), "first available AX target establishes a new destination")
        _ = press.update(id: 2, hit: .shortcut(.paste), revision: focus.revision)
        check(focus.update(42) && press.lift(revision: focus.revision) == nil,
              "a changed fallback AX read cancels a fixed press without a scene")
        _ = press.update(id: 3, hit: .shortcut(.paste), revision: focus.revision)
        check(!focus.update(42) && press.lift(revision: focus.revision) == .shortcut(.paste),
              "polling the same focus preserves a fresh press")
        _ = press.update(id: 4, hit: .statusWifi, revision: focus.revision)
        check(focus.update(nil) && press.lift(revision: focus.revision) == nil,
              "losing the AX destination invalidates an in-flight status press")

        _ = press.update(id: 5, hit: .shortcut(.escape), revision: focus.revision, now: 2)
        _ = press.update(id: 5, hit: .shortcut(.keyboard), revision: focus.revision, now: 2.4)
        check(press.holdElapsed(allowHold: true, revision: focus.revision, now: 2.6) == nil &&
              press.holdElapsed(allowHold: true, revision: focus.revision, now: 3) == .shortcut(.modifiers) &&
              press.lift(revision: focus.revision, allowHold: true, now: 3) == nil,
              "without scenes, sliding restarts the hold timer and fires the new key exactly once")

        // Pre-dispatch focus revalidation for target-dependent fixed shortcuts and More commands
        // when the app emits no AX focus notification and the 2s fallback poll has not fired yet.
        for targetButton in [DuoDesktopButton.paste, .cut, .backspace, .enter, .copy, .undo, .redo, .selectAll, .escape, .tab, .space] {
            check(targetButton.requiresFocusRevalidation, "\(targetButton) must require focus revalidation")
            var delayed = DuoFocusState<Int>()
            _ = delayed.update(101) // Field A
            let pressRev = delayed.revision
            var held = DuoBarTouchPress()
            _ = held.update(id: 10, hit: .shortcut(targetButton), revision: pressRev)
            // Focus moves from field A (101) to field B (102) without calling delayed.update(_:).
            let lifted = held.lift(revision: delayed.revision)
            check(lifted == .shortcut(targetButton), "cached revision alone does not catch silent focus change")
            let allowedChanged = delayed.validateDispatch(for: targetButton, expectedRevision: pressRev) { 102 }
            check(!allowedChanged && delayed.revision != pressRev && delayed.snapshot == nil,
                  "\(targetButton) must not dispatch when live focus silently moved to another field")

            // Simulate AX read failure (nil) during pre-dispatch revalidation.
            _ = delayed.update(101)
            let readFailRev = delayed.revision
            let allowedFailedRead = delayed.validateDispatch(for: targetButton, expectedRevision: readFailRev) { nil }
            check(!allowedFailedRead && delayed.revision != readFailRev && delayed.snapshot == nil,
                  "\(targetButton) must not dispatch when live AX focus read fails")

            // Unchanged live focus still dispatches cleanly.
            _ = delayed.update(101)
            let stableRev = delayed.revision
            let allowedStable = delayed.validateDispatch(for: targetButton, expectedRevision: stableRev) { 101 }
            check(allowedStable && delayed.revision == stableRev && delayed.snapshot == 101,
                  "\(targetButton) dispatches when live focus still matches captured field")

            // Unknown initial focus (nil snapshot) fails closed.
            var uninitialized = DuoFocusState<Int>()
            let initRev = uninitialized.revision
            check(!uninitialized.validateDispatch(for: targetButton, expectedRevision: initRev) { 101 },
                  "\(targetButton) fails closed when no initial focus snapshot was captured")
        }

        // System-level / non-target shortcuts do not require live AX focus revalidation.
        for systemButton in [DuoDesktopButton.spotlight, .missionControl, .showDesktop, .volumeUp, .playPause, .captureArea] {
            check(!systemButton.requiresFocusRevalidation, "\(systemButton) does not depend on text input target")
            var noFocus = DuoFocusState<Int>()
            var readCount = 0
            let allowed = noFocus.validateDispatch(for: systemButton, expectedRevision: noFocus.revision) {
                readCount += 1
                return nil
            }
            check(allowed && readCount == 0, "\(systemButton) dispatches without AX focus read")
        }
    }

    @MainActor
    private static func testConsoleNotification() {
        let center = NotificationCenter()
        let resign = Notification.Name("resign")
        let permission = OPDBarAuthorization()
        var requests = DuoBarRequestState()
        let previous = requests.generation
        requests.beginWrite()
        let observer = duoObserveConsoleSession(resign, in: center) {
            requests.changeSession()
            permission.cancel()
        }
        defer { center.removeObserver(observer) }
        center.post(name: resign, object: nil)
        check(permission.sendIfActive { 1 } < 0, "resign blocks an old user's send before returning")
        check(requests.finishWrite(started: previous), "a reply at notification return already has a stale generation")
    }

    private static func testHardwareScreenPower() {
        var state = DuoSideDockLifecycleInput(desktopRunning: true, hardwareConnected: true, hardwareScreenOff: true)
        func stopped() -> Bool {
            let plan = DuoSideDockLifecyclePolicy.evaluate(state)
            return plan.activeMode == nil && !plan.shouldPresentOverlay && !plan.wantsHardwareConnection
                && !plan.allowMouseEdgeBridge && !plan.allowDesktopIntegrations
        }
        check(stopped(), "a dark panel at startup keeps the desktop dock disconnected")
        state.hardwareScreenOff = false
        check(DuoSideDockLifecyclePolicy.evaluate(state).allowMouseEdgeBridge, "hardware-only wake resumes desktop")
        state.hardwareScreenOff = true
        check(stopped(), "hardware-only sleep releases the desktop, mouse and overlay")
        state.screensAsleep = true
        state.hardwareScreenOff = false
        check(stopped(), "panel wake cannot clear workspace sleep")
        state.hardwareScreenOff = true
        state.screensAsleep = false
        check(stopped(), "workspace wake cannot clear hardware sleep")
        state.hardwareScreenOff = false
        check(DuoSideDockLifecyclePolicy.evaluate(state).shouldPresentOverlay, "resume after both are awake")

        // Aqua native lock screen: willSleep -> screensDidSleep -> physical panel wake
        // without screensDidWake clears the lock-screen host suspension even while
        // the workspace screensAsleep latch is still true.
        var aquaLock = DuoSideDockLifecycleInput(
            desktopRunning: true,
            lockScreenHosted: true,
            lockScreenEnabled: true,
            lockScreenSuspended: true,
            lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false,
            hardwareConnected: true,
            screensAsleep: true,
            hardwareScreenOff: true
        )
        let sleepingLock = DuoSideDockLifecyclePolicy.evaluate(aquaLock)
        check(sleepingLock.activeMode == .lockScreen && sleepingLock.wantsHardwareConnection
              && !sleepingLock.shouldPresentOverlay && !sleepingLock.allowMouseEdgeBridge,
              "sleeping Aqua native lock stays armed without presenting overlay")

        // Physical panel wake edge clears lockScreenSuspended (via OPDLockHardwareBarSuspendState)
        // while screensDidWake has not arrived yet (screensAsleep remains true).
        aquaLock.hardwareScreenOff = false
        aquaLock.lockScreenSuspended = false
        let wokenLock = DuoSideDockLifecyclePolicy.evaluate(aquaLock)
        check(wokenLock.activeMode == .lockScreen && wokenLock.wantsHardwareConnection
              && wokenLock.shouldPresentOverlay && wokenLock.suppressesFloatingLockToggle
              && !wokenLock.allowMouseEdgeBridge && !wokenLock.allowDesktopIntegrations,
              "physical panel wake restores Aqua native lock hardware bar even if screensDidWake is missed")

        // Leaving lock screen back to desktop while screensAsleep is still true
        // strictly preserves desktop workspace-sleep protection.
        aquaLock.lockScreenHosted = false
        let desktopStillAsleep = DuoSideDockLifecyclePolicy.evaluate(aquaLock)
        check(desktopStillAsleep.activeMode == nil && !desktopStillAsleep.wantsHardwareConnection
              && !desktopStillAsleep.shouldPresentOverlay && !desktopStillAsleep.allowMouseEdgeBridge,
              "desktop mode strictly retains independent workspace sleep gate")
    }

    private static func testNativeUnlockWatch() {
        var watch = DuoNativeUnlockWatch()
        check(!watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: false), "desktop starts idle")
        // Lock notified and mounted between polls. The unlock notification had an inconclusive snapshot.
        check(watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: true),
              "verified unlock clears a host mounted entirely between polls")
        check(!watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: false),
              "cleanup stops after the keyboard has left lock space")
        check(!watch.shouldReconcile(onConsole: true, locked: true, nativeHosted: true),
              "a stale unlock while locked never tears down the keyboard")
        check(watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: true), "unlock edge detected")
        // The callback's second query failed, leaving the keyboard hosted despite the consumed edge.
        check(watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: true),
              "retry on the next verified sample after a failed recheck")
        check(!watch.shouldReconcile(onConsole: false, locked: false, nativeHosted: true),
              "an off-console sample never tears down a native host")
        check(!watch.shouldReconcile(onConsole: true, locked: true, nativeHosted: false)
              && watch.shouldReconcile(onConsole: true, locked: false, nativeHosted: false),
              "an ordinary falling edge still ends the lock cycle without a keyboard")
    }

    private static func testCurtainLockHostPolicy() {
        // Hot Curtain Lock maps onto the same hardware lock-screen hosting contract as the
        // native Aqua lock screen: while curtain-locked the Duo bar must host the lock screen
        // (keyboard-only, fail-closed), and it must release hosting on every unlock/dismiss path.
        let locked = DuoCurtainLockHostPolicy.sync(
            curtainLocked: true, hardwareScreenOff: false, keyboardButtonAvailable: true
        )
        check(locked.active && !locked.suspended && locked.showKeyboardButton && !locked.keyboardVisible,
              "curtain lock with screen on hosts lock screen with keyboard button")

        let lockedDark = DuoCurtainLockHostPolicy.sync(
            curtainLocked: true, hardwareScreenOff: true, keyboardButtonAvailable: true
        )
        check(lockedDark.active && lockedDark.suspended && lockedDark.showKeyboardButton,
              "curtain lock while hardware screen is off stays hosted but suspended")

        let lockedNoKbd = DuoCurtainLockHostPolicy.sync(
            curtainLocked: true, hardwareScreenOff: false, keyboardButtonAvailable: false
        )
        check(lockedNoKbd.active && lockedNoKbd.showKeyboardButton == false,
              "curtain lock without an available keyboard button suppresses the button, not the hosting")

        let unlocked = DuoCurtainLockHostPolicy.sync(
            curtainLocked: false, hardwareScreenOff: false, keyboardButtonAvailable: true
        )
        check(!unlocked.active && !unlocked.suspended && !unlocked.showKeyboardButton && !unlocked.keyboardVisible,
              "curtain unlock releases lock-screen hosting completely")

        let unlockedDark = DuoCurtainLockHostPolicy.sync(
            curtainLocked: false, hardwareScreenOff: true, keyboardButtonAvailable: true
        )
        check(!unlockedDark.active && !unlockedDark.suspended,
              "stale hardware screen-off must not suspend the desktop Duo bar after unlock")
    }

    private static func testSessionLockSnapshotProtection() {
        let unlocked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: false)
        let locked = OPDSessionLockSnapshot.valid(onConsole: true, screenIsLocked: true)
        let offConsoleUnlocked = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: false)
        let offConsoleLocked = OPDSessionLockSnapshot.valid(onConsole: false, screenIsLocked: true)

        // Aqua console session snapshot mapping.
        let evalUnlocked = DuoSessionLockEvaluation.evaluate(unlocked, isLoginWindowSession: false)
        check(evalUnlocked == DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: false),
              "unlocked on-console Aqua session allows desktop")

        let evalLocked = DuoSessionLockEvaluation.evaluate(locked, isLoginWindowSession: false)
        check(evalLocked == DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: true),
              "locked on-console Aqua session stays on-console for lock bar while blocking desktop")

        for offSnapshot in [offConsoleUnlocked, offConsoleLocked] {
            let evalOff = DuoSessionLockEvaluation.evaluate(offSnapshot, isLoginWindowSession: false)
            check(evalOff == DuoSessionLockEvaluation(onConsoleSession: false, desktopSessionProtected: true),
                  "off-console Aqua session drops hardware ownership and blocks desktop")
        }

        let evalUnknown = DuoSessionLockEvaluation.evaluate(.unknown, isLoginWindowSession: false)
        check(evalUnknown == DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: true),
              "unknown Aqua snapshot fails closed for desktop without breaking active lock bar")

        // Resigned workspace session always drops console ownership regardless of snapshot.
        for isLogin in [false, true] {
            for snap in [unlocked, locked, offConsoleUnlocked, .unknown] {
                let evalResigned = DuoSessionLockEvaluation.evaluate(
                    snap, consoleSessionActive: false, isLoginWindowSession: isLogin
                )
                check(evalResigned == DuoSessionLockEvaluation(onConsoleSession: false, desktopSessionProtected: true),
                      "resigned console session drops ownership (loginWindow=\(isLogin))")
            }
        }

        // Root LoginWindow has no Aqua CGSession lock state: keep existing LoginWindow semantics intact.
        for snap in [unlocked, locked, offConsoleUnlocked, .unknown] {
            let evalLogin = DuoSessionLockEvaluation.evaluate(snap, isLoginWindowSession: true)
            check(evalLogin == DuoSessionLockEvaluation(onConsoleSession: true, desktopSessionProtected: false),
                  "active LoginWindow stays on-console regardless of Aqua snapshot")
        }

        // End-to-end lifecycle policy check: locked and unknown Aqua snapshots MUST block
        // desktop mode & mouse edge bridge even if desktopRunning is still true and
        // IsSecureEventInputEnabled() is false, while still permitting .lockScreen hosting.
        for snap in [locked, .unknown] {
            let eval = DuoSessionLockEvaluation.evaluate(snap, isLoginWindowSession: false)
            let desktopPlan = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
                onConsoleSession: eval.onConsoleSession,
                desktopRunning: true,
                desktopEnabled: true,
                fullScreenEnabled: true,
                isFullScreen: false,
                secureInputProtected: eval.desktopSessionProtected,
                lockScreenHosted: false,
                lockScreenEnabled: true,
                isLoginWindowSession: false,
                hardwareConnected: true
            ))
            check(desktopPlan.activeMode == nil && !desktopPlan.shouldPresentOverlay
                  && !desktopPlan.allowMouseEdgeBridge && !desktopPlan.allowDesktopIntegrations,
                  "snapshot \(snap) must block desktop mode and mouse edge bridge")

            let lockPlan = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
                onConsoleSession: eval.onConsoleSession,
                desktopRunning: true,
                desktopEnabled: true,
                secureInputProtected: eval.desktopSessionProtected,
                lockScreenHosted: true,
                lockScreenEnabled: true,
                lockScreenSuspended: false,
                lockScreenShowKeyboardButton: true,
                isLoginWindowSession: false,
                hardwareConnected: true
            ))
            check(lockPlan.activeMode == .lockScreen && lockPlan.wantsHardwareConnection
                  && lockPlan.shouldPresentOverlay && lockPlan.suppressesFloatingLockToggle
                  && !lockPlan.allowMouseEdgeBridge && !lockPlan.allowDesktopIntegrations,
                  "snapshot \(snap) must still permit hosted lock-screen bar")
        }

        // Off-console snapshot drops hardware ownership even if lockScreenHosted is true.
        let offEval = DuoSessionLockEvaluation.evaluate(offConsoleLocked, isLoginWindowSession: false)
        let offPlan = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: offEval.onConsoleSession,
            desktopRunning: true,
            secureInputProtected: offEval.desktopSessionProtected,
            lockScreenHosted: true,
            lockScreenEnabled: true,
            hardwareConnected: true
        ))
        check(offPlan.activeMode == nil && !offPlan.wantsHardwareConnection
              && !offPlan.shouldPresentOverlay && !offPlan.suppressesFloatingLockToggle,
              "off-console snapshot drops hardware connection completely")

        // LoginWindow still never enters desktop mode even with desktopSessionProtected == false,
        // and still presents .lockScreen when hosted.
        let loginEval = DuoSessionLockEvaluation.evaluate(.unknown, isLoginWindowSession: true)
        let loginDesktop = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: loginEval.onConsoleSession,
            desktopRunning: true,
            secureInputProtected: loginEval.desktopSessionProtected,
            lockScreenHosted: false,
            isLoginWindowSession: true,
            hardwareConnected: true
        ))
        check(loginDesktop.activeMode == nil && !loginDesktop.wantsHardwareConnection && !loginDesktop.shouldPresentOverlay,
              "LoginWindow never enters desktop mode")
        let loginLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: loginEval.onConsoleSession,
            desktopRunning: false,
            secureInputProtected: loginEval.desktopSessionProtected,
            lockScreenHosted: true,
            lockScreenEnabled: true,
            lockScreenSuspended: false,
            lockScreenShowKeyboardButton: true,
            isLoginWindowSession: true,
            hardwareConnected: true
        ))
        check(loginLock.activeMode == .lockScreen && loginLock.shouldPresentOverlay
              && loginLock.suppressesFloatingLockToggle && !loginLock.allowMouseEdgeBridge,
              "LoginWindow lock-screen bar continues to work")
    }

    private static func testHoldElapsed() {
        // Hold-to-secondary fires while the finger is still down; the later lift must not fire again.
        for (key, held) in [(DuoDesktopButton.keyboard, DuoDesktopButton.modifiers), (.escape, .showDesktop)] {
            var hold = DuoBarTouchPress()
            _ = hold.update(id: 1, hit: .shortcut(key), now: 10)
            check(hold.holdElapsed(allowHold: true, now: 10.49) == nil, "hold has not elapsed before 0.5s")
            check(hold.holdElapsed(allowHold: true, now: 10.5) == .shortcut(held), "hold fires without lifting")
            check(hold.holdElapsed(allowHold: true, now: 11) == nil, "hold fires exactly once per contact")
            check(hold.lift(allowHold: true, now: 11) == nil, "lifting after the hold fired does not fire again")
            check(hold.lift() == nil, "a finished press stays finished")

            // The hold deadline lets the host arm a timer for the earliest possible fire.
            _ = hold.update(id: 1, hit: .shortcut(key), now: 20)
            if let deadline = hold.holdDeadline {
                check(deadline == 20.5, "hold deadline is 0.5s after the press")
                check(hold.holdElapsed(allowHold: true, now: deadline) == .shortcut(held), "deadline meets the hold threshold")
                check(hold.lift(allowHold: true) == nil, "lift stays quiet after deadline fire")
            } else {
                check(false, "hold deadline is exposed")
            }
            _ = hold.update(id: 1, hit: .shortcut(key), now: 30)
            check(hold.holdElapsed(allowHold: false, now: 31) == nil, "lock screen never fires the hold action")
            check(hold.lift(allowHold: false, now: 31) == .shortcut(key), "lock screen lift still fires the primary action")

            // Sliding to a hold-capable slot restarts the hold clock.
            _ = hold.update(id: 1, hit: .shortcut(.more), now: 40)
            check(hold.holdDeadline == nil, "buttons without a hold action expose no deadline")
            check(hold.holdElapsed(allowHold: true, now: 41) == nil, "buttons without a hold action never fire")
            _ = hold.update(id: 1, hit: .shortcut(key), now: 42)
            check(hold.holdDeadline == 42.5, "sliding back to a hold-capable button restarts the hold clock")
            check(hold.holdElapsed(allowHold: true, now: 42.49) == nil, "restarted hold waits the full interval")
            check(hold.holdElapsed(allowHold: true, now: 42.5) == .shortcut(held), "restarted hold fires at its own deadline")
            check(hold.lift(allowHold: true, now: 43) == nil, "lift stays quiet after the restarted hold fired")

            // Sliding off a hold-capable button clears the deadline.
            var slide = DuoBarTouchPress()
            _ = slide.update(id: 1, hit: .shortcut(key), now: 50)
            check(slide.holdDeadline == 50.5, "deadline tracks the newest slot")
            _ = slide.update(id: 1, hit: .shortcut(.more), now: 50.4)
            check(slide.holdDeadline == nil, "sliding to a plain button clears the deadline")
            check(slide.holdElapsed(allowHold: true, now: 51) == nil, "buttons without a hold action never fire")
            check(slide.lift(allowHold: true, now: 51) == .shortcut(.more), "slide-then-lift fires the newest primary action")

            // Layout changes cancel a pending hold.
            _ = slide.update(id: 1, hit: .shortcut(key), now: 60)
            slide.cancelForLayoutChange(contactDown: true)
            check(slide.holdElapsed(allowHold: true, now: 61) == nil, "a layout change cancels the pending hold")
            check(slide.lift(allowHold: true, now: 61) == nil, "a layout change keeps the lift quiet")
            _ = slide.update(id: 1, hit: .shortcut(key), now: 70)
            check(slide.holdElapsed(allowHold: true, now: 70.5) == .shortcut(held),
                  "a fresh press after the cancellation holds again")
        }

        // Scene presses and status taps never expose a hold deadline.
        let sceneAction = DuoHardwareBarAction.scene(index: 0, revision: 9)
        var scene = DuoBarTouchPress()
        _ = scene.update(id: 3, hit: sceneAction, now: 70)
        check(scene.holdElapsed(allowHold: true, now: 71) == nil, "scene presses never fire a hold action")
        check(scene.holdDeadline == nil, "scene presses expose no hold deadline")
        var status = DuoBarTouchPress()
        _ = status.update(id: 3, hit: .statusClock, now: 80)
        check(status.holdDeadline == nil, "status taps expose no hold deadline")
        var idle = DuoBarTouchPress()
        check(idle.holdDeadline == nil, "an idle press exposes no hold deadline")
        check(idle.holdElapsed(allowHold: true, now: 1) == nil, "an idle press never fires")
    }

    private static func testHardwareBarSplitStatusLayout() {
        let defaultButtons: [DuoDesktopButton] = [.keyboard, .touchMode, .layouts, .more]
        let scene = DuoBarScene(revision: 42, symbols: ["chevron.left", "chevron.right", "plus.square"])

        // Every indicator toggle combination x vertical/horizontal x bar breadths x button counts must keep
        // clock, Wi-Fi, battery, halos, and buttons cleanly separated and out of the camera keep-out.
        let canvases: [(CGFloat, CGFloat, Bool)] = [
            (120, 1680, true), (1680, 120, false),
            (80, 1680, true), (1680, 80, false)
        ]
        let buttonSets: [[DuoDesktopButton]] = [[.more], [.keyboard, .more], [.keyboard, .layouts, .more], defaultButtons]

        for (w, h, expectVertical) in canvases {
            let bounds = CGRect(x: 0, y: 0, width: w, height: h)
            let camKeepOut = expectVertical
                ? CGRect(x: 0, y: h * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, width: w,
                         height: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2)
                : CGRect(x: w * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, y: 0,
                         width: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2, height: h)

            for mask in 0..<8 {
                let indicators = OPDDockIndicators(clock: mask & 1 != 0, wifi: mask & 2 != 0, battery: mask & 4 != 0)
                for buttons in buttonSets {
                    let layout = DuoHardwareBarLayout(width: w, height: h, indicators: indicators, buttons: buttons, scene: scene)
                    check(layout.isVertical == expectVertical, "orientation classification")
                    check((layout.clock != nil) == indicators.clock, "clock slot visibility")
                    check((layout.wifi != nil) == indicators.wifi, "wifi slot visibility")
                    check((layout.battery != nil) == indicators.battery, "battery slot visibility")
                    check(layout.buttons.count == buttons.count + 3, "all buttons placed")
                    for (index, slot) in layout.buttons.enumerated() {
                        let coordinate = expectVertical ? slot.center.y : slot.center.x
                        if index < buttons.count {
                            check(coordinate < 840 && slot.action == .shortcut(buttons[index]), "pins and More precede camera")
                        } else {
                            check(coordinate > 840 && slot.action == .scene(index: index - buttons.count, revision: 42),
                                  "three scene keys follow camera with their presented revision")
                        }
                    }
                    check(layout.buttonHaloRadius * 2 <= min(w, h), "button halo fits inside bar breadth")

                    let rects = layout.statusSlots.map(\.hitRect) + layout.buttons.map(\.hitRect)
                    for r in rects {
                        check(r.width > 0 && r.height > 0, "positive hit rect")
                        check(bounds.contains(r), "hit rect \(r) stays within canvas \(bounds)")
                        check(r.intersection(camKeepOut).isEmpty, "hit rect \(r) avoids camera keep-out \(camKeepOut)")
                    }
                    for i in 0..<rects.count {
                        for j in (i + 1)..<rects.count {
                            check(rects[i].intersection(rects[j]).isEmpty,
                                  "targets \(i) and \(j) must not overlap: \(rects[i]) vs \(rects[j])")
                        }
                    }

                    // Status halos must stay inside bounds, avoid camera keep-out, fit inside their hitRect,
                    // and never overlap each other; clamped outer-edge pointer points (2 px from edge) must hit.
                    var haloRects: [CGRect] = []
                    for slot in layout.statusSlots {
                        let haloRect = CGRect(
                            x: slot.center.x - slot.haloSize.width * 0.5,
                            y: slot.center.y - slot.haloSize.height * 0.5,
                            width: slot.haloSize.width,
                            height: slot.haloSize.height
                        )
                        check(bounds.contains(haloRect), "status halo \(haloRect) fits inside canvas \(bounds)")
                        check(slot.hitRect.contains(haloRect), "status halo \(haloRect) fits inside hitRect \(slot.hitRect)")
                        check(!haloRect.intersects(camKeepOut), "status halo avoids camera keep-out")
                        haloRects.append(haloRect)

                        if expectVertical {
                            check(slot.hitRect.contains(CGPoint(x: 2, y: slot.center.y))
                                  && slot.hitRect.contains(CGPoint(x: w - 2, y: slot.center.y)),
                                  "vertical status slot \(slot.action) remains clickable at clamped outer edges")
                        } else {
                            check(slot.hitRect.contains(CGPoint(x: slot.center.x, y: 2))
                                  && slot.hitRect.contains(CGPoint(x: slot.center.x, y: h - 2)),
                                  "horizontal status slot \(slot.action) remains clickable at clamped outer edges")
                        }
                    }
                    for i in 0..<haloRects.count {
                        for j in (i + 1)..<haloRects.count {
                            check(!haloRects[i].intersects(haloRects[j]),
                                  "status halos must not overlap: \(haloRects[i]) vs \(haloRects[j])")
                        }
                    }
                    if let battery = layout.battery {
                        let iconW = 68 * layout.batteryScale
                        let iconH = 35 * layout.batteryScale
                        check(iconW <= battery.haloSize.width && iconH <= battery.haloSize.height,
                              "native battery icon and percentage \(iconW)x\(iconH) fits inside its halo \(battery.haloSize)")
                    }

                    // Core requirement: Wi-Fi and Battery occupy completely separate slots with visual clearance.
                    if let wifi = layout.wifi, let battery = layout.battery {
                        check(wifi.action == .statusWifi && battery.action == .statusBattery,
                              "distinct actions for Wi-Fi and Battery")
                        if expectVertical {
                            check(battery.center.y - wifi.center.y >= 74,
                                  "vertical bar keeps Wi-Fi and Battery well separated")
                            // Enlarged 38pt Wi-Fi icon (~38px tall) stays clearly above the battery pill top.
                            let wifiVisualBottom = wifi.center.y + 19 * layout.wifiScale
                            let batteryVisualTop = battery.center.y - 35 * 0.5 * layout.batteryScale
                            check(batteryVisualTop - wifiVisualBottom >= 24,
                                  "Wi-Fi icon never crowds the menu-bar battery")
                        } else {
                            check(battery.center.x - wifi.center.x >= 94,
                                  "horizontal bar keeps Wi-Fi and Battery well separated")
                            let wifiVisualRight = wifi.center.x + 25 * layout.wifiScale
                            let batteryVisualLeft = battery.hitRect.minX
                            check(batteryVisualLeft - wifiVisualRight >= 16,
                                  "horizontal Wi-Fi icon clears the battery slot")
                        }
                    }
                }
            }
        }

        for (w, h, vertical) in canvases {
            for upper in 0...3 {
                for lower in 0...2 {
                    let fixed = Array(defaultButtons.prefix(upper)) + [.more] + Array([DuoDesktopButton.escape, .tab].prefix(lower))
                    var first: [DuoButtonSlot]?
                    var firstRadius: CGFloat?
                    for count in 0...3 {
                        let changing = DuoBarScene(revision: 1, symbols: Array(scene.symbols.prefix(count)))
                        let bar = DuoHardwareBarLayout(width: w, height: h, indicators: OPDDockIndicators(), buttons: fixed, scene: changing)
                        let pins = bar.buttons.filter { if case .shortcut = $0.action { return true }; return false }
                        check(pins.count == fixed.count && (first == nil || first == pins), "fixed keys must stay put")
                        first = pins
                        check(firstRadius == nil || firstRadius == bar.buttonHaloRadius, "fixed keys must keep their size")
                        firstRadius = bar.buttonHaloRadius
                        // In portrait, three video buttons plus Esc and keyboard had disjoint
                        // hit targets but their circular backgrounds overlapped.
                        for slot in bar.buttons {
                            let span = vertical ? slot.hitRect.height : slot.hitRect.width
                            check(span >= 2 * bar.buttonHaloRadius + 8,
                                  "leave visible clearance around each pressed button in a \(span) px slot")
                        }
                        let rects = bar.statusSlots.map(\.hitRect) + bar.buttons.map(\.hitRect)
                        for (i, rect) in rects.enumerated() {
                            check(!rects.dropFirst(i + 1).contains { !$0.intersection(rect).isEmpty }, "separate touch targets")
                            let range = vertical ? (rect.minY, rect.maxY) : (rect.minX, rect.maxX)
                            check(range.1 <= 758 || range.0 >= 922, "leave camera clear")
                        }
                        if lower > 0 && count > 0 {
                            let lastScene = bar.buttons[upper + count].hitRect
                            let firstLower = bar.buttons[upper + count + 1].hitRect
                            let gap = vertical ? firstLower.minY - lastScene.maxY : firstLower.minX - lastScene.maxX
                            check(gap >= (vertical ? 64 : 40), "separate scene controls from fixed shortcuts")
                        }
                    }
                }
            }
        }

        // Disabling Wi-Fi collapses its space cleanly without leaving a gap for Battery.
        let bothV = DuoHardwareBarLayout(width: 120, height: 1680,
                                         indicators: OPDDockIndicators(clock: true, wifi: true, battery: true),
                                         buttons: defaultButtons, scene: scene)
        let noWifiV = DuoHardwareBarLayout(width: 120, height: 1680,
                                           indicators: OPDDockIndicators(clock: true, wifi: false, battery: true),
                                           buttons: defaultButtons, scene: scene)
        check((bothV.battery?.center.y ?? 0) > (noWifiV.battery?.center.y ?? 0),
              "battery shifts up cleanly when Wi-Fi is hidden")
        let upperDefaultButtons = bothV.buttons.filter { $0.center.y < 840 }.count
        check(upperDefaultButtons == 4 && bothV.buttons.count - upperDefaultButtons == 3,
              "desktop with all indicators uses four above the camera and three below")
        check(bothV.buttons[0].hitRect.minY - bothV.battery!.hitRect.maxY >= 60 && bothV.clock!.center.y < 120,
              "each group uses its own available height")
        let protected = DuoHardwareBarLayout(width: 120, height: 1680, indicators: OPDDockIndicators(),
                                            buttons: [.more], scene: DuoBarScene(revision: 43, symbols: []))
        check(protected.buttons.map(\.action) == [.shortcut(.more)] && protected.buttons[0].center.y < 840,
              "an unavailable scene cannot move More to the other side")

        // Horizontal bar: hiding battery shifts Wi-Fi right; hiding Wi-Fi widens button region cleanly.
        let bothH = DuoHardwareBarLayout(width: 1680, height: 120,
                                         indicators: OPDDockIndicators(clock: true, wifi: true, battery: true),
                                         buttons: defaultButtons, scene: scene)
        let noBatH = DuoHardwareBarLayout(width: 1680, height: 120,
                                          indicators: OPDDockIndicators(clock: true, wifi: true, battery: false),
                                          buttons: defaultButtons, scene: scene)
        let noWifiH = DuoHardwareBarLayout(width: 1680, height: 120,
                                           indicators: OPDDockIndicators(clock: true, wifi: false, battery: true),
                                           buttons: defaultButtons, scene: scene)
        check((noBatH.wifi?.center.x ?? 0) > (bothH.wifi?.center.x ?? 0),
              "horizontal Wi-Fi shifts right when battery is hidden")
        check((noWifiH.buttons.last?.hitRect.maxX ?? 0) > (bothH.buttons.last?.hitRect.maxX ?? 0),
              "horizontal right button area expands when Wi-Fi is hidden")
        check(bothH.buttons.prefix(4).allSatisfy { $0.hitRect.maxX <= 758 }
              && bothH.buttons.suffix(3).allSatisfy { $0.hitRect.minX >= 922 }, "horizontal groups keep their sides")

        for pct in [-1, 3, 20, 50, 74, 100, 150] {
            let spec = DuoBatteryIndicatorSpec(batteryPct: pct, batteryKnown: true, isCharging: false)
            check(spec.symbolName == "battery.100percent", "solid symbol for dark digits")
            check(spec.labelText == "\(min(100, max(0, pct)))", "exact charge label")
            check(spec.showsProportionalFill && spec.fraction == CGFloat(min(100, max(0, pct))) / 100,
                  "discharging fill tracks the level too")
        }
        let charging = DuoBatteryIndicatorSpec(batteryPct: 54, batteryKnown: true, isCharging: true)
        check(charging.tone == .charging && charging.labelText == "54", "charging symbol")
        for pct in [0, 7, 77, 100] {
            let spec = DuoBatteryIndicatorSpec(batteryPct: pct, batteryKnown: true, isCharging: true)
            check(spec.fraction == CGFloat(pct) / 100 && spec.labelText == String(pct),
                  "charging fill and inline digits use the same level")
            check(spec.showsProportionalFill, "charging keeps the proportional fill")
        }
        check(DuoBatteryIndicatorSpec(batteryPct: 8, batteryKnown: true, isCharging: false).tone == .critical,
              "critical battery remains visible")
        let unknown = DuoBatteryIndicatorSpec(batteryPct: 40, batteryKnown: false, isCharging: false)
        check(!unknown.showsProportionalFill && unknown.fraction == 0,
              "unknown battery keeps the flat placeholder")

        // Wi-Fi visual spec maps 0..4 bars and out-of-range inputs cleanly.
        let offWifi = DuoWifiIndicatorSpec(signalBars: 0)
        check(offWifi.symbolName == "wifi.slash" && offWifi.variableValue == nil && offWifi.alphaScale < 0.5,
              "disconnected Wi-Fi uses dimmed wifi.slash")
        check(DuoWifiIndicatorSpec(signalBars: -3) == offWifi, "negative signal bars clamp to disconnected")
        let bar1 = DuoWifiIndicatorSpec(signalBars: 1)
        let bar2 = DuoWifiIndicatorSpec(signalBars: 2)
        let bar3 = DuoWifiIndicatorSpec(signalBars: 3)
        let bar4 = DuoWifiIndicatorSpec(signalBars: 4)
        check(bar1.symbolName == "wifi" && (bar1.variableValue ?? 0) < (bar2.variableValue ?? 0)
              && (bar2.variableValue ?? 0) < (bar3.variableValue ?? 0)
              && bar3.variableValue == bar4.variableValue && bar4.variableValue == 1.0,
              "connected Wi-Fi variable values increase monotonically up to full strength")
        check(DuoWifiIndicatorSpec(signalBars: 99) == bar4, "signal bars above 4 clamp to full strength")
    }

    private static func testLockScreenModeAndLifecyclePolicy() {
        let desktopBtns: [DuoDesktopButton] = [
            .keyboard, .touchMode, .layouts, .controlCenter,
            .more, .settings
        ]
        check(DuoHardwareBarModePolicy.buttons(mode: .desktop, desktopButtons: desktopBtns, showLockKeyboardButton: false) == desktopBtns,
              "desktop mode preserves full configured shortcut list")
        check(DuoHardwareBarModePolicy.buttons(mode: .lockScreen, desktopButtons: desktopBtns, showLockKeyboardButton: true) == [.keyboard],
              "lock screen mode strictly restricts buttons to .keyboard only")
        check(DuoHardwareBarModePolicy.buttons(mode: .lockScreen, desktopButtons: desktopBtns, showLockKeyboardButton: false).isEmpty,
              "lock screen mode emits zero buttons when keyboard button is suppressed")
        check(DuoHardwareBarModePolicy.statusSlotsInteractive(mode: .desktop)
              && !DuoHardwareBarModePolicy.statusSlotsInteractive(mode: .lockScreen),
              "status indicators are interactive only on desktop, never on lock screen")

        // Security allow-list on lock screen: ONLY .shortcut(.keyboard) is permitted.
        let allActions: [DuoHardwareBarAction] = [
            .shortcut(.keyboard),
            .shortcut(.touchMode),
            .shortcut(.layouts),
            .shortcut(.controlCenter),
            .shortcut(.settings),
            .shortcut(.more),
            .scene(index: 0, revision: 123),
            .statusClock,
            .statusWifi,
            .statusBattery
        ]
        for action in allActions {
            check(DuoHardwareBarModePolicy.isActionAllowed(action, mode: .desktop),
                  "desktop mode permits \(action)")
            let expectedLock = (action == .shortcut(.keyboard))
            check(DuoHardwareBarModePolicy.isActionAllowed(action, mode: .lockScreen) == expectedLock,
                  "lock screen action allow-list for \(action)")
        }

        check(DuoHardwareBarModePolicy.allowsMouseEdgeBridge(mode: .desktop, isLoginWindowSession: false),
              "desktop Aqua session allows mouse edge bridge")
        check(!DuoHardwareBarModePolicy.allowsMouseEdgeBridge(mode: .lockScreen, isLoginWindowSession: false),
              "Aqua lock screen forbids mouse edge bridge")
        check(!DuoHardwareBarModePolicy.allowsMouseEdgeBridge(mode: .lockScreen, isLoginWindowSession: true),
              "root LoginWindow lock screen forbids mouse edge bridge")
        check(!DuoHardwareBarModePolicy.allowsMouseEdgeBridge(mode: .desktop, isLoginWindowSession: true),
              "root LoginWindow never allows desktop mouse edge bridge")

        // A saved full-panel choice must release the strip even before the next boot.
        for (fullScreen, locked, login) in [(false, false, false), (true, false, false),
                                             (false, true, false), (false, true, true)] {
            let off = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
                barEnabled: false, desktopRunning: true, isFullScreen: fullScreen,
                lockScreenHosted: locked, isLoginWindowSession: login, hardwareConnected: true
            ))
            check(off.activeMode == nil && !off.wantsHardwareConnection && !off.shouldPresentOverlay
                  && !off.suppressesFloatingLockToggle && !off.allowMouseEdgeBridge && !off.allowDesktopIntegrations,
                  "master switch releases input, menu bar and lock-screen keyboard")
        }

        // Lifecycle state machine: Aqua lock screen active + hardware connected -> present & suppress floating toggle.
        let aquaLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, desktopEnabled: true, fullScreenEnabled: true, isFullScreen: false,
            secureInputProtected: true, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(aquaLock.activeMode == .lockScreen && aquaLock.wantsHardwareConnection
              && aquaLock.shouldPresentOverlay && aquaLock.suppressesFloatingLockToggle
              && !aquaLock.allowMouseEdgeBridge && !aquaLock.allowDesktopIntegrations,
              "active Aqua lock screen presents lock bar, suppresses floating toggle, and disables desktop hooks")

        // Lock-screen precedence race: desktopRunning still true while lockScreenHosted flipped true -> fail-closed to lockScreen.
        let raceLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: true, desktopEnabled: true, fullScreenEnabled: true, isFullScreen: false,
            secureInputProtected: false, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(raceLock.activeMode == .lockScreen && !raceLock.allowMouseEdgeBridge && !raceLock.allowDesktopIntegrations,
              "lockScreenHosted always overrides desktopRunning (fail-closed)")

        // Hardware screen-off while locked: stop rendering/polling, keep toggle suppressed so wake never flashes it.
        let suspendedLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: true, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(suspendedLock.activeMode == .lockScreen && suspendedLock.wantsHardwareConnection
              && !suspendedLock.shouldPresentOverlay && suspendedLock.suppressesFloatingLockToggle,
              "screen-off lock suspends overlay while staying armed and keeping legacy floating toggle suppressed")

        // Fallback when hardware Duo bar is absent (duo-bar-px == 0) or disabled in Settings.
        let noHardware = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: false
        ))
        check(noHardware.wantsHardwareConnection && !noHardware.shouldPresentOverlay && !noHardware.suppressesFloatingLockToggle,
              "missing hardware Duo bar falls back cleanly to legacy floating lock toggle")

        let disabledLockBar = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, lockScreenHosted: true, lockScreenEnabled: false,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(disabledLockBar.activeMode == nil && !disabledLockBar.wantsHardwareConnection
              && !disabledLockBar.shouldPresentOverlay && !disabledLockBar.suppressesFloatingLockToggle,
              "disabling lock-screen Duo bar disconnects and falls back to legacy floating lock toggle")

        // External keyboard connected on lock screen: bar still shows read-only status indicators without keyboard button.
        let extKbdLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: false,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(extKbdLock.activeMode == .lockScreen && extKbdLock.shouldPresentOverlay
              && !extKbdLock.suppressesFloatingLockToggle,
              "external keyboard hides lock keyboard button while keeping read-only status bar active")

        // Cold-boot root LoginWindow: lock bar active when hosted, completely inactive otherwise.
        let loginWinLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: false, lockScreenHosted: true, lockScreenEnabled: true,
            lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: true, hardwareConnected: true
        ))
        check(loginWinLock.activeMode == .lockScreen && loginWinLock.shouldPresentOverlay
              && loginWinLock.suppressesFloatingLockToggle && !loginWinLock.allowMouseEdgeBridge,
              "root LoginWindow native lock space presents lock bar and suppresses floating toggle")

        let loginWinDesktopBlocked = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: true, lockScreenHosted: false, lockScreenEnabled: true,
            isLoginWindowSession: true, hardwareConnected: true
        ))
        check(loginWinDesktopBlocked.activeMode == nil && !loginWinDesktopBlocked.wantsHardwareConnection
              && !loginWinDesktopBlocked.shouldPresentOverlay,
              "root LoginWindow never enters desktop Duo bar mode")

        // Desktop secure input (e.g. Safari password box) hides overlay without activating lock mode.
        let desktopSecure = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: true, desktopEnabled: true, fullScreenEnabled: true, isFullScreen: false,
            secureInputProtected: true, lockScreenHosted: false, lockScreenEnabled: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(desktopSecure.activeMode == nil && desktopSecure.wantsHardwareConnection
              && !desktopSecure.shouldPresentOverlay && !desktopSecure.suppressesFloatingLockToggle
              && !desktopSecure.allowDesktopIntegrations,
              "desktop secure input hides overlay without entering lock-screen mode")

        // Normal unlocked desktop restores full desktop mode + mouse bridge + integrations.
        let desktopLive = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            desktopRunning: true, desktopEnabled: true, fullScreenEnabled: true, isFullScreen: false,
            secureInputProtected: false, lockScreenHosted: false, lockScreenEnabled: true,
            isLoginWindowSession: false, hardwareConnected: true
        ))
        check(desktopLive.activeMode == .desktop && desktopLive.shouldPresentOverlay
              && desktopLive.allowMouseEdgeBridge && desktopLive.allowDesktopIntegrations
              && !desktopLive.suppressesFloatingLockToggle,
              "unlocked desktop enables full Duo bar, mouse bridge, and desktop integrations")

        // Present failure rollback (e.g. DPU not ready / CB3 fault): MUST NOT suppress legacy
        // floating lock toggle (prevents double lockout) and MUST disable desktop integrations/mouse bridge.
        let lockPresentFail = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: true, desktopRunning: false, lockScreenHosted: true,
            lockScreenEnabled: true, lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: false, hardwareConnected: true, lastPresentFailed: true
        ))
        check(!lockPresentFail.suppressesFloatingLockToggle && !lockPresentFail.allowMouseEdgeBridge,
              "present() failure on lock screen MUST fall back to legacy floating lock toggle")

        let loginWinPresentFail = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: true, desktopRunning: false, lockScreenHosted: true,
            lockScreenEnabled: true, lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
            isLoginWindowSession: true, hardwareConnected: true, lastPresentFailed: true
        ))
        check(!loginWinPresentFail.suppressesFloatingLockToggle,
              "present() failure on root LoginWindow MUST fall back to legacy floating lock toggle")

        let desktopPresentFail = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: true, desktopRunning: true, desktopEnabled: true,
            isLoginWindowSession: false, hardwareConnected: true, lastPresentFailed: true
        ))
        check(!desktopPresentFail.allowMouseEdgeBridge && !desktopPresentFail.allowDesktopIntegrations,
              "present() failure on desktop MUST NOT enable mouse bridge or hide top menu bar")

        let desktopPresentRecovered = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: true, desktopRunning: true, desktopEnabled: true,
            isLoginWindowSession: false, hardwareConnected: true, lastPresentFailed: false
        ))
        check(desktopPresentRecovered.allowMouseEdgeBridge && desktopPresentRecovered.allowDesktopIntegrations,
              "recovering from desktop present() failure MUST re-enable mouse bridge and desktop integrations")

        // Off-console sessions (Fast User Switching or LoginWindow handing off to Aqua) MUST
        // immediately drop hardware ownership so they never overwrite shared pixelBuf or steal touch.
        for isLogin in [false, true] {
            let offConsoleLock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
                onConsoleSession: false, desktopRunning: false, lockScreenHosted: true,
                lockScreenEnabled: true, lockScreenSuspended: false, lockScreenShowKeyboardButton: true,
                isLoginWindowSession: isLogin, hardwareConnected: true
            ))
            check(offConsoleLock.activeMode == nil && !offConsoleLock.wantsHardwareConnection
                  && !offConsoleLock.shouldPresentOverlay && !offConsoleLock.suppressesFloatingLockToggle
                  && !offConsoleLock.allowMouseEdgeBridge && !offConsoleLock.allowDesktopIntegrations,
                  "off-console lock session (loginWindow=\(isLogin)) MUST drop hardware connection immediately")
        }
        let offConsoleDesktop = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
            onConsoleSession: false, desktopRunning: true, desktopEnabled: true,
            lockScreenHosted: false, isLoginWindowSession: false, hardwareConnected: true
        ))
        check(offConsoleDesktop.activeMode == nil && !offConsoleDesktop.wantsHardwareConnection
              && !offConsoleDesktop.shouldPresentOverlay,
              "off-console desktop session MUST drop hardware connection immediately")

        // Lock-screen layout with single .keyboard button sits below camera on vertical bar and clears camera across shifts.
        for (w, h, vertical) in [(CGFloat(120), CGFloat(1680), true), (CGFloat(1680), CGFloat(120), false)] {
            let bounds = CGRect(x: 0, y: 0, width: w, height: h)
            let camKeepOut = vertical
                ? CGRect(x: 0, y: h * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, width: w,
                         height: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2)
                : CGRect(x: w * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, y: 0,
                         width: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2, height: h)
            for shift in [CGPoint.zero, CGPoint(x: -50, y: -50), CGPoint(x: 50, y: 50)] {
                let layout = DuoHardwareBarLayout(
                    width: w, height: h,
                    indicators: OPDDockIndicators(clock: true, wifi: true, battery: true),
                    buttons: DuoHardwareBarModePolicy.buttons(mode: .lockScreen, desktopButtons: desktopBtns, showLockKeyboardButton: true),
                    pixelShift: shift
                )
                check(layout.buttons.count == 1 && layout.buttons[0].action == .shortcut(.keyboard),
                      "lock-screen layout contains exactly one .keyboard slot")
                let kb = layout.buttons[0]
                check(bounds.contains(kb.hitRect) && kb.hitRect.intersection(camKeepOut).isEmpty,
                      "lock-screen .keyboard slot stays in bounds and avoids camera keep-out")
                if vertical {
                    check(kb.center.y > h * 0.5 + DuoHardwareBarLayout.cameraKeepOutHalfPx,
                          "vertical lock-screen .keyboard button sits cleanly below the front camera")
                }
            }
        }
    }

    private static func testBurnInPixelShift() {
        // Starts centered at (0, 0) on minute 0, steps smoothly by <= 1 px/min, and covers every
        // 2D lattice point in [-6..+6] x [-8..+8] (221 distinct offsets) across its 825-minute cycle.
        let startV = DuoBurnInShift.offset(step: 0, width: 120, height: 1680)
        let startH = DuoBurnInShift.offset(step: 0, width: 1680, height: 120)
        check(startV == .zero && startH == .zero, "burn-in pixel shift starts centered at (0, 0)")

        var visitedV = Set<String>()
        var prev = startV
        for minute in 0..<825 {
            let cur = DuoBurnInShift.offset(step: minute, width: 120, height: 1680)
            check(abs(cur.x) <= CGFloat(DuoBurnInShift.maxCrossPx)
                  && abs(cur.y) <= CGFloat(DuoBurnInShift.maxAlongPx),
                  "offset \(cur) stays within configured amplitude")
            if minute > 0 {
                check(abs(cur.x - prev.x) <= 1 && abs(cur.y - prev.y) <= 1,
                      "step \(minute - 1)->\(minute) must move by at most 1 px: \(prev) -> \(cur)")
            }
            visitedV.insert("\(Int(cur.x)),\(Int(cur.y))")
            prev = cur
        }
        check(visitedV.count == (2 * DuoBurnInShift.maxCrossPx + 1) * (2 * DuoBurnInShift.maxAlongPx + 1),
              "coprime triangle waves visit all 221 lattice points, got \(visitedV.count)")
        check(DuoBurnInShift.offset(step: 825, width: 120, height: 1680) == startV,
              "825-minute period wraps back to center smoothly")

        // Verify horizontal axis mapping (x = along, y = cross) and extreme Int step bounds (no overflow).
        let step1V = DuoBurnInShift.offset(step: 1, width: 120, height: 1680)
        let step1H = DuoBurnInShift.offset(step: 1, width: 1680, height: 120)
        check(step1H.x == step1V.y && step1H.y == step1V.x,
              "horizontal burn-in shift swaps long/cross axes symmetrically")
        for edgeStep in [-1, -25, -825, Int.min, Int.max] {
            let wx = DuoBurnInShift.wave(step: edgeStep, amplitude: DuoBurnInShift.maxCrossPx)
            let wy = DuoBurnInShift.wave(step: edgeStep, amplitude: DuoBurnInShift.maxAlongPx)
            check(abs(wx) <= DuoBurnInShift.maxCrossPx && abs(wy) <= DuoBurnInShift.maxAlongPx,
                  "wave(\(edgeStep)) stays in bounds without overflow")
        }

        // Verify extreme corner offsets across 120 px and 80 px vertical/horizontal bars never clip,
        // overlap, or invade the camera keep-out zone, cover both all-on and all-off indicators,
        // clamp oversized shifts accurately, and keep outer-edge 2 px pointer hits alive.
        let defaultButtons: [DuoDesktopButton] = [.keyboard, .touchMode, .layouts, .more]
        let scene = DuoBarScene(revision: 42, symbols: ["chevron.left", "chevron.right", "plus.square"])
        let extremes: [CGPoint] = [
            CGPoint(x: -50, y: -50), CGPoint(x: 50, y: -50),
            CGPoint(x: -50, y: 50), CGPoint(x: 50, y: 50)
        ]
        let canvases: [(CGFloat, CGFloat, Bool)] = [
            (120, 1680, true), (1680, 120, false),
            (80, 1680, true), (1680, 80, false)
        ]
        let indicatorSets: [OPDDockIndicators] = [
            OPDDockIndicators(clock: true, wifi: true, battery: true),
            OPDDockIndicators(clock: false, wifi: false, battery: false)
        ]
        for (w, h, vertical) in canvases {
            let bounds = CGRect(x: 0, y: 0, width: w, height: h)
            let camKeepOut = vertical
                ? CGRect(x: 0, y: h * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, width: w,
                         height: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2)
                : CGRect(x: w * 0.5 - DuoHardwareBarLayout.cameraKeepOutHalfPx, y: 0,
                         width: DuoHardwareBarLayout.cameraKeepOutHalfPx * 2, height: h)
            let expCross = CGFloat(DuoBurnInShift.safeCrossAmplitude(forBreadth: min(w, h)))
            let expAlong = CGFloat(DuoBurnInShift.safeAlongAmplitude(forLength: max(w, h)))
            for indicators in indicatorSets {
                for rawShift in extremes {
                    for buttons in [defaultButtons, [.more], [.touchMode, .layouts, .controlCenter, .more, .escape, .keyboard]] {
                        let layout = DuoHardwareBarLayout(width: w, height: h, indicators: indicators,
                                                          buttons: buttons, scene: scene, pixelShift: rawShift)
                        check(abs(vertical ? layout.appliedShift.x : layout.appliedShift.y) == expCross
                              && abs(vertical ? layout.appliedShift.y : layout.appliedShift.x) == expAlong,
                              "oversized rawShift \(rawShift) clamps exactly to safe amplitude (\(expCross), \(expAlong))")
                        check(layout.buttons.count == buttons.count + 3, "shifted layout keeps all buttons")
                        let rects = layout.statusSlots.map(\.hitRect) + layout.buttons.map(\.hitRect)
                        for r in rects {
                            check(bounds.contains(r), "shifted hitRect \(r) stays inside \(bounds)")
                            check(r.intersection(camKeepOut).isEmpty, "shifted hitRect \(r) avoids camera keep-out \(camKeepOut)")
                        }
                        for i in 0..<rects.count {
                            for j in (i + 1)..<rects.count {
                                check(rects[i].intersection(rects[j]).isEmpty,
                                      "shifted targets must not overlap: \(rects[i]) vs \(rects[j])")
                            }
                        }
                        for slot in layout.statusSlots {
                            let haloRect = CGRect(
                                x: slot.center.x - slot.haloSize.width * 0.5,
                                y: slot.center.y - slot.haloSize.height * 0.5,
                                width: slot.haloSize.width,
                                height: slot.haloSize.height
                            )
                            check(bounds.contains(haloRect), "shifted status halo \(haloRect) stays inside \(bounds)")
                            check(!haloRect.intersects(camKeepOut), "shifted status halo avoids camera keep-out")
                            if vertical {
                                check(slot.hitRect.contains(CGPoint(x: 2, y: slot.center.y))
                                      && slot.hitRect.contains(CGPoint(x: w - 2, y: slot.center.y)),
                                      "shifted vertical status slot keeps outer-edge 2 px pointer hits")
                            } else {
                                check(slot.hitRect.contains(CGPoint(x: slot.center.x, y: 2))
                                      && slot.hitRect.contains(CGPoint(x: slot.center.x, y: h - 2)),
                                      "shifted horizontal status slot keeps outer-edge 2 px pointer hits")
                            }
                        }
                        for slot in layout.buttons {
                            let haloRect = CGRect(
                                x: slot.center.x - layout.buttonHaloRadius,
                                y: slot.center.y - layout.buttonHaloRadius,
                                width: layout.buttonHaloRadius * 2,
                                height: layout.buttonHaloRadius * 2
                            )
                            check(bounds.contains(haloRect), "shifted button halo \(haloRect) stays inside \(bounds)")
                            check(slot.hitRect.contains(haloRect), "shifted button halo fits inside its own tap target")
                            check(!haloRect.intersects(camKeepOut), "shifted button halo avoids camera keep-out")
                        }
                    }
                }
            }
        }
    }

    private static func testLandscapeAndWifiHelpers() {
        check(duoIsLandscapeRotation(90) && duoIsLandscapeRotation(270)
              && duoIsLandscapeRotation(-90) && !duoIsLandscapeRotation(0) && !duoIsLandscapeRotation(180),
              "landscape rotation classifier matches 90/270 only")

        check(duoWifiSignalBars(connected: false, rssiDbm: -40) == 0, "disconnected Wi-Fi -> level 0")
        check(duoWifiSignalBars(connected: true, rssiDbm: 0) == 4, "connected fallback 0 dBm -> level 4")
        check(duoWifiSignalBars(connected: true, rssiDbm: -42) == 4, "-42 dBm -> level 4")
        check(duoWifiSignalBars(connected: true, rssiDbm: -62) == 3, "-62 dBm -> level 3")
        check(duoWifiSignalBars(connected: true, rssiDbm: -74) == 2, "-74 dBm -> level 2")
        check(duoWifiSignalBars(connected: true, rssiDbm: -86) == 1, "-86 dBm -> level 1")
    }

    private static func testDesktopPresentation() {
        var input = DuoSideDockLifecycleInput(desktopRunning: true, hardwareConnected: true)
        func presentation(ready: Bool = true, enabled: Bool = true, active: Bool = true) -> DuoDesktopPresentation {
            DuoDesktopPresentation(plan: DuoSideDockLifecyclePolicy.evaluate(input), layoutReady: ready,
                                   serviceEnabled: enabled, serviceActive: active)
        }
        let pending = presentation(ready: false)
        check(!pending.visible && !pending.canRetireLegacyApps, "no desktop takeover before the layout is latched")
        check(presentation().visible && presentation().canRetireLegacyApps, "confirmed desktop allows migration")
        let legacy = presentation(enabled: false, active: false)
        check(legacy.visible && !legacy.canRetireLegacyApps, "hardware discovery alone never retires legacy apps")
        check(!presentation(active: false).canRetireLegacyApps && !presentation(enabled: false).canRetireLegacyApps,
              "both service confirmations are required for migration")
        input.secureInputProtected = true
        check(!presentation().visible && !presentation().canRetireLegacyApps, "secure input releases desktop ownership")
        input.secureInputProtected = false
        input.lockScreenHosted = true
        check(!presentation().visible && !presentation().canRetireLegacyApps, "a ready lock bar cannot own desktop state")
        input.lockScreenHosted = false
        input.onConsoleSession = false
        check(!presentation().visible && !presentation().canRetireLegacyApps, "another user owns the display")
    }

    @MainActor
    private static func testLegacyRetirementScheduling() async {
        let retirement = DuoLegacyRetirement()
        let plan = DuoSideDockLifecyclePolicy.evaluate(.init(desktopRunning: true, hardwareConnected: true))
        var active = false
        var unlocked = true
        var starts = 0
        let failure = DuoRetirementIssue(name: "OPDTouchKit", reason: "unload failed")
        var reports: [[DuoRetirementIssue]] = []

        func schedule(retry: Bool = false) -> Task<Void, Never>? {
            retirement.schedule(retry: retry, presentation: {
                DuoDesktopPresentation(plan: plan, layoutReady: true, serviceEnabled: true, serviceActive: active)
            }, canUseDesktopActions: { unlocked }, retire: {
                starts += 1
                if starts == 2 {
                    check(schedule(retry: true) == nil, "manual retry is blocked inside the running migration")
                }
                return starts == 1 ? [failure] : []
            }, report: { reports.append($0) })
        }

        check(schedule() == nil, "inactive service cannot queue a migration")
        active = true
        // The queued task cannot run on the main actor until this test suspends.
        let beforeLock = schedule()
        unlocked = false
        await beforeLock?.value
        check(beforeLock != nil && starts == 0, "a lock before execution blocks the queued migration")

        unlocked = true
        let beforeDisconnect = schedule()
        active = false
        await beforeDisconnect?.value
        check(beforeDisconnect != nil && starts == 0, "unlock permits another attempt that rechecks the service")

        active = true
        await schedule()?.value
        check(starts == 1 && reports == [[failure]], "restored eligibility allows one automatic attempt")
        check(schedule() == nil, "a failed migration waits for manual retry")

        let retry = schedule(retry: true)
        let duplicate = schedule(retry: true)
        await retry?.value
        await duplicate?.value
        check(retry != nil && duplicate == nil && starts == 2, "two manual retries start only one migration")
        check(reports == [[failure], []], "successful retry clears the reported failure")
        check(schedule() == nil, "a successful migration cannot run again automatically")
    }

    private static func testPresentedShortcuts() {
        let rect = CGRect(x: 0, y: 0, width: 40, height: 40)
        let keyboard = DuoHitTarget(rect: rect, action: .shortcut(.keyboard))
        let touch = DuoHitTarget(rect: rect, action: .shortcut(.touchMode))
        let control = DuoHitTarget(rect: rect, action: .shortcut(.controlCenter))
        let clock = DuoHitTarget(rect: rect, action: .statusClock)
        for login in [false, true] {
            let lock = DuoSideDockLifecyclePolicy.evaluate(DuoSideDockLifecycleInput(
                lockScreenHosted: true, isLoginWindowSession: login, hardwareConnected: true))
            check(!lock.hidesLockToggle(layoutReady: true, targets: [clock]),
                  "a missing keyboard glyph keeps the floating lock toggle")
            check(!lock.hidesLockToggle(layoutReady: false, targets: [keyboard]),
                  "a queued keyboard cannot suppress the fallback before latch")
            check(lock.hidesLockToggle(layoutReady: true, targets: [keyboard]),
                  "a confirmed, tappable keyboard replaces the floating toggle")
        }
        let noKeyboard = OPDSideDockCoverage(targets: [touch, control])
        check(noKeyboard.showKeyboard(external: false) && !noKeyboard.showMainItem(metricsEnabled: false),
              "desktop preserves only the missing keyboard entry")
        for missingMain in [[keyboard, touch], [keyboard, control]] {
            let partial = OPDSideDockCoverage(targets: missingMain)
            check(!partial.showKeyboard(external: false) && partial.showMainItem(metricsEnabled: false),
                  "either missing main action restores the main item")
        }
    }

    private static func testCoveragePolicy() {
        func targets(_ buttons: [DuoDesktopButton]) -> [DuoHitTarget] {
            buttons.map { DuoHitTarget(rect: CGRect(x: 0, y: 0, width: 40, height: 40), action: .shortcut($0)) }
        }
        let rail = targets([.keyboard, .touchMode, .layouts])
        let shortRail = targets([.layouts])
        let both = OPDSideDockCoverage(targets: rail, hideDuplicates: true)
        check(both.keyboard && both.showMainItem(metricsEnabled: false), "default rail keeps the quick panel accessible")
        let layoutOnly = OPDSideDockCoverage(targets: shortRail, hideDuplicates: true)
        check(!layoutOnly.keyboard && layoutOnly.showMainItem(metricsEnabled: false), "keep unpinned items")
        check(OPDSideDockCoverage(targets: [], hideDuplicates: true) == OPDSideDockCoverage(), "restore icons when unavailable")
        check(OPDSideDockCoverage(targets: rail, hideDuplicates: false) == OPDSideDockCoverage(), "allow duplicate icons")
        check(!both.showKeyboard(external: false), "pinned keyboard stays hidden on updates")
        check(layoutOnly.showKeyboard(external: false) && !layoutOnly.showKeyboard(external: true), "external keyboard takes priority")

        let touch = OPDSideDockCoverage(targets: targets([.touchMode]))
        check(touch.showMainItem(metricsEnabled: false) && !touch.keyboard, "touch mode cannot open the quick panel")
        let allActions = targets([.touchMode, .controlCenter])
        let covered = OPDSideDockCoverage(targets: allActions)
        check(!covered.showMainItem(metricsEnabled: false), "both main item actions are available")
        check(covered.showMainItem(metricsEnabled: true), "metrics always keep their host visible")
        check(OPDSideDockCoverage(targets: allActions, hideDuplicates: false).showMainItem(metricsEnabled: false),
              "explicitly keeping menu icons wins")
    }

    private static func testLegacyIdentity() throws {
        let files = FileManager.default
        let temp = files.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
        try files.createDirectory(at: temp, withIntermediateDirectories: true)
        defer { try? files.removeItem(at: temp) }
        func write(_ values: [String: Any], to url: URL) throws {
            let data = try PropertyListSerialization.data(fromPropertyList: values, format: .binary, options: 0)
            try data.write(to: url)
        }
        for legacy in OPDLegacyDock.allCases {
            let name = legacy.rawValue
            let app = temp.appendingPathComponent(name + ".app")
            let contents = app.appendingPathComponent("Contents")
            try files.createDirectory(at: contents, withIntermediateDirectories: true)
            let info = contents.appendingPathComponent("Info.plist")
            let login = temp.appendingPathComponent(legacy.identifier + ".plist")
            try write(["CFBundleIdentifier": legacy.identifier, "CFBundleExecutable": name], to: info)
            try check(legacy.matchesApp(app), "recognized old dock")
            let first = temp.appendingPathComponent("userA")
            let firstItem = temp.appendingPathComponent("userA/Library/LaunchAgents/com.opd2515.\(name).plist")
            let otherItem = temp.appendingPathComponent("userB/Library/LaunchAgents/com.opd2515.\(name).plist")
            let program = "/Applications/\(name).app/Contents/MacOS/\(name)"
            for item in [firstItem, otherItem] {
                try files.createDirectory(at: item.deletingLastPathComponent(), withIntermediateDirectories: true)
                try write(["Label": legacy.identifier, "ProgramArguments": [program]], to: item)
            }
            try legacy.retireLoginItem(in: first) { item in
                guard item.path == firstItem.path else {
                    check(false, "retirement must target only the first account's login item")
                    return
                }
                try files.removeItem(at: item)
            }
            check(!files.fileExists(atPath: firstItem.path), "remove the current account's login item")
            try check(legacy.matchesLoginItem(otherItem) && legacy.matchesApp(app),
                      "preserve the other account's login item and the shared application")
            try write(["CFBundleIdentifier": "org.unixnu.OPDTouchControl", "CFBundleExecutable": name], to: info)
            try check(!legacy.matchesApp(app), "same filename with different bundle identity stays untouched")
            try write(["Label": legacy.identifier, "ProgramArguments": [program]], to: login)
            try check(legacy.matchesLoginItem(login), "matching old launch agent")
            try write(["Label": legacy.identifier, "Program": "/bin/true", "ProgramArguments": [program]], to: login)
            try check(!legacy.matchesLoginItem(login), "Program overrides argv[0]")
            try write(["Label": legacy.identifier, "ProgramArguments": ["/bin/true"]], to: login)
            try check(!legacy.matchesLoginItem(login), "different executable stays untouched")
            let other = temp.appendingPathComponent(name + "-other.plist")
            try write(["Label": legacy.identifier, "ProgramArguments": [program]], to: other)
            try files.removeItem(at: login)
            try files.createSymbolicLink(at: login, withDestinationURL: other)
            try check(!legacy.matchesLoginItem(login), "skip symlink to another login item")
        }
    }

    @MainActor
    private static func testLegacyRetry() async throws {
        let domain = "org.unixnu.test.legacy-retry." + UUID().uuidString
        let defaults = UserDefaults(suiteName: domain)!
        defer { defaults.removePersistentDomain(forName: domain) }
        let files = FileManager.default
        let home = files.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
        defer { try? files.removeItem(at: home) }
        let dock = OPDLegacyDock.standalone
        let item = dock.loginItem(in: home)
        let program = "/Applications/OPDTouchKit.app/Contents/MacOS/OPDTouchKit"
        let data = try PropertyListSerialization.data(fromPropertyList: ["Label": dock.identifier,
            "ProgramArguments": [program]], format: .binary, options: 0)
        try files.createDirectory(at: item.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: item)
        let app = home.appendingPathComponent(dock.rawValue + ".app")
        let info = app.appendingPathComponent("Contents/Info.plist")
        try files.createDirectory(at: info.deletingLastPathComponent(), withIntermediateDirectories: true)
        let completed = "Dock.RetiredStandaloneApps"
        var unloads = 0
        var terminations = 0
        func migrate() async -> [OPDLegacyDock.RetirementIssue] {
            await OPDLegacyDock.retirePending(in: defaults) { legacy in
                let target = home.appendingPathComponent(legacy.rawValue + ".app")
                try await legacy.retire(in: home, app: target, unload: {
                    unloads += 1
                    if unloads == 1 {
                        // Force a real read failure during the second identity check, even as root.
                        try files.removeItem(at: item)
                        try files.createDirectory(at: item, withIntermediateDirectories: false)
                    }
                }, trash: { try files.removeItem(at: $0) }, terminate: { terminations += 1 })
            }
        }
        let failed = await migrate()
        check(failed.map(\.name) == [dock.rawValue] && !defaults.bool(forKey: completed) &&
              unloads == 1 && files.fileExists(atPath: item.path), "a read failure must leave migration retryable")

        try files.removeItem(at: item)
        try data.write(to: item)
        try Data([0xff]).write(to: info)
        let partial = await migrate()
        check(partial.map(\.name) == [dock.rawValue] && !defaults.bool(forKey: completed) && terminations == 0,
              "a corrupt application must stay untouched and retryable")
        check(unloads == 2 && !files.fileExists(atPath: item.path),
              "a broken shared application must not block removal of a verified login item")

        let metadata = ["CFBundleIdentifier": dock.identifier, "CFBundleExecutable": dock.rawValue]
        try PropertyListSerialization.data(fromPropertyList: metadata, format: .binary, options: 0).write(to: info)
        try Data([0xff]).write(to: item)
        let invalidLogin = await migrate()
        check(invalidLogin.map(\.name) == [dock.rawValue] && !defaults.bool(forKey: completed) &&
              unloads == 2 && terminations == 1 && files.fileExists(atPath: item.path),
              "a corrupt login item stays in place while the verified application stops")

        try files.removeItem(at: info)
        try data.write(to: item)
        let retried = await migrate()
        check(retried.isEmpty && defaults.bool(forKey: completed) && unloads == 3 && terminations == 1 &&
              !files.fileExists(atPath: item.path), "retry cleans up the recovered login item and marks completion")

        try await testLegacyLaunchctlUnloadBranches()
    }

    @MainActor
    private static func testLegacyLaunchctlUnloadBranches() async throws {
        let files = FileManager.default
        let dock = OPDLegacyDock.standalone
        let completed = "Dock.RetiredStandaloneApps"
        let program = "/Applications/OPDTouchKit.app/Contents/MacOS/OPDTouchKit"
        let plistData = try PropertyListSerialization.data(
            fromPropertyList: ["Label": dock.identifier, "ProgramArguments": [program]],
            format: .binary,
            options: 0
        )

        func makeSandbox() throws -> (UserDefaults, String, URL, URL) {
            let domain = "org.unixnu.test.launchctl-unload." + UUID().uuidString
            let defaults = UserDefaults(suiteName: domain)!
            let home = files.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
            let item = dock.loginItem(in: home)
            try files.createDirectory(at: item.deletingLastPathComponent(), withIntermediateDirectories: true)
            try plistData.write(to: item)
            return (defaults, domain, home, item)
        }

        // Branch 1: initial `launchctl print` fails with a transient/query error (not "service not found").
        // Must keep login item, report a visible error, and NOT mark permanent completion.
        do {
            let (defaults, domain, home, item) = try makeSandbox()
            defer {
                defaults.removePersistentDomain(forName: domain)
                try? files.removeItem(at: home)
            }
            var commands: [String] = []
            let issues = await OPDLegacyDock.retirePending(in: defaults) { legacy in
                try await legacy.retire(
                    in: home,
                    app: home.appendingPathComponent(legacy.rawValue + ".app"),
                    unload: {
                        try await OPDLegacyDock.unloadLoginItem(service: "gui/501/\(legacy.identifier)") { cmd, _ in
                            commands.append(cmd)
                            return OPDLegacyDock.LaunchctlResult(status: 37, stderr: "Operation already in progress")
                        }
                    },
                    trash: { try files.removeItem(at: $0) },
                    terminate: {}
                )
            }
            check(commands == ["print"], "initial print query failure does not invoke bootout")
            check(issues.map(\.name) == [dock.rawValue] && !(issues.first?.reason.isEmpty ?? true),
                  "initial print query failure surfaces a visible retirement issue")
            check(files.fileExists(atPath: item.path), "initial print query failure preserves login item")
            check(!defaults.bool(forKey: completed), "initial print query failure leaves migration retryable")
        }

        // Branch 2: initial `print` succeeds (loaded), `bootout` fails, and recheck `print` also fails with query error.
        // Must keep login item, report a visible error, and NOT mark permanent completion.
        do {
            let (defaults, domain, home, item) = try makeSandbox()
            defer {
                defaults.removePersistentDomain(forName: domain)
                try? files.removeItem(at: home)
            }
            var step = 0
            let responses: [OPDLegacyDock.LaunchctlResult] = [
                OPDLegacyDock.LaunchctlResult(status: 0),
                OPDLegacyDock.LaunchctlResult(status: 5, stderr: "Boot-out failed: 5: Input/output error"),
                OPDLegacyDock.LaunchctlResult(status: 112, stderr: "Could not find domain for"),
            ]
            var commands: [String] = []
            let issues = await OPDLegacyDock.retirePending(in: defaults) { legacy in
                try await legacy.retire(
                    in: home,
                    app: home.appendingPathComponent(legacy.rawValue + ".app"),
                    unload: {
                        try await OPDLegacyDock.unloadLoginItem(service: "gui/501/\(legacy.identifier)") { cmd, _ in
                            commands.append(cmd)
                            let res = responses[step]
                            step += 1
                            return res
                        }
                    },
                    trash: { try files.removeItem(at: $0) },
                    terminate: {}
                )
            }
            check(commands == ["print", "bootout", "print"], "bootout failure triggers a print recheck")
            check(issues.map(\.name) == [dock.rawValue] && !(issues.first?.reason.isEmpty ?? true),
                  "bootout failure + recheck query failure surfaces a visible retirement issue")
            check(files.fileExists(atPath: item.path), "bootout + recheck failure preserves login item")
            check(!defaults.bool(forKey: completed), "bootout + recheck failure leaves migration retryable")
        }

        // Branch 3: `launchctl print` unambiguously reports service not found (exit 113 / Could not find service).
        // Must succeed, remove the login item, and record permanent completion.
        for notFoundResult in [
            OPDLegacyDock.LaunchctlResult(status: 113, stderr: "Could not find service \"com.opd2515.OPDTouchKit\" in domain for user gui: 501"),
            OPDLegacyDock.LaunchctlResult(status: 113, stderr: ""),
            OPDLegacyDock.LaunchctlResult(status: 3, stderr: "Could not find service \"com.opd2515.OPDTouchKit\""),
        ] {
            let (defaults, domain, home, item) = try makeSandbox()
            defer {
                defaults.removePersistentDomain(forName: domain)
                try? files.removeItem(at: home)
            }
            var commands: [String] = []
            let issues = await OPDLegacyDock.retirePending(in: defaults) { legacy in
                try await legacy.retire(
                    in: home,
                    app: home.appendingPathComponent(legacy.rawValue + ".app"),
                    unload: {
                        try await OPDLegacyDock.unloadLoginItem(service: "gui/501/\(legacy.identifier)") { cmd, _ in
                            commands.append(cmd)
                            return notFoundResult
                        }
                    },
                    trash: { try files.removeItem(at: $0) },
                    terminate: {}
                )
            }
            check(commands == ["print"], "absent service skips bootout")
            check(issues.isEmpty, "explicitly absent service retires cleanly without error")
            check(!files.fileExists(atPath: item.path), "explicitly absent service removes login item")
            check(defaults.bool(forKey: completed), "explicitly absent service records completion")
        }

        // Extra check: bootout fails while service stays loaded keeps login item & retryability;
        // bootout racing with exit followed by explicit 113 not-found completes cleanly;
        // uncaught signal on print is always a query failure even with status 113.
        do {
            let (defaults, domain, home, item) = try makeSandbox()
            defer {
                defaults.removePersistentDomain(forName: domain)
                try? files.removeItem(at: home)
            }
            var step = 0
            let responses: [OPDLegacyDock.LaunchctlResult] = [
                OPDLegacyDock.LaunchctlResult(status: 0),
                OPDLegacyDock.LaunchctlResult(status: 1, stderr: "Operation not permitted"),
                OPDLegacyDock.LaunchctlResult(status: 0),
            ]
            let issues = await OPDLegacyDock.retirePending(in: defaults) { legacy in
                try await legacy.retire(
                    in: home,
                    app: home.appendingPathComponent(legacy.rawValue + ".app"),
                    unload: {
                        try await OPDLegacyDock.unloadLoginItem(service: "gui/501/\(legacy.identifier)") { _, _ in
                            let res = responses[step]
                            step += 1
                            return res
                        }
                    },
                    trash: { try files.removeItem(at: $0) },
                    terminate: {}
                )
            }
            check(issues.map(\.name) == [dock.rawValue] && files.fileExists(atPath: item.path) && !defaults.bool(forKey: completed),
                  "bootout failure with service still loaded preserves login item and stays retryable")
        }
        do {
            let (defaults, domain, home, item) = try makeSandbox()
            defer {
                defaults.removePersistentDomain(forName: domain)
                try? files.removeItem(at: home)
            }
            var step = 0
            let responses: [OPDLegacyDock.LaunchctlResult] = [
                OPDLegacyDock.LaunchctlResult(status: 0),
                OPDLegacyDock.LaunchctlResult(status: 3, stderr: "No such process"),
                OPDLegacyDock.LaunchctlResult(status: 113, stderr: "Could not find service \"com.opd2515.OPDTouchKit\""),
            ]
            let issues = await OPDLegacyDock.retirePending(in: defaults) { legacy in
                try await legacy.retire(
                    in: home,
                    app: home.appendingPathComponent(legacy.rawValue + ".app"),
                    unload: {
                        try await OPDLegacyDock.unloadLoginItem(service: "gui/501/\(legacy.identifier)") { _, _ in
                            let res = responses[step]
                            step += 1
                            return res
                        }
                    },
                    trash: { try files.removeItem(at: $0) },
                    terminate: {}
                )
            }
            check(issues.isEmpty && !files.fileExists(atPath: item.path) && defaults.bool(forKey: completed),
                  "bootout race confirmed absent by exit 113 completes retirement")
        }
        check(OPDLegacyDock.LaunchctlResult(status: 113, stderr: "Could not find service", uncaughtSignal: true).printState == .queryFailed,
              "signal-terminated launchctl print is treated as query failure")
    }

    private static func testSystemMenus() {
        #if canImport(ApplicationServices)
        check(!opdMenuActionFailed(.success), "successful menu press needs no alert")
        check(!opdMenuActionFailed(.cannotComplete), "menu tracking may outlive the AX reply deadline")
        check(opdMenuActionFailed(.invalidUIElement), "a stale item still reports failure")
        check(opdMenuActionFailed(.actionUnsupported), "an unsupported action still reports failure")
        #endif
        check(DuoSystemMenu(rawValue: "com.apple.menuextra.wifi") == .wifi, "Wi-Fi is a native system extra")
        check(DuoSystemMenu(rawValue: "com.apple.menuextra.battery") == .battery, "battery is a native system extra")
        check(DuoSystemMenu(rawValue: "com.apple.menuextra.volume") == nil, "no other extra is allowed")
    }

    private static func testFreshBuiltInPins() {
        let domain = "org.unixnu.test.built-in-pins." + UUID().uuidString
        let defaults = UserDefaults(suiteName: domain)!
        defer { defaults.removePersistentDomain(forName: domain) }
        defaults.set(["controlCenter"], forKey: "Dock.Desktop.Buttons")
        defaults.set(["menu", "controlCenter", "layouts"], forKey: "Dock.ShortcutOrder")
        defaults.set(Data([0xff, 0x01]), forKey: "Dock.Desktop.MenuPins")
        OPDSideDockDefaults.prepare(defaults) { _ in nil }
        var rail = OPDSideDockDefaults.desktopRail(in: defaults)
        check(rail.buttons == [.touchMode, .layouts, .controlCenter, .more, .escape, .keyboard], "four section defaults")
        check(rail.moreButtons.last == .settings, "More always includes settings")
        rail.setPinned(.keyboard, true, in: .menu)
        check(!rail.moreButtons.contains(.keyboard), "deduplicate across groups")
        rail.move(.keyboard, to: .escape, in: .lower)
        check(rail.items(.lower) == [.keyboard, .escape], "reorder bottom")
        for item in rail.items(.lower) { rail.setPinned(item, false, in: .lower) }
        for button in rail.pinned { rail.setPinned(button, false) }
        rail.save(in: defaults)
        OPDSideDockDefaults.prepare(defaults) { _ in fatalError("unexpected second import") }
        let empty = OPDSideDockDefaults.desktopRail(in: defaults)
        check(empty.buttons == [.more], "explicit empty selection survives restart")
        check(empty.moreButtons == rail.moreButtons, "More is independent of fixed keys")
        check(defaults.stringArray(forKey: "Dock.Desktop.Buttons") == ["controlCenter"], "save uses only the new key")
    }

    private static func testShortcutOrderAndIndicators() {
        let domain = "org.unixnu.test.order." + UUID().uuidString
        let defaults = UserDefaults(suiteName: domain)!
        defer { defaults.removePersistentDomain(forName: domain) }
        var rail = DuoDesktopRail(selected: [.keyboard, .layouts])
        rail.move(.keyboard, to: .layouts)
        rail.setPinned(.controlCenter, true)
        rail.setPinned(.touchMode, true)
        rail.setPinned(.settings, true)
        rail.setPinned(.more, false)
        rail.move(.more, to: .keyboard)
        rail.save(in: defaults)
        let saved = OPDSideDockDefaults.desktopRail(in: defaults)
        check(saved.buttons == [.layouts, .keyboard, .controlCenter, .more], "only three built-ins, More stays fixed")
        rail.setPinned(.keyboard, false)
        rail.save(in: defaults)
        check(OPDSideDockDefaults.desktopRail(in: defaults).buttons == [.layouts, .controlCenter, .more],
              "unpinning keeps the relative order of remaining buttons")
        defaults.set(["layouts", "layouts", "unknown", "more", "settings", "controlCenter", "touchMode", "keyboard"],
                     forKey: "Dock.Desktop.PinnedBuiltins")
        check(OPDSideDockDefaults.desktopRail(in: defaults).buttons == [.layouts, .controlCenter, .touchMode, .more],
              "the new ordered list accepts three distinct built-ins")

        check(OPDDockIndicators.load(from: defaults) == OPDDockIndicators(), "legacy installs show all indicators")
        for mask in 0..<8 {
            let indicators = OPDDockIndicators(clock: mask & 1 != 0, wifi: mask & 2 != 0, battery: mask & 4 != 0)
            indicators.save(in: defaults)
            check(OPDDockIndicators.load(from: defaults) == indicators, "persist each indicator independently")
            check(indicators.showsGauge == (indicators.wifi || indicators.battery), "showsGauge reflects wifi/battery")
        }
    }

    private static func testMenuBarAutoHideStateMachine() {
        var sleeping = DuoSideDockLifecycleInput(desktopRunning: true, hardwareConnected: true, screensAsleep: true)
        let offPlan = DuoSideDockLifecyclePolicy.evaluate(sleeping)
        check(!offPlan.wantsHardwareConnection && !offPlan.allowMouseEdgeBridge && !offPlan.allowDesktopIntegrations,
              "screen sleep before the lock screen pauses desktop state")
        sleeping.screensAsleep = false
        check(DuoSideDockLifecyclePolicy.evaluate(sleeping).shouldPresentOverlay, "unlocked wake resumes desktop")
        var delayed = DuoBarTouchPress()
        for (elapsed, expected) in [(0.4, DuoDesktopButton.escape), (0.5, .showDesktop)] {
            _ = delayed.update(id: 1, hit: .shortcut(.escape), now: 40)
            check(delayed.lift(allowHold: true, now: 40 + elapsed) == .shortcut(expected), "sampled press duration")
        }
        let permission = OPDBarAuthorization()
        var writes = 0
        let deferredWrite = { permission.sendIfActive { writes += 1; return 1 } }
        permission.cancel()
        check(deferredWrite() < 0 && writes == 0, "trusted writes queued before user switch are cancelled")
        var requests = DuoBarRequestState()
        requests.confirm(enabled: true)
        let departed = requests.generation
        requests.beginWrite()
        requests.changeSession()
        requests.changeSession()
        check(!requests.enabled, "a busy service after user switch cannot revive the previous setting")
        check(requests.writing, "new console waits for authorization to finish")
        check(requests.finishWrite(started: departed) && !requests.writing, "late write forces fresh read")
        check((0..<6).map { _ in requests.readFailed() } == [2, 4, 8, 16, 30, 30], "busy retries continue at capped delay")
        requests.confirm(enabled: false)
        check(requests.retryDelay == 0, "fresh status stops retries")
        var frame = DuoPresentationQueue()
        frame.enqueue(layoutChanged: true)
        frame.enqueue(layoutChanged: false)
        check(frame.layoutChanged, "press redraw cannot swallow a queued rotation")
        for _ in 0..<4 {
            check(frame.retryBusyFrame(), "a pending hardware latch defers the frame")
            frame.enqueue(layoutChanged: false)
        }
        check(!frame.retryBusyFrame() && frame.layoutChanged, "redraws cannot extend a busy timeout")
        frame.submitted()
        check(frame.waitingForLatch && frame.layoutChanged, "submitted pixels do not yet authorize new targets")
        frame.enqueue(layoutChanged: true)
        check(!frame.waitingForLatch && frame.layoutChanged, "a second layout needs a new submit")
        frame.submitted()
        let obsolete = frame.schedule()
        frame.invalidate()
        frame.enqueue(layoutChanged: false)
        check(!frame.waitingForLatch && frame.retryBusyFrame(), "a new presentation gets its own retry budget")
        let fresh = frame.schedule()
        check(!frame.dequeue(obsolete) && frame.dequeue(fresh), "hidden overlay's callback cannot present after reconnect")
        var press = DuoBarTouchPress()
        _ = press.update(id: 0, hit: .shortcut(.escape), revision: 4, now: 0)
        check(press.holdElapsed(allowHold: true, revision: 5, now: 1) == nil, "new focus invalidates hold")
        press.cancelIfDraggedOutside(nil)
        check(press.holdElapsed(allowHold: true, revision: 4, now: 1) == nil, "leaving Esc cancels hold")
        var retry = DuoMenuBarAutoHideState()
        retry.apply(shouldAutoHide: true, current: false) { _ in false }
        check(!retry.isManaging, "failed enable does not assume ownership")
        retry.apply(shouldAutoHide: true, current: false) { _ in true }
        retry.apply(shouldAutoHide: false, current: true) { _ in false }
        check(retry.restoreOnShutdown(currentSystemAutoHide: true) == false, "retry failed restore on shutdown")
        var sm = DuoMenuBarAutoHideState()
        check(sm.reconcile(shouldAutoHide: false, currentSystemAutoHide: false) == nil, "no-op when inactive")
        check(sm.reconcile(shouldAutoHide: true, currentSystemAutoHide: false) == true && sm.isManaging,
              "landscape activation turns on auto-hide and snapshots user=false")
        check(sm.reconcile(shouldAutoHide: true, currentSystemAutoHide: true) == nil, "idempotent while active")
        check(sm.reconcile(shouldAutoHide: false, currentSystemAutoHide: true) == false && !sm.isManaging,
              "portrait/disable restores user=false")
        check(sm.reconcile(shouldAutoHide: false, currentSystemAutoHide: false) == nil, "idempotent after restore")

        var smUserOn = DuoMenuBarAutoHideState()
        check(smUserOn.reconcile(shouldAutoHide: true, currentSystemAutoHide: true) == nil && smUserOn.isManaging,
              "respect pre-existing user auto-hide without redundant write")
        check(smUserOn.restoreOnShutdown(currentSystemAutoHide: true) == nil && !smUserOn.isManaging,
              "shutdown never turns off user's pre-existing auto-hide")

        _ = sm.reconcile(shouldAutoHide: true, currentSystemAutoHide: false)
        check(sm.restoreOnShutdown(currentSystemAutoHide: true) == false && !sm.isManaging,
              "shutdown restores the original menu bar preference")
    }

    private static func testMouseEntryBounds() {
        let bounds = CGRect(x: -120, y: 30, width: 800, height: 600)
        let edges: [(Int, CGPoint, CGPoint)] = [
            (270, CGPoint(x: -120, y: 100), CGPoint(x: -5, y: 0)),
            (90, CGPoint(x: 679, y: 100), CGPoint(x: 5, y: 0)),
            (180, CGPoint(x: 200, y: 629), CGPoint(x: 0, y: 5)),
            (0, CGPoint(x: 200, y: 30), CGPoint(x: 0, y: -5)),
        ]
        for (rotation, edge, delta) in edges {
            func push(_ point: CGPoint, adjacent: Bool = false) -> CGFloat? {
                DuoHardwareOrientation.edgePush(at: point, delta: delta, bounds: bounds, rotationDeg: rotation) {
                    adjacent && !bounds.contains($0)
                }
            }
            check(push(edge) == 5, "outward movement on the built-in edge can enter")
            check(push(edge, adjacent: true) == nil, "a neighboring display owns the crossing")
            let external = CGPoint(x: edge.x + delta.x * 20, y: edge.y + delta.y * 20)
            check(push(external) == nil, "offset external display beyond a gap cannot enter at \(rotation) degrees")
            let interior = CGPoint(x: edge.x - delta.x, y: edge.y - delta.y)
            check(push(interior) == nil, "only the narrow edge qualifies")
        }
    }

    private static func testMouseCapture() {
        var capture = DuoMouseCapture()
        check(capture.route(.right, .down, inBar: true) == .bar, "right down dismisses the pointer")
        check(capture.route(.right, .drag, inBar: false) == .swallow, "right drag stays with the bar")
        check(capture.route(.right, .up, inBar: false) == .swallow, "consume the matching right release")
        check(capture.route(.right, .up, inBar: false) == .desktop, "release ownership exactly once")
        check(capture.route(.left, .down, inBar: true) == .bar, "left down starts in the bar")
        check(capture.route(.left, .drag, inBar: true) == .bar, "drag still moves the pointer")
        check(capture.route(.left, .drag, inBar: false) == .swallow, "drag after leaving stays captured")
        check(capture.route(.left, .up, inBar: false) == .swallow, "release after leaving stays captured")
        _ = capture.route(.left, .down, inBar: true)
        _ = capture.route(.right, .down, inBar: true)
        check(capture.route(.right, .up, inBar: false) == .swallow
              && capture.route(.left, .up, inBar: false) == .swallow, "button ownership is independent")
        _ = capture.route(.left, .down, inBar: true)
        check(capture.route(.left, .up, inBar: false) == .swallow,
              "rotation, hold, Escape or tap cancellation can retire the pointer before release")
        _ = capture.route(.left, .down, inBar: true)
        check(capture.route(.left, .down, inBar: false) == .desktop
              && capture.route(.left, .up, inBar: true) == .desktop,
              "a new desktop down replaces stale capture after a release missed during tap outage")
        _ = capture.route(.left, .down, inBar: true)
        check(capture.route(.left, .up, inBar: true) == .bar, "normal left click still fires")

        // Pointer parked in the bar while a redraw (e.g. Safari playback change) awaits hardware latch:
        // first press, drag, and release must all be swallowed (0 clicks delivered to the desktop)
        // and the stale pointer frame must be cleared.
        for btn in [DuoMouseCapture.Button.left, .right] {
            var pending = DuoMouseCapture()
            var inBar = true
            var desktopClicks = 0

            let down = pending.resolveEvent(button: (btn, .down), inBar: inBar, desktopActive: true, layoutReady: false)
            if down.exitPointerMode { inBar = false }
            if down.route == .desktop { desktopClicks += 1 }
            check(down.route == .swallow && down.exitPointerMode && down.clearPointerFrame,
                  "click during pending layout latch is swallowed and clears stale pointer frame")

            let drag = pending.resolveEvent(button: (btn, .drag), inBar: inBar, desktopActive: true, layoutReady: false)
            if drag.route == .desktop { desktopClicks += 1 }
            check(drag.route == .swallow && !drag.exitPointerMode, "drag after swallowed press stays captured")

            let up = pending.resolveEvent(button: (btn, .up), inBar: inBar, desktopActive: true, layoutReady: true)
            if up.route == .desktop { desktopClicks += 1 }
            check(up.route == .swallow, "matching release stays swallowed even after layout latches")
            check(desktopClicks == 0, "waiting redraw click delivers 0 clicks to the desktop")

            let nextDown = pending.resolveEvent(button: (btn, .down), inBar: inBar, desktopActive: true, layoutReady: true)
            let nextUp = pending.resolveEvent(button: (btn, .up), inBar: inBar, desktopActive: true, layoutReady: true)
            check(nextDown.route == .desktop && nextUp.route == .desktop,
                  "subsequent desktop click passes through normally")
        }

        // Pointer move during pending latch still exits pointer mode and clears stale pointer frame.
        var movePending = DuoMouseCapture()
        let move = movePending.resolveEvent(button: nil, inBar: true, desktopActive: true, layoutReady: false)
        check(move.route == nil && move.exitPointerMode && move.clearPointerFrame,
              "pointer move during pending latch exits pointer mode and clears stale pointer")

        // Secure input or disconnect exits pointer mode without scheduling a redraw, while still swallowing clicks.
        var securePending = DuoMouseCapture()
        let secDown = securePending.resolveEvent(button: (.left, .down), inBar: true, desktopActive: false, layoutReady: false)
        let secUp = securePending.resolveEvent(button: (.left, .up), inBar: false, desktopActive: false, layoutReady: false)
        check(secDown.route == .swallow && secDown.exitPointerMode && !secDown.clearPointerFrame && secUp.route == .swallow,
              "inactive desktop swallows bar click without requesting a redraw")

        // Post-render hit-target change (e.g. icon render failure removes the pressed shortcut
        // after prepareForFrame): invalidates the held mouse press & stale hoverAction while
        // keeping the physical left-up captured so nothing fires and nothing leaks to desktop.
        let copyRect = CGRect(x: 0, y: 0, width: 80, height: 80)
        let pasteRect = CGRect(x: 0, y: 100, width: 80, height: 80)
        let pointerOnPaste = CGPoint(x: 40, y: 140)
        let initialTargets = [
            DuoHitTarget(rect: copyRect, action: .shortcut(.copy)),
            DuoHitTarget(rect: pasteRect, action: .shortcut(.paste)),
        ]
        let degradedTargets = [
            DuoHitTarget(rect: copyRect, action: .shortcut(.copy)),
        ]
        check(DuoHitTarget.actionsChanged(from: initialTargets, to: degradedTargets),
              "missing shortcut icon is detected as a post-render hit-target change")

        var degradedCapture = DuoMouseCapture()
        var mouseState = DuoBarMousePressState()
        let downDecision = degradedCapture.resolveEvent(
            button: (.left, .down), inBar: true, desktopActive: true, layoutReady: true
        )
        check(downDecision.route == .bar && degradedCapture.isHeld(.left), "mouse press starts inside bar")
        mouseState.beginPress(
            hit: initialTargets.first { $0.rect.contains(pointerOnPaste) }?.action,
            revision: 7, now: 10
        )
        check(mouseState.action == .shortcut(.paste) && mouseState.hoverAction == .shortcut(.paste),
              "mouse press records initial shortcut target")

        // Redraw discovers the pressed shortcut icon failed to render -> cancel logical press,
        // wait for latch, publish degraded targets, then user releases the physical left button.
        mouseState.cancelForLayoutChange(contactDown: degradedCapture.isHeld(.left) || mouseState.hasContact)
        mouseState.applyPresentedTargets(degradedTargets, pointer: pointerOnPaste)
        check(mouseState.action == nil && mouseState.hoverAction == nil,
              "post-render hit-target change invalidates held mouse press and stale hover")
        check(mouseState.holdElapsed(allowHold: true, revision: 7, now: 12) == nil,
              "cancelled mouse press cannot fire hold action")

        let upDecision = degradedCapture.resolveEvent(
            button: (.left, .up), inBar: true, desktopActive: true, layoutReady: true
        )
        check(upDecision.route == .bar && !degradedCapture.isHeld(.left),
              "physical mouse release stays intercepted by the bar (never leaks to desktop)")
        let firedAfterDisappear = mouseState.lift(revision: 7, allowHold: true, now: 10.2)
        check(firedAfterDisappear == nil,
              "releasing after the pressed shortcut disappeared must not fire the vanished button")

        // Subsequent click on a surviving target works cleanly.
        let copyPoint = CGPoint(x: 40, y: 40)
        mouseState.updateHover(degradedTargets.first { $0.rect.contains(copyPoint) }?.action)
        _ = degradedCapture.resolveEvent(button: (.left, .down), inBar: true, desktopActive: true, layoutReady: true)
        mouseState.beginPress(hit: mouseState.hoverAction, revision: 7, now: 11)
        _ = degradedCapture.resolveEvent(button: (.left, .up), inBar: true, desktopActive: true, layoutReady: true)
        check(mouseState.lift(revision: 7, allowHold: true, now: 11.1) == .shortcut(.copy),
              "fresh click on surviving shortcut still fires after previous cancellation")
    }

    private static func testPointerRelease() {
        check(DuoHardwareBarAction.shortcut(.more).exitsMousePointerModeOnDesktop,
              "More releases the pointer for native panel interaction")
        check(DuoHardwareBarAction.statusWifi.exitsMousePointerModeOnDesktop
              && DuoHardwareBarAction.statusBattery.exitsMousePointerModeOnDesktop
              && DuoHardwareBarAction.statusClock.exitsMousePointerModeOnDesktop,
              "status popups release virtual pointer to desktop")
        check(!DuoHardwareBarAction.shortcut(.keyboard).exitsMousePointerModeOnDesktop
              && !DuoHardwareBarAction.shortcut(.touchMode).exitsMousePointerModeOnDesktop,
              "in-bar toggles keep virtual pointer inside the bar")
    }

    private static func testSerialLatestTaskGate() async {
        actor Latch {
            private var continuation: CheckedContinuation<Void, Never>?
            private var released = false

            func wait() async {
                if released { return }
                await withCheckedContinuation { continuation = $0 }
            }

            func release() {
                released = true
                continuation?.resume()
                continuation = nil
            }
        }

        actor Trace {
            private(set) var events: [String] = []
            func record(_ event: String) { events.append(event) }
        }

        let gate = OPDSerialLatestTaskGate()
        // Hold the first operation in non-cancellable cleanup across subsequent taps.
        for triple in [false, true] {
            let trace = Trace()
            let entered = Latch()
            let cleanup = Latch()
            let first = Task {
                try await gate.run {
                    await trace.record("A")
                    await entered.release()
                    await cleanup.wait()
                    await trace.record("cleanup")
                    try Task.checkCancellation()
                }
            }
            await entered.wait()
            let secondTicket = gate.reserve()
            let second = Task {
                try await gate.run(ticket: secondTicket) { await trace.record("B") }
            }
            let thirdTicket = triple ? gate.reserve() : nil
            let third = Task {
                if let thirdTicket {
                    try await gate.run(ticket: thirdTicket) { await trace.record("C") }
                }
            }
            await cleanup.release()
            let a = await first.result
            let b = await second.result
            let c = await third.result
            let events = await trace.events
            check(a.isCancelled, "superseded tap must report cancellation")
            check(triple ? b.isCancelled : b.succeeded, "middle tap runs only in a double tap")
            check(c.succeeded && events == ["A", "cleanup", triple ? "C" : "B"],
                  "only the newest tap may run after cleanup: \(events)")
        }

        // A delayed main-actor task must not resurrect a tap after rotation, sleep or lock.
        let stale = gate.reserve()
        gate.cancelAll()
        let newer = gate.reserve()
        let trace = Trace()
        let delayed = Task {
            try await gate.run(ticket: stale) { await trace.record("stale") }
        }
        let rejected = await delayed.result
        check(rejected.isCancelled, "reject a tap cancelled before its task was scheduled")
        try? await gate.run(ticket: newer) { await trace.record("newer") }
        let replay = Task {
            try await gate.run(ticket: newer) { await trace.record("replay") }
        }
        let replayResult = await replay.result
        let events = await trace.events
        check(replayResult.isCancelled && events == ["newer"], "consume a reservation exactly once")

        // The inner operation can start on another executor before the creating
        // thread returns from Task.init. Cancel as soon as it signals entry.
        for attempt in 0..<64 {
            let external = attempt.isMultiple(of: 2)
            let entered = Latch()
            let finish = Latch()
            let active = Task {
                try await gate.run {
                    await entered.release()
                    await finish.wait()
                    try Task.checkCancellation()
                    await trace.record("late action")
                }
            }
            await entered.wait()
            if external { active.cancel() } else { gate.cancelAll() }
            await finish.release()
            let result = await active.result
            check(result.isCancelled, "propagate \(external ? "caller" : "gate") cancellation")
        }
        check(await trace.events == events, "cancelled operations must stop before any late UI action")

        let started = Latch()
        let finish = Latch()
        let healthy = Task {
            try await gate.run {
                await started.release()
                await finish.wait()
                try Task.checkCancellation()
            }
        }
        await started.wait()
        let startCancelled = Latch()
        let cancelled = Task {
            await startCancelled.wait()
            try await gate.run { await trace.record("pre-cancelled") }
        }
        cancelled.cancel()
        await startCancelled.release()
        let result = await cancelled.result
        await finish.release()
        let healthyResult = await healthy.result
        check(result.isCancelled && healthyResult.succeeded,
              "a pre-cancelled caller must not supersede an active tap")

        // Hardware true screen-off while Aqua stays unlocked (no workspace sleep notification):
        actor MenuDispatchState {
            var guardState = DuoSystemMenuDispatchGuard(
                secureInputEnabled: false,
                curtainLocked: false,
                hardwareScreenOff: false,
                onConsoleUnlocked: true
            )
            var performedActions = 0

            func setHardwareScreenOff(_ off: Bool) { guardState.hardwareScreenOff = off }
            func allowsDispatch() -> Bool { guardState.allowsDispatch }
            func performIfAllowed() throws {
                guard guardState.allowsDispatch else { throw CancellationError() }
                performedActions += 1
            }
        }
        let menuState = MenuDispatchState()
        check(await menuState.allowsDispatch(), "awake unlocked desktop permits system menu dispatch")

        // 1) A reserved menu press that has not started running must be cancelled immediately.
        let reservedBeforeDark = gate.reserve()
        gate.handleHardwareScreenEdge(screenOff: true)
        let reservedDarkResult = await Task {
            try await gate.run(ticket: reservedBeforeDark) {
                try await menuState.performIfAllowed()
            }
        }.result
        let reservedDarkCount = await menuState.performedActions
        check(reservedDarkResult.isCancelled && reservedDarkCount == 0,
              "hardware screen-off cancels a reserved menu action before it starts")

        // 2) An in-flight AX menu lookup must be cancelled on the hardware screen-off edge
        //    AND blocked by the final pre-dispatch guard so AXUIElementPerformAction never runs.
        let axStarted = Latch()
        let axDone = Latch()
        let inFlightTicket = gate.reserve()
        let inFlight = Task {
            try await gate.run(ticket: inFlightTicket) {
                await axStarted.release()
                await axDone.wait()
                try Task.checkCancellation()
                try await menuState.performIfAllowed()
            }
        }
        await axStarted.wait()
        await menuState.setHardwareScreenOff(true)
        gate.handleHardwareScreenEdge(screenOff: true)
        await axDone.release()
        let inFlightResult = await inFlight.result
        let inFlightCount = await menuState.performedActions
        check(inFlightResult.isCancelled && inFlightCount == 0,
              "hardware screen-off cancels in-flight menu lookup before AX action performs")
        check(!(await menuState.allowsDispatch()),
              "final pre-dispatch guard rejects system menu action while hardware screen is off")

        // 3) Even without edge cancellation arriving first, the final pre-dispatch guard blocks dark dispatch.
        let darkGuardResult = await Task {
            try await gate.run {
                try await menuState.performIfAllowed()
            }
        }.result
        let darkGuardCount = await menuState.performedActions
        check(darkGuardResult.isCancelled && darkGuardCount == 0,
              "final pre-dispatch guard alone blocks AX action when hardware panel is already off")

        // 4) Hardware wake edge does not cancel an active menu lookup and restores dispatch.
        await menuState.setHardwareScreenOff(false)
        let wakeStarted = Latch()
        let wakeDone = Latch()
        let awakeTask = Task {
            try await gate.run {
                await wakeStarted.release()
                await wakeDone.wait()
                try Task.checkCancellation()
                try await menuState.performIfAllowed()
            }
        }
        await wakeStarted.wait()
        gate.handleHardwareScreenEdge(screenOff: false)
        await wakeDone.release()
        let awakeResult = await awakeTask.result
        let awakeCount = await menuState.performedActions
        check(awakeResult.succeeded && awakeCount == 1,
              "hardware wake edge preserves active menu lookup and permits dispatch")
    }

    private static func testDisplayTopology() {
        let landscape = CGRect(x: 0, y: 0, width: 960, height: 672)
        // Display topology change predicate: visibleFrame-only shifts (menu bar auto-hide) or
        // touch cancellations never cancel in-flight menu bar presses; real topology changes do.
        let topo270 = DuoDisplayTopologySignature(displayID: 1, bounds: landscape, rotationDeg: 270)
        let topo270Same = DuoDisplayTopologySignature(displayID: 1, bounds: landscape, rotationDeg: 268)
        let topo90 = DuoDisplayTopologySignature(displayID: 1, bounds: landscape, rotationDeg: 90)
        let topoResized = DuoDisplayTopologySignature(displayID: 1, bounds: CGRect(x: 0, y: 0, width: 1200, height: 800), rotationDeg: 270)
        let topoOtherID = DuoDisplayTopologySignature(displayID: 2, bounds: landscape, rotationDeg: 270)
        check(!DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: nil, current: topo270),
              "initial display observation never cancels")
        check(!DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: topo270, current: topo270Same),
              "unchanged display topology (e.g. menu-bar reveal visibleFrame shift or touch cancel) never self-cancels")
        check(DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: topo270, current: topo90),
              "rotation quadrant change cancels in-flight menu bar operation")
        check(DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: topo270, current: topoResized),
              "display bounds change cancels in-flight menu bar operation")
        check(DuoDisplayTopologySignature.shouldCancelMenuBarOperation(previous: topo270, current: topoOtherID),
              "built-in display ID change cancels in-flight menu bar operation")
    }

    private static func testRetiredFloatingPreferences() {
        let domain = "org.unixnu.test.retired-dock." + UUID().uuidString
        let defaults = UserDefaults(suiteName: domain)!
        defer { defaults.removePersistentDomain(forName: domain) }
        OPDSideDockDefaults.prepare(defaults) { name in
            if name == "com.opd2515.OPDTouchKit" {
                return ["Dock.Desktop.Stashed": true, "Dock.YRatio": 0.25]
            }
            return ["OPDDuoDock.Stashed": true, "OPDDuoDock.EdgeSide": "left",
                    "OPDDuoDock.DisplayScope": "activeFullScreenDisplay"]
        }
        for key in ["Dock.Desktop.Stashed", "Dock.Stashed", "Dock.YRatio", "Dock.EdgeSide",
                    "Dock.DisplayScope", "Dock.EdgePolicy", "Dock.ReserveWindows"] {
            check(defaults.object(forKey: key) == nil, "do not import or register obsolete \(key)")
        }
    }

    private static func testImport() {
        let domain = "org.unixnu.test.side-dock." + UUID().uuidString
        let defaults = UserDefaults(suiteName: domain)!
        defer { defaults.removePersistentDomain(forName: domain) }
        defaults.set(true, forKey: OPDSideDockDefaults.autoDim)
        OPDSideDockDefaults.prepare(defaults) { name in
            if name == "com.opd2515.OPDTouchKit" {
                return ["Dock.Desktop.Enabled": false, "Dock.Desktop.Buttons": ["layouts", "bad", "layouts"],
                        "Dock.AutoDim": false,
                        "Dock.Desktop.HideDuplicateIcons": false, "ImportedStandaloneSettings": true]
            }
            return ["OPDDuoDock.Enabled": false]
        }
        check(!defaults.bool(forKey: OPDSideDockDefaults.desktopEnabled), "respect disabled desktop dock")
        check(!defaults.bool(forKey: OPDSideDockDefaults.hideDuplicateIcons), "respect menu bar override")
        check(defaults.bool(forKey: OPDSideDockDefaults.autoDim), "existing control center preference wins")
        check(defaults.bool(forKey: OPDSideDockDefaults.burnInShift), "OLED pixel shift defaults to enabled")
        check(defaults.bool(forKey: OPDSideDockDefaults.lockScreenEnabled), "lock-screen Duo bar defaults to enabled")
        check(!defaults.bool(forKey: OPDSideDockDefaults.dockEnabled), "independent full screen preference")
        check(OPDSideDockDefaults.desktopRail(in: defaults).buttons == [.touchMode, .layouts, .controlCenter, .more, .escape, .keyboard],
              "standalone shortcut preferences are ignored")
        check(defaults.object(forKey: "ImportedStandaloneSettings") == nil, "only copy side dock keys")
    }
}
