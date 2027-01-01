// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the setting camera.picture (OPDPicture.h) against the picture without it, on scenes whose faultless picture is known.
// They are drawn here, in linear light, and then taken by a model of the sensor: shot and read noise with its gain, broken pixels,
// 10 bits in the layout of the hardware. Nothing in them comes from a camera. "--table" prints what the test measures.
#include "../tools/tablet/OPDCamera/OPDPicture.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

using namespace opd2515_cam;
using namespace opd2515_picture;

static int gFail = 0;
static bool gTable = false;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); ++gFail; } \
} while (0)

constexpr uint32_t kTime = kCamPictureTime, kColours = kCamPictureColours, kSharp = kCamPictureSharp, kPixels = kCamPicturePixels;
constexpr uint32_t kQuiet = kTime | kColours, kUsual = kQuiet | kSharp | kPixels;

// ---- Scenes and sensor ----

using Rgb = std::array<double, 3>;

constexpr uint32_t kW = 704u, kH = 520u, kStride = 896u, kBlack = 64u;      // 640x480 of it are shown, one to one
constexpr uint32_t kOutW = 640u, kOutH = 480u, kCropX = 32u, kCropY = 20u;

struct Random {
    uint64_t s = 88172645463325252ULL;
    uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return static_cast<uint32_t>(s >> 32); }
    double flat() { return next() / 4294967296.0; }
    double normal() {      // from a table made by Box and Muller
        static const std::vector<float> table = [] {
            Random r;
            std::vector<float> t(1u << 16);
            for (float &v : t) v = static_cast<float>(std::sqrt(-2.0 * std::log(1.0 - r.flat())) * std::cos(6.283185307179586 * r.flat()));
            return t;
        }();
        return static_cast<double>(table[next() >> 16]);
    }
};

// 24 patches of a classic chart, sRGB values as its maker gives them.
constexpr uint8_t kChart[24][3] = {
    { 115, 82, 68 }, { 194, 150, 130 }, { 98, 122, 157 }, { 87, 108, 67 }, { 133, 128, 177 }, { 103, 189, 170 },
    { 214, 126, 44 }, { 80, 91, 166 }, { 193, 90, 99 }, { 94, 60, 108 }, { 157, 188, 64 }, { 224, 163, 46 },
    { 56, 61, 150 }, { 70, 148, 73 }, { 175, 54, 60 }, { 231, 199, 31 }, { 187, 86, 149 }, { 8, 133, 161 },
    { 243, 243, 242 }, { 200, 200, 200 }, { 160, 160, 160 }, { 122, 122, 121 }, { 85, 85, 85 }, { 52, 52, 52 },
};
static double linearOf(double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
static Rgb chartColour(uint32_t i) { return { linearOf(kChart[i][0] / 255.0), linearOf(kChart[i][1] / 255.0), linearOf(kChart[i][2] / 255.0) }; }

struct Image {
    std::vector<float> v = std::vector<float>(static_cast<size_t>(kW) * kH * 3u);
    float *at(uint32_t x, uint32_t y) { return v.data() + (static_cast<size_t>(y) * kW + x) * 3u; }
    const float *at(uint32_t x, uint32_t y) const { return v.data() + (static_cast<size_t>(y) * kW + x) * 3u; }
};

// Every pixel is the mean of 3x3 points over 1.4 pixels: about the blur of a lens in focus.
template <class F> static void drawInto(Image *image, const F &f, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    Image &m = *image;
    for (uint32_t y = y0; y < y1; ++y) for (uint32_t x = x0; x < x1; ++x) {
        double s[3] = {};
        for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
            const Rgb c = f(x + 0.5 + i * 0.47, y + 0.5 + j * 0.47);
            for (uint32_t k = 0u; k < 3u; ++k) s[k] += c[k];
        }
        for (uint32_t k = 0u; k < 3u; ++k) m.at(x, y)[k] = static_cast<float>(s[k] / 9.0);
    }
}
template <class F> static Image draw(const F &f) {
    Image m;
    drawInto(&m, f, 0u, 0u, kW, kH);
    return m;
}

struct Sensor {
    double gain = 1.0;
    double electrons = 4.5;                // for one of 1023 steps at gain 1
    double read = 0.5;                     // steps at gain 1
    uint32_t broken = 0u;                  // one of so many pixels is always bright or always dark
    double light = 1.0;
};

// Whether this pixel is broken: the same ones in every frame.
static int broken(const Sensor &s, uint32_t x, uint32_t y) {
    if (s.broken == 0u) return 0;
    uint32_t h = (x * 73856093u) ^ (y * 19349663u);
    h = (h ^ (h >> 13)) * 0x5bd1e995u;
    h ^= h >> 15;
    return h % s.broken == 0u ? ((h >> 16) & 1u ? 1 : -1) : 0;
}

