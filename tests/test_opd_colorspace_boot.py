#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host Gate C tests for tools/tablet/opd-colorspace-boot.sh and install-opd-colorspace.sh."""
from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOOT_SH = ROOT / "tools/tablet/opd-colorspace-boot.sh"
INSTALL_SH = ROOT / "tools/tablet/install-opd-colorspace.sh"
POSIX_SH = ("/bin/sh",)


class OpdColorspaceBootTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = Path(self._tmp.name)

    def _run_boot(
        self,
        responses: list[tuple[int, str]],
        *,
        console_uid: int = 501,
        settle_s: int = 1,
    ) -> tuple[subprocess.CompletedProcess[str], list[list[str]]]:
        """Run opd-colorspace-boot.sh with stubbed system commands (zero sleeps)."""
        calls_file = self.dir / "calls.jsonl"
        resp_file = self.dir / "responses.json"
        idx_file = self.dir / "resp_idx.txt"
        resp_file.write_text(json.dumps(responses), encoding="utf-8")
        idx_file.write_text("0", encoding="utf-8")

        fake_bin = self.dir / "fakebin"
        fake_bin.mkdir(exist_ok=True)

        def mk_fake(name: str, body: str) -> Path:
            p = fake_bin / name
            p.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8")
            p.chmod(0o755)
            return p

        mk_fake("date", "echo '2027-01-02 11:00:00'")
        mk_fake("sleep", "exit 0")
        mk_fake("stat", f"echo {console_uid}")
        mk_fake("pgrep", "exit 0")
        mk_fake("grep", "exec /usr/bin/grep \"$@\"" if Path("/usr/bin/grep").exists() else "exec grep \"$@\"")

        fake_launchctl = mk_fake(
            "launchctl",
            f"""
if [ "$1" = "print" ]; then
    exit 0
fi
if [ "$1" = "asuser" ]; then
    uid="$2"
    shift 2
    OPD_FAKE_ASUSER_UID="$uid" exec "$@"
fi
exit 9
""".strip(),
        )

        fake_cs = self.dir / "fake-opd-colorspace"
        fake_cs.write_text(
            f"""#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

calls = Path({str(calls_file)!r})
resp_path = Path({str(resp_file)!r})
idx_path = Path({str(idx_file)!r})

entry = [os.environ.get("OPD_FAKE_ASUSER_UID", ""), *sys.argv[1:]]
with calls.open("a", encoding="utf-8") as f:
    f.write(json.dumps(entry) + "\\n")

resps = json.loads(resp_path.read_text(encoding="utf-8"))
idx = int(idx_path.read_text(encoding="utf-8"))
if idx < len(resps):
    rc, out = resps[idx]
    idx_path.write_text(str(idx + 1), encoding="utf-8")
else:
    rc, out = resps[-1]
if out:
    print(out)
sys.exit(rc)
""",
            encoding="utf-8",
        )
        fake_cs.chmod(0o755)

        # Rewrite hardcoded macOS system tool paths in a temporary copy so production
        # retains absolute paths while Gate C exercises the real boot script end-to-end.
        script_src = BOOT_SH.read_text(encoding="utf-8")
        for orig, repl in [
            ("/bin/date", str(fake_bin / "date")),
            ("/bin/sleep", str(fake_bin / "sleep")),
            ("/bin/launchctl", str(fake_launchctl)),
            ("/usr/bin/stat", str(fake_bin / "stat")),
            ("/usr/bin/pgrep", str(fake_bin / "pgrep")),
            ("/usr/bin/grep", str(fake_bin / "grep")),
        ]:
            script_src = script_src.replace(orig, repl)
        patched = self.dir / "opd-colorspace-boot-test.sh"
        patched.write_text(script_src, encoding="utf-8")
        patched.chmod(0o755)

        env = os.environ.copy()
        env["OPD_CS_BIN"] = str(fake_cs)
        env["OPD_CS_UID"] = "501"
        env["OPD_CS_TIMEOUT_S"] = "5"
        env["OPD_CS_SETTLE_S"] = str(settle_s)
        proc = subprocess.run(
            [*POSIX_SH, str(patched)],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
        )
        calls: list[list[str]] = []
        if calls_file.is_file():
            for line in calls_file.read_text(encoding="utf-8").splitlines():
                if line.strip():
                    calls.append(json.loads(line))
        return proc, calls

    def test_shell_syntax(self) -> None:
        r1 = subprocess.run(["sh", "-n", str(BOOT_SH)], capture_output=True, text=True)
        self.assertEqual(r1.returncode, 0, r1.stderr)
        r2 = subprocess.run(["bash", "-n", str(INSTALL_SH)], capture_output=True, text=True)
        self.assertEqual(r2.returncode, 0, r2.stderr)

    def test_named_display_p3_passes_uid_and_succeeds(self) -> None:
        proc, calls = self._run_boot(
            [
                (0, "did=1 ok=1 cs_name=kCGColorSpaceDisplayP3"),
                (0, "did=1 cs_name=kCGColorSpaceDisplayP3"),
            ],
            console_uid=501,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(
            calls,
            [
                ["501", "--uid", "501", "ensure"],
                ["501", "--uid", "501", "status"],
            ],
        )

    def test_custom_icc_preserved_across_boot_and_settle(self) -> None:
        custom = "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-ColorOS.icc"
        proc, calls = self._run_boot(
            [
                (0, f"did=1 unchanged cs_name=(null) custom_profile={custom}"),
                (0, f"did=1 cs_name=(null) custom_profile={custom}"),
            ],
            console_uid=502,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(
            calls,
            [
                ["502", "--uid", "502", "ensure"],
                ["502", "--uid", "502", "status"],
            ],
        )

    def test_post_settle_pending_custom_icc_triggers_recovery(self) -> None:
        custom = "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-ColorOS.icc"
        proc, calls = self._run_boot(
            [
                (0, f"did=1 ok=1 cs_name=(null) custom_profile={custom}"),
                (0, f"did=1 cs_name=kCGColorSpaceDisplayP3 custom_profile_pending={custom}"),
                (0, f"did=1 ok=1 cs_name=(null) custom_profile={custom}"),
            ],
            console_uid=501,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(
            calls,
            [
                ["501", "--uid", "501", "ensure"],
                ["501", "--uid", "501", "status"],
                ["501", "--uid", "501", "ensure"],
            ],
        )

    def test_unnamed_synthetic_edid_without_custom_profile_is_rejected(self) -> None:
        proc, calls = self._run_boot(
            [(0, "did=1 cs_name=(null)")],
            console_uid=501,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(len(calls), 15)

    def test_relative_custom_profile_path_is_rejected(self) -> None:
        proc, calls = self._run_boot(
            [(0, "did=1 cs_name=(null) custom_profile=relative.icc")],
            console_uid=501,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(len(calls), 15)

    def test_empty_cs_name_is_rejected(self) -> None:
        proc, calls = self._run_boot(
            [(0, "did=1 cs_name=")],
            console_uid=501,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(len(calls), 15)

    def test_custom_profile_path_with_spaces_succeeds(self) -> None:
        custom = "/Library/ColorSync/Profiles/My Custom ColorOS Profile.icc"
        proc, calls = self._run_boot(
            [
                (0, f"did=1 unchanged cs_name=(null) custom_profile={custom}"),
                (0, f"did=1 cs_name=(null) custom_profile={custom}"),
            ],
            console_uid=501,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(len(calls), 2)

    def test_post_settle_nonzero_status_rc_triggers_recovery(self) -> None:
        proc, calls = self._run_boot(
            [
                (0, "did=1 ok=1 cs_name=kCGColorSpaceDisplayP3"),
                (1, "did=1 cs_name=kCGColorSpaceDisplayP3"),
                (0, "did=1 ok=1 cs_name=kCGColorSpaceDisplayP3"),
            ],
            console_uid=501,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(
            calls,
            [
                ["501", "--uid", "501", "ensure"],
                ["501", "--uid", "501", "status"],
                ["501", "--uid", "501", "ensure"],
            ],
        )

    def test_post_settle_recovery_failure_exits_nonzero(self) -> None:
        custom = "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-ColorOS.icc"
        proc, calls = self._run_boot(
            [
                (0, f"did=1 ok=1 cs_name=(null) custom_profile={custom}"),
                (0, f"did=1 cs_name=(null) custom_profile_pending={custom}"),
                (1, f"did=1 ok=1 cs_name=(null) custom_profile_pending={custom}"),
            ],
            console_uid=501,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(len(calls), 3)

    def test_install_script_status_checks_pass_uid(self) -> None:
        src = INSTALL_SH.read_text(encoding="utf-8")
        # Every `launchctl asuser <uid> ... opd-colorspace ... status` call should pass --uid
        asuser_lines = [ln.strip() for ln in src.splitlines() if "launchctl asuser" in ln and "status" in ln]
        self.assertGreaterEqual(len(asuser_lines), 2, "expected local and remote deploy status checks")
        for ln in asuser_lines:
            self.assertRegex(ln, r"--uid\s+(\$|\d)", f"missing --uid in install status check: {ln}")


if __name__ == "__main__":
    unittest.main()
