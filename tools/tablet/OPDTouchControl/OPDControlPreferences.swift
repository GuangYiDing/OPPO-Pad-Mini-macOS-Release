// SPDX-License-Identifier: BSD-2-Clause-Patent
// Foundation-only persistence for OPDTouchControl's user-facing kernel switches.

import Foundation

struct OPDControlPreferences {
    struct Snapshot: Equatable {
        let alsEnabled: Bool?
        let chargeLimitEnabled: Bool?
        let chargeLimitPercentage: Int?
    }

    private enum Key {
        static let alsEnabled = "OPDControlPreferences.alsEnabled"
        static let chargeLimitEnabled = "OPDControlPreferences.chargeLimitEnabled"
        static let chargeLimitPercentage = "OPDControlPreferences.chargeLimitPercentage"
    }

    private static let defaultChargeLimitPercentage = 80
    private let defaults: UserDefaults

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    func load() -> Snapshot {
        let savedPercentage = defaults.object(forKey: Key.chargeLimitPercentage) != nil
            ? Self.normalizeChargeLimitPercentage(defaults.integer(forKey: Key.chargeLimitPercentage))
            : nil
        return Snapshot(
            alsEnabled: defaults.object(forKey: Key.alsEnabled) as? Bool,
            chargeLimitEnabled: defaults.object(forKey: Key.chargeLimitEnabled) as? Bool,
            chargeLimitPercentage: savedPercentage
        )
    }

    func setAlsEnabled(_ enabled: Bool) {
        defaults.set(enabled, forKey: Key.alsEnabled)
    }

    func setChargeLimit(enabled: Bool, percentage: Int = Self.defaultChargeLimitPercentage) {
        defaults.set(enabled, forKey: Key.chargeLimitEnabled)
        defaults.set(Self.normalizeChargeLimitPercentage(percentage), forKey: Key.chargeLimitPercentage)
    }

    private static func normalizeChargeLimitPercentage(_ percentage: Int) -> Int {
        min(max(percentage, 60), 95)
    }
}
