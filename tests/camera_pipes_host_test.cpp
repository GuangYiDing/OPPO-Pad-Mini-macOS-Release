// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraPipes.h: two cameras on made-up clock registers. While a camera runs, nothing it needs may
// change, whatever the other one does; when the last one stops, everything is as it was before.
#include "../board/opd2515/package/Opd2515CameraPipes.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

using namespace opd2515_cam;
using namespace opd2515_cam_pipes;

static int gFail = 0;

#define EXPECT_EQ(a, b) do { \
    const auto _a = (a); const auto _b = (b); \
    if (_a != _b) { \
        std::fprintf(stderr, "FAIL %s:%d: %s (0x%llx) != %s (0x%llx)\n", __FILE__, __LINE__, #a, \
                     static_cast<unsigned long long>(_a), #b, static_cast<unsigned long long>(_b)); \
        ++gFail; \
    } \
} while (0)
#define EXPECT_TRUE(x) do { \
    if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); ++gFail; } \
} while (0)

// ---- What each receiver needs, copied by hand from the stock device tree (csid0/1, ife0/1) and camcc-alor.c ----
struct StockEngine {
    uint64_t csid, tfe;
    uint32_t pll, rcg, gdsc, mainClk, mainAhb, noc;
    uint32_t spi;
};
static const StockEngine kStock[2] = {
    { 0x9253000, 0x9151000, 0x3000, 0x21018, 0x21004, 0x21030, 0x2105c, 0x21040, 601 },
    { 0x9263000, 0x9171000, 0x4000, 0x21094, 0x21080, 0x210ac, 0x210d8, 0x210bc, 603 },
};
struct StockPhy { uint32_t timerRcg, timerClk, phyClk; };
static const StockPhy kStockPhy[2] = { { 0x20044, 0x2005c, 0x20060 }, { 0x20000, 0x20018, 0x2001c } };   // front: 2, rear: 0

// ---- Registers ----
struct Op {
    char     what;   // 'w' branch, 'r' rate, 'p' PLL, 'd' power domain
    uint32_t at, to;
    bool operator==(const Op &o) const { return what == o.what && at == o.at && to == o.to; }
};

static const uint32_t kXo = 0x1u;   // source 0 is the crystal

struct FakeClocks {
    std::map<uint32_t, uint32_t> reg;
    std::map<uint32_t, bool>     pllOn, domainOn;
    std::vector<Op>              log;
    struct { bool on; uint32_t engine; } runs_[2] = {};   // cameras whose start is complete
    uint32_t failAt = 0, count = 0;                        // the n-th step that can fail does

    FakeClocks() {
        for (const Rate &r : kRates) { reg[r.cmd] = 0; reg[r.cmd + 4u] = kXo; }   // as the boot firmware left them
        for (const Branch &b : kBranches) reg[b.off] = 0x80000000u;
        reg[0x21120] = 0x80000001u;   // one that was on before
    }
    bool fails() { return failAt != 0u && ++count == failAt; }

    // The clocks of the running cameras, at every moment.
    void look(const char *when, uint32_t at) {
        for (uint32_t cam = 0; cam < 2; ++cam) {
            if (!runs_[cam].on) continue;
            const StockEngine &e = kStock[runs_[cam].engine];
            const StockPhy &y = kStockPhy[cam];
            bool ok = pllOn[0] && pllOn[e.pll] && domainOn[runs_[cam].engine];
            ok = ok && reg[0x21064 + 4] == 0x105 && reg[0x212a4 + 4] == 0x105 && reg[0x212cc + 4] == 0x100203;
            ok = ok && reg[e.rcg + 4] == 0x601 && reg[y.timerRcg + 4] == 0x301;
            const uint32_t on[] = { e.mainClk, e.mainAhb, e.noc, y.timerClk, y.phyClk, 0x2137c, 0x2136c, 0x21348, 0x212e4, 0x212f8,
                                    0x212bc, 0x20020 };
            for (const uint32_t off : on) ok = ok && (reg[off] & 1u) != 0u;
            if (!ok) {
                std::fprintf(stderr, "FAIL: camera %u lost a clock at %s 0x%x\n", cam, when, at);
                ++gFail;
            }
        }
    }

