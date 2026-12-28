// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable execution for the arm64 simulator and CPU comparison tests.
#define _POSIX_C_SOURCE 200809L
#include "matrix.h"
#include <stdlib.h>
#include <time.h>

uint64_t readCycles(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) abort();
    return (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec;
}
uint64_t HAP_perf_get_time_us(void) {
    return readCycles() / 1000;
}
void flushOutput(void *ptr, uint32_t bytes) {
    (void)ptr;
    (void)bytes;
}
int scratchAcquire(Scratch *s, uint32_t bytes, bool hmx) {
    if (hmx) return OPD_NPU_HMX_UNAVAILABLE;
    if (!bytes || bytes > (8u << 20) || posix_memalign(&s->base, 2048, bytes))
        return OPD_NPU_VTCM_UNAVAILABLE;
    s->bytes = bytes;
    return 0;
}
void scratchRelease(Scratch *s) {
    free(s->base);
    *s = (Scratch){0};
}
void hvxAdd(const void *a, const void *b, void *dst, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i += 4) {
        uint32_t x, y;
        __builtin_memcpy(&x, (const uint8_t *)a + i, 4);
        __builtin_memcpy(&y, (const uint8_t *)b + i, 4);
        x += y;
        __builtin_memcpy((uint8_t *)dst + i, &x, 4);
    }
}
int elementwise(const Half *left, const Half *right, Half *out, uint32_t n, uint32_t operation,
                uint32_t act, bool scalarLeft, bool scalarRight) {
    for (uint32_t i = 0; i < n; ++i) {
        float x = halfFloat(left[scalarLeft ? 0 : i]);
        if (right) {
            float y = halfFloat(right[scalarRight ? 0 : i]);
            switch (operation) {
            case X1E_NPU_BIN_ADD:
                x += y;
                break;
            case X1E_NPU_BIN_SUB:
                x -= y;
                break;
            case X1E_NPU_BIN_MUL:
                x *= y;
                break;
            case X1E_NPU_BIN_DIV:
                x /= y;
                break;
            case X1E_NPU_BIN_MIN:
                x = x < y ? x : y;
                break;
            case X1E_NPU_BIN_MAX:
                x = x > y ? x : y;
                break;
            default:
                return OPD_NPU_UNSUPPORTED;
            }
        }
        out[i] = floatHalf(unary(x, act));
    }
    return 0;
}

// Convert each activation patch once per output-channel band, not once
// per output channel. Keep FP32 accumulation in K order for the host oracle.
// The dispatcher serializes calls; avoid multi-megabyte RPC stack frames.
enum { CPU_M = 128, CPU_N = 512, CPU_K = 256 };
static float rhs[CPU_K][CPU_N], sums[CPU_M][CPU_N];

static void matrixPanel(const Matrix *p, unsigned b, unsigned g, unsigned i0, unsigned j0) {
    unsigned m = minimum(CPU_M, p->m - i0), n = minimum(CPU_N, p->n - j0);
    for (unsigned i = 0; i < m; ++i) __builtin_memset(sums[i], 0, n * sizeof(float));
    for (unsigned k0 = 0; k0 < p->k; k0 += CPU_K) {
        unsigned depth = minimum(CPU_K, p->k - k0);
        for (unsigned k = 0; k < depth; ++k) {
            for (unsigned j = 0; j < n; ++j) rhs[k][j] = halfFloat(rightAt(p, b, g, k0 + k, j0 + j));
        }
        for (unsigned i = 0; i < m; ++i)
            for (unsigned k = 0; k < depth; ++k) {
                float a = halfFloat(leftAt(p, g, i0 + i, k0 + k));
                for (unsigned j = 0; j < n; ++j) sums[i][j] += a * rhs[k][j];
            }
    }
    for (unsigned i = 0; i < m; ++i)
        for (unsigned j = 0; j < n; ++j) writeAt(p, b, g, i0 + i, j0 + j, sums[i][j]);
}

int executeMatrix(const Matrix *p, uint32_t *backend) {
    if (p->hmxRequired) return OPD_NPU_HMX_UNAVAILABLE;
    *backend = OPD_NPU_BACKEND_SCALAR;
    for (uint32_t b = 0; b < p->batches; ++b)
        for (uint32_t g = 0; g < p->groups; ++g)
            for (uint32_t i = 0; i < p->m; i += CPU_M)
                for (uint32_t j = 0; j < p->n; j += CPU_N) {
                    if (graphExpired()) return OPD_NPU_GRAPH_BUDGET;
                    matrixPanel(p, b, g, i, j);
                }
    return 0;
}
