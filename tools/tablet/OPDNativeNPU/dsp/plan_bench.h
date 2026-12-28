// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run a Metal export via the same private, mapped GRAPH_JOB path as the
// daemon. File I/O, CPU comparisons and profile reads are outside wall_us.
#pragma once
#include "../client/opd_npu_client.h"
#include "../daemon/Transport.h"
#include "../daemon/JobInput.h"
#include "phase.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

namespace opd_plans {
using Header = x1e_npu_graph_hdr_t;
using Tensor = x1e_npu_graph_tensor_t;
using Op = x1e_npu_graph_op_t;
constexpr uint32_t planOffset = 64u << 10, region = 1u << 20, limit = 62u << 20;
constexpr unsigned maxOps = 2048;

struct Sample {
    uint64_t wall;
    OpdNpuResult transport;
    OpdNpuStats stats;
    OpdPhase phase[maxOps];
    struct {
        uint32_t count, total;
        OpdNpuOpProfile ops[maxOps];
    } profile;
};

inline bool readExact(const std::string &path, void *dst, size_t bytes) {
    std::ifstream in(path, std::ios::binary);
    if (in.read(static_cast<char *>(dst), bytes) && in.peek() == EOF) return true;
    std::fprintf(stderr, "FAIL missing or wrong length: %s (expected %zu bytes)\n", path.c_str(), bytes);
    return false;
}

struct Plan {
    OpdNpuInvokeIn req{};
    uint32_t constants = 0, scratch = 0;
    std::vector<Op> ops;
    std::vector<uint8_t> job;
    std::vector<Tensor> tensors;
    struct Output {
        unsigned span;
        std::vector<__fp16> reference;
        const __fp16 *actual;
    };
    std::vector<Output> outputs;

