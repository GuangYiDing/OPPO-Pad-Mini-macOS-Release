// SPDX-License-Identifier: BSD-2-Clause-Patent
// Snapshot descriptors before interpreting them. No DSP or kernel dependencies:
// the host-side rejection tests use this exact decoder.
#include "plan.h"

int readPlanHeader(Header *h, Buffer input) {
    if (!input.ptr || input.bytes < sizeof(*h)) return SHORT_BUFFER;
    __builtin_memcpy(h, input.ptr, sizeof(*h));
    if (h->magic != X1E_NPU_GRAPH_MAGIC || h->version != 1 ||
        !h->n_tensors || h->n_tensors > MAX_GRAPH_TENSORS ||
        !h->n_ops || h->n_ops > MAX_GRAPH_OPS || h->arena_bytes > (8u << 20))
        return BAD_ARGS;
    // Inline stamps would mutate an input-only buffer. Use PROF_CTRL instead.
    if (h->flags && h->flags != OPD_NPU_GRAPH_FORCE_HVX && h->flags != OPD_NPU_GRAPH_FORCE_HMX)
        return OPD_NPU_UNSUPPORTED;
    uint32_t bytes = sizeof(*h) + h->n_tensors * sizeof(Tensor) + h->n_ops * sizeof(Op);
    return bytes <= input.bytes ? 0 : SHORT_BUFFER;
}

static uint32_t typeWidth(uint16_t dtype) {
    switch (dtype) {
    case X1E_NPU_DTYPE_INT8:
    case X1E_NPU_DTYPE_UINT8: return 1;
    case X1E_NPU_DTYPE_HMX_F16_PREPACK:
    case X1E_NPU_DTYPE_HMX_TILE_NC:
    case X1E_NPU_DTYPE_FP16: return 2;
    case X1E_NPU_DTYPE_FP32:
    case X1E_NPU_DTYPE_INT32: return 4;
    default: return 0;
    }
}

static int resolveTensor(View *v, Tensor t, Arg *args, uint32_t nin, uint32_t nout, Buffer arena) {
    const uint32_t width = typeWidth(t.dtype);
    if (!width) return OPD_NPU_UNSUPPORTED;
    Buffer data;
    if (t.loc == X1E_NPU_TLOC_EXT_BUF) {
        if (!t.ext_idx || t.ext_idx >= nin + nout) return BAD_ARGS;
        data = args[t.ext_idx].buf;
        v->ext = t.ext_idx;
    } else if (t.loc == X1E_NPU_TLOC_VTCM_ARENA) {
        data = arena;
        v->ext = 0;
    } else return BAD_ARGS;
    if (!data.ptr || t.byte_offset > data.bytes || t.byte_size > data.bytes - t.byte_offset)
        return SHORT_BUFFER;
    v->writable = !v->ext || v->ext >= nin;
    v->ready = !v->writable;
    v->type = t.dtype;
    v->tilePitch = 0;
    for (int i = 0; i < 4; ++i) v->dims[i] = one(t.dims[i]);
    v->count = product(v->dims[0], v->dims[1], v->dims[2], v->dims[3]);
    v->buf = (Buffer){(uint8_t *)data.ptr + t.byte_offset, t.byte_size};
    if (!fits(v->buf, v->count, width)) return SHORT_BUFFER;
    // Keep the checked physical span: packed weights, tiles and row padding
    // may extend past the logical element count. Include tails in alias checks.
    if (t.byte_size % width) return BAD_SHAPE;
    return 0;
}

int resolvePlan(Plan *plan, Arg *args, uint32_t nin, uint32_t nout, Buffer arena) {
    const Header *h = &plan->hdr; // immutable snapshot from readPlanHeader
    if (!nin || !nout || nin >= MAX_ARGS || nout > MAX_ARGS - nin) return BAD_ARGS;
    for (uint32_t i = nin; i < nin + nout; ++i) {
        for (uint32_t j = 0; j < i; ++j)
            if (overlaps(args[i].buf, args[j].buf)) return BAD_ARGS;
    }
    if (h->arena_bytes > arena.bytes) return SHORT_BUFFER;
    arena.bytes = h->arena_bytes;
    const uint8_t *cursor = (const uint8_t *)args[0].buf.ptr + sizeof(*h);
    for (uint32_t i = 0; i < h->n_tensors; ++i) {
        Tensor t;
        __builtin_memcpy(&t, cursor, sizeof(t));
        cursor += sizeof(t);
        int rc = resolveTensor(&plan->views[i], t, args, nin, nout, arena);
        if (rc) return rc;
    }
    __builtin_memcpy(plan->ops, cursor, h->n_ops * sizeof(Op));

    uint32_t outputs = 0;
    for (uint32_t i = 0; i < h->n_ops; ++i) {
        const Op *op = &plan->ops[i];
        if (op->resv && (op->resv < 0xc001 || op->resv > 0xc003)) return BAD_ARGS;
        if (!op->n_inputs || op->n_inputs > 4 || op->out >= h->n_tensors) return BAD_ARGS;
        View *dst = &plan->views[op->out];
        if (!dst->writable) return BAD_ARGS;
        // GEMM packs one [spatial tile][channel tile] grid. A reader
        // starts a fresh grid for each batch, even if the counts match.
        if (op->opcode == X1E_NPU_GOP_GEMM_F16 && dst->type == X1E_NPU_DTYPE_HMX_TILE_NC &&
            (dst->dims[0] != 1 || dst->dims[1] != op->p[0] ||
             dst->dims[2] * dst->dims[3] != op->p[1]))
            return BAD_SHAPE;
        for (uint32_t j = 0; j < op->n_inputs; ++j) {
            if (op->in[j] >= h->n_tensors) return BAD_ARGS;
            const View *src = &plan->views[op->in[j]];
            if (!src->ready || overlaps(dst->buf, src->buf)) return BAD_ARGS;
        }
        // A later write may reuse storage after a temporary's last consumer.
        // Reject subsequent reads through the stale tensor descriptor.
        for (uint32_t j = 0; j < h->n_tensors; ++j) {
            View *prev = &plan->views[j];
            if (prev->ready && overlaps(dst->buf, prev->buf)) prev->ready = false;
        }
        dst->ready = true;
        if (dst->ext) outputs |= 1u << (dst->ext - nin);
    }
    return outputs == (1u << nout) - 1u ? 0 : BAD_ARGS;
}
