// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the public entry point with wire records, not a separate interpreter.
#include "plan.h"
#include "graph_job.h"
#include "dense.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define ARG(x)                                                                                             \
    {                                                                                                      \
        .buf = {&(x), sizeof(x)}                                                                           \
    }
#define CALL(m, ni, no, a) opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(m, ni, no), a)

static void packedConv(void) {
    struct {
        Header h;
        Tensor t[4];
        Op op[2];
    } wire = {
        .h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 4, .n_ops = 2, .arena_bytes = 128},
        .t = {{.ext_idx = 1, .byte_size = 8, .dims = {1, 1, 2, 2}},
              {.ext_idx = 2, .byte_size = 6144, .dims = {1, 1, 3, 3}},
              {.loc = 1, .byte_size = 8, .dims = {1, 1, 2, 2}},
              {.ext_idx = 3, .byte_size = 8, .dims = {1, 1, 2, 2}}},
        .op = {{.opcode = 3,
                .flags = 0x8080,
                .n_inputs = 2,
                .in = {0, 1},
                .out = 2,
                .p = {1, 1, 2, 2, 1, 3, 3, 1, 1, 1, 1, 1}},
               {.opcode = 6, .act = 1, .n_inputs = 1, .in = {2}, .out = 3}}};
    Half a[] = {0x3c00, 0xc000, 0x4200, 0x4400}, w[3072] = {[1026] = 0x4000}, y[4];
    Arg args[] = {ARG(wire), ARG(a), ARG(w), ARG(y)};
    assert(!CALL(10, 3, 1, args));
    assert(y[0] == 0x4000 && y[1] == 0 && y[2] == 0x4600 && y[3] == 0x4800);
    wire.t[1].byte_size -= 2;
    assert(CALL(10, 3, 1, args) == SHORT_BUFFER);
}

static uint32_t seed = 0x2515;
static uint32_t next(void) {
    seed = 1664525u * seed + 1013904223u;
    return seed;
}

