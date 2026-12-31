// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit two-finger scroll-wheel state machine and app-allowlist policy
// for Direct Touch mode (kModeTouch = 1). Shared by:
//   - OPDTwoFingerScroll (OPDTouchConsumer in OPDTouchControl.app)
//   - Host-side Gate C unit tests (tests/two_finger_scroll_swift_test.swift)

import CoreGraphics
import Foundation

/// Controls which applications receive userspace two-finger scroll-wheel synthesis
/// in Direct Touch mode (kModeTouch = 1). Default is `.off` so native AppKit
/// `NSScrollView` apps are never double-scrolled unless the user opts in.
enum OPDTwoFingerScrollScope: String, CaseIterable, Equatable, Sendable {
    case off
    case allowlist
    case allApps
}

/// Pure snapshot of one on-screen window entry from `CGWindowListCopyWindowInfo`
/// (front-to-back Z-order), used to resolve which app owns the surface under
/// the two-finger centroid without coupling Z-order policy to AppKit.
struct OPDTwoFingerScrollWindowCandidate: Equatable, Sendable {
    let pid: Int32
    let layer: Int
    let alpha: Double
    let boundsQuartz: CGRect
    let bundleID: String?
    /// True for non-interactive click-through overlays (such as own HUD panels
    /// with `ignoresMouseEvents == true`) that must not occlude apps beneath them.
    let isClickThrough: Bool

    init(
        pid: Int32,
        layer: Int,
        alpha: Double = 1.0,
        boundsQuartz: CGRect,
        bundleID: String?,
        isClickThrough: Bool = false
    ) {
        self.pid = pid
        self.layer = layer
        self.alpha = alpha
        self.boundsQuartz = boundsQuartz
        self.bundleID = bundleID
        self.isClickThrough = isClickThrough
    }
}

enum OPDTwoFingerScrollPolicy {
    /// Conservative default allowlist of cross-platform apps (Avalonia / Qt)
    /// that do not consume macOS direct-touch pan events natively.
    static let defaultAllowlist: [String] = [
        "2dust.v2rayN",
        "com.tencent.xinWeChat",
        "org.telegram.desktop",
        "com.blizzard.bna",
    ]

    /// System UI owners whose on-screen surfaces must occlude underlying apps
    /// and never receive synthetic direct-touch wheel events.
    static let systemOccludingBundleIDs: Set<String> = [
        "com.apple.dock",
        "com.apple.controlcenter",
        "com.apple.notificationcenterui",
        "com.apple.spotlight",
        "com.apple.securityagent",
        "com.apple.systemuiserver",
        "com.apple.loginwindow",
    ]

