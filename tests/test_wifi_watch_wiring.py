#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Where the Wi-Fi driver uses Opd2515WifiWatch.h: what goes out and comes in passes the watch, its turn in the worker loop, and what each
step does. The rules themselves are in the header and tested by wifi_watch_host_test."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Wifi.cpp"


def code(text: str) -> str:
    """Without comments: a call that is commented out is none. No string in the parts looked at has two slashes."""
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def body(text: str, head: str) -> str:
    start = text.index(head)
    return text[start:text.index("\n}\n", start)]


class WatchWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = code(SOURCE.read_text(encoding="utf-8"))

    def order(self, text: str, *parts: str) -> None:
        at = -1
        for part in parts:
            found = text.find(part, at + 1)
            self.assertGreater(found, at, part)
            at = found

    def test_frames_pass_the_watch(self) -> None:
        # Out: what macOS sends, not the watch's own questions. In: what macOS gets.
        self.assertEqual(self.text.count("gWatch.w.sent("), 1)
        self.order(body(self.text, "int opd2515_wifi_tx_eth(const uint8_t *frame"), "gWatch.w.on()", "gWatch.w.sent(frame, len, wifiNowMs());", "wifiTxEthFrame(")
        self.assertEqual(self.text.count("gWatch.w.heard("), 1)
        self.order(body(self.text, "void dpProcessRxCookie("), "gWifi.staState == OPD_STA_UP && gWifi.cb.onRxEth", "gWatch.w.heard(eth, ethLen, wifiNowMs());",
                   "gWifi.cb.onRxEth(eth, ethLen);")
        # What became of them: not of AirDrop's frames, which macOS sends another way, and before the slot is free again.
        reap = body(self.text, "void dpReapTxCompLocked() {")
        when = re.findall(r"if \(([^\n]*)\) gWatch\.w\.ended\(ci\.releaseReason == 0u\);", reap)
        self.assertEqual((len(when), self.text.count("gWatch.w.ended(")), (1, 1))
        for part in ("gWatch.w.busy()", "gWifi.txSlotBusy[idx]", "!gWifi.txSlotIsAwdl[idx]"):
            self.assertIn(part, when[0].split(" && "))
        self.order(reap, "gWatch.w.ended(", "gWifi.txSlotBusy[idx] = false;", "gWifi.txSlotIsAwdl[idx] = false;")

    def test_its_turn(self) -> None:
        self.assertEqual(self.text.count("wifiWatchTick("), 2, "one definition, one call")
        self.order(self.text, "void wifiWatchTick(", "void wifiWorkerLoop(", "wifiPollDp()", "wifiWatchTick(nowMs);")
        self.assertIn("gWatch.w.linkUp();", body(self.text, "void wifiApplyPostConnectParams() {"))

    def test_steps(self) -> None:
        tick = body(self.text, "void wifiWatchTick(uint64_t nowMs) {")
        self.order(tick, "if (!up || !w.on())", "if (w.stop() && up && saves) (void)wifiSetStaPowersave(true);", "return;", "const bool airDrop = gWifi.awdlEnabled && awdlMs != 0u && nowMs < awdlMs + 3000u;", "w.tick(nowMs, gWifi.scanActive || airDrop)",
                   "if (s == kWakeUp) (void)wifiSetStaPowersave(false);", "s == kBlockAck) wifiWatchNewBlockAck();", "s == kJoinAgain) wifiWatchLetGo();",
                   "s == kBackToNormal && saves) (void)wifiSetStaPowersave(true);", "if (s == kAsk || s == kWakeUp || s == kBlockAck) wifiWatchAsk();")
        self.order(body(self.text, "void wifiWatchLetGo() {"), "wifiInvalidateBss(OPD_STA_UP);", "wifiQueueLinkLoss(4u);")

    def test_only_sessions_of_this_connection(self) -> None:
        action = body(self.text, "void wifiHandleBlockAckAction(")
        self.order(action, "if (!decline && vdevId == 0u) gWatch.baTids =", "| (1u << req.tid)", "if (vdevId == 0u) gWatch.baTids =", "& ~(1u << del.tid)")
        new = self.text.index("gWifi.staReoPool.releaseAll();\n    gWatch.baTids = 0u;")   # where a new connection gets its queues
        self.assertLess(self.text.rindex("\nvoid ", 0, new), new)


if __name__ == "__main__":
    unittest.main()
