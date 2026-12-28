// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 on-device diagnostics. CPU reference calculations check the DSP output;
// they never replace the requested backend when that backend isn't available.
#include "opd_npu.h"
#include "dsp/diagnostics.h"
#include "dsp/fp_probe.h"
#include "dsp/thread_probe.h"
#include "dsp/plan_bench.h"
#include <unistd.h>

int opd_npu_stress();
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
constexpr int kFailed = 1;
constexpr int kUnsupported = 2;

int failure(const char *stage, opd_npu_status rc) {
    static const char *const domains[] = {"ok", "system", "IOKit", "DSP", "loader", "protocol"};
    const char *domain = domains[rc.domain];
    if (rc.domain == OPD_NPU_SYSTEM && rc.detail == ENODEV)
        fprintf(stderr, "FAIL %s: %s service unavailable (ENODEV=%d); check the tablet's CDSP link and capability query\n",
                stage, OPD_NPU_SERVICE, rc.detail);
    else if (rc.domain == OPD_NPU_SYSTEM)
        fprintf(stderr, "FAIL %s: %s (%d)\n", stage, strerror(rc.detail), rc.detail);
    else
        fprintf(stderr, "FAIL %s: %s=%d (0x%x)\n", stage, domain, rc.detail, static_cast<uint32_t>(rc.detail));
    return kFailed;
}

int inspect() {
    OpdNpuInfo info{};
    auto rc = opd_npu_info(&info);
    if (rc.domain) return failure("driver info", rc);
    printf("%s Opd2515Npu ABI=%u link=%u created=%u client=%u poisoned=%u arena=%u "
           "arch=0x%x hvx128=%u vtcm_page=%u vtcm_count=%u hmx_depth=%u hmx_spatial=%u\n",
           info.poisoned ? "FAIL" : "PASS", info.abi, info.linked, info.created, info.clientId, info.poisoned, info.arenaBytes,
           info.arch, info.hvx128, info.vtcmPage, info.vtcmCount, info.hmxDepth, info.hmxSpatial);
    printf("%s transport starting=%u coherent=%u submitted=%u completed=%u timed_out=%u cancelled=%u\n",
           info.poisoned ? "FAIL" : "PASS", info.starting, info.coherent,
           info.submitted, info.completed, info.timedOut, info.cancelled);
    return info.poisoned ? kFailed : 0;
}

int readSysInfo(opd_npu_session *session, OpdNpuSysInfo &info) {
    const opd_npu_output out{&info, sizeof(info)};
    auto rc = opd_npu_invoke(session, X1E_NPU_SKEL_METHOD_SYS_INFO, nullptr, 0, &out, 1);
    if (rc.domain) return failure("SYS_INFO", rc);
    if (info.abi_version != OPD_NPU_ABI_VERSION || info.tag != OPD_NPU_TAG) {
        fprintf(stderr, "FAIL SYS_INFO: unexpected ABI=0x%x tag=0x%x\n", info.abi_version, info.tag);
        return kFailed;
    }
    return 0;
}

struct Device {
    opd_npu_session *session;
    OpdNpuSysInfo info;

    int compute(const char *name, uint32_t method, uint32_t backend,
                const opd_npu_input *in, unsigned nin, const opd_npu_output *out, unsigned nout) {
        const uint32_t start = info.completed;
        auto rc = opd_npu_invoke(session, method, in, nin, out, nout);
        if (rc.domain == OPD_NPU_DSP && rc.detail == OPD_NPU_HMX_UNAVAILABLE &&
            backend == OPD_NPU_BACKEND_HMX) {
            if (readSysInfo(session, info)) return kFailed;
            fprintf(stderr, "FAIL unsupported %s: HMX unavailable, lock_rc=%d flags=0x%x\n",
                    name, info.hmx_lock_rc, info.matrix_flags);
            return kUnsupported;
        }
        if (rc.domain == OPD_NPU_DSP && (rc.detail == OPD_NPU_HVX_UNAVAILABLE ||
                                         rc.detail == OPD_NPU_VTCM_UNAVAILABLE)) {
            fprintf(stderr, "FAIL unsupported %s: %s unavailable in User PD\n", name,
                    rc.detail == OPD_NPU_HVX_UNAVAILABLE ? "HVX" : "VTCM");
            return kUnsupported;
        }
        if (rc.domain) return failure(name, rc);
        if (readSysInfo(session, info)) return kFailed;
        if (info.completed != start + 1 || info.last_backend != backend) {
            fprintf(stderr, "FAIL %s: backend=%u expected=%u jobs=%u->%u\n",
                    name, info.last_backend, backend, start, info.completed);
            return kFailed;
        }
        return 0;
    }
};