static void randomGraphs(void) {
    // Use an independent native binary16 oracle, including rounding at the
    // intermediate edge. Each valid graph also supplies a rejected mutation.
    struct {
        Header h;
        Tensor t[4];
        Op op[2];
    } wire;
    __fp16 x[257], y[257], result[257];
    for (unsigned trial = 0; trial < 512; ++trial) {
        unsigned size = 1 + next() % 257, code = next() % 6, act = 1 + next() % 2;
        bool scalar = next() >> 31;
        wire.h = (Header){.magic = X1E_NPU_GRAPH_MAGIC,
                          .version = 1,
                          .n_tensors = 4,
                          .n_ops = 2,
                          .arena_bytes = size * 2};
        for (unsigned i = 0; i < 4; ++i) {
            unsigned n = i == 1 && scalar ? 1 : size;
            wire.t[i] = (Tensor){.ext_idx = i == 2   ? 0
                                            : i == 3 ? 3
                                                     : i + 1,
                                 .loc = i == 2,
                                 .byte_size = 2 * n,
                                 .dims = {1, 1, 1, n}};
        }
        wire.op[0] = (Op){.opcode = 5, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {code, scalar}};
        wire.op[1] = (Op){.opcode = 6, .n_inputs = 1, .in = {2}, .out = 3, .act = act};
        for (unsigned i = 0; i < size; ++i) {
            x[i] = ((int)(next() % 129) - 64) / 8.f;
            y[i] = (1 + next() % 64) / 16.f;
        }
        Arg args[] = {ARG(wire), ARG(x), ARG(y), ARG(result)};
        assert(!CALL(10, 3, 1, args));
        if (!trial) {
            OpdNpuStats reply = {0}, direct = {0};
            Arg job[17] = {ARG(wire), ARG(x), ARG(y), ARG(result), ARG(reply)};
            assert(CALL(15, 3, 2, job) == BAD_ARGS); // missing trailer
            uint32_t payload[(sizeof(wire) + sizeof(OpdNpuJobTail)) / 4] = {0};
            memcpy(payload, &wire, sizeof(wire));
            job[0].buf = (Buffer){payload, sizeof(payload)};
            uint32_t backend = 0;
            assert(executeGraph(job, 3, 1, true, HAP_perf_get_time_us(), &backend) == OPD_NPU_GRAPH_BUDGET);
            assert(!graphDeadline && !workspace.base && !workspace.id && !reply.completed);
            assert(!CALL(15, 3, 2, job));
            assert(reply.backend == OPD_NPU_BACKEND_SCALAR && reply.completed);
            uint32_t cmd = OPD_NPU_SESSION_STATS;
            Arg query[] = {ARG(cmd), ARG(direct)};
            assert(!CALL(13, 1, 1, query) && !memcmp(&reply, &direct, sizeof(reply)));
            job[4].buf.bytes--;
            assert(CALL(15, 3, 2, job) == BAD_ARGS);
            job[4].buf = (Buffer){payload, sizeof(reply)};
            assert(CALL(15, 3, 2, job) == BAD_ARGS);
            job[4].buf = (Buffer){result, sizeof(reply)};
            assert(CALL(15, 3, 2, job) == BAD_ARGS);
            // Last argument remains private even at the public 15-span limit.
            wire.t[3].ext_idx = 15;
            memcpy(payload, &wire, sizeof(wire));
            for (int i = 3; i < 15; ++i) job[i] = args[1];
            job[15] = args[3];
            job[16].buf = (Buffer){&reply, sizeof(reply)};
            assert(!CALL(15, 15, 2, job));
            assert(CALL(10, 15, 2, job) == BAD_ARGS);
            wire.t[3].ext_idx = 3;
        }
        for (unsigned i = 0; i < size; ++i) {
            float a = x[i], b = y[scalar ? 0 : i];
            __fp16 f = code == 0   ? a + b
                       : code == 1 ? a - b
                       : code == 2 ? a * b
                       : code == 3 ? a / b
                       : code == 4 ? (a < b ? a : b)
                                   : (a > b ? a : b);
            if (f < 0) f = 0;
            if (act == 2 && f > 6) f = 6;
            assert(result[i] == f);
        }
        switch (trial % 12) {
        case 0:
            wire.t[1].byte_offset = UINT32_MAX;
            break;
        case 1:
            wire.t[0].dims[0] = UINT32_MAX;
            break;
        case 2:
            wire.t[2].byte_size -= 1;
            break;
        case 3:
            wire.op[0].out = 0;
            break;
        case 4:
            wire.op[0].n_inputs = 5;
            break;
        case 5:
            wire.op[1].in[0] = UINT16_MAX;
            break;
        case 6:
            wire.op[0].p[1] = UINT32_MAX;
            break;
        case 7:
            wire.op[1].act = 13;
            break;
        case 8:
            wire.op[1].flags = UINT16_MAX;
            break;
        case 9:
            wire.h.flags = OPD_NPU_GRAPH_FORCE_HVX | OPD_NPU_GRAPH_FORCE_HMX;
            break;
        case 10:
            args[0].buf.bytes--;
            break;
        default:
            args[3].buf.ptr = x;
            break;
        }
        assert(CALL(10, 3, 1, args) < 0);
    }
}

