// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol & state-machine core for OPD2515 Workstream 2:
//   - A7:   PMK8550 Hardware RTC (PPID 0x061) + SDAM@7100 offset cell guard
//   - A3.3: 80% Charge Limit hysteresis controller (SOCCP OUTPUT_SUSPEND prop=70)
//   - A2.3: Under-OLED tcs3720 readings for macOS without the panel's own light, and when each goes out
//   - A2.4: bu52053nvx Hall magnetic cover open/close state machine
//
// Shared directly between kernel drivers and tests/aux_host_test.cpp (Gate C).

#ifndef OPD2515_AUX_PROTO_H
#define OPD2515_AUX_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_aux {

// ---- A7: PMK8550 Hardware RTC (PPID 0x061) & SDAM@7100@0xbc Cell Guard ----
constexpr uint32_t kRtcPpid         = 0x061u;
constexpr uint32_t kSdamPpid        = 0x071u;
constexpr uint8_t  kRtcRegCtrl      = 0x46u;
constexpr uint8_t  kRtcCtrlEnable   = 0x80u;
constexpr uint8_t  kRtcRegReadData  = 0x48u; // 4B LE seconds
constexpr uint8_t  kSdamRtcOffCell  = 0xbcu; // 4B LE offset (unclaimed in OPD2515 live.dts)
constexpr uint64_t kRtcMinValidUnix = 1704067200ULL; // 2024-01-01T00:00:00Z
constexpr uint64_t kRtcMaxValidUnix = 2524608000ULL; // 2050-01-01T00:00:00Z

enum RtcCellState : uint8_t {
    kRtcCellEmpty   = 0,
    kRtcCellValid   = 1,
    kRtcCellForeign = 2,
};

static inline bool rtcDualReadStable(uint32_t prevSec, uint32_t nextSec) {
    return (nextSec - prevSec) <= 1u;
}

static inline RtcCellState rtcClassifyCell(uint32_t cellVal, uint32_t rtcSec,
                                           uint64_t minUnix = kRtcMinValidUnix,
                                           uint64_t maxUnix = kRtcMaxValidUnix) {
    if (cellVal == 0u) return kRtcCellEmpty;
    const uint64_t unixSec = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    if (unixSec >= minUnix && unixSec <= maxUnix) return kRtcCellValid;
    return kRtcCellForeign;
}

static inline bool rtcComputeWallSeconds(uint32_t rtcSec, uint32_t cellVal, uint64_t *outUnix) {
    if (!outUnix) return false;
    if (rtcClassifyCell(cellVal, rtcSec) != kRtcCellValid) return false;
    *outUnix = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    return true;
}

static inline bool rtcComputeNewCell(uint32_t rtcSec, uint64_t targetUnix,
                                     uint32_t existingCell, uint32_t *outCell) {
    if (!outCell) return false;
    if (targetUnix < kRtcMinValidUnix || targetUnix > kRtcMaxValidUnix) return false;
    if (targetUnix <= static_cast<uint64_t>(rtcSec)) return false;
    const uint64_t diff = targetUnix - static_cast<uint64_t>(rtcSec);
    if (diff == 0ULL || diff > 0xffffffffULL) return false;
    // Never overwrite a foreign/unrecognized non-zero cell in SDAM!
    const RtcCellState st = rtcClassifyCell(existingCell, rtcSec);
    if (st == kRtcCellForeign) return false;
    *outCell = static_cast<uint32_t>(diff);
    return true;
}

