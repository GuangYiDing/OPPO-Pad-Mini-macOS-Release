// SPDX-License-Identifier: BSD-2-Clause-Patent
// The IG3 row reuse and dy-major packet order are adapted from
// sqlsec/Snapdragon-Hackintosh eaa3489, tools/cdsp-npu/npu_hmx_ops.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#pragma once

// Address a vector in one planar row. Clip first, then deinterleave for
// stride two. All offsets are unsigned; a negative y is outside the image.
static inline Vec spatialRow(const Half *plane, const Half *end, const Conv *c, unsigned y, unsigned x) {
    if (y >= c->hi) return Q6_V_vzero();
    unsigned skip = 0;
    if (x < c->pw) {
        unsigned pad = c->pw - x;
        skip = c->sw == 1 ? pad : (pad + 1) >> 1;
        if (skip >= 64) return Q6_V_vzero();
        x += skip * c->sw;
    }
    x -= c->pw;
    if (x >= c->wi) return Q6_V_vzero();
    const Half *src = plane + y * c->wi + x;
    unsigned have = c->wi - x;
    Vec v = rowPrefix(src, minimum(have, 64), end);
    if (c->sw == 2) {
        Vec hi = have > 64 ? rowPrefix(src + 64, minimum(have - 64, 64), end) : Q6_V_vzero();
        v = Q6_V_lo_W(Q6_W_vdeal_VVR(hi, v, -2));
    }
    return skip ? Q6_V_vlalign_VVR(v, Q6_V_vzero(), 2 * skip) : v;
}

static bool planarLayout(const Matrix *p) {
    const Conv *c = p->conv;
    return c && !c->nhwc && !p->tileIn && !p->tileOut && c->sw <= 2 && c->sh <= 2 &&
           !p->inputStart && !p->yStart && p->n == c->ho * c->wo;
}

typedef struct {
    unsigned plane, dy, dx, weight;
} Tap;

typedef struct {
    const Matrix *p;
    Tap *taps;
    unsigned group, count, pitch;
} Patch;

// A packed 128-byte vector is two output channels by 32 consecutive
// taps. OR across output channels, ignoring sign bits and physical tails.
// The resulting mask costs a single streaming read of expanded weights.
static void nonzeroColumns(const Patch *s, unsigned k, uint32_t mask[32]) {
    const Matrix *p = s->p;
    unsigned first = s->group * p->m, last = first + p->m;
    Vec bits = Q6_V_vzero();
    for (unsigned i = first & ~1u; i < last;) {
        const Half *src = p->a + aIndex(i, k, s->pitch);
        unsigned stop = minimum(last, (i & ~31u) + 32);
        for (; i < stop; i += 2, src += 64) {
            Vec v = load(src, 128);
            if (i < first) v &= Q6_V_vsplat_R(0xffff0000u);
            if (i + 1 == last) v &= Q6_V_vsplat_R(0xffff);
            bits |= v;
        }
    }
    store(mask, bits & Q6_V_vsplat_R(0x7fff7fff), 128);
}

static inline const Half *weightRow(const Patch *s, unsigned row) {
    const Matrix *p = s->p;
    if (p->packedA) return p->a + aIndex(row, 0, s->pitch);
    if (p->packedB) return p->a + ncIndex(0, row, s->pitch);
    return p->a + row * s->pitch;
}

// Convert physical K into a list of live taps once per group, shared by
// both engines. Padding and expanded dilation holes never enter a panel.
static bool makePatch(Patch *s, const Matrix *p, unsigned group, void *base, unsigned bytes) {
    const Conv *c = p->conv;
    unsigned ci = c->ci / c->groups, capacity = bytes / sizeof(Tap);
    *s = (Patch){p, base, group, 0, ci * c->kh * p->pitch};
    uint32_t live[32] __attribute__((aligned(128)));
    unsigned block = ~0u, logical = 0;
    for (unsigned ch = 0; ch < ci; ++ch)
        for (unsigned dy = 0; dy < c->kh; ++dy)
            for (unsigned dx = 0; dx < c->kw; ++dx, ++logical) {
                unsigned k = (ch * c->kh + dy) * p->pitch + dx, index = k;
                if (p->packedA && !p->ig3) {
                    if ((k & ~31u) != block) {
                        block = k & ~31u;
                        nonzeroColumns(s, block, live);
                    }
                    if (!live[k & 31]) continue;
                    index = aIndex(0, k, s->pitch);
                } else {
                    unsigned r = 0;
                    if (p->ig3) index = logical;
                    else if (p->packedB) index = ncIndex(k, 0, s->pitch);
                    for (; r < p->m; ++r) {
                        Half v = p->ig3 ? leftAt(p, group, r, logical)
                                        : weightRow(s, group * p->m + r)[index];
                        if (v & 0x7fff) break;
                    }
                    if (r == p->m) continue;
                }
                if (s->count == capacity) return false;
                s->taps[s->count++] = (Tap){(group * ci + ch) * p->inputPlane, dy, dx, index};
            }
    return true;
}

