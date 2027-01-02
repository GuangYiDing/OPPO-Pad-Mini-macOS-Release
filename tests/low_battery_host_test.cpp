// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of Opd2515LowBattery.h. The voltages and times are the stock driver's: "oplus_spec,vbat_uv_thr_mv" 3300 and
// "oplus_spec,vbat_charging_uv_thr_mv" 3200 (live.dts:38323-38324), 20 s and 60 s, then a percent every 15 s (oplus_chg_comm.c:4100-4101, 3520).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515LowBattery.h"

using namespace opd2515_lowbatt;

namespace {

struct Sim {
    Low w = {};
    Reading r = {};
    int32_t limit = 0;       // a test's
    Sim(int32_t mv, uint32_t pct, bool charger = false, int32_t ma = -400) {
        r = {1000000u, mv, mv, ma, true, charger, pct};
    }
    Step look(uint32_t ms = 5000u) {
        r.at += ms;
        Reading now = r;                                                 // as the driver does it
        now.pct = ruleLevel(limit, r.pct);
        return lowStep(w, now, emptyMv(r.charger, limit));
    }
    Step look(int32_t mv, uint32_t ms = 5000u) { r.mv = r.otherMv = mv; return look(ms); }
    // Seconds after the first low reading until it says so, -1 = not within a day.
    int until(Step s, uint32_t ms = 5000u) {
        const uint64_t from = r.at + ms;
        for (uint32_t i = 0u; i < 86400000u / ms; ++i) if (look(ms) == s) return static_cast<int>((r.at - from) / 1000u);
        return -1;
    }
};

// The stock times: 20 s, then the level falls to 0. Level by level.
void testStockTimes() {
    for (const uint32_t pct : {0u, 1u, 2u, 5u, 12u, 60u, 100u}) {
        assert(Sim(3299, pct).until(kOffNow) == static_cast<int>(20u + 15u * pct));
        assert(Sim(3199, pct, true).until(kOffNow) == static_cast<int>(60u + 15u * pct));
        assert(Sim(3300, pct).until(kOffNow) == -1);
        assert(Sim(3200, pct, true).until(kOffNow) == -1);
    }
    assert(Sim(3299, 101u).until(kOffNow) == 20 + 1500);                 // the level is not known: as if it were full
    assert(Sim(3299, 0xffffffffu).until(kOffNow) == 20 + 1500);
    // Asleep first, and asked again until it goes off.
    assert(Sim(3290, 5u).until(kSleepNow) == 20 && Sim(3190, 5u, true).until(kSleepNow) == 60);
    Sim s(3290, 5u);
    assert(s.until(kSleepNow) == 20);
    for (int i = 0; i < 14; ++i) assert(s.look() == kSleepNow);
    assert(s.look() == kOffNow);
    // Twice a second the time is the same; every ten seconds five readings are needed.
    assert(Sim(3290, 0u).until(kOffNow, 500u) == 20 && Sim(3290, 0u).until(kOffNow, 10000u) == 40);
    // The level falls meanwhile.
    Sim f(3290, 4u);
    int n = 0;
    while (f.look() != kOffNow) { if (++n % 6 == 0 && f.r.pct != 0u) f.r.pct--; assert(n < 100); }
    assert(n >= 4 && n < 16);
}

// A heavy load pulls a battery with charge in it below the limit: no sleep before the level would have come down to 10 % the stock way.
void testLevelAndSleep() {
    for (const uint32_t pct : {1u, 9u, 10u}) assert(Sim(3250, pct).until(kSleepNow) == 20 && Sim(3150, pct, true).until(kSleepNow) == 60);
    assert(Sim(3250, 11u).until(kSleepNow) == 20 + 15 && Sim(3250, 50u).until(kSleepNow) == 20 + 40 * 15 && Sim(3150, 50u, true).until(kSleepNow) == 60 + 40 * 15);
    assert(Sim(3250, 100u).until(kSleepNow) == 20 + 90 * 15 && Sim(3250, 101u).until(kSleepNow) == 20 + 90 * 15);
    // A game at 50 %: nine minutes of it below the limit, then a menu.
    Sim s(3250, 50u);
    for (int n = 0; n < 20; ++n) {
        for (int i = 0; i < 9 * 12; ++i) assert(s.look(3250) == kLow);
        assert(s.look(3350) == kNear);
    }
}

// A trial takes a level of more than 10 % for 10 %, and nothing else does.
void testTrialLevel() {
    for (const uint32_t pct : {0u, 3u, 10u}) assert(ruleLevel(4400, pct) == pct && ruleLevel(0, pct) == pct);
    for (const uint32_t pct : {11u, 92u, 101u}) assert(ruleLevel(4400, pct) == 10u && ruleLevel(0, pct) == pct);
}

// Started with an empty battery: 90 s are left alone, then the time begins.
void testStart() {
    Sim s(3250, 0u);
    s.r.at = 0u;
    for (int i = 1; i < 18; ++i) assert(s.look() == kFine);
    assert(s.r.at == 85000u);
    for (int i = 0; i < 4; ++i) assert(s.look() == kLow);
    assert(s.look() == kOffNow && s.r.at == 110000u);
}

// Close to the limit it is read more often.
void testNear() {
    Sim s(3600, 10u);
    assert(s.look() == kFine && s.look(3400) == kFine && s.look(3399) == kNear && s.look(3300) == kNear && s.look(3299) == kLow && s.look(3300) == kNear);
    Sim c(3299, 10u, true);
    assert(c.look() == kNear && c.look(3300) == kFine);
}

// A dip under load never lasts: every kind of pattern with one good reading in 20 s.
void testDips() {
    for (int good = 1; good <= 4; ++good) {
        Sim s(3450, 1u);
        for (int i = 0; i < 20000; ++i) {
            const Step got = s.look(i % 5 < good ? 3300 + i % 200 : 2900);
            assert(got != kSleepNow && got != kOffNow);
        }
    }
    // One good reading begins the time anew, also a second before the end.
    Sim s(3250, 1u);
    for (int i = 0; i < 7; ++i) assert(s.look() < kOffNow);
    assert(s.look(3300) == kNear);
    s.r.mv = s.r.otherMv = 3250;
    assert(s.until(kOffNow) == 35);
}

// What no battery has: a channel that answers 0, or anything else. Neither does it count nor does it join what was before and after it.
void testOddReadings() {
    for (const int32_t odd : {0, -1, 1, 2499, 4801, 65535, -2147483647}) {
        Sim s(3800, 0u);
        for (int i = 0; i < 1000; ++i) assert(s.look(odd) == kFine);
        // Between good ones, too
        for (int i = 0; i < 1000; ++i) assert(s.look(i % 2 ? odd : 3800) == kFine);
        // Three low ones, then nothing but that for a minute, then low ones again: from the beginning.
        Sim t(3250, 0u);
        for (int i = 0; i < 3; ++i) assert(t.look() == kLow);
        for (int i = 0; i < 12; ++i) assert(t.look(odd) <= kLow);
        t.r.mv = t.r.otherMv = 3250;
        assert(t.until(kOffNow) == 20);
        // One lost among low ones costs nothing but itself.
        Sim u(3250, 0u);
        for (int i = 0; i < 3; ++i) assert(u.look() == kLow);
        assert(u.look(odd) == kLow && u.look(3250) == kLow && u.look() == kOffNow);
    }
}

// An old reading, again and again.
void testOldReadings() {
    Sim s(3250, 0u);
    assert(s.look() == kLow);
    for (int i = 0; i < 10000; ++i) assert(s.look(0u) == kLow);
    s.r.at -= 5000u;
    assert(s.look(0u) == kLow);
    // A night's sleep between two of them, or a channel that was gone.
    for (const uint32_t gap : {15001u, 60000u, 36000000u}) {
        Sim g(3250, 0u);
        for (int i = 0; i < 4; ++i) assert(g.look() == kLow);
        assert(g.look(gap) == kLow);
        for (int i = 0; i < 3; ++i) assert(g.look() == kLow);
        assert(g.look() == kOffNow);
    }
    for (int i = 0; i < 1000; ++i) assert(s.look(20000u) == kLow);       // read too seldom: nothing
}

// The driver looks when its timer fires and again when the answers are there: every reading comes twice, or more often. Said and counted once.
void testEveryReadingTwice() {
    for (const uint32_t every : {2000u, 5000u}) for (const int times : {1, 2, 5}) {
        Sim s(3900, 60u);
        s.limit = 4600;
        Step was = kFine;
        int changes = 0, asleep = 0;
        for (uint32_t t = 0u; t <= 45000u; t += every) for (int i = 0; i < times; ++i) {
            const Step got = s.look(i == 0 ? every : 0u);
            if (got != was) { changes++; if (got == kSleepNow) asleep++; }
            was = got;
        }
        assert(changes == 2 && asleep == 1);                             // low, then asleep
    }
    Sim s(3200, 0u);
    int offs = 0;
    Step was = kFine;
    for (int i = 0; i < 48; ++i) { const Step got = s.look(i % 2 ? 0u : 5000u); if (got == kOffNow && was != kOffNow) offs++; was = got; }
    assert(offs == 1);
}

// Hundredths of a percent, also below one percent: 0.30 % is not 30 %.
void testLevel() {
    assert(levelOf(true, 0) == 0u && levelOf(true, 30) == 0u && levelOf(true, 57) == 1u && levelOf(true, 100) == 1u && levelOf(true, 149) == 1u);
    assert(levelOf(true, 500) == 5u && levelOf(true, 5239) == 52u && levelOf(true, 10000) == 100u);
    assert(levelOf(false, 500) == 101u && levelOf(true, -1) == 101u && levelOf(true, 10001) == 101u);
    assert(Sim(3290, levelOf(true, 30)).until(kOffNow) == 20 && Sim(3290, levelOf(true, 100)).until(kOffNow) == 35);
}

// The same gauge, read past the charger's processor, has more to say.
void testSecondReading() {
    Sim s(3000, 0u);
    s.r.otherMv = 3300;
    for (int i = 0; i < 1000; ++i) assert(s.look(5000u) == kNear);
    s.r.otherMv = 3299;
    assert(s.until(kOffNow) == 20);
    for (const int32_t none : {0, 70000}) {                              // it does not work: asleep, and never off for the first one alone
        Sim o(3000, 0u);
        o.r.otherMv = none;
        assert(o.until(kSleepNow) == 20 && o.until(kOffNow) == -1);
        o.r.otherMv = 3010;                                              // it works again, and has to say so five times
        assert(o.until(kOffNow) == 20);
        o.r.otherMv = none;
        assert(o.look() == kSleepNow);
    }
    Sim h(3800, 0u);                                                     // and the lower one is no reason for anything
    h.r.otherMv = 3000;
    assert(h.until(kLow) == -1);
}

// With a charger only while the battery gets emptied all the same.
void testCharger() {
    assert(Sim(3100, 0u, true, 200).until(kLow) == -1 && Sim(3100, 0u, true, 0).until(kLow) == -1);
    assert(Sim(3250, 0u, true, -900).until(kLow) == -1);
    Sim s(3100, 0u, true, -900);
    s.r.currOk = false;
    assert(s.until(kLow) == -1);
    // The plug comes in the last second, or is pulled: from the beginning.
    Sim p(3190, 0u);
    for (int i = 0; i < 4; ++i) assert(p.look() == kLow);
    p.r.charger = true;
    assert(p.until(kOffNow) == 60);
    Sim q(3190, 0u, true);
    for (int i = 0; i < 12; ++i) assert(q.look() == kLow);
    q.r.charger = false;
    assert(q.until(kOffNow) == 20);
}

// A trial with a battery that is not empty.
void testTrial() {
    Sim s(4100, 60u);
    assert(s.until(kLow) == -1);
    s.limit = 4300;
    assert(s.until(kSleepNow) == 20);
    assert(emptyMv(true, 4300) == 4300 && emptyMv(true, 0) == 3200 && emptyMv(false, 0) == 3300);
    // Without one the setting decides.
    const uint64_t now = 777000u;
    assert(ruleNow(0u, 0u, now).mode == kModeOff && ruleNow(1u, 0u, now).mode == kModeOn && ruleNow(1u, 0u, now).testMv == 0);
    // With one it is a rehearsal, whatever is sent to the driver meanwhile; for half an hour.
    uint64_t t = 0u;
    assert(trialAsk(t, 4600u, false, now));
    for (const uint32_t setting : {0u, 1u}) {
        for (const uint64_t at : {now, now + 1799999u}) assert(ruleNow(setting, t, at).mode == kModeDry && ruleNow(setting, t, at).testMv == 4600);
        const Rule over = ruleNow(setting, t, now + 1800000u);
        assert(over.mode == (setting ? kModeOn : kModeOff) && over.testMv == 0 && over.what != ruleNow(setting, t, now).what);
    }
    // The stock limit ends it at once; with a charger the limit is 3200 again and not 3300.
    assert(trialAsk(t, 3300u, false, now + 1u) && ruleNow(0u, t, now + 1u).mode == kModeOff && ruleNow(1u, t, now + 1u).testMv == 0);
    // Only the word makes it a real one, for ten minutes, and what a rehearsal has counted is not taken over.
    uint64_t real = 0u, dry = 0u;
    assert(trialAsk(real, 4600u, true, now) && trialAsk(dry, 4600u, false, now) && ruleNow(0u, real, now).what != ruleNow(0u, dry, now).what);
    assert(ruleNow(0u, real, now + 599999u).mode == kModeOn && ruleNow(0u, real, now + 599999u).testMv == 4600 && ruleNow(0u, real, now + 600000u).mode == kModeOff);
    for (const uint32_t none : {0u, 1u, 3299u, 4601u, 70000u, 0xffffffffu}) {
        t = 5u;
        assert(!trialAsk(t, none, false, now) && !trialAsk(t, none, true, now) && t == 5u);
    }
}

// Asleep it is looked at every ten seconds, from the sixth second on.
void testAsleep() {
    const auto ends = [](std::initializer_list<int32_t> mv, uint32_t every = 10000u, int32_t limit = 3300) {   // after how many looks, 0 = never
        Asleep a = {limit, 0u, 0u, 0u};
        uint32_t ms = 0u;
        int n = 0;
        for (const int32_t v : mv) { ms += every; n++; if (asleepStep(a, v, ms)) return n; }
        return 0;
    };
    assert(ends({3299, 3299, 3299}) == 3 && ends({3500, 3310, 3290, 3290, 3290}) == 5);
    assert(ends({3300, 3300, 3300, 3300, 3300, 3300}) == 0);
    assert(ends({3290, 3290, 3300, 3290, 3290, 3300, 3290, 3290}) == 0);
    assert(ends({3290, 0, 3290, 0, 3290}, 10000u) == 5 && ends({0, 0, 0, 0, 0, 0}) == 0 && ends({3800, 0, 0, 3800, 0}) == 0);
    assert(ends({3290, 0, 0, 0, 3290, 3290}) == 0);                       // too far apart
    assert(ends({3290, 3290, 3290, 3290, 3290}, 1000u) == 0);             // every second: 20 s all the same
    assert(ends({3290, 3290, 3290}, 10000u, 0) == 0);                     // switched off, or a charger
    Asleep a = {3300, 0u, 0u, 0u};
    for (int i = 0; i < 100; ++i) assert(!asleepStep(a, 3290, 10000u));   // the same look
}

// Awake it has to say so again; if it does not, the next sleeps go on, or it would wake the tablet every half minute.
void testConfirm() {
    const uint64_t woke = 5000000u;
    Reading r = {woke, 3280, 3285, -300, true, false, 1u};
    Confirm c = {};
    r.at = woke - 1u;
    assert(confirmStep(c, r, 3300, woke) == kNotYet && c.reads == 0u);    // from before the sleep
    r.at = woke + 2000u;
    assert(confirmStep(c, r, 3300, woke) == kNotYet && confirmStep(c, r, 3300, woke) == kNotYet && confirmStep(c, r, 3300, woke) == kNotYet && c.reads == 1u);
    r.at += 2000u;
    r.mv = 0;
    assert(confirmStep(c, r, 3300, woke) == kNotYet && c.reads == 1u);
    r.mv = 3280;
    assert(confirmStep(c, r, 3300, woke) == kNotYet);
    r.at += 2000u;
    Confirm d = c, e = c, f = c;
    assert(confirmStep(c, r, 3300, woke) == kEmpty);
    Reading o = r;
    o.mv = 3300;
    assert(confirmStep(d, o, 3300, woke) == kNotEmpty);
    o = r;
    o.otherMv = 3320;
    assert(confirmStep(e, o, 3300, woke) == kNotEmpty);
    o = r;
    o.otherMv = 0;                                                       // not readable: nobody confirms the first one
    Confirm g = d = {};
    for (int i = 0; i < 100; ++i, o.at += 2000u) assert(confirmStep(g, o, 3300, woke) == kNotYet);
    o = r;
    o.charger = true;
    assert(confirmStep(f, o, 3300, woke) == kNotEmpty);

    assert(asleepLimit({}, woke, 3300) == 3300);
    const Refuted no = {3290, woke};
    assert(asleepLimit(no, woke + 1u, 3300) == 3240 && asleepLimit(no, woke + 1799999u, 3300) == 3240 && asleepLimit(no, woke + 1800000u, 3300) == 3300);
    assert(asleepLimit({4100, woke}, woke + 1u, 4300) == 4050);
    assert(asleepLimit({4100, woke}, woke + 1u, 3300) == 3300);           // the trial is over
}

// The charger's processor does not answer after a sleep: nobody can confirm it. An empty battery then ends one sleep and not one every half minute.
void testNoChannel() {
    Refuted f = {};
    int ended = 0;
    for (uint64_t now = 1000000u; now < 1000000u + 1700000u; now += 5000u) {
        Asleep a = {asleepLimit(f, now, 3300), 0u, 0u, 0u};
        for (uint32_t ms = 10000u; ms <= 300000u; ms += 10000u) {
            now += 10000u;
            if (asleepStep(a, 3280, ms)) { ended++; assert(!lookAgain(f, 3280, false, now)); break; }
        }
    }
    assert(ended == 1);
    Refuted g = {};
    assert(lookAgain(g, 3280, true, 5u) && g.at == 0u && !lookAgain(g, 0, true, 5u) && !lookAgain(g, 0, false, 5u) && g.at == 0u);
}

// A battery that runs empty: 3.45 V at rest falls by 10 mV a minute, 80 mOhm, and the load jumps between 1 and 3 A. It is sent to sleep under
// load first, goes on at rest, and is off before it is below 3.2 V there.
void testRunsEmpty() {
    Low w = {};
    Asleep a = {kEmptyMv, 0u, 0u, 0u};
    bool sleeps = false;
    uint32_t slept = 0u;
    int32_t offAt = 0;
    uint64_t now = 1000000u, asleepFrom = 0u;
    for (uint32_t s = 5u; s < 86400u && offAt == 0; s += 5u, now += 5000u) {
        const int32_t rest = 3450 - static_cast<int32_t>(s / 6u);
        if (!sleeps) {
            const int32_t ma = (s / 5u) % 4u == 0u ? 1000 : 3000, mv = rest - ma * 80 / 1000;
            const Step got = lowStep(w, {now, mv, mv, -ma, true, false, 1u}, kEmptyMv);
            assert(got != kOffNow);
            if (got == kSleepNow) { sleeps = true; slept++; a = {kEmptyMv, 0u, 0u, 0u}; asleepFrom = now; }
        } else if ((now - asleepFrom) % 10000u == 0u && asleepStep(a, rest, static_cast<uint32_t>(now - asleepFrom))) {
            offAt = rest;
        } else if ((now - asleepFrom) >= 300000u) {
            sleeps = false;                                              // somebody wakes it again
        }
    }
    assert(slept >= 1u && offAt < 3300 && offAt > 3200);
}

}  // namespace

int main() {
    testStockTimes();
    testLevelAndSleep();
    testTrialLevel();
    testStart();
    testNear();
    testDips();
    testOddReadings();
    testOldReadings();
    testEveryReadingTwice();
    testLevel();
    testSecondReading();
    testCharger();
    testTrial();
    testAsleep();
    testConfirm();
    testNoChannel();
    testRunsEmpty();
    printf("low_battery_host_test: ALL PASSED\n");
    return 0;
}
