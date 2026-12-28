#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The Wi-Fi driver changes the station's address at one place of a join: after the last connection is gone, before anything is made from the
address. The address of AirDrop comes from the card's own address."""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "board/opd2515/package/Opd2515Wifi.cpp"


def code(text: str) -> str:
    """Without comments: a call that is commented out is none. No string in the parts looked at has two slashes."""
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


class AddressWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = code(SOURCE.read_text(encoding="utf-8"))
        start = cls.text.index("void wifiDoConnect(const PendingConnectReq &req) {")
        cls.join = cls.text[start:cls.text.index("\n}\n", start)]

    def test_place_in_the_join(self) -> None:
        change = self.join.index("wifiJoinAddress(req.hasAddress ? req.address : nullptr);")
        self.assertEqual(self.text.count("wifiJoinAddress("), 2, "one definition, one call")
        for before in ("wifiStopActiveScan(800u)", "wifiDoDisconnect()", "wifiRunWmiInitAndVdev()"):
            self.assertLess(self.join.index(before), change, before)
        for after in ("wifiStartScanHw(", "buildWmiPeerCreateCmd(", "wifiInitWpaKeySession(", "wifiRunSaeAuth(", "buildAuthReqFrame(",
                      "buildAssocReqFrame("):
            self.assertGreater(self.join.index(after), change, after)

    def test_only_the_join_and_the_start_write_it(self) -> None:
        writes = re.findall(r"memcpy\(gWifi\.macAddr, (\w+), 6u\)", self.text)
        self.assertEqual(sorted(set(writes)), ["en0Mac", "otpMac"])
        self.assertEqual(len(re.findall(r"opd2515_address::change\([^;]*gWifi\.macAddr, io\)", self.text)), 1)

    def test_other_addresses_come_from_the_own_one(self) -> None:
        for name in ("deriveAwdlMac", "buildWmiPdevSetBaseMacaddrCmd", "apMac"):
            calls = re.findall(rf"\b{name}\(([^;]*)\);", self.text)
            self.assertTrue(calls, name)
            for call in calls:
                self.assertIn("ownAddress()", call, name)
                self.assertNotIn("gWifi.macAddr", call, name)


    def test_not_the_address_of_the_own_hotspot(self) -> None:
        self.assertIn("(a && a->vdevCreated && memcmp(mac, a->mac, 6u) == 0)", self.text)


if __name__ == "__main__":
    unittest.main()
