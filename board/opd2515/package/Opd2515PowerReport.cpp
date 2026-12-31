// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): powermetrics and other tools of macOS can read how long each CPU core, each cluster and
// the GPU ran at which clock (`s6 tune power.macos`: 1, the default, or 0 = nothing of this is there).
//
// They read it through IOReport: a service has a list of its channels (IOReportLegend) and is asked for the numbers through
// configureReport() and updateReport(). Which channels, how the time is counted and where the names come from:
// Opd2515PowerReport.h. The clocks that belong to the states are in the tables of the node /arm-io/pmgr, as on a Mac.
//
// The numbers are by-products: the governor reads the idle time of the cores every 12 ms anyway and knows the clock it asks
// for, the GPU's driver reads its counter of busy time anyway. Only when a clock changes or somebody reads, the idle times (in
// memory) are looked at once more. No timer, no register and no thread that stays.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKernelReporters.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/kmod.h>
#include "Opd2515PowerReport.h"

namespace report = opd2515_power_report;

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void opd2515_power_report_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515PowerReport.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
unsigned int ml_get_cpu_count(void);
uint64_t opd2515_cpu_idle_mach(int cpu);
uint32_t opd2515_cpu_clocks(uint32_t cluster, uint32_t *khz, uint32_t most, uint32_t *present);   // Opd2515ThermalPower.cpp
uint32_t opd2515_gpu_clocks(uint32_t *mhz, uint32_t most);                                        // Opd2515GpuProbe.cpp
uint32_t opd2515_gpu_looks(void);                                                                 // 0 nobody, 1 the driver, 2 it is off
}

namespace {

IOLock *gLock;                                   // for the accounts; both are there before gCounts is set, and stay
report::Accounts *gAccounts;
volatile uint32_t gCounts;                       // the hooks have something to do
volatile uint32_t gAsked[report::kClusters];     // index of the clock that was asked for last, and one more; known also while nothing is counted
constexpr uint32_t kNothing = 0u, kCores = 1u, kAll = 2u;   // the cores and the GPU
volatile uint32_t gWant = kAll, gThere;          // the switch; what is there
volatile uint32_t gFailed;                       // not again before the switch is moved
volatile uint32_t gRuns;                         // the thread that follows the switch
volatile uint64_t gSince;                        // when it was asked for the first time
constexpr uint64_t kGpuPauseNs = 250u * NSEC_PER_MSEC;   // the GPU's driver looks every 16 ms while there is work
constexpr uint64_t kGpuWaitNs = 60u * NSEC_PER_SEC;      // for the GPU's driver to come up; after that the cores go without it

uint64_t fromNs(uint64_t ns) {
    uint64_t t = 0u;
    nanoseconds_to_absolutetime(ns, &t);
    return t;
}

// Everything up to now, or from now on. With the lock.
__attribute__((noinline)) void closeAll(report::Accounts &a, bool start) {
    uint64_t idle[report::kCpus];
    const uint64_t now = mach_absolute_time();
    for (uint32_t i = 0u; i < report::kCpus; ++i) idle[i] = opd2515_cpu_idle_mach(static_cast<int>(i));
    if (start) {
        a.cpu.start(now, idle);
        a.gpu.start(now);
        return;
    }
    a.cpu.close(now, idle);
    const uint32_t gpu = opd2515_gpu_looks();
    if (gpu != 0u) a.gpu.resting(now, gpu == 2u ? 0u : fromNs(kGpuPauseNs));
}

}  // namespace

// ---- The service ----