static inline Vec patchVector(const Patch *s, const Half *in, const Half *end, unsigned k, unsigned y,
                              unsigned x) {
    if (k >= s->count) return Q6_V_vzero();
    Tap t = s->taps[k];
    return spatialRow(in + t.plane, end, s->p->conv, y + t.dy, x + t.dx);
}

typedef struct {
    Patch patch;
    Half *left, *right, *out;
    unsigned batch, first, mt, kt, y, rows, x, cols;
} SpatialJob;

static void spatialLeftBand(unsigned id, unsigned nt, void *ctx) {
    const SpatialJob *q = ctx;
    const Patch *s = &q->patch;
    const Matrix *p = s->p;
    if (p->ig3) {
        // A block can start in the middle of the compiler's 512-row slab.
        for (unsigned t = id; t < 3 * q->mt; t += nt) {
            unsigned dy = t / q->mt, row = q->first + (t % q->mt) * 32;
            unsigned slab = row & ~511u, mt = tiles(minimum(512, p->m - slab));
            unsigned at = ((slab >> 5) * 3 + dy * mt + ((row - slab) >> 5)) * q->kt;
            const Half *src = p->a + at * 1024;
            Vec *dst = (Vec *)(q->left + t * q->kt * 1024);
            // Mask the physical fourth column as well as the last partial
            // channel tile. A non-finite padding value times zero is not zero.
            Vec valid = Q6_V_vsplat_R(-1);
            valid = Q6_V_vmux_QVV(Q6_Q_vsetq_R(12), valid, Q6_V_vzero());
            for (unsigned shift = 16; shift < 128; shift *= 2) valid |= Q6_V_vror_VR(valid, shift);
            unsigned tail = (p->conv->ci & 7) * 16;
            for (unsigned k = 0; k < q->kt; ++k) {
                Vec mask = valid;
                if (tail && k + 1 == q->kt)
                    mask = Q6_V_vmux_QVV(Q6_Q_vsetq_R(tail), valid, Q6_V_vzero());
                for (unsigned r = 0; r < 16; ++r, src += 64) *dst++ = load(src, 128) & mask;
            }
        }
        return;
    }
    for (unsigned r = 2 * id; r < q->mt * 32; r += 2 * nt) {
        unsigned row = q->first + r, last = (s->group + 1) * p->m;
        const Half *a = row < last ? weightRow(s, row) : NULL;
        const Half *b = row + 1 < last ? weightRow(s, row + 1) : NULL;
        Half *dst = q->left + (r >> 5) * q->kt * 1024 + (r & 31) * 32;
        for (unsigned k = 0; k < q->kt * 32; k += 32, dst += 1024) {
            *(Vec *)dst = Q6_V_vzero();
            if (!a || k >= s->count) continue;
            unsigned n = minimum(32, s->count - k);
            for (unsigned l = 0; l < n; ++l) {
                unsigned at = s->taps[k + l].weight;
                dst[2 * l] = a[at];
                if (b) dst[2 * l + 1] = b[at];
            }
        }
    }
}

static inline void storePair(Vec *dst, Vec a, Vec b, unsigned next) {
    HVX_VectorPair v = Q6_W_vshuff_VVR(b, a, -2);
    *dst = Q6_V_lo_W(v);
    if (next) dst[next] = Q6_V_hi_W(v);
}

