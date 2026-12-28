// SPDX-License-Identifier: BSD-2-Clause-Patent
// Multi-tile packing and vector row extraction adapted from
// sqlsec/Snapdragon-Hackintosh eaa3489, tools/cdsp-npu/npu_hmx_ops.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#pragma once
#include "dense.h"

typedef struct {
    const Matrix *p;
    Half *a, *b, *out;
    unsigned batch, i, j, mt, nt, kt;
    bool rgb;
} BlockJob;

static void packLeftBand(unsigned id, unsigned nt, void *ctx) {
    const BlockJob *q = ctx;
    const Matrix *p = q->p;
    if (!p->packedA && !(p->k & 63) && !(p->m & 31)) {
        // A 128-byte read spans two K tiles. Shuffling both rows once
        // writes two complete tile rows and avoids 64-byte tail copies.
        for (unsigned t = 2 * id; t < q->mt * q->kt; t += 2 * nt) {
            unsigned i = q->i + t / q->kt * 32, k = t % q->kt * 32;
            const Half *src = p->a + i * p->k + k;
            Vec *tile = (Vec *)(q->a + t * 1024);
#pragma clang loop unroll_count(4)
            for (unsigned r = 0; r < 32; r += 2) {
                Vec lo = load(src + r * p->k, 128), hi = load(src + (r + 1) * p->k, 128);
                HVX_VectorPair both = Q6_W_vshuff_VVR(hi, lo, -2);
                tile[r / 2] = Q6_V_lo_W(both);
                tile[16 + r / 2] = Q6_V_hi_W(both);
            }
        }
        return;
    }
    for (unsigned t = id; t < q->mt * q->kt; t += nt) {
        unsigned i = q->i + t / q->kt * 32, k = t % q->kt * 32;
        unsigned m = minimum(32, p->m - i), depth = minimum(32, p->k - k);
        Half *tile = q->a + t * 1024;
        if (q->rgb) {
            __builtin_memset(tile, 0, 2048);
            for (unsigned r = 0; r < m; ++r)
                for (unsigned l = 0; l < 27; ++l) tile[tileIndex(r, l)] = leftAt(p, 0, r, l);
        } else if (p->packedA && depth == 32 && m == 32) {
            const Half *src = p->a + aIndex(i, k, p->k);
            for (unsigned r = 0; r < 16; ++r) ((Vec *)tile)[r] = load(src + r * 64, 128);
        } else if (p->packedA) {
            __builtin_memset(tile, 0, 2048);
            for (unsigned r = 0; r < m; ++r)
                for (unsigned l = 0; l < depth; ++l)
                    tile[tileIndex(r, l)] = p->a[aIndex(i + r, k + l, p->k)];
        } else {
            for (unsigned r = 0; r < 32; r += 2) {
                Vec lo = r < m ? load(p->a + (i + r) * p->k + k, depth * 2) : Q6_V_vzero();
                Vec hi = r + 1 < m ? load(p->a + (i + r + 1) * p->k + k, depth * 2) : Q6_V_vzero();
                ((Vec *)tile)[r / 2] = Q6_V_lo_W(Q6_W_vshuff_VVR(hi, lo, -2));
            }
        }
    }
}

static void packRightBand(unsigned id, unsigned nt, void *ctx) {
    const BlockJob *q = ctx;
    const Matrix *p = q->p;
    unsigned pairs = (q->nt + 1) / 2;
    for (unsigned t = id; t < pairs * q->kt; t += nt) {
        unsigned column = t / q->kt * 2, k = t % q->kt * 32;
        unsigned j = q->j + column * 32, n = minimum(column + 1 < q->nt ? 64 : 32, p->n - j);
        unsigned depth = minimum(32, p->k - k);
        Vec *tile = (Vec *)(q->b + (column * q->kt + t % q->kt) * 1024);
        if (q->rgb) {
            Vec panel[32] __attribute__((aligned(128)));
            rgbPanel(p, q->batch, j, n, panel);
            for (unsigned r = 27; r < 32; ++r) panel[r] = Q6_V_vzero();
            for (unsigned r = 0; r < 32; r += 2) {
                HVX_VectorPair both = Q6_W_vshuff_VVR(panel[r + 1], panel[r], -2);
                tile[r / 2] = Q6_V_lo_W(both);
                if (column + 1 < q->nt) tile[16 + r / 2] = Q6_V_hi_W(both);
            }
            continue;
        }
        if (n == 64 && depth == 32) {
            const Half *src = denseInput(p, q->batch, k, j);
            unsigned step = p->conv ? p->inputPlane : p->n;
#pragma clang loop unroll_count(4)
            for (unsigned r = 0; r < 32; r += 2) {
                Vec a = load(src + r * step, 128), b = load(src + (r + 1) * step, 128);
                HVX_VectorPair both = Q6_W_vshuff_VVR(b, a, -2);
                tile[r / 2] = Q6_V_lo_W(both);
                tile[q->kt * 16 + r / 2] = Q6_V_hi_W(both);
            }
            continue;
        }
        for (unsigned r = 0; r < 32; r += 2) {
            Vec a = r < depth ? load(denseInput(p, q->batch, k + r, j), 2 * n) : Q6_V_vzero();
            Vec b = r + 1 < depth ? load(denseInput(p, q->batch, k + r + 1, j), 2 * n) : Q6_V_vzero();
            HVX_VectorPair both = Q6_W_vshuff_VVR(b, a, -2);
            tile[r / 2] = Q6_V_lo_W(both);
            if (column + 1 < q->nt) tile[q->kt * 16 + r / 2] = Q6_V_hi_W(both);
        }
    }
}

