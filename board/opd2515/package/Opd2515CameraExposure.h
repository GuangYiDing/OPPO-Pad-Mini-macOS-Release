// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): automatic exposure, behind the setting camera.auto. No kernel dependency and no floating point: the
// driver and tests/camera_exposure_host_test.cpp compile the same code.
//
// The other one (stepAutoExposureSmooth) looks at every 6th frame, takes the mean of the whole picture and corrects half of the
// error each time, by up to a third. Its exposure times are whole flashes of lamps on 50 Hz mains, never of those on 60 Hz. This one
//   - looks at every frame, in 16x12 zones, the middle counts more than the edge,
//   - knows which exposure the frame it looks at was made with, so it can go to its goal in small steps without passing it,
//   - takes whole flashes of the lamps: multiples of 1/100 s, or of 1/120 s,
//   - finds out by itself which of the two the lamps need.
//
// Lamps: one row of the sensor after the other is exposed, so light that flashes 100 or 120 times a second is a wave from top
// to bottom. The scene has such a wave of its own, often a much stronger one. What tells them apart:
//   - The scene stands still in the picture, the wave of a lamp moves on from frame to frame. So only what changes between frames
//     counts, and of that the change of the change, over three frames: that also takes out what moves slowly, a tablet in the hand
//     for example.
//   - The wave of a lamp goes by the clock: it is known how far it turns until the next frame. The changes of 16 frames must agree
//     with that.
//   - Something else may happen to turn as fast: a fan, blinds that the camera moves along. So a lamp must be seen a second time with
//     another frame length. The lamp then turns by another angle, and it is known by which; everything else goes on as before.
// With both kinds of lamps in one room no exposure fits. It takes the one that leaves the weaker bands, and stays with it until the
// light changes.
// At 30 frames a second a wave of 120 stands still like the scene. For a look at 120 the frames are made 7.8 % longer for 0.8 s, for
// the second look (at either lamp) 10.9 %.
#ifndef OPD2515_CAMERA_EXPOSURE_H
#define OPD2515_CAMERA_EXPOSURE_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_cam_ae {

// ---- What a frame looks like ----
constexpr uint32_t kZonesX  = 16u;
constexpr uint32_t kZonesY  = 12u;
constexpr uint32_t kMaxRows = 128u;

struct Stats {
    uint16_t zone[kZonesY][kZonesX];       // green above black, 10 bits, times 16
    uint16_t row[kMaxRows];                // the same for groups of rows, from top to bottom
    uint32_t rows, rowStep;                // sensor rows from one to the next
    uint32_t mean;                         // of all samples, times 16
};

// The row that zone `x` reads for the group of rows at `y`: another one in each zone, so that the zones together see the whole group.
// Always the same row would show fine stripes (slats, lines of print) as wide ones, and those race when the tablet moves a little.
static inline uint32_t rowFor(uint32_t y, uint32_t x, uint32_t step, uint32_t h) {
    const uint32_t end = ((y * kZonesY / h + 1u) * h + kZonesY - 1u) / kZonesY;      // the first row of the next zone, or below the picture
    const uint32_t n = (end - y < step ? end - y + 1u : step) / 2u;                  // even rows until there, one at least
    return y + 2u * (x % n);
}

