#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The Bluetooth worker sleeps until the UART's interrupt or a request wakes it. How it does that is in Opd2515BtIrq.h and tested by
bt_irq_host_test. This looks at the driver's side of it: that every request wakes the worker, that the interrupt touches nothing that may
have no power, that it is off before the controller is, that the kernel's calls are the right ones, and that the steps without the
interrupt are the ones from before. Comments do not count as code."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "board/opd2515/package/Opd2515Bluetooth.c"
BUILD = ROOT / "board/opd2515/scripts/build-opd2515-drivers.py"


def code_of(text: str) -> str:
    """Without comments; strings stay."""
    token = r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/'
    text = re.sub(token, lambda m: m.group(0) if m.group(0)[0] in "\"'" else " ", text, flags=re.S)
    return "\n".join(line.rstrip() for line in text.split("\n") if line.strip())


def flat(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


class BtIrqWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = code_of(SOURCE.read_text(encoding="utf-8"))

    def body(self, head: str) -> str:
        found = re.findall(r"^" + re.escape(head) + r" \{\n(.*?)^\}", self.text, re.S | re.M)
        self.assertEqual(len(found), 1, head)
        return found[0]

    def test_every_request_wakes_the_worker(self) -> None:
        self.assertEqual(flat(self.body("static void bt_worker_wake(void)")), "opd_bt_irq_kick(&gIrq); wakeup(&gWorkerWake);")
        self.assertEqual(self.text.count("wakeup(&gWorkerWake)"), 1, "it wakes the worker, but a request on its way to sleep gets lost")
        self.assertEqual(len(re.findall(r"wakeup\([^\n]*gWorkerWake", self.text)), 2, "the function above and the interrupt")
        others = self.text.replace(self.body("void opd2515_bt_init(void)"), "")   # it starts the worker
        requests = {   # and how many places there are outside the worker
            r"gBootReq = true;": 3,
            r"\n        gStopReq = true;": 1,
            r"gResetReq = true;": 2,
            r"gCrashAsk = true;": 1,
            r"gNvmDumpReq = true;": 1,
            r"gScanReq = true;": 1,
            r"gLeTestReq = true;": 1,
            r"gScoFcReq = \(sa": 1,
            r"gFreshClient = true;": 1,
            r"gTxLen\+\+;": 1,
            r"gEngine\.madv_dirty = 1u;": 1,
            r"gRxHead = gRxLen = 0u; bt_worker_wake": 1,
            r"if \(moved\)": 1,
            r"__atomic_store_n\(&gRestAsk, sleeping": 1,
            r"opd_bt_irq_choose\(&gIrq": 1,
        }
        for request, places in requests.items():
            found = list(re.finditer(request, others))
            self.assertEqual(len(found), places, request)
            for m in found:
                self.assertIn("bt_worker_wake();", others[m.start():m.start() + 420], request)

    def test_the_interrupt_leaves_the_uart_alone(self) -> None:
        handler = self.body("static void bt_on_irq(void *arg)")
        self.assertEqual(handler.count("opd_bt_irq_fired(&gIrq, &kIrqOps, NULL);"), 1)
        for part in (handler, self.body("static void irq_line_cb(void *ctx, bool open)"), self.body("static void irq_wake_cb(void *ctx)")):
            self.assertNotRegex(part, r"bt_rd32|bt_wr32|gSe\b|lck_|IOSleep|IODelay|msleep|printf")

    def test_the_kernels_calls(self) -> None:
        for head, call in (
            ("static uint32_t irq_rd_cb(void *ctx, uint32_t reg)", "return bt_rd32(gSe, reg);"),
            ("static void irq_wr_cb(void *ctx, uint32_t reg, uint32_t v)", "bt_wr32(gSe, reg, v);"),
            ("static int irq_attach_cb(void *ctx)", "return armcpu_spi_attach(OPD_BT_IRQ_INTID, false, bt_on_irq, NULL, &gIrqGic, &gIrqRoute);"),   # false: level
            ("static void irq_line_cb(void *ctx, bool open)", "(void)armcpu_spi_mask(OPD_BT_IRQ_INTID, !open);"),
            ("static void irq_expect_cb(void *ctx, uint32_t ms)",
             "(void)assert_wait_timeout((event_t)&gWorkerWake, THREAD_UNINT, ms, NSEC_PER_MSEC);"),
            ("static void irq_forget_cb(void *ctx)", "(void)clear_wait(current_thread(), THREAD_AWAKENED);"),
            ("static bool irq_block_cb(void *ctx)", "return thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;"),
            ("static void irq_wake_cb(void *ctx)", "thread_wakeup((event_t)&gWorkerWake);"),
            ("static void irq_rest_cb(void *ctx, uint32_t ms)", "bt_worker_sleep_ms(ms, *(const bool *)ctx);"),
        ):
            self.assertEqual(flat(self.body(head)).replace("#pragma unused(ctx) ", ""), call, head)
        table = flat(self.text[self.text.index("static const OpdBtIrqOps kIrqOps = {"):]).split("};")[0]
        for name in ("rd", "wr", "attach", "line", "asked", "rest", "expect", "forget", "block", "wake"):
            self.assertIn(f".{name} = irq_{name}_cb,", table)
        self.assertIn(".pause_us = ibs_pause_us_cb, .now_ms = ibs_now_ms_cb,", table)

    def test_off_before_the_controller_is(self) -> None:
        self.assertTrue(self.body("static void bt_hw_shutdown(void)").lstrip().startswith("opd_bt_irq_stop(&gIrq, &kIrqOps, NULL);"))
        # and it is only ever on inside the sleep of a worker whose controller is up
        self.assertEqual(len(re.findall(r"\bopd_bt_irq_sleep\(", self.text)), 1)
        self.assertEqual(len(re.findall(r"\bbt_worker_sleep\(", self.text)), 2)
        loop = self.body("static void bt_worker_thread(void *arg, wait_result_t wr)")
        up = loop.index("\n        if (gCtrlUp && gHwReady) {\n")
        down = loop.index("\n        } else {\n            bt_worker_sleep_ms(100u, false);\n        }\n")
        self.assertTrue(up < loop.index("bt_worker_sleep(") < down)

    def test_a_turn_begins_before_it_looks_for_requests(self) -> None:
        loop = self.body("static void bt_worker_thread(void *arg, wait_result_t wr)")
        turn = loop[loop.rindex("\n    for (;;) {\n"):].split("\n")
        self.assertEqual(turn[2].strip(), "opd_bt_irq_turn(&gIrq);")
        self.assertEqual(self.text.count("opd_bt_irq_turn("), 1)

    def test_the_steps_are_the_ones_from_before(self) -> None:
        loop = flat(self.body("static void bt_worker_thread(void *arg, wait_result_t wr)"))
        self.assertIn(
            "if (!busy) { uint32_t waitMs = 5u; "
            "if (hostTxPaused || deferHostCmd) waitMs = 1u; "
            "else if (rfrHeld) waitMs = 2u; "
            "else if (gDevOpen && (uint32_t)(now - gLastActivityMs) < 50u) waitMs = 1u; "
            "else if (opd_bt_lerdy_waiting(&gEngine) || opd_bt_lesec_waiting(&gEngine)) waitMs = 10u; "
            "else if (!gDevOpen || (gIbs.on && gIbs.tx == 0u && gIbs.rx == 0u)) waitMs = 15u; "
            "if (opd2515_lpm_is_sleeping() && !rfrHeld && !hostTxPaused && !deferHostCmd && "
            "!opd_bt_lerdy_waiting(&gEngine) && !opd_bt_lesec_waiting(&gEngine)) { waitMs = 100u; } "
            "const bool steps = hostTxPaused || rfrHeld || opd2515_lpm_is_sleeping(); "
            "bt_worker_sleep(waitMs, steps ? 0u : opd_bt_irq_most_ms(&gEngine, now), hostTxPaused); }", loop)
        self.assertEqual(
            flat(self.body("static void bt_worker_sleep_ms(uint32_t ms, bool hostTxPaused)")),
            "struct timespec ts; ts.tv_sec = (long)(ms / 1000u); ts.tv_nsec = (long)((ms % 1000u) * 1000000u); lck_mtx_lock(gBtLock); "
            "if (!bt_worker_asked_locked(hostTxPaused)) { (void)msleep(&gWorkerWake, gBtLock, PZERO, \"opd2515-bt-w\", &ts); } "
            "lck_mtx_unlock(gBtLock);")
        self.assertIn(
            "return opd_bt_work_waits(&w, gTxLen, hostTxPaused) || gResetReq || gCrashAsk || gNvmDumpReq || gFreshClient || gTxGuard.recover_pending;",
            self.body("static bool bt_worker_asked_locked(bool hostTxPaused)"))
        self.assertIn("opd_bt_irq_sleep(&gIrq, &kIrqOps, &hostTxPaused, stepMs, mostMs, opd_bt_irq_level(gRxDepth), gStatRxBytes);",
                      flat(self.body("static void bt_worker_sleep(uint32_t stepMs, uint32_t mostMs, bool hostTxPaused)")))

    def test_the_default(self) -> None:
        """Hot-Toggle First: default OFF (0) until HFP/A2DP/HID/pairing hardware soak passes."""
        self.assertIn("static OpdBtIrq gIrq = { .want = OPD_BT_IRQ_OFF };", self.text)

    def test_the_switch(self) -> None:
        init = self.body("void opd2515_bt_init(void)")
        self.assertIn('if (PE_parse_boot_argn("bt_irq", &irqArg, sizeof(irqArg))) gIrq.want = irqArg;', init)
        self.assertIn("opd_bt_irq_choose(&gIrq, (uint32_t)(arg[4] - '0'));\n        bt_worker_wake();", self.text)

    def test_the_header_is_a_source_of_the_build(self) -> None:
        self.assertIn("    KITS / 'Opd2515BtIrq.h',\n", BUILD.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
