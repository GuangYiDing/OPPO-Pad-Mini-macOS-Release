// SPDX-License-Identifier: BSD-2-Clause-Patent
// Coordinates the hardware Duo strip, presenting each target map with its pixels.

import Cocoa
import CoreGraphics

@MainActor
final class OPDHardwareDuoBarClient {
    private let hardware = DuoHardwareSession()
    private lazy var input = DuoBarInput(client: self, hardware: hardware)
    // A disabled overlay can reuse its connection. Retire callbacks from both
    // the previous overlay and any previous connection.
    private(set) var sessionGeneration: UInt64 = 0
    private(set) var overlayVisible = false

    var barPx: Int { hardware.barPx }
    var panelW: Int { hardware.panelW }
    var panelH: Int { hardware.panelH }
    var strideBytes: Int { hardware.strideBytes }

    /// The kernel's `present` only writes the pipe address, which the DPU latches at the
    /// next vsync; a blit does not wait for that latch. A blit that lands less than one
    /// frame after the previous present can therefore hit the buffer the panel is still
    /// scanning (a press-state re-render right after a layout present, or the 120 Hz
    /// pointer re-renders, are the usual ways to get there) and shows as tearing. 60 Hz
    /// is the panel's lowest scan rate, so presents spaced one 60 Hz frame plus a margin
    /// apart always have a vsync between them. Frames that arrive inside a closed window
    /// replace the waiting one; the newest frame presents when the window opens.
    private static let minPresentInterval: TimeInterval = 1.0 / 60.0 + 0.002
    private var lastPresentTime: TimeInterval = 0
    private var pendingPicture: PendingPicture?
    private var redrawAfterLatch = false
    private var presentation = DuoPresentationQueue()

    /// A finished frame waiting for the present window to open.
    private struct PendingPicture {
        var pixels: [UInt32]
        var targets: [DuoHitTarget]
        var rotationDeg: Int
        var fadeRevision: UInt64?
        var hadPointer: Bool
    }

    private var sceneAlpha: CGFloat = 1
    private var lastStatus = DuoDockStatus()
    private var lastButtons: [DuoDesktopButton] = []
    private var lastIndicators = OPDDockIndicators()
    private(set) var lastRotationDeg: Int = 270
    private var lastDimmed: Bool = false
    private var lastBurnInStep: Int? = nil

    var focusRevision: () -> UInt64 = { 0 }
    weak var modifiers: DuoModifierPanel?
    var onAction: ((DuoHardwareBarAction) -> Void)?
    var onInteraction: (() -> Void)?
    var onPresentFailed: (() -> Void)?
    var onPresentedTargetsChanged: (() -> Void)?
    var hasPresentedLayout: Bool { overlayVisible && !presentation.layoutChanged }
    var hasPendingPresentation: Bool { pendingPicture != nil }
    var presentedTargets: [DuoHitTarget] { hasPresentedLayout ? input.hitTargets : [] }

    var isConnected: Bool { hardware.isConnected }
    var isInteracting: Bool { input.isInteracting }

    func connectIfAvailable(enableMouseBridge: Bool = true) -> Bool {
        if isConnected {
            setMouseEdgeBridgeEnabled(enableMouseBridge)
            return true
        }
        guard hardware.connect(onTouchAvailable: { [weak self] in
            self?.input.drainTouches()
        }) else { return false }
        sessionGeneration &+= 1
        guard input.connect(enableMouseBridge: enableMouseBridge) else {
            disconnect()
            return false
        }
        return true
    }

    func setMouseEdgeBridgeEnabled(_ enabled: Bool) {
        input.setMouseEdgeBridgeEnabled(enabled)
    }

    func disconnect() {
        input.disconnect()
        invalidatePresentation()
        lastBurnInStep = nil
        hardware.disconnect()
    }

    func disableOverlay() {
        invalidatePresentation()
        input.disableOverlay()
        guard isConnected else { return }
        if !hardware.disableOverlay() { disconnect() }
    }

    private func invalidatePresentation() {
        sessionGeneration &+= 1
        pendingPicture = nil
        redrawAfterLatch = false
        presentation.invalidate()
        overlayVisible = false
    }

