// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraExposure.h: the automatic exposure against a model of a sensor whose rows are exposed one after the
// other, under daylight and under lamps. The expected values come from the light that is put in, never from the code under test.
// "--table" prints the numbers of the old and the new exposure side by side.
#include "../board/opd2515/package/Opd2515CameraAf.h"
#include "../board/opd2515/package/Opd2515CameraExposure.h"
#include "../board/opd2515/package/Opd2515CameraProto.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

using namespace opd2515_cam_ae;
namespace cam = opd2515_cam;

static int gFail = 0;
#define EXPECT_TRUE(x) do { \
    if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); ++gFail; } \
} while (0)
#define EXPECT_NEAR(a, b, d) do { \
    const double _a = static_cast<double>(a), _b = static_cast<double>(b); \
    if (!(std::fabs(_a - _b) <= (d))) { \
        std::fprintf(stderr, "FAIL %s:%d: %s = %g, not %g +- %g\n", __FILE__, __LINE__, #a, _a, _b, static_cast<double>(d)); ++gFail; \
    } \
} while (0)

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kW = 512u;            // enough columns for the zones; the rows are those of the real sensors
constexpr uint32_t kStride = kW / 4u * 5u;

// Bell curve, spread 1. Drawn once and then taken in another order each time: this test needs a billion of them.
static uint32_t gSeed = 11u;
static uint32_t draw() { return gSeed = gSeed * 1664525u + 1013904223u; }
static double noise() {
    static const std::vector<float> drawn = [] {
        std::vector<float> v(1u << 14);
        for (float &x : v) {
            double s = 0.0;
            for (int i = 0; i < 6; ++i) s += (draw() >> 8) / 16777216.0;
            x = static_cast<float>((s - 3.0) * 1.4142);
        }
        return v;
    }();
    return drawn[draw() >> 18];
}

struct Lamp {
    double perSecond = 0.0;   // flashes
    double depth = 0.0;       // 1: goes out completely between two flashes
};

// The sensor and the room. Brightness 1 with one line and gain 1 gives one step of the 10 bits.
struct Room {
    cam::CamId id = cam::kCamRear;
    uint32_t h = 1560u, black = 64u, linePs = 15625000u, vts = 2132u;
    double light = 0.05;
    Lamp lamp, second;
    double clock = 1.0;       // our idea of the time of a line is wrong by this factor
    int delay = 3;            // frames until a new exposure is there, as measured on both sensors
    double grain = 2.0;       // of the noise, in steps at gain 1
    double window = 0.0;      // the left part of the picture, so wide, has daylight and no lamp
    std::function<double(double, double, double)> scene = [](double, double, double) { return 1.0; };   // x, y 0..1, seconds

    double t = 0.0;
    std::vector<uint8_t> raw;
    std::vector<uint32_t> lines, gain, len;   // of the frames to come

    void ask(uint32_t l, uint32_t g, uint32_t v) {
        while (lines.size() <= static_cast<size_t>(delay)) { lines.push_back(l); gain.push_back(g); len.push_back(v); }
        for (size_t i = static_cast<size_t>(delay) - 1u; i < lines.size(); ++i) { lines[i] = l; gain[i] = g; len[i] = v; }
    }

    // Next frame, only the pixels measure() looks at.
    void next() {
        raw.resize(static_cast<size_t>(kStride) * h, 0u);
        const uint32_t l = lines[0], g = gain[0], v = len[0];
        for (size_t i = 0u; i + 1u < lines.size(); ++i) { lines[i] = lines[i + 1u]; gain[i] = gain[i + 1u]; len[i] = len[i + 1u]; }
        const double line = linePs * 1e-12 * clock, open = l * line, k = g / 1024.0;
        const uint32_t step = ((h + kMaxRows - 1u) / kMaxRows + 1u) & ~1u;
        for (uint32_t y = 0u; y < h; y += step) {
            const double end = t + y * line, mid = end - open / 2.0;
            double wave = 0.0;
            for (const Lamp &p : { lamp, second }) {
                if (p.depth <= 0.0) continue;
                const double a = kPi * p.perSecond * open;
                wave += p.depth * std::sin(a) / a * std::cos(2.0 * kPi * p.perSecond * mid);
            }
            for (uint32_t x = 0u; x < kW; x += 8u) {
                const uint32_t row = rowFor(y, x * kZonesX / kW, step, h);
                const double here = 1.0 + (x >= window * kW ? wave : 0.0);
                const double e = light * l * here * scene(static_cast<double>(x) / kW, static_cast<double>(row) / h, t);
                const double s = std::sqrt(e / 6.0 + grain * grain) * noise();     // shot noise: about 6 electrons a step
                const double q = std::min(1023.0, std::max(0.0, black + (e + s) * k + 0.5));
                const uint32_t p = static_cast<uint32_t>(q);
                uint8_t *b = raw.data() + static_cast<size_t>(row) * kStride + x / 4u * 5u;
                b[1] = static_cast<uint8_t>(p >> 2);
                b[4] = static_cast<uint8_t>((p & 3u) << 2);
            }
        }
        t += v * line;
    }
};

struct Trace { std::vector<double> mean, bands; };

// Bands: amplitude of the wave of the lamp in the rows of one frame, in 1/1000 of the mean. For an even scene.
static double bandsOf(const Stats &s, const Room &r) {
    double mean = 0.0, re = 0.0, im = 0.0;
    for (uint32_t i = 0u; i < s.rows; ++i) mean += s.row[i];
    mean /= s.rows;
    for (uint32_t i = 0u; i < s.rows; ++i) {
        const double a = 2.0 * kPi * r.lamp.perSecond * i * s.rowStep * r.linePs * 1e-12;
        re += (s.row[i] - mean) * std::cos(a);
        im += (s.row[i] - mean) * std::sin(a);
    }
    return mean > 0.0 ? 2.0 * std::sqrt(re * re + im * im) / s.rows / mean * 1000.0 : 0.0;
}