static std::vector<uint8_t> take(const Image &m, const Sensor &s, Random *random) {
    std::vector<uint8_t> raw(static_cast<size_t>(kStride) * kH, 0u);
    const double full = 1023.0 - kBlack;
    for (uint32_t y = 0u; y < kH; ++y) for (uint32_t x = 0u; x < kW; ++x) {
        const float *c = m.at(x, y);
        const uint32_t site = (y & 1u) * 2u + (x & 1u);           // B Gb Gr R
        const uint32_t k = site == 0u ? 2u : (site == 3u ? 0u : 1u);
        // Green: the end of the sensor is white. It sees half as much of red and blue.
        double v = std::max(0.0, c[k] * s.light * (k == 1u ? 1.0 : 0.5) * full);
        v += random->normal() * std::sqrt(v * s.gain / s.electrons + s.read * s.gain * s.read * s.gain);
        const int bad = broken(s, x, y);
        if (bad != 0) v = bad > 0 ? full * 0.8 : 0.0;
        const uint32_t q = static_cast<uint32_t>(std::lround(std::min(1023.0, std::max(0.0, v + kBlack))));
        uint8_t *g = raw.data() + static_cast<size_t>(y) * kStride + x / 4u * 5u;
        g[x % 4u] = static_cast<uint8_t>(q >> 2);
        g[4] = static_cast<uint8_t>(g[4] | ((q & 3u) << (2u * (x % 4u))));
    }
    return raw;
}

// ---- Finished pictures ----

struct Nv12 {
    std::vector<uint8_t> y = std::vector<uint8_t>(kOutW * kOutH), uv = std::vector<uint8_t>(kOutW * kOutH / 2u);
};

// The scene as the picture should be: the same curve and the same conversion, nothing else.
static Nv12 ideal(const Image &m, const std::function<double(double)> &curve, double light = 1.0) {
    Nv12 p;
    std::vector<double> e(static_cast<size_t>(kOutW) * kOutH * 3u);
    for (uint32_t y = 0u; y < kOutH; ++y) for (uint32_t x = 0u; x < kOutW; ++x) {
        const float *c = m.at(x + kCropX, y + kCropY);
        double *q = e.data() + (static_cast<size_t>(y) * kOutW + x) * 3u;
        static constexpr double kMatrix[3][3] = { { 1331, -205, -102 }, { -128, 1280, -128 }, { -77, -205, 1306 } };
        for (uint32_t k = 0u; k < 3u; ++k) {
            double v = 0.0;
            for (uint32_t j = 0u; j < 3u; ++j) v += kMatrix[k][j] / 1024.0 * std::min(1.0, c[j] * light);
            q[k] = curve(std::min(1.0, std::max(0.0, v)));
        }
        p.y[y * kOutW + x] = static_cast<uint8_t>(std::lround(16.0 + 219.0 * (0.2126 * q[0] + 0.7152 * q[1] + 0.0722 * q[2])));
    }
    for (uint32_t y = 0u; y < kOutH / 2u; ++y) for (uint32_t x = 0u; x < kOutW / 2u; ++x) {
        double r = 0, g = 0, b = 0;
        for (uint32_t j = 0u; j < 2u; ++j) for (uint32_t i = 0u; i < 2u; ++i) {
            const double *q = e.data() + ((static_cast<size_t>(y) * 2u + j) * kOutW + x * 2u + i) * 3u;
            r += q[0] / 4; g += q[1] / 4; b += q[2] / 4;
        }
        const double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
        p.uv[y * kOutW + 2u * x]      = static_cast<uint8_t>(std::lround(128.0 + 224.0 * (b - l) / 1.8556));
        p.uv[y * kOutW + 2u * x + 1u] = static_cast<uint8_t>(std::lround(128.0 + 224.0 * (r - l) / 1.5748));
    }
    return p;
}

// The curve and the colour matrix of the camera extension, OPDCameraExtension.mm and OPDRawToNv12.h.
static double finished(double x) {
    const double s = x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055;
    return s - 0.032 * std::sin(6.283185307179586 * s);
}

// 640x480 of the small RAW frame, one to one. The camera offers no such HD format; it keeps the test short.
static void smallPlan(HdPlan *p) {
    std::memset(p, 0, sizeof(*p));
    p->rawW = kW; p->rawH = kH; p->rawStride = kStride; p->blackLevel = kBlack;
    p->dstW = p->fitW = p->cropW = p->lineLen = kOutW;
    p->dstH = p->cropH = p->lineCount = kOutH;
    p->cropX = kCropX; p->cropY = kCropY;
    p->oneToOne = true;
}

// One stream; parts = 0 is the picture without the setting.
struct Stream {
    std::unique_ptr<HdPipeline> hd = std::make_unique<HdPipeline>();
    std::unique_ptr<Picture> fine = std::make_unique<Picture>();
    opd2515_isp::IspState wb = {};

