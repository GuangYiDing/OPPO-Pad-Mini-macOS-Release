#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the production ALS worker with deterministic DSI failures and cancellation."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

PACKAGE = Path(__file__).resolve().parents[1] / "board/opd2515/package"

HARNESS = r"""
#include "Opd2515AuxProto.h"
#include "Opd2515Backlight.h"
#include "Opd2515DispGate.h"
#include <cassert>
#include <cstring>
#include <vector>

using wait_result_t = int;
using thread_t = void *;
enum { KERN_SUCCESS = 0, kDsi0Phys = 0, kDsi0Size = 0, kDsiPktPhys = 0 };
static void (*queued)(void *, int);
static int kernel_thread_start(void (*fn)(void *, int), void *, thread_t *) {
    assert(!queued);
    queued = fn;
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t) {}
static int current_thread() { return 0; }
static void thread_terminate(int) {}
static void opd2515_backlight_publish(int) {}
static uint64_t mach_absolute_time() { return 10; }

static unsigned mappings;
struct IOMemoryMap { void release() { assert(mappings); --mappings; } } mapping;
static IOMemoryMap *mapMmio(int, int, volatile uint8_t **) { ++mappings; return &mapping; }
static bool locked, screenOff, gPanelAsleep;
static bool *gDsiLock = &locked;
static void IOLockLock(bool *p) { assert(!*p); *p = true; }
static void IOLockUnlock(bool *p) { assert(*p); *p = false; }
static bool opd2515_buttons_is_screen_off() { return screenOff; }
static opd2515_dispgate::Gate gMdss;
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
static volatile int32_t gBlCurPct = 40;
static volatile uint32_t gBlAppliedDbv = 1406, gBlTarget = 1406, gAlsRampGen = 7, gAlsRampBusy;
static volatile uint64_t gBlAlsRequest, gManualUntil;

static const char *scenario;
static bool is(const char *s) { return std::strcmp(scenario, s) == 0; }
static unsigned calls, oldCalls;
static std::vector<unsigned> waits;
static void IOSleep(unsigned);
static bool dsi0SendDma(volatile uint8_t *, volatile uint8_t *, const uint32_t *, unsigned, unsigned, const char *, bool);

DRIVER

static void replaceTarget() {
    opd2515_dpu_als_backlight_cancel();
    opd2515_dpu_als_submit(1617, opd2515_dpu_als_generation());
    assert(!queued);  // The running worker still owns the request.
}
static void IOSleep(unsigned ms) {
    assert(!locked && opd2515_dispgate::isEmpty(gMdss));
    waits.push_back(ms);
    if (waits.size() != 1) return;
    if (is("replace-wait")) replaceTarget();
    if (is("power-loss")) opd2515_dispgate::close(gMdss);
    if (is("manual")) gManualUntil = 1000;
    if (is("screen-off")) screenOff = true;
}
static bool dsi0SendDma(volatile uint8_t *, volatile uint8_t *, const uint32_t *, unsigned, unsigned, const char *, bool) {
    assert(locked && !gPanelAsleep && !screenOff && !gManualUntil);
    assert(!opd2515_dispgate::isClosed(gMdss) && !opd2515_dispgate::isEmpty(gMdss));
    ++calls;
    if (gAlsRampGen == 7) ++oldCalls;
    if (calls == 1 && is("replace-send")) replaceTarget();
    if (is("permanent")) return false;
    if (is("mid-ramp")) return calls != 11;
    if (is("reset")) return calls != 1 && calls != 2 && calls != 4 && calls != 5;
    return calls != 1;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    scenario = argv[1];
    if (is("unpowered")) opd2515_dispgate::close(gMdss);
    if (is("asleep")) gPanelAsleep = true;
    opd2515_dpu_als_submit(281, 7);  // One on-change sample, 40% to 8%, then silence.
    assert(queued && gAlsRampBusy);
    if (is("cancel-queued")) opd2515_dpu_als_backlight_cancel();
    auto worker = queued;
    queued = nullptr;
    worker(nullptr, 0);
    assert(!queued && !gAlsRampBusy && !mappings && !locked && opd2515_dispgate::isEmpty(gMdss));
    if (is("permanent")) {
        assert(calls == 3 && gBlAppliedDbv == 1406);
        assert((waits == std::vector<unsigned>{16, 32}));
    } else if (is("unpowered") || is("asleep") || is("cancel-queued")) {
        assert(!calls && waits.empty() && gBlAppliedDbv == 1406);
    } else if (is("power-loss") || is("manual") || is("screen-off")) {
        assert(calls == 1 && waits == std::vector<unsigned>{16} && gBlAppliedDbv == 1406);
    } else if (is("replace-send") || is("replace-wait")) {
        assert(oldCalls == 1 && gAlsRampGen == 8 && gBlAppliedDbv == 1617);
    } else {
        assert(gBlAppliedDbv == 281 && calls > (is("mid-ramp") ? 11u : 1u));
        if (is("reset")) {
            // Two failures, one successful frame, then a fresh pair of retries.
            assert(waits.size() >= 5);
            assert((std::vector<unsigned>(waits.begin(), waits.begin() + 5) == std::vector<unsigned>{16, 32, 16, 16, 32}));
        }
    }
}
"""


class AlsRampTests(unittest.TestCase):
    def test_dma_recovery_and_cancellation(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no C++ compiler")
        driver = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")

        def cut(begin, end):
            self.assertEqual(driver.count(begin), 1, begin)
            start = driver.index(begin)
            return driver[start:driver.index(end, start)]

        worker = cut("static void alsBlRampWorker(", "\nvoid recordDcs(")
        requests = cut("uint32_t opd2515_dpu_als_generation(void) {", "\nuint32_t opd2515_dpu_get_backlight_dbv(")
        with tempfile.TemporaryDirectory() as folder:
            cpp, exe = Path(folder) / "test.cpp", Path(folder) / "test"
            cpp.write_text(HARNESS.replace("\nDRIVER\n", worker + requests), encoding="utf-8")
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=undefined", "-I", str(PACKAGE), str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            for case in ("transient", "mid-ramp", "reset", "permanent", "cancel-queued", "replace-send",
                         "replace-wait", "unpowered", "asleep", "power-loss", "manual", "screen-off"):
                with self.subTest(case=case):
                    run = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=5)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
