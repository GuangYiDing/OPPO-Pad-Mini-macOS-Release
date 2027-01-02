// SPDX-License-Identifier: BSD-2-Clause-Patent

import Cocoa
import CoreGraphics

struct DuoDockStatus: Equatable {
    var scene: DuoBarScene?
    var batteryPct: Int = 100
    var batteryKnown: Bool = false
    var isCharging: Bool = false
    var chargeLimitOn: Bool = false
    var wifiSignalBars: Int = 4
    var touchMode: UInt32 = 1
    var keyboardVisible: Bool = false
    var timeString: String = ""

    var wifiConnected: Bool { wifiSignalBars > 0 }

    var touchModeSymbol: String {
        switch touchMode {
        case 4: return "rectangle.and.hand.point.up.left.filled"
        case 2: return "cursorarrow"
        default: return "hand.point.up.left.fill"
        }
    }
}

struct DuoHitTarget: Equatable {
    let rect: CGRect // logical pixel coordinates (top-left origin)
    let action: DuoHardwareBarAction
}

/// Generates the pixels and corresponding logical hit regions together.
@MainActor
struct DuoBarRenderer {
    let sceneAlpha: CGFloat

    func renderLogicalFrame(
        logW: Int,
        logH: Int,
        status: DuoDockStatus,
        buttons: [DuoDesktopButton],
        indicators: OPDDockIndicators,
        dimmed: Bool,
        pixelShift: CGPoint,
        interactiveStatus: Bool,
        pressedActions: Set<DuoHardwareBarAction>,
        hoveredAction: DuoHardwareBarAction?,
        pointerTip: CGPoint?
    ) -> (pixels: [UInt32], targets: [DuoHitTarget]) {
        guard logW > 0, logH > 0 else { return ([], []) }
        let (pixelCount, overflow) = logW.multipliedReportingOverflow(by: logH)
        guard !overflow, pixelCount > 0 else { return ([], []) }

        let layout = DuoHardwareBarLayout(
            width: CGFloat(logW),
            height: CGFloat(logH),
            indicators: indicators,
            buttons: buttons,
            scene: interactiveStatus ? status.scene : nil,
            pixelShift: pixelShift
        )
        var logicalPixels = [UInt32](repeating: 0xFF000000, count: pixelCount)
        var newTargets: [DuoHitTarget]?

        logicalPixels.withUnsafeMutableBytes { rawBuf in
            guard let basePtr = rawBuf.baseAddress else { return }
            let cs = CGColorSpaceCreateDeviceRGB()
            let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
            guard let ctx = CGContext(
                data: basePtr,
                width: logW,
                height: logH,
                bitsPerComponent: 8,
                bytesPerRow: logW * 4,
                space: cs,
                bitmapInfo: bitmapInfo
            ) else { return }

            // Pure OLED black background (#000000)
            ctx.setFillColor(red: 0, green: 0, blue: 0, alpha: 1)
            ctx.fill(CGRect(x: 0, y: 0, width: logW, height: logH))

            // Flip to top-left origin so drawing matches logical touch & pointer coordinates 1:1
            ctx.translateBy(x: 0, y: CGFloat(logH))
            ctx.scaleBy(x: 1, y: -1)

            let glyphAlpha: CGFloat = dimmed ? 0.62 : 1.0
            newTargets = drawBar(
                ctx: ctx,
                w: CGFloat(logW),
                layout: layout,
                status: status,
                glyphAlpha: glyphAlpha,
                interactiveStatus: interactiveStatus,
                pressedActions: pressedActions,
                hoveredAction: hoveredAction
            )
            if let tip = pointerTip {
                drawVirtualPointer(ctx: ctx, tip: tip)
            }
        }

        guard let newTargets else { return ([], []) }
        return (logicalPixels, newTargets)
    }

    // MARK: - Bar Drawing (Vertical 120 x 1680 px & Horizontal 1680 x 120 px)

