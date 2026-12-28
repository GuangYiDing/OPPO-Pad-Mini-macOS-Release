// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "opd_npu_ops.h"
#include <stddef.h>
#include <stdbool.h>

typedef struct { void *ptr; uint32_t bytes; } Buffer;
typedef union { Buffer buf; uint64_t handle; } Arg;
typedef uint16_t Half;
typedef struct {
    uint32_t batch, ci, hi, wi, co, kh, kw, sh, sw, ph, pw, ho, wo, groups, act;
    bool nhwc;
    uint32_t inputTilePitch; // zero for direct calls and external inputs without a producer
} Conv;

typedef struct {
    void *base;
    uint32_t bytes;
    uint32_t id;
    bool locked;
} Scratch;

enum { BAD_ARGS = -1, BAD_SHAPE = -2, SHORT_BUFFER = -3, BUSY = -8 };
enum { MAX_GRAPH_TENSORS = 2048, MAX_GRAPH_OPS = 2048, MAX_ARGS = 16 };

static inline uint32_t one(uint32_t x) { return x ? x : 1; }
static inline uint32_t minimum(uint32_t a, uint32_t b) { return a < b ? a : b; }

// Check after each multiplication. No intermediate product can exceed 64 bits.
static inline uint32_t product(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint64_t n = (uint64_t)a * b;
    if (n > UINT32_MAX) return 0;
    n *= c;
    if (n > UINT32_MAX) return 0;
    n *= d;
    return n > UINT32_MAX ? 0 : (uint32_t)n;
}
static inline bool fits(Buffer b, uint32_t n, unsigned width) {
    return b.ptr && n && n <= b.bytes / width && !((uintptr_t)b.ptr & (width - 1u));
}

static inline bool overlaps(Buffer a, Buffer b) {
    uintptr_t x = (uintptr_t)a.ptr, y = (uintptr_t)b.ptr;
    if (!a.bytes || !b.bytes) return false;
    return x < y ? y - x < a.bytes : x - y < b.bytes;
}

static inline float activate(float x, uint32_t act) {
    if (act && x < 0.0f) return 0.0f;
    if (act == X1E_NPU_ACT_RELU6 && x > 6.0f) return 6.0f;
    return x;
}

static inline uint32_t tileIndex(uint32_t r, uint32_t c) {
    return (r / 2) * 64 + c * 2 + (r & 1u);
}

static inline bool outputSize(uint32_t in, uint32_t kernel, uint32_t pad,
                              uint32_t step, uint32_t out) {
    uint64_t extent = in + 2ull * pad;
    return kernel && step && out && extent <= INT32_MAX && extent >= kernel &&
           (uint32_t)(extent - kernel) / step + 1 == out;
}
static inline bool covers(uint32_t in, uint32_t kernel, uint32_t pad, uint32_t step, uint32_t out) {
    // Asymmetric trailing padding is encoded by the explicit output extent.
    return in && kernel && step && out && pad < kernel && (uint64_t)in + pad <= INT32_MAX &&
           (uint64_t)(out - 1) * step < (uint64_t)in + pad &&
           (uint64_t)(out - 1) * step + kernel <= UINT32_MAX;
}
static inline bool convShape(const Conv *c) {
    return c->batch && c->co && c->ci && c->groups &&
           c->ci % c->groups == 0 && c->co % c->groups == 0 &&
           c->act <= X1E_NPU_ACT_EXP &&
           outputSize(c->hi, c->kh, c->ph, c->sh, c->ho) &&
           outputSize(c->wi, c->kw, c->pw, c->sw, c->wo);
}

static inline uint32_t imageIndex(bool nhwc, uint32_t n, uint32_t channel, uint32_t y,
                                  uint32_t x, uint32_t channels, uint32_t h, uint32_t w) {
    return nhwc ? ((n * h + y) * w + x) * channels + channel
                : ((n * channels + channel) * h + y) * w + x;
}

static inline float bitsFloat(uint32_t u) {
    float f;
    __builtin_memcpy(&f, &u, 4);
    return f;
}

static inline float halfFloat(Half h) {
    uint32_t sign = (h & 0x8000u) << 16, mag = h & 0x7fffu;
    if (mag < 0x400u) return (float)mag * (sign ? -0x1p-24f : 0x1p-24f);
    uint32_t add = mag >= 0x7c00u ? 0x70000000u : 0x38000000u;
    return bitsFloat(sign | (add + (mag << 13)));
}

// IEEE binary16, round to nearest, ties to even.
static inline Half floatHalf(float x) {
    uint32_t u;
    __builtin_memcpy(&u, &x, 4);
    const uint32_t sign = (u >> 16) & 0x8000u, mag = u & 0x7fffffffu;
    if (mag >= 0x7f800000u) return sign | (mag == 0x7f800000u ? 0x7c00u : 0x7e00u);
    if (mag >= 0x477ff000u) return sign | 0x7c00u;
    if (mag < 0x33000000u) return sign;
    if (mag < 0x38800000u) {
        const uint32_t shift = 126 - (mag >> 23);
        const uint32_t significand = (mag & 0x7fffffu) | 0x800000u;
        return sign | ((significand + (1u << (shift - 1)) - 1u + ((significand >> shift) & 1u)) >> shift);
    }
    return sign | ((mag - 0x38000000u + 0xfffu + ((mag >> 13) & 1u)) >> 13);
}

float unary(float x, uint32_t act);
float exp32(float x);
int opd_npu_skel_handle_invoke(uint64_t handle, uint32_t sc, Arg *args)
    __attribute__((visibility("default")));
void flushOutput(void *ptr, uint32_t bytes);
uint64_t readCycles(void);
#ifdef __hexagon__
uint64_t HAP_perf_get_time_us(void) __attribute__((visibility("default")));
#else
uint64_t HAP_perf_get_time_us(void);
#endif
int scratchAcquire(Scratch *s, uint32_t bytes, bool hmx);
void scratchRelease(Scratch *s);
int rawRate(unsigned kind, unsigned threads, Buffer ddr, OpdNpuRate *rate);
void hvxAdd(const void *left, const void *right, void *out, uint32_t bytes);
int elementwise(const Half *left, const Half *right, Half *out, uint32_t n,
                uint32_t operation, uint32_t act, bool scalarLeft, bool scalarRight);
int matmul(uint32_t m, uint32_t n, uint32_t k, uint32_t flags, Buffer a,
           Buffer b, Buffer bias, Buffer out, uint32_t *backend);
int convolution(const Conv *c, uint32_t flags, Buffer in, Buffer weights, Buffer bias,
                Buffer out, uint32_t *backend);
int graphMatrix(uint32_t m, uint32_t n, uint32_t k, uint32_t flags, Buffer a,
                Buffer b, Buffer bias, bool biasRows, Buffer out, uint32_t bWidth,
                uint32_t bPitch, uint32_t *backend);
extern Scratch workspace;
extern uint32_t graphMode;
int prepack(uint32_t n, uint32_t k, uint32_t transposed, Buffer in, Buffer out);
int w8a8Buffers(Buffer a, Buffer weights, Buffer scale, Buffer offset, Buffer out, const uint32_t p[4]);
int quantized(uint32_t method, Arg *args, uint32_t nin);
// Only the serialized dispatcher changes the deadline, outside pool jobs.
extern uint64_t graphDeadline;
static inline bool graphExpired(void) {
    return graphDeadline && HAP_perf_get_time_us() >= graphDeadline;
}
int executeGraph(Arg *args, uint32_t nin, uint32_t nout, bool job, uint64_t deadline, uint32_t *backend);
int profileControl(Arg *args, uint32_t nout);
