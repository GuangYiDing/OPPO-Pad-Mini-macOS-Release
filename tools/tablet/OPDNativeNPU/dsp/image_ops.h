// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "plan.h"

typedef struct {
    uint32_t lo, hi;
    float fraction;
} Coord;
static inline Coord coord(uint32_t pos, uint32_t in, uint32_t out, bool align, bool nearest) {
    float x = align && out > 1 ? (float)pos * (in - 1) / (out - 1)
              : nearest        ? (float)pos * in / out
                               : ((float)pos + 0.5f) * in / out - 0.5f;
    if (x < 0) x = 0;
    uint32_t lo = minimum((uint32_t)x, in - 1);
    return (Coord){lo, minimum(lo + 1, in - 1), nearest ? 0 : x - lo};
}

#ifdef __hexagon__
void hvxCopy(void *out, const void *in, uint32_t bytes);
void hvxCopySpan(void *out, const void *in, uint32_t bytes);
void hvxConvert(const View *src, const View *dst);
int hvxBroadcast(const Op *op, const View *const src[4], const View *dst);
void hvxSoftmax(const Half *in, Half *out, uint32_t outer, uint32_t dim, uint32_t inner);
void hvxPool(const Op *op, const View *src, const View *dst);
void hvxResize(const Op *op, const View *src, const View *dst);
void hvxConcat(const View *const src[4], const View *dst, unsigned count, unsigned outer);
void hvxTransform(const Op *op, const View *src, const View *dst);
#else
#define hvxCopy __builtin_memcpy
#define hvxCopySpan __builtin_memcpy
#endif