static void auxiliary(void) {
    struct {
        Header h;
        Tensor t[3];
        Op op;
    } wire = {.h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 3, .n_ops = 1},
              .t = {{.ext_idx = 1, .byte_size = 12, .dims = {1, 1, 2, 3}},
                    {.ext_idx = 2, .byte_size = 8, .dtype = 5, .dims = {1, 1, 1, 2}},
                    {.ext_idx = 3, .byte_size = 8, .dims = {1, 1, 2, 2}}},
              .op = {.opcode = 18, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {2, 3, 1, 2, 1}}};
    __fp16 a[] = {1, 5, 2, 6, 3, 4}, out[64] = {0}, b[] = {2, 4, 3};
    int32_t idx[] = {-1, 0};
    Arg args[] = {ARG(wire), ARG(a), ARG(idx), ARG(out)};
    assert(!CALL(10, 3, 1, args));
    assert(out[0] == 2 && out[1] == 1 && out[2] == 4 && out[3] == 6);
    idx[1] = INT32_MAX;
    assert(CALL(10, 3, 1, args) < 0);
    wire.op = (Op){.opcode = 19, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {1}};
    wire.t[1] = (Tensor){.ext_idx = 2, .byte_size = 6, .dims = {1, 1, 1, 3}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 12, .dims = {1, 1, 2, 3}};
    args[2].buf = (Buffer){b, sizeof(b)};
    assert(!CALL(10, 3, 1, args));
    assert(out[0] == 0 && out[1] == 1 && out[2] == 0 && out[3] == 1 && out[4] == 0 && out[5] == 1);
    wire.op = (Op){.opcode = 7, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {0, 0, 1, 3, 2}};
    assert(!CALL(10, 3, 1, args));
    assert(out[0] == 2 && out[1] == 10 && out[2] == 8 && out[3] == 24 && out[4] == 9 && out[5] == 12);
    wire.op = (Op){.opcode = 16, .n_inputs = 1, .in = {0}, .out = 2, .p = {1, 1, 2, 3}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 24, .dims = {1, 1, 2, 6}};
    assert(!CALL(10, 3, 1, args));
    assert(out[3] == 1 && out[5] == 2 && out[6] == 6 && out[11] == 4);
    wire.op = (Op){.opcode = 17, .n_inputs = 1, .in = {0}, .out = 2, .p = {0, 2, 3, 1}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 4, .dims = {1, 1, 1, 2}};
    const float pairs[][2] = {
        {5, 6}, {8, 13}, {1, 0}, {5.06640625f, 6.16796875f}, {2.666015625f, 4.33203125f}};
    for (unsigned k = 0; k < 5; ++k) {
        wire.op.p[0] = k;
        assert(!CALL(10, 3, 1, args));
        assert(out[0] == pairs[k][0] && out[1] == pairs[k][1]);
    }
    wire.op = (Op){.opcode = 12, .n_inputs = 1, .in = {0}, .out = 2, .flags = 2, .p = {2, 6, 64}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 128, .dims = {1, 1, 2, 3}};
    assert(!CALL(10, 3, 1, args));
    assert(out[0] == 1 && out[2] == 2 && out[3] == 0 && out[32] == 6 && out[34] == 4 && out[63] == 0);
    uint8_t bgra[] = {8, 16, 32, 255, 1, 2, 3, 4};
    args[1].buf = (Buffer){bgra, sizeof(bgra)};
    wire.op = (Op){.opcode = 21, .n_inputs = 1, .in = {0}, .out = 2, .p = {1, 2, 8}};
    wire.t[0] = (Tensor){.ext_idx = 1, .byte_size = 8, .dtype = 3, .dims = {1, 1, 2, 4}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 16, .dims = {1, 4, 1, 2}};
    assert(!CALL(10, 3, 1, args));
    assert(out[0] == 8 && out[1] == 1 && out[2] == 16 && out[6] == 255 && out[7] == 4);
}

