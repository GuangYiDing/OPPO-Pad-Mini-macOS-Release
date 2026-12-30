// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 CDSP unsigned User PD. The IOKit client can map only the arena;
// the kernel owns the control slots, process heap and translation tables.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include "Opd2515NpuDma.h"
#include "Opd2515NpuDmaProto.h"

extern "C" void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);

namespace {
using namespace opd_npu_dma;
static_assert(kHeapBytes == kOpdNpuHeapBytes && kControlBytes == kOpdNpuControlBytes,
              "DMA and FastRPC layout disagree");

// Gunyah requires a single, non-writeback access with a valid syndrome.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(value) : "r"(base + off) : "memory");
    return value;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t value) {
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(base + off) : "memory");
}

struct Registers {
    volatile uint8_t *base;
    Fault lastFault;
    void fault(const Fault &f) {
        // observe, refusal and withdraw can see the same latched fault.
        if (lastFault.fsr == f.fsr && lastFault.far == f.far &&
            lastFault.syn0 == f.syn0 && lastFault.syn1 == f.syn1) return;
        lastFault = f;
        sm8845_usbcon_printf("[npu] DMA fault CB%u FSR=0x%x FAR=0x%llx FSYNR0=0x%x FSYNR1=0x%x access=%s type=%s privileged=%u region=%s\r\n",
                             kBank, f.fsr, f.far, f.syn0, f.syn1, f.write() ? "write" : "read",
                             f.instruction() ? "instruction" : "data", f.privileged(), f.region());
    }
    uint32_t read(uint32_t off) { return mmioRd32(base, off); }
    void write(uint32_t off, uint32_t value) { mmioWr32(base, off, value); }
    void delay() { IODelay(10); }
    void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
};

struct Mapping {
    IOMemoryMap *mmio;
    Registers io;
    Route route;
    IOBufferMemoryDescriptor *buffers[BufferCount];
    IOMemoryMap *views[BufferCount];
    uint32_t quarantined;
};

StreamLease stream{};

void dispose(Mapping *m, bool producerGone = true) {
    if (m) {
        for (auto *view : m->views) if (view) view->release();
        for (auto *buffer : m->buffers) {
            if (!buffer) continue;
            buffer->complete();
            buffer->release();
        }
        if (m->mmio) m->mmio->release();
        IOFree(m, sizeof(*m));
    }
    stream.detached(producerGone);
}

void cleanToPoc(const void *data, uint32_t bytes) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t stride = 4u << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(data);
    for (uintptr_t p = start; p < start + bytes; p += stride)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

const char *bufferName(Buffer index) {
    switch (index) {
    case Tables: return "tables";
    case Control: return "control";
    case Heap: return "heap";
    case Arena: return "arena";
    default: return "unknown";
    }
}

bool allocate(Mapping &m, Buffer index, uint32_t bytes) {
    // As for AGX BOs, allocate a VM object first. XNU forces physical
    // contiguity above PAGE_SIZE. prepare() pins every page until dispose();
    // CPU mappings are independent of that DMA lifetime.
    IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                           kIOMemoryPageable | kIOMemoryMapperNone;
    if (index == Arena) options |= kIOMemoryKernelUserShared;
    auto failed = [&](const char *step, IOReturn rc) {
        sm8845_usbcon_printf("[npu] DMA buffer=%s bytes=%u step=%s failed rc=0x%x page=%u\r\n",
                             bufferName(index), bytes, step, rc, static_cast<unsigned>(PAGE_SIZE));
        return false;
    };
    auto *buffer = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, options, bytes, PAGE_SIZE);
    if (!buffer) return failed("inTaskWithOptions", kIOReturnNoMemory);
    const IOReturn rc = buffer->prepare();
    if (rc != kIOReturnSuccess) {
        buffer->release();
        return failed("prepare", rc);
    }
    m.buffers[index] = buffer;
    auto *view = buffer->map(kIOMapAnywhere | kIOMapDefaultCache);
    if (!view) return failed("map", kIOReturnNoMemory);
    m.views[index] = view;
    void *va = reinterpret_cast<void *>(view->getVirtualAddress());
    if (!va || view->getLength() != bytes) return failed("kernel-view", kIOReturnBadArgument);
    if (index != Tables) {
        bzero(va, bytes);
        cleanToPoc(va, bytes);
    }
    if (index == Heap) OSSafeReleaseNULL(m.views[Heap]);
    return true;
}

