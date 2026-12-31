// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515AuxProto.h.

#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515AuxProto.h"

using namespace opd2515_aux;

namespace {

void testRtcLogic() {
    assert(rtcDualReadStable(100u, 100u));
    assert(rtcDualReadStable(100u, 101u));
    assert(!rtcDualReadStable(100u, 102u));

    const uint32_t rtcSec = 50000u;
    const uint64_t targetUnix = 1797400000ULL; // 2026-12-16
    assert(rtcClassifyCell(0u, rtcSec) == kRtcCellEmpty);
    assert(rtcClassifyCell(0x12345678u, rtcSec) == kRtcCellForeign);

    uint32_t cell = 0u;
    // Refuse overwriting foreign cell!
    assert(!rtcComputeNewCell(rtcSec, targetUnix, 0x12345678u, &cell));
    // Accept writing into empty cell
    assert(rtcComputeNewCell(rtcSec, targetUnix, 0u, &cell));
    assert(cell == static_cast<uint32_t>(targetUnix - rtcSec));
    assert(rtcClassifyCell(cell, rtcSec) == kRtcCellValid);

    uint64_t wall = 0u;
    assert(rtcComputeWallSeconds(rtcSec + 3600u, cell, &wall));
    assert(wall == targetUnix + 3600ULL);
    // Allow updating existing valid offset cell
    uint32_t cell2 = 0u;
    assert(rtcComputeNewCell(rtcSec + 3600u, targetUnix + 3660ULL, cell, &cell2));
    assert(cell2 == cell + 60u);
}

void testRtcBuildDateFloor() {
    // Expected values: UTC midnight of the civil date (calendar.timegm) minus 86400.
    assert(rtcParseCompileDateFloor("Dec 25 2026") == 1798070400ULL);
    assert(rtcParseCompileDateFloor("Jan  1 2026") == 1767139200ULL);
    assert(rtcParseCompileDateFloor("Feb 29 2028") == 1835308800ULL);
    assert(rtcParseCompileDateFloor("Mar  1 2028") == 1835395200ULL);
    // SOURCE_DATE_EPOCH=0, lower bound, localized, day-first, empty and null input.
    static const char *const kBadDates[] = {
        "Jan  1 1970", "Jan  1 2024", "2026年12月25日", "25 Dec 2026", ""
    };
    for (const char *bad : kBadDates) {
        assert(rtcParseCompileDateFloor(bad) == kRtcMinValidUnix);
    }
    assert(rtcParseCompileDateFloor(nullptr) == kRtcMinValidUnix);

    const uint64_t floorSec = 1798070400ULL;
    uint64_t wall = 0u;
    assert(rtcResolveWallSeconds(false, 50000u, 1798150000u, floorSec, wall) == kRtcWallFloorReadFail && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0x12345678u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1767225600u, floorSec, wall) == kRtcWallFloorStale && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1798150000u, floorSec, wall) == kRtcWallHardware && wall == 1798200000ULL);
}

void testChargeLimit() {
    ChargeLimitState st = {};
    chargeLimitInit(st, true, 80u);
    assert(st.limitPct == 80u);
    assert(!st.paused);

    // Below 80 -> no action
    assert(chargeLimitEval(st, true, true, 79u, false) == kChgActionNone);
    // Hit 80 -> pause
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionPause);
    assert(st.paused);
    // Hysteresis: 78, 76 stay paused
    assert(chargeLimitEval(st, true, true, 78u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 76u, false) == kChgActionNone);
    // Drop to 75 -> resume
    assert(chargeLimitEval(st, true, true, 75u, false) == kChgActionResume);
    {   // the owner's own distance below the limit
        ChargeLimitState own = {};
        chargeLimitInit(own, true, 80u);
        own.gapPct = 20u;
        assert(chargeLimitEval(own, true, true, 80u, false) == kChgActionPause);
        assert(chargeLimitEval(own, true, true, 61u, false) == kChgActionNone);
        assert(chargeLimitEval(own, true, true, 60u, false) == kChgActionResume);
    }
    assert(!st.paused);
    // Pause again at 82, then unplug -> auto-resume
    assert(chargeLimitEval(st, true, true, 82u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, false, 82u, false) == kChgActionResume);
    assert(!st.paused);
    // Pause again, then disable -> auto-resume
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionPause);
    st.enabled = false;
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionResume);
    assert(st.pauseCount == 3u && st.resumeCount == 3u);

    // "Run from the charger": paused at any charge from 25 % on, charged below 20 %, never without the charger
    chargeLimitInit(st, false, 80u);
    st.bypass = true;
    assert(chargeLimitEval(st, true, true, 24u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 40u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, true, 22u, false) == kChgActionNone && st.paused);
    assert(chargeLimitEval(st, true, true, 19u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, false, 60u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionPause);
    st.bypass = false;
    assert(chargeLimitEval(st, true, true, 60u, false) == kChgActionResume);
}