struct NewOne {
    Control c;
    uint8_t mains = 0u;
    Spot spot = {};
    Stats s;
    uint64_t seq = 0u;
    void start(Room &r, uint32_t lines, uint32_t gain, uint8_t hz = 50u) {
        const Sensor k = { r.linePs, r.vts };
        begin(&c, k, lines, gain, hz);
        r.ask(lines, gain, r.vts);
    }
    Step frame(Room &r, bool hold = false) {
        const Sensor k = { r.linePs, r.vts };
        r.next();
        measure(r.raw.data(), kW, r.h, kStride, r.black, &s);
        const Step a = onFrame(&c, mains, k, s, ++seq, hold, spot);
        if (a.write || a.writeVts) r.ask(a.ask.lines, a.ask.gain, a.vts);
        return a;
    }
};

// What the driver does without the setting: every 6th frame.
struct OldOne {
    uint32_t lines = 0u, gain = 0u, n = 0u;
    Stats s;
    void start(Room &r, uint32_t l, uint32_t g) { lines = l; gain = g; r.ask(l, g, r.vts); }
    void frame(Room &r) {
        r.next();
        measure(r.raw.data(), kW, r.h, kStride, r.black, &s);
        if (++n % 6u != 0u) return;
        const uint32_t mean8 = s.mean / 64u;
        if (cam::stepAutoExposureSmooth(&lines, &gain, r.vts, mean8, r.id == cam::kCamFront ? 500u : 640u)) r.ask(lines, gain, r.vts);
    }
};

// ---- Tests ----

static void testLogarithm() {
    for (uint32_t v = 1u; v < 4000000000u && v != 0u; v += v / 7u + 1u) {
        EXPECT_NEAR(log2Q8(v), std::log2(static_cast<double>(v)) * 256.0, 2.6);
        if (v > 3800000000u) break;
    }
    for (int32_t q = -12 * 256; q <= 12 * 256; q += 37) {
        const double want = 100000.0 * std::pow(2.0, q / 256.0);
        EXPECT_NEAR(scaleQ8(100000u, q) / want, 1.0, 0.0035 + 1.0 / want);
    }
    for (uint32_t i = 0u; i < 65536u; i += 111u) EXPECT_NEAR(sineQ14(i), 16384.0 * std::sin(i / 65536.0 * 2.0 * kPi), 22.0);
    EXPECT_TRUE(rootOf(0u) == 0u && rootOf(99u) == 9u && rootOf(100u) == 10u && rootOf(1000000000000ULL) == 1000000u);
}

static void testMeasure() {
    // One zone bright, the rest dark; black is taken off, and the numbers are in sixteenths of a step.
    std::vector<uint8_t> raw(static_cast<size_t>(kStride) * 1560u, 0u);
    auto put = [&](uint32_t x, uint32_t y, uint32_t v) {
        uint8_t *g = raw.data() + static_cast<size_t>(y) * kStride + x / 4u * 5u;
        g[x % 4u] = static_cast<uint8_t>(v >> 2);
        g[4] = static_cast<uint8_t>((g[4] & ~(3u << (2u * (x % 4u)))) | ((v & 3u) << (2u * (x % 4u))));
    };
    for (uint32_t y = 0u; y < 1560u; ++y) for (uint32_t x = 0u; x < kW; ++x) {
        const bool here = x / 32u == 5u && y / 130u == 7u;
        put(x, y, (x + y) % 2u == 0u ? 5u : (here ? 1023u : 64u + 101u));   // only the greens have a value
    }
    Stats s;
    measure(raw.data(), kW, 1560u, kStride, 64u, &s);
    EXPECT_TRUE(s.rows == 112u && s.rowStep == 14u);
    for (uint32_t y = 0u; y < kZonesY; ++y) for (uint32_t x = 0u; x < kZonesX; ++x) {
        EXPECT_TRUE(s.zone[y][x] == ((x == 5u && y == 7u) ? (1023u - 64u) * 16u : 101u * 16u));
    }
    // Fine stripes, 16 rows from one to the next, among groups of 14 rows: one row of each group would show them as wide ones that are
    // not there. The rows are spread over the group instead, so an even picture is left. Every row stays in its zone.
    for (uint32_t y = 0u; y < 1560u; ++y) for (uint32_t x = 0u; x < kW; ++x) put(x, y, y % 16u < 8u ? 64u + 300u : 64u + 100u);
    measure(raw.data(), kW, 1560u, kStride, 64u, &s);
    uint32_t low = 0xffffu, high = 0u;
    for (uint32_t i = 0u; i < s.rows; ++i) {
        if ((i * 14u + 13u) / 130u != i * 14u / 130u) continue;      // a group that ends with its zone has fewer rows
        low = std::min<uint32_t>(low, s.row[i]);
        high = std::max<uint32_t>(high, s.row[i]);
    }
    EXPECT_NEAR(s.mean / 16.0, 200.0, 4.0);
    EXPECT_TRUE(low > 150u * 16u && high < 250u * 16u);              // 100 and 300 with one row of each group
    for (uint32_t h : { 1560u, 1224u }) for (uint32_t zone = 0u; zone < kZonesX; ++zone) {
        const uint32_t step = ((h + kMaxRows - 1u) / kMaxRows + 1u) & ~1u;
        for (uint32_t y = 0u; y < h; y += step) {
            const uint32_t row = rowFor(y, zone, step, h);
            EXPECT_TRUE(row >= y && row < y + step && row < h && row % 2u == 0u && row * kZonesY / h == y * kZonesY / h);
        }
    }
    // Every zone of the weights counts, the middle most.
    EXPECT_TRUE(zoneWeight(7u, 5u) == 8u && zoneWeight(8u, 6u) == 8u && zoneWeight(0u, 0u) == 1u);
    for (uint32_t y = 0u; y < 12u; ++y) for (uint32_t x = 0u; x < 16u; ++x) {
        EXPECT_TRUE(zoneWeight(x, y) == zoneWeight(15u - x, 11u - y) && zoneWeight(x, y) >= 1u);
    }
    // Too small a picture: nothing, and no access outside.
    measure(raw.data(), 32u, 10u, 40u, 64u, &s);
    EXPECT_TRUE(s.rows == 0u && s.mean == 0u);
}