// About 110 groups of rows are looked at, in each of them one of eight pixels of one row. BGGR: the green of even rows.
static inline void measure(const uint8_t *frame, uint32_t w, uint32_t h, uint32_t stride, uint32_t black, Stats *out) {
    const uint32_t groups = w / 4u;
    out->rows = out->mean = 0u;
    out->rowStep = ((h + kMaxRows - 1u) / kMaxRows + 1u) & ~1u;
    if (!frame || groups < 2u * kZonesX || h < 2u * kZonesY) return;
    uint32_t sum[kZonesX], count[kZonesX];
    for (uint32_t i = 0u; i < kZonesX; ++i) sum[i] = count[i] = 0u;
    uint64_t all = 0ULL;
    uint32_t n = 0u, zone = 0u;
    for (uint32_t y = 0u; y < h && out->rows < kMaxRows; y += out->rowStep) {
        const uint32_t at = y * kZonesY / h;
        if (at != zone) {
            for (uint32_t i = 0u; i < kZonesX; ++i) {
                out->zone[zone][i] = static_cast<uint16_t>(count[i] ? sum[i] * 16u / count[i] : 0u);
                sum[i] = count[i] = 0u;
            }
            zone = at;
        }
        uint32_t line = 0u, m = 0u;
        for (uint32_t i = 0u; i < kZonesX; ++i) {
            const uint8_t *p = frame + static_cast<uint64_t>(rowFor(y, i, out->rowStep, h)) * stride;
            uint32_t s = 0u, k = 0u;
            for (uint32_t g = groups * i / kZonesX; g < groups * (i + 1u) / kZonesX; g += 2u, ++k) {
                const uint8_t *q = p + g * 5u;
                s += (static_cast<uint32_t>(q[1]) << 2) | ((q[4] >> 2) & 3u);
            }
            const uint32_t dark = k * black;   // of the sum, not of each pixel: noise below black must count, or dark is too bright
            s = s > dark ? s - dark : 0u;
            sum[i] += s;
            count[i] += k;
            line += s;
            m += k;
        }
        out->row[out->rows++] = static_cast<uint16_t>(line * 16u / m);
        all += line;
        n += m;
    }
    for (uint32_t i = 0u; i < kZonesX; ++i) {
        out->zone[zone][i] = static_cast<uint16_t>(count[i] ? sum[i] * 16u / count[i] : 0u);
    }
    out->mean = static_cast<uint32_t>(all * 16ULL / n);
}

// Mean of the zones. The weight falls from the middle to the corners, the same way in every direction: the tablet is held
// upright as often as across.
static inline uint32_t zoneWeight(uint32_t x, uint32_t y) {
    const int32_t dx = 2 * static_cast<int32_t>(x) - 15, dy = 2 * static_cast<int32_t>(y) - 11;   // -15..15, -11..11
    const uint32_t d = static_cast<uint32_t>(dx * dx) + static_cast<uint32_t>(dy * dy) * 2u;       // 3..467
    return d < 64u ? 8u : (d < 150u ? 5u : (d < 280u ? 3u : (d < 400u ? 2u : 1u)));
}

static inline uint32_t weightedMean(const Stats &s) {
    uint32_t sum = 0u, weights = 0u;
    for (uint32_t y = 0u; y < kZonesY; ++y) {
        for (uint32_t x = 0u; x < kZonesX; ++x) {
            const uint32_t w = zoneWeight(x, y);
            sum += w * s.zone[y][x];
            weights += w;
        }
    }
    return sum / weights;
}

// A place somebody has tapped on, in percent of the sensor's picture.
struct Spot {
    bool     on;
    uint32_t xPct, yPct;
};

// As measureRaw10GreenMean8Roi: a quarter of the width and of the height around the spot counts 75 %, the rest is the picture as ever.
static inline uint32_t metered(const Stats &s, const Spot &spot) {
    const uint32_t all = weightedMean(s);
    if (!spot.on) return all;
    constexpr uint32_t kWide = kZonesX / 4u, kHigh = kZonesY / 4u;
    const auto first = [](uint32_t pct, uint32_t zones, uint32_t wide) {
        const uint32_t twice = (pct > 100u ? 100u : pct) * zones * 2u / 100u;     // half zones to the middle
        const uint32_t at = twice > wide ? (twice - wide + 1u) / 2u : 0u;
        return at > zones - wide ? zones - wide : at;
    };
    const uint32_t x0 = first(spot.xPct, kZonesX, kWide), y0 = first(spot.yPct, kZonesY, kHigh);
    uint32_t sum = 0u;
    for (uint32_t y = 0u; y < kHigh; ++y) for (uint32_t x = 0u; x < kWide; ++x) sum += s.zone[y0 + y][x0 + x];
    return (3u * (sum / (kWide * kHigh)) + all + 2u) / 4u;
}

