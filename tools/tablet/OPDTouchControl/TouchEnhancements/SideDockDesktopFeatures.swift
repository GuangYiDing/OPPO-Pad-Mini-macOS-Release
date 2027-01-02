// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

extension OPDSideDockController {
    convenience init(isLoginWindowSession: Bool = (geteuid() < 500)) {
        let services = isLoginWindowSession ? nil : DuoDesktopServices(
            cancelMenu: OPDSideDockMenuBar.opener.cancelAll,
            setMenuAutoHide: OPDMenuBarAutoHideController().reconcile(shouldAutoHide:),
            retireLegacyApps: OPDLegacyDock.retireInstalledApps
        )
        self.init(isLoginWindowSession: isLoginWindowSession, desktopServices: services) { focus, modifiers in
            TouchBarContextKeys(focus: focus, modifiers: modifiers, video: SafariVideoBridge())
        }
    }
}
