// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

@MainActor
final class OPDMenuBarAutoHideController {
    private typealias MainConnFn = @convention(c) () -> Int32
    private typealias GetAutoHideFn = @convention(c) (Int32, UnsafeMutablePointer<UInt8>) -> Int32
    private typealias SetAutoHideFn = @convention(c) (Int32, UInt8) -> Int32

    private static let skyLightHandle: UnsafeMutableRawPointer? = dlopen(
        "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
        RTLD_LAZY
    )

    private static let mainConnFn: MainConnFn? = {
        guard let h = skyLightHandle, let s = dlsym(h, "SLSMainConnectionID") else { return nil }
        return unsafeBitCast(s, to: MainConnFn.self)
    }()

    private static let getAutoHideFn: GetAutoHideFn? = {
        guard let h = skyLightHandle, let s = dlsym(h, "SLSGetMenuBarAutohideEnabled") else { return nil }
        return unsafeBitCast(s, to: GetAutoHideFn.self)
    }()

    private static let setAutoHideFn: SetAutoHideFn? = {
        guard let h = skyLightHandle, let s = dlsym(h, "SLSSetMenuBarAutohideEnabled") else { return nil }
        return unsafeBitCast(s, to: SetAutoHideFn.self)
    }()

    private var state = DuoMenuBarAutoHideState()

    func reconcile(shouldAutoHide: Bool) {
        guard shouldAutoHide != state.isManaging, let current = Self.readSystemAutoHide() else { return }
        state.apply(shouldAutoHide: shouldAutoHide, current: current, write: Self.writeSystemAutoHide)
    }

    private static func readSystemAutoHide() -> Bool? {
        if let connFn = mainConnFn, let getFn = getAutoHideFn {
            var flag: UInt8 = 0
            if getFn(connFn(), &flag) == 0 {
                return flag != 0
            }
        }
        return nil
    }

    private static func writeSystemAutoHide(_ enabled: Bool) -> Bool {
        guard let connFn = mainConnFn, let setFn = setAutoHideFn else { return false }
        let rc = setFn(connFn(), enabled ? 1 : 0)
        if rc != 0 {
            OPDTouchLog.error("SLSSetMenuBarAutohideEnabled(\(enabled)) failed: rc=\(rc)")
        } else {
            OPDTouchLog.debug("Menu bar auto-hide set to \(enabled) by Duo side bar")
        }
        return rc == 0
    }
}
