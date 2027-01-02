// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit

/// Configures the inert physical corner-mask windows for the cropped built-in
/// display so they remain visible on the panel while staying excluded from
/// macOS screenshots, screen sharing, and mouse hit-testing.
@MainActor
enum DuoCornerMaskWindow {
    static let level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 4)
    static let collectionBehavior: NSWindow.CollectionBehavior = [
        .canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle,
    ]

    static func configure(_ window: NSWindow) {
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        window.ignoresMouseEvents = true
        // Physical edge decoration only: omit from macOS screenshots and screen sharing.
        window.sharingType = .none
        window.canBecomeVisibleWithoutLogin = true
        window.hidesOnDeactivate = false
        window.level = level
        window.collectionBehavior = collectionBehavior
    }

    static func needsRebuild(_ windows: [NSWindow]) -> Bool {
        windows.isEmpty || windows.contains(where: { !$0.isVisible || $0.sharingType != .none })
    }
}