static void testSplit() {
    const Sensor rear = { 15625000u, 2132u }, front = { 20000000u, 1666u };
    // 1/100 s is 640 lines of 15.625 us and 500 lines of 20 us; 1/120 s is 533.3 and 416.7
    EXPECT_TRUE(flashLines(rear, 50u, 1u) == 640u && flashLines(rear, 50u, 3u) == 1920u);
    EXPECT_TRUE(flashLines(front, 50u, 3u) == 1500u && flashLines(rear, 60u, 1u) == 533u && flashLines(rear, 60u, 2u) == 1067u);
    EXPECT_TRUE(flashLines(front, 60u, 1u) == 417u);
    EXPECT_TRUE(mostFlashes(rear, 50u) == 3u && mostFlashes(front, 50u) == 3u);
    EXPECT_TRUE(mostFlashes(rear, 60u) == 4u && mostFlashes(front, 60u) == 4u);   // 1/30 s, 0.3 % short of it
    for (const Sensor &k : { rear, front }) for (uint32_t hz : { 50u, 60u }) {
        uint32_t flashes = 0u, changes = 0u, before = 0u;
        for (uint32_t w = 5000u; w < 200000000u; w += w / 97u + 1u) {
            const Ask a = split(k, hz, w, flashes, &flashes);
            EXPECT_TRUE(a.lines >= kMinLines && a.lines <= maxLines(k) && a.gain >= kOne && a.gain <= kGainMax);
            // At least 5 lines shorter than the frame, as the driver has always kept it.
            uint32_t old = k.vts, gain = 16u * 1024u;
            (void)cam::stepAutoExposure(&old, &gain, k.vts, 1u);
            EXPECT_TRUE(a.lines <= old);
            const double got = static_cast<double>(a.lines) * a.gain;
            if (w < mostExposure(k, hz)) EXPECT_NEAR(got / w, 1.0, 0.002);
            const double flash = 1e12 / (2.0 * hz) / k.linePs, n = a.lines / flash;
            if (w >= flash * kOne) EXPECT_NEAR(n, std::round(n), 0.015);
            if (flashes != before) { changes++; before = flashes; }
        }
        EXPECT_TRUE(changes == mostFlashes(k, hz));
        // Around a change of the time it stays as it is.
        const uint32_t edge = flashLines(k, hz, 2u) * kOne;
        (void)split(k, hz, edge * 5u / 4u, 1u, &flashes);
        EXPECT_TRUE(flashes == 2u);
        for (int i = 0; i < 50; ++i) { (void)split(k, hz, edge + (i % 2 ? edge / 50u : 0u), flashes, &flashes); EXPECT_TRUE(flashes == 2u); }
        (void)split(k, hz, edge - edge / 50u, flashes, &flashes);
        EXPECT_TRUE(flashes == 1u);
        for (int i = 0; i < 50; ++i) { (void)split(k, hz, edge + (i % 2 ? edge / 50u : 0u), flashes, &flashes); EXPECT_TRUE(flashes == 1u); }
    }
}

struct Settling { int frames; double over, jump, error; };

// The light changes at once by `factor`; how long until the picture is and stays within 10 % of its end, how far it passes it,
// and the largest change from one frame to the next that is not the light's own.
template <class Exposure> static Settling settle(Exposure &e, Room &r, double factor) {
    for (int i = 0; i < 90; ++i) e.frame(r);
    r.light *= factor;
    std::vector<double> m;
    for (int i = 0; i < 150; ++i) { e.frame(r); m.push_back(weightedMean(e.s)); }
    const double end = m.back();
    Settling s = { 0, 0.0, 0.0, end / kGoal - 1.0 };
    for (int i = 0; i < 150; ++i) {
        if (std::fabs(m[i] / end - 1.0) > 0.1) s.frames = i + 1;
        const double beyond = factor > 1.0 ? end / m[i] - 1.0 : m[i] / end - 1.0;
        if (i > 1) s.over = std::max(s.over, beyond);
        if (i > 1) s.jump = std::max(s.jump, std::fabs(std::log2(m[i] / m[i - 1])));
    }
    return s;
}

static void testSettles(bool table) {
    for (double factor : { 1.5, 4.0, 0.25, 12.0, 0.1 }) {
        Room a, b;
        a.light = b.light = 0.12;
        OldOne o;
        NewOne n;
        o.start(a, 1000u, 0x1000u);
        n.start(b, 1000u, 0x1000u);
        const Settling old = settle(o, a, factor), now = settle(n, b, factor);
        if (table) {
            std::printf("light x%-5g old: %3d frames, passes by %4.1f %%, jumps %.2f EV, ends %+5.1f %% | new: %3d frames, %4.1f %%, %.2f EV, %+5.1f %%\n",
                        factor, old.frames, old.over * 100.0, old.jump, old.error * 100.0,
                        now.frames, now.over * 100.0, now.jump, now.error * 100.0);
        }
        EXPECT_TRUE(now.frames <= 26);
        EXPECT_TRUE(now.over < 0.04);
        EXPECT_TRUE(now.jump < 0.62);
        EXPECT_NEAR(now.error, 0.0, 0.04);
    }
    // The start: right within 0.6 s, whatever the light. Nobody knows the old picture, so it goes at once.
    for (double light : { 0.002, 0.02, 0.3, 5.0, 60.0 }) {
        Room r;
        r.light = light;
        NewOne n;
        n.start(r, 1000u, 0x1000u);
        int last = 0;
        for (int i = 0; i < 60; ++i) {
            n.frame(r);
            const double want = std::min<double>(kGoal, light * 1920.0 * 16.0 * 16.0);   // in the dark all the sensor can do
            if (std::fabs(weightedMean(n.s) / want - 1.0) > 0.12) last = i + 1;
        }
        if (table) std::printf("start at light %-5g: right after %d frames\n", light, last);
        EXPECT_TRUE(last <= 18);
    }
}

