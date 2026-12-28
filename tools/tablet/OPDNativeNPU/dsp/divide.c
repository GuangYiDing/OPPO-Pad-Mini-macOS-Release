// SPDX-License-Identifier: BSD-2-Clause-Patent
// The freestanding Hexagon target lowers variable unsigned division and
// remainder to these compiler-rt entry points. Firmware need not export them.
#include <stdint.h>

static inline uint32_t divide(uint32_t n, uint32_t d, uint32_t *remainder) {
    uint32_t quotient = 0;
    if (d && n >= d) {
        // Highest possible quotient bit. Both clz arguments are nonzero,
        // and the shifted divisor fits exactly in a 32-bit unsigned word.
        unsigned shift = (unsigned)(__builtin_clz(d) - __builtin_clz(n));
        d <<= shift;
        for (uint32_t bit = 1u << shift; bit; bit >>= 1, d >>= 1) {
            if (n >= d) {
                n -= d;
                quotient |= bit;
            }
        }
    }
    *remainder = n;
    return quotient;
}

uint32_t __hexagon_udivsi3(uint32_t n, uint32_t d) {
    uint32_t r;
    return divide(n, d, &r);
}

uint32_t __hexagon_umodsi3(uint32_t n, uint32_t d) {
    uint32_t r;
    divide(n, d, &r);
    return r;
}