    private func drawBar(
        ctx: CGContext,
        w: CGFloat,
        layout: DuoHardwareBarLayout,
        status: DuoDockStatus,
        glyphAlpha: CGFloat,
        interactiveStatus: Bool,
        pressedActions: Set<DuoHardwareBarAction>,
        hoveredAction: DuoHardwareBarAction?
    ) -> [DuoHitTarget] {
        var targets: [DuoHitTarget] = []

        func isPressed(_ action: DuoHardwareBarAction) -> Bool {
            pressedActions.contains(action)
        }

        func isHovered(_ action: DuoHardwareBarAction) -> Bool {
            hoveredAction == action && !pressedActions.contains(action)
        }

        // 1. Independent status slots: Time, Wi-Fi, Battery (display-only on lock screen)
        if let slot = layout.clock {
            if interactiveStatus {
                targets.append(DuoHitTarget(rect: slot.hitRect, action: slot.action))
                drawSlotHalo(ctx: ctx, slot: slot, pressed: isPressed(slot.action), hovered: isHovered(slot.action))
            }
            let timeStr = status.timeString.isEmpty ? "--:--" : status.timeString
            let font = NSFont.monospacedDigitSystemFont(ofSize: layout.isVertical ? 28 : 34, weight: .semibold)
            let maxW: CGFloat = layout.isVertical ? (w - 8) : 160
            drawCenteredText(
                ctx: ctx,
                text: timeStr,
                font: font,
                color: NSColor(white: 1.0, alpha: 0.95 * glyphAlpha),
                center: slot.center,
                maxWidth: maxW
            )
        }

        if let slot = layout.wifi {
            if interactiveStatus {
                targets.append(DuoHitTarget(rect: slot.hitRect, action: slot.action))
                drawSlotHalo(ctx: ctx, slot: slot, pressed: isPressed(slot.action), hovered: isHovered(slot.action))
            }
            drawWifiIndicator(
                ctx: ctx,
                center: slot.center,
                pointSize: 38 * layout.wifiScale,
                signalBars: status.wifiSignalBars,
                alpha: glyphAlpha
            )
        }

        if let slot = layout.battery {
            if interactiveStatus {
                targets.append(DuoHitTarget(rect: slot.hitRect, action: slot.action))
                drawSlotHalo(ctx: ctx, slot: slot, pressed: isPressed(slot.action), hovered: isHovered(slot.action))
            }
            drawMenuBarBattery(
                ctx: ctx,
                center: slot.center,
                scale: layout.batteryScale,
                status: status,
                alpha: glyphAlpha
            )
        }

        // 2. Quick shortcut buttons split cleanly around the center front-camera punch-hole.
        let buttonHaloR = layout.buttonHaloRadius
        let activeHaloR = max(10, buttonHaloR - 6)
        for slot in layout.buttons {
            let action = slot.action
            let symbol: String
            var opacity = glyphAlpha
            switch action {
            case .shortcut(let button):
                symbol = button == .touchMode ? status.touchModeSymbol : button.symbolName
            case .scene(let index, let revision):
                guard let scene = status.scene, scene.revision == revision, scene.symbols.indices.contains(index) else { continue }
                symbol = scene.symbols[index]
                opacity *= sceneAlpha
            default:
                continue
            }
            if interactiveStatus {
                drawGlassHighlight(ctx: ctx, center: slot.center, radius: buttonHaloR - 2, alpha: opacity)
            }
            let pressed = isPressed(action)
            if pressed {
                drawPressedHalo(ctx: ctx, center: slot.center, radius: buttonHaloR)
            } else if isHovered(action) {
                drawHoverHalo(ctx: ctx, center: slot.center, radius: buttonHaloR)
            }
            let isActive = (action == .shortcut(.keyboard) && status.keyboardVisible)
            if isActive {
                ctx.saveGState()
                ctx.setFillColor(red: 0.25, green: 0.62, blue: 1.0, alpha: 0.28 * glyphAlpha)
                ctx.fillEllipse(in: CGRect(x: slot.center.x - activeHaloR, y: slot.center.y - activeHaloR,
                                           width: activeHaloR * 2, height: activeHaloR * 2))
                ctx.restoreGState()
            }
            if drawButtonIcon(
                ctx: ctx,
                symbol: symbol,
                center: slot.center,
                alpha: (pressed ? 1.0 : 0.92) * opacity,
                highlighted: isActive
            ) {
                targets.append(DuoHitTarget(rect: slot.hitRect, action: action))
            }
        }

        return targets
    }

    // MARK: - Drawing Primitives

    private static let glassGradient = CGGradient(
        colorSpace: CGColorSpaceCreateDeviceRGB(),
        colorComponents: [0.85, 0.92, 1, 0.16, 0.70, 0.80, 1, 0.045],
        locations: nil, count: 2
    )

