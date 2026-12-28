// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../client/opd_npu_client.h"
#include "../NpuWire.h"
#include "Retirement.h"
#include "LogLimits.h"
#include "JobInput.h"
extern "C" {
#include "../dsp/plan.h"
#include "../dsp/graph_job.h"
}
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <memory>
#include <vector>

namespace npud {
constexpr uint32_t reserved = 1u << 20; // private module calls + largest plan
constexpr uint32_t capacity = opd_npu::kForegroundBytes - reserved;

struct Region {
    uint32_t id = 0, size = 0, mapped = 0, offset = 0;
    uint8_t *ptr = nullptr;
    bool direct = false;
};
struct Graph {
    uint32_t id = 0, nin = 0, nout = 0;
    opd_npu_span spans[15]{};
    Arg args[MAX_ARGS + 1]{}; // extra output is never visible to the plan
    Region *regions[15]{};
    bool warm = false;
    std::vector<uint8_t> plan; // public records followed by the sealed method-15 trailer
    uint32_t clientBytes() const { return uint32_t(plan.size() - sizeof(OpdNpuJobTail)); }
    uint32_t jobScalars() const {
        return X1E_NPU_SCALARS_MAKE(OPD_NPU_METHOD_GRAPH_JOB, nin, nout + 1);
    }
};

struct Backend {
    opd_npu_client_info info{OPD_NPU_CLIENT_ABI, 0, OPD_NPU_STARTING, 0, 0, 0, 0, 0, 0};
    uint32_t allocated = 0;
    uint32_t available() const;
    void start(dispatch_queue_t queue);
    void idle();
    void stop();
    int allocate(Region &, mach_port_t &);
    void release(Region &);
    int run(Graph &, uint64_t deadline, opd_npu_run_stats &);
#if OPD_NPU_SIMULATOR
    uint64_t linkReadyAt = 0;
    int (*invoke)(uint64_t, uint32_t, Arg *) = nullptr;
    const char *fault = nullptr;
#else
    void closeAsync(bool failed);
    dispatch_queue_t owner = nullptr;
    PdClose closing;
    bool opening = false;
    opd_npu_session *session = nullptr;
    bool active = false;
    uint64_t lastWork = 0;
    Retirement retired;
    LogLimits logs;
    uint64_t retry = 0;
    bool copyOnly = false;
    std::vector<bool> pages;
    int idleVote();
    int fault(opd_npu_status, bool graph = false);
    bool allowed();
#endif
};
inline bool entry(uint8_t *ptr, uint32_t size, mach_port_t &port) {
    memory_object_size_t n = size;
    if (mach_make_memory_entry_64(mach_task_self(), &n, reinterpret_cast<uintptr_t>(ptr),
                                  VM_PROT_READ | VM_PROT_WRITE, &port, MACH_PORT_NULL))
        return false;
    if (n == size) return true;
    mach_port_deallocate(mach_task_self(), port);
    port = 0;
    return false;
}

inline int shared(Region &r, mach_port_t &port) {
    mach_vm_address_t p = 0;
    if (mach_vm_allocate(mach_task_self(), &p, r.mapped, VM_FLAGS_ANYWHERE)) return ENOMEM;
    r.ptr = reinterpret_cast<uint8_t *>(p);
    if (entry(r.ptr, r.mapped, port)) return 0;
    mach_vm_deallocate(mach_task_self(), p, r.mapped);
    r.ptr = nullptr;
    return ENOMEM;
}
} // namespace npud
