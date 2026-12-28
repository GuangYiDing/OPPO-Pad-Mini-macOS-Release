// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host checks use the production decoder and scalar operators. Hardware-only
// instructions are checked by the live CLI against independent CPU results.
#include "plan.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define DATA(a) (Buffer){(a), sizeof(a)}

extern uint32_t __hexagon_udivsi3(uint32_t n, uint32_t d);
extern uint32_t __hexagon_umodsi3(uint32_t n, uint32_t d);

static void division(void) {
    // Compare the freestanding DSP helpers with native host division.
    const uint32_t values[] = {0, 1, 2, 3, 7, 31, 32, 33, 0x7fff, 0xffff, 0x10001,
                               INT32_MAX, 0x80000000u, 0x80000001u, UINT32_MAX - 1, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        for (unsigned j = 1; j < sizeof(values) / sizeof(values[0]); ++j) {
            uint32_t n = values[i], d = values[j];
            assert(__hexagon_udivsi3(n, d) == n / d);
            assert(__hexagon_umodsi3(n, d) == n % d);
        }
    }
    for (unsigned i = 0; i < 32; ++i) {
        uint32_t d = 1u << i;
        assert(__hexagon_udivsi3(UINT32_MAX, d) == UINT32_MAX / d);
        assert(__hexagon_umodsi3(UINT32_MAX, d) == d - 1);
    }
}

static void formats(void) {
    // IEEE 754 binary16: signed zero, subnormal boundaries, ties, infinity.
    assert(floatHalf(-0.f) == 0x8000);
    assert(floatHalf(0x1p-25f) == 0 && floatHalf(0x1.8p-24f) == 2);
    assert(floatHalf(0x1p-14f) == 0x0400 && halfFloat(1) == 0x1p-24f);
    assert(floatHalf(1.f + 0x1p-11f) == 0x3c00);
    assert(floatHalf(1.f + 3 * 0x1p-11f) == 0x3c02);
    assert(floatHalf(65504.f) == 0x7bff && floatHalf(65520.f) == 0x7c00);
    assert(halfFloat(0xbc00) == -1 && halfFloat(0x7bff) == 65504.f);
    assert(__builtin_isnan(halfFloat(0x7e00)));
    assert(product(65536, 65536, 1, 1) == 0);
    assert(product(65536, 1, 65536, 1) == 0);
    assert(product(65536, 1, 1, 65536) == 0);
    assert(tileIndex(0, 31) == 62 && tileIndex(1, 0) == 1 && tileIndex(31, 31) == 1023);
    Conv c = {1, 2, 8, 8, 4, 3, 3, 1, 1, 1, 1, 8, 8, 2, 0, false, 0};
    assert(convShape(&c));
    c.groups = 3;
    assert(!convShape(&c));
    assert(!outputSize(1, 3, 0, 1, UINT32_MAX));
    assert(!outputSize(10, 1, UINT32_MAX, 1, 8));
}

static void graphDecoder(void) {
    struct { Header h; Tensor t[4]; Op ops[2]; } wire = {
        .h = {.magic = 0x58314752, .version = 1, .n_tensors = 4, .n_ops = 2},
        .ops = {{.opcode = 5, .n_inputs = 2, .in = {0, 1}, .out = 3},
                {.opcode = 6, .act = 1, .n_inputs = 1, .in = {3}, .out = 2}},
    };
    for (uint32_t i = 0; i < 4; ++i)
        wire.t[i] = (Tensor){.ext_idx = i + 1, .byte_size = 128, .dims = {1, 1, 8, 8}};
    Half a[64], b[64], out[64], temp[64];
    Arg args[] = {{.buf = {&wire, sizeof(wire)}}, {.buf = DATA(a)}, {.buf = DATA(b)},
                  {.buf = DATA(out)}, {.buf = DATA(temp)}};
    Plan p;
    assert(!readPlanHeader(&p.hdr, args[0].buf));
    assert(!resolvePlan(&p, args, 3, 2, (Buffer){0}));
    assert(p.views[3].buf.ptr == temp && p.views[3].count == 64);
    wire.ops[0].in[0] = 4;
    assert(resolvePlan(&p, args, 3, 2, (Buffer){0}) == BAD_ARGS);
    wire.ops[0].in[0] = 2; // read the final output before its producer
    assert(resolvePlan(&p, args, 3, 2, (Buffer){0}) == BAD_ARGS);
    wire.ops[0].in[0] = 0;
    wire.ops[0].out = 0; // writes an input
    assert(resolvePlan(&p, args, 3, 2, (Buffer){0}) == BAD_ARGS);
    wire.ops[0].out = 3;
    wire.t[3].ext_idx = 0;
    assert(resolvePlan(&p, args, 3, 2, (Buffer){0}) == BAD_ARGS);
    wire.t[3].loc = 1;
    wire.h.arena_bytes = 128;
    assert(!readPlanHeader(&p.hdr, args[0].buf));
    assert(!resolvePlan(&p, args, 3, 1, DATA(temp)));
    wire.t[3].byte_offset = 0xfffffff0u;
    assert(resolvePlan(&p, args, 3, 1, DATA(temp)) == SHORT_BUFFER);
    wire.t[3].byte_offset = 0;
    wire.t[3].dims[0] = 0x40000000u;
    assert(resolvePlan(&p, args, 3, 1, DATA(temp)) == SHORT_BUFFER);
    args[0].buf.bytes--;
    assert(readPlanHeader(&p.hdr, args[0].buf) == SHORT_BUFFER);
    wire.h.n_ops = UINT32_MAX;
    assert(readPlanHeader(&p.hdr, args[0].buf) == BAD_ARGS);
}

