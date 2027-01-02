#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Gate C host test: how often the two threads of the USB cable wake up while nothing comes, and how late they see what comes then.

Both loops are the real ones: usbcon_thread() as the series of board/opd2515/patches/xnu leaves it, and rxLoop() of Opd2515UsbNet.cpp. Their
sleeps only move a made-up clock, so the result does not depend on the machine. Expected values: USB 2.0, 7.1.7.5 (a host's reset lasts at least
10 ms, TDRST, and at least 10 ms pass before its first request, TRSTRCY); the ring of 32 frames in patch 0006; the steps from before (4 ms and
20 ms), which stay the longest wait inside a conversation and what kern.opd2515_usb_idle=0 brings back; the pause of ping, one second.
"""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "board/opd2515/patches/xnu"
NET = ROOT / "board/opd2515/package/Opd2515UsbNet.cpp"
SOURCE = "bsd/dev/sm8845_usbcon.c"

COMMON = r"""
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define S 1000000ull
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (late=%u)\n", __LINE__, #c, (unsigned)late_us); exit(1); } } while (0)
static uint64_t clock_us = 10 * S, count_us, end_us, late_us, wakes;
static uint64_t due[8192], seen[8192];          /* when something comes, and when the thread looked */
static uint32_t n_due, n_seen;
static jmp_buf over;
static void pass(uint64_t ms) {                 /* a timer is never early, but up to 1 ms late */
    if (ms == 0u) { puts("FAIL: a round without a sleep"); exit(1); }
    clock_us += ms * 1000u + late_us;
    if (clock_us >= count_us) ++wakes;
    if (clock_us >= end_us) longjmp(over, 1);
}
static void nothing_comes(void) { n_due = n_seen = 0; }
static void comes(uint64_t at) { if (n_due == 8192u) abort(); due[n_due++] = clock_us + at; }
static uint64_t waited(uint32_t i) { if (i >= n_seen) { printf("FAIL: %u never seen\n", (unsigned)i); exit(1); } return seen[i] - due[i]; }
static void thread(void);
static double run(uint64_t before, uint64_t us) {       /* wakeups a second, counted after `before` */
    count_us = clock_us + before; end_us = count_us + us; wakes = 0;
    if (setjmp(over) == 0) thread();
    return (double)wakes * 1e6 / (double)us;
}
"""

CONSOLE = COMMON + r"""
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_xchg(p, v, order) __atomic_exchange_n(p, v, __ATOMIC_RELAXED)
#define os_atomic_cmpxchg(p, old, v, order) __sync_bool_compare_and_swap(p, old, v)
#define SYSCTL_INT(...) struct unused_sysctl
#define SYSCTL_QUAD(...) struct unused_sysctl
#define PE_parse_boot_argn(name, value, size) ((void)(value), 0)
#ifndef __unused                                /* macOS has it in its own headers */
#define __unused __attribute__((unused))
#endif
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000u
#endif
#define DWC(reg) (reg)
#define DSTS 0u
#define DEVCTRLHLT (1u << 22)
enum { S_RUN = 2, S_HOST = 4, REBOOT_REASON_GBL, REBOOT_REASON_ANDROID };
typedef int wait_result_t;
static struct {
    uint32_t state, configured, setups, sdam_obs, sdam_chn, dwc, ecm_alt;
    int sdam_apid;
    bool sdam_wr_ok;
    uint64_t configured_session;
    void *dma;
} u;
static uint32_t in_op, usbcon_sysctl_req;
static uint64_t usbcon_quiet_until;
static void bus_reset(bool rearm) { (void)rearm; abort(); }   /* no detach in these timing cases */
static uint64_t now_us(void) { return clock_us; }
static uint64_t mach_absolute_time(void) { return clock_us; }
static uint32_t rd(uint32_t reg) { (void)reg; return (uint32_t)((clock_us / 125u) & 0x3fffu) << 3; }     /* the frame number goes on */
static void delay_for_interval(uint32_t n, uint32_t scale) { (void)scale; pass(n); }
static void usbcon_soft_reconnect(const char *why) { (void)why; }       /* its own pause of 60 ms is not looked at here */
static void ep0_watchdog(void) {}
static void run_monitor_cmd(void) {}
static void flush_tx_before_reset(void) {}
static void psci_system_reset(void) { abort(); }
static void reboot_with_sdam_reason(int reason, const char *label) { (void)reason; (void)label; abort(); }
static void note(const char *text, ...) { (void)text; }
static int current_thread(void) { return 0; }
static void thread_terminate(int thread) { (void)thread; abort(); }
static bool sends;                              /* what comes is output for the host, not an event from it */
static uint32_t look(void) {
    uint32_t n = 0;
    while (n_seen < n_due && due[n_seen] <= clock_us) { seen[n_seen++] = clock_us; ++n; }
    return n;
}
static uint32_t poll_events(void) { return sends ? 0 : look(); }
static uint32_t pump(void) { return sends ? look() : 0; }
@SWITCH@
@THREAD@
static void thread(void) { u.state = S_RUN; usbcon_thread(NULL, 0); }

