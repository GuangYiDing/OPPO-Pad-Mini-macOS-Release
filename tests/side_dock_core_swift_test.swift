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
        testHardwareBarRotation()
        testScenePress()
        testRetiredFloatingPreferences()
        testLandscapeAndWifiHelpers()
        testPointerRelease()
        await testSerialLatestTaskGate()
        testDisplayTopology()
        testCoveragePolicy()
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

    private static func testCoveragePolicy() {
        let rail = DuoDesktopRail(selected: [.keyboard, .touchMode, .layouts])
        let shortRail = DuoDesktopRail(selected: [.layouts])
        let both = OPDSideDockCoverage(rail: rail, hideDuplicates: true)
        check(both.keyboard && both.showMainItem(metricsEnabled: false), "default rail keeps the quick panel accessible")
        let layoutOnly = OPDSideDockCoverage(rail: shortRail, hideDuplicates: true)
        check(!layoutOnly.keyboard && layoutOnly.showMainItem(metricsEnabled: false), "keep unpinned items")
        check(OPDSideDockCoverage(rail: nil, hideDuplicates: true) == OPDSideDockCoverage(), "restore icons when unavailable")
        check(OPDSideDockCoverage(rail: rail, hideDuplicates: false) == OPDSideDockCoverage(), "allow duplicate icons")
        check(!both.showKeyboard(external: false), "pinned keyboard stays hidden on updates")
        check(layoutOnly.showKeyboard(external: false) && !layoutOnly.showKeyboard(external: true), "external keyboard takes priority")

        let touch = OPDSideDockCoverage(rail: DuoDesktopRail(selected: [.touchMode]))
        check(touch.showMainItem(metricsEnabled: false) && !touch.keyboard, "touch mode cannot open the quick panel")
        let allActions = DuoDesktopRail(selected: [.touchMode, .controlCenter])
        let covered = OPDSideDockCoverage(rail: allActions)
        check(!covered.showMainItem(metricsEnabled: false), "both main item actions are available")
        check(covered.showMainItem(metricsEnabled: true), "metrics always keep their host visible")
        check(OPDSideDockCoverage(rail: allActions, hideDuplicates: false).showMainItem(metricsEnabled: false),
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
