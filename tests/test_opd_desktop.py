# SPDX-License-Identifier: BSD-2-Clause-Patent
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

DIR = Path(__file__).resolve().parents[1] / "tools/tablet/OPDDesktop"


class DesktopTests(unittest.TestCase):
    def test_session_roles(self):
        def job(name):
            return plistlib.loads((DIR / f"local.opd2515.{name}.plist").read_bytes())
        self.assertEqual(job("boot-otg")["UserName"], "nobody")
        self.assertFalse(job("boot-otg").get("KeepAlive", False))
        self.assertEqual(job("desktop")["LimitLoadToSessionType"], "Aqua")
        self.assertEqual(job("login-touch")["LimitLoadToSessionType"], ["LoginWindow", "Aqua"])
        self.assertNotIn("/Users/", str(job("desktop")))

    def test_boot_policy(self):
        # Substitute only the sysctl and sleep executables. Never touch the host driver.
        source = (DIR / "boot-otg.sh").read_text().replace("/usr/sbin/sysctl", "mock_sysctl")
        source = source.replace("/bin/sleep 1", "exit 1")
        mock = """
        mock_sysctl() {
            case "$2" in
                kern.opd2515.boot_guard) return 0;;
                kern.opd2515.usb_otg) echo "$mode";;
                kern.opd2515.usb_vbus_ma) echo "$ma";;
                kern.opd2515.usb_idle_timeout) echo "$idle";;
                kern.opd2515.usb_otg=1) mode=1; echo enabled >&2;;
                *) exit 99;;
            esac
        }
        """
        for mode, ma, idle, expected in [(0, 500, 600, 0), (1, 500, 600, 0), (2, 500, 600, 0),
                                         (0, 900, 600, 1), (0, 500, 0, 1)]:
            env = dict(os.environ, mode=str(mode), ma=str(ma), idle=str(idle))
            result = subprocess.run(["/bin/sh", "-c", mock + source], env=env, capture_output=True)
            self.assertEqual(result.returncode, expected)
            self.assertEqual(result.stderr, b"enabled\n" if not expected and not mode else b"")

    @unittest.skipUnless(sys.platform == "darwin", "requires the macOS SDK")
    def test_build_and_keyboard(self):
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run(["bash", str(DIR / "build.sh"), directory], check=True, timeout=150)
            contents = Path(directory) / "OPDDesktop.app/Contents"
            info = plistlib.loads((contents / "Info.plist").read_bytes())
            self.assertEqual(info["CFBundleIdentifier"], "local.opd2515.opd-desktop")
            icon = (contents / "Resources" / info["CFBundleIconFile"]).with_suffix(".icns")
            self.assertEqual(icon.read_bytes()[:4], b"icns")
            images = Path(directory) / "verify.iconset"
            subprocess.run(["iconutil", "-c", "iconset", str(icon), "-o", str(images)],
                           check=True, timeout=15)
            for size in (16, 32, 128, 256, 512):
                for suffix, scale in (("", 1), ("@2x", 2)):
                    data = (images / f"icon_{size}x{size}{suffix}.png").read_bytes()
                    self.assertEqual(int.from_bytes(data[16:20], "big"), size * scale)
                    self.assertEqual(int.from_bytes(data[20:24], "big"), size * scale)


if __name__ == "__main__":
    unittest.main()