bool wireMemory(Mapping &m) {
    if (!allocate(m, Tables, kTableBytes)) return false;
    for (const Region &r : kRegions) {
        if (!allocate(m, r.buffer, r.bytes)) return false;
    }
    auto *tables = reinterpret_cast<uint64_t *>(m.views[Tables]->getVirtualAddress());
    auto resolve = [&m](Buffer index, uint32_t offset) -> Segment {
        IOByteCount length = 0;
        const uint64_t pa = m.buffers[index]->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        return {pa, length};
    };
    TableFailure failure{};
    if (!buildTables(tables, resolve, m.route.root, failure)) {
        sm8845_usbcon_printf("[npu] DMA buffer=%s bytes=%llu step=%s failed offset=0x%x pa=0x%llx span=%llu\r\n",
                             bufferName(failure.buffer),
                             static_cast<unsigned long long>(m.buffers[failure.buffer]->getLength()),
                             failure.step, failure.offset, failure.segment.pa, failure.segment.bytes);
        return false;
    }
    cleanToPoc(tables, kTableBytes);
    OSSafeReleaseNULL(m.views[Tables]);
    return true;
}

const char *reasonName(Status s) {
    switch (s) {
    case Status::Ok:           return "ok";
    case Status::Geometry:     return "geometry";
    case Status::Conflict:     return "stream-conflict";
    case Status::Busy:         return "bank-busy";
    case Status::Config:       return "configuration";
    case Status::Tlb:          return "tlb-timeout";
    case Status::Enable:       return "enable";
    case Status::RouteChanged: return "route-changed";
    case Status::Fault:        return "context-fault";
    case Status::Disable:      return "disable";
    }
    return "unknown";
}

void refusal(Mapping &m, const char *phase, const char *why, const Bank &b) {
    sm8845_usbcon_printf("[npu] DMA %s refused: %s CB%u SCTLR=0x%x CBAR=0x%x CBA2R=0x%x TTBR0_LO=0x%x TTBR0_HI=0x%x FSR=0x%x SMR%u=0x%x S2CR%u=0x%x\r\n",
                         phase, why, kBank, b.sctlr, b.cbar, b.cba2r, b.ttbrLo, b.ttbrHi,
                         b.fsr, kSlot, b.smr, kSlot, b.s2cr);
    sm8845_usbcon_printf("[npu] DMA IDR0=0x%x IDR1=0x%x ACTLR=0x%x TCR=0x%x TCR2=0x%x MAIR0=0x%x MAIR1=0x%x TLBSTATUS=0x%x\r\n",
                         m.io.read(0x20), m.io.read(0x24), m.io.read(kCb + 4), m.io.read(kCb + 0x30),
                         m.io.read(kCb + 0x10), m.io.read(kCb + 0x38), m.io.read(kCb + 0x3c),
                         m.io.read(kCb + 0x7f4));
    uint32_t slot;
    if (!exclusive(m.io, &slot))
        sm8845_usbcon_printf("[npu] DMA conflict SMR%u=0x%x S2CR%u=0x%x\r\n",
                             slot, m.io.read(0x800 + 4 * slot), slot, m.io.read(0xc00 + 4 * slot));
}

void quarantine(Mapping &m, const char *phase, Status reason) {
    if (__atomic_exchange_n(&m.quarantined, 1u, __ATOMIC_ACQ_REL)) return;
    refusal(m, phase, reasonName(reason), snapshot(m.io));
    sm8845_usbcon_printf("[npu] DMA quarantined; wired until reboot\r\n");
}
} // namespace

bool opd_npu_dma_fenced() { return stream.fenced(); }

