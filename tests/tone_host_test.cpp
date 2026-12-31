// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of True Tone (board/opd2515/package/Opd2515Tone.h). Expected white points: what DisplayMate and AnandTech measured on Apple's first True Tone
// screen, the iPad Pro 9.7 of 2016 (displaymate.com/iPad_Pro9_ShootOut_1.htm, anandtech.com/show/10265). Visibility of the steps: in levels of an
// 8-bit screen, from the panel's own table of gains.
#include "../board/opd2515/package/Opd2515Tone.h"
#include "../board/opd2515/package/Opd2515OrientProto.h"
#include <math.h>
#include <stdio.h>

using namespace opd2515_tone;

static int gBad = 0, gChecks = 0;
#define CHECK(x, what) do { ++gChecks; if (!(x)) { ++gBad; printf("FAIL line %d: %s\n", __LINE__, what); } } while (0)

constexpr int32_t kRoom = 350000;   // 350 lux, an office
constexpr uint32_t kFull = 3515u, k40 = 1406u, k10 = 352u;   // the panel's drive level at 100, 40 and 10 %

static Tone switchedOn() { Tone t; t.set(true); return t; }
static uint32_t run(Tone &t) {      // to the end; the number of steps
    uint32_t n = 0u;
    while (t.moving() && n < 10000u) { ++n; t.step(); }
    return n;
}
static uint32_t settled(int32_t k) { Tone t = switchedOn(); t.reading(k, kRoom, k40); run(t); return t.kelvin(); }

static void testWhite() {
    const uint32_t lamp = settled(3000), led = settled(5000);
    CHECK(lamp >= 5388u - 30u && lamp <= 5500u + 30u, "3000 K lamps: between AnandTech's 5388 K and DisplayMate's 5500 K");
    CHECK(led >= 6404u - 60u && led <= 6404u + 60u, "5000 K light: AnandTech's 6404 K");
    CHECK(settled(6940) == 0u && settled(9000) == 0u && settled(12644) == 0u && settled(20000) == 0u, "daylight and shade: the panel as it is, never bluer");
    CHECK(settled(1800) >= 4850u, "a candle: not beyond the limit");
    uint32_t before = 0u;
    for (int32_t k = 1800; k <= 6900; k += 25) {
        const uint32_t w = settled(k) == 0u ? opd2515_colour::kNeutralK : settled(k);
        CHECK(w >= before && w >= 4850u && w <= opd2515_colour::kNeutralK && static_cast<int32_t>(w) >= k - 1, "warmer light, warmer white, and never warmer than the light");
        before = w;
    }
}

static void testReadings() {
    Tone t = switchedOn();
    t.reading(1799, kRoom, k40); t.reading(20001, kRoom, k40); t.reading(0, kRoom, k40); t.reading(-5, kRoom, k40);
    CHECK(t.range == 4u && t.used == 0u && !t.moving(), "wrong temperatures");
    t.reading(2800, 9000, 0u);
    CHECK(t.dark == 1u && !t.moving(), "9 lux: too dark");
    t.reading(2800, 0, 0u); t.reading(2800, -1, 0u);
    CHECK(t.dark == 3u, "no light");
    t.reading(2800, 129000 + 9000, kFull);
    CHECK(t.dark == 4u && !t.moving(), "a bright panel in a dark room");
    t.reading(2800, 129000 + 60000, kFull);
    CHECK(t.ownLight == 1u && !t.moving(), "more light from the panel than from the room");
    t.reading(2800, 129000 + 140000, kFull);
    CHECK(t.used == 1u && t.moving(), "more from the room");
    run(t);
    const uint32_t lamp = t.kelvin();
    // lights out: the white stays where it is
    t.reading(4000, 2000, k10);
    CHECK(!t.moving() && t.kelvin() == lamp, "dark: the last white stays");
    // small changes: nothing; 2800 K are 357 mired, 2900 K 345 (12.3), 2880 K 347 (9.9)
    t.reading(2880, kRoom, k40);
    CHECK(t.small == 1u && !t.moving(), "a small change is no change");
    t.reading(2900, kRoom, k40);
    CHECK(t.used == 2u && t.moving(), "a larger one is");
    run(t);
    // a reading that swings around one value moves nothing after the first
    const uint32_t still = t.kelvin(), used = t.used;
    for (int i = 0; i < 1000; ++i) { t.reading(2900 + (i % 5 - 2) * 20, kRoom, k40); CHECK(!t.moving() && t.kelvin() == still, "noise"); }
    CHECK(t.used == used, "noise is not used");
}

