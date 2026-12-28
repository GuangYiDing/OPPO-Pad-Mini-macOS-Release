// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dense panel ordering follows sqlsec/Snapdragon-Hackintosh eaa3489,
// tools/cdsp-npu/npu_hmx_ops.h. Copyright (c) 2026 sqlsec and the
// Snapdragon Hackintosh contributors.
#pragma once
#include "dense.h"

// For each physical row, form all three horizontal taps from one window.
// The stride-two case deinterleaves 128 pixels, then inserts the 129th.
// Mask the adjacent row before extracting taps at either image boundary.
static inline void depthTaps(const Half *row, const Half *end, unsigned width, unsigned x, unsigned n,
                             unsigned stride, unsigned pad, Vec tap[3]) {
    unsigned start = x < pad ? 0 : x - pad;
    const Half *s = row + start;
    unsigned have = width - start;
    Vec lo = rowPrefix(s, minimum(64, have), end);
    if (stride == 1) {
        // Keep only the two halo samples; no temporary row or copy calls.
        unsigned tail = 0;
        if (have >= 66)
            __builtin_memcpy(&tail, s + 64, 4);
        else if (have == 65)
            tail = s[64];
        Vec hi = Q6_V_vsplat_R(tail);
        if (x < pad) {
            tap[0] = Q6_V_vlalign_VVI(lo, Q6_V_vzero(), 2);
            tap[1] = lo;
            tap[2] = Q6_V_valign_VVI(hi, lo, 2);
        } else {
            tap[0] = lo;
            tap[1] = Q6_V_valign_VVI(hi, lo, 2);
            tap[2] = Q6_V_valign_VVI(hi, lo, 4);
        }
    } else {
        Vec hi = have > 64 ? rowPrefix(s + 64, minimum(64, have - 64), end) : Q6_V_vzero();
        HVX_VectorPair pair = Q6_W_vdeal_VVR(hi, lo, -2);
        Vec even = Q6_V_lo_W(pair), odd = Q6_V_hi_W(pair);
        if (x < pad) {
            tap[0] = Q6_V_vlalign_VVI(odd, Q6_V_vzero(), 2);
            tap[1] = even;
            tap[2] = odd;
        } else {
            tap[0] = even;
            tap[1] = odd;
            Vec last = n == 64 && have > 128 ? broadcast(s[128]) : Q6_V_vzero();
            tap[2] = Q6_V_valign_VVI(last, even, 2);
        }
    }
}

// A 3-channel 3x3 stem has exactly 27 logical taps: one HMX K tile,
// or one reusable HVX panel. A vector may straddle two image rows.
static bool rgbLayout(const Matrix *p) {
    const Conv *c = p->conv;
    return c && c->ci == 3 && c->kh == 3 && c->kw == 3 && c->groups == 1 && !c->nhwc && !p->tileIn &&
           !p->tileOut && c->wo >= 64 && c->co <= 32 && c->sw <= 2 && c->ph <= 1 && c->pw <= 1 &&
           (c->wo - 1) * c->sw < c->wi + c->pw;
}

static inline void rgbRow(const Matrix *p, unsigned b, unsigned channel, unsigned y, unsigned x, unsigned n,
                          Vec tap[3]) {
    const Conv *c = p->conv;
    if (y >= c->hi) {
        tap[0] = tap[1] = tap[2] = Q6_V_vzero();
        return;
    }
    const Half *row = p->b + (b * 3 + channel) * p->inputPlane + y * c->wi;
    depthTaps(row, p->b + (b * 3 + channel + 1) * p->inputPlane, c->wi, x * c->sw, n, c->sw, c->pw, tap);
}

static void rgbPanel(const Matrix *p, unsigned b, unsigned j, unsigned n, Vec *panel) {
    const Conv *c = p->conv;
    unsigned x = j % c->wo, top = j / c->wo * c->sh - c->ph;
    unsigned first = minimum(n, c->wo - x);
    for (unsigned ch = 0; ch < 3; ++ch)
        for (unsigned dy = 0; dy < 3; ++dy) {
            Vec *tap = panel + ch * 9 + dy * 3;
            rgbRow(p, b, ch, top + dy, x, first, tap);
            if (first != n) {
                Vec tail[3];
                rgbRow(p, b, ch, top + dy + c->sh, 0, n - first, tail);
                for (unsigned k = 0; k < 3; ++k)
                    tap[k] = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * first), tap[k],
                                           Q6_V_vror_VR(tail[k], 128 - 2 * first));
            }
        }
}

