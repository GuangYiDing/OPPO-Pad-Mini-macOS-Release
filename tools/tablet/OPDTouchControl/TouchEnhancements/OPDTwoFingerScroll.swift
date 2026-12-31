// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import SwiftUI

/// Direct-touch (`kModeTouch = 1`) two-finger scroll-wheel consumer.
/// Receives touch frames through `OPDTouchSession` (`bridge.onDirectTouchFrame`,
/// no `ListenEvent` TCC required) and posts pixel-precise `CGEvent` scroll-wheel
/// events at the two-finger centroid for cross-platform apps (e.g. Avalonia, Qt,
/// Electron) that do not respond to macOS native touch pan gestures.
@MainActor
final class OPDTwoFingerScroll: ObservableObject, OPDTouchConsumer {
    private enum Keys {
        static let scope = "OPDDirectTwoFingerScrollScope"
        static let allowlist = "OPDDirectTwoFingerScrollAllowlist"
    }

    @Published var scope: OPDTwoFingerScrollScope = {
        let raw = UserDefaults.standard.string(forKey: Keys.scope) ?? ""
        return OPDTwoFingerScrollScope(rawValue: raw) ?? .off
    }() {
        didSet {
            guard scope != oldValue else { return }
            UserDefaults.standard.set(scope.rawValue, forKey: Keys.scope)
            if scope == .off {
                engine.reset()
            }
            settingsChanged?()
        }
    }

    @Published var allowlist: [String] = {
        if let saved = UserDefaults.standard.stringArray(forKey: Keys.allowlist) {
            return saved
        }
        return OPDTwoFingerScrollPolicy.defaultAllowlist
    }() {
        didSet {
            UserDefaults.standard.set(allowlist, forKey: Keys.allowlist)
            let formatted = OPDTwoFingerScrollPolicy.formatAllowlist(allowlist)
            if allowlistText != formatted {
                allowlistText = formatted
            }
        }
    }

    @Published var allowlistText: String = ""
    @Published private(set) var trusted = AXIsProcessTrusted()
    @Published private(set) var lastExternalAppBundleID: String = ""
    @Published private(set) var lastExternalAppName: String = ""

    var requested: Bool { scope != .off }
    let needsPointerAccess = false
    var settingsChanged: (() -> Void)?

    weak var keyboard: OPDKeyboardController?
    var isPointInsideOwnUI: ((NSPoint) -> Bool)?
    var scrollConfigProvider: (() -> OPDTwoFingerScrollConfig)?

    private var isActive = false
    private var engine = OPDTwoFingerScrollEngine()
    private var workspaceObserver: NSObjectProtocol?

    init() {
        allowlistText = OPDTwoFingerScrollPolicy.formatAllowlist(allowlist)
    }

