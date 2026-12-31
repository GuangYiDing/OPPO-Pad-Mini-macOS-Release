// SPDX-License-Identifier: BSD-2-Clause-Patent
// The RC panel mask of Opd2515DpuProbe.cpp around a loss of the display's power. tests/test_panel_mask_rebuild.py cuts the mask, colour,
// opd2515_dpu_power_save() and powerBackLocked() out of the driver into panel_mask_rebuild.inc and builds this file with it, so the driver's
// own code runs here on a model of the registers.
//
// The model: RC and PCC registers are written into a shadow and read from the active set. A frame copies a unit's shadow to its active
// set only when CTL0_FLUSH has the DSPP bit (29) and that DSPP's DSPP_n_FLUSH names the sub-block (RC bit 10, PCC bit 4). DSPP_n_FLUSH reads
// as 0 and a write replaces what it held; CTL0_FLUSH keeps pending bits and reads them back. The RC SRAM is filled directly through RC0's
// data port. A power loss puts RC and PCC back to their reset values, empties the SRAM and drops every pending flush; opd2515_dispcold keeps
// no RC words.
#include <atomic>
#include <thread>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>
#include "Opd2515DispGate.h"
#include "Opd2515Colour.h"

#define CHECK(x) do { if (!(x)) { std::printf("panel_mask_rebuild_host_test: line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {

constexpr uint32_t kRcIdle = 0x20000000u, kCtlFlush = 0x20018u, kFrames = 0x18f0acu, kCtlDspp = 1u << 29;
constexpr uint32_t kRcUnit[2] = {0x109800u, 0x111800u}, kRcSpan = 0x5cu, kRcData = 0x28u;
constexpr uint32_t kPccUnit[2] = {0x107700u, 0x10f700u}, kPccSpan = 0x80u;
constexpr uint32_t kDsppFlushReg[2] = {0x2013cu, 0x20140u}, kSubRc = 1u << 10, kSubPcc = 1u << 4;

struct Model {
    std::map<uint32_t, uint32_t> regs;      // everything else, read as written
    std::map<uint32_t, uint32_t> shadow, active;
    uint32_t dsppFlush[2] = {};
    std::vector<uint32_t> sram;             // half-words as the data port of RC0 took them
    uint32_t sramLoads = 0;                 // strobes that started at address zero
    uint32_t dataWrites = 0;
    bool frames = true;                     // the panel takes pictures; asleep it takes none, and no flush is taken over
    void (*onDataWrite)(uint32_t n) = nullptr;
    void (*onDsppFlush)(uint32_t bits) = nullptr;