typedef struct {
    const Matrix *p;
    unsigned colBands, rowBands, rows;
    bool rgb;
} DenseJob;

// Keep one K x 64 RHS panel per worker. All output-channel groups reuse
// it. Hoist the tile lookup out of the MAC loop even for packed 1x1 weights.
static void denseBand(unsigned id, unsigned nt, void *ctx) {
    const DenseJob *job = ctx;
    const Matrix *p = job->p;
    unsigned tasks = p->batches * job->rowBands * job->colBands;
    Vec *rhs = (Vec *)workspace.base + id * p->k;
    for (unsigned task = id; task < tasks; task += nt) {
        if (!((task - id) & 63) && graphExpired()) return;
        unsigned b = task / (job->rowBands * job->colBands);
        unsigned j = task % job->colBands * 64, n = minimum(64, p->n - j);
        unsigned first = task / job->colBands % job->rowBands * job->rows;
        unsigned stop = minimum(first + job->rows, p->m);
        if (job->rgb)
            rgbPanel(p, b, j, n, rhs);
        else
            for (unsigned k = 0; k < p->k; ++k) rhs[k] = load(denseInput(p, b, k, j), 2 * n);
        for (unsigned i = first; i < stop; i += 4) {
            Pair acc[4] = {0};
            for (unsigned k0 = 0; k0 < p->k; k0 += 32) {
                unsigned depth = minimum(32, p->k - k0);
                if (p->packedA) {
                    const Half *a = p->a + aIndex(i, k0, p->k);
                    for (unsigned k = 0; k < depth; ++k) {
                        Vec v = rhs[k0 + k];
                        accumulate(&acc[0], broadcast(a[2 * k]), v);
                        accumulate(&acc[1], broadcast(a[2 * k + 1]), v);
                        accumulate(&acc[2], broadcast(a[64 + 2 * k]), v);
                        accumulate(&acc[3], broadcast(a[64 + 2 * k + 1]), v);
                    }
                } else {
                    const Half *a = p->a + i * p->k + k0;
                    for (unsigned k = 0; k < depth; ++k) {
                        Vec v = rhs[k0 + k];
                        accumulate(&acc[0], broadcast(a[k]), v);
                        accumulate(&acc[1], broadcast(a[p->k + k]), v);
                        accumulate(&acc[2], broadcast(a[2 * p->k + k]), v);
                        accumulate(&acc[3], broadcast(a[3 * p->k + k]), v);
                    }
                }
            }
            for (unsigned r = 0; r < 4; ++r) {
                if (p->bias)
                    accumulate(&acc[r], p->biasRows ? broadcast(p->bias[i + r]) : load(p->bias + j, n * 2),
                               broadcast(0x3c00));
                Vec v = narrow(acc[r].even, acc[r].odd);
                store(p->out + resultIndex(p, b, i + r, j), activate16(v, p->act), 2 * n);
            }
        }
    }
}

static bool runDense(const Matrix *p) {
    bool rgb = rgbLayout(p);
    if ((!rgb && !denseLayout(p)) || p->m % 4 || p->k > workspace.bytes / (MAX_WORKERS * sizeof(Vec)))
        return false;
    Matrix stem;
    if (rgb) {
        unsigned offset = MAX_WORKERS * p->k * sizeof(Vec);
        if (workspace.bytes - offset < 2 * p->m * p->k) return false;
        Half *weights = (Half *)((uint8_t *)workspace.base + offset);
        for (unsigned i = 0; i < p->m; ++i)
            for (unsigned k = 0; k < p->k; ++k) weights[i * p->k + k] = leftAt(p, 0, i, k);
        stem = *p;
        stem.a = weights;
        stem.packedA = false;
        p = &stem;
    }
    unsigned cols = (p->n + 63) / 64;
    unsigned rows = cols >= MAX_WORKERS ? p->m : 32;
    DenseJob job = {p, cols, (p->m + rows - 1) / rows, rows, rgb};
    parallel(p->batches * job.rowBands * cols, denseBand, &job);
    return true;
}