    func startObservingFrontApp() {
        guard workspaceObserver == nil else { return }
        rememberFrontApp()
        workspaceObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let bundleID = app?.bundleIdentifier
            let appName = app?.localizedName
            MainActor.assumeIsolated {
                self?.recordExternalApp(bundleID: bundleID, localizedName: appName)
            }
        }
    }

    func stopObservingFrontApp() {
        if let obs = workspaceObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            workspaceObserver = nil
        }
    }

    func rememberFrontApp() {
        let app = NSWorkspace.shared.frontmostApplication
        recordExternalApp(bundleID: app?.bundleIdentifier, localizedName: app?.localizedName)
    }

    private func recordExternalApp(bundleID: String?, localizedName: String?) {
        guard let bundleID,
              !bundleID.isEmpty,
              bundleID.caseInsensitiveCompare(OPDTouchConstants.bundleID) != .orderedSame else {
            return
        }
        lastExternalAppBundleID = bundleID
        lastExternalAppName = localizedName ?? bundleID
    }

    func commitAllowlistText() {
        let normalized = OPDTwoFingerScrollPolicy.normalizeAllowlist(allowlistText)
        if normalized != allowlist {
            allowlist = normalized
        } else {
            allowlistText = OPDTwoFingerScrollPolicy.formatAllowlist(allowlist)
        }
    }

    func addBundleID(_ bundleID: String) {
        let trimmed = bundleID.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return }
        var updated = allowlist
        if !updated.contains(where: { $0.caseInsensitiveCompare(trimmed) == .orderedSame }) {
            updated.append(trimmed)
            allowlist = updated
        }
    }

    func resetAllowlistToDefaults() {
        allowlist = OPDTwoFingerScrollPolicy.defaultAllowlist
    }

    var hasUnsavedAllowlistEdits: Bool {
        OPDTwoFingerScrollPolicy.normalizeAllowlist(allowlistText) != allowlist
    }

    var canQuickAddLastExternalApp: Bool {
        guard !lastExternalAppBundleID.isEmpty else { return false }
        return !OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist,
            bundleID: lastExternalAppBundleID,
            allowlist: allowlist,
            ownBundleID: OPDTouchConstants.bundleID
        )
    }

    func update(available: Bool, directTouch: Bool, trusted: Bool) {
        if self.trusted != trusted { self.trusted = trusted }
        let enabled = available && directTouch && requested
        guard enabled != isActive else { return }
        isActive = enabled
        if !enabled {
            engine.reset()
        }
    }

    func receive(_ points: [OPDTouchPoint], in frame: CGRect) {
        guard isActive else { return }
        let config = scrollConfigProvider?() ?? OPDTwoFingerScrollConfig()
        let event = engine.process(
            points,
            config: config,
            isExcluded: { [weak self] pt in
                guard let self else { return false }
                if self.keyboard?.isVisible == true && self.keyboard?.containsScreenPoint(pt) == true {
                    return true
                }
                if self.isPointInsideOwnUI?(pt) == true {
                    return true
                }
                // Exclude all visible interactive Control Center windows (OPDPopoverView,
                // OPDMainWindow, OPDOnboardingWindowController, FullScreenHandle, etc.)
                // while keeping click-through overlays (`ignoresMouseEvents == true`) transparent.
                if NSApplication.shared.windows.contains(where: { $0.isVisible && !$0.ignoresMouseEvents && $0.frame.contains(pt) }) {
                    return true
                }
                return false
            },
            shouldAcceptAt: { [weak self] centroidAppKit in
                guard let self else { return false }
                let bundleID = self.targetBundleID(atAppKitPoint: centroidAppKit)
                return OPDTwoFingerScrollPolicy.shouldHandleApp(
                    scope: self.scope,
                    bundleID: bundleID,
                    allowlist: self.allowlist,
                    ownBundleID: OPDTouchConstants.bundleID
                )
            }
        )
        if let event {
            postScrollEvent(event)
        }
    }

    func cancelTouches() {
        // OPDTouchSession already enforces `waitForLift` through and including the
        // `count == 0` lift frame; reset cleanly (matching OPDSelectionBar/OPDWindowLayout)
        // so the next valid two-finger sequence is never stranded behind a stale lockout.
        engine.reset()
    }

    /// Resolves the owner bundle ID of the topmost visible window under `centroidAppKit`
    /// (called at most once per two-finger gesture start). Uses only window bounds/layer/PID
    /// so no Screen Recording permission is required.
    private func targetBundleID(atAppKitPoint pt: CGPoint) -> String? {
        let quartzPt = CoordHelper.cocoaToQuartz(pt)
        let frontApp = NSWorkspace.shared.frontmostApplication
        let ownPid = ProcessInfo.processInfo.processIdentifier
        let ownInteractiveWindowNumbers = Set(
            NSApplication.shared.windows
                .filter { $0.isVisible && !$0.ignoresMouseEvents }
                .map(\.windowNumber)
        )

        guard let rawWindows = CGWindowListCopyWindowInfo(
            [.optionOnScreenOnly, .excludeDesktopElements],
            kCGNullWindowID
        ) as? [[String: Any]] else {
            return OPDTwoFingerScrollPolicy.resolveTargetBundleID(
                atQuartzPoint: quartzPt,
                windows: nil,
                frontAppBundleID: frontApp?.bundleIdentifier,
                ownBundleID: OPDTouchConstants.bundleID
            )
        }

        var pidBundleCache: [Int32: String?] = [:]
        var candidates: [OPDTwoFingerScrollWindowCandidate] = []
        candidates.reserveCapacity(rawWindows.count)

        for info in rawWindows {
            let pid = (info[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value ?? 0
            let layer = (info[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            let alpha = (info[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1.0
            guard let bounds = info[kCGWindowBounds as String] as? NSDictionary,
                  let rect = CGRect(dictionaryRepresentation: bounds) else {
                continue
            }
            let winNumber = (info[kCGWindowNumber as String] as? NSNumber)?.intValue ?? 0
            let isOwnClickThrough = (pid == ownPid) && !ownInteractiveWindowNumbers.contains(winNumber)
            let bundleID: String?
            if let cached = pidBundleCache[pid] {
                bundleID = cached
            } else {
                let resolved = (pid == ownPid)
                    ? OPDTouchConstants.bundleID
                    : NSRunningApplication(processIdentifier: pid)?.bundleIdentifier
                pidBundleCache.updateValue(resolved, forKey: pid)
                bundleID = resolved
            }
            candidates.append(OPDTwoFingerScrollWindowCandidate(
                pid: pid,
                layer: layer,
                alpha: alpha,
                boundsQuartz: rect,
                bundleID: bundleID,
                isClickThrough: isOwnClickThrough
            ))
        }

        return OPDTwoFingerScrollPolicy.resolveTargetBundleID(
            atQuartzPoint: quartzPt,
            windows: candidates,
            frontAppBundleID: frontApp?.bundleIdentifier,
            ownBundleID: OPDTouchConstants.bundleID
        )
    }

    private func postScrollEvent(_ ev: OPDTwoFingerScrollEvent) {
        guard !IsSecureEventInputEnabled(), AXIsProcessTrusted() else {
            engine.reset()
            return
        }
        let quartzPt = CoordHelper.cocoaToQuartz(ev.centroidAppKit)
        guard let source = CGEventSource(stateID: .privateState) else { return }

        // On scroll start, align the pointer once to the finger centroid if it sits elsewhere
        // so WindowServer and cross-platform views (Avalonia/Qt/Electron) hit-test the pane
        // directly beneath the user's fingers. Tagged with syntheticEventTag so InputSourceMonitor
        // and SelectionMonitor ignore it.
        if ev.isScrollStart {
            let curQuartz = CoordHelper.cocoaToQuartz(NSEvent.mouseLocation)
            if hypot(curQuartz.x - quartzPt.x, curQuartz.y - quartzPt.y) > 24.0,
               let move = CGEvent(
                   mouseEventSource: source,
                   mouseType: .mouseMoved,
                   mouseCursorPosition: quartzPt,
                   mouseButton: .left
               ) {
                move.flags = []
                move.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
                move.post(tap: .cghidEventTap)
            }
        }

        guard let scroll = CGEvent(
            scrollWheelEvent2Source: source,
            units: .pixel,
            wheelCount: 2,
            wheel1: ev.deltaY,
            wheel2: ev.deltaX,
            wheel3: 0
        ) else {
            return
        }
        scroll.location = quartzPt
        scroll.setIntegerValueField(.eventSourceUserData, value: OPDTouchConstants.syntheticEventTag)
        scroll.post(tap: .cghidEventTap)
    }
}

private extension OPDTwoFingerScrollScope {
    var title: String {
        switch self {
        case .off:
            return OPDL10n.s(en: "Off", zh: "关闭")
        case .allowlist:
            return OPDL10n.s(en: "Allowlisted Apps", zh: "仅列表应用")
        case .allApps:
            return OPDL10n.s(en: "All Apps", zh: "所有应用")
        }
    }
}

struct OPDTwoFingerScrollSettings: View {
    @ObservedObject var enhancements: OPDTwoFingerScroll

    var body: some View {
        Section(OPDL10n.s(en: "Two-Finger Scroll (Direct Touch)", zh: "直触双指滚轮")) {
            Picker(
                OPDL10n.s(en: "Scroll-Wheel Synthesis", zh: "双指模拟滚轮"),
                selection: $enhancements.scope
            ) {
                ForEach(OPDTwoFingerScrollScope.allCases, id: \.self) { item in
                    Text(item.title).tag(item)
                }
            }
            Text(OPDL10n.s(
                en: "In direct touch mode, translate two-finger drag into scroll-wheel events for cross-platform apps (e.g. Avalonia / Qt / Electron). Use Allowlisted Apps to avoid double-scrolling native macOS apps.",
                zh: "直触模式下，将双指平行拖动转换为滚轮事件，适配 Avalonia / Qt / Electron 等跨平台应用。推荐使用「仅列表应用」以避免原生 macOS 应用双重滚动。"
            ))
            .font(.callout)
            .foregroundStyle(.secondary)

            if enhancements.scope == .allowlist {
                VStack(alignment: .leading, spacing: 6) {
                    Text(OPDL10n.s(
                        en: "Allowed Bundle IDs (comma-separated, supports prefix*)",
                        zh: "允许的 Bundle ID（逗号分隔，支持 prefix* 前缀匹配）"
                    ))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    TextField(
                        "2dust.v2rayN, com.tencent.xinWeChat",
                        text: $enhancements.allowlistText,
                        axis: .vertical
                    )
                    .textFieldStyle(.roundedBorder)
                    .autocorrectionDisabled()
                    .lineLimit(2...4)
                    .onSubmit {
                        enhancements.commitAllowlistText()
                    }
                    HStack(spacing: 8) {
                        if enhancements.hasUnsavedAllowlistEdits {
                            Button(OPDL10n.s(en: "Apply List", zh: "保存列表")) {
                                enhancements.commitAllowlistText()
                            }
                        }
                        if enhancements.canQuickAddLastExternalApp {
                            Button(OPDL10n.s(
                                en: "Add \(enhancements.lastExternalAppName)",
                                zh: "添加 \(enhancements.lastExternalAppName)"
                            )) {
                                enhancements.commitAllowlistText()
                                enhancements.addBundleID(enhancements.lastExternalAppBundleID)
                            }
                        }
                        Spacer()
                        if enhancements.allowlist != OPDTwoFingerScrollPolicy.defaultAllowlist {
                            Button(OPDL10n.s(en: "Reset List", zh: "恢复默认列表")) {
                                enhancements.resetAllowlistToDefaults()
                            }
                        }
                    }
                }
                .onDisappear {
                    enhancements.commitAllowlistText()
                }
            }

            if enhancements.requested && !enhancements.trusted {
                Button(OPDL10n.s(en: "Allow Accessibility Access…", zh: "开启辅助功能权限…")) {
                    OPDTouchSession.requestAccessibility()
                }
            }
        }
    }
}