    static bool in(uint32_t off, const uint32_t (&units)[2], uint32_t span, uint32_t *unit) {
        for (uint32_t u = 0; u < 2u; ++u) if (off >= units[u] && off < units[u] + span) { *unit = u; return true; }
        return false;
    }
    void reset() {
        regs.clear();
        sramLoads = dataWrites = 0;
        regs[0x20130u] = 3u;                       // CTL0: LM0 | LM1
        regs[0x200f4u] = 2u;                       // CTL0 -> INTF1
        regs[0x104004u] = 2520u << 16 | 840u;      // the two mixers
        regs[0x10c004u] = 2520u << 16 | 840u;
        powerLost();
    }
    void powerLost() {
        shadow.clear();
        active.clear();
        for (uint32_t base : kRcUnit) shadow[base] = active[base] = kRcIdle;
        dsppFlush[0] = dsppFlush[1] = 0u;
        regs[kCtlFlush] = 0u;
        sram.clear();
    }
    void take(uint32_t unit, const uint32_t (&units)[2], uint32_t span) {
        for (uint32_t o = 0; o < span; o += 4u) {
            const auto it = shadow.find(units[unit] + o);
            if (it != shadow.end()) active[it->first] = it->second;
        }
    }
    void frame() {   // a frame begins and takes over what was flushed
        ++regs[kFrames];
        if (regs[kCtlFlush] & kCtlDspp) {
            for (uint32_t u = 0; u < 2u; ++u) {
                if (dsppFlush[u] & kSubRc) take(u, kRcUnit, kRcSpan);
                if (dsppFlush[u] & kSubPcc) take(u, kPccUnit, kPccSpan);
            }
        }
        regs[kCtlFlush] = 0u;
        dsppFlush[0] = dsppFlush[1] = 0u;
    }
    uint32_t rd(uint32_t off) {
        uint32_t u;
        if (off == kDsppFlushReg[0] || off == kDsppFlushReg[1]) return 0u;
        if (in(off, kRcUnit, kRcSpan, &u) || in(off, kPccUnit, kPccSpan, &u)) return active[off];
        return regs[off];
    }
    void wr(uint32_t off, uint32_t v) {
        uint32_t u;
        if (off == kRcUnit[0] + kRcData) {
            if (v & (1u << 30)) {
                sram.clear();
                ++sramLoads;
            }
            sram.push_back(v & 0x3ffffu);
            if (onDataWrite) onDataWrite(++dataWrites);
            return;
        }
        if (off == kDsppFlushReg[0] || off == kDsppFlushReg[1]) {
            dsppFlush[off == kDsppFlushReg[1]] = v;
            if (onDsppFlush) onDsppFlush(v);
            return;
        }
        if (in(off, kRcUnit, kRcSpan, &u) || in(off, kPccUnit, kPccSpan, &u)) { shadow[off] = v; return; }
        if (off == kCtlFlush) v |= regs[off];
        regs[off] = v;
    }
};
Model gModel;

}  // namespace

// ---- What the driver's code calls ------------------------------------------------------------------------------------------------------
struct IOLock {};
static bool busy = false;
static bool IOLockTryLock(IOLock *) { return !busy; }
struct sysctl_oid {};
struct sysctl_req { const int32_t *newptr; size_t newlen; int32_t old; };
#undef USER_ADDR_NULL
#define USER_ADDR_NULL nullptr
static int sysctl_io_number(sysctl_req *req, int32_t old, int, int32_t *out, void *) {
    req->old = old;
    if (req->newptr) *out = *req->newptr;
    return 0;
}
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static void IOSleep(unsigned) { if (gModel.frames) gModel.frame(); }
static std::atomic<bool> draining{false}, handedBack{false};
static void IODelay(unsigned) { draining = true; std::this_thread::yield(); }
static int sm8845_usbcon_printf(const char *, ...) { return 0; }
static unsigned gBootMask = 1u;
static bool PE_parse_boot_argn(const char *, void *out, int) {
    *static_cast<unsigned *>(out) = gBootMask;
    return true;
}
static uint32_t mmioRd32(volatile uint8_t *, uint32_t off) { return gModel.rd(off); }
static thread_local void (*onWrite)(uint32_t) = nullptr;
static void mmioWr32(volatile uint8_t *, uint32_t off, uint32_t v) { gModel.wr(off, v); if (onWrite) onWrite(off); }

constexpr uint32_t kPanelWidth = 1680u, kPanelHeight = 2520u, kCtl0FlushOff = kCtlFlush, kIntf1Frame = kFrames;
struct DirectState {
    volatile uint8_t *mdss = nullptr;
    bool live = false;
    volatile uint8_t *smmu = nullptr;
    uint32_t cbOff = 0;
    uint32_t lastIova = 0, lastStride = 0, flipCount = 0;
};
static DirectState gDir;
static volatile uint32_t gUlpsActive = 0u;
static volatile uint32_t gAlsRampGen = 0u;
static volatile uint32_t gAlsRampBusy = 0u;
static IOLock gLock;
static IOLock *gDsiLock = &gLock, *gCb3Lock = &gLock;
static bool gPanelAsleep = false;
static uint32_t gFlips = 0, gBankCalls = 0;
static int gSaveRc = 0, gRestoreRc = 0;
static bool gSaveLosesPower = false, gRestoreLosesPower = false;

