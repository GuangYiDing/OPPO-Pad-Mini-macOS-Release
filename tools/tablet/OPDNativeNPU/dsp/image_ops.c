// SPDX-License-Identifier: BSD-2-Clause-Patent
// HVX softmax and interleaving transpose adapted from sqlsec/Snapdragon-Hackintosh
// eaa3489, tools/cdsp-npu/npu_graph.h and npu_skel.c.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "image_ops.h"
#include "hvx_math.h"
#include "pool.h"

typedef struct {
    const Op *op;
    const View *src, *dst;
} Image;

void hvxCopy(void *out, const void *in, uint32_t bytes) {
    uint8_t *d = out;
    const uint8_t *s = in;
    if (!(((uintptr_t)d | (uintptr_t)s) & 127u)) {
        Vec *to = (Vec *)d;
        const Vec *from = (const Vec *)s;
        for (unsigned i = 0; i < bytes / 128; ++i) to[i] = from[i];
        if (bytes & 127) __builtin_memcpy(to + bytes / 128, from + bytes / 128, bytes & 127);
        return;
    }
    while (bytes >= 128) {
        store(d, load(s, 128), 128);
        d += 128;
        s += 128;
        bytes -= 128;
    }
    if (bytes) __builtin_memcpy(d, s, bytes);
}

typedef struct {
    uint8_t *dst;
    const uint8_t *src;
    unsigned bytes;
} CopyJob;

static void copyBand(unsigned id, unsigned nt, void *ctx) {
    const CopyJob *p = ctx;
    unsigned chunk = p->bytes / nt & ~127u;
    unsigned at = id * chunk, count = id + 1 == nt ? p->bytes - at : chunk;
    hvxCopy(p->dst + at, p->src + at, count);
}

void hvxCopySpan(void *dst, const void *src, unsigned bytes) {
    if (bytes < (64u << 10)) return hvxCopy(dst, src, bytes);
    CopyJob q = {dst, src, bytes};
    parallel(bytes >> 15, copyBand, &q);
}

static void convertBand(unsigned id, unsigned nt, void *ctx) {
    const Image *p = ctx;
    const View *a = p->src, *d = p->dst;
    for (unsigned i = id * 64; i < a->count; i += nt * 64) {
        unsigned n = minimum(a->count - i, 64), n0 = minimum(n, 32);
        if (a->type == X1E_NPU_DTYPE_FP32) {
            const float *x = (const float *)a->buf.ptr + i;
            Vec lo = load(x, 4 * n0), hi = n > 32 ? load(x + 32, 4 * (n - 32)) : Q6_V_vzero();
            store((Half *)d->buf.ptr + i, Q6_Vh_vdeal_Vh(narrow(lo, hi)), 2 * n);
        } else {
            Pair z = widen(load((const Half *)a->buf.ptr + i, 2 * n));
            HVX_VectorPair v = Q6_W_vshuff_VVR(z.odd, z.even, -4);
            float *y = (float *)d->buf.ptr + i;
            store(y, Q6_V_lo_W(v), 4 * n0);
            if (n > 32) store(y + 32, Q6_V_hi_W(v), 4 * (n - 32));
        }
    }
}
void hvxConvert(const View *src, const View *dst) {
    Image data = {NULL, src, dst};
    parallel(1 + src->count / 1024, convertBand, &data);
}

static float horizontal(Vec x, bool maximum) {
    for (unsigned step = 64; step >= 4; step >>= 1) {
        Vec y = Q6_V_vror_VR(x, step);
        x = maximum ? maxf(x, y) : add(x, y);
    }
    return bitsFloat(Q6_R_vextract_VR(x, 0));
}

typedef struct {
    const Half *x;
    Half *y;
    unsigned outer, dim, inner;
} Softmax;

