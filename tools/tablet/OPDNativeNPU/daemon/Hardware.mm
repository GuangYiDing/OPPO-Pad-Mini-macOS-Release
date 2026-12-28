// SPDX-License-Identifier: BSD-2-Clause-Patent
// Match the C++ service's dispatch_queue_t in the shared Backend interface.
#define OS_OBJECT_USE_OBJC 0
#include "Backend.h"
#include "Transport.h"
#include "Policy.h"
#import <Foundation/NSProcessInfo.h>
#include <IOKit/IOReturn.h>
#include <sys/sysctl.h>
#include <algorithm>
#include <dispatch/dispatch.h>
#include <unistd.h>

namespace npud {
namespace {
uint64_t now() { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
constexpr char directory[] = "/usr/local/libexec/opd-npu/dsp";
constexpr uint32_t planOffset = 4096;

bool interrupted(opd_npu_status status) {
    if (status.domain != OPD_NPU_IOKIT) return false;
    const auto rc = static_cast<IOReturn>(status.detail);
    return rc == kIOReturnAborted || rc == kIOReturnOffline || rc == kIOReturnNotOpen ||
           rc == kIOReturnNotReady;
}

// Some IOKit mappings allow an entry to be created but cannot be remapped
// writable. Verify both ends alias the requested pages before exporting it.
bool exportPages(uint8_t *base, uint32_t n, mach_port_t &port) {
    if (!entry(base, n, port)) return false;
    mach_vm_address_t mapped = 0;
    constexpr auto access = VM_PROT_READ | VM_PROT_WRITE;
    if (!mach_vm_map(mach_task_self(), &mapped, n, 0, VM_FLAGS_ANYWHERE, port,
                     0, false, access, access, VM_INHERIT_NONE)) {
        auto *alias = reinterpret_cast<volatile uint8_t *>(mapped);
        auto *original = static_cast<volatile uint8_t *>(base);
        original[0] = 0x5a;
        original[n - 1] = 0xa5;
        bool shared = alias[0] == 0x5a && alias[n - 1] == 0xa5;
        original[0] = 0;
        original[n - 1] = 0;
        mach_vm_deallocate(mach_task_self(), mapped, n);
        if (shared) return true;
    }
    mach_port_deallocate(mach_task_self(), port);
    port = 0;
    return false;
}
}

bool Backend::allowed() {
    Opd2515CoreTelemetryV1 t{};
    uint32_t mode = 0;
    size_t n = sizeof(t), m = sizeof(mode);
    @autoreleasepool {
        return !sysctlbyname("kern.opd2515.telemetry", &t, &n, nullptr, 0) && n == sizeof(t) &&
               !sysctlbyname("kern.opd2515.power_mode", &mode, &m, nullptr, 0) && m == sizeof(mode) &&
               permitted(t, NSProcessInfo.processInfo.lowPowerModeEnabled, mode);
    }
}

int Backend::fault(opd_npu_status rc, bool graph) {
    if (!rc.domain) return 0;
    if (logs.call.allow(rc)) fprintf(stderr, "opd-npud: domain=%d detail=%d\n", rc.domain, rc.detail);
    if (rc.domain == OPD_NPU_DSP) {
        if (graphRefused(rc.detail)) return ENOTSUP;
        if (rc.detail < 0 && rc.detail >= -8) return EIO;
    }
    if (graph && rc.domain == OPD_NPU_IOKIT && rc.detail == int(kIOReturnBusy)) return EAGAIN;
    // A failed transport invalidates every exported region. Never attach a
    // new PD to the existing set of clients; launchd will provide fresh rights.
    closeAsync(true);
    return graph && rc.domain == OPD_NPU_IOKIT && rc.detail == int(kIOReturnTimeout) ? ETIMEDOUT : EPIPE;
}

void Backend::start(dispatch_queue_t queue) {
    if (opening || closing.pending || session || info.state == OPD_NPU_FAILED || now() < retry) return;
    owner = queue;
    retry = now() + NSEC_PER_SEC;
    if (!allowed()) { info.state = OPD_NPU_PAUSED; return; }
    info.state = OPD_NPU_STARTING;
    OpdNpuInfo t{};
    auto rc = opd_npu_start(&t);
    if (interrupted(rc) && !t.poisoned) {
        // A sleep transition can close the exclusive connection between
        // GetInfo and Start. Only a fresh connection may resume.
        info.state = OPD_NPU_PAUSED;
        return;
    }
    if (rc.domain || t.poisoned) {
        if (logs.startup.allow(rc))
            fprintf(stderr, "opd-npud: startup domain=%d detail=%d poisoned=%u\n", rc.domain, rc.detail, t.poisoned);
        info.state = OPD_NPU_FAILED;
        return;
    }
    if (!t.linked) return;
    // Wiring the arena, CREATE, listener setup and module loading can each
    // outlast a client INFO deadline. Keep serving STARTING on the serial
    // queue and publish the fully initialized session there in one step.
    opening = true;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        opd_npu_session *opened = nullptr;
        auto result = opd_npu_open_checked(directory, OPD_NPU_ABI_VERSION, &opened);
        dispatch_async(owner, ^{
            opening = false;
            if (result.domain) {
                if (logs.open.allow(result))
                    fprintf(stderr, "opd-npud: User PD domain=%d detail=%d\n", result.domain, result.detail);
                info.state = interrupted(result) ? OPD_NPU_PAUSED : OPD_NPU_FAILED;
                return;
            }
            session = opened;
            logs.beginSession();
            pages.assign(capacity / vm_page_size, false);
            retired = {};
            info = {OPD_NPU_CLIENT_ABI, OPD_NPU_ABI_VERSION, OPD_NPU_READY, 0, 0,
                    t.hvx128, t.vtcmPage * t.vtcmCount, 0, capacity};
            fprintf(stderr, "opd-npud: ready coherent=%u page=%u\n",
                    t.coherent, static_cast<unsigned>(vm_page_size));
        });
    });
}

