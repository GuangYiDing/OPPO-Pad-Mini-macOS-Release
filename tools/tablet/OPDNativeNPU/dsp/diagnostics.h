// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boundary cases for opd-npu bench. Expected values use native CPU binary16,
// ordinary row-major indexing and libm, independent of the DSP implementation.
#pragma once
#include "../opd_npu.h"
#include "raw_rates.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace opd_diag {
using Tensor = x1e_npu_graph_tensor_t;
using Op = x1e_npu_graph_op_t;
using Header = x1e_npu_graph_hdr_t;
using Samples = std::vector<__fp16>;

inline Samples signal(unsigned count, unsigned phase = 0) {
    Samples data(count);
    for (unsigned i = 0; i < count; ++i) data[i] = (int((i * 13 + i / 7 + phase) % 17) - 8) / 16.f;
    return data;
}

constexpr unsigned maxCaseOps = 10;
struct Timing {
    struct {
        uint32_t count = 0, total = 0;
        OpdNpuOpProfile op[maxCaseOps]{};
    } profile;
    uint32_t us = 0, submit = 0, dsp = 0, wake = 0;
};

struct Case {
    const char *name;
    unsigned width, rows;
    std::vector<Tensor> tensors;
    std::vector<Op> ops;
    std::vector<opd_npu_input> inputs;
    Samples expected;
    uint32_t arena = 0;
    bool fp32Out = false;
    unsigned batch = 0;

    // Multiple observable results share one external span at disjoint offsets.
    void output(unsigned n, unsigned c, unsigned h, unsigned w) {
        tensor(n, c, h, w);
        tensors.back().byte_offset = uint32_t(expected.size() * sizeof(__fp16));
    }

    Case(const char *name, unsigned width, unsigned rows) : name(name), width(width), rows(rows) {}
    void tensor(unsigned n, unsigned c, unsigned h, unsigned w, const void *data = nullptr,
                uint16_t dtype = 0, unsigned bytes = 0) {
        if (!bytes) bytes = n * c * h * w * (dtype == X1E_NPU_DTYPE_FP32 ? 4 : 2);
        uint32_t index = uint32_t(inputs.size() + 1);
        if (data) inputs.push_back({data, bytes});
        tensors.push_back({0, dtype, index, 0, bytes, {n, c, h, w}});
    }
    void temp(unsigned c, unsigned h, unsigned w) {
        unsigned bytes = 2 * c * h * w;
        tensors.push_back({1, 0, 0, arena, bytes, {1, c, h, w}});
        arena += (bytes + 127) & ~127u;
    }
    void op(uint16_t code, std::initializer_list<uint16_t> sources, uint16_t dest,
            std::initializer_list<unsigned> params, uint16_t act = 0, uint16_t flags = 0) {
        Op o{};
        o.opcode = code;
        o.n_inputs = uint16_t(sources.size());
        o.out = dest;
        o.act = act;
        o.flags = flags;
        std::copy(sources.begin(), sources.end(), o.in);
        std::copy(params.begin(), params.end(), o.p);
        ops.push_back(o);
    }
    template <class Invoke> int run(Invoke &invoke, bool hmx) {
        if (ops.empty() || ops.size() > maxCaseOps) return 1;
        Header header{X1E_NPU_GRAPH_MAGIC,
                      1,
                      uint32_t(tensors.size()),
                      uint32_t(ops.size()),
                      arena,
                      hmx ? OPD_NPU_GRAPH_FORCE_HMX : OPD_NPU_GRAPH_FORCE_HVX,
                      {}};
        std::vector<uint32_t> plan(
            (sizeof(header) + tensors.size() * sizeof(Tensor) + ops.size() * sizeof(Op)) / 4);
        auto *buf = reinterpret_cast<uint8_t *>(plan.data());
        std::memcpy(buf, &header, sizeof(header));
        std::memcpy(buf + sizeof(header), tensors.data(), tensors.size() * sizeof(Tensor));
        std::memcpy(buf + sizeof(header) + tensors.size() * sizeof(Tensor), ops.data(),
                    ops.size() * sizeof(Op));
        inputs.insert(inputs.begin(), {plan.data(), plan.size() * 4});
        Samples actual(expected.size());
        std::vector<float> floats(fp32Out ? expected.size() : 0);
        opd_npu_output out = fp32Out ? opd_npu_output{floats.data(), floats.size() * 4}
                                     : opd_npu_output{actual.data(), actual.size() * 2};
        Timing timing;
        int rc = invoke(inputs.data(), unsigned(inputs.size()), out, *this, hmx, timing);
        if (rc) {
            std::printf("%s %s rows=%u width=%u rc=%d\n", rc == 2 ? "FAIL unsupported" : "FAIL", name, rows,
                        width, rc);
            if (batch) std::printf("shape N=%u H=%u W=%u\n", batch, rows, width);
            return rc;
        }
        float largest = 0;
        size_t first = expected.size();
        for (size_t i = 0; i < expected.size(); ++i) {
            float a = fp32Out ? floats[i] : float(actual[i]), e = expected[i];
            float err = std::fabs(a - e);
            if (!std::isfinite(a)) err = INFINITY;
            largest = std::max(largest, err);
            // At most one binary16 spacing for nonlinear math. Reorders,
            // conversions and dyadic linear operations must be bit-exact.
            float tolerance = 0;
            if (ops[0].opcode == X1E_NPU_GOP_SOFTMAX || ops[0].opcode == X1E_NPU_GOP_RESIZE ||
                ops[0].opcode == X1E_NPU_GOP_UNARY_ACT || ops[0].opcode == X1E_NPU_GOP_POOL ||
                ops[0].opcode == X1E_NPU_GOP_BINARY_EW)
                tolerance = std::ldexp(1.f, std::max(-14, std::ilogb(std::fabs(e))) - 10);
            if (err > tolerance && first == expected.size()) first = i;
        }
        bool pass = first == expected.size();
        if (timing.profile.count != ops.size()) return 1;
        for (unsigned i = 0; i < timing.profile.count; ++i) {
            const auto &p = timing.profile.op[i];
            if (p.opcode != ops[i].opcode || p.backend < 1 || p.backend > 3) {
                std::printf("FAIL %s rows=%u width=%u op%u=%u backend=%u\n", name, rows, width, i, p.opcode,
                            p.backend);
                return 1;
            }
        }
        std::printf("%s %s rows=%u width=%u max_abs=%.8g op_us=%u submit_us=%u dsp_us=%u wake_us=%u",
                    pass ? "PASS" : "FAIL", name, rows, width, largest, timing.us, timing.submit,
                    timing.dsp, timing.wake);
        for (unsigned i = 0; i < timing.profile.count; ++i) {
            const auto &p = timing.profile.op[i];
            const char *unit = p.backend == OPD_NPU_BACKEND_HMX   ? "HMX"
                               : p.backend == OPD_NPU_BACKEND_HVX ? "HVX"
                                                                  : "scalar";
            std::printf(" op%u=%u:%s:%uus", i, p.opcode, unit, p.us);
        }
        if (batch) std::printf(" N=%u H=%u", batch, rows);
        if (!pass)
            std::printf(" first=%zu actual=%.8g expected=%.8g", first,
                        fp32Out ? floats[first] : float(actual[first]), float(expected[first]));
        std::putchar('\n');
        return pass ? 0 : 1;
    }
};