static bool externalIdle(void) { return true; }
static uint32_t bankBack(void) { ++gBankCalls; return 0u; }
static int opd2515_dispcold_save(void) {
    if (gSaveLosesPower) gModel.powerLost();
    return gSaveRc;
}
static int opd2515_dispcold_restore(void) {
    if (gRestoreLosesPower) gModel.powerLost();
    return gRestoreRc;
}
static void flipLocked(uint32_t, uint32_t) {
    ++gFlips;
    mmioWr32(gDir.mdss, kCtl0FlushOff, 3u);
}

using boolean_t = bool;
constexpr bool FALSE = false;
static bool irqEnabled = true;
static bool ml_set_interrupts_enabled(bool enabled) {
    const bool old = irqEnabled;
    irqEnabled = enabled;
    return old;
}
static int gVblank;
namespace opd2515_disp { static void vblankSuspendAndDrain(int *) {} }
static void dpoEmergencyKill(bool) {}
static uint32_t native_ufs_dpu_state;
static void arefEnd() {}
static void restoreBank() {}
static void pipesToPanel(bool);
#include "panel_mask_rebuild.inc"
static void pipesToPanel(bool) {
    if (__atomic_load_n(&gRcOwned, __ATOMIC_ACQUIRE)) {
        restorePanelMask();
        mmioWr32(gDir.mdss, kCtlFlush, kCtlDspp);
    }
    handedBack = true;
}

// ---- Checks --------------------------------------------------------------------------------------------------------------------------------
namespace {

constexpr uint32_t kOn = 0x0f11u;
uint8_t gFakeMdss;

bool maskLoaded() {
    constexpr uint32_t words = sizeof(kMaskData) / sizeof(kMaskData[0]);
    if (gModel.sram.size() != 2u * words) return false;
    for (uint32_t i = 0; i < words; ++i) {
        if (gModel.sram[2u * i] != static_cast<uint32_t>(kMaskData[i] & 0x3ffffu)) return false;
        if (gModel.sram[2u * i + 1u] != static_cast<uint32_t>(kMaskData[i] >> 18)) return false;
    }
    return true;
}
// What the panel shows: the active configuration of both units.
bool unitsOn() { return gModel.active[kRcUnit[0] + 4u] == kOn && gModel.active[kRcUnit[1] + 4u] == kOn && maskLoaded(); }
bool unitsOff() { return gModel.active[kRcUnit[0] + 4u] == 0u && gModel.active[kRcUnit[1] + 4u] == 0u; }
bool shadowOn() { return gModel.shadow[kRcUnit[0] + 4u] == kOn && gModel.shadow[kRcUnit[1] + 4u] == kOn; }
bool colourShown() { return gModel.active[kPccUnit[0]] == 1u && gModel.active[kPccUnit[1]] == 1u; }

// Direct scan-out live, the mask taken by a frame at start, the panel asleep and its lanes resting.
void boot(unsigned bootMask = 1u, uint32_t kelvin = 0u) {
    gModel.reset();
    gModel.frames = true;
    gDir = {};
    gDir.mdss = &gFakeMdss;
    gDir.live = true;
    gDir.lastIova = 0x1000u;
    gDir.lastStride = 6720u;
    gRcOwned = false;
    gColourKelvin = 0u;
    gFlipHold = 0u;
    gAlsRampGen = 0u;
    gAlsRampBusy = 0u;
    gFlips = 0u;
    gMdss = {};
    gPccStaged = false;
    gColourGate = {};
    gColourReady = true;
    gBootMask = bootMask;
    gSaveRc = 0;
    gRestoreRc = 0;
    gSaveLosesPower = gRestoreLosesPower = false;
    gModel.onDataWrite = nullptr;
    gModel.onDsppFlush = nullptr;
    initPanelMask();
    if (kelvin) {
        CHECK(colourWrite(kelvin));
        gModel.frame();
        CHECK(colourShown() && (bootMask == 0u || unitsOn()));
    }
    gPanelAsleep = true;
    gUlpsActive = 0x1fu;
    gModel.frames = false;
}

// The panel wakes and the first frame takes over what is pending.
void wake() {
    gPanelAsleep = false;
    gModel.frames = true;
    gModel.frame();
}

// opd2515_dpu_power_save() took the power, opd2515_dpu_power_back() rebuilt the display.
int deepSleep() {
    gSaveRc = 0;
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == 0);
    CHECK(opd2515_dispgate::isClosed(gMdss));
    gRestoreRc = 1;
    gRestoreLosesPower = false;
    uint32_t bank = 0;
    return powerBackLocked(&bank);
}

