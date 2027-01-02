// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery is empty: files are written and the tablet goes off before the voltage does it by itself. s6 tune battery.empty, on unless it is switched
// off. Kernel-free: Opd2515Battery.cpp decides by it, awake and for the last core asleep; tests/low_battery_host_test.cpp compiles the same code.
//
// The stock driver (oplus_chg_comm.c:3639-3661 and 4096-4240, live.dts:38322-38324): below "vbat_uv_thr_mv" = 3300 mV, with a charger below
// "vbat_charging_uv_thr_mv" = 3200, for 20 s without a break (60 s with a charger), looked at every five seconds, the shown charge level falls by one
// percent every 15 s, whatever the gauge says; at 0 Android shuts down. One look at the limit or above it begins the time anew.
//
// Ours goes off after the same time, but looks harder, since a wrong power-off is worse than a late one: a reading counts once, one that no battery
// has or that is old does not count at all, a pause between two begins anew, and the same gauge read past the charger's processor must agree: while
// that cannot be read, the tablet only sleeps. And the system is sent to sleep first: that loses nothing, and without the load most batteries last a
// while longer. At 10 % or less that is when the 20 s are over. A heavy load pulls a battery with more in it below the limit, too, above all a cold
// one: then it is when the level would have come down to 10 % the stock way. The first 90 s after the start do not count: a start that ends before the
// desktop is there is a failed one for the boot guard.
#ifndef OPD2515_LOW_BATTERY_H
#define OPD2515_LOW_BATTERY_H

#include <stdint.h>

#include "Opd2515PowerProto.h"