// The user's own limit and the one of System Settings: the lower one is in force, and neither undoes the other.
void testChargeLimitWishes() {
    const auto inForce = [](uint8_t own, uint8_t macos) {
        ChargeLimitState st = {};
        chargeLimitInit(st, false, 80u);
        chargeLimitApply(st, { own, macos });
        return st.enabled ? static_cast<int>(st.limitPct) : 0;
    };
    assert(inForce(0u, 0u) == 0 && inForce(0u, 100u) == 0 && inForce(100u, 0u) == 0);
    assert(inForce(85u, 0u) == 85 && inForce(0u, 85u) == 85 && inForce(85u, 100u) == 85);
    assert(inForce(95u, 80u) == 80 && inForce(60u, 80u) == 60);

    ChargeLimitState st = {};
    chargeLimitInit(st, false, 80u);
    st.gapPct = 10u;
    chargeLimitApply(st, { 70u, 80u });
    assert(chargeLimitEval(st, true, true, 75u, false) == kChgActionPause);
    // the user takes the own limit away: macOS's is still there and lets it charge up to 80 only
    chargeLimitApply(st, { 0u, 80u });
    assert(st.enabled && st.gapPct == 10u && st.paused);   // the distance and the state stay
    assert(chargeLimitEval(st, true, true, 70u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionPause);
    // macOS clears its limit ("charge to full now"): the user's own one is still there
    chargeLimitApply(st, { 70u, 0u });
    assert(st.enabled && st.limitPct == 70u && chargeLimitEval(st, true, true, 80u, false) == kChgActionNone && st.paused);
    // both gone: it charges
    chargeLimitApply(st, { 0u, 0u });
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionResume);
    // A limit that goes up is charged to at once: the distance is for the hold at one limit (the tablet stood at 76 %, "not charging", with 80 set)
    st.gapPct = 0u;
    chargeLimitApply(st, { 70u, 80u });
    assert(chargeLimitEval(st, true, true, 76u, false) == kChgActionPause);
    chargeLimitApply(st, { 0u, 80u });
    assert(chargeLimitEval(st, true, true, 76u, false) == kChgActionResume);
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionPause && chargeLimitEval(st, true, true, 76u, false) == kChgActionNone && st.paused);
    // the same limit once more, or a lower one: nothing changes
    chargeLimitApply(st, { 0u, 80u });
    assert(chargeLimitEval(st, true, true, 78u, false) == kChgActionNone && st.paused);
    // up, but not above the charge there is
    chargeLimitApply(st, { 0u, 85u });
    assert(chargeLimitEval(st, true, true, 90u, false) == kChgActionNone && chargeLimitEval(st, true, true, 84u, false) == kChgActionNone && st.paused);
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionResume);
    // The lowest limit macOS may set, with the largest distance: an empty battery is charged all the same
    st.gapPct = 30u;
    // The reason macOS is told: the limit, not bypass, and not when there is nothing to charge from.
    ChargeLimitState why = {};
    chargeLimitInit(why, true, 80u);
    assert(!chargeLimitHolds(why, true) && chargeLimitEval(why, true, true, 80u, false) == kChgActionPause && chargeLimitHolds(why, true) && !chargeLimitHolds(why, false));
    chargeLimitInit(why, false, 80u);
    why.bypass = true;
    assert(chargeLimitEval(why, true, true, 60u, false) == kChgActionPause && !chargeLimitHolds(why, true));
    chargeLimitApply(st, { 0u, 50u });
    assert(chargeLimitEval(st, true, true, 50u, false) == kChgActionPause && chargeLimitEval(st, true, true, 21u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 20u, false) == kChgActionResume);
}

