// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import SwiftUI

/// Latch flags locally for one event. No global modifier-down event can outlive the panel.
@MainActor
final class DuoModifierPanel: ObservableObject {
    private var window: OPDTouchOverlayPanel?
    private var owner: pid_t?
    @Published private(set) var flags: CGEventFlags = []

    func toggle(rotation: Int) {
        if window != nil { hide(); return }
        guard let screen = opdBuiltinNSScreen(), let app = NSWorkspace.shared.frontmostApplication else { return }
        let bounds = screen.visibleFrame.insetBy(dx: 12, dy: 12)
        let size = CGSize(width: 284, height: 66)
        var frame = CGRect(x: bounds.midX - size.width / 2, y: bounds.minY, width: size.width, height: size.height)
        switch DuoDisplayTopologySignature.normalizeQuadrant(rotation) {
        case 90: frame.origin.x = bounds.maxX - size.width
        case 270: frame.origin.x = bounds.minX
        case 0: frame.origin.y = bounds.maxY - size.height
        default: break
        }
        let panel = OPDTouchOverlayPanel(contentRect: frame.integral)
        panel.contentView = OPDOverlayHostingView(rootView: ModifierButtons(panel: self))
        panel.level = .popUpMenu
        panel.onScrollOrGestureInterrupt = { [weak self] in self?.hide() }
        owner = app.processIdentifier
        window = panel
        panel.orderFrontRegardless()
    }

    func select(_ flag: CGEventFlags) {
        flags.formSymmetricDifference(flag)
    }

    func consume(for pid: pid_t, escape: Bool = false) -> CGEventFlags {
        defer { hide() }
        guard !escape, owner == pid, NSWorkspace.shared.frontmostApplication?.processIdentifier == pid,
              !IsSecureEventInputEnabled(), !OPDCurtainLockController.shared.isLocked else { return [] }
        return flags
    }

    func apply(to event: CGEvent, type: CGEventType) {
        guard let window else { return }
        guard owner == NSWorkspace.shared.frontmostApplication?.processIdentifier,
              !IsSecureEventInputEnabled(), !OPDCurtainLockController.shared.isLocked else { hide(); return }
        if type == .keyDown {
            if event.getIntegerValueField(.keyboardEventKeycode) == kVK_Escape { hide(); return }
        } else {
            let location = CoordHelper.quartzToCocoa(event.location)
            if window.frame.contains(location) { return }
            // A tap on the virtual keyboard will generate its own key event.
            if NSApp.windows.contains(where: { $0.isVisible && !$0.ignoresMouseEvents && $0.frame.contains(location) && $0.level >= .floating }) {
                return
            }
        }
        event.flags.formUnion(flags)
        hide()
    }

    func hide() {
        guard let window else { return }
        flags = []
        owner = nil
        self.window = nil
        window.orderOut(nil)
    }
}

private struct ModifierButtons: View {
    @ObservedObject var panel: DuoModifierPanel
    private let keys: [(String, CGEventFlags)] = [("⌘", .maskCommand), ("⌥", .maskAlternate),
                                                  ("⌃", .maskControl), ("⇧", .maskShift)]
    var body: some View {
        HStack(spacing: 6) {
            ForEach(keys, id: \.0) { label, flag in
                Button { panel.select(flag) } label: {
                    Text(label).font(.title2).frame(width: 46, height: 44)
                        .background(panel.flags.contains(flag) ? Color.accentColor : .clear,
                                    in: .rect(cornerRadius: 10))
                        .contentShape(Rectangle())
                }
            }
            Button { panel.hide() } label: { Image(systemName: "xmark").frame(width: 42, height: 44) }
        }
        .buttonStyle(.plain)
        .padding(8)
        .glassEffect(.regular, in: .rect(cornerRadius: 20))
    }
}
