#!/usr/bin/env python3
"""Automated unit & SIGKILL fail-safe watchdog tests for `opd-linkd` (docs/38 PL2.1 & PL3.1).

Compiles production OPDPhoneLinkCore.swift + OPDLinkDaemonSystem.swift + main.swift,
runs a real opd-linkd Unix socket daemon with mock network backend, and verifies:
  1. Atomic wifi_join / wifi_restore / proxy_apply / proxy_clear / utun_start / utun_stop
  2. Client SIGKILL triggers automatic proxy_clear + utun_stop rollback in < 1.0s!
"""

from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CORE_SWIFT = ROOT / "tools/tablet/OPDTouchControl/PhoneLink/OPDPhoneLinkCore.swift"
DAEMON_SYS_SWIFT = ROOT / "tools/tablet/OPDLinkDaemon/OPDLinkDaemonSystem.swift"
DAEMON_MAIN_SWIFT = ROOT / "tools/tablet/OPDLinkDaemon/main.swift"


def rpc_call(sock_path: str, payload: dict) -> dict:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(3.0)
        s.connect(sock_path)
        s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        data = b""
        while b"\n" not in data:
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
        return json.loads(data.split(b"\n", 1)[0].decode("utf-8"))


class TestOpdLinkDaemon(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if sys.platform != "darwin":
            raise unittest.SkipTest("opd-linkd tests require macOS")
        cls._td = tempfile.TemporaryDirectory(prefix="opd-linkd-test-")
        cls.tmp = Path(cls._td.name)
        cls.bin_path = cls.tmp / "opd-linkd"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        cmd = [
            "swiftc", "-parse-as-library", "-O",
            "-sdk", sdk,
            str(CORE_SWIFT),
            str(DAEMON_SYS_SWIFT),
            str(DAEMON_MAIN_SWIFT),
            "-framework", "Foundation",
            "-framework", "Security",
            "-framework", "SystemConfiguration",
            "-framework", "CoreWLAN",
            "-o", str(cls.bin_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"failed to compile opd-linkd:\n{res.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        if hasattr(cls, "_td"):
            cls._td.cleanup()

    def _start_daemon(self, name: str, extra_args: list[str] | None = None):
        # Keep Unix socket path short (<104 bytes on macOS)
        sock_dir = Path(tempfile.mkdtemp(prefix="ol-", dir="/tmp"))
        sock_path = str(sock_dir / f"{name}.sock")
        mock_state = str(sock_dir / f"{name}.json")
        argv = [str(self.bin_path), "daemon", "--socket", sock_path, "--mock-state", mock_state]
        if extra_args:
            argv.extend(extra_args)
        proc = subprocess.Popen(
            argv,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            if Path(sock_path).exists():
                try:
                    st = rpc_call(sock_path, {"cmd": "status"})
                    if st.get("ok"):
                        return proc, sock_path, mock_state, sock_dir
                except Exception:
                    pass
            time.sleep(0.05)
        proc.terminate()
        raise RuntimeError(f"opd-linkd failed to start on {sock_path}")

    def _stop_daemon(self, proc: subprocess.Popen, sock_dir: Path) -> None:
        proc.terminate()
        try:
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)
        if proc.stdout:
            proc.stdout.close()
        if proc.stderr:
            proc.stderr.close()
        for p in sock_dir.glob("*"):
            p.unlink(missing_ok=True)
        sock_dir.rmdir()

    def test_01_lifecycle_join_proxy_utun_restore(self) -> None:
        proc, sock_path, mock_state, sock_dir = self._start_daemon("life")
        try:
            # Keep a persistent client socket open during normal operations
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as keep:
                keep.connect(sock_path)
                keep.sendall(b'{"cmd":"heartbeat"}\n')
                keep.recv(4096)

                r1 = rpc_call(sock_path, {"cmd": "wifi_join", "ssid": "AndroidShare_OPD", "psk": "pass1234"})
                self.assertTrue(r1["ok"], r1)
                self.assertEqual(r1["status"]["activeHotspotSSID"], "AndroidShare_OPD")
                self.assertEqual(r1["status"]["savedWifiSSID"], "HomeWiFi-5G")

                r2 = rpc_call(sock_path, {
                    "cmd": "proxy_apply",
                    "http_host": "192.168.43.1",
                    "http_port": 10809,
                    "socks_host": "192.168.43.1",
                    "socks_port": 10808,
                })
                self.assertTrue(r2["ok"], r2)
                self.assertTrue(r2["status"]["proxyActive"])

                r3 = rpc_call(sock_path, {"cmd": "utun_start", "socks_addr": "192.168.43.1:10808", "gw": "192.168.43.1"})
                self.assertTrue(r3["ok"], r3)
                self.assertTrue(r3["status"]["utunActive"])
                self.assertEqual(r3["status"]["utunInterface"], "utun99")

                r4 = rpc_call(sock_path, {"cmd": "utun_stop"})
                self.assertTrue(r4["ok"], r4)
                self.assertFalse(r4["status"]["utunActive"])

                r5 = rpc_call(sock_path, {"cmd": "proxy_clear"})
                self.assertTrue(r5["ok"], r5)
                self.assertFalse(r5["status"]["proxyActive"])

                r6 = rpc_call(sock_path, {"cmd": "wifi_restore"})
                self.assertTrue(r6["ok"], r6)
                self.assertIsNone(r6["status"].get("activeHotspotSSID"))

            state = json.loads(Path(mock_state).read_text())
            self.assertFalse(state["proxyActive"])
            self.assertFalse(state["utunActive"])
            self.assertEqual(state["ssid"], "HomeWiFi-5G")
        finally:
            self._stop_daemon(proc, sock_dir)

    def test_02_sigkill_watchdog_rollback_under_1s(self) -> None:
        proc, sock_path, mock_state, sock_dir = self._start_daemon("wdog")
        try:
            # Spawn an isolated client process that holds the keepalive socket, enables proxy + utun, and hangs
            holder_code = f"""
import json, socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect({sock_path!r})
def req(obj):
    s.sendall((json.dumps(obj) + "\\n").encode())
    buf = b""
    while b"\\n" not in buf:
        buf += s.recv(4096)
    return json.loads(buf.split(b"\\n", 1)[0])
assert req({{"cmd":"wifi_join","ssid":"AndroidShare_Crash","psk":"12345678"}})["ok"]
assert req({{"cmd":"proxy_apply","http_host":"192.168.43.1","http_port":10809,"socks_host":"192.168.43.1","socks_port":10808}})["ok"]
assert req({{"cmd":"utun_start","socks_addr":"192.168.43.1:10808","gw":"192.168.43.1"}})["ok"]
print("ARMED", flush=True)
time.sleep(60)
"""
            holder = subprocess.Popen(
                [sys.executable, "-c", holder_code],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            line = holder.stdout.readline().strip()
            if line != "ARMED":
                err_txt = holder.stderr.read() if holder.stderr else ""
                self.fail(f"holder did not arm (line={line!r}): {err_txt}")

            # Verify both proxy and utun are active before crash
            before = json.loads(Path(mock_state).read_text())
            self.assertTrue(before["proxyActive"])
            self.assertTrue(before["utunActive"])

            # Hard-kill client with SIGKILL and measure watchdog rollback latency!
            t0 = time.monotonic()
            os.kill(holder.pid, signal.SIGKILL)
            holder.wait(timeout=2.0)
            if holder.stdout:
                holder.stdout.close()
            if holder.stderr:
                holder.stderr.close()

            recovered = False
            elapsed = 999.0
            while time.monotonic() - t0 < 1.0:
                st = json.loads(Path(mock_state).read_text())
                if not st["proxyActive"] and not st["utunActive"]:
                    elapsed = time.monotonic() - t0
                    recovered = True
                    break
                time.sleep(0.02)

            self.assertTrue(recovered, f"Watchdog failed to roll back proxy/utun within 1.0s! state={Path(mock_state).read_text()}")
            self.assertLess(elapsed, 1.0)

            after_rpc = rpc_call(sock_path, {"cmd": "status"})
            self.assertTrue(after_rpc["ok"])
            self.assertFalse(after_rpc["status"]["proxyActive"])
            self.assertFalse(after_rpc["status"]["utunActive"])
            self.assertGreaterEqual(after_rpc["status"]["watchdogRecoveries"], 1)

            # Verify SIGKILL watchdog ALSO restored Wi-Fi instead of leaving tablet on dead hotspot
            final_st = json.loads(Path(mock_state).read_text())
            self.assertEqual(final_st["ssid"], "HomeWiFi-5G")
            self.assertTrue(any(ev.startswith("wifi_restore:") for ev in final_st["events"]), final_st["events"])
        finally:
            self._stop_daemon(proc, sock_dir)

    def test_03_redacted_ssid_macos27_no_self_teardown_and_clean_boot(self) -> None:
        proc, sock_path, mock_state, sock_dir = self._start_daemon("redact", extra_args=["--mock-redacted-ssid"])
        try:
            # Verify clean startup did NOT wipe user proxy when no crash sentinel existed
            boot_st = json.loads(Path(mock_state).read_text())
            self.assertNotIn("proxy_clear", boot_st["events"])

            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as keep:
                keep.connect(sock_path)
                keep.sendall(b'{"cmd":"heartbeat"}\n')
                keep.recv(4096)

                r1 = rpc_call(sock_path, {"cmd": "wifi_join", "ssid": "AndroidShare_27", "psk": "pass1234"})
                self.assertTrue(r1["ok"], r1)
                self.assertIsNone(r1["status"].get("savedWifiSSID"))

                r2 = rpc_call(sock_path, {
                    "cmd": "proxy_apply",
                    "http_host": "192.168.43.1",
                    "http_port": 10809,
                    "socks_host": "192.168.43.1",
                    "socks_port": 10808,
                })
                self.assertTrue(r2["ok"], r2)
                self.assertTrue(r2["status"]["proxyActive"])

                r3 = rpc_call(sock_path, {"cmd": "proxy_clear"})
                self.assertTrue(r3["ok"], r3)
                r4 = rpc_call(sock_path, {"cmd": "wifi_restore"})
                self.assertTrue(r4["ok"], r4)
                final_st = json.loads(Path(mock_state).read_text())
                self.assertEqual(final_st["ssid"], "HomeWiFi-5G")
        finally:
            self._stop_daemon(proc, sock_dir)


if __name__ == "__main__":
    unittest.main()