    @discardableResult
    func renderAndPresent(
        status: DuoDockStatus,
        buttons: [DuoDesktopButton],
        indicators: OPDDockIndicators,
        rotationDeg: Int,
        dimmed: Bool,
        burnInStep: Int? = nil,
        interactiveStatus: Bool = true,
        allowMouseEdgeBridge: Bool = true
    ) -> Bool {
        guard isConnected else {
            overlayVisible = false
            input.setHitTargets([])
            return false
        }
        let rotated = rotationDeg != lastRotationDeg
        let layoutChanged = (!overlayVisible && !presentation.waitingForLatch) || rotated
            || input.interactiveStatus != interactiveStatus
            || lastButtons != buttons || lastIndicators != indicators || lastStatus.scene != status.scene
        let fadeIn = overlayVisible && !rotated && status.scene?.symbols.isEmpty == false
            && lastStatus.scene?.symbols != status.scene?.symbols
            && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
        guard input.prepareForFrame(
            rotated: rotated, layoutChanged: layoutChanged,
            interactiveStatus: interactiveStatus, allowMouseEdgeBridge: allowMouseEdgeBridge
        ) else {
            disconnect()
            return false
        }
        if layoutChanged { sceneAlpha = fadeIn ? 0.65 : 1 }
        lastStatus = status
        lastButtons = buttons
        lastIndicators = indicators
        lastRotationDeg = rotationDeg
        lastDimmed = dimmed
        lastBurnInStep = burnInStep
        if presentation.waitingForLatch && !layoutChanged {
            // Keep the target map paired with its submitted pixels. Replay the latest status after latch.
            redrawAfterLatch = true
            return true
        }
        redrawAfterLatch = false

        let (logW, logH) = DuoHardwareOrientation.logicalSize(panelW: panelW, barPx: barPx, rotationDeg: rotationDeg)
        let pixelShift = burnInStep.map {
            DuoBurnInShift.offset(step: $0, width: CGFloat(logW), height: CGFloat(logH))
        } ?? .zero
        let pointerTip = input.pointerTip
        let rendered = renderLogicalFrame(
            logW: logW,
            logH: logH,
            status: status,
            buttons: buttons,
            indicators: indicators,
            dimmed: dimmed && pointerTip == nil,
            pixelShift: pixelShift,
            interactiveStatus: interactiveStatus,
            pressedActions: input.pressedActions,
            hoveredAction: input.hoveredAction,
            pointerTip: pointerTip
        )
        let logicalPixels = rendered.pixels
        guard !logicalPixels.isEmpty else { disconnect(); return false }
        // A symbol can fail or recover on a status/press redraw. Treat a changed
        // set of tappable targets as a layout change, invalidate active presses,
        // and wait for its latch.
        let targetsChanged = !layoutChanged && DuoHitTarget.actionsChanged(from: input.hitTargets, to: rendered.targets)
        if targetsChanged {
            let hadPressed = !input.pressedActions.isEmpty
            guard input.cancelForLayoutChange() else { disconnect(); return false }
            if hadPressed { redrawAfterLatch = true }
        }
        presentation.enqueue(layoutChanged: layoutChanged || targetsChanged)
        pendingPicture = PendingPicture(
            pixels: logicalPixels,
            targets: rendered.targets,
            rotationDeg: rotationDeg,
            fadeRevision: sceneAlpha < 1 ? status.scene?.revision : nil,
            hadPointer: pointerTip != nil
        )
        return presentPendingPicture()
    }