class Opd2515PowerReport final : public IOService {
    OSDeclareDefaultStructors(Opd2515PowerReport)

public:
    IOReturn configureReport(IOReportChannelList *list, IOReportConfigureAction action, void *result, void *) override {
        if (!list || !result) return kIOReturnBadArgument;
        if (action != kIOReportEnable && action != kIOReportDisable && action != kIOReportGetDimensions) return kIOReturnUnsupported;
        int n = 0;
        IOLockLock(gLock);
        for (uint32_t i = 0u; i < list->nchannels; ++i) {
            const report::Channel *c = report::channelOf(list->channels[i].channel_id);
            const uint32_t e = c ? report::elementsOf(*gAccounts, *c) : 0u;
            if (e != 0u) n += action == kIOReportGetDimensions ? static_cast<int>(e) : 1;
        }
        IOLockUnlock(gLock);
        *static_cast<int *>(result) += n;
        return kIOReturnSuccess;
    }
    IOReturn updateReport(IOReportChannelList *list, IOReportUpdateAction action, void *result, void *destination) override {
        if (!list || !result || !destination) return kIOReturnBadArgument;
        if (action != kIOReportCopyChannelData) return kIOReturnUnsupported;
        IOBufferMemoryDescriptor *to = OSDynamicCast(IOBufferMemoryDescriptor, static_cast<OSObject *>(destination));
        if (!to) return kIOReturnBadArgument;
        int n = 0;
        IOReturn r = kIOReturnSuccess;
        IOLockLock(gLock);
        closeAll(*gAccounts, false);
        const uint64_t now = mach_absolute_time();
        for (uint32_t i = 0u; r == kIOReturnSuccess && i < list->nchannels; ++i) {
            if (const report::Channel *c = report::channelOf(list->channels[i].channel_id)) r = give(*c, now, to, n);
        }
        IOLockUnlock(gLock);
        *static_cast<int *>(result) += n;
        return r;
    }

private:
    __attribute__((noinline)) IOReturn give(const report::Channel &c, uint64_t now, IOBufferMemoryDescriptor *to, int &n) {
        IOReportElement e = {};
        e.provider_id = getRegistryEntryID();
        e.channel_id = report::idOf(c.name);
        e.channel_type.report_format = c.kind == report::kNoEnergy ? kIOReportFormatSimple : kIOReportFormatState;
        e.channel_type.categories = kIOReportCategoryPower;
        e.channel_type.nelements = static_cast<uint16_t>(report::elementsOf(*gAccounts, c));
        e.timestamp = now;
        for (uint32_t i = 0u; i < e.channel_type.nelements; ++i) {
            if (to->getCapacity() - to->getLength() < sizeof(e)) return kIOReturnOverrun;
            uint64_t v[IOR_VALUES_PER_ELEMENT];
            report::values(*gAccounts, c, i, v);
            for (uint32_t k = 0u; k < IOR_VALUES_PER_ELEMENT; ++k) e.values.v[k] = v[k];
            e.channel_type.element_idx = static_cast<int16_t>(i);
            if (!to->appendBytes(&e, sizeof(e))) return kIOReturnOverrun;
            ++n;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Opd2515PowerReport, IOService)

namespace {

struct {                                         // the thread's
    Opd2515PowerReport *service;
    IORegistryEntry *pmgr;
    uint32_t marked;                             // CPU nodes that got a cluster-id from us
} g;

// ---- The list of channels ----

bool addChannel(IOReportLegend *legend, const report::Group &group, const report::Channel &c) {
    const uint64_t id = report::idOf(c.name);
    const char *name = c.name;
    OSDictionary *e = c.kind == report::kNoEnergy
        ? IOSimpleReporter::createLegend(&id, &name, 1, kIOReportCategoryPower, kIOReportUnit_mJ)
        : IOStateReporter::createLegend(&id, &name, 1, static_cast<int>(report::elementsOf(*gAccounts, c)), kIOReportCategoryPower,
                                        kIOReportUnitHWTicks);
    const bool ok = e && legend->addLegendEntry(e, group.name, group.sub) == kIOReturnSuccess;
    OSSafeReleaseNULL(e);
    return ok;
}
OSDictionary *serviceProperties() {
    IOReportLegend *legend = IOReportLegend::with(nullptr);
    bool ok = legend != nullptr;
    for (const report::Group &group : report::kGroups) {
        for (const report::Channel &c : report::kChannels) if (ok && c.kind == group.kind) ok = addChannel(legend, group, c);
    }
    OSDictionary *p = ok ? OSDictionary::withCapacity(2) : nullptr;
    ok = p && p->setObject(kIOReportLegendKey, legend->getLegend()) && p->setObject(kIOReportLegendPublicKey, kOSBooleanTrue);
    OSSafeReleaseNULL(legend);
    if (!ok) OSSafeReleaseNULL(p);
    return p;
}

// ---- The tables of clocks ----

struct Pair { uint32_t clock, voltage; };        // the voltage is not known to us: 0
bool putTable(IORegistryEntry *e, const char *key, const Pair *t, uint32_t n) {
    OSData *d = OSData::withBytes(t, n * static_cast<uint32_t>(sizeof(Pair)));
    const bool ok = d && e->setProperty(key, d);
    OSSafeReleaseNULL(d);
    return ok;
}
__attribute__((noinline)) bool cpuTable(IORegistryEntry *e, const char *key, uint32_t cluster) {
    Pair t[report::kMaxSteps];
    const uint32_t n = gAccounts->cpu.steps[cluster];
    for (uint32_t i = 0u; i < n; ++i) t[i] = {report::periodOf(gAccounts->khz[cluster][i]), 0u};
    return putTable(e, key, t, n);
}
__attribute__((noinline)) bool gpuTable(IORegistryEntry *e) {
    Pair t[report::kMaxGpu];
    const uint32_t n = gAccounts->gpu.steps;
    for (uint32_t i = 0u; i < n; ++i) t[i] = {i == 0u ? 0u : gAccounts->gpuMhz[i] * 1000000u, 0u};
    return putTable(e, "voltage-states9", t, n);
}
IORegistryEntry *cpuNode(uint32_t cpu) {
    char path[] = "/cpus/cpu0";
    path[sizeof(path) - 2u] = static_cast<char>('0' + cpu);
    return IORegistryEntry::fromPath(path, gIODTPlane);
}
void tablesGo() {
    for (uint32_t i = 0u; i < report::kCpus; ++i) {
        if ((g.marked & 1u << i) == 0u) continue;
        if (IORegistryEntry *cpu = cpuNode(i)) {
            cpu->removeProperty("cluster-id");
            cpu->release();
        }
    }
    g.marked = 0u;
    if (!g.pmgr) return;
    if (IORegistryEntry *io = IORegistryEntry::fromPath("/arm-io", gIODTPlane)) {
        g.pmgr->detachFromParent(io, gIODTPlane);
        io->release();
    }
    OSSafeReleaseNULL(g.pmgr);
}
const char *tablesCome() {
    if (IORegistryEntry *there = IORegistryEntry::fromPath("/arm-io/pmgr", gIODTPlane)) {
        there->release();
        return "there is a /arm-io/pmgr already";
    }
    IORegistryEntry *io = IORegistryEntry::fromPath("/arm-io", gIODTPlane), *e = io ? OSTypeAlloc(IORegistryEntry) : nullptr;
    bool ok = e && e->init();
    if (ok) {
        e->setName("pmgr");
        ok = cpuTable(e, "voltage-states1", 0u) && cpuTable(e, "voltage-states5", 1u) && gpuTable(e) && e->attachToParent(io, gIODTPlane);
    }
    OSSafeReleaseNULL(io);
    if (!ok) {
        OSSafeReleaseNULL(e);
        return "no /arm-io/pmgr";
    }
    g.pmgr = e;
    for (uint32_t i = 0u; i < report::kCpus; ++i) {
        IORegistryEntry *cpu = cpuNode(i);
        uint32_t id = report::clusterOf(i);
        OSObject *has = cpu ? cpu->copyProperty("cluster-id") : nullptr;
        if (cpu && !has && cpu->setProperty("cluster-id", &id, sizeof(id))) g.marked |= 1u << i;
        OSSafeReleaseNULL(has);
        OSSafeReleaseNULL(cpu);
    }
    return nullptr;
}

// ---- Coming and going ----

const char *registerClass() {
    static bool done = false;                    // only the thread comes here
    if (done) return nullptr;
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!load) return "preModLoad";
    opd2515_power_report_static_init();
    if (OSMetaClass::postModLoad(load) != 0) return "postModLoad";
    done = true;
    return nullptr;
}

// The counting starts. The sums of an earlier time go on.
const char *countingComes() {
    if (ml_get_cpu_count() < report::kCpus) return "not all cores run";   // cpus= in the start line; the idle time of a missing core stands still
    if (!gLock) gLock = IOLockAlloc();
    if (!gAccounts) gAccounts = static_cast<report::Accounts *>(IOMallocZero(sizeof(report::Accounts)));
    if (!gLock || !gAccounts) return "no memory";
    report::Accounts &a = *gAccounts;
    uint32_t present[report::kClusters];
    IOLockLock(gLock);                           // a reader from before may still look
    for (uint32_t c = 0u; c < report::kClusters; ++c) a.cpu.steps[c] = opd2515_cpu_clocks(c, a.khz[c], report::kMaxSteps, &present[c]);
    if (a.cpu.steps[0] < 2u || a.cpu.steps[1] < 2u) {
        IOLockUnlock(gLock);
        return "the clocks of the cores are not known";
    }
    const uint32_t gpu = opd2515_gpu_clocks(a.gpuMhz, report::kMaxGpu);
    a.gpu.steps = gpu >= 2u ? gpu : 1u;          // without its driver there is only "off"
    closeAll(a, true);
    __atomic_store_n(&gCounts, 1u, __ATOMIC_SEQ_CST);   // whoever changes the clock now either sees this or has left it in gAsked
    for (uint32_t c = 0u; c < report::kClusters; ++c) {
        const uint32_t asked = __atomic_load_n(&gAsked[c], __ATOMIC_SEQ_CST);
        a.cpu.set(c, asked != 0u ? asked - 1u : present[c]);
    }
    IOLockUnlock(gLock);
    return nullptr;
}

void go() {
    __atomic_store_n(&gCounts, 0u, __ATOMIC_SEQ_CST);
    if (g.service) (void)g.service->terminate(kIOServiceRequired);
    OSSafeReleaseNULL(g.service);
    tablesGo();
}
const char *come() {
    const char *why = registerClass();
    if (!why) why = countingComes();
    if (!why) why = tablesCome();
    if (why) return why;
    IOService *const root = IOService::getResourceService();
    OSDictionary *p = serviceProperties();
    Opd2515PowerReport *s = p ? OSTypeAlloc(Opd2515PowerReport) : nullptr;
    bool ok = s && s->init(p) && s->attach(root);
    if (ok && !s->start(root)) {
        s->detach(root);
        ok = false;
    }
    OSSafeReleaseNULL(p);
    if (!ok) {
        OSSafeReleaseNULL(s);
        return "the service did not start";
    }
    g.service = s;
    s->registerService();                        // IOReport finds a service only when it is registered
    return nullptr;
}

void follow();

// What should be there now. The drivers come up in no fixed order, so the governor's next tick asks again.
__attribute__((noinline)) uint32_t wanted() {
    const uint32_t there = __atomic_load_n(&gThere, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gWant, __ATOMIC_SEQ_CST) == kNothing) return kNothing;
    if (there == kAll) return kAll;
    uint32_t t[report::kMaxSteps > report::kMaxGpu ? report::kMaxSteps : report::kMaxGpu], present;
    const bool cores = opd2515_cpu_clocks(0u, t, report::kMaxSteps, &present) >= 2u && opd2515_cpu_clocks(1u, t, report::kMaxSteps, &present) >= 2u;
    const bool gpu = opd2515_gpu_clocks(t, report::kMaxGpu) >= 2u;
    uint64_t since = 0u;
    const uint64_t now = mach_absolute_time();
    if (__atomic_compare_exchange_n(&gSince, &since, now, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) since = now;
    const bool late = now > since && now - since >= fromNs(kGpuWaitNs);
    if (!cores && !late) return there;
    return gpu ? kAll : late ? kCores : there;   // without the clocks of the cores come() says so
}

// Makes the service follow the switch, then ends.
void worker(void *, wait_result_t) {
    for (uint32_t want; (want = wanted()) != gThere;) {
        go();
        const char *const why = want != kNothing ? come() : nullptr;
        if (why) {
            go();
            __atomic_store_n(&gThere, kNothing, __ATOMIC_SEQ_CST);
            sm8845_usbcon_printf("[power] no clocks for powermetrics: %s\r\n", why);
            __atomic_store_n(&gFailed, 1u, __ATOMIC_SEQ_CST);
            break;
        }
        const uint32_t there = want == kNothing ? kNothing : gAccounts->gpu.steps > 1u ? kAll : kCores;
        __atomic_store_n(&gThere, there, __ATOMIC_SEQ_CST);
        sm8845_usbcon_printf("[power] clocks for powermetrics: %s\r\n",
                             there == kAll ? "on" : there == kCores ? "on, only the cores: the GPU's driver is not up" : "off");
    }
    __atomic_store_n(&gRuns, 0u, __ATOMIC_SEQ_CST);
    follow();                                    // the switch was moved between the last look and here
    thread_terminate(current_thread());
}

void follow() {
    if (__atomic_load_n(&gFailed, __ATOMIC_SEQ_CST) != 0u || wanted() == __atomic_load_n(&gThere, __ATOMIC_SEQ_CST)) return;
    if (__atomic_exchange_n(&gRuns, 1u, __ATOMIC_SEQ_CST) != 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(worker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        return;
    }
    __atomic_store_n(&gFailed, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gRuns, 0u, __ATOMIC_SEQ_CST);
}

}  // namespace

extern "C" {

// From the governor's tick, with the idle times it has just read.
void opd2515_power_report_cpu_look(uint64_t now, const uint64_t idle[8]) {
    if (__atomic_load_n(&gCounts, __ATOMIC_ACQUIRE) != 0u) {
        IOLockLock(gLock);
        gAccounts->cpu.close(now, idle);
        IOLockUnlock(gLock);
    }
    const uint32_t want = __atomic_load_n(&gWant, __ATOMIC_ACQUIRE);
    const uint32_t there = __atomic_load_n(&gThere, __ATOMIC_ACQUIRE);
    if (want != there) {
        static uint64_t sNextFollow = 0u;
        if (there != kCores || want == kNothing || now >= sNextFollow) {
            sNextFollow = now + fromNs(1000000000ULL);
            follow();
        }
    }
}

// Another clock has been asked for.
void opd2515_power_report_cpu_clock(uint32_t cluster, uint32_t index) {
    if (cluster >= report::kClusters) return;
    __atomic_store_n(&gAsked[cluster], index + 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gCounts, __ATOMIC_SEQ_CST) == 0u) return;
    IOLockLock(gLock);
    closeAll(*gAccounts, false);
    gAccounts->cpu.set(cluster, index);
    IOLockUnlock(gLock);
}

// From the look of the GPU's driver at its counter: the last `spanNs` were at the clock `step`, `busyNs` of them with work.
void opd2515_power_report_gpu_look(uint64_t now, uint64_t spanNs, uint64_t busyNs, uint32_t step) {
    if (__atomic_load_n(&gCounts, __ATOMIC_ACQUIRE) == 0u) return;
    IOLockLock(gLock);
    gAccounts->gpu.look(now, fromNs(spanNs), fromNs(busyNs), step);
    IOLockUnlock(gLock);
}

// It is off, or was up to now.
void opd2515_power_report_gpu_off(void) {
    if (__atomic_load_n(&gCounts, __ATOMIC_ACQUIRE) == 0u) return;
    IOLockLock(gLock);
    gAccounts->gpu.resting(mach_absolute_time(), 0u);
    IOLockUnlock(gLock);
}

void opd2515_power_report_set(uint32_t on) {
    __atomic_store_n(&gWant, on != 0u ? kAll : kNothing, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFailed, 0u, __ATOMIC_SEQ_CST);
    follow();
}

}  // extern "C"