static void softmaxBand(unsigned id, unsigned nt, void *ctx) {
    const Softmax *p = ctx;
    unsigned blocks = (p->inner + 63) / 64;
    for (unsigned t = id; t < p->outer * blocks; t += nt) {
        unsigned col = t % blocks * 64, base = (t / blocks) * p->inner * p->dim + col;
        const Half *x = p->x + base;
        Half *y = p->y + base;
        bool row = p->inner == 1;
        unsigned width = row ? p->dim : minimum(64, p->inner - col);
        unsigned step = row ? 64 : p->inner, span = p->dim * p->inner;
        Vec vmax = broadcast(0xfc00);
        for (unsigned j = 0; j < span; j += step) {
            unsigned n = row ? minimum(64, width - j) : width;
            Vec v = load(x + j, 2 * n);
            if (n < 64) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * n), v, broadcast(0xfc00));
            vmax = Q6_Vhf_vmax_VhfVhf(vmax, v);
        }
        Pair mx = widen(vmax), sum = {0};
        if (row) mx.odd = mx.even = sf(horizontal(maxf(mx.even, mx.odd), true));
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned j = 0; j < span; j += step) {
                unsigned n = row ? minimum(64, width - j) : width;
                Vec v = load(x + j, 2 * n);
                if (n < 64) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * n), v, broadcast(0xfc00));
                Pair z = widen(v);
                Vec e = exponential(sub(z.even, mx.even)), o = exponential(sub(z.odd, mx.odd));
                if (!pass) {
                    sum.even = add(sum.even, e);
                    sum.odd = add(sum.odd, o);
                } else
                    store(y + j, narrow(mul(e, sum.even), mul(o, sum.odd)), 2 * n);
            }
            if (!pass) {
                if (row)
                    sum.even = sum.odd = sf(1.f / horizontal(add(sum.even, sum.odd), false));
                else {
                    sum.even = reciprocal(sum.even);
                    sum.odd = reciprocal(sum.odd);
                }
            }
        }
    }
}
// Segmentation logits: normalize independent 64-pixel blocks. Keep
// exponentials at FP32 precision for the second pass instead of recomputing.
static void classBand(unsigned id, unsigned nt, void *ctx) {
    const Softmax *p = ctx;
    unsigned blocks = p->inner / 64;
    for (unsigned t = id; t < p->outer * blocks; t += nt) {
        unsigned base = (t / blocks) * p->inner * p->dim + (t % blocks) * 64;
        Vec max = load(p->x + base, 128);
        for (unsigned i = 1; i < p->dim; ++i)
            max = Q6_Vhf_vmax_VhfVhf(max, load(p->x + base + i * p->inner, 128));
        Pair mx = widen(max), sum = {0}, local[8];
        Pair *values = p->dim <= 8 ? local : (Pair *)workspace.base + id * p->dim;
        for (unsigned i = 0; i < p->dim; ++i) {
            Pair v = widen(load(p->x + base + i * p->inner, 128));
            values[i].even = exponential(sub(v.even, mx.even));
            values[i].odd = exponential(sub(v.odd, mx.odd));
            sum.even = add(sum.even, values[i].even);
            sum.odd = add(sum.odd, values[i].odd);
        }
        Vec a = reciprocal(sum.even), b = reciprocal(sum.odd);
        for (unsigned i = 0; i < p->dim; ++i) {
            Vec v = narrow(mul(a, values[i].even), mul(b, values[i].odd));
            store(p->y + base + i * p->inner, v, 128);
        }
    }
}

// Packed pairs are already in the even/odd order used by FP32 HVX.
// Use a common maximum to avoid overflow and retain the small probability.
static void pairSoftmaxBand(unsigned id, unsigned nt, void *ctx) {
    const Softmax *p = ctx;
    for (unsigned j = id * 32; j < p->outer; j += nt * 32) {
        unsigned bytes = 4 * minimum(32, p->outer - j);
        Pair v = widen(load(p->x + j * 2, bytes));
        Vec mx = maxf(v.even, v.odd);
        Vec a = exponential(sub(v.even, mx)), b = exponential(sub(v.odd, mx));
        Vec inv = reciprocal(add(a, b));
        store(p->y + j * 2, narrow(mul(a, inv), mul(b, inv)), bytes);
    }
}

void hvxSoftmax(const Half *x, Half *y, uint32_t outer, uint32_t dim, uint32_t inner) {
    Softmax p = {x, y, outer, dim, inner};
    if (inner == 1 && dim == 2) {
        parallel((outer + 31) / 32, pairSoftmaxBand, &p);
        return;
    }
    bool cached = dim <= 8 || dim <= workspace.bytes / (MAX_WORKERS * sizeof(Pair));
    parallel(outer * ((inner + 63) / 64), cached && !(inner & 63) ? classBand : softmaxBand, &p);
}

// For small windows reduce taps, not lanes. A stride-two load first
// separates adjacent x pairs, leaving 64 independent output pixels.
static void pool22Band(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const uint32_t *p = job->op->p;
    unsigned h = p[3], w = p[4], sy = one(p[7]), sx = one(p[8]);
    unsigned oh = job->dst->dims[2], ow = job->dst->dims[3];
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned row = id; row < job->dst->count / ow; row += nt) {
        unsigned srcRow = (row / oh * h + row % oh * sy) * w;
        for (unsigned x = 0; x < ow; x += 64) {
            unsigned n = minimum(64, ow - x);
            Vec taps[4];
            for (unsigned k = 0; k < 2; ++k) {
                const Half *a = in + srcRow + x * sx + k * w;
                if (sx == 1) {
                    taps[2 * k] = load(a, 2 * n);
                    taps[2 * k + 1] = load(a + 1, 2 * n);
                } else {
                    Vec lo = load(a, minimum(4 * n, 128));
                    Vec hi = n > 32 ? load(a + 64, 4 * n - 128) : Q6_V_vzero();
                    HVX_VectorPair pair = Q6_W_vdeal_VVR(hi, lo, -2);
                    taps[2 * k] = Q6_V_lo_W(pair);
                    taps[2 * k + 1] = Q6_V_hi_W(pair);
                }
            }
            Vec result;
            if (p[0] == X1E_NPU_POOL_MAX) {
                Vec a = Q6_Vhf_vmax_VhfVhf(taps[0], taps[1]), b = Q6_Vhf_vmax_VhfVhf(taps[2], taps[3]);
                result = Q6_Vhf_vmax_VhfVhf(a, b);
            } else {
                Pair sum = widen(taps[0]);
                for (unsigned i = 1; i < 4; ++i) {
                    Pair v = widen(taps[i]);
                    sum.even = add(sum.even, v.even);
                    sum.odd = add(sum.odd, v.odd);
                }
                result = narrow(mul(sum.even, sf(.25f)), mul(sum.odd, sf(.25f)));
            }
            store(out + row * ow + x, activate16(result, job->op->act), 2 * n);
        }
    }
}

