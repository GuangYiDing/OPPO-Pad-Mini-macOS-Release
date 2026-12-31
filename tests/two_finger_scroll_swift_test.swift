// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDTwoFingerScrollCore.swift:
//   1. Allowlist policy (off / allowlist / allApps, own-bundle guard, wildcards, normalization)
//   2. Natural scrolling ON vs OFF vertical & horizontal wheel signs
//   3. Deadband suppression, fractional accumulator continuity, speed scaling & clamping
//   4. Pinch-to-zoom rejection (spread, contract, and late pinch) with lift-reset lockout
//   5. Speed-symmetry guard (anchored thumb + moving finger)
//   6. 3/4/5-finger lockout including staggered 3->2->1 liftoff
//   7. Staggered 0->1->2 acquisition and post-scroll 2->1->2 bounce lockout
//   8. Excluded rect (virtual keyboard / own UI) rejection
//   9. Cancel (while touching vs while idle) and full reset state transitions

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func twoPts(_ x0: CGFloat, _ y0: CGFloat, _ x1: CGFloat, _ y1: CGFloat,
                    id0: UInt8 = 1, id1: UInt8 = 2) -> [OPDTouchPoint] {
    [
        OPDTouchPoint(id: id0, position: CGPoint(x: x0, y: y0)),
        OPDTouchPoint(id: id1, position: CGPoint(x: x1, y: y1)),
    ]
}

