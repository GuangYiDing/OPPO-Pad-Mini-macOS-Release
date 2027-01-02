// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif
#if canImport(ApplicationServices)
import ApplicationServices
#endif

private var failures = 0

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
        testRetiredFloatingPreferences()
        testCoveragePolicy()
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