int echo(opd_npu_session *session) {
    const uint32_t nonce = 0x31415926u;
    uint32_t result[4]{};
    const opd_npu_input in{&nonce, sizeof(nonce)};
    const opd_npu_output out{result, sizeof(result)};
    auto rc = opd_npu_invoke(session, X1E_NPU_SKEL_METHOD_ECHO, &in, 1, &out, 1);
    if (rc.domain) return failure("echo", rc);
    if (result[0] != (nonce ^ 0x5a5a1234u)) {
        fprintf(stderr, "FAIL echo: got 0x%x\n", result[0]);
        return kFailed;
    }
    printf("PASS echo value=0x%x\n", result[0]);
    return 0;
}

int vectorAdd(Device &d) {
    constexpr int count = 1024;
    int32_t a[count], b[count], c[count];
    for (int i = 0; i < count; ++i) {
        a[i] = 13 * i - 713;
        b[i] = (i % 37) * 11 - 91;
    }
    const opd_npu_input in[] = {{a, sizeof(a)}, {b, sizeof(b)}};
    const opd_npu_output out{c, sizeof(c)};
    int rc = d.compute("HVX add", X1E_NPU_SKEL_METHOD_HVX_ADD, OPD_NPU_BACKEND_HVX, in, 2, &out, 1);
    if (rc) return rc;
    for (int i = 0; i < count; ++i) {
        if (c[i] != a[i] + b[i]) {
            fprintf(stderr, "FAIL HVX add [%d]: got %d expected %d\n", i, c[i], a[i] + b[i]);
            return kFailed;
        }
    }
    printf("PASS HVX int32 add elements=%d\n", count);
    return 0;
}

// Dyadic input values keep the full reference sum exactly representable in
// binary16. The patterns exercise negative values, channel order and padding.
template<typename T>
int compare(const char *name, const T *actual, const float *expected, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const float a = actual[i];
        if (!std::isfinite(a) || a != expected[i]) {
            fprintf(stderr, "FAIL %s [%zu]: got %.8g expected %.8g\n", name, i, a, expected[i]);
            return kFailed;
        }
    }
    printf("PASS %s elements=%zu\n", name, count);
    return 0;
}

int gemm(Device &d, bool hmx) {
    constexpr unsigned n = 32, size = n * n;
    __fp16 a[size], b[size], c[size];
    float ref[size]{};
    for (int i = 0; i < static_cast<int>(size); ++i) {
        a[i] = ((i * 13 + i / 9) % 9 - 4) * 0.125f;
        b[i] = ((i * 19 + i / 5) % 7 - 3) * 0.25f;
    }
    for (unsigned row = 0; row < n; ++row)
        for (unsigned col = 0; col < n; ++col)
            for (unsigned k = 0; k < n; ++k)
                ref[row * n + col] += static_cast<float>(a[row * n + k]) * b[k * n + col];

    const uint32_t flags = hmx ? X1E_NPU_GEMM_FLAG_FORCE_HMX : X1E_NPU_GEMM_FLAG_FORCE_HVX;
    const uint32_t params[] = {n, n, n, flags};
    const opd_npu_input in[] = {{params, sizeof(params)}, {a, sizeof(a)}, {b, sizeof(b)}};
    const opd_npu_output out{c, sizeof(c)};
    const char *name = hmx ? "HMX FP16 GEMM 32x32x32" : "HVX FP16 GEMM 32x32x32";
    int rc = d.compute(name, X1E_NPU_SKEL_METHOD_GEMM_FP16,
                       hmx ? OPD_NPU_BACKEND_HMX : OPD_NPU_BACKEND_HVX, in, 3, &out, 1);
    return rc ? rc : compare(name, c, ref, size);
}

