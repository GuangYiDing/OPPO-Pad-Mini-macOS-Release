// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDDisplayScaleCore.swift:
//   1. targetLogicalSize (landscape & portrait for 2.0 / 2.5 / 2.625)
//   2. selectBestHiDpiModeIndex (refresh-rate preservation across 144/120/90/60 Hz,
//      native vs legacy backings, missing target, no-preference highest Hz, nearest-Hz fallback & ties)
//   3. detectFactor (all presets in landscape & portrait plus boundary / invalid inputs)
//   4. Rotation and readback (logical dimensions, both pixel axes and refresh drift)
//   5. Live preset selection and exact custom logical sizes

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
        testRefreshRateBoundaries()
        testNativeBackingPreference()
        testStrictBackingSizes()
        testRotatedPresets()
        testSelectedPreset()
        testCustomRotationModes()
        testBackingReapply()
        testShouldReapplyModeAfterRotation()
        testDetectFactor()
#if OPD_DISPLAY_BRIDGE_TEST
        testOfflinePanelExternalReset()
        testPassiveBackingRepair()
        testDisplaySaveAcknowledgement()
        testDelayedRotation()
        testRotationRestoreRace()
        testPermanentScaleSync()
        testPassiveScaleRetries()
        testDesktopScaleSession()
        testQueuedPassiveScaleSave()
        testDisplayLifecycle()
