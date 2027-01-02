#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A fault of the display's translation costs one picture. The flips of both displays are cut out of Opd2515DpuProbe.cpp and run on a model of the context
bank after Arm IHI 0062: a fault sets FSR and FAR, a second one only FSR.MULTI; ones written to FSR clear it, and FAR means nothing after that; while a fault
stands there and SCTLR.HUPCF is 0, every further access is ended. The panel fetches its picture anew with each refresh, whether macOS draws or not.
Whether the tablet's SMMU honours HUPCF is not shown here: 3.7.3 leaves that to its maker."""

from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"
CASES = ("duo", "still", "next", "two", "between", "external", "both", "rare", "limits", "run", "external_run", "stays", "stays_in_one_slot", "reported",
         "last_reported", "sleep")

MODEL = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "Opd2515DispGate.h"
#include "Opd2515DisplayProto.h"

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
#define NSEC_PER_MSEC 1000000ull
static uint64_t gNow = 5000u;   // milliseconds
static uint64_t mach_absolute_time() { return gNow; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * NSEC_PER_MSEC; }

CONSTANTS
constexpr uint32_t kPanelStride = 6720u, kFlushMask = 3u, kCtl0FlushOff = 0x20018u, kRecAddr = 0x4cu, kRecStride = 0x5cu, kVigRec0[2] = {0x2d000u, 0x36000u};

constexpr uint32_t kFaults = 0xc00001feu;                   // FSR's faults, from bit 1 (TF) to 31 (MULTI)
struct Bank {
    uint32_t sctlr = kSctlrOn, fsr = 0x400u, faults = 0u;   // 0x400: the table format, as the tablet reads it
    uint32_t words[16] = {};                                // TCR2 to MAIR1
    uint64_t far = 0u, missing = 0u;                        // missing: the one page without a mapping
    bool fetch(uint64_t at) {
        CHECK(sctlr & 1u);                                  // never past the translation
        CHECK((sctlr & (1u << 7)) == 0u);                   // CFCFG: the display would wait for a RESUME that nobody writes
        const bool stands = (fsr & kFaults) != 0u;
        if (stands && (sctlr & (1u << 8)) == 0u) return false;
        if (missing == 0u || (at & ~0xfffull) != missing) return true;
        if (stands) fsr |= 1u << 31;
        else { fsr |= 1u << 1; far = at; }
        ++faults;
        return false;
    }
};
static Bank gBank;
static uint64_t gBetween;   // a fault that comes after the status was read and before it is cleared
static uint32_t gStaged[2], gShown[2];
constexpr uint32_t kCb = 0x83000u;
static volatile uint8_t gMdssMemory[1], gSmmuMemory[1];
static uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    CHECK(base == gSmmuMemory);
    switch (off - kCb) {
        case 0x00u: return gBank.sctlr & ~(1u << 12);       // ASIDPNE does not read back on the tablet
        case 0x10u: case 0x20u: case 0x24u: case 0x30u: case 0x38u: case 0x3cu: return gBank.words[(off - kCb) / 4u];
        case 0x58u: return gBank.fsr;
        case 0x60u: return static_cast<uint32_t>(gBank.far);
        case 0x64u: return static_cast<uint32_t>(gBank.far >> 32);
    }
    CHECK(!"another register of the bank");
    return 0u;
}
static void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    if (base == gSmmuMemory) {
        const uint32_t reg = off - kCb;
        if (reg == 0x58u) {
            if (gBetween) { gBank.missing = gBetween & ~0xfffull; (void)gBank.fetch(gBetween); gBank.missing = gBetween = 0u; }
            gBank.fsr &= ~(v & kFaults);
            gBank.far = 0xbadbadbad000ull;
        } else if (reg == 0u) gBank.sctlr = v;
        else { CHECK(reg >= 0x10u && reg <= 0x3cu); gBank.words[reg / 4u] = v; }
        return;
    }
    for (uint32_t p = 0u; p < 2u; ++p) if (off == kVigRec0[p] + kRecAddr) gStaged[p] = v;
    if (off == kCtl0FlushOff) { gShown[0] = gStaged[0]; gShown[1] = gStaged[1]; }
}

struct IOLock { bool held; };
static IOLock gLockMemory, gFlipLockMemory;
[[maybe_unused]] static IOLock *gCb3Lock = &gLockMemory;
static void (*gOther)();   // the other display's flip, while this one waits for the lock
static void IOLockLock(IOLock *l) {
    CHECK(!l->held);
    if (l == &gLockMemory && gOther) { void (*const other)() = gOther; gOther = nullptr; other(); }
    l->held = true;
}
static void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = false; }