// The model of the delay may be wrong by a frame either way: slower, but it must not swing.
static void testWrongDelay() {
    for (int delay : { 2, 4 }) for (double factor : { 4.0, 0.25 }) {
        Room r;
        r.light = 0.12;
        r.delay = delay;
        NewOne n;
        n.start(r, 1000u, 0x1000u);
        const Settling s = settle(n, r, factor);
        EXPECT_TRUE(s.frames <= 32);
        EXPECT_TRUE(s.over < 0.12);
        uint32_t writes = 0u;
        for (int i = 0; i < 60; ++i) writes += n.frame(r).write ? 1u : 0u;
        EXPECT_TRUE(writes == 0u);
    }
}

// Small changes of the scene and noise leave the exposure alone; a hand that passes by does not start a swing.
static void testStaysCalm() {
    Room r;
    r.light = 0.02;
    r.scene = [](double x, double y, double t) { return 1.0 + 0.05 * std::sin(6.0 * t) + (std::fabs(x - 0.1 - 0.05 * t) < 0.03 && y > 0.8 ? -0.8 : 0.0); };
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    for (int i = 0; i < 90; ++i) n.frame(r);
    uint32_t writes = 0u, restless = 0u;
    for (int i = 0; i < 300; ++i) { const Step a = n.frame(r); writes += a.write ? 1u : 0u; restless += n.c.steady ? 0u : 1u; }
    EXPECT_TRUE(writes == 0u);
    EXPECT_TRUE(restless == 0u);
    // While focus is searched nothing changes, even when the light does.
    r.light *= 3.0;
    for (int i = 0; i < 40; ++i) EXPECT_TRUE(!n.frame(r, true).write);
    for (int i = 0; i < 40; ++i) n.frame(r);
    EXPECT_NEAR(weightedMean(n.s) / static_cast<double>(kGoal), 1.0, 0.06);
}

// Frames that nobody looked at do not confuse it.
static void testMissedFrames() {
    Room r;
    r.light = 0.12;
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    for (int i = 0; i < 60; ++i) n.frame(r);
    r.light *= 3.0;
    for (int i = 0; i < 40; ++i) {
        n.frame(r);
        if (i % 3 == 0) { r.next(); ++n.seq; }
    }
    EXPECT_NEAR(weightedMean(n.s) / static_cast<double>(kGoal), 1.0, 0.06);
}

// Somebody taps on a dark place: that place comes near its goal, as far as its 75 % go.
static void testSpot() {
    Stats s = {};
    for (uint32_t y = 0u; y < kZonesY; ++y) for (uint32_t x = 0u; x < kZonesX; ++x) s.zone[y][x] = 100u;
    for (uint32_t y = 0u; y < 3u; ++y) for (uint32_t x = 12u; x < kZonesX; ++x) s.zone[y][x] = 1000u;
    const uint32_t all = weightedMean(s);
    EXPECT_TRUE(metered(s, { false, 90u, 10u }) == all);
    EXPECT_NEAR(metered(s, { true, 100u, 0u }), 750.0 + all / 4.0, 1.0);
    EXPECT_NEAR(metered(s, { true, 88u, 12u }), 750.0 + all / 4.0, 1.0);
    EXPECT_NEAR(metered(s, { true, 50u, 50u }), 75.0 + all / 4.0, 1.0);
    EXPECT_NEAR(metered(s, { true, 0u, 100u }), 75.0 + all / 4.0, 1.0);
    for (uint32_t p = 0u; p <= 255u; ++p) (void)metered(s, { true, p, 255u - p });   // never outside

    Room r;
    r.light = 0.05;
    r.scene = [](double x, double y, double) { return x < 0.3 && y > 0.7 ? 0.2 : 1.0; };
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    for (int i = 0; i < 60; ++i) n.frame(r);
    const double before = n.s.zone[10][1];
    n.spot = { true, 12u, 88u };
    int moved = 0;
    for (int i = 0; i < 60; ++i) moved = n.frame(r).write ? i + 1 : moved;
    EXPECT_TRUE(moved > 0 && moved <= 30);
    EXPECT_TRUE(n.s.zone[10][1] > 1.8 * before);
    EXPECT_NEAR(metered(n.s, n.spot) / static_cast<double>(kGoal), 1.0, 0.06);
    n.spot = {};
    for (int i = 0; i < 60; ++i) n.frame(r);
    EXPECT_NEAR(n.s.zone[10][1] / before, 1.0, 0.08);
}

struct Found { int frames; double bands; uint8_t hz; uint32_t changes; };

static Found under(Room r, uint8_t startHz, int frames, uint8_t fixed = 0u) {
    NewOne n;
    n.mains = fixed;
    n.start(r, 1000u, 0x1000u, startHz);
    Found f = { 0, 0.0, 0u, 0u };
    uint8_t hz = startHz;
    for (int i = 0; i < frames; ++i) {
        n.frame(r);
        if (n.c.hz != hz) { hz = n.c.hz; f.frames = i + 1; }
        if (i >= frames - 20) f.bands += bandsOf(n.s, r) / 20.0;
    }
    f.hz = n.c.hz;
    f.changes = n.c.changes;
    return f;
}

static double oldBands(Room r) {
    OldOne o;
    o.start(r, 1000u, 0x1000u);
    double b = 0.0;
    for (int i = 0; i < 200; ++i) { o.frame(r); if (i >= 150) b += bandsOf(o.s, r) / 50.0; }
    return b;
}