// One channel and one input row supply all three output rows in an IG3
// band. Only the horizontal neighbours need shuffling; no im2col in DDR.
static void ig3Band(unsigned id, unsigned nt, void *ctx) {
    const SpatialJob *q = ctx;
    const Matrix *p = q->patch.p;
    const Conv *c = p->conv;
    const Half *in = p->b + q->batch * c->ci * p->inputPlane;
    const Half *end = in + c->ci * p->inputPlane;
    unsigned step = q->kt * 16;
    for (unsigned ch = id; ch < q->kt * 8; ch += nt) {
        for (unsigned r = 0; r < q->rows + 2; ++r) {
            unsigned y = q->y + r - 1;
            if (y >= c->hi) continue;
            Vec *dst = (Vec *)q->right + r * q->cols * step + ch * 2;
            for (unsigned col = 0; col < q->cols; col += 2, dst += 2 * step) {
                Vec v[3] = {0};
                if (ch < c->ci) {
                    unsigned x = q->x + col * 32;
                    depthTaps(in + ch * p->inputPlane + y * c->wi, end, c->wi, x,
                              minimum(c->wo - x, 64), 1, 1, v);
                }
                unsigned next = col + 1 < q->cols ? step : 0;
                storePair(dst, v[0], v[1], next);
                storePair(dst + 1, v[2], Q6_V_vzero(), next);
            }
        }
    }
}

static void spatialRightBand(unsigned id, unsigned nt, void *ctx) {
    const SpatialJob *q = ctx;
    const Patch *s = &q->patch;
    const Matrix *p = s->p;
    const Conv *c = p->conv;
    const Half *in = p->b + q->batch * c->ci * p->inputPlane;
    const Half *end = in + c->ci * p->inputPlane;
    unsigned step = q->kt * 16;
    for (unsigned k = 2 * id; k < q->kt * 32; k += 2 * nt) {
        for (unsigned r = 0; r < q->rows; ++r) {
            unsigned y = (q->y + r) * c->sh - c->ph;
            Vec *dst = (Vec *)q->right + r * q->cols * step + k / 2;
            for (unsigned col = 0; col < q->cols; col += 2, dst += 2 * step) {
                unsigned x = (q->x + col * 32) * c->sw;
                Vec a = patchVector(s, in, end, k, y, x);
                Vec b = patchVector(s, in, end, k + 1, y, x);
                storePair(dst, a, b, col + 1 < q->cols ? step : 0);
            }
        }
    }
}

static void spatialOutBand(unsigned id, unsigned nt, void *ctx) {
    const SpatialJob *q = ctx;
    const Matrix *p = q->patch.p;
    const Conv *c = p->conv;
    unsigned last = (q->patch.group + 1) * p->m;
    for (unsigned i = 2 * id; i < minimum(last - q->first, q->mt * 32); i += 2 * nt) {
        unsigned row = q->first + i;
        Half *dst = p->out + (q->batch * c->co + row) * p->outputPlane + q->y * c->wo + q->x;
        const Vec *src = (const Vec *)q->out + (i >> 5) * q->rows * q->cols * 16 + (i & 31) / 2;
        for (unsigned r = 0; r < q->rows; ++r, dst += c->wo, src += q->cols * 16)
            for (unsigned col = 0; col < q->cols; col += 2) {
                unsigned n = minimum(c->wo - q->x - col * 32, col + 1 < q->cols ? 64 : 32);
                Vec hi = col + 1 < q->cols ? src[(col + 1) * 16] : Q6_V_vzero();
                HVX_VectorPair v = Q6_W_vdeal_VVR(hi, src[col * 16], -2);
                store(dst + col * 32, activate16(Q6_V_lo_W(v), p->act), 2 * n);
                if (row + 1 < last)
                    store(dst + p->outputPlane + col * 32, activate16(Q6_V_hi_W(v), p->act), 2 * n);
            }
    }
}

static void spatialProduct(const SpatialJob *q, Half *scales, const Half *ba, const Half *bb) {
    const Matrix *p = q->patch.p;
    unsigned depth = p->ig3 ? 3 : 1, step = q->kt * 1024;
    for (unsigned r = 0; r < q->rows; ++r) {
        for (unsigned j = 0; j < q->cols; ++j)
            for (unsigned i = 0; i < q->mt; ++i) {
                hmx_clracc_f16();
                for (unsigned dy = 0; dy < depth; ++dy) {
                    if (p->ig3 && q->y + r + dy - 1 >= p->conv->hi) continue;
                    const Half *a = q->left + (dy * q->mt + i) * step;
                    const Half *b = q->right + ((r + dy) * q->cols + j) * step;
                    for (unsigned kt = 0; kt < q->kt; kt += 32)
                        hmx_load_mpy_deep_f16(a + kt * 1024, b + kt * 1024,
                                              minimum(q->kt - kt, 32) * 2048 - 1);
                }
                if (p->bias) hmx_load_mpy_deep_f16(ba + i * 1024, bb, 2047);
                hmx_set_bias_vtcm(scales);
                hmx_store_after_f16(q->out + ((i * q->rows + r) * q->cols + j) * 1024, 0);
            }
    }
}