STATE
struct Direct { volatile uint8_t *mdss, *smmu; bool live; uint32_t flipCount, lastIova, lastStride, cbOff, bank, faultCount; bool va64; uint64_t tablesPa; uint32_t duoBarPx = 0, origOutXy[2] = {}; bool duoGeomApplied = false; };
static Direct gDir = {gMdssMemory, gSmmuMemory, true, 0u, 0u, 0u, kCb, 3u, 0u, true, 0x8a5c00000ull};
static volatile uint32_t gFlipHold;
static opd2515_dispgate::Gate gMdss;
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
struct External { bool inited; IOLock *flipLock; volatile uint32_t hwOn; uint32_t directFlips, directFaults; };
static External gDpo = {true, &gFlipLockMemory, 1u, 0u, 0u};
static uint32_t gUndone, gLines;
static volatile uint32_t gStopRequested = 0u;
static volatile uint32_t gUndoState = static_cast<uint32_t>(opd2515_disp::DirectUndoState::Idle);
static char gLog[1u << 20];   // all that was printed
static void arefSet(bool) {}
[[maybe_unused]] static void noteFlip() {}   // a driver that counts the pictures for the refresh rate calls it here
static bool bankTranslates() { return (gBank.sctlr & 1u) != 0u; }
template <class... Args> static void sm8845_usbcon_printf(const char *format, Args... args) {
    ++gLines;
    const size_t at = std::strlen(gLog);
    std::snprintf(gLog + at, sizeof(gLog) - at, format, args...);
}
static bool opd2515_dpu_direct_undo(void) { CHECK(!gLockMemory.held); CHECK(opd2515_dispgate::isEmpty(gMdss)); ++gUndone; gDir.live = false; gUndoState = static_cast<uint32_t>(opd2515_disp::DirectUndoState::Complete); return true; }   // for the rest of the boot

static void cbTlbAll(bool = false) {}

constexpr uint32_t kPanelWidth = 1680, kPanelHeight = 2520, kRecSize = 0, kRecXy = 4, kRecOutSize = 8, kRecOutXy = 12;
struct { bool wantEnabled, mapped, hwActive, restorePending; uint32_t curBufIdx, faults, hideGen; } gDuo = {};
static bool gRollbackPending = false;
static void arefEnd() {}
static bool pipesToPanel(bool) { return true; }
static void restoreBank() {}
#include "Opd2515DuoBarProto.h"
constexpr uint32_t kDuoIova = 0x96000000u;
static void duoDisableOverlayLocked() { gDuo.hwActive = gDuo.restorePending = false; }
static bool duoApplyOverlayLocked(uint32_t) { gDuo.hwActive = true; return true; }
FLIP
EXTERNAL
BANK_BACK

// One refresh of the panel: is every page of its picture fetched? 1680 x 2520 pixels of four bytes.
static bool refresh() {
    bool whole = true;
    for (uint32_t at = 0u; at < kPanelStride * 2520u; at += 4096u) whole &= gBank.fetch(gShown[0] + at);
    return whole;
}
static bool panel(uint32_t slot) { return opd2515_dpu_flip(0x80000000u + slot * 0x2000000u, kPanelStride); }
static bool external() { return opd2515_dpout_flip(0x88000000u, 10240u, 0u, 0u, 2560u, 1440u, 0u, 0u, 2560u, 1440u); }
// Clean flips between two accidents: macOS goes on drawing.
static void clean(uint32_t flips) { for (uint32_t i = 0u; i < flips; ++i) CHECK(panel(i % 4u) && refresh()); }
static void oneFault(uint64_t at) { gBank.missing = at & ~0xfffull; (void)gBank.fetch(at); gBank.missing = 0u; }

