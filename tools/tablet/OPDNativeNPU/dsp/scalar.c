// SPDX-License-Identifier: BSD-2-Clause-Patent
// Scalar DSP graph operators. Wire parameters and range reduction adapted
// from sqlsec/Snapdragon-Hackintosh eaa3489 (npu_graph.h, npu_hmx_ops.h).
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "plan.h"
#include "matrix.h"
#include "image_ops.h"

// No dependency on a system libm in the unsigned shell. Reduce to
// [-ln(2)/2,ln(2)/2], then restore the power of two in binary32.
float exp32(float x) {
    if (x != x) return x;
    if (x > 88) return bitsFloat(0x7f800000u);
    if (x < -87) return 0;
    int k = (int)(x * 1.44269504089f + (x >= 0 ? 0.5f : -0.5f));
    float r = (x - k * 0.693359375f) + k * 0.00021219444f;
    float y = 1 + r * (1 + r * (0.5f + r * (1/6.f + r * (1/24.f + r * (1/120.f + r/720.f)))));
    return y * bitsFloat((uint32_t)(k + 127) << 23);
}

static float sqrt32(float x) {
    if (x < 0) return bitsFloat(0x7fc00000u);
    if (!x || x == bitsFloat(0x7f800000u)) return x;
    uint32_t u;
    __builtin_memcpy(&u, &x, 4);
    float y = bitsFloat(0x1fbd1df5u + (u >> 1));
    for (int i = 0; i < 3; ++i) y = 0.5f * (y + x / y);
    return y;
}

float unary(float v, uint32_t act) {
    switch (act) {
    case X1E_NPU_ACT_SILU: return v / (1 + exp32(-v));
    case X1E_NPU_ACT_GELU: return v / (1 + exp32(-1.59576912f * (v + 0.044715f * v * v * v)));
    case X1E_NPU_ACT_SIGMOID: return 1 / (1 + exp32(-v));
    case X1E_NPU_ACT_HARDSWISH: return v * activate(v + 3, X1E_NPU_ACT_RELU6) / 6;
    case X1E_NPU_ACT_TANH: return 2 / (1 + exp32(-2 * v)) - 1;
    case X1E_NPU_ACT_NEG: return -v;
    case X1E_NPU_ACT_ABS: return __builtin_fabsf(v);
    case X1E_NPU_ACT_SQRT: return sqrt32(v);
    case X1E_NPU_ACT_RSQRT: return 1 / sqrt32(v);
    case X1E_NPU_ACT_EXP: return exp32(v);
    default: return activate(v, act);
    }
}

static int normalization(const Op *op, const View *const src[4], const View *dst) {
    uint32_t kind = op->p[0];
    if (kind > X1E_NPU_NORM_RMS || op->n_inputs > 3 || src[0]->count != dst->count) return BAD_SHAPE;
    const Half *x = src[0]->buf.ptr, *gamma = src[1] ? src[1]->buf.ptr : NULL;
    const Half *beta = src[2] ? src[2]->buf.ptr : NULL;
    Half *out = dst->buf.ptr;
    uint32_t d = op->p[2] ? op->p[2] : dst->dims[3];
    if (kind == X1E_NPU_NORM_BATCH) d = one(op->p[3]);
    if (dst->count % d || (gamma && src[1]->count != d) || (beta && src[2]->count != d)) return BAD_SHAPE;
    if (kind == X1E_NPU_NORM_BATCH) {
        uint32_t hw = one(op->p[4]);
        if (!gamma || product(one(op->p[2]), d, hw, 1) != dst->count) return BAD_SHAPE;
        for (uint32_t i = 0; i < dst->count; ++i) {
            uint32_t c = (op->flags & X1E_NPU_FLAG_NHWC) ? i % d : i / hw % d;
            float v = halfFloat(x[i]) * halfFloat(gamma[c]) + (beta ? halfFloat(beta[c]) : 0);
            out[i] = floatHalf(unary(v, op->act));
        }
        return 0;
    }
    float eps = bitsFloat(op->p[1]);
    if (!(eps > 0)) eps = 1e-5f;
    for (uint32_t base = 0; base < dst->count; base += d) {
        float mean = 0, var = 0;
        if (kind == X1E_NPU_NORM_LAYER) {
            for (uint32_t i = 0; i < d; ++i) mean += halfFloat(x[base + i]);
            mean /= d;
        }
        for (uint32_t i = 0; i < d; ++i) {
            float v = halfFloat(x[base + i]) - mean;
            var += v * v;
        }
        float inv = 1 / sqrt32(var / d + eps);
        for (uint32_t i = 0; i < d; ++i) {
            float v = (halfFloat(x[base + i]) - mean) * inv;
            if (gamma) v *= halfFloat(gamma[i]);
            if (beta) v += halfFloat(beta[i]);
            out[base + i] = floatHalf(unary(v, op->act));
        }
    }
    return 0;
}