void test_boot_mask() {
    boot();
    CHECK(gRcOwned && unitsOn() && maskLoaded() && gModel.sramLoads == 1u);
}

void test_mask_back_after_rebuild() {
    boot();
    CHECK(deepSleep() == 1);
    CHECK(!opd2515_dispgate::isClosed(gMdss));
    CHECK(maskLoaded() && gModel.sramLoads == 2u && shadowOn() && unitsOff());   // waits for the panel's wake
    CHECK((gModel.regs[kCtlFlush] & kCtlDspp) != 0u && (gModel.dsppFlush[0] & kSubRc) != 0u && (gModel.dsppFlush[1] & kSubRc) != 0u);
    CHECK(gFlips == 1u);
    wake();
    CHECK(gModel.regs[kCtlFlush] == 0u && unitsOn());
}

void test_mask_back_after_two_deep_sleeps() {
    boot();
    for (uint32_t i = 0; i < 2u; ++i) {
        CHECK(deepSleep() == 1);
        wake();
        CHECK(unitsOn());
        gPanelAsleep = true;
        gModel.frames = false;
    }
    CHECK(gModel.sramLoads == 3u);
}

// Colour and mask both come back over a rebuild: each flush names the other's block too.
void test_colour_and_mask_after_rebuild() {
    boot(1u, 5000u);
    CHECK(deepSleep() == 1);
    CHECK(!colourShown() && unitsOff());
    wake();
    CHECK(colourShown() && unitsOn());
}

// The store rebuilt at once (-3). The gate is open again, so the wake does not call powerBackLocked(): the -3 branch itself
// writes the colour and the mask, and the panel's first frame shows both.
void test_rebuilt_at_once_with_colour() {
    boot(1u, 5000u);
    gSaveRc = -3;
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == -3);
    CHECK(!opd2515_dispgate::isClosed(gMdss) && shadowOn() && gColourKelvin == 5000u);
    wake();
    CHECK(colourShown() && unitsOn());
}

// The public serial/sysctl entry rejects writes until wake after a -3 rebuild.
void test_rebuilt_at_once_then_serial_colour() {
    boot(1u, 5000u);
    gSaveRc = -3;
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == -3);
    CHECK(!opd2515_dpu_set_colour(4000u));
    wake();
    CHECK(colourShown() && unitsOn() && gColourKelvin == 5000u);
    CHECK(opd2515_dpu_set_colour(4000u));
    gModel.frame();
    CHECK(colourShown() && unitsOn() && gColourKelvin == 4000u);
}

// Serial `dpu colour` switches colour on while a mask flush is written: whichever flush lands last still names PCC.
static void maskFlushNow(uint32_t bits) {
    if (!(bits & kSubPcc)) return;
    gModel.onDsppFlush = nullptr;
    stagePanelMaskFlush();
}
void test_serial_colour_during_mask_flush() {
    boot();
    wake();
    gModel.onDsppFlush = maskFlushNow;
    CHECK(colourWrite(5000u));
    gModel.onDsppFlush = nullptr;
    gModel.frame();
    CHECK(colourShown() && unitsOn());
}

