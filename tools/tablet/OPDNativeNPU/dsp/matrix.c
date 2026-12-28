// SPDX-License-Identifier: BSD-2-Clause-Patent
// Checked physical extents for GEMM, OIHW and prepacked convolution. Packing
// follows sqlsec/Snapdragon-Hackintosh eaa3489, tools/cdsp-npu/npu_hmx_ops.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "matrix.h"

int prepack(uint32_t n, uint32_t k, uint32_t transposed, Buffer in, Buffer out) {
    if (transposed > 1 || overlaps(in, out)) return BAD_ARGS;
    uint32_t size = packedSize(k, n);
    if (!fits(in, product(n, k, 1, 1), 2) || !fits(out, size, 2)) return SHORT_BUFFER;
    __builtin_memset(out.ptr, 0, size * 2);
    for (uint32_t i = 0; i < k; ++i)
        for (uint32_t j = 0; j < n; ++j)
            ((Half *)out.ptr)[ncIndex(i, j, k)] =
                ((const Half *)in.ptr)[transposed ? j * k + i : i * n + j];
    return 0;
}

static int bindMatrix(Matrix *p, Buffer a, Buffer b, Buffer bias, Buffer out) {
    if (p->act > X1E_NPU_ACT_EXP || (p->hmxRequired && p->hvxRequired) || overlaps(a, out) ||
        overlaps(b, out) || overlaps(bias, out))
        return BAD_ARGS;
    p->a = a.ptr;
    p->b = b.ptr;
    p->bias = bias.ptr;
    p->out = out.ptr;
    return 0;
}
int graphMatrix(uint32_t m, uint32_t n, uint32_t k, uint32_t flags, Buffer a, Buffer b, Buffer bias,
                bool biasRows, Buffer out, uint32_t bWidth, uint32_t bPitch, uint32_t *backend) {
    const uint32_t valid =
        X1E_NPU_GEMM_FLAG_TRANSB | X1E_NPU_GEMM_FLAG_B_PREPACKED | X1E_NPU_GEMM_FLAG_HAS_BIAS |
        X1E_NPU_GEMM_FLAG_FORCE_HVX | X1E_NPU_GEMM_FLAG_FORCE_HMX | X1E_NPU_FLAG_ACT_MASK |
        X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IN_TILE_NC | X1E_NPU_CONV_FLAG_OUT_TILE_NC;
    if (flags & ~valid) return OPD_NPU_UNSUPPORTED;
    Matrix p = {
        .m = m,
        .n = n,
        .k = k,
        .groups = 1,
        .batches = 1,
        .biasRows = biasRows,
        .act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT,
        .packedA = !!(flags & X1E_NPU_CONV_FLAG_A_PREPACKED),
        .packedB = !!(flags & X1E_NPU_GEMM_FLAG_B_PREPACKED),
        .transpose = !!(flags & X1E_NPU_GEMM_FLAG_TRANSB),
        .tileIn = !!(flags & X1E_NPU_CONV_FLAG_IN_TILE_NC),
        .tileOut = !!(flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC),
        .hmxRequired = (flags & X1E_NPU_GEMM_FLAG_FORCE_HMX) || graphMode == OPD_NPU_GRAPH_FORCE_HMX,
        .hvxRequired = (flags & X1E_NPU_GEMM_FLAG_FORCE_HVX) || graphMode == OPD_NPU_GRAPH_FORCE_HVX};
    if ((p.tileIn && (p.packedB || p.transpose)) || !!(flags & X1E_NPU_GEMM_FLAG_HAS_BIAS) != !!bias.ptr)
        return BAD_ARGS;
    if (p.tileIn && bPitch && bPitch != bWidth) {
        if (!bWidth || n % bWidth || !ncPitch(b, 1, k, n / bWidth, bWidth, bPitch, false)) return BAD_SHAPE;
        p.inWidth = bWidth;
        p.inPitch = bPitch;
    }
    if (!fits(a, p.packedA ? packedSize(m, k) : product(m, k, 1, 1), 2) ||
        !fits(b, p.packedB || p.tileIn ? packedSize(k, n) : product(k, n, 1, 1), 2) ||
        !fits(out, p.tileOut ? packedSize(m, n) : product(m, n, 1, 1), 2) ||
        (bias.ptr && !fits(bias, biasRows ? m : n, 2)))
        return SHORT_BUFFER;
    int rc = bindMatrix(&p, a, b, bias, out);
    if (rc) return rc;
    if (p.tileOut) __builtin_memset(out.ptr, 0, out.bytes);
    return executeMatrix(&p, backend);
}