// GEMM writes one compact NC grid. An equal element count does not
// make a second batch or a different channel axis a compatible grid.
static void tiledGemmGrid(void) {
    static const struct {
        unsigned m, columns, batch, channels, height, width;
        bool tiled, valid;
    } cases[] = {
        {2, 1, 2, 1, 1, 1, true, false}, // [1,2]^T x [3] used to pool to (3,0)
        {2, 1, 1, 2, 1, 1, true, true},     {2, 1, 2, 1, 1, 1, false, true}, // plain FP16 may reshape
        {2, 1, 1, 1, 1, 2, true, false},    {1, 2, 1, 2, 1, 1, true, false},
        {2, 17, 1, 2, 2, 9, true, false},   {2, 34, 1, 2, 2, 17, true, true},
        {33, 33, 1, 33, 3, 11, true, true}, {2, 33, 2, 1, 3, 11, true, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        unsigned m = cases[i].m, cols = cases[i].columns, n = cases[i].batch, c = cases[i].channels;
        unsigned h = cases[i].height, w = cases[i].width;
        unsigned bytes = cases[i].tiled ? n * tiles(c) * tiles(h * w) * 2048 : 2 * n * c * h * w;
        struct {
            Header header;
            Tensor tensors[4];
            Op ops[2];
            OpdNpuJobTail tail;
        } wire = {
            .header = {X1E_NPU_GRAPH_MAGIC, 1, 4, 2, bytes, 0, {0}},
            .tensors = {{0, 0, 1, 0, 2 * m, {1, 1, m, 1}},
                        {0, 0, 2, 0, 2 * cols, {1, 1, 1, cols}},
                        {1,
                         cases[i].tiled ? X1E_NPU_DTYPE_HMX_TILE_NC : X1E_NPU_DTYPE_FP16,
                         0,
                         0,
                         bytes,
                         {n, c, h, w}},
                        {0, 0, 3, 0, 2 * n * c, {n, c, 1, 1}}},
            .ops = {
                {.opcode = X1E_NPU_GOP_GEMM_F16, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {m, cols, 1}},
                {.opcode = X1E_NPU_GOP_POOL,
                 .n_inputs = 1,
                 .in = {2},
                 .out = 3,
                 .p = {X1E_NPU_POOL_GLOBAL_AVG, n, c, h, w}}}};
        __fp16 a[33], b[34], out[33];
        for (unsigned j = 0; j < m; ++j) a[j] = j + 1;
        for (unsigned j = 0; j < cols; ++j) b[j] = 3;
        OpdNpuStats stats = {0};
        Arg args[] = {ARG(wire), ARG(a), ARG(b), ARG(out), ARG(stats)};
        for (unsigned job = 0; job < 2; ++job) {
            args[0].buf.bytes = sizeof(wire) - (job ? 0 : sizeof(wire.tail));
            for (unsigned j = 0; j < n * c; ++j) out[j] = -1;
            int rc = job ? CALL(OPD_NPU_METHOD_GRAPH_JOB, 3, 2, args)
                         : CALL(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, 3, 1, args);
            assert(rc == (cases[i].valid ? 0 : BAD_SHAPE));
            for (unsigned j = 0; j < n * c; ++j) assert(out[j] == (cases[i].valid ? 3.f * (j + 1) : -1.f));
        }
    }
}

// NC packs 32x32 tiles in row pairs. An external tensor has no producer
// to supply the pitch. The second spatial row here starts in tile 2.
static void externalNC(void) {
    for (unsigned job = 0; job < 2; ++job) {
        struct {
            Header h;
            Tensor t[3];
            Op op;
            OpdNpuJobTail tail;
        } wire = {
            .h = {X1E_NPU_GRAPH_MAGIC, 1, 3, 1, 0, 0, {0}},
            .t = {{0, 0, 1, 0, 2, {1, 1, 1, 1}},
                  {0, X1E_NPU_DTYPE_HMX_TILE_NC, 2, 0, 4096, {1, 1, 2, 2}},
                  {0, 0, 3, 0, 8, {1, 1, 1, 4}}},
            .op = {.opcode = X1E_NPU_GOP_GEMM_F16, .n_inputs = 2, .in = {0, 1}, .out = 2, .p = {1, 4, 1}}};
        __fp16 a[4] = {1, 2, 3, 4}, b[2048] = {0}, out[2048] = {0};
        b[0] = 1; b[2] = 2; b[1024] = 3; b[1026] = 4;
        OpdNpuStats stats = {0};
        Arg args[] = {ARG(wire), ARG(a), ARG(b), ARG(out), ARG(stats)};
        args[0].buf.bytes = sizeof(wire) - (job ? 0 : sizeof(wire.tail));
        unsigned method = job ? OPD_NPU_METHOD_GRAPH_JOB : X1E_NPU_SKEL_METHOD_EXEC_GRAPH;
        assert(!CALL(method, 3, 1 + job, args));
        assert(out[0] == 1 && out[1] == 2 && out[2] == 3 && out[3] == 4);
        wire.t[1].dims[0] = 2; wire.t[1].dims[2] = 1;
        assert(CALL(method, 3, 1 + job, args) == BAD_SHAPE);

        wire.t[0] = (Tensor){0, X1E_NPU_DTYPE_HMX_TILE_NC, 1, 0, 4096, {2, 2, 1, 1}};
        wire.t[1] = (Tensor){0, 0, 2, 0, 4, {1, 2, 1, 1}};
        wire.t[2] = wire.t[0];
        wire.t[2].ext_idx = 3;
        wire.op = (Op){.opcode = X1E_NPU_GOP_BINARY_EW, .n_inputs = 2, .in = {0, 1},
                       .out = 2, .p = {X1E_NPU_BIN_ADD, 2, 2, 1}};
        b[1] = 7; b[1025] = 9;
        args[1].buf = (Buffer){b, sizeof(b)};
        args[2].buf = (Buffer){a, sizeof(a)};
        assert(!CALL(method, 3, 1 + job, args));
        assert(out[0] == 2 && out[1] == 9 && out[1024] == 4 && out[1025] == 11);
        wire.op.p[2] = wire.t[1].dims[1] = 4;
        wire.t[1].byte_size = 8;
        assert(CALL(method, 3, 1 + job, args) == BAD_SHAPE);
    }
}

static void matrixModes(void) {
    struct {
        Header h;
        Tensor t[3];
        Op op;
    } wire = {.h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 3, .n_ops = 1},
              .t = {{.ext_idx = 1, .byte_size = 8, .dims = {2, 1, 1, 2}},
                    {.ext_idx = 2, .byte_size = 16, .dims = {2, 1, 2, 2}},
                    {.ext_idx = 3, .byte_size = 8, .dims = {2, 1, 1, 2}}},
              .op = {.opcode = 14, .n_inputs = 2, .in = {0, 1}, .out = 2, .flags = 1, .p = {2, 1, 2, 2}}};
    __fp16 x[] = {1, 2, 3, 4}, w[] = {1, 2, 3, 4, 1, 0, 0, 2}, y[4];
    Arg args[] = {ARG(wire), ARG(x), ARG(w), ARG(y)};
    assert(!CALL(10, 3, 1, args));
    assert(y[0] == 5 && y[1] == 11 && y[2] == 3 && y[3] == 8);
    wire.h.flags = OPD_NPU_GRAPH_FORCE_HMX;
    assert(CALL(10, 3, 1, args) == OPD_NPU_HMX_UNAVAILABLE);
    wire.h.flags = 0;
    wire.t[1] = (Tensor){.ext_idx = 2, .byte_size = 4, .dims = {2, 1, 1, 1}};
    wire.t[2] = (Tensor){.ext_idx = 3, .byte_size = 8, .dims = {1, 1, 2, 2}};
    wire.op = (Op){.opcode = 3,
                   .n_inputs = 2,
                   .in = {0, 1},
                   .out = 2,
                   .flags = 32,
                   .p = {1, 2, 1, 2, 2, 1, 1, 1, 1, 0, 0, 2}};
    assert(!CALL(10, 3, 1, args));
    assert(y[0] == 1 && y[1] == 4 && y[2] == 3 && y[3] == 8);
    wire.op.flags |= X1E_NPU_CONV_FLAG_IG3;
    assert(CALL(10, 3, 1, args) < 0);
    uint8_t a[] = {1, 2, 3, 4};
    int8_t b[] = {-1, 2, 2, 1};
    wire.t[0] = (Tensor){.ext_idx = 1, .byte_size = 4, .dtype = 3, .dims = {1, 1, 2, 2}};
    wire.t[1] = (Tensor){.ext_idx = 2, .byte_size = 4, .dtype = 2, .dims = {1, 1, 2, 2}};
    wire.op = (Op){.opcode = 2, .n_inputs = 2, .in = {0, 1}, .out = 2, .flags = 64, .p = {2, 2, 2}};
    args[1].buf = (Buffer){a, 4};
    args[2].buf = (Buffer){b, 4};
    assert(!CALL(10, 3, 1, args));
    assert(y[0] == 3 && y[1] == 4 && y[2] == 5 && y[3] == 10);

    uint32_t cmd = OPD_NPU_SESSION_STATS;
    OpdNpuStats stats;
    Arg ctl[] = {ARG(cmd), ARG(stats)};
    assert(!CALL(13, 1, 1, ctl));
    assert(stats.backend == OPD_NPU_BACKEND_SCALAR && !stats.hmx_ever && stats.completed > 0);
    cmd = OPD_NPU_SESSION_ACTIVE;
    assert(!CALL(13, 1, 0, ctl));
    cmd = OPD_NPU_SESSION_IDLE;
    assert(!CALL(13, 1, 0, ctl));
}

