// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tile ordering and IG3 block layout adapted from sqlsec/Snapdragon-Hackintosh
// eaa3489, tools/cdsp-npu/npu_hmx_ops.h and X1EMpsGraphNpuCompiler.hpp.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#pragma once
#include "opd_internal.h"

// GEMM: A[M,K] B[K,N]. Convolution: A[Co/group,K] B[K,Ho*Wo].
// B is a virtual patch matrix: never allocate a full im2col in DDR.
typedef struct {
    uint32_t m, n, k, groups, batches, act;
    const Half *a, *b, *bias;
    Half *out;
    const Conv *conv;
    uint32_t pitch, inPitch, outPitch, inWidth;
    // Cascades keep global y coordinates but address compact VTCM windows.
    uint32_t inputPlane, outputPlane, inputStart, yStart;
    bool packedA, packedB, ig3, transpose, tileIn, tileOut, biasRows;
    bool hmxRequired, hvxRequired;
} Matrix;

static inline uint32_t tiles(uint32_t n) {
    return (n >> 5) + !!(n & 31u);
}
static inline uint32_t packedSize(uint32_t rows, uint32_t cols) {
    return product(tiles(rows), tiles(cols), 1024, 1);
}
static inline uint32_t aIndex(uint32_t row, uint32_t col, uint32_t k) {
    return ((row >> 5) * tiles(k) + (col >> 5)) * 1024 + tileIndex(row & 31, col & 31);
}
static inline uint32_t ncIndex(uint32_t row, uint32_t col, uint32_t m) {
    return ((col >> 5) * tiles(m) + (row >> 5)) * 1024 + tileIndex(row & 31, col & 31);
}
// Batches have separate tile grids. Only an unannotated source may
// infer its stride from the extent: flat and row-aligned often tie.
static inline uint32_t ncPitch(Buffer buf, uint32_t n, uint32_t c, uint32_t h, uint32_t w, uint32_t known,
                               bool row) {
    uint32_t padded = tiles(w) * 32;
    if (known && known != w && known != padded) return 0;
    if (known ? known == w : !row) {
        if (product(n, tiles(c), tiles(h * w), 2048) == buf.bytes) return w;
        if (known) return 0;
    }
    return product(n * tiles(c), h, tiles(w), 2048) == buf.bytes ? padded : 0;
}

static inline Half leftAt(const Matrix *p, uint32_t group, uint32_t i, uint32_t k) {
    uint32_t r = group * p->m + i;
    const Conv *c = p->conv;
    if (c && p->ig3) {
        uint32_t start = r & ~511u, block = minimum(c->co - start, 512);
        uint32_t stride = tiles(c->ci * 4);
        uint32_t base = ((start >> 5) * 3 + (k / 3 % 3) * tiles(block)) * stride * 1024;
        return p->a[base + aIndex(r - start, k / 9 * 4 + k % 3, c->ci * 4)];
    }
    uint32_t pitch = p->k;
    if (c && p->pitch != c->kw) {
        k += k / c->kw;
        pitch = p->k / c->kw * p->pitch;
    }
    if (p->packedA) return p->a[aIndex(r, k, pitch)];
    if (c && p->packedB) return p->a[ncIndex(k, r, pitch)];
    return p->a[r * pitch + k];
}

static inline Half rightAt(const Matrix *p, uint32_t batch, uint32_t group, uint32_t k, uint32_t j) {
    const Conv *c = p->conv;
    if (!c) {
        if (p->inWidth) j = (j / p->inWidth) * p->inPitch + j % p->inWidth;
        if (p->packedB || p->tileIn) return p->b[ncIndex(k, j, p->k)];
        return p->b[p->transpose ? j * p->k + k : k * p->n + j];
    }
    uint32_t y = (p->yStart + j / c->wo) * c->sh + k / c->kw % c->kh - c->ph;
    uint32_t x = (j % c->wo) * c->sw + k % c->kw - c->pw;
    if (y >= c->hi || x >= c->wi) return 0;
    uint32_t ch = group * (c->ci / c->groups) + k / (c->kw * c->kh);
    if (p->tileIn) return p->b[batch * p->inputPlane + ncIndex(ch, y * p->inPitch + x, c->ci)];
    if (!c->nhwc) return p->b[(batch * c->ci + ch) * p->inputPlane + (y - p->inputStart) * c->wi + x];
    return p->b[imageIndex(true, batch, ch, y, x, c->ci, c->hi, c->wi)];
}
static inline uint32_t resultIndex(const Matrix *p, uint32_t b, uint32_t r, uint32_t j) {
    const Conv *c = p->conv;
    if (!c) return p->tileOut ? ncIndex(r, j, p->m) : r * p->n + j;
    if (p->tileOut) return b * p->outputPlane + ncIndex(r, (j / c->wo) * p->outPitch + j % c->wo, c->co);
    return c->nhwc ? (b * p->n + j) * c->co + r : (b * c->co + r) * p->outputPlane + j;
}
static inline void writeAt(const Matrix *p, uint32_t b, uint32_t g, uint32_t i, uint32_t j, float sum) {
    uint32_t r = g * p->m + i;
    if (p->bias) sum += halfFloat(p->bias[p->biasRows ? r : j]);
    p->out[resultIndex(p, b, r, j)] = floatHalf(unary(sum, p->act));
}

int prepareConv(Matrix *result, const Conv *c, uint32_t flags, Buffer in, Buffer weights, Buffer bias,
                Buffer out);
int executeMatrix(const Matrix *p, uint32_t *backend);