// Pause the first PCC store until undo either waits for us or hands the panel back.
// The latter must never allow further stores, a successful write or a stale readback.
void test_undo_during_colour(uint32_t previous, int32_t k) {
    boot(1u, previous);
    wake();
    draining = handedBack = false;
    static std::atomic<bool> started{false};
    static unsigned late = 0;
    started = false;
    late = 0;
    std::thread stop([] {
        while (!started) std::this_thread::yield();
        opd2515_dpu_direct_undo();
    });
    onWrite = [](uint32_t off) {
        if (handedBack) ++late;
        if (off != kPccUnit[0] + 4u) return;
        started = true;
        while (!draining && !handedBack) std::this_thread::yield();
        // A fresh flip or map must already see direct scanout as stopped.
        CHECK(!__atomic_load_n(&gDir.live, __ATOMIC_ACQUIRE));
    };
    sysctl_req req{&k, sizeof(k), -1};
    const int rc = sysctlColour(nullptr, nullptr, 0, &req);
    stop.join();
    onWrite = nullptr;
    CHECK(handedBack && !gDir.live);
    CHECK(late == 0 && rc == EBUSY && opd2515_dpu_get_colour() == previous);
    gModel.frame();
    for (uint32_t unit : kPccUnit) CHECK(gModel.active[unit] == (previous ? 1u : 0u));
    CHECK(!opd2515_dpu_set_colour(4500) && irqEnabled);
}

// A previous PCC flush can latch either half mid-write. Reject the second
// request before touching either half, including when RC is not owned.
void test_pending_colour_without_mask() {
    boot(0u);
    wake();
    CHECK(opd2515_dpu_set_colour(5100));
    const auto pending = gModel.shadow;
    CHECK(!opd2515_dpu_set_colour(0));
    CHECK(gModel.shadow == pending && opd2515_dpu_get_colour() == 5100u);
    opd2515_dpu_direct_undo();
    gModel.frame();
    CHECK(colourShown());
    for (uint32_t unit : kPccUnit) {
        for (uint32_t offset : {0x10u, 0x20u, 0x30u})
            CHECK(gModel.active[unit + offset] == pending.at(unit + offset));
    }
}

void test_off_then_undo_before_frame() {
    boot(1u, 5100u);
    wake();
    CHECK(colourShown() && opd2515_dpu_set_colour(0));
    CHECK(colourShown() && !opd2515_dpu_get_colour());
    opd2515_dpu_direct_undo();
    gModel.frame();
    CHECK(!gModel.active[kPccUnit[0]] && !gModel.active[kPccUnit[1]] && unitsOff());
}

void test_colour_reset_drain() {
    boot();
    wake();
    gColourReady = false;
    CHECK(!opd2515_dpu_set_colour(5100) && irqEnabled);
    gColourReady = true;
    handedBack = false;
    {
        const opd2515_dispgate::Use stalled(gColourGate);
        directUndoReset();
        CHECK(!handedBack && !gDir.live && !opd2515_dpu_set_colour(5100));
    }
    // Timeout during restart is terminal. No new direct access or late replay.
    directUndoReset();
    CHECK(!handedBack && !gDir.live);
    boot();
    directUndoReset();
    CHECK(handedBack && !gDir.live);
}