    Stream() {
        smallPlan(&hd->plan);
        wb.gainRQ10 = wb.gainBQ10 = 2u * kGreenGainQ10;
    }
    Nv12 show(const std::vector<uint8_t> &raw, uint32_t parts, double gain, uint32_t slices = kHdSlices) {
        Nv12 p;
        HdFrame f = hd->frame(raw.data(), wb);
        AwbAccum awb = {};
        const bool finer = fine->begin(hd->plan, parts, static_cast<uint32_t>(gain * 1024.0), &f);
        EXPECT_TRUE(finer == ((parts & (kQuiet | kSharp)) != 0u));
        for (uint32_t s = 0u; s < slices; ++s) {
            if (finer) fine->render(hd->plan, f, s, &hd->scratch[s], p.y.data(), kOutW, p.uv.data(), kOutW, &awb, slices);
            else renderHdSlice(hd->plan, f, s, slices, &hd->scratch[s], p.y.data(), kOutW, p.uv.data(), kOutW, &awb);
        }
        fine->end(slices);
        if (!(parts & kSharp)) {           // the camera extension sharpens it then as it does without the setting
            const std::vector<uint8_t> before = p.y;
            opd2515_isp::hd::ActiveRect all = {};
            all.fitW = kOutW;
            all.fitH = kOutH;
            opd2515_isp::hd::sharpenYPlaneSlice(before.data(), kOutW, p.y.data(), kOutW, all, 0u, kOutH);
        }
        return p;
    }
};

// ---- Measures ----

struct Box { uint32_t x, y, w, h; };       // in the finished picture

static double psnr(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, uint32_t div, Box k) {
    double s = 0.0;
    uint64_t n = 0u;
    for (uint32_t y = k.y / div; y < (k.y + k.h) / div; ++y) for (uint32_t x = k.x; x < k.x + k.w; ++x, ++n) {
        const double d = static_cast<double>(a[y * kOutW + x]) - b[y * kOutW + x];
        s += d * d;
    }
    return s == 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 * static_cast<double>(n) / s);
}

// Wang et al. 2004 with windows of 8x8 every 4 pixels, luma.
static double ssim(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, Box k) {
    double total = 0.0;
    uint32_t n = 0u;
    for (uint32_t y = k.y; y + 8u <= k.y + k.h; y += 4u) for (uint32_t x = k.x; x + 8u <= k.x + k.w; x += 4u, ++n) {
        double sa = 0, sb = 0, aa = 0, bb = 0, ab = 0;
        for (uint32_t j = 0u; j < 8u; ++j) for (uint32_t i = 0u; i < 8u; ++i) {
            const double p = a[(y + j) * kOutW + x + i], q = b[(y + j) * kOutW + x + i];
            sa += p; sb += q; aa += p * p; bb += q * q; ab += p * q;
        }
        const double ma = sa / 64, mb = sb / 64, va = aa / 64 - ma * ma, vb = bb / 64 - mb * mb, c = ab / 64 - ma * mb;
        total += (2 * ma * mb + 6.5025) * (2 * c + 58.5225) / ((ma * ma + mb * mb + 6.5025) * (va + vb + 58.5225));
    }
    return total / n;
}

static double deviation(const std::vector<uint8_t> &a, uint32_t step, uint32_t first, Box k) {
    double s = 0, q = 0;
    uint32_t n = 0u;
    for (uint32_t y = k.y; y < k.y + k.h; ++y) for (uint32_t x = k.x + first; x < k.x + k.w; x += step, ++n) { const double v = a[y * kOutW + x]; s += v; q += v * v; }
    return std::sqrt(std::max(0.0, q / n - s / n * s / n));
}
static double mean(const std::vector<uint8_t> &a, uint32_t step, uint32_t first, Box k) {
    double s = 0;
    uint32_t n = 0u;
    for (uint32_t y = k.y; y < k.y + k.h; ++y) for (uint32_t x = k.x + first; x < k.x + k.w; x += step, ++n) s += a[y * kOutW + x];
    return s / n;
}

