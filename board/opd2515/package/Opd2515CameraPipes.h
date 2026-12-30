// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): both cameras at the same time. Which receiver a camera gets, which clocks that takes, and when
// something that both need may be switched off. No kernel dependency: tests/camera_pipes_host_test.cpp runs the same code against
// made-up registers.
//
// Where the numbers come from (OPPO's published kernel source and the device tree in it):
//   receivers   qcom,csid0/csid1 (csid1080) and qcom,ife0/ife1 (mc_tfe1080). Each pair is the same block twice; the camera driver has
//               one register table for both, and need_top_cfg = 0 there means that nothing has to be routed between a CSID and its TFE.
//   clocks      camcc-alor.c: cam_cc_tfe_1_clk_src runs from PLL4 as cam_cc_tfe_0_clk_src does from PLL3, with equal settings.
//   memory      msm_cam_smmu_ife is one context with one stream ID for all receivers, so there is one page table with a window for each.
//   bus         interconnect alor.c: the vote MM1 is a switch, not an amount. Two cameras need it no more than one.
#ifndef OPD2515_CAMERA_PIPES_H
#define OPD2515_CAMERA_PIPES_H

#include "Opd2515CameraProto.h"

namespace opd2515_cam_pipes {

using opd2515_cam::CamId;

// ---- Something that several need ----
// A bit for each user instead of a number: taking it twice, or giving back what one does not have, changes nothing.
struct Shared { uint32_t users; };

// True: nobody had it, so it has to be switched on now.
static inline bool take(Shared *s, uint32_t who) {
    const bool first = (s->users == 0u);
    s->users |= who;
    return first;
}

// True: this was the last one, so it has to be switched off now.
static inline bool giveBack(Shared *s, uint32_t who) {
    const bool last = (s->users & who) != 0u && (s->users & ~who) == 0u;
    s->users &= ~who;
    return last;
}

// The sensor of a camera can be on without a stream ("cam probe").
static inline uint32_t streamUser(CamId cam) { return 1u << cam; }
static inline uint32_t sensorUser(CamId cam) { return 4u << cam; }

// ---- Receivers ----
struct Engine {
    uint64_t csidPa, tfePa;
    uint32_t gdsc;        // power domain of the TFE
    uint32_t nocBranch;   // clock of the camera NoC's side of it
    uint32_t iova;        // its window, as large as a ring
    uint32_t intid;       // interrupt line of the CSID, rising edge (SPI n is INTID 32 + n)
};
constexpr uint32_t kEngineCount = 2u;
constexpr Engine kEngines[kEngineCount] = {
    { opd2515_cam::kCsid0Pa, opd2515_cam::kTfe0Pa, 0x21004u, 0x21040u, opd2515_cam::kCamIovaBase, 32u + 601u },
    { 0x09263000ULL, 0x09171000ULL, 0x21080u, 0x210bcu, opd2515_cam::kCamIovaBase + opd2515_cam::kCamRingDmaBytes, 32u + 603u },
};

// `busy` has a bit for each receiver in use; kEngineCount = none is free. The first one comes first, so a camera that is alone
// always has that.
static inline uint32_t pickEngine(uint32_t busy) {
    uint32_t e = 0u;
    while (e < kEngineCount && (busy & (1u << e)) != 0u) ++e;
    return e;
}

// Where the write engine of a receiver puts a slot. The second window is laid out as the first.
static inline uint32_t slotIova(uint32_t engine, uint32_t slot, uint32_t slotBytes) {
    return kEngines[engine].iova + (opd2515_cam::slotDmaIova(slot, slotBytes) - opd2515_cam::kCamIovaBase);
}

// ---- Memory windows ----
constexpr uint32_t kBlockShift   = 21u;                                           // 2 MiB, one L3 table
constexpr uint32_t kWindowBlocks = opd2515_cam::kCamRingDmaBytes >> kBlockShift;
constexpr uint32_t kTablePages   = 2u + kEngineCount * kWindowBlocks;             // L1, L2, and an L3 table for each block of each window
static inline uint32_t windowL2Index(uint32_t engine) { return (kEngines[engine].iova >> kBlockShift) & 0x1ffu; }

// Io: tablePa(page) and ringPa(page): physical address of a 4 KiB page of the tables and of the ring; clean(va, bytes): writes it back
// from the cache to memory.
template <class Io>
static inline void emptyTables(Io &io, uint64_t *tables) {
    for (uint32_t i = 0u; i < 2u * 512u; ++i) tables[i] = 0ULL;
    tables[(opd2515_cam::kCamIovaBase >> 30) & 0x1ffu] = io.tablePa(1u) | 3ULL;
    io.clean(tables, 0x2000u);
}

// Maps a ring in the window of a receiver. The other camera may be using the tables: its entries are not touched, and an entry of the
// L2 table is written only when the L3 table behind it is in memory. What was not mapped is not in the TLB, so there is nothing to
// throw out of it.
template <class Io>
__attribute__((noinline))
void mapWindow(Io &io, uint64_t *tables, uint32_t engine) {
    const uint32_t first = 2u + engine * kWindowBlocks;
    uint64_t *l3 = tables + static_cast<uint64_t>(first) * 512u;
    for (uint32_t p = 0u; p < kWindowBlocks * 512u; ++p) l3[p] = opd2515_cam::buildSmmuL3Pte(io.ringPa(p));
    io.clean(l3, kWindowBlocks * 0x1000u);
    uint64_t *l2 = tables + 512u + windowL2Index(engine);
    for (uint32_t k = 0u; k < kWindowBlocks; ++k) __atomic_store_n(&l2[k], io.tablePa(first + k) | 3ULL, __ATOMIC_RELAXED);
    io.clean(l2, kWindowBlocks * 8u);
}

// The TLB has to forget it after this.
template <class Io>
static inline void unmapWindow(Io &io, uint64_t *tables, uint32_t engine) {
    uint64_t *l2 = tables + 512u + windowL2Index(engine);
    for (uint32_t k = 0u; k < kWindowBlocks; ++k) __atomic_store_n(&l2[k], 0ULL, __ATOMIC_RELAXED);
    io.clean(l2, kWindowBlocks * 8u);
}

// ---- Clocks ----
enum Need : uint32_t { kAny = 1u, kForEngine0 = 2u, kForEngine1 = 4u, kForFront = 8u, kForRear = 16u };
static inline uint32_t needsOf(CamId cam, uint32_t engine) { return kAny | (kForEngine0 << engine) | (kForFront << cam); }

struct Pll    { uint32_t base, l, alpha, user, need; };
struct Rate   { uint32_t cmd, cfg, need; };
struct Branch { uint32_t off, need, wait; };   // `wait`: who has to see it run. The others only switch it on.

constexpr Pll kPlls[] = {
    { 0x0000u, 0x3eu, 0x8000u, 0x8408u, kAny },          // PLL0, 1200 MHz
    { 0x3000u, 0x25u, 0x8777u, 0x0408u, kForEngine0 },   // PLL3, 720.56 MHz
    { 0x4000u, 0x25u, 0x8777u, 0x0408u, kForEngine1 },   // PLL4, 720.56 MHz
};
constexpr Rate kRates[] = {
    { 0x21064u, (1u << 8) | 5u,              kAny },          // cphy_rx 400 MHz
    { 0x212a4u, (1u << 8) | 5u,              kAny },          // csid 400 MHz
    { 0x20044u, (3u << 8) | 1u,              kForFront },     // csi2phytimer 400 MHz
    { 0x20000u, (3u << 8) | 1u,              kForRear },      // csi0phytimer 400 MHz
    { 0x21018u, (6u << 8) | 1u,              kForEngine0 },   // tfe_0 360.28 MHz
    { 0x21094u, (6u << 8) | 1u,              kForEngine1 },   // tfe_1 360.28 MHz
    { 0x212ccu, (1u << 20) | (2u << 8) | 3u, kAny },          // camnoc_rt_axi 300 MHz
};
// The camera NoC gets the clocks of all three TFEs, whichever is in use.
constexpr Branch kBranches[] = {
    { 0x2137cu, kAny,        kAny },         // cam_top_ahb
    { 0x2136cu, kAny,        kAny },         // cam_top_fast_ahb
    { 0x21348u, kAny,        0u },           // core_ahb
    { 0x212e4u, kAny,        kAny },         // camnoc_rt_axi
    { 0x212f8u, kAny,        0u },           // camnoc_nrt_axi
    { 0x21330u, kAny,        kAny },         // qdss_debug_xo
    { 0x2105cu, kForEngine0, kForEngine0 },  // tfe_0_main_fast_ahb
    { 0x21030u, kForEngine0, kForEngine0 },  // tfe_0_main
    { 0x210d8u, kForEngine1, kForEngine1 },  // tfe_1_main_fast_ahb
    { 0x210acu, kForEngine1, kForEngine1 },  // tfe_1_main
    { 0x21040u, kAny,        kForEngine0 },  // camnoc_rt_tfe_0_main
    { 0x210bcu, kAny,        kForEngine1 },  // camnoc_rt_tfe_1_main
    { 0x21120u, kAny,        0u },           // camnoc_rt_tfe_2_main
    { 0x212bcu, kAny,        kAny },         // csid
    { 0x20020u, kAny,        kAny },         // csid_csiphy_rx
    { 0x2005cu, kForFront,   kForFront },    // csi2phytimer
    { 0x20060u, kForFront,   kForFront },    // csiphy2
    { 0x20018u, kForRear,    kForRear },     // csi0phytimer
    { 0x2001cu, kForRear,    kForRear },     // csiphy0
};
constexpr uint32_t kPllCount    = sizeof(kPlls) / sizeof(kPlls[0]);
constexpr uint32_t kRateCount   = sizeof(kRates) / sizeof(kRates[0]);
constexpr uint32_t kBranchCount = sizeof(kBranches) / sizeof(kBranches[0]);

// All zero at first.
struct ClockState {
    Shared   pll[kPllCount];
    bool     pllOurs[kPllCount];          // it did not run before
    Shared   rate[kRateCount];
    uint32_t rateSaved[kRateCount];
    Shared   branch[kBranchCount];
    uint32_t branchSaved[kBranchCount];
};

enum ClockResult : uint32_t { kClocksOn = 0u, kPllFailed, kRateFailed, kDomainFailed, kBranchFailed };

// Stock stops the NoC's side of a TFE before the power domain of that TFE changes. Here the other camera keeps this clock on, so it is
// interrupted. Returns what quietEnd() has to write, 0 = nothing.
template <class Io>
static inline uint32_t quietBegin(Io &io, const ClockState &c, uint32_t who, uint32_t engine) {
    for (uint32_t i = 0u; i < kBranchCount; ++i) {
        if (kBranches[i].off != kEngines[engine].nocBranch || (c.branch[i].users & ~who) == 0u) continue;
        const uint32_t was = io.rd(kBranches[i].off);
        if ((was & 1u) == 0u) return 0u;
        io.wr(kBranches[i].off, was & ~1u);
        return was;
    }
    return 0u;
}
template <class Io>
static inline void quietEnd(Io &io, uint32_t engine, uint32_t was) {
    if (was != 0u) io.wr(kEngines[engine].nocBranch, was);
}

// Io: rd(off), wr(off, value), runs(off): waits for a branch; pll(entry, on, &ours); rate(cmd, cfg); domain(engine, on).
// After a failure clocksOff() takes back what was done.
template <class Io>
__attribute__((noinline))
ClockResult clocksOn(Io &io, ClockState *c, uint32_t who, uint32_t needs, uint32_t engine, uint32_t *failedAt) {
    *failedAt = 0u;
    for (uint32_t i = 0u; i < kPllCount; ++i) {
        if ((kPlls[i].need & needs) == 0u || !take(&c->pll[i], who)) continue;
        if (!io.pll(kPlls[i], true, &c->pllOurs[i])) { *failedAt = kPlls[i].base; return kPllFailed; }
    }

    // The old settings are kept before the first change, so that the clocks can go back to them.
    const uint32_t quiet = quietBegin(io, *c, who, engine);
    ClockResult r = kClocksOn;
    for (uint32_t i = 0u; i < kRateCount; ++i) {
        if ((kRates[i].need & needs) == 0u || !take(&c->rate[i], who)) continue;
        c->rateSaved[i] = io.rd(kRates[i].cmd + 4u);
        if (!io.rate(kRates[i].cmd, kRates[i].cfg)) { *failedAt = kRates[i].cmd; r = kRateFailed; }
    }
    if (r == kClocksOn && !io.domain(engine, true)) { *failedAt = kEngines[engine].gdsc; r = kDomainFailed; }
    quietEnd(io, engine, quiet);
    if (r != kClocksOn) return r;

    for (uint32_t i = 0u; i < kBranchCount; ++i) {
        const Branch &b = kBranches[i];
        if ((b.need & needs) == 0u) continue;
        if (take(&c->branch[i], who)) {
            c->branchSaved[i] = io.rd(b.off);
            io.wr(b.off, io.rd(b.off) | 1u);
        }
        if ((b.wait & needs) != 0u && !io.runs(b.off)) { *failedAt = b.off; return kBranchFailed; }
    }
    return kClocksOn;
}

// The clocks go back to their old settings before the PLLs stop.
template <class Io>
__attribute__((noinline))
void clocksOff(Io &io, ClockState *c, uint32_t who, uint32_t engine) {
    if ((c->pll[0].users & who) == 0u) return;   // clocksOn() begins with this one
    for (uint32_t i = kBranchCount; i-- > 0u;) {
        if (!giveBack(&c->branch[i], who)) continue;
        io.wr(kBranches[i].off, (io.rd(kBranches[i].off) & ~1u) | (c->branchSaved[i] & 1u));
    }
    const uint32_t quiet = quietBegin(io, *c, who, engine);
    (void)io.domain(engine, false);
    for (uint32_t i = 0u; i < kRateCount; ++i) {
        if (!giveBack(&c->rate[i], who)) continue;
        if (io.rd(kRates[i].cmd + 4u) != c->rateSaved[i]) (void)io.rate(kRates[i].cmd, c->rateSaved[i]);
    }
    quietEnd(io, engine, quiet);
    for (uint32_t i = kPllCount; i-- > 0u;) {
        if (giveBack(&c->pll[i], who)) (void)io.pll(kPlls[i], false, &c->pllOurs[i]);
    }
}

static_assert((kEngines[0].iova >> 30) == ((kEngines[1].iova + opd2515_cam::kCamRingDmaBytes - 1u) >> 30), "one L2 table for both windows");
static_assert((kWindowBlocks * 8u) % 64u == 0u && ((kEngines[0].iova >> kBlockShift) * 8u) % 64u == 0u,
              "the L2 entries of a window fill whole cache lines");

} // namespace opd2515_cam_pipes

#endif // OPD2515_CAMERA_PIPES_H