// Calendar floor from __DATE__ ("Mmm dd yyyy", English month names in every host locale),
// less one day because the date is local to the build host.
static constexpr uint64_t rtcParseCompileDateFloor(const char *d) {
    if (!d) return kRtcMinValidUnix;
    for (unsigned i = 0u; i < 11u; ++i) {
        if (d[i] == '\0') return kRtcMinValidUnix;
    }
    if (d[11] != '\0' || d[3] != ' ' || d[6] != ' ') return kRtcMinValidUnix;
    const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    unsigned month = 12u;
    for (unsigned i = 0u; i < 12u; ++i) {
        if (d[0] == months[3u * i] && d[1] == months[3u * i + 1u] && d[2] == months[3u * i + 2u]) month = i;
    }
    const unsigned tens = (d[4] == ' ') ? 0u : static_cast<unsigned>(d[4] - '0');
    const unsigned ones = static_cast<unsigned>(d[5] - '0');
    unsigned year = 0u;
    for (unsigned i = 7u; i < 11u; ++i) {
        const unsigned v = static_cast<unsigned>(d[i] - '0');
        if (v > 9u) return kRtcMinValidUnix;
        year = year * 10u + v;
    }
    // The year bound also stops SOURCE_DATE_EPOCH=0 from underflowing below.
    if (month > 11u || tens > 3u || ones > 9u || year < 2024u || year > 2049u) return kRtcMinValidUnix;
    const unsigned day = tens * 10u + ones;
    if (day < 1u || day > 31u) return kRtcMinValidUnix;
    const uint64_t y = (month < 2u) ? year - 1u : year;
    const uint64_t m = (month < 2u) ? month + 10u : month - 2u;
    const uint64_t days = 365u * y + y / 4u - y / 100u + y / 400u + (153u * m + 2u) / 5u + day - 1u - 719468u;
    const uint64_t floorSec = (days - 1u) * 86400u;
    return (floorSec < kRtcMinValidUnix) ? kRtcMinValidUnix : floorSec;
}

enum RtcWallSource : uint8_t {
    kRtcWallHardware      = 0,
    kRtcWallFloorReadFail = 1, // probe or SPMI read failed
    kRtcWallFloorBadCell  = 2, // SDAM cell empty or foreign
    kRtcWallFloorStale    = 3, // valid cell, but earlier than this build
};

static inline RtcWallSource rtcResolveWallSeconds(bool hwReadOk, uint32_t rtcSec, uint32_t cellVal,
                                                  uint64_t floorSec, uint64_t &outWall) {
    outWall = floorSec;
    if (!hwReadOk) return kRtcWallFloorReadFail;
    uint64_t wall = 0ULL;
    if (!rtcComputeWallSeconds(rtcSec, cellVal, &wall)) return kRtcWallFloorBadCell;
    if (wall < floorSec) return kRtcWallFloorStale;
    outWall = wall;
    return kRtcWallHardware;
}

// ---- A3.3: 80% Charge Limit Hysteresis (SOCCP OUTPUT_SUSPEND prop=70) ----
constexpr uint32_t kSoccpPropOutputSuspend = 70u; // 0x46: val=0 pause charge, val=1 resume charge
constexpr uint32_t kChgLimitMinPct         = 60u;
constexpr uint32_t kChgLimitMaxPct         = 100u;
constexpr uint32_t kChgLimitHystPct        = 5u;
constexpr uint32_t kChgAlwaysBelowPct      = 20u;   // an empty battery is charged, whatever was chosen

struct ChargeLimitState {
    bool     enabled;
    uint8_t  limitPct;      // e.g. 80
    bool     paused;        // true => prop=70 set to 0 (charging paused, USB still powers system)
    uint32_t pauseCount;
    uint32_t resumeCount;
    bool     bypass;        // the user's "run from the charger": paused at any charge, not only at the limit
    uint8_t  gapPct;        // charging starts again so far below the limit; 0 = kChgLimitHystPct
};

enum ChargeLimitAction : uint8_t {
    kChgActionNone   = 0,
    kChgActionPause  = 1, // send op=0x300 prop=70 val=0
    kChgActionResume = 2, // send op=0x300 prop=70 val=1
};

static inline void chargeLimitInit(ChargeLimitState &st, bool enabled = false, uint8_t limitPct = 80u) {
    st.enabled = enabled;
    st.limitPct = (limitPct < kChgLimitMinPct) ? kChgLimitMinPct
                : (limitPct > kChgLimitMaxPct) ? kChgLimitMaxPct : limitPct;
    st.paused = false;
    st.pauseCount = 0u;
    st.resumeCount = 0u;
}