    private static func normalizedNonEmpty(_ raw: String?) -> String? {
        guard let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines),
              !trimmed.isEmpty else {
            return nil
        }
        return trimmed
    }

    /// Resolves the target app bundle ID at `quartzPoint` from a front-to-back
    /// window list (`windows`).
    /// - Falls back to `frontAppBundleID` ONLY when `windows == nil` (API failure).
    /// - Returns `nil` for empty Desktop, Dock, system popovers/menus (`layer >= 20`),
    ///   own floating panels, or unbundled occluding windows — never piercing through
    ///   to an occluded allowlisted window behind them.
    static func resolveTargetBundleID(
        atQuartzPoint quartzPoint: CGPoint,
        windows: [OPDTwoFingerScrollWindowCandidate]?,
        frontAppBundleID: String?,
        ownBundleID: String = "org.unixnu.OPDTouchControl"
    ) -> String? {
        guard quartzPoint.x.isFinite && quartzPoint.y.isFinite else { return nil }
        guard let windows else {
            return normalizedNonEmpty(frontAppBundleID)
        }
        let normalizedOwn = normalizedNonEmpty(ownBundleID)?.lowercased() ?? ""

        for win in windows {
            guard win.pid > 0, !win.isClickThrough else { continue }
            guard win.layer >= 0 else { continue }
            guard win.alpha.isFinite && win.alpha > 0.05 else { continue }
            guard win.boundsQuartz.width >= 40.0, win.boundsQuartz.height >= 40.0 else { continue }
            guard win.boundsQuartz.contains(quartzPoint) else { continue }

            let candidateBundle = normalizedNonEmpty(win.bundleID)
            let candidateLower = candidateBundle?.lowercased() ?? ""
            let isOwn = !normalizedOwn.isEmpty && candidateLower == normalizedOwn
            let isSystem = !candidateLower.isEmpty && systemOccludingBundleIDs.contains(candidateLower)

            if win.layer < 20 {
                // Normal app windows (0) and app floating/sheet/modal/utility panels (1..19):
                // stop immediately at the topmost hit window so we never pierce behind it.
                return isSystem ? nil : candidateBundle
            }

            // High layers (>= 20): Dock (20), MainMenu (24), Status (25), PopUpMenu/NSMenu (101),
            // plus system UI overlays and own interactive popovers (e.g. Control Center panel at 1501).
            if win.layer <= 105 || isSystem || isOwn {
                return nil
            }
        }
        return nil
    }

    /// Splits a user-edited list (comma, newline, semicolon, or whitespace separated),
    /// trims tokens, drops empty/whitespace entries, and deduplicates case-insensitively
    /// while preserving original casing and order.
    static func normalizeAllowlist(_ raw: String) -> [String] {
        let separators = CharacterSet(charactersIn: ",;\r\n").union(.whitespaces)
        var seen: Set<String> = []
        var result: [String] = []
        for token in raw.components(separatedBy: separators) {
            let trimmed = token.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            let key = trimmed.lowercased()
            if seen.insert(key).inserted {
                result.append(trimmed)
            }
        }
        return result
    }

    static func formatAllowlist(_ entries: [String]) -> String {
        entries.joined(separator: ", ")
    }

    /// Returns true iff `OPDTwoFingerScroll` should synthesize scroll-wheel events
    /// for a gesture targeting `bundleID`. Always rejects `ownBundleID` so
    /// Control Center's native SwiftUI Form never double-scrolls.
    static func shouldHandleApp(
        scope: OPDTwoFingerScrollScope,
        bundleID: String?,
        allowlist: [String],
        ownBundleID: String = "org.unixnu.OPDTouchControl"
    ) -> Bool {
        guard scope != .off else { return false }
        let normalizedTarget = (bundleID ?? "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased()
        guard !normalizedTarget.isEmpty else { return false }
        let normalizedOwn = ownBundleID
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased()
        if !normalizedOwn.isEmpty && normalizedTarget == normalizedOwn {
            return false
        }
        if systemOccludingBundleIDs.contains(normalizedTarget) {
            return false
        }
        switch scope {
        case .off:
            return false
        case .allApps:
            return true
        case .allowlist:
            for entry in allowlist {
                let pattern = entry.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
                guard !pattern.isEmpty else { continue }
                if pattern.hasSuffix("*") {
                    let prefix = String(pattern.dropLast())
                    // Reject bare "*" in allowlist mode; users who want all apps choose `.allApps`.
                    guard !prefix.isEmpty else { continue }
                    if normalizedTarget.hasPrefix(prefix) {
                        return true
                    }
                } else if normalizedTarget == pattern {
                    return true
                }
            }
            return false
        }
    }
}

struct OPDTwoFingerScrollConfig: Equatable, Sendable {
    var naturalScroll: Bool
    /// Normalized scroll speed slider value in `[0.0, 1.0]` (`com.apple.trackpad.scrolling`).
    var scrollScale: Double
    /// Centroid travel in AppKit points before unlocking scroll.
    var deadbandPt: CGFloat
    /// Euclidean span delta in AppKit points above which a 2-finger gesture is classified as pinch.
    var pinchSpanThresholdPt: CGFloat
    /// Span change must exceed `centroidTravel * pinchDominanceRatio` to latch pinch lockout.
    var pinchDominanceRatio: CGFloat
    /// Maximum pixel delta per axis emitted from a single touch frame.
    var maxDeltaPerEventPx: Int32

    init(
        naturalScroll: Bool = true,
        scrollScale: Double = 0.45,
        deadbandPt: CGFloat = 7.0,
        pinchSpanThresholdPt: CGFloat = 24.0,
        pinchDominanceRatio: CGFloat = 0.85,
        maxDeltaPerEventPx: Int32 = 120
    ) {
        self.naturalScroll = naturalScroll
        self.scrollScale = scrollScale
        self.deadbandPt = deadbandPt
        self.pinchSpanThresholdPt = pinchSpanThresholdPt
        self.pinchDominanceRatio = pinchDominanceRatio
        self.maxDeltaPerEventPx = maxDeltaPerEventPx
    }

    /// Maps `scrollScale` (`0.0...1.0`) to pixel-delta gain (`0.65...2.25`).
    func effectiveGain() -> Double {
        let clamped = min(max(scrollScale.isFinite ? scrollScale : 0.45, 0.0), 1.0)
        return 0.65 + clamped * 1.60
    }
}

