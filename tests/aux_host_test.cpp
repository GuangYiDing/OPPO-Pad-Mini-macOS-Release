// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515AuxProto.h.

#include <cassert>
#include <cmath>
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

void testAmbientLightReport() {
    // Panel light is 129 lux * (pct / 100)^2.2: the table holds that curve at every 10% to 0.1 lux
    for (uint32_t pct = 0u; pct <= 100u; pct += 10u) {
        const double model = 129000.0 * std::pow(pct / 100.0, 2.2);
        assert(std::fabs(oledLeakMilliLux(pct) - model) < 100.0);
    }
    for (uint32_t pct = 1u; pct <= 100u; ++pct) assert(oledLeakMilliLux(pct) >= oledLeakMilliLux(pct - 1u));

    // One room (about 22 lux) on OPD2515, read at five panel levels: what is left is the room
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

    // Every reading of the room goes to macOS as the room's lux, whatever level macOS set
    AmbientLightReport st = {};
    ambientLightRestart(st);
    uint32_t lux = 0u;
    uint64_t ms = 5000u;
    for (const auto &r : kRoom) {
        assert(ambientLightReading(st, r.raw, r.pct, ms += 200u, &lux));
        assert(lux >= 21u && lux <= 25u);
    }
    assert(st.reports == 5u && st.skipped == 0u);
    // Lux are rounded: 71.0 at 100% from 200 raw, 0.4 -> 0, 0.5 -> 1
    assert(ambientLightReading(st, 200000, 100u, ms, &lux) && lux == 71u);
    assert(ambientLightReading(st, 400, 0u, ms, &lux) && lux == 0u);
    assert(ambientLightReading(st, 500, 0u, ms, &lux) && lux == 1u);

    // After the screen comes on the sensor reads zero until it has integrated once (klog after each wake: raw=0, then the
    // room). Those zeros are not a dark room.
    ambientLightRestart(st);
    lux = 99u;
    assert(!ambientLightReading(st, 0, 20u, ms, &lux) && lux == 99u);
    assert(ambientLightReading(st, 26805, 20u, ms + 300u, &lux) && lux == 23u);
    // Later zeros are a dark room
    assert(ambientLightReading(st, 0, 20u, ms + 600u, &lux) && lux == 0u);

    // A dark room reads zero from the start: only the first kAlsStartZeros readings are left out
    ambientLightRestart(st);
    const uint32_t skipped = st.skipped;
    for (uint32_t i = 0u; i < kAlsStartZeros; ++i) assert(!ambientLightReading(st, 0, 5u, ms + i, &lux));
    assert(ambientLightReading(st, 0, 5u, ms + 2u, &lux) && lux == 0u);
    assert(st.skipped == skipped + kAlsStartZeros);
}

void testAmbientLightTicks() {
    // macOS gets a sample every report interval (the timer of Opd2515AmbientLight). Before the stream has given one,
    // there is nothing to send.
    AmbientLightReport st = {};
    ambientLightRestart(st);
    uint32_t lux = 77u;
    uint64_t ms = 10000u;
    for (int i = 0; i < 20; ++i) assert(!ambientLightTick(st, ms += 200u, &lux));
    assert(lux == 77u && st.reports == 0u);

    // The stream sends a reading only when it changes: a steady room still reaches macOS every interval
    assert(ambientLightReading(st, 40492, 40u, ms, &lux) && lux == 23u);
    for (int i = 0; i < 10; ++i) {
        lux = 0u;
        assert(ambientLightTick(st, ms += 200u, &lux) && lux == 23u);
    }
    assert(st.reports == 1u);

    // A dark room at wake: the stream gives one or two zeros and then nothing more. A zero goes to macOS
    // kAlsStartZeroMs after the first, as a tick or as a later reading, so CoreBrightness gets its first sample.
    ambientLightRestart(st);
    const uint64_t t0 = ms += 200u;
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    assert(!ambientLightTick(st, t0 + 200u, &lux));
    assert(!ambientLightReading(st, 0, 30u, t0 + 400u, &lux));
    assert(!ambientLightTick(st, t0 + kAlsStartZeroMs - 1u, &lux));
    lux = 99u;
    assert(ambientLightTick(st, t0 + kAlsStartZeroMs, &lux) && lux == 0u && st.started && st.reports == 2u);
    assert(ambientLightTick(st, t0 + kAlsStartZeroMs + 200u, &lux) && lux == 0u && st.reports == 2u);

    // One zero, then the second only after kAlsStartZeroMs: that one is the dark room
    ambientLightRestart(st);
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    lux = 99u;
    assert(ambientLightReading(st, 0, 30u, t0 + kAlsStartZeroMs, &lux) && lux == 0u);

    // A room that lights up within the wait is sent as it is, and no zero goes out
    ambientLightRestart(st);
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    assert(ambientLightReading(st, 30000, 30u, t0 + 500u, &lux) && lux == 21u);
    assert(ambientLightTick(st, t0 + 2000u, &lux) && lux == 21u);

    // The stream restarts with the screen: the last room is not sent again before a new reading
    ambientLightRestart(st);
    assert(!ambientLightTick(st, t0 + 5000u, &lux));
}

void testAmbientLightInterval() {
    // corebrightnessd's ReportInterval runs the stream: 200000 us with the display on, 0 with it off
    assert(ambientLightStreamWanted(200000u, false, false));
    assert(!ambientLightStreamWanted(0u, false, false));
    // A system wake that leaves the screen off, and a sleeping system, keep it off whatever macOS asked for
    assert(!ambientLightStreamWanted(200000u, false, true));
    assert(!ambientLightStreamWanted(200000u, true, false));
    assert(!ambientLightStreamWanted(200000u, true, true));
    // The service's timer runs at the interval, within 100 ms .. 1 s, and not at all for 0
    assert(ambientLightTickUs(0u) == 0u);
    assert(ambientLightTickUs(200000u) == 200000u && ambientLightTickUs(378080u) == 378080u);
    assert(ambientLightTickUs(1u) == 100000u && ambientLightTickUs(5000000u) == 1000000u);
    assert(ambientLightTickUs(UINT32_MAX) == 1000000u);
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
    testAmbientLightReport();
    testAmbientLightTicks();
    testAmbientLightInterval();
    testHallCover();
    std::printf("PASS: aux_host_test (5/5 suites: A7 RTC cell guard + build-date floor, A3.3 80%% charge limit, A2.3 ambient light for macOS, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
