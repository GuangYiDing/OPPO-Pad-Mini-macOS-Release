// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the lens shading: the table in the camera module (Opd2515CameraOtp.h), its gain grid (OPDLensShading.h) and what the
// HD pictures do with it (OPDRawHdIsp.h, OPDPicture.h).
//
// The EEPROM is made here from the physics of a lens (cos^4 fall-off, with a different strength for each colour), and the RAW frame is a
// white wall seen through the same lens. The corrected picture must be flat and grey: the expected result is the white wall, not a number
// from the code under test, and not one of a real module.
#include "../tools/tablet/OPDCamera/OPDLensShading.h"
#include "../tools/tablet/OPDCamera/OPDPicture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace opd2515_hd;
using opd2515_picture::Picture;

static int gFail = 0;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); ++gFail; } \
} while (0)

constexpr uint32_t kW = opd2515_cam::kRearBinW, kH = opd2515_cam::kRearBinH, kStride = 2640u, kBlack = 64u;

// Brightness of a white field, 1.0 in the middle. x, y from -1 to 1. `field` is the tangent of the angle in the corner.
static double falloff(double x, double y, double field) {
    const double w = kW, h = kH;
    const double r2 = (x * x * w * w + y * y * h * h) / (w * w + h * h) * field * field;
    const double c2 = 1.0 / (1.0 + r2);
    return c2 * c2;
}
static const double kField[4] = { 0.92, 1.00, 1.00, 1.18 }; // B, Gb, Gr, R: red falls off most

static void seal(std::vector<uint8_t> &d) {
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 1768u; ++i) sum += d[i];
    d[1768] = 1u;
    d[1769] = static_cast<uint8_t>(sum % 255u + 1u);
}

// 17 x 13 nodes, R, Gr, Gb, B, 16 bit with the high byte first.
static std::vector<uint8_t> makeEeprom(double peak) {
    std::vector<uint8_t> d(1770u, 0u);
    size_t at = 0u;
    for (int j = 0; j < 13; ++j) for (int i = 0; i < 17; ++i) for (int mosaic : { 3, 2, 1, 0 }) {
        const uint32_t v = static_cast<uint32_t>(std::lround(peak * falloff(i / 8.0 - 1.0, j / 6.0 - 1.0, kField[mosaic])));
        d[at++] = static_cast<uint8_t>(v >> 8);
        d[at++] = static_cast<uint8_t>(v);
    }
    EXPECT_TRUE(at == otp::kShadingBytes && d.size() == otp::kBlockBytes);
    seal(d);
    return d;
}

static uint32_t gSeed = 4711u;
static double noise() {     // about normal, deviation 1
    double s = 0.0;
    for (int i = 0; i < 12; ++i) { gSeed = gSeed * 1664525u + 1013904223u; s += (gSeed >> 8) / 16777216.0; }
    return s - 6.0;
}
static std::vector<uint8_t> whiteWall(double level, double deviation = 0.0) {
    std::vector<uint8_t> raw(static_cast<size_t>(kStride) * kH, 0u);
    for (uint32_t y = 0u; y < kH; ++y) for (uint32_t x = 0u; x < kW; ++x) {
        const double b = falloff(2.0 * x / (kW - 1u) - 1.0, 2.0 * y / (kH - 1u) - 1.0, kField[(y & 1u) * 2u + (x & 1u)]);
        const uint32_t v = static_cast<uint32_t>(std::lround(std::max(0.0, kBlack + level * b + (deviation > 0.0 ? deviation * noise() : 0.0))));
        uint8_t *g = raw.data() + static_cast<size_t>(y) * kStride + x / 4u * 5u;
        g[x % 4u] = static_cast<uint8_t>(v >> 2);
        g[4] = static_cast<uint8_t>(g[4] | ((v & 3u) << (2u * (x % 4u))));
    }
    return raw;
}

