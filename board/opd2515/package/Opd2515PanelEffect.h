// SPDX-License-Identifier: BSD-2-Clause-Patent
// The brightness compensation of the panel's driver chip (BOE XN254), and how to read a register of the chip back.
// No kernel in here (Opd2515DpuProbe.cpp, tests/panel_effect_host_test.cpp).
//
// The stock system sends qcom,mdss-dsi-loading-effect-2-command after the start and each time the screen comes on; the boot loader does not.
// What it does is not documented. OPPO's source (oplus_onscreenfingerprint.c) switches it off under a fingerprint sensor, because "it causes the
// luminance drop in FOD pattern", a small bright spot. Read back on a tablet: one packet lasts over screen off and on and a change of the rate.
#ifndef OPD2515_PANEL_EFFECT_H
#define OPD2515_PANEL_EFFECT_H
#include <stdint.h>

namespace opd2515_panel {

// One packed write: 7 bytes of head, then records of 13 bytes: bank (2 = the chip's own pages), page, register, first and last byte, 8 values.
constexpr uint32_t kHead = 7u, kRecord = 13u, kRecords = 5u, kEffectBytes = 65u;
static constexpr uint8_t kEffect[2][kEffectBytes] = {
    // what the chip holds after the boot loader, read from a tablet whose panel says revision 5
    {0xa9, 0x01, 0x00, 0xa2, 0x00, 0x3a, 0x03,
     0x02, 0x08, 0xc1, 0x00, 0x07, 0x8e, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33,
     0x02, 0x08, 0xc1, 0x08, 0x0f, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33,
     0x02, 0x08, 0xc1, 0x10, 0x15, 0x33, 0xbb, 0xac, 0xac, 0x0e, 0x1f, 0x00, 0x00,
     0x02, 0x08, 0xc1, 0x20, 0x22, 0x0f, 0xcd, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x02, 0x00, 0xb0, 0x78, 0x78, 0x17},
    // stock
    {0xa9, 0x01, 0x00, 0xa2, 0x00, 0x3a, 0x03,
     0x02, 0x08, 0xc1, 0x00, 0x07, 0x8e, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4,
     0x02, 0x08, 0xc1, 0x08, 0x0f, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4,
     0x02, 0x08, 0xc1, 0x10, 0x15, 0xd4, 0xcc, 0x31, 0x31, 0x0e, 0x1f, 0x00, 0x00,
     0x02, 0x08, 0xc1, 0x20, 0x22, 0x0f, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x02, 0x00, 0xb0, 0x78, 0x78, 0x17},
};

struct Record {
    uint8_t page, reg, off;
    uint32_t n;              // 1..8
    const uint8_t *value;
};
inline bool record(const uint8_t (&bytes)[kEffectBytes], uint32_t i, Record *out) {
    const uint32_t at = kHead + i * kRecord;
    if (i >= kRecords || at + 5u >= kEffectBytes) return false;
    const uint8_t *r = bytes + at;
    if (r[0] != 2u || r[4] < r[3] || r[4] - r[3] > 7u) return false;
    const uint32_t n = static_cast<uint32_t>(r[4] - r[3]) + 1u;
    if (at + 5u + n > kEffectBytes) return false;
    *out = {r[1], r[2], r[3], n, r + 5};
    return true;
}

// A packet of n bytes in the words of the controller's command memory: header, then the bytes. Returns the number of words, 0 = it does not fit.
constexpr uint32_t kWords = 1u + (kEffectBytes + 3u) / 4u;
inline uint32_t packet(const uint8_t *b, uint32_t n, uint32_t (&w)[kWords]) {
    if (n < 2u || n > kEffectBytes) return 0u;
    if (n == 2u) { w[0] = 0x80150000u | static_cast<uint32_t>(b[1]) << 8 | b[0]; return 1u; }
    const uint32_t words = 1u + (n + 3u) / 4u;
    w[0] = 0xc0390000u | n;
    for (uint32_t i = 1u; i < words; ++i) w[i] = 0u;
    for (uint32_t i = 0u; i < n; ++i) w[1u + i / 4u] |= static_cast<uint32_t>(b[i]) << (8u * (i % 4u));
    return words;
}

// The answer to a read of `want` bytes (1..8). word[0..3] = RDBK_DATA0..3: the last byte received is the lowest one of word[0]. count = bytes
// received. Returns `want`, or 0: nothing came, or something else did, an error report of the panel too.
inline uint32_t answerBytes(uint32_t want) { return want <= 2u ? 4u : want + 6u; }
inline uint32_t answer(const uint32_t (&word)[4], uint32_t count, uint32_t want, uint8_t *out) {
    const uint32_t whole = answerBytes(want);
    if (want == 0u || want > 8u || count != whole) return 0u;
    uint8_t b[16];
    for (uint32_t i = 0u; i < 16u; ++i) b[i] = static_cast<uint8_t>(word[3u - i / 4u] >> (24u - 8u * (i % 4u)));
    const uint8_t *p = b + (16u - whole);
    const bool isShort = want <= 2u;
    if (isShort ? p[0] != (want == 1u ? 0x21u : 0x22u) : (p[0] != 0x1cu || p[1] != want || p[2] != 0u)) return 0u;
    for (uint32_t i = 0u; i < want; ++i) out[i] = p[(isShort ? 1u : 4u) + i];
    return want;
}

}  // namespace opd2515_panel
#endif
