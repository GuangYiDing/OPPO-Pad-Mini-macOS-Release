// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of how direct scan-out of the panel ends. DPU_ROLLBACK_PIPES and DPU_ROLLBACK_UNDO are cut out of
// Opd2515DpuProbe.cpp by tests/test_dpu_rollback.py: pipesToPanel, restoreBank and bankTranslates, and opd2515_dpu_direct_undo.
//
// The model: while frames go out, the two pipes read the addresses they latched, and the frame counter counts each frame. A frame takes a
// pending flush of the pipes at its start; the panel mask's flush is taken one frame later. The display's context bank translates while
// SCTLR.M is set. Without translation a scan-out address (0x80000000 and up) is a physical address in the firmware's memory, and a read of
// it restarts the tablet; the boot loader's framebuffer is the same address either way. A translated read of an unmapped scan-out address
// sets FSR again. A fault can stop a frame part-way: the counter does not move, and the pipes read the scan-out address again when the
// frame goes on.
#include <map>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "Opd2515DispGate.h"
#include "Opd2515DisplayProto.h"
#include "Opd2515DuoBarProto.h"
#include "Opd2515Dp.h"
#include "Opd2515DpWide.h"

DPU_CONSTANTS

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

constexpr uint64_t kSplashPhys   = 0xfc800000ULL;
constexpr uint32_t kPanelStride  = 6720u;
constexpr uint32_t kCtl0FlushOff = 0x20018u;
constexpr uint32_t kFlushMask    = (1u << 0) | (1u << 1);
constexpr uint32_t kRcFlush      = 1u << 29;
constexpr uint32_t kVigRec0[2]   = {0x2d000u, 0x36000u};
constexpr uint32_t kRecAddr      = 0x4cu;
constexpr uint32_t kRecStride    = 0x5cu;
constexpr uint32_t kIntf1Frame   = 0x18f0acu;
constexpr uint32_t kFsrFault     = 0x1feu | (1u << 30) | (1u << 31);
constexpr uint32_t kBank = 0x83000u, kSctlr = kBank, kTtbr0 = kBank + 0x20u, kFsr = kBank + 0x58u;
constexpr uint32_t kSctlrOn = 0x1027u, kTables = 0x12340000u, kScanout = 0x80000000u;

struct Mmio { std::map<uint32_t, uint32_t> reg; uint32_t writes = 0u; };
static Mmio gMdssRegs, gSmmuRegs;

