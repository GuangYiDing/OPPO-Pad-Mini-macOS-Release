// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#define OPD_LOCK_PROBE 0x484d5831u
typedef struct {
    int rc, lock;
    unsigned bytes, held, power;
} MatrixProbe;
#define OPD_THREAD_PROBE 0x48565836u
typedef struct {
    unsigned requested, created, granted, peak;
    int init, stack, create;
    struct {
        unsigned id;
        int before, lock, after;
    } worker[6];
} ThreadProbe;
#ifdef __hexagon__
void probeThreads(ThreadProbe *output);
#elif defined(__cplusplus)
static int probeHmxLock(opd_npu_session *s) {
    uint32_t cmd = OPD_LOCK_PROBE;
    MatrixProbe t{};
    opd_npu_input in{&cmd, 4};
    opd_npu_output out{&t, sizeof(t)};
    auto rc = opd_npu_invoke(s, OPD_NPU_METHOD_RAW, &in, 1, &out, 1);
    if (rc.domain) {
        std::printf("FAIL lock domain=%d detail=%d\n", rc.domain, rc.detail);
        return 1;
    }
    std::printf("PROBE HMX acquire=%d lock=%d bytes=%u held=%u power=%u\n", t.rc, t.lock, t.bytes, t.held,
                t.power);
    return t.held && !t.rc && !t.lock ? 0 : 2;
}
static int probeThreads(opd_npu_session *s) {
    uint32_t cmd = OPD_THREAD_PROBE;
    ThreadProbe report{};
    opd_npu_input arg{&cmd, 4};
    opd_npu_output out{&report, sizeof(report)};
    auto rc = opd_npu_invoke(s, OPD_NPU_METHOD_RAW, &arg, 1, &out, 1);
    if (rc.domain) {
        std::printf("FAIL threads domain=%d detail=%d\n", rc.domain, rc.detail);
        return 1;
    }
    std::printf("PROBE requested=%u created=%u granted=%u concurrent=%u init=%d stack=%d create=%d\n",
                report.requested, report.created, report.granted, report.peak, report.init, report.stack,
                report.create);
    for (unsigned i = 0; i < 6; ++i)
        std::printf("PROBE worker=%u id=%u before=%d lock=%d after=%d\n", i, report.worker[i].id,
                    report.worker[i].before, report.worker[i].lock, report.worker[i].after);
    return report.peak == 6 ? 0 : 2;
}
#endif
