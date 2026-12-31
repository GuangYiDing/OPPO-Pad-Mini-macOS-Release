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
    // Large drop to dark room -> immediate new smooth DBV target
    assert(autoBrightnessSmoothTarget(st, 5000 + oledLeakMilliLuxDbv(1617u), 1617u, 1500u, &tgt));
    assert(tgt < 500u);
}

void testBrightnessProfile() {
    constexpr int32_t room = 83726; // compensated milli-lux at a manual adjustment
    constexpr uint32_t chosen = 1124u;
    const auto target = [](const AlsProfile &p, int32_t light) {
        return alsProfileTargetDbv(p, light, luxToBrightnessDbv(light));
    };
    AlsProfile saved = {};
    assert(alsProfileRemember(saved, room, chosen));
    // Automatic save is conditional on the original light band and entire table.
    assert(alsProfileMatches(saved, saved, room + room / 5, room));
    assert(!alsProfileMatches(saved, saved, room + room / 5 + 1, room));
    assert(!alsProfileMatches(saved, saved, -1, room));
    assert(!alsProfileMatches(saved, saved, room, -1));
    AlsProfile replaced = saved;
    ++replaced.points[0].dbv;
    assert(!alsProfileMatches(saved, replaced, room, room));
    assert(!alsProfileMatches(saved, AlsProfile{}, room, room));

    assert(target(saved, 0) == luxToBrightnessDbv(0)); // a ceiling never lifts dark rooms
    assert(target(saved, room) == chosen && chosen < luxToBrightnessDbv(room));
    assert(target(saved, room + room / 5) == chosen);
    assert(target(saved, 200000) > chosen && target(saved, 200000) < luxToBrightnessDbv(200000));
    assert(target(saved, 5000000) == kAlsMaxDbv);

    // A lower ceiling in a brighter room also bounds darker rooms, without
    // editing the original observation. Check both curves through release.
    AlsProfile conflict = saved;
    assert(alsProfileRemember(conflict, 200000, 900u));
    assert(conflict.points[0].dbv == chosen && target(conflict, room) == 900u);
    for (int32_t light = 0; light <= 5000000; light += 1000) {
        const auto stock = luxToBrightnessDbv(light);
        assert(target(AlsProfile{}, light) == stock);
        assert(target(saved, light) <= stock && target(conflict, light) <= stock);
        if (light) {
            assert(target(saved, light) >= target(saved, light - 1000));
            assert(target(conflict, light) >= target(conflict, light - 1000));
        }
    }

    // Fresh controller, then restore the saved profile as the login agent does.
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 32u);
    st.enabled = true;
    uint32_t out = 0u;
    uint64_t ms = 0u;
    const auto read = [&](int32_t light) {
        ms += 1000u;
        return autoBrightnessSmoothTarget(st, light + oledLeakMilliLuxDbv(chosen), chosen, ms, &out);
    };
    assert(read(room) && out == luxToBrightnessDbv(room));
    autoBrightnessInit(st, 32u);
    st.profile = saved;
    st.enabled = true;
    assert(read(room) && out == chosen && st.targetPct == 32u);
    // Extremes of a stable-room observation after loading the saved point.
    assert(!read(82598) && !read(84161));
    assert(!read(room + 13000)); // beyond lux hysteresis, still on the same ceiling
    assert(st.anchorMilliLux == room && st.updates == 1u);
    assert(read(5000) && out == luxToBrightnessDbv(5000));

    // A close pair of ceilings can change more sharply than the stock
    // curve. Crossing back into the lower band must override the deadband.
    AutoBrightnessState close = {};
    autoBrightnessInit(close);
    close.enabled = true;
    assert(alsProfileRemember(close.profile, 100000, 352u));
    assert(alsProfileRemember(close.profile, 130000, 1301u));
    close.compMilliLux = 133000;
    assert(autoBrightnessApplyTarget(close, 10u, &out) && out == 1301u);
    close.compMilliLux = 119000;
    assert(autoBrightnessApplyTarget(close, 20u, &out) && out == 352u);
    assert(!autoBrightnessApplyTarget(close, 30u, &out));
    close.targetDbv = 353u; // even a one-step excess over a saved limit
    assert(autoBrightnessApplyTarget(close, 40u, &out) && out == 352u);
    out = st.targetDbv;

    AlsSubscription stream = {};
    const uint32_t opening = stream.request(true);
    assert(!stream.ready && !stream.finish(opening, false) && !stream.ready);
    const uint32_t retry = stream.close();
    assert(stream.finish(retry, true) && stream.ready);
    const uint32_t wake = stream.close();
    assert(!stream.ready); // delayed packet before wake subscription succeeds
    assert(stream.wanted);
    stream.request(false); // stopped during wake
    assert(!stream.finish(wake, true) && !stream.ready && !stream.wanted);
    const auto inFlight = stream.request(true);
    const auto resumed = stream.close(); // sleep interrupts a new subscription
    assert(!stream.finish(inFlight, true) && !stream.ready && stream.wanted);
    assert(stream.finish(resumed, true) && stream.ready);
    assert(!stream.finish(wake, false) && stream.ready);

    // One-shot rechecks the current deadline, including an extension while
    // the sensor is quiet. Pausing invalidates the sample across reconnects.
    assert(alsProfileFresh(false, 1000, 6000));
    assert(!alsProfileFresh(false, 1000, 6001));
    assert(!alsProfileFresh(true, 1000, 1001));
    assert(!alsProfileFresh(false, 0, 1001));
    assert(alsProfileResume(true, false, 1000, 31000, 31001) == AlsResume::Wait);
    assert(alsProfileResume(true, false, 1000, 31001, 56001) == AlsResume::Wait);
    assert(alsProfileResume(true, false, 1000, 56001, 56001) == AlsResume::Apply);
    assert(alsProfileResume(false, false, 1000, 31001, 31001) == AlsResume::Cancel);
    assert(alsProfileResume(true, true, 1000, 31001, 31001) == AlsResume::Cancel);
    assert(alsProfileResume(true, false, 0, 31001, 31001) == AlsResume::Cancel);
    assert(alsProfileResume(true, false, 31002, 31002, 31001) == AlsResume::Apply);

    // A tap can override the actual backlight without moving the sensor
    // or changing the saved profile. Expiry must reapply the same ceiling.
    assert(alsProfileResume(true, false, 1000, 31001, 31001) == AlsResume::Apply);
    close.anchorMilliLux = -1;
    assert(autoBrightnessApplyTarget(close, 31001, &out) && out == 352u);
    out = st.targetDbv;

    // During a manual hold keep sampling, but leave the ramp and anchor alone.
    // On expiry apply only the last observation, even without a new event.
    autoBrightnessObserve(st, 5000000 + oledLeakMilliLuxDbv(chosen), chosen);
    autoBrightnessObserve(st, room + oledLeakMilliLuxDbv(chosen), chosen);
    assert(st.compMilliLux == room && st.anchorMilliLux == 5000);
    assert(st.targetDbv == out && st.updates == 2u);
    assert(autoBrightnessApplyTarget(st, ms + 5000u, &out) && out == chosen);
    assert(!autoBrightnessApplyTarget(st, ms + 5001u, &out));
    autoBrightnessInit(st, 32u);
    assert(st.profile.count == 0u);

    // A new point on both fixed-radius boundaries replaces both neighbours.
    AlsProfile p = {};
    assert(alsProfileRemember(p, 24000, 800u) && alsProfileRemember(p, 0, 176u));
    assert(alsProfileRemember(p, 12000, 500u) && p.count == 1u);
    assert(p.points[0].milliLux == 12000 && p.points[0].dbv == 500u);
    assert(!alsProfileRemember(p, -1, chosen) && !alsProfileRemember(p, 200000001, chosen));
    assert(!alsProfileRemember(p, room, 175u) && !alsProfileRemember(p, room, 3516u));
    assert(alsProfileRemember(p, 200000000, 3515u) && p.count == 2u);
    p.points[1].milliLux = 12001;
    assert(!alsProfileValid(p) && target(p, room) == luxToBrightnessDbv(room));

    alsProfileClear(p);
    for (int i = 7; i >= 0; --i) assert(alsProfileRemember(p, 20000 << i, chosen));
    assert(p.count == 8u && !alsProfileRemember(p, 10000000, chosen));
    for (unsigned i = 0; i < 8; ++i) assert(p.points[i].milliLux == (20000 << i));
    assert(alsProfileRemember(p, 20001, 700u) && p.count == 8u && p.points[0].dbv == 700u);
    p.count = 9u;
    assert(!alsProfileValid(p) && !alsProfileRemember(p, room, chosen));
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
    testSmoothAutoBrightness();
    testBrightnessProfile();
    testHallCover();
    std::printf("PASS: aux_host_test (8/8 suites: A7 RTC cell guard + build-date floor, A3.3 80%% charge limit, macOS charge limit, A2.3 auto-brightness + smooth DBV ramp + profile ceilings, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