// ---- Logarithm to the base 2, Q8 ----
static inline int32_t log2Q8(uint32_t v) {
    if (v == 0u) return 0;
    const int32_t n = 31 - __builtin_clz(v);
    const int32_t x = static_cast<int32_t>((n >= 12 ? v >> (n - 12) : v << (12 - n)) & 0xfffu);   // Q12, 0..1 behind the first one
    // log2(1 + x) = x + 0.344 x (1 - x), within 0.008
    const int32_t y = x + (((x * (4096 - x)) >> 12) * 1409 >> 12);
    return n * 256 + ((y + 8) >> 4);
}

// `v` times 2^(q / 256), for up to 12 doublings either way; stays below 2^32.
static inline uint32_t scaleQ8(uint32_t v, int32_t q) {
    if (q > 12 * 256) q = 12 * 256;
    if (q < -12 * 256) q = -12 * 256;
    const int32_t whole = q >> 8;
    const uint32_t x = static_cast<uint32_t>(q & 255);                        // 2^x = 1 + x - 0.343 x (1 - x), within 0.003
    const uint64_t f = 65536u + x * 256u - ((x * (256u - x)) * 22479u >> 16); // Q16
    uint64_t r = static_cast<uint64_t>(v) * f;
    r = whole >= 0 ? r << whole : r >> -whole;
    r >>= 16;
    return r > 0xffffffffULL ? 0xffffffffu : static_cast<uint32_t>(r);
}

// ---- Exposure time and gain ----
constexpr uint32_t kOne      = 1024u;      // gain 1.0
constexpr uint32_t kGainMax  = 16u * kOne; // of the sensor
constexpr uint32_t kMinLines = 4u;
constexpr uint32_t kSlack    = 8u;         // lines that may be missing from the last flash: 0.3 %, nobody sees it

struct Sensor {
    uint32_t linePs;
    uint32_t vts;        // lines from one frame to the next
};

struct Ask { uint32_t lines, gain; };

static inline uint32_t maxLines(const Sensor &s) { return s.vts - 5u; }

// `n` flashes of lamps on `hz` mains, in lines.
static inline uint32_t flashLines(const Sensor &s, uint32_t hz, uint32_t n) {
    const uint64_t ps = 1000000000000ULL * n / (2u * hz);
    return static_cast<uint32_t>((ps + s.linePs / 2u) / s.linePs);
}

static inline uint32_t mostFlashes(const Sensor &s, uint32_t hz) {
    uint32_t n = 0u;
    while (flashLines(s, hz, n + 1u) <= maxLines(s) + kSlack) ++n;
    return n;
}

static inline uint32_t mostExposure(const Sensor &s, uint32_t hz) {
    uint32_t l = flashLines(s, hz, mostFlashes(s, hz));
    if (l > maxLines(s)) l = maxLines(s);
    return l * kGainMax;
}

// `want` is lines * gain (Q10). Time first, gain second, and as many whole flashes as fit; `now` flashes stay until one more
// fits easily, so that the time does not change to and fro. Less than one flash only when there is so much light that one would be
// too bright: then lamps do leave bands, but that much light is the sun's.
static inline Ask split(const Sensor &s, uint32_t hz, uint32_t want, uint32_t now, uint32_t *flashes) {
    Ask a = { kMinLines, kOne };
    const uint32_t most = mostFlashes(s, hz);
    uint32_t n = 0u;
    while (n < most) {
        const uint64_t next = static_cast<uint64_t>(flashLines(s, hz, n + 1u)) * kOne;
        if (n != 0u && n + 1u > now ? want < next + next / 16u : want < next) break;
        ++n;
    }
    a.lines = n != 0u ? flashLines(s, hz, n) : want / kOne;
    if (a.lines > maxLines(s)) a.lines = maxLines(s);
    if (a.lines < kMinLines) a.lines = kMinLines;
    a.gain = want / a.lines;
    if (a.gain < kOne) a.gain = kOne;
    if (a.gain > kGainMax) a.gain = kGainMax;
    *flashes = n;
    return a;
}

