// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDDisplayScaleCore.swift:
//   1. targetLogicalSize (landscape & portrait for 2.0 / 2.15 / 2.23 / 2.33 / 2.5 / 2.625)
//   2. selectBestHiDpiModeIndex (refresh-rate preservation across 144/120/90/60 Hz,
//      strict 2x HiDPI filtering, missing target, no-preference highest Hz, nearest-Hz fallback & ties)
//   3. detectFactor (all presets in landscape & portrait plus boundary / invalid inputs)

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct DisplayScaleSwiftTest {
    static func main() {
        testTargetLogicalSize()
        testSelectBestHiDpiModeRefreshPreservation()
        testSelectBestHiDpiModeFilteringAndMissing()
        testSelectBestHiDpiModeFallbackAndTies()
        testShouldReapplyModeAfterRotation()
        testDetectFactor()
        testOrientationAwareSummaryAndTransposition()

        if failures > 0 {
            fputs("FAILED: display_scale_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: display_scale_swift_test (7/7 suites: target-size + refresh-fidelity + hidpi-filter + fallback-ties + rotation-hz-reapply + detect-factor + orientation-summary 100% GREEN)")
    }

    private static func testTargetLogicalSize() {
        // Preset ordering & table invariants: Larger Text (2.625x) -> More Space (2.0x)
        check(OPDDisplayScaleCore.presets.count == 6, "must expose 6 HiDPI presets")
        check(OPDDisplayScaleCore.presets.first?.id == "2.625", "leftmost preset must be 2.625x (Larger Text)")
        check(OPDDisplayScaleCore.presets.last?.id == "2.0", "rightmost preset must be 2.0x (More Space)")
        check(OPDDisplayScaleCore.defaultPreset.id == "2.5", "defaultPreset must be 2.5x")
        check(Set(OPDDisplayScaleCore.presets.map(\.id)).count == OPDDisplayScaleCore.presets.count,
              "preset IDs must be unique")
        check(OPDDisplayScaleCore.presets.filter(\.showInOnboarding).count == 5,
              "onboarding subset must expose 5 presets")
        for idx in 0..<OPDDisplayScaleCore.presets.count {
            let p = OPDDisplayScaleCore.presets[idx]
            check(p.landscapeWidth * 2 == p.landscapeHeight * 3, "\(p.id) landscape must be exact 3:2")
            check(p.portraitWidth == p.landscapeHeight && p.portraitHeight == p.landscapeWidth,
                  "\(p.id) portrait must transpose landscape")
            check(p.looksLikeText(landscape: true) == "\(p.landscapeWidth) × \(p.landscapeHeight)",
                  "\(p.id) looksLikeText(landscape: true) mismatch")
            check(p.looksLikeText(landscape: false) == "\(p.portraitWidth) × \(p.portraitHeight)",
                  "\(p.id) looksLikeText(landscape: false) mismatch")
            if idx > 0 {
                let prev = OPDDisplayScaleCore.presets[idx - 1]
                check(prev.factor > p.factor, "presets must have strictly decreasing factor")
                check(prev.previewScale > p.previewScale, "presets must have strictly decreasing previewScale")
            }
        }

        // Landscape
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: true) == (1260, 840),
              "2.0x landscape must map to 1260x840")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.15, landscape: true) == (1170, 780),
              "2.15x landscape must map to 1170x780")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.23, landscape: true) == (1128, 752),
              "2.23x landscape must map to 1128x752")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.33, landscape: true) == (1080, 720),
              "2.33x landscape must map to 1080x720")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: true) == (1008, 672),
              "2.5x landscape must map to 1008x672")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: true) == (960, 640),
              "2.625x landscape must map to 960x640")

        // Portrait
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: false) == (840, 1260),
              "2.0x portrait must map to 840x1260")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.154, landscape: false) == (780, 1170),
              "2.154x portrait must map to 780x1170")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.234, landscape: false) == (752, 1128),
              "2.234x portrait must map to 752x1128")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.333, landscape: false) == (720, 1080),
              "2.333x portrait must map to 720x1080")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: false) == (672, 1008),
              "2.5x portrait must map to 672x1008")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: false) == (640, 960),
              "2.625x portrait must map to 640x960")

        // Floating-point tolerance around presets
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.005, landscape: true) == (1260, 840),
              "factor within 0.01 of 2.0 must resolve to 2.0x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.495, landscape: false) == (672, 1008),
              "factor within 0.01 of 2.5 must resolve to 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: .nan, landscape: true) == (1008, 672),
              "NaN factor must safely fall back to default 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 0.0, landscape: true) == (1008, 672),
              "zero factor must safely fall back to default 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: -2.0, landscape: false) == (672, 1008),
              "negative factor must safely fall back to default 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: .infinity, landscape: true) == (1008, 672),
              "+infinity factor must safely fall back to default 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: -.infinity, landscape: true) == (1008, 672),
              "-infinity factor must safely fall back to default 2.5x preset")
    }

    private static func testSelectBestHiDpiModeRefreshPreservation() {
        let modes: [OPDDisplayModeCandidate] = [
            // 0: 1x non-HiDPI decoy at 120 Hz
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, refreshRate: 120.0),
            // 1: 60 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 60.0),
            // 2: 90 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 90.0),
            // 3: 120 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            // 4: 144 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 144.0),
            // 5: Different resolution at 144 Hz
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 144.0),
        ]

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 60.0
        ) == 1, "preferred 60 Hz must select 60 Hz 2x mode (index 1)")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 90.0
        ) == 2, "preferred 90 Hz must select 90 Hz 2x mode (index 2)")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 3, "preferred 120 Hz must select 120 Hz 2x mode (index 3), skipping 1x decoy at index 0")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == 4, "preferred 144 Hz must select 144 Hz 2x mode (index 4)")

        // Portrait 2.5x multi-rate check (672x1008 -> pixelWidth 1344)
        let portraitModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 60.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: portraitModes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 120.0
        ) == 1, "portrait preferred 120 Hz must preserve 120 Hz instead of picking first 144 Hz entry")
    }

    private static func testSelectBestHiDpiModeFilteringAndMissing() {
        // Non-HiDPI 1x and non-2x modes must be strictly rejected
        let nonHiDpiOnly: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1512, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 3024, refreshRate: 120.0),
            // Swapped orientation (portrait when asking landscape)
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 120.0),
            // Different logical size
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 120.0),
        ]

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "must return nil when only 1x / non-2x / wrong-orientation modes exist")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: [], targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "empty candidate list must return nil")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 0, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "non-positive targetWidth must return nil")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 1008, targetHeight: 0, preferredRefreshRate: 120.0
        ) == nil, "non-positive targetHeight must return nil")
    }

    private static func testSelectBestHiDpiModeFallbackAndTies() {
        // 1. No preference (preferredRefreshRate <= 0 or NaN) -> pick highest refresh rate
        let unsortedRates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 90.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: 0.0
        ) == 1, "preferred=0 must pick highest refresh rate (144 Hz) and break tie by earlier index")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: -60.0
        ) == 1, "negative preferred refresh rate must pick highest refresh rate")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: .nan
        ) == 1, "NaN preferred refresh rate must fall back to highest refresh rate")

        // 2. Nearest refresh rate fallback when exact rate is missing
        let partialRates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 100.0
        ) == 1, "preferred 100 Hz with [60, 120, 144] must pick nearest 120 Hz")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 75.0
        ) == 0, "preferred 75 Hz with [60, 120, 144] must pick nearest 60 Hz")

        // 3. Equidistant refresh rates (90 Hz between 60 Hz and 120 Hz) -> prefer higher refresh rate
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 90.0
        ) == 1, "equidistant preferred 90 Hz between 60 and 120 Hz must prefer higher 120 Hz")

        // 4. Error difference within <= 0.01 Hz tolerance -> prefer higher refresh rate
        let nearTolerance: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 119.996),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.005),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nearTolerance, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 1, "diffs 0.004 vs 0.005 (delta <= 0.01) must prefer higher refresh rate 120.005 Hz")

        // 5. Exact duplicate refresh rates -> keep earlier index
        let duplicates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duplicates, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 0, "identical refresh rates must keep earlier index")
    }

    private static func testShouldReapplyModeAfterRotation() {
        // Core regression: after rotating at 2.5x, logical dimensions match (1008x672),
        // but WindowServer dropped refresh rate from 144 Hz -> 60 Hz. Must NOT early-exit;
        // must re-select the 144 Hz 2x HiDPI candidate.
        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 60.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == true, "same size with 144 Hz -> 60 Hz drift after rotation must trigger reapply")

        let postRotationModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: postRotationModes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == 2, "re-selection with pre-rotation 144 Hz snapshot must pick 144 Hz mode over 60 Hz")

        // Same size and matching refresh rate (exact or within 0.5 Hz tolerance) -> early exit OK
        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 144.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == false, "matching size and exact 144 Hz must allow early exit")

        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 143.7,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == false, "matching size and Hz within 0.5 Hz tolerance must allow early exit")

        // Unknown post-rotation refresh rate when pre-rotation Hz was known -> reapply
        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 0.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == true, "unknown current Hz with positive preferred Hz must trigger reapply")

        // No preferred refresh rate (<= 0 or NaN) with matching size -> early exit OK
        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 60.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 0.0
        ) == false, "matching size with no preferred Hz must allow early exit")

        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1008, currentHeight: 672, currentRefreshRate: 60.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: .nan
        ) == false, "matching size with NaN preferred Hz must allow early exit")

        // Size mismatch always triggers reapply even when refresh rate matches
        check(OPDDisplayScaleCore.shouldReapplyMode(
            currentWidth: 1260, currentHeight: 840, currentRefreshRate: 144.0,
            targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == true, "size mismatch must always trigger reapply even if Hz matches")
    }

    private static func testDetectFactor() {
        // Exact presets (landscape & portrait)
        check(OPDDisplayScaleCore.detectFactor(width: 1260, height: 840) == 2.0,
              "1260x840 must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 840, height: 1260) == 2.0,
              "840x1260 must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 1170, height: 780) == 2.154,
              "1170x780 must detect 2.154")
        check(OPDDisplayScaleCore.detectFactor(width: 780, height: 1170) == 2.154,
              "780x1170 must detect 2.154")
        check(OPDDisplayScaleCore.detectFactor(width: 1128, height: 752) == 2.234,
              "1128x752 must detect 2.234")
        check(OPDDisplayScaleCore.detectFactor(width: 752, height: 1128) == 2.234,
              "752x1128 must detect 2.234")
        check(OPDDisplayScaleCore.detectFactor(width: 1080, height: 720) == 2.333,
              "1080x720 must detect 2.333")
        check(OPDDisplayScaleCore.detectFactor(width: 720, height: 1080) == 2.333,
              "720x1080 must detect 2.333")
        check(OPDDisplayScaleCore.detectFactor(width: 1008, height: 672) == 2.5,
              "1008x672 must detect 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 672, height: 1008) == 2.5,
              "672x1008 must detect 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 960, height: 640) == 2.625,
              "960x640 must detect 2.625")
        check(OPDDisplayScaleCore.detectFactor(width: 640, height: 960) == 2.625,
              "640x960 must detect 2.625")

        // Boundary / fallback cases
        check(OPDDisplayScaleCore.detectFactor(width: 0, height: 0) == 2.5,
              "0x0 must safely default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: -100, height: 840) == 2.5,
              "negative width must safely default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 1260, height: 0) == 2.5,
              "zero height must safely default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 2520, height: 1680) == 2.5,
              "1x native 2520x1680 (eff=1.0, below 1.8) must default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 750, height: 500) == 2.5,
              "tiny 750x500 (eff=3.36, above 2.85) must default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 1120, height: 746) == 2.234,
              "intermediate ~2.25x (eff=2.252) must detect nearest 2.234 preset")
        check(OPDDisplayScaleCore.detectFactor(width: 1230, height: 820) == 2.0,
              "shortEdge 820 (eff=2.049) must detect nearest 2.0 preset")
        check(OPDDisplayScaleCore.detectFactor(width: 975, height: 650) == 2.625,
              "shortEdge 650 (eff=2.585) must detect nearest 2.625 preset")

        // availablePresetIDs filtering (landscape, portrait, empty)
        let sampleModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1128, height: 752, pixelWidth: 2256, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1080, height: 720, pixelWidth: 2160, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, refreshRate: 120.0), // 1x decoy
        ]
        let avail = OPDDisplayScaleCore.availablePresetIDs(in: sampleModes, landscape: true)
        check(avail == Set(["2.0", "2.23", "2.33"]),
              "availablePresetIDs(landscape: true) must only include 2x HiDPI matching presets, got \(avail)")

        let portraitSampleModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 752, height: 1128, pixelWidth: 1504, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 720, height: 1080, pixelWidth: 1440, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 672, refreshRate: 120.0), // 1x decoy
        ]
        let availPortrait = OPDDisplayScaleCore.availablePresetIDs(in: portraitSampleModes, landscape: false)
        check(availPortrait == Set(["2.23", "2.33"]),
              "availablePresetIDs(landscape: false) must match portrait 2x HiDPI presets, got \(availPortrait)")

        check(OPDDisplayScaleCore.availablePresetIDs(in: [], landscape: true).isEmpty,
              "availablePresetIDs on empty candidates must be empty")
    }

    private static func testOrientationAwareSummaryAndTransposition() {
        // Pure-data regression for orientation-transposed logical height deltas & copy consistency:
        // Baseline 2.5x is 1008x672 (landscape) / 672x1008 (portrait).
        let expectedDeltas: [(id: String, landDelta: Int, portDelta: Int)] = [
            ("2.33", 48, 72),   // 720 - 672 = +48,  1080 - 1008 = +72
            ("2.23", 80, 120),  // 752 - 672 = +80,  1128 - 1008 = +120
            ("2.15", 108, 162), // 780 - 672 = +108, 1170 - 1008 = +162
        ]
        for item in expectedDeltas {
            guard let p = OPDDisplayScaleCore.presets.first(where: { $0.id == item.id }) else {
                check(false, "missing preset \(item.id)")
                continue
            }
            check(p.heightDeltaFromDefault(landscape: true) == item.landDelta,
                  "\(item.id) landscape height delta must be +\(item.landDelta) pt")
            check(p.heightDeltaFromDefault(landscape: false) == item.portDelta,
                  "\(item.id) portrait height delta must be +\(item.portDelta) pt")

            for zh in [true, false] {
                let landText = p.summaryText(landscape: true, zh: zh)
                let portText = p.summaryText(landscape: false, zh: zh)
                check(landText.contains("+\(item.landDelta) pt"),
                      "\(item.id) landscape summary (zh=\(zh)) must state +\(item.landDelta) pt: \(landText)")
                check(!landText.contains("+\(item.portDelta) pt"),
                      "\(item.id) landscape summary (zh=\(zh)) must not leak portrait +\(item.portDelta) pt: \(landText)")
                check(portText.contains("+\(item.portDelta) pt"),
                      "\(item.id) portrait summary (zh=\(zh)) must state +\(item.portDelta) pt: \(portText)")
                check(!portText.contains("+\(item.landDelta) pt"),
                      "\(item.id) portrait summary (zh=\(zh)) must not leak landscape +\(item.landDelta) pt: \(portText)")
            }
        }

        // 2.0x native pixel dimensions transpose between 2520x1680 (landscape) and 1680x2520 (portrait)
        let p20 = OPDDisplayScaleCore.preset(forFactor: 2.0)
        for zh in [true, false] {
            check(p20.summaryText(landscape: true, zh: zh).contains("2520×1680"),
                  "2.0x landscape summary (zh=\(zh)) must mention 2520×1680")
            check(p20.summaryText(landscape: false, zh: zh).contains("1680×2520"),
                  "2.0x portrait summary (zh=\(zh)) must mention 1680×2520")
        }

        // 2.5x default delta is 0 in both orientations and copy tracks orientation
        let p25 = OPDDisplayScaleCore.defaultPreset
        check(p25.heightDeltaFromDefault(landscape: true) == 0, "2.5x landscape delta must be 0")
        check(p25.heightDeltaFromDefault(landscape: false) == 0, "2.5x portrait delta must be 0")
        check(p25.summaryText(landscape: true, zh: false).contains("1000 pt"),
              "2.5x landscape English summary must cite 1000 pt width")
        check(p25.summaryText(landscape: false, zh: false).contains("1008 pt"),
              "2.5x portrait English summary must cite 1008 pt height")
        check(p25.summaryText(landscape: false, zh: true).contains("1008 pt"),
              "2.5x portrait Chinese summary must cite 1008 pt height")
    }
}