int vecmat(Device &d) {
    // Non-tile shape, transposed weights and a per-column bias. Reuse these
    // weights to check both the order of interleaved row pairs and zero fill.
    constexpr unsigned n = 35, k = 21;
    __fp16 lhs[k], rhs[n * k], bias[n], result[n], packed[2048];
    float ref[n], tiles[2048]{};
    for (int i = 0; i < static_cast<int>(k); ++i) lhs[i] = (i % 7 - 3) * 0.5f;
    for (int col = 0; col < static_cast<int>(n); ++col) {
        bias[col] = (col % 5 - 2) * 0.125f;
        ref[col] = bias[col];
        for (int row = 0; row < static_cast<int>(k); ++row) {
            rhs[col * k + row] = ((col * 5 + row * 3) % 13 - 6) * 0.25f;
            ref[col] += static_cast<float>(lhs[row]) * rhs[col * k + row];
        }
    }
    const uint32_t params[] = {1, n, k, X1E_NPU_GEMM_FLAG_FORCE_HVX |
                                        X1E_NPU_GEMM_FLAG_TRANSB | X1E_NPU_GEMM_FLAG_HAS_BIAS};
    const opd_npu_input args[] = {{params, sizeof(params)}, {lhs, sizeof(lhs)},
                                  {rhs, sizeof(rhs)}, {bias, sizeof(bias)}};
    const opd_npu_output out{result, sizeof(result)};
    int rc = d.compute("HVX vecmat", X1E_NPU_SKEL_METHOD_VECMAT_FP16, OPD_NPU_BACKEND_HVX,
                       args, 4, &out, 1);
    if (rc) return rc;
    if (compare("HVX FP16 vecmat + bias", result, ref, n)) return kFailed;
    for (unsigned i = 0; i < 2048; ++i) {
        unsigned row = (i % 1024) / 64 * 2 + i % 2;
        unsigned col = i / 1024 * 32 + (i % 64) / 2;
        if (row < k && col < n) tiles[i] = rhs[col * k + row];
    }
    const uint32_t pack[] = {n, k, 1, 0};
    const opd_npu_input source[] = {{pack, sizeof(pack)}, {rhs, sizeof(rhs)}};
    const opd_npu_output dest{packed, sizeof(packed)};
    rc = d.compute("DSP scalar prepack", X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16,
                   OPD_NPU_BACKEND_SCALAR, source, 2, &dest, 1);
    return rc ? rc : compare("DSP scalar FP16 tile packing", packed, tiles, 2048);
}

