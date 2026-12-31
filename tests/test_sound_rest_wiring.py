#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source checks for the wiring of SoundRest (Opd2515RprocProto.h) in the kernel drivers.

The decisions are tested by tests/sound_rest_host_test.cpp. These checks cut the calling functions out of the .cpp files and pin the order in
which the driver uses them, and that no failed start of the microphone passes for a recording.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

PKG = Path(__file__).resolve().parents[1] / "board/opd2515/package"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(f"unbalanced braces after {signature}")


class SoundRestWiringTests(unittest.TestCase):
    rproc = (PKG / "Opd2515Rproc.cpp").read_text(encoding="utf-8")
    stage6 = (PKG / "Opd2515Stage6.cpp").read_text(encoding="utf-8")

    def in_order(self, body: str, *parts: str) -> None:
        at = -1
        for part in parts:
            at = body.index(part, at + 1)

    def test_the_owner_hears_before_it_looks(self) -> None:
        self.in_order(function_body(self.rproc, "void soundRestTick() {"),
                      "gSoundRest.hear();", "&gSoundSleep", "soundRestStep(sleeping)")

    def test_the_owner_does_not_wait_while_a_call_is_unheard(self) -> None:
        loop = function_body(self.rproc, "void rprocThread(void *, wait_result_t) {")
        self.in_order(loop, "soundRestTick();", "gSoundRest.waitMs(gSoundRestOn != 0u)",
                      "(hasQueuedCmd || soundMs == 0u) ? 0u", "waitEvents(waitMs)")

    def test_every_change_is_made_then_counted_then_told(self) -> None:
        for signature, change in (('extern "C" void opd2515_audio_tune_rest(uint32_t on) {', "&gSoundRestOn"),
                                  ('extern "C" int opd2515_audio_sleep(int sleeping) {', "&gSoundSleep")):
            self.in_order(function_body(self.rproc, signature), change, "gSoundRest.call();", "wakeWorker(kEvCmd);")
        # use() counts by itself (host test)
        self.in_order(function_body(self.rproc, 'extern "C" int opd2515_audio_use(uint32_t who) {'),
                      "gSoundRest.use(who)", "wakeWorker(kEvCmd);")

    def test_a_failed_start_of_the_chain_keeps_the_buffer(self) -> None:
        start = function_body(self.rproc, "bool runAudioStart() {")
        self.assertIn("audioGraphsDown(true);", start[start.index("fail:"):])

    def test_no_failed_microphone_start_passes_for_a_recording(self) -> None:
        capture = function_body(self.stage6, "bool runMicCapture(bool liveContinuous) {")
        self.assertNotIn("return true;", capture)
        self.assertEqual(capture.count("return started;"), 1)
        setup, run = capture.split('"START(cap)"')
        for label in re.findall(r'send_gpr_sync\(pkt, n, "([^"]+)"', setup):
            self.assertRegex(setup, r'ok = (ok && )?\(opd2515_adsp_send_gpr_sync\(pkt, n, "' + re.escape(label))
        self.in_order(run, "if (!ok) {", "return false;", "gMicCap.stopReq, 0u",
                      'const bool started = opd2515_adsp_send_gpr_sync(pkt, n, "START(mic)"',
                      "if (!started) __atomic_store_n(&gMicCap.stopReq, 1u", "if (!started) {", "} else if (liveContinuous) {",
                      "gMicCap.active, 0u", "micGraphsDown(tok);", "return started;")

    def test_a_failed_microphone_start_leaves_nothing_behind(self) -> None:
        record = function_body(self.stage6, "void micRecord(bool live, bool byHand) {")
        self.in_order(record, "const bool recorded = runMicCapture(live);", "if (!recorded) {", "gMicFails = gMicFails + 1u;",
                      "if (gMicGraphs) micGraphsDown(", "(gMicRests || !recorded) && gMicPrmVoted", "&gMicLiveBusy, 0u")
        self.assertEqual(self.stage6.count("runMicCapture("), 1 + 1 + self.stage6.count("runMicCapture() refuses"))


if __name__ == "__main__":
    unittest.main()
