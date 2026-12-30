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
    public let refreshRate: Double

    public init(width: Int, height: Int, pixelWidth: Int, refreshRate: Double) {
        self.width = width
        self.height = height
        self.pixelWidth = pixelWidth
        self.refreshRate = refreshRate
    }
}

/// First-class HiDPI scale preset for the 8.8" 1680x2520 BOE XN254 panel.
public struct OPDDisplayScalePreset: Equatable, Identifiable, Sendable {
    public let id: String
    /// Effective scale factor (`1680.0 / portraitLogicalWidth`).
    public let factor: Double
    /// Compact label such as `"2.23×"`.
    public let factorLabel: String
    public let landscapeWidth: Int
    public let landscapeHeight: Int
    public let portraitWidth: Int
    public let portraitHeight: Int
    public let titleEn: String
    public let titleZh: String
    /// Relative visual scale of the miniature desktop window preview (Larger Text -> More Space).
    public let previewScale: Double
    /// Whether this preset is included in the compact onboarding picker.
    public let showInOnboarding: Bool

    public func logicalSize(landscape: Bool) -> (width: Int, height: Int) {
        landscape ? (landscapeWidth, landscapeHeight) : (portraitWidth, portraitHeight)
    }

    public func looksLikeText(landscape: Bool) -> String {
        let (w, h) = logicalSize(landscape: landscape)
        return "\(w) × \(h)"
    }

    /// Logical height delta (in pt) relative to the default 2.5× preset in the given orientation.
    public func heightDeltaFromDefault(landscape: Bool) -> Int {
        let baseHeight = OPDDisplayScaleCore.defaultPreset.logicalSize(landscape: landscape).height
        return logicalSize(landscape: landscape).height - baseHeight
    }

    /// Orientation-aware advantage summary matching the transposed logical dimensions.
    public func summaryText(landscape: Bool, zh: Bool) -> String {
        let dh = heightDeltaFromDefault(landscape: landscape)
        switch id {
        case "2.625":
            return zh
                ? "最接近 MacBook 物理字号（~131 pt/in），阅读和触控最轻松。"
                : "Closest to MacBook physical font size (~131 pt/in); easiest touch reading."
        case "2.5":
            if landscape {
                return zh
                    ? "掌持触控甜点（~138 pt/in），横屏跨过 1000 pt 桌面宽度断点。"
                    : "Handheld touch sweet spot (~138 pt/in) with >= 1000 pt landscape width."
            }
            return zh
                ? "掌持触控甜点（~138 pt/in），竖屏高度达 1008 pt，阅读与单手触控均衡。"
                : "Handheld touch sweet spot (~138 pt/in) with 1008 pt portrait height."
        case "2.33":
            if landscape {
                return zh
                    ? "相比 2.5× 多出 +\(dh) pt 高度（经典 720p），兼顾清晰大字与常见软件兼容。"
                    : "+\(dh) pt taller than 2.5× (classic 720p height), sharper with comfortable text."
            }
            return zh
                ? "相比 2.5× 多出 +\(dh) pt 竖屏高度（宽度 720 pt），兼顾清晰大字与浏览视野。"
                : "+\(dh) pt taller than 2.5× in portrait (720 pt width), sharper with comfortable text."
        case "2.23":
            if landscape {
                return zh
                    ? "相比 2.5× 多出 +\(dh) pt 垂直高度，高窗口软件不易溢框且画质更锐利。"
                    : "+\(dh) pt taller than 2.5×, ~1.12× GPU scale for sharp text & tall windows."
            }
            return zh
                ? "相比 2.5× 多出 +\(dh) pt 竖屏高度，长页面与文档同屏内容更充裕且画质更锐利。"
                : "+\(dh) pt taller than 2.5× in portrait, ~1.12× GPU scale for sharper reading & tall content."
        case "2.15":
            if landscape {
                return zh
                    ? "相比 2.5× 多出 +\(dh) pt 高度，接近原生锐度同时 UI 比 2.0× 略大。"
                    : "+\(dh) pt taller than 2.5×, nearly native sharpness with slightly larger UI."
            }
            return zh
                ? "相比 2.5× 多出 +\(dh) pt 竖屏高度，接近原生锐度同时 UI 比 2.0× 略大。"
                : "+\(dh) pt taller than 2.5× in portrait, nearly native sharpness with slightly larger UI."
        case "2.0":
            let nativePx = landscape ? "2520×1680" : "1680×2520"
            return zh
                ? "原生 1:1 \(nativePx) 点对点直出（最锐利、零额外缩放），最大窗口空间。"
                : "Native 1:1 \(nativePx) scanout (sharpest, zero GPU rescale) & maximum space."
        default:
            return zh
                ? "当前方向逻辑分辨率 \(looksLikeText(landscape: landscape))。"
                : "Logical resolution \(looksLikeText(landscape: landscape))."
        }
    }
}