static void poolBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const Op *op = job->op;
    const uint32_t *p = op->p;
    bool nhwc = op->flags & X1E_NPU_FLAG_NHWC, global = p[0] == X1E_NPU_POOL_GLOBAL_AVG;
    bool maximum = p[0] == X1E_NPU_POOL_MAX;
    unsigned channels = p[2], h = p[3], w = p[4], oh = job->dst->dims[nhwc ? 1 : 2],
             ow = job->dst->dims[nhwc ? 2 : 3];
    unsigned kh = global ? h : p[5], kw = global ? w : p[6], sy = one(p[7]), sx = one(p[8]);
    unsigned py = global ? 0 : p[9], px = global ? 0 : p[10];
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned t = id; t < job->dst->count; t += nt) {
        unsigned b = t / (channels * oh * ow), c = nhwc ? t % channels : t / (oh * ow) % channels;
        unsigned y = (nhwc ? t / channels : t) / ow % oh, x = (nhwc ? t / channels : t) % ow;
        unsigned top = y * sy, left = x * sx;
        unsigned y0 = top > py ? top - py : 0, x0 = left > px ? left - px : 0;
        unsigned y1 = minimum(h, top + kh - py), x1 = minimum(w, left + kw - px);
        Vec mx = broadcast(0xfc00);
        Pair sum = {0};
        for (unsigned r = y0; r < y1; ++r)
            for (unsigned s = x0; s < x1; s += 64) {
                unsigned n = minimum(64, x1 - s), start = imageIndex(nhwc, b, c, r, s, channels, h, w);
                Vec v;
                if (nhwc) {
                    Half tmp[64];
                    for (unsigned i = 0; i < n; ++i) tmp[i] = in[start + i * channels];
                    v = load(tmp, 2 * n);
                } else
                    v = load(in + start, 2 * n);
                if (maximum) {
                    if (n < 64) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * n), v, broadcast(0xfc00));
                    mx = Q6_Vhf_vmax_VhfVhf(mx, v);
                } else {
                    Pair a = widen(v);
                    sum.even = add(sum.even, a.even);
                    sum.odd = add(sum.odd, a.odd);
                }
            }
        float value;
        if (maximum) {
            Pair m = widen(mx);
            value = horizontal(maxf(m.even, m.odd), true);
        } else
            value = horizontal(add(sum.even, sum.odd), false) / ((y1 - y0) * (x1 - x0));
        out[t] = floatHalf(unary(value, op->act));
    }
}
void hvxPool(const Op *op, const View *src, const View *dst) {
    Image job = {op, src, dst};
    const uint32_t *p = op->p;
    unsigned oh = dst->dims[2], ow = dst->dims[3];
    if (!op->flags && p[0] == X1E_NPU_POOL_GLOBAL_AVG) {
        Op flat = *op;
        flat.p[3] = 1;
        flat.p[4] = p[3] * p[4];
        job.op = &flat;
        parallel(dst->count, poolBand, &job);
    } else if (!op->flags && p[0] != X1E_NPU_POOL_GLOBAL_AVG && p[5] == 2 && p[6] == 2 && one(p[8]) <= 2 &&
               !p[9] && !p[10] && (oh - 1) * one(p[7]) + 2 <= p[3] && (ow - 1) * one(p[8]) + 2 <= p[4])
        parallel(dst->count / ow, pool22Band, &job);
    else
        parallel(dst->count, poolBand, &job);
}

static Vec lerp(Vec a, Vec b, Vec t) {
    return add(a, mul(sub(b, a), t));
}
// For integer half-pixel upscaling, the horizontal phase repeats every
// input pixel. Widen sequential halves into single-precision lanes, then
// interleave the two or four output phases when narrowing. No per-pixel
// coordinate division, and no intermediate FP16 rounding.
static Vec sequential(const Half *src, unsigned n) {
    Vec pairs = Q6_V_lo_W(Q6_W_vshuff_VVR(Q6_V_vzero(), load(src, 2 * n), -2));
    return widen(pairs).even;
}

