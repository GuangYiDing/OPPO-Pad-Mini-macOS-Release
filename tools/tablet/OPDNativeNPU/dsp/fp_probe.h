// SPDX-License-Identifier: BSD-2-Clause-Patent
// Method 14 diagnostic. Return bit patterns without formatting on the DSP.
#pragma once
#define OPD_FP_PROBE 0x46503136u
enum { FP_PROBE_ROWS = 27 };
#ifdef __hexagon__
void fpProbe(const void *input, void *output);
#elif defined(__cplusplus)
static int fpProbe(opd_npu_session *s) {
    const uint16_t samples[] = {0x3c00, 0x4000, 0x3800, 0xb800, 0, 0x3a00, 0xbc00, 0xc200};
    uint16_t in[64];
    for (unsigned i = 0; i < 64; ++i) in[i] = samples[i % 8];
    uint32_t cmd = OPD_FP_PROBE;
    uint32_t data[FP_PROBE_ROWS][32]{};
    const opd_npu_input args[] = {{&cmd, 4}, {in, sizeof(in)}};
    opd_npu_output out{data, sizeof(data)};
    auto status = opd_npu_invoke(s, OPD_NPU_METHOD_RAW, args, 2, &out, 1);
    if (status.domain) {
        std::printf("FAIL probe domain=%d detail=%d\n", status.domain, status.detail);
        return 1;
    }
    constexpr const char *labels[] = {
        "load",         "splat.h",    "splat.w",      "hf.add",       "hf.mul",        "hf.fma",
        "sf.mul.e",     "sf.mul.o",   "qf.mul.e->sf", "qf.mul.o->sf", "qf.mul->hf",    "sf->qf->hf",
        "sf+0->qf->hf", "sf.cvt->hf", "hf.cvt->sf.e", "hf.cvt->sf.o", "sf.add",        "sf.mul",
        "sf.fma.e",     "sf.fma.o",   "hf.fma128",    "qf.acc->hf",   "direct.hf.add", "direct.hf.mul",
        "mac256.e",     "mac256.o",   "mac256->hf"};
    for (unsigned i = 0; i < FP_PROBE_ROWS; ++i) {
        std::printf("bits %s", labels[i]);
        for (unsigned j = 0; j < 8; ++j) std::printf(" %08x", data[i][j]);
        std::printf(" last=%08x\n", data[i][31]);
    }
    // Direct half packets (rows 5, 13, 20, 22, 23) are observations, not
    // instructions used by the compute kernels. Check each production lane.
    for (unsigned lane = 0; lane < 64; ++lane) {
        __fp16 hx;
        std::memcpy(&hx, in + lane, 2);
        float x = hx;
        for (unsigned row : {0u, 1u, 2u, 3u, 4u, 10u, 11u, 12u, 26u}) {
            __fp16 expected = (row == 1 || row == 2) ? 1.f : row == 3 ? x + 1 : row == 26 ? x * 256 : x;
            uint16_t bits;
            std::memcpy(&bits, &expected, 2);
            uint16_t actual = data[row][lane / 2] >> ((lane & 1) * 16);
            if (actual != bits) {
                std::printf("FAIL %s lane=%u got=%04x expected=%04x\n", labels[row], lane, actual, bits);
                return 1;
            }
        }
        for (unsigned even : {6u, 8u, 18u, 24u}) {
            unsigned row = even + (lane & 1);
            float expected = x * (even == 24 ? 256 : even == 18 ? 2 : 1);
            uint32_t bits;
            std::memcpy(&bits, &expected, 4);
            if (data[row][lane / 2] != bits) {
                std::printf("FAIL %s lane=%u got=%08x expected=%08x\n", labels[row], lane,
                            data[row][lane / 2], bits);
                return 1;
            }
        }
    }
    std::printf("PASS FP16 production paths lanes=64 (direct half packets diagnostic only)\n");
    return 0;
}
#endif