static bool spatialHmx(const Matrix *p, Half *scales, unsigned bytes) {
    if (!planarLayout(p)) return false;
    const Conv *c = p->conv;
    hmx_init_scales_1_0(scales);
    for (unsigned g = 0; g < p->groups; ++g) {
        uint32_t stamp = phaseStart();
        SpatialJob q = {.patch = {.p = p, .group = g}};
        if (!p->ig3 && !makePatch(&q.patch, p, g, scales + 1024, bytes - 2048)) return false;
        unsigned used = 1 + (q.patch.count * sizeof(Tap) + 2047) / 2048;
        unsigned capacity = bytes / 2048;
        q.kt = p->ig3 ? tiles(c->ci * 4) : one(tiles(q.patch.count));
        unsigned slices = p->ig3 ? 3 : 1;
        // A[dy,M,K], bias[M,1]+[1,N], B[rows+halo,N,K], C[M,rows,N].
        unsigned mt = minimum(tiles(p->m), 16);
        while (mt && used + mt * q.kt * slices + !!p->bias * (mt + 1) + q.kt * slices + mt > capacity)
            --mt;
        if (!mt) return false;
        unsigned room = capacity - used - mt * q.kt * slices - !!p->bias * (mt + 1);
        unsigned cols = minimum(tiles(c->wo), room / (q.kt * slices + mt));
        unsigned rows = (room / cols - (slices - 1) * q.kt) / (q.kt + mt);
        q.left = scales + used * 1024;
        Half *ba = q.left + mt * q.kt * slices * 1024;
        Half *bb = p->bias ? ba + mt * 1024 : NULL;
        if (p->bias) biasRight(bb, NULL, 32);
        q.right = p->bias ? bb + 1024 : ba;
        q.out = q.right + (rows + slices - 1) * cols * q.kt * 1024;
        PHASE_END(stamp, pack_us);
        unsigned last = (g + 1) * p->m;
        for (q.first = g * p->m; q.first < last; q.first += mt * 32) {
            q.mt = minimum(mt, tiles(last - q.first));
            stamp = phaseStart();
            parallel(1 + q.mt * q.kt * slices / 3, spatialLeftBand, &q);
            if (p->bias)
                for (unsigned i = 0; i < q.mt; ++i) {
                    unsigned row = q.first + i * 32;
                    biasLeft(ba + i * 1024, p->bias + row, minimum(32, last - row));
                }
            PHASE_END(stamp, pack_us);
            for (q.batch = 0; q.batch < p->batches; ++q.batch)
                for (q.y = 0; q.y < c->ho; q.y += rows)
                    for (q.x = 0; q.x < c->wo; q.x += cols * 32) {
                        if (graphExpired()) return true;
                        q.rows = minimum(rows, c->ho - q.y);
                        q.cols = minimum(cols, tiles(c->wo - q.x));
                        stamp = phaseStart();
                        parallel(1 + q.rows * q.cols * q.kt / 3, p->ig3 ? ig3Band : spatialRightBand, &q);
                        __asm__ volatile("syncht" ::: "memory");
                        PHASE_END(stamp, pack_us);
                        stamp = phaseStart();
                        spatialProduct(&q, scales, ba, bb);
                        __asm__ volatile("syncht" ::: "memory");
                        PHASE_END(stamp, hmx_us);
                        stamp = phaseStart();
                        parallel(1 + q.rows * q.cols * q.mt / 5, spatialOutBand, &q);
                        PHASE_END(stamp, unpack_us);
                    }
        }
    }
    return true;
}

typedef struct {
    Patch patch;
    Half *weights;
    Vec *panels;
    unsigned cols, workers;
} SpatialVectorJob;