struct OPDTwoFingerScrollEvent: Equatable, Sendable {
    /// CoreGraphics vertical wheel delta (`wheel1`, pixel units: >0 scroll up, <0 scroll down).
    let deltaY: Int32
    /// CoreGraphics horizontal wheel delta (`wheel2`, pixel units: >0 scroll left, <0 scroll right).
    let deltaX: Int32
    /// Two-finger midpoint in AppKit global bottom-left coordinates.
    let centroidAppKit: CGPoint
    /// True only on the first scroll event emitted for a two-finger drag sequence.
    let isScrollStart: Bool
}

/// Pure two-finger parallel-drag -> pixel-scroll-wheel state machine.
/// Expects AppKit bottom-left coordinates (`y` increases upward, `x` increases rightward).
struct OPDTwoFingerScrollEngine {
    private struct ActivePair {
        let id0: UInt8
        let id1: UInt8
        let startPos0: CGPoint
        let startPos1: CGPoint
        let startCentroid: CGPoint
        let startSpan: CGFloat
        var prevPos0: CGPoint
        var prevPos1: CGPoint
        var prevCentroid: CGPoint
        var prevSpan: CGFloat
        var scrollUnlocked: Bool
        var didEmitFirstScroll: Bool
        var accX: Double
        var accY: Double
    }

    private var activePair: ActivePair?
    private var lockedOutUntilFullLift = false

    var isScrolling: Bool {
        activePair?.scrollUnlocked == true
    }

    /// Full reset (mode switch, disable, stop, or `OPDTouchSession.cancelTouches()` where
    /// the session already enforces `waitForLift` through and including the lift frame):
    /// clears active state and lockout so the next valid two-finger sequence starts fresh.
    mutating func reset() {
        activePair = nil
        lockedOutUntilFullLift = false
    }

