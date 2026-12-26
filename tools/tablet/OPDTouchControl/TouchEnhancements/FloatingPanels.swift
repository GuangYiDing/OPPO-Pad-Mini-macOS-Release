// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import QuartzCore
import Carbon.HIToolbox

// MARK: - Non-Activating Floating Panel (Instant Pass-Through Dismiss on Scroll/Gesture)

final class OPDTouchOverlayPanel: NSPanel {
    var onScrollOrGestureInterrupt: (() -> Void)?

    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        self.isFloatingPanel = true
        self.level = .floating
        self.hidesOnDeactivate = false
        self.isOpaque = false
        self.backgroundColor = .clear
        self.hasShadow = true
        self.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient]
        self.ignoresMouseEvents = false
    }

    override func sendEvent(_ event: NSEvent) {
        switch event.type {
        case .scrollWheel, .beginGesture, .magnify, .smartMagnify, .rotate:
            onScrollOrGestureInterrupt?()
            return
        case .directTouch:
            if event.touches(matching: .touching, in: nil).count >= 2 {
                onScrollOrGestureInterrupt?()
                return
            }
        default:
            break
        }
        super.sendEvent(event)
    }

    override func scrollWheel(with event: NSEvent) {
        onScrollOrGestureInterrupt?()
    }
}

// MARK: - Native Apple Liquid Glass Surface (Single Default: Clear Untinted Liquid Glass)

final class LiquidGlassSurfaceView: NSView {
    private let contentHost = NSView()
    private var glassView: NSView?
    private var fallbackBackdrop: NSVisualEffectView?

    var currentCornerRadius: CGFloat = 22 {
        didSet { applyCornerRadius() }
    }

    var contentContainer: NSView { contentHost }

    init(frame: NSRect, cornerRadius: CGFloat) {
        self.currentCornerRadius = cornerRadius
        super.init(frame: frame)
        self.wantsLayer = true
        self.layer?.backgroundColor = NSColor.clear.cgColor
        self.autoresizingMask = [.width, .height]

        contentHost.wantsLayer = true
        contentHost.layer?.backgroundColor = NSColor.clear.cgColor
        contentHost.layer?.masksToBounds = true
        contentHost.autoresizingMask = [.width, .height]

        if #available(macOS 26.0, *) {
            let g = NSGlassEffectView(frame: bounds)
            g.style = .regular
            g.cornerRadius = cornerRadius
            g.tintColor = nil // Pure untinted Apple Liquid Glass matching macOS 26/27 native menus
            g.clipsToBounds = true
            g.autoresizingMask = [.width, .height]
            contentHost.frame = g.bounds
            g.contentView = contentHost
            addSubview(g)
            glassView = g
        } else {
            let ve = NSVisualEffectView(frame: bounds)
            ve.material = .hudWindow
            ve.blendingMode = .behindWindow
            ve.state = .active
            ve.maskImage = Self.roundedMaskImage(cornerRadius: cornerRadius)
            ve.wantsLayer = true
            ve.layer?.cornerRadius = cornerRadius
            ve.layer?.masksToBounds = true
            ve.autoresizingMask = [.width, .height]
            contentHost.frame = ve.bounds
            ve.addSubview(contentHost)
            addSubview(ve)
            fallbackBackdrop = ve
        }
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    private func applyCornerRadius() {
        if #available(macOS 26.0, *), let g = glassView as? NSGlassEffectView {
            g.cornerRadius = currentCornerRadius
        } else if let ve = fallbackBackdrop {
            ve.maskImage = Self.roundedMaskImage(cornerRadius: currentCornerRadius)
            ve.layer?.cornerRadius = currentCornerRadius
        }
    }

    private static func roundedMaskImage(cornerRadius r: CGFloat) -> NSImage {
        let edge = ceil(r * 2 + 2)
        let size = NSSize(width: edge, height: edge)
        let img = NSImage(size: size, flipped: false) { rect in
            NSColor.clear.setFill()
            rect.fill()
            NSColor.black.setFill()
            NSBezierPath(roundedRect: rect, xRadius: r, yRadius: r).fill()
            return true
        }
        img.capInsets = NSEdgeInsets(top: r, left: r, bottom: r, right: r)
        img.resizingMode = .stretch
        return img
    }
}

// MARK: - Touch-Safe Interactive Control

class OPDOverlayButton: NSView {
    var onTap: (() -> Void)?
    var onMultiTouchCancel: (() -> Void)?