static void spatialVectorLeftBand(unsigned id, unsigned nt, void *ctx) {
    const SpatialVectorJob *q = ctx;
    const Patch *s = &q->patch;
    const Matrix *p = s->p;
    for (unsigned r = id; r < p->m; r += nt) {
        const Half *src = p->ig3 ? NULL : weightRow(s, s->group * p->m + r);
        Half *dst = q->weights + r * s->count;
        for (unsigned k = 0; k < s->count; ++k) {
            unsigned at = s->taps[k].weight;
            dst[k] = p->ig3 ? leftAt(p, 0, r, at) : src[at];
        }
    }
}

static void spatialVectorBand(unsigned id, unsigned nt, void *ctx) {
    const SpatialVectorJob *q = ctx;
    const Patch *s = &q->patch;
    const Matrix *p = s->p;
    const Conv *c = p->conv;
    Vec *panel = q->panels + id * s->count;
    for (unsigned t = id; t < p->batches * c->ho * q->cols; t += nt) {
        if (!((t - id) & 63) && graphExpired()) return;
        unsigned by = t / q->cols, b = by / c->ho, y = by % c->ho, x = t % q->cols * 64;
        const Half *in = p->b + b * c->ci * p->inputPlane;
        const Half *end = in + c->ci * p->inputPlane;
        for (unsigned k = 0; k < s->count; ++k)
            panel[k] = patchVector(s, in, end, k, y * c->sh - c->ph, x * c->sw);
        for (unsigned i = 0; i < p->m; i += 4) {
            Pair acc[4] = {0};
            unsigned m = minimum(p->m - i, 4);
            const Half *a = q->weights + i * s->count;
            if (m == 4) {
                for (unsigned k = 0; k < s->count; ++k) {
                    Vec v = panel[k];
                    accumulate(&acc[0], broadcast(a[k]), v);
                    accumulate(&acc[1], broadcast(a[s->count + k]), v);
                    accumulate(&acc[2], broadcast(a[2 * s->count + k]), v);
                    accumulate(&acc[3], broadcast(a[3 * s->count + k]), v);
                }
            } else {
                for (unsigned r = 0; r < m; ++r)
                    for (unsigned k = 0; k < s->count; ++k)
                        accumulate(&acc[r], broadcast(a[r * s->count + k]), panel[k]);
            }
            for (unsigned r = 0; r < m; ++r) {
                unsigned row = s->group * p->m + i + r;
                if (p->bias) accumulate(&acc[r], broadcast(p->bias[row]), broadcast(0x3c00));
                Vec v = narrow(acc[r].even, acc[r].odd);
                store(p->out + (b * c->co + row) * p->outputPlane + y * c->wo + x,
                      activate16(v, p->act), minimum(64, c->wo - x) * 2);
            }
        }
    }
}

static bool spatialHvx(const Matrix *p) {
    if (!planarLayout(p) || !workspace.bytes) return false;
    const Conv *c = p->conv;
    for (unsigned g = 0; g < p->groups; ++g) {
        if (graphExpired()) return true;
        SpatialVectorJob q = {.cols = (c->wo + 63) / 64};
        if (!makePatch(&q.patch, p, g, workspace.base, workspace.bytes)) return false;
        unsigned count = q.patch.count;
        unsigned used = count * sizeof(Tap);
        if (count && p->m > (workspace.bytes - used) / 2 / count) return false;
        q.weights = (Half *)((uint8_t *)workspace.base + used);
        used = (used + 2 * p->m * count + 127) & ~127u;
        if (used > workspace.bytes) return false;
        q.workers = count ? minimum(MAX_WORKERS, (workspace.bytes - used) / sizeof(Vec) / count) : 1;
        if (!q.workers) return false;
        q.panels = (Vec *)((uint8_t *)workspace.base + used);
        parallel(1 + p->m * count / 512, spatialVectorLeftBand, &q);
        parallel(minimum(q.workers, p->batches * c->ho * q.cols), spatialVectorBand, &q);
    }
    return true;
}

// A dilated depthwise filter has many independent one-channel groups.
// Distribute planes rather than launching a pack/multiply/unpack job per
// group. Compact each channel's weights once and reuse them at every x,y.
typedef struct {
    Half weight;
    uint8_t dy, dx;
} DepthTap;

