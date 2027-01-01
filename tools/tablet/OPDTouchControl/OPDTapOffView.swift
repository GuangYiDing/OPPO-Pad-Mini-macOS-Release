// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDTapOffView.swift: a double tap on an empty place of the menu bar turns the screen off, like the power key.
//
// The fingers come from OPDTouchBridge, which hears the touch screen anyway. What counts is decided in OPDTapOff.h. The driver turns the screen off
// and looks at the setting itself (kern.opd2515.screen_off). While the switch is off, nothing is looked at.

import AppKit
import ApplicationServices
import Darwin
import SwiftUI

/// Asks macOS what is at one place of the screen. Only on its own queue: an answer may take a moment.
private final class OPDTapOffLook: @unchecked Sendable {
    private let queue = DispatchQueue(label: "org.unixnu.opd-tap-off", qos: .userInitiated)

    private func menuBar(at point: CGPoint) -> Bool {
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] else { return false }
        var all: [OpdTapWindow] = []
        for one in list {
            guard let level = one[kCGWindowLayer as String] as? Int,
                  let bounds = one[kCGWindowBounds as String] as? NSDictionary,
                  let frame = CGRect(dictionaryRepresentation: bounds as CFDictionary) else { continue }
            all.append(OpdTapWindow(level: Int32(level), x: Double(frame.minX), y: Double(frame.minY), w: Double(frame.width), h: Double(frame.height)))
        }
        return opdTapOnMenuBar(all, Int32(all.count), CGWindowLevelForKey(.mainMenuWindow), CGWindowLevelForKey(.popUpMenuWindow), Double(point.x), Double(point.y)) != 0
    }

    private func value(_ element: AXUIElement, _ name: String) -> CFTypeRef? {
        var found: CFTypeRef?
        return AXUIElementCopyAttributeValue(element, name as CFString, &found) == .success ? found : nil
    }

    /// Is there none of this program's titles? false also when one of them does not say where it is.
    private func noTitle(of program: pid_t, at point: CGPoint) -> Bool {
        let app = AXUIElementCreateApplication(program)
        AXUIElementSetMessagingTimeout(app, 0.3)
        guard let bar = value(app, kAXMenuBarAttribute), CFGetTypeID(bar) == AXUIElementGetTypeID(),
              let titles = value(bar as! AXUIElement, kAXChildrenAttribute) as? [AXUIElement], !titles.isEmpty else { return false }
        return titles.allSatisfy { title in
            var place = CGPoint.zero, size = CGSize.zero
            guard let p = value(title, kAXPositionAttribute), CFGetTypeID(p) == AXValueGetTypeID(), AXValueGetValue(p as! AXValue, .cgPoint, &place),
                  let s = value(title, kAXSizeAttribute), CFGetTypeID(s) == AXValueGetTypeID(), AXValueGetValue(s as! AXValue, .cgSize, &size) else { return false }
            return point.x < place.x || point.x >= place.x + size.width
        }
    }

    /// nil = no answer. menus: the program whose menus the bar shows, only while this app is in front. The bar then answers this app with "failure"
    /// wherever no symbol is, at a title as well as at an empty place (macOS 27.3), so the titles themselves are asked where they are.
    private func role(at point: CGPoint, menus: pid_t?) -> String? {
        let system = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(system, 0.3)
        var found: AXUIElement?
        let answer = AXUIElementCopyElementAtPosition(system, Float(point.x), Float(point.y), &found)
        if answer == .failure, let menus, menus != getpid(), noTitle(of: menus, at: point) { return kAXMenuBarRole }
        guard answer == .success, let hit = found else {
            opdKbdPerfLog("[tap-off] no answer: \(answer.rawValue)")
            return nil
        }
        var role: CFTypeRef?
        AXUIElementCopyAttributeValue(hit, kAXRoleAttribute as CFString, &role)
        return role as? String
    }

    /// A double tap was there. A moment later, so that whatever it has opened is there.
    func doubleTap(at point: CGPoint, menus: pid_t?) {
        queue.asyncAfter(deadline: .now() + 0.15) {
            guard self.menuBar(at: point) else { return }
            let role = self.role(at: point, menus: menus)
            guard opdTapElement(role) != 0 else {
                opdKbdPerfLog("[tap-off] \(role ?? "?"): not an empty place")
                return
            }
            var off: Int32 = 1
            let done = sysctlbyname("kern.opd2515.screen_off", nil, nil, &off, MemoryLayout<Int32>.size) == 0
            opdKbdPerfLog("[tap-off] screen off\(done ? "" : ": the driver refused")")
        }
    }
}