static void testSpeed() {
    using namespace opd2515_colour;
    Tone t = switchedOn();
    t.reading(6500, kRoom, k40);
    run(t);
    CHECK(!t.fast, "slow again once it has arrived");
    t.reading(3000, kRoom, k40);
    uint32_t n = 0u;
    double worst = 0;
    Gains g = fromKelvin(t.kelvin());
    while (t.moving()) {
        t.step();
        ++n;
        const Gains h = fromKelvin(t.kelvin());
        worst = fmax(worst, fmax(fabs(static_cast<double>(g.b) - h.b), fabs(static_cast<double>(g.g) - h.g)) * 255.0 / kOne);
        CHECK(h.b <= g.b && h.g <= g.g && h.r == kOne, "one direction only");
        g = h;
    }
    const double s = n * kStepMs / 1000.0;
    CHECK(s >= 10 && s <= 30, "daylight to lamps takes 10 to 30 s");
    CHECK(worst < 1.0, "no step as large as one level of 255");
    // lamps on and off again within a second: almost nothing is seen
    Tone u = switchedOn();
    u.reading(6500, kRoom, k40);
    run(u);
    const uint32_t before = u.shown;
    u.reading(2700, kRoom, k40);
    for (int i = 0; i < 4; ++i) u.step();
    u.reading(6500, kRoom, k40);
    CHECK(u.shown - before <= 200u, "a second of other light: at most 2 mired");
    run(u);
    CHECK(u.shown == before, "and back");
    // after a wake-up: a few seconds
    Tone w = switchedOn();
    w.reading(6500, kRoom, k40);
    run(w);
    w.woke();
    w.reading(3000, kRoom, k40);
    const double sw = run(w) * kStepMs / 1000.0;
    CHECK(sw >= 2 && sw <= 6, "after a wake-up 2 to 6 s");
}

static void testSwitch() {
    Tone t;
    t.reading(3000, kRoom, k40);
    CHECK(!t.moving() && t.kelvin() == 0u, "off: nothing happens");
    t.set(true);
    CHECK(t.moving(), "on: the last reading counts, a still light sends no other");
    run(t);
    CHECK(t.kelvin() != 0u, "warm");
    t.set(true);
    CHECK(!t.moving() && !t.fast, "on again: nothing");
    t.set(false);
    const uint32_t n = run(t);
    CHECK(t.kelvin() == 0u && t.shown == kNeutral && n > 4u, "off: back to exactly neutral, not at once");
    CHECK(!t.moving(), "and nothing more to do");
    // off in the middle of the way
    t.set(true);
    for (int i = 0; i < 3; ++i) t.step();
    t.set(false);
    run(t);
    CHECK(t.kelvin() == 0u, "off on the way");
    // the first reading after a wake-up counts also when it is close
    Tone w = switchedOn();
    w.reading(3000, kRoom, k40);
    run(w);
    w.woke();
    CHECK(!w.moving(), "a wake-up alone moves nothing");
    w.reading(3050, kRoom, k40);
    CHECK(w.used == 2u && w.small == 0u, "the first reading after a wake-up");
    run(w);
    w.woke();
    w.reading(3050, kRoom, k40);
    CHECK(!w.moving() && !w.fast, "the same light as before: a later change is slow again");
}

static void testLost() {
    Tone t = switchedOn();
    t.reading(3000, kRoom, k40);
    run(t);
    t.woke();
    t.lost();
    CHECK(t.moving(), "the sensor is gone: not warm for ever");
    const double s = run(t) * kStepMs / 1000.0;
    CHECK(t.kelvin() == 0u && s >= 10 && s <= 30, "slowly back to the panel's own white, also right after a wake-up");
    t.reading(4000, 9000, 0u);
    CHECK(!t.moving(), "there again, but too dark");
    t.reading(3000, kRoom, k40);
    CHECK(t.moving(), "there again: its reading counts");
    // gone for a moment, before the white has moved: the same light counts again, although nothing has changed
    run(t);
    t.lost();
    t.reading(3000, kRoom, k40);
    CHECK(!t.moving() && t.kelvin() != 0u, "back before anybody saw it");
    Tone u;
    u.lost();
    CHECK(!u.moving(), "off: nothing happens");
}

static void testTogether() {
    CHECK(whiteOf(0u, 0u) == 0u && whiteOf(4000u, 0u) == 4000u && whiteOf(0u, 5500u) == 5500u, "one of them");
    CHECK(whiteOf(4000u, 5500u) == 4000u && whiteOf(6000u, 5500u) == 5500u, "both: the warmer one, not the sum");
}

// Values of a real event of the sensor (also in orient_host_test): 350 lux, 4750 K.
static void testEvent() {
    using namespace opd2515_orient;
    static const float v[16] = {4750, 25298, 14179, 9036, 44976, 0, 0, 0, 0, 350, 0, 2, 0, 0, 8, 131072};
    SnsParsedMeas m = {};
    m.count = 16u;
    for (int i = 0; i < 16; ++i) m.milli[i] = static_cast<int32_t>(v[i] * 1000.0f);
    int32_t k = -1;
    CHECK(wiseRgbKelvin(m, &k) && k == 4750, "the temperature is the first value, in kelvin");
    m.count = 9u;
    k = -1;
    CHECK(!wiseRgbKelvin(m, &k) && k == -1, "a short event has none");
    m.count = 16u;
    m.milli[0] = 5300000;      // events in little light, with 0 to 2850 counts of red: always this number
    CHECK(!wiseRgbKelvin(m, &k) && k == -1, "the sensor's number for no colour");
    m.milli[0] = 5299999;
    CHECK(wiseRgbKelvin(m, &k) && k == 5299, "and the one beside it is a colour");
}

int main() {
    testWhite();
    testReadings();
    testSpeed();
    testSwitch();
    testLost();
    testTogether();
    testEvent();
    if (gBad != 0) { printf("FAIL: tone_host_test: %d of %d checks\n", gBad, gChecks); return 1; }
    printf("PASS: tone_host_test (%d checks: white points of the published measurements, readings that do not count, speed, switch, sensor gone, one white for both)\n", gChecks);
    return 0;
}
