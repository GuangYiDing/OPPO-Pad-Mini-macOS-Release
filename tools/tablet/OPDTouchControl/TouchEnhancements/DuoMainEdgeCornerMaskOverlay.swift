// SPDX-License-Identifier: BSD-2-Clause-Patent

import Cocoa
import CoreGraphics

// MARK: - Physical corners of the cropped built-in screen

/// The cut-out remains when the interactive bar is disconnected (including at lock).
/// Keep only the two inert masks in a separate space that rises with the lock screen.
@MainActor
final class DuoMainEdgeCornerMaskOverlay: NSObject {
    private var windows: [NSWindow] = []
    private var space: OPDLockScreenSpaceController?
    private var lastMask: DuoCornerMask?
    private var lastScale: CGFloat = 0

    func start() {
        NotificationCenter.default.addObserver(self, selector: #selector(update(_:)),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
        NSWorkspace.shared.notificationCenter.addObserver(self, selector: #selector(update(_:)),
            name: NSWorkspace.screensDidWakeNotification, object: nil)
        update()
    }

    func stop() {
        NotificationCenter.default.removeObserver(self)
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        removeWindows()
    }

    private func removeWindows() {
        for window in windows {
            space?.opdDetachPanel(window)
            window.orderOut(nil)
        }
        windows.removeAll()
        lastMask = nil
    }

    @objc func update(_ note: Notification? = nil) {
        let display = opdResolveBuiltinDisplayID()
        guard CGDisplayIsBuiltin(display) != 0,
              let screen = opdBuiltinNSScreen(displayID: display),
              (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == display,
              min(screen.frame.width, screen.frame.height) > 100,
              DuoHardwareSession.hasCameraStrip() else {
            removeWindows()
            return
        }
        let rotation = opdNormalizeRotationDeg(Int(CGDisplayRotation(display).rounded()))
        let mask = DuoCornerMask(frame: screen.frame, rotation: rotation)
        let scale = screen.backingScaleFactor
        guard mask != lastMask || scale != lastScale || DuoCornerMaskWindow.needsRebuild(windows) else { return }
        removeWindows()
        if space == nil {
            space = OPDLockScreenSpaceController(uuid: "org.unixnu.opd.duo-corners")
        }
        if space == nil || !show(mask, scale: scale, in: space) {
            removeWindows()
            space = nil
            OPDTouchLog.error("Duo corner lock space unavailable, using desktop panels")
            guard show(mask, scale: scale, in: nil) else {
                removeWindows()
                return
            }
        }
        lastMask = mask
        lastScale = scale
    }

    private func show(_ mask: DuoCornerMask, scale: CGFloat, in host: OPDLockScreenSpaceController?) -> Bool {
        let side = Int(ceil(mask.span * scale))
        for corner in mask.corners {
            let rect = mask.rect(for: corner)
            let window: NSWindow
            if let host {
                guard let panel = host.makeWindow(withContentRect: rect) else { return false }
                window = panel
            } else {
                window = NSPanel(contentRect: rect, styleMask: [.borderless, .nonactivatingPanel],
                                 backing: .buffered, defer: false)
            }
            DuoCornerMaskWindow.configure(window)
            let view = NSView(frame: CGRect(origin: .zero, size: rect.size))
            view.wantsLayer = true
            let pixels = mask.pixels(for: corner, side: side)
            let data = pixels.withUnsafeBytes { Data($0) }
            let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
            guard let provider = CGDataProvider(data: data as CFData),
                  let image = CGImage(width: side, height: side, bitsPerComponent: 8, bitsPerPixel: 32,
                                      bytesPerRow: side * 4, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGBitmapInfo(rawValue: info), provider: provider,
                                      decode: nil, shouldInterpolate: true, intent: .defaultIntent) else { return false }
            view.layer?.contentsScale = scale
            view.layer?.contents = image
            window.contentView = view
            window.setFrame(rect, display: false)
            if let host {
                guard host.opdAttachPanel(window) else {
                    window.orderOut(nil)
                    return false
                }
            } else {
                window.orderFrontRegardless()
            }
            windows.append(window)
        }
        return true
    }
}
