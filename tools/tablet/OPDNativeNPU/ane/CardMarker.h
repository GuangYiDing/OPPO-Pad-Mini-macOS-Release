// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>
#include <cstdlib>

// Compare only the eight synthetic cards in this measurement. Never derive
// or log an image fingerprint. Neither the pixels nor routing are changed.
namespace opd_card {
inline unsigned match(const uint8_t *bgra, unsigned base) {
    if (!bgra || base < 1000 || base > 9991) return 0;
    uint16_t top = 0, bottom = 0;
    for (int row = 0; row < 2; ++row) {
        auto &word = row ? bottom : top;
        for (unsigned i = 0; i < 16; ++i) {
            int x = 45 + 26 * i, y = row ? 446 : 33;
            unsigned sum = 0;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx)
                    sum += bgra[((y + dy) * 480 + x + dx) * 4 + 1];
            if (sum < 25 * 64) word |= 1u << i;
            else if (sum < 25 * 192) return 0;
        }
    }
    if ((top ^ bottom) != 0xb6db) return 0;
    unsigned code = (top & 0x8000 ? top : bottom) ^ 0x8000;
    return base < code && code <= base + 8 ? code : 0;
}

inline unsigned testBase() {
    const char *s = getenv("OPD_ANE_TEST_CARDS");
    if (!s) return 0;
    char *end = nullptr;
    long value = strtol(s, &end, 10);
    return *end == 0 && value >= 1000 && value <= 9991 ? unsigned(value) : 0;
}
} // namespace opd_card