// Existing serial contract: off, 2610..6940 K. Issue #403 reports 5100 K on the panel.
void test_colour_control() {
    boot(1u, 0u);
    auto write = [](int32_t k, size_t len = sizeof(int32_t)) {
        sysctl_req req{&k, len, -1};
        return sysctlColour(nullptr, nullptr, 0, &req);
    };
    CHECK(write(5100) == EBUSY); // asleep
    wake();
    busy = true;
    CHECK(write(5100) == EBUSY);
    busy = false;
    CHECK(write(-1) == EINVAL && write(2609) == EINVAL && write(6941) == EINVAL);
    CHECK(write(5100, 8) == EINVAL && opd2515_dpu_get_colour() == 0u);
    CHECK(!opd2515_dpu_set_colour(1000u) && !opd2515_dpu_set_colour(2609u) && !opd2515_dpu_set_colour(6941u));
    CHECK(opd2515_dpu_get_colour() == 0u);
    CHECK(write(2610) == 0 && write(5100) == EBUSY);
    gModel.frame();
    CHECK(write(5100) == 0);
    gModel.frame();
    CHECK(colourShown() && unitsOn());
    sysctl_req read{nullptr, 0, -1};
    CHECK(sysctlColour(nullptr, nullptr, 0, &read) == 0 && read.old == 5100);
    gDir.live = false;
    CHECK(write(0) == EBUSY && opd2515_dpu_get_colour() == 5100u);
    gDir.live = true;
    CHECK(write(6940) == 0 && opd2515_dpu_get_colour() == 0u);
    gModel.frame();
    CHECK(write(4500) == 0);
    gModel.frame();
    CHECK(write(0) == 0);
    gModel.frame();
    CHECK(!colourShown() && unitsOn() && opd2515_dpu_get_colour() == 0u);
}

// A colour change on a running panel keeps the mask.
void test_colour_change_keeps_mask() {
    boot(1u, 5000u);
    wake();
    CHECK(colourWrite(4000u));
    gModel.frame();
    CHECK(colourShown() && unitsOn());
}

// Direct scan-out ends while the mask is written after a rebuild: its configuration goes back, the corners stay unmasked.
static void undoMidWrite(uint32_t n) {
    if (n != 100u) return;
    gDir.live = false;               // what opd2515_dpu_direct_undo() does first, without gDsiLock
    if (gRcOwned) restorePanelMask();   // then pipesToPanel(), with display power
}
void test_direct_scanout_ends_during_write() {
    boot();
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == 0);
    gRestoreRc = 1;
    gModel.onDataWrite = undoMidWrite;
    uint32_t bank = 0;
    CHECK(powerBackLocked(&bank) == 1);
    gModel.onDataWrite = nullptr;
    wake();
    CHECK(unitsOff() && !shadowOn());
}

void test_nothing_lost_nothing_written() {
    boot();
    gRestoreRc = 0;
    uint32_t bank = 0;
    CHECK(powerBackLocked(&bank) == 0);
    CHECK(gModel.sramLoads == 1u && unitsOn());
}

void test_rebuild_failed() {
    boot();
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == 0);
    gRestoreRc = -1;
    uint32_t bank = 0;
    CHECK(powerBackLocked(&bank) < 0);
    CHECK(opd2515_dispgate::isClosed(gMdss) && gModel.sramLoads == 1u && unitsOff() && gModel.sram.empty());
}

void test_save_rebuilt_at_once() {
    boot();
    gSaveRc = -3;   // the power went part of the way, the display was built up again
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == -3);
    CHECK(!opd2515_dispgate::isClosed(gMdss));
    CHECK(maskLoaded() && gModel.sramLoads == 2u && shadowOn());
    wake();
    CHECK(unitsOn());
}

void test_save_refused_keeps_mask() {
    boot();
    gSaveRc = -2;   // nothing switched off
    CHECK(opd2515_dpu_power_save() == -2);
    CHECK(gModel.sramLoads == 1u && unitsOn());
}

void test_direct_scanout_ended() {
    boot();
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == 0);
    gDir.live = false;   // ended while the power was off: nobody asks for the mask any more
    gRestoreRc = 1;
    uint32_t bank = 0;
    CHECK(powerBackLocked(&bank) == 1);
    wake();
    CHECK(gModel.sramLoads == 1u && unitsOff());
}