inline float activation(float x, unsigned code) {
    switch (code) {
    case 0:
        return x;
    case 1:
        return std::max(0.f, x);
    case 2:
        return std::min(6.f, std::max(0.f, x));
    case 3:
        return x / (1 + std::exp(-x));
    case 4:
        return x * .5f * (1 + std::tanh(.7978845608f * (x + .044715f * x * x * x)));
    case 5:
        return 1 / (1 + std::exp(-x));
    case 6:
        return x * std::min(6.f, std::max(0.f, x + 3)) / 6;
    case 7:
        return std::tanh(x);
    case 8:
        return -x;
    case 9:
        return std::fabs(x);
    case 10:
        return std::sqrt(x);
    case 11:
        return 1 / std::sqrt(x);
    default:
        return std::exp(x);
    }
}

template <class Invoke> int matrices(Invoke &invoke, bool hmx, unsigned width, unsigned rows) {
    unsigned k = width, m = width <= 33 ? width : rows, n = width;
    Samples a = signal(m * k), b = signal(k * n, 3);
    Case gemm("gemm", width, m);
    gemm.tensor(1, 1, m, k, a.data());
    gemm.tensor(1, 1, k, n, b.data());
    gemm.tensor(1, 1, m, n);
    gemm.op(1, {0, 1}, 2, {m, n, k});
    for (unsigned i = 0; i < m; ++i)
        for (unsigned j = 0; j < n; ++j) {
            float v = 0;
            for (unsigned l = 0; l < k; ++l) v += float(a[i * k + l]) * b[l * n + j];
            gemm.expected.push_back(v);
        }
    if (int rc = gemm.run(invoke, hmx)) return rc;
    const unsigned kt = (k + 31) / 32;
    Samples packed(((n + 31) / 32) * kt * 1024);
    for (unsigned l = 0; l < k; ++l)
        for (unsigned j = 0; j < n; ++j)
            packed[(j / 32 * kt + l / 32) * 1024 + (l % 32 / 2) * 64 + (j % 32) * 2 + l % 2] = b[l * n + j];
    Case tiled("gemm-packed", width, m);
    tiled.tensor(1, 1, m, k, a.data());
    tiled.tensor(1, 1, k, n, packed.data(), 4, unsigned(packed.size() * 2));
    tiled.tensor(1, 1, m, n);
    tiled.op(1, {0, 1}, 2, {m, n, k});
    tiled.expected = gemm.expected;
    if (int rc = tiled.run(invoke, hmx)) return rc;

    struct Kernel {
        const char *name;
        unsigned kh, kw, step;
        bool depth;
    };
    constexpr Kernel kernels[] = {{"conv1", 1, 1, 1, false},   {"conv3", 3, 3, 1, false},
                                  {"conv2x5", 2, 5, 1, false}, {"dw3s1", 3, 3, 1, true},
                                  {"dw3s2", 3, 3, 2, true},    {"dw5", 5, 5, 1, true}};
    for (auto v : kernels) {
        unsigned ci = v.depth ? rows : 3, co = rows, h = 5, w = width, ph = (v.kh - 1) / 2, pw = v.kw / 2;
        unsigned oh = (h + 2 * ph - v.kh) / v.step + 1, ow = (w + 2 * pw - v.kw) / v.step + 1,
                 cg = v.depth ? 1 : ci;
        Samples x = signal(ci * h * w, 1), weights = signal(co * cg * v.kh * v.kw, 4);
        Case c(v.name, width, rows);
        c.tensor(1, ci, h, w, x.data());
        c.tensor(co, cg, v.kh, v.kw, weights.data());
        c.tensor(1, co, oh, ow);
        if (v.depth && v.kh == 3)
            c.op(4, {0, 1}, 2, {ci, h, w, v.step, ph, oh, ow, 1});
        else
            c.op(3, {0, 1}, 2, {1, ci, h, w, co, v.kh, v.kw, v.step, v.step, ph, pw, v.depth ? ci : 1});
        for (unsigned r = 0; r < co; ++r)
            for (unsigned y = 0; y < oh; ++y)
                for (unsigned j = 0; j < ow; ++j) {
                    float sum = 0;
                    for (unsigned i = 0; i < cg; ++i)
                        for (unsigned dy = 0; dy < v.kh; ++dy)
                            for (unsigned dx = 0; dx < v.kw; ++dx) {
                                unsigned yy = y * v.step + dy - ph, xx = j * v.step + dx - pw;
                                if (yy < h && xx < w)
                                    sum += float(x[((v.depth ? r : i) * h + yy) * w + xx]) *
                                           weights[((r * cg + i) * v.kh + dy) * v.kw + dx];
                            }
                    c.expected.push_back(sum);
                }
        if (int rc = c.run(invoke, hmx)) return rc;
        if (!v.depth && v.kh == 3) {
            Samples ig3(3 * 1024);
            for (unsigned o = 0; o < co; ++o)
                for (unsigned i = 0; i < ci; ++i)
                    for (unsigned y = 0; y < 3; ++y)
                        for (unsigned j = 0; j < 3; ++j)
                            ig3[y * 1024 + (o / 2) * 64 + (i * 4 + j) * 2 + o % 2] =
                                weights[((o * ci + i) * 3 + y) * 3 + j];
            Case g("ig3", w, rows);
            g.tensor(1, ci, h, w, x.data());
            g.tensor(co, ci, 3, 3, ig3.data(), 0, unsigned(2 * ig3.size()));
            g.tensor(1, co, h, w);
            g.op(3, {0, 1}, 2, {1, ci, h, w, co, 3, 3, 1, 1, 1, 1, 1}, 0, 0x8080);
            g.expected = c.expected;
            if (int rc = g.run(invoke, hmx)) return rc;
        }
    }
    return 0;
}

