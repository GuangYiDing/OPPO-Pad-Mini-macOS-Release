// SPDX-License-Identifier: BSD-2-Clause-Patent
// QF32 lane pairing, HMX packet sequencing and tile layout adapted from
// sqlsec/Snapdragon-Hackintosh eaa3489 (npu_skel.c, npu_hmx_ops.h).
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "matrix.h"
#include "image_ops.h"
#include "pool.h"
#include "phase.h"
#include "hvx_math.h"
#include "hmx_packets.h"

void hvxAdd(const void *left, const void *right, void *out, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i += 128) {
        Vec a = load((const uint8_t *)left + i, 128);
        Vec b = load((const uint8_t *)right + i, 128);
        store((uint8_t *)out + i, Q6_Vw_vadd_VwVw(a, b), 128);
    }
}

typedef struct {
    const Half *a, *b;
    Half *out;
    uint32_t n, op, act;
    bool scalarA, scalarB;
} ElementJob;

static void ewBand(unsigned id, unsigned nt, void *ctx) {
    const ElementJob *p = ctx;
    for (uint32_t i = id * 64; i < p->n; i += nt * 64) {
        uint32_t bytes = minimum(p->n - i, 64) * 2;
        Vec a = p->scalarA ? broadcast(*p->a) : load(p->a + i, bytes);
        if (p->b) {
            Vec b = p->scalarB ? broadcast(*p->b) : load(p->b + i, bytes);
            switch (p->op) {
            case X1E_NPU_BIN_ADD:
                a = Q6_Vhf_vadd_VhfVhf(a, b);
                break;
            case X1E_NPU_BIN_SUB:
                a = Q6_Vhf_vsub_VhfVhf(a, b);
                break;
            case X1E_NPU_BIN_MUL:
                a = Q6_Vhf_vmpy_VhfVhf(a, b);
                break;
            case X1E_NPU_BIN_MIN:
                a = Q6_Vhf_vmin_VhfVhf(a, b);
                break;
            case X1E_NPU_BIN_MAX:
                a = Q6_Vhf_vmax_VhfVhf(a, b);
                break;
            case X1E_NPU_BIN_DIV: {
                Pair x = widen(a), y = widen(b);
                a = narrow(mul(x.even, reciprocal(y.even)), mul(x.odd, reciprocal(y.odd)));
                break;
            }
            }
        }
        store(p->out + i, activate16(a, p->act), bytes);
    }
}

int elementwise(const Half *a, const Half *b, Half *out, uint32_t n, uint32_t op, uint32_t act,
                bool scalarA, bool scalarB) {
    ElementJob job = {a, b, out, n, op, act, scalarA, scalarB};
    parallel(1 + n / 2048, ewBand, &job);
    return 0;
}

// Coalesce the largest common contiguous (or entirely broadcast) suffix.
// Dispatch once for the tensor, not once per channel or output scanline.
typedef struct {
    ElementJob job;
    unsigned runs, axes, size[3], step[2][3];
} Broadcast;

static void broadcastBand(unsigned id, unsigned nt, void *ctx) {
    const Broadcast *q = ctx;
    for (unsigned r = id; r < q->runs; r += nt) {
        unsigned a = 0, b = 0, rem = r;
        for (unsigned d = 0; d < q->axes; ++d) {
            unsigned pos = d + 1 == q->axes ? rem : rem % q->size[d];
            a += pos * q->step[0][d];
            b += pos * q->step[1][d];
            if (d + 1 < q->axes) rem /= q->size[d];
        }
        ElementJob run = q->job;
        run.a += a;
        run.b += b;
        run.out += r * run.n;
        ewBand(0, 1, &run);
    }
}