// The stabilized log-sum-exp has sum >= 1, so no subnormal handling is needed.
static float logPositive(float x) {
    uint32_t u;
    __builtin_memcpy(&u,&x,4);
    float m = bitsFloat((u & 0x7fffff) | 0x3f800000);
    float z = (m-1)/(m+1), z2 = z*z;
    return ((int)(u>>23)-127)*0.69314718056f +
           2*z*(1+z2*(1/3.f+z2*(1/5.f+z2*(1/7.f+z2*(1/9.f+z2/11.f)))));
}

static int reduction(const Op *op, const View *src, const View *dst, uint32_t *backend) {
    (void)backend;
    bool softmax = op->opcode == X1E_NPU_GOP_SOFTMAX;
    uint32_t kind = op->p[0], dim = softmax ? (kind ? kind : src->count) : one(op->p[2]);
    uint32_t inner = one(op->p[softmax ? 2 : 3]);
    uint32_t outer = softmax && !op->p[1] ? src->count / dim / inner : one(op->p[1]);
    if (product(outer, dim, inner, 1) != src->count ||
        dst->count != (softmax ? src->count : outer * inner)) return BAD_SHAPE;
    if (!softmax && kind > X1E_NPU_RED_MEAN)
        return OPD_NPU_UNSUPPORTED;
    const Half *x = src->buf.ptr;
    Half *out = dst->buf.ptr;
#ifdef __hexagon__
    if (softmax) { *backend = OPD_NPU_BACKEND_HVX; hvxSoftmax(x,out,outer,dim,inner); return 0; }
#endif
    for (uint32_t o = 0; o < outer; ++o)
    for (uint32_t i = 0; i < inner; ++i) {
        uint32_t base = o * dim * inner + i, best = 0;
        float mx = halfFloat(x[base]), sum = 0;
        for (uint32_t j = 0; j < dim; ++j) {
            float v = halfFloat(x[base + j * inner]);
            if (v > mx) { best = j; mx = v; }
            if (!softmax) sum += v;
        }
        uint32_t index = o * inner + i;
        if (softmax) {
            for (uint32_t j = 0; j < dim; ++j) sum += exp32(halfFloat(x[base + j * inner]) - mx);
            for (uint32_t j = 0; j < dim; ++j) {
                uint32_t k = base + j * inner;
                out[k] = floatHalf(exp32(halfFloat(x[k]) - mx) / sum);
            }
        } else if (kind == X1E_NPU_RED_LOGSUMEXP) {
            sum = 0;
            for (uint32_t j = 0; j < dim; ++j) sum += exp32(halfFloat(x[base+j*inner])-mx);
            out[index] = floatHalf(mx + logPositive(sum));
        } else if (kind == X1E_NPU_RED_ARGMAX) {
            if (dst->type == X1E_NPU_DTYPE_INT32) ((int32_t *)dst->buf.ptr)[index] = (int32_t)best;
            else out[index] = floatHalf((float)best);
        } else {
            out[index] = floatHalf(kind == X1E_NPU_RED_MAX ? mx : kind == X1E_NPU_RED_MEAN ? sum / dim : sum);
        }
    }
    return 0;
}

