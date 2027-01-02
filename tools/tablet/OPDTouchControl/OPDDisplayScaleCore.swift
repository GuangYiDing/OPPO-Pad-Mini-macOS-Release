// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit HiDPI display scale selection and factor detection core shared by:
//   - OPDDisplaySensorsSettingsView (Settings -> Display & Sensors)
//   - OPDDisplayStepView (Onboarding -> Choose Your View)
//   - Host-side Swift unit tests (tests/display_scale_swift_test.swift)

import Foundation

/// Pure value snapshot of a `CGDisplayMode` entry for deterministic mode selection.
public struct OPDDisplayModeCandidate: Equatable, Sendable {
    public let width: Int
    public let height: Int
    public let pixelWidth: Int
    public let pixelHeight: Int
    public let refreshRate: Double

    public init(width: Int, height: Int, pixelWidth: Int, pixelHeight: Int, refreshRate: Double) {
        self.width = width
        self.height = height
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.refreshRate = refreshRate
    }
}

/// Pure HiDPI display scaling core for the 8.8" 1680x2520 OPD2515 panel.
public enum OPDDisplayScaleCore {
    /// Physical short-edge pixel count of the OPD2515 panel (1680x2520).
    public static let panelShortEdgePixels: Double = 1680.0
    /// Refresh-rate error tolerance (Hz) within which a higher refresh rate is preferred.
    public static let refreshRateTieToleranceHz: Double = 0.01

    /// Returns the target logical point dimensions `(width, height)` for a HiDPI scale preset
    /// in the requested orientation:
    /// - `2.0`   -> `1260x840` (landscape) / `840x1260` (portrait)
    /// - `2.5`   -> `1008x672` (landscape) / `672x1008` (portrait)
    /// - `2.625` -> `960x640`  (landscape) / `640x960`  (portrait)
    public static func targetLogicalSize(factor: Double, landscape: Bool) -> (width: Int, height: Int) {
        let scaleMilli: UInt32
        if abs(factor - 2.0) < 0.01 {
            scaleMilli = 2000
        } else if abs(factor - 2.5) < 0.01 {
            scaleMilli = 2500
        } else if abs(factor - 2.625) < 0.01 || !(1.0...4.0).contains(factor) {
            scaleMilli = 2625
        } else {
            scaleMilli = UInt32((factor * 1000).rounded())
        }
        return targetLogicalSize(scaleMilli: scaleMilli, landscape: landscape)
    }

    /// Older display records may only contain scaleMilli. Derive both axes if either is missing.
    public static func targetLogicalSize(
        scaleMilli: UInt32, landscape: Bool, logicalShortPt: Int = 0, logicalLongPt: Int = 0
    ) -> (width: Int, height: Int) {
        if logicalShortPt >= 320, logicalShortPt <= logicalLongPt, logicalLongPt <= 4096 {
            return landscape ? (logicalLongPt, logicalShortPt) : (logicalShortPt, logicalLongPt)
        }
        guard (1000...4000).contains(scaleMilli) else { return (0, 0) }
        let scale = UInt64(scaleMilli)
        let short = Int((1680 * 1000 + scale / 2) / scale)
        let long = Int((2520 * 1000 + scale / 2) / scale)
        return landscape ? (long, short) : (short, long)
    }

    // A 1 MiB slot fits up to 152 aligned rows at 1680 BGRA pixels.
    private static func croppedBacking(short: Int, long: Int) -> Int? {
        guard [840, 672, 640].contains(short) else { return nil }
        for bar in stride(from: 64, through: 152, by: 8) {
            let height = 2520 - bar
            if (height * short + 840) / 1680 == long { return height }
        }
        return nil
    }

    public static func nativeBackingSize(width: Int, height: Int) -> (width: Int, height: Int)? {
        switch (width, height) {
        case (840, 1260), (672, 1008), (640, 960): return (1680, 2520)
        case (1260, 840), (1008, 672), (960, 640): return (2520, 1680)
        default:
            guard let pixels = croppedBacking(short: min(width, height), long: max(width, height)) else { return nil }
            return width > height ? (pixels, 1680) : (1680, pixels)
        }
    }

    public static func backingScale(width: Int, pixelWidth: Int) -> Double {
        guard width > 0, pixelWidth > 0 else { return 0 }
        return Double(pixelWidth) / Double(width)
    }

    /// Pass nil when the OPD2515 panel is unavailable. Both backing axes must match.
    public static func selectedPreset(for mode: OPDDisplayModeCandidate?) -> Double? {
        guard let mode, let native = nativeBackingSize(width: mode.width, height: mode.height) else {
            return nil
        }
        let pixels = (mode.pixelWidth, mode.pixelHeight)
        guard pixels == native || pixels == (mode.width * 2, mode.height * 2) else { return nil }
        return panelShortEdgePixels / Double(min(mode.width, mode.height))
    }