    var isPressed = false {
        didSet {
            if oldValue != isPressed { needsDisplay = true }
        }
    }
    private var lastDirectTouchTime: TimeInterval = 0
    private var activeTouchIdentity: (any NSObjectProtocol & NSCopying)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        self.allowedTouchTypes = [.direct]
        self.wantsLayer = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func touchesBegan(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            activeTouchIdentity = nil
            isPressed = false
            onMultiTouchCancel?()
            return
        }
        guard let t = event.touches(matching: .began, in: self).first else { return }
        guard bounds.contains(t.location(in: self)) else { return }
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        activeTouchIdentity = t.identity
        isPressed = true
    }

    override func touchesMoved(with event: NSEvent) {
        if event.touches(matching: .touching, in: nil).count >= 2 {
            activeTouchIdentity = nil
            isPressed = false
            onMultiTouchCancel?()
            return
        }
        guard let id = activeTouchIdentity,
              let t = event.touches(matching: .moved, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        isPressed = bounds.insetBy(dx: -12, dy: -12).contains(t.location(in: self))
    }

    override func touchesEnded(with event: NSEvent) {
        guard let id = activeTouchIdentity,
              let t = event.touches(matching: .ended, in: self).first(where: { $0.identity.isEqual(id) }) else { return }
        let inside = bounds.insetBy(dx: -12, dy: -12).contains(t.location(in: self))
        activeTouchIdentity = nil
        isPressed = false
        lastDirectTouchTime = ProcessInfo.processInfo.systemUptime
        if inside {
            onTap?()
        }
    }

    override func touchesCancelled(with event: NSEvent) {
        activeTouchIdentity = nil
        isPressed = false
    }

    override func mouseDown(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        isPressed = true
    }

    override func mouseDragged(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 { return }
        let pt = convert(event.locationInWindow, from: nil)
        isPressed = bounds.insetBy(dx: -12, dy: -12).contains(pt)
    }

    override func mouseUp(with event: NSEvent) {
        if ProcessInfo.processInfo.systemUptime - lastDirectTouchTime < 0.32 {
            isPressed = false
            return
        }
        let pt = convert(event.locationInWindow, from: nil)
        let inside = bounds.insetBy(dx: -12, dy: -12).contains(pt)
        isPressed = false
        if inside {
            onTap?()
        }
    }
}

// MARK: - Pill & Sheet Item Controls

private final class PillTextButton: OPDOverlayButton {
    let titleText: String
    private static let font = NSFont.systemFont(ofSize: 14, weight: .regular)

    init(title: String, onTap: @escaping () -> Void) {
        self.titleText = title
        super.init(frame: .zero)
        self.onTap = onTap
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override var intrinsicContentSize: NSSize {
        let textW = (titleText as NSString).size(withAttributes: [.font: Self.font]).width
        return NSSize(width: max(50, ceil(textW + 24)), height: 40)
    }

    override func draw(_ dirtyRect: NSRect) {
        if isPressed {
            let r = bounds.insetBy(dx: 2, dy: 4)
            NSColor.labelColor.withAlphaComponent(0.09).setFill()
            NSBezierPath(roundedRect: r, xRadius: r.height / 2, yRadius: r.height / 2).fill()
        }
        let attrs: [NSAttributedString.Key: Any] = [
            .font: Self.font,
            .foregroundColor: NSColor.labelColor.withAlphaComponent(0.92)
        ]
        let sz = (titleText as NSString).size(withAttributes: attrs)
        let tr = NSRect(
            x: floor((bounds.width - sz.width) / 2),
            y: floor((bounds.height - sz.height) / 2) + 0.5,
            width: ceil(sz.width),
            height: ceil(sz.height)
        )
        (titleText as NSString).draw(in: tr, withAttributes: attrs)
    }
}

// MARK: - Compact Liquid Glass Pill Action Bar Controller

struct MenuAction {
    let title: String
    let symbol: String
    let keepOpenAfterTap: Bool
    let action: () -> Void
}

final class ActionBarController {
    private let pillHeight: CGFloat = 40

    private let panel: OPDTouchOverlayPanel
    private let glassSurface: LiquidGlassSurfaceView
    private let pillStack: NSStackView

    private var hideTimer: Timer?
    private var showGeneration: Int = 0

    var onScrollOrGestureInterrupt: (() -> Void)?
    var isVisible: Bool { panel.isVisible }

