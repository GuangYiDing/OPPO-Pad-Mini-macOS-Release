// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: exercise the production CDSP User PD tables and MMIO sequencing.
#include "Opd2515NpuDmaProto.h"
#include <cassert>
#include <cstdio>
#include <vector>

static bool optedIn;
bool opd_npu_boot_enabled() { return optedIn; }

namespace {
using namespace opd_npu_dma;

// Noncontiguous physical runs in OPD2515 high DDR. Each table page lies
// 8 KiB apart, each four-page data run is followed by a 16 KiB hole.
Segment scatter(Buffer buffer, uint32_t off) {
    if (buffer == Tables) return {0x980000000ULL + 2ULL * off, 4096};
    const uint64_t start = buffer == Control ? 0x990000000ULL :
                           buffer == Heap ? 0x9a0000000ULL : 0x9b0000000ULL;
    return {start + 2ULL * off, 0x4000};
}

void testTables() {
    // qcom,dsp-iova-format=1 and reg=8 on AlorP's compute-cb@8.
    assert((kSession | kControl) == 0x0800000030000000ULL);
    assert((kSession | kHeap) == 0x0800000030200000ULL);
    assert((kSession | kArena) == 0x0800000032400000ULL);
    std::vector<uint64_t> t(51 * 512, UINT64_MAX);
    uint64_t root = 0;
    assert(kTableBytes == t.size() * sizeof(uint64_t));
    TableFailure error{};
    assert(buildTables(t.data(), scatter, root, error));
    assert(root == 0x980000000ULL && t[0] == 0x980002003ULL);
    assert(t[512 + 384] == 0x980004003ULL); // control
    assert(t[512 + 385] == 0x980006003ULL); // heap
    assert(t[512 + 401] == 0);              // 2 MiB guard
    assert(t[512 + 402] == 0x980026003ULL); // arena
    assert(t[512 + 434] == 0);
    // ARM 4 KiB stage-1, nG/AF/ISH, AP=RW, MAIR[1]. Only the User PD
    // heap holds executable code. Neither IPC nor control pages may execute.
    assert(t[2 * 512] == 0x0060000990000f47ULL);
    assert(t[2 * 512 + 4] == 0); // control maps exactly four pages
    assert(t[3 * 512] == 0x00000009a0000f47ULL);
    assert(t[19 * 512] == 0x00600009b0000f47ULL);
    assert(t[19 * 512 + 3] == 0x00600009b0003f47ULL);
    assert(t[19 * 512 + 4] == 0x00600009b0008f47ULL);
    assert(t.back() == 0x00600009b7ffbf47ULL);
    unsigned present = 0;
    for (uint64_t pte : t) present += (pte & 1u);
    assert(present == 1 + 49 + 4 + 8192 + 16384);
    for (Segment broken : {Segment{0, 4096}, Segment{0x990000040ULL, 4096},
                           Segment{0x990000000ULL, 4095}, Segment{0xfffffff000ULL, 8192}}) {
        auto bad = [broken](Buffer b, uint32_t off) {
            return b == Arena && off == 0x4000 ? broken : scatter(b, off);
        };
        assert(!buildTables(t.data(), bad, root, error));
        assert(error.buffer == Arena && error.offset == 0x4000 && error.segment.pa == broken.pa);
    }
    auto missingTable = [](Buffer b, uint32_t off) {
        return b == Tables && off == 2 * 4096 ? Segment{} : scatter(b, off);
    };
    assert(!buildTables(t.data(), missingTable, root, error));
    assert(error.buffer == Tables && error.offset == 8192 && !strcmp(error.step, "getPhysicalSegment/L3"));
}

// Every 4 KiB page has a hole before the next one. Check every PTE,
// including the transition between each pair of adjacent L3 tables.
void testSinglePages() {
    constexpr uint64_t starts[] = {0x980000000ULL, 0x990000000ULL, 0x9a0000000ULL, 0x9b0000000ULL};
    unsigned calls[4]{};
    auto page = [&](Buffer b, uint32_t off) -> Segment {
        assert(!(off % 4096));
        ++calls[b];
        return {starts[b] + 2ULL * off, 4096};
    };
    std::vector<uint64_t> t(51 * 512, UINT64_MAX);
    uint64_t root = 0;
    TableFailure error{};
    assert(buildTables(t.data(), page, root, error));
    assert(calls[Tables] == 51 && calls[Control] == 4 && calls[Heap] == 8192 && calls[Arena] == 16384);
    assert(t[0] == 0x980002003ULL && root == starts[Tables]);
    for (auto r : kRegions) {
        unsigned first = r.buffer == Control ? 2 : r.buffer == Heap ? 3 : 19;
        for (unsigned i = 0; i < r.bytes / 4096; ++i) {
            uint64_t table = starts[Tables] + (first + i / 512) * 8192ULL;
            assert(t[512 + r.iova / 0x200000 + i / 512] == (table | 3));
            // Independent full PTE vectors, including both UXN and PXN.
            const uint64_t attr = r.buffer == Heap ? 0xf47ULL : 0x0060000000000f47ULL;
            assert(t[first * 512 + i] == ((starts[r.buffer] + i * 8192ULL) | attr));
        }
    }
    for (auto b : {Tables, Control, Heap, Arena}) {
        auto missing = [&](Buffer kind, uint32_t off) {
            return b == kind && off == 4096 ? Segment{} : page(kind, off);
        };
        assert(!buildTables(t.data(), missing, root, error));
        assert(error.buffer == b && error.offset == 4096 && !error.segment.bytes);
    }
}

// Register offsets and initial values from the board's rproc smmu census
// and working Root PD capture, with a simulated writable User PD bank.
struct Trace {
    std::vector<uint32_t> regs = std::vector<uint32_t>(0x100000 / 4);
    std::vector<uint32_t> writes;
    unsigned delays = 0, reads = 0;
    uint32_t blocked = UINT32_MAX;
    bool changeRouteDuringSync = false;
    bool loseSmrDuringSync = false;
    bool checkFence = false;
    Fault reported{};
    void fault(const Fault &f) { reported = f; }
    Trace() {
        regs[0x20 / 4] = 0x4c017e80;
        regs[0x24 / 4] = 0x60000050;
        regs[0x800 / 4] = 0x80000060;
        regs[0x844 / 4] = 0x80000c01;
        regs[0xc44 / 4] = 11;
        regs[0x8c058 / 4] = 0x400;
    }
    uint32_t read(uint32_t offset) {
        ++reads;
        const uint32_t value = regs.at(offset / 4);
        return offset == 0x8c010 ? value | 0x60 : value; // TBI0/TBI1 read as 1
    }
    void write(uint32_t offset, uint32_t value) {
        assert(offset == 0x848 || offset == 0xc48 || offset == 0x1030 ||
               offset == 0x1830 || (offset >= 0x8c000 && offset < 0x8d000));
        if (offset == 0xc48) assert((value & 0x30000) != 0x10000);
        if (checkFence) {
            // The old DSP can still issue requests at every one of these writes.
            assert(read(0x848) == 0x80000c08 && offset != 0x848);
            if (offset == 0xc48 && value == 0x20000) assert(read(0x8c000) & 1);
            else assert(read(0xc48) == 0x20000);
            if (offset == 0xc48 && value == 12) assert(read(0x8c000) & 1);
        }
        writes.push_back(offset);
        if (offset == 0x8c058) {
            assert(reported.fsr == read(0x8c058)); // capture must precede W1C
            assert(reported.far == ((uint64_t(read(0x8c064)) << 32) | read(0x8c060)));
            assert(reported.syn0 == read(0x8c068) && reported.syn1 == read(0x8c06c));
            regs.at(offset / 4) &= ~value;
        }
        else if (offset != blocked) regs.at(offset / 4) = value;
        if (offset == 0x8c7f0 && loseSmrDuringSync) regs[0x848 / 4] = 0;
        if (offset == 0x8c7f0 && changeRouteDuringSync) regs[0xc48 / 4] = 10;
    }
    void delay() { ++delays; }
    void barrier() {}
};

Route fresh() {
    Route r = {};
    r.root = 0x980000000ULL;
    return r;
}

// t1: CB12 was absent from the active-bank census, and SMR18 was invalid.
// Unknown reset values are synthetic, not claims about register readback.
void testUnknownReset() {
    Trace io;
    for (unsigned slot = 1; slot < 128; ++slot) {
        if (slot == 17) continue;
        io.regs[(0x800 + 4 * slot) / 4] = 0x57adbeef ^ slot; // VALID=0
        io.regs[(0xc00 + 4 * slot) / 4] = 0xe9fd5700 ^ slot;
    }
    for (unsigned off = 0; off < 0x1000; off += 4)
        io.regs[(0x8c000 + off) / 4] = 0xa55a1234 ^ off;
    io.regs[0x1830 / 4] = 0xdeadbeee; // CBA2R
    io.regs[0x8c058 / 4] = 0x400;      // no active fault
    io.regs[0x8c7f4 / 4] = 0;          // sync not active
    auto r = fresh();
    Bank bank{};
    assert(preflight(io, bank) == Status::Ok && io.writes.empty());
    assert(bank.ttbrLo && bank.ttbrHi && !(bank.sctlr & 1) && !bank.cbar);
    io.regs[0xc48 / 4] = UINT32_MAX; // even all ones behind VALID=0 is irrelevant
    io.regs[0x8c058 / 4] = 0x80400; // non-fault status bits
    assert(publish(io, r) == Status::Ok && observe(io, r) == Status::Ok);
    assert(io.read(0x8c020) == 0x80000000 && io.read(0x8c024) == 0x000c0009);
    assert(io.read(0x1830) == 1 && io.read(0x8c030) == 0x803520);
    assert(io.read(0x8c038) == 0xf404ff44 && io.read(0x8c03c) == 0);
    assert(withdraw(io, r, true) == Status::Ok);
    assert(!io.read(0x848) && !io.read(0x8c000));
    io.regs[0xc48 / 4] = 0x10000;
    io.regs[0x8c020 / 4] = 0x12345000;
    assert(publish(io, r) == Status::Ok);
    assert(withdraw(io, r, true) == Status::Ok);
}

void testCensus() {
    for (auto bad : {0x80000c08u, 0x80200c28u}) {
        Trace io;
        io.regs[0x83c / 4] = bad;
        auto r = fresh();
        assert(publish(io, r) == Status::Conflict && !r.modified && io.writes.empty());
    }
    Trace io;
    auto r = fresh();
    io.regs[0x20 / 4] |= 0x100;
    assert(publish(io, r) == Status::Geometry); // EXIDS would change SMR validity
    io.regs[0x20 / 4] &= ~0x100u;
    io.regs[0x24 / 4] = 0xffffffffu;
    assert(publish(io, r) == Status::Geometry);
    io.regs[0x24 / 4] = 0x60000050;
    io.regs[0x840 / 4] = 0x80001234;
    io.regs[0xc40 / 4] = 12; // unrelated live SID already owns CB12
    assert(publish(io, r) == Status::Conflict);
    io.regs[0x840 / 4] = 0;
    io.regs[0xc00 / 4] = 1; // UFS route changed
    assert(publish(io, r) == Status::Conflict);
    io.regs[0xc00 / 4] = 0;
    io.regs[0xc44 / 4] = 10; // Root PD route changed
    assert(publish(io, r) == Status::Conflict);
    io.regs[0xc44 / 4] = 11;
    io.regs[0x848 / 4] = 0x80001c00;
    assert(publish(io, r) == Status::Conflict);
    io.regs[0x848 / 4] = 0;
    io.regs[0x8c000 / 4] = 1;
    assert(publish(io, r) == Status::Busy);
    io.regs[0x8c000 / 4] = 0;
    io.regs[0x1030 / 4] = 0x10000;
    assert(publish(io, r) == Status::Busy);
    io.regs[0x1030 / 4] = 0x1f300;
    io.regs[0x8c058 / 4] = 0x402;
    assert(publish(io, r) == Status::Fault);
    assert(io.writes.empty() && !r.modified);
}

void testLifecycle() {
    Trace io;
    auto r = fresh();
    assert(publish(io, r) == Status::Ok && r.modified);
    assert(io.read(0x848) == 0x80000c08 && io.read(0xc48) == 12 && io.read(0x8c004) == 0x303);
    assert(io.read(0x8c020) == 0x80000000 && io.read(0x8c024) == 0x000c0009);
    assert(io.writes.back() == 0x848 && io.writes[io.writes.size() - 2] == 0xc48);
    assert(observe(io, r) == Status::Ok);
    io.reads = 0;
    assert(completionStatus(io) == Status::Ok && io.reads == 1 && !io.reported.fsr);
    io.regs[0x8c058 / 4] = 0x408;
    assert(completionStatus(io) == Status::Fault && io.reported.fsr == 0x408);
    io.regs[0x8c058 / 4] = 0x400;
    io.writes.clear();
    assert(withdraw(io, r, true) == Status::Ok && !r.modified);
    assert(io.writes == std::vector<uint32_t>({0x848, 0x8c000, 0x8c610, 0x8c7f0, 0x8c020, 0x8c024}));
    assert(io.read(0x844) == 0x80000c01 && io.read(0xc44) == 11);
    assert(publish(io, r) == Status::Ok); // new session after a clean release
    io.regs[0x8c7f4 / 4] = 1;
    assert(withdraw(io, r, true) == Status::Tlb && r.modified && io.delays == 1000);
    assert(!io.read(0x848) && !io.read(0x8c000) && io.read(0x8c020) == 0x80000000);
    Trace bypass;
    r = fresh();
    bypass.regs[0xc48 / 4] = 0x10000;
    assert(publish(bypass, r) == Status::Ok);
    assert(withdraw(bypass, r, true) == Status::Ok);
    assert(!bypass.read(0x848) && bypass.read(0xc48) == 12);
}

void testNoReleaseAck() {
    for (uint32_t policy : {0u, 0x400u}) {
        Trace io;
        StreamLease lease{};
        assert(lease.claim() && !lease.claim());
        lease.detached(true); // abandoned mapping before CREATE, or successful RELEASE
        assert(!lease.fenced() && lease.claim());
        io.regs[0] = policy;
        auto r = fresh();
        assert(publish(io, r) == Status::Ok);
        io.writes.clear();
        io.checkFence = true;
        io.regs[0x8c058 / 4] = 0x402;
        assert(withdraw(io, r, false) == Status::Ok && !r.modified);
        assert(io.writes == std::vector<uint32_t>({0xc48, 0x8c000, 0x8c610, 0x8c7f0, 0x8c058,
                                                  0x8c020, 0x8c024}));
        assert(io.read(0x848) == 0x80000c08 && io.read(0xc48) == 0x20000);
        assert(io.read(0x8c058) == 0x400 && !io.read(0x8c000) && !io.read(0x8c024));
        io.writes.clear();
        lease.detached(false);
        assert(lease.fenced() && !lease.claim());
        auto next = fresh();
        // An old PD queued a write to arena[0] before RELEASE timed out.
        // Try a new owner with different backing at the same IOVA, then
        // deliver the write after any apparent TLB sync and reopen.
        next.root = 0x9a0000000ULL;
        const auto reopen = publish(io, next);
        uint32_t newOwnerWord = 0x12345678;
        if (io.read(0x848) == 0x80000c08 && io.read(0xc48) == 12 &&
            (io.read(0x8c000) & 1) && io.read(0x8c020) == 0xa0000000)
            newOwnerWord = 0xbad;
        assert(newOwnerWord == 0x12345678);
        assert(reopen == Status::Conflict && io.writes.empty());
        assert(io.read(0x848) == 0x80000c08 && io.read(0xc48) == 0x20000);
        io.regs[0x848 / 4] = 0; // register loss across sleep is not proof of PD death
        assert(!lease.claim() && lease.fenced());
    }
    Trace blocked;
    auto r = fresh();
    assert(publish(blocked, r) == Status::Ok);
    blocked.blocked = 0xc48;
    assert(withdraw(blocked, r, false) == Status::RouteChanged && r.modified);
    assert(blocked.read(0x8c000) & 1u); // unproven FAULT must not disable the bank
    blocked.blocked = UINT32_MAX;
    blocked.regs[0x8c7f4 / 4] = 1;
    assert(withdraw(blocked, r, false) == Status::Tlb && r.modified);
    assert(blocked.read(0x848) == 0x80000c08 && blocked.read(0xc48) == 0x20000);
    assert(blocked.read(0x8c020) == 0x80000000); // root retained until sync proven

    Trace lost;
    r = fresh();
    assert(publish(lost, r) == Status::Ok);
    lost.loseSmrDuringSync = true;
    assert(withdraw(lost, r, false) == Status::RouteChanged && r.modified);
    assert(lost.read(0x8c020) == 0x80000000);
}

void testFaultDecode() {
    Trace io;
    auto r = fresh();
    assert(publish(io, r) == Status::Ok);
    io.regs[0x8c058 / 4] = 0x408;
    io.regs[0x8c060 / 4] = 0x30200000;
    io.regs[0x8c068 / 4] = 0x40; // unprivileged instruction read
    io.regs[0x8c06c / 4] = 0x12345678;
    assert(withdraw(io, r, false) == Status::Ok);
    const auto &f = io.reported;
    assert(f.fsr == 0x408 && f.far == 0x30200000 && f.syn1 == 0x12345678);
    assert(!f.write() && f.instruction() && !f.privileged() && !strcmp(f.region(), "heap"));
    assert(io.read(0x8c058) == 0x400);
    io.regs[0x8c058 / 4] = 0x402;
    io.regs[0x8c060 / 4] = 0x32400000;
    io.regs[0x8c064 / 4] = 1;
    io.regs[0x8c068 / 4] = 0x30; // privileged data write
    assert(faultStatus(io) == 0x402 && f.far == 0x132400000ULL);
    assert(f.write() && !f.instruction() && f.privileged() && !strcmp(f.region(), "outside"));
    struct Case { uint32_t addr; const char *region; };
    const Case cases[] = {{0x30000000, "control"}, {0x30003fff, "control"}, {0x30004000, "guard"},
                          {0x321fffff, "heap"}, {0x32200000, "guard"}, {0x32400000, "arena"},
                          {0x363fffff, "arena"}, {0x36400000, "outside"}};
    for (const auto &c : cases) {
        Fault sample{c.addr, 0x408, 0, 0};
        assert(!strcmp(sample.region(), c.region));
    }
}

void testQuarantine() {
    Trace refused;
    auto r = fresh();
    refused.blocked = 0xc48;
    assert(publish(refused, r) == Status::RouteChanged && r.modified);
    assert(!refused.read(0x848)); // failed route must not publish VALID
    Trace moved;
    r = fresh();
    assert(publish(moved, r) == Status::Ok);
    moved.writes.clear();
    moved.regs[0x8c024 / 4] = 0x000d0009;
    assert(withdraw(moved, r, true) == Status::RouteChanged && r.modified && moved.writes.empty());
    Trace stolen;
    r = fresh();
    assert(publish(stolen, r) == Status::Ok);
    stolen.changeRouteDuringSync = true;
    assert(withdraw(stolen, r, false) == Status::RouteChanged && r.modified);
    assert(stolen.read(0xc48) == 10 && stolen.read(0x8c020) == 0x80000000);
    Trace fault;
    r = fresh();
    assert(publish(fault, r) == Status::Ok);
    fault.writes.clear();
    fault.regs[0x8c058 / 4] = 0x40000002;
    assert(observe(fault, r) == Status::Fault);
    assert(withdraw(fault, r, true) == Status::Ok && !r.modified);
    assert(fault.writes.front() == 0x848 && !fault.read(0x8c058));
    assert(publish(fault, r) == Status::Ok);
    fault.blocked = 0x848; // failed route revocation: never free or disable the live CB
    assert(withdraw(fault, r, true) == Status::RouteChanged && r.modified && fault.read(0x8c000));
    fault.blocked = UINT32_MAX;
    assert(withdraw(fault, r, true) == Status::Ok);
}

} // namespace

int main() {
    for (bool enabled : {false, true}) {
        optedIn = enabled;
        for (unsigned i = 0; i < 128; ++i) {
            assert(opd_npu::reservedBank(i) == (enabled && (i == 11 || i == 12)));
            assert(opd_npu::reservedSmr(i) == (enabled && (i == 17 || i == 18)));
            assert(opd_npu::reservedSmr(i, 2) == (enabled && i >= 16 && i <= 18));
        }
    }
    testTables();
    testSinglePages();
    testUnknownReset();
    testCensus();
    testLifecycle();
    testNoReleaseAck();
    testFaultDecode();
    testQuarantine();
    std::puts("PASS: AlorP User PD heap-only execute, 4 KiB scatter, fault capture before W1C, ACK reopen, permanent FAULT against delayed DMA");
}
