// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared eligibility and blocking limits. A dense job is either a row-major
// GEMM or a no-padding NCHW pointwise convolution, including cascade bands.
#pragma once
#include "matrix.h"

static inline bool denseLayout(const Matrix *p) {
    if (p->tileIn || p->tileOut || p->packedB || p->transpose || p->groups != 1) return false;
    const Conv *c = p->conv;
    return !c || (!c->nhwc && c->kh == 1 && c->kw == 1 && p->pitch == 1 && c->sh == 1 && c->sw == 1 &&
                  !c->ph && !c->pw && c->hi == c->ho && c->wi == c->wo);
}

static inline const Half *denseInput(const Matrix *p, unsigned b, unsigned k, unsigned j) {
    if (!p->conv) return p->b + k * p->n + j;
    return p->b + (b * p->k + k) * p->inputPlane + p->yStart * p->conv->wi + j;
}

typedef struct {
    unsigned m, n, k;
} TileBlock;

// Reserve one scale tile, then A[m,k], B[n,k], C[m,n]. K remains whole
// so chunking the mxmem packet never rounds the accumulator mid-product.
static inline TileBlock tileBlock(const Matrix *p, unsigned bytes) {
    // A rank-one bias product needs at most one extra tile per M and N.
    unsigned k = tiles(p->k) + !!p->bias, available = bytes / 2048;
    if (available < 4 || k > (available - 2) / 2) return (TileBlock){0};
    --available;
    unsigned m = minimum(tiles(p->m), minimum(16, (available - k) / (k + 1)));
    // Keep enough B slots to amortize a pool dispatch across many tiles.
    while (m > 1 && (available - m * k) / (k + m) < minimum(tiles(p->n), m)) --m;
    unsigned n = minimum(tiles(p->n), (available - m * k) / (k + m));
    // Each shuff/deal handles a pair of columns. Don't make a 32-wide
    // slow tail at every panel boundary of a wide activation.
    if (n > 1 && n < tiles(p->n)) n &= ~1u;
    return (TileBlock){m, n, k};
}