// Spatial frequency, in cycles per pixel, where a nearly upright edge has half of its contrast left (ISO 12233, slanted edge), and
// how far the finished picture goes beyond the two sides of the edge, in percent of the step.
struct Edge { double mtf50, beyond; };
static Edge edge(const std::vector<uint8_t> &a, Box k) {
    // Line through the edge: centroid of the derivative in each row
    double sy = 0, sx = 0, syy = 0, sxy = 0;
    for (uint32_t j = 0u; j < k.h; ++j) {
        double w = 0, c = 0;
        for (uint32_t i = 1u; i < k.w; ++i) {
            const double d = std::fabs(static_cast<double>(a[(k.y + j) * kOutW + k.x + i]) - a[(k.y + j) * kOutW + k.x + i - 1u]), q = d * d;
            w += q; c += q * (i - 0.5);
        }
        const double x = c / std::max(1e-9, w);
        sy += j; sx += x; syy += static_cast<double>(j) * j; sxy += j * x;
    }
    const double slope = (k.h * sxy - sy * sx) / (k.h * syy - sy * sy), at = (sx - slope * sy) / k.h;
    constexpr int kBins = 256;             // quarter pixels, the edge in the middle
    double sum[kBins] = {}, n[kBins] = {};
    for (uint32_t j = 0u; j < k.h; ++j) for (uint32_t i = 0u; i < k.w; ++i) {
        const int b = static_cast<int>(std::floor((i - (at + slope * j)) * 4.0)) + kBins / 2;
        if (b >= 0 && b < kBins) { sum[b] += a[(k.y + j) * kOutW + k.x + i]; n[b] += 1.0; }
    }
    constexpr int kReach = 48;
    double e[2 * kReach + 1];
    for (int i = -kReach; i <= kReach; ++i) e[i + kReach] = sum[i + kBins / 2] / std::max(1.0, n[i + kBins / 2]);
    double lo = 0, hi = 0, most = 0, least = 255;
    for (int i = 0; i < 16; ++i) { lo += e[i] / 16; hi += e[2 * kReach - i] / 16; }
    for (double v : e) { most = std::max(most, v); least = std::min(least, v); }
    const double step = std::fabs(hi - lo);
    Edge r = { 0.0, 100.0 * std::max(most - std::max(lo, hi), std::min(lo, hi) - least) / step };
    double before = 1.0;
    for (double f = 0.0; f <= 1.0; f += 0.005) {
        double re = 0, im = 0;
        for (int i = 0; i < 2 * kReach; ++i) {
            const double window = 0.54 + 0.46 * std::cos(3.14159265 * (i + 0.5 - kReach) / kReach);
            re += (e[i + 1] - e[i]) * window * std::cos(6.2831853 * f * i / 4.0);
            im += (e[i + 1] - e[i]) * window * std::sin(6.2831853 * f * i / 4.0);
        }
        const double v = std::sqrt(re * re + im * im) / step;
        if (f > 0.0 && v < 0.5 && before >= 0.5) { r.mtf50 = f; return r; }
        before = v;
    }
    r.mtf50 = 1.0;
    return r;
}

// ---- Nothing moves ----

// A room: a plain wall with a gradient, a cloth with fine threads, a chart, a slanted edge, print, a dark corner.
constexpr Box kWall = { 24, 24, 176, 120 }, kEdge = { 440, 40, 60, 140 }, kDark = { 24, 340, 160, 110 }, kAll = { 0, 0, kOutW, kOutH };

static double cloth(double x, double y) { return 0.18 + 0.05 * std::sin(x * 1.05 + 0.4 * std::sin(y * 0.11)) * std::sin(y * 0.8) + 0.03 * std::sin((x + y) * 0.35); }

static Rgb room(double sx, double sy) {
    const double x = sx - kCropX, y = sy - kCropY;
    if (x >= 210 && x < 610 && y >= 210 && y < 460) {
        const double px = x - 206, py = y - 210;
        const uint32_t i = static_cast<uint32_t>(px / 66), j = static_cast<uint32_t>(py / 62);
        if (i < 6u && j < 4u && std::fmod(px, 66.0) > 5 && std::fmod(px, 66.0) < 61 && std::fmod(py, 62.0) > 5 && std::fmod(py, 62.0) < 57) {
            return chartColour(j * 6u + i);
        }
        return { 0.03, 0.03, 0.03 };
    }
    if (x >= 210 && x < 410 && y < 160) { const double v = cloth(x, y); return { v * 1.2, v, v * 0.7 }; }
    if (x >= 420 && x < 620 && y >= 20 && y < 200) { const double v = x - 470 - (y - 110) * 0.09 > 0 ? 0.55 : 0.10; return { v, v, v }; }
    if (x < 200 && y >= 330) { const double v = 0.012 + 0.010 * (std::fmod(x, 24.0) < 12 ? 1 : 0); return { v, v * 0.9, v * 0.8 }; }
    if (x < 200 && y >= 180 && y < 310) {                                         // print
        const bool ink = std::fmod(y, 9.0) < 5.5 && std::fmod(x * 1.3 + 3.0 * std::sin(y * 0.7), 5.0) < 2.2;
        const double v = ink ? 0.05 : 0.6;
        return { v, v, v * 0.95 };
    }
    const double v = 0.16 + 0.12 * x / 640.0 + 0.08 * y / 480.0;
    return { v * 1.05, v, v * 0.92 };
}
static const Image &roomImage() { static const Image m = draw(room); return m; }
static const Nv12 &roomIdeal() { static const Nv12 p = ideal(roomImage(), finished); return p; }

