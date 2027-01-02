// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real AppKit + SkyLight regression test for DuoCornerMaskWindow.
// Links directly against production DuoCornerMaskWindow.swift.

import AppKit
import Foundation
import ObjectiveC

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private final class StubMaskWindow: NSWindow {
    var stubVisible = false
    override var isVisible: Bool { stubVisible }
}

private func querySLSSharingState(windowNumber: Int) -> UInt32? {
    guard let wid = UInt32(exactly: windowNumber), wid > 0,
          let sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY),
          let mainSym = dlsym(sl, "SLSMainConnectionID"),
          let getSym = dlsym(sl, "SLSGetWindowSharingState") else {
        return nil
    }
    typealias MainConnFn = @convention(c) () -> Int32
    typealias GetSharingFn = @convention(c) (Int32, UInt32, UnsafeMutablePointer<UInt32>) -> Int32
    let mainConn = unsafeBitCast(mainSym, to: MainConnFn.self)
    let getSharing = unsafeBitCast(getSym, to: GetSharingFn.self)
    var state: UInt32 = .max
    guard getSharing(mainConn(), wid, &state) == 0 else { return nil }
    return state
}

@MainActor
private func verifyConfigured(_ window: NSWindow, label: String, checkedSLS: inout Int) {
    check(window.sharingType != .none, "\(label): unconfigured AppKit window should default to capturable")
    let beforeSLS = querySLSSharingState(windowNumber: window.windowNumber)
    if let beforeSLS {
        check(beforeSLS != 0, "\(label): unconfigured SkyLight sharing state should be capturable, got 0")
    }
    DuoCornerMaskWindow.configure(window)
    check(window.sharingType == .none, "\(label): corner mask must set sharingType = .none to stay out of screenshots")
    check(!window.isOpaque, "\(label): non-opaque")
    check(window.backgroundColor == .clear, "\(label): clear background")
    check(!window.hasShadow, "\(label): no shadow")
    check(window.ignoresMouseEvents, "\(label): click-through")
    check(window.canBecomeVisibleWithoutLogin, "\(label): lock-screen eligible")
    check(!window.hidesOnDeactivate, "\(label): stays visible when app deactivates")
    check(window.level == DuoCornerMaskWindow.level, "\(label): overlay level")
    check(window.collectionBehavior == DuoCornerMaskWindow.collectionBehavior, "\(label): collection behavior")
    window.orderFrontRegardless()
    defer { window.orderOut(nil) }
    check(window.isVisible, "\(label): confirm the mask is on screen before checking sharing")
    check(window.sharingType == .none, "\(label): showing the mask must keep capture disabled")
    if let slsState = querySLSSharingState(windowNumber: window.windowNumber) {
        check(slsState == 0, "\(label): SkyLight sharing state must be kCGWindowSharingNone (0), got \(slsState)")
        checkedSLS += 1
    } else if beforeSLS != nil {
        check(false, "\(label): lost SkyLight sharing state after showing the window")
    }
}

@MainActor
private func runAll() {
    let rect = NSRect(x: 0, y: 0, width: 72, height: 72)
    var checkedSLS = 0

    // 1. Desktop fallback NSPanel path.
    let panel = NSPanel(
        contentRect: rect,
        styleMask: [.borderless, .nonactivatingPanel],
        backing: .buffered,
        defer: false
    )
    verifyConfigured(panel, label: "NSPanel", checkedSLS: &checkedSLS)

    // 2. Lock-screen AXVWindow path (when AccessibilityVisuals is present on macOS).
    let axvPath = "/System/Library/PrivateFrameworks/AccessibilitySupport.framework/Versions/A/Frameworks/AccessibilityVisuals.framework/AccessibilityVisuals"
    var checkedAXV = false
    if dlopen(axvPath, RTLD_LAZY) != nil,
       let axvClass = NSClassFromString("AXVWindow") as? NSWindow.Type {
        let axvWindow = axvClass.init(
            contentRect: rect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        verifyConfigured(axvWindow, label: "AXVWindow", checkedSLS: &checkedSLS)
        checkedAXV = true
    }

    // 3. Rebuild guard must detect missing, hidden, or capturable windows (single and paired).
    check(DuoCornerMaskWindow.needsRebuild([]), "empty window list needs rebuild")
    let okStub = StubMaskWindow(
        contentRect: rect,
        styleMask: [.borderless],
        backing: .buffered,
        defer: true
    )
    let stub = StubMaskWindow(
        contentRect: rect,
        styleMask: [.borderless],
        backing: .buffered,
        defer: true
    )
    DuoCornerMaskWindow.configure(okStub)
    DuoCornerMaskWindow.configure(stub)
    okStub.stubVisible = true
    stub.stubVisible = true
    check(!DuoCornerMaskWindow.needsRebuild([okStub, stub]), "paired visible non-capturable masks do not need rebuild")
    stub.stubVisible = false
    check(DuoCornerMaskWindow.needsRebuild([okStub, stub]), "one hidden mask in pair needs rebuild")
    stub.stubVisible = true
    stub.sharingType = .readOnly
    check(DuoCornerMaskWindow.needsRebuild([okStub, stub]), "capturable sharingType drift in pair needs rebuild")

    if failures > 0 {
        fputs("FAILED: duo_corner_mask_window_test (\(failures) failures)\n", stderr)
        exit(1)
    }
    if checkedSLS == 0 {
        print("SKIP: SkyLight sharing state unavailable. AppKit checks only.")
    }
    print("PASS: duo_corner_mask_window_test (NSPanel + AXVWindow=\(checkedAXV) + SLS=\(checkedSLS) + needsRebuild)")
}

@main
struct DuoCornerMaskWindowTestMain {
    static func main() {
        let _ = NSApplication.shared
        MainActor.assumeIsolated {
            runAll()
        }
    }
}
