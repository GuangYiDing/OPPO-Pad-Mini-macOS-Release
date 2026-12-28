// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opcode parameters follow sqlsec/Snapdragon-Hackintosh eaa3489 npu_graph.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "plan.h"
#include "graph_job.h"
#include "matrix.h"
#include "phase.h"

Scratch workspace;
uint32_t graphMode;
uint64_t graphDeadline;

// Serialized by the module entry point. Don't allocate tens of KiB on a
// FastRPC worker's stack or retain the caller's descriptor pointers.
static Plan plan;
static bool profiling;
static OpdPhase phases[MAX_GRAPH_OPS];
OpdPhase *opPhase;
static struct {
    uint32_t count, total;
    OpdNpuOpProfile op[MAX_GRAPH_OPS];
} profile;

int profileControl(Arg *args, uint32_t nout) {
    if (args[0].buf.bytes < 4) return BAD_ARGS;
    uint32_t cmd = *(const uint32_t *)args[0].buf.ptr;
    if (cmd <= 1 && !nout) {
        profiling = cmd != 0;
        if (profiling) profile.count = profile.total = 0;
        return 0;
    }
    if (nout != 1 || args[1].buf.bytes < 8) return BAD_ARGS;
    if (cmd == OPD_PROFILE_PHASES) {
        uint32_t bytes = profile.count * sizeof(OpdPhase);
        if (!bytes || args[1].buf.bytes < bytes) return SHORT_BUFFER;
        __builtin_memcpy(args[1].buf.ptr, phases, bytes);
        return 0;
    }
    if (cmd == OPD_NPU_PROFILE_DETAIL) {
        uint32_t bytes = 8 + profile.count * sizeof(OpdNpuOpProfile);
        if (args[1].buf.bytes < bytes) return SHORT_BUFFER;
        __builtin_memcpy(args[1].buf.ptr, &profile, bytes);
        return 0;
    }
    if (cmd != 2) return BAD_ARGS;
    uint8_t *out = args[1].buf.ptr;
    __builtin_memcpy(out, &profile, 8);
    uint32_t n = minimum(args[1].buf.bytes / 4 - 2, profile.count);
    for (unsigned i = 0; i < n; ++i) __builtin_memcpy(out + 8 + 4 * i, &profile.op[i].us, 4);
    return 0;
}

static Buffer submatrix(Buffer data, uint32_t index, uint32_t span) {
    return (Buffer){(Half *)data.ptr + index * span, 2 * span};
}

static bool halfOr(const View *v, uint16_t other) {
    return v->type == X1E_NPU_DTYPE_FP16 || v->type == other;
}

