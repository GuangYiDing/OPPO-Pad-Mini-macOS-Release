// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): less noise and more detail for the HD pictures of the camera extension, behind the setting camera.picture.
// It takes the linear lines of OPDRawHdIsp.h and makes the NV12 picture of them. No kernel, Apple or other dependency:
// tests/camera_picture_host_test.cpp builds this same file.
//
//   linear RGB, after the colour matrix -> curve, 12 bit -> luma and 2x2 chroma
//     -> time:    average with the last pictures where nothing moved. Movement is looked for in the surroundings of a pixel, not in
//                 the pixel itself: noise and movement look the same in one pixel, but not in sixty.
//     -> luma:    average with the 8 nearest neighbours that are alike, less where time has done the work already
//     -> colours: the same for the chroma, with 12 neighbours up to 6 pixels away
//     -> sharp:   what is finer than 5x5 is raised, noise is not, and no edge gets a bright or dark line beside it
//     -> 8 bit
//
// Every limit is a multiple of the noise that is expected at that brightness: shot and read noise of the sensor, its gain, that of the
// lens shading and the curve. How noisy the sensor really is, is measured: the quietest tenth of a picture shows nothing but noise from frame to frame.
//
// The stages work on lines in the order of the sensor, before the picture is turned, and on rings of a few lines, like the file
// they build on. Slices share no line they write: each makes the three pairs of lines above and below its own again for itself.
#ifndef OPD2515_PICTURE_H
#define OPD2515_PICTURE_H

#include "../../../board/opd2515/package/Opd2515CameraProto.h"
#include "OPDRawHdIsp.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSSE3__)
#include <tmmintrin.h>
#endif