int Backend::idleVote() {
    const uint32_t cmd = OPD_NPU_SESSION_IDLE;
    opd_npu_input in{&cmd, sizeof(cmd)};
    return fault(opd_npu_invoke(session, OPD_NPU_METHOD_SESSION, &in, 1, nullptr, 0));
}

void Backend::idle() {
    // A parked listener is also interrupted on platform sleep.
    if (!session || fault(opd_npu_listener_status(session))) return;
    if (retired.due(allocated, now())) { closeAsync(false); return; }
    if (active && now() - lastWork >= 100 * NSEC_PER_MSEC && !idleVote()) active = false;
    if (session && info.state == OPD_NPU_PAUSED && allowed()) info.state = OPD_NPU_READY;
}

void Backend::closeAsync(bool failed) {
    if (!session) return;
    auto *old = session;
    session = nullptr;
    active = false;
    info.state = failed ? OPD_NPU_FAILED : OPD_NPU_STARTING;
    // The module's close handler joins the workers and drops its HAP votes.
    // From here until RELEASE and unmap finish, only this block owns old.
    closing.begin(owner, ^{
        const auto rc = opd_npu_close(old);
        if (rc.domain && logs.release.allow(rc))
            fprintf(stderr, "opd-npud: release domain=%d detail=%d\n", rc.domain, rc.detail);
    }, ^{
        retry = 0;
        if (failed) {
            dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                             dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), nullptr,
                             [](void *) { _exit(1); });
        }
    });
}

void Backend::stop() { closeAsync(false); }

uint32_t Backend::available() const { return capacity - allocated - retired.bytes; }

int Backend::allocate(Region &r, mach_port_t &port) {
    const size_t count = r.mapped / vm_page_size;
    auto pos = std::search_n(pages.begin(), pages.end(), count, false);
    if (pos == pages.end()) {
        if (!retired.bytes) return ENOMEM;
        retired.pressure = true;
        if (!allocated) closeAsync(false);
        return EAGAIN;
    }
    r.offset = reserved + (pos - pages.begin()) * vm_page_size;
    uint8_t *p = opd_npu_arena(session) + r.offset;
    memset(p, 0, r.mapped); // may contain old shell or staging bytes
    if (!copyOnly && exportPages(p, r.mapped, port)) {
        r.direct = true;
        r.ptr = p;
    } else {
        copyOnly = true;
        if (int e = shared(r, port)) return e;
    }
    std::fill_n(pos, count, true);
    if (logs.firstMode(r.direct))
        fprintf(stderr, "opd-npud: region=%u mode=%s\n", r.mapped, r.direct ? "direct" : "copy");
    return 0;
}

void Backend::release(Region &r) {
    if (!r.direct) {
        mach_vm_deallocate(mach_task_self(), reinterpret_cast<uintptr_t>(r.ptr), r.mapped);
        auto pos = pages.begin() + (r.offset - reserved) / vm_page_size;
        std::fill_n(pos, r.mapped / vm_page_size, false);
    } else {
        // A malicious peer may retain a mapping after FREE or pass its right
        // elsewhere. Never give those pages to another peer in this arena.
        retired.retire(r.mapped, now());
    }
    if (session && retired.due(allocated, now())) closeAsync(false);
}

int Backend::run(Graph &g, uint64_t deadline, opd_npu_run_stats &stats) {
    if (!allowed()) { info.state = OPD_NPU_PAUSED; return EAGAIN; }
    uint8_t *base = opd_npu_arena(session);
    OpdNpuInvokeIn req{};
    req.sc = g.jobScalars();
    // Copy the sealed mask with the plan on every call. The warm-only
    // cache maintenance masks below have a separate lifetime.
    req.args[0] = {planOffset, static_cast<uint32_t>(g.plan.size())};
    memcpy(base + planOffset, g.plan.data(), g.plan.size());
    for (unsigned i = 1; i < g.nin + g.nout; ++i) {
        const auto &s = g.spans[i - 1];
        const auto &r = *g.regions[i - 1];
        req.args[i] = {r.offset + s.offset, s.bytes};
        if (g.warm && s.use == OPD_NPU_SPAN_CONST) req.constantMask |= 1u << i;
        else if (g.warm && s.use == OPD_NPU_SPAN_SCRATCH) req.scratchMask |= 1u << i;
        else if (!r.direct && i < g.nin) memcpy(base + req.args[i].offset, r.ptr + s.offset, s.bytes);
    }
    uint64_t t = now();
    if (t >= deadline) return EAGAIN;
    req.timeoutMs = (deadline - t + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC;
    OpdNpuResult result{};
    auto rc = opd_npu_mapped_graph(session, &req, &result);
    if (!rc.domain || rc.domain == OPD_NPU_DSP) active = true;
    int e = fault(rc, true);
    lastWork = now();
    if (e) return e;
    g.warm = true;
    for (unsigned i = g.nin; i < g.nin + g.nout; ++i) {
        const auto &s = g.spans[i - 1];
        const auto &r = *g.regions[i - 1];
        if (!r.direct && s.use == OPD_NPU_SPAN_OUT)
            memcpy(r.ptr + s.offset, base + req.args[i].offset, s.bytes);
    }
    OpdNpuStats detail{};
    memcpy(&detail, base + opdJobStats.offset, sizeof(detail));
    stats.submit_us = result.submitUs;
    stats.wake_us = result.wakeUs;
    stats.backend = detail.backend;
    stats.dsp_us = detail.dsp_us;
    info.hmx = detail.hmx_ever;
    return 0;
}
} // namespace npud