static int graphGemm(const Op *op, const View *const src[4], View *dst, uint32_t *backend) {
    bool batched = op->opcode == X1E_NPU_GOP_MATMUL_BATCH;
    if (op->n_inputs < 2 || op->n_inputs > (batched ? 2 : 3) ||
        !halfOr(src[0], X1E_NPU_DTYPE_HMX_F16_PREPACK) ||
        !(halfOr(src[1], X1E_NPU_DTYPE_HMX_F16_PREPACK) || src[1]->type == X1E_NPU_DTYPE_HMX_TILE_NC) ||
        !halfOr(dst, X1E_NPU_DTYPE_HMX_TILE_NC) || (src[2] && src[2]->type) ||
        (op->flags & X1E_NPU_FLAG_ACT_MASK))
        return BAD_ARGS;
    const uint32_t batch = batched ? one(op->p[0]) : 1;
    const uint32_t m = op->p[batched], n = op->p[batched + 1], k = op->p[batched + 2];
    bool rowBias = !batched && op->p[3];
    if (src[0]->count != product(batch, m, k, 1) || src[1]->count != product(batch, k, n, 1) ||
        dst->count != product(batch, m, n, 1) || (src[2] && src[2]->count != (rowBias ? m : n)))
        return BAD_SHAPE;
    uint32_t flags = op->flags | X1E_NPU_FLAG_WITH_ACT(op->act);
    if (src[2]) flags |= X1E_NPU_GEMM_FLAG_HAS_BIAS;
    if (src[0]->type) flags |= X1E_NPU_CONV_FLAG_A_PREPACKED;
    if (src[1]->type == X1E_NPU_DTYPE_HMX_F16_PREPACK) flags |= X1E_NPU_GEMM_FLAG_B_PREPACKED;
    if (src[1]->type == X1E_NPU_DTYPE_HMX_TILE_NC) flags |= X1E_NPU_CONV_FLAG_IN_TILE_NC;
    if (dst->type) flags |= X1E_NPU_CONV_FLAG_OUT_TILE_NC;
    if (!!(flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) != !!dst->type ||
        !!(flags & X1E_NPU_CONV_FLAG_IN_TILE_NC) != (src[1]->type == X1E_NPU_DTYPE_HMX_TILE_NC))
        return BAD_ARGS;
    if ((src[0]->writable && !src[0]->type && (flags & X1E_NPU_CONV_FLAG_A_PREPACKED) &&
         src[0]->buf.bytes != 2 * src[0]->count) ||
        (src[1]->writable && !src[1]->type && (flags & X1E_NPU_GEMM_FLAG_B_PREPACKED) &&
         src[1]->buf.bytes != 2 * src[1]->count))
        return BAD_SHAPE;
    if (!batched) {
        // GEMM consumes the logical K×N matrix, even when its producer
        // tiled each spatial row separately. The result is newly packed.
        const View *b = src[1];
        uint32_t pitch = 0;
        if (b->type == X1E_NPU_DTYPE_HMX_TILE_NC) {
            if (b->dims[0] != 1 || b->dims[1] != k) return BAD_SHAPE;
            pitch = ncPitch(b->buf, 1, k, b->dims[2], b->dims[3], b->tilePitch, false);
            if (!pitch) return BAD_SHAPE;
        }
        if (dst->type) dst->tilePitch = dst->dims[3]; // resolvePlan checked the compact grid
        return graphMatrix(m, n, k, flags, src[0]->buf, src[1]->buf, src[2] ? src[2]->buf : (Buffer){0},
                           rowBias, dst->buf, b->dims[3], pitch, backend);
    }
    if (flags & (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_GEMM_FLAG_B_PREPACKED |
                 X1E_NPU_CONV_FLAG_IN_TILE_NC | X1E_NPU_CONV_FLAG_OUT_TILE_NC))
        return BAD_ARGS;
    for (uint32_t i = 0; i < batch; ++i) {
        int rc = matmul(m, n, k, flags, submatrix(src[0]->buf, i, m * k), submatrix(src[1]->buf, i, k * n),
                        (Buffer){0}, submatrix(dst->buf, i, m * n), backend);
        if (rc) return rc;
    }
    return 0;
}