int main(void) {
    CHECK(opd2515_usb_idle == 0);   /* Hot-Toggle First: default OFF */
    opd2515_usb_idle = 1;
    for (late_us = 0; late_us <= 1000u; late_us += 500u) {
        for (uint32_t plugged = 0; plugged < 2u; ++plugged) {
            u.configured = plugged;                     /* a computer uses the port: 4 ms as before */
            const uint64_t step = plugged ? 4000u : 16000u;
            const double low = plugged ? 199.0 : 0.0, high = plugged ? 251.0 : 65.0;
            /* A minute without anything. It was more than 200 a second. */
            nothing_comes();
            const double still = run(3 * S, 60 * S);
            CHECK(still > low && still < high);

            for (int out = 0; out < 2; ++out) {
                sends = out != 0;
                /* After a pause the first one waits for the long step, at every moment it can come. If it is a new host, then this was
                 * its reset, and 20 ms later its first request is there; bus_reset() takes 2 ms of that, and a late timer more. */
                for (uint32_t at = 0; at < 40u; ++at) {
                    nothing_comes(); comes(3 * S + at * 500u);
                    (void)run(0, 4 * S);
                    CHECK(waited(0) <= step + late_us && waited(0) + 2500u < 20000u);
                }
                /* A stream: what comes after the first look waits for a millisecond, as before. */
                nothing_comes();
                for (uint32_t i = 0; i < 2000u; ++i) comes(3 * S + i * 700u);
                (void)run(0, 5 * S);
                for (uint32_t i = 40; i < 2000u; ++i) CHECK(waited(i) <= 1000u + late_us);
                /* Somebody types, a ping a second: never the long step. */
                nothing_comes();
                for (uint32_t i = 0; i < 60u; ++i) comes(3 * S + i * S + (i * 1700u) % 16000u);
                (void)run(0, 64 * S);
                for (uint32_t i = 1; i < 60u; ++i) CHECK(waited(i) <= 4000u + late_us);
            }
            sends = false;

            /* `usbcon quiet` keeps its 250 ms, and the first byte ends it. */
            nothing_comes(); comes(20 * S);
            usbcon_quiet_until = clock_us + 60 * S;
            CHECK(run(0, 19 * S) < 5.0 && run(0, 2 * S) > 100.0 && usbcon_quiet_until == 0 && waited(0) <= 250000u + late_us);

            /* Switched off: the 4 ms from before, at once, and on again. */
            nothing_comes();
            opd2515_usb_idle = 0;
            const double fast = run(3 * S, 10 * S);
            CHECK(fast > 199.0 && fast < 251.0);
            opd2515_usb_idle = 1;
            const double again = run(0, 10 * S);
            CHECK(again > low && again < high);
        }
    }
    puts("PASS: console");
    return 0;
}
"""

NETWORK = COMMON + r"""
int opd2515_usb_idle = 1;
uint64_t opd2515_usbnet_rounds;
typedef int *mbuf_t;
enum { MBUF_DONTWAIT };
constexpr uint32_t kUsbNetFrameCap = 1536u, kSlots = 32u;       // ECM_FRAME_CAP and ECM_RING_SLOTS of patch 0006
static bool open_, sleeping, quiet;
static uint32_t lost;
static uint64_t opened_us = ~0ull;                               // the host opens the interface now
static int sm8845_usbnet_active() { return open_ || clock_us >= opened_us; }
static uint32_t waiting() { uint32_t n = 0; while (n_seen + n < n_due && due[n_seen + n] <= clock_us) ++n; return n; }
static uint32_t sm8845_usbnet_rx(void *, uint32_t) {
    while (waiting() > kSlots) { seen[n_seen++] = ~0ull; ++lost; }
    if (waiting() == 0u) return 0u;
    seen[n_seen++] = clock_us;
    return 60u;
}
static int opd2515_lpm_is_sleeping() { return sleeping; }
static uint32_t opd2515_quiet_delay_ms(uint32_t mult) { return quiet ? 16u * mult : 0u; }
static int mbuf_copyback(mbuf_t, int, uint32_t, const void *, int) { return 0; }
static void IOSleep(uint32_t ms) { pass(ms); }
enum { kMillisecondScale = 1000000, THREAD_UNINT = 0 };
static void clock_interval_to_deadline(uint32_t ms, int, uint64_t *deadline) { *deadline = clock_us + ms * 1000u; }
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static void IOLockSleepDeadline(void *, void *, uint64_t deadline, int) { pass((deadline - clock_us) / 1000u); }
struct Interface { void inputPacket(mbuf_t, uint32_t) {} };
struct Opd2515UsbNet {
    void *fLinkLock = this, *fRxLock = this;
    void applyLinkLocked(bool, bool) {}
    Interface card, *fInterface = &card;
    uint8_t buffer[kUsbNetFrameCap] = {}, *fRxBuf = buffer;
    volatile uint32_t fEnabled = 1u, fStopping = 0u;
    uint64_t fRxDelivered = 0, fRxErrs = 0;
    uint16_t fLastRxEth = 0;
    uint32_t fLastRxLen = 0;
    int frame = 0;
    mbuf_t allocatePacket(uint32_t) { return &frame; }
    void freePacket(mbuf_t) {}
@LOOP@
};
static void thread() { static Opd2515UsbNet net; net.rxLoop(); }