// Direct scan-out ended while power was off: hardware PCC reset to bypassed on rebuild,
// so the reported kelvin must drop to 0 rather than staying stale forever.
void test_undo_during_deep_sleep_clears_colour() {
    boot(1u, 5100u);
    gSaveRc = 0;
    gSaveLosesPower = true;
    CHECK(opd2515_dpu_power_save() == 0);
    opd2515_dpu_direct_undo();
    gRestoreRc = 1;
    gRestoreLosesPower = false;
    uint32_t bank = 0;
    CHECK(powerBackLocked(&bank) == 1);
    wake();
    CHECK(!colourShown() && opd2515_dpu_get_colour() == 0u);

    // Same when power_save() rebuilt at once (-3) after undo closed direct scan-out.
    boot(1u, 5100u);
    gSaveRc = -3;
    gSaveLosesPower = true;
    opd2515_dispgate::close(gColourGate);
    CHECK(opd2515_dpu_power_save() == -3);
    wake();
    CHECK(!colourShown() && opd2515_dpu_get_colour() == 0u);

    // When power was NOT lost (rc == 0), hardware still holds the active colour.
    boot(1u, 5100u);
    opd2515_dpu_direct_undo();
    gRestoreRc = 0;
    gRestoreLosesPower = false;
    CHECK(powerBackLocked(&bank) == 0);
    CHECK(colourShown() && opd2515_dpu_get_colour() == 5100u);
}

// Concurrent directUndo() while colourRestoreAfterPower(true) is staging PCC
// after power loss must roll shadow back to bypassed (0) so pipesToPanel()
// cannot latch a stale warm colour while gColourKelvin drops to 0.
void test_undo_during_power_rebuild_colour(bool viaSave) {
    boot(1u, 5100u);
    draining = handedBack = false;
    static std::atomic<bool> started{false};
    started = false;
    if (!viaSave) {
        gSaveRc = 0;
        gSaveLosesPower = true;
        CHECK(opd2515_dpu_power_save() == 0);
        gRestoreRc = 1;
        gRestoreLosesPower = false;
    } else {
        gSaveRc = -3;
        gSaveLosesPower = true;
    }
    std::thread stop([] {
        while (!started) std::this_thread::yield();
        opd2515_dpu_direct_undo();
    });
    onWrite = [](uint32_t off) {
        if (off != kPccUnit[0] + 4u) return;
        draining = false;
        started = true;
        while (!draining && !handedBack) std::this_thread::yield();
        CHECK(!__atomic_load_n(&gDir.live, __ATOMIC_ACQUIRE));
    };
    if (!viaSave) {
        uint32_t bank = 0;
        CHECK(powerBackLocked(&bank) == 1);
    } else {
        CHECK(opd2515_dpu_power_save() == -3);
    }
    stop.join();
    onWrite = nullptr;
    wake();
    CHECK(handedBack && !gDir.live);
    CHECK(!colourShown() && opd2515_dpu_get_colour() == 0u);
}

void test_mask_off_at_boot() {
    boot(0u);
    CHECK(!gRcOwned && unitsOff());
    CHECK(deepSleep() == 1);
    wake();
    CHECK(gModel.sramLoads == 0u && unitsOff());
}

}  // namespace

int main() {
    test_boot_mask();
    test_mask_back_after_rebuild();
    test_mask_back_after_two_deep_sleeps();
    test_colour_and_mask_after_rebuild();
    test_rebuilt_at_once_with_colour();
    test_rebuilt_at_once_then_serial_colour();
    test_serial_colour_during_mask_flush();
    test_pending_colour_without_mask();
    test_colour_control();
    test_undo_during_colour(0, 5100);
    test_undo_during_colour(5100, 0);
    test_off_then_undo_before_frame();
    test_colour_reset_drain();
    test_colour_change_keeps_mask();
    test_direct_scanout_ends_during_write();
    test_nothing_lost_nothing_written();
    test_rebuild_failed();
    test_save_rebuilt_at_once();
    test_save_refused_keeps_mask();
    test_direct_scanout_ended();
    test_undo_during_deep_sleep_clears_colour();
    test_undo_during_power_rebuild_colour(false);
    test_undo_during_power_rebuild_colour(true);
    test_mask_off_at_boot();
    std::printf("panel_mask_rebuild_host_test: all passed\n");
    return 0;
}