static int decodeConv(const Op *op, const View *const src[4], const View *dst, Conv *shape,
                      Matrix *matrix) {
    const uint32_t valid = X1E_NPU_GEMM_FLAG_FORCE_HVX | X1E_NPU_FLAG_NHWC | X1E_NPU_CONV_FLAG_QF32 |
                           X1E_NPU_CONV_FLAG_IG3 | X1E_NPU_CONV_FLAG_A_PREPACKED |
                           X1E_NPU_GEMM_FLAG_B_PREPACKED | X1E_NPU_CONV_FLAG_KW_PADDED |
                           X1E_NPU_CONV_FLAG_EXPLICIT_HW | X1E_NPU_CONV_FLAG_IN_TILE_NC |
                           X1E_NPU_CONV_FLAG_OUT_TILE_NC | X1E_NPU_CONV_FLAG_TILE_ROW;
    if (op->n_inputs < 2 || op->n_inputs > 3 || (op->flags & ~valid) ||
        !halfOr(src[0], X1E_NPU_DTYPE_HMX_TILE_NC) || !halfOr(dst, X1E_NPU_DTYPE_HMX_TILE_NC) ||
        !halfOr(src[1], X1E_NPU_DTYPE_HMX_F16_PREPACK) || (src[2] && src[2]->type))
        return BAD_ARGS;
    uint32_t flags = op->flags;
    if (src[0]->type) flags |= X1E_NPU_CONV_FLAG_IN_TILE_NC;
    if (dst->type) flags |= X1E_NPU_CONV_FLAG_OUT_TILE_NC;
    if (src[1]->type && !(flags & X1E_NPU_CONV_FLAG_A_PREPACKED)) flags |= X1E_NPU_GEMM_FLAG_B_PREPACKED;
    if (!!(flags & X1E_NPU_CONV_FLAG_IN_TILE_NC) != !!src[0]->type ||
        !!(flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) != !!dst->type)
        return BAD_ARGS;
    bool nhwc = flags & X1E_NPU_FLAG_NHWC;
    Conv c;
    if (op->opcode == X1E_NPU_GOP_DWCONV3_F16) {
        c = (Conv){one(op->p[7]), op->p[0],      op->p[1],         op->p[2], op->p[0], 3,        3,
                   one(op->p[3]), one(op->p[3]), op->p[4],         op->p[4], op->p[5], op->p[6], op->p[0],
                   op->act,       nhwc,          src[0]->tilePitch};
        // A folded bottom/right zero pad has no physical input rows.
        if (c.sh == 2 && !c.ph && c.ho <= (c.hi + 1) / 2 && c.wo <= (c.wi + 1) / 2 &&
            c.ho >= (c.hi - 1) / 2 && c.wo >= (c.wi - 1) / 2)
            flags |= X1E_NPU_CONV_FLAG_EXPLICIT_HW;
    } else {
        c = (Conv){op->p[0],
                   op->p[1],
                   op->p[2],
                   op->p[3],
                   op->p[4],
                   op->p[5],
                   op->p[6],
                   one(op->p[7]),
                   one(op->p[8]),
                   op->p[9],
                   op->p[10],
                   dst->dims[nhwc ? 1 : 2],
                   dst->dims[nhwc ? 2 : 3],
                   one(op->p[11]),
                   op->act,
                   nhwc,
                   src[0]->tilePitch};
    }
    if (!c.groups || dst->count != product(c.batch, c.co, c.ho, c.wo) ||
        src[0]->count != product(c.batch, c.ci, c.hi, c.wi) || (src[2] && src[2]->count != c.co))
        return BAD_SHAPE;
    if ((src[0]->type && (src[0]->dims[0] != c.batch || src[0]->dims[1] != c.ci ||
                          src[0]->dims[2] != c.hi || src[0]->dims[3] != c.wi)) ||
        (dst->type &&
         (dst->dims[0] != c.batch || dst->dims[1] != c.co || dst->dims[2] != c.ho || dst->dims[3] != c.wo)))
        return BAD_SHAPE;
    uint32_t logical = product(c.co, c.ci / c.groups, c.kh, c.kw);
    uint32_t padded = product(c.co, c.ci / c.groups, c.kh, c.kw + (c.kw & 1));
    if (!logical ||
        (src[1]->count != logical &&
         (!(flags & (X1E_NPU_CONV_FLAG_KW_PADDED | X1E_NPU_CONV_FLAG_IG3)) || src[1]->count != padded)))
        return BAD_SHAPE;
    if (src[1]->writable && !src[1]->type && src[1]->buf.bytes != 2 * src[1]->count &&
        (flags &
         (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_GEMM_FLAG_B_PREPACKED | X1E_NPU_CONV_FLAG_KW_PADDED)))
        return BAD_SHAPE;
    *shape = c;
    return prepareConv(matrix, shape, flags, src[0]->buf, src[1]->buf, src[2] ? src[2]->buf : (Buffer){0},
                       dst->buf);
}

#include "cascade.h"

