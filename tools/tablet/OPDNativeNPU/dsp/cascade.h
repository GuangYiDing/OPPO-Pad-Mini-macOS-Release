// SPDX-License-Identifier: BSD-2-Clause-Patent
// VTCM row windows adapted from the cascade in sqlsec/Snapdragon-Hackintosh
// eaa3489, tools/cdsp-npu/npu_graph.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.

#include "image_ops.h"
#include "pool.h"

typedef struct {
    const Matrix *source;
    Half *band, *previous;
    unsigned channels, width, height, y, n, lo, hi;
} WindowJob;

static void windowBand(unsigned id, unsigned nt, void *ctx) {
    const WindowJob *p = ctx;
    for (unsigned ch = id; ch < p->channels; ch += nt) {
        const Half *src = p->source->b + ch * p->source->inputPlane;
        Half *dst = p->band + ch * (p->hi - p->lo) * p->width;
        Half *halo = p->previous + ch * p->width;
        if (p->y) hvxCopy(dst, halo, 2 * p->width);
        hvxCopy(dst + (p->y - p->lo) * p->width, src + p->y * p->width, 2 * (p->hi - p->y) * p->width);
        if (p->y + p->n < p->height) hvxCopy(halo, src + (p->y + p->n - 1) * p->width, 2 * p->width);
    }
}

// resv is a hint, not permission to skip validation or a visible output.
// Verify the entire chain and the lifetime of every bypassed intermediate.
static bool privateIntermediate(uint16_t id, uint32_t scratchMask) {
    // Method 10 always supplies zero. Only a sealed method-15 scratch
    // span may be treated like a private VTCM intermediate.
    const uint16_t ext = plan.views[id].ext;
    if (ext && !(scratchMask & (1u << ext))) return false;
    unsigned uses = 0;
    for (unsigned i = 0; i < plan.hdr.n_ops; ++i) {
        const Op *op = &plan.ops[i];
        for (unsigned j = 0; j < op->n_inputs; ++j) uses += op->in[j] == id;
    }
    return uses == 1;
}