static int pool(const Op *op, const View *src, const View *dst, uint32_t *backend) {
    (void)backend;
    bool nhwc = op->flags & X1E_NPU_FLAG_NHWC;
    const uint32_t kind = op->p[0], batch = one(op->p[1]), channels = op->p[2];
    const uint32_t h = op->p[3], w = op->p[4], oh = dst->dims[nhwc ? 1 : 2], ow = dst->dims[nhwc ? 2 : 3];
    uint32_t kh = op->p[5], kw = op->p[6], sy = one(op->p[7]), sx = one(op->p[8]);
    uint32_t py = op->p[9], px = op->p[10];
    if (kind == X1E_NPU_POOL_GLOBAL_AVG) { kh = h; kw = w; py = px = 0; }
    if (kind > X1E_NPU_POOL_GLOBAL_AVG || !covers(h, kh, py, sy, oh) ||
        !covers(w, kw, px, sx, ow) || (kind == X1E_NPU_POOL_GLOBAL_AVG && (oh != 1 || ow != 1)) ||
        src->count != product(batch, channels, h, w) ||
        dst->count != product(batch, channels, oh, ow)) return BAD_SHAPE;
#ifdef __hexagon__
    *backend = OPD_NPU_BACKEND_HVX;
    hvxPool(op,src,dst);
    return 0;
#endif
    const Half *in = src->buf.ptr;
    Half *out = dst->buf.ptr;
    for (uint32_t b = 0; b < batch; ++b)
    for (uint32_t c = 0; c < channels; ++c)
    for (uint32_t y = 0; y < oh; ++y)
    for (uint32_t x = 0; x < ow; ++x) {
        uint32_t count = 0;
        float value = 0;
        uint32_t y0 = y*sy > py ? y*sy-py : 0, x0 = x*sx > px ? x*sx-px : 0;
        uint32_t y1 = minimum(h,y*sy+kh-py), x1 = minimum(w,x*sx+kw-px);
        for (uint32_t iy = y0; iy < y1; ++iy)
        for (uint32_t ix = x0; ix < x1; ++ix) {
            float v = halfFloat(in[imageIndex(nhwc, b, c, iy, ix, channels, h, w)]);
            if (kind == X1E_NPU_POOL_MAX) {
                if (!count || v > value) value = v;
            } else value += v;
            ++count;
        }
        if (kind != X1E_NPU_POOL_MAX) value /= count;
        out[imageIndex(nhwc, b, c, y, x, channels, oh, ow)] = floatHalf(unary(value, op->act));
    }
    return 0;
}

static int resize(const Op *op, const View *src, const View *dst, uint32_t *backend) {
    (void)backend;
    uint32_t batch = one(op->p[1]), channels = op->p[2], h = op->p[3], w = op->p[4];
    uint32_t oh = op->p[5], ow = op->p[6];
    if (op->p[0] > 1 || op->p[7] > 1 || src->count != product(batch, channels, h, w) ||
        dst->count != product(batch, channels, oh, ow)) return BAD_SHAPE;
#ifdef __hexagon__
    if (!op->p[0] || (!op->flags && !op->p[7] && ow == 2*w)) {
        *backend = OPD_NPU_BACKEND_HVX;
        hvxResize(op,src,dst);
        return 0;
    }
#endif
    bool nhwc = op->flags & X1E_NPU_FLAG_NHWC, nearest = op->p[0] == 1;
    const Half *in = src->buf.ptr;
    Half *out = dst->buf.ptr;
    for (uint32_t y = 0; y < oh; ++y)
    for (uint32_t x = 0; x < ow; ++x) {
        Coord iy = coord(y, h, oh, op->p[7], nearest), ix = coord(x, w, ow, op->p[7], nearest);
        for (uint32_t b = 0; b < batch; ++b)
        for (uint32_t c = 0; c < channels; ++c) {
            uint32_t dest = imageIndex(nhwc, b, c, y, x, channels, oh, ow);
            uint32_t src0 = imageIndex(nhwc, b, c, iy.lo, ix.lo, channels, h, w);
            if (nearest) { out[dest] = in[src0]; continue; }
            uint32_t src1 = imageIndex(nhwc, b, c, iy.hi, ix.lo, channels, h, w);
            uint32_t dx = (ix.hi - ix.lo) * (nhwc ? channels : 1);
            float top = halfFloat(in[src0]) * (1 - ix.fraction) + halfFloat(in[src0+dx]) * ix.fraction;
            float bot = halfFloat(in[src1]) * (1 - ix.fraction) + halfFloat(in[src1+dx]) * ix.fraction;
            out[dest] = floatHalf(top * (1 - iy.fraction) + bot * iy.fraction);
        }
    }
    return 0;
}