static int graphEW(const Op *op, const View *const src[4], const View *dst) {
    const bool binary = op->opcode == X1E_NPU_GOP_BINARY_EW;
    if (op->flags || op->n_inputs != (binary ? 2 : 1) || src[0]->type != dst->type ||
        !halfOr(dst, X1E_NPU_DTYPE_HMX_TILE_NC))
        return BAD_ARGS;
    const Half *a = src[0]->buf.ptr, *b = binary ? src[1]->buf.ptr : NULL;
    Half *out = dst->buf.ptr;
    uint32_t mode = op->p[1], channels = one(op->p[2]), hw = one(op->p[3]);
    if (binary && (op->p[0] > X1E_NPU_BIN_MAX || mode > 4)) return OPD_NPU_UNSUPPORTED;
    uint32_t act = !binary && !op->act ? op->p[0] : op->act;
    if (act > X1E_NPU_ACT_EXP) return BAD_ARGS;
    uint32_t count = dst->count;
    if (dst->type) {
        if (src[0]->buf.bytes != dst->buf.bytes || dst->buf.bytes % 2048 || src[0]->count != count)
            return BAD_SHAPE;
        if (binary && mode == 2) {
            uint32_t ct = tiles(channels);
            unsigned groupBytes = product(2048, ct, 1, 1);
            if (src[1]->type || src[1]->count != channels || channels != dst->dims[1] ||
                hw != product(dst->dims[2], dst->dims[3], 1, 1) ||
                !groupBytes || dst->buf.bytes % groupBytes)
                return BAD_SHAPE;
            for (uint32_t i = 0; i < dst->buf.bytes / 2; i += 64) {
                uint32_t row = (i / 1024 % ct) * 32 + (i % 1024) / 32;
                Half vals[64];
                for (unsigned l = 0; l < 64; ++l) vals[l] = row + (l & 1) < channels ? b[row + (l & 1)] : 0;
                int rc = elementwise(a + i, vals, out + i, 64, op->p[0], act, false, false);
                if (rc) return rc;
            }
            return 0;
        }
        if (binary && (mode || src[1]->type != dst->type || src[1]->buf.bytes != dst->buf.bytes ||
                       src[1]->count != count))
            return BAD_SHAPE;
        return elementwise(a, b, out, dst->buf.bytes / 2, op->p[0], act, false, false);
    }
    if (binary && src[1]->type) return BAD_ARGS;
    if (binary && mode == 4) {
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned d = 0; d < 4; ++d)
                if (src[i]->dims[d] != 1 && src[i]->dims[d] != dst->dims[d]) return BAD_SHAPE;
#ifdef __hexagon__
        return hvxBroadcast(op, src, dst);
#endif
        uint32_t run = dst->dims[3];
        for (uint32_t pos = 0; pos < count; pos += run) {
            uint32_t offset[2] = {0};
            for (unsigned k = 0; k < 2; ++k) {
                uint32_t stride = src[k]->dims[3], row = pos / run;
                for (int d = 2; d >= 0; --d) {
                    if (src[k]->dims[d] != 1) offset[k] += (row % dst->dims[d]) * stride;
                    stride *= src[k]->dims[d];
                    row /= dst->dims[d];
                }
            }
            int rc = elementwise(a + offset[0], b + offset[1], out + pos, run, op->p[0], act,
                                 src[0]->dims[3] == 1, src[1]->dims[3] == 1);
            if (rc) return rc;
        }
        return 0;
    }
    if (src[0]->count != count) return BAD_SHAPE;
    if (!binary) return elementwise(a, NULL, out, count, 0, act, false, false);
    uint32_t need = !mode ? count : mode == 1 ? 1 : channels;
    uint32_t run = mode == 2 ? hw : mode == 3 ? channels : count;
    if (src[1]->count != need || count % run || (mode == 2 && count / run % channels)) return BAD_SHAPE;
#ifdef __hexagon__
    if (mode == 2 || mode == 3) return hvxBroadcast(op, src, dst);
#endif
    for (uint32_t pos = 0; pos < count; pos += run) {
        uint32_t idx = mode == 2 ? pos / run % channels : 0;
        int rc =
            elementwise(a + pos, b + idx, out + pos, run, op->p[0], act, false, mode == 1 || mode == 2);
        if (rc) return rc;
    }
    return 0;
}