int hvxBroadcast(const Op *op, const View *const src[4], const View *dst) {
    Broadcast q = {.job = {src[0]->buf.ptr, src[1]->buf.ptr, dst->buf.ptr, 1, op->p[0], op->act,
                           false, false}};
    ElementJob *j = &q.job;
    if (op->p[1] == 4) {
        unsigned stride[2] = {1, 1};
        for (int d = 3; d >= 0; --d) {
            unsigned n = dst->dims[d];
            if (n == 1) continue;
            bool a = src[0]->dims[d] == 1, b = src[1]->dims[d] == 1;
            if (!q.axes && (j->n == 1 || (a == j->scalarA && b == j->scalarB))) {
                j->scalarA = a;
                j->scalarB = b;
                j->n *= n;
            } else {
                q.size[q.axes] = n;
                q.step[0][q.axes] = a ? 0 : stride[0];
                q.step[1][q.axes] = b ? 0 : stride[1];
                ++q.axes;
            }
            stride[0] *= src[0]->dims[d];
            stride[1] *= src[1]->dims[d];
        }
    } else {
        bool channel = op->p[1] == 2;
        j->n = one(op->p[channel ? 3 : 2]);
        j->scalarB = channel;
        q.axes = channel ? 2 : 1;
        q.size[0] = one(op->p[2]);
        q.step[0][0] = j->n;
        q.step[0][1] = j->n * q.size[0];
        q.step[1][0] = channel;
    }
    if (j->n == dst->count)
        return elementwise(j->a, j->b, j->out, j->n, j->op, j->act, j->scalarA, j->scalarB);
    q.runs = dst->count / j->n;
    parallel(minimum(q.runs, 1 + dst->count / 1024), broadcastBand, &q);
    return 0;
}

static inline void accumulate(Pair *acc, Vec a, Vec b) {
    HVX_VectorPair sum = Q6_Wsf_vmpyacc_WsfVhfVhf(Q6_W_vcombine_VV(acc->odd, acc->even), a, b);
    acc->even = Q6_V_lo_W(sum);
    acc->odd = Q6_V_hi_W(sum);
}

#include "dense_hvx.h"
#include "dense_hmx.h"
#include "spatial.h"

// Fast paths load contiguous rows, including interior taps of a sliding
// window. Gather only at strides, layout boundaries and zero padding.
static Vec rightVector(const Matrix *p, unsigned b, unsigned g, unsigned k, unsigned j, unsigned n) {
    const Conv *c = p->conv;
    if (!c && !p->transpose && !p->packedB && !p->tileIn) return load(p->b + k * p->n + j, 2 * n);
    if (planarLayout(p)) {
        unsigned ch = g * (c->ci / c->groups) + k / (c->kh * c->kw);
        const Half *plane = p->b + (b * c->ci + ch) * p->inputPlane;
        unsigned x = j % c->wo, y = j / c->wo * c->sh + k / c->kw % c->kh - c->ph;
        unsigned dx = k % c->kw;
        Vec v = Q6_V_vzero();
        for (unsigned done = 0; done < n; x = 0, y += c->sh) {
            Vec row = spatialRow(plane, plane + p->inputPlane, c, y, x * c->sw + dx);
            v = done ? Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * done), v, Q6_V_vror_VR(row, 128 - 2 * done)) : row;
            done += minimum(n - done, c->wo - x);
        }
        return v;
    }
    Half lanes[64] __attribute__((aligned(128)));
    for (unsigned l = 0; l < n; ++l) lanes[l] = rightAt(p, b, g, k, j + l);
    return load(lanes, 2 * n);
}