    private func schedulePendingPicture(after delay: TimeInterval) {
        guard !presentation.scheduled else { return }
        let ticket = presentation.schedule()
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.presentation.dequeue(ticket), self.isConnected, self.pendingPicture != nil else { return }
            let newLayout = self.presentation.layoutChanged
            if !self.presentPendingPicture() {
                self.onPresentFailed?()
            } else if newLayout && self.hasPresentedLayout {
                self.onPresentedTargetsChanged?()
            }
        }
    }

    /// Writes the newest finished frame and presents it, or — inside the closed
    /// anti-tearing window — schedules the write for when the window opens.
    @discardableResult
    private func presentPendingPicture() -> Bool {
        guard isConnected else {
            pendingPicture = nil
            overlayVisible = false
            input.setHitTargets([])
            return false
        }
        guard let picture = pendingPicture else { return true }
        if presentation.scheduled { return true }
        let elapsed = ProcessInfo.processInfo.systemUptime - lastPresentTime
        if overlayVisible && elapsed < Self.minPresentInterval {
            schedulePendingPicture(after: Self.minPresentInterval - elapsed)
            return true
        }

        let layoutChanged = presentation.layoutChanged
        if !presentation.waitingForLatch {
            let result = hardware.submit(pixels: picture.pixels, rotationDeg: picture.rotationDeg)
            if result == .busy && presentation.retryBusyFrame() {
                schedulePendingPicture(after: Self.minPresentInterval)
                return true
            }
            guard result == .success else { disconnect(); return false }
            presentation.submitted()
            lastPresentTime = ProcessInfo.processInfo.systemUptime
        }
        if presentation.waitingForLatch {
            // Keep the previous hit map retired until the new pipe address actually latched.
            let result = hardware.layoutReady()
            if result == .busy && presentation.retryBusyFrame() {
                schedulePendingPicture(after: Self.minPresentInterval)
                return true
            }
            guard result == .success, input.cancelPendingPresses() else { disconnect(); return false }
        }
        pendingPicture = nil
        presentation.invalidate()
        input.setHitTargets(picture.targets)
        overlayVisible = true
        if layoutChanged, let scene = lastStatus.scene {
            let visible = picture.targets.compactMap { target -> String? in
                guard case .scene(let index, _) = target.action else { return nil }
                return scene.symbols[index]
            }
            OPDTouchLog.debug("Duo scene presented: \(visible.joined(separator: ","), privacy: .public)")
        }
        if let revision = picture.fadeRevision {
            finishSceneFade(revision: revision)
        }
        if redrawAfterLatch || (picture.hadPointer && input.pointerTip == nil) {
            redrawAfterLatch = false
            rerenderForPressState()
        }
        return isConnected
    }

    /// Two short brightness steps on the new symbols only. Never replay a
    /// previous bitmap or publish targets from an obsolete scene.
    private func finishSceneFade(revision: UInt64) {
        let currentSession = sessionGeneration
        let steps: [(TimeInterval, CGFloat)] = [(0.04, 0.87), (0.08, 1)]
        for (delay, alpha) in steps {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                guard let self, self.sessionGeneration == currentSession, self.overlayVisible, self.isConnected,
                      self.lastStatus.scene?.revision == revision, self.sceneAlpha < alpha else { return }
                self.sceneAlpha = alpha
                self.rerenderForPressState()
            }
        }
    }

    func renderLogicalFrame(
        logW: Int,
        logH: Int,
        status: DuoDockStatus,
        buttons: [DuoDesktopButton],
        indicators: OPDDockIndicators,
        dimmed: Bool,
        pixelShift: CGPoint = .zero,
        interactiveStatus: Bool = true,
        pressedActions: Set<DuoHardwareBarAction> = [],
        hoveredAction: DuoHardwareBarAction? = nil,
        pointerTip: CGPoint? = nil
    ) -> (pixels: [UInt32], targets: [DuoHitTarget]) {
        DuoBarRenderer(sceneAlpha: sceneAlpha).renderLogicalFrame(
            logW: logW, logH: logH, status: status, buttons: buttons, indicators: indicators,
            dimmed: dimmed, pixelShift: pixelShift, interactiveStatus: interactiveStatus,
            pressedActions: pressedActions, hoveredAction: hoveredAction, pointerTip: pointerTip
        )
    }

    func rerenderForPressState() {
        let previous = presentedTargets.compactMap(\.shortcut)
        let ok = renderAndPresent(
            status: lastStatus,
            buttons: lastButtons,
            indicators: lastIndicators,
            rotationDeg: lastRotationDeg,
            dimmed: lastDimmed,
            burnInStep: lastBurnInStep,
            interactiveStatus: input.interactiveStatus,
            allowMouseEdgeBridge: input.allowMouseEdgeBridge
        )
        if !ok {
            onPresentFailed?()
        } else if previous != presentedTargets.compactMap(\.shortcut) {
            onPresentedTargetsChanged?()
        }
    }
}