static void testLamps(bool table) {
    for (cam::CamId id : { cam::kCamRear, cam::kCamFront }) for (double flashes : { 100.0, 120.0 }) for (double light : { 0.35, 0.1, 0.01 }) {
        for (double depth : { 0.15, 0.9 }) {
            Room r;
            r.id = id;
            if (id == cam::kCamFront) { r.h = 1224u; r.black = 65u; r.linePs = 20000000u; r.vts = 1666u; }
            r.light = light * r.linePs / 15625000.0;
            r.lamp = { flashes, depth };
            const uint8_t right = flashes == 100.0 ? 50u : 60u, wrong = flashes == 100.0 ? 60u : 50u;
            const Found a = under(r, wrong, 200), b = under(r, right, 300);
            const double old = oldBands(r);
            if (table) {
                std::printf("%s, %3.0f flashes, %2.0f %% deep, light %-4g: bands old %5.1f, new %4.1f of 1000; with the wrong start found after %d frames\n",
                            id == cam::kCamRear ? "rear " : "front", flashes, depth * 100.0, light, old, b.bands, a.frames);
            }
            EXPECT_TRUE(b.hz == right && b.changes == 0u);
            EXPECT_TRUE(b.bands < 5.0);
            // Weak bands may stay: what is not worth 5 of 1000 is not looked for.
            const double left = depth * 1000.0 * (flashes == 100.0 ? 0.083 : 0.084);
            if (left > 8.0) {
                EXPECT_TRUE(a.hz == right && a.changes == 1u);
                EXPECT_TRUE(a.frames > 0 && a.frames <= 90);
            } else {
                EXPECT_TRUE(a.changes <= 1u);
            }
        }
    }
}

// Stripes in the scene that look like the bands of a lamp, a scene in motion, daylight, a clock that is a little wrong.
static void testNotLamps() {
    const double rows120 = 1.0 / 120.0 / 15.625e-6 / 1560.0, rows100 = 0.01 / 15.625e-6 / 1560.0;   // length of a wave, picture = 1
    struct Case { const char *name; std::function<double(double, double, double)> scene; };
    const Case cases[] = {
        { "stripes like 120", [=](double, double y, double) { return 1.0 + 0.3 * std::cos(2.0 * kPi * y / rows120); } },
        { "stripes like 100", [=](double, double y, double) { return 1.0 + 0.3 * std::cos(2.0 * kPi * y / rows100); } },
        { "blinds going up",  [=](double, double y, double t) { return 1.0 + 0.4 * std::cos(2.0 * kPi * (y / rows120 + 0.7 * t)); } },
        { "a shaking hand",   [=](double, double y, double t) { return 1.0 + 0.4 * std::cos(2.0 * kPi * (y / rows100 + 0.3 * std::sin(17.0 * t))); } },
        { "daylight",         [=](double, double, double) { return 1.0; } },
    };
    for (const Case &k : cases) for (uint8_t hz : { 50u, 60u }) {
        Room r;
        r.light = 0.1;
        r.scene = k.scene;
        const Found f = under(r, hz, 600);
        if (f.changes != 0u) std::fprintf(stderr, "%s: %u changes at a start with %u\n", k.name, f.changes, hz);
        EXPECT_TRUE(f.changes == 0u);
    }
    for (double clock : { 0.997, 1.003 }) for (double flashes : { 100.0, 120.0 }) {
        Room r;
        r.light = 0.1;
        r.clock = clock;
        r.lamp = { flashes, 0.6 };
        const Found f = under(r, flashes == 100.0 ? 60u : 50u, 300);
        EXPECT_TRUE(f.hz == (flashes == 100.0 ? 50u : 60u) && f.changes == 1u);
    }
    // A person's choice is not overruled.
    Room r;
    r.light = 0.1;
    r.lamp = { 100.0, 0.9 };
    const Found f = under(r, 50u, 200, 60u);
    EXPECT_TRUE(f.hz == 60u && f.bands > 20.0);
}

// ---- Lamps in rooms that are not an even wall ----
//
// The world may be looked at outside 0..1, so that the camera can move in it. Fixed numbers in place of a random generator.
static double chance(int a, int b) {
    uint32_t h = static_cast<uint32_t>(a) * 73856093u ^ static_cast<uint32_t>(b) * 19349663u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    return ((h ^ h >> 15) & 0xffffu) / 65536.0;
}
static double part(double v) { return v - std::floor(v); }

struct Place { const char *name; double (*look)(double x, double y); };
static const Place kPlaces[] = {
    { "gradient 1..0.4",     [](double, double y) { return std::min(1.2, std::max(0.3, 1.0 - 0.6 * y)); } },
    { "dark lower third",    [](double, double y) { return y > 0.66 ? 0.3 : 1.0; } },
    { "dark in the middle",  [](double x, double y) { return x > 0.3 && x < 0.7 && y > 0.35 ? 0.4 : 1.0; } },
    { "window, 3 bars",      [](double, double y) { return std::fabs(y - 0.2) < 0.04 || std::fabs(y - 0.5) < 0.04 || std::fabs(y - 0.8) < 0.04 ? 0.4 : 1.0; } },
    { "bookshelf, 4 boards", [](double x, double y) {
        const int book = static_cast<int>(std::floor(x * 40.0)), board = static_cast<int>(std::floor(y * 4.0));
        const double up = part(y * 4.0);
        return up < 0.12 ? 0.9 : (up < 0.2 + 0.4 * chance(book, board) ? 0.15 : 0.3 + 0.7 * chance(book, board + 50));
    } },
    { "blinds, 11 slats",    [](double, double y) { return part(y * 11.0) < 0.3 ? 0.4 : 1.0; } },
    { "stripes like 100",    [](double, double y) { return 1.0 + 0.3 * std::cos(2.0 * kPi * y * 1560.0 / 640.0); } },
    { "stripes like 120",    [](double, double y) { return 1.0 + 0.3 * std::cos(2.0 * kPi * y * 1560.0 * 120.0 / 64000.0); } },
};

enum Movement { kStill, kHeld, kWalker };
// In pictures: a hand sways slowly, shakes a few times a second and trembles at about 10 a second.
static double sway(double t, double p) {
    return 0.006 * std::sin(2.9 * t + p) + 0.004 * std::sin(6.7 * t + 2.0 * p) + 0.0015 * std::sin(17.0 * t + 3.0 * p) + 0.0008 * std::sin(27.0 * t + p) +
           0.0003 * std::sin(63.0 * t + 5.0 * p);
}