#endif

        if failures > 0 {
            fputs("FAILED: display_scale_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: display_scale_swift_test (13/13 suites, native + legacy, 4 rotations, 60/90/120/144 Hz)")
#if OPD_DISPLAY_BRIDGE_TEST
        print("PASS: offline OPD2515, external notifications [0, 90, 0], reset only NativeLegacyDisplay")
        print("PASS: passive backing repair preserves a mid-flight 640x960 CLI save")
        print("PASS: display persistence replies cover legacy, rejected, JSON-only, Stable skips and full sync")
        print("PASS: animated rotation restores the latest scale and both dimensions")
        print("PASS: rotation restore yields to a permanent 960x640 save before commit")
        print("PASS: desktop and CLI permanent changes sync, transient and stale modes stay local")
        print("PASS: LoginWindow rotation preserves the Aqua 2.625x snapshot")
        print("PASS: an explicit save cancels a passive RPC queued behind rotation")
        print("PASS: stop and restart discard stale activation and rotation callbacks (4/4)")
        print("PASS: display_scale_bridge_swift_test (bounded daemon retries recheck live and permanent scale)")
#endif
    }

    private static func testTargetLogicalSize() {
        // Landscape
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: true) == (1260, 840),
              "2.0x landscape must map to 1260x840")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: true) == (1008, 672),
              "2.5x landscape must map to 1008x672")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: true) == (960, 640),
              "2.625x landscape must map to 960x640")

        // Portrait
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: false) == (840, 1260),
              "2.0x portrait must map to 840x1260")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: false) == (672, 1008),
              "2.5x portrait must map to 672x1008")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: false) == (640, 960),
              "2.625x portrait must map to 640x960")

        // Floating-point tolerance around presets
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.005, landscape: true) == (1260, 840),
              "factor within 0.01 of 2.0 must resolve to 2.0x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.495, landscape: false) == (672, 1008),
              "factor within 0.01 of 2.5 must resolve to 2.5x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.688, landscape: false) == (625, 938),
              "2.688x rounds 937.5 pt up to 938")
        for (scale, short, long) in [(2000, 840, 1260), (2500, 672, 1008), (2625, 640, 960), (2688, 625, 938)] {
            check(OPDDisplayScaleCore.targetLogicalSize(scaleMilli: UInt32(scale), landscape: false) == (short, long),
                  "a missing pair derives portrait axes from the saved scale")
            for (s, l) in [(0, 0), (640, 0), (0, 1000)] {
                check(OPDDisplayScaleCore.targetLogicalSize(
                    scaleMilli: UInt32(scale), landscape: true, logicalShortPt: s, logicalLongPt: l
                ) == (long, short), "a zero axis derives both landscape dimensions")
            }
        }
        check(OPDDisplayScaleCore.targetLogicalSize(
            scaleMilli: 2688, landscape: true, logicalShortPt: 625, logicalLongPt: 937
        ) == (937, 625), "a complete custom pair overrides rounding")
        check(OPDDisplayScaleCore.targetLogicalSize(scaleMilli: 0, landscape: false) == (0, 0),
              "unspecified scale with no axes has no target")
    }

    private static func testSelectBestHiDpiModeRefreshPreservation() {
        let modes: [OPDDisplayModeCandidate] = [
            // 0: 1x non-HiDPI decoy at 120 Hz
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, pixelHeight: 672, refreshRate: 120.0),
            // 1: 60 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 60.0),
            // 2: 90 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 90.0),
            // 3: 120 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 120.0),
            // 4: 144 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 144.0),
            // 5: Different resolution at 144 Hz
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 144.0),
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
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 60.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: portraitModes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 120.0
        ) == 1, "portrait preferred 120 Hz must preserve 120 Hz instead of picking first 144 Hz entry")
    }

    private static func testSelectBestHiDpiModeFilteringAndMissing() {
        // Reject 1x and unsupported backings.
        let nonHiDpiOnly: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, pixelHeight: 672, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1512, pixelHeight: 1008, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 3024, pixelHeight: 2016, refreshRate: 120.0),
            // Swapped orientation (portrait when asking landscape)
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 120.0),
            // Different logical size
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 120.0),
        ]

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "must return nil when only 1x / unsupported / wrong-orientation modes exist")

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
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, pixelHeight: 1280, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, pixelHeight: 1280, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, pixelHeight: 1280, refreshRate: 90.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, pixelHeight: 1280, refreshRate: 144.0),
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
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 144.0),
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
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 119.996),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 120.005),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nearTolerance, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 1, "diffs 0.004 vs 0.005 (delta <= 0.01) must prefer higher refresh rate 120.005 Hz")

        // 5. Exact duplicate refresh rates -> keep earlier index
        let duplicates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 120.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duplicates, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 0, "identical refresh rates must keep earlier index")
    }

    private static func testRefreshRateBoundaries() {
        func selected(_ rates: [Double], preferred: Double) -> Int? {
            let modes = rates.map {
                OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1680,
                                        pixelHeight: 2520, refreshRate: $0)
            }
            return OPDDisplayScaleCore.selectBestHiDpiModeIndex(
                candidates: modes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: preferred
            )
        }

        check(selected([120, 120.0100005], preferred: 120) == 0, "reject rates just above the closed band")
        check(selected([120, 120.01], preferred: 120) == 1, "include exactly 120.01 Hz")
        check(selected([120, 120.0000005], preferred: 120) == 1, "prefer strictly higher rates without epsilon")
        check(selected([144, 144.01], preferred: 144) == 1, "include exactly 144.01 Hz")
        check(selected([59.99, 60], preferred: 60) == 1, "prefer the higher rate inside the band")
        check(selected([119, 121.01, 121.0100005], preferred: 120) == 1,
              "use the same closed band when the minimum error is nonzero")

        let unknown: [Double] = [.nan, -60, 0, .infinity, -.infinity]
        for preferred in unknown {
            check(selected(unknown + [60, 144, 144], preferred: preferred) == 6,
                  "unknown preference \(preferred) must pick the first highest valid rate")
            check(selected(unknown, preferred: preferred) == 0,
                  "all unknown rates must retain the earliest index for preference \(preferred)")
        }
        check(selected(unknown, preferred: 120) == 0, "all unknown candidates tie with a valid preference")
        check(selected(unknown + [144, 60, 60], preferred: 1) == 6,
              "zero and negative rates must never set the minimum error")
    }

    private static func testNativeBackingPreference() {
        // A native backing wins even if the legacy mode has an exact Hz match.
        let modes = [
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 144),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1680, pixelHeight: 2520, refreshRate: 120),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1680, pixelHeight: 2520, refreshRate: 60),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 144
        ) == 1, "native 1680x2520 at 120 Hz must beat legacy 1344x2016 at 144 Hz")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 90
        ) == 1, "equidistant native rates must prefer 120 Hz")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: .nan
        ) == 1, "unknown preference must pick the highest native rate")

        let nearTies = [120.0, 120.008, 120.016, 120.008].map {
            OPDDisplayModeCandidate(width: 640, height: 960, pixelWidth: 1680, pixelHeight: 2520, refreshRate: $0)
        }
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nearTies, targetWidth: 640, targetHeight: 960, preferredRefreshRate: 120
        ) == 1, "compare to the global minimum error and keep the first duplicate")
        let boundary = [120.0, 120.01, 120.01001].map {
            OPDDisplayModeCandidate(width: 640, height: 960, pixelWidth: 1680, pixelHeight: 2520, refreshRate: $0)
        }
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: boundary, targetWidth: 640, targetHeight: 960, preferredRefreshRate: 120
        ) == 1, "include the 0.01 Hz boundary and reject a higher rate outside it")
    }

    private static func testStrictBackingSizes() {
        let invalid = [
            (672, 1008), (1680, 2016), (1344, 2520), (1680, 2519),
            (1344, 2017), (2520, 1680), (2016, 3024), (1679, 2520)
        ].map { pw, ph in
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: pw, pixelHeight: ph, refreshRate: 144)
        }
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: invalid, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 144
        ) == nil, "reject 1x, mixed axes, swapped axes, near matches and oversized 3x modes")
        let legacy = OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, pixelHeight: 2016, refreshRate: 60)
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: invalid + [legacy], targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 144
        ) == invalid.count, "malformed native modes must allow exact legacy fallback")

        let custom = [
            OPDDisplayModeCandidate(width: 560, height: 840, pixelWidth: 1680, pixelHeight: 2520, refreshRate: 144),
            OPDDisplayModeCandidate(width: 560, height: 840, pixelWidth: 1120, pixelHeight: 1680, refreshRate: 60),
        ]
        check(OPDDisplayScaleCore.nativeBackingSize(width: 560, height: 840) == nil,
              "arbitrary logical sizes must not be treated as panel presets")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: custom, targetWidth: 560, targetHeight: 840, preferredRefreshRate: 144
        ) == 1, "only exact legacy 2x is supported outside the presets")
        check(OPDDisplayScaleCore.backingScale(width: 0, pixelWidth: 1680) == 0,
              "invalid logical width must not produce infinity")
        check(OPDDisplayScaleCore.backingScale(width: 672, pixelWidth: 1344) == 2,
              "legacy 2.5x effective scaling has a 2x backing")
    }

    private static func testRotatedPresets() {
        let portrait = [(2.0, 840, 1260), (2.5, 672, 1008), (2.625, 640, 960)]
        let rates = [60.0, 90.0, 120.0, 144.0]
        for degrees in [0, 90, 180, 270] {
            let landscape = degrees == 90 || degrees == 270
            let (pw, ph) = landscape ? (2520, 1680) : (1680, 2520)
            for (factor, short, long) in portrait {
                let (w, h) = landscape ? (long, short) : (short, long)
                let label = "\(degrees)° \(factor)x"
                check(OPDDisplayScaleCore.targetLogicalSize(factor: factor, landscape: landscape) == (w, h),
                      "\(label) must use the expected logical size")
                let native = OPDDisplayScaleCore.nativeBackingSize(width: w, height: h)
                check(native?.width == pw && native?.height == ph, "\(label) must use both panel axes")
                check(OPDDisplayScaleCore.backingScale(width: w, pixelWidth: pw) == factor,
                      "\(label) must report the exact fractional backing")
                let nativeModes = rates.map {
                    OPDDisplayModeCandidate(width: w, height: h, pixelWidth: pw, pixelHeight: ph, refreshRate: $0)
                }
                for (index, hz) in rates.enumerated() {
                    let duplicate = OPDDisplayModeCandidate(width: w, height: h, pixelWidth: w, pixelHeight: h, refreshRate: hz)
                    let legacy = OPDDisplayModeCandidate(width: w, height: h, pixelWidth: w * 2, pixelHeight: h * 2, refreshRate: hz)
                    let modes = [duplicate, legacy] + nativeModes + [nativeModes[index]]
                    check(OPDDisplayScaleCore.selectedPreset(for: duplicate) == nil,
                          "\(label) must not highlight a 1x duplicate")
                    check(OPDDisplayScaleCore.selectedPreset(for: legacy) == factor,
                          "\(label) must highlight exact legacy backing")
                    check(OPDDisplayScaleCore.selectedPreset(for: nativeModes[index]) == factor,
                          "\(label) must highlight native backing")
                    check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
                        candidates: modes, targetWidth: w, targetHeight: h, preferredRefreshRate: hz
                    ) == (factor == 2 ? 1 : index + 2), "\(label) \(hz) Hz must pick the first native match")
                    check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
                        candidates: [duplicate, legacy], targetWidth: w, targetHeight: h, preferredRefreshRate: hz
                    ) == 1, "\(label) \(hz) Hz must support the unpatched slot")
                }
            }
        }
    }

    private static func testSelectedPreset() {
        check(OPDDisplayScaleCore.selectedPreset(for: nil) == nil,
              "an offline or unreadable panel must leave all presets unselected")
        for (w, h, pw, ph) in [
            (672, 1008, 1680, 2016), (672, 1008, 1344, 2520),
            (1008, 672, 2520, 1679), (640, 960, 2520, 1680),
            (672, 1007, 1680, 2520), (672, 1007, 1344, 2014),
            (671, 1006, 1342, 2012), (0, 0, 0, 0)
        ] {
            let mode = OPDDisplayModeCandidate(width: w, height: h, pixelWidth: pw, pixelHeight: ph, refreshRate: 120)
            check(OPDDisplayScaleCore.selectedPreset(for: mode) == nil,
                  "invalid or custom \(w)x\(h) with \(pw)x\(ph) backing must not select a preset")
        }
    }

    private static func testCustomRotationModes() {
        let modes = [
            OPDDisplayModeCandidate(width: 1007, height: 671, pixelWidth: 2014, pixelHeight: 1342, refreshRate: 120),
            OPDDisplayModeCandidate(width: 1006, height: 671, pixelWidth: 1006, pixelHeight: 671, refreshRate: 120),
            OPDDisplayModeCandidate(width: 1006, height: 671, pixelWidth: 2012, pixelHeight: 1342, refreshRate: 60),
            OPDDisplayModeCandidate(width: 1006, height: 671, pixelWidth: 2012, pixelHeight: 1342, refreshRate: 120)
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1007, targetHeight: 671, preferredRefreshRate: 60
        ) == 0, "exact 671x1007 must outrank a 671x1006 mode at the preferred refresh")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1006, targetHeight: 671, preferredRefreshRate: 120
        ) == 3, "rotated 671x1006 must restore both exact axes and the original 120 Hz")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1006, targetHeight: 671, preferredRefreshRate: 60
        ) == 2, "rotated 671x1006 must preserve 60 Hz when requested")
    }

    private static func testBackingReapply() {
        func mode(_ pw: Int, _ ph: Int) -> OPDDisplayModeCandidate {
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: pw, pixelHeight: ph, refreshRate: 120)
        }
        let legacy = mode(1920, 1280)
        let native = mode(2520, 1680)
        check(OPDDisplayScaleCore.shouldReapplyMode(current: mode(960, 640), target: legacy),
              "1x downgrade must be restored even on an unpatched slot")
        check(OPDDisplayScaleCore.shouldReapplyMode(current: mode(960, 640), target: native),
              "1x downgrade must be restored on a native slot")
        check(OPDDisplayScaleCore.shouldReapplyMode(current: legacy, target: native),
              "upgrade stale 2x when native backing is available at the same Hz")
        check(OPDDisplayScaleCore.shouldReapplyMode(current: mode(2520, 1280), target: native),
              "pixel height alone must trigger reapply")
        check(OPDDisplayScaleCore.shouldReapplyMode(current: mode(1920, 1680), target: native),
              "pixel width alone must trigger reapply")
        check(!OPDDisplayScaleCore.shouldReapplyMode(current: legacy, target: legacy),
              "the best available legacy mode is stable")
        check(!OPDDisplayScaleCore.shouldReapplyMode(current: native, target: native),
              "the best native mode is stable")
    }

    private static func testShouldReapplyModeAfterRotation() {
        func legacyMode(_ hz: Double) -> OPDDisplayModeCandidate {
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: hz)
        }

        for hz in [119.5, 119.7, 120.5] {
            check(!OPDDisplayScaleCore.shouldReapplyMode(current: legacyMode(hz), target: legacyMode(120)),
                  "both endpoints of the 0.5 Hz readback interval are valid")
        }
        for hz in [60.0, 119.499999, 120.500001, 144.0] {
            check(OPDDisplayScaleCore.shouldReapplyMode(current: legacyMode(hz), target: legacyMode(120)),
                  "rate drift beyond the readback band requires another transaction")
        }
        for unknown in [0.0, -1.0, .nan, .infinity] {
            let modes = [legacyMode(60), legacyMode(120)]
            let index = OPDDisplayScaleCore.selectBestHiDpiModeIndex(
                candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: unknown
            )
            check(index == 1 && OPDDisplayScaleCore.shouldReapplyMode(current: modes[0], target: modes[1]),
                  "an unknown preference still requires verification of the chosen 120 Hz")
            check(!OPDDisplayScaleCore.shouldReapplyMode(current: modes[0], target: legacyMode(unknown)),
                  "an unknown candidate rate only requires matching dimensions")
            check(OPDDisplayScaleCore.shouldReapplyMode(current: legacyMode(unknown), target: modes[1]),
                  "an unknown current rate cannot verify a known candidate")
        }

        // Core regression: after rotating at 2.5x, logical dimensions match (1008x672),
        // but WindowServer dropped refresh rate from 144 Hz -> 60 Hz. Must NOT early-exit;
        // must re-select the 144 Hz 2x HiDPI candidate.
        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(60.0), target: legacyMode(144.0)
        ) == true, "same size with 144 Hz -> 60 Hz drift after rotation must trigger reapply")

        let postRotationModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, pixelHeight: 1344, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: postRotationModes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == 2, "re-selection with pre-rotation 144 Hz snapshot must pick 144 Hz mode over 60 Hz")

        // Same size and matching refresh rate (exact or within 0.5 Hz tolerance) -> early exit OK
        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(144.0), target: legacyMode(144.0)
        ) == false, "matching size and exact 144 Hz must allow early exit")

        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(143.7), target: legacyMode(144.0)
        ) == false, "matching size and Hz within 0.5 Hz tolerance must allow early exit")

        // Unknown post-rotation refresh rate when pre-rotation Hz was known -> reapply
        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(0.0), target: legacyMode(144.0)
        ) == true, "unknown current Hz with positive preferred Hz must trigger reapply")

        // An unknown selected rate with matching size allows early exit.
        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(60.0), target: legacyMode(0.0)
        ) == false, "matching size with no candidate Hz must allow early exit")

        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: legacyMode(60.0), target: legacyMode(.nan)
        ) == false, "matching size with NaN candidate Hz must allow early exit")

        // Size mismatch always triggers reapply even when refresh rate matches
        check(OPDDisplayScaleCore.shouldReapplyMode(
            current: OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, pixelHeight: 1680, refreshRate: 144),
            target: legacyMode(144)
        ) == true, "size mismatch must always trigger reapply even if Hz matches")

        let portraitCrop = OPDDisplayModeCandidate(width: 640, height: 914, pixelWidth: 1680, pixelHeight: 2400, refreshRate: 120)
        check(OPDDisplayScaleCore.selectedPreset(for: portraitCrop) == 2.625, "cropped native backing")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: [portraitCrop], targetWidth: 640, targetHeight: 960, preferredRefreshRate: 144
        ) == 0, "portrait native crop must survive rotation")
        // Duo hardware-cropped built-in panel (1680x2400 -> 1200x840 / 960x672 / 914x640)
        let duoLandscapeModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1200, height: 840, pixelWidth: 1200, pixelHeight: 840, refreshRate: 144.0), // 1x decoy
            OPDDisplayModeCandidate(width: 1200, height: 840, pixelWidth: 2400, pixelHeight: 1680, refreshRate: 120.0), // 1: 2.0x 120Hz
            OPDDisplayModeCandidate(width: 1200, height: 840, pixelWidth: 2400, pixelHeight: 1680, refreshRate: 144.0), // 2: 2.0x 144Hz
            OPDDisplayModeCandidate(width: 960,  height: 672, pixelWidth: 1920, pixelHeight: 1344, refreshRate: 120.0), // 3: 2.5x 120Hz
            OPDDisplayModeCandidate(width: 960,  height: 672, pixelWidth: 1920, pixelHeight: 1344, refreshRate: 144.0), // 4: 2.5x 144Hz
            OPDDisplayModeCandidate(width: 914,  height: 640, pixelWidth: 1828, pixelHeight: 1280, refreshRate: 144.0), // 5: 2.625x 144Hz
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duoLandscapeModes, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 144.0
        ) == 2, "Duo 2.0x landscape must resolve 1260x840 -> 1200x840 @144Hz")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duoLandscapeModes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 3, "Duo 2.5x landscape must resolve 1008x672 -> 960x672 @120Hz")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duoLandscapeModes, targetWidth: 960, targetHeight: 640, preferredRefreshRate: 144.0
        ) == 5, "Duo 2.625x landscape must resolve 960x640 -> 914x640 @144Hz (not 960x672)")
    }

    private static func testDetectFactor() {
        // Exact presets (landscape & portrait)
        check(OPDDisplayScaleCore.detectFactor(width: 1260, height: 840) == 2.0,
              "1260x840 must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 840, height: 1260) == 2.0,
              "840x1260 must detect 2.0")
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
              "1x native 2520x1680 (eff=1.0) must default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 1120, height: 746) == 2.5,
              "intermediate ~2.25x (eff=2.252) outside 2.0 tolerance must default to 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 1200, height: 800) == 2.0,
              "shortEdge 800 (eff=2.1, within 0.2 of 2.0) must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 975, height: 650) == 2.625,
              "shortEdge 650 (eff=2.585, within 0.08 of 2.625) must detect 2.625")
    }
}