static int runOp(const Op *op, uint32_t *backend) {
    const View *src[4] = {0};
    View *dst = &plan.views[op->out];
    for (uint32_t i = 0; i < op->n_inputs; ++i) src[i] = &plan.views[op->in[i]];
    if (op->act > X1E_NPU_ACT_EXP) return OPD_NPU_UNSUPPORTED;
    // Assign on every write, not once per descriptor: a plan may reuse
    // one tensor ID for successive producers with different tiling.
    dst->tilePitch = 0;
    if (dst->type == X1E_NPU_DTYPE_HMX_TILE_NC &&
        (op->opcode == X1E_NPU_GOP_UNARY_ACT || op->opcode == X1E_NPU_GOP_BINARY_EW ||
         op->opcode == X1E_NPU_GOP_RESHAPE_CPY)) {
        for (unsigned i = 0; i < op->n_inputs; ++i) {
            const View *v = src[i];
            if (v->type != X1E_NPU_DTYPE_HMX_TILE_NC) continue;
            if (v->dims[0] != dst->dims[0] || v->dims[1] != dst->dims[1]) return BAD_SHAPE;
            uint32_t pitch =
                ncPitch(v->buf, v->dims[0], v->dims[1], v->dims[2], v->dims[3], v->tilePitch, false);
            if (!pitch) return BAD_SHAPE;
            // A compact spatial plane may be reshaped without repacking.
            if (pitch == v->dims[3])
                pitch = dst->dims[3];
            else if (v->dims[2] != dst->dims[2] || v->dims[3] != dst->dims[3])
                return BAD_SHAPE;
            if (dst->tilePitch && dst->tilePitch != pitch) return BAD_SHAPE;
            dst->tilePitch = pitch;
        }
    }
    switch (op->opcode) {
    case X1E_NPU_GOP_GEMM_F16:
    case X1E_NPU_GOP_MATMUL_BATCH:
        return graphGemm(op, src, dst, backend);
    case X1E_NPU_GOP_CONV2D_F16:
    case X1E_NPU_GOP_DWCONV3_F16: {
        Conv shape;
        Matrix matrix;
        int rc = decodeConv(op, src, dst, &shape, &matrix);
        if (rc) return rc;
        if (matrix.tileOut) {
            dst->tilePitch = matrix.outPitch;
            __builtin_memset(dst->buf.ptr, 0, dst->buf.bytes);
        }
        return executeMatrix(&matrix, backend);
    }
    case X1E_NPU_GOP_BINARY_EW:
    case X1E_NPU_GOP_UNARY_ACT:
        *backend = OPD_NPU_BACKEND_HVX;
        return graphEW(op, src, dst);
    default:
        return auxiliaryOp(op, src, dst, backend);
    }
}