// ---- Lamps: 100 or 120 flashes a second ----
constexpr uint32_t kLookFrames  = 16u;     // changes that are added up: 120 turns 5 times in them, or 7 times
constexpr uint32_t kBandsSeen   = 5u;      // of 1000: weaker bands are not worth a change
constexpr uint32_t kSame        = 500u;    // of 1000: so much of the changes must be the lamp's
constexpr uint32_t kFirstLook   = 5u;      // sixteenths of a flash of 120 by which the frames are longer
constexpr uint32_t kSecondLook  = 7u;
constexpr uint32_t kLookMost    = 90u;     // frames: when the exposure does not come to rest, the look is given up
constexpr uint32_t kWaitFirst   = 20u;     // frames from a start to the first look
constexpr uint32_t kWaitLeast   = 60u;     // frames until the next look when this one could not tell; twice as many each time
constexpr uint32_t kWaitMost    = 30u * 60u;

static inline int32_t sineQ14(uint32_t turnQ16) {
    static constexpr uint16_t kQuarter[33] = {
        0u, 804u, 1606u, 2404u, 3196u, 3981u, 4756u, 5520u, 6270u, 7005u, 7723u, 8423u, 9102u, 9760u, 10394u, 11003u, 11585u,
        12140u, 12665u, 13160u, 13623u, 14053u, 14449u, 14811u, 15137u, 15426u, 15679u, 15893u, 16069u, 16207u, 16305u, 16364u,
        16384u,
    };
    const uint32_t t = turnQ16 & 0xffffu, q = t >> 14;
    uint32_t x = t & 0x3fffu;
    if (q & 1u) x = 0x4000u - x;
    const uint32_t i = x >> 9, f = x & 511u;
    const int32_t v = i >= 32u ? kQuarter[32] : static_cast<int32_t>(kQuarter[i] + ((kQuarter[i + 1u] - kQuarter[i]) * f >> 9));
    return (q & 2u) ? -v : v;
}

struct Wave { int32_t re, im; };           // Q4 of 1/1000 of the brightness

struct Lamps {
    uint32_t turn[2];                      // of the clock for 100 and 120 a second at the first row of this frame, Q32
    Wave     past[2][2];                   // of the last frame and of the one before it
    uint32_t chain;                        // how many of them there are, without a gap between them
    int64_t  re[2], im[2], power[2];
    uint32_t added;                        // changes in these sums
    uint32_t permille[2];                  // amplitude of the bands at the last look, 0 when it could not be measured
    uint32_t agree[2];                     // part of the changes that is the lamp's, per 1000
    bool     seen[2];
    bool     hidden[2];                    // so much else has changed that a lamp may be hidden in it
    uint8_t  longer;                       // the frames of this look: 0, kFirstLook or kSecondLook
    uint32_t frames;                       // since they have this length
};

// How far a wave of `perSecond` turns in `ps`, without the whole turns, Q32.
static inline uint32_t turnsIn(uint64_t ps, uint32_t perSecond) {
    const uint64_t period = 1000000000000ULL / perSecond;
    return static_cast<uint32_t>(((ps % period) << 28) / period) << 4;   // the rest has 34 bits at most
}

// How much of itself a wave changes by, over three frames that begin `ps` apart: 2 - 2 cos of its turn, Q14. A wave that hardly turns
// cannot be told from the scene.
constexpr uint32_t kTurnsEnough = 8192u;
static inline uint32_t changeOf(uint64_t ps, uint32_t perSecond) {
    return static_cast<uint32_t>(32768 - 2 * sineQ14((turnsIn(ps, perSecond) >> 16) + 0x4000u));
}

