// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fingers on the glass while the touch panel's baseline is measured (Opd2515TouchBase.h). A panel and the touch thread's loop are played here; the
// baseline, the common mode and the contact finder are the driver's own headers. What is expected comes from the played panel: what it reads
// untouched, and where its fingers are.
//
// Built with -DAS_BEFORE the 16 frames are averaged whatever lies on the glass, as before that file existed; the test has to fail then.
#include "../board/opd2515/package/Opd2515TouchBase.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <memory>
#include <vector>

using namespace opd2515_touch;

namespace {

constexpr uint32_t R = 32u, C = 48u, N = R * C;
int gBad = 0, gChecks = 0;
const char *gCase = "";
void check(bool ok, const char *what, double a = 0, double b = 0) {
    ++gChecks;
    if (ok) return;
    if (++gBad <= 40) printf("FAIL: %s: %s (%.0f, %.0f)\n", gCase, what, a, b);
}

struct Finger { double r, c; uint32_t from, to; int32_t high; uint32_t slow = 0u; };     // slow: ms until it presses fully

struct Flat { int32_t r0, r1, c0, c1; uint32_t from, to; int32_t high; };       // something big and flat: rows r0..r1, columns c0..c1

struct Panel {
    std::vector<Finger> fingers;
    std::vector<Flat> flats;
    int32_t bell = 0;           // noise as a bad charger makes it: normally distributed, this is its standard deviation
    int32_t noise = 10, drift = 0, stripe = 0;     // stripe: every second row reads so much more
    int32_t sign = -1;          // a finger lowers the values, as on this panel
    uint32_t seed = 1u;
    int32_t untouched(uint32_t i) const {
        const int32_t r = static_cast<int32_t>(i / C), c = static_cast<int32_t>(i % C);
        return 10000 + r * 7 - c * 5 + static_cast<int32_t>(i * 2654435761u >> 25) + (r + c < 40 ? drift : 0);
    }
    void picture(uint32_t ms, int32_t *v) {
        for (uint32_t i = 0u; i < N; ++i) {
            seed = seed * 1664525u + 1013904223u;
            v[i] = untouched(i) + (i / C % 2u == 0u ? stripe : 0) + static_cast<int32_t>((seed >> 16) % static_cast<uint32_t>(2 * noise + 1)) - noise;
        }
        for (uint32_t i = 0u; bell != 0 && i < N; ++i) {
            int32_t sum = 0;
            for (int k = 0; k < 12; ++k) { seed = seed * 1664525u + 1013904223u; sum += static_cast<int32_t>(seed >> 20); }      // 0..4095 each
            v[i] += (sum - 12 * 2048) * bell / 4096;
        }
        for (const Flat &f : flats) {
            if (ms < f.from || ms >= f.to) continue;
            for (int32_t r = f.r0; r <= f.r1; ++r) for (int32_t c = f.c0; c <= f.c1; ++c) v[r * static_cast<int32_t>(C) + c] += sign * f.high;
        }
        for (const Finger &f : fingers) {
            if (ms < f.from || ms >= f.to) continue;
            const double high = f.slow == 0u ? f.high : f.high * std::min(1.0, static_cast<double>(ms - f.from) / f.slow);
            for (int32_t r = std::max(0, static_cast<int32_t>(f.r) - 4); r <= std::min(static_cast<int32_t>(R) - 1, static_cast<int32_t>(f.r) + 4); ++r) {
                for (int32_t c = std::max(0, static_cast<int32_t>(f.c) - 4); c <= std::min(static_cast<int32_t>(C) - 1, static_cast<int32_t>(f.c) + 4); ++c) {
                    v[r * static_cast<int32_t>(C) + c] += sign * static_cast<int32_t>(lround(high * exp(-((r - f.r) * (r - f.r) + (c - f.c) * (c - f.c)) / 2.2)));
                }
            }
        }
    }
};

// The touch thread as in Opd2515TouchProbe.cpp
struct Tablet {
    Panel panel;
    HbpEngineState st;
    HbpFrameOutput out;
    PanelBaseline<N> base;
#ifdef AS_BEFORE
    uint32_t taken = 0u;
#endif
    int32_t work[N];
    uint8_t cells[2u * N];
    uint32_t ms = 500000u, contacts = 0u;
    bool pen = false, told = true;      // told: the driver knows which way a finger reads

