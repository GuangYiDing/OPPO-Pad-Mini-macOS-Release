#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host Gate C tests for the optional external-keyboard Fn+grave -> Esc helper."""
from __future__ import annotations

import json
import os
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL_DIR = ROOT / "tools/tablet/opd-keyboard-fn-esc"
INSTALL_SH = TOOL_DIR / "install.sh"
AGENT_SH = TOOL_DIR / "opd-keyboard-fn-esc.sh"
PLIST_SRC = TOOL_DIR / "org.unixnu.opd-keyboard-fn-esc.plist"

LABEL = "org.unixnu.opd-keyboard-fn-esc"
SRC_DEC = 0xC00000223
DST_DEC = 0x700000029

FAKE_HIDUTIL = r"""#!/usr/bin/env python3
import json
import os
import re
import sys
from pathlib import Path

state_path = Path(os.environ["FAKE_HIDUTIL_STATE"])
call_log = Path(os.environ["FAKE_HIDUTIL_CALLS"])
present = os.environ.get("FAKE_HIDUTIL_PRESENT", "1") == "1"

def load_state():
    if state_path.is_file():
        return json.loads(state_path.read_text(encoding="utf-8"))
    return {"devices": {}}

def save_state(state):
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")

def log_call(args):
    with call_log.open("a", encoding="utf-8") as f:
        f.write(json.dumps(args) + "\n")

def device_key(match_json):
    vid = re.search(r'"VendorID"\s*:\s*(0x[0-9a-fA-F]+|\d+)', match_json)
    pid = re.search(r'"ProductID"\s*:\s*(0x[0-9a-fA-F]+|\d+)', match_json)
    if not vid or not pid:
        return None
    vid_raw, pid_raw = vid.group(1), pid.group(1)
    vid_key = vid_raw.lower() if vid_raw.lower().startswith("0x") else hex(int(vid_raw))
    pid_key = pid_raw.lower() if pid_raw.lower().startswith("0x") else hex(int(pid_raw))
    return f"{vid_key}:{pid_key}"

args = sys.argv[1:]
log_call(args)
state = load_state()

if args and args[0] == "list":
    if present:
        print("VendorID ProductID LocationID UsagePage Usage RegistryID Transport Class Product UserClass Built-In")
        print("0x21ce   0xb907    0x17b622c8 1         6     0x10000132a Bluetooth Low Energy AppleUserHIDEventService COOSTART-OP8.8 AppleUserHIDEventDriver 0")
    else:
        print("VendorID ProductID LocationID UsagePage Usage RegistryID Transport Class Product UserClass Built-In")
        print("0x627    0x1       0x0        1         6     0x1000002b3 USB AppleUserHIDEventService OPD2515 Virtual Keyboard AppleUserHIDEventDriver 0")
    sys.exit(0)

if len(args) >= 5 and args[0] == "property":
    match = args[2]
    dk = device_key(match)
    if args[3] == "--get":
        key_name = args[4]
        if key_name != "UserKeyMapping":
            sys.exit(2)
        mapping = state["devices"].get(dk)
        if mapping:
            if os.environ.get("FAKE_HIDUTIL_GET_HEX") == "1":
                dst_display = hex(mapping["dst"])
                src_display = hex(mapping["src"])
            else:
                dst_display = mapping["dst"]
                src_display = mapping["src"]
            print("RegistryID  Key                   Value")
            print("10000132d   UserKeyMapping   (")
            print("        {")
            print(f"        HIDKeyboardModifierMappingDst = {dst_display};")
            print(f"        HIDKeyboardModifierMappingSrc = {src_display};")
            print("    }")
            print(")")
        else:
            print("RegistryID  Key                   Value")
            print("10000132d   UserKeyMapping   (null)")
        sys.exit(0)

    if args[3] == "--set":
        value = json.loads(args[4])
        mappings = value.get("UserKeyMapping", [])
        if not mappings:
            state["devices"].pop(dk, None)
        else:
            mapping = mappings[0]
            state["devices"][dk] = {
                "src": mapping["HIDKeyboardModifierMappingSrc"],
                "dst": mapping["HIDKeyboardModifierMappingDst"],
            }
        save_state(state)
        sys.exit(0)

sys.exit(2)
"""

FAKE_LAUNCHCTL = r"""#!/usr/bin/env python3
import os
import sys
from pathlib import Path

log = Path(os.environ["FAKE_LAUNCHCTL_LOG"])
with log.open("a", encoding="utf-8") as f:
    f.write(" ".join(sys.argv[1:]) + "\n")
sys.exit(0)
"""

FAKE_PLUTIL = r"""#!/usr/bin/env python3
import plistlib
import sys
from pathlib import Path

args = sys.argv[1:]
if len(args) >= 2 and args[0] == "-lint":
    plistlib.loads(Path(args[1]).read_bytes())
    print(args[1] + ": OK")
    sys.exit(0)
sys.exit(2)
"""