// How strong the wave of `perSecond` is in this frame, with its phase at the first row.
static inline Wave waveOf(const Stats &s, uint32_t linePs, uint32_t perSecond) {
    const uint32_t step = turnsIn(static_cast<uint64_t>(s.rowStep) * linePs, perSecond);
    int64_t re = 0, im = 0;
    uint64_t sum = 0ULL;
    for (uint32_t i = 0u; i < s.rows; ++i) sum += s.row[i];
    Wave w = { 0, 0 };
    if (s.rows == 0u || sum < 16ULL * s.rows) return w;
    const int32_t mean = static_cast<int32_t>(sum / s.rows);
    uint32_t t = 0u;
    for (uint32_t i = 0u; i < s.rows; ++i, t += step) {
        const int32_t x = static_cast<int32_t>(s.row[i]) - mean;
        re += static_cast<int64_t>(x) * sineQ14((t >> 16) + 0x4000u);
        im -= static_cast<int64_t>(x) * sineQ14(t >> 16);
    }
    // amplitude = 2 / rows * |sum|; in 1/16000 of the mean
    const int64_t scale = static_cast<int64_t>(mean) * s.rows * 16384 / 2;
    w.re = static_cast<int32_t>(re * 16000 / scale);
    w.im = static_cast<int32_t>(im * 16000 / scale);
    return w;
}

static inline uint32_t rootOf(uint64_t v) {
    uint64_t r = 0ULL;
    for (uint64_t b = 1ULL << 31; b != 0ULL; b >>= 1) if ((r + b) * (r + b) <= v) r += b;
    return static_cast<uint32_t>(r);
}

static inline void clearLook(Lamps *l) {
    for (uint32_t k = 0u; k < 2u; ++k) l->re[k] = l->im[k] = l->power[k] = 0;
    l->added = 0u;
}

static inline void beginLook(Lamps *l, uint32_t longer) {
    clearLook(l);
    l->chain = 0u;
    l->frames = 0u;
    l->longer = static_cast<uint8_t>(longer);
}

// The frame after `frames` frame times. `whole`: both exposure and frame time were the same as in the frame before.
// Returns true when a look has ended: permille, agree, seen and hidden are new.
static inline bool lookAt(Lamps *l, const Stats &s, const Sensor &sensor, uint32_t frames, bool whole) {
    static constexpr uint32_t kPerSecond[2] = { 100u, 120u };
    const uint64_t framePs = static_cast<uint64_t>(sensor.vts) * sensor.linePs * frames;
    l->frames += frames;
    if (!whole) clearLook(l);
    if (!whole || frames != 1u) l->chain = 0u;       // the change over a gap is another one
    const bool add = whole && l->chain == 2u;
    for (uint32_t k = 0u; k < 2u; ++k) {
        const uint32_t middle = l->turn[k] >> 16;    // the change over three frames has the phase of the one in the middle
        l->turn[k] += turnsIn(framePs, kPerSecond[k]);
        if (!whole) continue;
        const Wave w = waveOf(s, sensor.linePs, kPerSecond[k]), one = l->past[k][0], two = l->past[k][1];
        l->past[k][1] = one;
        l->past[k][0] = w;
        if (!add) continue;
        const int64_t re = w.re - 2 * one.re + two.re, im = w.im - 2 * one.im + two.im;
        const int32_t c = sineQ14(middle + 0x4000u), n = sineQ14(middle);
        l->re[k] += (re * c + im * n) >> 14;
        l->im[k] += (im * c - re * n) >> 14;
        l->power[k] += re * re + im * im;
    }
    if (!add) {
        if (whole) l->chain++;
        return false;
    }
    if (++l->added < kLookFrames) return false;
    for (uint32_t k = 0u; k < 2u; ++k) {
        const uint32_t part = changeOf(framePs, kPerSecond[k]);
        const uint64_t sum = static_cast<uint64_t>(l->re[k] * l->re[k] + l->im[k] * l->im[k]);
        const uint64_t power = static_cast<uint64_t>(l->power[k]), own = sum / kLookFrames;
        const uint64_t unit = static_cast<uint64_t>(part) * kLookFrames;                             // of 1/1000, Q10
        l->permille[k] = l->agree[k] = 0u;
        l->seen[k] = l->hidden[k] = false;
        if (part >= kTurnsEnough) {
            l->permille[k] = static_cast<uint32_t>(rootOf(sum) * 1024ULL / unit);
            l->agree[k] = power ? static_cast<uint32_t>(own * 1000ULL / power) : 0u;
            l->seen[k] = l->permille[k] >= kBandsSeen && l->agree[k] >= kSame;
            const uint64_t rest = power > own ? (power - own) * kLookFrames : 0ULL;
            l->hidden[k] = rootOf(rest) * 1024ULL / unit >= kBandsSeen;
        }
    }
    clearLook(l);
    return true;
}