#if OPD_DISPLAY_BRIDGE_TEST
import AppKit

// macOS Gate C integration suite. Compile OPDHidBridge.mm with
// -Ddlsym=opdTestLookup -Dconnect=opdTestConnect -Dgeteuid=opdTestEuid,
// then link that object with this test using
// -D OPD_DISPLAY_BRIDGE_TEST -import-objc-header .../OPDHidBridge.h
// -framework AppKit -framework IOKit -framework ApplicationServices -lc++.
// The test executable supplies the CG functions used by the real bridge.
private let ordinaryDisplay: UInt32 = 0xFF01
private let legacyDisplay: UInt32 = 0xFF02
private var legacyRotation = 0.0
private var resetDisplays: [UInt32] = []

@_cdecl("opd_reload_control_center") func reloadControlCenter() {}
private let aquaSession: [String: Any] = [
    "kCGSSessionOnConsoleKey": true, "kCGSessionLoginDoneKey": true,
    "kCGSSessionUserIDKey": 501, "kCGSSessionUserNameKey": NSUserName()
]
private let sessionLock = NSLock()
private var currentSession: NSDictionary? = aquaSession as NSDictionary
private var processUID: UInt32 = 501
private func setSession(_ session: [String: Any]?, uid: UInt32 = 501) {
    sessionLock.withLock {
        currentSession = session as NSDictionary?
        processUID = uid
    }
}
@_cdecl("opdTestEuid") func testEuid() -> UInt32 { sessionLock.withLock { processUID } }
@_cdecl("CGSessionCopyCurrentDictionary") func consoleSession() -> UnsafeRawPointer? {
    guard let session = sessionLock.withLock({ currentSession }) else { return nil }
    return UnsafeRawPointer(Unmanaged.passRetained(session).toOpaque())
}
@_cdecl("CGMainDisplayID") func mainDisplay() -> UInt32 { ordinaryDisplay }
@_cdecl("CGGetOnlineDisplayList")
func onlineDisplays(_ limit: UInt32, _ ids: UnsafeMutablePointer<UInt32>,
                    _ count: UnsafeMutablePointer<UInt32>) -> Int32 {
    precondition(limit >= 2)
    ids[0] = ordinaryDisplay
    ids[1] = legacyDisplay
    count.pointee = 2
    return 0
}
@_cdecl("CGDisplayIsBuiltin") func isBuiltin(_ id: UInt32) -> UInt32 { id == legacyDisplay ? 1 : 0 }
@_cdecl("CGDisplayVendorNumber") func vendor(_ id: UInt32) -> UInt32 { 0x0610 }
@_cdecl("CGDisplayModelNumber") func model(_ id: UInt32) -> UInt32 {
    id == legacyDisplay && panelMode != nil ? 0x2515 : 0x9876
}
@_cdecl("CGDisplayIsInMirrorSet") func mirrored(_ id: UInt32) -> UInt32 { 0 }
@_cdecl("CGDisplayMirrorsDisplay") func mirrorTarget(_ id: UInt32) -> UInt32 { 0 }
@_cdecl("CGDisplayPixelsWide") func displayWidth(_ id: UInt32) -> Int { 1920 }
@_cdecl("CGDisplayPixelsHigh") func displayHeight(_ id: UInt32) -> Int { 1080 }
@_cdecl("CGDisplayRotation") func rotation(_ id: UInt32) -> Double {
    id == legacyDisplay ? legacyRotation : 0
}