template <class Invoke> int vectors(Invoke &invoke, unsigned w, unsigned rows) {
    unsigned count = rows * w;
    Samples x = signal(count), b = signal(rows, 3);
    static constexpr const char *names[] = {"identity", "relu",      "relu6", "silu", "gelu",
                                            "sigmoid",  "hardswish", "tanh",  "neg",  "abs",
                                            "sqrt",     "rsqrt",     "exp"};
    for (unsigned act = 0; act < 13; ++act) {
        Samples a = x;
        if (act == 10 || act == 11)
            for (auto &v : a) v = std::fabs(float(v)) + .125f;
        Case c(names[act], w, rows);
        c.tensor(1, rows, 1, w, a.data());
        c.tensor(1, rows, 1, w);
        c.op(6, {0}, 1, {act}, uint16_t(act));
        for (float v : a) c.expected.push_back(activation(v, act));
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned mode = 0; mode <= 4; ++mode) {
        const char *labels[] = {"add", "sub-scalar", "mul-channel", "div-last", "broadcast4"};
        Case c(labels[mode], w, rows);
        Samples y = signal(mode == 0 ? count : mode == 1 ? 1 : mode == 3 ? w : rows, 4);
        if (mode == 3)
            for (auto &v : y) v += 1;
        c.tensor(1, rows, 1, w, x.data());
        c.tensor(1, mode == 1 || mode == 3 ? 1 : rows, 1, mode == 0 || mode == 3 ? w : 1, y.data());
        c.tensor(1, rows, 1, w);
        c.op(5, {0, 1}, 2, {mode == 4 ? 0 : mode, mode, mode == 3 ? w : rows, w});
        for (unsigned i = 0; i < count; ++i) {
            float v = x[i];
            c.expected.push_back(mode == 0   ? v + y[i]
                                 : mode == 1 ? v - y[0]
                                 : mode == 2 ? v * y[i / w]
                                 : mode == 3 ? v / y[i % w]
                                             : v + y[i / w]);
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (bool inner : {false, true}) {
        Case c(inner ? "softmax-inner" : "softmax-row", w, rows);
        unsigned d = inner ? rows : w, step = inner ? w : 1;
        c.tensor(1, 1, rows, w, x.data());
        c.tensor(1, 1, rows, w);
        c.op(8, {0}, 1, {d, inner ? 1 : rows, step});
        for (unsigned i = 0; i < count; ++i) {
            float sum = 0;
            for (unsigned k = 0; k < d; ++k)
                sum += std::exp(float(x[(inner ? i % w : i / w * w) + k * step]));
            c.expected.push_back(std::exp(float(x[i])) / sum);
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned kind = 0; kind < 3; ++kind) {
        Case c(kind == 0 ? "avg" : kind == 1 ? "max" : "global-avg", w, rows);
        unsigned ow = kind == 2 ? 1 : w - 1, oh = kind == 2 ? 1 : rows - 1;
        c.tensor(1, 1, rows, w, x.data());
        c.tensor(1, 1, oh, ow);
        c.op(9, {0}, 1, {kind, 1, 1, rows, w, 2, 2, 1, 1});
        for (unsigned y = 0; y < oh; ++y)
            for (unsigned j = 0; j < ow; ++j) {
                float v = kind == 1 ? -INFINITY : 0;
                unsigned h = kind == 2 ? rows : 2, width = kind == 2 ? w : 2;
                for (unsigned r = 0; r < h; ++r)
                    for (unsigned k = 0; k < width; ++k) {
                        float a = x[(y + r) * w + j + k];
                        v = kind == 1 ? std::max(a, v) : v + a;
                    }
                c.expected.push_back(kind == 1 ? v : v / (h * width));
            }
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned nearest = 0; nearest < 2; ++nearest) {
        Case c(nearest ? "nearest" : "bilinear", w, rows);
        c.tensor(1, 1, rows, w, x.data());
        c.tensor(1, 1, rows * 2, w * 2);
        c.op(10, {0}, 1, {nearest, 1, 1, rows, w, rows * 2, w * 2});
        for (unsigned y = 0; y < rows * 2; ++y)
            for (unsigned j = 0; j < w * 2; ++j) {
                auto at = [&](int r, int z) {
                    return float(x[std::clamp(r, 0, int(rows) - 1) * w + std::clamp(z, 0, int(w) - 1)]);
                };
                int r = y / 2, z = j / 2, r1 = r + (y % 2 ? 1 : -1), z1 = z + (j % 2 ? 1 : -1);
                c.expected.push_back(
                    nearest ? at(r, z) : (9 * at(r, z) + 3 * at(r1, z) + 3 * at(r, z1) + at(r1, z1)) / 16);
            }
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        Case c(mode == 0 ? "zero-pad" : mode == 1 ? "reflect" : "replicate", w, rows);
        c.tensor(1, 1, rows, w, x.data());
        c.tensor(1, 1, rows, w + 2);
        c.op(20, {0}, 1, {mode, 0, 1, 1, rows, w, 0, 0, 0, 1});
        for (unsigned y = 0; y < rows; ++y) {
            c.expected.push_back(mode ? float(x[y * w + (mode == 1)]) : 0);
            c.expected.insert(c.expected.end(), x.begin() + y * w, x.begin() + (y + 1) * w);
            c.expected.push_back(mode ? float(x[(y + 1) * w - 1 - (mode == 1)]) : 0);
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned mode = 0; mode < 6; ++mode) {
        const char *labels[] = {"concat",         "slice",        "transpose",
                                "depth-to-space", "fp16-to-fp32", "fp32-to-fp16"};
        Case c(labels[mode], w, rows);
        std::vector<float> f(x.begin(), x.end());
        Samples pixel = signal(count * 4);
        if (mode == 0) {
            c.tensor(1, 1, rows, w, x.data());
            c.tensor(1, 1, rows, 1, b.data());
            c.tensor(1, 1, rows, w + 1);
            c.op(11, {0, 1}, 2, {3, rows, 1});
            for (unsigned i = 0; i < rows; ++i) {
                c.expected.insert(c.expected.end(), x.begin() + i * w, x.begin() + (i + 1) * w);
                c.expected.push_back(b[i]);
            }
        } else if (mode == 1) {
            c.tensor(1, 1, rows, w, x.data());
            c.tensor(1, 1, rows, (w + 1) / 2);
            c.op(15, {0}, 1, {1, 1, rows, w, 0, 0, 0, 0, 1, 1, 1, 2});
            for (unsigned i = 0; i < rows; ++i)
                for (unsigned j = 0; j < w; j += 2) c.expected.push_back(x[i * w + j]);
        } else if (mode == 2) {
            c.tensor(1, 1, rows, w, x.data());
            c.tensor(1, 1, w, rows);
            c.op(13, {0}, 1, {1, 1, rows, w, 0, 1, 3, 2});
            for (unsigned j = 0; j < w; ++j)
                for (unsigned i = 0; i < rows; ++i) c.expected.push_back(x[i * w + j]);
        } else if (mode == 3) {
            c.tensor(1, 4, rows, w, pixel.data());
            c.temp(2, rows, w * 2);
            c.tensor(1, 1, rows * 2, w * 2);
            c.op(13, {0}, 1, {2, 2, rows, w, 0, 2, 3, 1});
            c.op(13, {1}, 2, {1, 2, rows, 2 * w, 0, 2, 1, 3});
            for (unsigned i = 0; i < rows * 2; ++i)
                for (unsigned j = 0; j < w * 2; ++j)
                    c.expected.push_back(pixel[((i % 2 * 2 + j % 2) * rows + i / 2) * w + j / 2]);
        } else {
            c.fp32Out = mode == 4;
            if (c.fp32Out)
                c.tensor(1, 1, rows, w, x.data());
            else
                c.tensor(1, 1, rows, w, f.data(), 1);
            c.tensor(1, 1, rows, w, nullptr, c.fp32Out ? 1 : 0);
            c.op(12, {0}, 1, {});
            c.expected = x;
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    return 0;
}

template <class Invoke> int cascade(Invoke &invoke, bool hmx, unsigned width, unsigned rows) {
    // Enough rows to cross a band boundary; the center tap is deliberately
    // offset, so a missing halo or a stale channel plane is observable.
    constexpr unsigned h = 67;
    Samples x = signal(rows * h * width), weights(rows * rows), dw(rows * 9);
    for (unsigned i = 0; i < rows; ++i) {
        weights[i * rows + i] = 1;
        dw[i * 9 + 1] = .5f;
    }
    Case c("cascade", width, rows);
    c.tensor(1, rows, h, width, x.data());
    c.tensor(rows, rows, 1, 1, weights.data());
    c.tensor(rows, 1, 3, 3, dw.data());
    c.temp(rows, h, width);
    c.temp(rows, h, width);
    c.tensor(1, rows, h, width);
    c.op(3, {0, 1}, 3, {1, rows, h, width, rows, 1, 1, 1, 1, 0, 0, 1}, 1);
    c.op(4, {3, 2}, 4, {rows, h, width, 1, 1, h, width, 1});
    c.op(3, {4, 1}, 5, {1, rows, h, width, rows, 1, 1, 1, 1, 0, 0, 1});
    c.ops[0].resv = 0xc003;
    for (unsigned i = 0; i < x.size(); ++i)
        c.expected.push_back(i / width % h ? std::max(0.f, float(x[i - width])) * .5f : 0.f);
    return c.run(invoke, hmx);
}

template <class Invoke> int layouts(Invoke &invoke, bool hmx, unsigned w) {
    constexpr unsigned h = 3, ci = 3, co = 5;
    Samples x = signal(h * ci * w), a = signal(ci * co, 2), b = signal(ci * co, 6);
    Samples packedA(1024), packedB(1024);
    for (unsigned i = 0; i < co; ++i)
        for (unsigned k = 0; k < ci; ++k) {
            packedA[(i / 2) * 64 + 2 * k + i % 2] = a[i * ci + k];
            packedB[(i / 2) * 64 + 2 * k + i % 2] = b[k * co + i];
        }
    for (bool row : {false, true}) {
        Case c(row ? "tile-row" : "tile-flat", w, co);
        c.tensor(1, ci, h, w, x.data());
        c.tensor(co, ci, 1, 1, packedA.data(), 0, 2048);
        c.tensor(ci, co, 1, 1, packedB.data(), 4, 2048);
        c.arena = (row ? h * ((w + 31) / 32) : ((h * w + 31) / 32)) * 2048;
        c.tensors.push_back({1, 6, 0, 0, c.arena, {1, co, h, w}});
        c.tensor(1, ci, h, w);
        uint16_t rowFlag = row ? X1E_NPU_CONV_FLAG_TILE_ROW : 0;
        c.op(3, {0, 1}, 3, {1, ci, h, w, co, 1, 1, 1, 1, 0, 0, 1}, 0,
             X1E_NPU_CONV_FLAG_A_PREPACKED | rowFlag);
        c.op(3, {3, 2}, 4, {1, co, h, w, ci, 1, 1, 1, 1, 0, 0, 1}, 0, rowFlag);
        for (unsigned k = 0; k < ci; ++k)
            for (unsigned j = 0; j < h * w; ++j) {
                float value = 0;
                for (unsigned i = 0; i < co; ++i) {
                    float tmp = 0;
                    for (unsigned l = 0; l < ci; ++l) tmp += float(a[i * ci + l]) * x[l * h * w + j];
                    value += float((__fp16)tmp) * b[k * co + i];
                }
                c.expected.push_back(value);
            }
        if (int rc = c.run(invoke, hmx)) return rc;
    }
    Case c("kw-padded-asymmetric", w, ci);
    Samples wt(ci * 4);
    for (unsigned i = 0; i < ci; ++i) {
        wt[i * 4] = .5f;
        wt[i * 4 + 1] = .25f;
        wt[i * 4 + 2] = -.125f;
    }
    c.tensor(1, ci, h, w, x.data());
    c.tensor(ci, 1, 1, 4, wt.data());
    c.tensor(1, ci, h, w);
    c.op(3, {0, 1}, 2, {1, ci, h, w, ci, 1, 3, 1, 1, 0, 0, ci}, 0,
         X1E_NPU_CONV_FLAG_KW_PADDED | X1E_NPU_CONV_FLAG_EXPLICIT_HW);
    for (unsigned i = 0; i < x.size(); ++i)
        c.expected.push_back(float(x[i]) * .5f + (i % w + 1 < w ? .25f * x[i + 1] : 0) -
                             (i % w + 2 < w ? .125f * x[i + 2] : 0));
    return c.run(invoke, hmx);
}

template <class Invoke> int denseEdges(Invoke &invoke, bool hmx) {
    // >32 K tiles in one dot product. A sparse A keeps the independent
    // oracle exact, including the final partial K and N tiles.
    for (unsigned depth : {1025u, 2048u}) {
        constexpr unsigned rows = 36, cols = 129;
        Samples a(rows * depth), b = signal(depth * cols, 7);
        Case c("gemm-k-edge", cols, rows);
        for (unsigned i = 0; i < rows; ++i) {
            unsigned k = depth - 1 - i * 27;
            a[i * depth + k] = 1;
            c.expected.insert(c.expected.end(), b.begin() + k * cols, b.begin() + (k + 1) * cols);
        }
        c.tensor(1, 1, rows, depth, a.data());
        c.tensor(1, 1, depth, cols, b.data());
        c.tensor(1, 1, rows, cols);
        c.op(1, {0, 1}, 2, {rows, cols, depth});
        if (int rc = c.run(invoke, hmx)) return rc;
    }
    constexpr unsigned n = 385, m = 64, k = 32;
    Samples x = signal(n * k), w(m * k), bias = signal(m, 4);
    Case c("pointwise-packed", n, m);
    for (unsigned i = 0; i < m; ++i) {
        unsigned ci = (i * 5) % k;
        w[(i / 32) * 1024 + (i % 32 / 2) * 64 + 2 * ci + i % 2] = 1;
        for (unsigned j = 0; j < n; ++j)
            c.expected.push_back(std::max(0.f, float(x[ci * n + j]) + bias[i]));
    }
    c.tensor(1, k, 1, n, x.data());
    c.tensor(m, k, 1, 1, w.data());
    c.tensor(1, m, 1, 1, bias.data());
    c.tensor(1, m, 1, n);
    c.op(3, {0, 1, 2}, 3, {1, k, 1, n, m, 1, 1, 1, 1, 0, 0, 1}, 1, X1E_NPU_CONV_FLAG_A_PREPACKED);
    return c.run(invoke, hmx);
}

// Physical NC rows and flat planes can have identical byte lengths.
// Exercise both, through a tile-preserving chain as well as directly.
template <class Invoke>
int tileRows(Invoke &invoke, bool hmx, unsigned n, unsigned h, unsigned w, bool row) {
    constexpr unsigned c = 2;
    const unsigned plane = h * w, nc = n * c;
    Samples x(nc * plane), weights = {1, 0, 0, 1}, sums(nc), means(nc);
    for (unsigned i = 0; i < nc; ++i) {
        float sum = 0;
        for (unsigned j = 0; j < plane; ++j) {
            x[i * plane + j] = float(1 + i + j / w + j % 3);
            sum += x[i * plane + j];
        }
        sums[i] = sum;
        means[i] = sum / plane;
    }
    Case g(row ? "nc-row-reduce" : "nc-flat-reduce", w, h);
    g.batch = n;
    g.tensor(n, c, h, w, x.data());
    g.tensor(c, c, 1, 1, weights.data());
    unsigned bytes = 2048 * n * (row ? h * ((w + 31) / 32) : (plane + 31) / 32);
    for (unsigned i = 0; i < 4; ++i) {
        g.tensors.push_back({1, X1E_NPU_DTYPE_HMX_TILE_NC, 0, g.arena, bytes, {n, c, h, w}});
        g.arena += bytes;
    }
    g.op(3, {0, 1}, 2, {n, c, h, w, c, 1, 1, 1, 1, 0, 0, 1}, 0,
         X1E_NPU_CONV_FLAG_OUT_TILE_NC | (row ? X1E_NPU_CONV_FLAG_TILE_ROW : 0));
    g.output(n, c, 1, 1);
    g.op(9, {2}, 6, {X1E_NPU_POOL_GLOBAL_AVG, n, c, h, w});
    g.expected = means;
    g.op(6, {2}, 3, {}, X1E_NPU_ACT_RELU);
    g.op(5, {2, 3}, 4, {X1E_NPU_BIN_ADD});
    g.op(12, {4}, 5, {});
    g.output(n, c, 1, 1);
    g.op(17, {5}, 7, {X1E_NPU_RED_SUM, nc, plane, 1});
    for (float v : sums) g.expected.push_back(2 * v);
    g.output(n, c, 1, 1);
    g.op(17, {5}, 8, {X1E_NPU_RED_MEAN, nc, plane, 1});
    for (float v : means) g.expected.push_back(2 * v);
    g.output(n, c, h, w);
    // Consumer has no TILE_ROW flag of its own.
    g.op(3, {5, 1}, 9, {n, c, h, w, c, 1, 1, 1, 1, 0, 0, 1}, 0, X1E_NPU_CONV_FLAG_IN_TILE_NC);
    for (float v : x) g.expected.push_back(2 * v);
    if (n == 1) {
        // A matrix product reads its logical columns through the input
        // pitch, then emits a new compact NC plane.
        unsigned flat = 2048 * ((plane + 31) / 32);
        g.tensors.push_back({1, X1E_NPU_DTYPE_HMX_TILE_NC, 0, g.arena, flat, {1, c, h, w}});
        g.arena += flat;
        g.op(1, {1, 5}, 10, {c, plane, c});
        g.output(1, c, 1, 1);
        g.op(17, {10}, 11, {X1E_NPU_RED_SUM, c, plane, 1});
        for (float v : sums) g.expected.push_back(2 * v);
    }
    return g.run(invoke, hmx);
}

template <class Invoke> int visibleCascade(Invoke &invoke, bool hmx, unsigned n, unsigned h, unsigned w) {
    Samples x(n * h * w), pw = {2}, dw(9);
    dw[4] = 3;
    for (unsigned i = 0; i < x.size(); ++i) x[i] = 1 + i % 7;
    Case g("cascade-visible", w, h);
    g.batch = n;
    g.tensor(n, 1, h, w, x.data());
    g.tensor(1, 1, 1, 1, pw.data());
    g.tensor(1, 1, 3, 3, dw.data());
    for (unsigned hint : {0xc001u, 0xc002u, 0xc003u}) {
        uint16_t input = 0;
        float scale = 1;
        auto stage = [&](bool depth) {
            uint16_t dst = uint16_t(g.tensors.size());
            g.output(n, 1, h, w);
            if (depth)
                g.op(4, {input, 2}, dst, {1, h, w, 1, 1, h, w, n});
            else
                g.op(3, {input, 1}, dst, {n, 1, h, w, 1, 1, 1, 1, 1, 0, 0, 1});
            if (!input) g.ops.back().resv = hint;
            input = dst;
            scale *= depth ? 3 : 2;
            for (float v : x) g.expected.push_back(scale * v);
        };
        if (hint & 1) stage(false);
        stage(true);
        if (hint & 2) stage(false);
    }
    return g.run(invoke, hmx);
}

template <class Invoke>
int paddedPointwise(Invoke &invoke, bool hmx, unsigned n, unsigned h, unsigned w, bool packed) {
    constexpr unsigned ci = 2, co = 4;
    Samples x = signal(n * ci * h * w, 2), weights(packed ? 1024 : co * ci * 2);
    for (unsigned r = 0; r < co; ++r)
        for (unsigned k = 0; k < ci; ++k)
            weights[packed ? (r / 2) * 64 + 4 * k + r % 2 : 2 * (r * ci + k)] = r + k + 1;
    Case g(packed ? "kw1-padded-packed" : "kw1-padded", w, h);
    g.batch = n;
    g.tensor(n, ci, h, w, x.data());
    g.tensor(co, ci, 1, 2, weights.data(), 0, unsigned(weights.size() * 2));
    g.tensor(n, co, h, w);
    g.op(3, {0, 1}, 2, {n, ci, h, w, co, 1, 1, 1, 1, 0, 0, 1}, 0,
         X1E_NPU_CONV_FLAG_KW_PADDED | (packed ? X1E_NPU_CONV_FLAG_A_PREPACKED : 0));
    for (unsigned b = 0; b < n; ++b)
        for (unsigned r = 0; r < co; ++r)
            for (unsigned j = 0; j < h * w; ++j) {
                unsigned i = b * ci * h * w + j;
                g.expected.push_back(float(r + 1) * x[i] + float(r + 2) * x[i + h * w]);
            }
    return g.run(invoke, hmx);
}

template <class Invoke> int layoutRegressions(Invoke &invoke, bool hmx) {
    for (unsigned n : {1u, 2u, 3u})
        for (unsigned h : {1u, 2u, 3u})
            for (unsigned w : {15u, 16u, 17u, 31u, 32u, 33u}) {
                for (bool row : {false, true})
                    if (int rc = tileRows(invoke, hmx, n, h, w, row)) return rc;
                if (int rc = visibleCascade(invoke, hmx, n, h, w)) return rc;
                for (bool packed : {false, true})
                    if (int rc = paddedPointwise(invoke, hmx, n, h, w, packed)) return rc;
            }
    return 0;
}

// Compare implicit row bands and compacted dilated taps against a direct
// spatial convolution. Poison physical padding: it is not part of the dot.
template <class Invoke> int spatialEdges(Invoke &invoke, bool hmx) {
    struct Shape {
        unsigned width, height, ci, co, groups, stride, dilation;
        bool ig3;
    };
    constexpr Shape shapes[] = {{48, 48, 16, 32, 1, 1, 1, true}, {5, 4, 3, 35, 1, 1, 1, true},
                                {1, 5, 4, 6, 2, 1, 1, false},   {39, 11, 6, 10, 2, 2, 1, false},
                                {79, 9, 8, 33, 1, 2, 2, false}, {16, 13, 4, 7, 1, 1, 8, false}};
    for (auto [w, h, ci, co, groups, step, d, ig3] : shapes) {
        unsigned oh = (h + step - 1) / step, ow = (w + step - 1) / step, cg = ci / groups;
        unsigned kernel = 2 * d + 1, pitch = kernel + 1;
        unsigned mt = (co + 31) / 32, kt = (cg * (ig3 ? 1 : kernel) * pitch + 31) / 32;
        Samples x = signal(h * w * ci), w9 = signal(co * cg * 9, 3), bias = signal(co, 7);
        Samples packed((ig3 ? 3 : 1) * mt * kt * 1024, 7);
        Case c(ig3 ? "ig3-band" : "spatial-packed", w, h);
        for (unsigned r = 0; r < co; ++r) {
            for (unsigned i = 0; i < cg; ++i)
                for (unsigned y = 0; y < kernel; ++y)
                    for (unsigned j = 0; j < kernel; ++j) {
                        unsigned k = (ig3 ? i : i * kernel + y) * pitch + j;
                        unsigned tile = ((ig3 ? y * mt : 0) + r / 32) * kt + k / 32;
                        packed[tile * 1024 + (r % 32 / 2) * 64 + 2 * (k % 32) + r % 2] =
                            (y % d || j % d) ? 0 : w9[(r * cg + i) * 9 + y / d * 3 + j / d];
                    }
            for (unsigned y = 0; y < oh; ++y)
                for (unsigned j = 0; j < ow; ++j) {
                    float sum = bias[r];
                    for (unsigned i = 0; i < cg; ++i)
                        for (unsigned k = 0; k < 9; ++k) {
                            unsigned iy = y * step + k / 3 * d - d, ix = j * step + k % 3 * d - d;
                            unsigned ch = r / (co / groups) * cg + i;
                            if (iy < h && ix < w)
                                sum += float(x[(ch * h + iy) * w + ix]) * w9[(r * cg + i) * 9 + k];
                        }
                    c.expected.push_back(sum);
                }
        }
        c.tensor(1, ci, h, w, x.data());
        c.tensor(co, cg, kernel, kernel, packed.data(), 0, unsigned(packed.size() * 2));
        c.tensor(1, co, 1, 1, bias.data());
        c.tensor(1, co, oh, ow);
        c.op(3, {0, 1, 2}, 3, {1, ci, h, w, co, kernel, kernel, step, step, d, d, groups}, 0,
             X1E_NPU_CONV_FLAG_A_PREPACKED | (ig3 ? X1E_NPU_CONV_FLAG_IG3 : 0));
        if (int rc = c.run(invoke, hmx)) return rc;
    }
    // The 32-wide depthwise path handles two rows per vector. Include
    // odd heights, both vertical edges, and a channel off the dilation grid.
    for (unsigned d : {2u, 4u, 8u}) {
        constexpr unsigned h = 19, w = 32, channels = 7;
        unsigned side = 2 * d + 1;
        Samples x = signal(channels * h * w), bias = signal(channels, 5);
        Samples weights(channels * side * side), taps = signal(channels * 9, 4);
        Case c("dilated-depth", w, side);
        for (unsigned ch = 0; ch < channels; ++ch) {
            for (unsigned k = 0; k < 9; ++k)
                weights[ch * side * side + d * (k / 3 * side + k % 3)] = taps[ch * 9 + k];
            if (!ch) weights[1] = .25f;
            for (unsigned y = 0; y < h; ++y)
                for (unsigned j = 0; j < w; ++j) {
                    float v = bias[ch];
                    for (unsigned r = 0; r < side; ++r)
                        for (unsigned k = 0; k < side; ++k) {
                            unsigned iy = y + r - d, ix = j + k - d;
                            if (iy < h && ix < w)
                                v += float(x[(ch * h + iy) * w + ix]) * weights[(ch * side + r) * side + k];
                        }
                    c.expected.push_back(std::clamp(v, 0.f, 6.f));
                }
        }
        c.tensor(1, channels, h, w, x.data());
        c.tensor(channels, 1, side, side, weights.data());
        c.tensor(1, channels, 1, 1, bias.data());
        c.tensor(1, channels, h, w);
        c.op(3, {0, 1, 2}, 3, {1, channels, h, w, channels, side, side, 1, 1, d, d, channels}, 2);
        if (int rc = c.run(invoke, hmx)) return rc;
    }
    // Rounding the product first would give 2^-9 instead of 3 * 2^-11.
    for (bool rows : {true, false}) {
        constexpr unsigned m = 3, n = 65, k = 32;
        Samples a(m * k), b(k * n, 1.5f), bias(rows ? m : n, -1.5f);
        for (unsigned i = 0; i < m; ++i) a[i * k + i] = 1 + 0x1p-10f;
        Case c(rows ? "cancel-row" : "cancel-col", n, m);
        c.tensor(1, 1, m, k, a.data());
        c.tensor(1, 1, k, n, b.data());
        c.tensor(1, 1, 1, unsigned(bias.size()), bias.data());
        c.tensor(1, 1, m, n);
        c.op(1, {0, 1, 2}, 3, {m, n, k, unsigned(rows)});
        c.expected.assign(m * n, 3 * 0x1p-11f);
        if (int rc = c.run(invoke, hmx)) return rc;
    }
    return 0;
}

template <class Invoke> int imageEdges(Invoke &invoke) {
    for (unsigned channels : {3u, 4u, 10u, 21u, 32u}) {
        constexpr unsigned w = 67, h = 5, n = 2, pixels = h * w;
        Samples planes = signal(n * channels * pixels, 11), pixelsIn(planes.size());
        // Distinct bytes in both halves catch byte-bank and lane swaps.
        for (unsigned c = 0; c < channels; ++c)
            for (unsigned x = 0; x < 32; ++x) {
                auto *raw = reinterpret_cast<uint8_t *>(planes.data() + c * pixels + x);
                raw[0] = (c * 32 + x) % 120 + 1;
                raw[1] = 120 - (c * 32 + x) % 120;
            }
        for (unsigned b = 0; b < n; ++b)
            for (unsigned c = 0; c < channels; ++c)
                for (unsigned x = 0; x < pixels; ++x)
                    pixelsIn[(b * pixels + x) * channels + c] = planes[(b * channels + c) * pixels + x];
        Case a("to-pixels", w, channels);
        a.tensor(n, channels, h, w, planes.data());
        a.tensor(n, h, w, channels);
        a.op(13, {0}, 1, {n, channels, h, w, 0, 2, 3, 1});
        a.expected = pixelsIn;
        if (int rc = a.run(invoke, false)) return rc;
        Case b("to-planes", w, channels);
        b.tensor(n, h, w, channels, pixelsIn.data());
        b.tensor(n, channels, h, w);
        b.op(13, {0}, 1, {n, h, w, channels, 0, 3, 1, 2});
        b.expected = planes;
        if (int rc = b.run(invoke, false)) return rc;
    }
    {
        constexpr unsigned rows = 137;
        Samples a = signal(rows * 4), b = signal(rows * 2, 4), d = signal(rows * 10, 1);
        Case c("concat-channels", 16, rows);
        c.tensor(1, 1, rows, 4, a.data());
        c.tensor(1, 1, rows, 2, b.data());
        c.tensor(1, 1, rows, 10, d.data());
        c.tensor(1, 1, rows, 16);
        c.op(11, {0, 1, 2}, 3, {3, rows, 1});
        for (unsigned i = 0; i < rows; ++i) {
            c.expected.insert(c.expected.end(), a.begin() + i * 4, a.begin() + (i + 1) * 4);
            c.expected.insert(c.expected.end(), b.begin() + i * 2, b.begin() + (i + 1) * 2);
            c.expected.insert(c.expected.end(), d.begin() + i * 10, d.begin() + (i + 1) * 10);
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    {
        constexpr unsigned inner = 128, d = 21;
        Samples x = signal(d * inner);
        Case c("softmax-21", inner, d);
        c.tensor(1, d, 1, inner, x.data());
        c.tensor(1, d, 1, inner);
        c.op(8, {0}, 1, {d, 1, inner});
        for (unsigned i = 0; i < d * inner; ++i) {
            double sum = 0;
            for (unsigned k = 0; k < d; ++k) sum += std::exp(double(x[k * inner + i % inner]));
            c.expected.push_back(std::exp(double(x[i])) / sum);
        }
        if (int rc = c.run(invoke, false)) return rc;
    }
    {
        constexpr unsigned n = 135;
        Samples x = signal(n * 2, 7);
        Case c("softmax-pairs", 2, n);
        c.tensor(1, 1, n, 2, x.data());
        c.tensor(1, 1, n, 2);
        c.op(8, {0}, 1, {2, n, 1});
        for (unsigned i = 0; i < n * 2; ++i)
            c.expected.push_back(1. / (1. + std::exp(double(x[i ^ 1]) - x[i])));
        if (int rc = c.run(invoke, false)) return rc;
    }
    for (unsigned align : {0u, 1u}) {
        constexpr unsigned w = 79, h = 7;
        unsigned ow = align ? 37 : 237, oh = align ? 4 : 21;
        Samples x = signal(h * w, 2);
        // Keep the interpolation oracle away from cancellation at zero.
        for (auto &v : x) v += 1;
        Case c("bilinear-arbitrary", ow, oh);
        c.tensor(1, 1, h, w, x.data());
        c.tensor(1, 1, oh, ow);
        c.op(10, {0}, 1, {0, 1, 1, h, w, oh, ow, align});
        for (unsigned i = 0; i < oh; ++i)
            for (unsigned j = 0; j < ow; ++j) {
                double y = align ? double(i) * (h - 1) / (oh - 1) : (i + .5) * h / oh - .5;
                double z = align ? double(j) * (w - 1) / (ow - 1) : (j + .5) * w / ow - .5;
                y = std::clamp(y, 0., double(h - 1));
                z = std::clamp(z, 0., double(w - 1));
                unsigned r = unsigned(y), col = unsigned(z);
                auto horizontal = [&](unsigned row) {
                    return (1 - (z - col)) * x[row * w + col] +
                           (z - col) * x[row * w + std::min(col + 1, w - 1)];
                };
                c.expected.push_back((1 - (y - r)) * horizontal(r) +
                                     (y - r) * horizontal(std::min(r + 1, h - 1)));
            }
        if (int rc = c.run(invoke, false)) return rc;
    }
    return 0;
}

template <class Invoke> int cases(Invoke &invoke, bool hmx) {
    if (!hmx)
        if (int rc = imageEdges(invoke)) return rc;
    // 32x32 matrix tiles, 64 FP16 lanes, six vector contexts.
    constexpr unsigned sizes[][2] = {{31, 5}, {32, 6}, {33, 7}, {63, 5}, {64, 6}, {65, 7}, {129, 13}};
    for (auto &s : sizes) {
        if (int rc = matrices(invoke, hmx, s[0], s[1])) return rc;
        if (s[0] <= 33) {
            if (int rc = cascade(invoke, hmx, s[0], s[1])) return rc;
            if (int rc = layouts(invoke, hmx, s[0])) return rc;
        }
        if (!hmx)
            if (int rc = vectors(invoke, s[0], s[1])) return rc;
    }
    if (int rc = denseEdges(invoke, hmx)) return rc;
    if (!hmx) {
        // 4x half-pixel interpolation, including both clamped edges and
        // a one-pixel tail following two complete SIMD output vectors.
        constexpr unsigned w = 33, h = 3;
        Samples x = signal(w * h, 5);
        Case c("bilinear4", w, h);
        c.tensor(1, 1, h, w, x.data());
        c.tensor(1, 1, 4 * h, 4 * w);
        c.op(10, {0}, 1, {0, 1, 1, h, w, 4 * h, 4 * w});
        for (int i = 0; i < int(4 * h); ++i)
            for (int j = 0; j < int(4 * w); ++j) {
                float y = std::clamp((i + .5f) * .25f - .5f, 0.f, float(h - 1));
                float z = std::clamp((j + .5f) * .25f - .5f, 0.f, float(w - 1));
                unsigned r = unsigned(y), t = unsigned(z);
                auto horizontal = [&](unsigned row) {
                    return (1 - (z - t)) * x[row * w + t] + (z - t) * x[row * w + std::min(t + 1, w - 1)];
                };
                c.expected.push_back((1 - (y - r)) * horizontal(r) +
                                     (y - r) * horizontal(std::min(r + 1, h - 1)));
            }
        if (int rc = c.run(invoke, false)) return rc;
    }
    if (!hmx)
        for (unsigned n : {10239u, 10240u, 10241u}) {
            Samples x = signal(n);
            Case c("thread-boundary", n, 1);
            c.tensor(1, 1, 1, n, x.data());
            c.tensor(1, 1, 1, n);
            c.op(6, {0}, 1, {8}, 8);
            for (float a : x) c.expected.push_back(-a);
            if (int rc = c.run(invoke, false)) return rc;
        }
    if (int rc = layoutRegressions(invoke, hmx)) return rc;
    return spatialEdges(invoke, hmx);
}
} // namespace opd_diag

inline int opd_npu_diagnostics(opd_npu_session *session, bool hmx) {
    auto control = [&](uint32_t cmd, void *data, size_t bytes) {
        opd_npu_input in{&cmd, 4};
        opd_npu_output out{data, bytes};
        return opd_npu_invoke(session, X1E_NPU_SKEL_METHOD_PROF_CTRL, &in, 1, bytes ? &out : nullptr,
                              bytes ? 1 : 0);
    };
    if (control(1, nullptr, 0).domain) return 1;
    auto run = [&](const opd_npu_input *in, unsigned nin, opd_npu_output out, const opd_diag::Case &test,
                   bool matrix, opd_diag::Timing &timing) {
        const unsigned nops = unsigned(test.ops.size());
        auto rc = opd_npu_invoke(session, X1E_NPU_SKEL_METHOD_EXEC_GRAPH, in, nin, &out, 1);
        if (rc.domain) {
            std::fprintf(stderr, "EXEC_GRAPH domain=%d detail=%d\n", rc.domain, rc.detail);
            return rc.domain == OPD_NPU_DSP &&
                           (rc.detail == OPD_NPU_HMX_UNAVAILABLE || rc.detail == OPD_NPU_HVX_UNAVAILABLE ||
                            rc.detail == OPD_NPU_VTCM_UNAVAILABLE)
                       ? 2
                       : 1;
        }
        OpdNpuResult call{};
        if (opd_npu_last_call(session, &call).domain) return 1;
        timing.submit = call.submitUs;
        timing.wake = call.wakeUs;
        uint32_t cmd = OPD_NPU_SESSION_STATS;
        OpdNpuStats stats{};
        opd_npu_input arg{&cmd, 4};
        opd_npu_output result{&stats, sizeof(stats)};
        if (opd_npu_invoke(session, OPD_NPU_METHOD_SESSION, &arg, 1, &result, 1).domain ||
            (matrix && !stats.hmx_ever) ||
            control(OPD_NPU_PROFILE_DETAIL, &timing.profile, sizeof(timing.profile)).domain ||
            timing.profile.count != nops || stats.backend != timing.profile.op[nops - 1].backend)
            return 1;
        timing.dsp = stats.dsp_us;
        for (unsigned j = 0; j < nops; ++j) {
            const auto &entry = timing.profile.op[j];
            bool shortCopy = (entry.opcode == X1E_NPU_GOP_CONCAT || entry.opcode == X1E_NPU_GOP_PAD ||
                              entry.opcode == X1E_NPU_GOP_TRANSPOSE || entry.opcode == X1E_NPU_GOP_SLICE) &&
                             entry.backend == OPD_NPU_BACKEND_SCALAR;
            bool tiledReduction =
                (entry.opcode == X1E_NPU_GOP_POOL || entry.opcode == X1E_NPU_GOP_REDUCE) &&
                test.tensors[test.ops[j].in[0]].dtype == X1E_NPU_DTYPE_HMX_TILE_NC;
            bool product = entry.opcode == X1E_NPU_GOP_GEMM_F16 || entry.opcode == X1E_NPU_GOP_CONV2D_F16 ||
                           entry.opcode == X1E_NPU_GOP_DWCONV3_F16 ||
                           entry.opcode == X1E_NPU_GOP_MATMUL_BATCH;
            unsigned want = tiledReduction      ? OPD_NPU_BACKEND_SCALAR
                            : matrix && product ? OPD_NPU_BACKEND_HMX
                                                : OPD_NPU_BACKEND_HVX;
            if (!shortCopy && entry.backend != want) {
                std::fprintf(stderr, "op%u=%u unexpected backend=%u\n", j, entry.opcode, entry.backend);
                return 1;
            }
            timing.us += entry.us;
        }
        return timing.us == timing.profile.total ? 0 : 1;
    };
    int rc = opd_diag::cases(run, hmx);
    if (rc) return rc;
    return control(0, nullptr, 0).domain ? 1 : 0;
}