int main() {
    for (late_us = 0; late_us <= 1000u; late_us += 500u) {
        // No host: four times a second. It was about 49.
        open_ = false;
        nothing_comes();
        CHECK(run(0, 60 * S) <= 4.1);
        // It opens the interface and sends at once: a whole ring full is there a quarter of a second later at the most.
        for (uint32_t at = 0; at < 10u; ++at) {
            nothing_comes();
            opened_us = clock_us + S + at * 30000u;
            for (uint32_t i = 0; i < kSlots; ++i) comes(S + at * 30000u + i * 1000u);
            run(0, 2 * S);
            CHECK(lost == 0u && waited(0) <= 250000u + late_us && waited(kSlots - 1u) <= 250000u + late_us);
            opened_us = ~0ull;
        }

        // Open, but nothing comes, and the drivers have no common grid (display off): it was more than 200.
        open_ = true;
        nothing_comes();
        CHECK(run(3 * S, 60 * S) < 65.0);
        // A transfer at the highest speed there is, a frame every millisecond: the first one waits for the step, none is lost.
        for (uint32_t at = 0; at < 20u; ++at) {
            nothing_comes();
            for (uint32_t i = 0; i < 5000u; ++i) comes(4 * S + at * 800u + i * 1000u);
            run(0, 10 * S);
            CHECK(lost == 0u && waited(0) <= 16000u + late_us);
            for (uint32_t i = 40; i < 5000u; ++i) CHECK(waited(i) <= 1000u + late_us);
        }
        // A ping a second: never the long step.
        nothing_comes();
        for (uint32_t i = 0; i < 60u; ++i) comes(4 * S + i * S + (i * 1700u) % 16000u);
        run(0, 65 * S);
        for (uint32_t i = 1; i < 60u; ++i) CHECK(waited(i) <= 4000u + late_us);

        // The drivers' own grid (still picture) and the sleep test keep their steps.
        nothing_comes();
        quiet = true;
        CHECK(run(3 * S, 10 * S) < 32.0);
        quiet = false; sleeping = true;
        CHECK(run(0, 10 * S) < 5.1);
        sleeping = false;

        // Switched off: 4 ms and 20 ms as before.
        opd2515_usb_idle = 0;
        const double fast = run(3 * S, 10 * S);
        CHECK(fast > 199.0 && fast < 251.0);
        open_ = false;
        const double alone = run(0, 10 * S);
        CHECK(alone > 47.0 && alone < 50.5);
        opd2515_usb_idle = 1;
    }
    CHECK(opd2515_usbnet_rounds > 1000u);
    puts("PASS: network");
    return 0;
}
"""


def console_source(out: Path) -> str:
    """bsd/dev/sm8845_usbcon.c exists only as patches: put it together in the order of the series."""
    env = {**{k: v for k, v in os.environ.items() if not k.startswith("GIT_")}, "GIT_CEILING_DIRECTORIES": str(out.parent)}
    for name in (XNU / "series").read_text(encoding="utf-8").splitlines():
        if not name.endswith(".patch") or name.startswith("#") or f"+++ b/{SOURCE}" not in (XNU / name).read_text(encoding="utf-8"):
            continue
        r = subprocess.run(["git", "-c", "core.autocrlf=false", "apply", f"--include={SOURCE}", str(XNU / name)], cwd=out, env=env, capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(f"{name} does not apply:\n{r.stderr}")
    return (out / SOURCE).read_text(encoding="utf-8")


class UsbIdleWaitsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = Path(tempfile.mkdtemp(prefix="usb-idle-"))
        self.addCleanup(shutil.rmtree, self.dir, True)

    def build_and_run(self, name: str, text: str, compiler: list[str]) -> None:
        src, exe = self.dir / name, self.dir / (name + ".exe")
        src.write_text(text, encoding="utf-8")
        r = subprocess.run([*compiler, "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", str(src), "-o", str(exe)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_console_thread(self) -> None:
        source = console_source(self.dir)
        code = source[source.index('soft-reconnect trigger (1=reconnect)");') :]
        code = code[code.index("\n") : code.index("\n}\n", code.index("\nusbcon_thread(")) + 3]
        detach = source[source.index("static uint64_t usbcon_detach_req;") : source.index("\nvoid\nsm8845_usbcon_set_quiet(")]
        code = detach + code
        # Without the change there is no switch: the numbers have to fail then, not the compiler.
        switch = "" if "int opd2515_usb_idle" in code else "int opd2515_usb_idle;"
        self.build_and_run("console.c", CONSOLE.replace("@SWITCH@", switch).replace("@THREAD@", code),
                           [os.environ.get("CC") or shutil.which("clang") or "cc", "-std=gnu11"])

    def test_after_a_panic_the_console_polls_by_itself(self) -> None:
        source = console_source(self.dir)
        self.assertEqual(re.findall(r"^.*usbcon_idle_ms\(.*$", source, re.M),
                         ["usbcon_idle_ms(void)", "\t\tuint32_t ms = (n || moved) ? 1u : usbcon_idle_ms();"])
        poll = source[source.index("\nsm8845_usbcon_panic_poll(void)\n{") :]
        self.assertIn("\twait_us(500);\n", poll[: poll.index("\n}\n")])

    def test_network_thread(self) -> None:
        text = NET.read_text(encoding="utf-8")
        start = text.index("    bool refreshLink(")
        refresh = text[start : text.index("\n    }\n", start) + len("\n    }\n")]
        start = text.index("    void rxWait(")
        loop = refresh + text[start : text.index("\npublic:", start)]
        self.build_and_run("network.cpp", NETWORK.replace("@LOOP@", loop), [os.environ.get("CXX") or shutil.which("clang++") or "c++", "-std=c++17"])


if __name__ == "__main__":
    unittest.main()