namespace opd2515_lowbatt {

constexpr int32_t  kEmptyMv = 3300, kEmptyChargingMv = 3200;
constexpr int32_t  kNearMv = 100;                               // so close to it the battery is read every five seconds
constexpr uint32_t kHoldMs = 20000u, kHoldChargingMs = 60000u;
constexpr uint32_t kPerPercentMs = 15000u;                      // UI_SOC_DEC_SPEED_OF_UV_BATT
constexpr uint32_t kSleepPct = 10u;
constexpr uint64_t kStartMs = 90000u;
constexpr uint8_t  kReads = 5u;
constexpr uint32_t kGapMs = 15000u;                             // so long without a reading: a sleep, or a channel that was gone
constexpr int32_t  kOddLowMv = 2500, kOddHighMv = 4800;         // as opd2515_watch::judge

enum Mode : uint32_t { kModeOff = 0u, kModeOn, kModeDry };      // kModeDry: a rehearsal, says what it would do and does not

// A trial with a battery that is not empty: for a while another limit holds. That is a rehearsal whatever the setting says, so nobody who writes the
// setting meanwhile can make it a real one; only the word "real" does, and for a shorter time. All in one number, so that nobody reads half of it.
constexpr uint32_t kTrialMostMv = 4600u, kTrialReal = 1u << 13;
constexpr uint64_t kTrialMs = 1800000u, kTrialRealMs = 600000u;
// 0 = no such limit. The ordinary limit ends a trial.
static inline bool trialAsk(uint64_t &trial, uint32_t mv, bool real, uint64_t now) {
    if (mv < static_cast<uint32_t>(kEmptyMv) || mv > kTrialMostMv) return false;
    trial = mv == static_cast<uint32_t>(kEmptyMv) ? 0u : (now + (real ? kTrialRealMs : kTrialMs)) << 16 | (real ? kTrialReal : 0u) | mv;
    return true;
}
struct Rule {
    Mode     mode;
    int32_t  testMv;       // the trial's limit, 0 = none
    uint64_t what;         // another number: what was counted until now does not count any more
};
static inline Rule ruleNow(uint32_t setting, uint64_t trial, uint64_t now) {
    if (now < trial >> 16) return {trial & kTrialReal ? kModeOn : kModeDry, static_cast<int32_t>(trial & (kTrialReal - 1u)), trial};
    const Mode m = setting != 0u ? kModeOn : kModeOff;
    return {m, 0, m};
}

enum Step : uint8_t { kFine = 0, kNear, kLow, kSleepNow, kOffNow };

struct Reading {
    uint64_t at;           // when it was read, ms, by the clock that runs on in sleep
    int32_t  mv;           // from the charger's processor
    int32_t  otherMv;      // read from the gauge directly, 0 = that did not work
    int32_t  ibatMa;       // into the battery: positive
    bool     currOk;       // and it is from now
    bool     charger;
    uint32_t pct;          // the charge level, more than 100 = not known
};
// centi: hundredths of a percent, as the charger's processor gives them.
static inline uint32_t levelOf(bool known, int32_t centi) {
    int32_t pct = 0;
    return opd2515_power::batteryDecodeSocPct(known, centi, pct) ? static_cast<uint32_t>(pct) : 101u;
}

// In a trial the battery counts as nearly empty, or nothing would happen for a long time.
constexpr uint32_t ruleLevel(int32_t testMv, uint32_t pct) { return testMv != 0 && pct > kSleepPct ? kSleepPct : pct; }

struct Low {
    uint64_t since, last;
    uint8_t  reads, both;  // both: how many of them the direct reading has confirmed
    bool     charger;
    Step     said;
};

constexpr bool odd(int32_t mv) { return mv < kOddLowMv || mv > kOddHighMv; }
// The higher of two that contradict each other. The direct one alone never makes a reading.
constexpr int32_t higherMv(const Reading &r) { return !odd(r.otherMv) && r.otherMv > r.mv ? r.otherMv : r.mv; }
constexpr int32_t emptyMv(bool charger, int32_t testMv) { return testMv != 0 ? testMv : charger ? kEmptyChargingMv : kEmptyMv; }
// The level falls from pct to downTo. One that is not known counts as full.
constexpr uint64_t fallenMs(bool charger, uint32_t pct, uint32_t downTo) {
    return (charger ? kHoldChargingMs : kHoldMs) + static_cast<uint64_t>(kPerPercentMs) * ((pct > 100u ? 100u : pct < downTo ? downTo : pct) - downTo);
}
constexpr uint64_t offAfterMs(bool charger, uint32_t pct) { return fallenMs(charger, pct, 0u); }
constexpr uint64_t sleepAfterMs(bool charger, uint32_t pct) { return fallenMs(charger, pct, kSleepPct); }

static inline Step lowJudge(Low &w, const Reading &r, int32_t limitMv) {
    if (r.at < kStartMs) {
        w = {};
        w.last = r.at;
        return kFine;
    }
    if (w.reads != 0u && (r.at - w.last > kGapMs || r.charger != w.charger)) w = {};
    if (odd(r.mv)) return w.reads != 0u ? kLow : kFine;
    const int32_t mv = higherMv(r);
    if (r.charger && !r.currOk && mv < limitMv) return w.reads != 0u ? kLow : kNear;       // may be charging: not known
    if (mv >= limitMv || (r.charger && r.ibatMa >= 0)) {
        w = {};
        w.last = r.at;
        return mv < limitMv + kNearMv ? kNear : kFine;
    }
    if (w.reads == 0u) { w.since = r.at; w.charger = r.charger; }
    w.last = r.at;
    if (w.reads < 255u) w.reads++;
    if (odd(r.otherMv)) w.both = 0u;
    else if (w.both < 255u) w.both++;
    const uint64_t held = r.at - w.since;
    if (w.reads < kReads || held < sleepAfterMs(r.charger, r.pct)) return kLow;
    return w.both >= kReads && held >= offAfterMs(r.charger, r.pct) ? kOffNow : kSleepNow;
}
// One look. limitMv: emptyMv(). The same reading again, or a clock that went back, changes nothing.
static inline Step lowStep(Low &w, const Reading &r, int32_t limitMv) {
    if (w.last != 0u && r.at <= w.last) return w.said;
    return w.said = lowJudge(w, r, limitMv);
}

// ---- Asleep ----
// Nobody reads the battery then but the last core, every ten seconds and past the charger's processor. Without the load the voltage is higher, so
// a battery below the limit now is empty for sure: three readings over 20 s end the sleep, in the dark. Awake it has to say so again, three times
// and by the usual way, before anything happens. When it does not, or when all this was only a rehearsal, the next sleeps are not ended for the
// same voltage: for half an hour it has to be 50 mV lower.
constexpr uint8_t  kAsleepReads = 3u;
constexpr uint32_t kAsleepHoldMs = 20000u, kAsleepGapMs = 30000u;
struct Asleep {
    int32_t  limitMv;      // 0 = not looked at: switched off, or there is a charger
    uint32_t since, last;  // ms since the sleep began
    uint8_t  reads;
};
static inline bool asleepStep(Asleep &a, int32_t mv, uint32_t ms) {
    if (a.limitMv == 0 || odd(mv)) return false;
    if (a.reads != 0u && ms - a.last > kAsleepGapMs) a.reads = 0u;
    a.last = ms;
    if (mv >= a.limitMv) { a.reads = 0u; return false; }
    if (a.reads == 0u) a.since = ms;
    if (a.reads < 255u) a.reads++;
    return a.reads >= kAsleepReads && ms - a.since >= kAsleepHoldMs;
}

constexpr uint64_t kRefutedMs = 1800000u;
constexpr int32_t  kRefutedLessMv = 50;
struct Refuted {
    int32_t  mv;           // what the sleep was ended for
    uint64_t at;           // 0 = never
};
// A sleep was ended for mv. True: look again awake. False: that cannot be, the charger's processor does not answer, and the next sleeps must not be
// ended one after the other for what nobody confirms.
static inline bool lookAgain(Refuted &f, int32_t mv, bool channel, uint64_t now) {
    if (mv == 0) return false;
    if (!channel) f = {mv, now};
    return channel;
}
constexpr int32_t asleepLimit(const Refuted &f, uint64_t now, int32_t limitMv) {
    return f.at != 0u && now - f.at < kRefutedMs && f.mv - kRefutedLessMv < limitMv ? f.mv - kRefutedLessMv : limitMv;
}

enum Verdict : uint8_t { kNotYet = 0, kEmpty, kNotEmpty };
constexpr uint8_t  kAwakeReads = 3u;
constexpr uint32_t kConfirmMs = 45000u;                          // then the system may sleep on, whatever was read
struct Confirm {
    uint64_t last;
    uint8_t  reads;
};
// notBefore: when the sleep was over. A charger that has just come is reason enough to go on. Only a reading that the direct one confirms counts.
static inline Verdict confirmStep(Confirm &c, const Reading &r, int32_t limitMv, uint64_t notBefore) {
    if (r.charger) return kNotEmpty;
    if (r.at <= c.last || r.at < notBefore || odd(r.mv)) return kNotYet;
    c.last = r.at;
    if (higherMv(r) >= limitMv) return kNotEmpty;
    if (odd(r.otherMv)) return kNotYet;
    return ++c.reads >= kAwakeReads ? kEmpty : kNotYet;
}

}  // namespace opd2515_lowbatt

#endif  // OPD2515_LOW_BATTERY_H
