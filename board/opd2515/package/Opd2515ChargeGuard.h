// SPDX-License-Identifier: BSD-2-Clause-Patent
// What has to hold for the battery whether fast charging is on or not, whoever is awake: how much and how far the charger may charge at this
// temperature, no charging while nobody knows the temperature, the charge limit, when an old battery or too high a voltage means less, when it is
// full, and the power-off of a battery that is too hot. It runs in the battery driver's own loop (Opd2515Battery.cpp), by the clock. Kernel-free: tests/charge_guard_host_test.cpp compiles the same code.
#ifndef OPD2515_CHARGE_GUARD_H
#define OPD2515_CHARGE_GUARD_H

#include <stdint.h>

#include "Opd2515BatteryWatch.h"
#include "Opd2515FastChgProto.h"
#include "Opd2515PlugTemp.h"

namespace opd2515_guard {

// ---- One setting of the charger's firmware ----
// What it should be, and what the firmware has confirmed. A message can be lost, refused, or forgotten by a firmware that restarts: it is
// sent until it is confirmed.
struct Keep {
    int32_t  want, sent, have;
    bool     used;     // false: nobody has asked for anything, the firmware's own value stays
    bool     known;    // have is confirmed
    uint8_t  tries;
    uint8_t  refused;  // so often in a row has the firmware answered with an error
    bool     skip;     // the next answer is for something said just before (guardRound)
    uint64_t sentAt;   // 0 = not yet
};
// Refused five times it is not a moment's trouble: asked for every five minutes only, and at once after a new value, plug or channel. A stop
// (0: input off, no current, battery not charged) goes on every ten seconds: somebody waits for it, and nothing else keeps a warm battery from
// being charged.
constexpr uint32_t kKeepAgainMs = 2000u, kKeepSlowMs = 10000u, kKeepRefusedMs = 300000u;
constexpr uint8_t  kKeepTries = 5u;

static inline uint64_t stamp(uint64_t now) { return now != 0u ? now : 1u; }   // 0 means never
static inline void keepWant(Keep &k, int32_t v) {
    if (k.used && k.want == v) return;
    k.want = v;
    k.used = true;
    k.tries = k.refused = 0u;
    k.sentAt = 0u;
}
static inline void keepAgain(Keep &k) {   // the confirmation is worth nothing any more
    k.known = false;
    k.tries = k.refused = 0u;
    k.sentAt = 0u;
}
static inline bool keepRefused(const Keep &k) { return k.refused >= kKeepTries; }
static inline bool keepDone(const Keep &k) { return !k.used || (k.known && k.have == k.want); }
static inline uint32_t keepPauseMs(const Keep &k) { return keepRefused(k) && k.want != 0 ? kKeepRefusedMs : k.tries < kKeepTries ? kKeepAgainMs : kKeepSlowMs; }
static inline bool keepDue(const Keep &k, uint64_t now) { return !keepDone(k) && (k.sentAt == 0u || now - k.sentAt >= keepPauseMs(k)); }
static inline void keepSent(Keep &k, uint64_t now) {
    k.sent = k.want;
    k.known = false;
    k.sentAt = stamp(now);
    if (k.tries < 255u) k.tries++;
}
// True: refused so often that it is only asked for now and then from here on.
static inline bool keepAnswer(Keep &k, int32_t res) {
    if (k.skip) { k.skip = false; return false; }
    if (k.sentAt == 0u || k.known) return false;
    if (res != 0) {
        if (k.refused < 255u) k.refused++;
        return k.refused == kKeepTries;
    }
    k.have = k.sent;
    k.known = true;
    k.tries = k.refused = 0u;
    return false;
}

// ---- What was agreed with the charger that is plugged in ----
// The charging thread agrees with it at its own pace, the battery driver sees when VBUS or the charger's type goes away. What was agreed
// before is worth nothing for whatever comes next, also when the thread was busy meanwhile.
struct Supply {
    volatile uint32_t count;   // so often has it gone away
    volatile int32_t  iclUa;   // the input current, -1 = none agreed
};
static inline void supplyGone(Supply &s) {
    (void)__atomic_add_fetch(&s.count, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s.iclUa, -1, __ATOMIC_SEQ_CST);
}
// when: the count at which the thread has begun to agree. False: that charger is gone, no current is agreed.
static inline bool supplyAgree(Supply &s, int32_t ua, uint32_t when) {
    if (ua >= 0 && __atomic_load_n(&s.count, __ATOMIC_SEQ_CST) != when) return false;
    __atomic_store_n(&s.iclUa, ua, __ATOMIC_SEQ_CST);
    if (ua < 0 || __atomic_load_n(&s.count, __ATOMIC_SEQ_CST) == when) return true;
    __atomic_store_n(&s.iclUa, -1, __ATOMIC_SEQ_CST);
    return false;
}
// The thread does not see every change: it sleeps after a session, asks the firmware, waits for a hot battery. It compares two counts.
struct PlugSeen { uint32_t supply, unplugs; };
enum PlugNews : uint8_t { kPlugSame = 0, kPlugAway, kPlugOther };   // Away: the charger was gone for a moment, the plug still in
static inline PlugNews plugNews(const PlugSeen &seen, const PlugSeen &now) {
    return now.unplugs != seen.unplugs ? kPlugOther : now.supply != seen.supply ? kPlugAway : kPlugSame;
}

// ---- The charger after somebody else has had it ----
// A session leaves three things behind when nobody ends it because its kernel has died: the firmware believes that pumps charge the battery
// (property 34), a PD charger stays at the voltage that was agreed last, and the input is off. So in this order: the pumps are over; 5 V, if
// VBUS is higher (a computer or a plain charger is not asked, as in the stock driver); a look at VBUS; and the input last. That one in any
// case: an empty tablet must not stay without it.
constexpr int32_t  kGiveLowMv = 6000;
constexpr uint32_t kGiveWaitMs = 2000u;
// And what the last kernel knew of the USB socket's temperature is gone: little current until it has been read, but not for ever.
constexpr int32_t  kBlindIclUa = 1000000;
constexpr uint32_t kBlindMs = 5000u;
struct GiveBack {
    bool     due;          // the input waits for it, and the charging thread as well
    bool     blind;        // nobody has read the socket yet
    bool     asked;        // 5 V
    bool     left;         // kBlindIclUa is still in the firmware, which keeps a limit over a -1
    uint64_t toldAt, blindAt;   // 0 = not yet
};
enum GiveStep : uint8_t { kGiveNone = 0, kGiveSay, kGiveWait, kGiveNow };

// ---- The guard ----
enum Setting : uint8_t { kVolt = 0, kCurr, kOutput, kInput, kSettings };   // in the order in which they are sent: the limits before the current
static inline uint32_t settingProp(unsigned i) {
    return i == kVolt ? opd2515_fastchg::kPropFvMv : i == kCurr ? opd2515_fastchg::kPropFcc
         : i == kOutput ? opd2515_fastchg::kPropOutputSusp : opd2515_fastchg::kPropIclOrSusp;
}

constexpr uint32_t kTempAgeMs  = 15000u;   // three rounds while a charger is there
constexpr uint32_t kTempLostMs = 30000u;   // so long without a temperature: charging stops
constexpr uint32_t kTempBackMs = 60000u;   // and so long with one until it goes on: a loose contact comes and goes
constexpr uint32_t kKeepRunningPct = 20u;  // below it the charger may still run the tablet, only the battery gets nothing
constexpr int32_t  kHotOffCentiC  = 7000;  // the battery's power-off (OPPO's sys_high_temp_protect 25928.xml; the kernel driver has 72 C)
constexpr int32_t  kHotNearCentiC = 6000;  // from here on it is read every 500 ms
constexpr uint32_t kHotReads = 3u, kHotMs = 1000u;
constexpr int32_t  kOddMa = 100;           // more than this into a battery that is not to be charged
constexpr uint32_t kOddAfterMs = 5000u;
constexpr uint8_t  kOddReads = 3u;

// ---- An older battery is charged less far ----
// "oplus_spec,dec-vol-cc-full-thr" and "oplus_spec,dec-vol-fv-full-mv" (live.dts:38284-38285; oplus_chg_comm.c:2262-2379, 2479-2501): from 400 charge
// cycles on 20 mV less, from 800 on 40. The firmware counts them (property 15). Only for the charger's own converter: the stock curves of fast
// charging do not know it either. Until the count has been read the battery passes for an old one. A number outside 0..5000 means nothing, there
// as well; and a count does not go down, so a smaller one is a misreading.
constexpr int32_t kCyclesMost = 5000, kAgedMostMv = 40;
constexpr int32_t agedMv(int32_t cycles) { return cycles < 400 ? 0 : cycles < 800 ? 20 : kAgedMostMv; }
struct Age {
    int32_t cycles;
    bool    known;
};
static inline void ageLook(Age &a, int32_t cycles) {
    if (cycles < 0 || cycles > kCyclesMost) return;
    if (!a.known || cycles > a.cycles) a.cycles = cycles;
    a.known = true;
}
static inline int32_t ageMv(const Age &a) { return a.known ? agedMv(a.cycles) : kAgedMostMv; }

// ---- Too much, and full ----
// The firmware keeps to the end voltage and says by itself when the battery is full. OPPO's kernel driver does not leave it at that while the
// charger's own converter charges (not under the pumps, which have limits of their own). Millivolts from the end voltage of this temperature, the
// same in every column of the device tree (live.dts:38288-38302); a look every four seconds (oplus_chg_comm.c:90):
//   4600 mV once: no charging until it is below 4400                      ("vbatt-ov-thr-mv", oplus_chg_comm.c:2757)
//   three looks above +10: the end voltage 8 mV lower, and again          ("sw-over-fv-mv", "sw-over-fv-dec-mv", 1932)
//   five above +18: full, charging ends                                   ("fv-mv" and "hw-fv-inc-mv", 1614)
//   six above -50 with 401 mA or less, eleven with none: full as well     ("sw-fv-mv", "iterm-ma", 1481)
//   six at or below -100, or -200 below 5 C: it charges again             ("wired-vbatdet-mv", 2660)
// The fourth counts from 95 % on only: behind a computer's port that has hardly anything left for the battery it would end at 90 %, and macOS
// shows the firmware's percentage, where the stock system lets its own run up to 100. So it can end at 95 to 99 % where the firmware alone would go on;
// the stock driver does that at any level.
// What was not read ends in less charging: a charge level or a current that is not known does not keep the fourth from counting; a voltage that
// has not come for 45 s (it counts for kTempAgeMs, and kTempLostMs more) stops the charging until it is read again; nothing gives charging back but a voltage that was read.
constexpr int32_t  kCellOverMv = 4600, kCellAgainMv = 4400;
constexpr int32_t  kCellLeastMv = 2500;                 // below it that is no reading: kOddVolt in Opd2515BatteryWatch.h
constexpr int32_t  kOverEndMv = 10, kFullEndMv = 18, kNearEndMv = -50, kItermMa = 401;
constexpr uint8_t  kOverEndLooks = 3u, kFullLooks = 5u, kNearEndLooks = 6u, kNoCurrLooks = 11u, kAgainLooks = 6u;
constexpr uint8_t  kLowerMv = 8u, kLowerMostMv = 80u;   // the stock driver knows no end to it; a gauge that reads wrong must not take everything
constexpr uint32_t kFullLookMs = 4000u, kFullSocPct = 95u;
struct Full {
    uint64_t at;                       // the last look, 0 = none
    uint64_t lostAt;                   // no voltage since then, 0 = it is known
    uint8_t  overEnd, fullEnd, nearEnd, low;   // so many in a row
    uint8_t  lessMv;                   // off the end voltage
    bool     over, full;
    bool     blind;                    // nobody knows the voltage
    bool     warm;                     // the last look was at 45 C or more
};
static inline void fullLooksAnew(Full &f) { f.overEnd = f.fullEnd = f.nearEnd = 0u; }
static inline bool fullHolds(const Full &f) { return f.over || f.full || f.blind; }   // the battery is not to be charged

// ---- A plain wall charger ----
// The firmware takes 0.5 A from it until somebody says more, less than the tablet needs with its screen on. The stock driver: 10 W at 5 V, so 2 A
// ("oplus_spec,input-power-mw", oplus_chg_wired.c:655), in steps, and one step back when VBUS gives way (oplus_hal_adsp.c:7990, 8114-8449).
// A charger that falls down gets one step less when it comes back.
constexpr uint16_t kPlainMa[] = {500u, 900u, 1200u, 1500u, 1750u, 2000u};
constexpr uint8_t  kPlainTop = sizeof(kPlainMa) / sizeof(kPlainMa[0]) - 1u;
constexpr uint8_t  kPlainLow = 2u;             // so many readings in a row: a step back
constexpr uint8_t  kPlainHost = 3u;            // so many looks at a computer's port: 0.5 A. A single one is a misreading
constexpr uint32_t kPlainTryMs = 60000u;        // plainTrying
constexpr uint32_t kPlainSettleMs = 200u, kPlainFellMs = 15000u, kPlainForgetMs = 10000u;
struct Plain {
    uint8_t  step, less, low, host;   // less: so many steps fewer than the top
    uint8_t  good;                    // the step at which this charger has kept its voltage: from there again once it is known to be the same
    bool     on;
    bool     alone;                   // nobody says what is plugged in: the charging thread is away, for a sleep for example
    uint64_t raisedAt, goneAt, seen;  // the last step up, the end, the last VBUS reading looked at
    uint64_t tryAt, triedAt;          // direct charging has been tried from here on, and here for the last time
};

struct Guard {
    Keep     k[kSettings];
    Plain    plain;
    Age      age;          // stays when the plug or the channel changes
    Full     full;
    bool     plug;
    bool     capped;       // the warm limits' hysteresis
    bool     fvLow;        // the lower end voltage's
    int32_t  endMv, lessMv; // the end voltage of the temperature as it was last set, and what the rules took off it
    bool     noTemp;       // charging stopped because nobody knows the temperature
    bool     noCurr;       // the firmware still has a 0 for the battery's current, from then or from a battery too hot or too cold, whatever is plugged in now
    bool     fresh;        // the channel has just come up: what the firmware was told before, perhaps by a kernel that has died, is not known
    uint64_t lostAt, backAt;
    uint64_t hotAt;
    uint8_t  hot, odd[kSettings];
    GiveBack back;
    bool     released;     // the input is not switched off in the firmware
    bool     away;         // Look::away of the last round
};
// The channel has come up or gone down: a firmware that has started again knows nothing of what was confirmed, and after a restart of the
// tablet nobody here knows what it was told.
static inline void guardAnew(Guard &g) {
    for (Keep &k : g.k) keepAgain(k);
    g.fresh = true;
    g.back = {};
    g.back.due = g.back.blind = true;
    g.released = false;
}
static inline void inputAnew(Guard &g) {
    keepAgain(g.k[kInput]);
    g.released = false;
}

struct Look {
    uint64_t now;
    bool     plug;         // a charger or a computer
    bool     wall;         // a charger for sure: the full current is asked for, not only a lower one
    bool     pd;           // and one that speaks PD
    bool     host;         // a computer's port. None of these: nobody says
    bool     away;         // VBUS is gone, the plug is still in
    bool     trying;       // direct charging is being tried, or was a moment ago: VBUS may go away because of that
    bool     screenOn;
    bool     session;      // direct charging: the pumps go past the charger, whose input is off
    bool     userOff;      // running from the battery on request
    bool     plugOff;      // the USB socket was too hot
    bool     atLimit;      // the charge limit
    bool     rules;        // Age and Full count (kern.opd2515.charge_rules)
    bool     newTemp, newCurr, newVolt;   // read since the last look
    int32_t  iclUa;        // the input current that was agreed with the charger, -1 = its own
    int32_t  vbusMv;
    uint64_t vbusAt;       // when that was read, 0 = never
    int32_t  cycles;       // the battery's, -1 = not read
    opd2515_watch::BatterySample s;
};

enum Event : uint32_t { kEvNoTemp = 1u, kEvTempBack = 2u, kEvPowerOff = 4u, kEvOdd = 8u, kEvFull = 16u };

static inline bool tempKnown(const opd2515_watch::BatterySample &s) {
    return s.up && s.tempOk && s.ageMs[opd2515_watch::kTemp] <= kTempAgeMs;
}

// For the power-off: the battery's temperature, or the hotter reading of two that contradict each other. A hot battery must not get away with
// a second sensor that lags behind.
static inline bool hotKnown(const opd2515_watch::BatterySample &s, int32_t *outCentiC) {
    using namespace opd2515_watch;
    if (tempKnown(s)) { *outCentiC = s.centiC; return true; }
    *outCentiC = s.hotCentiC;
    return s.up && s.hotOk && s.ageMs[kTemp] <= kTempAgeMs && (s.ageMs[kOemTemp] == kNever || s.ageMs[kOemTemp] <= kTempAgeMs);
}

// True: something is different now.
static inline bool fullStep(Guard &g, const Look &l, bool known) {
    Full &f = g.full;
    const int32_t mv = l.s.vbatMv;
    const bool sense = mv >= kCellLeastMv, seen = l.s.up && sense && l.s.ageMs[opd2515_watch::kVolt] <= kTempAgeMs;
    const bool was = f.blind;
    if (seen) {
        f.lostAt = 0u;
        f.blind = false;
    } else {
        if (f.lostAt == 0u) f.lostAt = stamp(l.now);
        if (l.now - f.lostAt >= kTempLostMs) f.blind = true;
        f.low = 0u;
    }
    bool news = f.blind != was;
    if (!seen || !l.newVolt || l.session) {
        if (l.session) fullLooksAnew(f);
        return news;
    }
    const bool over = f.over ? mv >= kCellAgainMv : mv >= kCellOverMv;
    news = news || over != f.over;
    f.over = over;
    if (f.at != 0u && l.now - f.at < kFullLookMs) return news;
    f.at = stamp(l.now);
    if (!known) return news;
    const opd2515_fastchg::BuckThermalLimit lim = opd2515_fastchg::computeBuckThermalLimit(l.s.centiC, l.screenOn, g.capped, g.fvLow);
    const int32_t end = lim.fvMv - ageMv(g.age);
    const bool warm = l.s.centiC >= 4500;
    if (f.warm && !warm && f.full) { f.full = false; news = true; }   // full for a warm battery is not full (oplus_chg_comm.c:1115)
    f.warm = warm;
    if (f.full) {
        f.low = mv <= end - (l.s.centiC < 500 ? 200 : 100) ? static_cast<uint8_t>(f.low + 1u) : static_cast<uint8_t>(0u);
        if (f.low < kAgainLooks) return news;
        f.full = false;
        f.low = 0u;
        return true;
    }
    // Nobody charges here, or direct charging is about to begin: what the voltage does says nothing about the charger.
    if (g.noTemp || over || l.atLimit || l.userOff || l.plugOff || l.trying || lim.fccUa == 0) { fullLooksAnew(f); return news; }
    f.overEnd = mv > end + kOverEndMv ? static_cast<uint8_t>(f.overEnd + 1u) : static_cast<uint8_t>(0u);
    f.fullEnd = mv > end + kFullEndMv ? static_cast<uint8_t>(f.fullEnd + 1u) : static_cast<uint8_t>(0u);
    const bool socKnown = l.s.ageMs[opd2515_watch::kSoc] <= kTempAgeMs && l.s.socPct <= 100u, currKnown = l.s.ageMs[opd2515_watch::kCurr] <= kTempAgeMs;
    const bool late = !socKnown || l.s.socPct >= kFullSocPct, little = !currKnown || l.s.ibatMa <= kItermMa;
    f.nearEnd = mv > end + kNearEndMv && late && little ? static_cast<uint8_t>(f.nearEnd + 1u) : static_cast<uint8_t>(0u);
    if (f.fullEnd >= kFullLooks || f.nearEnd >= (currKnown && l.s.ibatMa > 0 ? kNearEndLooks : kNoCurrLooks)) {
        fullLooksAnew(f);
        f.low = f.lessMv = 0u;
        f.full = true;
        return true;
    }
    if (f.overEnd < kOverEndLooks) return news;
    f.overEnd = 0u;
    // Not a warm battery: above its end voltage the charger would not even run the tablet (oplus_comm_check_allow_set_fv, :1079).
    if (warm || f.lessMv >= kLowerMostMv) return news;
    f.lessMv = static_cast<uint8_t>(f.lessMv + kLowerMv);
    return true;
}

static inline void guardLimits(Guard &g, const Look &l, bool known) {
    // What the rules take off is changed wherever it was told already, also where the temperature gives no new end voltage: with the switch off it comes back at once.
    const int32_t less = l.rules ? ageMv(g.age) + (g.full.warm ? 0 : g.full.lessMv) : 0;
    if (g.k[kVolt].used && less != g.lessMv) keepWant(g.k[kVolt], g.endMv - less);
    g.lessMv = less;
    if (g.noTemp) {
        keepWant(g.k[kCurr], 0);
        g.noCurr = true;
        return;
    }
    if (!known) return;                    // what was set for the last temperature stays until it is known again or charging stops
    const opd2515_fastchg::BuckThermalLimit lim = opd2515_fastchg::computeBuckThermalLimit(l.s.centiC, l.screenOn, g.capped, g.fvLow);
    const int32_t fccUa = !l.pd && lim.fccUa > opd2515_fastchg::kPlainFccUa ? opd2515_fastchg::kPlainFccUa : lim.fccUa;
    const bool volt = lim.fvLow != g.fvLow || less != 0 || g.k[kVolt].used;
    g.capped = lim.capped;
    g.fvLow = lim.fvLow;
    if (lim.apply || ((l.wall || g.fresh) && !lim.capped)) {
        g.endMv = lim.fvMv;
        keepWant(g.k[kVolt], g.endMv - less);
        keepWant(g.k[kCurr], fccUa);
    } else {
        if (volt && !lim.capped) {                 // on a computer's port, too
            g.endMv = lim.fvMv;
            keepWant(g.k[kVolt], g.endMv - less);
        }
        // Nothing above gives back a current that was set to 0 without a temperature, or at 53 C before the plug was changed: the one for now. Between 41 and 39 C on the way down the
        // limit of 41 C is still in force.
        if (g.noCurr) {
            const int32_t back = lim.capped ? opd2515_fastchg::computeBuckThermalLimit(4100, l.screenOn, true, true).fccUa : fccUa;
            keepWant(g.k[kCurr], back < fccUa ? back : fccUa);
        }
    }
    if (fccUa == 0) g.noCurr = true;
    else if (g.k[kCurr].used && keepDone(g.k[kCurr]) && g.k[kCurr].have != 0) g.noCurr = false;    // only what the firmware confirmed counts
}

// Is the battery charged although it was confirmed that it is not? Then the firmware has lost the setting.
static inline uint32_t guardOdd(Guard &g, const Look &l) {
    if (!l.newCurr || l.session || !l.plug) return 0u;
    uint32_t ev = 0u;
    for (unsigned i = kCurr; i < kSettings; ++i) {
        Keep &k = g.k[i];
        const int32_t most = (i == kCurr && k.have > 0) ? k.have / 1000 + 500 : kOddMa;
        const bool off = i == kCurr || k.have == 0;
        if (!k.used || !keepDone(k) || !off || l.s.ibatMa <= most || l.now - k.sentAt < kOddAfterMs) { g.odd[i] = 0u; continue; }
        if (++g.odd[i] < kOddReads) continue;
        g.odd[i] = 0u;
        keepAgain(k);
        ev = kEvOdd;
    }
    return ev;
}

// One look at the battery. What is to be sent afterwards: every k[i] with keepDue.
static inline uint32_t guardStep(Guard &g, const Look &l) {
    uint32_t ev = 0u;
    const bool known = tempKnown(l.s);
    // Too hot: three readings over a second. Independent of a charger.
    int32_t hotC = 0;
    const bool hotSeen = hotKnown(l.s, &hotC);
    if (hotSeen && hotC >= kHotOffCentiC) {
        if (l.newTemp) {
            if (g.hot == 0u) g.hotAt = l.now;
            if (g.hot < 255u) g.hot++;
            if (g.hot >= kHotReads && l.now - g.hotAt >= kHotMs) ev |= kEvPowerOff;
        }
    } else if (hotSeen) {
        g.hot = 0u;
    }

    if (l.plug != g.plug) {
        g.plug = l.plug;
        g.capped = g.fvLow = false;
        g.lostAt = 0u;
        g.full = {};
        for (unsigned i = 0u; i < kSettings; ++i) keepAgain(g.k[i]);
        g.k[kVolt].used = g.k[kCurr].used = false;   // the next plug begins with the firmware's own
    }
    if (!l.plug) {
        g.noTemp = false;
    } else if (!known) {
        g.backAt = 0u;
        if (g.lostAt == 0u) g.lostAt = stamp(l.now);
        if (!g.noTemp && l.now - g.lostAt >= kTempLostMs) { g.noTemp = true; ev |= kEvNoTemp; }
    } else {
        g.lostAt = 0u;
        if (g.noTemp) {
            if (g.backAt == 0u) g.backAt = stamp(l.now);
            if (l.now - g.backAt >= kTempBackMs) { g.noTemp = false; ev |= kEvTempBack; }
        }
    }

    ev |= guardOdd(g, l);
    ageLook(g.age, l.cycles);
    if (!l.rules) g.full = {};
    else if (l.plug && fullStep(g, l, known)) ev |= kEvFull;
    if (l.plug) guardLimits(g, l, known);
    const bool stop = g.noTemp || l.atLimit || fullHolds(g.full);
    if (l.plug || g.k[kOutput].used) keepWant(g.k[kOutput], stop ? 0 : 1);
    const bool runOn = l.s.ageMs[opd2515_watch::kSoc] <= kTempAgeMs && l.s.socPct < kKeepRunningPct;
    const bool inputOff = l.session || l.userOff || l.plugOff || (g.noTemp && !runOn);
    const int32_t icl = l.plug ? l.iclUa : -1;
    // An input that was switched off stays off, whatever current it gets, until the firmware is told -1 (the stock driver's 0xFFFFFFFF,
    // oplus_hal_adsp.c:7862). So that comes first, and the current when it is confirmed.
    Keep &in = g.k[kInput];
    if (inputOff || !l.plug || l.away) g.released = false;
    else if (in.used && in.known && in.have == -1) g.released = true;
    if (inputOff || icl >= 0 || in.used || (l.plug && g.fresh)) keepWant(in, inputOff ? 0 : icl > 0 && !g.released ? -1 : icl);
    if (l.plug && known) g.fresh = false;  // everything has been said once
    return ev;
}

// The input current for a socket that nobody has read yet. read: at least one of its contacts.
static inline int32_t blindIcl(GiveBack &b, bool plug, bool read, int32_t icl, uint64_t now) {
    if (!plug) b.left = false;
    if (!plug) return icl;
    if (b.blind && b.blindAt == 0u) b.blindAt = stamp(now);
    if (b.blind && (read || now - b.blindAt >= kBlindMs)) { b.blind = false; b.left = true; }
    if (!b.blind) return b.left && icl < 0 ? kPlainMa[0] * 1000 : icl;   // it may be a computer's port
    return icl < 0 || icl > kBlindIclUa ? kBlindIclUa : icl;
}

// Direct charging is being tried: what VBUS does now says nothing about the charger. Not for ever: attempts that repeat without an end, or one
// that hangs, count as nothing after a minute. A session that charges is as long as it is, the minute begins with its end.
static inline bool plainTrying(Plain &p, const Look &l, uint64_t now) {
    if (!l.trying) {
        if (now - p.triedAt >= kPlainTryMs) p.tryAt = 0u;
        return false;
    }
    if (p.tryAt == 0u || l.session) p.tryAt = now;
    p.triedAt = now;
    return now - p.tryAt < kPlainTryMs;
}

// The input current for a plain charger.
static inline int32_t plainIcl(Guard &g, const Look &l) {
    Plain &p = g.plain;
    const Keep &in = g.k[kInput];
    const uint64_t now = stamp(l.now);
    const bool trying = plainTrying(p, l, now);
    if (trying) {
        p.low = 0u;
        p.raisedAt = 0u;
    }
    if (!l.plug || l.away) {
        if (!l.plug || !trying) p.good = 0u;
        if (!l.plug) p.tryAt = 0u;
        if (p.on && p.step != 0u && !trying && (l.away || now - p.raisedAt < kPlainFellMs)) p.less = static_cast<uint8_t>(kPlainTop - (p.step - 1u));
        if (p.on || l.away) p.goneAt = now;
        else if (now - p.goneAt >= kPlainForgetMs) p.less = 0u;
        p.on = p.alone = false;
        p.step = p.low = p.host = 0u;
        p.raisedAt = 0u;
        return l.iclUa;
    }
    const bool plain = l.wall && !l.pd;
    if (plain) {
        if (p.on && p.alone) inputAnew(g);      // the plug may have been changed meanwhile, and the firmware has forgotten
        p.on = true;
        p.alone = false;
        p.host = 0u;
    } else if (l.pd) {
        p.on = false;
    } else if (!l.host) {
        p.alone = true;
        p.tryAt = 0u;
    } else if (p.host < kPlainHost) {
        p.host++;
    }
    if (!p.on || l.iclUa >= 0 || l.session || in.want == 0 || p.host >= kPlainHost) {   // without a load VBUS says nothing
        if (!p.on || p.host >= kPlainHost) p.good = 0u;
        p.step = p.low = 0u;
        p.raisedAt = 0u;
        return p.on && l.iclUa < 0 ? kPlainMa[0] * 1000 : l.iclUa;
    }
    if (plain && !l.trying && p.step < p.good) {   // after an attempt somebody has looked again what is plugged in, before `trying` ends
        p.step = p.good;
        p.raisedAt = now;
    }
    const bool done = in.used && in.known && in.have == kPlainMa[p.step] * 1000;
    if (done && l.vbusAt != p.seen && l.vbusAt > in.sentAt + kPlainSettleMs) {
        p.seen = l.vbusAt;
        if (l.vbusMv >= (l.s.vbatMv > 4100 ? 4550 : 4500)) {
            p.low = 0u;
            if (p.good < p.step) p.good = p.step;
            if (plain && !trying && p.step + p.less < kPlainTop) {
                p.step++;
                p.raisedAt = now;
            }
        } else if (p.low < kPlainLow && ++p.low == kPlainLow && p.step != 0u) {
            p.less = static_cast<uint8_t>(kPlainTop - --p.step);
            p.good = p.step;
            p.low = 0u;
            p.raisedAt = 0u;
        }
    }
    return kPlainMa[p.step] * 1000;
}

// By hand (below) without a look at VBUS: both.
template <class Send> static inline void sayPumpsOver(Send send) {
    send(opd2515_fastchg::kPropCpWorkStart, 0);
    send(opd2515_fastchg::kPropFixedPdMv, 5000);
}
// The input by hand of the charging thread, when this driver's own loop hangs. From here on nobody reads the battery or the USB socket: the
// tablet may run from the charger with little current, the battery gets nothing. leaveOff: the socket was hot, or somebody wants it off.
template <class Send> static inline void inputByHand(bool leaveOff, Send send) {
    send(settingProp(kOutput), 0);
    send(settingProp(kCurr), 0);
    if (leaveOff) return;
    send(settingProp(kInput), kBlindIclUa);
    send(settingProp(kInput), -1);              // it was off: guardStep
    send(settingProp(kInput), kBlindIclUa);
}

// After guardStep. send(property, value) puts a message on its way to the firmware; nobody waits for the answers.
template <class Send> static inline GiveStep giveBack(Guard &g, const Look &l, Send send) {
    GiveBack &b = g.back;
    if (!b.due) return kGiveNone;
    // A charger that was away is at 5 V by itself. Asked again at every return, one that answers by going away would never charge the tablet.
    if (!l.plug && b.toldAt != 0u) b.due = false;
    if (!l.plug || l.session) { b.toldAt = 0u; return kGiveNone; }   // a session ends in the same order by itself
    const bool low = l.vbusMv > 0 && l.vbusMv < kGiveLowMv;
    if (b.toldAt == 0u) {
        b.toldAt = stamp(l.now);
        b.asked = !low;
        send(opd2515_fastchg::kPropCpWorkStart, 0);
        if (b.asked) send(opd2515_fastchg::kPropFixedPdMv, 5000);
        return kGiveSay;
    }
    if (!(low && l.vbusAt > b.toldAt) && l.now - b.toldAt < kGiveWaitMs) {
        if (!b.asked && !low && l.vbusMv > 0) {   // the first look was from before the plug
            b.asked = true;
            send(opd2515_fastchg::kPropFixedPdMv, 5000);
        }
        return kGiveWait;
    }
    b.due = false;
    return kGiveNow;
}

// The limits of ordinary charging mean nothing to the pumps and are not touched under them. Without a charger nobody insists. The input comes
// back last; off it goes at once.
static inline bool guardDue(const Guard &g, unsigned i, bool session, uint64_t now) {
    if (i == kInput && g.back.due && g.k[i].want != 0) return false;
    return keepDue(g.k[i], now) && !(session && (i == kVolt || i == kCurr)) && (g.plug || g.k[i].tries < kKeepTries);
}

// One round of the battery driver's loop, with everything that goes to the firmware (Opd2515Battery.cpp; tests/fastchg_worker_host_test.cpp runs
// the same). up: the channel to the firmware is there. said(i): setting i was sent once more. Returns what guardStep says.
template <class Send, class Said>
static inline uint32_t guardRound(Guard &g, Look &l, const opd2515_plug::Plug &p, bool up, GiveStep &give, Send send, Said said) {
    l.plugOff = p.tripped;
    if (g.away && !l.away) inputAnew(g);        // what the firmware was told may be gone with VBUS
    g.away = l.away;
    const int32_t own = plainIcl(g, l), hot = opd2515_plug::hotIcl(p, own);
    // Hot is a reason for less, and the firmware's own (-1) is 0.5 A: a computer's port gets no more than that because it is hot.
    l.iclUa = blindIcl(g.back, l.plug, p.ok[0] || p.ok[1], own < 0 && hot > 0 && !l.wall ? kPlainMa[0] * 1000 : hot, l.now);
    const uint32_t ev = guardStep(g, l);
    give = up ? giveBack(g, l, send) : kGiveNone;
    for (unsigned i = 0u; up && i < kSettings; ++i) {
        if (!guardDue(g, i, l.session, l.now)) continue;
        // While it is still off, so that it does not come back with what the last charger was good for. Nobody waits for this answer.
        if (i == kInput && g.k[i].want == -1 && !g.released && l.plug && l.iclUa > 0) {
            send(settingProp(i), l.iclUa);
            g.k[i].skip = true;
        }
        send(settingProp(i), g.k[i].want);
        keepSent(g.k[i], l.now);
        said(i);
    }
    return ev;
}

// ---- Does the other one still live? ----
// The charging thread takes the charger's input away, this driver's loop gives it back: when one of them hangs meanwhile, the other has to
// notice. Ten seconds without a sign of life. They are counted in the looks of whoever watches, a look counts two seconds at most: a clock
// that has jumped over a sleep is no silence.
constexpr uint32_t kQuietMs = 10000u, kQuietLookMs = 2000u;
struct Quiet {
    uint64_t lookAt;
    uint32_t beat, ms;
    uint32_t most;         // the longest silence so far
    bool     on;
};
// watch: only now it matters. True after ten seconds, and again after every further ten.
static inline bool quietTooLong(Quiet &q, bool watch, uint32_t beat, uint64_t now) {
    const uint64_t gap = now - q.lookAt;
    const bool begins = watch && !q.on;
    q.lookAt = now;
    q.on = watch;
    if (!watch || begins || beat != q.beat) {
        q.beat = beat;
        q.ms = 0u;
        return false;
    }
    q.ms += gap < kQuietLookMs ? static_cast<uint32_t>(gap) : kQuietLookMs;
    if (q.ms > q.most) q.most = q.ms;
    if (q.ms < kQuietMs) return false;
    q.ms = 0u;
    return true;
}

} // namespace opd2515_guard

#endif // OPD2515_CHARGE_GUARD_H