class KeyboardEscInstallTests(unittest.TestCase):
    def setUp(self) -> None:
        if os.geteuid() == 0:
            self.skipTest("do not run installer tests as root against real paths")
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.root = self.tmp / "root"
        self.bin_dir = self.tmp / "bin"
        self.root.mkdir(parents=True)
        self.bin_dir.mkdir()

        self.state = self.tmp / "hidutil-state.json"
        self.calls = self.tmp / "hidutil-calls.jsonl"
        self.launch_log = self.tmp / "launchctl.log"
        self.state.write_text(json.dumps({"devices": {}}), encoding="utf-8")

        self._write_tool("hidutil", FAKE_HIDUTIL)
        self._write_tool("launchctl", FAKE_LAUNCHCTL)
        self._write_tool("plutil", FAKE_PLUTIL)

        self.plist_dst = self.root / "Library/LaunchAgents" / f"{LABEL}.plist"
        self.bin_dst = self.root / "usr/local/libexec/opd-keyboard-fn-esc"

        self.base_env = os.environ.copy()
        self.base_env.update({
            "OPD_KEYBOARD_ESC_TEST_ROOT": str(self.root),
            "OPD_KEYBOARD_ESC_TEST_BIN": str(self.bin_dir),
            "OPD_KEYBOARD_ESC_TEST_UID": "501",
            "FAKE_HIDUTIL_STATE": str(self.state),
            "FAKE_HIDUTIL_CALLS": str(self.calls),
            "FAKE_LAUNCHCTL_LOG": str(self.launch_log),
            "OPD_KEYBOARD_ESC_HIDUTIL": str(self.bin_dir / "hidutil"),
            "PATH": f"{self.bin_dir}:{self.base_env.get('PATH', '')}",
        })

    def _write_tool(self, name: str, content: str) -> None:
        path = self.bin_dir / name
        path.write_text(content, encoding="utf-8")
        path.chmod(0o755)

    def _run(self, script: Path, *args: str, env_extra: dict[str, str] | None = None):
        env = self.base_env.copy()
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(script), *args],
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )

    def _hidutil_calls(self) -> list[list[str]]:
        if not self.calls.is_file():
            return []
        return [json.loads(line) for line in self.calls.read_text().splitlines() if line]

    def test_install_copies_files_validates_plist_and_bootstraps(self) -> None:
        result = self._run(INSTALL_SH, "install")
        self.assertEqual(result.returncode, 0, result.stderr)

        self.assertTrue(self.bin_dst.is_file())
        self.assertTrue(self.plist_dst.is_file())
        self.assertEqual(self.bin_dst.stat().st_mode & 0o777, 0o755)
        self.assertEqual(self.plist_dst.stat().st_mode & 0o777, 0o644)

        plist = plistlib.loads(self.plist_dst.read_bytes())
        self.assertEqual(plist["Label"], LABEL)
        self.assertEqual(plist["ProgramArguments"], ["/usr/local/libexec/opd-keyboard-fn-esc"])
        self.assertTrue(plist["RunAtLoad"])
        self.assertEqual(plist["StartInterval"], 15)
        self.assertEqual(plist["LimitLoadToSessionType"], ["Aqua", "LoginWindow"])

        launch_calls = self.launch_log.read_text().splitlines()
        self.assertTrue(any("bootout gui/501/" in line for line in launch_calls))
        self.assertTrue(any(f"bootstrap gui/501 {self.plist_dst}" in line for line in launch_calls))

    def test_apply_sets_independent_hid_usage_mapping(self) -> None:
        self._run(INSTALL_SH, "install")
        result = self._run(self.bin_dst, "apply")
        self.assertEqual(result.returncode, 0, result.stderr)

        set_calls = [args for args in self._hidutil_calls() if args[:2] == ["property", "--matching"] and "--set" in args]
        self.assertEqual(len(set_calls), 1)
        set_json = json.loads(set_calls[0][-1])
        mapping = set_json["UserKeyMapping"][0]
        self.assertEqual(mapping["HIDKeyboardModifierMappingSrc"], SRC_DEC)
        self.assertEqual(mapping["HIDKeyboardModifierMappingDst"], DST_DEC)
        self.assertEqual(mapping["HIDKeyboardModifierMappingSrc"], 0xC00000223)
        self.assertEqual(mapping["HIDKeyboardModifierMappingDst"], 0x700000029)

        saved = json.loads(self.state.read_text())
        self.assertEqual(saved["devices"]["0x21ce:0xb907"]["src"], SRC_DEC)

    def test_apply_is_idempotent_when_mapping_present(self) -> None:
        self._run(INSTALL_SH, "install")
        first = self._run(self.bin_dst, "apply")
        self.assertEqual(first.returncode, 0, first.stderr)
        second = self._run(self.bin_dst, "apply")
        self.assertEqual(second.returncode, 0, second.stderr)

        set_calls = [args for args in self._hidutil_calls() if "--set" in args]
        self.assertEqual(len(set_calls), 1, "mapping should be rewritten only when missing")

    def test_existing_hexadecimal_mapping_is_recognized(self) -> None:
        self._run(INSTALL_SH, "install")
        first = self._run(self.bin_dst, "apply")
        self.assertEqual(first.returncode, 0, first.stderr)

        second = self._run(
            self.bin_dst,
            "apply",
            env_extra={"FAKE_HIDUTIL_GET_HEX": "1"},
        )
        self.assertEqual(second.returncode, 0, second.stderr)
        set_calls = [args for args in self._hidutil_calls() if "--set" in args]
        self.assertEqual(len(set_calls), 1)

    def test_absent_device_is_silent_noop(self) -> None:
        self._run(INSTALL_SH, "install")
        result = self._run(self.bin_dst, "apply", env_extra={"FAKE_HIDUTIL_PRESENT": "0"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "")
        set_calls = [args for args in self._hidutil_calls() if "--set" in args]
        self.assertEqual(set_calls, [])

    def test_remove_unloads_deletes_files_and_clears_mapping(self) -> None:
        self._run(INSTALL_SH, "install")
        self._run(self.bin_dst, "apply")
        result = self._run(INSTALL_SH, "remove")
        self.assertEqual(result.returncode, 0, result.stderr)

        self.assertFalse(self.plist_dst.exists())
        self.assertFalse(self.bin_dst.exists())
        launch_calls = self.launch_log.read_text().splitlines()
        self.assertTrue(any("bootout gui/501/" in line for line in launch_calls))

        clear_calls = [
            args for args in self._hidutil_calls()
            if "--set" in args and json.loads(args[-1]).get("UserKeyMapping") == []
        ]
        self.assertEqual(len(clear_calls), 1)
        saved = json.loads(self.state.read_text())
        self.assertNotIn("0x21ce:0xb907", saved["devices"])

    def test_unknown_command_fails_without_side_effects(self) -> None:
        result = self._run(INSTALL_SH, "bogus")
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.plist_dst.exists())

    def test_multi_entry_and_malformed_hidutil_output(self) -> None:
        self._run(INSTALL_SH, "install")
        stub = self.bin_dir / "stub_hidutil"
        set_log = self.tmp / "stub-set.log"
        stub.write_text(
            "#!/bin/sh\n"
            "if [ \"$1\" = \"list\" ]; then\n"
            "  echo '0x21ce 0xb907 0x1 0x6 Keyboard'\n"
            "  exit 0\n"
            "fi\n"
            "if [ \"$4\" = \"--get\" ]; then\n"
            "  printf '%s\\n' \"$STUB_GET_OUT\"\n"
            "  exit 0\n"
            "fi\n"
            "echo \"$*\" >> \"$STUB_SET_LOG\"\n",
            encoding="utf-8",
        )
        stub.chmod(0o755)
        # 1) Another mapping first, target mapping second -> must recognize and NOT overwrite
        multi = (
            "(\n"
            "    {\n"
            "        HIDKeyboardModifierMappingDst = 30064771129;\n"
            "        HIDKeyboardModifierMappingSrc = 30064771128;\n"
            "    },\n"
            "    {\n"
            f"        HIDKeyboardModifierMappingDst = {DST_DEC};\n"
            f"        HIDKeyboardModifierMappingSrc = {SRC_DEC};\n"
            "    }\n"
            ")\n"
        )
        r1 = self._run(
            self.bin_dst,
            "apply",
            env_extra={
                "OPD_KEYBOARD_ESC_HIDUTIL": str(stub),
                "STUB_GET_OUT": multi,
                "STUB_SET_LOG": str(set_log),
            },
        )
        self.assertEqual(r1.returncode, 0, r1.stderr)
        self.assertFalse(set_log.exists(), "must not overwrite multi-entry UserKeyMapping when target pair is already present")

        # 2) Malformed non-numeric value -> must not crash under set -u arithmetic, should fall back to --set
        malformed = "(\n    {\n        HIDKeyboardModifierMappingSrc = not_a_number;\n        HIDKeyboardModifierMappingDst = bogus;\n    }\n)\n"
        r2 = self._run(
            self.bin_dst,
            "apply",
            env_extra={
                "OPD_KEYBOARD_ESC_HIDUTIL": str(stub),
                "STUB_GET_OUT": malformed,
                "STUB_SET_LOG": str(set_log),
            },
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertTrue(set_log.exists() and "--set" in set_log.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