// Add a rank-one product while the accumulator is still wide. For a row
// bias only the first K column of A and first K row of B are nonzero.
// The constant side is shared by all tiles in that dimension.
static void biasLeft(Half *a, const Half *bias, unsigned m) {
    __builtin_memset(a, 0, 2048);
    for (unsigned r = 0; r < m; ++r) a[tileIndex(r, 0)] = bias ? bias[r] : 0x3c00;
}

static void biasRight(Half *b, const Half *bias, unsigned n) {
    __builtin_memset(b, 0, 2048);
    Vec values = bias ? load(bias, n * 2) : broadcast(0x3c00);
    *(Vec *)b = Q6_V_lo_W(Q6_W_vshuff_VVR(Q6_V_vzero(), values, -2));
}

static inline void emitRow(const Matrix *p, Vec v, unsigned b, unsigned row, unsigned j, unsigned n) {
    store(p->out + resultIndex(p, b, row, j), activate16(v, p->act), 2 * n);
}

static void unpackBand(unsigned id, unsigned nt, void *ctx) {
    const BlockJob *q = ctx;
    const Matrix *p = q->p;
    unsigned pairs = (q->nt + 1) / 2;
    for (unsigned t = id; t < q->mt * pairs; t += nt) {
        unsigned row = t / pairs, col = t % pairs * 2;
        unsigned i = q->i + row * 32, j = q->j + col * 32, m = minimum(32, p->m - i);
        unsigned n = minimum(col + 1 < q->nt ? 64 : 32, p->n - j);
        const Vec *tile = (const Vec *)(q->out + (row * q->nt + col) * 1024);
        if (n == 64 && !(m & 1) && p->act <= X1E_NPU_ACT_RELU6) {
            unsigned step = p->conv ? p->outputPlane : p->n;
            Half *dst = p->out + resultIndex(p, q->batch, i, j);
            Vec zero = Q6_V_vzero();
#pragma clang loop unroll_count(4)
            for (unsigned r = 0; r < m; r += 2) {
                HVX_VectorPair rows = Q6_W_vdeal_VVR(tile[16 + r / 2], tile[r / 2], -2);
                Vec lo = Q6_V_lo_W(rows), hi = Q6_V_hi_W(rows);
                if (p->act) {
                    lo = Q6_Vhf_vmax_VhfVhf(lo, zero);
                    hi = Q6_Vhf_vmax_VhfVhf(hi, zero);
                    if (p->act == X1E_NPU_ACT_RELU6) {
                        lo = Q6_Vhf_vmin_VhfVhf(lo, broadcast(0x4600));
                        hi = Q6_Vhf_vmin_VhfVhf(hi, broadcast(0x4600));
                    }
                }
                store(dst + r * step, lo, 128);
                store(dst + (r + 1) * step, hi, 128);
            }
            continue;
        }
        for (unsigned r = 0; r < m; r += 2) {
            Vec hi = col + 1 < q->nt ? tile[16 + r / 2] : Q6_V_vzero();
            HVX_VectorPair rows = Q6_W_vdeal_VVR(hi, tile[r / 2], -2);
            emitRow(p, Q6_V_lo_W(rows), q->batch, i + r, j, n);
            if (r + 1 < m) emitRow(p, Q6_V_hi_W(rows), q->batch, i + r + 1, j, n);
        }
    }
}