static void ratesAndTiling(void) {
    uint32_t params[2] = {OPD_NPU_RAW_EMPTY, 1};
    OpdNpuRate result;
    Arg args[] = {ARG(params), ARG(result)};
    assert(CALL(14, 1, 0, args) == BAD_ARGS);
    args[0].buf.bytes = 4;
    assert(!CALL(14, 1, 0, args));
    args[0].buf.bytes = 8;
    params[0] = OPD_NPU_RAW_DDR_READ;
    assert(CALL(14, 1, 1, args) == BAD_ARGS);
    params[0] = OPD_NPU_RAW_HMX;
    params[1] = 6;
    assert(CALL(14, 1, 1, args) == BAD_ARGS);
    params[1] = 1;
    assert(CALL(14, 1, 1, args) == OPD_NPU_UNSUPPORTED);
    for (unsigned i = 0; i < 4096; ++i) {
        Matrix p = {.m = next() % 2048 + 1, .n = next() % 262144 + 1, .k = next() % 4096 + 1};
        unsigned bytes = next() % (2u << 20);
        TileBlock t = tileBlock(&p, bytes);
        if (!t.n) {
            assert(bytes / 2048 < 2 * tiles(p.k) + 2);
            continue;
        }
        assert(t.k == tiles(p.k) && t.m && t.m <= tiles(p.m) && t.n <= tiles(p.n));
        assert(2048 * (1 + t.k * (t.m + t.n) + t.m * t.n) <= bytes);
    }
}