// All index transforms below use four checked logical dimensions. The
// decoder already verified the product and the complete backing range.
static int transform(const Op *op, const View *src, const View *dst, uint32_t *backend) {
    (void)backend;
    const bool transpose = op->opcode == X1E_NPU_GOP_TRANSPOSE;
    const bool pad = op->opcode == X1E_NPU_GOP_PAD;
    const bool slice = op->opcode == X1E_NPU_GOP_SLICE;
    // Transpose can fold a reshape, notably the two depth-to-space passes.
    // Its logical shape lives in p[0..3], not necessarily the tensor record.
    View input = *src, output = *dst;
    if (transpose) {
        for (unsigned i = 0; i < 4; ++i) input.dims[i] = one(op->p[i]);
        if (product(input.dims[0],input.dims[1],input.dims[2],input.dims[3]) != src->count ||
            dst->count != src->count) return BAD_SHAPE;
        for (unsigned i = 0; i < 4; ++i) {
            if (op->p[4+i] >= 4) return BAD_SHAPE;
            output.dims[i] = input.dims[op->p[4+i]];
        }
        src = &input;
        dst = &output;
    }
    uint32_t axes = 0;
    if (pad && op->p[0] > X1E_NPU_PAD_REPLICATE) return OPD_NPU_UNSUPPORTED;
    for (uint32_t i = 0; i < 4; ++i) {
        if (src->dims[i] != one(op->p[(pad ? 2 : 0) + i])) return BAD_SHAPE;
        uint32_t axis = transpose ? op->p[4+i] : i;
        if (axis >= 4 || (axes & (1u << axis))) return BAD_SHAPE;
        axes |= 1u << axis;
        uint32_t in = src->dims[axis], out = dst->dims[i];
        if (transpose) {
            if (in != out) return BAD_SHAPE;
        } else if (slice) {
            if (op->p[4+i] + (uint64_t)(out - 1) * one(op->p[8+i]) >= in) return BAD_SHAPE;
        } else if (pad) {
            uint32_t before = op->p[6+i];
            if (out < in || before > out - in ||
                (op->p[0] == X1E_NPU_PAD_REFLECT && (before >= in || out - in - before >= in)))
                return BAD_SHAPE;
        } else if (out % in) return BAD_SHAPE;
    }
#ifdef __hexagon__
    if (pad || slice || transpose) {
        // Short contiguous copies and generic strided gathers have no
        // vector shuffle or full-vector copy to attribute to HVX.
        bool vector = transpose || pad || (slice && one(op->p[11]) <= 2 && dst->dims[3] >= 64);
        if (vector) {
            *backend = OPD_NPU_BACKEND_HVX;
            hvxTransform(op,src,dst);
            return 0;
        }
    }
#endif
    const Half *in = src->buf.ptr;
    Half *out = dst->buf.ptr;
    for (uint32_t i = 0; i < dst->count; ++i) {
        uint32_t loc[4], rem = i;
        bool fill = false;
        for (int j = 3; j >= 0; --j) {
            uint32_t v = rem % dst->dims[j], dim = src->dims[j];
            rem /= dst->dims[j];
            if (transpose) loc[op->p[4+j]] = v;
            else if (slice) loc[j] = op->p[4+j] + v * one(op->p[8+j]);
            else if (pad) {
                uint32_t before = op->p[6+j];
                if (v >= before && v - before < dim) loc[j] = v - before;
                else if (op->p[0] == X1E_NPU_PAD_CONST) { fill = true; break; }
                else if (op->p[0] == X1E_NPU_PAD_REPLICATE) loc[j] = v < before ? 0 : dim - 1;
                else loc[j] = v < before ? before - v : 2 * (dim - 1) - (v - before);
            } else loc[j] = v % dim;
        }
        if (fill) { out[i] = floatHalf(bitsFloat(op->p[1])); continue; }
        uint32_t index = 0;
        for (int j = 0; j < 4; ++j) index = index * src->dims[j] + loc[j];
        out[i] = in[index];
    }
    return 0;
}

