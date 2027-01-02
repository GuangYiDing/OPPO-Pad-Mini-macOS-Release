// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import ApplicationServices
import Carbon.HIToolbox

extension DuoSystemMenu {
    var title: String {
        switch self {
        case .clock: return OPDL10n.s(en: "Notification Center", zh: "通知中心")
        case .wifi: return "Wi-Fi"
        case .battery: return OPDL10n.s(en: "Battery", zh: "电池")
        }
    }
}

/// Resolve the macOS status items afresh on each tap. The native menu
/// agent can restart, and an ambiguous or missing identifier must fail closed.
actor OPDSideDockMenuBar {
    static let opener = OPDSideDockMenuBar()

    enum Failure: LocalizedError {
        case permission, protected, unavailable

        var errorDescription: String? {
            switch self {
            case .permission:
                return OPDL10n.s(en: "Allow Accessibility for OPD Control Center.",
                                 zh: "请为 OPD 控制中心开启辅助功能权限。")
            case .protected:
                return OPDL10n.s(en: "Unlock the screen and leave secure input first.",
                                 zh: "请先解锁屏幕并退出安全输入。")
            case .unavailable:
                return OPDL10n.s(en: "This system menu is unavailable.", zh: "系统菜单暂时不可用。")
            }
        }
    }

    private let pressGate = OPDSerialLatestTaskGate()

    @MainActor
    private static func menuBarAgentPID() throws -> pid_t {
        try Task.checkCancellation()
        guard AXIsProcessTrusted() else { throw Failure.permission }
        let session = OPDSessionLockSnapshot.fromCGSessionDictionary(CGSessionCopyCurrentDictionary() as? [String: Any])
        let dispatchGuard = DuoSystemMenuDispatchGuard(
            secureInputEnabled: IsSecureEventInputEnabled(),
            curtainLocked: OPDCurtainLockController.shared.isLocked,
            hardwareScreenOff: OPDCurtainLockController.shared.isHardwareScreenOff,
            onConsoleUnlocked: session == .valid(onConsole: true, screenIsLocked: false)
        )
        guard dispatchGuard.allowsDispatch else { throw Failure.protected }
        let agents = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.MenuBarAgent")
            .filter { !$0.isTerminated && $0.processIdentifier > 0 }
        guard agents.count == 1 else { throw Failure.unavailable }
        return agents[0].processIdentifier
    }

    nonisolated func reservePress() -> OPDSerialLatestTaskGate.Ticket {
        pressGate.reserve()
    }

    /// Synchronously cancels any in-flight menu-bar press.
    nonisolated func cancelAll() {
        pressGate.cancelAll()
    }

    /// Synchronously cancels reserved and in-flight menu-bar presses on hardware screen-off.
    nonisolated func handleHardwareScreenEdge(screenOff: Bool) {
        pressGate.handleHardwareScreenEdge(screenOff: screenOff)
    }

    nonisolated func press(_ item: DuoSystemMenu, ticket: OPDSerialLatestTaskGate.Ticket) async throws {
        try await pressGate.run(ticket: ticket) { [self] in
            try await self.performPressSerialized(item)
        }
    }

    private func performPressSerialized(_ item: DuoSystemMenu) async throws {
        let pid = try await Self.menuBarAgentPID()
        let root = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(root, 0.15)
        guard let bar = opdWindowElement(attribute(root, "AXExtrasMenuBar")) else { throw Failure.unavailable }
        var matches: [AXUIElement] = []
        collect(item, in: bar, depth: 0, matches: &matches)
        guard matches.count == 1 else { throw Failure.unavailable }
        let target = matches[0]
        var owner: pid_t = 0
        var names: CFArray?
        guard AXUIElementGetPid(target, &owner) == .success, owner == pid,
              attribute(target, kAXEnabledAttribute) as? Bool == true,
              AXUIElementCopyActionNames(target, &names) == .success,
              let actions = names as? [String],
              let action = [kAXPressAction, kAXShowMenuAction].first(where: actions.contains),
              try await Self.menuBarAgentPID() == pid else { throw Failure.unavailable }
        try Task.checkCancellation()
        let result = AXUIElementPerformAction(target, action as CFString)
        if opdMenuActionFailed(result) { throw Failure.unavailable }
    }

    private func attribute(_ element: AXUIElement, _ key: String) -> CFTypeRef? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, key as CFString, &value) == .success else { return nil }
        return value
    }

    private func collect(_ item: DuoSystemMenu, in parent: AXUIElement, depth: Int, matches: inout [AXUIElement]) {
        guard depth < 6, let children = attribute(parent, kAXChildrenAttribute) as? [AnyObject] else { return }
        for child in children {
            guard !Task.isCancelled, matches.count < 2 else { return }
            guard let element = opdWindowElement(child), let role = attribute(element, kAXRoleAttribute) as? String else { continue }
            if role == kAXGroupRole {
                collect(item, in: element, depth: depth + 1, matches: &matches)
            } else if (role == kAXMenuBarItemRole || role == kAXButtonRole),
                      attribute(element, kAXIdentifierAttribute) as? String == item.rawValue {
                matches.append(element)
            }
        }
    }
}