// Match the compiler's liveness allocation: the output of the group
// shares the original source's first bytes. The upper tap consumes a
// row that the previous output band has already overwritten.
static void aliasCascade(bool pre) {
    enum { W = 33, H = 67, C = 4, PLANE = W * H, N = PLANE * C };
    __fp16 x[N], out[N], pw[C * C] = {0}, dw[C * 9] = {0};
    for (unsigned i = 0; i < N; ++i) x[i] = ((int)(i % 31) - 15) * .0625f;
    for (unsigned c = 0; c < C; ++c) {
        pw[c * C + c] = 1;
        dw[c * 9 + 1] = .5f;
    }
    struct {
        Header h;
        Tensor t[8];
        Op op[5];
    } wire = {
        .h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 8, .n_ops = 5, .arena_bytes = 6 * N},
        .t = {{.ext_idx = 1, .byte_size = 2 * N, .dims = {1, C, H, W}},
              {.ext_idx = 2, .byte_size = 2 * C * C, .dims = {C, C, 1, 1}},
              {.ext_idx = 3, .byte_size = 2 * C * 9, .dims = {C, 1, 3, 3}},
              {.loc = 1, .byte_size = 2 * N, .dims = {1, C, H, W}},
              {.loc = 1, .byte_offset = 2 * N, .byte_size = 2 * N, .dims = {1, C, H, W}},
              {.loc = 1, .byte_offset = 4 * N, .byte_size = 2 * N, .dims = {1, C, H, W}},
              {.loc = 1, .byte_size = 2 * N, .dims = {1, C, H, W}},
              {.ext_idx = 4, .byte_size = 2 * N, .dims = {1, C, H, W}}},
        .op = {
            {.opcode = 12, .n_inputs = 1, .in = {0}, .out = 3},
            {.opcode = 3,
             .n_inputs = 2,
             .in = {3, 1},
             .out = 4,
             .resv = 0xc003,
             .p = {1, C, H, W, C, 1, 1, 1, 1, 0, 0, 1}},
            {.opcode = 4, .n_inputs = 2, .in = {4, 2}, .out = 5, .p = {C, H, W, 1, 1, H, W, 1}},
            {.opcode = 3, .n_inputs = 2, .in = {5, 1}, .out = 6, .p = {1, C, H, W, C, 1, 1, 1, 1, 0, 0, 1}},
            {.opcode = 12, .n_inputs = 1, .in = {6}, .out = 7}}};
    if (!pre) {
        wire.op[1] = (Op){.opcode = 12, .n_inputs = 1, .in = {3}, .out = 4};
        wire.op[2].resv = 0xc002;
        wire.t[6].byte_offset = 2 * N;
    }
    Arg args[] = {ARG(wire), ARG(x), ARG(pw), ARG(dw), ARG(out)};
    assert(!CALL(10, 4, 1, args));
    for (unsigned i = 0; i < N; ++i) assert(out[i] == (i % PLANE < W ? 0.f : .5f * x[i - W]));
}

