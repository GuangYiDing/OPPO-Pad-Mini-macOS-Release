// SPDX-License-Identifier: BSD-2-Clause-Patent
// Direct administrator diagnostics: wall time includes transport for EMPTY.
// The other rates count operations strictly inside the DSP timed interval.
#pragma once
#include "../opd_npu.h"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <vector>

namespace opd_rates {
inline int failure(const char *stage, opd_npu_status rc) {
    std::fprintf(stderr, "FAIL raw %s domain=%d detail=%d\n", stage, rc.domain, rc.detail);
    return rc.domain == OPD_NPU_DSP &&
                   (rc.detail == OPD_NPU_UNSUPPORTED || rc.detail == OPD_NPU_HMX_UNAVAILABLE ||
                    rc.detail == OPD_NPU_HVX_UNAVAILABLE || rc.detail == OPD_NPU_VTCM_UNAVAILABLE)
               ? 2
               : 1;
}
inline opd_npu_status vote(opd_npu_session *session, uint32_t cmd) {
    opd_npu_input in{&cmd, 4};
    return opd_npu_invoke(session, OPD_NPU_METHOD_SESSION, &in, 1, nullptr, 0);
}
inline int emptyCall(opd_npu_session *session, const char *state) {
    uint32_t empty = OPD_NPU_RAW_EMPTY;
    opd_npu_input input{&empty, sizeof(empty)};
    uint64_t elapsed[31]{};
    uint32_t submit[31]{}, wake[31]{}, combined[31]{};
    for (unsigned i = 0; i < 32; ++i) {
        auto start = std::chrono::steady_clock::now();
        auto rc = opd_npu_invoke(session, OPD_NPU_METHOD_RAW, &input, 1, nullptr, 0);
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (rc.domain) return failure("empty", rc);
        OpdNpuResult last{};
        rc = opd_npu_last_call(session, &last);
        if (rc.domain) return failure("empty timing", rc);
        if (i) {
            elapsed[i - 1] = ns;
            submit[i - 1] = last.submitUs;
            wake[i - 1] = last.wakeUs;
            combined[i - 1] = last.submitUs + last.wakeUs;
        }
    }
    std::sort(elapsed, elapsed + 31);
    for (auto *series : {submit, wake, combined}) std::sort(series, series + 31);
    std::printf("PASS raw empty n=31 median_us=%.3f p95_us=%.3f submit_us=%u submit_p95_us=%u "
                "wake_us=%u wake_p95_us=%u combined_us=%u combined_p95_us=%u wake_zero=%u state=%s\n",
                elapsed[15] / 1e3, elapsed[29] / 1e3, submit[15], submit[29], wake[15], wake[29],
                combined[15], combined[29], unsigned(std::count(wake, wake + 31, 0u)), state);
    return 0;
}
inline int latency(opd_npu_session *session) {
    if (emptyCall(session, "idle")) return 1;
    auto rc = vote(session, OPD_NPU_SESSION_ACTIVE);
    if (rc.domain) return failure("vote-on", rc);
    if (emptyCall(session, "active")) return 1;
    rc = vote(session, OPD_NPU_SESSION_IDLE);
    if (rc.domain) return failure("vote-off", rc);
    return emptyCall(session, "released");
}
inline int rates(opd_npu_session *session, bool hmx) {
    if (emptyCall(session, "idle")) return 1;
    std::vector<uint8_t> ddr(hmx ? 0 : OPD_NPU_RAW_DDR_BYTES);
    static constexpr const char *kindName[] = {"empty",     "vtcm-read", "vtcm-write",  "ddr-read",
                                               "ddr-write", "hvx-fp16",  "hmx-32x32x32"};
    // Both runs use the normal HVX power and lock. Only MIPS/BW differs.
    int status = 0;
    for (unsigned enabled = 0; enabled <= 1; ++enabled) {
        auto rc = vote(session, enabled ? OPD_NPU_SESSION_ACTIVE : OPD_NPU_SESSION_IDLE);
        if (rc.domain) return failure(enabled ? "vote-on" : "vote-off", rc);
        for (unsigned kind = hmx ? OPD_NPU_RAW_HMX : OPD_NPU_RAW_VTCM_READ;
             kind <= unsigned(hmx ? OPD_NPU_RAW_HMX : OPD_NPU_RAW_HVX_FMA); ++kind) {
            for (unsigned threads : {1u, 6u}) {
                if (hmx && threads > 1) continue;
                bool external = kind == OPD_NPU_RAW_DDR_READ || kind == OPD_NPU_RAW_DDR_WRITE;
                uint32_t params[] = {kind, threads};
                opd_npu_input req{params, sizeof(params)};
                OpdNpuRate samples[3]{};
                bool complete = true;
                for (auto &s : samples) {
                    opd_npu_output out[] = {{&s, sizeof(s)}, {ddr.data(), ddr.size()}};
                    rc = opd_npu_invoke(session, OPD_NPU_METHOD_RAW, &req, 1, out, external ? 2 : 1);
                    if (rc.domain) {
                        int result = failure(kindName[kind], rc);
                        if (result == 1) return result; // no more DMA after transport failure
                        status = 2;
                        complete = false;
                        break;
                    }
                    if (s.threads != threads || !s.us || !s.units || !s.check) {
                        std::printf("FAIL raw %s vote=%u requested=%u granted=%u us=%u check=%u\n",
                                    kindName[kind], enabled, threads, s.threads, s.us, s.check);
                        if (s.threads == threads) {
                            if (enabled) vote(session, OPD_NPU_SESSION_IDLE);
                            return 1;
                        }
                        status = 2;
                        complete = false;
                        break;
                    }
                }
                if (!complete) continue;
                std::sort(samples, samples + 3, [](const auto &a, const auto &b) { return a.us < b.us; });
                const auto &s = samples[1];
                const char *unit = hmx                           ? "tile_products/s"
                                   : kind == OPD_NPU_RAW_HVX_FMA ? "FP16_MAC/s"
                                                                 : "B/s";
                std::printf(
                    "PASS raw %s vote=%u threads=%u units=%u us=%u pcycles=%u pcycles/us=%.2f %.3f %s\n",
                    kindName[kind], enabled, threads, s.units, s.us, s.cycles, double(s.cycles) / s.us,
                    double(s.units) * 1e6 / s.us, unit);
            }
        }
    }
    auto rc = vote(session, OPD_NPU_SESSION_IDLE);
    return rc.domain ? failure("release-vote", rc) : status;
}
} // namespace opd_rates
inline int opd_npu_raw_rates(opd_npu_session *session, bool hmx) {
    return opd_rates::rates(session, hmx);
}