namespace opd2515_picture {

using namespace opd2515_hd;
using opd2515_cam::kCamPictureColours;
using opd2515_cam::kCamPicturePixels;
using opd2515_cam::kCamPictureSharp;
using opd2515_cam::kCamPictureTime;

// ---------------------------------------------------------------------------------------------------------------------
// The curve of opd2515_isp::hd::initHdIspState(), sRGB with a little more contrast: linear, 14 bit -> 12 bit (4080 = white)

constexpr uint32_t kCurveSize = 7168u;     // single steps up to a quarter of white, then of 4
constexpr int32_t  kCodeWhite = 4080;      // 255 * 16

static inline uint32_t curveIndex(uint32_t x) { return x < 3072u + (x >> 2) ? x : 3072u + (x >> 2); }

static inline double curveOf(double x) {   // 0..1
    const double s = x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055;
    return s - 0.032 * std::sin(2.0 * 3.14159265358979323846 * s);
}

static inline void buildCurve(uint16_t curve[kCurveSize]) {
    for (uint32_t i = 0u; i < kCurveSize; ++i) {
        const double x = std::min(1.0, (i < 4096u ? i : (i - 3072u) * 4.0 + 1.5) / kWhite);
        curve[i] = static_cast<uint16_t>(std::lround(curveOf(x) * kCodeWhite));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Noise

// Variance of a sensor value at 10 bits: x * gain / electrons + (read * gain)^2. Typical for pixels of this size, not taken from
// the maker of these sensors; the scale that is measured in the picture corrects it.
constexpr double kElectrons = 6.0;         // for one step at gain 1
constexpr double kReadNoise = 0.35;        // steps at gain 1
constexpr double kLumaShare = 0.80;        // noise of the finished luma to that of one green pixel

constexpr uint32_t kNoiseBins = 64u;       // luma, 12 bit >> 6

struct NoiseTable {
    uint16_t of[kNoiseBins][2];            // of the luma in 12-bit steps, Q3, and 2^19 / that
};

// The curve read backwards, for the middle of each bin: linear light, and how steep the curve is there.
struct Backwards { double light[kNoiseBins], slope[kNoiseBins]; };

static inline void buildBackwards(Backwards *t) {
    for (uint32_t i = 0u; i < kNoiseBins; ++i) {
        const double code = std::min(0.995, (i * 64.0 + 32.0) / 3506.0);
        double lo = 0.0, hi = 1.0;
        for (int k = 0; k < 40; ++k) (curveOf((lo + hi) / 2.0) < code ? lo : hi) = (lo + hi) / 2.0;
        const double d = std::min(0.001, lo / 2.0);
        t->light[i] = lo;
        t->slope[i] = (curveOf(lo + d) - curveOf(lo - d)) / (2.0 * d);
    }
}

static inline void buildNoise(NoiseTable *t, const Backwards &back, double gain, double scale) {
    for (uint32_t i = 0u; i < kNoiseBins; ++i) {
        const double slope = back.slope[i], steps = back.light[i] * 959.0, var = steps * gain / kElectrons + kReadNoise * gain * kReadNoise * gain + 0.08;
        const double s = std::sqrt(var) / 959.0 * slope * 3506.0 * kLumaShare * scale;
        const double q = std::min(4000.0, std::max(24.0, s * 8.0));       // at least 3 of 4096: less than one step of the sensor
        t->of[i][0] = static_cast<uint16_t>(q);
        t->of[i][1] = static_cast<uint16_t>(524288.0 / q);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Settings of one frame

struct Frame {
    uint32_t   parts;                      // CamPicture
    uint16_t   curve[kCurveSize];
    NoiseTable noise;
    bool       shaded;                     // the corners are raised, `corners` says how much more noise that makes
    uint16_t   corners[kMeshH][kMeshW];    // factor, Q8. Columns run along the finished line, rows from line to line
    bool       fresh;                      // there is no last picture
    int32_t    least;                      // smallest weight of a new picture, of 256
    uint16_t   rest[256];                  // noise that is left after averaging with that weight, Q8
};

static inline void buildRest(uint16_t rest[256]) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        const double w = i / 255.0;        // between 1/n of n pictures and the steady state w / (2 - w)
        rest[i] = static_cast<uint16_t>(std::lround(256.0 * std::sqrt(w * (0.65 + 0.35 * w))));
    }
}

// One row of that grid at line `l` of `lines`, `n` values.
static inline void cornerRow(const uint16_t f[kMeshH][kMeshW], uint32_t l, uint32_t lines, uint32_t n, uint16_t *__restrict out) {
    const uint32_t t = l * (kMeshH - 1u) * 256u / (lines - 1u), j = std::min(t >> 8, kMeshH - 2u), part = t - (j << 8);
    int32_t node[kMeshW];
    for (uint32_t i = 0u; i < kMeshW; ++i) node[i] = static_cast<int32_t>(f[j][i] * (256u - part) + f[j + 1u][i] * part);
    for (uint32_t i = 0u; i + 1u < kMeshW; ++i) {
        const uint32_t from = n * i / (kMeshW - 1u), to = n * (i + 1u) / (kMeshW - 1u);
        const int32_t step = (node[i + 1u] - node[i]) / static_cast<int32_t>(to - from), first = node[i] + 128;
        for (uint32_t k = 0u; k < to - from; ++k) out[from + k] = static_cast<uint16_t>((first + step * static_cast<int32_t>(k)) >> 8);
    }
}

// How far something may be off, in the units of weigh(), and how much of it is needed for a whole new picture.
constexpr int16_t kApartFrom = 37, kApartSlope = 14;       // still: 24 to 34
constexpr int16_t kShiftFrom = 13, kShiftSlope = 22;       // still: around 0, spread 5
constexpr int16_t kColourFrom = 65, kColourSlope = 8;
constexpr int32_t kLumaReach = 22, kLumaReachMost = 2600;  // neighbours within 2.7 times the noise count
constexpr int32_t kColourReach = 26, kColourReachMost = 1500;
constexpr int16_t kCore = 10, kCoreAlone = 32, kSharpen = 44, kFineMost = 420, kBeside = 40;
constexpr int16_t kOddPixel = 220;                         // 14 bit, 1.3 % of white

// Last picture, and how much of it was new for each 2x2 pixels. In line order. Two of them: slices read one and write the other.
struct Past {
    std::unique_ptr<int16_t[]> luma;       // lineLen * lineCount, 12 bit
    std::unique_ptr<int16_t[]> chroma;     // Cb row, Cr row of every pair, lineLen / 2 each
    std::unique_ptr<uint8_t[]> weight;     // of the newest picture, 255 = all
};

constexpr uint32_t kPadC    = 16u;         // columns in front of and behind a line that repeat the edge
constexpr uint32_t kRowLen  = kMaxLine + 2u * kPadC;
constexpr uint32_t kPairLen = kMaxLine / 2u + 2u * kPadC;

struct Scratch {
    alignas(64) int16_t  rgb[3][kRowLen];
    alignas(64) uint16_t code[2][3][kRowLen];
    // Rings, by pair & 3 or & 7. Two lines of luma, or one row of each chroma, to a pair.
    alignas(64) int16_t  y[4][2][kRowLen];                             // of this frame
    alignas(64) int16_t  c[4][2][kPairLen];
    alignas(64) int16_t  apart[4][kPairLen];                           // |this - last|, mean of 2x2
    alignas(64) int16_t  shift[4][kPairLen];                           // this - last, the same
    alignas(64) int16_t  apartC[4][kPairLen];
    alignas(64) int16_t  ty[8][2][kRowLen];                            // after time
    alignas(64) int16_t  tc[8][2][kPairLen];
    alignas(64) int16_t  left[8][kPairLen];                            // noise that is left after time, per 2x2, 12-bit steps Q3
    alignas(64) int16_t  sy[4][2][kRowLen];                            // luma after the neighbours
    alignas(64) uint16_t inverse[kPairLen];                            // of the expected noise, per 2x2
    alignas(64) uint16_t corner[kPairLen];                             // a row of Frame::corners
    alignas(64) int16_t  sum[3][kPairLen];
    alignas(64) int16_t  rowA[kRowLen], rowB[kRowLen];
    alignas(64) int16_t  measured[kPairLen];
    alignas(64) uint8_t  weight[kPairLen];
    alignas(64) uint8_t  line[2][kRowLen], uv[kRowLen];
    int32_t  yTag[4], apartTag[4], timeTag[8], softTag[4];             // which pair a slot holds, -1: none
    uint32_t histogram[64];                                            // of the differences to the last picture, see weigh()
};

// ---------------------------------------------------------------------------------------------------------------------
// Row kernels. Whole vectors: up to eleven values behind a line are written too, and belong to nobody.

static inline void repeatEdges(int16_t *row, uint32_t n) {
    for (uint32_t i = 1u; i <= kPadC; ++i) { row[-static_cast<ptrdiff_t>(i)] = row[0]; row[n + i - 1u] = row[n - 1u]; }
}

static inline void codeRow(const uint16_t *curve, const int16_t *__restrict in, uint32_t n, uint16_t *__restrict out) {
    alignas(64) uint16_t at[kRowLen];
    for (uint32_t i = 0u; i < n; ++i) {
        const uint16_t v = static_cast<uint16_t>(in[i]), coarse = static_cast<uint16_t>(3072u + (v >> 2));
        at[i] = v < coarse ? v : coarse;   // curveIndex()
    }
    for (uint32_t i = 0u; i < n; ++i) out[i] = curve[at[i]];
}

// BT.709, without the 16 and the 128 of the video range.
static inline void lumaLine(const uint16_t *__restrict r, const uint16_t *__restrict g, const uint16_t *__restrict b, uint32_t n, int16_t *__restrict y) {
    for (uint32_t i = 0u; i < n; ++i) y[i] = static_cast<int16_t>((47u * r[i] + 157u * g[i] + 16u * b[i] + 128u) >> 8);
}
static inline void chromaLine(const uint16_t a[3][kRowLen], const uint16_t b[3][kRowLen], uint32_t half, int16_t *__restrict cb, int16_t *__restrict cr) {
    const uint16_t *__restrict ra = a[0], *__restrict ga = a[1], *__restrict ba = a[2];
    const uint16_t *__restrict rb = b[0], *__restrict gb = b[1], *__restrict bb = b[2];
    for (uint32_t i = 0u; i < half; ++i) {
        const int32_t r = ra[2u * i] + ra[2u * i + 1u] + rb[2u * i] + rb[2u * i + 1u];
        const int32_t g = ga[2u * i] + ga[2u * i + 1u] + gb[2u * i] + gb[2u * i + 1u];
        const int32_t u = ba[2u * i] + ba[2u * i + 1u] + bb[2u * i] + bb[2u * i + 1u];
        cb[i] = static_cast<int16_t>((112 * u - 26 * r - 86 * g + 512) >> 10);
        cr[i] = static_cast<int16_t>((112 * r - 102 * g - 10 * u + 512) >> 10);
    }
}

// Difference to the last picture, for each 2x2: how large, and which way on the whole.
static inline void apartRow(const int16_t *__restrict a0, const int16_t *__restrict a1, const int16_t *__restrict b0, const int16_t *__restrict b1,
                            uint32_t half, int16_t *__restrict apart, int16_t *__restrict shift) {
    for (uint32_t i = 0u; i < half; ++i) {
        const int16_t p = static_cast<int16_t>(a0[2u * i] - b0[2u * i]), q = static_cast<int16_t>(a0[2u * i + 1u] - b0[2u * i + 1u]);
        const int16_t r = static_cast<int16_t>(a1[2u * i] - b1[2u * i]), s = static_cast<int16_t>(a1[2u * i + 1u] - b1[2u * i + 1u]);
        const int16_t ap = p < 0 ? static_cast<int16_t>(-p) : p, aq = q < 0 ? static_cast<int16_t>(-q) : q;
        const int16_t ar = r < 0 ? static_cast<int16_t>(-r) : r, as = s < 0 ? static_cast<int16_t>(-s) : s;
        const uint16_t sum = static_cast<uint16_t>(static_cast<uint16_t>(ap + aq + ar + as) >> 2);
        apart[i] = static_cast<int16_t>(sum < 1023u ? sum : static_cast<uint16_t>(1023u));
        const int16_t d = static_cast<int16_t>((p + q + r + s) >> 2);
        shift[i] = d > 1023 ? static_cast<int16_t>(1023) : (d < -1023 ? static_cast<int16_t>(-1023) : d);
    }
}
static inline void apartColours(const int16_t *__restrict u, const int16_t *__restrict v, const int16_t *__restrict hu, const int16_t *__restrict hv,
                                uint32_t half, int16_t *__restrict apart) {
    for (uint32_t i = 0u; i < half; ++i) {
        const int16_t a = static_cast<int16_t>(u[i] - hu[i]), b = static_cast<int16_t>(v[i] - hv[i]);
        const int16_t s = static_cast<int16_t>((a < 0 ? -a : a) + (b < 0 ? -b : b));
        apart[i] = s < 1023 ? s : static_cast<int16_t>(1023);
    }
}

// (a * b) / 32768, rounded. One instruction on the tablet; all three ways give the same numbers.
static inline S16x8 mulRound(S16x8 a, S16x8 b) {
#if defined(__aarch64__)
    return reinterpret_cast<S16x8>(vqrdmulhq_s16(reinterpret_cast<int16x8_t>(a), reinterpret_cast<int16x8_t>(b)));
#elif defined(__SSSE3__)
    return reinterpret_cast<S16x8>(_mm_mulhrs_epi16(reinterpret_cast<__m128i>(a), reinterpret_cast<__m128i>(b)));
#else
    S16x8 r;
    for (int i = 0; i < 8; ++i) r[i] = static_cast<int16_t>((static_cast<int32_t>(a[i]) * b[i] + 0x4000) >> 15);
    return r;
#endif
}
static inline S16x8 all(int16_t v) { return S16x8{} + v; }
static inline S16x8 least(S16x8 a, S16x8 b) { return (a < b) ? a : b; }
static inline S16x8 most(S16x8 a, S16x8 b) { return (a > b) ? a : b; }
static inline S16x8 size(S16x8 a) { return most(a, -a); }
static inline S16x8 bytesAt(const uint8_t *p) { return __builtin_convertvector(loadV<U8x8>(p), S16x8); }

// One neighbour: it counts fully up to half of the limit, then less, and not at all from the limit on.
static inline S16x8 pull(const int16_t *neighbour, S16x8 v, S16x8 limit) {
    const S16x8 d = loadV<S16x8>(neighbour) - v, a = size(d);
    const S16x8 t = most(least(limit - a, a), S16x8{}), sign = d >> 15;
    return (t ^ sign) - sign;
}

// ---------------------------------------------------------------------------------------------------------------------
// One slice of a frame. Its unit is the pair of lines, which share a row of chroma.

class PictureSlice {
public:
    PictureSlice(const HdPlan &plan, const HdFrame &hd, HdScratch *hs, const Frame &f, const Past &last, Past *next, Scratch *s)
        : p_(plan), f_(f), last_(last), next_(next), s_(s), lines_(plan, hd, hs), n_(plan.lineLen), half_(plan.lineLen / 2u),
          pairs_(static_cast<int32_t>(plan.lineCount / 2u)), soft_((f.parts & kCamPictureTime) != 0u) {
        for (int32_t &t : s->yTag) t = -1;
        for (int32_t &t : s->apartTag) t = -1;
        for (int32_t &t : s->timeTag) t = -1;
        for (int32_t &t : s->softTag) t = -1;
        std::memset(s->histogram, 0, sizeof(s->histogram));
    }

    void render(uint32_t slice, uint32_t slices, uint8_t *dstY, uint32_t strideY, uint8_t *dstUV, uint32_t strideUV) {
        first_ = static_cast<int32_t>(static_cast<uint32_t>(pairs_) * slice / slices);
        end_   = static_cast<int32_t>(static_cast<uint32_t>(pairs_) * (slice + 1u) / slices);
        for (int32_t k = first_; k < end_; ++k) {
            finishLuma(k);
            finishColours(k);
            put(static_cast<uint32_t>(k), dstY, strideY, dstUV, strideUV);
        }
    }

private:
    int32_t inside(int32_t k) const { return k < 0 ? 0 : (k >= pairs_ ? pairs_ - 1 : k); }
    size_t lumaAt(int32_t k, uint32_t i) const { return static_cast<size_t>(static_cast<uint32_t>(k) * 2u + i) * n_; }
    size_t pairAt(int32_t k) const { return static_cast<size_t>(static_cast<uint32_t>(k)) * half_; }

    // Luma and chroma of a pair of lines of this frame.
    uint32_t make(int32_t k) {
        const uint32_t slot = static_cast<uint32_t>(k) & 3u;
        if (s_->yTag[slot] == k) return slot;
        s_->yTag[slot] = k;
        int16_t *const rgb[3] = { s_->rgb[0], s_->rgb[1], s_->rgb[2] };
        for (uint32_t i = 0u; i < 2u; ++i) {
            lines_.linearLine(static_cast<uint32_t>(k) * 2u + i, rgb);
            for (uint32_t c = 0u; c < 3u; ++c) codeRow(f_.curve, s_->rgb[c], n_, s_->code[i][c]);
            lumaLine(s_->code[i][0], s_->code[i][1], s_->code[i][2], n_, s_->y[slot][i] + kPadC);
        }
        chromaLine(s_->code[0], s_->code[1], half_, s_->c[slot][0] + kPadC, s_->c[slot][1] + kPadC);
        return slot;
    }

    // Difference to the last picture.
    uint32_t compare(int32_t k) {
        const uint32_t slot = static_cast<uint32_t>(k) & 3u;
        if (s_->apartTag[slot] == k) return slot;
        s_->apartTag[slot] = k;
        const uint32_t a = make(k);
        const int16_t *y = last_.luma.get() + lumaAt(k, 0u), *c = last_.chroma.get() + 2u * pairAt(k);
        apartRow(s_->y[a][0] + kPadC, s_->y[a][1] + kPadC, y, y + n_, half_, s_->apart[slot] + kPadC, s_->shift[slot] + kPadC);
        apartColours(s_->c[a][0] + kPadC, s_->c[a][1] + kPadC, c, c + half_, half_, s_->apartC[slot] + kPadC);
        repeatEdges(s_->apart[slot] + kPadC, half_);
        repeatEdges(s_->shift[slot] + kPadC, half_);
        repeatEdges(s_->apartC[slot] + kPadC, half_);
        return slot;
    }

    // Noise expected in a pair of lines: `sigma`, and its inverse in s_->inverse. Once for 4x2 pixels.
    void expectNoise(int32_t k, uint32_t slotY, int16_t *__restrict sigma) {
        const int16_t *__restrict y0 = s_->y[slotY][0] + kPadC, *__restrict y1 = s_->y[slotY][1] + kPadC;
        uint16_t *__restrict inv = s_->inverse;
        for (uint32_t i = 0u; i < half_; i += 2u) {
            const uint32_t bin = static_cast<uint32_t>(y0[2u * i] + y0[2u * i + 2u] + y1[2u * i + 1u] + y1[2u * i + 3u]) >> 8;
            sigma[i] = sigma[i + 1u] = static_cast<int16_t>(f_.noise.of[bin][0]);
            inv[i] = inv[i + 1u] = f_.noise.of[bin][1];
        }
        if (!f_.shaded) return;
        const uint16_t *__restrict more = s_->corner;
        cornerRow(f_.corners, static_cast<uint32_t>(k), static_cast<uint32_t>(pairs_), half_, s_->corner);
        for (uint32_t i = 0u; i < half_; ++i) {
            const uint32_t v = (static_cast<uint32_t>(sigma[i]) * more[i]) >> 8;
            sigma[i] = static_cast<int16_t>(v < 8000u ? v : 8000u);
            inv[i]   = static_cast<uint16_t>(static_cast<float>(inv[i]) * 256.0f / static_cast<float>(more[i]));
        }
    }

    // Average with the last pictures.
    uint32_t settle(int32_t k) {
        const uint32_t slot = static_cast<uint32_t>(k) & 7u;
        if (s_->timeTag[slot] == k) return slot;
        s_->timeTag[slot] = k;
        const uint32_t now = make(k);
        int16_t *left = s_->left[slot] + kPadC;
        expectNoise(k, now, left);
        const bool own = k >= first_ && k < end_;
        if (!(f_.parts & kCamPictureTime) || f_.fresh) {
            for (uint32_t i = 0u; i < 2u; ++i) {
                std::memcpy(s_->ty[slot][i] + kPadC, s_->y[now][i] + kPadC, n_ * sizeof(int16_t));
                std::memcpy(s_->tc[slot][i] + kPadC, s_->c[now][i] + kPadC, half_ * sizeof(int16_t));
            }
            if (own) std::memset(next_->weight.get() + pairAt(k), 255, half_);
        } else {
            weigh(k);
            const int16_t *y = last_.luma.get() + lumaAt(k, 0u), *c = last_.chroma.get() + 2u * pairAt(k);
            for (uint32_t i = 0u; i < 2u; ++i) {
                blendLuma(s_->y[now][i] + kPadC, y + i * n_, s_->weight, half_, s_->ty[slot][i] + kPadC);
                blendColour(s_->c[now][i] + kPadC, c + i * half_, s_->weight, half_, s_->tc[slot][i] + kPadC);
            }
            for (uint32_t i = 0u; i < half_; ++i) left[i] = static_cast<int16_t>((left[i] * f_.rest[s_->weight[i]]) >> 8);
            if (own) std::memcpy(next_->weight.get() + pairAt(k), s_->weight, half_);
        }
        if (own) {
            for (uint32_t i = 0u; i < 2u; ++i) {
                std::memcpy(next_->luma.get() + lumaAt(k, i), s_->ty[slot][i] + kPadC, n_ * sizeof(int16_t));
                std::memcpy(next_->chroma.get() + 2u * pairAt(k) + i * half_, s_->tc[slot][i] + kPadC, half_ * sizeof(int16_t));
            }
        }
        for (uint32_t i = 0u; i < 2u; ++i) {
            repeatEdges(s_->ty[slot][i] + kPadC, n_);
            repeatEdges(s_->tc[slot][i] + kPadC, half_);
        }
        repeatEdges(left, half_);
        return slot;
    }

    // Weight of the new picture for each 2x2: small where only noise is different in the 10x6 pixels around it.
    void weigh(int32_t k) {
        const uint32_t a = compare(inside(k - 1)), b = compare(k), c = compare(inside(k + 1));
        const uint32_t wide = half_ + 2u * kPadC;
        addRows(s_->apart[a], s_->apart[b], s_->apart[c], wide, s_->sum[0]);
        addRows(s_->shift[a], s_->shift[b], s_->shift[c], wide, s_->sum[1]);
        addRows(s_->apartC[a], s_->apartC[b], s_->apartC[c], wide, s_->sum[2]);
        const int16_t *pa = s_->sum[0] + kPadC, *pd = s_->sum[1] + kPadC, *pc = s_->sum[2] + kPadC;
        const uint8_t *old = last_.weight.get() + pairAt(k);
        auto five = [](const int16_t *p) {
            return loadV<S16x8>(p - 2) + loadV<S16x8>(p - 1) + loadV<S16x8>(p) + loadV<S16x8>(p + 1) + loadV<S16x8>(p + 2);
        };
        for (uint32_t i = 0u; i < half_; i += 8u) {
            // 15 places. A mean difference as large as the noise of one pixel is 30.
            const S16x8 one = reinterpret_cast<S16x8>(loadV<U16x8>(s_->inverse + i));
            const S16x8 apart = mulRound(five(pa + i), one), shift = mulRound(size(five(pd + i)), one), colour = mulRound(five(pc + i), one);
            storeV(s_->measured + i, apart);
            S16x8 move = (least(apart, all(200)) - kApartFrom) * kApartSlope;
            move = most(move, (least(shift, all(200)) - kShiftFrom) * kShiftSlope);
            move = most(move, (least(colour, all(200)) - kColourFrom) * kColourSlope);
            const U16x8 o = __builtin_convertvector(loadV<U8x8>(old + i), U16x8);
            const S16x8 calm = reinterpret_cast<S16x8>(o - ((o * o) >> 9));      // 1, 1/2, 3/8 ...: about 1/n for the n-th picture
            const S16x8 v = least(most(most(move, calm), all(static_cast<int16_t>(f_.least))), all(255));
            storeV(s_->weight + i, __builtin_convertvector(v, U8x8));
        }
        if (k >= first_ && k < end_) {
            // Where the sensor is at its end there is no noise, and nothing to learn.
            const int16_t *y = s_->y[static_cast<uint32_t>(k) & 3u][0] + kPadC;
            for (uint32_t i = static_cast<uint32_t>(k) % 8u; i < half_; i += 8u) {
                if (y[2u * i] < 120 || y[2u * i] > 3100) continue;
                const int16_t bin = s_->measured[i];
                s_->histogram[bin < 63 ? bin : 63]++;
            }
        }
    }

    static void addRows(const int16_t *__restrict a, const int16_t *__restrict b, const int16_t *__restrict c, uint32_t n, int16_t *__restrict out) {
        for (uint32_t i = 0u; i < n; ++i) out[i] = static_cast<int16_t>(a[i] + b[i] + c[i]);
    }
    // b + (a - b) * w, 255 is all of it.
    static S16x8 blend(S16x8 a, S16x8 b, S16x8 w16) { return b + mulRound((a - b) << 3, w16); }
    static S16x8 share(const uint8_t *w) { const S16x8 v = bytesAt(w); return (v + (v >> 7)) << 4; }
    static void blendLuma(const int16_t *a, const int16_t *b, const uint8_t *w, uint32_t half, int16_t *out) {
        for (uint32_t i = 0u; i < half; i += 8u) {
            const S16x8 v = share(w + i);
            storeV(out + 2u * i, blend(loadV<S16x8>(a + 2u * i), loadV<S16x8>(b + 2u * i), __builtin_shufflevector(v, v, 0, 0, 1, 1, 2, 2, 3, 3)));
            storeV(out + 2u * i + 8u, blend(loadV<S16x8>(a + 2u * i + 8u), loadV<S16x8>(b + 2u * i + 8u), __builtin_shufflevector(v, v, 4, 4, 5, 5, 6, 6, 7, 7)));
        }
    }
    static void blendColour(const int16_t *a, const int16_t *b, const uint8_t *w, uint32_t half, int16_t *out) {
        for (uint32_t i = 0u; i < half; i += 8u) storeV(out + i, blend(loadV<S16x8>(a + i), loadV<S16x8>(b + i), share(w + i)));
    }

    // Luma against its 8 nearest neighbours.
    uint32_t soften(int32_t k) {
        const uint32_t slot = static_cast<uint32_t>(k) & 3u;
        if (s_->softTag[slot] == k) return slot;
        s_->softTag[slot] = k;
        const uint32_t here = settle(k);
        if (!soft_) {
            std::memcpy(s_->sy[slot], s_->ty[here], sizeof(s_->sy[slot]));
            return slot;
        }
        const uint32_t up = settle(inside(k - 1)), down = settle(inside(k + 1));
        const int16_t *row[4] = { s_->ty[up][k == 0 ? 0 : 1], s_->ty[here][0], s_->ty[here][1], s_->ty[down][k == pairs_ - 1 ? 1 : 0] };
        int16_t *__restrict limit = s_->rowA;
        const int16_t *__restrict left = s_->left[here] + kPadC;
        for (uint32_t i = 0u; i < half_; ++i) {
            const int32_t v = (left[i] * kLumaReach) >> 6;
            limit[2u * i] = limit[2u * i + 1u] = static_cast<int16_t>(v < kLumaReachMost ? v : kLumaReachMost);
        }
        for (uint32_t i = 0u; i < 2u; ++i) {
            softenRow(row[i] + kPadC, row[i + 1u] + kPadC, row[i + 2u] + kPadC, limit, n_, s_->sy[slot][i] + kPadC);
            repeatEdges(s_->sy[slot][i] + kPadC, n_);
        }
        return slot;
    }
    static void softenRow(const int16_t *a, const int16_t *b, const int16_t *c, const int16_t *limit, uint32_t n, int16_t *out) {
        for (uint32_t x = 0u; x < n; x += 8u) {
            const S16x8 v = loadV<S16x8>(b + x), l = loadV<S16x8>(limit + x);
            const S16x8 sum = pull(a + x - 1, v, l) + pull(a + x, v, l) + pull(a + x + 1, v, l) + pull(b + x - 1, v, l) + pull(b + x + 1, v, l) +
                              pull(c + x - 1, v, l) + pull(c + x, v, l) + pull(c + x + 1, v, l);
            storeV(out + x, v + mulRound(sum, all(3641)));      // 1/9
        }
    }

    const int16_t *softRow(int32_t l) {
        const int32_t last = pairs_ * 2 - 1;
        l = l < 0 ? 0 : (l > last ? last : l);
        return s_->sy[soften(l >> 1)][l & 1] + kPadC;
    }

    // The two finished lines of luma, 8 bit.
    void finishLuma(int32_t k) {
        for (int32_t i = 0; i < 2; ++i) {
            const int32_t l = k * 2 + i;
            if (!(f_.parts & kCamPictureSharp)) {
                toBytes(softRow(l), n_, s_->line[i]);
                continue;
            }
            const int16_t *a = softRow(l - 2), *b = softRow(l - 1), *c = softRow(l), *d = softRow(l + 1), *e = softRow(l + 2);
            const int16_t *__restrict left = s_->left[settle(k)] + kPadC;
            int16_t *__restrict core = s_->rowB;
            for (uint32_t x = 0u; x < half_; ++x) core[2u * x] = core[2u * x + 1u] = static_cast<int16_t>((left[x] * (soft_ ? kCore : kCoreAlone)) >> 7);
            sharpenRow(a, b, c, d, e, core, n_, s_->rowA, s_->line[i]);
        }
    }
    // 12 bit -> video range, 8 bit
    static U8x16 videoBytes(S16x8 a, S16x8 b, int16_t zero) {
        const S16x8 x = ((a + 8) >> 4) + zero, y = ((b + 8) >> 4) + zero;
        return reinterpret_cast<U8x16>(__builtin_shufflevector(reinterpret_cast<U8x16>(x), reinterpret_cast<U8x16>(y),
                                                               0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30));
    }
    static void toBytes(const int16_t *in, uint32_t n, uint8_t *out) {
        for (uint32_t x = 0u; x < n; x += 16u) storeV(out + x, videoBytes(most(loadV<S16x8>(in + x), all(0)), most(loadV<S16x8>(in + x + 8), all(0)), 16));
    }
    static void sharpenRow(const int16_t *a, const int16_t *b, const int16_t *c, const int16_t *d, const int16_t *e, const int16_t *core,
                           uint32_t n, int16_t *v, uint8_t *out) {
        for (int32_t x = -2; x < static_cast<int32_t>(n) + 2; x += 8) {
            const U16x8 mid = loadV<U16x8>(c + x);        // sixteen times 3506 is too much for a sign
            storeV(v + 2 + x, (loadV<U16x8>(a + x) + loadV<U16x8>(e + x) + ((loadV<U16x8>(b + x) + loadV<U16x8>(d + x) + mid) << 2) + (mid << 1) + 8) >> 4);
        }
        for (uint32_t x = 0u; x < n; x += 16u) {
            storeV(out + x, videoBytes(sharpened(b + x, c + x, d + x, core + x, v + x), sharpened(b + x + 8, c + x + 8, d + x + 8, core + x + 8, v + x + 8), 16));
        }
    }
    static S16x8 sharpened(const int16_t *b, const int16_t *c, const int16_t *d, const int16_t *core, const int16_t *v) {
        const U16x8 mid = loadV<U16x8>(v + 2);
        const S16x8 blur = reinterpret_cast<S16x8>((loadV<U16x8>(v) + loadV<U16x8>(v + 4) + ((loadV<U16x8>(v + 1) + loadV<U16x8>(v + 3) + mid) << 2) + (mid << 1) + 8) >> 4);
        const S16x8 here = loadV<S16x8>(c), up = loadV<S16x8>(b), down = loadV<S16x8>(d), left = loadV<S16x8>(c - 1), right = loadV<S16x8>(c + 1);
        const S16x8 low = least(least(least(up, down), least(left, right)), here) - kBeside;
        const S16x8 top = most(most(most(up, down), most(left, right)), here) + kBeside;
        const S16x8 fine = here - blur, sign = fine >> 15;
        const S16x8 more = (most(least(size(fine) - loadV<S16x8>(core), all(kFineMost)), all(0)) * kSharpen) >> 6;
        const S16x8 r = here + ((more ^ sign) - sign);
        return least(most(most(least(r, top), low), all(0)), all(3504));
    }

    // The finished row of chroma: Cb, Cr, Cb, Cr ... The twelve neighbours lie on rings up to 3 values (6 pixels) away.
    void finishColours(int32_t k) {
        const uint32_t here = settle(k);
        if (!(f_.parts & kCamPictureColours)) {
            joinColours(s_->tc[here][0] + kPadC, s_->tc[here][1] + kPadC, half_, s_->uv);
            return;
        }
        uint32_t at[7];
        for (int32_t i = -3; i <= 3; ++i) at[i + 3] = settle(inside(k + i));
        int16_t *__restrict limit = s_->rowA;
        const int16_t *__restrict left = s_->left[here] + kPadC;
        for (uint32_t x = 0u; x < half_; ++x) {
            const int32_t v = (left[x] * kColourReach) >> 6;
            limit[x] = static_cast<int16_t>(v < kColourReachMost ? v : kColourReachMost);
        }
        int16_t *const out[2] = { s_->sum[0], s_->sum[1] };
        for (uint32_t i = 0u; i < 2u; ++i) {
            const int16_t *r[7];
            for (uint32_t j = 0u; j < 7u; ++j) r[j] = s_->tc[at[j]][i] + kPadC;
            colourRow7(r, limit, half_, out[i]);
        }
        joinColours(out[0], out[1], half_, s_->uv);
    }
    static void colourRow7(const int16_t *const r[7], const int16_t *limit, uint32_t n, int16_t *out) {
        for (uint32_t x = 0u; x < n; x += 8u) {
            const S16x8 v = loadV<S16x8>(r[3] + x), l = loadV<S16x8>(limit + x);
            const S16x8 sum = pull(r[2] + x, v, l) + pull(r[4] + x, v, l) + pull(r[3] + x - 1, v, l) + pull(r[3] + x + 1, v, l) +
                              pull(r[1] + x - 2, v, l) + pull(r[1] + x + 2, v, l) + pull(r[5] + x - 2, v, l) + pull(r[5] + x + 2, v, l) +
                              pull(r[0] + x, v, l) + pull(r[6] + x, v, l) + pull(r[3] + x - 3, v, l) + pull(r[3] + x + 3, v, l);
            storeV(out + x, v + mulRound(sum, all(2521)));      // 1/13
        }
    }
    static void joinColours(const int16_t *u, const int16_t *v, uint32_t n, uint8_t *uv) {
        for (uint32_t x = 0u; x < n; x += 8u) {
            const S16x8 a = loadV<S16x8>(u + x), b = loadV<S16x8>(v + x);
            storeV(uv + 2u * x, videoBytes(__builtin_shufflevector(a, b, 0, 8, 1, 9, 2, 10, 3, 11), __builtin_shufflevector(a, b, 4, 12, 5, 13, 6, 14, 7, 15), 128));
        }
    }

    // The two lines and their chroma to their places in the picture, as HdSlice::renderPair() puts them.
    void put(uint32_t k, uint8_t *dstY, uint32_t strideY, uint8_t *dstUV, uint32_t strideUV) const {
        uint32_t at[2];
        for (uint32_t i = 0u; i < 2u; ++i) at[i] = p_.flipOrder ? (p_.lineCount - 1u - (k * 2u + i)) : (k * 2u + i);
        const uint32_t first = std::min(at[0], at[1]);
        if (!p_.upright) {
            for (uint32_t i = 0u; i < 2u; ++i) std::memcpy(dstY + static_cast<size_t>(at[i]) * strideY, s_->line[i], n_);
            std::memcpy(dstUV + static_cast<size_t>(first >> 1) * strideUV, s_->uv, n_);
            return;
        }
        const uint8_t *left = s_->line[at[0] < at[1] ? 0 : 1], *right = s_->line[at[0] < at[1] ? 1 : 0];
        uint8_t *y = dstY + p_.offX + first, *uv = dstUV + p_.offX + first;
        for (uint32_t i = 0u; i < n_; i += 2u, y += 2u * static_cast<size_t>(strideY), uv += strideUV) {
            y[0] = left[i];
            y[1] = right[i];
            y[strideY]      = left[i + 1u];
            y[strideY + 1u] = right[i + 1u];
            uv[0] = s_->uv[i];
            uv[1] = s_->uv[i + 1u];
        }
    }

    const HdPlan  &p_;
    const Frame   &f_;
    const Past    &last_;
    Past          *next_;
    Scratch       *s_;
    HdSlice        lines_;
    const uint32_t n_, half_;
    const int32_t  pairs_;
    const bool     soft_;
    int32_t        first_ = 0, end_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------------
// Everything one stream needs: 1.1 MiB, and two pictures of 6.4 MiB each at 1920x1080. On the heap.

class Picture {
public:
    Picture() {
        buildCurve(frame_.curve);
        buildRest(frame_.rest);
        buildBackwards(&back_);
    }

    // Once for every frame, before its slices; `hd` is as for renderHdSlice(), with the lens shading. True: the slices come from render(). False: from
    // renderHdSlice() with what is now in `hd`, because nothing else is wanted or there is no memory.
    bool begin(const HdPlan &plan, uint32_t parts, uint32_t sensorGainQ10, HdFrame *hd) {
        if (parts & kCamPicturePixels) hd->oddPixel = kOddPixel;
        used_ = (parts & (kCamPictureTime | kCamPictureColours | kCamPictureSharp)) != 0u && room(plan);
        if (!used_) {
            shown_ = false;
            return false;
        }
        const uint32_t key[6] = { plan.rawW, plan.rawH, plan.lineLen, plan.lineCount, plan.upright ? 1u : 0u, plan.flipLine ? 1u : 0u };
        if (std::memcmp(key, key_, sizeof(key)) != 0) { std::memcpy(key_, key, sizeof(key)); shown_ = false; }
        if (parts != frame_.parts) shown_ = false;     // the last picture may look different
        frame_.parts = parts;
        frame_.fresh = !shown_;
        const double gain = std::max(1.0, sensorGainQ10 / 1024.0);
        // The dimmer, the longer: 3 pictures in bright light, 12 in a dark room.
        frame_.least = static_cast<int32_t>(std::lround(256.0 / std::min(12.0, 3.0 + 2.2 * std::log2(gain))));
        buildNoise(&frame_.noise, back_, gain, scale_);
        frame_.shaded = hd->shading != nullptr;
        if (frame_.shaded) spreadNoise(plan, *hd->shading);
        return true;
    }

    // Slices write disjoint bytes and may run at the same time. `awb`: the sums for updateIspAwb().
    void render(const HdPlan &plan, const HdFrame &hd, uint32_t slice, HdScratch *hs, uint8_t *dstY, uint32_t strideY,
                uint8_t *dstUV, uint32_t strideUV, AwbAccum *awb, uint32_t slices = kHdSlices) {
        PictureSlice(plan, hd, hs, frame_, past_[now_], &past_[now_ ^ 1u], &scratch_[slice]).render(slice, slices, dstY, strideY, dstUV, strideUV);
        sampleHdAwb(plan, hd, slice, slices, awb);
    }

    // After all slices.
    void end(uint32_t slices = kHdSlices) {
        if (!used_) return;
        if (!frame_.fresh && (frame_.parts & kCamPictureTime)) learnNoise(slices);
        now_ ^= 1u;
        shown_ = true;
    }

    double noiseScale() const { return scale_; }

private:
    bool room(const HdPlan &plan) {
        const size_t luma = static_cast<size_t>(plan.lineLen) * plan.lineCount;
        if (luma == size_) return true;
        size_ = 0u;
        shown_ = false;
        for (Past &p : past_) {
            p.luma.reset(new (std::nothrow) int16_t[luma + 16u]());
            p.chroma.reset(new (std::nothrow) int16_t[luma / 2u + 16u]());
            p.weight.reset(new (std::nothrow) uint8_t[luma / 4u + 16u]());
            if (!p.luma || !p.chroma || !p.weight) return false;
        }
        size_ = luma;
        return true;
    }

    // Where the lens shading raises the picture it raises the noise too: with the root of the gain what comes from the light, with all of
    // it what comes from the sensor.
    void spreadNoise(const HdPlan &p, const ShadingMesh &mesh) {
        for (uint32_t j = 0u; j < kMeshH; ++j) for (uint32_t i = 0u; i < kMeshW; ++i) {
            // Place in the RAW frame, 0..1
            const uint32_t l = j * (p.lineCount - 1u) / (kMeshH - 1u), x = i * (p.lineLen - 1u) / (kMeshW - 1u);
            const double scale = p.quads ? 2.0 : 1.0;
            const double u = (p.oneToOne ? p.cropX + (p.flipLine ? p.lineLen - 1u - x : x) : (p.smpPos[x] + 1.5) * scale) / p.rawW;
            const double v = (p.oneToOne ? p.cropY + l : (p.linePos[l] + 1.5) * scale) / p.rawH;
            const uint16_t gain = mesh.gainQ12[1][std::min(kMeshH - 1u, static_cast<uint32_t>(v * (kMeshH - 1u) + 0.5))]
                                                 [std::min(kMeshW - 1u, static_cast<uint32_t>(u * (kMeshW - 1u) + 0.5))];
            frame_.corners[j][i] = static_cast<uint16_t>(std::lround(256.0 * std::pow(std::max(1.0, gain / 4096.0), 0.6)));
        }
    }

    // The quietest tenth of the picture shows nothing but noise, unless everything moves. So the measured noise falls at once and
    // rises slowly.
    void learnNoise(uint32_t slices) {
        uint32_t sum[64] = {}, all = 0u;
        for (uint32_t k = 0u; k < slices; ++k) for (uint32_t i = 0u; i < 64u; ++i) { sum[i] += scratch_[k].histogram[i]; all += scratch_[k].histogram[i]; }
        if (all < 64u) return;
        uint32_t seen = 0u, bin = 0u;
        while (bin < 63u && seen + sum[bin] < all / 10u) seen += sum[bin++];
        const double at = bin + (sum[bin] ? static_cast<double>(all / 10u - seen) / sum[bin] : 0.5);
        const double ratio = std::max(2.0, at) / kStillTenth;
        const double step = ratio < 1.0 ? std::max(0.8, 1.0 - 0.3 * (1.0 - ratio)) : std::min(1.01, 1.0 + 0.05 * (ratio - 1.0));
        scale_ = std::min(3.0, std::max(0.3, scale_ * step));
    }
    static constexpr double kStillTenth = 21.0;      // where the quietest tenth of a still picture lies, in the units of weigh()

    Frame    frame_ = {};
    Backwards back_;
    Past     past_[2];
    Scratch  scratch_[kHdSlices];
    size_t   size_ = 0u;
    uint32_t key_[6] = {};
    uint32_t now_ = 0u;
    bool     shown_ = false, used_ = false;
    double   scale_ = 1.0;
};

} // namespace opd2515_picture

#endif // OPD2515_PICTURE_H