/// Pure HiDPI display scaling core for the 8.8" 1680x2520 OPD2515 panel.
public enum OPDDisplayScaleCore {
    /// Physical short-edge pixel count of the OPD2515 panel (1680x2520).
    public static let panelShortEdgePixels: Double = 1680.0
    /// Refresh-rate error tolerance (Hz) within which a higher refresh rate is preferred.
    public static let refreshRateTieToleranceHz: Double = 0.01

    /// All supported HiDPI scale presets, ordered from Larger Text (left) to More Space (right),
    /// matching native macOS System Settings -> Displays layout.
    public static let presets: [OPDDisplayScalePreset] = [
        OPDDisplayScalePreset(
            id: "2.625",
            factor: 2.625,
            factorLabel: "2.625×",
            landscapeWidth: 960,
            landscapeHeight: 640,
            portraitWidth: 640,
            portraitHeight: 960,
            titleEn: "Larger Text",
            titleZh: "更大文字",
            previewScale: 1.24,
            showInOnboarding: true
        ),
        OPDDisplayScalePreset(
            id: "2.5",
            factor: 2.5,
            factorLabel: "2.5×",
            landscapeWidth: 1008,
            landscapeHeight: 672,
            portraitWidth: 672,
            portraitHeight: 1008,
            titleEn: "Recommended",
            titleZh: "推荐甜点",
            previewScale: 1.14,
            showInOnboarding: true
        ),
        OPDDisplayScalePreset(
            id: "2.33",
            factor: 2.333,
            factorLabel: "2.33×",
            landscapeWidth: 1080,
            landscapeHeight: 720,
            portraitWidth: 720,
            portraitHeight: 1080,
            titleEn: "Balanced 720p",
            titleZh: "720p 均衡",
            previewScale: 1.02,
            showInOnboarding: true
        ),
        OPDDisplayScalePreset(
            id: "2.23",
            factor: 2.234,
            factorLabel: "2.23×",
            landscapeWidth: 1128,
            landscapeHeight: 752,
            portraitWidth: 752,
            portraitHeight: 1128,
            titleEn: "Crisp Spacious",
            titleZh: "宽裕清晰",
            previewScale: 0.92,
            showInOnboarding: true
        ),
        OPDDisplayScalePreset(
            id: "2.15",
            factor: 2.154,
            factorLabel: "2.15×",
            landscapeWidth: 1170,
            landscapeHeight: 780,
            portraitWidth: 780,
            portraitHeight: 1170,
            titleEn: "Extra Space",
            titleZh: "进阶空间",
            previewScale: 0.83,
            showInOnboarding: false
        ),
        OPDDisplayScalePreset(
            id: "2.0",
            factor: 2.0,
            factorLabel: "2.0×",
            landscapeWidth: 1260,
            landscapeHeight: 840,
            portraitWidth: 840,
            portraitHeight: 1260,
            titleEn: "More Space",
            titleZh: "更多空间",
            previewScale: 0.72,
            showInOnboarding: true
        ),
    ]

    /// Default preset returned on invalid / out-of-range inputs (`2.5×`).
    public static var defaultPreset: OPDDisplayScalePreset {
        presets[1]
    }

    /// Resolves a scale factor (e.g. `2.23`, `2.234`, `2.33`, `2.333`, `2.5`) to the nearest preset.
    public static func preset(forFactor factor: Double) -> OPDDisplayScalePreset {
        guard factor.isFinite, factor > 0 else { return defaultPreset }
        var best = defaultPreset
        var bestDiff = Double.infinity
        for candidate in presets {
            let diff = abs(candidate.factor - factor)
            if diff < bestDiff {
                bestDiff = diff
                best = candidate
            }
        }
        return best
    }

    /// Returns the target logical point dimensions `(width, height)` for a HiDPI scale preset
    /// in the requested orientation:
    /// - `2.0`   -> `1260x840` (landscape) / `840x1260` (portrait)
    /// - `2.15`  -> `1170x780` (landscape) / `780x1170` (portrait)
    /// - `2.23`  -> `1128x752` (landscape) / `752x1128` (portrait)
    /// - `2.33`  -> `1080x720` (landscape) / `720x1080` (portrait)
    /// - `2.5`   -> `1008x672` (landscape) / `672x1008` (portrait)
    /// - `2.625` -> `960x640`  (landscape) / `640x960`  (portrait)
    public static func targetLogicalSize(factor: Double, landscape: Bool) -> (width: Int, height: Int) {
        preset(forFactor: factor).logicalSize(landscape: landscape)
    }