struct Panel {
    bool frames = true;     // false: no frame goes out (ULPS, the panel asleep, a frame stopped by a fault), nothing is read
    bool takes = true;      // false: frames go out, but the flush is not taken
    bool unmapped = false;  // the scan-out address faults
    uint32_t reads[2] = {kScanout, kScanout};
    uint32_t rcFrames = 0u, duoFrames = 0u;
    bool delayDuoFlush = false;
    bool firmwareRead = false;
    uint32_t fsrWrites = 0u, flushAtRestore = ~0u;
    void read() {
        if (!frames) return;
        const bool translated = (gSmmuRegs.reg[kSctlr] & 1u) != 0u;
        for (uint32_t a : reads) {
            if (a == static_cast<uint32_t>(kSplashPhys)) continue;
            if (!translated) firmwareRead = true;
            else if (unmapped) gSmmuRegs.reg[kFsr] |= 2u;
        }
    }
    void frame() {
        if (!frames) return;
        ++gMdssRegs.reg[kIntf1Frame];
        uint32_t &flush = gMdssRegs.reg[kCtl0FlushOff];
        if (takes && (flush & kFlushMask)) {
            for (uint32_t p = 0; p < 2u; ++p) reads[p] = gMdssRegs.reg[kVigRec0[p] + kRecAddr];
            flush &= ~kFlushMask;
            if (!delayDuoFlush) flush &= ~kDuoFlushAll;
        }
        if (takes && delayDuoFlush && (flush & kDuoFlushAll) && ++duoFrames == 2u) flush &= ~kDuoFlushAll;
        if (takes && (flush & kRcFlush) && ++rcFrames == 2u) flush &= ~kRcFlush;
        read();
    }
};
static Panel gPanel;
static opd2515_dispgate::Gate gMdss = {};
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
static bool locked = false, *gCb3Lock = &locked;
static bool showingAod = false, *gDsiLock = &showingAod;
static void IOLockLock(bool *lock) { CHECK(!*lock); if (lock == gDsiLock) CHECK(opd2515_dispgate::isEmpty(gMdss)); *lock = true; }
static bool IOLockTryLock(bool *lock) { if (*lock) return false; *lock = true; return true; }
static void IOLockUnlock(bool *lock) { CHECK(*lock); *lock = false; }
static uint32_t mmioRd32(Mmio *m, uint32_t off) { return m->reg[off]; }
static void mmioWr32(Mmio *m, uint32_t off, uint32_t v) {
    ++m->writes;
    if (m == &gSmmuRegs && off == kFsr) {
        ++gPanel.fsrWrites;
        m->reg[off] &= ~v;   // write one to clear
    } else if (m == &gMdssRegs && off == kCtl0FlushOff) {
        m->reg[off] |= v;    // CTL_FLUSH latches written 1-bits until hardware clears them
    } else {
        m->reg[off] = v;
    }
    if (m == &gSmmuRegs && off == kSctlr && (v & 1u) == 0u) gPanel.flushAtRestore = gMdssRegs.reg[kCtl0FlushOff];
    gPanel.read();           // the pipes read all along
}
constexpr uint32_t kDpoIntf0Off = 0x18e000u;
static void IODelay(unsigned) {
    if (gPanel.frames) ++gMdssRegs.reg[kDpoIntf0Off + 0xacu];
    gPanel.frame();
}