// A short copy uses the scalar tail only. Report what actually ran, not
// the existence of a vector implementation for the opcode.
static void copySpan(uint32_t *backend, void *out, const void *in, uint32_t bytes) {
#ifdef __hexagon__
    if (bytes >= 128) *backend = OPD_NPU_BACKEND_HVX;
#else
    (void)backend;
#endif
    hvxCopySpan(out,in,bytes);
}

static int concat(const Op *op, const View *const src[4], const View *dst, uint32_t *backend) {
    (void)backend;
    uint32_t outer = one(op->p[1]), inner = one(op->p[2]), total = 0;
    for (uint32_t i = 0; i < op->n_inputs; ++i) {
        uint32_t size = src[i]->count;
        if (size > dst->count - total || size % outer || size / outer % inner) return BAD_SHAPE;
        total += size;
    }
    if (total != dst->count) return BAD_SHAPE;
#ifdef __hexagon__
    if (outer >= 16 && total / outer <= 64) {
        *backend = OPD_NPU_BACKEND_HVX;
        hvxConcat(src, dst, op->n_inputs, outer);
        return 0;
    }
#endif
    Half *p = dst->buf.ptr;
    for (uint32_t i = 0; i < outer; ++i) {
        for (uint32_t k = 0; k < op->n_inputs; ++k) {
            uint32_t span = src[k]->count / outer;
            copySpan(backend,p, (const Half *)src[k]->buf.ptr + i * span, 2 * span);
            p += span;
        }
    }
    return 0;
}

static int gather(const Op *op, const View *const src[4], const View *dst, uint32_t *backend) {
    uint32_t outer = one(op->p[0]), axis = one(op->p[1]), inner = one(op->p[2]);
    uint32_t count = one(op->p[3]), batch = one(op->p[4]);
    if (src[0]->count != product(batch, outer, axis, inner) ||
        src[1]->count != product(batch, count, 1, 1) ||
        dst->count != product(batch, outer, count, inner)) return BAD_SHAPE;
    // An external index can change while the DSP is running. Load each
    // once, then use only its checked snapshot for all outer slices.
    const volatile int32_t *indices = src[1]->buf.ptr;
    const Half *in = src[0]->buf.ptr;
    Half *out = dst->buf.ptr;
    for (uint32_t b = 0; b < batch; ++b)
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t raw = indices[b * count + i];
        const uint32_t index = raw < 0 ? axis + (uint32_t)raw : (uint32_t)raw;
        if (index >= axis) return BAD_ARGS;
        for (uint32_t o = 0; o < outer; ++o) {
            const uint32_t row = b * outer + o;
            copySpan(backend, out + (row * count + i) * inner,
                     in + (row * axis + index) * inner, 2 * inner);
        }
    }
    return 0;
}

