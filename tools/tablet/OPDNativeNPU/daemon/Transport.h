// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../opd_npu.h"
#include <cstdio>
#include <cerrno>

inline bool linkPaused(const OpdNpuInfo &info) {
    return !info.linked && !info.poisoned && !info.created;
}

// A stopped listener cannot service any further RPC. Never classify its
// exit status as a recoverable per-graph DSP rejection.
inline opd_npu_status listenerFailure(opd_npu_status rc) {
    return rc.domain == OPD_NPU_DSP ? opd_npu_status{OPD_NPU_PROTOCOL, EPIPE} : rc;
}

inline bool graphRefused(int code) {
    return code == OPD_NPU_UNSUPPORTED || code == OPD_NPU_GRAPH_BUDGET;
}

inline bool checkModule(const OpdNpuSysInfo &sys, uint32_t required) {
    if (sys.tag == OPD_NPU_TAG && sys.abi_version == required && required == OPD_NPU_ABI_VERSION)
        return true;
    std::fprintf(stderr, "NativeNPU: rejecting DSP module: ABI=0x%08x required=0x%08x runtime=0x%08x "
                         "tag=0x%08x expected=0x%08x; install daemon, runtime and DSP from one kit\n",
                 sys.abi_version, required, OPD_NPU_ABI_VERSION, sys.tag, OPD_NPU_TAG);
    return false;
}

// The daemon partitions this private IOKit mapping. Never expose the driver
// connection, listener pages or plan storage in the Mach service protocol.
// Private output fits ahead of the plan. The old control staging area is
// reused only between synchronous calls on the daemon's serial queue.
constexpr OpdNpuArg opdJobStats{0, sizeof(OpdNpuStats)};
extern "C" {
// Pass the daemon's own required version into the opening SYS_INFO exchange.
opd_npu_status opd_npu_open_checked(const char *, uint32_t required, opd_npu_session **);
opd_npu_status opd_npu_listener_status(opd_npu_session *);
uint8_t *opd_npu_arena(opd_npu_session *);
opd_npu_status opd_npu_mapped_graph(opd_npu_session *, OpdNpuInvokeIn *, OpdNpuResult *);
}