// Interpolate the whole vector vertically once. The two 32-lane
// halves then supply each other's halo for the horizontal phases.
static inline Pair vertical64(const Half *a, const Half *b, Vec fy) {
    Pair top = widen(load(a, 128)), bottom = widen(load(b, 128));
    Vec even = lerp(top.even, bottom.even, fy), odd = lerp(top.odd, bottom.odd, fy);
    HVX_VectorPair rows = Q6_W_vshuff_VVR(odd, even, -4);
    return (Pair){Q6_V_lo_W(rows), Q6_V_hi_W(rows)};
}

static inline void horizontal32(Half *dst, Vec prev, Vec mid, Vec next, unsigned scale) {
    Vec left = Q6_V_vlalign_VVI(mid, prev, 4), right = Q6_V_valign_VVI(next, mid, 4);
    if (scale == 2) {
        store(dst, narrow(lerp(mid, left, sf(.25f)), lerp(mid, right, sf(.25f))), 128);
    } else {
        Vec lo = narrow(lerp(mid, left, sf(.375f)), lerp(mid, left, sf(.125f)));
        Vec hi = narrow(lerp(mid, right, sf(.125f)), lerp(mid, right, sf(.375f)));
        HVX_VectorPair v = Q6_W_vshuff_VVR(hi, lo, -4);
        store(dst, Q6_V_lo_W(v), 128);
        store(dst + 64, Q6_V_hi_W(v), 128);
    }
}

static void bilinearBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const unsigned *p = job->op->p;
    unsigned h = p[3], w = p[4], oh = p[5], ow = p[6], scale = ow == w * 2 ? 2 : 4;
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned r = id; r < job->dst->count / ow; r += nt) {
        Coord y = coord(r % oh, h, oh, false, false);
        const Half *a = in + (r / oh * h + y.lo) * w;
        const Half *b = in + (r / oh * h + y.hi) * w;
        Vec fy = sf(y.fraction);
        if (!(w & 63)) {
            Pair cur = vertical64(a, b, fy);
            Vec prev = Q6_V_vror_VR(cur.even, 4); // replicate the first pixel
            for (unsigned x = 0; x < w; x += 64) {
                Pair next;
                if (x + 64 < w)
                    next = vertical64(a + x + 64, b + x + 64, fy);
                else
                    next = (Pair){Q6_V_vror_VR(cur.odd, 124), Q6_V_vzero()};
                Half *dst = out + r * ow + x * scale;
                horizontal32(dst, prev, cur.even, cur.odd, scale);
                horizontal32(dst + 32 * scale, cur.even, cur.odd, next.even, scale);
                prev = cur.odd;
                cur = next;
            }
            continue;
        }
        for (unsigned x = 0; x < w; x += 64 / scale) {
            unsigned n = minimum(64 / scale, w - x);
            const Half *top = a + x, *bot = b + x;
            Half edge[2][34];
            if (!x || x + n == w) {
                for (unsigned i = 0; i < 2; ++i) {
                    const Half *src = i ? b : a;
                    edge[i][0] = src[x ? x - 1 : 0];
                    __builtin_memcpy(edge[i] + 1, src + x, 2 * n);
                    edge[i][n + 1] = src[minimum(w - 1, x + n)];
                }
                top = edge[0] + 1;
                bot = edge[1] + 1;
            }
            Vec left = lerp(sequential(top - 1, n), sequential(bot - 1, n), fy);
            Vec mid = lerp(sequential(top, n), sequential(bot, n), fy);
            Vec right = lerp(sequential(top + 1, n), sequential(bot + 1, n), fy);
            Vec result;
            if (scale == 2) {
                result = narrow(lerp(mid, left, sf(.25f)), lerp(mid, right, sf(.25f)));
            } else {
                Vec l = narrow(lerp(mid, left, sf(.375f)), lerp(mid, left, sf(.125f)));
                Vec u = narrow(lerp(mid, right, sf(.125f)), lerp(mid, right, sf(.375f)));
                result = Q6_V_lo_W(Q6_W_vshuff_VVR(u, l, -4));
            }
            store(out + r * ow + x * scale, result, 2 * n * scale);
        }
    }
}

static void nearest2Band(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const unsigned *p = job->op->p;
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    unsigned w = p[4], h = p[3], oh = p[5];
    for (unsigned r = id; r < job->dst->count / (2 * w); r += nt) {
        const Half *src = in + (r / oh * h + coord(r % oh, h, oh, false, true).lo) * w;
        for (unsigned x = 0; x < w; x += 32) {
            unsigned n = minimum(32, w - x);
            Vec v = load(src + x, 2 * n);
            store(out + 2 * (r * w + x), Q6_V_lo_W(Q6_W_vshuff_VVR(v, v, -2)), 4 * n);
        }
    }
}

