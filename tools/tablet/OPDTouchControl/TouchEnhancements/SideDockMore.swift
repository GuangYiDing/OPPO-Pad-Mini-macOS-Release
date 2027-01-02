// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Carbon.HIToolbox
import SwiftUI

/// Keep focus in the user's app while choosing a keyboard or window action.
@MainActor
final class OPDSideDockMorePanel {
    private var panel: OPDTouchOverlayPanel?
    private var globalMonitor: Any?
    private var localMonitor: Any?

    func toggle(buttons: [DuoDesktopButton], rotation: Int, select: @escaping (DuoDesktopButton) -> Void) {
        if panel != nil {
            hide()
            return
        }
        guard let screen = opdBuiltinNSScreen() else { return }
        let visible = screen.visibleFrame.insetBy(dx: 10, dy: 10)
        let size = CGSize(width: 248, height: 16 + 44 * CGFloat(buttons.count))
        var frame = CGRect(origin: .zero, size: size)
        frame.origin = CGPoint(x: visible.midX - size.width / 2, y: visible.midY - size.height / 2)
        switch DuoDisplayTopologySignature.normalizeQuadrant(rotation) {
        case 90: frame.origin.x = visible.maxX - size.width
        case 180: frame.origin.y = visible.minY
        case 270: frame.origin.x = visible.minX
        default: frame.origin.y = visible.maxY - size.height
        }

        let window = OPDTouchOverlayPanel(contentRect: frame.integral)
        let view = MoreButtons(buttons: buttons) { [weak self, weak window] button in
            guard let self, let window, self.panel === window else { return }
            self.hide()
            select(button)
        }
        window.contentView = OPDOverlayHostingView(rootView: view)
        window.onScrollOrGestureInterrupt = { [weak self] in self?.hide() }
        window.level = .popUpMenu
        window.animationBehavior = .utilityWindow
        panel = window
        window.orderFrontRegardless()

        let events: NSEvent.EventTypeMask = [.leftMouseDown, .rightMouseDown, .otherMouseDown, .keyDown]
        // The panel does not activate this app, so Escape normally goes to the frontmost app.
        globalMonitor = NSEvent.addGlobalMonitorForEvents(matching: events) { [weak self] event in
            if event.type != .keyDown || event.keyCode == kVK_Escape { self?.hide() }
        }
        localMonitor = NSEvent.addLocalMonitorForEvents(matching: events) { [weak self] event in
            if event.type == .keyDown {
                if event.keyCode == kVK_Escape { self?.hide() }
            } else if event.window !== self?.panel {
                self?.hide()
            }
            return event
        }
    }

    func hide() {
        if let globalMonitor { NSEvent.removeMonitor(globalMonitor) }
        if let localMonitor { NSEvent.removeMonitor(localMonitor) }
        globalMonitor = nil
        localMonitor = nil
        panel?.orderOut(nil)
        panel = nil
    }
}

private struct MoreButtons: View {
    let buttons: [DuoDesktopButton]
    let select: (DuoDesktopButton) -> Void

    var body: some View {
        VStack(spacing: 0) {
            ForEach(buttons, id: \.self) { button in
                Button {
                    select(button)
                } label: {
                    Label(button.title, systemImage: button.symbolName)
                        .frame(maxWidth: .infinity, minHeight: 44, alignment: .leading)
                        .padding(.horizontal, 12)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
        }
        .padding(8)
        .glassEffect(.regular, in: .rect(cornerRadius: 22))
    }
}