    private func drawGlassHighlight(ctx: CGContext, center: CGPoint, radius: CGFloat, alpha: CGFloat) {
        guard let gradient = Self.glassGradient else { return }
        let bounds = CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2)
        ctx.saveGState()
        ctx.setAlpha(alpha)
        ctx.addEllipse(in: bounds)
        ctx.clip()
        ctx.drawLinearGradient(gradient, start: CGPoint(x: center.x, y: bounds.minY),
                               end: CGPoint(x: center.x, y: bounds.maxY), options: [])
        ctx.setStrokeColor(red: 1, green: 1, blue: 1, alpha: 0.15)
        ctx.setLineWidth(2)
        ctx.strokeEllipse(in: bounds)
        ctx.restoreGState()
    }

    private func drawSlotHalo(ctx: CGContext, slot: DuoStatusSlot, pressed: Bool, hovered: Bool) {
        let alpha: CGFloat
        if pressed {
            alpha = 0.24
        } else if hovered {
            alpha = 0.13
        } else {
            return
        }
        ctx.saveGState()
        ctx.setFillColor(red: 1, green: 1, blue: 1, alpha: alpha)
        let rect = CGRect(
            x: slot.center.x - slot.haloSize.width * 0.5,
            y: slot.center.y - slot.haloSize.height * 0.5,
            width: slot.haloSize.width,
            height: slot.haloSize.height
        )
        if slot.isCapsuleHalo {
            let corner = min(min(rect.width, rect.height) * 0.5, 22)
            ctx.addPath(CGPath(roundedRect: rect, cornerWidth: corner, cornerHeight: corner, transform: nil))
            ctx.fillPath()
        } else {
            ctx.fillEllipse(in: rect)
        }
        ctx.restoreGState()
    }

    private func drawHoverHalo(ctx: CGContext, center: CGPoint, radius: CGFloat) {
        ctx.saveGState()
        ctx.setFillColor(red: 1, green: 1, blue: 1, alpha: 0.13)
        ctx.fillEllipse(in: CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2))
        ctx.restoreGState()
    }

    private func drawPressedHalo(ctx: CGContext, center: CGPoint, radius: CGFloat) {
        ctx.saveGState()
        ctx.setFillColor(red: 1, green: 1, blue: 1, alpha: 0.24)
        ctx.fillEllipse(in: CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2))
        ctx.restoreGState()
    }

    private func drawWifiIndicator(ctx: CGContext, center: CGPoint, pointSize: CGFloat, signalBars: Int, alpha: CGFloat) {
        let spec = DuoWifiIndicatorSpec(signalBars: signalBars)
        let color = NSColor(white: 1.0, alpha: spec.alphaScale * alpha)
        if let variableValue = spec.variableValue {
            let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: .bold)
                .applying(.init(hierarchicalColor: color))
            if let img = NSImage(systemSymbolName: spec.symbolName, variableValue: variableValue, accessibilityDescription: nil)?
                .withSymbolConfiguration(cfg) {
                drawImageCentered(ctx: ctx, image: img, size: img.size, center: center, alpha: 1.0)
                return
            }
        }
        drawSFSymbol(ctx: ctx, name: spec.symbolName, pointSize: pointSize, weight: .bold, color: color, center: center)
    }

    private func drawVirtualPointer(ctx: CGContext, tip: CGPoint) {
        ctx.saveGState()
        ctx.translateBy(x: tip.x, y: tip.y)
        let path = CGMutablePath()
        path.move(to: CGPoint(x: 0, y: 0))
        path.addLine(to: CGPoint(x: 0, y: 31))
        path.addLine(to: CGPoint(x: 7.5, y: 24))
        path.addLine(to: CGPoint(x: 13.0, y: 35.5))
        path.addLine(to: CGPoint(x: 17.5, y: 33.2))
        path.addLine(to: CGPoint(x: 12.2, y: 22.0))
        path.addLine(to: CGPoint(x: 22.5, y: 22.0))
        path.closeSubpath()

        ctx.setLineJoin(.round)
        ctx.setLineCap(.round)
        ctx.setLineWidth(4.4)
        ctx.setStrokeColor(red: 1, green: 1, blue: 1, alpha: 0.98)
        ctx.addPath(path)
        ctx.strokePath()

        ctx.setFillColor(red: 0.04, green: 0.04, blue: 0.04, alpha: 1.0)
        ctx.addPath(path)
        ctx.fillPath()
        ctx.restoreGState()
    }

    private func drawMenuBarBattery(ctx: CGContext, center: CGPoint, scale: CGFloat,
                                    status: DuoDockStatus, alpha: CGFloat) {
        let spec = DuoBatteryIndicatorSpec(batteryPct: status.batteryPct, batteryKnown: status.batteryKnown,
                                           isCharging: status.isCharging)
        let tint: NSColor
        switch spec.tone {
        case .charging: tint = .white
        case .critical: tint = .systemRed
        case .low: tint = .systemYellow
        case .normal: tint = .white
        case .unknown: tint = .lightGray
        }
        let pointSize = DuoHardwareBarLayout.batteryPointSize * scale
        let detailScale = pointSize / 29
        let body = CGPoint(x: center.x - 2 * detailScale, y: center.y)
        let base: NSColor
        if spec.showsProportionalFill {
            // Dimmed base so the bright clipped fill below reads as the charge level.
            // Charging already shipped this look; a known discharging battery gets it too.
            base = NSColor(white: 0.56, alpha: alpha)
        } else {
            base = tint.withAlphaComponent(alpha)
        }
        drawSFSymbol(ctx: ctx, name: spec.symbolName, pointSize: pointSize, weight: .semibold,
                     color: base, center: center)
        // Use the same symbol twice, clipping the bright layer to the current charge.
        // At 29 pt the visible battery body is 38 px wide, excluding the terminal.
        if spec.showsProportionalFill {
            let width = 38 * detailScale
            ctx.saveGState()
            ctx.clip(to: CGRect(x: body.x - width / 2, y: body.y - pointSize,
                                width: width * spec.fraction, height: pointSize * 2))
            drawSFSymbol(ctx: ctx, name: spec.symbolName, pointSize: pointSize, weight: .semibold,
                         color: tint.withAlphaComponent(alpha), center: center)
            ctx.restoreGState()
        }
        let threeDigits = spec.labelText.count == 3
        let size: CGFloat = status.isCharging ? (threeDigits ? 12 : 15) : (threeDigits ? 15 : 17)
        let font = NSFont.monospacedDigitSystemFont(ofSize: size * detailScale, weight: .bold)
        let textWidth = (spec.labelText as NSString).size(withAttributes: [.font: font]).width
        let boltSpace: CGFloat = status.isCharging ? (threeDigits ? 9 : 11) * detailScale : 0
        drawCenteredText(ctx: ctx, text: spec.labelText, font: font,
                         color: status.batteryKnown || status.isCharging ? .black : .white,
                         center: CGPoint(x: body.x - boltSpace / 2, y: body.y), maxWidth: 36 * detailScale)
        if status.isCharging {
            drawSFSymbol(ctx: ctx, name: "bolt.fill", pointSize: (threeDigits ? 10 : 12) * detailScale,
                         weight: .bold, color: .black,
                         center: CGPoint(x: body.x + textWidth / 2 + detailScale, y: body.y))
        }
    }

    @discardableResult
    private func drawButtonIcon(
        ctx: CGContext,
        symbol: String,
        center: CGPoint,
        alpha: CGFloat,
        highlighted: Bool
    ) -> Bool {
        let color = highlighted
            ? NSColor(red: 0.40, green: 0.78, blue: 1.0, alpha: alpha)
            : NSColor(white: 1.0, alpha: alpha)
        return drawSFSymbol(ctx: ctx, name: symbol, pointSize: 38, weight: .medium, color: color, center: center)
    }

    @discardableResult
    private func drawSFSymbol(ctx: CGContext, name: String, pointSize: CGFloat, weight: NSFont.Weight,
                              color: NSColor, center: CGPoint) -> Bool {
        let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
            .applying(.init(paletteColors: [color]))
        guard let img = NSImage(systemSymbolName: name, accessibilityDescription: nil)?.withSymbolConfiguration(cfg),
              img.size.width > 0, img.size.height > 0 else { return false }
        drawImageCentered(ctx: ctx, image: img, size: img.size, center: center, alpha: 1.0)
        return true
    }

    private func drawImageCentered(ctx: CGContext, image: NSImage, size: CGSize, center: CGPoint, alpha: CGFloat) {
        guard size.width > 0, size.height > 0 else { return }
        NSGraphicsContext.saveGraphicsState()
        let nsCtx = NSGraphicsContext(cgContext: ctx, flipped: true)
        NSGraphicsContext.current = nsCtx
        let rect = CGRect(x: center.x - size.width * 0.5, y: center.y - size.height * 0.5, width: size.width, height: size.height)
        image.draw(in: rect, from: .zero, operation: .sourceOver, fraction: alpha, respectFlipped: true, hints: nil)
        NSGraphicsContext.restoreGraphicsState()
    }

    private func drawCenteredText(ctx: CGContext, text: String, font: NSFont, color: NSColor, center: CGPoint, maxWidth: CGFloat) {
        NSGraphicsContext.saveGraphicsState()
        let nsCtx = NSGraphicsContext(cgContext: ctx, flipped: true)
        NSGraphicsContext.current = nsCtx
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let str = NSAttributedString(string: text, attributes: attrs)
        let sz = str.size()
        let drawW = min(sz.width, maxWidth)
        let rect = CGRect(x: center.x - drawW * 0.5, y: center.y - sz.height * 0.5, width: drawW, height: sz.height)
        str.draw(in: rect)
        NSGraphicsContext.restoreGraphicsState()
    }
}