// Two 32-pixel rows share one vector. Rotate horizontally, then mask
// both row seams so a neighbour never leaks from one row into the other.
static inline void dilatedPair(const Matrix *p, const Half *src, Half *out, const Half *w, unsigned ch) {
    const Conv *c = p->conv;
    unsigned d = c->pw, shift = 2 * d;
    Vec zeros = Q6_V_vzero();
    Vec edge = Q6_V_vmux_QVV(Q6_Q_vsetq_R(shift), Q6_V_vsplat_R(-1), zeros);
    Vec leftMask = ~(edge | Q6_V_vror_VR(edge, 64)), rightMask = Q6_V_vror_VR(leftMask, shift);
    Vec weights[9];
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned x = 0; x < 3; ++x) weights[r * 3 + x] = broadcast(w[(r * p->pitch + x) * d]);
    Vec bias = p->bias ? broadcast(p->bias[ch]) : zeros;
    for (unsigned y = 0; y < c->ho; y += 2) {
        Pair sum = {0};
        for (unsigned r = 0; r < 3; ++r) {
            unsigned iy = y + r * d - d;
            Vec v;
            if (iy == UINT32_MAX)
                v = Q6_V_vlalign_VVR(load(src, 64), zeros, 64);
            else if (iy >= c->hi)
                continue;
            else
                v = load(src + iy * 32, iy + 1 < c->hi ? 128 : 64);
            Vec l = Q6_V_vlalign_VVR(v, v, shift) & leftMask;
            Vec h = Q6_V_vror_VR(v, shift) & rightMask;
            accumulate(&sum, l, weights[r * 3]);
            accumulate(&sum, v, weights[r * 3 + 1]);
            accumulate(&sum, h, weights[r * 3 + 2]);
        }
        if (p->bias) accumulate(&sum, bias, broadcast(0x3c00));
        store(out + y * 32, activate16(narrow(sum.even, sum.odd), p->act), y + 1 < c->ho ? 128 : 64);
    }
}

static void sparseDepthBand(unsigned id, unsigned nt, void *ctx) {
    const Matrix *p = ctx;
    const Conv *c = p->conv;
    for (unsigned plane = id; plane < p->batches * c->ci; plane += nt) {
        unsigned ch = plane % c->ci, count = 0;
        const Half *w = p->a + ch * c->kh * p->pitch;
        unsigned d = c->pw;
        bool lattice = c->wi == 32 && c->wo == 32 && c->hi == c->ho && c->sw == 1 && c->sh == 1 &&
                       c->kh == c->kw && c->kw == 2 * d + 1 && c->ph == d && (d == 2 || d == 4 || d == 8);
        DepthTap taps[17 * 17];
        for (unsigned dy = 0; dy < c->kh; ++dy)
            for (unsigned dx = 0; dx < c->kw; ++dx) {
                Half v = w[dy * p->pitch + dx];
                if (v & 0x7fff) {
                    taps[count++] = (DepthTap){v, dy, dx};
                    if ((dx | dy) & (d - 1)) lattice = false;
                }
            }
        const Half *src = p->b + plane * p->inputPlane;
        Half *out = p->out + plane * p->outputPlane;
        if (lattice) {
            dilatedPair(p, src, out, w, ch);
            continue;
        }
        for (unsigned y = 0; y < c->ho; ++y) {
            unsigned top = y * c->sh - c->ph;
            for (unsigned x = 0; x < c->wo; x += 64) {
                Pair acc = {0};
                for (unsigned i = 0; i < count; ++i) {
                    DepthTap tap = taps[i];
                    Vec v = spatialRow(src, src + p->inputPlane, c, top + tap.dy, x * c->sw + tap.dx);
                    accumulate(&acc, v, broadcast(tap.weight));
                }
                if (p->bias) accumulate(&acc, broadcast(p->bias[ch]), broadcast(0x3c00));
                store(out + y * c->wo + x, activate16(narrow(acc.even, acc.odd), p->act),
                      2 * minimum(c->wo - x, 64));
            }
        }
    }
}

static bool runSparseDepth(const Matrix *p) {
    const Conv *c = p->conv;
    if (!planarLayout(p) || p->packedA || p->packedB || c->ci != c->co || c->groups != c->ci ||
        c->kh > 17 || c->kw > 17)
        return false;
    parallel(p->batches * c->ci, sparseDepthBand, (void *)p);
    return true;
}