bool opd_npu_dma_open(OpdNpuDma &dma) {
    using namespace opd_npu_dma;
    if (dma.state) {
        auto *owner = static_cast<Mapping *>(dma.state);
        refusal(*owner, "open", "already-mapped", snapshot(owner->io));
        return false;
    }
    if (!stream.claim()) {
        sm8845_usbcon_printf("[npu] DMA open refused: exclusive lease held, no MMIO access\r\n");
        return false;
    }
    auto *m = static_cast<Mapping *>(IOMallocZero(sizeof(Mapping)));
    if (!m) {
        sm8845_usbcon_printf("[npu] DMA buffer=mapping bytes=%zu step=IOMallocZero failed\r\n",
                             sizeof(Mapping));
        dispose(nullptr);
        return false;
    }
    constexpr unsigned mmioBytes = 0x100000;
    IODeviceMemory *mem = IODeviceMemory::withRange(0x15000000, mmioBytes);
    if (!mem) {
        sm8845_usbcon_printf("[npu] DMA buffer=apps-smmu bytes=%u step=withRange failed\r\n", mmioBytes);
        dispose(m);
        return false;
    }
    m->mmio = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (m->mmio) m->io.base = reinterpret_cast<volatile uint8_t *>(m->mmio->getVirtualAddress());
    if (!m->io.base) {
        sm8845_usbcon_printf("[npu] DMA buffer=apps-smmu bytes=%u step=%s failed\r\n",
                             mmioBytes, m->mmio ? "getVirtualAddress" : "map");
        dispose(m);
        return false;
    }
    Bank bank;
    Status rc = preflight(m->io, bank);
    if (rc != Status::Ok) {
        refusal(*m, "census", reasonName(rc), bank);
        dispose(m);
        return false;
    }
    if (!wireMemory(*m)) {
        dispose(m);
        return false;
    }
    rc = publish(m->io, m->route, &bank); // repeat the census after the blocking allocations
    if (rc != Status::Ok) {
        if (m->route.modified) {
            dma.state = m;
            quarantine(*m, "publish", rc);
        } else {
            refusal(*m, "publish", reasonName(rc), bank);
            dispose(m);
        }
        return false;
    }
    dma.arena = m->buffers[Arena];
    dma.arenaVA = reinterpret_cast<uint8_t *>(m->views[Arena]->getVirtualAddress());
    dma.controlVA = reinterpret_cast<uint8_t *>(m->views[Control]->getVirtualAddress());
    dma.arenaDsp = kSession | kArena;
    dma.controlDsp = kSession | kControl;
    dma.heapDsp = kSession | kHeap;
    dma.state = m;
    const uint32_t scr0 = m->io.read(0);
    sm8845_usbcon_printf("[npu] DMA ready CB%u SMR%u=0x%x ACTLR=0x%x FSR=0x%x arena=%u heap=%u sCR0=0x%x USFCFG=%u\r\n",
                         kBank, kSlot, m->io.read(kSmr), m->io.read(kCb + 4),
                         faultStatus(m->io), kArenaBytes, kHeapBytes, scr0,
                         !!(scr0 & kUsfcfg));
    return true;
}

bool opd_npu_dma_live(const OpdNpuDma &dma) {
    auto *m = static_cast<Mapping *>(dma.state);
    if (!m || __atomic_load_n(&m->quarantined, __ATOMIC_ACQUIRE)) return false;
    const auto rc = opd_npu_dma::observe(m->io, m->route);
    if (rc == opd_npu_dma::Status::Ok) return true;
    refusal(*m, "observe", reasonName(rc), snapshot(m->io));
    return false;
}

bool opd_npu_dma_completed(const OpdNpuDma &dma) {
    auto *m = static_cast<Mapping *>(dma.state);
    if (!m || __atomic_load_n(&m->quarantined, __ATOMIC_ACQUIRE)) return false;
    if (opd_npu_dma::completionStatus(m->io) == opd_npu_dma::Status::Ok) return true;
    (void)opd_npu_dma_live(dma);
    return false;
}

bool opd_npu_dma_close(OpdNpuDma &dma, bool producerGone) {
    auto *m = static_cast<Mapping *>(dma.state);
    if (!m) return true;
    if (__atomic_load_n(&m->quarantined, __ATOMIC_ACQUIRE)) return false;
    const auto rc = opd_npu_dma::withdraw(m->io, m->route, producerGone);
    if (rc != opd_npu_dma::Status::Ok) {
        quarantine(*m, "withdraw", rc);
        return false;
    }
    dma = {};
    dispose(m, producerGone);
    sm8845_usbcon_printf("[npu] DMA detached, TLB synchronized producer_gone=%u route=%s\r\n",
                         producerGone, producerGone ? "invalid" : "FAULT");
    return true;
}