int main(int, char **argv) {
    const char *const name = argv[1];
    CHECK(panel(1u) && refresh());
    if (!std::strcmp(name, "duo")) {
        gDuo.wantEnabled = gDuo.hwActive = true;
        for (uint32_t i = 0u; i < 16u; ++i) {
            oneFault(0x96001000u);
            CHECK((i & 1u) ? panel(1u) : external());
            CHECK(gDir.live && gBank.fsr == 0x400u && !gDuo.hwActive && !gDuo.wantEnabled);
        }
        CHECK(gDuo.faults == 16u && !gDir.faultCount && !gDpo.directFaults);
        oneFault(0x196001000ull);
        CHECK(panel(1u) && gDir.faultCount == 1u && gDuo.faults == 16u);
    } else if (!std::strcmp(name, "still")) {              // macOS draws nothing for a second: nobody flips, so nobody looks at the fault
        oneFault(0x82001000u);
        for (uint32_t i = 0u; i < 120u; ++i) CHECK(refresh());
    } else if (!std::strcmp(name, "next")) {
        oneFault(0x82001040u);
        CHECK(panel(2u) && gShown[0] == 0x84000000u && gShown[1] == 0x84000000u && refresh());
        CHECK(gDir.live && gUndone == 0u && gDir.faultCount == 1u && gBank.fsr == 0x400u);
        CHECK(panel(3u) && gDir.faultCount == 1u);
    } else if (!std::strcmp(name, "two")) {         // two faults before anybody looks: the second one only sets MULTI, both have to go
        oneFault(0x82001000u);
        oneFault(0x82005000u);
        CHECK(gBank.fsr == 0x80000402u && panel(2u) && gBank.fsr == 0x400u && gDir.faultCount == 1u && gDir.live);
    } else if (!std::strcmp(name, "between")) {     // the second one comes after the status was read: MULTI is left alone, and the next flip has to find it
        oneFault(0x82001000u);
        gBetween = 0x82005000u;
        CHECK(panel(2u) && gBank.fsr == 0x80000400u && gDir.faultCount == 1u);
        CHECK(panel(3u) && gBank.fsr == 0x400u && gDir.faultCount == 2u && gDir.live);
    } else if (!std::strcmp(name, "external")) {    // a fault of the external display takes neither display away
        oneFault(0x88005000u);
        CHECK(external() && external() && panel(2u) && refresh() && gDir.live && gUndone == 0u);
        CHECK(gDpo.directFaults == 1u);
        gDpo.hwOn = 0u;
        CHECK(!external() && !gFlipLockMemory.held);
    } else if (!std::strcmp(name, "both")) {        // both displays flip at once and see the same fault: it is one
        oneFault(0x82001000u);
        gOther = [] { CHECK(external()); };
        CHECK(panel(2u) && gDir.live && gOther == nullptr && gBank.fsr == 0x400u);
        CHECK(gLines == 1u);
    } else if (!std::strcmp(name, "rare")) {        // an accident every three seconds for an hour, across the end of a 32-bit clock of milliseconds
        gNow = 0xffff0000u;
        for (uint32_t i = 0u; i < 1200u; ++i, gNow += 3000u) {
            oneFault(0x82001000u);
            CHECK(panel(i % 4u) && gDir.live);
            clean(4u);
        }
        CHECK(gDir.faultCount == 1200u && gLines == 9u);   // told: the first eight and the thousandth
    } else if (!std::strcmp(name, "limits")) {      // eight within two seconds go on, the ninth ends it; nine in a little more than two seconds go on
        for (uint32_t i = 0u; i < 9u; ++i, gNow += 260u) { oneFault(0x82001000u); CHECK(panel(1u)); clean(4u); }
        gNow += 10000u;
        for (uint32_t i = 0u; i < 8u; ++i, gNow += 240u) { oneFault(0x82001000u); CHECK(panel(1u) && gDir.live); clean(4u); }
        oneFault(0x82001000u);
        CHECK(!panel(1u) && !gDir.live && gUndone == 1u);
    } else if (!std::strcmp(name, "run")) {         // every picture at 120 Hz: that is no accident, direct scan-out ends as it always has
        uint32_t shown = 0u;
        for (; gDir.live && shown < 1000u; ++shown, gNow += 8u) {
            oneFault(0x82001000u);
            (void)panel(shown % 4u);
        }
        CHECK(shown < 40u && gUndone == 1u);
        CHECK(!panel(1u) && !external() && gUndone == 1u && !gLockMemory.held && !gFlipLockMemory.held);
    } else if (!std::strcmp(name, "external_run")) {   // found by the external display: the panel's next flip ends it for both
        uint32_t shown = 0u;
        for (; shown < 1000u; ++shown, gNow += 16u) {
            oneFault(0x88005000u);
            if (!external()) break;
        }
        CHECK(shown < 40u && !gFlipLockMemory.held && gUndone == 0u);
        gNow += 60000u;                             // the panel slept meanwhile: neither clean flips nor one more accident make it good again
        for (uint32_t i = 0u; i < 5u; ++i) CHECK(!external());
        oneFault(0x88005000u);
        CHECK(!external());
        CHECK(!panel(2u) && gUndone == 1u && !gDir.live && !gLockMemory.held);
    } else if (!std::strcmp(name, "stays")) {       // one page missing for good and two new pictures a second: the ninth flip that finds it ends it at the latest
        gBank.missing = 0x82001000u;
        uint32_t flips = 0u;
        for (; gDir.live && flips < 1000u; ++flips, gNow += 500u) { (void)refresh(); (void)panel(1u); }
        CHECK(flips <= 9u && gUndone == 1u);
    } else if (!std::strcmp(name, "stays_in_one_slot")) {   // the same in one slot of the four, once a minute (a clock)
        gBank.missing = 0x82001000u;
        uint32_t flips = 0u;
        for (; gDir.live && flips < 1000u; ++flips, gNow += 60000u) { (void)refresh(); (void)panel((flips + 2u) % 4u); }
        CHECK(flips <= 4u * 8u + 1u && gUndone == 1u);
    } else if (!std::strcmp(name, "reported")) {    // where it was is only known until the status is cleared
        oneFault(0x182001040u);
        (void)panel(2u);
        CHECK(std::strstr(gLog, "FSR=0x00000402 FAR=0x0000000182001040"));
    } else if (!std::strcmp(name, "last_reported")) {   // the one that ends it, after others that were told: here the address is needed most
        for (uint32_t i = 0u; gDir.live && i < 8u; ++i, gNow += 9000u) { oneFault(0x182001040u); if (panel(2u)) clean(4u); }
        char address[32] = "";
        for (uint32_t i = 0u; i < 40u && gDir.live; ++i) {
            gLog[0] = 0;
            oneFault(0x182007080u + i);
            std::snprintf(address, sizeof(address), "FAR=0x000000018200%04x", 0x7080u + i);
            (void)panel(2u);
        }
        CHECK(!gDir.live && (address[0] == 0 || std::strstr(gLog, address)));
    } else if (!std::strcmp(name, "sleep")) {       // the power went and the bank's words with it; and a bank that only lost HUPCF
        gBank.sctlr = 0u;
        for (uint32_t &w : gBank.words) w = 0xa5a5a5a5u;
        CHECK(bankBack() == 7u && gBank.sctlr == kSctlrOn && bankBack() == 0u);
        gBank.sctlr &= ~(1u << 8);
        CHECK(bankBack() == 1u && (gBank.sctlr & (1u << 8)) != 0u && refresh());
    } else CHECK(!"no such case");
    return 0;
}
"""


class DisplayFaultTests(unittest.TestCase):
    def test_flips_on_a_model_of_the_bank(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        driver = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")

        def cut(pattern: str) -> str:
            found = re.findall(pattern, driver, re.S | re.M)
            self.assertEqual(len(found), 1, pattern)
            return found[0]

        source = MODEL
        for name, text in {
            "CONSTANTS\n": "".join(cut(rf"^constexpr uint32_t {n} += .*?;.*?\n") for n in
                                    ("kFsrFault", "kSctlrOn", "kSctlrCheck", "kTcr32Bit", "kTcrLpae", "kTcr2_40Bit", "kMair0", "kDispAsid")),
            "STATE\n": "".join(re.findall(r"^static opd2515_disp::FaultRun .*?\n", driver, re.M)),
            "FLIP\n": cut(r"^    return kSlotBase \+ slot \* kSlotBytes;\n}\n(.*?)^bool opd2515_dpu_flushed\(void\)"),
            # Up to the registers of the external display's pipe.
            "EXTERNAL\n": cut(r"^bool opd2515_dpout_flip\(.*?(?=^    const uint32_t (?!fsr ))")
            + "    if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);\n    return true;\n}\n",
            "BANK_BACK\n": cut(r"^static uint32_t bankBack\([^)\n]*\) {.*?^}\n"),
        }.items():
            self.assertEqual(source.count("\n" + name), 1, name)
            source = source.replace("\n" + name, "\n" + text)
        # Overlay programming has its own model. Keep the actual main flip and resume paths.
        start = source.index("static void duoDisableOverlayLocked(void) {")
        source = source[:start] + source[source.index("static void flipLocked(", start):]
        with tempfile.TemporaryDirectory() as folder:
            cpp, exe = pathlib.Path(folder) / "test.cpp", pathlib.Path(folder) / "test"
            cpp.write_text(source, encoding="utf-8")
            build = subprocess.run([cxx, "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra",
                                    "-Werror", "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-format-security", "-I", str(PACKAGE), str(cpp), "-o", str(exe)],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            for case in CASES:
                with self.subTest(case):
                    run = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=60)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