static struct {
    Mmio *mdss, *smmu;
    uint32_t cbOff;
    bool va64, live;
    uint32_t found[7];   // TCR2, TTBR0_L, TTBR0_H, TCR, MAIR0, MAIR1, SCTLR
    uint32_t bank = 3u;
    uint32_t duoBarPx = 0, lastIova = 0, lastStride = 0, flipCount = 0, faultCount = 0;
    bool duoGeomApplied = false;
    uint32_t origOutXy[2] = {};
} gDir;
static opd2515_disp::FaultRun gFaultRun = {};
constexpr uint64_t NSEC_PER_MSEC = 1000000ULL;
static uint64_t gNowMs = 5000ULL;
static uint64_t mach_absolute_time(void) { return gNowMs; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * NSEC_PER_MSEC; }
constexpr uint32_t kSlotL3Count = 1u, kDpoDirL3Count = 1u, kDpoL3Count = 1u;
static uint64_t gDuoL3Page[512] = {};
static uint64_t *ptPage(uint32_t) { return gDuoL3Page; }
static uint64_t pteLeafRo(uint64_t pa) { return pa | 1ULL; }
static void cleanDcacheRange(const void *, size_t) {}
static volatile uint32_t native_ufs_dpu_state = 0u;
static bool gPanelAsleep = false;
static volatile uint32_t gUlpsActive = 0u;
static bool gRcOwned = false;
static opd2515_disp::DpuVblankState gVblank;
using boolean_t = bool;
constexpr bool FALSE = false;
static bool interrupts, spinHeld, *gVblankSpinLock = &spinHeld, masked;
static unsigned tries, pauses, maxPauseLimit = 1000u;
static bool ml_set_interrupts_enabled(bool enabled) {
    const bool old = interrupts;
    interrupts = enabled;
    return old;
}
static bool IOSimpleLockTryLock(bool *spin) {
    CHECK(!interrupts && ++tries <= 1u);
    return IOLockTryLock(spin);
}
static void IOSimpleLockUnlock(bool *spin) { CHECK(!interrupts); IOLockUnlock(spin); }
static void attachVblank(unsigned pauseLimit = 1000u) {
    interrupts = true;
    spinHeld = masked = false;
    tries = pauses = 0;
    maxPauseLimit = pauseLimit;
    gVblank.attached = 1;
    gVblank.io.lockIrqSave = [](void *) -> uintptr_t {
        CHECK(!spinHeld);   // a blocking lock here would never return
        const bool prev = ml_set_interrupts_enabled(false);
        spinHeld = true;
        return prev;
    };
    gVblank.io.unlockIrqRestore = [](void *, uintptr_t flags) {
        IOSimpleLockUnlock(gVblankSpinLock);
        ml_set_interrupts_enabled(flags);
    };
    gVblank.io.rdMdss = [](void *, uint32_t) { return 0u; };
    gVblank.io.wrMdss = [](void *, uint32_t, uint32_t) { CHECK(spinHeld && !interrupts); };
    gVblank.io.maskGic = [](void *, bool disable) { masked = disable; };
    gVblank.io.pause = [](void *) { CHECK(!spinHeld && ++pauses <= maxPauseLimit); };
}
static bool dpLocked = false, flipLockedByDP = false, gStopRequested = false;
static uint8_t gUndoState = static_cast<uint8_t>(opd2515_disp::DirectUndoState::Idle);
static bool latchBars, barsFreed, dpStreamOn = false, dpStreamStopped = false;
static bool dpoSurfacesPinned = false, dpoSurfacesReleased = false;
static uint32_t unmapped, unmappedHalves, dpJournalUndone;
static uint32_t dpoOrderCount = 0u;
static char dpoOrder[16] = {}; // 'R'=revoke(0), 'S'=stream(false), 'I'=intf0Off, 'P'=clearPte, 'F'=release(-1)
static void dpoRecord(char tag) {
    if (dpoOrderCount < sizeof(dpoOrder) - 1u) dpoOrder[dpoOrderCount++] = tag;
}
constexpr uint32_t kDpoCtl1Off = opd2515_dpwide::kCtlOff, kDpoDirSlots = 4;
static struct {
    bool inited = true;
    bool *lock = &dpLocked, *flipLock = &flipLockedByDP;
    uint32_t killed = 0, hwOn = 0, activeHalf = 1, mixers = 1;
    bool plugged = false;
    Opd2515DpLink curLink = {};
    uint64_t page = 0;
    uint64_t *pages = &page;
    void *dispCtx = nullptr;
    void (*dispPlug)(void *, int) = nullptr;
} gDpo;
extern "C" void opd2515_dp_stream(bool on) {
    CHECK(dpLocked && !flipLockedByDP);
    if (!on) {
        dpStreamOn = false;
        dpStreamStopped = true;
        dpoRecord('S');
    } else {
        dpStreamOn = true;
    }
}
static void dpoUndoJournal(bool quiet) {
    (void)quiet;
    CHECK(dpLocked && gDpo.hwOn == 0u);
    if (gMdssRegs.reg[kDpoIntf0Off] == 0u) dpoRecord('I');
    ++dpJournalUndone;
}
static void dpoFreeTestBuf() { CHECK(gDpo.hwOn == 0u); barsFreed = true; }
static void IOSleep(unsigned) {
    if (latchBars) gMdssRegs.reg[kDpoCtl1Off + 0x018u] = 0;
}
struct DpoIo { void raw(uint32_t off, uint32_t v) { mmioWr32(gDir.mdss, off, v); } };
static uint32_t dpoMapHalf(uint32_t half, const uint64_t *pages, uint32_t count) {
    CHECK(!flipLockedByDP);
    if (!pages || count == 0u) {
        CHECK(gDpo.hwOn == 0u && !dpStreamOn);
        ++unmappedHalves;
        if (unmapped == kDpoDirSlots && unmappedHalves == 2u) dpoRecord('P');
        return 0u;
    }
    return 0x90000000u + half * 0x01000000u;
}
static void sm8845_usbcon_printf(const char *, ...) {}
uint32_t opd2515_dpout_map_slot(uint32_t, const uint64_t *, uint32_t) {
    CHECK(!flipLockedByDP);
    CHECK(gDpo.hwOn == 0u || (gDpo.activeHalf == 0 && gMdssRegs.reg[kDpoCtl1Off + 0x018u] == 0));
    ++unmapped;
    return 0;
}
static void dpoPlugModel(void *, int mode) {
    CHECK(dpLocked && !flipLockedByDP);
    if (mode == 0) {
        dpoRecord('R');
    } else if (mode < 0) {
        // Release of pinned IOSurface pages MUST happen only after stream stop + PTE clear.
        CHECK(gDpo.hwOn == 0u && !dpStreamOn && dpStreamStopped);
        CHECK(unmapped >= kDpoDirSlots && unmappedHalves >= 2u);
        dpoSurfacesPinned = false;
        dpoSurfacesReleased = true;
        dpoRecord('F');
    }
}
static void resetDpoModel(bool activeDesktop) {
    gDpo.killed = 0u;
    gDpo.hwOn = activeDesktop ? 1u : 0u;
    gDpo.activeHalf = 1u;
    gDpo.mixers = 1u;
    gDpo.plugged = activeDesktop;
    gDpo.dispCtx = nullptr;
    gDpo.dispPlug = activeDesktop ? dpoPlugModel : nullptr;
    dpStreamOn = activeDesktop;
    dpStreamStopped = false;
    dpoSurfacesPinned = activeDesktop;
    dpoSurfacesReleased = false;
    unmapped = 0u;
    unmappedHalves = 0u;
    dpJournalUndone = 0u;
    dpoOrderCount = 0u;
    dpoOrder[0] = '\0';
    if (activeDesktop) {
        gMdssRegs.reg[kDpoIntf0Off] = 1u;
        gMdssRegs.reg[kDpoIntf0Off + 0xacu] = 50u;
    }
}
DPO_SWITCH
DPO_STOP
static void arefEnd() {}
static void restorePanelMask() { gRcOwned = false; }
static void cbTlbAll() {}