    bool load(const std::string &path, uint8_t *base, bool hvx) {
        std::ifstream desc(path + ".spans");
        std::vector<opd_npu_span> spans;
        while (desc >> std::ws && !desc.eof()) {
            uint64_t use, offset, bytes;
            if (!(desc >> use >> offset >> bytes) || spans.size() == OPD_NPU_MAX_ARGS - 1 ||
                (use != OPD_NPU_SPAN_IN && use != OPD_NPU_SPAN_OUT && use != OPD_NPU_SPAN_CONST &&
                 use != OPD_NPU_SPAN_SCRATCH) ||
                (offset & 127) || !bytes || offset >= limit - region || bytes > limit - region - offset)
                return false;
            for (auto &s : spans)
                if (offset < s.offset + s.bytes && s.offset < offset + bytes) return false;
            spans.push_back({0, uint32_t(offset), uint32_t(bytes), uint32_t(use)});
        }
        if (!desc.eof() || spans.empty()) return false;
        std::ifstream plan(path + ".plan", std::ios::binary);
        Header h{};
        if (!plan.read(reinterpret_cast<char *>(&h), sizeof(h)) || h.magic != X1E_NPU_GRAPH_MAGIC ||
            h.version != 1 || !h.n_tensors || h.n_tensors > 2048 || !h.n_ops || h.n_ops > maxOps || h.flags)
            return false;
        if (hvx) h.flags = OPD_NPU_GRAPH_FORCE_HVX;
        tensors.resize(h.n_tensors);
        ops.resize(h.n_ops);
        const size_t tbytes = tensors.size() * sizeof(Tensor), obytes = ops.size() * sizeof(Op);
        if (!plan.read(reinterpret_cast<char *>(tensors.data()), tbytes) ||
            !plan.read(reinterpret_cast<char *>(ops.data()), obytes) || plan.peek() != EOF)
            return false;
        bool referenced[OPD_NPU_MAX_ARGS]{};
        for (const auto &t : tensors) {
            if (t.loc == X1E_NPU_TLOC_VTCM_ARENA) continue;
            if (t.loc != X1E_NPU_TLOC_EXT_BUF || !t.ext_idx || t.ext_idx > spans.size()) return false;
            referenced[t.ext_idx] = true;
        }
        opd_npu_span ordered[OPD_NPU_MAX_ARGS - 1]{};
        unsigned mapped[OPD_NPU_MAX_ARGS]{}, next = 1, nin = 0;
        // Keep original span numbers for filenames. The sealed invocation
        // instead requires inputs, private scratch, then all visible results.
        for (unsigned pass = 0; pass < 3; ++pass) {
            for (unsigned i = 0; i < spans.size(); ++i) {
                const auto &s = spans[i];
                unsigned kind = s.use == OPD_NPU_SPAN_OUT ? 2 : s.use == OPD_NPU_SPAN_SCRATCH ? 1 : 0;
                if (pass != kind || (s.use == OPD_NPU_SPAN_SCRATCH && !referenced[i + 1])) continue;
                mapped[i + 1] = next;
                ordered[next - 1] = s;
                req.args[next] = {region + s.offset, s.bytes};
                const auto prefix = path + "." + std::to_string(i + 1);
                uint8_t *ptr = base + region + s.offset;
                if (!pass) {
                    if (!readExact(prefix + ".bin", ptr, s.bytes)) return false;
                    if (s.use == OPD_NPU_SPAN_CONST) constants |= 1u << next;
                } else {
                    std::memset(ptr, 0, s.bytes);
                    if (s.use == OPD_NPU_SPAN_SCRATCH)
                        scratch |= 1u << next;
                    else {
                        if (s.bytes % 2) return false;
                        Output output{i + 1, std::vector<__fp16>(s.bytes / 2),
                                      reinterpret_cast<const __fp16 *>(ptr)};
                        if (!readExact(prefix + ".ref", output.reference.data(), s.bytes)) return false;
                        outputs.push_back(std::move(output));
                    }
                }
                ++next;
            }
            if (!pass) nin = next;
        }
        if (outputs.empty() || nin <= 1) return false;
        uint32_t found = 0;
        for (auto &t : tensors) {
            if (t.loc == X1E_NPU_TLOC_VTCM_ARENA) continue;
            t.ext_idx = mapped[t.ext_idx];
            const auto bytes = req.args[t.ext_idx].bytes;
            if (!t.byte_size || t.byte_offset >= bytes || t.byte_size > bytes - t.byte_offset) return false;
            if (ordered[t.ext_idx - 1].use == OPD_NPU_SPAN_OUT) {
                if (t.dtype != X1E_NPU_DTYPE_FP16 || t.byte_size != bytes) return false;
                found |= 1u << t.ext_idx;
            }
        }
        job.resize(sizeof(h) + tbytes + obytes);
        auto *p = job.data();
        std::memcpy(p, &h, sizeof(h));
        std::memcpy(p + sizeof(h), tensors.data(), tbytes);
        std::memcpy(p + sizeof(h) + tbytes, ops.data(), obytes);
        if (!npud::sealJob(job, ordered, nin, next - nin, unsigned(outputs.size()))) return false;
        req.args[0] = {planOffset, uint32_t(job.size())};
        req.sc = X1E_NPU_SCALARS_MAKE(OPD_NPU_METHOD_GRAPH_JOB, nin, next - nin + 1);
        req.timeoutMs = 15000;
        return unsigned(__builtin_popcount(found)) == outputs.size();
    }