void testAutoBrightness() {
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 55u);
    st.enabled = true;

    // One room (about 22 lux), measured at 20/40/60/80% panel level
    const struct { uint32_t pct; int32_t raw; } kRoom[] = {
        { 5u, 22465 }, { 20u, 26805 }, { 40u, 40492 }, { 60u, 64083 }, { 80u, 101479 }
    };
    for (const auto &r : kRoom) {
        const int32_t comp = compensateUnderOledLux(r.raw, r.pct);
        assert(comp > 21000 && comp < 25000);
    }
    assert(compensateUnderOledLux(10000, 50u) == 0);
    assert(compensateUnderOledLux(200000, 100u) == 71000);
    // A reading at or below zero is dark, and the subtraction cannot overflow
    assert(compensateUnderOledLux(0, 55u) == 0);
    assert(compensateUnderOledLux(INT32_MIN, 100u) == 0);
    assert(luxToBrightnessPct(0) == 8u);
    assert(luxToBrightnessPct(200000) == 46u);
    assert(luxToBrightnessPct(5000000) == 100u);

    // Bright outdoor spike -> steps up smoothly (+4%/step every >=250ms)
    uint32_t out = 0u;
    assert(autoBrightnessUpdate(st, 5000000, 55u, 1000u, &out));
    assert(out == 59u);
    // Too soon (100ms later) -> throttled
    assert(!autoBrightnessUpdate(st, 5000000, 59u, 1100u, &out));
    // 300ms later -> next step
    assert(autoBrightnessUpdate(st, 5000000, 59u, 1300u, &out));
    assert(out == 63u);

    // Dark room -> steps down slower (-2%/step every >=500ms)
    assert(!autoBrightnessUpdate(st, 5000, 63u, 1600u, &out));
    assert(autoBrightnessUpdate(st, 5000, 63u, 1900u, &out));
    assert(out == 61u);
}

void testSmoothAutoBrightness() {
    // 12-bit continuous DBV leakage compensation & curve
    assert(oledLeakMilliLuxDbv(0u) == 0);
    assert(oledLeakMilliLuxDbv(kAlsMaxDbv) == 129000);
    assert(luxToBrightnessDbv(0) == 281u);
    assert(luxToBrightnessDbv(200000) == 1617u);
    assert(luxToBrightnessDbv(5000000) == kAlsMaxDbv);

    // Weber-Fechner 60Hz perceptual ramp: dark room 10% (351) -> office 50% (1757)
    uint32_t cur = 351u;
    uint32_t firstUp = smoothBacklightStep(cur, 1757u);
    assert(firstUp > cur && (firstUp - cur) <= 7u); // <= 0.2% per frame at low brightness!
    unsigned upFrames = 0u;
    while (cur < 1757u && upFrames < 300u) {
        uint32_t next = smoothBacklightStep(cur, 1757u);
        assert(next > cur && next <= 1757u);
        cur = next;
        ++upFrames;
    }
    assert(cur == 1757u && upFrames >= 60u && upFrames <= 180u); // ~1.0s..2.8s smooth glide

    // Dimming 50% (1757) -> dark room 10% (351): slower than brightening, zero undershoot
    unsigned downFrames = 0u;
    while (cur > 351u && downFrames < 400u) {
        uint32_t next = smoothBacklightStep(cur, 351u);
        assert(next < cur && next >= 351u);
        cur = next;
        ++downFrames;
    }
    assert(cur == 351u && downFrames > upFrames && downFrames <= 300u);

    // Continuous target controller: single on-change jump produces exact DBV target, small noise ignored
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 55u);
    st.enabled = true;
    uint32_t tgt = 0u;
    assert(autoBrightnessSmoothTarget(st, 200000 + oledLeakMilliLuxDbv(1933u), 1933u, 1000u, &tgt));
    assert(tgt >= 1600u && tgt <= 1635u);
    // Small 5% lux jitter inside hysteresis deadband -> no new target
    assert(!autoBrightnessSmoothTarget(st, 205000 + oledLeakMilliLuxDbv(1617u), 1617u, 1200u, &tgt));
    // Single drop followed by silence: commit once after the dimming dwell.
    assert(!autoBrightnessSmoothTarget(st, 5000 + oledLeakMilliLuxDbv(1617u), 1617u, 1500u, &tgt));
    assert(!autoBrightnessPoll(st, 3999u, &tgt));
    assert(autoBrightnessPoll(st, 4000u, &tgt));
    assert(tgt < 500u);
    assert(!autoBrightnessPoll(st, 90000u, &tgt));
    assert(st.updates == 2u && st.anchorMilliLux == 5000);
}