static volatile uint32_t gFlipHold = 0u;
static void arefSet(bool) {}
static bool opd2515_dpu_duo_active(void);
bool pipesToPanel(bool);
void restoreBank();
bool bankTranslates();
bool opd2515_dpu_direct_undo(void);
bool opd2515_dpu_direct_undo_pending(void);
DPU_OVERLAY
DPU_ROLLBACK_PIPES
DPU_ROLLBACK_UNDO

// Direct scan-out runs: the pipes read a scan-out address through the bank.
static void start(uint32_t fsr) {
    gMdssRegs = {};
    gSmmuRegs = {};
    gPanel = {};
    gStopRequested = false;
    gUndoState = static_cast<uint8_t>(opd2515_disp::DirectUndoState::Idle);
    gFaultRun = {};
    gVblank = {};
    tries = pauses = 0;
    gRollbackPending = false;
    resetDpoModel(false);
    gDuo = {};
    gFlipHold = 0;
    gRcOwned = false;
    gPanelAsleep = false;
    gUlpsActive = 0u;
    gDir = {&gMdssRegs, &gSmmuRegs, kBank, true, true, {0u, 0u, 0u, 0u, 0u, 0u, 0u}};
    gSmmuRegs.reg[kSctlr] = kSctlrOn;
    gSmmuRegs.reg[kTtbr0] = kTables;
    gSmmuRegs.reg[kFsr] = fsr;
    gMdssRegs.reg[kIntf1Frame] = 1000u;
    for (uint32_t lm : {0x104000u, 0x10c000u}) {
        gMdssRegs.reg[lm + 0x44u] = 0xc0c0u;
        gMdssRegs.reg[lm + 0x74u] = 0xc0c0u;
    }
    for (uint32_t p = 0; p < 2u; ++p) gMdssRegs.reg[kVigRec0[p] + kRecAddr] = kScanout;
    native_ufs_dpu_state = 1u;
    gMdssRegs.writes = gSmmuRegs.writes = 0u;
}