    uint32_t rd(uint32_t off) { return reg.count(off) ? reg[off] : 0xdeadbeefu; }
    void wr(uint32_t off, uint32_t v) {
        EXPECT_TRUE(reg.count(off) == 1u);
        log.push_back({ 'w', off, v & 1u });
        reg[off] = v;
        look("branch", off);
    }
    bool runs(uint32_t off) {
        if (fails()) return false;
        // The branches of a TFE do not start while its power domain is off.
        for (uint32_t e = 0; e < 2; ++e) {
            if ((off == kStock[e].mainClk || off == kStock[e].mainAhb || off == kStock[e].noc) && !domainOn[e]) return false;
        }
        return (reg[off] & 1u) != 0u;
    }
    bool pll(const Pll &p, bool on, bool *ours) {
        log.push_back({ 'p', p.base, on ? 1u : 0u });
        if (on) {
            EXPECT_TRUE(!pllOn[p.base]);
            if (fails()) return false;
            EXPECT_EQ(p.l, p.base == 0u ? 0x3eu : 0x25u);
            EXPECT_EQ(p.alpha, p.base == 0u ? 0x8000u : 0x8777u);
            pllOn[p.base] = *ours = true;
        } else {
            // Nothing may still run from it. Source 6 is the PLL of the TFE, the others in use are PLL0.
            for (const Rate &r : kRates) {
                const uint32_t src = (reg[r.cmd + 4u] >> 8) & 7u;
                if (src == 0u) continue;
                EXPECT_TRUE(p.base != (src != 6u ? 0u : (r.cmd == kStock[0].rcg ? kStock[0].pll : kStock[1].pll)));
            }
            pllOn[p.base] = *ours = false;
        }
        look("pll", p.base);
        return true;
    }
    bool rate(uint32_t cmd, uint32_t cfg) {
        log.push_back({ 'r', cmd, cfg });
        for (uint32_t cam = 0; cam < 2; ++cam) {   // not even to the same value
            if (!runs_[cam].on) continue;
            EXPECT_TRUE(cmd != 0x21064 && cmd != 0x212a4 && cmd != 0x212cc);
            EXPECT_TRUE(cmd != kStock[runs_[cam].engine].rcg && cmd != kStockPhy[cam].timerRcg);
        }
        if (cfg != kXo && fails()) return false;
        reg[cmd + 4u] = cfg;
        look("rate", cmd);
        return true;
    }
    bool domain(uint32_t engine, bool on) {
        if (domainOn[engine] == on) return true;   // as the driver does
        log.push_back({ 'd', kEngines[engine].gdsc, on ? 1u : 0u });
        EXPECT_EQ(reg[kStock[engine].noc] & 1u, 0u);   // stock never changes the domain with this clock on
        EXPECT_EQ(reg[kStock[engine].mainClk] & 1u, 0u);
        if (on && fails()) return false;
        domainOn[engine] = on;
        look("domain", engine);
        return true;
    }
    bool sameAs(const FakeClocks &o) {
        for (auto &p : pllOn) if (p.second) return false;
        for (auto &d : domainOn) if (d.second) return false;
        return reg == o.reg;
    }
};

struct Rig {
    FakeClocks clk;
    ClockState st = {};
    uint32_t   busy = 0, engine[2] = { kEngineCount, kEngineCount };

    bool start(CamId cam) {
        engine[cam] = pickEngine(busy);
        EXPECT_TRUE(engine[cam] < kEngineCount);
        busy |= 1u << engine[cam];
        uint32_t at = 0;
        const ClockResult r = clocksOn(clk, &st, streamUser(cam), needsOf(cam, engine[cam]), engine[cam], &at);
        EXPECT_EQ(r == kClocksOn, at == 0u && r == 0u);
        if (r != kClocksOn) { stop(cam); return false; }
        clk.runs_[cam] = { true, engine[cam] };
        clk.look("start", cam);
        return true;
    }
    void stop(CamId cam) {
        clk.runs_[cam].on = false;
        clocksOff(clk, &st, streamUser(cam), engine[cam]);
        busy &= ~(1u << engine[cam]);
        engine[cam] = kEngineCount;
    }
};

