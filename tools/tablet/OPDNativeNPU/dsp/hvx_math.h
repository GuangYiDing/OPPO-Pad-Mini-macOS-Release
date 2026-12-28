// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Even/odd lane pairing and exponential range reduction adapted from
// sqlsec/Snapdragon-Hackintosh eaa3489, npu_skel.c and npu_hmx_ops.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
// Zero-preserving narrowing and predicated tails adapted from ggml-org/llama.cpp
// 358311e, ggml/src/ggml-hexagon/htp/{conv2d-ops.c,hvx-base.h}.
// Copyright (c) 2023-2026 The ggml authors. See LICENSE.ggml.
#pragma once
#include <hexagon_types.h>
#include "opd_internal.h"
typedef HVX_Vector Vec;
typedef struct {
    Vec even, odd;
} Pair;
_Static_assert(sizeof(Vec) == 128, "HVX 128-byte context required");

// Never perform an out-of-span load, even when its result would be masked.
static inline Vec load(const void *src, uint32_t bytes) {
    Vec v = Q6_V_vzero();
    if (bytes == 128)
        __builtin_memcpy(&v, src, 128);
    else
        __builtin_memcpy(&v, src, bytes);
    return v;
}
// The row can end inside its containing tensor. Only issue a full load
// when all bytes are in that tensor, then mask away the adjoining row.
static inline Vec rowPrefix(const Half *s, unsigned count, const Half *end) {
    if (!count) return Q6_V_vzero();
    if (count == 64) return load(s, 128);
    if (end - s < 64) return load(s, 2 * count);
    return Q6_V_vmux_QVV(Q6_Q_vsetq_R(2 * count), load(s, 128), Q6_V_vzero());
}
static inline void store(void *dst, Vec v, uint32_t bytes) {
    if (bytes == 128) {
        __builtin_memcpy(dst, &v, 128);
    } else if (bytes) {
        // Predicate both aligned stores: adjacent rows may belong to
        // another worker, so a read-modify-write would lose its updates.
        unsigned off = (uintptr_t)dst & 127u, end = off + bytes;
        Vec *base = (Vec *)((uintptr_t)dst - off);
        Vec rotated = Q6_V_vlalign_VVR(v, v, off);
        HVX_VectorPred skip = Q6_Q_vsetq_R(off);
        if (end > 128) {
            Q6_vmem_QnRIV(skip, base, rotated);
            Q6_vmem_QRIV(Q6_Q_vsetq_R(end - 128), base + 1, rotated);
        } else {
            Q6_vmem_QRIV(Q6_Q_and_QQn(Q6_Q_vsetq2_R(end), skip), base, rotated);
        }
    }
}
static inline Vec broadcast(Half h) {
    return Q6_Vh_vsplat_R(h);
}
static inline Vec sf(float x) {
    uint32_t bits;
    __builtin_memcpy(&bits, &x, 4);
    return Q6_V_vsplat_R(bits);
}
static inline Vec add(Vec x, Vec y) {
    return Q6_Vsf_vadd_VsfVsf(x, y);
}
static inline Vec sub(Vec x, Vec y) {
    return Q6_Vsf_vsub_VsfVsf(x, y);
}
static inline Vec mul(Vec x, Vec y) {
    return Q6_Vsf_vmpy_VsfVsf(x, y);
}
static inline Vec minf(Vec x, Vec y) {
    return Q6_Vsf_vmin_VsfVsf(x, y);
}
static inline Vec maxf(Vec x, Vec y) {
    return Q6_Vsf_vmax_VsfVsf(x, y);
}
static inline Pair widen(Vec x) {
    HVX_VectorPair f = Q6_Wsf_vmpy_VhfVhf(x, broadcast(0x3c00));
    return (Pair){Q6_V_lo_W(f), Q6_V_hi_W(f)};
}
static inline Vec narrow(Vec even, Vec odd) {
    // Adding zero preserves exact zero at the QF conversion boundary.
    Vec z = Q6_V_vzero();
    return Q6_Vhf_equals_Wqf32(
        Q6_W_vcombine_VV(Q6_Vqf32_vadd_VsfVsf(odd, z), Q6_Vqf32_vadd_VsfVsf(even, z)));
}
static inline Vec exponential(Vec x) {
    x = minf(maxf(x, sf(-80)), sf(80));
    Vec magic = sf(12582912.f);
    Vec raw = add(mul(x, sf(1.44269504089f)), magic), k = sub(raw, magic);
    Vec r = add(sub(x, mul(k, sf(0.693359375f))), mul(k, sf(0.00021219444f)));
    Vec y = add(sf(1 / 120.f), mul(r, sf(1 / 720.f)));
    y = add(sf(1 / 24.f), mul(r, y));
    y = add(sf(1 / 6.f), mul(r, y));
    y = add(sf(.5f), mul(r, y));
    y = add(sf(1), mul(r, add(sf(1), mul(r, y))));
    return Q6_Vw_vadd_VwVw(y, Q6_Vw_vasl_VwR(Q6_Vw_vsub_VwVw(raw, magic), 23));
}
static inline Vec reciprocal(Vec x) {
    Vec a = Q6_Vsf_vabs_Vsf(x);
    Vec y = Q6_Vw_vsub_VwVw(Q6_V_vsplat_R(0x7ef311c3), a);
    for (unsigned i = 0; i < 3; ++i) y = mul(y, sub(sf(2), mul(a, y)));
    y = Q6_V_vmux_QVV(Q6_Q_vcmp_eq_VsfVsf(a, sf(0)), Q6_V_vsplat_R(0x7f800000), y);
    return y ^ (x & Q6_V_vsplat_R(0x80000000u));
}
static inline Vec sigmoid(Vec x) {
    return reciprocal(add(sf(1), exponential(sub(sf(0), x))));
}
static inline Vec activate32(Vec x, unsigned act) {
    switch (act) {
    case X1E_NPU_ACT_RELU:
        return maxf(x, sf(0));
    case X1E_NPU_ACT_RELU6:
        return minf(maxf(x, sf(0)), sf(6));
    case X1E_NPU_ACT_SILU:
        return mul(x, sigmoid(x));
    case X1E_NPU_ACT_GELU:
        return mul(x, sigmoid(mul(sf(1.59576912f), add(x, mul(sf(.044715f), mul(mul(x, x), x))))));
    case X1E_NPU_ACT_SIGMOID:
        return sigmoid(x);
    case X1E_NPU_ACT_HARDSWISH:
        return mul(mul(x, sf(1 / 6.f)), minf(maxf(add(x, sf(3)), sf(0)), sf(6)));
    case X1E_NPU_ACT_TANH: {
        Vec y = sub(mul(sf(2), sigmoid(add(x, x))), sf(1));
        // Avoid subtracting two near-unit values for tiny arguments.
        return Q6_V_vmux_QVV(Q6_Q_vcmp_gt_VsfVsf(sf(.015625f), Q6_Vsf_vabs_Vsf(x)),
                             sub(x, mul(sf(1 / 3.f), mul(x, mul(x, x)))), y);
    }
    case X1E_NPU_ACT_NEG:
        return x ^ Q6_V_vsplat_R(0x80000000u);
    case X1E_NPU_ACT_ABS:
        return Q6_Vsf_vabs_Vsf(x);
    case X1E_NPU_ACT_SQRT:
    case X1E_NPU_ACT_RSQRT: {
        Vec y = Q6_Vw_vsub_VwVw(Q6_V_vsplat_R(0x5f375a86), Q6_Vuw_vlsr_VuwR(x, 1));
        for (unsigned i = 0; i < 3; ++i) y = mul(y, sub(sf(1.5f), mul(mul(x, sf(.5f)), mul(y, y))));
        Vec z = act == X1E_NPU_ACT_SQRT ? mul(x, y) : y;
        z = Q6_V_vmux_QVV(Q6_Q_vcmp_eq_VsfVsf(x, sf(0)),
                          act == X1E_NPU_ACT_SQRT ? x : Q6_V_vsplat_R(0x7f800000), z);
        return Q6_V_vmux_QVV(Q6_Q_vcmp_gt_VsfVsf(sf(0), x), Q6_V_vsplat_R(0x7fc00000), z);
    }
    case X1E_NPU_ACT_EXP:
        return exponential(x);
    default:
        return x;
    }
}
static inline Vec activate16(Vec x, unsigned act) {
    if (!act) return x;
    if (act == X1E_NPU_ACT_RELU) return Q6_Vhf_vmax_VhfVhf(x, Q6_V_vzero());
    if (act == X1E_NPU_ACT_RELU6)
        return Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(x, Q6_V_vzero()), broadcast(0x4600));
    Pair a = widen(x);
    return narrow(activate32(a.even, act), activate32(a.odd, act));
}