struct Look { double y, c, s, wall, wallC, dark; Edge e; };
static Look look(const Nv12 &p, const Nv12 &good) {
    Look r;
    r.y = psnr(p.y, good.y, 1u, kAll);
    r.c = psnr(p.uv, good.uv, 2u, kAll);
    r.s = ssim(p.y, good.y, kAll);
    double n = 0, nc = 0;                  // the wall has a gradient, so: small boxes
    for (uint32_t i = 0u; i < 8u; ++i) {
        const Box b = { kWall.x + i * 20u, kWall.y + 16u * (i % 4u), 16u, 16u }, c = { b.x, b.y / 2u, 16u, 16u };
        n += deviation(p.y, 1u, 0u, b) / 8;
        nc += (deviation(p.uv, 2u, 0u, c) + deviation(p.uv, 2u, 1u, c)) / 16;
    }
    r.wall = n;
    r.wallC = nc;
    r.dark = psnr(p.y, good.y, 1u, kDark);
    r.e = edge(p.y, kEdge);
    return r;
}
static void say(const char *what, const Look &l) {
    if (gTable) std::printf("%-24s luma %5.2f dB, colour %5.2f dB, SSIM %.3f, noise %.2f / %.2f, dark corner %5.2f dB, edge %.3f c/px, beyond it %4.1f %%\n",
                            what, l.y, l.c, l.s, l.wall, l.wallC, l.dark, l.e.mtf50, l.e.beyond);
}

using Raws = std::vector<std::vector<uint8_t>>;
static Raws roomRaws(uint32_t frames, const Sensor &s) {
    Raws r;
    Random random;
    for (uint32_t i = 0u; i < frames; ++i) r.push_back(take(roomImage(), s, &random));
    return r;
}
// The picture of the last frame. Only the average over time needs those before it.
static Nv12 last(const Raws &raws, uint32_t parts, double gain, double *scale = nullptr) {
    Stream st;
    Nv12 p;
    for (size_t i = (parts & kTime) ? 0u : raws.size() - 1u; i < raws.size(); ++i) p = st.show(raws[i], parts, gain);
    if (scale) *scale = st.fine->noiseScale();
    return p;
}

// Nothing moves: less noise, no less detail, and lines of half the height beside an edge.
static void testStill() {
    for (double gain : { 1.0, 4.0, 16.0 }) {
        const uint32_t parts[] = { 0u, kTime, kColours, kSharp, kQuiet, kUsual };
        const char *names[] = { "without", "time", "colours", "sharp", "time, colours", "all of them" };
        Sensor s;
        s.gain = gain;
        const Raws raws = roomRaws(16u, s);
        Look r[6];
        for (uint32_t i = 0u; i < 6u; ++i) {
            r[i] = look(last(raws, parts[i], gain), roomIdeal());
            char name[64];
            std::snprintf(name, sizeof(name), "x%-2.0f %s", gain, names[i]);
            say(name, r[i]);
        }
        EXPECT_TRUE(r[1].wall < 0.60 * r[0].wall && r[1].y > r[0].y && r[1].s > r[0].s && r[1].dark > r[0].dark + 3.0);
        EXPECT_TRUE(r[1].e.mtf50 >= r[0].e.mtf50 - 0.005);
        EXPECT_TRUE(r[2].wallC < 0.70 * r[0].wallC && r[2].c > r[0].c);
        EXPECT_TRUE(r[3].y > r[0].y + 2.0 && r[3].s > r[0].s && r[3].e.beyond < 6.0);
        EXPECT_TRUE(r[4].wall < 0.60 * r[0].wall && r[4].wallC < 0.35 * r[0].wallC);
        EXPECT_TRUE(r[5].wall < 0.65 * r[0].wall && r[5].e.mtf50 > r[0].e.mtf50 - 0.01 && r[5].e.beyond < 8.0 && r[5].y > r[0].y + 2.0 && r[5].s > r[0].s);
    }
}

// The noise of the real sensor is not known: a much quieter and a much noisier one than the table are found out.
static void testOtherSensor() {
    for (double factor : { 0.35, 2.5 }) {
        Sensor s;
        s.gain = 4.0;
        s.electrons /= factor;
        s.read *= std::sqrt(factor);
        double scale = 0;
        const Raws raws = roomRaws(factor > 1.0 ? 60u : 40u, s);
        const Look without = look(last(raws, 0u, 4.0), roomIdeal()), with = look(last(raws, kTime, 4.0, &scale), roomIdeal());
        if (gTable) std::printf("noise power x%.2f: found factor %.2f, wall %.2f -> %.2f, edge %.3f -> %.3f\n", factor, scale, without.wall, with.wall, without.e.mtf50, with.e.mtf50);
        EXPECT_TRUE(with.wall < 0.75 * without.wall && with.e.mtf50 >= without.e.mtf50 - 0.01);
        EXPECT_TRUE(factor < 1.0 ? scale < 0.95 : scale > 1.4);
    }
}

// ---- Things that move ----

