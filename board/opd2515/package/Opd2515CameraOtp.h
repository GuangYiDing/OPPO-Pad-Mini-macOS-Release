// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the lens shading that the factory measured for each camera module and wrote into its EEPROM. The driver
// reads it, the camera extension uses it. No kernel dependency and no floating point: both and tests/camera_shading_host_test.cpp
// compile the same code.
//
// Front and rear module have the same layout here, that of stock OPD2515_16.0.8.310(CN01): 16-bit register addresses, values with the
// high byte first, 17 x 13 nodes over the whole sensor, row by row, and for each node R, Gr, Gb, B. The numbers themselves are
// different in every tablet; none of them is in this source.
#ifndef OPD2515_CAMERA_OTP_H
#define OPD2515_CAMERA_OTP_H

#include <stdint.h>

namespace opd2515_cam_otp {

// 7-bit addresses, each on the I2C bus of its sensor. The front one is not the 0x50 of the device tree: the stock camera service
// replaces that before its first transfer.
constexpr uint8_t kFrontAddr7 = 0x51u;
constexpr uint8_t kRearAddr7  = 0x58u;

constexpr uint16_t kShadingReg      = 0x024u;
constexpr uint32_t kShadingW        = 17u;
constexpr uint32_t kShadingH        = 13u;
constexpr uint32_t kShadingChannels = 4u;
constexpr uint32_t kShadingBytes    = kShadingW * kShadingH * kShadingChannels * 2u;
constexpr uint32_t kBlockBytes      = kShadingBytes + 2u;      // a flag and the checksum behind the nodes

// The checksum is the sum of the bytes modulo 255, plus 1. A chip that was never written, all 0x00 or 0xff, does not pass.
static inline bool blockValid(const uint8_t *block) {
    uint32_t sum = 0u;
    bool data = false;
    for (uint32_t i = 0u; i < kShadingBytes; ++i) {
        sum += block[i];
        data = data || (block[i] != 0u && block[i] != 0xffu);
    }
    return data && sum % 255u + 1u == block[kShadingBytes + 1u];
}

static inline uint32_t shadingValue(const uint8_t *block, uint32_t channel, uint32_t row, uint32_t col) {
    const uint32_t at = ((row * kShadingW + col) * kShadingChannels + channel) * 2u;
    return (static_cast<uint32_t>(block[at]) << 8) | block[at + 1u];
}

// The way to the camera extension: the unused part of the read-only header page of the frame ring, one place for each camera. All 0
// until the block was read and its checksum was right.
constexpr uint32_t kShareMagic  = 0x4c534831u; // "LSH1"
constexpr uint32_t kShareOffset = 0x100u;      // behind Opd2515CamShmHeader
constexpr uint32_t kShareStride = 0x700u;

struct ShareBlock {
    uint32_t magic;                            // written last
    uint8_t  block[kBlockBytes];
};
static_assert(sizeof(ShareBlock) <= kShareStride && kShareOffset + 2u * kShareStride <= 0x1000u, "both cameras fit the header page");

} // namespace opd2515_cam_otp

#endif // OPD2515_CAMERA_OTP_H