// Host arithmetic always uses leftAt; test the actual DSP fast-path
// predicate too, so portable correctness cannot hide a compact-pitch read.
static void paddedPointwiseDispatch(void) {
    Half x[3 * 2 * 3 * 33] = {0}, weights[1024] = {0}, out[3 * 4 * 3 * 33] = {0};
    const unsigned widths[] = {15, 16, 17, 31, 32, 33};
    Buffer input = {x, sizeof(x)}, filter = {weights, sizeof(weights)}, output = {out, sizeof(out)};
    weights[0] = 0x3c00;
    weights[2] = 0x4000;
    for (unsigned n = 1; n <= 3; ++n)
        for (unsigned h = 1; h <= 3; ++h)
            for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
                unsigned w = widths[i];
                Conv c = {n, 2, h, w, 4, 1, 1, 1, 1, 0, 0, h, w, 1, 0, false, 0};
                Matrix m;
                for (unsigned packed = 0; packed < 2; ++packed) {
                    unsigned flags = packed ? X1E_NPU_CONV_FLAG_A_PREPACKED : 0;
                    assert(!prepareConv(&m, &c, flags, input, filter, (Buffer){0}, output));
                    assert(denseLayout(&m));
                    flags |= X1E_NPU_CONV_FLAG_KW_PADDED;
                    assert(!prepareConv(&m, &c, flags, input, filter, (Buffer){0}, output));
                    assert(m.pitch == 2 && !denseLayout(&m));
                    if (!packed) assert(leftAt(&m, 0, 0, 1) == 0x4000);
                }
            }
}