@MainActor
final class OPDTapOffWatcher {
    private let look = OPDTapOffLook()
    private var taps = OpdTapOff()

    /// Also a screen that shows the same picture: AppKit counts the two as one.
    private var onlyOurScreen: Bool {
        var count: UInt32 = 0
        return CGGetOnlineDisplayList(0, nil, &count) == .success && count == 1
    }

    /// The first finger down, or the last one up. x, y: 0 to 1 from the top left. touchMode: the fingers point directly. With a second screen it is
    /// not sure what lies at that place, so nothing happens then.
    func finger(down: Bool, x: Double, y: Double, several: Bool, time: CFTimeInterval, touchMode: Bool) {
        guard OPDTuneStore.shared[.touchOff] == 1, touchMode, let size = NSScreen.screens.first?.frame.size else {
            taps = OpdTapOff()
            return
        }
        let place = CGPoint(x: x * size.width, y: y * size.height)
        if down {
            opdTapDown(&taps, time, Double(place.x), Double(place.y))
        } else if opdTapUp(&taps, time, Double(place.x), Double(place.y), several ? 1 : 0) != 0, onlyOurScreen, AXIsProcessTrusted() {
            look.doubleTap(at: place, menus: NSApp.isActive ? NSWorkspace.shared.menuBarOwningApplication?.processIdentifier : nil)
        }
    }
}

struct OPDTapOffRow: View {
    @Binding var isOn: Bool
    @State private var allowed = AXIsProcessTrusted()

    var body: some View {
        Toggle(OPDL10n.s(en: "Double-tap the menu bar to turn the screen off", zh: "双击菜单栏空白处熄屏"), isOn: $isOn)
            .onAppear { allowed = AXIsProcessTrusted() }
            .onChange(of: isOn) { allowed = AXIsProcessTrusted() }
        if isOn && !allowed {
            Text(OPDL10n.s(
                en: "Does nothing yet: this app lacks the Accessibility permission. If it is listed there already, remove it with the minus button and add it again.",
                zh: "现在还不起作用：控制中心没有「辅助功能」权限。如果列表里已经有它，先用减号删掉，再重新加上。"
            ))
            .foregroundStyle(.red)
            Button(OPDL10n.s(en: "Allow Accessibility Access…", zh: "开启辅助功能权限…")) { OPDTouchSession.requestAccessibility() }
                .task {   // only while this is on the page
                    while !Task.isCancelled && !allowed {
                        try? await Task.sleep(for: .seconds(1))
                        allowed = AXIsProcessTrusted()
                    }
                }
        }
        Text(OPDL10n.s(
            en: "Double-tap an empty part of the menu bar with a finger, in touch mode. It does the same as the power key. Needs the Accessibility permission that the on-screen keyboard uses. Does nothing while an external display is connected, and in the first 15 seconds after the screen was lit. While this is on, any program can turn the screen off within a second of a touch.",
            zh: "触控模式下，用手指双击菜单栏的空白处，效果和按电源键一样。需要屏幕键盘所用的「辅助功能」权限。接着外接屏时、屏幕点亮后的 15 秒内不起作用。打开以后，在你碰过屏幕后的一秒内，别的程序也能让屏幕熄灭。"
        ))
        .font(.caption)
        .foregroundStyle(.secondary)
    }
}