// Byte lookup indexes four 32-byte banks in interleaved order. Shuffling
// makes byte i address the original byte i. Out-of-bank lanes are zero.
static inline Vec permuteBytes(Vec v, Vec index) {
    Vec banks = Q6_Vb_vshuff_Vb(v);
    Vec r = Q6_Vb_vlut32_VbVbI(index, banks, 0);
    r = Q6_Vb_vlut32or_VbVbVbI(r, index, banks, 1);
    r = Q6_Vb_vlut32or_VbVbVbI(r, index, banks, 2);
    return Q6_Vb_vlut32or_VbVbVbI(r, index, banks, 3);
}

// Compute a horizontal gather once for the entire row band. Downsampling
// shortens the output strip so both source neighbours fit one vector.
static void resampleBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const unsigned *p = job->op->p;
    unsigned h = p[3], w = p[4], oh = p[5], ow = p[6];
    const Half *in = job->src->buf.ptr, *end = in + job->src->count;
    Half *out = job->dst->buf.ptr;
    for (unsigned x = 0; x < ow;) {
        uint8_t indices[2][128] __attribute__((aligned(128))) = {{0}};
        float dx[2][32] __attribute__((aligned(128))) = {{0}};
        unsigned first = coord(x, w, ow, p[7], false).lo, n = 0;
        for (; n < 64 && x + n < ow; ++n) {
            Coord sample = coord(x + n, w, ow, p[7], false);
            if (sample.hi - first >= 64) break;
            unsigned lo = 2 * (sample.lo - first), hi = 2 * (sample.hi - first);
            indices[0][2 * n] = lo;
            indices[0][2 * n + 1] = lo + 1;
            indices[1][2 * n] = hi;
            indices[1][2 * n + 1] = hi + 1;
            dx[n & 1][n / 2] = sample.fraction;
        }
        Vec left = load(indices[0], 128), right = load(indices[1], 128);
        Vec xe = load(dx[0], 128), xo = load(dx[1], 128);
        for (unsigned r = id; r < job->dst->count / ow; r += nt) {
            Coord y = coord(r % oh, h, oh, p[7], false);
            const Half *plane = in + r / oh * h * w;
            Vec a = rowPrefix(plane + y.lo * w + first, minimum(64, w - first), end);
            Vec b = rowPrefix(plane + y.hi * w + first, minimum(64, w - first), end);
            Pair tl = widen(permuteBytes(a, left)), tr = widen(permuteBytes(a, right));
            Pair bl = widen(permuteBytes(b, left)), br = widen(permuteBytes(b, right));
            Vec fy = sf(y.fraction);
            Vec e = lerp(lerp(tl.even, tr.even, xe), lerp(bl.even, br.even, xe), fy);
            Vec o = lerp(lerp(tl.odd, tr.odd, xo), lerp(bl.odd, br.odd, xo), fy);
            store(out + r * ow + x, narrow(e, o), 2 * n);
        }
        x += n;
    }
}

static void resizeBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const uint32_t *p = job->op->p;
    bool nhwc = job->op->flags & X1E_NPU_FLAG_NHWC;
    unsigned channels = p[2], h = p[3], w = p[4], oh = p[5], ow = p[6];
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned i = id * 64; i < job->dst->count; i += nt * 64) {
        unsigned n = minimum(job->dst->count - i, 64);
        Half tap[4][64];
        float dx[2][32] = {{0}}, dy[2][32] = {{0}};
        for (unsigned j = 0; j < n; ++j) {
            unsigned t = i + j, b = t / (channels * oh * ow),
                     c = nhwc ? t % channels : t / (oh * ow) % channels;
            Coord y = coord((nhwc ? t / channels : t) / ow % oh, h, oh, p[7], false);
            Coord x = coord((nhwc ? t / channels : t) % ow, w, ow, p[7], false);
            unsigned at = imageIndex(nhwc, b, c, y.lo, x.lo, channels, h, w);
            tap[0][j] = in[at];
            {
                unsigned right = (x.hi - x.lo) * (nhwc ? channels : 1),
                         down = (y.hi - y.lo) * w * (nhwc ? channels : 1);
                tap[1][j] = in[at + right];
                tap[2][j] = in[at + down];
                tap[3][j] = in[at + right + down];
                dx[j & 1][j / 2] = x.fraction;
                dy[j & 1][j / 2] = y.fraction;
            }
        }
        Pair a = widen(load(tap[0], 2 * n)), b = widen(load(tap[1], 2 * n));
        Pair c = widen(load(tap[2], 2 * n)), d = widen(load(tap[3], 2 * n));
        Vec xe = load(dx[0], 128), xo = load(dx[1], 128);
        Vec e = lerp(lerp(a.even, b.even, xe), lerp(c.even, d.even, xe), load(dy[0], 128));
        Vec o = lerp(lerp(a.odd, b.odd, xo), lerp(c.odd, d.odd, xo), load(dy[1], 128));
        store(out + i, narrow(e, o), 2 * n);
    }
}
static void expandPixelBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    unsigned size = job->op->p[5] * job->op->p[6];
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned i = id; i < job->src->count; i += nt) {
        Vec value = broadcast(in[i]);
        for (unsigned j = 0; j < size; j += 64)
            store(out + i * size + j, value, minimum(size - j, 64) * 2);
    }
}