static void quantization(void) {
    // ggml Q4_0: d=1/2, first low nibble=0, first high nibble=15.
    uint8_t q[18] = {0, 0x38, 0xf0};
    memset(q + 3, 0x88, 15);
    Half rows[32];
    uint32_t unpack[] = {1, 32, 0, 0};
    Arg u[] = {{.buf = DATA(unpack)}, {.buf = DATA(q)}, {.buf = DATA(rows)}};
    assert(!quantized(7, u, 2));
    assert(rows[0] == 0xc400 && rows[16] == 0x4300 && rows[31] == 0);
    uint32_t p[] = {1, 1, 32, 0};
    float x[32] = {[0] = 2, [16] = -1}, f[1];
    Arg a[] = {{.buf = DATA(p)}, {.buf = DATA(x)}, {.buf = DATA(q)}, {.buf = DATA(f)}};
    assert(!quantized(2, a, 3) && f[0] == -11.5f);
    a[2].buf.bytes--;
    assert(quantized(2, a, 3) == SHORT_BUFFER);

    uint32_t w[] = {1, 2, 3, 64};
    uint8_t values[] = {1, 2, 3};
    int8_t weights[] = {-1, 3, 2, 4, 1, -1};
    float scales[] = {.5f, .25f};
    Half bias[] = {0x3c00, 0xbc00}, y[2];
    Arg c[] = {{.buf = DATA(w)}, {.buf = DATA(values)}, {.buf = DATA(weights)},
               {.buf = DATA(scales)}, {.buf = DATA(bias)}, {.buf = DATA(y)}};
    assert(!quantized(8, c, 5));
    assert(y[0] == 0x4400 && y[1] == 0x3c00); // 6*0.5+1, 8*0.25-1
    w[3] |= X1E_NPU_GEMM_FLAG_FORCE_HMX;
    assert(quantized(8, c, 5) == OPD_NPU_HMX_UNAVAILABLE);
}

static void graphMath(void) {
    uint32_t backend;
    Half x[] = {0x3c00, 0x4000, 0x4200, 0x4400}, y[4];
    View a = {.buf = DATA(x), .dims = {1, 1, 2, 2}, .count = 4};
    View b = {.buf = DATA(y), .dims = {1, 1, 2, 2}, .count = 4};
    const View *in[4] = {&a};
    Op op = {.opcode = X1E_NPU_GOP_TRANSPOSE, .n_inputs = 1, .p = {1, 1, 2, 2, 0, 1, 3, 2}};
    assert(!auxiliaryOp(&op, in, &b, &backend));
    assert(y[0] == 0x3c00 && y[1] == 0x4200 && y[2] == 0x4000 && y[3] == 0x4400);
    op.p[6] = 2;
    assert(auxiliaryOp(&op, in, &b, &backend) == BAD_SHAPE);
    op = (Op){.opcode = X1E_NPU_GOP_SOFTMAX, .n_inputs = 1, .p = {2, 2, 1}};
    assert(!auxiliaryOp(&op, in, &b, &backend));
    // exp(1)/(exp(1)+exp(2)) and its complement.
    assert(__builtin_fabsf(halfFloat(y[0]) - 0.26894142f) < 0.00025f);
    assert(__builtin_fabsf(halfFloat(y[1]) - 0.73105858f) < 0.00025f);
    assert(y[0] == y[2] && y[1] == y[3]);
    op = (Op){.opcode = X1E_NPU_GOP_POOL, .n_inputs = 1, .p = {0, 1, 1, 2, 2, 2, 2, 2, 2}};
    b = (View){.buf = DATA(y), .dims = {1, 1, 1, 1}, .count = 1};
    assert(!auxiliaryOp(&op, in, &b, &backend) && y[0] == 0x4100); // 2.5
    op = (Op){.opcode = X1E_NPU_GOP_SLICE, .n_inputs = 1, .p = {1, 1, 2, 2, 0, 0, 1, 1}};
    assert(!auxiliaryOp(&op, in, &b, &backend) && y[0] == 0x4400);
    op.p[6] = UINT32_MAX;
    assert(auxiliaryOp(&op, in, &b, &backend) == BAD_SHAPE);
}

static void gatherBounds(void) {
    Half x[24], y[16];
    for (unsigned i = 0; i < 24; ++i) x[i] = (Half)i;
    int32_t idx[] = {-1, -3, 1, 0};
    View a = {.buf = DATA(x), .count = 24};
    View indices = {.buf = DATA(idx), .count = 4, .type = X1E_NPU_DTYPE_INT32};
    View dst = {.buf = DATA(y), .count = 16};
    const View *src[4] = {&a, &indices};
    const Op op = {.opcode = X1E_NPU_GOP_GATHER, .n_inputs = 2, .p = {2, 3, 2, 2, 2}};
    const Half expected[] = {4, 5, 0, 1, 10, 11, 6, 7, 14, 15, 12, 13, 20, 21, 18, 19};
    uint32_t backend;
    assert(!auxiliaryOp(&op, src, &dst, &backend));
    assert(!memcmp(y, expected, sizeof(y)));
    const int32_t invalid[] = {INT32_MIN, -4, 3, INT32_MAX};
    for (unsigned i = 0; i < 4; ++i) {
        idx[0] = invalid[i];
        assert(auxiliaryOp(&op, src, &dst, &backend) == BAD_ARGS);
    }
}

int main(void) {
    gatherBounds();
    division();
    formats();
    graphDecoder();
    quantization();
    graphMath();
    puts("DSP: division, IEEE binary16, graph bounds, quantization and scalar graph cases passed");
    return 0;
}