    /// Selects the index of the best matching 2x HiDPI display mode candidate.
    ///
    /// Rules:
    /// 1. Strictly filters to `width == targetWidth && height == targetHeight && pixelWidth == targetWidth * 2`.
    /// 2. If `preferredRefreshRate > 0` (and finite), prefers candidates minimizing
    ///    `abs(refreshRate - preferredRefreshRate)`.
    /// 3. Whenever candidates are within `0.01` Hz of the minimum refresh-rate error (or when
    ///    `preferredRefreshRate <= 0`), prefers the higher `refreshRate`, breaking exact ties
    ///    by earlier array index.
    public static func selectBestHiDpiModeIndex(
        candidates: [OPDDisplayModeCandidate],
        targetWidth: Int,
        targetHeight: Int,
        preferredRefreshRate: Double
    ) -> Int? {
        guard targetWidth > 0, targetHeight > 0 else { return nil }
        let requiredPixelWidth = targetWidth * 2

        let matchingIndices = candidates.indices.filter { idx in
            let c = candidates[idx]
            return c.width == targetWidth && c.height == targetHeight && c.pixelWidth == requiredPixelWidth
        }
        guard !matchingIndices.isEmpty else { return nil }

        let hasPreference = preferredRefreshRate.isFinite && preferredRefreshRate > 0
        if !hasPreference {
            var bestIdx = matchingIndices[0]
            var bestRate = candidates[bestIdx].refreshRate.isFinite ? candidates[bestIdx].refreshRate : -Double.infinity
            for idx in matchingIndices.dropFirst() {
                let rate = candidates[idx].refreshRate.isFinite ? candidates[idx].refreshRate : -Double.infinity
                if rate > bestRate {
                    bestIdx = idx
                    bestRate = rate
                }
            }
            return bestIdx
        }

        var minDiff = Double.infinity
        for idx in matchingIndices {
            let rate = candidates[idx].refreshRate
            let diff = rate.isFinite ? abs(rate - preferredRefreshRate) : Double.infinity
            if diff < minDiff {
                minDiff = diff
            }
        }

        var bestIdx: Int?
        var bestRate = -Double.infinity
        for idx in matchingIndices {
            let rate = candidates[idx].refreshRate
            let diff = rate.isFinite ? abs(rate - preferredRefreshRate) : Double.infinity
            let withinTolerance = minDiff.isFinite
                ? (diff - minDiff <= refreshRateTieToleranceHz)
                : true
            guard withinTolerance else { continue }
            let comparableRate = rate.isFinite ? rate : -Double.infinity
            if bestIdx == nil || comparableRate > bestRate {
                bestIdx = idx
                bestRate = comparableRate
            }
        }
        return bestIdx
    }

    /// Refresh-rate mismatch threshold (Hz) above which a post-rotation mode with matching
    /// logical dimensions must still be re-selected to restore the pre-rotation refresh rate.
    public static let refreshRateDriftThresholdHz: Double = 0.5

    /// Returns `true` when the active display mode needs re-application after a rotation or
    /// scale reconciliation: either the logical dimensions differ from `(targetWidth, targetHeight)`,
    /// or `preferredRefreshRate` is positive & finite and the active refresh rate drifted by more
    /// than `refreshRateDriftThresholdHz` (for example 144 Hz -> 60 Hz after display rotation).
    public static func shouldReapplyMode(
        currentWidth: Int,
        currentHeight: Int,
        currentRefreshRate: Double,
        targetWidth: Int,
        targetHeight: Int,
        preferredRefreshRate: Double
    ) -> Bool {
        if currentWidth != targetWidth || currentHeight != targetHeight {
            return true
        }
        guard preferredRefreshRate.isFinite && preferredRefreshRate > 0 else {
            return false
        }
        guard currentRefreshRate.isFinite && currentRefreshRate > 0 else {
            return true
        }
        return abs(currentRefreshRate - preferredRefreshRate) > refreshRateDriftThresholdHz
    }

    /// Maps the current logical display dimensions `(width, height)` to the nearest supported
    /// HiDPI scale preset (`2.0`, `2.154`, `2.234`, `2.333`, `2.5`, or `2.625`), defaulting to `2.5`
    /// for invalid or non-HiDPI (`eff < 1.8` or `eff > 2.85`) dimensions.
    public static func detectFactor(width: Int, height: Int) -> Double {
        let shortEdge = min(width, height)
        guard shortEdge > 0 else { return defaultPreset.factor }
        let eff = panelShortEdgePixels / Double(shortEdge)
        guard eff >= 1.8, eff <= 2.85 else { return defaultPreset.factor }
        return preset(forFactor: eff).factor
    }

    /// Returns the set of preset IDs that have at least one matching 2x HiDPI mode
    /// in `candidates` for the given orientation.
    public static func availablePresetIDs(
        in candidates: [OPDDisplayModeCandidate],
        landscape: Bool
    ) -> Set<String> {
        var result = Set<String>()
        for p in presets {
            let (tw, th) = p.logicalSize(landscape: landscape)
            if selectBestHiDpiModeIndex(
                candidates: candidates,
                targetWidth: tw,
                targetHeight: th,
                preferredRefreshRate: 0
            ) != nil {
                result.insert(p.id)
            }
        }
        return result
    }
}