static void depthBand(unsigned id, unsigned nt, void *ctx) {
    const Matrix *p = ctx;
    const Conv *c = p->conv;
    unsigned rows = p->n / c->wo;
    for (unsigned task = id; task < p->batches * c->ci * rows; task += nt) {
        unsigned plane = task / rows, ch = plane % c->ci, row = task % rows;
        unsigned top = (p->yStart + row) * c->sh;
        const Half *weights = p->a + ch * 9;
        for (unsigned j = 0; j < c->wo; j += 64) {
            unsigned n = minimum(64, c->wo - j);
            Pair acc = {0};
            for (unsigned dy = 0; dy < 3; ++dy) {
                unsigned y = top + dy - c->ph;
                if (y >= c->hi) continue;
                const Half *in = p->b + plane * p->inputPlane + (y - p->inputStart) * c->wi;
                Vec tap[3];
                depthTaps(in, p->b + p->batches * c->ci * p->inputPlane, c->wi, j * c->sw, n, c->sw, c->pw,
                          tap);
                for (unsigned k = 0; k < 3; ++k) accumulate(&acc, tap[k], broadcast(weights[dy * 3 + k]));
            }
            if (p->bias) accumulate(&acc, broadcast(p->bias[ch]), broadcast(0x3c00));
            Vec v = narrow(acc.even, acc.odd);
            store(p->out + plane * p->outputPlane + row * c->wo + j, activate16(v, p->act), 2 * n);
        }
    }
}

static bool depthLayout(const Matrix *p) {
    const Conv *c = p->conv;
    if (!c || c->nhwc || p->tileIn || p->tileOut || p->packedA || p->packedB || c->ci != c->co ||
        c->groups != c->ci || c->kh != 3 || c->kw != 3 || p->pitch != 3 || c->sw > 2 || c->pw > 1 ||
        c->ph > 1 || (c->wo - 1) * c->sw >= c->wi + c->pw)
        return false;
    return true;
}

// Slide a 3-row window down one NCHW strip, masking the last vector.
// Only two partial sums survive between iterations; no temporary im2col.
typedef struct {
    Vec left, mid, right;
} Strip;

static inline Strip stripAt(const Matrix *p, const Half *base, unsigned y, unsigned x, bool full) {
    const Conv *c = p->conv;
    if (y >= c->hi) return (Strip){0};
    const Half *s = base + (y - p->inputStart) * c->wi + x;
    Vec v = full ? load(s, 128)
                 : rowPrefix(s, minimum(64, c->wi - x), p->b + p->batches * c->ci * p->inputPlane);
    Vec prev = x ? load(s - 64, 128) : Q6_V_vzero();
    Vec next = x + 64 < c->wi ? (full ? load(s + 64, 128) : broadcast(s[64])) : Q6_V_vzero();
    return (Strip){Q6_V_vlalign_VVI(v, prev, 2), v, Q6_V_valign_VVI(next, v, 2)};
}

// Keep the no-bias full-width loop free of tail predicates and extra MACs.
static inline __attribute__((always_inline)) void strips(unsigned id, unsigned nt, void *ctx, bool full) {
    const Matrix *p = ctx;
    const Conv *c = p->conv;
    unsigned bands = full ? c->wi / 64 : (c->wi + 63) / 64, rows = p->n / c->wo;
    for (unsigned task = id; task < p->batches * c->ci * bands; task += nt) {
        unsigned plane = task / bands, ch = plane % c->ci, x = (task % bands) * 64;
        const Half *base = p->b + plane * p->inputPlane, *w = p->a + ch * 9;
        Half *dst = p->out + plane * p->outputPlane + x;
        Vec weights[9];
        for (unsigned k = 0; k < 9; ++k) weights[k] = broadcast(w[k]);
        Vec bias = !full && p->bias ? broadcast(p->bias[ch]) : Q6_V_vzero();
        unsigned bytes = full ? 128 : 2 * minimum(c->wi - x, 64);
        // Each input row contributes to three outputs. Interleave the
        // independent accumulation chains without reordering any dot product.
        Pair top = {0}, middle = {0};
        for (unsigned y = 0; y < rows + 2; ++y) {
            Strip d = stripAt(p, base, p->yStart + y - 1, x, full);
            Pair next = {0};
            accumulate(&next, d.left, weights[0]);
            accumulate(&top, d.left, weights[3]);
            accumulate(&middle, d.left, weights[6]);
            accumulate(&next, d.mid, weights[1]);
            accumulate(&top, d.mid, weights[4]);
            accumulate(&middle, d.mid, weights[7]);
            accumulate(&next, d.right, weights[2]);
            accumulate(&top, d.right, weights[5]);
            accumulate(&middle, d.right, weights[8]);
            if (y >= 2) {
                if (!full && p->bias) accumulate(&middle, bias, broadcast(0x3c00));
                Vec v = narrow(middle.even, middle.odd);
                if (p->act) v = Q6_Vhf_vmax_VhfVhf(v, Q6_V_vzero());
                if (!full && p->act == X1E_NPU_ACT_RELU6) v = Q6_Vhf_vmin_VhfVhf(v, broadcast(0x4600));
                store(dst + (y - 2) * c->wo, v, bytes);
            }
            middle = top;
            top = next;
        }
    }
}