@main
struct TwoFingerScrollSwiftTest {
    static func main() {
        testAllowlistPolicy()
        testNaturalAndClassicDirections()
        testDeadbandAccumulatorAndScaling()
        testPinchRejection()
        testAsymmetricThumbGuard()
        testMultiFingerLockout()
        testStaggeredStartAndBounceLockout()
        testExcludedRectAndAppFilter()
        testCancelAndReset()

        if failures > 0 {
            fputs("FAILED: two_finger_scroll_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: two_finger_scroll_swift_test")
    }

    private static func testAllowlistPolicy() {
        let defaults = OPDTwoFingerScrollPolicy.defaultAllowlist
        check(defaults.contains("net.2dust.v2rayN"), "default allowlist includes v2rayN")

        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .off, bundleID: "net.2dust.v2rayN", allowlist: defaults),
            "off scope never handles any app")
        check(OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: "net.2dust.v2rayn", allowlist: defaults),
            "allowlist matches case-insensitively")
        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: "com.apple.finder", allowlist: defaults),
            "native Finder is excluded in allowlist mode")
        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: "com.apple.Safari", allowlist: defaults),
            "native Safari is excluded in allowlist mode")
        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: nil, allowlist: defaults),
            "missing bundle ID is rejected in allowlist mode")
        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allApps, bundleID: "org.unixnu.OPDTouchControl", allowlist: defaults),
            "OPDTouchControl itself is always excluded even in allApps mode")
        check(OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allApps, bundleID: "com.apple.Safari", allowlist: defaults),
            "allApps allows third-party and system apps other than self")

        let wild = ["net.2dust.*", "*"]
        check(OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: "net.2dust.v2rayN.helper", allowlist: wild),
            "prefix wildcard matches sub-bundle")
        check(!OPDTwoFingerScrollPolicy.shouldHandleApp(
            scope: .allowlist, bundleID: "com.apple.Notes", allowlist: wild),
            "bare wildcard '*' is ignored in allowlist mode")

        let parsed = OPDTwoFingerScrollPolicy.normalizeAllowlist(" net.2dust.v2rayN, com.tencent.xinWeChat;\nNET.2DUST.V2RAYN  org.telegram.desktop ")
        check(parsed == ["net.2dust.v2rayN", "com.tencent.xinWeChat", "org.telegram.desktop"],
              "normalizeAllowlist splits separators, trims, and deduplicates case-insensitively")
    }

    private static func testNaturalAndClassicDirections() {
        let naturalCfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        var eng = OPDTwoFingerScrollEngine()
        // Frame 0: acquire
        check(eng.process(twoPts(200, 300, 260, 300), config: naturalCfg) == nil, "acquire frame emits nil")
        // Drag fingers UP (+15 pt in AppKit): natural scroll pulls content UP => wheel1 < 0 (scroll down)
        let evUp = eng.process(twoPts(200, 315, 260, 315), config: naturalCfg)
        check(evUp != nil && evUp!.deltaY < 0 && evUp!.deltaX == 0 && evUp!.isScrollStart,
              "natural UP finger drag produces negative wheel1 and isScrollStart=true")
        // Drag fingers RIGHT (+12 pt): natural scroll pulls content RIGHT => wheel2 > 0 (scroll left)
        let evRight = eng.process(twoPts(212, 315, 272, 315), config: naturalCfg)
        check(evRight != nil && evRight!.deltaX > 0 && evRight!.deltaY == 0 && !evRight!.isScrollStart,
              "natural RIGHT finger drag produces positive wheel2 and isScrollStart=false")

        // Classic (naturalScroll = false): UP finger drag => wheel1 > 0, RIGHT => wheel2 < 0
        let classicCfg = OPDTwoFingerScrollConfig(naturalScroll: false, scrollScale: 0.5)
        eng.reset()
        _ = eng.process(twoPts(200, 300, 260, 300), config: classicCfg)
        let evClassicUp = eng.process(twoPts(200, 315, 260, 315), config: classicCfg)
        check(evClassicUp != nil && evClassicUp!.deltaY > 0,
              "classic UP finger drag produces positive wheel1")
        let evClassicRight = eng.process(twoPts(212, 315, 272, 315), config: classicCfg)
        check(evClassicRight != nil && evClassicRight!.deltaX < 0,
              "classic RIGHT finger drag produces negative wheel2")
    }

    private static func testDeadbandAccumulatorAndScaling() {
        let slowCfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.0, deadbandPt: 8.0)
        let fastCfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 1.0, deadbandPt: 8.0)
        var eng = OPDTwoFingerScrollEngine()
        _ = eng.process(twoPts(100, 200, 160, 200), config: slowCfg)
        // Below deadband (3 pt, then 6 pt)
        check(eng.process(twoPts(100, 203, 160, 203), config: slowCfg) == nil, "3 pt stays inside deadband")
        check(eng.process(twoPts(100, 206, 160, 206), config: slowCfg) == nil, "6 pt stays inside deadband")
        check(!eng.isScrolling, "not scrolling inside deadband")
        // Cross deadband (9 pt total, +3 pt step)
        let unlocked = eng.process(twoPts(100, 209, 160, 209), config: slowCfg)
        check(eng.isScrolling && unlocked != nil && unlocked!.isScrollStart, "crosses deadband and unlocks")

        // Fractional accumulation across tiny 0.5 pt steps (gain = 0.65 => 0.325 px/frame; 4 frames => >= 1 px)
        var emitted = 0
        var y: CGFloat = 209
        for _ in 0..<4 {
            y += 0.5
            if let ev = eng.process(twoPts(100, y, 160, y), config: slowCfg) {
                emitted += abs(Int(ev.deltaY))
            }
        }
        check(emitted >= 1, "sub-pixel fractional steps accumulate and emit")

        // Speed scaling: fast > slow for identical 20 pt drag
        var engSlow = OPDTwoFingerScrollEngine()
        var engFast = OPDTwoFingerScrollEngine()
        _ = engSlow.process(twoPts(100, 200, 160, 200), config: slowCfg)
        _ = engFast.process(twoPts(100, 200, 160, 200), config: fastCfg)
        let sEv = engSlow.process(twoPts(100, 220, 160, 220), config: slowCfg)
        let fEv = engFast.process(twoPts(100, 220, 160, 220), config: fastCfg)
        check(sEv != nil && fEv != nil && abs(fEv!.deltaY) > abs(sEv!.deltaY),
              "higher scrollScale produces larger pixel delta")

        // Clamping: huge jump is clamped to maxDeltaPerEventPx
        let clampCfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 1.0, maxDeltaPerEventPx: 50)
        let jumpEv = engFast.process(twoPts(100, 1220, 160, 1220), config: clampCfg)
        check(jumpEv != nil && jumpEv!.deltaY == -50, "delta is clamped to maxDeltaPerEventPx")
    }

    private static func testPinchRejection() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        // Spread pinch (centroid stationary, span grows by 40 pt)
        var eng = OPDTwoFingerScrollEngine()
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        check(eng.process(twoPts(180, 300, 280, 300), config: cfg) == nil, "spread pinch emits nil")
        // Subsequent parallel drag before lift must remain locked out
        check(eng.process(twoPts(180, 340, 280, 340), config: cfg) == nil, "pinch lockout persists until lift")
        // Full lift clears lockout
        _ = eng.process([], config: cfg)
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        let afterLift = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(afterLift != nil && afterLift!.deltaY < 0, "scroll resumes cleanly after full lift")

        // Contract pinch with slight centroid drift (span shrinks by 36 pt, centroid shifts 6 pt)
        eng.reset()
        _ = eng.process(twoPts(150, 300, 350, 300), config: cfg)
        check(eng.process(twoPts(174, 306, 338, 306), config: cfg) == nil, "contract pinch emits nil")
        check(eng.process(twoPts(174, 350, 338, 350), config: cfg) == nil, "contract pinch latches lockout")

        // Late pinch after scroll already unlocked aborts and latches until full lift
        eng.reset()
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        let started = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(started != nil && eng.isScrolling, "scroll unlocked before late pinch")
        check(eng.process(twoPts(185, 320, 275, 320), config: cfg) == nil, "late opposing spread aborts scroll")
        check(!eng.isScrolling, "isScrolling cleared after late pinch")
        check(eng.process(twoPts(185, 360, 275, 360), config: cfg) == nil, "late pinch stays locked out until lift")
    }

    private static func testAsymmetricThumbGuard() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        var eng = OPDTwoFingerScrollEngine()
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        // Finger 0 anchored, finger 1 sweeps +16 pt vertically => centroid moves 8 pt (> deadband),
        // but asymmetry guard must refuse to unlock scroll.
        check(eng.process(twoPts(200, 300, 260, 316), config: cfg) == nil,
              "anchored thumb + single moving finger does not unlock scroll")
        check(!eng.isScrolling, "engine stays locked when only one finger moves")
    }

    private static func testMultiFingerLockout() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        var eng = OPDTwoFingerScrollEngine()
        // Staggered 3 -> 2 -> 1 -> 0 liftoff must never emit scroll
        let three = [
            OPDTouchPoint(id: 1, position: CGPoint(x: 200, y: 300)),
            OPDTouchPoint(id: 2, position: CGPoint(x: 250, y: 300)),
            OPDTouchPoint(id: 3, position: CGPoint(x: 300, y: 300)),
        ]
        check(eng.process(three, config: cfg) == nil, "3 fingers emit nil")
        check(eng.process(twoPts(200, 320, 250, 320), config: cfg) == nil, "staggered 3->2 emits nil")
        check(eng.process(twoPts(200, 360, 250, 360), config: cfg) == nil, "continued 2 after 3 stays locked out")
        check(eng.process([OPDTouchPoint(id: 1, position: CGPoint(x: 200, y: 370))], config: cfg) == nil, "1 finger emits nil")
        check(eng.process([], config: cfg) == nil, "full lift clears 3-finger lockout")

        // New 2-finger drag now works
        _ = eng.process(twoPts(200, 300, 250, 300), config: cfg)
        let ok = eng.process(twoPts(200, 320, 250, 320), config: cfg)
        check(ok != nil && ok!.deltaY < 0, "fresh 2-finger drag after full lift scrolls")

        // Escalating from active 2-finger scroll to 3 fingers locks out until lift
        check(eng.process(three, config: cfg) == nil, "2->3 aborts active scroll")
        check(!eng.isScrolling, "isScrolling is false after 2->3")
        check(eng.process(twoPts(200, 350, 250, 350), config: cfg) == nil, "3->2 remains locked out")
    }

    private static func testStaggeredStartAndBounceLockout() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        var eng = OPDTwoFingerScrollEngine()
        // Realistic 0 -> 1 -> 2 landing
        check(eng.process([OPDTouchPoint(id: 1, position: CGPoint(x: 200, y: 300))], config: cfg) == nil, "initial 1 finger")
        check(eng.process(twoPts(200, 300, 260, 300), config: cfg) == nil, "2nd finger lands and acquires")
        let scrolled = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(scrolled != nil && scrolled!.deltaY < 0, "staggered 0->1->2 scrolls smoothly")

        // Lifting 1 finger after scrolling locks out bounce until full lift
        check(eng.process([OPDTouchPoint(id: 1, position: CGPoint(x: 200, y: 325))], config: cfg) == nil, "2->1 stops scroll")
        check(!eng.isScrolling, "isScrolling false on 2->1")
        check(eng.process(twoPts(200, 325, 260, 325), config: cfg) == nil, "bounce 1->2 stays locked out")
        check(eng.process(twoPts(200, 355, 260, 355), config: cfg) == nil, "bounce drag emits nil")
        _ = eng.process([], config: cfg)
    }

    private static func testExcludedRectAndAppFilter() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        let kbdRect = CGRect(x: 0, y: 0, width: 1008, height: 320)
        var eng = OPDTwoFingerScrollEngine()
        // One finger inside virtual keyboard rect rejects the entire gesture until lift
        _ = eng.process(twoPts(200, 310, 260, 350), config: cfg, isExcluded: { kbdRect.contains($0) })
        check(eng.process(twoPts(200, 360, 260, 400), config: cfg, isExcluded: { kbdRect.contains($0) }) == nil,
              "excluded rect latches lockout until full lift even after dragging out")
        _ = eng.process([], config: cfg)

        // App filter evaluated only once per gesture start
        var appChecks = 0
        _ = eng.process(twoPts(200, 400, 260, 400), config: cfg, shouldAcceptAt: { _ in
            appChecks += 1
            return false
        })
        _ = eng.process(twoPts(200, 430, 260, 430), config: cfg, shouldAcceptAt: { _ in
            appChecks += 1
            return true
        })
        check(appChecks == 1, "rejected app is not re-queried until full lift")
    }

    private static func testCancelAndReset() {
        let cfg = OPDTwoFingerScrollConfig(naturalScroll: true, scrollScale: 0.5)
        var eng = OPDTwoFingerScrollEngine()

        // Scenario A: cancel while idle must NOT lock out the next gesture
        eng.cancel()
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        let afterIdleCancel = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(afterIdleCancel != nil && afterIdleCancel!.deltaY < 0,
              "cancel while idle does not block subsequent 2-finger scroll")

        // Scenario B: cancel while touching MUST lock out until full lift
        eng.cancel()
        check(!eng.isScrolling, "cancel clears active scroll")
        check(eng.process(twoPts(200, 350, 260, 350), config: cfg) == nil,
              "cancel while touching locks out remaining frames until lift")
        _ = eng.process([], config: cfg)
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        let recovered = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(recovered != nil && recovered!.deltaY < 0, "scroll recovers after lift following cancel")

        // Full reset clears even an active lockout
        eng.cancel()
        eng.reset()
        _ = eng.process(twoPts(200, 300, 260, 300), config: cfg)
        let afterReset = eng.process(twoPts(200, 320, 260, 320), config: cfg)
        check(afterReset != nil && afterReset!.deltaY < 0, "reset clears lockout completely")
    }
}