struct Shot {
    uint32_t w, h, offX, fitW;
    std::vector<uint8_t> y, uv;
    double awbR, awbB;
};
// `parts` 0: by renderHdSlice(). Otherwise by OPDPicture.h, the last of all frames in `raws`.
static Shot shoot(const std::vector<std::vector<uint8_t>> &raws, const ShadingMesh *mesh, uint32_t w, uint32_t h, uint32_t turn, bool mirror, uint32_t parts,
                  uint32_t gainQ10 = 1024u) {
    static auto pipe = std::make_unique<HdPipeline>();
    auto fine = std::make_unique<Picture>();
    opd2515_isp::IspState wb = {};
    wb.gainRQ10 = wb.gainBQ10 = kGreenGainQ10;
    EXPECT_TRUE(pipe->prepare(kW, kH, kStride, kBlack, turn, mirror, w, h));
    Shot r = { w, h, pipe->plan.offX, pipe->plan.fitW, std::vector<uint8_t>(static_cast<size_t>(w) * h), std::vector<uint8_t>(static_cast<size_t>(w) * h / 2u), 0, 0 };
    for (const std::vector<uint8_t> &raw : raws) {
        HdFrame f = pipe->frame(raw.data(), wb);
        f.shading = mesh;
        const bool finer = fine->begin(pipe->plan, parts, gainQ10, &f);
        EXPECT_TRUE(finer == (parts != 0u));
        fillHdBars(pipe->plan, r.y.data(), w, r.uv.data(), w);
        AwbAccum sum = {};
        for (uint32_t s = 0u; s < kHdSlices; ++s) {
            AwbAccum a = {};
            if (finer) fine->render(pipe->plan, f, s, &pipe->scratch[s], r.y.data(), w, r.uv.data(), w, &a);
            else renderHdSlice(pipe->plan, f, s, kHdSlices, &pipe->scratch[s], r.y.data(), w, r.uv.data(), w, &a);
            sum.sumR += a.sumR; sum.sumG += a.sumG; sum.sumB += a.sumB;
        }
        fine->end();
        r.awbR = static_cast<double>(sum.sumR) / static_cast<double>(sum.sumG);
        r.awbB = static_cast<double>(sum.sumB) / static_cast<double>(sum.sumG);
    }
    return r;
}
struct Flatness { int minY, maxY, worstChroma; };
static Flatness flatness(const Shot &s) {
    Flatness r = { 255, 0, 0 };
    for (uint32_t j = 0u; j < s.h; ++j) for (uint32_t i = s.offX; i < s.offX + s.fitW; ++i) {
        const int v = s.y[static_cast<size_t>(j) * s.w + i];
        r.minY = std::min(r.minY, v);
        r.maxY = std::max(r.maxY, v);
        if ((j & 1u) == 0u) r.worstChroma = std::max(r.worstChroma, std::abs(s.uv[static_cast<size_t>(j / 2u) * s.w + i] - 128));
    }
    return r;
}

static void testChecksum() {
    std::vector<uint8_t> d = makeEeprom(1023.0);
    EXPECT_TRUE(otp::blockValid(d.data()));
    d[0x300] ^= 0x10u;
    EXPECT_TRUE(!otp::blockValid(d.data()));
    ShadingTable t = {};
    EXPECT_TRUE(shadingFromFactory(d.data(), &t) == ShadingResult::kChecksum);
    EXPECT_TRUE(shadingFromFactory(nullptr, &t) == ShadingResult::kChecksum);
    for (uint8_t fill : { 0x00, 0xff }) {      // an empty chip, or a bus that reads all ones
        std::vector<uint8_t> e(otp::kBlockBytes, fill);
        EXPECT_TRUE(!otp::blockValid(e.data()));
        seal(e);                               // even with a matching sum
        EXPECT_TRUE(!otp::blockValid(e.data()));
    }
}

static void testFactoryTable() {
    ShadingTable t = {}, g = {};
    EXPECT_TRUE(shadingFromFactory(makeEeprom(1023.0).data(), &t) == ShadingResult::kOk);
    for (uint32_t c = 0u; c < 4u; ++c) {
        EXPECT_TRUE(std::fabs(t.gain[c][6][8] - 1.0f) < 0.002f);
        EXPECT_TRUE(std::fabs(t.gain[c][0][0] * falloff(-1.0, -1.0, kField[c]) - 1.0) < 0.01);
        EXPECT_TRUE(std::fabs(t.gain[c][12][3] * falloff(3 / 8.0 - 1.0, 1.0, kField[c]) - 1.0) < 0.01);
    }
    EXPECT_TRUE(shadingFromFactory(makeEeprom(9000.0).data(), &g) == ShadingResult::kOk);     // another scale
    EXPECT_TRUE(std::fabs(g.gain[0][12][16] - t.gain[0][12][16]) < 0.05f);
}