void testAlsCoverTrace() {
    // OPD2515 v0.5.5 wise_rgb, consecutive changes observed via sns als
    // at ~200 ms polling. Replay recorded compensated mlux at fixed 40%
    // DBV, so the old driver's backlight changes don't alter the input.
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 33u);
    st.enabled = true;
    uint32_t tgt = 0u;
    auto sample = [&](int32_t mlux, uint64_t ms) {
        return autoBrightnessSmoothTarget(st, mlux + 17160, 1406u, ms, &tgt);
    };
    assert(sample(80552, 0u));
    // Brief cover: v0.5.5 requested 33 -> 20 -> 33% over 2075 ms.
    assert(!sample(17488, 1040u));
    assert(!sample(7862, 2083u));
    assert(!sample(81090, 3115u));
    assert(!autoBrightnessPoll(st, 3540u, &tgt));
    assert(st.targetPct == 33u && st.updates == 1u);
    assert(!sample(80453, 4148u));
    // Sustained cover (3334 ms) and release must still trigger each way.
    assert(!sample(4655, 5173u));
    assert(!sample(2040, 6423u));
    assert(!sample(3325, 7466u));
    assert(autoBrightnessPoll(st, 7673u, &tgt));
    assert(st.anchorMilliLux == 3325 && st.targetPct < 20u);
    assert(!sample(86868, 8507u));
    assert(!sample(80680, 9543u));
    assert(autoBrightnessPoll(st, 10007u, &tgt));
    assert(st.targetPct == 33u && st.updates == 3u);
}