int quantized(Device &d) {
    // Q4_0 stores the first half of each block in the low nibbles; each
    // column has its own binary16 scale. Reference uses the unpacked integers.
    constexpr int m = 2, n = 4, k = 32;
    uint8_t weights[n][18]{};
    float b[n * k], a[m * k], product[m * n]{}, c[m * n];
    for (int i = 0; i < m * k; ++i) a[i] = (i % 7 - 3) * 0.25f;
    for (int col = 0; col < n; ++col) {
        const __fp16 delta = (col + 1) * 0.125f;
        memcpy(weights[col], &delta, sizeof(delta));
        for (int j = 0; j < k; ++j) {
            int q = (j * 3 + j / 16 * 5 + col) % 16;
            weights[col][2 + j % 16] |= static_cast<uint8_t>(q << (j < 16 ? 0 : 4));
            b[col * k + j] = (q - 8) * static_cast<float>(delta);
            for (int row = 0; row < m; ++row)
                product[row * n + col] += a[row * k + j] * b[col * k + j];
        }
    }
    const uint32_t unpack[] = {n, k, 0, 0};
    const opd_npu_input packed[] = {{unpack, sizeof(unpack)}, {weights, sizeof(weights)}};
    __fp16 half[n * k];
    const opd_npu_output unpacked{half, sizeof(half)};
    int rc = d.compute("Q4 unpack", X1E_NPU_SKEL_METHOD_PACK_Q4_F16, OPD_NPU_BACKEND_SCALAR,
                       packed, 2, &unpacked, 1);
    if (rc) return rc;
    if (compare("DSP scalar Q4 unpack", half, b, n * k)) return kFailed;
    const uint32_t q4[] = {m, n, k, 0};
    const opd_npu_input qargs[] = {{q4, sizeof(q4)}, {a, sizeof(a)}, {weights, sizeof(weights)}};
    const opd_npu_output qout{c, sizeof(c)};
    rc = d.compute("Q4 GEMM", X1E_NPU_SKEL_METHOD_GEMM_Q4_0, OPD_NPU_BACKEND_SCALAR,
                   qargs, 3, &qout, 1);
    if (rc) return rc;
    if (compare("DSP scalar Q4 GEMM", c, product, m * n)) return kFailed;

    const uint32_t w8[] = {m, n, k, OPD_NPU_W8A8_A_IS_U8};
    uint8_t u[m * k];
    int8_t w[k * n];
    float scales[n] = {1, 0.5f, 0.25f, 0.125f}, ref[m * n]{};
    __fp16 result[m * n];
    for (int i = 0; i < m * k; ++i) u[i] = (i * 3) % 11;
    for (int i = 0; i < k * n; ++i) w[i] = (i * 5) % 7 - 3;
    for (int row = 0; row < m; ++row)
        for (int col = 0; col < n; ++col)
            for (int j = 0; j < k; ++j)
                ref[row * n + col] += u[row * k + j] * w[j * n + col] * scales[col];
    const opd_npu_input wargs[] = {{w8, sizeof(w8)}, {u, sizeof(u)}, {w, sizeof(w)}, {scales, sizeof(scales)}};
    const opd_npu_output wout{result, sizeof(result)};
    rc = d.compute("W8A8 GEMM", X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8, OPD_NPU_BACKEND_SCALAR,
                   wargs, 4, &wout, 1);
    return rc ? rc : compare("DSP scalar W8A8 GEMM", result, ref, m * n);
}

int convolution(Device &d, bool depthwise) {
    constexpr int side = 8, channels = 2;
    const int filters = depthwise ? channels : 4;
    const int perGroup = depthwise ? 1 : channels;
    __fp16 input[channels * side * side], weights[4 * channels * 9], output[4 * side * side];
    float ref[4 * side * side]{};
    for (int i = 0; i < channels * side * side; ++i) input[i] = ((i * 3 + 1) % 11 - 5) * 0.125f;
    for (int i = 0; i < filters * perGroup * 9; ++i) weights[i] = ((i * 2) % 7 - 3) * 0.25f;
    for (int c = 0; c < filters; ++c)
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x) {
                float sum = 0;
                for (int j = 0; j < perGroup; ++j)
                    for (int v = 0; v < 3; ++v)
                        for (int u = 0; u < 3; ++u) {
                            int iy = y + v - 1, ix = x + u - 1;
                            if (iy < 0 || iy >= side || ix < 0 || ix >= side) continue;
                            size_t pos = ((depthwise ? c : j) * side + iy) * side + ix;
                            sum += static_cast<float>(input[pos]) * weights[((c * perGroup + j) * 3 + v) * 3 + u];
                        }
                ref[(c * side + y) * side + x] = sum;
            }
    const uint32_t conv[] = {1, channels, side, side, 4, 3, 3, 1, 1, side, side, 0, X1E_NPU_GEMM_FLAG_FORCE_HVX};
    const uint32_t dw[] = {channels, side, side, 1, 1, 0, side, side, X1E_NPU_GEMM_FLAG_FORCE_HVX, 1};
    const size_t count = filters * side * side;
    const opd_npu_input in[] = {{depthwise ? dw : conv, depthwise ? sizeof(dw) : sizeof(conv)},
                                {input, sizeof(input)}, {weights, filters * perGroup * 9 * sizeof(__fp16)}};
    const opd_npu_output out{output, count * sizeof(__fp16)};
    const char *name = depthwise ? "HVX FP16 depthwise 3x3" : "HVX FP16 convolution 3x3";
    int rc = d.compute(name, depthwise ? X1E_NPU_SKEL_METHOD_DWCONV3_FP16 : X1E_NPU_SKEL_METHOD_CONV2D_FP16,
                       OPD_NPU_BACKEND_HVX, in, 3, &out, 1);
    return rc ? rc : compare(name, output, ref, count);
}