// Values with a right checksum that are not a lens must be refused.
static void testImplausibleTables() {
    ShadingTable t = {};
    const auto change = [&](uint32_t node, uint32_t channel, uint32_t value) {
        std::vector<uint8_t> d = makeEeprom(1023.0);
        d[(node * 4u + channel) * 2u] = static_cast<uint8_t>(value >> 8);
        d[(node * 4u + channel) * 2u + 1u] = static_cast<uint8_t>(value);
        seal(d);
        return shadingFromFactory(d.data(), &t);
    };
    EXPECT_TRUE(change(100u, 1u, 0u) == ShadingResult::kRange);
    EXPECT_TRUE(change(105u, 1u, 100u) != ShadingResult::kOk);  // a hole in the middle
    EXPECT_TRUE(change(0u, 2u, 1023u) != ShadingResult::kOk);   // a bright corner
    std::vector<uint8_t> d = makeEeprom(1023.0);
    for (size_t i = 0u; i < 1768u; i += 2u) { d[i] = 0x02u; d[i + 1u] = 0x00u; } // one value everywhere
    seal(d);
    EXPECT_TRUE(shadingFromFactory(d.data(), &t) == ShadingResult::kShape);
    d = makeEeprom(1023.0);
    for (size_t i = 0u; i < 1768u; i += 2u) std::swap(d[i], d[i + 1u]); // low byte first
    seal(d);
    EXPECT_TRUE(shadingFromFactory(d.data(), &t) != ShadingResult::kOk);
    d = makeEeprom(1023.0);                    // gains instead of brightness: darkest in the middle
    for (size_t i = 0u; i < 1768u; i += 2u) {
        const uint32_t v = 1023u * 256u / ((static_cast<uint32_t>(d[i]) << 8) | d[i + 1u]);
        d[i] = static_cast<uint8_t>(v >> 8);
        d[i + 1u] = static_cast<uint8_t>(v);
    }
    seal(d);
    EXPECT_TRUE(shadingFromFactory(d.data(), &t) != ShadingResult::kOk);

    // The limits themselves. A step between two nodes, along the rows and along the columns, up and down:
    const auto step = [&](float factor, bool rows, bool up) {
        for (uint32_t c = 0u; c < 4u; ++c) for (uint32_t j = 0u; j < kMeshH; ++j) for (uint32_t i = 0u; i < kMeshW; ++i) {
            const bool far = rows ? j >= kMeshH / 2u : i >= kMeshW / 2u;
            t.gain[c][j][i] = 1.1f * (far == up ? factor : 1.0f);
        }
        return checkShadingTable(t);
    };
    for (bool rows : { false, true }) for (bool up : { false, true }) {
        EXPECT_TRUE(step(1.5f, rows, up) == ShadingResult::kOk);
        EXPECT_TRUE(step(1.7f, rows, up) == ShadingResult::kShape);
    }
    // One channel that is as smooth as the others and does not belong to them:
    const auto apart = [&](uint32_t channel, float factor) {
        for (uint32_t c = 0u; c < 4u; ++c) for (uint32_t j = 0u; j < kMeshH; ++j) for (uint32_t i = 0u; i < kMeshW; ++i) {
            t.gain[c][j][i] = 2.2f * (c == channel ? factor : 1.0f);
        }
        return checkShadingTable(t);
    };
    for (uint32_t channel : { 0u, 3u }) {
        EXPECT_TRUE(apart(channel, 1.6f) == ShadingResult::kOk && apart(channel, 1.0f / 1.6f) == ShadingResult::kOk);
        EXPECT_TRUE(apart(channel, 1.8f) == ShadingResult::kChannels && apart(channel, 1.0f / 1.8f) == ShadingResult::kChannels);
    }
}

// In both sizes, every turn and both ways to make the picture: a white wall gets flat and grey.
static void testWhiteWallGetsFlat() {
    const std::vector<std::vector<uint8_t>> raw = { whiteWall(500.0) };
    ShadingTable t = {};
    EXPECT_TRUE(shadingFromFactory(makeEeprom(1023.0).data(), &t) == ShadingResult::kOk);
    auto all = std::make_unique<ShadingMesh>(), some = std::make_unique<ShadingMesh>();
    setShadingMesh(t, 1.0f, all.get());
    setShadingMesh(t, 0.4f, some.get());
    const struct { uint32_t w, h, turn; bool mirror; } ways[] = {
        { 1920u, 1080u, 0u, false }, { 1920u, 1080u, 180u, true }, { 1920u, 1080u, 90u, false }, { 1280u, 720u, 0u, true }, { 1280u, 720u, 270u, false },
    };
    for (const auto &z : ways) for (uint32_t parts : { 0u, static_cast<uint32_t>(opd2515_cam::kCamPictureAll) }) {
        const Shot without = shoot(raw, nullptr, z.w, z.h, z.turn, z.mirror, parts), with = shoot(raw, all.get(), z.w, z.h, z.turn, z.mirror, parts);
        const Flatness a = flatness(without), b = flatness(with), c = flatness(shoot(raw, some.get(), z.w, z.h, z.turn, z.mirror, parts));
        EXPECT_TRUE(a.maxY - a.minY > 40 && a.worstChroma > 3);         // the scene really has the fault
        if (b.maxY - b.minY > 4 || b.worstChroma > 2) std::fprintf(stderr, "%ux%u turned by %u, parts %u: Y %d..%d chroma %d\n", z.w, z.h, z.turn, parts, b.minY, b.maxY, b.worstChroma);
        EXPECT_TRUE(b.maxY - b.minY <= 4 && b.worstChroma <= 2);
        // The white balance must see the corrected colours.
        EXPECT_TRUE(std::fabs(with.awbR - 1.0) < 0.01 && std::fabs(with.awbB - 1.0) < 0.01 && std::fabs(without.awbR - 1.0) > 0.02);
        // Less strength leaves some darkening but still no colour cast.
        EXPECT_TRUE(c.minY > a.minY + 8 && c.minY < b.minY - 8 && c.worstChroma <= 2);
    }
}