    init() {
        let initialRect = NSRect(x: 0, y: 0, width: 240, height: pillHeight)
        panel = OPDTouchOverlayPanel(contentRect: initialRect)
        glassSurface = LiquidGlassSurfaceView(frame: initialRect, cornerRadius: pillHeight / 2)

        pillStack = NSStackView()
        pillStack.orientation = .horizontal
        pillStack.alignment = .centerY
        pillStack.spacing = 0
        pillStack.edgeInsets = NSEdgeInsets(top: 0, left: 8, bottom: 0, right: 8)
        pillStack.wantsLayer = true
        pillStack.translatesAutoresizingMaskIntoConstraints = false

        let host = glassSurface.contentContainer
        host.addSubview(pillStack)

        NSLayoutConstraint.activate([
            pillStack.centerXAnchor.constraint(equalTo: host.centerXAnchor),
            pillStack.centerYAnchor.constraint(equalTo: host.centerYAnchor)
        ])

        panel.contentView = glassSurface
        panel.onScrollOrGestureInterrupt = { [weak self] in
            self?.hideImmediately()
            self?.onScrollOrGestureInterrupt?()
        }
    }

    func showPill(
        nearCocoaPoint pt: NSPoint,
        isExactSelectionBounds: Bool,
        pillActions: [MenuAction]
    ) {
        guard !pillActions.isEmpty else { return }
        hideTimer?.invalidate()
        hideTimer = nil

        showGeneration += 1
        let gen = showGeneration

        clearButtons()

        let cancelOnMulti: () -> Void = { [weak self] in
            self?.hideImmediately()
            self?.onScrollOrGestureInterrupt?()
        }

        var totalW: CGFloat = 16
        for item in pillActions {
            let btn = PillTextButton(title: item.title) { [weak self] in
                guard let self, self.showGeneration == gen, self.panel.isVisible, !IsSecureEventInputEnabled() else { return }
                item.action()
                if item.keepOpenAfterTap {
                    self.resetAutoHideTimer()
                } else {
                    self.hideImmediately()
                }
            }
            btn.onMultiTouchCancel = cancelOnMulti
            btn.translatesAutoresizingMaskIntoConstraints = false
            let sz = btn.intrinsicContentSize
            NSLayoutConstraint.activate([
                btn.widthAnchor.constraint(equalToConstant: sz.width),
                btn.heightAnchor.constraint(equalToConstant: pillHeight)
            ])
            pillStack.addArrangedSubview(btn)
            totalW += sz.width
        }

        pillStack.isHidden = false
        pillStack.alphaValue = 1
        glassSurface.currentCornerRadius = pillHeight / 2

        let barSize = NSSize(width: max(ceil(totalW), 108), height: pillHeight)
        let screen = CoordHelper.screenContaining(cocoaPoint: pt)
        let vf = screen.visibleFrame

        let yOffsetAbove: CGFloat = isExactSelectionBounds ? 18 : 36
        let yOffsetBelow: CGFloat = isExactSelectionBounds ? 18 : 30

        var x = pt.x - barSize.width / 2
        var y = pt.y + yOffsetAbove
        if y + barSize.height > vf.maxY - 8 {
            y = pt.y - barSize.height - yOffsetBelow
        }
        x = max(vf.minX + 10, min(x, vf.maxX - barSize.width - 10))
        y = max(vf.minY + 10, min(y, vf.maxY - barSize.height - 10))

        let targetFrame = NSRect(origin: NSPoint(x: round(x), y: round(y)), size: barSize)
        panel.setFrame(targetFrame, display: true)
        panel.invalidateShadow()

        if !panel.isVisible {
            panel.alphaValue = 0.0
            panel.orderFrontRegardless()
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.15
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                panel.animator().alphaValue = 1.0
            }, completionHandler: { [weak self] in
                guard let self, self.showGeneration == gen else { return }
                self.panel.alphaValue = 1.0
                self.panel.invalidateShadow()
            })
        } else {
            panel.alphaValue = 1.0
            panel.orderFrontRegardless()
        }

        OPDTouchLog.debug("showPill gen=\(gen) frame=(\(Int(targetFrame.origin.x)),\(Int(targetFrame.origin.y)),\(Int(targetFrame.width))x\(Int(targetFrame.height)))")
        resetAutoHideTimer()
    }

    private func resetAutoHideTimer() {
        hideTimer?.invalidate()
        hideTimer = Timer.scheduledTimer(withTimeInterval: 9.0, repeats: false) { [weak self] _ in
            self?.hideImmediately()
        }
    }

    private func clearButtons() {
        for button in pillStack.arrangedSubviews {
            pillStack.removeArrangedSubview(button)
            button.removeFromSuperview()
        }
    }

    func hideImmediately() {
        // Drop action closures holding a selection as soon as the pill closes.
        clearButtons()
        showGeneration += 1
        hideTimer?.invalidate()
        hideTimer = nil
        if panel.isVisible {
            panel.orderOut(nil)
            panel.alphaValue = 1.0
        }
    }

    func contains(cocoaPoint pt: NSPoint) -> Bool {
        panel.isVisible && panel.frame.insetBy(dx: -4, dy: -4).contains(pt)
    }
}