static std::function<double(double, double, double)> filmed(const Place &p, Movement m) {
    if (m == kStill) return [&p](double x, double y, double) { return p.look(x, y); };
    if (m == kHeld) return [&p, last = -1.0, dx = 0.0, dy = 0.0](double x, double y, double t) mutable {
        if (t != last) { last = t; dx = sway(t, 1.0); dy = sway(t, 2.0); }     // once for each frame
        return p.look(x + dx, y + dy);
    };
    // Someone in a striped shirt goes to and fro through the picture, up and down a little with each step.
    return [&p, last = -1.0, at = 0.0, step = 0.0](double x, double y, double t) mutable {
        if (t != last) { last = t; at = 0.5 + 0.8 * std::sin(0.9 * t); step = 0.012 * std::sin(12.0 * t); }
        const double up = y + step;
        if (up < 0.2 || std::fabs(x - at) > 0.14) return p.look(x, y);
        if (up < 0.4) return std::fabs(x - at) > 0.06 ? p.look(x, y) : 0.7;
        return part(up * 9.0) < 0.5 ? 0.25 : 0.8;
    };
}

struct Seen { int found = -1; uint32_t changes = 0u, lines = 0u; };
static Seen watch(Room r, uint8_t start, uint8_t right, int frames) {
    NewOne n;
    n.start(r, 1000u, 0x1000u, start);
    Seen f;
    for (int i = 0; i < frames; ++i) {
        n.frame(r);
        if (f.found < 0 && right != 0u && n.c.hz == right) { f.found = i + 1; frames = std::min(frames, i + 61); }
    }
    f.changes = n.c.changes;
    f.lines = n.c.ask.lines;
    return f;
}

static void testLampsInRooms(bool table) {
    static const char *kMovements[] = { "still", "held in the hand", "someone walks through" };
    int allFound[3] = {}, allRuns[3] = {};
    for (Movement m : { kStill, kHeld, kWalker }) for (const Place &p : kPlaces) {
        int runs = 0, found = 0, late = 0, wrong = 0, falseOnes = 0, daylight = 0;
        for (double light : { 0.1, 0.01 }) for (uint8_t start : { 50u, 60u }) {
            Room r;
            if (light == 0.01) { r.id = cam::kCamFront; r.h = 1224u; r.black = 65u; r.linePs = 20000000u; r.vts = 1666u; }
            r.light = light * r.linePs / 15625000.0;
            r.scene = filmed(p, m);
            r.t = light * 1000.0;
            ++daylight;
            falseOnes += watch(r, start, 0u, m == kStill ? 120 : 200).changes != 0u;
            const uint8_t right = start == 50u ? 60u : 50u;
            for (double depth : { 0.2, 0.5 }) {
                r.lamp = { right * 2.0, depth };
                r.window = depth == 0.5 ? 0.4 : 0.0;
                const Seen f = watch(r, start, right, 900);
                ++runs;
                found += f.found >= 0;
                late = std::max(late, f.found);
                wrong += f.changes > 1u;
            }
        }
        if (table) {
            std::printf("%-21s %-20s lamp: found %2d of %2d, the last one after %3d frames, then wrong again %d | no lamp: false %d of %d\n",
                        kMovements[m], p.name, found, runs, late, wrong, falseOnes, daylight);
        }
        EXPECT_TRUE(falseOnes == 0);
        EXPECT_TRUE(wrong == 0);
        if (m == kStill) EXPECT_TRUE(found == runs && late <= 200);
        allFound[m] += found;
        allRuns[m] += runs;
    }
    // Not each of them within half a minute when everything moves, but most.
    EXPECT_TRUE(allFound[kHeld] * 10 >= allRuns[kHeld] * 9);
    EXPECT_TRUE(allFound[kWalker] * 10 >= allRuns[kWalker] * 9);
}

// Every pixel of the sensor, 20 frames a second: 100 and 120 a second both stand still from frame to frame. Both lamps must be found with
// the wrong start all the same, and nothing else taken for one. The longest exposure, 1/20 s, is whole flashes of both: then there are no
// bands, and nothing has to be found.
static void testEveryPixel(bool table) {
    int any = 0;
    for (cam::CamId id : { cam::kCamRear, cam::kCamFront }) for (uint8_t start : { 50u, 60u }) for (const Place &p : kPlaces) {
        Room r;
        r.id = id;
        r.h = 3120u;
        r.vts = 3200u;
        if (id == cam::kCamFront) { r.h = 2448u; r.black = 65u; r.linePs = 20000000u; r.vts = 2500u; }
        r.light = 0.1;
        r.scene = filmed(p, kStill);
        const uint32_t without = watch(r, start, 0u, 400).changes;
        const uint8_t right = start == 50u ? 60u : 50u;
        r.lamp = { right * 2.0, 0.4 };
        const Seen f = watch(r, start, right, 400);
        r.lamp.perSecond = start * 2.0;
        const uint32_t stays = watch(r, start, 0u, 400).changes;
        if (table) std::printf("20 a second, %s, %-20s start with %u: found after %d frames\n", id == cam::kCamRear ? "rear " : "front", p.name, start, f.found);
        EXPECT_TRUE(without == 0u && stays == 0u);
        const double turns = kPi * right * 2.0 * f.lines * r.linePs * 1e-12;
        if (f.found < 0) EXPECT_TRUE(f.changes == 0u && std::fabs(std::sin(turns) / turns) * 400.0 < 5.0);
        else EXPECT_TRUE(f.found <= 200 && f.changes == 1u);
        any += f.found > 0;
    }
    EXPECT_TRUE(any >= 16);
}