enum { ROWS = 4, PANEL = 64 };
typedef struct {
    const Matrix *p;
    unsigned tasks, bands;
} VectorJob;
static void vectorBand(unsigned id, unsigned nt, void *ctx) {
    const VectorJob *job = ctx;
    const Matrix *p = job->p;
    Vec *panel = workspace.bytes >= nt * PANEL * sizeof(Vec) ? (Vec *)workspace.base + id * PANEL : NULL;
    for (unsigned t = id; t < job->tasks; t += nt) {
        if (!((t - id) & 63) && graphExpired()) return;
        unsigned j = (t % job->bands) * 64, n = minimum(p->n - j, 64);
        unsigned z = t / job->bands, nb = (p->m + ROWS - 1) / ROWS;
        unsigned i = z % nb * ROWS, m = minimum(p->m - i, ROWS);
        unsigned g = z / nb % p->groups, b = z / nb / p->groups;
        Pair acc[ROWS] = {0};
        for (unsigned k0 = 0; k0 < p->k; k0 += PANEL) {
            unsigned len = minimum(PANEL, p->k - k0);
            if (panel)
                for (unsigned k = 0; k < len; ++k) panel[k] = rightVector(p, b, g, k0 + k, j, n);
            for (unsigned k = 0; k < len; ++k) {
                Vec rhs = panel ? panel[k] : rightVector(p, b, g, k0 + k, j, n);
                for (unsigned r = 0; r < m; ++r)
                    accumulate(&acc[r], broadcast(leftAt(p, g, i + r, k0 + k)), rhs);
            }
        }
        for (unsigned r = 0; r < m; ++r) {
            unsigned row = g * p->m + i + r;
            if (p->bias)
                accumulate(&acc[r], p->biasRows ? broadcast(p->bias[row]) : load(p->bias + j, 2 * n),
                           broadcast(0x3c00));
            Vec v = narrow(acc[r].even, acc[r].odd);
            v = activate16(v, p->act);
            if (!p->tileOut && !(p->conv && p->conv->nhwc)) {
                store(p->out + resultIndex(p, b, row, j), v, 2 * n);
            } else {
                Half lanes[64] __attribute__((aligned(128)));
                store(lanes, v, 2 * n);
                for (unsigned l = 0; l < n; ++l) p->out[resultIndex(p, b, row, j + l)] = lanes[l];
            }
        }
    }
}

// A panel covers up to 32 K tiles. Stream longer reductions through the
// same buffers without clearing the HMX accumulator between K panels.
typedef struct {
    const Matrix *p;
    Half *a, *b;
    unsigned batch, group, i, j, k, depth;
    bool reuseA;
} PackJob;
static void packBand(unsigned id, unsigned nt, void *ctx) {
    const PackJob *job = ctx;
    const Matrix *p = job->p;
    for (unsigned t = id; t < job->depth * 2; t += nt) {
        unsigned off = t / 2, k = job->k + off * 32, nk = minimum(p->k - k, 32);
        Half *tile = ((t & 1) ? job->b : job->a) + off * 1024;
        if (!(t & 1)) {
            if (job->reuseA) continue;
            unsigned rows = minimum(p->m - job->i, 32);
            unsigned first = job->group * p->m + job->i;
            if (p->packedA && !p->ig3 && (!p->conv || p->pitch == p->conv->kw) && !(first & 31) &&
                rows == 32 && nk == 32) {
                __builtin_memcpy(tile, p->a + aIndex(first, k, p->k), 2048);
                continue;
            }
            __builtin_memset(tile, 0, 2048);
            for (unsigned r = 0; r < rows; ++r)
                for (unsigned l = 0; l < nk; ++l)
                    tile[tileIndex(r, l)] = leftAt(p, job->group, job->i + r, k + l);
        } else {
            unsigned cols = minimum(p->n - job->j, 32);
            if (!p->conv && !p->inWidth && (p->packedB || p->tileIn) && nk == 32 && cols == 32) {
                __builtin_memcpy(tile, p->b + ncIndex(k, job->j, p->k), 2048);
                continue;
            }
            for (unsigned l = 0; l < 32; l += 2) {
                Vec v0 =
                    l < nk ? rightVector(p, job->batch, job->group, k + l, job->j, cols) : Q6_V_vzero();
                Vec v1 = l + 1 < nk ? rightVector(p, job->batch, job->group, k + l + 1, job->j, cols)
                                    : Q6_V_vzero();
                ((Vec *)tile)[l / 2] = Q6_V_lo_W(Q6_W_vshuff_VVR(v1, v0, -2));
            }
        }
    }
}