static void stripBand(unsigned id, unsigned nt, void *ctx) {
    strips(id, nt, ctx, false);
}
static void fullStripBand(unsigned id, unsigned nt, void *ctx) {
    strips(id, nt, ctx, true);
}

// At stride two the bottom window becomes the top of the next output.
// Keep three even/odd neighbours in registers and split work by strip.
static inline Strip strideRow(const Matrix *p, const Half *base, unsigned y, unsigned x) {
    const Conv *c = p->conv;
    if (y >= c->hi) return (Strip){0};
    const Half *s = base + (y - p->inputStart) * c->wi + x;
    const Half *end = p->b + p->batches * c->ci * p->inputPlane;
    unsigned have = c->wi - x;
    Vec a = rowPrefix(s, minimum(have, 64), end);
    Vec b = have > 64 ? rowPrefix(s + 64, minimum(have - 64, 64), end) : Q6_V_vzero();
    HVX_VectorPair pair = Q6_W_vdeal_VVR(b, a, -2);
    Vec even = Q6_V_lo_W(pair), odd = Q6_V_hi_W(pair);
    Vec halo = have > 128 ? broadcast(s[128]) : Q6_V_vzero();
    return (Strip){even, odd, Q6_V_valign_VVI(halo, even, 2)};
}

static void strideBand(unsigned id, unsigned nt, void *ctx) {
    const Matrix *p = ctx;
    const Conv *c = p->conv;
    unsigned bands = (c->wo + 63) / 64, rows = p->n / c->wo;
    for (unsigned t = id; t < p->batches * c->ci * bands; t += nt) {
        unsigned plane = t / bands, ch = plane % c->ci, x = t % bands * 64;
        const Half *in = p->b + plane * p->inputPlane;
        Half *out = p->out + plane * p->outputPlane + x;
        Vec w[9];
        for (unsigned k = 0; k < 9; ++k) w[k] = broadcast(p->a[ch * 9 + k]);
        Vec bias = p->bias ? broadcast(p->bias[ch]) : Q6_V_vzero();
        Strip a = strideRow(p, in, p->yStart * 2, x * 2);
        for (unsigned r = 0; r < rows; ++r) {
            unsigned y = 2 * (p->yStart + r);
            Strip b = strideRow(p, in, y + 1, x * 2), d = strideRow(p, in, y + 2, x * 2);
            Pair acc = {0};
            accumulate(&acc, a.left, w[0]);
            accumulate(&acc, a.mid, w[1]);
            accumulate(&acc, a.right, w[2]);
            accumulate(&acc, b.left, w[3]);
            accumulate(&acc, b.mid, w[4]);
            accumulate(&acc, b.right, w[5]);
            accumulate(&acc, d.left, w[6]);
            accumulate(&acc, d.mid, w[7]);
            accumulate(&acc, d.right, w[8]);
            if (p->bias) accumulate(&acc, bias, broadcast(0x3c00));
            Vec v = narrow(acc.even, acc.odd);
            if (p->act) v = Q6_Vhf_vmax_VhfVhf(v, Q6_V_vzero());
            if (p->act == X1E_NPU_ACT_RELU6) v = Q6_Vhf_vmin_VhfVhf(v, broadcast(0x4600));
            store(out + r * c->wo, v, 2 * minimum(c->wo - x, 64));
            a = d;
        }
    }
}

static bool runDepth(const Matrix *p) {
    if (!depthLayout(p)) return false;
    const Conv *c = p->conv;
    unsigned strips = p->batches * c->ci * ((c->wo + 63) / 64);
    if (p->act <= X1E_NPU_ACT_RELU6 && c->sh == 1 && c->sw == 1 && c->ph == 1 && c->pw == 1 &&
        c->hi == c->ho && c->wi == c->wo) {
        bool full = !p->bias && p->act <= X1E_NPU_ACT_RELU && !(c->wi & 63);
        parallel(strips, full ? fullStripBand : stripBand, (void *)p);
    } else if (p->act <= X1E_NPU_ACT_RELU6 && c->sh == 2 && c->sw == 2 && !c->ph && !c->pw)
        parallel(strips, strideBand, (void *)p);
    else
        parallel(p->batches * p->groups * (p->n / c->wo), depthBand, (void *)p);
    return true;
}