// Raising the corners raises their noise. The average over time must know that, or it takes it for movement and leaves it in.
static void testNoiseOfTheCorners() {
    std::vector<std::vector<uint8_t>> raws;
    for (uint32_t i = 0u; i < 8u; ++i) raws.push_back(whiteWall(120.0, 6.0));
    ShadingTable t = {};
    EXPECT_TRUE(shadingFromFactory(makeEeprom(1023.0).data(), &t) == ShadingResult::kOk);
    auto mesh = std::make_unique<ShadingMesh>();
    setShadingMesh(t, 0.8f, mesh.get());
    const auto corner = [](const Shot &s) {
        double sum = 0.0, square = 0.0;
        for (uint32_t j = 8u; j < 40u; ++j) for (uint32_t i = 8u; i < 40u; ++i) { const double v = s.y[static_cast<size_t>(j) * s.w + i]; sum += v; square += v * v; }
        return std::sqrt(square / 1024.0 - sum * sum / 1024.0 / 1024.0);
    };
    const double without = corner(shoot(raws, mesh.get(), 1920u, 1080u, 0u, false, 0u));
    const double with = corner(shoot(raws, mesh.get(), 1920u, 1080u, 0u, false, opd2515_cam::kCamPictureTime, 4096u));
    if (with > 0.5 * without) std::fprintf(stderr, "noise in the corner %.2f, averaged %.2f\n", without, with);
    EXPECT_TRUE(without > 4.0 && with < 0.5 * without);
}

static void testStrength() {
    EXPECT_TRUE(shadingStrength(1024u) == 0.8f && shadingStrength(16384u) == 0.4f);
    float last = 1.0f;
    for (uint32_t g = 1024u; g <= 16384u; g += 64u) { // no jump while the exposure moves the gain
        const float s = shadingStrength(g);
        EXPECT_TRUE(s <= last && (g == 1024u || last - s < 0.01f));
        last = s;
    }
    auto c = std::make_unique<Shading>();
    EXPECT_TRUE(c->load(nullptr) == ShadingResult::kChecksum && !c->follow(1024u));    // no table: nothing is changed
    EXPECT_TRUE(c->load(makeEeprom(1023.0).data()) == ShadingResult::kOk);
    const ShadingMesh *mesh = c->follow(1024u);
    EXPECT_TRUE(mesh && std::abs(static_cast<int>(mesh->gainQ12[1][0][0]) - 13926) < 60);   // the corner has 1/4 of the light: 1 + 0.8 * (4 - 1)
    mesh = c->follow(16384u);
    EXPECT_TRUE(mesh && std::abs(static_cast<int>(mesh->gainQ12[1][0][0]) - 9011) < 40);    // 1 + 0.4 * (4 - 1)
}

int main() {
    // The addresses on the bus: 0xb0 and 0xa2 in the files of the stock system, which count the read bit.
    EXPECT_TRUE(otp::kRearAddr7 == (0xb0u >> 1) && otp::kFrontAddr7 == (0xa2u >> 1) && sizeof(opd2515_cam::Opd2515CamShmHeader) <= otp::kShareOffset);
    testChecksum();
    testFactoryTable();
    testImplausibleTables();
    testWhiteWallGetsFlat();
    testNoiseOfTheCorners();
    testStrength();
    if (gFail != 0) { std::fprintf(stderr, "camera_shading_host_test: %d FAILURES\n", gFail); return 1; }
    std::printf("camera_shading_host_test: ALL 6 SUITES PASSED (checksum, table, tables that are no lens, white wall, noise, strength)\n");
    return 0;
}