// Frame length in lines with which 120 a second turns by so many sixteenths from frame to frame.
static inline uint32_t longerFrame(const Sensor &s, uint32_t sixteenths) {
    const uint64_t framePs = static_cast<uint64_t>(s.vts) * s.linePs;
    const uint64_t flash = 1000000000000ULL / 120u;
    const uint64_t whole = (framePs + flash / 2ULL) / flash;
    return static_cast<uint32_t>((whole * flash + flash * sixteenths / 16ULL + s.linePs / 2u) / s.linePs);
}

// ---- The control ----
constexpr uint32_t kGoal        = 56u * 4u * 16u;   // green above black in the units of Stats: 22 % of white, as before
constexpr uint32_t kDelay       = 3u;      // a new exposure is in the third frame after the one that was looked at, on both sensors
constexpr int32_t  kLeave       = 26;      // 0.1 EV off: start to move
constexpr int32_t  kArrive      = 6;       // 0.025 EV: there
constexpr int32_t  kStepMax     = 96;      // 0.375 EV from frame to frame
constexpr uint32_t kFirstFrames = 16u;     // after a start nobody has seen the old brightness: go at once
constexpr uint32_t kRestless    = 45u;     // frames without rest, longer than any single change of the light takes: the light swings

struct Control {
    Ask      ask;
    uint32_t want;               // lines * gain of the last request, before it was rounded
    uint32_t used[kDelay + 1u];  // lines * gain of the frames to come; [0] is the next one to be looked at
    uint32_t vtsUsed[kDelay + 1u];
    uint32_t last, lastVts;      // of the frame looked at last
    uint32_t vts;                // frame length asked for
    uint32_t seen;               // frames looked at
    uint64_t lastSeq;
    uint32_t flashes;
    int32_t  error;              // EV Q8 from the goal at the last look
    bool     moving;
    bool     steady;             // nothing had to be changed for two looks
    uint8_t  restless;           // frames since it was, or since the exposure was held
    uint8_t  hz;                 // in use, 50 or 60
    uint8_t  calm;
    Lamps    lamps;
    uint32_t testedAt;           // brightness of the scene at the last look with longer frames
    uint32_t testWait;           // frames until the next one
    uint32_t testAgain;          // and until the one after it, when that one cannot tell
    uint32_t left;               // bands of the other lamps, of 1000, that the last change was made for; 0 again when the light changes
    uint32_t changes, looks;     // for the console
};

// For the focus, which looks for a steady picture before it moves the lens. In light that swings the exposure never rests, so after 1.5 s
// that has to do. The search holds the exposure.
static inline bool steadyEnough(const Control &c) { return c.steady || c.restless >= kRestless; }

static inline void begin(Control *c, const Sensor &s, uint32_t lines, uint32_t gain, uint8_t lastHz) {
    *c = {};
    c->hz = lastHz == 60u ? 60u : 50u;
    c->ask = { lines, gain };
    c->want = lines * gain;
    c->vts = s.vts;
    for (uint32_t i = 0u; i <= kDelay; ++i) { c->used[i] = lines * gain; c->vtsUsed[i] = s.vts; }
    c->last = lines * gain;
    c->lastVts = s.vts;
    c->testWait = kWaitFirst;
    c->testAgain = kWaitLeast;
    beginLook(&c->lamps, 0u);
}