int matmul(uint32_t m, uint32_t n, uint32_t k, uint32_t flags, Buffer a, Buffer b, Buffer bias, Buffer out,
           uint32_t *backend) {
    return graphMatrix(m, n, k, flags, a, b, bias, false, out, 0, 0, backend);
}

int prepareConv(Matrix *result, const Conv *c, uint32_t flags, Buffer in, Buffer weights, Buffer bias,
                Buffer out) {
    if (!c->groups || c->ci % c->groups || c->co % c->groups || !product(c->batch, c->ci, c->hi, c->wi) ||
        !product(c->batch, c->co, c->ho, c->wo))
        return BAD_SHAPE;
    if (flags & X1E_NPU_CONV_FLAG_EXPLICIT_HW) {
        if (!covers(c->hi, c->kh, c->ph, c->sh, c->ho) || !covers(c->wi, c->kw, c->pw, c->sw, c->wo))
            return BAD_SHAPE;
    } else if (!convShape(c))
        return BAD_SHAPE;
    uint32_t ci = c->ci / c->groups;
    Matrix p = {.m = c->co / c->groups,
                .n = c->ho * c->wo,
                .k = product(ci, c->kh, c->kw, 1),
                .inputPlane = c->hi * c->wi,
                .outputPlane = c->ho * c->wo,
                .groups = c->groups,
                .batches = c->batch,
                .act = c->act,
                .biasRows = true,
                .conv = c,
                .pitch = c->kw,
                .packedA = !!(flags & X1E_NPU_CONV_FLAG_A_PREPACKED),
                .packedB = !!(flags & X1E_NPU_GEMM_FLAG_B_PREPACKED),
                .ig3 = !!(flags & X1E_NPU_CONV_FLAG_IG3),
                .tileIn = !!(flags & X1E_NPU_CONV_FLAG_IN_TILE_NC),
                .tileOut = !!(flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC),
                .hmxRequired = graphMode == OPD_NPU_GRAPH_FORCE_HMX,
                .hvxRequired = (flags & (X1E_NPU_GEMM_FLAG_FORCE_HVX | X1E_NPU_CONV_FLAG_QF32)) ||
                               graphMode == OPD_NPU_GRAPH_FORCE_HVX};
    if (!p.k || (p.packedA && p.packedB) || ((p.tileIn || p.tileOut) && c->nhwc) ||
        (p.ig3 && (!p.packedA || c->kh != 3 || c->kw != 3 || c->groups != 1 || c->sh != 1 || c->sw != 1 ||
                   c->ph != 1 || c->pw != 1)))
        return BAD_SHAPE;
    if ((flags & X1E_NPU_CONV_FLAG_KW_PADDED) || (p.packedA && c->kw >= 2 && c->sw <= 2))
        p.pitch += c->kw & 1;
    uint32_t k = product(ci, c->kh, p.pitch, 1);
    uint32_t size = p.ig3                    ? product(tiles(c->co), tiles(ci * 4), 3072, 1)
                    : p.packedA || p.packedB ? packedSize(c->co, k)
                                             : product(c->co, k, 1, 1);
    if (!k || !fits(weights, size, 2) || (bias.ptr && !fits(bias, c->co, 2)) ||
        !fits(in, product(c->batch, c->ci, c->hi, c->wi), 2) ||
        !fits(out, product(c->batch, c->co, c->ho, c->wo), 2))
        return SHORT_BUFFER;
    bool row = flags & X1E_NPU_CONV_FLAG_TILE_ROW;
    if (p.tileIn) {
        p.inPitch = ncPitch(in, c->batch, c->ci, c->hi, c->wi, c->inputTilePitch, row);
        if (!p.inPitch) return BAD_SHAPE;
        p.inputPlane = in.bytes / c->batch / sizeof(Half);
    }
    if (p.tileOut) {
        p.outPitch = ncPitch(out, c->batch, c->co, c->ho, c->wo, 0, row);
        if (!p.outPitch) return BAD_SHAPE;
        p.outputPlane = out.bytes / c->batch / sizeof(Half);
    }
    *result = p;
    return bindMatrix(result, weights, in, bias, out);
}

int convolution(const Conv *c, uint32_t flags, Buffer in, Buffer weights, Buffer bias, Buffer out,
                uint32_t *backend) {
    Matrix p;
    int rc = prepareConv(&p, c, flags, in, weights, bias, out);
    if (rc) return rc;
    if (p.tileOut) __builtin_memset(out.ptr, 0, out.bytes);
    return executeMatrix(&p, backend);
}