    Tablet() { initHbpEngine(st); }
    void again() {              // a reset of the controller, the first picture on the screen, `touch cal`
        base.measure();
        resetHbpTracks(st);
#ifdef AS_BEFORE
        taken = 0u;
#endif
    }
    void step() {
        ms += 8u;
        panel.picture(ms, work);
        for (uint32_t i = 0u; i < N; ++i) {
            cells[2u * i] = static_cast<uint8_t>(work[i]);
            cells[2u * i + 1u] = static_cast<uint8_t>(work[i] >> 8);
        }
        if (!base.ready) {
            ms += 8u;
            contacts = 0u;
#ifdef AS_BEFORE
            if (++taken <= 40u) return;
            for (uint32_t i = 0u; i < N; ++i) base.fp[i] += cells[2u * i] | cells[2u * i + 1u] << 8;
            if (taken < 56u) return;
            for (int32_t &v : base.fp) v = v / 16 * 16;
            base.ready = true;
#else
            (void)base.frame(cells, told ? panel.sign : 0, st, work, R, C, ms);
#endif
            return;
        }
        for (uint32_t i = 0u; i < N; ++i) work[i] = (cells[2u * i] | cells[2u * i + 1u] << 8) - (base.fp[i] >> 4);
        hbpApplyMaskedCmr(st, work, R, C);
        int32_t mine = 0, other = 0;
        for (int32_t &d : work) {
            d *= panel.sign;
            mine = std::max(mine, d);
            other = std::max(other, -d);
        }
#ifndef AS_BEFORE
        base.follow(cells, told ? panel.sign : 0, contacts != 0u, pen, mine, other, st, R, C, ms);
#else
        const int32_t half = st.cfg.thresh / 2;
        for (uint32_t i = 0u; mine < half && other < half && i < N; ++i) base.fp[i] += (((cells[2u * i] | cells[2u * i + 1u] << 8) << 4) - base.fp[i]) >> 6;
#endif
        processHbpFrame(st, work, R, C, ms, out);
        contacts = out.count;
    }
    void until(uint32_t t) { while (static_cast<int32_t>(t - ms) > 0) step(); }
    void run(uint32_t d) { until(ms + d); }
    void touch(double r, double c, uint32_t d, int32_t strength = 255) { panel.fingers.push_back({r, c, ms, ms + d, strength}); }
    uint32_t lostIn(uint32_t d) {       // frames without exactly one contact
        uint32_t n = 0u;
        for (const uint32_t end = ms + d; ms < end;) { step(); n += contacts == 1u ? 0u : 1u; }
        return n;
    }
    int32_t off() const {       // the cell that is furthest from what the panel really reads
        int32_t most = 0;
        for (uint32_t i = 0u; i < N; ++i) most = std::max(most, abs((base.fp[i] >> 4) - panel.untouched(i)));
        return most;
    }
    void expectClean(const char *what) {        // nobody touches: no contact, and every cell is near what the panel really reads
        panel.fingers.clear();
        panel.flats.clear();
        run(150u);
        uint32_t ghosts = 0u;
        for (int i = 0; i < 30; ++i) { step(); ghosts += contacts; }
        check(ghosts == 0u, what, ghosts);
        check(base.ready, "touch is there");
        check(off() < 60, "the baseline is the untouched panel", 0, off());
    }
    void expectFinger(double r, double c, const char *what) {       // one contact, where the finger is
        touch(r, c, 150u);
        run(80u);
        check(contacts == 1u, what, 1, contacts);
        if (contacts == 1u) check(fabs(out.rawRs[0] - r) <= 1 && fabs(out.rawCs[0] - c) <= 1, "where the finger is", r, out.rawRs[0]);
        run(200u);
    }
};
using Tab = std::unique_ptr<Tablet>;

// A finger at any moment of the measuring, after a start and after a reset; then the same spot has to work, and the slow adaptation everywhere
void testAnyMoment() {
    for (const bool again : {false, true}) {
        gCase = again ? "a reset" : "a start";
        for (uint32_t at : {0u, 300u, 560u, 630u, 700u, 770u, 840u, 910u}) for (uint32_t d : {60u, 130u, 260u, 2500u}) {
            Tab t(new Tablet);
            if (again) { t->run(1500u); t->again(); }
            const uint32_t t0 = t->ms;
            t->panel.fingers.push_back({10, 20, t0 + at, t0 + at + d, 255});
            t->until(t0 + 2000u);
            check(t->base.ready, "touch is there after a while", at, d);
            t->until(t0 + at + d + 1300u);
            t->expectClean("after the finger has gone");
            t->expectFinger(10, 20, "a finger at the same spot");
            t->panel.drift = 50;            // the panel gets warm
            t->run(4000u);
            check(t->off() < 20, "the slow adaptation runs", 0, t->off());
        }
    }
}

// Frame by frame, and without a spot that has to be taken over later
void testAmongThemselves() {
    gCase = "among themselves";
    const auto play = [](int32_t sign, uint32_t from, uint32_t to, uint32_t &frames) {
        Tab t(new Tablet);
        t->panel.sign = sign;
        for (frames = 1u; frames < 400u; ++frames) {
            if (frames == from) t->panel.fingers.push_back({10, 20, 0u, ~0u, 255});
            if (frames == to) t->panel.fingers.clear();
            t->step();
            if (t->base.ready) break;
        }
        return t;
    };
    uint32_t frames = 0u;
    for (int32_t sign : {-1, 1}) {
        check(play(sign, 999u, 999u, frames)->off() < 20 && frames == 56u, "nobody: 56 frames", 56, frames);
        // One that comes with the very first frames that count is in all of them: nothing tells, until it leaves.
        for (uint32_t from = 40u; from <= 44u; ++from) {
            Tab t = play(sign, from, 999u, frames);
            t->run(1000u);
            t->panel.fingers.clear();
            t->run(2400u);
            t->expectClean("one that came at the very start has left");
        }
        for (uint32_t from = 45u; from <= 53u; ++from) {
            Tab t = play(sign, from, 999u, frames);
            check(frames <= from + 7u, "one that comes and stays: ready at once", from, frames);
            check(t->off() < 60, "with what was there before it", from, t->off());
            t->run(60u);
            check(t->contacts == 1u, "and it is a contact", 1, t->contacts);
        }
        for (uint32_t to = 42u; to <= 55u; ++to) {
            Tab t = play(sign, 1u, to, frames);
            check(t->off() < 60, "one that leaves: measured again", to, t->off());
            t->run(1500u);
            check(t->base.healed == 0u, "nothing to be taken over", to, t->base.healed);
        }
        for (uint32_t from = 45u; from <= 53u; ++from) {
            Tab t = play(sign, from, from + 8u, frames);
            check(t->off() < 60, "a tap", from, t->off());
        }
    }
    // one that presses slowly: each four frames differ little from the four before, but not from the first four
    Tab t(new Tablet);
    t->run(41u * 16u);
    t->panel.fingers.push_back({10, 20, t->ms, ~0u, 255, 300u});
    while (!t->base.ready) t->step();
    check(t->off() < 60, "a slow one", 0, t->off());
}

// Rows and columns that read differently as a whole are no finger, also while the common mode is switched off (`touch cmr 0`)
void testStripes() {
    gCase = "stripes";
    for (uint32_t mode : {0u, 1u, 2u}) {
        Tab t(new Tablet);
        t->st.cfg.cmrMode = mode;
        t->run(44u * 16u);
        t->panel.stripe = 100;
        while (!t->base.ready) t->step();
        check(t->base.left == 0u && t->base.came == 0u, "no finger", t->base.left, t->base.came);
        check(t->st.cfg.cmrMode == mode, "the setting stays", mode, t->st.cfg.cmrMode);
    }
}

// The spot has to read wrong for a second without a break, counted anew after each measuring
void testOneSecond() {
    gCase = "one second";
    Tab t(new Tablet);
    t->run(1500u);
    for (int i = 0; i < 4; ++i) { t->touch(10, 20, 600u, -200); t->run(700u); }
    check(t->base.healed == 0u, "four times 0.6 s is not enough", 0, t->base.healed);
    t->touch(10, 20, 1500u, -200);
    t->run(1500u);
    check(t->base.healed == 1u, "1.5 s is", 1, t->base.healed);
    t->panel.fingers.clear();

    std::unique_ptr<PanelBaseline<N>> b(new PanelBaseline<N>);
    uint32_t now = 0u;
    const auto measured = [&](uint32_t at) {
        b->measure();
        now = at;
        for (uint32_t i = 0u; i < 56u; ++i) check(b->frame(t->cells, -1, t->st, t->work, R, C, at) == (i == 55u), "56 frames", i);
    };
    // How long it reads wrong until it is taken over, looked at every 10 ms; 0: not within `most`
    const auto takes = [&](uint32_t most, int32_t sign = -1) {
        const uint32_t was = b->healed, from = now;
        for (; now - from <= most; now += 10u) { b->follow(t->cells, sign, false, false, 0, 100, t->st, R, C, now); if (b->healed != was) return now - from; }
        return 0u;
    };
    measured(5000u);
    check(takes(3000u) == 1000u, "after a second");
    measured(9000u);
    check(takes(3000u) == 1000u, "a new second after the next measuring");
    measured(20000u);
    check(takes(3000u, 0) == 0u, "not while it is not known which way a finger reads");
    measured(30000u);
    now += 118500u;
    check(takes(3000u) == 1000u, "just before two minutes");
    measured(200000u);
    now += 119500u;
    check(takes(3000u) == 0u, "not after two minutes");
    now = 200000u;
    check(takes(3000u) == 0u, "nor when the clock has gone round");
    // something on the finger's side, or a contact that is only just one, holds it up
    measured(400000u);
    for (const bool contact : {false, true}) {
        const uint32_t was = b->healed;
        for (const uint32_t from = now; now - from < 3000u; now += 10u) b->follow(t->cells, -1, contact, false, contact ? 0 : 60, 100, t->st, R, C, now);
        check(b->healed == was, "not while something is there", contact);
        check(takes(3000u) == 1000u, "and then a whole second");
        measured(now + 5000u);
    }
    // no frames for a while: what the one before it said does not count
    measured(500000u);
    b->follow(t->cells, -1, false, false, 0, 100, t->st, R, C, now);
    now += 20000u;
    check(takes(3000u) == 1000u, "a second of frames");
}

// How fast the baseline follows
void testFollow() {
    gCase = "follow";
    Tab t(new Tablet);
    std::unique_ptr<PanelBaseline<N>> b(new PanelBaseline<N>);
    std::vector<uint8_t> v(2u * N, 0u);
    for (uint32_t i = 0u; i < N; ++i) v[2u * i + 1u] = 4u;      // 1024 counts
    b->follow(v.data(), -1, false, false, 0, 0, t->st, R, C, 1000u);
    check(b->fp[0] == 256 && b->fp[N - 1u] == 256, "a 64th of the way", 256, b->fp[0]);
    for (const int32_t side : {0, 1}) b->follow(v.data(), -1, true, false, side ? 60 : 0, side ? 0 : 60, t->st, R, C, 1010u);
    check(b->fp[0] == 256, "not while something stands there", 256, b->fp[0]);
}

// Somebody drums on the glass all the time: touch has to come nevertheless, and what is wrong is put right afterwards
void testDrumming() {
    gCase = "drumming";
    Tab t(new Tablet);
    const uint32_t t0 = t->ms;
    for (uint32_t k = 0u; k < 60u; ++k) t->panel.fingers.push_back({4.0 + 6.0 * (k % 4u), 6.0 + 8.0 * (k % 5u), t0 + k * 110u, t0 + k * 110u + 70u, 255});
    t->until(t0 + 3000u);
    check(t->base.ready, "touch is there within three seconds");
    t->until(t0 + 60u * 110u + 1500u);
    t->expectClean("afterwards");
}

// Text on the screen while the system starts: far more noise than a finger. It must not keep the touch away, nor cost the mean of 16 frames.
void testNoise() {
    gCase = "noise";
    for (uint32_t seed = 1u; seed <= 5u; ++seed) {
        Tab t(new Tablet);
        t->panel.seed = seed;
        t->panel.noise = 300;
        const uint32_t t0 = t->ms;
        while (!t->base.ready && t->ms < t0 + 9000u) t->step();
        check(t->ms < t0 + 3000u, "ready soon", 3000, t->ms - t0);
        check(t->off() < 260, "the mean of 16", 260, t->off());
    }
}

// The thumb leaves, and before its spot is taken over another finger lies somewhere else for longer. It must not become part of the baseline.
void testNextFinger() {
    gCase = "another finger before the spot is right";
    Tab t(new Tablet);
    t->panel.fingers.push_back({10, 20, t->ms, t->ms + 2000u, 255});
    t->run(2300u);
    t->touch(24, 40, 4000u);
    t->run(100u);
    const uint32_t lost = t->lostIn(3700u);
    check(lost == 0u, "is a contact all the time", 0, lost);
    t->run(1500u);
    t->expectClean("after both");
    t->expectFinger(24, 40, "where the second was");
    t->expectFinger(10, 20, "where the thumb was");
    for (uint32_t later : {1050u, 1150u, 1300u, 1500u}) {       // and one that comes while the spot is being taken over
        Tab u(new Tablet);
        u->panel.fingers.push_back({10, 20, u->ms, u->ms + 2000u, 255});
        u->run(2000u + later);
        u->touch(24, 40, 3000u);
        u->run(100u);
        const uint32_t gone = u->lostIn(2700u);
        check(gone == 0u, "is a contact all the time, too", later, gone);
        u->run(1500u);
        u->expectClean("after both, too");
    }
}

// With the pen near the glass nothing is taken over; after it has gone, it is
void testPen() {
    gCase = "pen";
    Tab t(new Tablet);
    t->panel.fingers.push_back({10, 20, t->ms, t->ms + 1500u, 255});
    t->run(1600u);
    t->pen = true;
    t->run(3000u);
    check(t->base.healed == 0u, "waits for the pen", 0, t->base.healed);
    t->pen = false;
    t->run(1500u);
    t->expectClean("after the pen");
    t->touch(20, 30, 3000u, -180);      // a drop, taken over; the pen comes, the drop is wiped off
    t->run(2900u);
    t->pen = true;
    t->run(4000u);
    check(t->base.healed == 2u && t->base.back == 0u, "waits for the pen, too", t->base.healed, t->base.back);
    t->pen = false;
    t->run(2400u);
    t->expectClean("after the pen, too");
}

// Water makes a spot read the other way round too. Later than two minutes after the measuring it is not taken for a finger that has left.
void testWater() {
    gCase = "water";
    Tab t(new Tablet);
    t->run(1500u);
    t->ms += PanelBaseline<N>::kDoubtMs;
    t->panel.fingers.push_back({15, 25, t->ms, t->ms + 5000u, -200});
    t->run(5500u);
    check(t->base.healed == 0u, "is left alone", 0, t->base.healed);
    t->expectClean("wiped off");
}

// Within the two minutes a drop is taken over too. Wiped off, it must not leave a finger that is none, whatever came before it.
void testWaterSoon() {
    gCase = "water soon";
    const auto drop = [](Tablet &t, double r, double c, uint32_t d, int32_t high) { t.touch(r, c, d, -high); t.run(d); };
    for (int32_t sign : {-1, 1}) for (int32_t high : {70, 90, 130, 200, 255}) for (uint32_t d : {1100u, 1400u, 5000u}) {
        Tab t(new Tablet);
        t->panel.sign = sign;
        t->run(30000u);
        drop(*t, 15, 25, d, high);
        t->run(2400u);
        t->expectClean("wiped off");
        t->expectFinger(15, 25, "a finger where the drop was");
        t->panel.drift = 50;
        t->run(4000u);
        check(t->off() < 20, "the slow adaptation runs", high, t->off());
        drop(*t, 15, 25, d, high);      // another drop, at the same spot
        t->run(2400u);
        t->expectClean("the second one wiped off");
    }
    {   // wiped off while it is being taken over, and the next one is there at once: that one has to wait for its own second
        Tab t(new Tablet);
        t->run(20000u);
        t->touch(15, 25, 1150u, -200);
        t->run(1150u + 2300u);
        check(t->base.back == 1u, "taken back", 1, t->base.back);
        t->touch(24, 10, 600u, -200);
        t->run(600u);
        check(t->base.healed == 1u, "no second one", 1, t->base.healed);
        t->expectClean("both short");
    }
    {   // the panel gets warm under the drop, which stays for ten minutes
        Tab t(new Tablet);
        t->run(20000u);
        t->touch(15, 25, 40000u, -180);
        t->run(5000u);
        for (int32_t k = 1; k <= 30; ++k) { t->panel.drift = 3 * k; t->run(1000u); }
        t->run(5000u);
        t->ms += 600000u;
        t->run(2400u);
        t->expectClean("wiped off a warm panel");
    }
    for (const bool first : {true, false}) {       // two drops, one after the other, wiped off in either order; and a finger that was measured before them
        Tab t(new Tablet);
        t->panel.fingers.push_back({26, 8, t->ms, t->ms + 2500u, 255});
        t->run(6000u);
        t->panel.fingers.clear();
        const uint32_t t0 = t->ms;
        t->panel.fingers.push_back({8, 12, t0, t0 + (first ? 12000u : 17000u), -150});
        t->panel.fingers.push_back({20, 36, t0 + 5000u, t0 + (first ? 17000u : 12000u), -150});
        t->run(4000u);
        t->run(6000u);
        check(t->contacts == 0u && t->base.healed == 3u, "both are taken over", 3, t->base.healed);
        t->run(4900u);
        check(t->contacts == 0u, "one is wiped off", 0, t->contacts);
        t->run(5000u);
        t->expectClean("both are wiped off");
        t->expectFinger(26, 8, "where the finger was");
    }
}

// A thing over more than half of the rows: the common mode makes it nothing, and what it leaves free reads the wrong way round
void testFlat() {
    gCase = "flat";
    for (int32_t r1 : {20, 24, 28}) for (const bool before : {false, true}) {
        Tab t(new Tablet);
        t->run(5000u);
        if (before) {           // what was known of an earlier spot goes with the next measuring
            t->touch(15, 25, 2000u, -200);
            t->run(2000u);
            t->panel.fingers.clear();
            t->again();
            t->run(1500u);
        }
        t->panel.flats.push_back({0, r1, 10, 27, t->ms, t->ms + 4000u, 200});
        t->run(4000u + 2400u);
        t->expectClean("after it has gone");
        t->expectFinger(21, 14, "where it lay");
        t->expectFinger(28, 36, "beside it");
    }
}

// The finger that was measured comes back, almost to its old place, and lies still there: it is a contact all the time
void testComesBack() {
    gCase = "comes back";
    for (double by : {0.5, 1.0, 2.0}) for (int32_t high : {200, 255}) {
        Tab t(new Tablet);
        t->panel.fingers.push_back({10, 20, t->ms, t->ms + 2000u, 255});
        t->run(5000u);
        t->touch(10, 20 + by, 6000u, high);
        t->run(100u);
        const uint32_t lost = t->lostIn(5700u);
        check(lost == 0u, "is a contact all the time", by, lost);
        t->run(300u);
        t->expectClean("afterwards");
    }
    {   // To the very same place, for less than two seconds: still one all the time. Also again and again, and when it moves away in between.
        Tab t(new Tablet);
        t->panel.fingers.push_back({10, 20, t->ms, t->ms + 2000u, 255});
        t->run(5000u);
        for (uint32_t d : {1900u, 700u, 700u, 700u, 700u, 700u, 700u}) {
            t->touch(10, 20, d);
            t->run(100u);
            const uint32_t lost = t->lostIn(d - 120u);
            check(lost == 0u, "a short one is a contact all the time", d, lost);
            t->run(200u);
        }
        t->touch(10, 20, 1201u);        // without a frame between them
        t->run(1200u);
        t->touch(10, 21, 401u);
        t->run(400u);
        t->touch(10, 20, 1500u);
        const uint32_t lost = t->lostIn(1480u);
        check(lost == 0u, "one that moved", 0, lost);
        t->run(300u);
        t->expectClean("after the short ones");
    }
    // To the very same place: it may be lost, but never for longer than it lies there
    Tab t(new Tablet);
    t->panel.fingers.push_back({10, 20, t->ms, t->ms + 2000u, 255});
    t->run(5000u);
    for (int i = 0; i < 3; ++i) { t->touch(10, 20, 6000u); t->run(9000u); t->expectFinger(10, 20, "a short one is seen"); }
    t->ms += 130000u;       // and also later than two minutes
    for (int i = 0; i < 3; ++i) { t->touch(10, 20, 6000u); t->run(9000u); t->expectFinger(10, 20, "a short one is seen"); }
    t->expectClean("afterwards");
}

// A bad charger: with nobody there no finger comes, so the mean is that of 16 frames. And the numbers for the log are those of this measuring.
void testBell() {
    gCase = "bell";
    for (int32_t sign : {-1, 1}) for (int32_t bell : {8, 22, 25, 30}) for (uint32_t seed = 1u; seed <= 12u; ++seed) {
        Tab t(new Tablet);
        t->panel.sign = sign;
        t->panel.noise = 1;
        t->panel.bell = bell;
        t->panel.seed = seed * 7919u;
        while (!t->base.ready) t->step();
        check(t->base.came == 0u, "nobody came", bell, t->base.came);
        check(t->off() < bell * 5 / 4 + 4, "the mean of 16", bell, t->off());       // 5 of its standard deviations, a quarter of one frame's
    }
    Tab t(new Tablet);
    t->panel.fingers.push_back({10, 20, 0u, t->ms + 48u * 16u, 255});
    t->run(1500u);
    check(t->base.left == 1u, "one left", 1, t->base.left);
    t->again();
    t->run(1500u);
    check(t->base.left == 0u && t->base.came == 0u, "nobody the second time", t->base.left, t->base.came);
    // one comes, then the panel is measured with nobody there
    t->again();
    t->run(48u * 16u);
    t->touch(10, 20, 500u);
    t->run(1500u);
    check(t->base.came == 1u, "one came", 1, t->base.came);
    t->again();
    t->run(1500u);
    check(t->base.left == 0u && t->base.came == 0u, "nobody the third time", t->base.left, t->base.came);
    // six fingers leave during one measuring; the next one begins again for the first that leaves, all the same
    t->again();
    for (uint32_t k = 1u; k <= 6u; ++k) {
        t->panel.fingers.push_back({10, 20, 0u, ~0u, 255});
        for (uint32_t f = k == 1u ? 0u : 40u; f < 46u; ++f) t->step();      // no 40 frames to settle when it begins again
        t->panel.fingers.clear();
        for (uint32_t f = 0u; f < 10u && t->base.left < k; ++f) t->step();
        check(t->base.left == k, "each one that leaves", k, t->base.left);
    }
    t->again();
    t->panel.fingers.push_back({10, 20, 0u, t->ms + 48u * 16u, 255});
    while (!t->base.ready) t->step();
    check(t->base.left == 1u && t->off() < 60, "the next measuring has its own six", t->base.left, t->off());
}

// Which way a finger reads is not known yet: a bump may be one that comes or one that leaves. Then only a measuring without it counts.
void testNotTold() {
    gCase = "not told";
    for (int32_t sign : {-1, 1}) {
        Tab t(new Tablet);
        t->panel.sign = sign;
        t->told = false;
        t->panel.fingers.push_back({10, 20, 0u, t->ms + 48u * 16u, 255});
        while (!t->base.ready) t->step();
        check(t->base.left == 1u && t->base.came == 0u && t->off() < 60, "left out", sign, t->off());
    }
}

// What is measured may be off by less than the slow adaptation can bear, at every threshold.
void testLimit() {
    gCase = "limit";
    for (int32_t thresh = 60; thresh <= 400; ++thresh) check(bumpLimit(thresh) <= thresh / 2, "at most half the threshold", thresh / 2, bumpLimit(thresh));
    check(bumpLimit(defaultHbpConfig().thresh) == 60, "a quarter of a finger's 255");
}

}  // namespace

int main() {
    testLimit();
    testAnyMoment();
    testAmongThemselves();
    testStripes();
    testOneSecond();
    testFollow();
    testDrumming();
    testNoise();
    testNextFinger();
    testPen();
    testWater();
    testWaterSoon();
    testFlat();
    testComesBack();
    testBell();
    testNotTold();
    if (gBad != 0) { printf("FAIL: touch_base_host_test: %d of %d checks\n", gBad, gChecks); return 1; }
    printf("PASS: touch_base_host_test (%d checks: a finger at any moment of the measuring, taps, drumming, noise, a pen, water, a flat thing)\n", gChecks);
    return 0;
}