void hvxResize(const Op *op, const View *src, const View *dst) {
    Image job = {op, src, dst};
    if (!op->flags && op->p[3] == 1 && op->p[4] == 1)
        parallel(src->count, expandPixelBand, &job);
    else if (op->p[0])
        parallel(dst->count / op->p[6], nearest2Band, &job);
    else if (!op->flags && !op->p[7] &&
             ((uint64_t)op->p[4] * 2 == op->p[6] || (uint64_t)op->p[4] * 4 == op->p[6]))
        parallel(dst->count / op->p[6], bilinearBand, &job);
    else if (!(op->flags & X1E_NPU_FLAG_NHWC))
        parallel(dst->count / op->p[6], resampleBand, &job);
    else
        parallel((dst->count + 63) / 64, resizeBand, &job);
}

// The two-plane depth-to-space pass needs just one shuffle per vector
// when there is no tail. Avoid building a general permutation per block.
static void twoPlanesBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const uint32_t *d = job->src->dims;
    unsigned plane = d[2] * d[3];
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    for (unsigned row = id; row < d[0] * d[2]; row += nt) {
        const Half *src = in + (row / d[2]) * plane * 2 + (row % d[2]) * d[3];
        Half *dst = out + row * d[3] * 2;
        for (unsigned x = 0; x < d[3]; x += 64) {
            HVX_VectorPair pair = Q6_W_vshuff_VVR(load(src + plane + x, 128), load(src + x, 128), -2);
            store(dst + 2 * x, Q6_V_lo_W(pair), 128);
            store(dst + 2 * x + 64, Q6_V_hi_W(pair), 128);
        }
    }
}

// Shuffle a planar [channels, pixels] rectangle to pixel-major order or
// undo the shuffle. Intermediate rows are bit-reversed, which lets every
// butterfly run in place. One lookup removes the dummy channels of a
// non-power-of-two rectangle (e.g. RGB, 10 landmarks, 21 classes).
static __attribute__((noinline)) void channelsBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const uint32_t *d = job->src->dims;
    bool planar = job->op->p[7] == 1;
    unsigned channels = planar ? d[1] : d[3], pixels = d[2] * (planar ? d[3] : d[1]);
    unsigned group = 1, blocks = (pixels + 63) / 64;
    while (group < channels) group *= 2;
    unsigned rows = 64 / group, span = rows * channels;
    uint8_t index[128] = {0}, order[32] = {0};
    for (unsigned i = 1; i < group; ++i) order[i] = (order[i / 2] >> 1) + (i & 1) * (group / 2);
    for (unsigned i = 0; i < rows; ++i)
        for (unsigned j = 0; j < channels; ++j) {
            unsigned a = (i * group + j) * 2, b = (i * channels + j) * 2;
            index[planar ? b : a] = planar ? a : b;
            index[(planar ? b : a) + 1] = (planar ? a : b) + 1;
        }
    Vec map = load(index, 128);
    const Half *in = job->src->buf.ptr, *end = in + job->src->count;
    Half *out = job->dst->buf.ptr;
    for (unsigned task = id; task < d[0] * blocks; task += nt) {
        unsigned offset = task / blocks * pixels * channels, x = task % blocks * 64;
        unsigned n = minimum(pixels - x, 64);
        Vec a[32];
        if (planar) {
            for (unsigned i = 0; i < group; ++i)
                a[i] = i >= channels ? Q6_V_vzero() : rowPrefix(in + offset + i * pixels + x, n, end);
            for (unsigned len = 1; len < group; len *= 2)
                for (unsigned i = 0; i < group; i += 2 * len)
                    for (unsigned j = i; j < i + len; ++j) {
                        HVX_VectorPair v = Q6_W_vshuff_VVR(a[j + len], a[j], -(int)(2 * len));
                        a[j] = Q6_V_lo_W(v);
                        a[j + len] = Q6_V_hi_W(v);
                    }
            Half *dst = out + offset + x * channels;
            for (unsigned j = 0; j * rows < n; ++j) {
                Vec v = a[order[j]];
                if (group != channels) v = permuteBytes(v, map);
                store(dst + j * span, v, 2 * minimum(span, n * channels - j * span));
            }
        } else {
            const Half *src = in + offset + x * channels;
            for (unsigned j = 0; j < group; ++j) {
                unsigned used = j * span;
                Vec v = used < n * channels ? rowPrefix(src + used, minimum(span, n * channels - used), end)
                                             : Q6_V_vzero();
                a[order[j]] = group == channels ? v : permuteBytes(v, map);
            }
            for (unsigned len = group / 2; len; len /= 2)
                for (unsigned i = 0; i < group; i += 2 * len)
                    for (unsigned j = i; j < i + len; ++j) {
                        HVX_VectorPair v = Q6_W_vdeal_VVR(a[j + len], a[j], -(int)(2 * len));
                        a[j] = Q6_V_lo_W(v);
                        a[j + len] = Q6_V_hi_W(v);
                    }
            for (unsigned i = 0; i < channels; ++i)
                store(out + offset + i * pixels + x, a[i], 2 * n);
        }
    }
}

