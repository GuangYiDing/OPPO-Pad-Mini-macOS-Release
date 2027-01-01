// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side regression test for the production OPDControlPreferences core.

import Foundation

private var failures = 0

private func check(_ condition: Bool, _ message: String, file: StaticString = #file, line: UInt = #line) {
    if !condition {
        fputs("FAIL [\(file):\(line)]: \(message)\n", stderr)
        failures += 1
    }
}

@main
struct ControlPreferencesSwiftTest {
    static func main() {
        testMissingPreferencesKeepFirstLaunchDefaults()
        testPreferencesSurviveReconstructionAndExplicitOff()

        if failures > 0 {
            fputs("FAILED: control_preferences_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: control_preferences_swift_test (2/2 suites: defaults + reboot round-trip 100% GREEN)")
    }

    private static func makeDefaults() -> (UserDefaults, String) {
        let suiteName = "org.unixnu.opdtouch.control-preferences-test.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defaults.removePersistentDomain(forName: suiteName)
        return (defaults, suiteName)
    }

    private static func testMissingPreferencesKeepFirstLaunchDefaults() {
        let (defaults, suiteName) = makeDefaults()
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let snapshot = OPDControlPreferences(defaults: defaults).load()
        check(snapshot.alsEnabled == nil, "missing auto-brightness key must remain absent")
        check(snapshot.chargeLimitEnabled == nil, "missing charge-limit key must remain absent")
        check(snapshot.chargeLimitPercentage == nil, "missing charge threshold must remain absent")

        defaults.set(true, forKey: "OPDControlPreferences.chargeLimitEnabled")
        let enabledOnly = OPDControlPreferences(defaults: defaults).load()
        check(enabledOnly.chargeLimitEnabled == true, "enabled-only key must remain distinguishable")
        check(enabledOnly.chargeLimitPercentage == nil, "enabled-only key must not invent a threshold")

        defaults.removePersistentDomain(forName: suiteName)
        defaults.set(95, forKey: "OPDControlPreferences.chargeLimitPercentage")
        let thresholdOnly = OPDControlPreferences(defaults: defaults).load()
        check(thresholdOnly.chargeLimitEnabled == nil, "threshold-only key must not invent an enabled state")
        check(thresholdOnly.chargeLimitPercentage == 95, "threshold-only key must remain available")
    }

    private static func testPreferencesSurviveReconstructionAndExplicitOff() {
        let (defaults, suiteName) = makeDefaults()
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let beforeRestart = OPDControlPreferences(defaults: defaults)
        beforeRestart.setAlsEnabled(true)
        beforeRestart.setChargeLimit(enabled: true, percentage: 80)

        let afterRestart = OPDControlPreferences(defaults: defaults).load()
        check(afterRestart.alsEnabled == true, "enabled auto-brightness must survive reconstruction")
        check(afterRestart.chargeLimitEnabled == true, "enabled charge limit must survive reconstruction")
        check(afterRestart.chargeLimitPercentage == 80, "80 percent charge threshold must survive reconstruction")

        let afterExplicitOff = OPDControlPreferences(defaults: defaults)
        afterExplicitOff.setAlsEnabled(false)
        afterExplicitOff.setChargeLimit(enabled: false, percentage: 95)
        let offSnapshot = afterExplicitOff.load()
        check(offSnapshot.alsEnabled == false, "explicit auto-brightness false must be persisted")
        check(offSnapshot.chargeLimitEnabled == false, "explicit charge-limit false must be persisted")
        check(offSnapshot.chargeLimitPercentage == 95, "saved threshold must remain available while disabled")
    }
}