static bool onBall(double x, double y, double cx) { return (x - cx) * (x - cx) + (y - 240.0) * (y - 240.0) < 50.0 * 50.0; }
static Rgb ball(double x, double y, double cx) {
    const double stripes = std::sin((x - cx) * 0.5) * std::sin((y - 240.0) * 0.4) > 0 ? 1.0 : 0.4;
    return { 0.45 * stripes, 0.22 * stripes, 0.10 * stripes };
}
template <class F> static Image withBall(const Image &base, double cx, const F &f) {
    Image m = base;
    drawInto(&m, f, static_cast<uint32_t>(std::max(0.0, cx - 54.0)), 186u, static_cast<uint32_t>(std::min<double>(kW, cx + 54.0)), 294u);
    return m;
}

struct Moving { double object, behind, rest; };     // dB: the ball, where it just was, the rest
static Moving moving(const Raws &raws, const Nv12 &good, uint32_t parts, double gain, double step, bool camera) {
    const Nv12 p = last(raws, parts, gain);
    if (camera) { const double y = psnr(p.y, good.y, 1u, kAll); return { y, y, psnr(p.uv, good.uv, 2u, kAll) }; }
    const uint32_t left = static_cast<uint32_t>(200.0 + step * (static_cast<double>(raws.size()) - 1.0)) - kCropX;
    const uint32_t wide = static_cast<uint32_t>(std::min(60.0, std::max(12.0, 3.0 * step)));
    return { psnr(p.y, good.y, 1u, { left - 34u, 240u - kCropY - 34u, 68u, 68u }), psnr(p.y, good.y, 1u, { left - 52u - wide, 200u - kCropY, wide, 80u }),
             psnr(p.y, good.y, 1u, { 20u, 20u, 160u, 120u }) };
}
// The average over time must cost nothing where something moves: no part is worse than in a single picture.
static void testMoving() {
    for (double step : { 0.5, 12.0 }) for (bool camera : { false, true }) {
        std::vector<Image> scenes;
        for (uint32_t i = 0u; i < 12u; ++i) {
            const double cx = 200.0 + step * i;
            scenes.push_back(camera ? draw([&](double x, double y) { return room(x + step * i * 0.7, y + step * i * 0.3); })
                                    : withBall(roomImage(), cx, [&](double x, double y) { return onBall(x, y, cx) ? ball(x, y, cx) : room(x, y); }));
        }
        const Nv12 good = ideal(scenes.back(), finished);
        for (double gain : { 2.0, 16.0 }) {
            Sensor s;
            s.gain = gain;
            Random random;
            Raws raws;
            for (const Image &m : scenes) raws.push_back(take(m, s, &random));
            const Moving a = moving(raws, good, 0u, gain, step, camera), b = moving(raws, good, kQuiet, gain, step, camera);
            if (gTable) {
                std::printf("x%-2.0f %s by %4.1f px (without, with): %s %5.2f %5.2f dB", gain, camera ? "the camera turns" : "a ball moves    ", step,
                            camera ? "luma" : "ball", a.object, b.object);
                if (!camera) std::printf(", behind it %5.2f %5.2f dB", a.behind, b.behind);
                std::printf(", %s %5.2f %5.2f dB\n", camera ? "colour" : "rest", a.rest, b.rest);
            }
            EXPECT_TRUE(b.object > a.object - 0.15 && b.behind > a.behind - 0.15 && b.rest > a.rest + (camera ? 0.0 : 5.0));
        }
    }
}

// A plain disc that is only a little brighter than the wall. Its trail would be a stain, not a ghost, so the mean counts.
static void testStain() {
    const Image wall = draw([](double, double) { return Rgb{ 0.2, 0.2, 0.2 }; });
    const double ways[][2] = { { 0.06, 1.0 }, { 0.06, 4.0 }, { 0.15, 4.0 } };
    for (const auto &way : ways) {
        const double more = way[0], step = way[1];
        std::vector<Image> scenes;
        for (uint32_t i = 0u; i < 16u; ++i) {
            const double cx = 200.0 + step * i, v = 0.2 * (1.0 + more);
            scenes.push_back(withBall(wall, cx, [&](double x, double y) { return onBall(x, y, cx) ? Rgb{ v, v, v } : Rgb{ 0.2, 0.2, 0.2 }; }));
        }
        for (double gain : { 2.0, 16.0 }) {
            double left = 0;
            Stream st;
            Random random;
            Sensor s;
            s.gain = gain;
            for (uint32_t i = 0u; i < 16u; ++i) {
                const Nv12 p = st.show(take(scenes[i], s, &random), kTime, gain);
                const uint32_t at = static_cast<uint32_t>(200.0 + step * i) - kCropX, wide = static_cast<uint32_t>(std::max(8.0, step));
                if (i >= 8u) left += (mean(p.y, 1u, 0u, { at - 52u - wide, 200u - kCropY, wide, 80u }) - mean(p.y, 1u, 0u, { 480u, 200u, 100u, 80u })) / 8.0;
            }
            const double full = 219.0 * (finished(0.2 * (1.0 + more)) - finished(0.2));
            if (gTable) std::printf("x%-2.0f a disc %.1f steps brighter moves by %.0f px: leaves %.2f steps\n", gain, full, step, left);
            EXPECT_TRUE(std::fabs(left) < 1.3 && std::fabs(left) < 0.5 * full);
        }
    }
}