    private static func validRefreshRate(_ hz: Double) -> Bool {
        hz.isFinite && hz > 0
    }

    /// Prefer native backing over legacy 2x before ranking refresh rates.
    /// Within 0.01 Hz of the minimum error, pick the highest Hz, then the earliest index.
    public static func selectBestHiDpiModeIndex(
        candidates: [OPDDisplayModeCandidate],
        targetWidth: Int,
        targetHeight: Int,
        preferredRefreshRate: Double
    ) -> Int? {
        guard targetWidth > 0, targetHeight > 0,
              targetWidth <= Int.max / 2, targetHeight <= Int.max / 2 else { return nil }
        let logicalMatches = candidates.indices.filter {
            candidates[$0].width == targetWidth && candidates[$0].height == targetHeight
        }
        func matchingBacking(_ width: Int, _ height: Int) -> [Int] {
            logicalMatches.filter {
                candidates[$0].pixelWidth == width && candidates[$0].pixelHeight == height
            }
        }
        var matchingIndices = nativeBackingSize(width: targetWidth, height: targetHeight).map {
            matchingBacking($0.width, $0.height)
        } ?? []
        if matchingIndices.isEmpty {
            matchingIndices = matchingBacking(targetWidth * 2, targetHeight * 2)
        }
        if matchingIndices.isEmpty,
           let backing = nativeBackingSize(width: targetWidth, height: targetHeight),
           max(backing.width, backing.height) == 2520 {
            let short = min(targetWidth, targetHeight)
            let landscape = targetWidth > targetHeight
            let cropped = candidates.indices.filter { index in
                let c = candidates[index]
                return (landscape ? c.height : c.width) == short &&
                    croppedBacking(short: short, long: landscape ? c.width : c.height) != nil &&
                    selectedPreset(for: c) != nil
            }
            let native = cropped.filter { index in
                let c = candidates[index]
                return min(c.pixelWidth, c.pixelHeight) == 1680
            }
            matchingIndices = native.isEmpty ? cropped : native
        }
        guard var bestIdx = matchingIndices.first else { return nil }

        let preferred = validRefreshRate(preferredRefreshRate) ? preferredRefreshRate : 0
        var minDiff = Double.infinity
        if preferred > 0 {
            for idx in matchingIndices {
                let rate = candidates[idx].refreshRate
                if validRefreshRate(rate) { minDiff = min(minDiff, abs(rate - preferred)) }
            }
        }

        // Compare rates directly: 120.01 - 120 rounds slightly above 0.01.
        // Without a preference the interval spans all rates.
        let band = minDiff + refreshRateTieToleranceHz
        let lo = preferred - band
        let hi = preferred + band
        // Keep the first mode in this tier if every refresh rate is unknown.
        var bestRate = 0.0
        for idx in matchingIndices {
            let rate = candidates[idx].refreshRate
            guard validRefreshRate(rate), rate >= lo, rate <= hi else { continue }
            if rate > bestRate {
                bestIdx = idx
                bestRate = rate
            }
        }
        return bestIdx
    }

    /// Refresh-rate mismatch threshold (Hz) above which a post-rotation mode with matching
    /// logical dimensions must still be re-selected to restore the pre-rotation refresh rate.
    public static let refreshRateDriftThresholdHz: Double = 0.5

    /// Compare against the selected candidate, including its available backing and refresh rate.
    public static func shouldReapplyMode(
        current: OPDDisplayModeCandidate,
        target: OPDDisplayModeCandidate
    ) -> Bool {
        if current.width != target.width || current.height != target.height ||
           current.pixelWidth != target.pixelWidth || current.pixelHeight != target.pixelHeight {
            return true
        }
        guard validRefreshRate(target.refreshRate) else {
            return false
        }
        guard validRefreshRate(current.refreshRate) else {
            return true
        }
        return current.refreshRate < target.refreshRate - refreshRateDriftThresholdHz ||
               current.refreshRate > target.refreshRate + refreshRateDriftThresholdHz
    }

    /// Maps the current logical display dimensions `(width, height)` to the nearest supported
    /// onboarding scale preset (`2.0`, `2.5`, or `2.625`), defaulting to `2.5`.
    public static func detectFactor(width: Int, height: Int) -> Double {
        let shortEdge = min(width, height)
        guard shortEdge > 0 else { return 2.5 }
        let eff = panelShortEdgePixels / Double(shortEdge)
        if abs(eff - 2.0) < 0.2 { return 2.0 }
        if abs(eff - 2.625) < 0.08 { return 2.625 }
        return 2.5
    }
}