static void checkOverlayHandoff() {
    // No single stage free on both halves, or one of the requested DMA pipes already fetching.
    for (unsigned conflict = 0; conflict < 7; ++conflict) {
        start(0u);
        gDir.duoBarPx = 120;
        gDuo.mapped = true;
        auto &regs = gMdssRegs.reg;
        if (conflict < 3) {
            regs[0x104044] = 0x1110;
            regs[conflict == 0 ? 0x104074 : 0x10c074] = 0x1312;
            if (conflict == 2) regs[0x10c044] = regs[0x104074] = 0x1110;
        } else {
            regs[conflict < 5 ? 0x200fc : 0x2012c] = conflict % 2 ? 4u : 8u;
        }
        const auto before = regs;
        CHECK(!opd2515_dpu_duo_present(0, true));
        CHECK(!locked && !gDuo.hwActive && !gDuo.savedOrig && !gDuo.wantEnabled);
        CHECK(!gMdssRegs.writes && !gSmmuRegs.writes);
        for (auto [off, value] : before) CHECK(regs.at(off) == value);
        regs[0x200fc] = regs[0x2012c] = 0x30000;
        regs[0x104074] = regs[0x10c074] = 0xc0c0;
        CHECK(opd2515_dpu_duo_present(0, true));
        CHECK(gDuo.lmStageOff == (conflict < 3 ? 0x70u : 0x40u));
        CHECK(regs[0x200fc] == 0x3000c && regs[0x2012c] == 0x3000c);
    }

    start(0u);
    gDir.duoBarPx = 120;
    gDuo.mapped = true;
    auto &regs = gMdssRegs.reg;
    for (uint32_t pipe : {0xaa000u, 0xb3000u}) {
        for (unsigned off = 0; off <= 0x1078; off += 4) regs[pipe + off] = pipe + off;
    }
    const auto original = regs;
    CHECK(opd2515_dpu_duo_present(0, true));
    CHECK(opd2515_dpu_duo_present(1, true));
    flipsBack();  // the active bits belong to us during replay
    CHECK(gDuo.hwActive && regs[0xab04c] == 0x96100000 && regs[0xb404c] == 0x96100000);
    CHECK(opd2515_dpu_duo_present(1, false));
    for (auto [off, value] : original) CHECK(regs.at(off) == value);
    regs[0x2012c] = 4;
    const auto writes = gMdssRegs.writes;
    CHECK(!opd2515_dpu_duo_present(0, true) && gMdssRegs.writes == writes);
    regs[0x2012c] = 0;
    regs[0xab04c] = 123;
    CHECK(opd2515_dpu_duo_present(0, true));
    opd2515_dpu_direct_undo();
    CHECK(regs[0xab04c] == 123 && !bankTranslates());
}