static inline ChargeLimitAction chargeLimitEval(ChargeLimitState &st,
                                                bool telemetryValid,
                                                bool usbOnline,
                                                uint32_t socPct,
                                                bool inputSuspActive) {
    // Safety: if disabled, invalid telemetry, unplugged, or input_suspend active -> ensure resumed.
    if (!(st.enabled || st.bypass) || !telemetryValid || !usbOnline || inputSuspActive || (st.limitPct >= 100u && !st.bypass)) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (socPct < kChgAlwaysBelowPct) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (st.bypass) {
        if (st.paused || socPct < kChgAlwaysBelowPct + kChgLimitHystPct) return kChgActionNone;
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    const uint32_t gap = st.gapPct != 0u ? st.gapPct : kChgLimitHystPct;
    const uint32_t resumeFloor = (st.limitPct > gap) ? (st.limitPct - gap) : 50u;
    if (!st.paused && socPct >= st.limitPct) {
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    if (st.paused && socPct <= resumeFloor) {
        st.paused = false;
        st.resumeCount++;
        return kChgActionResume;
    }
    return kChgActionNone;
}

// ---- A2.3: Under-OLED tcs3720 ambient light for macOS ----
// macOS sets the brightness from the lux the sensor service reports. The sensor sits under the OLED and also sees the
// panel's own light, so the driver takes that light out of each reading before it reports.

// Panel light reaching the sensor. The brightness percentage is linear in DBV and panel light grows with its 2.2 power:
// 129 lux * (pct / 100)^2.2. The 129 lux at 100% fits readings on OPD2515 in one room of about 22 lux at 5/20/40/60/80%
// (22.5/26.8/40.5/64.1/101.5 lux, so 5/18/42/79 lux of panel light at 20..80%). It varies with what the screen shows.
static inline int32_t oledLeakMilliLux(uint32_t oledPct) {
    static const int32_t kLeak[11] = { 0, 813, 3740, 9120, 17160, 28070, 41930, 58860, 78950, 102300, 129000 };
    if (oledPct >= 100u) return kLeak[10];
    const uint32_t i = oledPct / 10u;
    return kLeak[i] + (kLeak[i + 1u] - kLeak[i]) * static_cast<int32_t>(oledPct % 10u) / 10;
}
static inline int32_t compensateUnderOledLux(int32_t rawMilliLux, uint32_t oledPct) {
    if (rawMilliLux <= 0) return 0;
    const int32_t comp = rawMilliLux - oledLeakMilliLux(oledPct);
    return comp > 0 ? comp : 0;
}

// The first readings after the stream starts are zero until the sensor has integrated once; macOS would take them for a
// dark room. A dark room keeps reading zero, so only this many are left out, and for at most kAlsStartZeroMs after the
// first of them: the stream sends a reading only when it changes, and CoreBrightness needs a first sample.
constexpr uint32_t kAlsStartZeros = 2u;
constexpr uint32_t kAlsStartZeroMs = 1000u;

struct AmbientLightReport {
    uint32_t startZeros;      // zero readings left out since the stream started
    bool     started;         // a reading went to macOS since the stream started
    uint64_t firstZeroMs;     // when the first of them came
    int32_t  lastRawMilliLux;
    int32_t  compMilliLux;    // last reading without panel light
    uint32_t lux;             // last lux reported
    uint32_t reports;
    uint32_t skipped;
};

static inline void ambientLightRestart(AmbientLightReport &st) {
    st.startZeros = 0u;
    st.started = false;
    st.firstZeroMs = 0u;
}

static inline uint32_t ambientLightSend(AmbientLightReport &st, int32_t compMilliLux) {
    st.started = true;
    st.compMilliLux = compMilliLux;
    st.lux = static_cast<uint32_t>((static_cast<int64_t>(compMilliLux) + 500) / 1000);
    st.reports++;
    return st.lux;
}

// One reading at panel level oledPct. Returns whether it goes to macOS, as *outLux.
static inline bool ambientLightReading(AmbientLightReport &st, int32_t rawMilliLux, uint32_t oledPct, uint64_t nowMs,
                                       uint32_t *outLux) {
    st.lastRawMilliLux = rawMilliLux;
    if (!st.started && rawMilliLux <= 0 && st.startZeros < kAlsStartZeros &&
        (st.startZeros == 0u || nowMs - st.firstZeroMs < kAlsStartZeroMs)) {
        if (st.startZeros++ == 0u) st.firstZeroMs = nowMs;
        st.skipped++;
        return false;
    }
    const uint32_t lux = ambientLightSend(st, compensateUnderOledLux(rawMilliLux, oledPct));
    if (outLux) *outLux = lux;
    return true;
}

// The light stream runs while the sensor service has a ReportInterval that is not 0, the system is awake and the screen is
// on: a system wake can leave the screen off.
constexpr bool ambientLightStreamWanted(uint32_t reportIntervalUs, bool systemAsleep, bool screenOff) {
    return reportIntervalUs != 0u && !systemAsleep && !screenOff;
}

// The period of the service's timer for a ReportInterval: none for 0, otherwise the interval within 100 ms .. 1 s, so the
// zero at the start goes out about kAlsStartZeroMs late at most.
constexpr uint32_t ambientLightTickUs(uint32_t reportIntervalUs) {
    return reportIntervalUs == 0u ? 0u : reportIntervalUs < 100000u ? 100000u : reportIntervalUs > 1000000u ? 1000000u
                                                                                                           : reportIntervalUs;
}

// macOS gets a sample every report interval, as from a Mac's own sensor: the last one sent, or a dark room once the
// zeros at the start have been left out for kAlsStartZeroMs and nothing else came. Returns whether one is due, as *outLux.
static inline bool ambientLightTick(AmbientLightReport &st, uint64_t nowMs, uint32_t *outLux) {
    if (!st.started) {
        if (st.startZeros == 0u || nowMs - st.firstZeroMs < kAlsStartZeroMs) return false;
        (void)ambientLightSend(st, 0);
    }
    if (outLux) *outLux = st.lux;
    return true;
}

// ---- A2.4: bu52053nvx Hall Magnetic Cover State Machine ----
// Verified polarity on OPD2515: data[0] >= 500 milli => FAR/OPEN, < 500 milli => NEAR/CLOSED.
enum HallAction : uint8_t {
    kHallActionNone       = 0,
    kHallActionCloseSleep = 1,
    kHallActionOpenWake   = 2,
};

struct HallCoverState {
    bool     enabled;
    bool     initialized;
    bool     closed;       // debounced cover state
    uint64_t lastEdgeMs;
    uint32_t closeCount;
    uint32_t openCount;
};

static inline void hallCoverInit(HallCoverState &st, bool enabled = true) {
    st.enabled = enabled;
    st.initialized = false;
    st.closed = false;
    st.lastEdgeMs = 0u;
    st.closeCount = 0u;
    st.openCount = 0u;
}

static inline HallAction hallCoverUpdate(HallCoverState &st, int32_t rawMilli, uint64_t nowMs) {
    const bool isClosed = (rawMilli < 500);
    if (!st.initialized) {
        st.initialized = true;
        st.closed = isClosed;
        st.lastEdgeMs = nowMs;
        return kHallActionNone; // Never trigger sleep/wake on initial state report
    }
    if (isClosed == st.closed) return kHallActionNone;
    // 150 ms edge debounce
    if (nowMs >= st.lastEdgeMs && (nowMs - st.lastEdgeMs) < 150ULL) {
        return kHallActionNone;
    }
    st.closed = isClosed;
    st.lastEdgeMs = nowMs;
    if (!st.enabled) return kHallActionNone;
    if (isClosed) {
        st.closeCount++;
        return kHallActionCloseSleep;
    }
    st.openCount++;
    return kHallActionOpenWake;
}

} // namespace opd2515_aux

#endif // OPD2515_AUX_PROTO_H