static void testUsers() {
    Shared s = {};
    EXPECT_TRUE(take(&s, 1u));
    EXPECT_TRUE(!take(&s, 2u));
    EXPECT_TRUE(!take(&s, 2u));       // twice is once
    EXPECT_TRUE(!giveBack(&s, 2u));
    EXPECT_TRUE(!giveBack(&s, 2u));   // a second time must not take it away from the other one
    EXPECT_TRUE(!giveBack(&s, 8u));   // never had it
    EXPECT_TRUE(giveBack(&s, 1u));
    EXPECT_TRUE(!giveBack(&s, 1u));   // nobody has it: it is off already
    EXPECT_EQ(s.users, 0u);
    // A stream and its sensor give the power domain back together; the sensor of the other camera keeps it.
    take(&s, streamUser(kCamFront));
    take(&s, sensorUser(kCamFront));
    take(&s, sensorUser(kCamRear));
    EXPECT_TRUE(!giveBack(&s, streamUser(kCamFront) | sensorUser(kCamFront)));
    EXPECT_TRUE(giveBack(&s, streamUser(kCamRear) | sensorUser(kCamRear)));
}

static void testEngines() {
    for (uint32_t e = 0; e < 2; ++e) {
        EXPECT_EQ(kEngines[e].csidPa, kStock[e].csid);
        EXPECT_EQ(kEngines[e].tfePa, kStock[e].tfe);
        EXPECT_EQ(kEngines[e].gdsc, kStock[e].gdsc);
        EXPECT_EQ(kEngines[e].nocBranch, kStock[e].noc);
        EXPECT_EQ(kEngines[e].intid, kStock[e].spi + 32u);   // Arm IHI 0069: SPIs begin at INTID 32
    }
    EXPECT_EQ(pickEngine(0u), 0u);
    EXPECT_EQ(pickEngine(1u), 1u);
    EXPECT_EQ(pickEngine(2u), 0u);
    EXPECT_EQ(pickEngine(3u), kEngineCount);   // none is free
}

// A camera that is alone: exactly what the driver wrote when it knew only one, in the same order.
static void testAloneAsBefore() {
    for (uint32_t cam = 0; cam < 2; ++cam) {
        const StockPhy &y = kStockPhy[cam];
        const std::vector<Op> on = {
            { 'p', 0x0000, 1 }, { 'p', 0x3000, 1 },
            { 'r', 0x21064, 0x105 }, { 'r', 0x212a4, 0x105 }, { 'r', y.timerRcg, 0x301 }, { 'r', 0x21018, 0x601 }, { 'r', 0x212cc, 0x100203 },
            { 'd', 0x21004, 1 },
            { 'w', 0x2137c, 1 }, { 'w', 0x2136c, 1 }, { 'w', 0x21348, 1 }, { 'w', 0x212e4, 1 }, { 'w', 0x212f8, 1 }, { 'w', 0x21330, 1 },
            { 'w', 0x2105c, 1 }, { 'w', 0x21030, 1 }, { 'w', 0x21040, 1 }, { 'w', 0x210bc, 1 }, { 'w', 0x21120, 1 }, { 'w', 0x212bc, 1 },
            { 'w', 0x20020, 1 }, { 'w', y.timerClk, 1 }, { 'w', y.phyClk, 1 },
        };
        const std::vector<Op> off = {
            { 'w', y.phyClk, 0 }, { 'w', y.timerClk, 0 }, { 'w', 0x20020, 0 }, { 'w', 0x212bc, 0 }, { 'w', 0x21120, 1 }, { 'w', 0x210bc, 0 },
            { 'w', 0x21040, 0 }, { 'w', 0x21030, 0 }, { 'w', 0x2105c, 0 }, { 'w', 0x21330, 0 }, { 'w', 0x212f8, 0 }, { 'w', 0x212e4, 0 },
            { 'w', 0x21348, 0 }, { 'w', 0x2136c, 0 }, { 'w', 0x2137c, 0 },
            { 'd', 0x21004, 0 },
            { 'r', 0x21064, kXo }, { 'r', 0x212a4, kXo }, { 'r', y.timerRcg, kXo }, { 'r', 0x21018, kXo }, { 'r', 0x212cc, kXo },
            { 'p', 0x3000, 0 }, { 'p', 0x0000, 0 },
        };
        Rig r;
        EXPECT_TRUE(r.start(static_cast<CamId>(cam)));
        EXPECT_EQ(r.engine[cam], 0u);
        EXPECT_TRUE(r.clk.log == on);
        r.clk.log.clear();
        r.stop(static_cast<CamId>(cam));
        EXPECT_TRUE(r.clk.log == off);
        EXPECT_TRUE(r.clk.sameAs(FakeClocks()));
    }
}