static void checkResetBarrier() {
    start(0u);
    attachVblank();
    spinHeld = true;
    undoScanoutForReset();
    CHECK(gStopRequested && spinHeld && interrupts && tries == 1 && !masked);
    CHECK(!gMdssRegs.writes && !gSmmuRegs.writes && gDir.live && bankTranslates());

    start(0u);
    attachVblank();
    gVblank.inFlightIsr = 1;
    undoScanoutForReset();
    CHECK(masked && gVblank.suspended && !spinHeld && interrupts && pauses > 0);
    CHECK(gDir.live && bankTranslates() && !gSmmuRegs.writes);
    gVblank.inFlightIsr = 0;
    tries = 0;
    interrupts = false;
    undoScanoutForReset();
    CHECK(!spinHeld && !interrupts && !gDir.live && !bankTranslates());

    start(0u);
    attachVblank();
    opd2515_dpu_direct_undo();
    CHECK(masked && !spinHeld && interrupts && !tries && !bankTranslates());

    // Normal rollback VBlank timeout (triggered by display fault run inside opd2515_dpu_flip):
    // must close all new submissions (panel + Duo), preserve CB3 translation, keep caller
    // from prematurely switching directOn=false (CPU copy), and finish hardware handoff once
    // the VBlank callback exits and retry runs.
    start(0u);
    attachVblank(opd2515_disp::kVblankDrainMaxSpins * 4u);
    gDir.duoBarPx = 120u;
    gDuo.mapped = true;
    gFaultRun.over = true;
    gVblank.inFlightIsr = 1u;
    bool directOn = true;
    auto callerFlip = [&](uint32_t iova) {
        const bool accepted = opd2515_dpu_flip(iova, kPanelStride);
        if (opd2515_disp::directFlipFallsBackToCpu(accepted, opd2515_dpu_direct_undo_pending())) {
            directOn = false;
        }
        return accepted;
    };
    CHECK(!callerFlip(kScanout + 0x1000u));
    CHECK(gStopRequested && masked && gVblank.suspended && !spinHeld && interrupts);
    CHECK(gUndoState == static_cast<uint8_t>(opd2515_disp::DirectUndoState::Pending));
    CHECK(opd2515_dpu_direct_undo_pending());
    CHECK(directOn && gDir.live && bankTranslates());
    // Must reject new panel flips and Duo submissions/mappings while handoff is pending.
    const uint32_t writesWhilePending = gMdssRegs.writes;
    uint64_t duoPages[512] = {};
    CHECK(!callerFlip(kScanout + 0x2000u));
    CHECK(directOn && gMdssRegs.writes == writesWhilePending);
    CHECK(!opd2515_dpu_duo_buffer_ready());
    CHECK(!opd2515_dpu_duo_present(0u, true));
    CHECK(!opd2515_dpu_duo_map_buffer(duoPages, 512u));
    CHECK(gDir.live && bankTranslates() && opd2515_dpu_direct_undo_pending());
    // VBlank callback exits -> next flip retries and completes the handoff to boot framebuffer.
    gVblank.inFlightIsr = 0u;
    CHECK(!callerFlip(kScanout + 0x3000u));
    CHECK(!directOn && !opd2515_dpu_direct_undo_pending());
    CHECK(gUndoState == static_cast<uint8_t>(opd2515_disp::DirectUndoState::Complete));
    CHECK(!gDir.live && !bankTranslates());
    CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);
}