void testAlsDwell() {
    // Synthetic 200 ms flashes at 40% DBV (17.160 lux OLED leakage).
    // Without dwell each 0 -> 12 -> 0 lux pulse asks for 8% -> 19% -> 8%.
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 40u);
    st.enabled = true;
    uint32_t tgt = 0u;
    assert(autoBrightnessSmoothTarget(st, 17160, 1406u, 0u, &tgt));
    assert(tgt == 281u);
    for (uint64_t ms = 200u; ms <= 2200u; ms += 400u) {
        assert(!autoBrightnessSmoothTarget(st, 29160, 1406u, ms, &tgt));
        assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, ms + 200u, &tgt));
    }
    assert(st.updates == 1u && st.targetPct == 8u && st.anchorMilliLux == 0);
    assert(!autoBrightnessPoll(st, 3000u, &tgt));

    // A long idle before an on-change sample does not count toward its dwell.
    assert(!autoBrightnessSmoothTarget(st, 29160, 1406u, 60000u, &tgt));
    assert(!autoBrightnessPoll(st, 61499u, &tgt));
    assert(autoBrightnessPoll(st, 61500u, &tgt));
    assert(tgt == 654u && st.targetPct == 19u && st.anchorMilliLux == 12000);

    // A reversal must not inherit the original deadline. Keep the latest
    // compensated value despite a moving panel DBV and a dense event stream.
    assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, 62000u, &tgt));
    assert(!autoBrightnessSmoothTarget(st, 67160, 1406u, 64400u, &tgt));
    assert(!autoBrightnessPoll(st, 64500u, &tgt));
    assert(!autoBrightnessSmoothTarget(st, 329000, 3515u, 65899u, &tgt));
    assert(autoBrightnessPoll(st, 65900u, &tgt));
    assert(tgt == 1617u && st.anchorMilliLux == 200000);

    // A brief shadow ending inside the 12.5% band cancels even on the
    // deadline if the return sample is processed before the timer.
    assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, 66000u, &tgt));
    assert(!autoBrightnessSmoothTarget(st, 197160, 1406u, 68500u, &tgt));
    assert(!autoBrightnessPoll(st, 68500u, &tgt));
    assert(st.updates == 3u && st.anchorMilliLux == 200000);

    // Sleep and disable must both disarm old callbacks. Re-enable seeds afresh.
    assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, 69000u, &tgt));
    autoBrightnessCancelPending(st);
    assert(!autoBrightnessPoll(st, 71500u, &tgt));
    assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, 72000u, &tgt));
    st.enabled = false;
    assert(!autoBrightnessPoll(st, 74500u, &tgt));
    assert(!st.pendingUntilMs && st.updates == 3u);
    st.enabled = true;
    st.anchorMilliLux = -1;
    assert(autoBrightnessSmoothTarget(st, 67160, 1406u, 75000u, &tgt));
    assert(tgt == 1055u && !st.pendingUntilMs);

    // Repeated reversals that skip over the deadband never accumulate time.
    for (uint64_t ms = 76000u; ms < 78000u; ms += 400u) {
        assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, ms, &tgt));
        assert(!autoBrightnessSmoothTarget(st, 217160, 1406u, ms + 200u, &tgt));
    }
    assert(st.updates == 4u && st.anchorMilliLux == 50000);
    assert(autoBrightnessSmoothTarget(st, 217160, 1406u, 79300u, &tgt));
    assert(tgt == 1617u && !autoBrightnessPoll(st, 79300u, &tgt));

    // The screen sleeps mid-ramp. Ignore stale deadlines and do not
    // suppress the first awake reading just because the lux is unchanged.
    assert(st.hasReading);
    assert(!autoBrightnessSmoothTarget(st, 17160, 1406u, 80000u, &tgt));
    autoBrightnessPause(st);
    assert(!st.hasReading && !autoBrightnessPoll(st, 83000u, &tgt));
    assert(autoBrightnessSmoothTarget(st, 200000 + oledLeakMilliLuxDbv(1000u), 1000u, 84000u, &tgt));
    assert(tgt == 1617u && st.hasReading);
    const uint64_t beforeOff = alsRampRequest(42u, tgt);
    assert(alsRampTarget(beforeOff, 43u) == 0u); // queued before off
    const uint64_t afterOn = alsRampRequest(43u, 281u);
    assert(alsRampTarget(afterOn, 42u) == 0u); // old worker must drop it
    assert(alsRampTarget(afterOn, 43u) == 281u); // reclaim after releasing busy
}

void testHallCover() {
    HallCoverState st = {};
    hallCoverInit(st, true);

    // First sample = open (1000 milli) -> init only, no action
    assert(hallCoverUpdate(st, 1000, 1000u) == kHallActionNone);
    assert(st.initialized && !st.closed);
    // Bounce within 150ms -> ignored
    assert(hallCoverUpdate(st, 0, 1050u) == kHallActionNone);
    // Valid close after >=150ms -> sleep
    assert(hallCoverUpdate(st, 0, 1200u) == kHallActionCloseSleep);
    assert(st.closed && st.closeCount == 1u);
    // Repeated closed -> no-op
    assert(hallCoverUpdate(st, 0, 1500u) == kHallActionNone);
    // Valid open -> wake
    assert(hallCoverUpdate(st, 1000, 2000u) == kHallActionOpenWake);
    assert(!st.closed && st.openCount == 1u);
}

} // namespace

int main() {
    testRtcLogic();
    testRtcBuildDateFloor();
    testChargeLimit();
    testChargeLimitWishes();
    testAutoBrightness();
    testAlsCoverTrace();
    testAlsDwell();
    testSmoothAutoBrightness();
    testHallCover();
    std::printf("PASS: aux_host_test (9/9 suites: A7 RTC cell guard + build-date floor, A3.3 80%% charge limit, macOS charge limit, A2.3 auto-brightness + cover trace + ALS dwell + smooth DBV ramp, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