// Every order of starts and stops, six steps long. FakeClocks::look() checks the running cameras after every single write.
static void testEveryOrder() {
    uint32_t both = 0;
    for (uint32_t plan = 0; plan < 64u; ++plan) {
        Rig r;
        for (uint32_t step = 0; step < 6u; ++step) {
            const CamId cam = static_cast<CamId>((plan >> step) & 1u);
            if (r.clk.runs_[cam].on) r.stop(cam);
            else EXPECT_TRUE(r.start(cam));
            if (r.busy == 3u) { EXPECT_TRUE(r.engine[0] != r.engine[1]); ++both; }
        }
        for (uint32_t cam = 0; cam < 2; ++cam) if (r.clk.runs_[cam].on) r.stop(static_cast<CamId>(cam));
        EXPECT_TRUE(r.clk.sameAs(FakeClocks()));
        for (const Shared &s : r.st.branch) EXPECT_EQ(s.users, 0u);
    }
    EXPECT_TRUE(both > 50u);
}

// The second camera does not start, at each step where that can happen. The first one must not notice.
static void testSecondFails() {
    uint32_t failures = 0;
    for (uint32_t first = 0; first < 2; ++first) {
        for (uint32_t at = 1; at < 60u; ++at) {
            Rig r;
            const CamId a = static_cast<CamId>(first), b = static_cast<CamId>(first ^ 1u);
            EXPECT_TRUE(r.start(a));
            r.clk.failAt = at;
            if (r.start(b)) { r.stop(b); r.stop(a); break; }
            ++failures;
            EXPECT_TRUE(r.clk.runs_[a].on);
            r.clk.look("failure", at);
            r.clk.failAt = 0;
            EXPECT_TRUE(r.start(b));   // and it can try again
            r.stop(a);
            r.stop(b);
            EXPECT_TRUE(r.clk.sameAs(FakeClocks()));
        }
    }
    EXPECT_TRUE(failures >= 2u * 15u);   // PLL, 2 rates, domain and at least 11 branches
}

static void testWindows() {
    EXPECT_EQ(kEngines[0].iova, 0x10000000u);   // as before
    EXPECT_EQ(windowL2Index(0u), 0x80u);
    EXPECT_EQ(windowL2Index(1u), 0xa0u);        // 64 MiB behind it, in steps of 2 MiB
    EXPECT_EQ(kWindowBlocks, 32u);
    // Slots 4 MiB apart, or 16 MiB in full resolution. No slot of one camera reaches into the window of the other.
    for (uint32_t slot = 0; slot < 4u; ++slot) {
        EXPECT_EQ(slotIova(0u, slot, 0x400000u), 0x10000000u + slot * 0x400000u);
        EXPECT_EQ(slotIova(1u, slot, 0x400000u), 0x14000000u + slot * 0x400000u);
        EXPECT_EQ(slotIova(0u, slot, 0x1000000u), 0x10000000u + slot * 0x1000000u);
        EXPECT_EQ(slotIova(1u, slot, 0x1000000u), 0x14000000u + slot * 0x1000000u);
    }
    // The write engine takes the address in units of 256 bytes.
    for (const Engine &e : kEngines) EXPECT_EQ(e.iova & 0xffu, 0u);
}

