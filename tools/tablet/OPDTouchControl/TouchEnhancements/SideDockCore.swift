// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-AppKit preferences, shortcut ordering, menu-item matching, and
// menu-bar integration state for the hardware camera-side Duo bar.

import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

enum DuoDesktopButton: String, CaseIterable, Hashable, Sendable {
    case keyboard, touchMode, layouts, controlCenter, notifications, systemSettings, spotlight
    case missionControl, showDesktop, switchApp, dock, menuBar, previousSpace, nextSpace
    case modifiers, escape, tab, enter, backspace, space
    case copy, paste, cut, undo, redo, selectAll
    case screenshot, captureArea, recordScreen
    case playPause, previousTrack, nextTrack, mute, volumeDown, volumeUp
    case brightnessDown, brightnessUp, rotationLock, more, settings

    static let builtins = allCases.filter { $0 != .more && $0 != .settings }

    var holdAction: Self? {
        switch self {
        case .escape: return .showDesktop
        case .keyboard: return .modifiers
        default: return nil
        }
    }
}

struct OPDDockIndicators: Equatable, Sendable {
    var clock = true
    var wifi = true
    var battery = true

    var showsGauge: Bool { wifi || battery }

    private static let key = "Dock.FullScreen.Indicators"

    static func load(from defaults: UserDefaults = .standard) -> Self {
        let values = defaults.dictionary(forKey: key)
        return Self(clock: values?["clock"] as? Bool ?? true,
                    wifi: values?["wifi"] as? Bool ?? true,
                    battery: values?["battery"] as? Bool ?? true)
    }

    func save(in defaults: UserDefaults) {
        defaults.set(["clock": clock, "wifi": wifi, "battery": battery], forKey: Self.key)
    }
}

enum DuoButtonGroup: String, CaseIterable, Identifiable, Sendable {
    case upper, lower, menu
    var id: Self { self }
    var limit: Int {
        switch self {
        case .upper: return 3
        case .lower: return 2
        case .menu: return 6
        }
    }
}

struct DuoDesktopRail: Equatable, Sendable {
    private var groups: [DuoButtonGroup: [DuoDesktopButton]] = [:]
    var pinned: [DuoDesktopButton] { items(.upper) }
    // More is the permanent divider between the two banks of shortcuts.
    var buttons: [DuoDesktopButton] { pinned + [.more] + items(.lower) }
    var moreButtons: [DuoDesktopButton] { items(.menu) + [.settings] }

    init(selected: [DuoDesktopButton], lower: [DuoDesktopButton] = [], menu: [DuoDesktopButton] = []) {
        for (group, selection) in [(DuoButtonGroup.upper, selected), (.lower, lower), (.menu, menu)] {
            for button in selection where !contains(button) { setPinned(button, true, in: group) }
        }
    }

    func items(_ group: DuoButtonGroup) -> [DuoDesktopButton] { groups[group] ?? [] }
    func contains(_ button: DuoDesktopButton) -> Bool { groups.values.contains { $0.contains(button) } }

    mutating func setPinned(_ button: DuoDesktopButton, _ enabled: Bool, in group: DuoButtonGroup = .upper) {
        guard button != .more, button != .settings else { return }
        if enabled {
            guard !contains(button), items(group).count < group.limit else { return }
            groups[group, default: []].append(button)
        } else {
            groups[group]?.removeAll { $0 == button }
        }
    }

    mutating func move(_ button: DuoDesktopButton, to target: DuoDesktopButton, in group: DuoButtonGroup = .upper) {
        var ordered = items(group)
        guard button != target, let source = ordered.firstIndex(of: button),
              let destination = ordered.firstIndex(of: target) else { return }
        ordered.remove(at: source)
        ordered.insert(button, at: destination)
        groups[group] = ordered
    }

    func save(in defaults: UserDefaults) {
        defaults.set(pinned.map(\.rawValue), forKey: OPDSideDockDefaults.pinnedBuiltins)
        defaults.set(items(.lower).map(\.rawValue), forKey: OPDSideDockDefaults.bottomBuiltins)
        defaults.set(items(.menu).map(\.rawValue), forKey: OPDSideDockDefaults.menuBuiltins)
    }
}

struct OPDSideDockCoverage: Equatable {
    let keyboard: Bool
    private let coversMainActions: Bool

    init(rail: DuoDesktopRail? = nil, hideDuplicates: Bool = true) {
        let buttons = hideDuplicates ? (rail?.buttons ?? []) : []
        keyboard = buttons.contains(.keyboard)
        coversMainActions = buttons.contains(.touchMode) && buttons.contains(.controlCenter)
    }

    func showMainItem(metricsEnabled: Bool) -> Bool {
        metricsEnabled || !coversMainActions
    }

    func showKeyboard(external: Bool) -> Bool {
        !external && !keyboard
    }
}

enum OPDSideDockDefaults {
    static let dockEnabled = "Dock.Enabled"
    static let desktopEnabled = "Dock.Desktop.Enabled"
    static let lockScreenEnabled = "Dock.LockScreen.Enabled"
    static let pinnedBuiltins = "Dock.Desktop.PinnedBuiltins"
    static let bottomBuiltins = "Dock.Desktop.BottomBuiltins"
    static let menuBuiltins = "Dock.Desktop.MenuBuiltins"
    private static let defaultPins = ["touchMode", "layouts", "controlCenter"]
    static let hideDuplicateIcons = "Dock.Desktop.HideDuplicateIcons"
    static let autoDim = "Dock.AutoDim"
    static let burnInShift = "Dock.BurnInShift"
    static let autoHideMenuBarInLandscape = "Dock.LandscapeAutoHideMenuBar"

    static func desktopRail(in defaults: UserDefaults = .standard) -> DuoDesktopRail {
        let keys = defaults.stringArray(forKey: pinnedBuiltins) ?? defaultPins
        let lower = defaults.stringArray(forKey: bottomBuiltins) ?? ["escape", "keyboard"]
        let menu = defaults.stringArray(forKey: menuBuiltins) ?? ["spotlight", "missionControl", "captureArea", "rotationLock"]
        return DuoDesktopRail(selected: keys.compactMap(DuoDesktopButton.init(rawValue:)),
                              lower: lower.compactMap(DuoDesktopButton.init(rawValue:)),
                              menu: menu.compactMap(DuoDesktopButton.init(rawValue:)))
    }

    // Import only active hardware-bar preferences, once per Aqua user.
    static func prepare(
        _ defaults: UserDefaults,
        readDomain: (String) -> [String: Any]? = UserDefaults.standard.persistentDomain(forName:)
    ) {
        let migrated = "Dock.ImportedStandaloneSettings"
        if !defaults.bool(forKey: migrated) {
            let current = readDomain(OPDLegacyDock.standalone.identifier) ?? [:]
            let dock = readDomain(OPDLegacyDock.original.identifier) ?? [:]
            let values: [String: Any?] = [
                desktopEnabled: nil,
                hideDuplicateIcons: nil,
                dockEnabled: dock["OPDDuoDock.Enabled"],
                autoDim: dock["OPDDuoDock.AutoDimV3"]
            ]
            for (key, value) in values where defaults.object(forKey: key) == nil {
                if let imported = current[key] ?? value { defaults.set(imported, forKey: key) }
            }
            defaults.set(true, forKey: migrated)
        }
        defaults.register(defaults: [
            dockEnabled: true,
            desktopEnabled: true,
            lockScreenEnabled: true,
            hideDuplicateIcons: true,
            pinnedBuiltins: defaultPins,
            autoHideMenuBarInLandscape: true,
            autoDim: false,
            burnInShift: true
        ])
    }
}