static __attribute__((noinline)) void matrixBand(const Matrix *p, Half *scales, unsigned capacity) {
    Half *dst = scales + 1024, *left = dst + 1024, *right = left + capacity * 1024;
    hmx_init_scales_1_0(scales);
    for (unsigned b = 0; b < p->batches; ++b)
        for (unsigned g = 0; g < p->groups; ++g)
            for (unsigned i = 0; i < p->m; i += 32)
                for (unsigned j = 0; j < p->n; j += 32) {
                    if (graphExpired()) return;
                    hmx_clracc_f16();
                    for (unsigned k = 0; k < p->k; k += capacity * 32) {
                        if (k && graphExpired()) return;
                        unsigned depth = minimum(tiles(p->k - k), capacity);
                        PackJob job = {p, left, right, b, g, i, j, k, depth, j && !p->bias && p->k <= capacity * 32};
                        uint32_t stamp = phaseStart();
                        parallel(depth >= 4 ? depth * 2 : 1, packBand, &job);
                        __asm__ volatile("syncht" ::: "memory");
                        PHASE_END(stamp, pack_us);
                        stamp = phaseStart();
                        hmx_load_mpy_deep_f16(left, right, depth * 2048 - 1);
                        __asm__ volatile("syncht" ::: "memory");
                        PHASE_END(stamp, hmx_us);
                    }
                    uint32_t stamp = phaseStart();
                    if (p->bias) {
                        unsigned row = g * p->m + i;
                        biasLeft(left, p->biasRows ? p->bias + row : NULL, minimum(32, p->m - i));
                        biasRight(right, p->biasRows ? NULL : p->bias + j, minimum(32, p->n - j));
                        __asm__ volatile("syncht" ::: "memory");
                        hmx_load_mpy_deep_f16(left, right, 2047);
                    }
                    hmx_set_bias_vtcm(scales);
                    hmx_store_after_f16(dst, 0);
                    __asm__ volatile("syncht" ::: "memory");
                    PHASE_END(stamp, hmx_us);
                    stamp = phaseStart();
                    for (unsigned r = 0; r < minimum(p->m - i, 32); ++r)
                        for (unsigned l = 0; l < minimum(p->n - j, 32); ++l)
                            p->out[resultIndex(p, b, g * p->m + i + r, j + l)] =
                                floatHalf(unary(halfFloat(dst[tileIndex(r, l)]), p->act));
                    PHASE_END(stamp, unpack_us);
                }
}

int executeMatrix(const Matrix *p, uint32_t *backend) {
    Scratch local = {0};
    if (!workspace.id && !workspace.base && !graphMode) {
        // Direct methods retain their explicit FORCE_HMX opt-in.
        int rc = scratchAcquire(&local, 196608, p->hmxRequired);
        if (rc && p->hmxRequired) return rc;
        workspace = local;
    }
    uintptr_t start = (uintptr_t)workspace.base;
    unsigned gap = (unsigned)(-start & 2047u);
    unsigned cap = workspace.bytes >= gap + 8192 ? minimum((workspace.bytes - gap - 4096) / 4096, 32) : 0;
    int rc = 0;
    // DW3 uses only three HMX rows per tile. Six HVX workers beat
    // packing the block diagonal on V81. Keep forced HMX for diagnostics.
    if (!p->hmxRequired && (runDepth(p) || runSparseDepth(p))) {
        *backend = OPD_NPU_BACKEND_HVX;
    } else if (!p->hvxRequired && workspace.locked && cap) {
        Half *scales = (Half *)(start + gap);
        TileBlock block = tileBlock(p, workspace.bytes - gap);
        if (block.n && (denseLayout(p) || rgbLayout(p)))
            denseHmx(p, scales, block);
        else if (depthLayout(p))
            depthHmx(p, scales);
        else if (!spatialHmx(p, scales, workspace.bytes - gap))
            matrixBand(p, scales, cap);
        *backend = OPD_NPU_BACKEND_HMX;
    } else if (p->hmxRequired)
        rc = OPD_NPU_HMX_UNAVAILABLE;
    else {
        if (!runDense(p) && !spatialHvx(p)) {
            unsigned bands = (p->n + 63) / 64;
            VectorJob job = {p, p->batches * p->groups * ((p->m + ROWS - 1) / ROWS) * bands, bands};
            parallel(job.tasks, vectorBand, &job);
        }
        *backend = OPD_NPU_BACKEND_HVX;
    }
    if (local.id) {
        workspace = (Scratch){0};
        scratchRelease(&local);
    }
    return !rc && graphExpired() ? OPD_NPU_GRAPH_BUDGET : rc;
}