struct Step {
    bool     write;      // lines and gain are new
    bool     writeVts;   // the frame length too
    uint32_t vts;
    Ask      ask;
};

namespace detail {

static inline void longerFrames(Control *c, const Sensor &s, uint32_t sixteenths) {
    c->vts = sixteenths != 0u ? longerFrame(s, sixteenths) : s.vts;
    beginLook(&c->lamps, sixteenths);
}

// Back to the normal frames. `sure`: there is no such lamp, and it is enough to look again in a minute.
static inline void endLook(Control *c, const Sensor &s, bool sure) {
    longerFrames(c, s, 0u);
    c->testWait = sure ? kWaitMost : c->testAgain;
    c->testAgain = sure ? kWaitLeast : (c->testAgain < kWaitMost / 2u ? c->testAgain * 2u : kWaitMost);
}

// When to look for 120 a second: the frames get a little longer for that. Not while the exposure moves. At 20 frames a second (every
// pixel of the sensor) 100 a second stands still as well, and the way back to 50 Hz needs the longer frames too.
static inline void planLamps(Control *c, uint8_t mains, const Sensor &s, uint32_t light) {
    Lamps &l = c->lamps;
    if (mains != 0u) {
        if (c->hz != mains) { c->hz = mains; c->changes++; c->moving = true; }
        if (l.longer != 0u) longerFrames(c, s, 0u);
        c->testWait = kWaitFirst;
        c->testAgain = kWaitLeast;
        return;
    }
    if (l.longer != 0u) {
        if (l.frames > kLookMost) endLook(c, s, false);
        else c->testedAt = light;
        return;
    }
    const int32_t change = log2Q8(light) - log2Q8(c->testedAt);
    if (c->testedAt != 0u && (change > 256 || change < -256)) {   // other lamps, perhaps
        c->left = 0u;
        if (c->testWait > 30u) {
            c->testWait = 30u;
            c->testAgain = kWaitLeast;
        }
    }
    if (c->testWait != 0u) { c->testWait--; return; }
    const bool shown = changeOf(static_cast<uint64_t>(s.vts) * s.linePs, 100u) >= kTurnsEnough;
    if (c->moving || (c->hz == 60u && shown) || c->ask.lines < flashLines(s, 60u, 1u)) return;   // shorter than a flash: bands either way
    longerFrames(c, s, kFirstLook);
}

static inline void onLook(Control *c, uint8_t mains, const Sensor &s) {
    Lamps &l = c->lamps;
    c->looks++;
    if (mains != 0u) return;
    const uint32_t k = c->hz == 60u ? 0u : 1u;       // the lamps for which the exposure is wrong now
    if (l.longer == 0u && (k != 0u || c->testWait != 0u)) return;
    // Each of the two exposures shows only the bands of the lamps it does not fit. When both kinds are there, it goes back only if the
    // bands are clearly stronger than those it has left; otherwise it would change to and fro for ever.
    const bool stay = l.seen[k] && l.permille[k] <= c->left + c->left / 4u;
    if (!l.seen[k] || stay) {
        if (stay || l.longer != 0u) endLook(c, s, stay || (l.longer == kFirstLook && !l.hidden[k]));
        return;
    }
    if (l.longer != kSecondLook) {
        longerFrames(c, s, kSecondLook);
        return;
    }
    c->hz = c->hz == 60u ? 50u : 60u;
    c->left = l.permille[k];
    c->changes++;
    c->moving = true;
    c->testAgain = kWaitLeast;
    endLook(c, s, false);
}

} // namespace detail