static int cascade(unsigned first, uint32_t scratchMask, unsigned *used, uint32_t *backend) {
    const Op *ops = plan.ops + first;
    unsigned pre = !!(ops->resv & X1E_NPU_OP_RESV_CASCADE_PRE);
    unsigned post = !!(ops->resv & X1E_NPU_OP_RESV_CASCADE_POST);
    unsigned count = pre + 1 + post;
    if (count > plan.hdr.n_ops - first || workspace.bytes <= 196608) return 0;
    Matrix stages[3];
    Conv shape[3];
    bool reuseInput = false;
    Buffer final = plan.views[ops[count - 1].out].buf;
    for (unsigned i = 0; i < count; ++i) {
        const Op *op = &ops[i];
        if (op->opcode != (i == pre ? X1E_NPU_GOP_DWCONV3_F16 : X1E_NPU_GOP_CONV2D_F16) ||
            (i && (op->in[0] != ops[i - 1].out || !privateIntermediate(op->in[0], scratchMask))))
            return 0;
        const View *src[4] = {0};
        for (unsigned j = 0; j < op->n_inputs; ++j) {
            src[j] = &plan.views[op->in[j]];
            if ((!i || j) && overlaps(src[j]->buf, final)) {
                if (i || j || !src[j]->writable || src[j]->buf.ptr != final.ptr) return 0;
                reuseInput = true;
            }
        }
        int rc = decodeConv(op, src, &plan.views[op->out], shape + i, stages + i);
        if (rc) return rc;
        const Conv *c = shape + i;
        if (c->batch != 1 || c->nhwc || stages[i].tileIn || stages[i].tileOut ||
            (i != pre && (c->groups != 1 || c->kh != 1 || c->kw != 1 || c->sh != 1 || c->sw != 1 || c->ph ||
                          c->pw || c->hi != c->ho || c->wi != c->wo)))
            return 0;
        if (i && (shape[i - 1].co != c->ci || shape[i - 1].ho != c->hi || shape[i - 1].wo != c->wi))
            return 0;
    }
    const Conv *dw = shape + pre;
    if (dw->sh > 2 || dw->ph > 1) return 0;
    // Metal's lifetime allocator reuses the first activation for the last
    // output. For equal spatial strides, only one prior row is still live
    // when the next band starts; keep it before writing the output planes.
    if (reuseInput && (dw->sh != 1 || dw->ph != 1 || dw->hi != dw->ho || dw->wi != dw->wo ||
                       shape[count - 1].co > shape[0].ci))
        return 0;
    // Amortize QuRT dispatch over hundreds of HMX tiles, not a
    // separate pack and unpack barrier for every 30-47 column tiles.
    unsigned reserve = workspace.locked ? minimum(1u << 20, workspace.bytes / 3) : 196608;
    if (reserve < 196608) reserve = 196608;
    unsigned rows = minimum(dw->ho, 32), mid = 0, staging = 0;
    for (; rows; --rows) {
        uint64_t input = pre ? (uint64_t)((rows - 1) * dw->sh + 3) * dw->ci * dw->wi : 0;
        uint64_t output = post ? (uint64_t)rows * dw->co * dw->wo : 0;
        uint64_t original = reuseInput ? (uint64_t)(rows + 3) * shape[0].ci * dw->wi : 0;
        if (input + output + original <= (workspace.bytes - reserve) / 2) {
            mid = (unsigned)input;
            staging = (unsigned)(input + output);
            break;
        }
    }
    if (!rows) return 0;
    unsigned saved = workspace.bytes;
    workspace.bytes = reserve;
    Half *window = (Half *)workspace.base + workspace.bytes / 2;
    *used = count;
    if (profiling)
        for (unsigned k = 0; k < count; ++k)
            profile.op[first + k] = (OpdNpuOpProfile){.opcode = ops[k].opcode};
    int rc = 0;
    for (unsigned y = 0; y < dw->ho && !rc; y += rows) {
        if (graphExpired()) {
            rc = OPD_NPU_GRAPH_BUDGET;
            break;
        }
        unsigned n = minimum(rows, dw->ho - y);
        unsigned lo = y * dw->sh > dw->ph ? y * dw->sh - dw->ph : 0;
        unsigned hi = minimum(dw->hi, (y + n - 1) * dw->sh + 3 - dw->ph);
        Half *band = window + staging;
        if (reuseInput) {
            Half *previous = band + (rows + 2) * shape[0].ci * dw->wi;
            WindowJob job = {stages, band, previous, shape[0].ci, dw->wi, dw->ho, y, n, lo, hi};
            if (profiling) opPhase = phases + first;
            uint64_t start = profiling ? HAP_perf_get_time_us() : 0;
            parallel(job.channels, windowBand, &job);
            if (profiling) opPhase->pack_us += (uint32_t)(HAP_perf_get_time_us() - start);
        }
        for (unsigned i = 0; i < count && !rc; ++i) {
            Matrix p = stages[i];
            p.n = i < pre ? (hi - lo) * dw->wi : n * dw->wo;
            p.yStart = i < pre ? lo : i == pre ? y : 0;
            if (!i && reuseInput) {
                p.b = band;
                p.inputPlane = (hi - lo) * dw->wi;
                if (pre)
                    p.yStart = 0;
                else
                    p.inputStart = lo;
            } else if (i == pre && pre) {
                p.b = window;
                p.inputStart = lo;
                p.inputPlane = (hi - lo) * dw->wi;
            } else if (i > pre) {
                p.b = window + mid;
                p.inputPlane = p.n;
            }
            if (i + 1 < count) {
                p.out = i < pre ? window : window + mid;
                p.outputPlane = p.n;
            } else
                p.out += y * dw->wo;
            if (profiling) opPhase = phases + first + i;
            uint64_t start = profiling ? HAP_perf_get_time_us() : 0;
            rc = executeMatrix(&p, backend);
            if (profiling) {
                profile.op[first + i].backend = *backend;
                profile.op[first + i].us += (uint32_t)(HAP_perf_get_time_us() - start);
            }
        }
    }
    workspace.bytes = saved;
    return rc;
}