typedef struct {
    const View *const *src;
    Half *out;
    unsigned count, outer, stride, span[4];
} Concat;

// Channel concatenation with many short runs: build each source's byte
// map once and merge complete pixel groups, without one memcpy per pixel.
static void concatBand(unsigned id, unsigned nt, void *ctx) {
    const Concat *q = ctx;
    unsigned rows = 64 / q->stride, offset = 0;
    Vec maps[4];
    for (unsigned i = 0; i < q->count; ++i) {
        uint8_t map[128];
        __builtin_memset(map, 0xff, sizeof(map));
        for (unsigned r = 0; r < rows; ++r)
            for (unsigned j = 0; j < 2 * q->span[i]; ++j)
                map[2 * (r * q->stride + offset) + j] = 2 * r * q->span[i] + j;
        maps[i] = load(map, 128);
        offset += q->span[i];
    }
    for (unsigned r = id * rows; r < q->outer; r += nt * rows) {
        unsigned n = minimum(q->outer - r, rows);
        Vec v = Q6_V_vzero();
        for (unsigned i = 0; i < q->count; ++i) {
            const Half *src = q->src[i]->buf.ptr;
            Vec a = rowPrefix(src + r * q->span[i], n * q->span[i], src + q->src[i]->count);
            v |= permuteBytes(a, maps[i]);
        }
        store(q->out + r * q->stride, v, 2 * n * q->stride);
    }
}

void hvxConcat(const View *const src[4], const View *dst, unsigned count, unsigned outer) {
    Concat q = {.src = src, .out = dst->buf.ptr, .count = count, .outer = outer, .stride = dst->count / outer};
    for (unsigned i = 0; i < count; ++i) q.span[i] = src[i]->count / outer;
    parallel(1 + dst->count / 1024, concatBand, &q);
}

// Map output rows to input rows. Pad/slice retain a contiguous fast path;
// transpose interleaves up to eight source streams via a shuffle network.
static void transposeBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const uint32_t *d = job->src->dims, *perm = job->op->p + 4;
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    unsigned stride[4], size = 1;
    for (int i = 3; i >= 0; --i) {
        stride[perm[i]] = size;
        size *= d[perm[i]];
    }
    unsigned axis = perm[3], streams = d[axis], width = d[3];
    if (axis == 3) {
        for (unsigned r = id; r < size / width; r += nt) {
            unsigned start =
                r / (d[1] * d[2]) * stride[0] + r / d[2] % d[1] * stride[1] + r % d[2] * stride[2];
            if (width >= 64)
                hvxCopy(out + start, in + r * width, 2 * width);
            else
                store(out + start, rowPrefix(in + r * width, width, in + size), 2 * width);
        }
        return;
    }
    unsigned step = width;
    for (unsigned i = axis + 1; i < 3; ++i) step *= d[i];
    unsigned outer = size / (streams * width), chunks = (streams + 7) / 8;
    for (unsigned t = id; t < outer * chunks; t += nt) {
        unsigned i0 = t % chunks * 8, rows = minimum(8, streams - i0), rem = t / chunks;
        unsigned from = i0 * step, to = i0, mult = width;
        for (int k = 2; k >= 0; --k) {
            if ((unsigned)k != axis) {
                from += (rem % d[k]) * mult;
                to += (rem % d[k]) * stride[k];
                rem /= d[k];
            }
            mult *= d[k];
        }
        for (unsigned x = 0; x < width; x += 64) {
            unsigned n = minimum(width - x, 64), group = 1;
            while (group < rows) group *= 2;
            Vec a[8], tmp[8];
            for (unsigned r = 0; r < group; ++r)
                a[r] = r < rows ? load(in + from + r * step + x, 2 * n) : Q6_V_vzero();
            for (unsigned len = 1; len < group; len *= 2) {
                for (unsigned i = 0; i < group; i += 2 * len)
                    for (unsigned j = 0; j < len; ++j) {
                        HVX_VectorPair pair = Q6_W_vshuff_VVR(a[i + len + j], a[i + j], -(int)(2 * len));
                        tmp[i + 2 * j] = Q6_V_lo_W(pair);
                        tmp[i + 2 * j + 1] = Q6_V_hi_W(pair);
                    }
                for (unsigned i = 0; i < group; ++i) a[i] = tmp[i];
            }
            Half *dst = out + to + x * stride[3];
            if (stride[3] == group && rows == group)
                hvxCopy(dst, a, 2 * n * rows);
            else
                for (unsigned j = 0; j < n; ++j)
                    __builtin_memcpy(dst + j * stride[3], (const Half *)a + j * group, 2 * rows);
        }
    }
}