static void denseHmx(const Matrix *p, Half *scales, TileBlock block) {
    BlockJob q = {.p = p, .kt = tiles(p->k), .a = scales + 1024, .rgb = rgbLayout(p)};
    q.b = q.a + block.m * q.kt * 1024;
    q.out = q.b + block.n * q.kt * 1024;
    Half *ba = q.out + block.m * block.n * 1024;
    Half *bb = p->bias ? ba + block.m * 1024 : NULL;
    if (p->bias) {
        if (p->biasRows) biasRight(bb, NULL, 32);
        else biasLeft(ba, NULL, 32);
    }
    hmx_init_scales_1_0(scales);
    for (q.batch = 0; q.batch < p->batches; ++q.batch)
        for (q.i = 0; q.i < p->m; q.i += 32 * block.m) {
            q.mt = minimum(block.m, tiles(p->m - q.i));
            uint32_t stamp = phaseStart();
            parallel(1 + q.mt * q.kt / 8, packLeftBand, &q);
            if (p->bias && p->biasRows)
                for (unsigned i = 0; i < q.mt; ++i) {
                    unsigned row = q.i + 32 * i;
                    biasLeft(ba + i * 1024, p->bias + row, minimum(32, p->m - row));
                }
            PHASE_END(stamp, pack_us);
            for (q.j = 0; q.j < p->n; q.j += 32 * block.n) {
                if (graphExpired()) return;
                q.nt = minimum(block.n, tiles(p->n - q.j));
                stamp = phaseStart();
                parallel(1 + q.nt * q.kt / 8, packRightBand, &q);
                if (p->bias && !p->biasRows)
                    for (unsigned j = 0; j < q.nt; ++j) {
                        unsigned col = q.j + 32 * j;
                        biasRight(bb + j * 1024, p->bias + col, minimum(32, p->n - col));
                    }
                __asm__ volatile("syncht" ::: "memory");
                PHASE_END(stamp, pack_us);
                stamp = phaseStart();
                for (unsigned i = 0; i < q.mt; ++i)
                    for (unsigned j = 0; j < q.nt; ++j) {
                        hmx_clracc_f16();
                        for (unsigned k = 0; k < q.kt; k += 32)
                            hmx_load_mpy_deep_f16(q.a + (i * q.kt + k) * 1024, q.b + (j * q.kt + k) * 1024,
                                                  minimum(32, q.kt - k) * 2048 - 1);
                        if (p->bias)
                            hmx_load_mpy_deep_f16(ba + (p->biasRows ? i * 1024 : 0),
                                                  bb + (p->biasRows ? 0 : j * 1024), 2047);
                        hmx_set_bias_vtcm(scales);
                        hmx_store_after_f16(q.out + (i * q.nt + j) * 1024, 0);
                    }
                __asm__ volatile("syncht" ::: "memory");
                PHASE_END(stamp, hmx_us);
                stamp = phaseStart();
                parallel(1 + q.mt * q.nt / 8, unpackBand, &q);
                PHASE_END(stamp, unpack_us);
            }
        }
}

// A 3x3 depthwise patch has nine taps. Put three disjoint windows in
// K[0..26], with a matching three-row block diagonal A. At most one
// masked channel group at the end. Never read the next image row as padding.
static void depthHmx(const Matrix *p, Half *scales) {
    const Conv *c = p->conv;
    Half *a = scales + 1024, *b = a + 1024, *dst = b + 1024;
    hmx_init_scales_1_0(scales);
    for (unsigned batch = 0; batch < p->batches; ++batch)
        for (unsigned ch = 0; ch < c->ci; ch += 3) {
            if (graphExpired()) return;
            unsigned group = minimum(3, c->ci - ch);
            __builtin_memset(a, 0, 2048);
            for (unsigned l = 0; l < group; ++l)
                for (unsigned k = 0; k < 9; ++k) a[tileIndex(l, l * 9 + k)] = p->a[(ch + l) * 9 + k];
            if (p->bias)
                for (unsigned l = 0; l < group; ++l) a[tileIndex(l, 31)] = p->bias[ch + l];
            for (unsigned y = 0; y < p->n / c->wo; ++y)
                for (unsigned x = 0; x < c->wo; x += 32) {
                    unsigned n = minimum(32, c->wo - x);
                    Vec previous = Q6_V_vzero();
                    unsigned index = 0;
                    for (unsigned l = 0; l < group; ++l)
                        for (unsigned dy = 0; dy < 3; ++dy) {
                            unsigned iy = (p->yStart + y) * c->sh + dy - c->ph;
                            Vec tap[3] = {0};
                            if (iy < c->hi) {
                                const Half *row = p->b + (batch * c->ci + ch + l) * p->inputPlane +
                                                  (iy - p->inputStart) * c->wi;
                                depthTaps(row, p->b + (batch * c->ci + ch + l + 1) * p->inputPlane, c->wi,
                                          x * c->sw, n, c->sw, c->pw, tap);
                            }
                            for (unsigned k = 0; k < 3; ++k, ++index) {
                                if (index & 1)
                                    ((Vec *)b)[index / 2] =
                                        Q6_V_lo_W(Q6_W_vshuff_VVR(tap[k], previous, -2));
                                else
                                    previous = tap[k];
                            }
                        }
                    if (index & 1)
                        ((Vec *)b)[index / 2] = Q6_V_lo_W(Q6_W_vshuff_VVR(Q6_V_vzero(), previous, -2));
                    for (unsigned i = (index + 1) / 2; i < 16; ++i) ((Vec *)b)[i] = Q6_V_vzero();
                    if (p->bias) ((Vec *)b)[15] = Q6_V_vsplat_R(0x3c000000);
                    __asm__ volatile("syncht" ::: "memory");
                    hmx_clracc_f16();
                    hmx_load_mpy_deep_f16(a, b, 2047);
                    hmx_set_bias_vtcm(scales);
                    hmx_store_after_f16(dst, 0);
                    __asm__ volatile("syncht" ::: "memory");
                    for (unsigned l = 0; l < group; ++l) {
                        Vec v = Q6_Vh_vdeal_Vh(((Vec *)dst)[l / 2]);
                        if (l & 1) v = Q6_V_vror_VR(v, 64);
                        emitRow(p, v, batch, ch + l, y * c->wo + x, n);
                    }
                }
        }
}