// Lamps on both kinds of mains light the same room (a screen or a lamp with its own clock beside the lamp on the ceiling). No exposure
// fits both. It must not change to and fro, and it has to end with the one that leaves the weaker bands: with whole flashes of the one
// kind, a wave of the other is left with |sin(pi f T) / (pi f T)| of its depth, about 8 % for both.
static void testTwoLamps(bool table) {
    for (cam::CamId id : { cam::kCamRear, cam::kCamFront }) for (uint8_t start : { 50u, 60u }) {
        const struct { double hundred, more; uint8_t right; } rooms[] = { { 0.2, 0.2, 0u }, { 0.4, 0.1, 50u }, { 0.1, 0.3, 60u } };
        for (const auto &d : rooms) {
            Room r;
            r.id = id;
            if (id == cam::kCamFront) { r.h = 1224u; r.black = 65u; r.linePs = 20000000u; r.vts = 1666u; }
            r.light = 0.1;
            r.lamp = { 100.0, d.hundred };
            r.second = { 120.0, d.more };
            NewOne n;
            n.start(r, 1000u, 0x1000u, start);
            uint32_t early = 0u;
            int longer = 0;
            for (int i = 0; i < 1800; ++i) {
                n.frame(r);
                if (i == 599) early = n.c.changes;
                longer += n.c.vts != r.vts;
            }
            if (table) {
                std::printf("%s, 100 a second %2.0f %% deep and 120 a second %2.0f %%, start with %u: %u changes in 60 s, %u of them after 20 s, ends with %u, longer frames %.1f %%\n",
                            id == cam::kCamRear ? "rear " : "front", d.hundred * 100.0, d.more * 100.0, start, n.c.changes, n.c.changes - early, n.c.hz, longer / 18.0);
            }
            EXPECT_TRUE(n.c.changes <= 2u && n.c.changes == early);
            EXPECT_TRUE(d.right == 0u || n.c.hz == d.right);
            EXPECT_TRUE(longer < 180);
            // One of the lamps goes out and the light changes: it looks at the other one anew.
            if (d.right == 0u) continue;
            (d.right == 50u ? r.lamp : r.second).depth = 0.0;
            (d.right == 50u ? r.second : r.lamp).depth = 0.4;
            r.light *= 0.3;
            for (int i = 0; i < 200; ++i) n.frame(r);
            EXPECT_TRUE(n.c.hz != d.right);
        }
    }
}

// When the scene moves so much that a look cannot tell, the frames must not be made longer all the time: each wait is twice as long as
// the one before, up to a minute.
static void testLooksLater() {
    Room r;
    r.light = 0.1;
    r.scene = [](double, double y, double t) { return 1.0 + 0.4 * std::cos(2.0 * kPi * (y * 2.44 + 0.3 * std::sin(17.0 * t))); };
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    std::vector<int> waits;
    int since = 0, longer = 0;
    bool on = false;
    for (int i = 0; i < 1800; ++i) {
        n.frame(r);
        const bool now = n.c.vts != r.vts;
        if (now && !on) waits.push_back(since);
        since = now ? 0 : since + 1;
        longer += now;
        on = now;
    }
    EXPECT_TRUE(waits.size() >= 4u && waits.size() <= 7u && longer < 200);
    for (size_t i = 2u; i < waits.size(); ++i) EXPECT_TRUE(waits[i] > waits[i - 1u] * 7 / 4);
}

// The focus waits until the picture is steady. In light that swings, a bad lamp or a fan before a window, the exposure is always on its
// way. The search has to begin all the same, as it does with the older exposure, which leaves up to 25 % alone.
static void testFocusBegins() {
    namespace af = opd2515_cam_af;
    for (double swing : { 0.0, 0.1, 0.2 }) for (double perSecond : { 0.5, 1.0, 2.0 }) {
        Room r;
        r.light = 0.02;
        r.scene = [=](double, double, double t) { return 1.0 + swing * std::sin(2.0 * kPi * perSecond * t); };
        NewOne n;
        n.start(r, 1000u, 0x1000u);
        af::AfSearch s = {};
        af::beginSearch(&s, af::kDefaultRange, af::kAfOn, af::kMotorFirstDac);
        for (int i = 0; i < 30; ++i) n.frame(r);         // the start itself
        int begun = 0;
        for (int i = 1; i <= 90 && begun == 0; ++i) {
            n.frame(r, af::holdsExposure(s));
            if (af::needsFrame(&s)) (void)af::onMeasure(&s, { 1000u, n.s.mean / 16u }, steadyEnough(n.c));
            if (af::holdsExposure(s)) begun = i;
        }
        if (begun == 0) std::fprintf(stderr, "light that swings by %g, %g times a second: no search\n", swing, perSecond);
        EXPECT_TRUE(begun > 0 && begun <= (swing == 0.0 ? 5 : 50));
    }
    // While the light changes once and for all it waits: the exposure is not steady enough on its way.
    Room r;
    r.light = 0.12;
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    for (int i = 0; i < 60; ++i) n.frame(r);
    r.light *= 8.0;
    int moving = 0;
    for (int i = 0; i < 60; ++i) { n.frame(r); moving += !steadyEnough(n.c); EXPECT_TRUE(!steadyEnough(n.c) || n.c.steady); }
    EXPECT_TRUE(moving >= 8);
}

// Things that turn exactly as a lamp would between two frames. One look is taken in by them, the second one is not.
static void testTurnsLikeALamp() {
    // Blinds that go down: in the longer frames of the first look the wave of 120 turns by 5/16, so do these.
    const Sensor rear = { 15625000u, 2132u };
    const double first = longerFrame(rear, kFirstLook) * 15.625e-6, wave = 1560.0 * 120.0 / 64000.0;
    for (uint8_t start : { 50u, 60u }) {
        Room r;
        r.light = 0.1;
        const double speed = start == 50u ? 5.0 / 16.0 / first : part(100.0 * 2132.0 * 15.625e-6) / (2132.0 * 15.625e-6);   // waves a second
        const double long_ = start == 50u ? wave : wave * 100.0 / 120.0;
        r.scene = [=](double, double y, double t) { return 1.0 + 0.3 * std::cos(2.0 * kPi * (long_ * y + speed * t)); };
        NewOne n;
        n.start(r, 1000u, 0x1000u, start);
        bool second = false;
        for (int i = 0; i < 600; ++i) { n.frame(r); second = second || n.c.lamps.longer == kSecondLook; }
        EXPECT_TRUE(second);                     // the first look did take it for a lamp
        EXPECT_TRUE(n.c.changes == 0u);
        EXPECT_TRUE(n.c.vts == r.vts || n.c.lamps.longer != 0u);
    }
    // A fan, for all speeds: its blades come by 3 to 60 times a second.
    for (double blades = 3.0; blades < 60.0; blades *= 1.2) for (uint8_t start : { 50u, 60u }) {
        Room r;
        r.light = 0.1;
        r.scene = [=](double x, double y, double t) {
            const double dx = x - 0.4, dy = y - 0.45, d = std::sqrt(dx * dx + dy * dy);
            if (d > 0.4) return 0.8 - 0.3 * y;
            return part((std::atan2(dy, dx) / (2.0 * kPi)) * 3.0 + blades * t) < 0.4 ? 0.3 : 0.9;
        };
        const Seen f = watch(r, start, 0u, 150);
        if (f.changes != 0u) std::fprintf(stderr, "a fan with %.1f blades a second: %u changes at a start with %u\n", blades, f.changes, start);
        EXPECT_TRUE(f.changes == 0u);
    }
}