// The light changes: the whole picture is new at once, nothing of the old one stays.
static void testLightJumps() {
    Stream st;
    Random random;
    Sensor s;
    s.gain = 8.0;
    for (uint32_t i = 0u; i < 10u; ++i) (void)st.show(take(roomImage(), s, &random), kTime, 8.0);
    s.light = 0.77;                        // the largest step of the exposure
    const Nv12 p = st.show(take(roomImage(), s, &random), kTime, 8.0), good = ideal(roomImage(), finished, 0.77);
    const double off = mean(p.y, 1u, 0u, kWall) - mean(good.y, 1u, 0u, kWall);
    if (gTable) std::printf("light x0.77 from one frame to the next: the wall is %.2f steps off in the first frame\n", off);
    EXPECT_TRUE(std::fabs(off) < 1.0);
}

// Single pixels that are always bright or always dark.
static void testBroken() {
    Sensor bad;
    bad.broken = 2000u;
    const Image wall = draw([](double x, double) { const double v = 0.15 + 0.1 * x / kW; return Rgb{ v, v, v }; });
    const Nv12 good = ideal(wall, finished);
    double worst[3];
    const uint32_t parts[3] = { 0u, kPixels, kUsual };
    Raws raws;
    Random random;
    for (uint32_t k = 0u; k < 6u; ++k) raws.push_back(take(wall, bad, &random));
    for (uint32_t i = 0u; i < 3u; ++i) {
        const Nv12 p = last(raws, parts[i], 1.0);
        worst[i] = 0;
        for (size_t k = 0u; k < p.y.size(); ++k) worst[i] = std::max(worst[i], std::fabs(static_cast<double>(p.y[k]) - good.y[k]));
    }
    // What a picture without broken pixels loses by it
    const Raws room = roomRaws(8u, Sensor());
    const Look without = look(last(room, kTime, 1.0), roomIdeal()), with = look(last(room, kTime | kPixels, 1.0), roomIdeal());
    if (gTable) std::printf("broken pixels: largest error %.0f (without), %.0f (repaired), %.0f (with all parts); a good picture: %.2f -> %.2f dB, edge %.3f -> %.3f\n",
                            worst[0], worst[1], worst[2], without.y, with.y, without.e.mtf50, with.e.mtf50);
    EXPECT_TRUE(worst[0] > 60.0 && worst[1] < 16.0 && worst[2] < 16.0);
    EXPECT_TRUE(with.y > without.y - 0.3 && with.e.mtf50 > without.e.mtf50 - 0.01);
}

// ---- Slices, turns, sizes ----

// The number of slices must not be seen: no lines where they meet, not one value different.
static void testSlices() {
    Sensor s;
    s.gain = 8.0;
    const Raws raws = roomRaws(5u, s);
    std::vector<Nv12> result;
    for (uint32_t slices : { 1u, 3u, 4u }) {
        Stream st;
        Nv12 p;
        for (const std::vector<uint8_t> &raw : raws) p = st.show(raw, kUsual, 8.0, slices);
        result.push_back(p);
    }
    EXPECT_TRUE(result[0].y == result[1].y && result[0].uv == result[1].uv);
    EXPECT_TRUE(result[0].y == result[2].y && result[0].uv == result[2].uv);
}