// Page tables as the SMMU sees them: what has been cleaned out of the cache.
struct FakeTables {
    std::vector<uint64_t> cpu, mem;
    uint32_t ring = 0;   // which ring is mapped: 0 or 1
    bool     used[2] = {};
    FakeTables() : cpu(kTablePages * 512u, 0x5555555555555557ull), mem(cpu) {}
    uint64_t tablePa(uint32_t page) { return 0x880000000ull + page * 0x3000ull; }   // not one after the other
    uint64_t ringPa(uint32_t page) { return ringPageOf(ring, page); }
    static uint64_t ringPageOf(uint32_t ring, uint32_t page) { return 0x900000000ull + ring * 0x40000000ull + page * 0x2000ull; }
    void clean(const void *va, uint32_t bytes) {
        const size_t at = static_cast<size_t>(static_cast<const uint64_t *>(va) - cpu.data());
        EXPECT_TRUE(at % 8u == 0u && bytes % 64u == 0u && at + bytes / 8u <= cpu.size());
        std::memcpy(&mem[at], &cpu[at], bytes);
        for (uint32_t r = 0; r < 2; ++r) if (used[r]) look(r);
    }
    // 0 = fault
    uint64_t walk(uint32_t iova) {
        const uint64_t l1 = mem[iova >> 30];
        if ((l1 & 3u) != 3u) return 0;
        EXPECT_EQ(l1 & ~0xfffull, tablePa(1));
        const uint64_t l2 = mem[512u + ((iova >> 21) & 0x1ffu)];
        if ((l2 & 3u) != 3u) return 0;
        const uint64_t page = ((l2 & ~0xfffull) - 0x880000000ull) / 0x3000u;
        EXPECT_TRUE(page >= 2u && page < kTablePages && tablePa(static_cast<uint32_t>(page)) == (l2 & ~0xfffull));
        const uint64_t l3 = mem[page * 512u + ((iova >> 12) & 0x1ffu)];
        EXPECT_EQ(l3 & 3u, 3u);   // never a table that is not complete yet
        return l3 & 0xfffffff000ull;
    }
    void look(uint32_t r) {
        for (uint32_t off = 0; off < kCamRingDmaBytes; off += 0x1000u) {
            if (walk(kEngines[r].iova + off) == ringPageOf(r, off >> 12)) continue;
            std::fprintf(stderr, "FAIL: ring %u is wrong at 0x%x\n", r, off);
            ++gFail;
            return;
        }
    }
};

static void testTables() {
    FakeTables t;
    emptyTables(t, t.cpu.data());
    for (uint32_t iova = 0; iova < 0x40000000u; iova += 0x200000u) EXPECT_EQ(t.walk(iova), 0u);
    mapWindow(t, t.cpu.data(), 0u);
    t.used[0] = true;   // from here on it is looked at after each write to memory
    t.look(0u);
    EXPECT_EQ(t.walk(kEngines[0].iova - 0x1000u), 0u);
    EXPECT_EQ(t.walk(kEngines[1].iova), 0u);
    for (uint32_t round = 0; round < 2; ++round) {   // the other one comes and goes, while the first and then while the second runs
        const uint32_t stays = round, comes = round ^ 1u;
        t.ring = comes;
        mapWindow(t, t.cpu.data(), comes);
        t.used[comes] = true;
        t.look(comes);
        EXPECT_EQ(t.walk(kEngines[1].iova + kCamRingDmaBytes), 0u);
        t.used[round == 0 ? stays : comes] = false;
        unmapWindow(t, t.cpu.data(), round == 0 ? stays : comes);
        const uint32_t left = round == 0 ? comes : stays, gone = left ^ 1u;
        for (uint32_t off = 0; off < kCamRingDmaBytes; off += 0x200000u) EXPECT_EQ(t.walk(kEngines[gone].iova + off), 0u);
        t.look(left);
    }
}

int main() {
    testUsers();
    testEngines();
    testAloneAsBefore();
    testEveryOrder();
    testSecondFails();
    testWindows();
    testTables();
    if (gFail) { std::fprintf(stderr, "camera_pipes_host_test: %d failures\n", gFail); return 1; }
    std::printf("camera_pipes_host_test: OK\n");
    return 0;
}