    static bool compare(const char *name, const Output &output) {
        const auto &[span, reference, actual] = output;
        double xx = 0, yy = 0, xy = 0, error = 0, peak = 0;
        size_t worst = 0;
        for (size_t i = 0; i < reference.size(); ++i) {
            double x = reference[i], y = actual[i];
            if (!std::isfinite(x) || !std::isfinite(y)) {
                std::printf("FAIL %s span=%u nonfinite index=%zu ref=%g dsp=%g\n", name, span, i, x, y);
                return false;
            }
            xx += x * x;
            yy += y * y;
            xy += x * y;
            error += (x - y) * (x - y);
            if (std::abs(x - y) > peak) {
                peak = std::abs(x - y);
                worst = i;
            }
        }
        const double cosine = xx && yy ? xy / std::sqrt(xx * yy) : double(xx == yy);
        const double l2 = xx ? std::sqrt(error / xx) : (error ? INFINITY : 0);
        bool pass = cosine >= .9995 && l2 <= .01;
        std::printf("%s %s span=%u count=%zu cosine=%.8f l2=%.7g max_abs=%.7g index=%zu\n",
                    pass ? "PASS" : "FAIL", name, span, reference.size(), cosine, l2, peak, worst);
        return pass;
    }
};

inline bool control(opd_npu_session *s, uint32_t method, uint32_t cmd, void *data = nullptr, size_t n = 0) {
    opd_npu_input in{&cmd, sizeof(cmd)};
    opd_npu_output out{data, n};
    auto rc = opd_npu_invoke(s, method, &in, 1, data ? &out : nullptr, data ? 1 : 0);
    if (!rc.domain) return true;
    std::fprintf(stderr, "FAIL control method=%u cmd=%u domain=%d detail=%d\n", method, cmd, rc.domain,
                 rc.detail);
    return false;
}

inline const char *opName(const Op &op) {
    switch (op.opcode) {
    case X1E_NPU_GOP_GEMM_F16:
        return "gemm";
    case X1E_NPU_GOP_CONV2D_F16:
        return op.p[5] == 1 && op.p[6] == 1 ? "conv1x1" : "conv2d";
    case X1E_NPU_GOP_DWCONV3_F16:
        return "dw3";
    case X1E_NPU_GOP_BINARY_EW:
        return "binary";
    case X1E_NPU_GOP_SOFTMAX:
        return "softmax";
    case X1E_NPU_GOP_POOL:
        return "pool";
    case X1E_NPU_GOP_RESIZE:
        return "resize";
    case X1E_NPU_GOP_CONCAT:
        return "concat";
    case X1E_NPU_GOP_RESHAPE_CPY:
        return "copy";
    case X1E_NPU_GOP_TRANSPOSE:
        return "transpose";
    case X1E_NPU_GOP_PAD:
        return "pad";
    default:
        return "other";
    }
}

inline int bench(opd_npu_session *s, bool hvx, const char *only) {
    bool correct = true;
    std::vector<const char *> names{"face192", "mobile192", "mobile224", "seg256", "seg512", "sr256",
                                    "sr512", "gemm512", "gemm1024", "gemm2048"};
    if (only) {
        if (!*only || std::strchr(only, '/')) {
            std::fprintf(stderr, "FAIL expected a plan name in metal-plans/\n");
            return 1;
        }
        names = {only};
    }
    for (const char *name : names) {
        Plan p;
        if (!p.load(std::string("metal-plans/") + name, opd_npu_arena(s), hvx)) {
            std::fprintf(stderr, "FAIL %s: invalid Metal export or reference\n", name);
            return 1;
        }
        if (!control(s, X1E_NPU_SKEL_METHOD_PROF_CTRL, 1)) return 1;
        uint8_t *base = opd_npu_arena(s);
        std::vector<Sample> samples(4);
        for (auto &a : samples) {
            const auto begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            std::memcpy(base + planOffset, p.job.data(), p.job.size());
            auto rc = opd_npu_mapped_graph(s, &p.req, &a.transport);
            if (rc.domain) {
                std::fprintf(stderr, "FAIL %s GRAPH_JOB domain=%d detail=%d\n", name, rc.domain, rc.detail);
                return 1;
            }
            // A following control call reuses the private stats area.
            std::memcpy(&a.stats, base + opdJobStats.offset, sizeof(a.stats));
            a.wall = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - begin;
            p.req.constantMask = p.constants;
            p.req.scratchMask = p.scratch;
            if (!control(s, X1E_NPU_SKEL_METHOD_PROF_CTRL, OPD_NPU_PROFILE_DETAIL, &a.profile,
                         8 + p.ops.size() * sizeof(OpdNpuOpProfile)) ||
                !control(s, X1E_NPU_SKEL_METHOD_PROF_CTRL, OPD_PROFILE_PHASES, a.phase,
                         p.ops.size() * sizeof(OpdPhase)))
                return 1;
            uint64_t sum = 0;
            for (unsigned i = 0; i < p.ops.size(); ++i) {
                auto &op = a.profile.ops[i];
                if (op.opcode != p.ops[i].opcode || op.backend < 1 || op.backend > 3 ||
                    (hvx && op.backend == OPD_NPU_BACKEND_HMX)) {
                    std::fprintf(stderr, "FAIL %s op %u profile opcode=%u backend=%u\n", name, i, op.opcode,
                                 op.backend);
                    return 1;
                }
                sum += op.us;
            }
            if (!a.stats.completed || a.stats.backend != a.profile.ops[p.ops.size() - 1].backend ||
                a.profile.count != p.ops.size() || a.profile.total != sum) {
                std::fprintf(stderr, "FAIL %s inconsistent profile\n", name);
                return 1;
            }
        }
        if (!control(s, X1E_NPU_SKEL_METHOD_PROF_CTRL, 0) ||
            !control(s, OPD_NPU_METHOD_SESSION, OPD_NPU_SESSION_IDLE))
            return 1;
        std::sort(samples.begin() + 1, samples.end(),
                  [](const auto &a, const auto &b) { return a.wall < b.wall; });
        const auto &m = samples[2];
        std::printf("PLAN %s mode=%s cold_us=%.1f wall_us=%.1f n=3 submit_us=%u dsp_us=%u wake_us=%u "
                    "ops_us=%u rpc=15 scratch=0x%x\n",
                    name, hvx ? "HVX" : "auto", samples[0].wall / 1e3, m.wall / 1e3, m.transport.submitUs,
                    m.stats.dsp_us, m.transport.wakeUs, m.profile.total, p.scratch);
        for (unsigned i = 0; i < p.ops.size(); ++i) {
            const auto &o = m.profile.ops[i];
            const char *backend = o.backend == OPD_NPU_BACKEND_HVX   ? "HVX"
                                  : o.backend == OPD_NPU_BACKEND_HMX ? "HMX"
                                                                     : "scalar";
            const auto &f = m.phase[i];
            const Op &op = p.ops[i];
            std::printf("OP %s %u %s %s %u us pack=%u hmx=%u unpack=%u join=%u", name, i,
                        opName(op), backend, o.us, f.pack_us, f.hmx_us, f.unpack_us, f.join_us);
            bool dw = op.opcode == X1E_NPU_GOP_DWCONV3_F16;
            if (dw || op.opcode == X1E_NPU_GOP_CONV2D_F16) {
                const auto &a = p.tensors[op.in[0]], &b = p.tensors[op.out];
                unsigned sh = op.p[dw ? 3 : 7], sw = op.p[dw ? 3 : 8];
                std::printf(" shape=%ux%ux%ux%u->%ux%ux%ux%u kernel=%ux%u stride=%ux%u groups=%u",
                            a.dims[0], a.dims[1], a.dims[2], a.dims[3], b.dims[0], b.dims[1],
                            b.dims[2], b.dims[3], dw ? 3 : op.p[5], dw ? 3 : op.p[6], sh ? sh : 1,
                            sw ? sw : 1, dw ? op.p[0] : (op.p[11] ? op.p[11] : 1));
            }
            std::putchar('\n');
        }
        for (const auto &out : p.outputs)
            if (!p.compare(name, out)) correct = false;
    }
    return correct ? 0 : 1;
}
} // namespace opd_plans