// Both HD sizes and all turns of both cameras: a smooth coloured picture is the same with and without the setting, bars included, and so is
// the luma of random pixels when only the colours are smoothed. The buffers have exactly the size of the picture, so one byte too many
// would be found.
static void testSizes() {
    struct { uint32_t w, h, stride, black; bool mirror; } raws[] = {
        { kRearBinW, kRearBinH, raw10Stride16(kRearBinW), 64u, false }, { kFrontBinW, kFrontBinH, raw10Stride16(kFrontBinW), 65u, true },
    };
    auto fine = std::make_unique<Picture>();
    auto hd = std::make_unique<HdPipeline>();
    opd2515_isp::IspState wb = {};
    wb.gainRQ10 = wb.gainBQ10 = kGreenGainQ10;
    uint32_t made = 0u;
    for (const auto &r : raws) {
        Random random;
        std::vector<uint8_t> raw(static_cast<size_t>(r.stride) * r.h, 0u), wild = raw;
        for (uint32_t y = 0u; y < r.h; ++y) for (uint32_t x = 0u; x < r.w; ++x) {
            const uint32_t site = (y & 1u) * 2u + (x & 1u);          // B Gb Gr R
            const uint32_t v = r.black + (site == 0u ? 150u + 500u * x / r.w : (site == 3u ? 700u - 400u * y / r.h : 200u + 250u * (x + y) / (r.w + r.h)));
            const uint32_t other = r.black + random.next() % 900u;
            const size_t at = static_cast<size_t>(y) * r.stride + x / 4u * 5u;
            raw[at + x % 4u]  = static_cast<uint8_t>(v >> 2);
            raw[at + 4u]      = static_cast<uint8_t>(raw[at + 4u] | ((v & 3u) << (2u * (x % 4u))));
            wild[at + x % 4u] = static_cast<uint8_t>(other >> 2);
            wild[at + 4u]     = static_cast<uint8_t>(wild[at + 4u] | ((other & 3u) << (2u * (x % 4u))));
        }
        const uint32_t sizes[][2] = { { 1920u, 1080u }, { 1280u, 720u } };
        for (const auto &z : sizes) for (uint32_t turn : { 0u, 90u, 180u, 270u }) {
            if (z[0] > r.w || !hd->prepare(r.w, r.h, r.stride, r.black, turn, r.mirror, z[0], z[1])) continue;
            const size_t n = static_cast<size_t>(z[0]) * z[1];
            std::vector<uint8_t> y0(n, 7u), uv0(n / 2u, 7u), y1(n, 9u), uv1(n / 2u, 9u);
            int worst[2] = {};
            for (uint32_t k = 0u; k < 4u; ++k) {                   // the random pixels, then the same smooth picture three times
                AwbAccum a[2] = {};
                HdFrame f = hd->frame(k == 0u ? wild.data() : raw.data(), wb);
                if (k != 2u) {
                    fillHdBars(hd->plan, y0.data(), z[0], uv0.data(), z[0]);
                    for (uint32_t s = 0u; s < kHdSlices; ++s) renderHdSlice(hd->plan, f, s, kHdSlices, &hd->scratch[s], y0.data(), z[0], uv0.data(), z[0], &a[0]);
                }
                EXPECT_TRUE(fine->begin(hd->plan, k == 0u ? kColours : kUsual, 1024u, &f));
                fillHdBars(hd->plan, y1.data(), z[0], uv1.data(), z[0]);
                for (uint32_t s = 0u; s < kHdSlices; ++s) fine->render(hd->plan, f, s, &hd->scratch[s], y1.data(), z[0], uv1.data(), z[0], &a[1]);
                fine->end();
                EXPECT_TRUE(k == 2u || (a[0].samples != 0u && a[0].sumR == a[1].sumR && a[0].sumG == a[1].sumG && a[0].sumB == a[1].sumB));
                for (size_t i = 0u; i < n; ++i) worst[k == 0u ? 0 : 1] = std::max(worst[k == 0u ? 0 : 1], std::abs(y0[i] - y1[i]));
                for (size_t i = 0u; k != 0u && i < n / 2u; ++i) worst[1] = std::max(worst[1], std::abs(uv0[i] - uv1[i]));
            }
            if (worst[0] > 2 || worst[1] > 2) std::fprintf(stderr, "%ux%u of %ux%u turned by %u: %d and %d steps apart\n", z[0], z[1], r.w, r.h, turn, worst[0], worst[1]);
            EXPECT_TRUE(worst[0] <= 2 && worst[1] <= 2);
            ++made;
        }
    }
    EXPECT_TRUE(made == 12u);                  // two sizes of the rear camera, one of the front camera, four turns
}

static void testCurve() {
    auto c = std::make_unique<std::array<uint16_t, kCurveSize>>();
    buildCurve(c->data());
    EXPECT_TRUE((*c)[0] == 0u && (*c)[curveIndex(16383u)] == kCodeWhite);
    uint32_t last = 0u;
    double off = 0.0;
    for (uint32_t x = 0u; x <= 16383u; ++x) {
        const uint32_t v = (*c)[curveIndex(x)];
        EXPECT_TRUE(v >= last);
        last = v;
        off = std::max(off, std::fabs(v - finished(x / 16383.0) * 4080.0));
    }
    EXPECT_TRUE(off < 2.0);
}

int main(int argc, char **argv) {
    gTable = argc > 1 && std::strcmp(argv[1], "--table") == 0;
    if (gTable) std::printf("working memory %zu KiB, of it %zu for each slice; HdPipeline %zu, for each slice %zu\n", sizeof(Picture) / 1024u, sizeof(Scratch) / 1024u,
                            sizeof(HdPipeline) / 1024u, sizeof(HdScratch) / 1024u);
    testCurve();
    testSizes();
    testSlices();
    testStill();
    testOtherSensor();
    testMoving();
    testStain();
    testLightJumps();
    testBroken();
    if (gFail) { std::fprintf(stderr, "camera_picture_host_test: %d FAILURES\n", gFail); return 1; }
    std::printf("camera_picture_host_test: ALL 9 SUITES PASSED (curve, sizes, slices, still, other sensor, moving, stain, light, broken pixels)\n");
    return 0;
}