static int compare(const Op *op, const View *const src[4], const View *dst) {
    uint32_t mode = op->p[0];
    if (mode > X1E_NPU_CMP_SELECT || op->n_inputs != (mode == X1E_NPU_CMP_SELECT ? 3 : 2))
        return BAD_ARGS;
    uint32_t strides[3][4];
    for (uint32_t i = 0; i < op->n_inputs; ++i) {
        uint32_t stride = 1;
        for (int d = 3; d >= 0; --d) {
            if (src[i]->dims[d] != 1 && src[i]->dims[d] != dst->dims[d]) return BAD_SHAPE;
            strides[i][d] = src[i]->dims[d] == 1 ? 0 : stride;
            stride *= src[i]->dims[d];
        }
    }
    Half *out = dst->buf.ptr;
    for (uint32_t i = 0; i < dst->count; ++i) {
        float v[3];
        for (uint32_t j = 0; j < op->n_inputs; ++j) {
            uint32_t at = 0, rem = i;
            for (int d = 3; d >= 0; --d) {
                at += (rem % dst->dims[d])*strides[j][d];
                rem /= dst->dims[d];
            }
            v[j] = halfFloat(((const Half *)src[j]->buf.ptr)[at]);
        }
        float y;
        switch (mode) {
        case X1E_NPU_CMP_GE: y = v[0] >= v[1]; break;
        case X1E_NPU_CMP_GT: y = v[0] > v[1]; break;
        case X1E_NPU_CMP_LT: y = v[0] < v[1]; break;
        case X1E_NPU_CMP_EQ: y = v[0] == v[1]; break;
        default: y = v[0] ? v[1] : v[2]; break;
        }
        out[i] = floatHalf(y);
    }
    return 0;
}

static int bgra(const Op *op, const View *src, const View *dst) {
    uint32_t h = op->p[0], w = op->p[1], row = op->p[2];
    if (src->type != X1E_NPU_DTYPE_UINT8 || dst->count != product(h, w, 4, 1)) return BAD_SHAPE;
    if (!row) {
        uint32_t padded = (4 * w + 63) & ~63u;
        row = padded <= src->buf.bytes / h ? padded : 4 * w;
    }
    if (row < 4 * w || (uint64_t)(h - 1) * row + 4 * w > src->buf.bytes) return SHORT_BUFFER;
    const uint8_t *in = src->buf.ptr;
    Half *out = dst->buf.ptr;
    for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x)
    for (uint32_t c = 0; c < 4; ++c)
        out[(c * h + y) * w + x] = floatHalf((float)in[y * row + x * 4 + c]);
    return 0;
}

static int graphW8(const Op *op, const View *const src[4], const View *dst) {
    if (op->n_inputs < 2 || src[0]->type != ((op->flags & OPD_NPU_W8A8_A_IS_U8) ?
            X1E_NPU_DTYPE_UINT8 : X1E_NPU_DTYPE_FP16) || src[1]->type != X1E_NPU_DTYPE_INT8 ||
        (src[2] && src[2]->type != X1E_NPU_DTYPE_FP16) ||
        (src[3] && src[3]->type != X1E_NPU_DTYPE_FP32)) return BAD_ARGS;
    uint32_t m = op->p[0], n = op->p[1], k = op->p[2];
    if (src[0]->count != product(m, k, 1, 1) || src[1]->count != product(n, k, 1, 1) ||
        dst->count != product(m, n, 1, 1) || (src[2] && src[2]->count != n) ||
        (src[3] && src[3]->count != n)) return BAD_SHAPE;
    uint32_t p[] = {m, n, k, op->flags | X1E_NPU_FLAG_WITH_ACT(op->act)};
    // Graph inputs are A,B,[bias],[scales]; method 8 uses A,B,[scales],[bias].
    return w8a8Buffers(src[0]->buf, src[1]->buf, src[3] ? src[3]->buf : (Buffer){0},
                       src[2] ? src[2]->buf : (Buffer){0}, dst->buf, p);
}

