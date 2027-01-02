// SPDX-License-Identifier: BSD-2-Clause-Patent
// FNV-1a digests of the Wi-Fi command and frame builders over a grid of arguments. The function calls them exactly as
// code written before 802.11be did, so it compiles against the older headers too; the constants were printed by such a build.
#pragma once

struct GoldenDigests { uint64_t start, assoc, request, channels; };

inline void goldenAdd(uint64_t &h, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    h = (h ^ n) * 0x100000001b3ull;
}

inline GoldenDigests goldenDigests() {
    using namespace opd2515_wmi;
    const uint64_t seed = 0xcbf29ce484222325ull;
    GoldenDigests d = { seed, seed, seed, seed };
    static uint8_t b[2048];
    static const uint8_t sta[6] = { 2, 1, 2, 3, 4, 5 }, ap[6] = { 2, 9, 8, 7, 6, 5 }, ssid[5] = { 'h', 'e', 'l', 'l', 'o' };
    const uint32_t freqs[6] = { 2412, 2484, 5180, 5260, 5500, 5825 };
    for (uint32_t mhz : freqs) for (uint32_t mode = 0; mode <= 23; ++mode) for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t n = buildWmiVdevStartCmd(b, i, mhz, mode, ssid, uint8_t(i), 100 + i, i, i & 1 ? mhz + 30 : 0, i & 2 ? mhz + 70 : 0, i * 0x01000ff4u, i & 1);
        goldenAdd(d.start, b, n);
    }
    const PeerHeCap he = { 0x1a0a0b01, 0x1044, { 0x9202204eu, 0x90af126eu, 0x00ff0c00u } };
    for (uint32_t m = 0; m < 256; ++m) {
        const uint32_t n = buildWmiPeerAssocCmd(b, sizeof(b), 0, ap, uint16_t(m), uint16_t(m * 3), m & 1, m & 2, m & 4, m & 8, m & 16, m & 32, m & 64,
                                                m * 0x010001u, m & 128 ? &he : nullptr, m & 2 ? kWmiAuthWpa2Psk : kWmiAuthWpa3Sae);
        goldenAdd(d.assoc, b, n);
        const uint32_t r = opd2515_wpa2::buildAssocReqFrame(b, 384, sta, ap, ssid, 5, m & 1, m & 2, uint16_t(m), m & 4 ? 4 : 2, m & 8, m & 16 ? 8 : 2,
                                                            m & 16, m & 32, m & 64, m & 128, m & 4, 0x02, m & 32 ? 0x008c : 0xffff);
        goldenAdd(d.request, b, r);
    }
    goldenAdd(d.channels, b, buildWmiScanChanListCmd(b, sizeof(b), freqs, 6));
    goldenAdd(d.channels, b, buildWmiScanChanListCmd(b, sizeof(b), freqs, 6, 1, true));
    return d;
}

constexpr uint64_t kGoldenStart    = 0xc748ded8ed667935ull;
constexpr uint64_t kGoldenAssoc    = 0xe3b0b79a725abcf8ull;
constexpr uint64_t kGoldenRequest  = 0xc248e1ea076d53b1ull;
constexpr uint64_t kGoldenChannels = 0x8120c1f63b0473e7ull;