int executeGraph(Arg *args, uint32_t nin, uint32_t nout, bool job, uint64_t deadline, uint32_t *backend) {
    if (!nin || !nout) return BAD_ARGS;
    int rc = readPlanHeader(&plan.hdr, args[0].buf);
    if (rc) return rc;
    OpdNpuJobTail tail = {0};
    if (job) {
        const uint32_t bytes =
            sizeof(Header) + plan.hdr.n_tensors * sizeof(Tensor) + plan.hdr.n_ops * sizeof(Op);
        if (args[0].buf.bytes != bytes + sizeof(tail)) return BAD_ARGS;
        __builtin_memcpy(&tail, (const uint8_t *)args[0].buf.ptr + bytes, sizeof(tail));
        // The dispatcher has already excluded the private stats output.
        const uint32_t outputs = ((1u << nout) - 1u) << nin;
        if (tail.scratchMask & ~outputs) return BAD_ARGS;
    }
    Scratch lease = {0};
    uint32_t arena = (plan.hdr.arena_bytes + 2047u) & ~2047u;
#ifdef __hexagon__
    // One resource context for the entire graph: never ask for a nested
    // VTCM lease while live tensors occupy the existing allocation.
    bool largeGemm = false;
    bool matrix = false, forceHmx = plan.hdr.flags == OPD_NPU_GRAPH_FORCE_HMX;
    const uint8_t *records =
        (uint8_t *)args[0].buf.ptr + sizeof(Header) + plan.hdr.n_tensors * sizeof(Tensor);
    for (uint32_t i = 0; i < plan.hdr.n_ops; ++i) {
        Op op;
        __builtin_memcpy(&op, records + i * sizeof(Op), sizeof(op));
        bool gemm = op.opcode == X1E_NPU_GOP_GEMM_F16 || op.opcode == X1E_NPU_GOP_MATMUL_BATCH;
        largeGemm |=
            op.opcode == X1E_NPU_GOP_GEMM_F16 && op.p[0] >= 512 && op.p[1] >= 512 && op.p[2] >= 512;
        bool conv = op.opcode == X1E_NPU_GOP_CONV2D_F16 || op.opcode == X1E_NPU_GOP_DWCONV3_F16;
        matrix |= (gemm || conv) && !(op.flags & X1E_NPU_GEMM_FLAG_FORCE_HVX) &&
                  !(conv && (op.flags & X1E_NPU_CONV_FLAG_QF32));
        if (gemm && (op.flags & X1E_NPU_GEMM_FLAG_FORCE_HMX)) forceHmx = true;
    }
    uint32_t request = minimum(8u << 20, arena + (matrix ? 1536u << 10 : 128u << 10));
    if (forceHmx && plan.hdr.flags == OPD_NPU_GRAPH_FORCE_HVX) return BAD_ARGS;
    if (matrix && !(plan.hdr.flags & OPD_NPU_GRAPH_FORCE_HVX)) {
        // Fit more full-K panels before rereading B from DDR. Retain the
        // normal grant path if a second user of VTCM prevents a larger one.
        if (largeGemm && request < (6u << 20)) rc = scratchAcquire(&lease, 6u << 20, true);
        if (!lease.base) rc = scratchAcquire(&lease, request, true);
    }
    if (forceHmx && !lease.locked) return OPD_NPU_HMX_UNAVAILABLE;
    if (!lease.base) rc = scratchAcquire(&lease, request, false);
    if (rc && arena) rc = scratchAcquire(&lease, arena, false);
    if (rc && arena) return rc;
#else
    uint32_t request = arena;
    const uint8_t *records =
        (uint8_t *)args[0].buf.ptr + sizeof(Header) + plan.hdr.n_tensors * sizeof(Tensor);
    for (unsigned i = 0; i < plan.hdr.n_ops; ++i) {
        uint16_t hint;
        __builtin_memcpy(&hint, records + i * sizeof(Op) + offsetof(Op, resv), sizeof(hint));
        if (hint) {
            request = minimum(8u << 20, arena + (1536u << 10));
            break;
        }
    }
    if (request && (rc = scratchAcquire(&lease, request, false))) return rc;
#endif
    workspace = lease;
    if (lease.base) {
        workspace.base = (uint8_t *)lease.base + arena;
        workspace.bytes -= arena;
    }
    graphMode = plan.hdr.flags;
    graphDeadline = deadline;
    rc = resolvePlan(&plan, args, nin, nout, (Buffer){lease.base, lease.bytes});
    if (profiling) profile.count = profile.total = 0;
    if (profiling) __builtin_memset(phases, 0, plan.hdr.n_ops * sizeof(*phases));
    for (uint32_t i = 0; !rc && i < plan.hdr.n_ops; ++i) {
        if (graphExpired()) {
            rc = OPD_NPU_GRAPH_BUDGET;
            break;
        }
        opPhase = profiling ? phases + i : NULL;
        uint64_t start = profiling ? HAP_perf_get_time_us() : 0;
        unsigned used = 0;
        if (plan.ops[i].resv) rc = cascade(i, tail.scratchMask, &used, backend);
        if (rc) break;
        if (used) {
            if (profiling) {
                uint32_t total = 0;
                for (unsigned j = 0; j < used; ++j) total += profile.op[i + j].us;
                uint32_t elapsed = (uint32_t)(HAP_perf_get_time_us() - start);
                if (elapsed > total) profile.op[i].us += elapsed - total;
                profile.total += elapsed > total ? elapsed : total;
            }
            i += used - 1;
            continue;
        }
        rc = runOp(&plan.ops[i], backend);
        if (profiling && !rc) {
#ifndef __hexagon__
            *backend = OPD_NPU_BACKEND_SCALAR;
#endif
            profile.op[i] =
                (OpdNpuOpProfile){plan.ops[i].opcode, *backend, (uint32_t)(HAP_perf_get_time_us() - start)};
            profile.total += profile.op[i].us;
        }
    }
    if (!rc && graphExpired()) rc = OPD_NPU_GRAPH_BUDGET;
    graphDeadline = 0;
    if (profiling) {
        if (rc)
            profile.total = 0;
        else
            profile.count = plan.hdr.n_ops;
    }
    opPhase = NULL;
    workspace = (Scratch){0};
    graphMode = 0;
    scratchRelease(&lease);
    return rc;
}