private final class PanelMode: NSObject {
    let id: Int32
    let width, height, pixelWidth, pixelHeight: Int
    init(_ id: Int32, _ width: Int, _ height: Int, _ pixelWidth: Int, _ pixelHeight: Int) {
        self.id = id
        self.width = width
        self.height = height
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
    }
}

private let legacyBacking = PanelMode(1, 672, 1008, 1344, 2016)
private let nativeBacking = PanelMode(2, 672, 1008, 1680, 2520)
private let cliSave = PanelMode(3, 640, 960, 1680, 2520)
private let landscape2500 = PanelMode(5, 1008, 672, 2520, 1680)
private let landscape2625 = PanelMode(6, 960, 640, 2520, 1680)
private var panelMode: PanelMode?
private var stagedMode: PanelMode?
private var duringRotation: (() -> Void)?
private var beforeCommit: (() -> Void)?
private var commits = 0
private var cancellations = 0

@_cdecl("CGDisplayCopyDisplayMode") func currentMode(_ id: UInt32) -> UnsafeRawPointer? {
    guard id == legacyDisplay, let panelMode else { return nil }
    return UnsafeRawPointer(Unmanaged.passRetained(panelMode).toOpaque())
}
@_cdecl("CGDisplayModeRelease") func releaseMode(_ ptr: UnsafeRawPointer?) {
    if let ptr { Unmanaged<PanelMode>.fromOpaque(ptr).release() }
}
@_cdecl("CGDisplayCopyAllDisplayModes")
func availableModes(_ id: UInt32, _ options: UnsafeRawPointer?) -> UnsafeRawPointer {
    let modes = [legacyBacking, nativeBacking, cliSave, landscape2500, landscape2625] as NSArray
    return UnsafeRawPointer(Unmanaged.passRetained(modes).toOpaque())
}
private func mode(_ ptr: UnsafeRawPointer) -> PanelMode {
    Unmanaged<PanelMode>.fromOpaque(ptr).takeUnretainedValue()
}
@_cdecl("CGDisplayModeGetWidth") func width(_ ptr: UnsafeRawPointer) -> Int { mode(ptr).width }
@_cdecl("CGDisplayModeGetHeight") func height(_ ptr: UnsafeRawPointer) -> Int { mode(ptr).height }
@_cdecl("CGDisplayModeGetPixelWidth") func pixelWidth(_ ptr: UnsafeRawPointer) -> Int { mode(ptr).pixelWidth }
@_cdecl("CGDisplayModeGetPixelHeight") func pixelHeight(_ ptr: UnsafeRawPointer) -> Int { mode(ptr).pixelHeight }
@_cdecl("CGDisplayModeGetRefreshRate") func rate(_ ptr: UnsafeRawPointer) -> Double { 120 }
@_cdecl("CGDisplayModeGetIODisplayModeID") func modeID(_ ptr: UnsafeRawPointer) -> Int32 { mode(ptr).id }