static int copyTensor(const Op *op, const View *a, const View *dst, uint32_t *backend) {
    (void)backend;
    if (op->n_inputs != 1 || op->act || a->count != dst->count) return BAD_SHAPE;
    if (op->flags) {
        bool pack = op->flags == X1E_NPU_CPY_FLAG_BPR64_PACK;
        uint32_t rows = op->p[0], bytes = op->p[1], pitch = op->p[2];
        if ((!pack && op->flags != X1E_NPU_CPY_FLAG_BPR64_UNPACK) || a->type || dst->type ||
            !rows || (uint64_t)rows*bytes != 2*a->count || pitch < bytes || pitch%64)
            return BAD_SHAPE;
        if ((uint64_t)rows*pitch > (pack ? dst : a)->buf.bytes) pitch = bytes;
        for (uint32_t i = 0; i < rows; ++i) {
            uint8_t *to = (uint8_t *)dst->buf.ptr + i*(pack ? pitch : bytes);
            const uint8_t *from = (const uint8_t *)a->buf.ptr + i*(pack ? bytes : pitch);
            copySpan(backend,to,from,bytes);
            if (pack) __builtin_memset(to+bytes,0,pitch-bytes);
        }
    } else if (a->type == dst->type) {
        if (a->type == X1E_NPU_DTYPE_HMX_F16_PREPACK || a->type == X1E_NPU_DTYPE_HMX_TILE_NC) {
            if (a->buf.bytes != dst->buf.bytes) return BAD_SHAPE;
            copySpan(backend,dst->buf.ptr,a->buf.ptr,a->buf.bytes);
        } else {
            unsigned width = a->type == X1E_NPU_DTYPE_FP16 ? 2 :
                a->type == X1E_NPU_DTYPE_FP32 || a->type == X1E_NPU_DTYPE_INT32 ? 4 : 1;
            copySpan(backend,dst->buf.ptr,a->buf.ptr,width*a->count);
        }
#ifdef __hexagon__
    } else if ((!a->type && dst->type == X1E_NPU_DTYPE_FP32) ||
               (a->type == X1E_NPU_DTYPE_FP32 && !dst->type)) {
        *backend = OPD_NPU_BACKEND_HVX;
        hvxConvert(a,dst);
#else
    } else if (!a->type && dst->type == X1E_NPU_DTYPE_FP32) {
        for (uint32_t i = 0; i < a->count; ++i)
            ((float *)dst->buf.ptr)[i] = halfFloat(((const Half *)a->buf.ptr)[i]);
    } else if (a->type == X1E_NPU_DTYPE_FP32 && !dst->type) {
        for (uint32_t i = 0; i < a->count; ++i)
            ((Half *)dst->buf.ptr)[i] = floatHalf(((const float *)a->buf.ptr)[i]);
#endif
    } else return OPD_NPU_UNSUPPORTED;
    return 0;
}

static int tileReduction(const Op *op, const View *a, const View *dst) {
    bool pool = op->opcode == X1E_NPU_GOP_POOL;
    bool mean = pool || op->p[0] == X1E_NPU_RED_MEAN;
    if (op->n_inputs != 1 || op->flags || dst->type ||
        (pool ? op->p[0] != X1E_NPU_POOL_GLOBAL_AVG :
         (op->opcode != X1E_NPU_GOP_REDUCE || one(op->p[3]) != 1 ||
          (!mean && op->p[0] != X1E_NPU_RED_SUM)))) return OPD_NPU_UNSUPPORTED;
    unsigned n = a->dims[0], c = a->dims[1], h = a->dims[2], w = a->dims[3];
    if (dst->count != n*c || (pool ? (one(op->p[1]) != n || op->p[2] != c ||
                                      op->p[3] != h || op->p[4] != w) :
                             (op->p[1] != n*c || op->p[2] != h*w))) return BAD_SHAPE;
    unsigned pitch = ncPitch(a->buf, n, c, h, w, a->tilePitch, false);
    if (!pitch) return BAD_SHAPE;
    const Half *x = a->buf.ptr;
    unsigned stride = a->buf.bytes / n / sizeof(Half);
    for (unsigned b = 0; b < n; ++b)
        for (unsigned i = 0; i < c; ++i) {
            float sum = 0;
            for (unsigned y = 0; y < h; ++y)
                for (unsigned j = 0; j < w; ++j)
                    sum += halfFloat(x[b * stride + ncIndex(i, y * pitch + j, c)]);
            ((Half *)dst->buf.ptr)[b*c+i] = floatHalf(unary(mean ? sum/(h*w) : sum, op->act));
        }
    return 0;
}