// One frame. `mains`: 50 or 60, 0 = find out. `s` has the normal frame length, `seq` counts frames. `hold`: the exposure must stay
// (the focus is being searched). `spot`: where somebody has tapped.
static inline Step onFrame(Control *c, uint8_t mains, const Sensor &s, const Stats &m, uint64_t seq, bool hold, const Spot &spot = Spot{}) {
    const uint32_t frames = (c->seen == 0u || seq <= c->lastSeq) ? 1u : static_cast<uint32_t>(seq - c->lastSeq > 8ULL ? 8ULL : seq - c->lastSeq);
    c->lastSeq = seq;
    c->seen++;
    uint32_t had = 0u, hadVts = 0u;
    bool same = true;
    for (uint32_t f = 0u; f < frames; ++f) {
        had = c->used[0];
        hadVts = c->vtsUsed[0];
        for (uint32_t i = 0u; i < kDelay; ++i) { c->used[i] = c->used[i + 1u]; c->vtsUsed[i] = c->vtsUsed[i + 1u]; }
        same = same && c->last == had && c->lastVts == hadVts;
        c->last = had;
        c->lastVts = hadVts;
    }
    Step out = { false, false, c->vts, c->ask };

    // Lamps: every frame counts whose neighbours had the same exposure.
    const Sensor now = { s.linePs, hadVts };
    if (hold) clearLook(&c->lamps);                            // the lens moves: the picture changes by itself
    if (lookAt(&c->lamps, m, now, frames, same)) detail::onLook(c, mains, s);

    uint32_t mean = metered(m, spot);
    if (mean < 8u) mean = 8u;                                  // half a step of the sensor: it is dark
    const uint32_t light = static_cast<uint32_t>(static_cast<uint64_t>(mean) * 65536ULL / (had / kOne + 1u) );
    if (!hold) detail::planLamps(c, mains, s, light);

    // The exposure with which this scene would have the right brightness.
    const uint32_t least = kMinLines * kOne;
    uint64_t goal = static_cast<uint64_t>(had) * kGoal / mean;
    // A burnt out picture says only "at least so bright".
    if (goal < had / 8u) goal = had / 8u;
    const uint32_t most = mostExposure(s, c->hz);
    if (goal > most) goal = most;
    if (goal < least) goal = least;
    c->error = log2Q8(static_cast<uint32_t>(goal)) - log2Q8(c->want);

    const int32_t off = c->error < 0 ? -c->error : c->error;
    if (off > kLeave) c->moving = true;
    if (!c->moving && c->calm < 255u) c->calm++;
    c->steady = !c->moving && c->calm >= kDelay;
    c->restless = c->steady || hold ? 0u : static_cast<uint8_t>(c->restless < 255u ? c->restless + 1u : 255u);

    if (c->moving && !hold) {
        int32_t step = 0;
        if (c->seen <= kFirstFrames) {
            // Each request is seen kDelay frames later; what is asked in between is the same.
            step = c->error;
        } else {
            step = c->error / 4;
            if (step == 0) step = c->error > 0 ? 1 : (c->error < 0 ? -1 : 0);
            // A sudden burst of light hurts more than the dark: down half as fast again.
            const int32_t down = -kStepMax * 3 / 2;
            if (step > kStepMax) step = kStepMax;
            if (step < down) step = down;
        }
        uint32_t want = scaleQ8(c->want, step);
        if (off <= kArrive) {
            want = static_cast<uint32_t>(goal);
            c->moving = false;
            c->calm = 0u;
        }
        c->want = want;
        const Ask before = c->ask;
        c->ask = split(s, c->hz, want, c->flashes, &c->flashes);
        out.write = c->ask.lines != before.lines || c->ask.gain != before.gain;
    }
    out.ask = c->ask;
    out.vts = c->vts;
    out.writeVts = c->vts != c->vtsUsed[kDelay];
    // After the shift above, [0] is the next frame: that one and the one after it had their exposure already.
    for (uint32_t i = kDelay - 1u; i <= kDelay; ++i) {
        c->used[i] = c->ask.lines * c->ask.gain;
        c->vtsUsed[i] = c->vts;
    }
    return out;
}

} // namespace opd2515_cam_ae

#endif // OPD2515_CAMERA_EXPOSURE_H
