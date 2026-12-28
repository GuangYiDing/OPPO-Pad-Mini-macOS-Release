// SPDX-License-Identifier: BSD-2-Clause-Patent
// Scalar Hexagon paths: these are not HMX operations. Q4_0 follows the
// ggml block format (binary16 scale followed by 16 low/high nibble pairs).
#include "opd_internal.h"

static float q4Value(const uint8_t *row, uint32_t col) {
    const uint8_t *blk = row + col / 32 * 18;
    Half scale = (Half)(blk[0] | (blk[1] << 8));
    int packed = blk[2 + col % 16];
    return halfFloat(scale) * (float)(((col % 32 < 16) ? packed & 15 : packed >> 4) - 8);
}

static int q4(Arg *args, uint32_t nin, bool unpack) {
    const uint32_t *p = args[0].buf.ptr;
    uint32_t m = unpack ? 1 : p[0], n = unpack ? p[0] : p[1], k = unpack ? p[1] : p[2];
    if (nin != (unpack ? 2u : 3u)) return BAD_ARGS;
    if (p[unpack ? 2 : 3]) return OPD_NPU_UNSUPPORTED;
    if (!k || (k % 32)) return BAD_SHAPE;
    Buffer out = args[nin].buf, weights = args[nin-1].buf;
    uint32_t stride = k / 32 * 18;
    if (!fits(weights, product(n, stride, 1, 1), 1)) return SHORT_BUFFER;
    if (unpack) {
        if (!fits(out, product(n, k, 1, 1), 2)) return SHORT_BUFFER;
    } else if (!fits(args[1].buf, product(m, k, 1, 1), 4) ||
               !fits(out, product(m, n, 1, 1), 4)) return SHORT_BUFFER;

    for (uint32_t j = 0; j < n; ++j) {
        const uint8_t *row = (const uint8_t *)weights.ptr + j * stride;
        if (unpack) {
            Half *dst = (Half *)out.ptr + j * k;
            for (uint32_t i = 0; i < k; ++i) dst[i] = floatHalf(q4Value(row, i));
        } else {
            for (uint32_t r = 0; r < m; ++r) {
                const float *a = (const float *)args[1].buf.ptr + r * k;
                float sum = 0;
                for (uint32_t i = 0; i < k; ++i) sum += a[i] * q4Value(row, i);
                ((float *)out.ptr)[r * n + j] = sum;
            }
        }
    }
    return 0;
}

int w8a8Buffers(Buffer a, Buffer weights, Buffer scale, Buffer offset, Buffer out, const uint32_t p[4]) {
    const uint32_t m = p[0], n = p[1], k = p[2], flags = p[3];
    const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;
    bool u8 = flags & OPD_NPU_W8A8_A_IS_U8, transposed = flags & X1E_NPU_GEMM_FLAG_TRANSB;
    const uint32_t valid = X1E_NPU_GEMM_FLAG_TRANSB | X1E_NPU_GEMM_FLAG_HAS_BIAS |
                           OPD_NPU_W8A8_A_IS_U8 | X1E_NPU_FLAG_ACT_MASK;
    if (flags & X1E_NPU_GEMM_FLAG_FORCE_HMX) return OPD_NPU_HMX_UNAVAILABLE;
    if ((flags & ~valid) || act > X1E_NPU_ACT_RELU6) return OPD_NPU_UNSUPPORTED;
    if ((flags & X1E_NPU_GEMM_FLAG_HAS_BIAS) && !offset.ptr) return BAD_ARGS;
    // Keep the worst-case 255 * -128 * K product inside int32.
    if (!k || k > 65536) return BAD_SHAPE;
    if (!fits(a, product(m, k, 1, 1), u8 ? 1 : 2) ||
        !fits(weights, product(k, n, 1, 1), 1) ||
        !fits(out, product(m, n, 1, 1), 2) ||
        (scale.ptr && !fits(scale, n, 4)) ||
        (offset.ptr && !fits(offset, n, 2))) return SHORT_BUFFER;
    const uint8_t *a8 = a.ptr;
    const Half *a16 = a.ptr;
    const int8_t *b = weights.ptr;
    const float *scales = scale.ptr;
    const Half *bias = offset.ptr;
    Half *dst = out.ptr;
    for (uint32_t r = 0; r < m; ++r) {
        if (graphExpired()) return OPD_NPU_GRAPH_BUDGET;
        float rowScale = 1.0f, inv = 0;
        if (!u8) {
            float max = 0;
            for (uint32_t i = 0; i < k; ++i) {
                Half h = a16[r * k + i] & 0x7fffu;
                if (h >= 0x7c00u) return BAD_ARGS;
                float v = halfFloat(h);
                if (v > max) max = v;
            }
            rowScale = max / 127.0f;
            if (max) inv = 127.0f / max;
        }
        for (uint32_t j = 0; j < n; ++j) {
            // Bound even a one-row graph. K is at most 65536.
            if (j && !(j & 7u) && graphExpired()) return OPD_NPU_GRAPH_BUDGET;
            int32_t sum = 0;
            for (uint32_t i = 0; i < k; ++i) {
                int32_t q = u8 ? a8[r * k + i] :
                    (int32_t)(halfFloat(a16[r * k + i]) * inv + 128.5f) - 128;
                sum += q * b[transposed ? j * k + i : i * n + j];
            }
            float y = (float)sum * rowScale * (scales ? scales[j] : 1.0f);
            if (bias) y += halfFloat(bias[j]);
            dst[r * n + j] = floatHalf(activate(y, act));
        }
    }
    return 0;
}

int quantized(uint32_t method, Arg *args, uint32_t nin) {
    if (!nin || args[0].buf.bytes < 16) return BAD_ARGS;
    for (uint32_t i = 0; i < nin; ++i)
        if (overlaps(args[i].buf, args[nin].buf)) return BAD_ARGS;
    switch (method) {
    case X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8:
        if (nin < 3 || nin > 5) return BAD_ARGS;
        return w8a8Buffers(args[1].buf, args[2].buf, nin >= 4 ? args[3].buf : (Buffer){0},
                           nin >= 5 ? args[4].buf : (Buffer){0}, args[nin].buf, args[0].buf.ptr);
    case X1E_NPU_SKEL_METHOD_GEMM_Q4_0: return q4(args, nin, false);
    case X1E_NPU_SKEL_METHOD_PACK_Q4_F16: return q4(args, nin, true);
    default: return OPD_NPU_UNSUPPORTED;
    }
}