int graph(Device &d, bool vtcm) {
    constexpr uint32_t count = 64;
    __fp16 a[count], b[count], result[count], intermediate[count];
    float ref[count], sums[count];
    for (int i = 0; i < static_cast<int>(count); ++i) {
        a[i] = (i - 34) * 0.25f;
        b[i] = ((i * 5) % 17 - 8) * 0.5f;
        sums[i] = static_cast<float>(a[i]) + b[i];
        ref[i] = std::max(sums[i], 0.0f);
    }
    struct Plan {
        x1e_npu_graph_hdr_t header;
        x1e_npu_graph_tensor_t tensors[4];
        x1e_npu_graph_op_t ops[2];
    };
    constexpr uint16_t unused = 0xffff;
    Plan plan{};
    plan.header = {X1E_NPU_GRAPH_MAGIC, 1, 4, 2, vtcm ? 128u : 0u, 0, {0, 0}};
    for (unsigned i = 0; i < 4; ++i)
        plan.tensors[i] = {X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, i + 1, 0, sizeof(a), {1, 1, 8, 8}};
    if (vtcm) {
        plan.tensors[3].loc = X1E_NPU_TLOC_VTCM_ARENA;
        plan.tensors[3].ext_idx = 0;
    }
    plan.ops[0] = {X1E_NPU_GOP_BINARY_EW, 0, 0, 2, {0, 1, unused, unused}, 3, 0, {X1E_NPU_BIN_ADD}};
    plan.ops[1] = {X1E_NPU_GOP_UNARY_ACT, 0, X1E_NPU_ACT_RELU, 1, {3, unused, unused, unused}, 2, 0, {0}};
    const opd_npu_input in[] = {{&plan, sizeof(plan)}, {a, sizeof(a)}, {b, sizeof(b)}};
    const opd_npu_output out[] = {{result, sizeof(result)}, {intermediate, sizeof(intermediate)}};
    const char *name = vtcm ? "HVX graph Add -> ReLU (VTCM)" : "HVX graph Add -> ReLU (DDR)";
    int rc = d.compute(name, X1E_NPU_SKEL_METHOD_EXEC_GRAPH, OPD_NPU_BACKEND_HVX, in, 3, out, vtcm ? 1 : 2);
    if (rc) return rc;
    if (!vtcm && compare("graph intermediate", intermediate, sums, count)) return kFailed;
    return compare(name, result, ref, count);
}

int profiledGraph(Device &d) {
    uint32_t timings[4]{};
    auto control = [&](uint32_t cmd) {
        const opd_npu_input input{&cmd, sizeof(cmd)};
        const opd_npu_output output{timings, sizeof(timings)};
        return opd_npu_invoke(d.session, X1E_NPU_SKEL_METHOD_PROF_CTRL, &input, 1,
                              cmd == 2 ? &output : nullptr, cmd == 2 ? 1 : 0);
    };
    auto status = control(1);
    if (status.domain) return failure("enable profiling", status);
    int rc = graph(d, false);
    if (!rc) {
        status = control(2);
        if (status.domain) rc = failure("read graph timings", status);
    }
    status = control(0);
    if (status.domain) return failure("disable profiling", status);
    if (rc) return rc;
    if (timings[0] != 2 || timings[1] != static_cast<uint64_t>(timings[2]) + timings[3]) {
        fprintf(stderr, "FAIL graph profiling: count=%u total=%u add=%u relu=%u\n",
                timings[0], timings[1], timings[2], timings[3]);
        return kFailed;
    }
    printf("PASS graph profiling: add=%u us relu=%u us\n", timings[2], timings[3]);
    return 0;
}

