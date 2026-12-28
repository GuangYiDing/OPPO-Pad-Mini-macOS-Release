// SPDX-License-Identifier: BSD-2-Clause-Patent
// AlorP unsigned compute-cb@8. Shared by the kernel and the host register replay.
#pragma once
#include "Opd2515NpuReserve.h"
#include <stdint.h>
#include <string.h>
#include "Opd2515NpuAbi.h"

namespace opd_npu_dma {

// The stream ID belongs to the SMMU. FastRPC uses reg=8 in bits 63:56
// (qcom,dsp-iova-format=1), never the stream ID or a host physical address.
constexpr uint32_t kSid = 0x0c08;
constexpr uint64_t kSession = 8ULL << 56;
constexpr uint32_t kPage = 4096;
constexpr uint32_t kBlock = 512 * kPage;
constexpr uint32_t kControl = 0x30000000;
constexpr uint32_t kHeap = 0x30200000;
constexpr uint32_t kArena = 0x32400000;
constexpr uint32_t kControlBytes = 4 * kPage;
constexpr uint32_t kHeapBytes = 32u << 20;
constexpr uint32_t kArenaBytes = OPD_NPU_ARENA_BYTES;

enum Buffer { Tables, Control, Heap, Arena, BufferCount };
struct Region { Buffer buffer; uint32_t iova, bytes; };
constexpr Region kRegions[] = {
    {Control, kControl, kControlBytes}, {Heap, kHeap, kHeapBytes}, {Arena, kArena, kArenaBytes},
};
static_assert(kControl % kBlock == 0 && kHeap % kBlock == 0 && kArena % kBlock == 0,
              "regions must start on L2 boundaries");
static_assert(kControl + kControlBytes < kHeap && kHeap + kHeapBytes < kArena &&
              (kArena + kArenaBytes) <= (1u << 30), "guard gaps and a single L1 slot required");
static_assert(kControlBytes <= kBlock && kHeapBytes % kBlock == 0 && kArenaBytes % kBlock == 0,
              "table count must cover all regions");
constexpr uint32_t kTablePages = 2 + 1 + (kHeapBytes + kArenaBytes) / kBlock;
constexpr uint32_t kTableBytes = kTablePages * kPage;

// All regions: AF, nG, ISH, unprivileged RW, AttrIndx 1 (normal WB).
// The shell and loaded module execute from the private User PD heap.
constexpr uint64_t kLeafRw = (1u << 11) | (1u << 10) | (3u << 8) | (1u << 6) | (1u << 2) | 3u;
constexpr uint64_t kExecuteNever = 3ULL << 53; // PXN and UXN
struct Segment { uint64_t pa, bytes; };
struct TableFailure {
    Buffer buffer;
    uint32_t offset;
    Segment segment;
    const char *step;
};

inline bool validSegment(Segment span, uint64_t used) {
    return span.pa && !(span.pa % kPage) && used && !(used % kPage) &&
           used <= span.bytes && span.pa < (1ULL << 40) && used <= (1ULL << 40) - span.pa;
}

// Both the tables and the data may be physically discontiguous. Only the
// specified buffers have L3 entries; no identity map or 2 MiB data blocks.
template <typename Resolve>
bool buildTables(uint64_t *tables, Resolve resolve, uint64_t &root, TableFailure &error) {
    auto invalid = [&](Buffer b, uint32_t off, Segment span, const char *step) {
        error = {b, off, span, step};
        return false;
    };
    memset(tables, 0, kTableBytes);
    const Segment l1 = resolve(Tables, 0);
    if (!validSegment(l1, kPage)) return invalid(Tables, 0, l1, "getPhysicalSegment/L1");
    const Segment l2 = resolve(Tables, kPage);
    if (!validSegment(l2, kPage)) return invalid(Tables, kPage, l2, "getPhysicalSegment/L2");
    tables[0] = l2.pa | 3u;
    unsigned next = 2;
    for (const Region &r : kRegions) {
        const uint64_t attributes = kLeafRw | (r.buffer == Heap ? 0 : kExecuteNever);
        uint64_t *leaf = nullptr;
        for (uint32_t pos = 0; pos < r.bytes;) {
            Segment span = resolve(r.buffer, pos);
            const uint32_t remaining = r.bytes - pos;
            const uint32_t take = span.bytes < remaining ? static_cast<uint32_t>(span.bytes) : remaining;
            if (!validSegment(span, take))
                return invalid(r.buffer, pos, span, "getPhysicalSegment/data");
            for (uint32_t j = 0; j < take; j += kPage) {
                const uint32_t va = r.iova + pos + j;
                if (va % kBlock == 0) {
                    if (next >= kTablePages)
                        return invalid(Tables, next * kPage, {}, "buildTables/L3-overflow");
                    const Segment l3 = resolve(Tables, next * kPage);
                    if (!validSegment(l3, kPage))
                        return invalid(Tables, next * kPage, l3, "getPhysicalSegment/L3");
                    tables[512 + va / kBlock] = l3.pa | 3u;
                    leaf = tables + 512 * next++;
                }
                leaf[(va / kPage) & 511u] = (span.pa + j) | attributes;
            }
            pos += take;
        }
    }
    if (next != kTablePages) return invalid(Tables, next * kPage, {}, "buildTables/page-count");
    root = l1.pa;
    return true;
}

// Apps SMMU IDR0/1: 128 SMRs, 80 CBs, 4 KiB register pages, CB base +0x80000.
// Root PD owns CB11/SMR17. Leave the camera's CB10/SMR16 free as well.
constexpr uint32_t kBank = opd_npu::kUserBank, kSlot = opd_npu::kUserSmr;
constexpr uint32_t kCb = (128 + kBank) * kPage;
constexpr uint32_t kCbar = kPage + 4 * kBank, kCba2r = kCbar + 0x800;
constexpr uint32_t kSmr = 0x800 + 4 * kSlot, kS2cr = 0xc00 + 4 * kSlot;
constexpr uint32_t kMatch = 0x80000000u | kSid;
constexpr uint32_t kSctlr = (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u;
constexpr uint32_t kCbarValue = 0x1f300, kActlr = 0x303;
constexpr uint32_t kTcr = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u;
constexpr uint32_t kTcr2 = 2u | (7u << 15);
constexpr uint32_t kMair = 0xf404ff44;
constexpr uint32_t kRouteMask = 0x300ffu;
constexpr uint32_t kFaultRoute = 2u << 16; // S2CR.TYPE=FAULT, exact SMR remains valid
constexpr uint32_t kFsrFaults = 0xc00001feu; // same fault bits as Root PD / ADSP
constexpr uint32_t kUsfcfg = 1u << 10;

struct Route {
    uint64_t root;
    bool modified;
};

enum class Status {
    Ok, Geometry, Conflict, Busy, Config, Tlb, Enable, RouteChanged, Fault, Disable
};

inline bool clean(uint32_t fsr) { return !(fsr & kFsrFaults); }

struct Fault {
    uint64_t far;
    uint32_t fsr, syn0, syn1;
    // Arm SMMUv2 CB_FSYNR0: WnR, PnU and InD describe the transaction.
    bool write() const { return syn0 & (1u << 4); }
    bool privileged() const { return syn0 & (1u << 5); }
    bool instruction() const { return syn0 & (1u << 6); }

    const char *region() const {
        for (const Region &r : kRegions) {
            if (far >= r.iova && far - r.iova < r.bytes)
                return r.buffer == Control ? "control" : r.buffer == Heap ? "heap" : "arena";
        }
        return far >= kControl && far < kArena ? "guard" : "outside";
    }
};

// Read all syndrome words while the fault is latched, including faults
// first observed during withdrawal immediately before the W1C write.
template <typename Io>
uint32_t faultStatus(Io &io) {
    const uint32_t fsr = io.read(kCb + 0x58);
    if (fsr != UINT32_MAX && !clean(fsr)) {
        const uint32_t lo = io.read(kCb + 0x60);
        const uint32_t hi = io.read(kCb + 0x64);
        io.fault(Fault{(static_cast<uint64_t>(hi) << 32) | lo, fsr,
                       io.read(kCb + 0x68), io.read(kCb + 0x6c)});
    }
    return fsr;
}

struct Bank {
    uint32_t sctlr, cbar, cba2r, ttbrLo, ttbrHi, fsr, smr, s2cr;
};

template <typename Io>
Bank snapshot(Io &io) {
    return {io.read(kCb), io.read(kCbar), io.read(kCba2r), io.read(kCb + 0x20),
            io.read(kCb + 0x24), faultStatus(io), io.read(kSmr), io.read(kS2cr)};
}

// The lease outlives every mapping. TLB sync can retire backing pages,
// but it cannot prove that the old producer will issue no more requests.
struct StreamLease {
    enum : uint32_t { Free, Held, Fenced };
    uint32_t state;

    bool claim() {
        uint32_t expected = Free;
        return __atomic_compare_exchange_n(&state, &expected, Held, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    void detached(bool producerGone) {
        __atomic_store_n(&state, producerGone ? Free : Fenced, __ATOMIC_RELEASE);
    }
    bool fenced() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == Fenced; }
};

template <typename Io>
bool exclusive(Io &io, uint32_t *conflict = nullptr) {
    for (uint32_t slot = 0; slot < 128; ++slot) {
        if (slot == kSlot) continue;
        if (conflict) *conflict = slot;
        const uint32_t smr = io.read(0x800 + 4 * slot);
        // Both routes must already be present: UFS and the Root PD whose
        // capability probe gates publication of the NPU service.
        if ((slot == 0 && smr != 0x80000060u) || (slot == 17 && smr != 0x80000c01u))
            return false;
        if (!(smr >> 31)) continue;
        const uint32_t s2cr = io.read(0xc00 + 4 * slot);
        if ((slot == 0 && (s2cr & kRouteMask) != 0) || (slot == 17 && (s2cr & kRouteMask) != 11))
            return false;
        if (!((smr ^ kSid) & ~(smr >> 16) & 0x7fffu) || s2cr == UINT32_MAX ||
            (s2cr & kRouteMask) == kBank) return false;
    }
    return true;
}

template <typename Io>
Status preflight(Io &io, Bank &bank) {
    bank = snapshot(io);
    // This part uses SMR.VALID, not the extended-ID S2CR.EXIDVALID format.
    if ((io.read(0x20) & 0x1ff) != 128 || (io.read(0x24) & 0xf00000ff) != 0x60000050)
        return Status::Geometry;
    if ((bank.smr >> 31) || !exclusive(io)) return Status::Conflict;
    // Like CB11, do not infer ownership from reset TTBR/TCR/MAIR/CBA2R.
    // Program and verify these fields before enabling translation instead.
    if ((bank.sctlr & 1u) || (bank.cbar && bank.cbar != kCbarValue)) return Status::Busy;
    return clean(bank.fsr) ? Status::Ok : Status::Fault;
}

inline uint32_t ttbrHigh(uint64_t root) {
    return static_cast<uint32_t>(root >> 32) | (kBank << 16);
}

inline bool enabled(uint32_t sctlr) {
    return sctlr != UINT32_MAX && (sctlr & 1u);
}

template <typename Io>
bool configured(Io &io, uint64_t root) {
    const uint32_t cba2r = io.read(kCba2r);
    return io.read(kCbar) == kCbarValue && cba2r != UINT32_MAX && (cba2r & 1u) &&
           io.read(kCb + 4) == kActlr && io.read(kCb + 0x20) == static_cast<uint32_t>(root) &&
           io.read(kCb + 0x24) == ttbrHigh(root) && io.read(kCb + 0x30) == kTcr &&
           (io.read(kCb + 0x10) & 0x38007u) == kTcr2 && io.read(kCb + 0x38) == kMair &&
           io.read(kCb + 0x3c) == 0;
}

// Active sessions own an exclusive bank and slot until the last lane drains.
// A fault captures the syndrome before any subsequent W1C. Check the whole
// route at ownership boundaries, not twice per RPC.
template <typename Io>
Status completionStatus(Io &io) {
    return clean(faultStatus(io)) ? Status::Ok : Status::Fault;
}

template <typename Io>
Status observe(Io &io, const Route &route) {
    if (io.read(kSmr) != kMatch || (io.read(kS2cr) & kRouteMask) != kBank ||
        !enabled(io.read(kCb)) || !configured(io, route.root)) return Status::RouteChanged;
    return clean(faultStatus(io)) ? Status::Ok : Status::Fault;
}

template <typename Io>
bool syncTlb(Io &io) {
    io.write(kCb + 0x610, kBank);
    io.write(kCb + 0x7f0, 0);
    for (unsigned i = 0; i < 1000; ++i) {
        if (!(io.read(kCb + 0x7f4) & 1u)) {
            io.barrier();
            return true;
        }
        io.delay();
    }
    return false;
}

template <typename Io>
Status publish(Io &io, Route &route, Bank *refusal = nullptr) {
    Bank bank;
    const Status check = preflight(io, bank);
    if (refusal) *refusal = bank;
    if (check != Status::Ok) return check;
    if (route.modified || !validSegment({route.root, kPage}, kPage)) return Status::Config;

    // No failure after this point authorizes releasing the backing memory.
    route.modified = true;
    io.write(kCba2r, 1);
    io.write(kCbar, kCbarValue);
    const uint32_t cba2r = io.read(kCba2r);
    if (io.read(kCbar) != kCbarValue || cba2r == UINT32_MAX || !(cba2r & 1u)) return Status::Config;
    io.write(kCb + 4, kActlr);
    io.write(kCb + 0x10, kTcr2);
    io.write(kCb + 0x20, static_cast<uint32_t>(route.root));
    io.write(kCb + 0x24, ttbrHigh(route.root));
    io.write(kCb + 0x30, kTcr);
    io.write(kCb + 0x38, kMair);
    io.write(kCb + 0x3c, 0);
    if (!configured(io, route.root)) return Status::Config;
    if (!syncTlb(io)) return Status::Tlb;
    if (!exclusive(io) || (io.read(kSmr) >> 31))
        return Status::Conflict;
    if (io.read(kCb) & 1u) return Status::Busy;
    if (!clean(faultStatus(io))) return Status::Fault;
    io.write(kCb, kSctlr);
    if (!enabled(io.read(kCb))) return Status::Enable;
    // Never take over a valid SMR, even an exact FAULT match.
    if ((io.read(kSmr) >> 31)) return Status::RouteChanged;
    io.write(kS2cr, kBank);
    if ((io.read(kS2cr) & kRouteMask) != kBank) return Status::RouteChanged;
    io.write(kSmr, kMatch);
    if (!exclusive(io)) return Status::Conflict;
    return observe(io, route);
}

// Host lanes are drained. No CREATE or a successful RELEASE permits an unmatched SID.
// Otherwise make late requests fault, independent of the global USFCFG policy.
template <typename Io>
Status withdraw(Io &io, Route &route, bool producerGone) {
    if (!route.modified || !exclusive(io)) return Status::Conflict;
    const Status check = observe(io, route);
    if (check != Status::Ok && check != Status::Fault) return check;
    if (producerGone) io.write(kSmr, 0);
    else io.write(kS2cr, kFaultRoute);
    const auto revoked = [&]() {
        const auto smr = io.read(kSmr);
        return producerGone ? !(smr >> 31) : smr == kMatch && io.read(kS2cr) == kFaultRoute;
    };
    if (!revoked()) return Status::RouteChanged;
    io.write(kCb, 0);
    if (io.read(kCb) & 1u) return Status::Disable;
    if (!syncTlb(io)) return Status::Tlb;
    // Only observed fault bits are W1C. Other FSR bits need not reset to 0.
    const uint32_t fsr = faultStatus(io);
    if (fsr != UINT32_MAX && !clean(fsr)) io.write(kCb + 0x58, fsr & kFsrFaults);
    if (!exclusive(io) || !revoked() || (io.read(kCb) & 1u) || !configured(io, route.root))
        return Status::RouteChanged;
    io.write(kCb + 0x20, 0);
    io.write(kCb + 0x24, 0);
    if (io.read(kCb + 0x20) || io.read(kCb + 0x24)) return Status::Disable;
    if (!revoked() || (io.read(kCb) & 1u) || !exclusive(io)) return Status::RouteChanged;
    // Do not replay arbitrary reset S2CR values (including BYPASS). The
    // invalid slot needs no write; the valid one must keep denying access.
    io.barrier();
    route.modified = false;
    return Status::Ok;
}

} // namespace opd_npu_dma