int auxiliaryOp(const Op *op, const View *const src[4], const View *dst, uint32_t *backend) {
    const View *a = src[0];
    *backend = OPD_NPU_BACKEND_SCALAR;
    if (op->opcode == X1E_NPU_GOP_RESHAPE_CPY) return copyTensor(op,a,dst,backend);
    bool argmax = op->opcode == X1E_NPU_GOP_REDUCE && op->p[0] == X1E_NPU_RED_ARGMAX;
    if (dst->type != X1E_NPU_DTYPE_FP16 && !(argmax && dst->type == X1E_NPU_DTYPE_INT32))
        return OPD_NPU_UNSUPPORTED;
    if (op->opcode == X1E_NPU_GOP_GEMM_W8A8) return graphW8(op, src, dst);
    bool image = op->opcode == X1E_NPU_GOP_NORM || op->opcode == X1E_NPU_GOP_POOL ||
                 op->opcode == X1E_NPU_GOP_RESIZE;
    if (op->flags & ~(image ? X1E_NPU_FLAG_NHWC : 0u)) return OPD_NPU_UNSUPPORTED;
    if (op->act && op->opcode != X1E_NPU_GOP_NORM && op->opcode != X1E_NPU_GOP_POOL &&
        op->opcode != X1E_NPU_GOP_UNARY_ACT && op->opcode != X1E_NPU_GOP_BINARY_EW)
        return OPD_NPU_UNSUPPORTED;
    if (a->type == X1E_NPU_DTYPE_HMX_TILE_NC) return tileReduction(op,a,dst);
    if (op->opcode == X1E_NPU_GOP_BGRA8_TO_NCHW_F16)
        return op->n_inputs == 1 ? bgra(op, a, dst) : BAD_ARGS;
    for (uint32_t i = 0; i < op->n_inputs; ++i) {
        uint16_t type = i == 1 && op->opcode == X1E_NPU_GOP_GATHER ?
            X1E_NPU_DTYPE_INT32 : X1E_NPU_DTYPE_FP16;
        if (src[i]->type != type) return OPD_NPU_UNSUPPORTED;
    }
    switch (op->opcode) {
    case X1E_NPU_GOP_NORM: return normalization(op, src, dst);
    case X1E_NPU_GOP_CONCAT: return concat(op, src, dst, backend);
    case X1E_NPU_GOP_GATHER: return op->n_inputs == 2 ? gather(op, src, dst, backend) : BAD_ARGS;
    case X1E_NPU_GOP_CMP_SELECT: return compare(op, src, dst);
    }
    if (op->n_inputs != 1) return OPD_NPU_UNSUPPORTED;
    switch (op->opcode) {
    case X1E_NPU_GOP_UNARY_ACT: {
        uint32_t act = op->act ? op->act : op->p[0];
        if (act > X1E_NPU_ACT_EXP || dst->count != a->count) return BAD_ARGS;
        const Half *in = a->buf.ptr;
        Half *out = dst->buf.ptr;
        for (uint32_t i = 0; i < a->count; ++i) out[i] = floatHalf(unary(halfFloat(in[i]), act));
        return 0;
    }
    case X1E_NPU_GOP_SOFTMAX:
    case X1E_NPU_GOP_REDUCE: return reduction(op, a, dst, backend);
    case X1E_NPU_GOP_POOL: return pool(op, a, dst, backend);
    case X1E_NPU_GOP_RESIZE: return resize(op, a, dst, backend);
    case X1E_NPU_GOP_TRANSPOSE:
    case X1E_NPU_GOP_SLICE:
    case X1E_NPU_GOP_TILE:
    case X1E_NPU_GOP_PAD: return transform(op, a, dst, backend);
    default: return OPD_NPU_UNSUPPORTED;
    }
}