@_cdecl("CGBeginDisplayConfiguration")
func beginConfig(_ config: UnsafeMutablePointer<OpaquePointer?>) -> Int32 {
    config.pointee = OpaquePointer(bitPattern: 1)
    return 0
}
@_cdecl("CGConfigureDisplayWithDisplayMode")
func stageMode(_ config: OpaquePointer, _ id: UInt32, _ ptr: UnsafeRawPointer, _ options: UnsafeRawPointer?) -> Int32 {
    precondition(id == legacyDisplay && stagedMode == nil)
    stagedMode = mode(ptr)
    beforeCommit?()
    return 0
}
@_cdecl("CGCancelDisplayConfiguration") func cancelConfig(_ config: OpaquePointer) -> Int32 {
    cancellations += 1
    stagedMode = nil
    return 0
}
@_cdecl("CGCompleteDisplayConfiguration")
func completeConfig(_ config: OpaquePointer, _ option: UInt32) -> Int32 {
    check(option == 1, "passive repair must be session-only")
    commits += 1
    panelMode = stagedMode
    stagedMode = nil
    return 0
}

private func testPassiveBackingRepair() {
    let bridge = OPDTouchBridge()
    let reconcile = NSSelectorFromString("reconcileDisplayState:")
    let saved = Data(#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":2500}"#.utf8)
    defer {
        panelMode = nil
        beforeCommit = nil
    }
    panelMode = legacyBacking
    bridge.perform(reconcile, with: saved)
    check(panelMode === nativeBacking && commits == 1 && cancellations == 0,
          "an unchanged 672x1008 desktop still gets native backing")

    // A permanent CLI save takes effect after the old repair has been staged.
    panelMode = legacyBacking
    beforeCommit = { panelMode = cliSave }
    bridge.perform(reconcile, with: saved)
    check(panelMode === cliSave && commits == 1 && cancellations == 1,
          "a mid-flight 640x960 save must cancel the stale 672x1008 repair")

    panelMode = legacyBacking
    let sameSize = PanelMode(4, 672, 1008, 1344, 2016)
    beforeCommit = { panelMode = sameSize }
    bridge.perform(reconcile, with: saved)
    check(panelMode === sameSize && commits == 1 && cancellations == 2,
          "a different mode ID at the same size also supersedes passive repair")

    panelMode = legacyBacking
    beforeCommit = { panelMode = nil }
    bridge.perform(reconcile, with: saved)
    check(panelMode == nil && commits == 1 && cancellations == 3,
          "a panel lost before commit must cancel the pending configuration")
}

@_cdecl("opdTestLookup")
func lookup(_ handle: UnsafeRawPointer?, _ name: UnsafePointer<CChar>) -> UnsafeRawPointer? {
    guard String(cString: name) == "SLSSetDisplayRotation" else { return nil }
    let rotate: @convention(c) (UInt32, UInt32) -> Int32 = { id, degrees in
        resetDisplays.append(id)
        if id == legacyDisplay {
            legacyRotation = Double(degrees)
            duringRotation?()
        }
        return 0
    }
    return unsafeBitCast(rotate, to: UnsafeRawPointer.self)
}

private func testDisplaySaveAcknowledgement() {
    let replies: [(String, Bool, String?)] = [
        (#"{"ok":true}"#, false, nil),
        // v0.5.4 returned its saved snapshot even when WindowServer sync failed.
        (#"{"ok":true,"present":true,"rotationDeg":90,"scaleMilli":2625,"autoRotateEnable":true,"rotationLocked":false,"dynamicVolumeKeys":true}"#, true, "unconfirmed"),
        (#"{"ok":true,"present":false,"rotationDeg":0,"scaleMilli":2500}"#, false, nil),
        (#"{"ok":true,"present":1,"rotationDeg":0,"scaleMilli":2500}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":45,"scaleMilli":2500}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":true,"scaleMilli":2500}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":4001}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":"2500"}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":true}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":2500.5}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":2500,"jsonSaved":true}"#, false, nil),
        (#"{"ok":true,"present":true,"rotationDeg":0,"scaleMilli":2500,"wsSync":"ok"}"#, false, nil),
        (#"{"ok":false,"present":true,"rotationDeg":0,"scaleMilli":2500}"#, false, nil),
        (#"{"ok":true,"wsSync":"ok"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":true}"#, false, nil),
        (#"{"ok":true,"jsonSaved":true,"wsSync":"unknown"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":true,"wsSync":"failed"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":true,"wsSync":true}"#, false, nil),
        (#"{"ok":1,"jsonSaved":true,"wsSync":"ok"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":1,"wsSync":"ok"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":"true","wsSync":"ok"}"#, false, nil),
        (#"{"ok":false,"jsonSaved":true,"wsSync":"skipped_stable_compat"}"#, false, nil),
        (#"{"ok":false,"jsonSaved":true,"wsSync":"failed","error":"windowserver_sync_failed"}"#, true, "failed"),
        (#"{"ok":false,"jsonSaved":false,"wsSync":"failed"}"#, false, nil),
        (#"{"ok":false,"jsonSaved":1,"wsSync":"failed"}"#, false, nil),
        (#"{"ok":true,"jsonSaved":true,"wsSync":"skipped_stable_compat"}"#, true, "skipped_stable_compat"),
        (#"{"ok":true,"jsonSaved":true,"wsSync":"ok"}"#, true, "ok")
    ]
    for (json, expectedSaved, expectedSync) in replies {
        guard let reply = try? JSONSerialization.jsonObject(with: Data(json.utf8)) as? [String: Any] else {
            check(false, "invalid reply fixture \(json)")
            continue
        }
        var wsSync: NSString? = "stale"
        let saved = OPDDisplaySaveAcknowledged(reply, &wsSync)
        check(saved == expectedSaved && wsSync as String? == expectedSync, "wrong acknowledgement for \(json)")
    }
}

private let panelUUID = "D6A04CA5-A41D-45CC-9D2C-564D03345D31"

@_cdecl("CGDisplayCreateUUIDFromDisplayID")
func displayUUID(_ id: UInt32) -> UnsafeRawPointer? {
    guard id == legacyDisplay, let uuid = CFUUIDCreateFromString(nil, panelUUID as CFString) else { return nil }
    return UnsafeRawPointer(Unmanaged.passRetained(uuid).toOpaque())
}

// Exercise the real start/stop and display paths without touching HID, shared
// files, distributed notifications or the synchronous daemon startup read.
private class DisplayTestBridge: OPDTouchBridge {
    @objc func loadMacOSTrackpadPreferencesIntoCfg() -> Bool { false }
    @objc func setupIOKitBridge() {}
    @objc func setupExternalKeyboardMonitor() {}
    @objc func setupDistributedNotifications() {}
    @objc func reconnectIOKitIfNeeded() {}
    @objc func pollKernelModeAndPrefsLight() {}
    @objc func pullFromKernelNotify(_ notify: Bool) -> Bool { false }
    @objc func pushConfigToKernel(withMode mode: UInt32) -> Bool { true }
    @objc func writeSharedModeState() {}
    @objc func writeSharedRotationState() {}
    @objc func postOrientationDidChange() {}
    @objc func reconcileDisplayStateFromUnlockDaemon() {}
    @objc func checkKernelOrientPropertyAnimated(_ animated: Bool) {}
}

private final class DisplayBridgeSpy: DisplayTestBridge {
    override init() {
        super.init()
        // Start before the desktop session becomes available. Each test
        // supplies the event that should initiate its first scale check.
        setSession(nil)
        start()
        setSession(aquaSession)
    }

    typealias SaveReply = (Bool, String?) -> Void
    var preferences: NSDictionary?
    var saves: [[UInt32]] = []
    var onSend: ((@escaping SaveReply) -> Void)?
    @objc func savedDesktopDisplaySets() -> NSDictionary? { preferences }
    @objc func syncDisplayStateToUnlockDaemon() {}

    @objc(sendDisplayScaleRequest:passiveGeneration:completion:)
    func sendDisplayScaleRequest(_ request: [String: Any], passiveGeneration: UInt64,
                                 completion: @escaping SaveReply) {
        check(request["persistScale"] as? Bool == true && request["builtinDisplayUuid"] as? String == panelUUID,
              "send a permanent save for the verified panel")
        saves.append(["scaleMilli", "logicalShortPt", "logicalLongPt"].compactMap { request[$0] as? UInt32 })
        if let onSend {
            onSend(completion)
        } else {
            completion(true, "ok")
        }
    }
}

private func testDelayedRotation() {
    let bridge = DisplayBridgeSpy()
    defer { bridge.stop() }
    defer { panelMode = nil; legacyRotation = 0 }
    panelMode = nativeBacking
    bridge.setValue(true, forKey: "rotationAnimation")
    var delayed: (() -> Void)?
    bridge.onRotationWillChange = { _, commit in delayed = commit }
    bridge.setDisplayRotationDeg(90, fromUser: true)
    check(delayed != nil && legacyRotation == 0, "the animation defers the actual rotation")
    panelMode = cliSave
    delayed?()
    check(legacyRotation == 90 && panelMode === landscape2625,
          "a permanent 640x960 save during animation must rotate to 960x640, not stale 1008x672")
}

private func config(_ uuid: String, _ w: Int, _ h: Int, _ scale: Double) -> NSDictionary {
    ["DisplayConfig": [["UUID": uuid, "CurrentInfo": ["Wide": w, "High": h, "Scale": scale]]]]
}

private func testRotationRestoreRace() {
    let old = ["Configs": [config(panelUUID, 672, 1008, 2.5)]] as NSDictionary
    let newer = ["Configs": [config(panelUUID, 960, 640, 2.625)]] as NSDictionary
    func rotate(_ change: (DisplayBridgeSpy) -> Void) {
        let bridge = DisplayBridgeSpy()
        defer { bridge.stop() }
        commits = 0
        cancellations = 0
        legacyRotation = 0
        panelMode = nativeBacking
        bridge.preferences = old
        change(bridge)
        bridge.setDisplayRotationDeg(90, fromUser: true)
        duringRotation = nil
        beforeCommit = nil
    }
    defer { panelMode = nil; legacyRotation = 0 }
    rotate { bridge in
        beforeCommit = {
            check(stagedMode === landscape2500, "the original 1008x672 restore must already be staged")
            panelMode = landscape2625
            bridge.preferences = newer
        }
    }
    check(panelMode === landscape2625 && commits == 0 && cancellations == 1,
          "cancel the staged 1008x672 restore when a 960x640 permanent save lands before commit")

    rotate { bridge in
        duringRotation = {
            panelMode = landscape2625
            bridge.preferences = newer
        }
    }
    check(panelMode === landscape2625 && commits == 0,
          "a 960x640 save after sampling but before mode enumeration also wins")

    rotate { bridge in beforeCommit = { bridge.preferences = newer } }
    check(commits == 0 && cancellations == 1 && stagedMode == nil,
          "a newer permanent preference must cancel even if live readback still lags")
    rotate { _ in beforeCommit = { panelMode = landscape2625 } }
    check(panelMode === landscape2625 && commits == 0,
          "a live change during staging must cancel even if the preference still lags")

    rotate { bridge in bridge.preferences = newer }
    check(panelMode === landscape2500 && commits == 1,
          "an older, unchanged preference must not override the session's sampled size")
    rotate { bridge in
        beforeCommit = { bridge.preferences = ["Configs": [config(panelUUID, 1008, 672, 2.5)]] }
    }
    check(panelMode === landscape2500 && commits == 1, "swapping axes alone must allow the restore")
}

private func testPermanentScaleSync() {
    func deliver(_ bridge: DisplayBridgeSpy, _ selector: String) {
        let action = NSSelectorFromString(selector)
        guard bridge.responds(to: action) else {
            check(false, "missing display handler \(selector)")
            return
        }
        bridge.perform(action, with: nil)
        RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    }
    defer { panelMode = nil }
    panelMode = cliSave
    let current = config(panelUUID.lowercased(), 960, 640, 2.625)
    let previous = config(panelUUID, 672, 1008, 2.5)
    let bridge = DisplayBridgeSpy()
    bridge.preferences = ["Configs": [previous, current]]
    deliver(bridge, "onScreenParametersChanged:")
    check(bridge.saves.isEmpty, "a session-only mode matching a historical config must not persist")
    bridge.preferences = ["Configs": [current, previous]]
    deliver(bridge, "onScreenParametersChanged:")
    check(bridge.saves == [[2625, 640, 960]], "System Settings permanent change must refresh the login snapshot")
    bridge.stop()

    let cli = DisplayBridgeSpy()
    cli.preferences = ["Configs": [current]]
    deliver(cli, "onDisplayScaleSaved:")
    check(cli.saves == [[2625, 640, 960]], "CLI hint rechecks permanent state even without a mode change")
    cli.stop()
    let resume = DisplayBridgeSpy()
    resume.preferences = ["Configs": [current]]
    deliver(resume, "onSessionDidBecomeActive:")
    check(resume.saves == [[2625, 640, 960]], "resume catches a permanent save made while the bridge was offline")
    resume.stop()

    for rejected in [config("EXTERNAL", 640, 960, 2.625), config(panelUUID, 640, 961, 2.625),
                     config(panelUUID, 640, 960, 2.0), previous] {
        let invalid = DisplayBridgeSpy()
        invalid.preferences = ["Configs": [rejected]]
        deliver(invalid, "onDisplayScaleSaved:")
        check(invalid.saves.isEmpty, "a hint cannot authorize stale, mismatched or external geometry")
        invalid.stop()
    }
}

private func testPassiveScaleRetries() {
    let previous = ["Configs": [config(panelUUID, 640, 960, 2.625)]] as NSDictionary
    let next = ["Configs": [config(panelUUID, 672, 1008, 2.5)]] as NSDictionary
    let saved: [UInt32] = [2625, 640, 960]
    let updated: [UInt32] = [2500, 672, 1008]
    let hint = NSSelectorFromString("onDisplayScaleSaved:")
    panelMode = cliSave
    defer { panelMode = nil }
    let restart = DisplayBridgeSpy()
    let unavailable = DisplayBridgeSpy()
    let stale = DisplayBridgeSpy()
    let confirmed = DisplayBridgeSpy()
    let superseded = DisplayBridgeSpy()
    var lateReply: DisplayBridgeSpy.SaveReply?
    restart.onSend = { [weak restart] reply in
        switch restart?.saves.count {
        case 1: reply(false, nil)
        case 2: reply(false, "failed")
        default: reply(true, "ok")
        }
    }
    unavailable.onSend = { $0(false, nil) }
    stale.onSend = { $0(false, nil) }
    superseded.onSend = { lateReply = $0 }
    let observers = [restart, unavailable, stale, confirmed, superseded]
    defer { observers.forEach { $0.stop() } }
    for bridge in observers {
        bridge.preferences = previous
        bridge.perform(hint, with: nil)
    }
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    check(observers.allSatisfy { $0.saves == [saved] }, "each request must wait for a reply or backoff")
    panelMode = nativeBacking
    for bridge in observers where bridge !== stale { bridge.preferences = next }
    superseded.onSend = nil
    superseded.persistDisplayScaleMilli(2500, logicalShortPt: 672, logicalLongPt: 1008) { ok, _ in
        check(ok, "an explicit save should succeed while a passive reply is outstanding")
    }
    check(lateReply != nil, "the original passive request must still be outstanding")
    lateReply?(false, nil)
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 3.2))
    check(restart.saves == [saved, updated, updated],
          "retry an unavailable daemon and a rejected save using freshly verified dimensions")
    check(unavailable.saves == [saved, updated, updated], "a persistent outage must stop after two retries")
    check(stale.saves == [saved], "do not resend if the live panel no longer matches the saved preference")
    check(confirmed.saves == [saved], "an acknowledged save must stop retries")
    check(superseded.saves == [saved, updated], "an old failure must not retry after an explicit save")
}

// Redirect only the bridge's connect(2). Its serial queue still performs the
// actual write/read exchange and waits for the test peer's acknowledgement.
private var onDisplayRequest: (([String: Any]) -> Void)?
@_cdecl("opdTestConnect")
func testConnect(_ fd: Int32, _ address: UnsafeRawPointer, _ length: UInt32) -> Int32 {
    var pair: [Int32] = [-1, -1]
    guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { return -1 }
    defer { close(pair[0]) }
    let peer = FileHandle(fileDescriptor: pair[1], closeOnDealloc: true)
    guard dup2(pair[0], fd) == fd else { return -1 }
    DispatchQueue.main.async {
        defer { peer.closeFile() }
        guard let request = try? JSONSerialization.jsonObject(with: peer.availableData) as? [String: Any],
              request["cmd"] as? String == "sync_display_state", let onDisplayRequest else {
            check(false, "unexpected display IPC")
            return
        }
        onDisplayRequest(request)
        peer.write(Data("{\"ok\":true,\"jsonSaved\":true,\"wsSync\":\"ok\"}\n".utf8))
    }
    return 0
}

private final class QueuedDisplayBridge: DisplayTestBridge {
    var preferences: NSDictionary?
    var rotateBeforeSend = false

    @objc func savedDesktopDisplaySets() -> NSDictionary? {
        if rotateBeforeSend {
            // This read runs on _displaySyncQueue. Enqueue a rotation before
            // the bridge posts its mode validation to main. The rotation RPC
            // can only start once that validation has been posted.
            DispatchQueue.main.async { self.syncRotation() }
        }
        return preferences
    }

    func syncRotation() { perform(NSSelectorFromString("syncDisplayStateToUnlockDaemon")) }
    func scheduleCheck() { perform(NSSelectorFromString("scheduleDesktopScaleCheck")) }
}

private func testDesktopScaleSession() {
    defer {
        setSession(aquaSession)
        panelMode = nil
        onDisplayRequest = nil
    }
    var saved: UInt32 = 0
    var rotations = 0
    var writes: [UInt32] = []
    onDisplayRequest = { request in
        if request["persistScale"] as? Bool == false {
            rotations += 1
        } else if let scale = request["scaleMilli"] as? UInt32 {
            saved = scale
            writes.append(scale)
        } else {
            check(false, "missing scale or rotation flag")
        }
    }
    let desktop = QueuedDisplayBridge()
    panelMode = cliSave
    desktop.preferences = ["Configs": [config(panelUUID, 640, 960, 2.625)]]
    desktop.start()
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    desktop.stop()
    check(saved == 2625 && rotations == 1, "Aqua must save the desktop snapshot")
    rotations = 0

    // LoginWindow starts the same bridge with a different, internally
    // consistent permanent preference and live mode on the same panel.
    let bridge = QueuedDisplayBridge()
    setSession(["kCGSSessionOnConsoleKey": true, "kCGSessionLoginDoneKey": false,
                "kCGSSessionUserIDKey": 0, "kCGSSessionUserNameKey": "loginwindow"], uid: 0)
    panelMode = PanelMode(7, 840, 1260, 1680, 2520)
    bridge.preferences = ["Configs": [config(panelUUID, 840, 1260, 2.0)]]
    bridge.start()
    defer { bridge.stop() }
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    check(rotations == 1 && saved == 2625 && writes == [2625],
          "LoginWindow startup must sync rotation without replacing 2.625x with 2x: \(writes)")

    let invalidFields: [(String, Any?)] = [
        ("kCGSSessionOnConsoleKey", false), ("kCGSessionLoginDoneKey", false),
        ("kCGSessionLoginDoneKey", nil), ("kCGSSessionUserIDKey", 0), ("kCGSSessionUserIDKey", 502),
        ("kCGSSessionUserNameKey", "loginwindow"), ("kCGSSessionUserNameKey", "")
    ]
    for (key, value) in invalidFields {
        var session = aquaSession
        session[key] = value
        setSession(session)
        bridge.scheduleCheck()
        RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.3))
        check(writes == [2625], "reject passive sync with invalid session field \(key)")
    }
    setSession(nil)
    bridge.scheduleCheck()
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.3))
    check(writes == [2625], "a missing Quartz session cannot authorize a passive save")
    var acknowledged = false
    bridge.persistDisplayScaleMilli(2000, logicalShortPt: 840, logicalLongPt: 1260) { ok, _ in
        acknowledged = ok
    }
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.3))
    check(acknowledged && writes == [2625, 2000], "a user-initiated save keeps its own validation and reply")
}

private func testQueuedPassiveScaleSave() {
    let bridge = QueuedDisplayBridge()
    bridge.start()
    defer {
        bridge.stop()
        panelMode = nil
        onDisplayRequest = nil
    }
    panelMode = cliSave
    bridge.preferences = ["Configs": [config(panelUUID, 640, 960, 2.625)]]
    bridge.rotateBeforeSend = true
    var received: [UInt32] = []
    var acknowledged = false
    onDisplayRequest = { request in
        if request["persistScale"] as? Bool == false {
            // The validated 2.625x request is already queued behind this RPC.
            // Invalidate it before returning the rotation reply to the worker.
            received.append(0)
            bridge.persistDisplayScaleMilli(2500, logicalShortPt: 672, logicalLongPt: 1008) { ok, sync in
                acknowledged = ok && sync == "ok"
            }
        } else if let scale = request["scaleMilli"] as? UInt32 {
            received.append(scale)
        }
    }
    bridge.scheduleCheck()
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    check(acknowledged && received == [0, 2500],
          "only rotation and the explicit 2.5x request may reach the socket: \(received)")
}

private func testDisplayLifecycle() {
    let scenarios: [(restart: Bool, animate: Bool, expected: [UInt32])] = [
        (false, false, []), (true, false, [0, 2625]),
        (false, true, []), (true, true, [0, 90, 2625])
    ]
    for (restart, animate, expected) in scenarios {
        weak var retired: QueuedDisplayBridge?
        var oldCommit: (() -> Void)?
        autoreleasepool {
            let bridge = QueuedDisplayBridge()
            retired = bridge
            defer {
                bridge.stop()
                onDisplayRequest = nil
                panelMode = nil
                legacyRotation = 0
            }
            // Start with the panel offline to isolate subsequent IPC.
            bridge.start()
            panelMode = cliSave
            bridge.preferences = ["Configs": [config(panelUUID, 640, 960, 2.625)]]
            resetDisplays.removeAll()
            var requests: [UInt32] = []
            onDisplayRequest = { request in
                let field = request["persistScale"] as? Bool == true ? "scaleMilli" : "rotationDeg"
                requests.append(request[field] as? UInt32 ?? .max)
            }
            if animate {
                bridge.setValue(true, forKey: "rotationAnimation")
                bridge.onRotationWillChange = { degrees, commit in
                    if degrees == 180 { oldCommit = commit } else { commit() }
                }
                bridge.setDisplayRotationDeg(180, fromUser: true)
                check(oldCommit != nil && resetDisplays.isEmpty, "defer the original 180° rotation")
            } else {
                NSWorkspace.shared.notificationCenter.post(name: NSWorkspace.sessionDidBecomeActiveNotification,
                                                           object: nil)
            }
            bridge.stop()
            if restart {
                bridge.start()
                if animate { bridge.setDisplayRotationDeg(90, fromUser: true) }
            }
            oldCommit?()
            // Cover the 160 ms activation delay and subsequent 120 ms scale check.
            RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.65))
            let rotated = restart && animate
            check(requests == expected && resetDisplays == (rotated ? [legacyDisplay] : []) &&
                  legacyRotation == (rotated ? 90 : 0),
                  "\(animate ? "180° commit" : "activation") after \(restart ? "restart" : "stop"): " +
                  "expected IPC \(expected), got \(requests), SLS calls \(resetDisplays.count), angle \(legacyRotation)")
        }
        withExtendedLifetime(oldCommit) {
            check(retired == nil, "a delayed commit or notification observer retained the stopped bridge")
        }
    }
}

private func testOfflinePanelExternalReset() {
    let bridge = DisplayTestBridge()
    var notifications: [Int32] = []
    bridge.onStateChanged = { [weak bridge] in
        if let bridge { notifications.append(bridge.externalDisplayRotationDeg) }
    }
    bridge.start()
    defer { bridge.stop() }
    check(bridge.builtinDisplayID == 0 && bridge.hasExternalDisplay, "only external displays are online")
    legacyRotation = 90
    NotificationCenter.default.post(name: NSApplication.didChangeScreenParametersNotification, object: nil)
    check(bridge.externalDisplayRotationDeg == 90, "second built-in-flagged external needs reset")
    bridge.resetExternalDisplaysToUpright()
    check(resetDisplays == [legacyDisplay], "only the rotated external must receive a reset")
    check(bridge.externalDisplayRotationDeg == 0 && legacyRotation == 0, "reset must refresh the summary")
    check(notifications == [0, 90, 0], "report external-only rotation and reset with the tablet offline")
}
#endif