int main() {
    checkResetBarrier();
    checkOverlayHandoff();
    start(0u);
    gDir.duoBarPx = 120;
    gDuo.mapped = true;
    CHECK(!opd2515_dpu_duo_present(2u, true));
    CHECK(opd2515_dpu_duo_present(0u, true) && gDuo.hwActive && !locked);
    CHECK(gMdssRegs.reg[kDuoPipeOff[0] + 0x104cu] == kDuoIova);
    CHECK(!opd2515_dpu_duo_buffer_ready());
    gMdssRegs.reg[kCtl0FlushOff] = 0;
    CHECK(opd2515_dpu_duo_buffer_ready());
    gSmmuRegs.reg[kBank + 0x60u] = kDuoIova;
    gSmmuRegs.reg[kFsr] = 2u;
    flipsBack();
    CHECK(!gDuo.hwActive && gDuo.faults == 1 && gPanel.fsrWrites == 1);
    CHECK(gMdssRegs.reg[kDuoCtl0Off + 0xfcu] == 0u);
    CHECK(opd2515_dpu_duo_present(0u, true) && gDuo.faults == 1);
    const uint32_t writes = gMdssRegs.writes;
    opd2515_dispgate::close(gMdss);
    CHECK(opd2515_dpu_duo_present(0u, false) && gDuo.restorePending);
    CHECK(gMdssRegs.writes == writes && !gDuo.hwActive && !gDuo.wantEnabled);
    opd2515_dispgate::open(gMdss);
    flipsBack();
    CHECK(!gDuo.restorePending && !gDuo.hwActive && !locked);
    CHECK(gMdssRegs.reg[kDuoCtl0Off + 0xfcu] == 0u);
    gFlipHold = 1u;
    CHECK(opd2515_dpu_duo_present(1u, true) && !gDuo.hwActive);
    gDir.lastIova = kScanout;
    flipsBack();
    CHECK(gDuo.hwActive && gDir.duoGeomApplied);
    CHECK(gMdssRegs.reg[kDuoPipeOff[1] + 0x104cu] == kDuoIova + 0x100000u);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecSize] == (2400u << 16 | 840u));
    opd2515_dpu_direct_undo();
    CHECK(!opd2515_dpu_duo_present(0u, true));
    CHECK(!locked && !gDuo.wantEnabled && !gDuo.hwActive && !gDir.duoGeomApplied);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecSize] == (2520u << 16 | 840u));
    CHECK(!bankTranslates() && !gPanel.firmwareRead);
    start(0u);
    gDpo.curLink.modes[0].hdisplay = 1920;
    gDpo.curLink.modes[0].vdisplay = 1080;
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        start(0u);
        gDpo.curLink.modes[0].hdisplay = 1920;
        gDpo.curLink.modes[0].vdisplay = 1080;
        resetDpoModel(true);
        dpLocked = true;
        gStopRequested = scenario == 1;
        latchBars = scenario != 2;
        barsFreed = false;
        dpoSwitchToBarsLocked(scenario == 3 ? 0 : 1);
        CHECK((gDpo.hwOn != 0u) == (scenario == 0) && barsFreed == (gDpo.hwOn == 0u));
        CHECK(gDpo.hwOn != 0u || (!dpStreamOn && dpStreamStopped && unmapped == kDpoDirSlots && unmappedHalves == 2u));
        CHECK(gDpo.hwOn == 0u || (unmapped == kDpoDirSlots && gDpo.activeHalf == 0));
        dpLocked = false;
        resetDpoModel(false);
    }
    start(0u);
    showingAod = true;
    undoScanoutForReset();
    CHECK(showingAod && bankTranslates() && !gPanel.firmwareRead);
    showingAod = false;
    opd2515_dpu_direct_undo();
    CHECK(!bankTranslates() && !showingAod && !locked);

    start(0u);
    gDir.duoBarPx = 120;
    gDir.lastIova = kScanout;
    gDuo.mapped = true;
    flipsBack();
    CHECK(opd2515_dpu_duo_present(0u, true));
    opd2515_dispgate::close(gMdss);
    opd2515_dpu_direct_undo();
    CHECK(!gDuo.hwActive && gDuo.restorePending && !gDir.live && bankTranslates());
    opd2515_dispgate::open(gMdss);
    gPanel.frames = false;
    flipsBack();
    CHECK(gRollbackPending && bankTranslates());
    gPanel.frames = true;
    gPanel.delayDuoFlush = true;
    retryPanelRollback();
    CHECK(!gRollbackPending && !bankTranslates());
    CHECK(!gDuo.restorePending && !gDir.duoGeomApplied && !gDuo.hwActive);
    CHECK(gPanel.duoFrames == 2u && gPanel.flushAtRestore == 0u);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecAddr] == kSplashPhys && !gPanel.firmwareRead);

    start(0u);
    dpLocked = true;
    undoScanoutForReset();
    CHECK(gStopRequested && gDpo.killed && bankTranslates() && dpLocked);
    dpLocked = false;
    start(0u);
    resetDpoModel(true);
    locked = true;
    undoScanoutForReset();
    // Emergency reset must stay non-blocking: skips dp_stream/PTE/dispPlug, stops INTF_0 and clears hwOn.
    CHECK(gDpo.hwOn == 0u && !dpStreamStopped && unmapped == 0u && unmappedHalves == 0u && !dpoSurfacesReleased);
    CHECK(locked && bankTranslates() && !gPanel.firmwareRead);
    locked = false;

    // Normal rollback while external DP direct scan-out is live:
    // Must execute in strict order: revoke(0) -> opd2515_dp_stream(false) -> INTF_0 off -> clear PTEs -> release(-1)
    // without re-entering flipLock, and leave dpoWatchThread teardown idempotent.
    start(0u);
    resetDpoModel(true);
    CHECK(opd2515_dpu_direct_undo());
    CHECK(!dpLocked && !flipLockedByDP && !locked && !gDir.live && !bankTranslates());
    CHECK(gDpo.killed == 1u && gDpo.hwOn == 0u && !gDpo.plugged);
    CHECK(!dpStreamOn && dpStreamStopped && dpJournalUndone == 1u);
    CHECK(unmapped == kDpoDirSlots && unmappedHalves == 2u && dpoSurfacesReleased && !dpoSurfacesPinned);
    CHECK(dpoOrderCount == 5u && dpoOrder[0] == 'R' && dpoOrder[1] == 'S' &&
          dpoOrder[2] == 'I' && dpoOrder[3] == 'P' && dpoOrder[4] == 'F');
    // Subsequent background worker kill path must be completely idempotent (no duplicate release).
    dpLocked = true;
    dpoTeardownLocked();
    dpLocked = false;
    CHECK(dpoOrderCount == 5u);
    // The pipes take the boot loader's framebuffer with the next frame, and the bank is put back as the boot loader left it.
    start(0u);
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead);
    CHECK(gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);
    CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !bankTranslates());
    CHECK(!gDir.live && native_ufs_dpu_state == 0u);

    // The panel mask's flush is taken a frame after that of the pipes, and is waited for as well.
    start(0u);
    gRcOwned = true;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead && !gRcOwned && gSmmuRegs.reg[kSctlr] == 0u && gPanel.flushAtRestore == 0u);

    // After an SMMU fault, frames go on but the flush is not taken within the wait: the pipes still read the scan-out address, so the
    // translation stays on and only the fault status is cleared. The address is still unmapped, so the next read sets it again.
    start(2u);
    gPanel.takes = false;
    gPanel.unmapped = true;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead);
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables && bankTranslates());
    CHECK(gPanel.fsrWrites == 1u && gSmmuRegs.reg[kFsr] == 2u);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecAddr] == kSplashPhys && gMdssRegs.reg[kVigRec0[1] + kRecAddr] == kSplashPhys);
    gPanel.takes = true;   // a later frame takes the flush: the pipes go over to the framebuffer, still translated
    gPanel.frame();
    CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys);

    // A fault stops the frame part-way and the counter does not move during the wait, the panel awake: the pipes are not done with the
    // scan-out address, so the translation stays on. When the frame goes on it reads that address translated.
    start(2u);
    gPanel.frames = false;
    gPanel.unmapped = true;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables && bankTranslates());
    CHECK(gPanel.fsrWrites == 1u);
    gPanel.frames = true;
    gPanel.read();
    CHECK(!gPanel.firmwareRead && gSmmuRegs.reg[kFsr] == 2u);

    // A fault with the panel asleep as well: the fault decides, the translation stays on.
    start(2u);
    gPanel.frames = false;
    gPanelAsleep = true;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && bankTranslates());

    // No fault, the panel awake, and the counter does not move: nothing says that no frame is under way, so the translation stays on.
    start(0u);
    gPanel.frames = false;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && bankTranslates());
    gPanel.frames = true;
    gPanel.read();
    CHECK(!gPanel.firmwareRead);

    // No fault, the panel asleep while the display has power (a restart with the screen off) or its lanes in ULPS, and no frame goes out
    // during the wait: nothing reads the scan-out address, so the bank is put back. The next frame takes the framebuffer at its start.
    for (int ulps = 0; ulps < 2; ++ulps) {
        start(0u);
        gPanel.frames = false;
        if (ulps) gUlpsActive = 0x1fu; else gPanelAsleep = true;
        opd2515_dpu_direct_undo();
        CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !bankTranslates());
        gPanel.frames = true;
        gPanel.frame();
        CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);
    }

    // The panel asleep, but frames go on and the flush is not taken: the counter moves, the translation stays on.
    start(0u);
    gPanelAsleep = true;
    gPanel.takes = false;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead && gSmmuRegs.reg[kSctlr] == kSctlrOn);

    // The display has no power (a restart while it sleeps): no register is touched.
    start(0u);
    opd2515_dispgate::close(gMdss);
    opd2515_dpu_direct_undo();
    opd2515_dispgate::open(gMdss);
    CHECK(gMdssRegs.writes == 0u && gSmmuRegs.writes == 0u && !gDir.live);

    printf("dpu_rollback_host_test: ALL PASS\n");
    return 0;
}