int run(Device &d, bool hmx) {
    if (readSysInfo(d.session, d.info)) return kFailed;
    const auto &i = d.info;
    printf("PASS DSP ISA=0x%x ABI=0x%x HVX=%u VTCM_KiB=%u resource_status=0x%x flags=0x%x HMX_lock=%d\n",
           i.target_isa, i.abi_version, i.hvx_units, i.vtcm_kib, i.resource_status, i.matrix_flags, i.hmx_lock_rc);
    if (echo(d.session)) return kFailed;
    if (hmx) return gemm(d, true);
    if (int rc = vectorAdd(d)) return rc;
    if (int rc = gemm(d, false)) return rc;
    if (int rc = vecmat(d)) return rc;
    if (int rc = convolution(d, false)) return rc;
    if (int rc = convolution(d, true)) return rc;
    if (int rc = profiledGraph(d)) return rc;
    if (int rc = quantized(d)) return rc;
    if (i.vtcm_kib && (i.matrix_flags & 1u)) return graph(d, true);
    fprintf(stderr, "FAIL unsupported VTCM graph: no VTCM grant from User PD\n");
    return kUnsupported;
}
} // namespace

static int execute(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "info")) return inspect();
    if (argc == 2 && !strcmp(argv[1], "stress")) return opd_npu_stress();
    const bool bench = argc >= 2 && !strcmp(argv[1], "bench");
    const bool plans = bench && (argc == 4 || argc == 5) &&
                       (!strcmp(argv[3], "plans") || !strcmp(argv[3], "plans-hvx"));
    const bool latency = bench && argc == 4 && !strcmp(argv[3], "latency");
    const bool lock = bench && argc == 4 && !strcmp(argv[3], "lock");
    const bool threads = bench && argc == 4 && !strcmp(argv[3], "threads");
    const bool bits = bench && argc == 4 && !strcmp(argv[3], "fp16");
    const bool raw = bench && argc == 4 && (!strcmp(argv[3], "raw") || !strcmp(argv[3], "raw-hmx"));
    if (!(argc == 3 && (bench || !strcmp(argv[1], "test") || !strcmp(argv[1], "hmx"))) &&
        !plans && !latency && !lock && !threads && !bits && !raw && !(bench && argc == 4 && !strcmp(argv[3], "hmx"))) {
        fprintf(stderr, "FAIL usage: opd-npu info | test DSP_DIRECTORY | hmx DSP_DIRECTORY | "
                        "bench DSP_DIRECTORY [hmx|raw|raw-hmx|fp16|threads|lock|latency|plans [NAME]|plans-hvx [NAME]] | stress\n");
        return 64;
    }
    OpdNpuInfo info{};
    auto rc = opd_npu_start(&info);
    for (unsigned i = 0; !rc.domain && info.starting && i < 600; ++i) {
        usleep(100000);
        rc = opd_npu_info(&info);
    }
    if (rc.domain) return failure("CDSP start", rc);
    if (!info.linked || info.poisoned) {
        fprintf(stderr, "FAIL CDSP link=%u starting=%u poisoned=%u (%s)\n",
                info.linked, info.starting, info.poisoned,
                info.poisoned ? "offline until reboot; save rproc cdsp status and use GPU" :
                                "requires 90s uptime, display on");
        return kFailed;
    }
    printf("PASS CDSP arch=0x%x HVX=%u coherent=%u\n", info.arch, info.hvx128, info.coherent);
    opd_npu_session *session = nullptr;
    rc = opd_npu_open(argv[2], &session);
    if (rc.domain) return failure("open User PD", rc);
    Device d{session, {}};
    int result;
    if (plans) result = opd_plans::bench(session, !strcmp(argv[3], "plans-hvx"), argc == 5 ? argv[4] : nullptr);
    else if (latency) result = opd_rates::latency(session);
    else if (lock) result = probeHmxLock(session);
    else if (threads) result = probeThreads(session);
    else if (bits) result = fpProbe(session);
    else if (raw) result = opd_npu_raw_rates(session, !strcmp(argv[3], "raw-hmx"));
    else if (bench) result = opd_npu_diagnostics(session, argc == 4);
    else result = run(d, !strcmp(argv[1], "hmx"));
    const auto cleanup = opd_npu_close(session);
    if (cleanup.domain) return failure("release User PD", cleanup);
    printf("PASS release User PD\n");
    return result;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int rc = execute(argc, argv);
    printf("RESULT %s\n", rc ? "FAIL" : "PASS");
    return rc;
}
