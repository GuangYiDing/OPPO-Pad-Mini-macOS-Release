// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): makes the gain grid of OPDRawHdIsp.h from the lens shading that the factory measured for this very camera
// module. No kernel or Apple dependency: tests/camera_shading_host_test.cpp builds this same file.
#ifndef OPD2515_LENS_SHADING_H
#define OPD2515_LENS_SHADING_H

#include "../../../board/opd2515/package/Opd2515CameraOtp.h"
#include "OPDRawHdIsp.h"

namespace opd2515_hd {

namespace otp = opd2515_cam_otp;
static_assert(kMeshW == otp::kShadingW && kMeshH == otp::kShadingH, "the grid of the EEPROM is used node by node");

// Gain that makes a white wall white, 1.0 at the brightest node of each channel. Channels as in the mosaic: B, Gb, Gr, R.
struct ShadingTable {
    float gain[4][kMeshH][kMeshW];
};

enum class ShadingResult : uint32_t {
    kOk = 0u,
    kChecksum,  // not read, empty or damaged
    kRange,     // a gain below 1 or above kMaxShadingGain
    kShape,     // not brightest near the middle, or a step between two nodes that no lens makes
    kChannels,  // the four channels do not belong to one lens
};

static inline const char *shadingResultName(ShadingResult r) {
    switch (r) {
        case ShadingResult::kOk:       return "ok";
        case ShadingResult::kChecksum: return "checksum";
        case ShadingResult::kRange:    return "range";
        case ShadingResult::kShape:    return "shape";
        case ShadingResult::kChannels: return "channels";
    }
    return "?";
}

constexpr float kMaxShadingGain = 9.0f;

// The table is only used when it looks like a lens. A wrong one would paint the whole picture.
static inline ShadingResult checkShadingTable(const ShadingTable &t) {
    for (uint32_t c = 0u; c < 4u; ++c) {
        for (uint32_t j = 0u; j < kMeshH; ++j) {
            for (uint32_t i = 0u; i < kMeshW; ++i) {
                const float g = t.gain[c][j][i];
                if (!(g >= 1.0f && g <= kMaxShadingGain)) return ShadingResult::kRange;
                const float right = (i + 1u < kMeshW) ? t.gain[c][j][i + 1u] : g;
                const float below = (j + 1u < kMeshH) ? t.gain[c][j + 1u][i] : g;
                if (right > g * 1.6f || g > right * 1.6f || below > g * 1.6f || g > below * 1.6f) return ShadingResult::kShape;
                const float green = 0.5f * (t.gain[1][j][i] + t.gain[2][j][i]);
                if (g > green * 1.7f || green > g * 1.7f) return ShadingResult::kChannels;
                // 1.0 is the brightest node: it lies in the middle third
                const bool middle = i >= kMeshW / 3u && i < kMeshW - kMeshW / 3u && j >= kMeshH / 3u && j < kMeshH - kMeshH / 3u;
                if (!middle && g < 1.005f) return ShadingResult::kShape;
            }
        }
    }
    return ShadingResult::kOk;
}

// `block`: the otp::kBlockBytes of the EEPROM, null if they were not read. The factory stores the brightness of a white field for each
// node. Only ratios within one channel are used, so the scale does not matter.
static inline ShadingResult shadingFromFactory(const uint8_t *block, ShadingTable *out) {
    if (!block || !otp::blockValid(block)) return ShadingResult::kChecksum;
    for (uint32_t c = 0u; c < otp::kShadingChannels; ++c) {
        uint32_t lo = 0xffffu, hi = 0u;
        for (uint32_t j = 0u; j < kMeshH; ++j) {
            for (uint32_t i = 0u; i < kMeshW; ++i) {
                const uint32_t v = otp::shadingValue(block, c, j, i);
                lo = v < lo ? v : lo;
                hi = v > hi ? v : hi;
            }
        }
        if (lo == 0u) return ShadingResult::kRange;
        for (uint32_t j = 0u; j < kMeshH; ++j) {
            for (uint32_t i = 0u; i < kMeshW; ++i) {      // stored R, Gr, Gb, B
                out->gain[3u - c][j][i] = static_cast<float>(hi) / static_cast<float>(otp::shadingValue(block, c, j, i));
            }
        }
    }
    return checkShadingTable(*out);
}

// How much of the darkening towards the corners is taken back. In low light a corner gain of 4 or 5 on top of the gain of the sensor
// would only bring out noise, so it falls from 80 % at 2x sensor gain to 40 % at 8x.
static inline float shadingStrength(uint32_t sensorGainQ10) {
    if (sensorGainQ10 <= 2048u) return 0.8f;
    if (sensorGainQ10 >= 8192u) return 0.4f;
    return 0.8f - 0.4f * static_cast<float>(sensorGainQ10 - 2048u) / 6144.0f;
}

// The colour cast towards the corners is always taken back completely, the darkening only by `strength`.
static inline void setShadingMesh(const ShadingTable &t, float strength, ShadingMesh *mesh) {
    for (uint32_t j = 0u; j < kMeshH; ++j) {
        for (uint32_t i = 0u; i < kMeshW; ++i) {
            const float green = 0.5f * (t.gain[1][j][i] + t.gain[2][j][i]);
            const float level = 1.0f + strength * (green - 1.0f);
            for (uint32_t c = 0u; c < 4u; ++c) {
                const float g = t.gain[c][j][i] / green * level * 4096.0f + 0.5f;
                mesh->gainQ12[c][j][i] = static_cast<uint16_t>(g < 65535.0f ? g : 65535.0f);
            }
        }
    }
}

// Lens shading of one stream.
struct Shading {
    bool         on = false;
    float        strength = -1.0f;             // of `mesh`
    ShadingTable table = {};
    ShadingMesh  mesh = {};

    ShadingResult load(const uint8_t *block) {
        strength = -1.0f;
        const ShadingResult r = shadingFromFactory(block, &table);
        on = (r == ShadingResult::kOk);
        return r;
    }

    // For HdFrame::shading, once for every frame. Null: nothing to correct with. The grid is made again only when the strength moved by
    // more than 1 %.
    const ShadingMesh *follow(uint32_t sensorGainQ10) {
        if (!on) return nullptr;
        const float want = shadingStrength(sensorGainQ10);
        if (strength < 0.0f || want - strength > 0.01f || strength - want > 0.01f) {
            strength = want;
            setShadingMesh(table, want, &mesh);
        }
        return &mesh;
    }
};

} // namespace opd2515_hd

#endif // OPD2515_LENS_SHADING_H