static void padEdge(Half *dst, unsigned count, const Half *row, const Half *end, unsigned w,
                    bool left, unsigned kind, Half fill) {
    if (!count) return;
    if (kind == X1E_NPU_PAD_REPLICATE) fill = row[left ? 0 : w - 1];
    for (unsigned x = 0; x < count; x += 64) {
        unsigned n = minimum(count - x, 64);
        Vec v = broadcast(fill);
        if (kind == X1E_NPU_PAD_REFLECT) {
            unsigned start = (left ? count + 1 : w - 1) - x - n;
            Vec forward = rowPrefix(row + start, n, end);
            v = Q6_V_vdelta_VV(forward, Q6_V_vsplat_R(0x7e7e7e7e));
            if (n < 64) v = Q6_V_vror_VR(v, 128 - 2 * n);
        }
        store(dst + x, v, 2 * n);
    }
}

static void transformBand(unsigned id, unsigned nt, void *ctx) {
    const Image *job = ctx;
    const Op *op = job->op;
    const uint32_t *d = job->src->dims, *od = job->dst->dims;
    const Half *in = job->src->buf.ptr;
    Half *out = job->dst->buf.ptr;
    bool pad = op->opcode == X1E_NPU_GOP_PAD;
    Half fill = pad ? floatHalf(bitsFloat(op->p[1])) : 0;
    unsigned width = od[3], rows = job->dst->count / width;
    for (unsigned r = id; r < rows; r += nt) {
        unsigned coords[3] = {r / (od[1] * od[2]), r / od[2] % od[1], r % od[2]}, base = 0;
        bool blank = false;
        for (unsigned k = 0; k < 3; ++k) {
            unsigned v = coords[k], before = op->p[6 + k];
            if (!pad)
                v = op->p[4 + k] + v * one(op->p[8 + k]);
            else if (v >= before && v - before < d[k])
                v -= before;
            else if (op->p[0] == X1E_NPU_PAD_CONST) {
                blank = true;
                break;
            } else if (op->p[0] == X1E_NPU_PAD_REPLICATE)
                v = v < before ? 0 : d[k] - 1;
            else
                v = v < before ? before - v : 2 * (d[k] - 1) - (v - before);
            base = base * d[k] + v;
        }
        const Half *src = in + base * d[3];
        Half *dst = out + r * width;
        if (pad && op->p[0] == X1E_NPU_PAD_CONST && !op->p[9] && !fill) {
            // Folded bottom/right zeros: one masked tail instead of a
            // scalar gather over every short MobileNet activation row.
            for (unsigned x = 0; x < width; x += 64) {
                Vec v = blank || x >= d[3]
                            ? Q6_V_vzero()
                            : rowPrefix(src + x, minimum(d[3] - x, 64), in + job->src->count);
                store(dst + x, v, 2 * minimum(width - x, 64));
            }
            continue;
        }
        if (pad) {
            unsigned before = op->p[9], after = width - before - d[3];
            const Half *end = in + job->src->count;
            if (blank) {
                padEdge(dst, width, src, end, d[3], true, X1E_NPU_PAD_CONST, fill);
                continue;
            }
            padEdge(dst, before, src, end, d[3], true, op->p[0], fill);
            for (unsigned x = 0; x < d[3]; x += 64) {
                unsigned n = minimum(64, d[3] - x);
                store(dst + before + x, rowPrefix(src + x, n, end), 2 * n);
            }
            padEdge(dst + before + d[3], after, src, end, d[3], false, op->p[0], fill);
        } else if (one(op->p[11]) == 1) {
            hvxCopy(dst, src + op->p[7], width * 2);
        } else {
            for (unsigned x = 0; x < width; x += 64) {
                unsigned n = minimum(width - x, 64), have = 2 * n - 1;
                const Half *s = src + op->p[7] + x * 2;
                Vec lo = load(s, 2 * minimum(have, 64));
                Vec hi = have > 64 ? load(s + 64, 2 * (have - 64)) : Q6_V_vzero();
                store(dst + x, Q6_Vh_vpacke_VwVw(hi, lo), 2 * n);
            }
        }
    }
}
void hvxTransform(const Op *op, const View *src, const View *dst) {
    Image job = {op, src, dst};
    BandFn worker = transformBand;
    if (op->opcode == X1E_NPU_GOP_TRANSPOSE) {
        const unsigned *perm = op->p + 4;
        bool toPixels = !perm[0] && perm[1] == 2 && perm[2] == 3 && perm[3] == 1 && src->dims[1] <= 32;
        bool toPlanes = !perm[0] && perm[1] == 3 && perm[2] == 1 && perm[3] == 2 && src->dims[3] <= 32;
        worker = (toPixels || toPlanes) ? channelsBand : transposeBand;
        if (toPixels && src->dims[1] == 2 && !(src->dims[3] & 63)) worker = twoPlanesBand;
    }
    parallel(1 + dst->count / 512, worker, &job);
}
