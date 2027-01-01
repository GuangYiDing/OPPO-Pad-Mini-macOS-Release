// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of Opd2515ChargeGuard.h against a charger firmware that loses messages, refuses and restarts.
#undef NDEBUG
#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstring>

#include "../board/opd2515/package/Opd2515ChargeGuard.h"

using namespace opd2515_guard;
using opd2515_watch::kNever;

namespace {

// The firmware's side: its own values after a start, and what it was told.
struct Firmware {
    int32_t v[kSettings] = { 4490, 3300000, 1, -1 };
    int32_t pumps = 0;   // property 34
    int32_t mv = 5000, wantMv = 0;   // VBUS, and what it was told (property 71)
    int lose = 0;        // so many messages get lost
    int refuse = 0;      // so many are answered with an error
    unsigned got = 0u;
    void restart() { v[kVolt] = 4490; v[kCurr] = 3300000; v[kOutput] = 1; v[kInput] = -1; }
};

struct Sim {
    Guard g = {};
    Firmware fw;
    Look l = {};
    uint32_t events = 0u;
    GiveStep told = kGiveNone;
    Sim() {
        l.now = 1000000u;
        l.screenOn = l.rules = true;
        l.iclUa = -1;
        l.s.up = l.s.plug = l.s.tempOk = true;
        l.s.socPct = 50u;
        l.s.vbatMv = 4000;
        l.s.centiC = 3000;
        for (uint32_t &a : l.s.ageMs) a = 100u;
    }
    // Every step is one look, 5 s apart as with a charger.
    void step(uint32_t ms = 5000u) {
        l.now += ms;
        l.newTemp = l.s.ageMs[opd2515_watch::kTemp] < ms;
        l.newCurr = l.s.ageMs[opd2515_watch::kCurr] < ms;
        l.newVolt = l.s.ageMs[opd2515_watch::kVolt] < ms;
        events |= guardStep(g, l);
        told = giveBack(g, l, [this](uint32_t prop, int32_t val) {
            if (prop == opd2515_fastchg::kPropCpWorkStart) { assert(fw.wantMv == 0); fw.pumps = val; }
            else { assert(prop == opd2515_fastchg::kPropFixedPdMv); fw.wantMv = val; }
        });
        for (unsigned i = 0u; i < kSettings; ++i) {
            if (!guardDue(g, i, l.session, l.now)) continue;
            keepSent(g.k[i], l.now);
            fw.got++;
            if (fw.lose > 0) { fw.lose--; continue; }
            if (fw.refuse > 0) { fw.refuse--; keepAnswer(g.k[i], 1); continue; }
            if (i == kInput && g.k[i].want > 0 && fw.v[i] == 0) { keepAnswer(g.k[i], 0); continue; }   // off until -1, whatever current it gets
            fw.v[i] = g.k[i].want;
            keepAnswer(g.k[i], 0);
        }
    }
    void steps(unsigned n, uint32_t ms = 5000u) { for (unsigned i = 0u; i < n; ++i) step(ms); }
};

// The stock tables of this tablet (live.dts, oplus,wired and oplus,comm): from 45 C at most 1 A and 4130 mV, nothing from 53 C on. Neither
// the fast-charging thread (wall) nor a session is needed for it.
void testWarmWithoutFastCharging() {
    Sim s;
    s.step();
    assert(s.fw.got == 0u);                    // nothing there, nothing to say
    s.l.plug = true;                           // a computer's port, or fast charging switched off
    s.steps(3u);
    assert(s.fw.v[kCurr] == 3300000 && s.g.k[kCurr].used == false);   // cool: the firmware's own limits stay
    s.l.s.centiC = 3600;
    s.step();
    assert(s.fw.v[kVolt] == 4470 && s.g.k[kCurr].used == false);      // from 35 C on ("oplus_spec,fv-mv", live.dts:38288)
    s.l.s.centiC = 3400;
    s.step();
    assert(s.fw.v[kVolt] == 4470);
    s.l.s.centiC = 3200;
    s.step();
    assert(s.fw.v[kVolt] == 4490);
    s.l.s.centiC = 4600;
    s.step();
    assert(s.fw.v[kVolt] == 4130 && s.fw.v[kCurr] == 1000000);
    s.l.s.centiC = 5300;
    s.step();
    assert(s.fw.v[kCurr] == 0);
    s.l.s.centiC = 3800;
    s.step();
    assert(s.fw.v[kCurr] == 2200000);          // a plain charger, 5 V ("oplus_spec,fccmax-ma-lv", live.dts:38266)
    s.l.wall = true;
    s.step();
    assert(s.fw.v[kCurr] == 2200000);
    s.l.pd = true;
    s.step();
    assert(s.fw.v[kCurr] == 3300000);
    s.l.s.centiC = 4600;                       // PD or not: the battery's temperature decides
    s.step();
    assert(s.fw.v[kCurr] == 1000000);
    s.l.pd = s.l.wall = false;
    s.l.s.centiC = -100;
    s.step();
    assert(s.fw.v[kCurr] == 0);
    // The battery is hot already when the plug goes in.
    Sim p;
    p.l.s.centiC = 4600;
    p.l.plug = true;
    p.step();
    assert(p.fw.v[kVolt] == 4130 && p.fw.v[kCurr] == 1000000);
    // Under the pumps the charger is off and its limits are left alone; they are set as soon as the pumps rest.
    Sim d;
    d.l.plug = d.l.wall = d.l.session = true;
    d.l.s.centiC = 4600;
    d.steps(3u);
    assert(d.fw.v[kInput] == 0 && d.fw.v[kCurr] == 3300000);
    d.l.session = false;
    d.step();
    assert(d.fw.v[kVolt] == 4130 && d.fw.v[kCurr] == 1000000 && d.fw.v[kInput] == -1);
}

// "oplus_spec,dec-vol-cc-full-thr" = 0 200 400 600 800 1000 and "oplus_spec,dec-vol-fv-full-mv" = 0 0 20 20 40 40 (live.dts:38284-38285), taken
// off "oplus_spec,fv-mv" of every temperature (oplus_chg_comm.c:1154), whatever is plugged in.
void testOlderBattery() {
    const struct { int32_t cycles, less; } kRows[] = { {0, 0}, {199, 0}, {200, 0}, {399, 0}, {400, 20}, {599, 20}, {600, 20}, {799, 20}, {800, 40}, {1000, 40}, {4999, 40},
                                                       {5001, 40}, {-1, 40} };   // more than 5000 is no battery's number (:2486), -1: not read. The careful step
    for (const auto &row : kRows) {
        for (const bool wall : { true, false }) {
            Sim s;
            s.l.plug = true;
            s.l.wall = wall;
            s.l.cycles = row.cycles;
            s.steps(2u);
            assert(s.fw.v[kVolt] == 4490 - row.less);
            assert(wall || row.less != 0 || !s.g.k[kVolt].used);   // a battery that is not old on a computer's port: the firmware's own stays
            s.l.s.centiC = 3600;
            s.step();
            assert(s.fw.v[kVolt] == 4470 - row.less);
            s.l.s.centiC = 4600;
            s.step();
            assert(s.fw.v[kVolt] == 4130 - row.less);
            s.l.s.centiC = 4000;                                   // between the two limits of the warm band everything stays as it was
            s.steps(2u);
            assert(s.fw.v[kVolt] == 4130 - row.less);
            s.l.s.centiC = 3000;
            s.steps(2u);
            assert(s.fw.v[kVolt] == 4490 - row.less);
        }
    }
    // The number comes later than the plug: careful until then. Nothing is sent under the pumps.
    Sim s;
    s.l.plug = s.l.wall = true;
    s.l.cycles = -1;
    s.step();
    assert(s.fw.v[kVolt] == 4450);
    s.l.cycles = 120;
    s.step();
    assert(s.fw.v[kVolt] == 4490);
    s.l.session = true;
    s.l.cycles = 450;
    s.steps(3u);
    assert(s.fw.v[kVolt] == 4490);
    s.l.session = false;
    s.step();
    assert(s.fw.v[kVolt] == 4470 && keepDone(s.g.k[kVolt]));
    // Afterwards a number that is missing, impossible or smaller changes nothing, also with the next plug and after the firmware has started again.
    for (const int32_t odd : { -1, 5001, -2147483647, 2147483647, 0, 30 }) {
        Sim o = s;
        o.l.cycles = odd;
        o.steps(3u);
        assert(o.fw.v[kVolt] == 4470);
        o.l.plug = false;
        o.steps(2u);
        o.fw.restart();
        guardAnew(o.g);
        o.l.plug = true;
        o.steps(3u);
        assert(o.fw.v[kVolt] == 4470);
    }
}

// The stock driver's own look at the voltage, with this tablet's device tree (live.dts:38287-38302) and the counts of oplus_chg_comm.c: 4600 mV
// (:2759), "sw-over-fv-mv" 4500/4480/4140 (:1932), "fv-mv" + "hw-fv-inc-mv" 4508/4488/4148 (:1614), "sw-fv-mv" 4440/4420/4080 with 401 mA (:1481),
// "wired-vbatdet-mv" 4390/4370/4030, and 4290 from 0 to 5 C (:2660).
void testFull() {
    const auto charging = [](int32_t centiC, int32_t mv, int32_t ma, uint32_t soc) {
        Sim s;
        s.l.plug = s.l.wall = true;
        s.l.s.centiC = centiC;
        s.step();
        s.l.s.vbatMv = mv;
        s.l.s.ibatMa = ma;
        s.l.s.socPct = soc;
        return s;
    };
    const auto looks = [](Sim &s, int32_t prop, int32_t until, int most = 40) {   // so many until the firmware has been told this
        int n = 0;
        while (s.fw.v[prop] != until && n < most) { s.step(); n++; }
        return n;
    };
    // 4600 mV once, whatever the temperature; charged again below 4400.
    for (const int32_t t : { 200, 3000, 4600 }) {
        Sim s = charging(t, 4600, 500, 80u);
        s.step();
        assert(s.fw.v[kOutput] == 0 && (s.events & kEvFull) != 0u);
        s.l.s.vbatMv = 4400;
        s.steps(20u);
        assert(s.fw.v[kOutput] == 0);
        s.l.s.vbatMv = t == 4600 ? 4020 : 4300;
        s.l.s.centiC = t;
        s.step();
        assert(s.g.full.over == false && s.fw.v[kOutput] == 1);
    }
    {
        Sim s = charging(3000, 4599, 2000, 80u);
        s.step();
        assert(s.fw.v[kOutput] == 1);
        s.l.s.vbatMv = 4600;                       // also when nobody knows the temperature
        s.l.s.tempOk = false;
        s.step();
        assert(s.fw.v[kOutput] == 0);
    }
    // Above the end voltage: 8 mV lower at the third look in a row, and again at the sixth.
    const struct { int32_t t, end, again; } kBands[] = { {200, 4490, 4290}, {3000, 4490, 4390}, {4000, 4470, 4370} };
    for (const auto &b : kBands) {
        for (const int32_t cycles : { 0, 500, 900 }) {
            const int32_t end = b.end - (cycles == 900 ? 40 : cycles == 500 ? 20 : 0), again = b.again - (b.end - end);
            Sim s = charging(b.t, end + 10, 2000, 80u);
            s.l.cycles = cycles;
            s.steps(50u);
            assert(s.fw.v[kVolt] == end && s.fw.v[kOutput] == 1);
            s.l.s.vbatMv = end + 11;
            assert(looks(s, kVolt, end - 8) == 3 && looks(s, kVolt, end - 16) == 3);
            for (int i = 0; i < 20; ++i) { s.l.s.vbatMv = end + 11; s.steps(2u); s.l.s.vbatMv = end + 10; s.step(); }
            assert(s.fw.v[kVolt] == end - 16);
            s.l.s.vbatMv = end + 18;                                    // the gauge may be wrong: 80 mV are the most
            s.steps(100u);
            assert(s.fw.v[kVolt] == end - 80 && s.fw.v[kOutput] == 1);
            // Five above the end voltage + 18 mV: full. The end voltage is back, charging is not.
            s.l.s.vbatMv = end + 19;
            assert(looks(s, kOutput, 0) == 5 && s.fw.v[kVolt] == end);
            s.l.s.vbatMv = again + 1;
            s.steps(50u);
            assert(s.fw.v[kOutput] == 0);
            s.l.s.vbatMv = again;
            assert(looks(s, kOutput, 1) == 6 && !s.g.full.full);
            for (int i = 0; i < 20; ++i) { s.l.s.vbatMv = end + 19; s.steps(4u); s.l.s.vbatMv = end + 10; s.step(); }
            assert(s.fw.v[kOutput] == 1);
            // Near the end with little current: six, with none eleven. From 95 % on.
            s.l.s.socPct = 95u;
            s.l.s.vbatMv = end - 49;
            s.l.s.ibatMa = 402;
            s.steps(50u);
            assert(s.fw.v[kOutput] == 1);
            s.l.s.ibatMa = 401;
            Sim z = s, e = s, d = s;
            assert(looks(s, kOutput, 0) == 6);
            z.l.s.ibatMa = 0;
            assert(looks(z, kOutput, 0) == 11);
            e.l.s.socPct = 94u;
            e.steps(50u);
            d.l.s.vbatMv = end - 50;
            d.steps(50u);
            assert(e.fw.v[kOutput] == 1 && d.fw.v[kOutput] == 1);
        }
    }
    // Warm: full at 4130 mV means only that. At 44 C it goes on at once; and the end voltage is not lowered further.
    {
        Sim s = charging(4600, 4141, 800, 60u);
        s.steps(50u);
        assert(s.fw.v[kVolt] == 4130 && s.fw.v[kOutput] == 1);
        Sim w = s;
        w.l.s.centiC = 4400;
        w.steps(3u);
        assert(w.fw.v[kVolt] == 4470);
        s.l.s.vbatMv = 4149;
        assert(looks(s, kOutput, 0) == 5);
        Sim c = s;
        c.l.s.centiC = 4400;
        c.step();
        assert(c.fw.v[kOutput] == 1);
        s.l.s.vbatMv = 4031;
        s.steps(50u);
        assert(s.fw.v[kOutput] == 0);
        s.l.s.vbatMv = 4030;
        assert(looks(s, kOutput, 1) == 6);
    }
    // While a charger is there everything is read twice a second. The looks stay four seconds apart, and an old reading is none.
    {
        Sim s = charging(3000, 4501, 2000, 80u);
        unsigned n = 0u;
        while (s.fw.v[kVolt] == 4490 && n < 100u) { s.step(500u); n++; }
        assert(n >= 17u && n <= 24u);
        Sim o = charging(3000, 4501, 2000, 80u);
        o.l.s.ageMs[opd2515_watch::kVolt] = 6000u;
        o.steps(50u);
        assert(o.fw.v[kOutput] == 1 && o.fw.v[kVolt] == 4490);
    }
    // The pumps go up to 4560 mV: nothing is counted under them, nor while they are tried. Neither when somebody else holds the charging back.
    for (int k = 0; k < 5; ++k) {
        Sim s = charging(3000, 4555, 300, 97u);
        s.l.session = k == 0;
        s.l.trying = k == 1;
        s.l.atLimit = k == 2;
        s.l.userOff = k == 3;
        s.l.plugOff = k == 4;
        s.steps(50u);
        assert(!s.g.full.full && s.g.full.lessMv == 0u);
        s.l.session = s.l.trying = s.l.atLimit = s.l.userOff = s.l.plugOff = false;
        assert(looks(s, kVolt, 4482) == 3 && looks(s, kOutput, 0) == 2);
        // The next plug knows nothing of it.
        s.l.plug = false;
        s.step();
        s.l.plug = true;
        s.l.s.vbatMv = 4450;
        s.l.s.ibatMa = 1000;
        s.step();
        assert(s.fw.v[kOutput] == 1 && s.fw.v[kVolt] == 4490);
    }
    // A session in between begins the count anew. Below 0 C nothing is charged and nothing is full.
    {
        Sim s = charging(3000, 4555, 2000, 80u);
        s.steps(4u);
        s.l.session = true;
        s.step();
        s.l.session = false;
        assert(looks(s, kOutput, 0) == 5);
        Sim c = charging(-500, 4300, 0, 97u);
        c.steps(50u);
        assert(!c.g.full.full && c.fw.v[kCurr] == 0);
    }
    // A computer's port: the firmware's own end voltage stays until it is too much for a battery that is not old.
    {
        Sim s;
        s.l.plug = true;
        s.steps(3u);
        assert(!s.g.k[kVolt].used);
        s.l.s.vbatMv = 4501;
        assert(looks(s, kVolt, 4482) == 3);
    }
}

// What is not read, or cannot be true, ends in less charging. The numbers beside it are testFull's.
void testFullWithoutReadings() {
    using opd2515_watch::kSoc;
    const auto near = [] {                          // near the end, a charger's full current still goes in
        Sim s;
        s.l.plug = s.l.wall = true;
        s.step();
        s.l.s.vbatMv = 4480;
        s.l.s.ibatMa = 2000;
        s.l.s.socPct = 60u;
        s.steps(30u);
        assert(s.fw.v[kOutput] == 1);
        return s;
    };
    // No voltage: too old, never read, the channel down, or nothing a battery can have. Half a minute, then the charging ends, but not the tablet's supply.
    for (int k = 0; k < 6; ++k) {
        Sim s = near();
        const Look good = s.l;
        const auto lose = [&] {
            if (k == 0) s.l.s.ageMs[opd2515_watch::kVolt] = kTempAgeMs + 1u;
            if (k == 1) s.l.s.ageMs[opd2515_watch::kVolt] = kNever;
            if (k == 2) s.l.s.up = false;
            if (k == 3) s.l.s.vbatMv = 0;
            if (k == 4) s.l.s.vbatMv = 2499;
            if (k == 5) s.l.s.vbatMv = -1;
        };
        const auto find = [&] { const uint64_t now = s.l.now; s.l = good; s.l.now = now; };
        lose();
        s.steps(6u);
        assert(s.fw.v[kOutput] == 1);
        find();                                     // one reading in between, and the half minute begins again
        s.step();
        lose();
        s.steps(6u);
        assert(s.fw.v[kOutput] == 1 && !s.g.full.blind);
        s.events = 0u;
        s.step();
        assert(s.fw.v[kOutput] == 0 && s.g.full.blind && (s.events & kEvFull) != 0u);
        assert(k == 2 || s.fw.v[kInput] == -1);     // without the channel the temperature is gone, too: its own rule
        s.steps(1000u);
        assert(s.fw.v[kOutput] == 0);
        find();
        s.steps(k == 2 ? 13u : 1u);
        assert(s.fw.v[kOutput] == 1 && !s.g.full.blind);
    }
    // More than a battery can have is too much, not nothing; and what stopped the charging stays while the voltage is not known, over or full.
    for (const int32_t mv : { 4600, 5001, 12000, 2147483647 }) {
        Sim s = near();
        s.l.s.vbatMv = mv;
        s.step();
        assert(s.g.full.over && s.fw.v[kOutput] == 0);
        s.l.s.vbatMv = 0;
        s.steps(100u);
        s.l.s.vbatMv = 4400;
        s.steps(100u);
        assert(s.g.full.over && s.fw.v[kOutput] == 0);
        s.l.s.vbatMv = 4399;
        s.step();
        assert(!s.g.full.over && s.fw.v[kOutput] == 1);
    }
    {
        Sim s = near();
        s.l.s.vbatMv = 4509;
        s.steps(5u);
        assert(s.g.full.full && s.fw.v[kOutput] == 0);
        s.l.s.vbatMv = 4390;
        s.steps(5u);                                // one look short of the six
        s.l.s.vbatMv = 0;
        s.steps(100u);
        s.l.s.vbatMv = 4390;
        s.steps(5u);
        assert(s.g.full.full && s.fw.v[kOutput] == 0);
        s.step();
        assert(!s.g.full.full && s.fw.v[kOutput] == 1);
    }
    // The state of charge or the current is not known: then neither keeps the battery from being full.
    const auto looks = [](Sim &s) { int n = 0; while (s.fw.v[kOutput] == 1 && n < 40) { s.step(); n++; } return n; };
    for (const uint32_t age : { kTempAgeMs + 1u, kNever }) {
        Sim s = near();
        s.l.s.ibatMa = 300;                         // little current at 60 %: a weak port
        s.steps(40u);
        assert(s.fw.v[kOutput] == 1);
        Sim odd = s, none = s, old = near();
        s.l.s.ageMs[kSoc] = age;
        assert(looks(s) == 6);
        odd.l.s.socPct = 101u;
        assert(looks(odd) == 6);
        none.l.s.ageMs[kSoc] = none.l.s.ageMs[opd2515_watch::kCurr] = age;
        assert(looks(none) == 11);
        old.l.s.socPct = 97u;                       // 2 A into it, a while ago
        old.l.s.ageMs[opd2515_watch::kCurr] = age;
        assert(looks(old) == 11);
    }
    // The temperature is not known: nothing is counted, and charging stops by the older rule.
    {
        Sim s = near();
        s.l.s.vbatMv = 4555;
        s.l.s.tempOk = false;
        s.steps(5u);
        assert(!s.g.full.full && s.g.full.lessMv == 0u);
        s.steps(5u);
        assert(s.g.noTemp && s.fw.v[kOutput] == 0);
    }
    // Unplugged nothing is stopped and nothing is sent.
    {
        Sim s;
        s.l.s.ageMs[opd2515_watch::kVolt] = kNever;
        s.steps(100u);
        assert(s.fw.got == 0u && s.events == 0u);
    }
}

// kern.opd2515.charge_rules=0: as before, at once, and also with something to take back.
void testRulesOff() {
    Sim s;
    s.l.plug = s.l.wall = true;
    s.l.cycles = 900;
    s.steps(2u);
    s.l.s.vbatMv = 4461;
    s.steps(4u);
    assert(s.fw.v[kVolt] == 4442);
    s.l.s.vbatMv = 4600;
    s.step();
    assert(s.fw.v[kOutput] == 0);
    s.l.rules = false;
    s.step();
    assert(s.fw.v[kVolt] == 4490 && s.fw.v[kOutput] == 1 && !fullHolds(s.g.full));
    s.l.wall = false;                               // on a computer's port it is taken back as well
    s.l.rules = true;
    s.l.s.vbatMv = 4000;
    s.step();
    assert(s.fw.v[kVolt] == 4450);
    s.l.rules = false;
    s.step();
    assert(s.fw.v[kVolt] == 4490);
    s.l.s.ageMs[opd2515_watch::kVolt] = kNever;
    s.steps(50u);
    assert(s.fw.v[kOutput] == 1);
    s.l.rules = true;
    s.steps(8u);
    assert(s.fw.v[kVolt] == 4450 && s.fw.v[kOutput] == 0);

    // Between 41 and 39 C on the way down nothing new comes from the temperature, and without one nothing at all: the switch counts there too.
    for (const int32_t from : { 4200, 4600 }) {
        const int32_t end = from >= 4500 ? 4130 : 4470;
        for (const bool noTemp : { false, true }) {
            Sim w;
            w.l.plug = w.l.wall = true;
            w.l.cycles = 900;
            w.l.s.centiC = from;
            w.steps(2u);
            w.l.s.centiC = 4000;
            w.steps(3u);
            assert(w.g.capped && w.fw.v[kVolt] == end - 40);
            w.l.s.tempOk = !noTemp;
            w.l.rules = false;
            w.step();
            assert(w.fw.v[kVolt] == end);
            const unsigned got = w.fw.got;
            w.steps(3u);
            assert(w.fw.got == got);                // told once
            w.l.rules = true;
            w.step();
            assert(w.fw.v[kVolt] == end - 40);
        }
    }
}

// Plugged in while nobody knows the temperature: there is no end voltage yet to take something off, so none is sent.
void testNoEndBeforeATemperature() {
    for (const bool rules : { false, true }) {
        Sim s;
        s.l.plug = s.l.wall = true;
        s.l.rules = rules;
        s.l.cycles = 900;
        s.l.s.tempOk = false;
        s.steps(20u);
        assert(!s.g.k[kVolt].used && s.fw.v[kVolt] == 4490);   // the firmware's own
        s.l.s.tempOk = true;
        s.steps(20u);
        assert(s.fw.v[kVolt] == (rules ? 4450 : 4490));
        s.l.plug = false;                                      // and the next plug begins without one again
        s.steps(2u);
        s.fw.restart();
        s.l.s.tempOk = false;
        s.l.cycles = rules ? 300 : 900;
        s.l.plug = true;
        s.steps(20u);
        assert(!s.g.k[kVolt].used && s.fw.v[kVolt] == 4490);
    }
}

// The switch is off as the tablet comes: an old battery at any voltage, warm, cold, warm again, hears exactly what a new one at a harmless voltage hears.
void testRulesOffSaysNothingNew() {
    for (const bool wall : { true, false }) {
        Sim old, fresh;
        old.l.plug = fresh.l.plug = true;
        old.l.wall = fresh.l.wall = wall;
        old.l.rules = fresh.l.rules = false;
        old.l.cycles = 900;
        fresh.l.cycles = 0;
        for (const int32_t c : { 3000, 3600, 4000, 4200, 4000, 4600, 4000, 3800, 3000, 1000, 300, 1000, 3000, 5400, 4000, 3000 }) {
            for (const int32_t mv : { 4000, 4461, 4520, 4650, 2400 }) {
                old.l.s.centiC = fresh.l.s.centiC = c;
                old.l.s.vbatMv = mv;
                old.l.s.socPct = 99u;
                old.steps(6u);
                fresh.steps(6u);
                assert(old.fw.got == fresh.fw.got);
                for (unsigned i = 0u; i < kSettings; ++i) assert(old.fw.v[i] == fresh.fw.v[i]);
            }
        }
    }
}

// What a voltage above the end took off is for a battery that is not warm: from 45 C on the 4130 mV of the table stay whole.
void testLessIsNotForWarm() {
    Sim s;
    s.l.plug = s.l.wall = true;
    s.l.cycles = 0;
    s.steps(2u);
    s.l.s.vbatMv = 4501;
    s.steps(4u);
    assert(s.g.full.lessMv == 8u && s.fw.v[kVolt] == 4482);
    s.l.s.vbatMv = 4000;
    s.l.s.centiC = 4600;
    s.steps(2u);
    assert(s.fw.v[kVolt] == 4130);
}

void testLimitsCountOnlyWhenConfirmed() {
    Sim s;
    s.l.plug = s.l.wall = s.l.pd = true;
    s.fw.lose = 3;                             // the first round is lost
    s.step();
    assert(!keepDone(s.g.k[kVolt]));
    s.step();
    assert(keepDone(s.g.k[kVolt]) && keepDone(s.g.k[kCurr]) && keepDone(s.g.k[kOutput]));
    const unsigned before = s.fw.got;
    s.steps(100u);
    assert(s.fw.got == before);                // confirmed: not sent again
    s.l.s.centiC = 4600;
    s.fw.refuse = 4;                           // refused twice
    s.step();
    assert(s.fw.v[kCurr] == 3300000 && !keepDone(s.g.k[kCurr]));
    s.steps(2u);
    assert(s.fw.v[kCurr] == 1000000 && s.fw.v[kVolt] == 4130);
    // A late answer to an older value confirms nothing about the new one.
    Keep k = {};
    keepWant(k, 5);
    keepSent(k, 10u);
    keepWant(k, 6);
    keepAnswer(k, 0);
    assert(!keepDone(k));
    // The firmware never answers: 5 quick tries, then every 10 s, for as long as there is a charger.
    Sim n;
    n.l.plug = true;
    n.l.atLimit = true;
    n.fw.lose = 1000000;
    n.steps(3600u, 100u);                      // six minutes
    assert(n.fw.got >= 35u && n.fw.got <= 45u);
    n.l.plug = false;
    n.steps(3600u, 100u);
    const unsigned rest = n.fw.got;
    n.steps(3600u, 100u);
    assert(n.fw.got == rest);                  // on battery nobody is woken for it
}

// The firmware does not take a setting, and says so: this was sent every 10 s for as long as the charger was there.
void testRefused() {
    Sim s;
    s.l.plug = true;
    s.l.atLimit = true;
    s.fw.refuse = 1000000;
    s.step(500u);
    s.steps(19u, 500u);
    assert(s.fw.got == 5u && keepRefused(s.g.k[kOutput]) && !keepDone(s.g.k[kOutput]));
    s.steps(7200u, 500u);                      // an hour. A stop, so every ten seconds
    assert(s.fw.got >= 5u + 358u && s.fw.got <= 5u + 360u);
    // The charger's input is to go off and stays on: taken at the latest ten seconds after the firmware has come to its senses.
    Sim off;
    off.l.plug = off.l.session = true;
    off.fw.refuse = 40;
    off.steps(200u, 500u);
    off.fw.refuse = 0;
    off.steps(20u, 500u);
    assert(off.fw.v[kInput] == 0 && keepDone(off.g.k[kInput]));
    // What stops nothing: every five minutes.
    Sim slow;
    slow.l.plug = true;
    slow.l.s.centiC = 3600;                    // 4470 mV instead of 4490
    slow.step(500u);
    slow.fw.v[kVolt] = 4490;
    keepAgain(slow.g.k[kVolt]);
    slow.fw.refuse = 1000000;
    slow.steps(20u, 500u);
    const unsigned had = slow.fw.got;
    assert(keepRefused(slow.g.k[kVolt]));
    slow.steps(7200u, 500u);
    assert(slow.fw.got >= had + 11u && slow.fw.got <= had + 12u);
    // A new value, a new plug, a firmware that has started again: at once.
    unsigned got = s.fw.got;
    s.l.atLimit = false;
    s.step(500u);
    assert(s.fw.got == got + 1u && !keepRefused(s.g.k[kOutput]));
    s.steps(100u, 500u);
    got = s.fw.got;
    s.l.plug = false;
    s.step(500u);
    s.l.plug = true;
    s.step(500u);
    assert(s.fw.got >= got + 2u);
    s.steps(100u, 500u);
    got = s.fw.got;
    for (Keep &k : s.g.k) keepAgain(k);
    s.fw.refuse = 0;
    s.step(500u);
    assert(s.fw.got >= got + 1u && keepDone(s.g.k[kOutput]));
    // Four refusals and it is taken: as before.
    Keep k = {};
    keepWant(k, 7);
    for (int i = 0; i < 4; ++i) {
        assert(keepDue(k, 10000u + static_cast<uint64_t>(i) * kKeepAgainMs));
        keepSent(k, 10000u + static_cast<uint64_t>(i) * kKeepAgainMs);
        assert(!keepAnswer(k, 5));
    }
    keepSent(k, 20000u);
    assert(!keepAnswer(k, 0) && keepDone(k) && k.have == 7 && k.refused == 0u);
}

// Finding 8: one lost message and the charge limit was gone for good.
void testChargeLimitHolds() {
    Sim s;
    s.l.plug = s.l.wall = true;
    s.steps(3u);
    s.l.atLimit = true;
    s.fw.lose = 1;
    s.step();
    assert(s.fw.v[kOutput] == 1);
    s.step();
    assert(s.fw.v[kOutput] == 0);
    // The firmware forgets it: the battery is charged against the setting. Seen three times, then sent again.
    s.fw.restart();
    s.l.s.ibatMa = 2500;
    s.steps(4u);
    assert(s.fw.v[kOutput] == 0 && (s.events & kEvOdd) != 0u);
    s.l.s.ibatMa = -300;
    const unsigned got = s.fw.got;
    s.steps(50u);
    assert(s.fw.got == got);
    // The channel comes back after a restart: everything once more, without waiting for the current.
    s.fw.restart();
    for (Keep &k : s.g.k) keepAgain(k);
    s.step();
    assert(s.fw.v[kOutput] == 0);
    s.l.atLimit = false;
    s.step();
    assert(s.fw.v[kOutput] == 1);
}

// Finding 8, lower: whoever wants the input back during direct charging does not get it.
void testInputDuringSession() {
    Sim s;
    s.l.plug = s.l.wall = true;
    s.l.userOff = true;                        // s6 pm battery 1
    s.step();
    assert(s.fw.v[kInput] == 0);
    s.l.session = true;
    s.l.userOff = false;                       // its guard timer runs out while the pumps work
    s.steps(20u);
    assert(s.fw.v[kInput] == 0);
    s.l.session = false;
    s.step();
    assert(s.fw.v[kInput] == -1);
    s.l.session = true;                        // and the other way round
    s.step();
    s.l.userOff = true;
    s.step();
    s.l.session = false;
    s.steps(3u);
    assert(s.fw.v[kInput] == 0);
    s.l.userOff = false;
    s.l.iclUa = 2000000;                       // agreed with a PD charger
    s.steps(2u);                               // on again, and then the current
    assert(s.fw.v[kInput] == 2000000);
}

// A kernel that died in the middle of a session leaves the charger's input off, or the battery's current at zero. The next one knows nothing
// of it; the battery may be nearly empty.
void testAfterACrash() {
    const bool kWall[] = { false, true };
    for (const bool wall : kWall) {
        Sim s;
        s.fw.v[kInput] = 0;                    // under the pumps
        s.fw.v[kCurr] = 0;                     // no temperature, or 53 C
        s.fw.v[kVolt] = 4130;
        s.fw.v[kOutput] = 0;                   // at the charge limit
        guardAnew(s.g);                        // the channel has come up
        s.l.s.socPct = 2u;
        s.steps(5u);
        assert(s.fw.got == 0u);                // nothing is plugged in
        s.l.plug = true;
        s.l.wall = wall;
        s.l.s.ageMs[opd2515_watch::kTemp] = kNever;   // the first round of reading is still under way
        s.steps(5u, 500u);
        assert(s.fw.v[kInput] != 0);           // the input does not wait for that
        s.l.s.ageMs[opd2515_watch::kTemp] = 100u;
        s.step(500u);
        assert(s.fw.v[kCurr] == 2200000 && s.fw.v[kVolt] == 4490 && s.fw.v[kOutput] == 1);
        const unsigned got = s.fw.got;
        s.steps(50u);
        assert(s.fw.got == got && !s.g.fresh);   // once
    }
    // What has to be off now stays off.
    Sim h;
    guardAnew(h.g);
    h.l.plug = h.l.plugOff = true;
    h.fw.v[kInput] = 0;
    h.steps(5u);
    assert(h.fw.v[kInput] == 0);
    Sim w;
    guardAnew(w.g);
    w.l.plug = true;
    w.l.s.centiC = 5400;
    w.steps(5u);
    assert(w.fw.v[kCurr] == 0 && w.fw.v[kInput] == -1);
}

// The kernel has died in a session: the firmware believes in pumps, the charger is at 9 V, the input is off. Looks every 200 ms.
void testGiveBack() {
    // VBUS, what the last look before the first word said, so long until it is down, is it read, the input is back after
    struct Case { int32_t mv, first; uint32_t downMs; bool read; uint32_t want; };
    const Case cases[] = {
        { 9000, 9000,  300u, true,  600u },    // read at 400 ms at the earliest
        { 9000, 9000, 1500u, true, 1600u },
        { 9000, 9000,    0u, true, 2000u },    // the charger does not listen
        { 9000, 5000,  300u, true,  600u },    // a look from before the plug: asked with the next one
        { 9000,    0,  300u, true,  600u },    // not read yet: asked at once
        { 5000, 5000,    0u, true,  200u },    // a computer: never asked
        { 5000, 5000,    0u, false, 2000u },   // nobody knows
        { 5000,    0,    0u, true,  200u },
        { 0,       0,    0u, true, 2000u },
    };
    for (const Case &c : cases) {
        Sim s;
        s.fw.v[kInput] = 0;
        s.fw.pumps = 1;
        s.fw.mv = c.mv;
        guardAnew(s.g);
        s.steps(3u);
        assert(s.fw.got == 0u && s.fw.pumps == 1 && s.g.back.due);   // nothing is plugged in
        s.l.plug = true;
        s.l.s.socPct = 0u;
        s.l.vbusMv = c.first;
        s.l.vbusAt = s.l.now;
        s.step(200u);
        assert(s.told == kGiveSay && s.fw.pumps == 0 && s.fw.wantMv == (c.first == 5000 ? 0 : 5000) && s.fw.v[kInput] == 0);
        for (unsigned i = 0u; i < kSettings; ++i) assert(s.g.k[i].used && keepDone(s.g.k[i]) == (i != kInput));   // the limits at once
        uint32_t ms = 0u;
        while (s.fw.v[kInput] == 0) {
            assert(ms <= kGiveWaitMs);
            ms += 200u;
            if (c.downMs != 0u && ms > c.downMs) s.fw.mv = 5000;
            if (c.read) { s.l.vbusMv = s.fw.mv; s.l.vbusAt = s.l.now + 200u; }
            s.step(200u);
        }
        assert(ms <= c.want && ms + 400u >= c.want && s.told == kGiveNow && !s.g.back.due);
        assert(s.fw.wantMv == (c.mv == 9000 || c.first == 0 ? 5000 : 0));
        s.steps(10u, 200u);
        assert(s.told == kGiveNone);
        // The next plug finds everything in order.
        s.l.plug = false;
        s.step();
        s.l.plug = true;
        s.fw.wantMv = 0;
        s.step();
        assert(s.fw.v[kInput] == -1 && s.fw.wantMv == 0);
    }
    // A charger that answers by going away for a second gets its input at once when it is back, and is not asked again (it would never charge).
    // A session, a socket that is too hot.
    Sim s;
    s.fw.v[kInput] = 0;
    guardAnew(s.g);
    s.l.plug = true;
    s.steps(2u, 200u);
    assert(s.told == kGiveWait);
    s.l.plug = false;
    s.steps(20u);
    assert(!s.g.back.due && s.told == kGiveNone);
    s.l.plug = true;
    s.fw.wantMv = 0;
    s.step(200u);
    assert(s.told == kGiveNone && s.fw.wantMv == 0 && s.fw.v[kInput] == -1);
    s = Sim();
    s.fw.v[kInput] = 0;
    guardAnew(s.g);
    s.l.plug = true;
    s.steps(2u, 200u);
    s.l.session = true;
    s.steps(20u);
    assert(s.g.back.due && s.fw.v[kInput] == 0 && s.told == kGiveNone);
    s.l.session = false;
    s.fw.wantMv = 0;
    s.step(200u);
    assert(s.told == kGiveSay && s.fw.v[kInput] == 0);
    s.step(2000u);
    assert(s.told == kGiveNow && s.fw.v[kInput] != 0);
    Sim h;
    guardAnew(h.g);
    h.l.plug = h.l.plugOff = true;
    h.step(200u);
    assert(h.fw.v[kInput] == 0);               // off at once, whatever VBUS is
}

// The socket: 1 A until it has been read, five seconds at most.
void testBlind() {
    for (unsigned after = 0u; after < 12u; ++after) {
        Sim s;
        guardAnew(s.g);
        assert(blindIcl(s.g.back, false, false, -1, s.l.now) == -1);
        const uint64_t from = s.l.now;
        for (unsigned i = 0u; i < 30u; ++i) {
            const uint64_t t = from + 500u * i;
            const bool little = i < after && 500u * i < 5000u;
            assert(blindIcl(s.g.back, true, i == after, -1, t) == (little ? 1000000 : 500000));   // the firmware keeps 1 A over a -1, a computer has 0.5 A
        }
        assert(blindIcl(s.g.back, false, false, -1, from) == -1 && blindIcl(s.g.back, true, false, -1, from) == -1);   // the next plug: its own
        guardAnew(s.g);
        assert(blindIcl(s.g.back, true, false, 3000000, 1u) == 1000000 && blindIcl(s.g.back, true, false, 500000, 2u) == 500000);
        assert(blindIcl(s.g.back, true, true, 3000000, 3u) == 3000000 && blindIcl(s.g.back, true, false, 3000000, 4u) == 3000000);
    }
}

// Ten seconds without a sign of life, and no clock that jumps may look like that.
void testQuiet() {
    const uint32_t kEvery[] = { 100u, 500u, 1900u };
    for (const uint32_t every : kEvery) {
        Quiet q = {};
        uint64_t t = 1000000u;
        uint32_t beat = 7u;
        for (unsigned i = 0u; i < 100u; ++i) assert(!quietTooLong(q, false, beat, t += every));   // nobody waits for it
        assert(q.most == 0u);
        for (unsigned i = 0u; i < 100u; ++i) assert(!quietTooLong(q, true, ++beat, t += every));
        const uint64_t last = t;
        unsigned found = 0u;
        for (unsigned i = 0u; i < 1000u && found == 0u; ++i) {
            if (!quietTooLong(q, true, beat, t += every)) continue;
            found++;
            assert(t - last >= 10000u && t - last < 10000u + every && q.most == t - last);
        }
        assert(found == 1u);
        const uint64_t again = t;                                      // still nothing: once more every ten seconds
        while (!quietTooLong(q, true, beat, t += every)) {}
        assert(t - again >= 10000u && t - again < 10000u + every);
        assert(!quietTooLong(q, true, ++beat, t += every) && q.ms == 0u);
        // It is watched anew: what was before does not count.
        for (unsigned i = 0u; i < 4u; ++i) (void)quietTooLong(q, true, beat, t += 2000u);
        assert(!quietTooLong(q, false, beat, t += every));
        for (unsigned i = 0u; i < 5u; ++i) assert(!quietTooLong(q, true, beat, t += 2000u));
        // Asleep for hours in the middle of it: that is one look.
        Quiet s = {};
        (void)quietTooLong(s, true, 1u, t);
        for (unsigned i = 0u; i < 4u; ++i) assert(!quietTooLong(s, true, 1u, t += 10000000u));
        assert(s.most == 8000u);
    }
}

// What was agreed with the last charger must not reach the next plug, whatever the charging thread is doing while the plug is changed.
void testPlugChange() {
    // The thread looks every 500 ms, after a session after 3 s, at a hot battery after 15 s; asleep on, asleep off, in all phases.
    const uint32_t kBlindMs[] = { 500u, 3000u, 15000u }, kAwayMs[] = { 300u, 1500u, 10000u };
    for (const uint32_t blind : kBlindMs) for (const uint32_t away : kAwayMs) for (uint32_t phase = 0u; phase < blind; phase += blind / 5u) {
        Sim s;
        Supply u = { 0u, -1 };
        PlugSeen seen = {}, now = {};
        s.l.plug = true;                                       // a PD charger, 9 V and 3 A
        assert(supplyAgree(u, 3000000, seen.supply));
        s.l.iclUa = u.iclUa;
        s.steps(4u, 500u);
        assert(s.fw.v[kInput] == 3000000);
        uint32_t look = s.l.now + phase;                       // the thread's next look
        const uint32_t out = s.l.now + 1000u, in = out + away;  // a computer's port comes after it
        bool gone = false, second = false, thread = false;
        for (int i = 0; i < 400; ++i) {
            const uint32_t t = s.l.now + 100u;
            if (!gone && t >= out) { gone = true; supplyGone(u); now.supply = u.count; now.unplugs++; s.l.plug = false; }
            if (!second && t >= in) { second = true; s.l.plug = true; }
            if (t >= look) {
                look = t + 500u;
                if (plugNews(seen, now) == kPlugOther) thread = true;   // it forgets the old charger's profiles, too
                else if (!thread) (void)supplyAgree(u, 3000000, seen.supply);   // still at work for the old one
                seen = now;
            }
            s.l.iclUa = u.iclUa;
            s.step(100u);
            if (second) assert(s.fw.v[kInput] == -1);
        }
        assert(gone && second && thread && u.count == 1u);
    }
    // Agreeing takes a while: the charger may go before it, in the middle, or after it.
    Supply u = { 7u, -1 };
    supplyGone(u);
    assert(!supplyAgree(u, 3000000, 7u) && u.iclUa == -1);
    assert(supplyAgree(u, 3000000, 8u) && u.iclUa == 3000000);
    supplyGone(u);
    assert(u.iclUa == -1 && u.count == 9u);
    assert(supplyAgree(u, -1, 0u));                            // nothing agreed is always true
    // VBUS is away for a moment and the plug still in: only what was agreed goes, not what was learned about the adapter.
    assert(plugNews({ 3u, 1u }, { 4u, 1u }) == kPlugAway && plugNews({ 3u, 1u }, { 4u, 2u }) == kPlugOther && plugNews({ 3u, 1u }, { 3u, 1u }) == kPlugSame);
    // Without a plug there is no agreement either.
    Sim n;
    n.l.plug = true;
    n.l.iclUa = 3000000;
    n.step();
    n.l.plug = false;
    n.step();
    assert(n.fw.v[kInput] == -1);
}

void testNoTemperature() {
    Sim s;
    s.l.plug = true;
    s.steps(3u);
    // Answers stay away for a moment: nothing happens.
    s.l.s.ageMs[opd2515_watch::kTemp] = 16000u;
    s.steps(5u);
    assert(s.events == 0u && s.fw.v[kInput] == -1);
    s.l.s.ageMs[opd2515_watch::kTemp] = 100u;
    s.steps(2u);
    // The thermistor is open: half a minute, then no more charging, told once, and the tablet stays on.
    s.l.s.tempOk = false;
    s.steps(6u);
    assert(s.fw.v[kInput] == -1);
    s.step();
    assert(s.events == kEvNoTemp && s.fw.v[kInput] == 0 && s.fw.v[kOutput] == 0 && s.fw.v[kCurr] == 0);
    s.events = 0u;
    s.steps(500u);
    assert(s.events == 0u && s.fw.v[kInput] == 0);
    // Nearly empty: the charger runs the tablet again, the battery still gets nothing.
    s.l.s.socPct = 19u;
    s.step();
    assert(s.fw.v[kInput] == -1 && s.fw.v[kOutput] == 0 && s.fw.v[kCurr] == 0);
    s.l.s.socPct = 50u;
    s.step();
    // A loose contact: one good reading is not enough.
    s.l.s.tempOk = true;
    s.steps(5u);
    s.l.s.tempOk = false;
    s.step();
    s.l.s.tempOk = true;
    s.steps(12u);
    assert(s.fw.v[kInput] == 0 && s.events == 0u);
    s.steps(2u);
    assert(s.events == kEvTempBack && s.fw.v[kInput] == -1 && s.fw.v[kOutput] == 1);
    // Without a charger a missing sensor changes nothing.
    Sim n;
    n.l.s.tempOk = false;
    n.steps(1000u);
    assert(n.events == 0u && n.fw.got == 0u);
}

// Without a temperature the battery gets nothing. When it is known again the current comes back whatever is plugged in, and with the screen as it was
// never more of it than without the loss: "oplus_spec,fccmax-ma-lv" (live.dts:38266) for a charger at 5 V, 3.3 A for one that speaks PD, and the rows from
// 41 C on with the screen on and off. Between 41 and 39 C on the way down it is still the row of 41 C.
void testCurrentComesBack() {
    struct Row { int32_t before, after; bool screenOn; int32_t plain, pd; };
    const Row rows[] = {
        {3000, 3000, true,  2200000, 3300000}, {3000, 3000, false, 2200000, 3300000}, {4000, 4000, true, 2200000, 3300000},   // never at 41 C
        {4200, 4000, true,  2000000, 2000000}, {4200, 4000, false, 2200000, 2500000}, {4600, 4000, true, 2000000, 2000000},
        {4200, 3900, true,  2200000, 3300000}, {4200, 4200, true,  2000000, 2000000}, {3000, 4200, false, 2200000, 2500000},
        {3000, 4400, true,  1500000, 1500000}, {3000, 4600, true,  1000000, 1000000}, {4600, 4600, false, 2000000, 2000000},
        {3000, 5300, true,  0, 0},             {3000, -100, true,  0, 0},             {5400, 3000, true, 2200000, 3300000},
    };
    enum Plug { kHost, kNobodySays, kWall, kPd, kPlugs };
    enum Loss { kAwake, kOtherPlug, kLosses };   // half a minute without one, and the plug is changed meanwhile
    for (const Row &r : rows) for (int plug = 0; plug < kPlugs; ++plug) for (int loss = 0; loss < kLosses; ++loss) {
        const auto start = [&](Sim &s) {
            s.l.plug = true;
            s.l.host = plug == kHost;
            s.l.wall = plug >= kWall;
            s.l.pd = plug == kPd;
            s.l.screenOn = r.screenOn;
            s.l.s.centiC = r.before;
            s.steps(3u);
        };
        Sim s, w;                              // w: the same way without the loss, degree by degree
        start(s);
        start(w);
        const int32_t mv = s.fw.v[kVolt];
        s.l.s.tempOk = false;
        s.steps(7u);
        assert(s.fw.v[kCurr] == 0 && s.fw.v[kOutput] == 0 && s.fw.v[kVolt] == mv);
        if (loss == kOtherPlug) {
            s.l.plug = w.l.plug = false;
            s.steps(3u);
            w.steps(3u);
            s.l.plug = w.l.plug = true;        // the firmware may have kept the 0, and without the loss it has its own limits
            w.fw.restart();
        }
        s.l.s.tempOk = true;
        s.l.s.centiC = r.after;
        s.steps(loss == kAwake ? 13u : 1u);
        if (loss != kOtherPlug) for (int32_t c = r.before; c != r.after; c += r.after > c ? 100 : -100) { w.l.s.centiC = c; w.step(); }
        w.l.s.centiC = r.after;
        w.step();
        const bool band = r.after == 4000 && r.before != 4000;
        const int32_t want = band && loss == kOtherPlug ? (plug == kPd ? 3300000 : 2200000) : plug == kPd ? r.pd : r.plain;   // a new plug begins cool
        assert(s.fw.v[kCurr] == want && s.fw.v[kOutput] == 1 && s.fw.v[kInput] == -1);
        assert(s.fw.v[kCurr] <= w.fw.v[kCurr] && s.fw.v[kVolt] <= w.fw.v[kVolt]);
        const unsigned got = s.fw.got;
        s.steps(50u);
        assert(s.fw.v[kCurr] == want && s.fw.got == got);   // said once
    }
    // The same 0 from a battery that is too hot or too cold, and the plug is changed before it is right again
    for (const int32_t bad : {5300, -100}) for (int from = 0; from < kPlugs; ++from) for (int plug = 0; plug < kPlugs; ++plug) {
        Sim s;
        const auto in = [&](int p) { s.l.plug = true; s.l.host = p == kHost; s.l.wall = p >= kWall; s.l.pd = p == kPd; };
        in(from);
        s.l.s.centiC = 3000;
        s.steps(3u);
        s.l.s.centiC = bad;
        s.steps(3u);
        assert(s.fw.v[kCurr] == 0);
        s.l.plug = s.l.host = s.l.wall = s.l.pd = false;
        s.steps(3u);
        s.l.s.centiC = 2000;
        in(plug);
        s.steps(3u);
        assert(s.fw.v[kCurr] == (plug == kPd ? 3300000 : 2200000));
        const unsigned got = s.fw.got;
        s.steps(50u);
        assert(s.fw.got == got);
    }
    // The message that gives it back is lost, the charger goes, and a computer's port comes
    {
        Sim s;
        s.l.plug = s.l.wall = true;
        s.l.s.centiC = 5300;
        s.steps(3u);
        assert(s.fw.v[kCurr] == 0);
        s.l.s.centiC = 2000;
        s.fw.lose = 8;
        s.step();
        assert(s.fw.v[kCurr] == 0);
        s.l.plug = s.l.wall = false;
        s.steps(3u);
        s.fw.lose = 0;
        s.l.plug = s.l.host = true;
        s.steps(20u);
        assert(s.fw.v[kCurr] == 2200000);
    }
}

// OPPO's sys_high_temp_protect: the battery's shutdown at 70 C. By the clock: it used to count the ticks of the governor's thread.
void testPowerOff() {
    Sim s;
    s.l.s.centiC = 7000;
    s.step(500u);
    s.step(500u);
    assert(s.events == 0u);
    s.step(500u);
    assert(s.events == kEvPowerOff);
    // The same reading looked at often is one reading.
    Sim r;
    r.l.s.centiC = 7100;
    r.step(500u);
    r.l.s.ageMs[opd2515_watch::kTemp] = 600u;
    r.steps(10u, 500u);
    assert(r.events == 0u);
    // It cools down in between, or nobody knows: no shutdown.
    Sim c;
    for (int i = 0; i < 50; ++i) { c.l.s.centiC = (i % 3 == 2) ? 6900 : 7100; c.step(500u); }
    assert(c.events == 0u);
    Sim u;
    u.l.plug = true;
    u.l.s.centiC = 9000;
    u.l.s.tempOk = false;
    u.steps(100u);
    assert((u.events & kEvPowerOff) == 0u && (u.events & kEvNoTemp) != 0u);
    // The two properties are 18 C apart: nobody charges by that, but the hotter one is enough to switch off.
    const auto two = [](Sim &s, int32_t p12, int32_t p67) {
        opd2515_watch::BatterySample &b = s.l.s;
        b.tempOk = opd2515_watch::tempHotter(true, p12, true, p67, &b.centiC);
        b.hotOk = opd2515_watch::tempHottest(true, p12, true, p67, &b.hotCentiC);
    };
    Sim a;
    two(a, 6700, 8500);
    assert(!a.l.s.tempOk);
    a.steps(3u, 500u);
    assert(a.events == kEvPowerOff);
    Sim b;                                     // apart, but not hot; and one that is not connected says nothing
    two(b, 5000, 6900);
    b.steps(100u, 500u);
    assert(b.events == 0u);
    two(b, 8500, -4000);
    b.steps(100u, 500u);
    assert(!b.l.s.hotOk && b.events == 0u);
    two(b, 6700, 8500);                        // read long ago
    b.l.s.ageMs[opd2515_watch::kOemTemp] = 16000u;
    b.steps(100u, 500u);
    assert(b.events == 0u);
}

// A plain charger at 5 V: a voltage without load, what is lost on the way, and a current at which it falls down for a second.
struct Wall { int32_t mv; uint32_t mohm, fallsMa; };
struct PlainSim {
    Guard g = {};
    Look l = {};
    opd2515_plug::Plug p = {};
    Wall w = {};
    int32_t fwUa = -1, limitUa = 500000;            // what it was told; the limit it keeps over a -1, 0.5 A after every plug
    uint64_t downUntil = 0u;
    uint32_t falls = 0u, readMs = 500u, everyMs = 500u, tripMs = 0u, overMs = 0u;   // tripMs: so long does it bear too much
    bool in = true, wall = true, host = false, confirms = true, kept = false;
    unsigned loseOn = 0u;                           // so many -1 get lost
    PlainSim(Wall x, uint32_t vbatMv = 4000u) : w(x) {
        l.now = 1000000u;
        l.screenOn = true;
        l.iclUa = -1;
        l.s.up = l.s.plug = l.s.tempOk = true;
        l.s.socPct = 50u;
        l.s.vbatMv = vbatMv;
        l.s.centiC = 3000;
        for (uint32_t &a : l.s.ageMs) a = 100u;
    }
    uint32_t drawMa() const { return fwUa == 0 ? 0u : static_cast<uint32_t>(limitUa) / 1000u; }
    void step() {                                   // every 500 ms, as with a wall charger
        l.now += everyMs;
        overMs = in && l.now >= downUntil && w.fallsMa != 0u && drawMa() >= w.fallsMa ? overMs + everyMs : 0u;
        if (overMs > tripMs) { downUntil = l.now + 1000u; falls++; }
        const bool vbus = in && l.now >= downUntil;
        l.plug = vbus || (in && kept);              // kept: somebody has looked at the contact, the plug is in
        l.away = l.plug && !vbus;
        if (!vbus) { fwUa = -1; limitUa = 500000; }
        l.wall = wall && l.plug;
        l.host = host && l.plug;
        if (l.now - l.vbusAt >= readMs) {
            l.vbusMv = vbus ? w.mv - static_cast<int32_t>(drawMa() * w.mohm / 1000u) : 0;
            l.vbusAt = l.now - 10u;
        }
        l.newTemp = l.newCurr = true;
        l.iclUa = -1;
        GiveStep give = kGiveNone;
        unsigned answers[kSettings] = {};
        (void)guardRound(g, l, p, true, give, [&](uint32_t prop, int32_t v) {
            if (prop == opd2515_fastchg::kPropIclOrSusp && v == -1 && loseOn != 0u) { loseOn--; return; }
            for (unsigned i = 0u; i < kSettings; ++i) answers[i] += settingProp(i) == prop;
            if (prop != opd2515_fastchg::kPropIclOrSusp) return;
            assert(v == -1 || v == 0 || (v >= 500000 && v <= 2000000));
            if (v > 0) limitUa = v;
            if (v <= 0 || fwUa != 0) fwUa = v;      // off stays off until -1
        }, [](unsigned) {});
        for (unsigned i = 0u; i < kSettings; ++i) while (confirms && answers[i] != 0u) { answers[i]--; (void)keepAnswer(g.k[i], 0); }
    }
    void steps(unsigned n) { while (n--) step(); }
};

// 10 W from a plain charger, as the stock system, and not more than charger and cable give.
void testPlainCharger() {
    PlainSim good({ 5100, 100u, 0u });
    good.steps(3u);
    assert(good.drawMa() < 2000u);                  // in steps
    good.steps(60u);
    assert(good.fwUa == 2000000 && good.falls == 0u);
    // The input was off for a session, or on request: afterwards from the beginning.
    good.l.session = true;
    good.steps(3u);
    assert(good.fwUa == 0);
    good.l.session = false;
    good.step();
    assert(good.fwUa == -1);                        // on again first, with little, and then the current
    assert(good.drawMa() == 500u);
    good.step();
    assert(good.fwUa == 2000000);                   // it has shown that it can
    good.steps(60u);
    assert(good.fwUa == 2000000 && good.falls == 0u);
    good.in = false;
    good.steps(4u);
    good.in = true;
    good.wall = false;                              // then a computer: the firmware's own, nothing from here
    good.host = true;
    good.steps(40u);
    assert(good.fwUa == -1);

    // A long thin cable: 5.1 V less 0.49 Ohm. 4.5 V are left at 1.2 A, not at 1.5 A; with a full battery 4.55 V are needed.
    PlainSim thin({ 5100, 490u, 0u });
    thin.steps(80u);
    assert(thin.fwUa == 1200000);
    PlainSim full({ 5100, 490u, 0u }, 4300u);
    full.steps(80u);
    assert(full.fwUa == 900000);
    // Heavy load only later: back then, too.
    PlainSim later({ 5100, 100u, 0u });
    later.steps(60u);
    later.w.mohm = 420u;
    later.steps(60u);
    assert(later.fwUa == 1200000);

    // One that switches off at 1.5 A: once, not again and again. After a real unplugging the next one starts without that.
    for (const uint32_t late : { 0u, 4000u }) for (const bool kept : { false, true }) {
        PlainSim trips({ 5100, 100u, 1500u });
        trips.kept = kept;
        trips.tripMs = late;
        trips.readMs = 5000u;                       // so rarely is VBUS read
        trips.steps(600u);
        assert(trips.falls == 1u && trips.fwUa == 1200000);
    }
    // Or only when it is warm: every fall costs one step, and the current is sent again.
    PlainSim warm({ 5100, 100u, 0u });
    warm.kept = true;
    warm.steps(200u);
    for (const uint32_t ma : { 1750u, 1500u }) {
        warm.downUntil = warm.l.now + 1500u;
        warm.steps(200u);
        assert(warm.drawMa() == ma && warm.fwUa == static_cast<int32_t>(ma) * 1000);
    }
    PlainSim weak({ 5100, 100u, 1500u });
    weak.steps(200u);
    assert(weak.falls == 1u && weak.fwUa == 1200000);
    weak.in = false;
    weak.steps(40u);
    weak.w = { 5100, 100u, 0u };
    weak.in = true;
    weak.steps(60u);
    assert(weak.fwUa == 2000000);

    // The firmware does not answer: no step that nobody has confirmed. A single look without a type changes nothing.
    PlainSim mute({ 5100, 100u, 0u });
    mute.confirms = false;
    mute.steps(60u);
    assert(mute.drawMa() == 500u);
    PlainSim odd({ 5100, 100u, 0u });
    odd.steps(60u);
    odd.wall = false;
    odd.step();
    assert(odd.fwUa == 2000000);
    odd.wall = true;
    odd.steps(3u);
    assert(odd.fwUa == 2000000);
    // A sleep: nobody says what is plugged in, and 2 A stay. The charger was changed meanwhile and the firmware is back at 0.5 A: sent again.
    PlainSim nap({ 5100, 100u, 0u });
    nap.steps(60u);
    nap.wall = false;
    nap.steps(20u);
    assert(nap.fwUa == 2000000);
    nap.limitUa = 500000;
    nap.wall = true;
    nap.steps(4u);
    assert(nap.drawMa() == 2000u);
    // Then it is a computer. Once may be a misreading.
    nap.wall = false;
    nap.host = true;
    nap.step();
    assert(nap.drawMa() == 2000u);
    nap.steps(6u);
    assert(nap.drawMa() == 500u);
    nap.host = false;                               // and a charger again: from the beginning
    nap.wall = true;
    nap.step();
    assert(nap.drawMa() <= 900u);
    // The -1 gets lost, and the limit said before it is answered: that is no answer to the -1.
    PlainSim lost({ 5100, 100u, 0u });
    lost.steps(60u);
    lost.l.session = true;
    lost.steps(3u);
    lost.l.session = false;
    lost.loseOn = 1u;
    lost.steps(100u);
    assert(lost.drawMa() == 2000u);
    // Direct charging is tried, and the adapter starts anew because of that: nothing is learned from it.
    PlainSim tries({ 5100, 100u, 0u });
    tries.kept = true;
    tries.steps(4u);
    assert(tries.drawMa() > 500u);
    tries.l.trying = true;
    tries.step();
    tries.downUntil = tries.l.now + 1500u;
    const uint32_t shown = tries.g.plain.good;
    for (unsigned i = 0u; i < 8u; ++i) { tries.step(); assert(tries.g.plain.step <= shown && tries.g.plain.less == 0u); }   // no step up meanwhile
    tries.l.trying = false;
    tries.steps(60u);
    assert(tries.drawMa() == 2000u);
    // Asleep on a charger: every five minutes awake for some seconds, the attempts begin anew, with a gap. No less than before, however often.
    for (unsigned wakes = 0u; wakes < 20u; ++wakes) {
        tries.wall = false;                         // the thread is away
        tries.steps(2u);
        tries.l.now += 1000u * (wakes % 2u);        // a clock that stands still in sleep, or nearly so
        tries.wall = true;
        tries.l.trying = true;
        tries.steps(3u);
        tries.downUntil = tries.l.now + 1500u;
        for (unsigned i = 0u; i < 20u; ++i) { tries.step(); assert(i < 4u || tries.drawMa() == 500u); }   // is it still the same charger?
        tries.l.trying = false;
        tries.steps(4u);
        assert(tries.drawMa() == 2000u && tries.g.plain.less == 0u);
    }
    // Another charger while an attempt goes on, one that bears less: what the last one has shown says nothing about it.
    tries.l.trying = true;
    tries.kept = tries.in = false;
    tries.steps(3u);
    tries.in = true;
    for (unsigned i = 0u; i < 20u; ++i) { tries.step(); assert(tries.drawMa() == 500u); }
    tries.l.trying = false;
    tries.step();
    assert(tries.drawMa() <= 900u);
    // After a fall from the beginning, not from the step before it.
    PlainSim fell({ 5100, 100u, 1500u });
    fell.kept = true;
    while (fell.falls == 0u) fell.step();
    while (fell.l.away) fell.step();
    assert(fell.drawMa() == 500u);
    fell.steps(60u);
    assert(fell.drawMa() == 1200u && fell.falls == 1u);
    // 2 A were fine, then VBUS gives way: steps back, and after a session no more than that.
    PlainSim cord({ 5100, 100u, 0u });
    cord.steps(80u);
    cord.w.mohm = 370u;
    cord.steps(80u);
    const uint32_t bears = cord.drawMa();
    assert(bears > 500u && bears < 2000u);
    cord.l.session = true;
    cord.steps(3u);
    cord.l.session = false;
    for (unsigned i = 0u; i < 20u; ++i) { cord.step(); assert(cord.drawMa() <= bears); }
    assert(cord.drawMa() == bears);
    // The step back, and a session before VBUS was read again.
    PlainSim soon({ 5100, 100u, 0u });
    soon.steps(80u);
    soon.w.mohm = 370u;
    while (soon.g.plain.less == 0u) soon.step();
    soon.l.session = true;
    soon.steps(3u);
    soon.l.session = false;
    for (unsigned i = 0u; i < 20u; ++i) { soon.step(); assert(soon.drawMa() < 2000u); }
    // A long session, begun at any time of the climb. Its end takes VBUS away for a moment.
    for (unsigned before = 1u; before < 80u; before += 3u) {
        PlainSim lasting({ 5100, 100u, 0u });
        lasting.kept = true;
        lasting.steps(before);
        lasting.l.trying = lasting.l.session = true;
        lasting.steps(400u);
        lasting.l.session = false;
        lasting.steps(before % 2u);
        lasting.downUntil = lasting.l.now + 1500u;
        lasting.steps(8u);
        assert(lasting.drawMa() == 500u);               // the minute began with the end of the session, not with its start
        lasting.l.trying = false;
        lasting.steps(4u);
        assert(before < 40u || lasting.drawMa() == 2000u);   // it had shown it before the session: no new climb
        lasting.steps(60u);
        assert(lasting.drawMa() == 2000u && lasting.g.plain.less == 0u);
    }
    // The cable's other end moves to a computer in an attempt, only VBUS shows it: 0.5 A until somebody has looked what it is.
    PlainSim moved({ 5100, 100u, 0u });
    moved.kept = true;
    moved.steps(60u);
    moved.l.trying = true;
    moved.steps(2u);
    moved.downUntil = moved.l.now + 1500u;
    moved.steps(4u);
    for (unsigned i = 0u; i < 20u; ++i) { moved.step(); assert(moved.drawMa() == 500u); }
    moved.wall = false;
    moved.host = true;
    moved.l.trying = false;
    for (unsigned i = 0u; i < 20u; ++i) { moved.step(); assert(moved.drawMa() == 500u); }
    // A charger that bears less than the last one, or than before, falls once in an attempt and once after it. Then it is known.
    PlainSim tired({ 5100, 100u, 0u });
    tired.kept = true;
    tired.steps(60u);
    tired.l.trying = true;
    tired.w.fallsMa = 1500u;
    tired.steps(60u);
    assert(tired.falls == 1u && tired.g.plain.less == 0u);
    tired.l.trying = false;
    tired.steps(200u);
    assert(tired.drawMa() == 1200u && tired.falls <= 4u);
    // It falls right after it was back at its old current, and the contact is not seen: learned as after a step up.
    PlainSim old({ 5100, 100u, 0u });
    old.steps(60u);
    old.l.session = true;
    old.steps(3u);
    old.l.session = false;
    old.w.fallsMa = 1800u;
    while (old.falls == 0u) old.step();
    assert(old.g.plain.less == 1u);
    // Attempts without an end, or one that hangs: after a minute they do not count any more.
    PlainSim endless({ 5100, 100u, 0u });
    endless.l.trying = true;
    endless.steps(100u);
    assert(endless.drawMa() == 500u);
    for (unsigned i = 0u; i < 200u; ++i) { endless.l.trying = i % 8u != 0u; endless.step(); }
    assert(endless.drawMa() == 2000u);
    endless.in = false;                             // the next plug: its own minute, and from the beginning
    endless.steps(3u);
    endless.in = true;
    endless.l.trying = true;
    endless.steps(60u);
    assert(endless.drawMa() == 500u);
    // Too much for the charger, in an attempt that does not end: it still finds what the charger bears.
    PlainSim both({ 5100, 100u, 1500u });
    both.kept = true;
    both.l.trying = true;
    both.steps(600u);
    assert(both.drawMa() == 1200u && both.falls <= 2u);
    // A computer's port that is hot: its own half ampere, not more because it is hot.
    PlainSim port({ 5100, 100u, 0u });
    port.wall = false;
    port.host = true;
    port.steps(10u);
    port.p.innerOver = true;
    port.steps(10u);
    assert(port.drawMa() == 500u);
    port.p.innerOver = false;
    port.steps(10u);
    assert(port.drawMa() == 500u);
    // A step counts only with a VBUS from after it: 200 ms, however often somebody looks.
    PlainSim quick({ 5100, 100u, 0u });
    quick.everyMs = quick.readMs = 50u;
    quick.steps(16u);
    assert(quick.drawMa() <= 1500u);
    quick.steps(60u);
    assert(quick.drawMa() == 2000u);
    // Off on request, and VBUS is away for a moment: the firmware has forgotten it, and is told again.
    PlainSim off({ 5100, 100u, 0u });
    off.kept = true;
    off.steps(60u);
    off.l.userOff = true;
    off.steps(4u);
    assert(off.fwUa == 0);
    off.downUntil = off.l.now + 1500u;
    off.steps(10u);
    assert(off.fwUa == 0);
    // PD: what was agreed there counts.
    PlainSim pd({ 9000, 100u, 0u });
    pd.l.pd = true;
    pd.steps(20u);
    assert(pd.fwUa == -1);
    // The socket is hot: its limit is the lower one.
    PlainSim hot({ 5100, 100u, 0u });
    hot.steps(60u);
    hot.p.tripped = true;
    hot.steps(4u);
    assert(hot.fwUa == 0);
    hot.p.tripped = false;
    hot.steps(60u);
    assert(hot.drawMa() == 2000u);
}

} // namespace

int main() {
    testWarmWithoutFastCharging();
    testOlderBattery();
    testFull();
    testFullWithoutReadings();
    testRulesOff();
    testRulesOffSaysNothingNew();
    testLessIsNotForWarm();
    testNoEndBeforeATemperature();
    testLimitsCountOnlyWhenConfirmed();
    testRefused();
    testChargeLimitHolds();
    testInputDuringSession();
    testPlugChange();
    testPlainCharger();
    testAfterACrash();
    testGiveBack();
    testBlind();
    testQuiet();
    testNoTemperature();
    testCurrentComesBack();
    testPowerOff();
    printf("charge_guard_host_test: ALL PASSED\n");
    return 0;
}