    /// Processes one Direct Touch frame in AppKit coordinates.
    /// `isExcluded` and `shouldAcceptAt` are invoked only once at two-finger pair acquisition.
    mutating func process(
        _ points: [OPDTouchPoint],
        config: OPDTwoFingerScrollConfig,
        isExcluded: (CGPoint) -> Bool = { _ in false },
        shouldAcceptAt: (CGPoint) -> Bool = { _ in true }
    ) -> OPDTwoFingerScrollEvent? {
        let count = points.count

        if count == 0 {
            activePair = nil
            lockedOutUntilFullLift = false
            return nil
        }

        if count >= 3 {
            // Never interfere with 3/4/5-finger gestures or staggered 3->2->1 liftoff.
            activePair = nil
            lockedOutUntilFullLift = true
            return nil
        }

        if count == 1 {
            if let pair = activePair {
                // If one finger lifts after scrolling already started, lock out until full lift
                // so a brief bounce doesn't twitch the scroll position.
                if pair.scrollUnlocked {
                    lockedOutUntilFullLift = true
                }
                activePair = nil
            }
            return nil
        }

        // count == 2
        if lockedOutUntilFullLift {
            return nil
        }

        let p0: OPDTouchPoint
        let p1: OPDTouchPoint
        if points[0].id <= points[1].id {
            p0 = points[0]
            p1 = points[1]
        } else {
            p0 = points[1]
            p1 = points[0]
        }
        guard p0.id != p1.id,
              p0.position.x.isFinite, p0.position.y.isFinite,
              p1.position.x.isFinite, p1.position.y.isFinite else {
            activePair = nil
            return nil
        }

        let centroid = CGPoint(
            x: (p0.position.x + p1.position.x) * 0.5,
            y: (p0.position.y + p1.position.y) * 0.5
        )
        let span = hypot(p1.position.x - p0.position.x, p1.position.y - p0.position.y)

        guard var pair = activePair, pair.id0 == p0.id, pair.id1 == p1.id else {
            if isExcluded(p0.position) || isExcluded(p1.position) || isExcluded(centroid) {
                activePair = nil
                lockedOutUntilFullLift = true
                return nil
            }
            if !shouldAcceptAt(centroid) {
                activePair = nil
                lockedOutUntilFullLift = true
                return nil
            }
            activePair = ActivePair(
                id0: p0.id,
                id1: p1.id,
                startPos0: p0.position,
                startPos1: p1.position,
                startCentroid: centroid,
                startSpan: span,
                prevPos0: p0.position,
                prevPos1: p1.position,
                prevCentroid: centroid,
                prevSpan: span,
                scrollUnlocked: false,
                didEmitFirstScroll: false,
                accX: 0.0,
                accY: 0.0
            )
            return nil
        }

        let cdx = centroid.x - pair.prevCentroid.x
        let cdy = centroid.y - pair.prevCentroid.y
        let totalTravel = hypot(centroid.x - pair.startCentroid.x, centroid.y - pair.startCentroid.y)
        let spanDelta = abs(span - pair.startSpan)

        if !pair.scrollUnlocked {
            // Reject two-finger pinch/zoom gestures before unlocking scroll.
            if spanDelta >= config.pinchSpanThresholdPt && spanDelta > totalTravel * config.pinchDominanceRatio {
                activePair = nil
                lockedOutUntilFullLift = true
                return nil
            }

            // Speed-symmetry & direction guard (total displacement from start resists 120Hz jitter).
            let tdx0 = p0.position.x - pair.startPos0.x
            let tdy0 = p0.position.y - pair.startPos0.y
            let tdx1 = p1.position.x - pair.startPos1.x
            let tdy1 = p1.position.y - pair.startPos1.y
            let m0 = hypot(tdx0, tdy0)
            let m1 = hypot(tdx1, tdy1)
            let dot = tdx0 * tdx1 + tdy0 * tdy1
            let asymmetric = (m0 <= 2.0 && m1 >= 8.0) || (m1 <= 2.0 && m0 >= 8.0)
            let opposing = (m0 >= 4.0 && m1 >= 4.0 && dot < 0.0)

            pair.prevPos0 = p0.position
            pair.prevPos1 = p1.position
            pair.prevCentroid = centroid
            pair.prevSpan = span

            if !asymmetric && !opposing && totalTravel >= config.deadbandPt {
                pair.scrollUnlocked = true
            } else {
                activePair = pair
                return nil
            }
        } else {
            // Late pinch guard: abort if both fingers suddenly diverge/converge in opposite directions.
            let sdx0 = p0.position.x - pair.prevPos0.x
            let sdy0 = p0.position.y - pair.prevPos0.y
            let sdx1 = p1.position.x - pair.prevPos1.x
            let sdy1 = p1.position.y - pair.prevPos1.y
            let stepM0 = hypot(sdx0, sdy0)
            let stepM1 = hypot(sdx1, sdy1)
            let stepDot = sdx0 * sdx1 + sdy0 * sdy1
            let stepSpanDelta = abs(span - pair.prevSpan)

            if stepM0 >= 4.0 && stepM1 >= 4.0 && stepDot < 0.0 && stepSpanDelta >= 10.0 {
                activePair = nil
                lockedOutUntilFullLift = true
                return nil
            }

            pair.prevPos0 = p0.position
            pair.prevPos1 = p1.position
            pair.prevCentroid = centroid
            pair.prevSpan = span
        }

        // Convert AppKit deltas (Y up, X right) to CoreGraphics scroll-wheel pixel deltas:
        //   wheel1 > 0 = scroll up (content down), wheel1 < 0 = scroll down (content up)
        //   wheel2 > 0 = scroll left (content right), wheel2 < 0 = scroll right (content left)
        // With natural scrolling ON, dragging fingers UP (cdy > 0) pulls content UP => wheel1 < 0,
        // and dragging fingers RIGHT (cdx > 0) pulls content RIGHT => wheel2 > 0.
        let sign: Double = config.naturalScroll ? 1.0 : -1.0
        let gain = config.effectiveGain()
        pair.accY += Double(-cdy) * sign * gain
        pair.accX += Double(cdx) * sign * gain

        guard pair.accX.isFinite && pair.accY.isFinite else {
            reset()
            return nil
        }

        let maxDelta = min(max(config.maxDeltaPerEventPx, 1), 4096)
        let maxAcc = Double(maxDelta) * 4.0
        pair.accX = min(max(pair.accX, -maxAcc), maxAcc)
        pair.accY = min(max(pair.accY, -maxAcc), maxAcc)

        let rawY = Int32(pair.accY.rounded(.towardZero))
        let rawX = Int32(pair.accX.rounded(.towardZero))
        pair.accY -= Double(rawY)
        pair.accX -= Double(rawX)

        let deltaY = min(max(rawY, -maxDelta), maxDelta)
        let deltaX = min(max(rawX, -maxDelta), maxDelta)

        guard deltaY != 0 || deltaX != 0 else {
            activePair = pair
            return nil
        }

        let isStart = !pair.didEmitFirstScroll
        pair.didEmitFirstScroll = true
        activePair = pair

        return OPDTwoFingerScrollEvent(
            deltaY: deltaY,
            deltaX: deltaX,
            centroidAppKit: centroid,
            isScrollStart: isStart
        )
    }
}
