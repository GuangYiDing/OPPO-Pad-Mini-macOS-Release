// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Backend.h"
#include "Transport.h"
#include <algorithm>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace npud {
void Backend::start(dispatch_queue_t) {
    if (invoke || info.state == OPD_NPU_FAILED) return;
    if (!fault) {
        fault = getenv("OPD_NPU_FAULT");
        if (!fault) fault = "";
    }
    info.simulated = 1;
    const bool paused = !strcmp(fault, "paused1s");
    if (paused || !strcmp(fault, "cold")) {
        // Model an asynchronous link that a subsequent demand tick must
        // observe. Do not keep a live client or schedule a private retry.
        const uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (!linkReadyAt) linkReadyAt = t + NSEC_PER_SEC;
        info.state = paused ? OPD_NPU_PAUSED : OPD_NPU_STARTING;
        if (t < linkReadyAt) return;
    }
    void *lib = dlopen("@executable_path/libopd_npu_host.dylib", RTLD_LOCAL | RTLD_NOW);
    if (lib) invoke = reinterpret_cast<decltype(invoke)>(dlsym(lib, "opd_npu_skel_handle_invoke"));
    if (!invoke) { fprintf(stderr, "simulator: %s\n", dlerror()); exit(1); }
    if (const char *ms = getenv("OPD_NPU_SIM_BUDGET_MS")) {
        if (auto *budget = static_cast<uint64_t *>(dlsym(lib, "opdHostBudgetUs")))
            *budget = strtoull(ms, nullptr, 10) * 1000;
    }
    OpdNpuSysInfo sys{};
    Arg arg{};
    arg.buf = {&sys, sizeof(sys)};
    const int rc = invoke(0, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_SYS_INFO, 0, 1), &arg);
    if (rc || !checkModule(sys, OPD_NPU_ABI_VERSION)) {
        if (rc) fprintf(stderr, "simulator: SYS_INFO failed rc=%d\n", rc);
        info.state = OPD_NPU_FAILED;
        return;
    }
    info = {OPD_NPU_CLIENT_ABI, sys.abi_version, OPD_NPU_READY, 1, 0,
            sys.hvx_units, sys.vtcm_kib * 1024, 0, capacity};
    fprintf(stderr, "simulator: module ready ABI=0x%08x\n", sys.abi_version);
}
uint32_t Backend::available() const { return capacity - allocated; }
void Backend::idle() {}
void Backend::stop() {}
int Backend::allocate(Region &r, mach_port_t &port) { return shared(r, port); }
void Backend::release(Region &r) {
    mach_vm_deallocate(mach_task_self(), reinterpret_cast<uintptr_t>(r.ptr), r.mapped);
}
int Backend::run(Graph &g, uint64_t deadline, opd_npu_run_stats &stats) {
    // One successful verification, then three missed warm samples. Count
    // per simulator process, across graph and client reconnections.
    static unsigned warmMisses = 0;
    if (warmMisses) {
        --warmMisses;
        return EAGAIN;
    }
    if (!strcmp(fault, "eagain")) return EAGAIN;
    if (!strcmp(fault, "eio")) return EIO;
    if (clock_gettime_nsec_np(CLOCK_MONOTONIC) >= deadline) return EAGAIN;
    // Argument zero is the same sealed input copied to the hardware arena.
    OpdNpuStats s{};
    g.args[g.nin + g.nout].buf = {&s, sizeof(s)};
    int rc = invoke(0, g.jobScalars(), g.args);
    g.args[g.nin + g.nout] = {};
    if (rc) return graphRefused(rc) ? ENOTSUP : EIO;
    if (!strcmp(fault, "delay")) {
        // Fault injection represents a submitted job whose reply is held
        // for a second, not a delayed queue admission.
        const auto t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        const auto left = deadline > t ? deadline - t : 0;
        usleep(static_cast<useconds_t>(std::min<uint64_t>(left, NSEC_PER_SEC) / 1000));
        if (left < NSEC_PER_SEC) return ETIMEDOUT;
    }
    if (!strcmp(fault, "retry3")) {
        warmMisses = 3;
        fault = "";
    }
    info.hmx = s.hmx_ever;
    stats.backend = s.backend;
    stats.dsp_us = s.dsp_us;
    if (!strcmp(fault, "corrupt")) {
        for (unsigned i = g.nin; i < g.nin + g.nout; ++i) {
            if (g.spans[i - 1].use == OPD_NPU_SPAN_OUT)
                memset(g.args[i].buf.ptr, 0xff, g.args[i].buf.bytes);
        }
    }
    return 0;
}
} // namespace npud