// The setting camera.hz goes to a fixed value while the frames are longer for a look, and back. The look has to end with it: in
// normal frames everything that stands still would pass for a lamp of 120.
static void testSettingDuringALook() {
    for (const Place &p : kPlaces) for (double depth : { 0.0, 0.4 }) {
        Room r;
        r.light = 0.1;
        r.scene = filmed(p, kStill);
        if (depth > 0.0) r.lamp = { 100.0, depth };
        NewOne n;
        n.start(r, 1000u, 0x1000u, 50u);
        int i = 0;
        while (n.c.vts == r.vts && i < 400) { n.frame(r); ++i; }
        EXPECT_TRUE(i < 400);                    // a look is on
        for (int k = 0; k < 5; ++k) n.frame(r);
        n.mains = 50u;
        for (int k = 0; k < 30; ++k) n.frame(r);
        EXPECT_TRUE(n.c.vts == r.vts);
        n.mains = 0u;
        int wrong = 0, longer = 0;
        for (int k = 0; k < 400; ++k) { n.frame(r); wrong += n.c.hz != 50u; longer += n.c.vts != r.vts; }
        if (wrong != 0) std::fprintf(stderr, "%s, lamp %g deep: 60 Hz in %d of 400 frames after the setting\n", p.name, depth, wrong);
        EXPECT_TRUE(wrong == 0);
        EXPECT_TRUE(longer >= 16 && longer < 200);    // it looks again, and stops
        EXPECT_TRUE(n.c.vts == r.vts);
    }
    // The other way round: 60 was set by hand in a room with lamps on 50.
    Room r;
    r.light = 0.1;
    r.scene = filmed(kPlaces[1], kStill);
    r.lamp = { 100.0, 0.4 };
    NewOne n;
    n.mains = 60u;
    n.start(r, 1000u, 0x1000u, 50u);
    for (int k = 0; k < 100; ++k) n.frame(r);
    EXPECT_TRUE(n.c.hz == 60u && n.c.vts == r.vts);
    n.mains = 0u;
    for (int k = 0; k < 90; ++k) n.frame(r);
    EXPECT_TRUE(n.c.hz == 50u);
}

// The look at 120 makes the frames a little longer and then puts the length back.
static void testLengthComesBack() {
    Room r;
    r.light = 0.1;
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    int longer = 0;
    uint32_t most = 0u;
    for (int i = 0; i < 400; ++i) {
        const Step a = n.frame(r);
        longer += a.vts != r.vts;
        most = std::max(most, a.vts);
    }
    EXPECT_TRUE(longer >= 16 && longer <= 40);
    EXPECT_NEAR(most * 15.625e-6 * 120.0, 4.3125, 0.002);        // four flashes and five sixteenths
    EXPECT_TRUE(n.c.vts == r.vts);
    const Sensor front = { 20000000u, 1666u };
    EXPECT_NEAR(longerFrame(front, kFirstLook) * 20e-6 * 120.0, 4.3125, 0.002);
    EXPECT_NEAR(longerFrame(front, kSecondLook) * 20e-6 * 120.0, 4.4375, 0.002);
    // A light that never comes to rest: the look is given up, the frames do not stay long.
    longer = 0;
    int row = 0, worst = 0;
    for (int i = 0; i < 900; ++i) {
        r.light = 0.1 * (1.0 + 0.6 * std::sin(i * 0.12));
        n.frame(r);
        row = n.c.vts != r.vts ? row + 1 : 0;
        worst = std::max(worst, row);
    }
    EXPECT_TRUE(worst <= 100);
}

static void testDark() {
    Room r;
    r.light = 0.0;
    NewOne n;
    n.start(r, 1000u, 0x1000u);
    for (int i = 0; i < 100; ++i) n.frame(r);
    EXPECT_TRUE(n.c.ask.gain == kGainMax && n.c.ask.lines == 1920u);
    r.light = 40.0;    // the lens cap comes off in the sun
    for (int i = 0; i < 60; ++i) n.frame(r);
    EXPECT_NEAR(weightedMean(n.s) / static_cast<double>(kGoal), 1.0, 0.06);
}

int main(int argc, char **argv) {
    const bool table = argc > 1 && std::strcmp(argv[1], "--table") == 0;
    testLogarithm();
    testMeasure();
    testSplit();
    testSettles(table);
    testWrongDelay();
    testStaysCalm();
    testMissedFrames();
    testSpot();
    testEveryPixel(table);
    testLamps(table);
    testNotLamps();
    testLengthComesBack();
    testDark();
    testLampsInRooms(table);
    testTurnsLikeALamp();
    testSettingDuringALook();
    testTwoLamps(table);
    testLooksLater();
    testFocusBegins();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_exposure_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_exposure_host_test: ALL 19 SUITES PASSED (logarithm, measure, split, settling, delay, calm, missed frames, spot, every pixel, lamps, stripes, frame length, dark, rooms, fan, setting, two lamps, waits, focus)\n");
    return 0;
}