// Review #7: PW ×2 then DW center ×3. A sentinel left in the first
// buffer proves the cascade used the private band rather than writing it.
static void scratchCascade(void) {
    struct {
        Header h;
        Tensor t[6];
        Op op[3];
        OpdNpuJobTail tail;
    } wire = {.h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 6, .n_ops = 3},
              .t = {{.ext_idx = 1, .byte_size = 18, .dims = {1, 1, 3, 3}},
                    {.ext_idx = 2, .byte_size = 2, .dims = {1, 1, 1, 1}},
                    {.ext_idx = 3, .byte_size = 18, .dims = {1, 1, 3, 3}},
                    {.ext_idx = 4, .byte_size = 18, .dims = {1, 1, 3, 3}},
                    {.ext_idx = 5, .byte_size = 18, .dims = {1, 1, 3, 3}},
                    {.ext_idx = 5, .byte_offset = 18, .byte_size = 18, .dims = {1, 1, 3, 3}}},
              .op = {{.opcode = 3,
                      .n_inputs = 2,
                      .in = {0, 1},
                      .out = 3,
                      .resv = 0xc001,
                      .p = {1, 1, 3, 3, 1, 1, 1, 1, 1, 0, 0, 1}},
                     {.opcode = 4, .n_inputs = 2, .in = {3, 2}, .out = 4, .p = {1, 3, 3, 1, 1, 3, 3, 1}},
                     {.opcode = 12, .n_inputs = 1, .in = {0}, .out = 5}}};
    __fp16 x[9], pw = 2, dw[9] = {[4] = 3}, temp[9], out[18];
    OpdNpuStats stats = {0};
    Arg args[] = {ARG(wire), ARG(x), ARG(pw), ARG(dw), ARG(temp), ARG(out), ARG(stats)};
    for (unsigned i = 0; i < 9; ++i) x[i] = i + 1;
    for (unsigned pass = 0; pass < 5; ++pass) {
        for (unsigned i = 0; i < 9; ++i) temp[i] = out[i] = -1;
        wire.tail.scratchMask = pass == 1 ? 0 : 1u << 4;
        wire.op[2].in[0] = pass == 3 ? 3 : 0; // a second read forbids elision
        if (pass == 0 || pass == 4) {
            // Method 10 cannot grant scratch even with an appended mask,
            // including immediately after a method-15 call.
            assert(!CALL(10, 4, 2, args));
        } else {
            assert(!CALL(15, 4, 3, args));
        }
        for (unsigned i = 0; i < 9; ++i) {
            assert(temp[i] == (pass == 2 ? -1 : 2 * x[i]));
            assert(out[i] == 6 * x[i]);
            assert(out[9 + i] == (pass == 3 ? 2 * x[i] : x[i]));
        }
    }
    const uint32_t invalid[] = {1, 1u << 1, 1u << 3, 1u << 6, 1u << 7, 1u << 31, (1u << 4) | 1u};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        wire.tail.scratchMask = invalid[i];
        assert(CALL(15, 4, 3, args) == BAD_ARGS);
    }
}

int main(void) {
    // A single quantized op can outlast the entire job.
    uint8_t qa = 2, qb = 3;
    Half result = 0;
    const uint32_t shape[] = {1, 1, 1, OPD_NPU_W8A8_A_IS_U8};
    graphDeadline = 1;
    assert(w8a8Buffers((Buffer){&qa, 1}, (Buffer){&qb, 1}, (Buffer){0}, (Buffer){0},
                       (Buffer){&result, 2}, shape) == OPD_NPU_GRAPH_BUDGET);
    assert(!result);
    graphDeadline = 0;
    tiledGemmGrid();
    scratchCascade();
    paddedPointwiseDispatch();
    aliasCascade(true);
    aliasCascade(false);
    ratesAndTiling();
    externalNC();
    matrixModes();
    auxiliary();
    randomGraphs();
    packedConv();
    puts("DSP invoke: 512 random graphs + 512 malformed, packed IG3, VTCM, auxiliary ops passed");
}
