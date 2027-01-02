#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end Mac host closed-loop unit test for OPD2515 OTA pipeline:
  - Builds a synthetic Android boot.img v0 (real FAT32 payload ramdisk)
  - Runs scripts/build_ota_manifest.py with an ephemeral Ed25519 keypair + --pack-opdpkg
  - Compiles & runs real tools/tablet/OPDUpdater (`opd-updater`) against a REAL
    FAT32 mock unixnu_esp.img (mounted via hdiutil + verified by fsck_msdos -n!)
  - Exercises:
      1. Ed25519 signature rejection on tampered manifest.json
      2. Breaking-change gate rejection (ramdisk boot, missing firmware, vroot mismatch)
      3. Differential stage-next -> IDENTITY.BIN / scratch-data.img / kernel-stable* 100% intact
      4. Boot Guard auto-rollback -> commit-pending keeps old companion app & records rollback
      5. Healthy canary boot -> commit-pending atomically swaps companion app
      6. promote-stable -> copies next -> stable, sets default="macos-stable", fsck_msdos -n OK
      7. rollback -> restores default="macos-stable"
"""
from __future__ import annotations

import fcntl
import hashlib
import json
import os
import plistlib
import shutil
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from pathlib import Path

RELEASE_ROOT = Path(__file__).resolve().parents[1]
UPDATER_DIR = RELEASE_ROOT / "tools" / "tablet" / "OPDUpdater"
BUILD_MANIFEST_PY = RELEASE_ROOT / "scripts" / "build_ota_manifest.py"
TMPL_TOML = RELEASE_ROOT / "board" / "opd2515" / "configs" / "unixnu.toml.template"


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _hdiutil_attach(img_path: Path, extra_args: list[str]) -> str:
    raw = subprocess.check_output(
        [
            "/usr/bin/hdiutil",
            "attach",
            "-noverify",
            "-imagekey",
            "diskimage-class=CRawDiskImage",
            "-plist",
            *extra_args,
            str(img_path),
        ]
    )
    info = plistlib.loads(raw)
    for ent in info.get("system-entities", []):
        dev = ent.get("dev-entry", "")
        if dev.startswith("/dev/disk"):
            return dev
    raise RuntimeError(f"hdiutil attach returned no /dev/disk entry for {img_path}")


def _hdiutil_detach(dev: str) -> None:
    r = subprocess.run(["/usr/bin/hdiutil", "detach", "-quiet", dev], check=False)
    if r.returncode != 0:
        subprocess.run(["/usr/bin/hdiutil", "detach", "-force", "-quiet", dev], check=False)


def _mtools_env() -> dict[str, str]:
    """Use a UTF-8 locale for mtools subprocesses on macOS (Issue #340: mtools 4.0.51 + LC_ALL=C)."""
    sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
    import ota_toolchain as otc  # noqa: E402
    return otc.mtools_subprocess_env()


_MFORMAT_HEALTH_CACHE: dict[tuple[str, str], bool] = {}


def make_fat32_image(img_path: Path, size_mib: int, files: dict[str, bytes]) -> None:
    """Create a real FAT32 disk image populated with `files` (using mtools if healthy, else native hdiutil+newfs_msdos)."""
    mformat_bin = shutil.which("mformat")
    has_mtools = bool(mformat_bin and shutil.which("mmd") and shutil.which("mcopy"))
    mt_env = _mtools_env() if has_mtools else None
    if has_mtools and mt_env is not None:
        cache_key = (str(mformat_bin), mt_env.get("LC_ALL", ""))
        if cache_key not in _MFORMAT_HEALTH_CACHE:
            sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
            import ota_toolchain as otc  # noqa: E402
            ok, _detail = otc.probe_mformat_healthy(mformat_bin, env=mt_env)
            _MFORMAT_HEALTH_CACHE[cache_key] = ok
        if not _MFORMAT_HEALTH_CACHE[cache_key]:
            has_mtools = False
    # macOS newfs_msdos -F 32 enforces the FAT32 minimum cluster count (>= 65,525 clusters, ~33 MiB).
    effective_mib = size_mib if has_mtools else max(size_mib, 36)
    img_path.write_bytes(b"\x00" * (effective_mib * 1024 * 1024))
    if has_mtools:
        subprocess.run(["mformat", "-i", str(img_path), "-F", "-v", "UNIXNU_ESP", "::"], env=mt_env, check=True)
        created_dirs: set[str] = set()
        for rel, data in files.items():
            parts = rel.strip("/").split("/")
            cur = ""
            for d in parts[:-1]:
                cur = f"{cur}/{d}" if cur else d
                if cur not in created_dirs:
                    subprocess.run(["mmd", "-i", str(img_path), f"::/{cur}"], env=mt_env, check=True)
                    created_dirs.add(cur)
            with tempfile.NamedTemporaryFile(delete=False) as tf:
                tf.write(data)
                tmp_name = tf.name
            try:
                subprocess.run(["mcopy", "-o", "-i", str(img_path), tmp_name, f"::/{rel}"], env=mt_env, check=True)
            finally:
                os.unlink(tmp_name)
        return

    # macOS native fallback via CRawDiskImage + newfs_msdos + FSKit-compatible hdiutil -mountpoint
    attach = _hdiutil_attach(img_path, ["-nomount"])
    try:
        raw = attach.replace("/dev/disk", "/dev/rdisk")
        subprocess.run(["/sbin/newfs_msdos", "-F", "32", "-v", "UNIXNU_ESP", raw], check=True)
    finally:
        _hdiutil_detach(attach)

    with tempfile.TemporaryDirectory(prefix="opd-fat32-mk-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-nobrowse", "-mountpoint", mnt])
        try:
            for rel, data in files.items():
                dst = Path(mnt) / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
            os.sync()
        finally:
            _hdiutil_detach(mnt_dev)


def make_synthetic_boot_img(out_path: Path, payloads: dict[str, bytes], kernel_args: str) -> None:
    """Create a valid Android Boot Image Header v0 wrapping a real FAT32 payload ramdisk."""
    page = 4096
    kernel_stub = b"UEFI_STUB" * 128
    toml_text = (
        'version = 1\n\n[boot]\ndefault = "macos"\n\n[[entry]]\n'
        'id = "macos"\ntype = "xnu"\npath = "Payloads/kernel.macho"\n'
        f'args = "{kernel_args}"\n'
    ).encode("utf-8")
    fat_files = {
        "EFI/UniXNU/unixnu.toml": toml_text,
        "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT_NEW_V2" * 64,
    }
    for name, data in payloads.items():
        fat_files[f"EFI/UniXNU/Payloads/{name}"] = data

    with tempfile.TemporaryDirectory() as td:
        rd_img = Path(td) / "ramdisk.fat32.img"
        make_fat32_image(rd_img, 36, fat_files)
        rd_bytes = rd_img.read_bytes()

    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<9I", hdr, 8, len(kernel_stub), 0x10008000, len(rd_bytes), 0x11000000, 0, 0, 0x10000100, page, 0)
    k_pad = ((len(kernel_stub) + page - 1) // page) * page
    with out_path.open("wb") as f:
        f.write(hdr)
        f.write(kernel_stub + b"\x00" * (k_pad - len(kernel_stub)))
        f.write(rd_bytes)


def read_fat32_file(img_path: Path, rel: str) -> bytes:
    if shutil.which("mtype"):
        return subprocess.check_output(["mtype", "-i", str(img_path), f"::/{rel}"])
    with tempfile.TemporaryDirectory(prefix="opd-fat32-rd-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-readonly", "-nobrowse", "-mountpoint", mnt])
        try:
            return (Path(mnt) / rel).read_bytes()
        finally:
            _hdiutil_detach(mnt_dev)


class OtaPipelineClosedLoopTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._td = tempfile.TemporaryDirectory(prefix="opd-ota-e2e-")
        cls.td = Path(cls._td.name)
        cls.bin_path = cls.td / "opd-updater"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        cmd = [
            "swiftc", "-parse-as-library", "-O", "-sdk", sdk,
            str(UPDATER_DIR.parent / "OPDTouchControl" / "OPDL10n.swift"),
            str(UPDATER_DIR / "OPDUpdaterCore.swift"),
            str(UPDATER_DIR / "OPDUpdaterSystem.swift"),
            str(UPDATER_DIR / "main.swift"),
            "-framework", "Foundation", "-framework", "CryptoKit",
            "-framework", "IOKit", "-framework", "Security",
            "-o", str(cls.bin_path),
        ]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._td.cleanup()

    def _run_updater(self, args: list[str], env_extra: dict[str, str]) -> tuple[int, dict]:
        env = dict(os.environ)
        env.update(env_extra)
        r = subprocess.run([str(self.bin_path), *args], env=env, capture_output=True, text=True)
        try:
            payload = json.loads(r.stdout)
        except ValueError:
            payload = {"raw_stdout": r.stdout, "raw_stderr": r.stderr}
        return r.returncode, payload

    def test_init_builder_drains_both_pipes_before_exit(self) -> None:
        # A verbose clone can fill stderr before the helper closes stdout.
        # Reverse the write order on success to catch a sequential read in either order.
        script = self.td / "verbose builder.py"
        script.write_text(
            """import json, sys
if "--skip-clone" in sys.argv:
    print("diagnostic:" + "e" * (2 ** 20) + ":last", file=sys.stderr, flush=True)
    print("stdout-marker", flush=True)
    sys.exit(23)
print(json.dumps({"ready": True, "pad": "o" * (2 ** 20)}), flush=True)
print("warning:" + "w" * (2 ** 20), file=sys.stderr, flush=True)
""",
            encoding="utf-8",
        )
        env = dict(os.environ, OPD_OTA_BUILDER_SCRIPT=str(script), OPD_OTA_SUPPORT_DIR=str(self.td))
        cmd = [str(self.bin_path), "init-builder", "--workspace", str(self.td), "--json"]
        # While the CLI or daemon is handing off its IPC endpoints, a new
        # builder must not start (the fixture would emit its large ready payload).
        with (self.td / "mutation.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            busy = subprocess.run(cmd, env=env, capture_output=True, timeout=15)
            self.assertNotEqual(busy.returncode, 0)
            self.assertIn("Updater busy", json.loads(busy.stdout)["detail"])
            commands = ["status", "check"]
            if os.geteuid() != 0:  # A broken lock must never install into the test host.
                commands.append("install-daemon")
            for command in commands:
                # Reject before probing the ESP or replacing a busy service.
                rc, result = self._run_updater([command, "--json"], dict(
                    env, OPD_OTA_MOCK_ESP_DIR=str(self.td), OPD_OTA_GITHUB_API="http://127.0.0.1:1"))
                self.assertNotEqual(rc, 0)
                self.assertFalse(result["ok"])
                self.assertIn("Updater busy", result["detail"])
        failed = subprocess.run(cmd + ["--skip-clone"], env=env, capture_output=True, timeout=15)
        self.assertEqual(failed.returncode, 1)
        error = json.loads(failed.stdout)
        self.assertFalse(error["ok"])
        self.assertIn("exited 23: diagnostic:", error["detail"])
        self.assertTrue(error["detail"].endswith(":last\n stdout-marker"))

        good = subprocess.run(cmd, env=env, capture_output=True, timeout=15, check=True)
        result = json.loads(good.stdout)
        self.assertTrue(result["ready"])
        self.assertEqual(len(result["pad"]), 2 ** 20)

    def test_full_dual_slot_fat32_lifecycle_and_gates(self) -> None:
        work = self.td / "lifecycle"
        work.mkdir()

        # 1. Generate ephemeral Ed25519 test keypair
        seed = os.urandom(32)
        key_file = work / "test.ed25519.key"
        key_file.write_text(seed.hex() + "\n", encoding="utf-8")

        # 2. Prepare shared & changed payloads + fake companion bundle
        shared_vroot = b"SHARED_VROOT_UNCHANGED_" * 2048
        shared_gpu = b"SHARED_GPUADDON_UNCHANGED_" * 1024
        shared_tc = b"SHARED_TRUSTCACHE_" * 512
        old_kernel = b"OLD_KERNEL_V032_" * 1024
        old_adt = b"OLD_ADT_V032_" * 256
        new_kernel = b"NEW_KERNEL_V033_" * 1024
        new_adt = b"NEW_ADT_V033_" * 256
        identity_bin = b"UNIQUE_DEVICE_IDENTITY_BIN_NEVER_TOUCH" * 4
        scratch_img = b"CUSTOM_256GB_SCRATCH_DATA_HEADER" * 64

        apps_dir = work / "Apps"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.3.2-old", encoding="utf-8")

        new_app_src = work / "NewAppBuild" / "OPDTouchControl.app"
        (new_app_src / "Contents").mkdir(parents=True)
        (new_app_src / "Contents/version.txt").write_text("v0.3.3-new", encoding="utf-8")

        fw_file = work / "vpu40_1v.mbn"
        fw_file.write_bytes(b"MOCK_IRIS4_FIRMWARE_BLOB")
        fw_sha = sha256_bytes(fw_file.read_bytes())

        vroot_policy_sha = "1" * 64

        # 3. Build synthetic boot.img + signed OTA release + .opdpkg via scripts/build_ota_manifest.py
        boot_img = work / "opd2515-v0.3.3-boot.img"
        make_synthetic_boot_img(
            boot_img,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": shared_vroot,
                "kernel.macho.trustcache": shared_tc,
                "kernel.macho.gpuaddon": shared_gpu,
            },
            "cpus=8 smp=1 opd-new-arg=1",
        )

        ota_out = work / "ota-release"
        build_res = subprocess.run(
            [
                sys.executable, str(BUILD_MANIFEST_PY),
                "--boot-img", str(boot_img),
                "--release", "v0.3.3",
                "--channel", "stable",
                "--git-sha", "cafe1234",
                "--min-efi-version", "0x3d,0x3e-74ed59f",
                "--required-vroot-sha256", vroot_policy_sha,
                "--required-firmware", f"{fw_file}:{fw_sha}:Iris 4 VPU",
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_src}",
                "--key", str(key_file),
                "--out", str(ota_out),
                "--pack-opdpkg",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        pub_hex = [ln.split("->")[-1].strip() for ln in build_res.stdout.splitlines() if "Ed25519 Public Key" in ln][0]
        opdpkg = ota_out / "opd2515-v0.3.3.opdpkg"
        self.assertTrue(opdpkg.is_file())
        manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        comp_ids = {c["id"] for c in manifest_obj.get("components", [])}
        self.assertIn("DarwinBoot.efi", comp_ids)

        # 4. Create REAL 40 MiB FAT32 mock p17 unixnu_esp.img (>= 65,525 clusters for macOS msdosfs)
        esp_img = work / "unixnu_esp.img"
        initial_toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 smp=1 old-stable=1").encode("utf-8")
        make_fat32_image(
            esp_img,
            40,
            {
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": initial_toml,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT",
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-stable.macho.gpuaddon": shared_gpu,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-next.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-next.macho.gpuaddon": shared_gpu,
            },
        )

        support_dir = work / "Support"
        base_env = {
            "OPD_OTA_SUPPORT_DIR": str(support_dir),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_BUILD_INFO": f"release=v0.3.2 git=0000aaaa sha=0000aaaa abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
        }

        # 5. Tampered signature MUST be rejected
        tamper_dir = work / "tampered"
        shutil.copytree(ota_out, tamper_dir)
        m_p = tamper_dir / "manifest.json"
        m_p.write_text(m_p.read_text(encoding="utf-8").replace("v0.3.3", "v9.9.9"), encoding="utf-8")
        rc, res = self._run_updater(["check", "--local", str(tamper_dir), "--json"], base_env)
        self.assertNotEqual(rc, 0)
        self.assertFalse(res.get("ok", True))
        self.assertIn("signature", (res.get("detail") or "").lower())

        # 6. Ramdisk boot MUST block installation
        ram_env = dict(base_env)
        ram_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.2 git=0000aaaa abi=v1 boot=ramdisk vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], ram_env)
        self.assertEqual(rc, 0)
        self.assertFalse(res["data"]["canInstall"])
        self.assertTrue(any(b["code"] == "ramdisk_boot" for b in res["data"]["blockers"]))

        # 7. Clean check verifies differential skip of unchanged .vroot / .gpuaddon / .trustcache
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertTrue(res["data"]["canInstall"])
        self.assertTrue(res["data"]["signatureVerified"])
        diff_actions = {it["id"]: it["action"] for it in res["data"]["diffPlan"]["items"]}
        self.assertEqual(diff_actions["kernel.macho"], "download")
        self.assertEqual(diff_actions["kernel.macho.vroot"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.gpuaddon"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.trustcache"], "reuse_local")

        # 8. stage-next against REAL FAT32 image (mount_msdos + write + SHA-256 verify + umount + fsck_msdos -n)
        rc, res = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-next")
        self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
        self.assertEqual(res["data"]["maxFailures"], 2)
        self.assertIsNotNone(res["data"]["pendingCommit"])

        # A daemon restart on the staging boot must leave the pending kit intact.
        pending = res["data"]["pendingCommit"]
        rc, resumed = self._run_updater(["commit-pending", "--json"], base_env)
        self.assertEqual(rc, 0, resumed)
        self.assertEqual(resumed["data"]["action"], "deferred")
        self.assertTrue(Path(pending["pendingDir"]).is_dir())
        rc, current = self._run_updater(["status", "--json"], base_env)
        self.assertEqual(rc, 0, current)
        self.assertEqual(current["data"]["pendingCommit"], pending)

        # A previous activation can still be outstanding when the new kit is staged.
        state_path = support_dir / "state.json"
        state = json.loads(state_path.read_text())
        state["pendingReload"] = ["OPDTouchControl"]
        state_path.write_text(json.dumps(state))
        toml_before_ipc = read_fat32_file(esp_img, "EFI/UniXNU/unixnu.toml")

        def send_daemon_ipc(sock_path: Path, payload: dict) -> dict:
            with socket.socket(socket.AF_UNIX) as client:
                client.settimeout(20)
                client.connect(str(sock_path))
                client.sendall((json.dumps(payload) + "\n").encode("utf-8"))
                with client.makefile("rb") as response:
                    return json.loads(response.readline())

        def system_uptime() -> float:
            return time.clock_gettime(getattr(time, "CLOCK_UPTIME_RAW", time.CLOCK_MONOTONIC))

        with tempfile.TemporaryDirectory(dir="/tmp") as ipc_dir:
            socket_path = Path(ipc_dir) / "test.sock"
            with (support_dir / "mutation.lock").open("a") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                daemon = subprocess.Popen(
                    [str(self.bin_path), "daemon", "--socket", str(socket_path)],
                    env=dict(os.environ, **base_env), stderr=subprocess.PIPE, text=True,
                )
                try:
                    time.sleep(0.5)
                    self.assertIsNone(daemon.poll())
                    self.assertFalse(socket_path.exists())
                    fcntl.flock(lock, fcntl.LOCK_UN)
                    deadline = time.monotonic() + 20
                    while True:
                        self.assertIsNone(daemon.poll())
                        try:
                            # The configured default is Next, but this boot is still on Stable.
                            reply = send_daemon_ipc(socket_path, {"cmd": "duo-bar-get"})
                            self.assertTrue(reply["ok"], reply)
                            self.assertEqual(reply["command"], "duo-bar-get")
                            self.assertEqual(reply["data"]["slot"], "stable")
                            self.assertTrue(reply["data"]["checkedWrites"])
                            if os.geteuid() != 0:
                                unauth = send_daemon_ipc(socket_path, {
                                    "cmd": "duo-bar-set",
                                    "enabled": True,
                                    "slot": "stable",
                                    "deadline": system_uptime() + 15.0,
                                })
                                self.assertFalse(unauth["ok"], unauth)
                                self.assertEqual(unauth["command"], "duo-bar-set")
                                self.assertEqual(unauth["error"], "unauthorized")
                                self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/unixnu.toml"), toml_before_ipc)
                            break
                        except (FileNotFoundError, ConnectionRefusedError):
                            if time.monotonic() >= deadline:
                                raise
                            time.sleep(0.05)
                finally:
                    daemon.terminate()
                    _, log = daemon.communicate(timeout=10)
                self.assertIn("startup commit-pending -> deferred", log)
                resumed_state = json.loads(state_path.read_text())
                self.assertFalse(resumed_state.get("pendingReload"))
                self.assertEqual(resumed_state["pendingCommit"], pending)

        # End-to-end daemon socket IPC write-path checks for duo-bar-set:
        # rejected requests must leave ESP unixnu.toml byte-for-byte unchanged, and
        # authorized slot-matched writes must update and cleanly revert unixnu.toml.
        with tempfile.TemporaryDirectory(dir="/tmp") as ipc_dir:
            socket_path = Path(ipc_dir) / "write.sock"
            daemon = subprocess.Popen(
                [str(self.bin_path), "daemon", "--socket", str(socket_path)],
                env=dict(os.environ, **base_env, OPD_OTA_MOCK_TRUSTED_PEER="1"),
                stderr=subprocess.PIPE, text=True,
            )
            try:
                wait_deadline = time.monotonic() + 20
                while True:
                    self.assertIsNone(daemon.poll())
                    try:
                        initial = send_daemon_ipc(socket_path, {"cmd": "duo-bar-get"})
                        self.assertTrue(initial["ok"], initial)
                        self.assertEqual(initial["data"]["slot"], "stable")
                        self.assertFalse(initial["data"]["enabled"])
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        if time.monotonic() >= wait_deadline:
                            raise
                        time.sleep(0.05)

                # Rejected write requests: expired deadline, over-window deadline, wrong slot, non-boolean enabled.
                rejected_payloads = [
                    ("expired_deadline", {"cmd": "duo-bar-set", "enabled": True, "slot": "stable", "deadline": max(0.0, system_uptime() - 5.0)}),
                    ("over_window_deadline", {"cmd": "duo-bar-set", "enabled": True, "slot": "stable", "deadline": system_uptime() + 60.0}),
                    ("wrong_slot", {"cmd": "duo-bar-set", "enabled": True, "slot": "next", "deadline": system_uptime() + 15.0}),
                    ("int_enabled", {"cmd": "duo-bar-set", "enabled": 1, "slot": "stable", "deadline": system_uptime() + 15.0}),
                    ("str_enabled", {"cmd": "duo-bar-set", "enabled": "true", "slot": "stable", "deadline": system_uptime() + 15.0}),
                    ("null_enabled", {"cmd": "duo-bar-set", "enabled": None, "slot": "stable", "deadline": system_uptime() + 15.0}),
                    ("bool_deadline", {"cmd": "duo-bar-set", "enabled": True, "slot": "stable", "deadline": True}),
                ]
                for label, payload in rejected_payloads:
                    with self.subTest(duo_bar_rejected=label):
                        reply = send_daemon_ipc(socket_path, payload)
                        self.assertFalse(reply["ok"], reply)
                        self.assertEqual(reply["command"], "duo-bar-set")
                        self.assertEqual(reply["error"], "operation_failed")
                        self.assertEqual(
                            read_fat32_file(esp_img, "EFI/UniXNU/unixnu.toml"),
                            toml_before_ipc,
                            f"rejected {label} request must not modify unixnu.toml",
                        )

                # Authorized write enabling the camera-side bar on the running Stable slot.
                enable_reply = send_daemon_ipc(socket_path, {
                    "cmd": "duo-bar-set",
                    "enabled": True,
                    "slot": "stable",
                    "deadline": system_uptime() + 15.0,
                })
                self.assertTrue(enable_reply["ok"], enable_reply)
                self.assertEqual(enable_reply["command"], "duo-bar-set")
                self.assertEqual(enable_reply["data"]["slot"], "stable")
                self.assertTrue(enable_reply["data"]["enabled"])
                toml_enabled = read_fat32_file(esp_img, "EFI/UniXNU/unixnu.toml")
                self.assertNotEqual(toml_enabled, toml_before_ipc)
                toml_enabled_text = toml_enabled.decode("utf-8")
                self.assertIn("duo-bar-px=120", toml_enabled_text)
                self.assertIn('default = "macos-next"', toml_enabled_text)
                verify_get = send_daemon_ipc(socket_path, {"cmd": "duo-bar-get"})
                self.assertTrue(verify_get["ok"], verify_get)
                self.assertTrue(verify_get["data"]["enabled"])

                # Authorized write disabling it again must restore unixnu.toml byte-for-byte.
                disable_reply = send_daemon_ipc(socket_path, {
                    "cmd": "duo-bar-set",
                    "enabled": False,
                    "slot": "stable",
                    "deadline": system_uptime() + 15.0,
                })
                self.assertTrue(disable_reply["ok"], disable_reply)
                self.assertEqual(disable_reply["command"], "duo-bar-set")
                self.assertFalse(disable_reply["data"]["enabled"])
                self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/unixnu.toml"), toml_before_ipc)
            finally:
                daemon.terminate()
                daemon.communicate(timeout=10)

        # A previous trip or a cleared boot guard can persist through staging.
        legacy = json.loads(state_path.read_text())
        legacy["pendingCommit"].pop("stagedBootSession", None)
        state_path.write_text(json.dumps(legacy))
        for guard_state in ("state=valid slot=stable tripped=1", "state=empty slot=none tripped=0",
                            "state=valid slot=next tripped=0 confirmed=1"):
            env = dict(base_env, OPD_OTA_MOCK_BOOT_GUARD="sdam=1 pending=0 " + guard_state)
            if "slot=stable" not in guard_state:
                env["OPD_OTA_MOCK_BUILD_INFO"] = "release=v0.3.3 git=cafe1234 abi=v1 boot=esp esp_found=1"
            rc, resumed = self._run_updater(["commit-pending", "--json"], env)
            self.assertEqual(rc, 0, resumed)
            self.assertEqual(resumed["data"]["action"], "deferred")
            self.assertTrue(Path(pending["pendingDir"]).is_dir())
        state_path.write_text(json.dumps(resumed_state))

        # Verify untouched invariants on FAT32 image
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.vroot"), shared_vroot)
        # Companion app MUST NOT be replaced yet before reboot!
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")

        # 9. Simulate Boot Guard auto-rollback (tripped=1 on old v0.3.2 stable) -> commit-pending keeps old app & records rollback
        trip_env = dict(base_env)
        trip_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=2 tripped=1 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], trip_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "rolled_back_kept_old")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")
        self.assertIsNotNone(res["data"]["status"]["lastRollback"])
        self.assertEqual(res["data"]["status"]["lastRollback"]["failedRelease"], "v0.3.3")

        # 10. Re-stage, simulate healthy canary boot into v0.3.3 next (confirmed=1) -> commit-pending swaps app!
        rc, _ = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0)
        # A 2.3 receipt predates the session ID. Wall time may move backwards on reboot.
        state = json.loads(state_path.read_text())
        state["pendingCommit"].pop("stagedBootSession", None)
        state["pendingCommit"]["stagedAt"] = "2099-01-01T00:00:00Z"
        state_path.write_text(json.dumps(state))
        canary_env = dict(base_env)
        canary_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.3 git=cafe1234 sha=cafe1234 abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "committed")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.3-new")

        # 11. promote-stable -> copies next -> stable & sets default="macos-stable"
        rc, res = self._run_updater(["promote-stable", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)

        # 12. rollback -> cleanly keeps default="macos-stable"
        rc, res = self._run_updater(["rollback", "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")

    def _start_mock_github_server(self, tag: str, assets_dir: Path):
        """Start a local HTTP server emulating GitHub Releases API + asset downloads."""
        import http.server
        import socketserver
        import threading

        files = {p.name: p for p in assets_dir.iterdir() if p.is_file()}

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                pass

            def do_GET(self):
                if self.path == "/releases":
                    port = self.server.server_address[1]
                    rel_json = json.dumps([
                        {
                            "tag_name": tag,
                            "draft": False,
                            "prerelease": False,
                            "assets": [
                                {
                                    "name": name,
                                    "size": files[name].stat().st_size,
                                    "browser_download_url": f"http://127.0.0.1:{port}/assets/{name}",
                                }
                                for name in sorted(files)
                            ],
                        }
                    ]).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(rel_json)))
                    self.end_headers()
                    self.wfile.write(rel_json)
                    return
                if self.path.startswith("/assets/"):
                    name = self.path[len("/assets/"):]
                    fp = files.get(name)
                    if fp and fp.is_file():
                        data = fp.read_bytes()
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        self.wfile.write(data)
                        return
                self.send_response(404)
                self.end_headers()

        srv = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        port = srv.server_address[1]
        return srv, f"http://127.0.0.1:{port}/releases"

    def test_oss_only_compliant_ota_e2e(self) -> None:
        """Compliant oss-only GitHub Release OTA: updates open-source EFI + companion without touching kernels."""
        work = Path(self._td.name) / "oss-only-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-oss-only-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        uni_efi_new = work / "UniXNU.efi"
        uni_efi_new.write_bytes(b"UNIXNU_EFI_OSS_V2" * 128)
        db_efi_new = work / "DarwinBoot.efi"
        db_efi_new.write_bytes(b"DARWINBOOT_OSS_V2" * 128)

        apps_dir = work / "Applications"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.4.0", encoding="utf-8")

        new_app_stage = work / "new_app" / "OPDTouchControl.app"
        (new_app_stage / "Contents").mkdir(parents=True)
        (new_app_stage / "Contents/version.txt").write_text("v0.4.1-oss", encoding="utf-8")

        ota_out = work / "ota-oss"
        out = subprocess.check_output(
            [
                sys.executable,
                str(BUILD_MANIFEST_PY),
                "--mode", "oss-only",
                "--release", "v0.4.1",
                "--git-sha", "beef0401",
                "--unixnu-efi", str(uni_efi_new),
                "--darwinboot-efi", str(db_efi_new),
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_stage}",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            text=True,
        )
        pub_hex = next(l.split("->")[-1].strip() for l in out.splitlines() if "Public Key" in l)

        # Compliance audit on generated assets: ZERO kernel/boot/opdpkg/firmware files, notices present!
        names = {p.name for p in ota_out.iterdir()}
        self.assertTrue({"LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md", "EFI-LICENSE.txt", "manifest.json", "manifest.json.sig"}.issubset(names))
        for n in names:
            self.assertNotIn("kernel.macho", n)
            self.assertFalse(n.endswith((".opdpkg", ".img", ".img.zst", ".dbr", ".dbr.zst")))

        esp_img = work / "mock_esp_oss.img"
        stable_k = b"KERNEL_STABLE_UNCHANGED" * 2048
        next_k = b"KERNEL_NEXT_UNCHANGED" * 2048
        identity_bin = b"IDENTITY_64_BYTES_UNTOUCHED" + b"\x44" * 37
        scratch_img = b"SCRATCH_DATA_SEED" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/BOOT/BOOTAA64.EFI": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/UniXNU.efi": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": stable_k,
                "EFI/UniXNU/Payloads/kernel-next.macho": next_k,
            },
        )

        srv, api_url = self._start_mock_github_server("v0.4.1", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_MOCK_BUILD_INFO": "release=v0.4.0 git=0000aaaa abi=v1 boot=esp vroot=any esp_found=1 esp_rw=0",
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "oss_only")

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.1", "--json"], env)
            self.assertEqual(rc, 0, res)
            # Activation failed after the receipts were saved. Retrying the same
            # release must drain the marker even when no archive needs downloading.
            receipt = work / "support/state.json"
            state = json.loads(receipt.read_text())
            state["pendingReload"] = ["OPDTouchControl"]
            receipt.write_text(json.dumps(state))
            # A launchd respawn must not consume the in-flight CLI's activation.
            with (receipt.parent / "mutation.lock").open("a") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                rc, busy = self._run_updater(["commit-pending", "--json"], env)
                self.assertNotEqual(rc, 0)
                self.assertIn("Updater busy", busy["detail"])
                self.assertEqual(json.loads(receipt.read_text()), state)
            rc, res = self._run_updater(["stage-next", "--release", "v0.4.1", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertNotIn("pendingReload", json.loads(receipt.read_text()))

            # EFI & BOOTAA64 updated, companion immediately swapped, kernels & default slot untouched!
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/UniXNU.efi"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/BOOT/BOOTAA64.EFI"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Drivers/DarwinBoot.efi"), db_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), stable_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), next_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
            self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
            self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.4.1-oss")

            # A tagless checkout at the release SHA must not re-offer the same EFI and companion.
            env["OPD_OTA_MOCK_BUILD_INFO"] = "release=unknown git=beef0401 abi=v1 boot=esp vroot=any esp_found=1"
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["diffPlan"]["downloadBytes"], 0)
            self.assertFalse(res["data"]["updateAvailable"])
        finally:
            srv.shutdown()
            srv.server_close()

    def test_source_build_on_device_dual_slot_ota_e2e(self) -> None:
        """Compliant zero-PC source_build dual-slot OTA: download open-source tarball -> local build -> p17 next -> promote."""
        work = Path(self._td.name) / "src-build-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-source-build-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        # Prepare a real VROOTB01 bundle signed with a local installation owner key (different from official vroot!)
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import ota_local_build as olb
        import prepare_runtime_inputs as pri

        def _make_vroot_bundle(key_fill: int, sig_fill: int, mutate_offset: int | None = None) -> bytes:
            hdrs = []
            for idx, w in enumerate(pri.PINNED_ROOT_WINDOWS):
                prefix = bytearray(pri.vroot_content_prefix_for_window(w))
                if mutate_offset is not None and idx == 0:
                    prefix[mutate_offset] ^= 0x01
                hdr = bytes(prefix) + bytes([key_fill]) * 32 + struct.pack("<Q", 1) + bytes([sig_fill]) * 384
                hdrs.append(hdr)
            cursor = 32 + 16 * len(hdrs)
            tbl = bytearray()
            for h in hdrs:
                tbl += struct.pack("<QQ", cursor, len(h))
                cursor += len(h)
            return struct.pack("<8sQQQ", b"VROOTB01", 1, len(hdrs), cursor) + bytes(tbl) + b"".join(hdrs)

        official_vroot_bytes = _make_vroot_bundle(0x11, 0xAA)
        local_vroot_bytes = _make_vroot_bundle(0x77, 0x55)
        mutated_vroot_bytes = _make_vroot_bundle(0x77, 0x55, mutate_offset=60)
        official_vroot_sha = sha256_bytes(official_vroot_bytes)
        local_vroot_sha = sha256_bytes(local_vroot_bytes)
        mutated_vroot_sha = sha256_bytes(mutated_vroot_bytes)
        self.assertNotEqual(official_vroot_sha, local_vroot_sha)

        ota_out = work / "ota-src"
        out = subprocess.check_output(
            [
                sys.executable,
                str(BUILD_MANIFEST_PY),
                "--mode", "source-build",
                # Exercise the committed signed fixtures without a publisher identity.
                "--allow-stale-companions",
                "--release", "v0.4.2",
                "--git-sha", "d00d0402",
                "--required-vroot-sha256", official_vroot_sha,
                "--kernel-args", "rootdev=md0 armcpu-edge=1 gpuprobe=215",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            text=True,
        )
        pub_hex = next(l.split("->")[-1].strip() for l in out.splitlines() if "Public Key" in l)
        src_manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(src_manifest_obj["required_root_vroot_sha256"], official_vroot_sha)
        self.assertEqual(src_manifest_obj["required_root_content_sha256"], pri.PINNED_ROOT_CONTENT_SHA256)

        self.assertEqual({item["id"] for item in src_manifest_obj["companions"]},
                         {"OPDTouchControl", "OPDUnlock", "OPDPenBridge", "OPDCamera", "opd-hw-check"})

        # Run the real installer in an isolated directory. A bad last archive must
        # leave the first app and existing unlock credentials intact.
        sandbox = work / "kit-esp"
        installed = sandbox / "installed"
        for path in ("Applications/OPDTouchControl.app", "Applications/OPDPenBridge.app",
                     "Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle",
                     "Library/LaunchDaemons", "Library/Application Support/org.unixnu.OPDUnlock",
                     "usr/local/bin", "Users/macos/Library/LaunchAgents",
                     "Users/macos/Library/OPDCamera/OPDCamera.systemextension", "Users/macos/bin"):
            (installed / path).mkdir(parents=True)
        vault = installed / "Library/Application Support/org.unixnu.OPDUnlock/vault.json"
        vault.write_bytes(b"keep")
        cli = installed / "Users/macos/bin/opd-hw-check"
        cli.write_bytes(b"old")
        tuned = installed / "usr/local/libexec/opd-tuned"
        tuned.parent.mkdir()
        tuned.write_bytes(b"previous version")
        service = installed / "Library/LaunchDaemons/org.unixnu.opd-tuned.plist"
        service.write_bytes(b"previous plist")
        marker = installed / "Applications/OPDTouchControl.app/old"
        marker.touch()
        bound_cam_cd = (src_manifest_obj.get("companion_trust_bindings") or {}).get("OPDCamera", "")
        if bound_cam_cd:
            tc_mod = bytearray(struct.pack("<I16sI", 2, b"\xab" * 16, 1))
            tc_mod.extend(bytes.fromhex(bound_cam_cd) + bytes([2, 0, 0, 0]))
            sandbox_tc_bytes = struct.pack("<II", 1, 8) + bytes(tc_mod)
            sandbox_tc = sandbox / "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache"
            sandbox_tc.parent.mkdir(parents=True, exist_ok=True)
            sandbox_tc.write_bytes(sandbox_tc_bytes)
        else:
            sandbox_tc_bytes = b"TC_V042" * 128
        kit_env = {
            "OPD_OTA_SUPPORT_DIR": str(work / "kit-state"),
            "OPD_OTA_MOCK_ESP_DIR": str(sandbox),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
        }
        install = ["update-companions", "--from", str(ota_out), "--json"]
        last = ota_out / src_manifest_obj["companions"][-1]["asset_name"]
        archive = last.read_bytes()
        last.write_bytes(b"damaged")
        rc, _ = self._run_updater(install, kit_env)
        self.assertNotEqual(rc, 0)
        self.assertTrue(marker.exists())
        last.write_bytes(archive)
        # Fail during the batch swap after replacing earlier apps, then retry.
        (installed / "usr/local/bin").rmdir()
        rc, _ = self._run_updater(install, kit_env)
        self.assertNotEqual(rc, 0)
        self.assertTrue(marker.exists())
        self.assertEqual(cli.read_bytes(), b"old")
        self.assertEqual(tuned.read_bytes(), b"previous version")
        self.assertEqual(service.read_bytes(), b"previous plist")
        (installed / "usr/local/bin").mkdir()
        rc, response = self._run_updater(install, kit_env)
        self.assertEqual(rc, 0, response)
        self.assertEqual(len(response["data"]), 5)
        self.assertFalse(marker.exists())
        self.assertEqual(vault.read_bytes(), b"keep")
        self.assertNotEqual(cli.read_bytes(), b"old")
        contents = installed / "Applications/OPDTouchControl.app/Contents"
        self.assertEqual(tuned.read_bytes(), (contents / "Helpers/opd-tuned").read_bytes())
        self.assertEqual(service.read_bytes(), (contents / "Resources/opd-tuned" / service.name).read_bytes())
        self.assertTrue((installed / "usr/local/bin/opd-unlock-ctl").is_file())
        self.assertTrue((installed / "Users/macos/Library/LaunchAgents/org.unixnu.opd-camera.plist").is_file())

        # Verify source tarball is 100% clean (contains LICENSE/NOTICE/THIRD_PARTY_NOTICES.md, zero proprietary blobs)
        src_tar = ota_out / "opd2515-v0.4.2-src.tar.gz"
        self.assertTrue(src_tar.is_file())
        with tarfile.open(src_tar, "r:gz") as tf:
            members = tf.getnames()
            self.assertIn("LICENSE", members)
            self.assertIn("NOTICE", members)
            self.assertIn("THIRD_PARTY_NOTICES.md", members)
            for m in members:
                self.assertFalse(m.startswith(("inputs/", "work/", "out/", "capture/")))
                self.assertFalse(m.endswith((".macho", ".mbn", ".fw", ".elf", ".img", ".dbr", ".opdpkg")))

        # Verify tar-slip protection in ota_local_build.safe_extract_tarball
        bad_tar = work / "evil.tar.gz"
        with tarfile.open(bad_tar, "w:gz") as tf:
            info = tarfile.TarInfo(name="../escape.txt")
            data = b"pwn"
            info.size = len(data)
            tf.addfile(info, __import__("io").BytesIO(data))
        with self.assertRaises(ValueError):
            olb.safe_extract_tarball(bad_tar, work / "evil-out")

        # Prepare mock local build script that builds a synthetic boot.img with new locally compiled kernel
        new_kernel = b"LOCALLY_BUILT_KERNEL_V042" * 2048
        new_adt = b"LOCALLY_BUILT_ADT_V042" * 64
        new_vroot = local_vroot_bytes
        new_tc = sandbox_tc_bytes
        new_gpu = b"GPUADDON_V042" * 256
        mock_boot_src = work / "mock-built-v042.img"
        make_synthetic_boot_img(
            mock_boot_src,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": new_vroot,
                "kernel.macho.trustcache": new_tc,
                "kernel.macho.gpuaddon": new_gpu,
            },
            kernel_args="rootdev=md0 armcpu-edge=1 gpuprobe=215",
        )

        esp_img = work / "mock_esp_src.img"
        old_kernel = b"OLD_STABLE_KERNEL_V040" * 2048
        identity_bin = b"IDENTITY_SRC_E2E_64B" + b"\x55" * 44
        scratch_img = b"SCRATCH_SRC_E2E" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/UniXNU/UniXNU.efi": b"UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": local_vroot_bytes,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": local_vroot_bytes,
            },
        )

        builder_ws = work / "builder-ws"
        builder_ws.mkdir()
        srv, api_url = self._start_mock_github_server("v0.4.2", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_BUILDER_ROOT": str(builder_ws),
                "OPD_OTA_BUILDER_SCRIPT": str(RELEASE_ROOT / "scripts" / "ota_local_build.py"),
                "OPD_OTA_BUILDER_MOCK_CMD": f'cp "{mock_boot_src}" "$OPD_OTA_OUT_IMG"',
                # Local owner-key device with DIFFERENT vroot != official_vroot_sha, but matching vroot_content!
                "OPD_OTA_MOCK_BUILD_INFO": (
                    f"release=v0.4.0 git=0000aaaa abi=v1 boot=esp "
                    f"vroot={local_vroot_sha} vroot_content={pri.PINNED_ROOT_CONTENT_SHA256} esp_found=1 esp_rw=0"
                ),
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            # A receipt can survive an older updater ignoring a new member.
            repair_env = dict(env, **kit_env)
            repair_env.pop("OPD_OTA_MOCK_ESP_IMG")
            repair_toml = sandbox / "EFI/UniXNU/unixnu.toml"
            repair_toml.parent.mkdir(parents=True, exist_ok=True)
            repair_toml.write_bytes(TMPL_TOML.read_bytes())
            repair = ["stage-next", "--release", "v0.4.2", "--oss-only", "--repair-companions", "--json"]
            rc, _ = self._run_updater(repair, repair_env)
            self.assertNotEqual(rc, 0, "must reject a different running revision")
            repair_env["OPD_OTA_MOCK_BUILD_INFO"] = env["OPD_OTA_MOCK_BUILD_INFO"].replace(
                "v0.4.0 git=0000aaaa", "v0.4.2 git=d00d0402")
            worker = installed / "Library/Application Support/org.unixnu.OPDFace/opd-face-worker"
            worker.unlink()
            receipt = work / "kit-state/state.json"
            saved = receipt.read_bytes()
            newer = dict(json.loads(saved), lastCommittedRelease="v0.4.3")
            for invalid in (b"broken", json.dumps(newer).encode()):
                receipt.write_bytes(invalid)
                rc, _ = self._run_updater(repair, repair_env)
                self.assertNotEqual(rc, 0)
                self.assertEqual(receipt.read_bytes(), invalid)
                self.assertFalse(worker.exists())
            receipt.unlink()
            rc, _ = self._run_updater(repair, repair_env)
            self.assertNotEqual(rc, 0)
            self.assertFalse(receipt.exists())
            receipt.write_bytes(saved)
            rc, _ = self._run_updater(repair, dict(repair_env, OPD_OTA_MOCK_BOOT_GUARD="sdam=0"))
            self.assertNotEqual(rc, 0)
            self.assertFalse(worker.exists())
            tuned.unlink()
            service.unlink()
            rc, response = self._run_updater(repair, repair_env)
            self.assertEqual(rc, 0, response)
            self.assertTrue(worker.is_file())
            self.assertFalse(tuned.exists())
            self.assertFalse(service.exists())
            self.assertEqual(vault.read_bytes(), b"keep")
            self.assertEqual(repair_toml.read_bytes(), TMPL_TOML.read_bytes())

            # 1. Before builder workspace is initialized -> MUST block with builder_not_ready (and NOT root_vroot_mismatch!)
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            blocker_codes = [b["code"] for b in res["data"]["blockers"]]
            self.assertIn("builder_not_ready", blocker_codes)
            self.assertNotIn("root_vroot_mismatch", blocker_codes)

            # 2. Mark builder ready -> check passes with local owner key & stage-next writes next slot!
            (builder_ws / ".mock-builder-ready").write_text("ready\n", encoding="utf-8")
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "source_build")

            # 2b. Older v0.5.1 self-built kernel (NO vroot_content= in build_info) passes via SHA256-bound ESP .vroot fallback!
            old_kernel_env = dict(env)
            old_kernel_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={local_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], old_kernel_env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"], res)

            # 2c. Older kernel whose buildInfo.vroot does NOT match ESP .vroot MUST be blocked (anti-spoof!)
            spoof_env = dict(env)
            spoof_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={mutated_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], spoof_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            # 2d. New kernel reporting a 1-bit mutated vroot_content MUST be blocked!
            bad_content_env = dict(env)
            bad_content_sha = pri.compute_root_content_sha256_from_bundle(mutated_vroot_bytes)
            self.assertNotEqual(bad_content_sha, pri.PINNED_ROOT_CONTENT_SHA256)
            bad_content_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp "
                f"vroot={mutated_vroot_sha} vroot_content={bad_content_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], bad_content_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.2", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["defaultEntry"], "macos-next")
            self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.adt"), new_adt)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_git_main_prerelease_ota_e2e(self) -> None:
        """Closed-loop test for Early-Adopter (`--channel prerelease`) live Git `main` OTA:
        - Resolves latest 40-hex commit via Commits API AND falls back to Git Smart HTTP
          `info/refs?service=git-upload-pack` on HTTP 403 rate-limit.
        - Fetches `scripts/setup_build.sh`, `releases/SHA256SUMS.txt`, raw EFIs, real `.tar.zst`
          companion kits, and a GitHub-style top-level-wrapped `<commit>.tar.gz` archive.
        - Runs `stage-next --channel prerelease` (without `--release`), writes `macos-next` slot,
          and verifies `commit-pending` extracts `.tar.zst` even under launchd minimal `PATH`.
        - Verifies idempotent re-check reports `updateAvailable == False` once on `git-<8hex>`.
        """
        import http.server
        import io
        import tarfile
        import threading

        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_runtime_inputs as pri

        work = self.td / "git-main-e2e"
        work.mkdir()

        commit_sha = "14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910"
        short_sha = commit_sha[:8]
        # Real repository scripts/setup_build.sh uses 7-hex short SHA (e.g. "cfc16f5")!
        unixnu_sha = "cfc16f5"
        hdrs = [
            bytes(pri.vroot_content_prefix_for_window(w)) + bytes([0x77]) * 32 + struct.pack("<Q", 1) + bytes([0x55]) * 384
            for w in pri.PINNED_ROOT_WINDOWS
        ]
        cursor = 32 + 16 * len(hdrs)
        tbl = bytearray()
        for h in hdrs:
            tbl += struct.pack("<QQ", cursor, len(h))
            cursor += len(h)
        local_vroot_bytes = struct.pack("<8sQQQ", b"VROOTB01", 1, len(hdrs), cursor) + bytes(tbl) + b"".join(hdrs)
        local_vroot_sha = sha256_bytes(local_vroot_bytes)

        # Build a real `.tar.zst` companion fixture (`opd-hw-check`) so we also prove
        # `tarEnvForArchive` extracts `.tar.zst` cleanly under minimal launchd PATH!
        zstd_bin = shutil.which("zstd") or "/opt/homebrew/bin/zstd"
        self.assertTrue(os.path.isfile(zstd_bin), f"zstd required for .tar.zst test ({zstd_bin})")
        hw_check_bin = work / "opd-hw-check"
        hw_check_bin.write_bytes(b"#!/bin/sh\necho OPD_GIT_MAIN_HW_CHECK\n")
        hw_check_bin.chmod(0o755)
        hw_check_zst = work / "opd-hw-check.tar.zst"
        tar_buf = io.BytesIO()
        with tarfile.open(fileobj=tar_buf, mode="w") as tf:
            tf.add(hw_check_bin, arcname="opd-hw-check")
        hw_check_zst.write_bytes(
            subprocess.check_output([zstd_bin, "-q", "-c"], input=tar_buf.getvalue())
        )
        hw_check_zst_sha = sha256_bytes(hw_check_zst.read_bytes())

        efi_unixnu = b"UNIXNU_EFI_GIT_MAIN" * 64
        efi_darwin = b"DARWINBOOT_GIT_MAIN" * 64
        # Include an optional companion (OPDUnlock) that is NOT installed on disk to prove
        # post-upgrade re-check does NOT enter an infinite updateAvailable loop!
        unlock_zst = work / "OPDUnlock-kit.tar.zst"
        unlock_zst.write_bytes(hw_check_zst.read_bytes())
        sums_text = (
            f"{sha256_bytes(efi_unixnu)}  efi/UniXNU.efi\n"
            f"{sha256_bytes(efi_darwin)}  efi/DarwinBoot.efi\n"
            f"{hw_check_zst_sha}  companion/opd-hw-check.tar.zst\n"
            f"{hw_check_zst_sha}  companion/OPDUnlock-kit.tar.zst\n"
        ).encode("utf-8")
        setup_text = f'#!/usr/bin/env bash\nUNIXNU_COMMIT="{unixnu_sha}"\n'.encode("utf-8")

        # GitHub archive tarball with top-level `OPPO-Pad-Mini-macOS-Release-<sha>/` wrapper
        gh_archive = work / f"{commit_sha}.tar.gz"
        wrap = f"OPPO-Pad-Mini-macOS-Release-{commit_sha}"
        with tarfile.open(gh_archive, "w:gz") as tf:
            for rel, data in (
                (f"{wrap}/LICENSE", b"BSD-2-Clause-Patent\n"),
                (f"{wrap}/board/opd2515/board.toml", b'[board]\nname = "opd2515"\n'),
                (f"{wrap}/scripts/setup_build.sh", setup_text),
            ):
                info = tarfile.TarInfo(rel)
                info.size = len(data)
                tf.addfile(info, io.BytesIO(data))
        gh_archive_bytes = gh_archive.read_bytes()

        # pkt-line wire response for Git Smart HTTP fallback
        def pkt(body: bytes) -> bytes:
            return f"{len(body) + 4:04x}".encode("ascii") + body

        info_refs_bytes = (
            pkt(b"# service=git-upload-pack\n")
            + b"0000"
            + pkt(f"{commit_sha} refs/heads/main\x00multi_ack thin-pack\n".encode("ascii"))
            + b"0000"
        )

        # Mock HTTP server supporting normal API mode, 403 rate-limit mode, mismatched SHA, broken setup_build.sh, and empty-artifact SHA256SUMS.txt
        state_box = {"rate_limit": False, "spoof_sha": "", "bad_setup": False, "only_license_sums": False}

        class GitMainHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt: str, *args) -> None:
                pass

            def do_GET(self) -> None:
                if self.path == "/commits/main" or self.path == f"/commits/{commit_sha}":
                    if state_box["rate_limit"]:
                        body = b'{"message":"API rate limit exceeded"}'
                        self.send_response(403)
                        self.send_header("X-RateLimit-Limit", "60")
                        self.send_header("X-RateLimit-Remaining", "0")
                        self.send_header("Content-Type", "application/json")
                        self.send_header("Content-Length", str(len(body)))
                        self.end_headers()
                        self.wfile.write(body)
                        return
                    body = json.dumps({
                        "sha": state_box["spoof_sha"] or commit_sha,
                        "commit": {
                            "message": "feat: git main early adopter test",
                            "committer": {"date": "2026-12-27T12:00:00Z"},
                        },
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return

                if self.path == "/info/refs?service=git-upload-pack":
                    self.send_response(200)
                    self.send_header("Content-Type", "application/x-git-upload-pack-advertisement")
                    self.send_header("Content-Length", str(len(info_refs_bytes)))
                    self.end_headers()
                    self.wfile.write(info_refs_bytes)
                    return

                routes = {
                    f"/raw/{commit_sha}/scripts/setup_build.sh": b"#!/usr/bin/env bash\n# no commit\n" if state_box["bad_setup"] else setup_text,
                    f"/raw/{commit_sha}/releases/SHA256SUMS.txt": (
                        f"{sha256_bytes(b'BSD')}  LICENSE\n".encode("utf-8")
                        if state_box["only_license_sums"]
                        else sums_text
                    ),
                    f"/raw/{commit_sha}/releases/efi/UniXNU.efi": efi_unixnu,
                    f"/raw/{commit_sha}/releases/efi/DarwinBoot.efi": efi_darwin,
                    f"/raw/{commit_sha}/releases/companion/opd-hw-check.tar.zst": hw_check_zst.read_bytes(),
                    f"/raw/{commit_sha}/releases/companion/OPDUnlock-kit.tar.zst": unlock_zst.read_bytes(),
                    f"/archive/{commit_sha}.tar.gz": gh_archive_bytes,
                }
                if self.path in routes:
                    data = routes[self.path]
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                self.send_response(404)
                self.end_headers()

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), GitMainHandler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        base_url = f"http://127.0.0.1:{srv.server_port}"

        # Synthetic locally built boot.img + FAT32 ESP image
        new_kernel = b"GIT_MAIN_KERNEL_" * 2048
        new_adt = b"GIT_MAIN_ADT_" * 64
        mock_boot_src = work / "mock-git-main-boot.img"
        make_synthetic_boot_img(
            mock_boot_src,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": local_vroot_bytes,
                "kernel.macho.trustcache": b"TC_GIT_MAIN" * 64,
                "kernel.macho.gpuaddon": b"GPU_GIT_MAIN" * 128,
            },
            kernel_args="rootdev=md0 armcpu-edge=1 gpuprobe=215",
        )

        esp_dir = work / "mock-esp-dir"
        (esp_dir / "EFI/UniXNU/Payloads").mkdir(parents=True)
        (esp_dir / "EFI/UniXNU/Drivers").mkdir(parents=True)
        (esp_dir / "installed/Users/macos/bin").mkdir(parents=True)
        (esp_dir / "installed/Users/macos/bin/opd-hw-check").write_bytes(b"#!/bin/sh\necho OLD_HW_CHECK\n")
        (esp_dir / "EFI/UniXNU/unixnu.toml").write_bytes(TMPL_TOML.read_bytes())
        (esp_dir / "EFI/UniXNU/UniXNU.efi").write_bytes(b"OLD_EFI")
        (esp_dir / "EFI/UniXNU/Drivers/DarwinBoot.efi").write_bytes(b"OLD_DB")
        (esp_dir / "EFI/UniXNU/Payloads/kernel-stable.macho").write_bytes(b"OLD_STABLE_K")
        (esp_dir / "EFI/UniXNU/Payloads/kernel-stable.macho.vroot").write_bytes(local_vroot_bytes)

        builder_ws = work / "builder-ws"
        builder_ws.mkdir()
        (builder_ws / ".mock-builder-ready").write_text("ready\n", encoding="utf-8")
        # Ensure `<builder>/toolchain/bin/zstd` exists when host zstd lives outside /opt/homebrew/bin
        # (e.g. ~/.homebrew/bin/zstd or self-hosted tablet toolchain).
        ws_zstd = builder_ws / "toolchain" / "bin" / "zstd"
        ws_zstd.parent.mkdir(parents=True, exist_ok=True)
        ws_zstd.symlink_to(Path(zstd_bin).resolve())

        env = {
            "OPD_OTA_GIT_MAIN_API": f"{base_url}/commits",
            "OPD_OTA_GIT_MAIN_INFO_REFS": f"{base_url}/info/refs?service=git-upload-pack",
            "OPD_OTA_GIT_MAIN_RAW_BASE": f"{base_url}/raw",
            "OPD_OTA_GIT_MAIN_ARCHIVE_BASE": f"{base_url}/archive",
            "OPD_OTA_SUPPORT_DIR": str(work / "support"),
            "OPD_OTA_MOCK_ESP_DIR": str(esp_dir),
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_BUILDER_ROOT": str(builder_ws),
            "OPD_OTA_BUILDER_SCRIPT": str(RELEASE_ROOT / "scripts" / "ota_local_build.py"),
            "OPD_OTA_BUILDER_MOCK_CMD": f'cp "{mock_boot_src}" "$OPD_OTA_OUT_IMG"',
            "OPD_OTA_MOCK_BUILD_INFO": (
                f"release=v0.5.3 git=0000aaaa abi=v1 boot=esp "
                f"vroot={local_vroot_sha} vroot_content={pri.PINNED_ROOT_CONTENT_SHA256} esp_found=1 esp_rw=0"
            ),
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
        }
        try:
            # 1. Normal `check --channel prerelease` resolves commit + builds manifest
            rc, res = self._run_updater(["check", "--channel", "prerelease", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["source"], "github_git_main")
            self.assertEqual(res["data"]["releaseTag"], commit_sha)
            self.assertFalse(res["data"]["signatureVerified"])
            self.assertTrue(res["data"]["updateAvailable"])
            self.assertTrue(res["data"]["canInstall"], res)
            self.assertEqual(res["data"]["manifest"]["release"], f"git-{short_sha}")
            self.assertEqual(res["data"]["manifest"]["source_build"]["unixnu_commit"], unixnu_sha)

            # 2. HTTP 403 rate-limit MUST transparently fall back to Git Smart HTTP info/refs (for main)
            #    AND directly use pinned 40-hex commit (for --release <40-hex>, the exact stageUpdate path)!
            state_box["rate_limit"] = True
            rc, res_rl = self._run_updater(["check", "--channel", "prerelease", "--json"], env)
            self.assertEqual(rc, 0, res_rl)
            self.assertEqual(res_rl["data"]["releaseTag"], commit_sha)
            self.assertTrue(res_rl["data"]["canInstall"])
            rc, res_rl_pin = self._run_updater(["check", "--channel", "prerelease", "--release", commit_sha, "--json"], env)
            self.assertEqual(rc, 0, res_rl_pin)
            self.assertEqual(res_rl_pin["data"]["releaseTag"], commit_sha)
            state_box["rate_limit"] = False

            # 2b. Pinned 40-hex ref MUST reject mismatched resp.sha from Commits API!
            state_box["spoof_sha"] = "f" * 40
            rc, res_spoof = self._run_updater(["check", "--channel", "prerelease", "--release", commit_sha, "--json"], env)
            self.assertNotEqual(rc, 0, res_spoof)
            state_box["spoof_sha"] = ""

            # 2c. Missing/unparseable UNIXNU_COMMIT in setup_build.sh MUST fail closed!
            state_box["bad_setup"] = True
            rc, res_bad_setup = self._run_updater(["check", "--channel", "prerelease", "--json"], env)
            self.assertNotEqual(rc, 0, res_bad_setup)
            state_box["bad_setup"] = False

            # 2d. SHA256SUMS.txt containing only non-artifact entries (e.g. LICENSE) MUST fail closed!
            state_box["only_license_sums"] = True
            rc, res_empty_sums = self._run_updater(["check", "--channel", "prerelease", "--json"], env)
            self.assertNotEqual(rc, 0, res_empty_sums)
            state_box["only_license_sums"] = False

            # 2e. `--oss-only` on Git main updates EFI + installed `.tar.zst` companion without touching kernel-next!
            oss_env = dict(env)
            oss_env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            rc, res_oss = self._run_updater(["stage-next", "--channel", "prerelease", "--oss-only", "--json"], oss_env)
            self.assertEqual(rc, 0, res_oss)
            self.assertFalse((esp_dir / "EFI/UniXNU/Payloads/kernel-next.macho").exists())
            self.assertEqual((esp_dir / "EFI/UniXNU/UniXNU.efi").read_bytes(), efi_unixnu)
            self.assertIn(b"OPD_GIT_MAIN_HW_CHECK", (esp_dir / "installed/Users/macos/bin/opd-hw-check").read_bytes())
            # Reset mock files so step 3+4 verify full kernel + deferred companion commit path cleanly
            (esp_dir / "EFI/UniXNU/UniXNU.efi").write_bytes(b"OLD_EFI")
            (esp_dir / "EFI/UniXNU/Drivers/DarwinBoot.efi").write_bytes(b"OLD_DB")
            (esp_dir / "installed/Users/macos/bin/opd-hw-check").write_bytes(b"#!/bin/sh\necho OLD_HW_CHECK\n")
            shutil.rmtree(work / "support", ignore_errors=True)

            # 3. `stage-next --channel prerelease` (NO --release required!) builds & writes next slot
            rc, staged = self._run_updater(["stage-next", "--channel", "prerelease", "--json"], env)
            self.assertEqual(rc, 0, staged)
            self.assertEqual(staged["data"]["defaultEntry"], "macos-next")
            self.assertEqual((esp_dir / "EFI/UniXNU/Payloads/kernel-next.macho").read_bytes(), new_kernel)
            self.assertEqual((esp_dir / "EFI/UniXNU/UniXNU.efi").read_bytes(), efi_unixnu)
            self.assertEqual((esp_dir / "EFI/UniXNU/Drivers/DarwinBoot.efi").read_bytes(), efi_darwin)

            # 4. Simulate reboot into git-<8hex> next slot & run `commit-pending` under minimal launchd PATH!
            booted_env = dict(env)
            booted_env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            booted_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=git-{short_sha} git={short_sha} abi=v1 boot=esp "
                f"vroot={local_vroot_sha} vroot_content={pri.PINNED_ROOT_CONTENT_SHA256} esp_found=1 esp_rw=0"
            )
            booted_env["OPD_OTA_MOCK_BOOT_GUARD"] = (
                "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
            )
            r_commit = subprocess.run(
                [str(self.bin_path), "commit-pending", "--json"],
                env=booted_env, capture_output=True, text=True,
            )
            self.assertEqual(r_commit.returncode, 0, r_commit.stdout + r_commit.stderr)
            self.assertIn(b"OPD_GIT_MAIN_HW_CHECK", (esp_dir / "installed/Users/macos/bin/opd-hw-check").read_bytes())

            # 5. Re-checking after boot + commit MUST report updateAvailable == False (idempotent!)
            rc, res_after = self._run_updater(["check", "--channel", "prerelease", "--json"], booted_env)
            self.assertEqual(rc, 0, res_after)
            self.assertFalse(res_after["data"]["updateAvailable"], res_after)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_mformat_fat32_clean_under_lc_all_c_and_utf8(self) -> None:
        """Issue #340: FAT32 ESP fixture creation must pass fsck_msdos -n under both LC_ALL=C and UTF-8."""
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import ota_toolchain as otc  # noqa: E402

        c_env = otc.mtools_subprocess_env({"LC_ALL": "C", "LANG": "C", "PATH": "/usr/bin:/bin"})
        if sys.platform == "darwin":
            self.assertIn("utf-8", c_env["LC_ALL"].lower())
            self.assertIn("utf-8", c_env["LANG"].lower())
        utf8_in = {"LC_ALL": "en_US.UTF-8", "PATH": "/usr/bin:/bin"}
        utf8_out = otc.mtools_subprocess_env(utf8_in)
        self.assertEqual(utf8_out["LC_ALL"], "en_US.UTF-8")

        for loc in ("C", "en_US.UTF-8"):
            with self.subTest(lc_all=loc):
                prev_lc = os.environ.get("LC_ALL")
                prev_lang = os.environ.get("LANG")
                os.environ["LC_ALL"] = loc
                os.environ["LANG"] = loc
                try:
                    with tempfile.TemporaryDirectory(prefix="opd-340-") as td:
                        img = Path(td) / "esp.fat"
                        make_fat32_image(img, 36, {
                            "EFI/UniXNU/unixnu.toml": b"default = 'macos'\n",
                            "EFI/UniXNU/Payloads/kernel-stable.macho": b"KRNL",
                        })
                        if sys.platform == "darwin" and Path("/sbin/fsck_msdos").is_file():
                            fsck = subprocess.run(
                                ["/sbin/fsck_msdos", "-n", str(img)],
                                capture_output=True,
                                text=True,
                            )
                            self.assertEqual(fsck.returncode, 0, fsck.stdout + fsck.stderr)
                finally:
                    if prev_lc is None:
                        os.environ.pop("LC_ALL", None)
                    else:
                        os.environ["LC_ALL"] = prev_lc
                    if prev_lang is None:
                        os.environ.pop("LANG", None)
                    else:
                        os.environ["LANG"] = prev_lang

    def test_companion_trust_binding_and_rollback_snapshot_lifecycle(self) -> None:
        """W3 E2E: commit-pending enforces OPDCamera CDHash in kernel-next.macho.trustcache,
        captures a pre-commit companion rollback snapshot, preserves the stable baseline across
        consecutive unpromoted canary commits, restores stable companions on rollback, and
        prunes the snapshot on promote-stable.
        """
        def make_tc_bundle(hashes_hex: list[str]) -> bytes:
            entries = sorted(bytes.fromhex(h) for h in hashes_hex)
            mod = bytearray(struct.pack("<I16sI", 2, b"\xab" * 16, len(entries)))
            for h in entries:
                mod.extend(h + bytes([2, 0, 0, 0]))
            return struct.pack("<II", 1, 8) + bytes(mod)

        work = self.td / "w3-trust-rollback"
        work.mkdir()
        seed = os.urandom(32)
        key_file = work / "test.ed25519.key"
        key_file.write_text(seed.hex() + "\n", encoding="utf-8")

        cam_cd_v2 = "22" * 20
        cam_cd_wrong = "99" * 20
        tc_wrong = make_tc_bundle([cam_cd_wrong])
        tc_good = make_tc_bundle([cam_cd_v2])
        vroot_policy_sha = "1" * 64

        esp_dir = work / "mock-esp"
        (esp_dir / "EFI/UniXNU/Payloads").mkdir(parents=True)
        (esp_dir / "EFI/UniXNU/Drivers").mkdir(parents=True)
        initial_toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 smp=1 stable=1")
        (esp_dir / "EFI/UniXNU/unixnu.toml").write_text(initial_toml, encoding="utf-8")
        for name in ("kernel-stable.macho", "kernel-stable.macho.adt", "kernel-stable.macho.vroot",
                     "kernel-stable.macho.trustcache", "kernel-stable.macho.gpuaddon"):
            (esp_dir / "EFI/UniXNU/Payloads" / name).write_bytes(b"STABLE_" + name.encode())

        # Populate live installed companions under OPD_OTA_MOCK_ESP_DIR/installed/...
        live_tc = esp_dir / "installed/Applications/OPDTouchControl.app"
        live_cam_ext = esp_dir / "installed/Users/macos/Library/OPDCamera/OPDCamera.systemextension"
        live_cam_plist = esp_dir / "installed/Users/macos/Library/LaunchAgents/org.unixnu.opd-camera.plist"
        (live_tc / "Contents").mkdir(parents=True)
        (live_tc / "Contents/version.txt").write_text("v1.0-stable", encoding="utf-8")
        (live_cam_ext / "Contents/MacOS").mkdir(parents=True)
        (live_cam_ext / "Contents/version.txt").write_text("v1.0-stable", encoding="utf-8")
        live_cam_plist.parent.mkdir(parents=True, exist_ok=True)
        live_cam_plist.write_text("v1.0-stable-plist", encoding="utf-8")

        def make_release(
            tag: str,
            git_sha: str,
            ver_str: str,
            tc_bytes: bytes,
            cam_cd: str,
            include_tc: bool = True,
            include_cam: bool = True,
        ) -> tuple[Path, str]:
            rel_dir = work / f"src-{tag}"
            comp_args: list[str] = []
            if include_tc:
                tc_src = rel_dir / "OPDTouchControl.app"
                (tc_src / "Contents").mkdir(parents=True)
                (tc_src / "Contents/version.txt").write_text(ver_str, encoding="utf-8")
                comp_args.extend(["--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:/Applications/OPDTouchControl.app:{tc_src}"])
            if include_cam:
                cam_stage = rel_dir / "cam-kit"
                (cam_stage / "OPDCamera.systemextension/Contents/MacOS").mkdir(parents=True)
                (cam_stage / "OPDCamera.systemextension/Contents/version.txt").write_text(ver_str, encoding="utf-8")
                (cam_stage / "org.unixnu.opd-camera.user.plist").write_text(f"{ver_str}-plist", encoding="utf-8")
                cam_kit_tgz = rel_dir / "OPDCamera-kit.tar.gz"
                with tarfile.open(cam_kit_tgz, "w:gz") as tf:
                    tf.add(cam_stage / "OPDCamera.systemextension", arcname="OPDCamera.systemextension")
                    tf.add(cam_stage / "org.unixnu.opd-camera.user.plist", arcname="org.unixnu.opd-camera.user.plist")
                comp_args.extend(["--companion", f"OPDCamera:org.unixnu.opd-camera:~/Library/OPDCamera/OPDCamera.systemextension:{cam_kit_tgz}"])
                if cam_cd:
                    comp_args.extend(["--camera-cdhash", cam_cd])

            boot_img = work / f"boot-{tag}.img"
            make_synthetic_boot_img(
                boot_img,
                {
                    "kernel.macho": f"KERNEL_{tag}_".encode() * 256,
                    "kernel.macho.adt": f"ADT_{tag}_".encode() * 64,
                    "kernel.macho.vroot": b"VROOT_" * 256,
                    "kernel.macho.trustcache": tc_bytes,
                    "kernel.macho.gpuaddon": b"GPU_" * 128,
                },
                f"cpus=8 smp=1 rel={tag}",
            )
            ota_out = work / f"ota-{tag}"
            res = subprocess.run(
                [
                    sys.executable, str(BUILD_MANIFEST_PY),
                    "--boot-img", str(boot_img),
                    "--release", tag,
                    "--channel", "stable",
                    "--git-sha", git_sha,
                    "--min-efi-version", "0x3d,0x3e-74ed59f",
                    "--required-vroot-sha256", vroot_policy_sha,
                    *comp_args,
                    "--key", str(key_file),
                    "--out", str(ota_out),
                    "--pack-opdpkg",
                ],
                capture_output=True, text=True, check=True,
            )
            pub_hex = [ln.split("->")[-1].strip() for ln in res.stdout.splitlines() if "Ed25519 Public Key" in ln][0]
            return ota_out / f"opd2515-{tag}.opdpkg", pub_hex

        pkg_v2_bad, pub_hex = make_release("v0.6.1", "2222aaaa", "v2.0-canary", tc_wrong, cam_cd_v2)
        pkg_v2_ok, _ = make_release("v0.6.2", "2222bbbb", "v2.0-canary", tc_good, cam_cd_v2)
        pkg_v2_tc_only, _ = make_release("v0.6.2b", "2222bbcc", "v2.1-tc-only", tc_good, "", include_tc=True, include_cam=False)
        pkg_v3_cam_only, _ = make_release("v0.6.3", "3333cccc", "v3.0-cam-only", tc_good, cam_cd_v2, include_tc=False, include_cam=True)
        pkg_v4_trip, _ = make_release("v0.6.4", "4444dddd", "v4.0-trip", tc_good, cam_cd_v2)

        support_dir = work / "support"
        base_env = {
            "OPD_OTA_SUPPORT_DIR": str(support_dir),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_MOCK_ESP_DIR": str(esp_dir),
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_BUILD_INFO": f"release=v0.6.0 git=11110000 sha=11110000 abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
        }

        # 1. Stage v0.6.1 whose kernel-next.macho.trustcache lacks signed OPDCamera CDHash -> commit-pending MUST fail closed!
        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_bad), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        canary_bad_env = dict(base_env)
        canary_bad_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.6.1 git=2222aaaa sha=2222aaaa abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_bad_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_bad_env)
        self.assertNotEqual(rc, 0, "commit-pending MUST reject TrustCache missing signed OPDCamera CDHash")
        self.assertIn("OPDCamera", (res.get("detail") or ""))
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v1.0-stable")

        # 2. Failed installCompanions during commit-pending MUST NOT leave a dirty rollback snapshot
        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        pending_v2_dir = support_dir / "pending/v0.6.2"
        (pending_v2_dir / "OPDTouchControl-v0.6.2.tar.gz").write_bytes(b"corrupt")
        canary_v2_env = dict(base_env)
        canary_v2_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.6.2 git=2222bbbb sha=2222bbbb abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_v2_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_v2_env)
        self.assertNotEqual(rc, 0, "corrupt pending companion must fail commit-pending")
        snap_dir = support_dir / "rollback-snapshot"
        self.assertFalse(snap_dir.exists(), "failed commit-pending must not leak rollback-snapshot")

        # 3. Disjoint consecutive unpromoted canaries: v0.6.2b updates ONLY OPDTouchControl,
        #    then v0.6.3 updates ONLY OPDCamera -> rollback MUST restore BOTH to v1.0-stable!
        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_tc_only), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        canary_v2b_env = dict(base_env)
        canary_v2b_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.6.2b git=2222bbcc sha=2222bbcc abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_v2b_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_v2b_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v2.1-tc-only")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertTrue(snap_dir.is_dir())

        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v3_cam_only), "--json"], canary_v2b_env)
        self.assertEqual(rc, 0, res)
        canary_v3_env = dict(base_env)
        canary_v3_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.6.3 git=3333cccc sha=3333cccc abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_v3_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_v3_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v2.1-tc-only")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v3.0-cam-only")
        self.assertEqual(live_cam_plist.read_text(), "v3.0-cam-only-plist")

        # 4. Manual rollback restores BOTH OPDTouchControl AND OPDCamera back to v1.0-stable!
        rc, res = self._run_updater(["rollback", "--json"], canary_v3_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertEqual(live_cam_plist.read_text(), "v1.0-stable-plist")
        self.assertFalse(snap_dir.exists())

        # 5. Both manual and automatic Stable boots must restore the unpromoted canary snapshot.
        trip_env = dict(base_env)
        trip_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=2 tripped=1 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0"
        staged_path = support_dir / "state.json"
        for tripped, same_revision in ((True, True), (False, False), (False, True)):
            with self.subTest(tripped=tripped, same_revision=same_revision):
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], base_env)
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(["commit-pending", "--json"], canary_v2_env)
                self.assertEqual(rc, 0, res)
                self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v2.0-canary")
                self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v2.0-canary")
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v4_trip), "--json"], canary_v2_env)
                self.assertEqual(rc, 0, res)
                staged = json.loads(staged_path.read_text())
                pending = staged["pendingCommit"]
                if tripped or not same_revision:
                    # A 2.3 receipt can appear to be from the future after the clock resets.
                    pending.pop("stagedBootSession", None)
                    pending["stagedAt"] = "2099-01-01T00:00:00Z"
                if same_revision:
                    # A local package can use the Stable kernel revision with different companions.
                    pending.update(release="v0.6.0", gitSha="11110000")
                staged_path.write_text(json.dumps(staged))
                rc, res = self._run_updater(["commit-pending", "--json"], trip_env if tripped else base_env)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "rolled_back_kept_old")
                self.assertEqual(res["data"]["status"]["lastRollback"]["tripped"], tripped)
                self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v1.0-stable")
                self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v1.0-stable")
                self.assertEqual(live_cam_plist.read_text(), "v1.0-stable-plist")
                self.assertFalse(snap_dir.exists())
                self.assertFalse(Path(pending["pendingDir"]).exists())
                self.assertIsNone(json.loads(staged_path.read_text()).get("pendingCommit"))

        # 5b. Single-canary Boot Guard auto-rollback AFTER early-boot commitPending() cleared pendingCommit
        #     (pendingCommit == nil, companionRollbackSnapshot != nil, tripped=1 on stable) -> MUST restore v1.0-stable!
        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        early_canary_env = dict(base_env)
        early_canary_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.6.2 git=2222bbbb sha=2222bbbb abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        early_canary_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=1 fails=0 tripped=0 wdog=1 timeout=120 ws_pid=0 confirmed=0 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], early_canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v2.0-canary")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v2.0-canary")
        # Now WindowServer hangs -> Boot Guard trips back to macos-stable (pendingCommit is already nil!)
        rc, res = self._run_updater(["commit-pending", "--json"], trip_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "rolled_back_restored_snapshot")
        self.assertEqual((live_tc / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v1.0-stable")
        self.assertEqual(live_cam_plist.read_text(), "v1.0-stable-plist")
        self.assertFalse(snap_dir.exists())

        # A relock error after verification must still be reported, including the retry result.
        # A subsequent Stable startup must never pair the promoted kernel with the old suite.
        for failures, retry in ((1, "retry succeeded"), (2, "retry errno=")):
            with self.subTest(relock_failures=failures):
                test_esp = shutil.copytree(esp_dir, work / f"relock-esp-{failures}")
                test_support = work / f"relock-support-{failures}"
                test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
                test_next = dict(canary_v2_env, **test_paths)
                test_snap = test_support / "rollback-snapshot"
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], dict(base_env, **test_paths))
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(["commit-pending", "--json"], test_next)
                self.assertEqual(rc, 0, res)
                self.assertTrue(test_snap.is_dir())
                fault = dict(test_next, OPD_OTA_MOCK_RELOCK_FAILURES=str(failures))
                rc, res = self._run_updater(["promote-stable", "--json"], fault)
                self.assertNotEqual(rc, 0, res)
                self.assertIn("relock errno=", res["detail"])
                self.assertIn(retry, res["detail"])
                self.assertFalse(test_snap.exists())
                self.assertIsNone(json.loads((test_support / "state.json").read_text()).get("companionRollbackSnapshot"))
                stable_v2 = dict(test_next, OPD_OTA_MOCK_BOOT_GUARD=base_env["OPD_OTA_MOCK_BOOT_GUARD"])
                rc, res = self._run_updater(["commit-pending", "--json"], stable_v2)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "no_pending")
                self.assertEqual(res["data"]["status"]["defaultEntry"], "macos-stable")
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")

        # Relock failures after verified ESP writes in stage-next and rollback must still
        # complete persistent state transitions before surfacing the relock error.
        for failures, retry in ((1, "retry succeeded"), (2, "retry errno=")):
            with self.subTest(op="stage-next", relock_failures=failures):
                test_esp = shutil.copytree(esp_dir, work / f"relock-stage-esp-{failures}")
                test_support = work / f"relock-stage-support-{failures}"
                test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
                test_base = dict(base_env, **test_paths)
                test_next = dict(canary_v2_env, **test_paths)
                fault = dict(test_base, OPD_OTA_MOCK_RELOCK_FAILURES=str(failures))
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], fault)
                self.assertNotEqual(rc, 0, res)
                self.assertIn("relock errno=", res["detail"])
                self.assertIn(retry, res["detail"])
                self.assertIn('default = "macos-next"', (test_esp / "EFI/UniXNU/unixnu.toml").read_text(encoding="utf-8"))
                st_after = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                pending = st_after.get("pendingCommit")
                self.assertIsNotNone(pending, st_after)
                self.assertEqual(pending["release"], "v0.6.2")
                self.assertTrue(Path(pending["pendingDir"]).is_dir())
                rc, res = self._run_updater(["commit-pending", "--json"], test_next)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "committed")
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")
                self.assertEqual((test_esp / live_cam_plist.relative_to(esp_dir)).read_text(), "v2.0-canary-plist")

            with self.subTest(op="rollback", relock_failures=failures):
                test_esp = shutil.copytree(esp_dir, work / f"relock-rb-esp-{failures}")
                test_support = work / f"relock-rb-support-{failures}"
                test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
                test_base = dict(base_env, **test_paths)
                test_next = dict(canary_v2_env, **test_paths)
                test_snap = test_support / "rollback-snapshot"
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], test_base)
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(["commit-pending", "--json"], test_next)
                self.assertEqual(rc, 0, res)
                self.assertTrue(test_snap.is_dir())
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v3_cam_only), "--json"], test_next)
                self.assertEqual(rc, 0, res)
                pending_dir = Path(res["data"]["pendingCommit"]["pendingDir"])
                self.assertTrue(pending_dir.is_dir())
                fault = dict(test_next, OPD_OTA_MOCK_RELOCK_FAILURES=str(failures))
                rc, res = self._run_updater(["rollback", "--json"], fault)
                self.assertNotEqual(rc, 0, res)
                self.assertIn("relock errno=", res["detail"])
                self.assertIn(retry, res["detail"])
                self.assertIn('default = "macos-stable"', (test_esp / "EFI/UniXNU/unixnu.toml").read_text(encoding="utf-8"))
                self.assertFalse(test_snap.exists())
                self.assertFalse(pending_dir.exists())
                st_after = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                self.assertIsNone(st_after.get("companionRollbackSnapshot"))
                self.assertIsNone(st_after.get("pendingCommit"))
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v1.0-stable")
                self.assertEqual((test_esp / live_cam_plist.relative_to(esp_dir)).read_text(), "v1.0-stable-plist")
                rc, res = self._run_updater(["commit-pending", "--json"], test_base)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "no_pending")
                self.assertEqual(res["data"]["status"]["defaultEntry"], "macos-stable")
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v1.0-stable")

        # Promotion failures after Stable payloads are written (fsck launch error, fsck verify
        # error, or final promotion receipt save error) must persist pendingPromotion so the
        # next Stable boot completes promotion instead of restoring the obsolete snapshot.
        for mode, extra_env in (
            ("fsck_launch_fail", {"OPD_OTA_MOCK_FSCK_MODE": "launch_fail"}),
            ("fsck_verify_fail", {"OPD_OTA_MOCK_FSCK_MODE": "verify_fail"}),
            ("promote_save_fail", {"OPD_OTA_MOCK_PROMOTE_SAVE_FAIL": "1"}),
        ):
            with self.subTest(promotion_fault=mode):
                test_esp = shutil.copytree(esp_dir, work / f"promo-fault-esp-{mode}")
                test_support = work / f"promo-fault-support-{mode}"
                test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
                test_base = dict(base_env, **test_paths)
                test_next = dict(canary_v2_env, **test_paths)
                test_snap = test_support / "rollback-snapshot"

                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], test_base)
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(["commit-pending", "--json"], test_next)
                self.assertEqual(rc, 0, res)
                self.assertTrue(test_snap.is_dir())

                fault_env = dict(test_next, **extra_env)
                rc, res = self._run_updater(["promote-stable", "--json"], fault_env)
                self.assertNotEqual(rc, 0, res)
                self.assertIn('default = "macos-stable"', (test_esp / "EFI/UniXNU/unixnu.toml").read_text(encoding="utf-8"))
                self.assertTrue(test_snap.is_dir())
                st_fault = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                promo_rec = st_fault.get("pendingPromotion")
                self.assertIsNotNone(promo_rec, st_fault)
                self.assertEqual(promo_rec["targetRelease"], "v0.6.2")
                self.assertEqual(promo_rec["targetGitSha"], "2222bbbb")
                self.assertTrue(promo_rec["verified"])
                self.assertIsNotNone(st_fault.get("companionRollbackSnapshot"))

                # Before confirming the actual running Stable version, automatic rollback must be blocked.
                unknown_stable = dict(
                    test_base,
                    OPD_OTA_MOCK_BUILD_INFO=f"release= git= abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0",
                )
                rc, res = self._run_updater(["commit-pending", "--json"], unknown_stable)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "deferred")
                self.assertTrue(test_snap.is_dir())
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")

                # Once booted into the promoted Stable kernel (v0.6.2), commit-pending finishes promotion
                # and clears SDAM Boot Guard when no coexisting pendingCommit remains.
                sysctl_log = test_support / "sysctl.log"
                stable_v2 = dict(
                    test_next,
                    OPD_OTA_MOCK_BOOT_GUARD=base_env["OPD_OTA_MOCK_BOOT_GUARD"],
                    OPD_OTA_MOCK_SYSCTL_LOG=str(sysctl_log),
                )
                rc, res = self._run_updater(["commit-pending", "--json"], stable_v2)
                self.assertEqual(rc, 0, res)
                self.assertEqual(res["data"]["action"], "promotion_completed")
                self.assertEqual(res["data"]["status"]["defaultEntry"], "macos-stable")
                self.assertFalse(test_snap.exists())
                self.assertIn("kern.opd2515.boot_guard_confirm=2", sysctl_log.read_text(encoding="utf-8"))
                st_done = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                self.assertIsNone(st_done.get("companionRollbackSnapshot"))
                self.assertIsNone(st_done.get("pendingPromotion"))
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")
                self.assertEqual((test_esp / live_cam_plist.relative_to(esp_dir)).read_text(), "v2.0-canary-plist")

        # Pending promotion guards: an unsettled pendingPromotion MUST block rollback(),
        # stage-next, and .commitNow (preventing cross-generation corruption), while retry of
        # promote-stable preserves verified=true across an early mount failure and settles cleanly.
        with self.subTest(pending_promotion="guards_and_retry"):
            test_esp = shutil.copytree(esp_dir, work / "promo-guard-esp")
            test_support = work / "promo-guard-support"
            test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
            test_base = dict(base_env, **test_paths)
            test_next = dict(canary_v2_env, **test_paths)
            test_next_v3 = dict(canary_v3_env, **test_paths)
            test_snap = test_support / "rollback-snapshot"

            rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], test_base)
            self.assertEqual(rc, 0, res)
            rc, res = self._run_updater(["commit-pending", "--json"], test_next)
            self.assertEqual(rc, 0, res)
            self.assertTrue(test_snap.is_dir())
            rc, res = self._run_updater(
                ["promote-stable", "--json"],
                dict(test_next, OPD_OTA_MOCK_PROMOTE_SAVE_FAIL="1"),
            )
            self.assertNotEqual(rc, 0, res)
            toml_before_guard = (test_esp / "EFI/UniXNU/unixnu.toml").read_bytes()

            # (a) rollback() MUST fail closed without touching unixnu.toml or restoring snapshot
            rc, res = self._run_updater(["rollback", "--json"], test_next)
            self.assertNotEqual(rc, 0, "rollback() must fail closed while pendingPromotion is unsettled")
            self.assertIn("promotion", (res.get("detail") or "").lower())
            self.assertEqual((test_esp / "EFI/UniXNU/unixnu.toml").read_bytes(), toml_before_guard)
            self.assertTrue(test_snap.is_dir())
            for kit in (live_tc, live_cam_ext):
                self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")

            # (b) stage-next MUST fail closed while pendingPromotion is unsettled
            rc, res = self._run_updater(["stage-next", "--local", str(pkg_v3_cam_only), "--json"], test_next)
            self.assertNotEqual(rc, 0, "stage-next must fail closed while pendingPromotion is unsettled")
            self.assertIn("promotion", (res.get("detail") or "").lower())
            self.assertEqual((test_esp / "EFI/UniXNU/unixnu.toml").read_bytes(), toml_before_guard)
            st_guard = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
            self.assertIsNotNone(st_guard.get("pendingPromotion"))
            self.assertIsNone(st_guard.get("pendingCommit"))

            # (b2) .commitNow defensive guard if pendingCommit somehow coexists on Next
            st_guard["pendingCommit"] = {
                "release": "v0.6.3",
                "gitSha": "3333cccc",
                "stagedAt": "2026-12-20T00:20:00Z",
                "stagedBootSession": "prior-boot-session",
                "pendingDir": str(test_support / "pending/v0.6.3"),
                "companions": [],
                "companionTrustBindings": {},
            }
            (test_support / "state.json").write_text(json.dumps(st_guard), encoding="utf-8")
            rc, res = self._run_updater(["commit-pending", "--json"], test_next_v3)
            self.assertNotEqual(rc, 0, ".commitNow must fail closed while pendingPromotion is unsettled")
            self.assertIn("promotion", (res.get("detail") or "").lower())
            self.assertTrue(test_snap.is_dir())

            # Clear injected pendingCommit, retry promote-stable with mount fault -> verified stays true, then succeed
            st_guard["pendingCommit"] = None
            (test_support / "state.json").write_text(json.dumps(st_guard), encoding="utf-8")
            rc, res = self._run_updater(
                ["promote-stable", "--json"],
                dict(test_next, OPD_OTA_MOCK_MOUNT_FAIL="1"),
            )
            self.assertNotEqual(rc, 0, res)
            st_retry_fail = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
            self.assertTrue(st_retry_fail["pendingPromotion"]["verified"])
            rc, res = self._run_updater(["promote-stable", "--json"], test_next)
            self.assertEqual(rc, 0, res)
            self.assertFalse(test_snap.exists())
            st_retry_ok = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
            self.assertIsNone(st_retry_ok.get("pendingPromotion"))

        # (c) pendingPromotion + pendingCommit coexistence in commit-pending:
        #     settle pendingPromotion without wiping SDAM prematurely, then settle or defer
        #     pendingCommit in the same commit-pending call using the intact Boot Guard.
        for coex_case in ("prior_boot_tripped", "same_boot_deferred"):
            with self.subTest(pending_promotion_coexistence=coex_case):
                test_esp = shutil.copytree(esp_dir, work / f"promo-coex-esp-{coex_case}")
                test_support = work / f"promo-coex-support-{coex_case}"
                test_paths = {"OPD_OTA_MOCK_ESP_DIR": str(test_esp), "OPD_OTA_SUPPORT_DIR": str(test_support)}
                test_base = dict(base_env, **test_paths)
                test_next = dict(canary_v2_env, **test_paths)
                test_snap = test_support / "rollback-snapshot"
                pending_v3_dir = test_support / "pending/v0.6.3"
                sysctl_log = test_support / "sysctl.log"

                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], test_base)
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(["commit-pending", "--json"], test_next)
                self.assertEqual(rc, 0, res)
                rc, res = self._run_updater(
                    ["promote-stable", "--json"],
                    dict(test_next, OPD_OTA_MOCK_PROMOTE_SAVE_FAIL="1"),
                )
                self.assertNotEqual(rc, 0, res)
                self.assertTrue(test_snap.is_dir())

                if coex_case == "prior_boot_tripped":
                    boot_guard_str = "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=2 tripped=1 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0"
                    staged_session = "prior-boot-session"
                else:
                    boot_guard_str = base_env["OPD_OTA_MOCK_BOOT_GUARD"]
                    staged_session = boot_guard_str + test_next["OPD_OTA_MOCK_BUILD_INFO"]

                pending_v3_dir.mkdir(parents=True, exist_ok=True)
                (pending_v3_dir / "marker.txt").write_text("pending-v3", encoding="utf-8")
                st_coex = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                st_coex["pendingCommit"] = {
                    "release": "v0.6.3",
                    "gitSha": "3333cccc",
                    "stagedAt": "2026-12-20T00:20:00Z",
                    "stagedBootSession": staged_session,
                    "pendingDir": str(pending_v3_dir),
                    "companions": [],
                    "companionTrustBindings": {},
                }
                (test_support / "state.json").write_text(json.dumps(st_coex), encoding="utf-8")

                coex_env = dict(
                    test_next,
                    OPD_OTA_MOCK_BOOT_GUARD=boot_guard_str,
                    OPD_OTA_MOCK_SYSCTL_LOG=str(sysctl_log),
                )
                rc, res = self._run_updater(["commit-pending", "--json"], coex_env)
                self.assertEqual(rc, 0, res)
                st_after = json.loads((test_support / "state.json").read_text(encoding="utf-8"))
                self.assertIsNone(st_after.get("pendingPromotion"))
                self.assertIsNone(st_after.get("companionRollbackSnapshot"))
                self.assertFalse(test_snap.exists())
                for kit in (live_tc, live_cam_ext):
                    self.assertEqual((test_esp / kit.relative_to(esp_dir) / "Contents/version.txt").read_text(), "v2.0-canary")
                logged_sysctls = sysctl_log.read_text(encoding="utf-8") if sysctl_log.exists() else ""
                self.assertNotIn("kern.opd2515.boot_guard_confirm=2", logged_sysctls)

                if coex_case == "prior_boot_tripped":
                    self.assertEqual(res["data"]["action"], "rolled_back_kept_old")
                    self.assertIsNone(st_after.get("pendingCommit"))
                    self.assertFalse(pending_v3_dir.exists())
                    rb = st_after.get("lastRollback")
                    self.assertIsNotNone(rb, st_after)
                    self.assertEqual(rb["failedRelease"], "v0.6.3")
                    self.assertEqual(rb["fails"], 2)
                    self.assertTrue(rb["tripped"])
                else:
                    self.assertEqual(res["data"]["action"], "deferred")
                    self.assertIsNotNone(st_after.get("pendingCommit"))
                    self.assertEqual(st_after["pendingCommit"]["release"], "v0.6.3")
                    self.assertTrue(pending_v3_dir.is_dir())

        # Mount failure after arming a write lease must retry relock and report both errors when relock fails.
        for failures, expect_relock in ((0, None), (1, "retry succeeded"), (2, "retry errno=")):
            with self.subTest(mount_fail_relock_failures=failures):
                test_esp = shutil.copytree(esp_dir, work / f"mount-fault-esp-{failures}")
                test_support = work / f"mount-fault-support-{failures}"
                toml_before = (test_esp / "EFI/UniXNU/unixnu.toml").read_bytes()
                fault_env = dict(
                    base_env,
                    OPD_OTA_MOCK_ESP_DIR=str(test_esp),
                    OPD_OTA_SUPPORT_DIR=str(test_support),
                    OPD_OTA_MOCK_MOUNT_FAIL="1",
                    OPD_OTA_MOCK_RELOCK_FAILURES=str(failures),
                )
                rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], fault_env)
                self.assertNotEqual(rc, 0, res)
                self.assertIn("mock mount failed", res["detail"])
                if expect_relock is None:
                    self.assertNotIn("relock errno=", res["detail"])
                else:
                    self.assertIn("relock errno=", res["detail"])
                    self.assertIn(expect_relock, res["detail"])
                self.assertEqual((test_esp / "EFI/UniXNU/unixnu.toml").read_bytes(), toml_before)
                self.assertFalse((test_support / "state.json").exists())

        # 6. Missing rollback-snapshot directory MUST make rollback() fail closed WITHOUT mutating ESP unixnu.toml,
        #    AND a subsequent unpromoted canary commit-pending MUST also fail closed (never overwrite stable baseline)!
        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v2_ok), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        rc, res = self._run_updater(["commit-pending", "--json"], canary_v2_env)
        self.assertEqual(rc, 0, res)
        self.assertTrue(snap_dir.is_dir())
        shutil.rmtree(snap_dir)
        rc, res = self._run_updater(["rollback", "--json"], canary_v2_env)
        self.assertNotEqual(rc, 0, "rollback() must fail closed when rollback-snapshot directory is missing")
        self.assertIn("missing", (res.get("detail") or "").lower())
        toml_after_failed_rb = (esp_dir / "EFI/UniXNU/unixnu.toml").read_text(encoding="utf-8")
        self.assertIn('default = "macos-next"', toml_after_failed_rb,
                      "failed rollback() must NOT have mutated ESP unixnu.toml to macos-stable")

        rc, res = self._run_updater(["stage-next", "--local", str(pkg_v3_cam_only), "--json"], canary_v2_env)
        self.assertEqual(rc, 0, res)
        rc, res = self._run_updater(["commit-pending", "--json"], canary_v3_env)
        self.assertNotEqual(rc, 0, "consecutive unpromoted canary commit MUST fail closed if existing rollback-snapshot is missing")
        self.assertIn("missing", (res.get("detail") or "").lower())
        self.assertEqual((live_cam_ext / "Contents/version.txt").read_text(), "v2.0-canary")

        # 7. Clear pending v3 and promote-stable cleanly clears state.companionRollbackSnapshot
        state_path = support_dir / "state.json"
        st_obj = json.loads(state_path.read_text(encoding="utf-8"))
        st_obj["pendingCommit"] = None
        state_path.write_text(json.dumps(st_obj), encoding="utf-8")
        rc, res = self._run_updater(["promote-stable", "--json"], canary_v2_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
        self.assertFalse(snap_dir.exists())

        # 8. Immediate update-companions AND stage-next --oss-only (real oss-only manifest)
        #    MUST enforce companion_trust_bindings against active ESP slot!
        (esp_dir / "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache").write_bytes(tc_wrong)
        ota_v2_dir = work / "ota-v0.6.2"
        rc, res = self._run_updater(["update-companions", "--from", str(ota_v2_dir), "--json"], base_env)
        self.assertNotEqual(rc, 0, "update-companions must reject OPDCamera CDHash absent from active ESP trustcache")
        self.assertIn("OPDCamera", (res.get("detail") or ""))

        oss_only_dir = work / "ota-v0.6.5-oss"
        cam_oss_stage = work / "src-v0.6.5-oss/cam-kit"
        (cam_oss_stage / "OPDCamera.systemextension/Contents/MacOS").mkdir(parents=True)
        (cam_oss_stage / "OPDCamera.systemextension/Contents/version.txt").write_text("v5.0-oss", encoding="utf-8")
        (cam_oss_stage / "org.unixnu.opd-camera.user.plist").write_text("v5.0-oss-plist", encoding="utf-8")
        cam_oss_tgz = work / "src-v0.6.5-oss/OPDCamera-kit.tar.gz"
        with tarfile.open(cam_oss_tgz, "w:gz") as tf:
            tf.add(cam_oss_stage / "OPDCamera.systemextension", arcname="OPDCamera.systemextension")
            tf.add(cam_oss_stage / "org.unixnu.opd-camera.user.plist", arcname="org.unixnu.opd-camera.user.plist")
        subprocess.run(
            [
                sys.executable, str(BUILD_MANIFEST_PY),
                "--mode", "oss-only",
                "--release", "v0.6.5",
                "--channel", "stable",
                "--git-sha", "5555eeee",
                "--min-efi-version", "0x3d,0x3e-74ed59f",
                "--required-vroot-sha256", vroot_policy_sha,
                "--companion", f"OPDCamera:org.unixnu.opd-camera:~/Library/OPDCamera/OPDCamera.systemextension:{cam_oss_tgz}",
                "--camera-cdhash", cam_cd_v2,
                "--key", str(key_file),
                "--out", str(oss_only_dir),
            ],
            capture_output=True, text=True, check=True,
        )
        rc, res = self._run_updater(["stage-next", "--local", str(oss_only_dir), "--oss-only", "--json"], base_env)
        self.assertNotEqual(rc, 0, "stage-next --oss-only must reject OPDCamera CDHash absent from active ESP trustcache")
        self.assertIn("OPDCamera", (res.get("detail") or ""))

    def test_legacy_lfn_volume_label_esp_stage_next_and_promote_succeed(self) -> None:
        """Issue #463: Legacy ESP with FSKit/mtools LFN volume label triggers fsck_msdos -n rc=206;
        stage-next must NOT abort before staging pendingCommit companions, and promote-stable must succeed."""
        if sys.platform != "darwin" or not Path("/sbin/fsck_msdos").is_file():
            self.skipTest("macOS fsck_msdos required")

        work = self.td / "issue463-lfn-esp"
        work.mkdir()
        esp_img = work / "legacy-esp.fat32.img"
        support_dir = work / "support"
        support_dir.mkdir()

        old_kernel = b"OLD_KERNEL_V054_" * 1024
        old_adt = b"OLD_ADT_V054_" * 256
        new_kernel = b"NEW_KERNEL_V055_" * 1024
        new_adt = b"NEW_ADT_V055_" * 256
        shared_vroot = b"SHARED_VROOT_463_" * 512
        shared_gpu = b"SHARED_GPU_463_" * 512
        shared_tc = b"SHARED_TC_463_" * 512
        tmpl_toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 smp=1 old-stable=1").encode("utf-8")

        esp_files = {
            "EFI/UniXNU/unixnu.toml": tmpl_toml,
            "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
            "EFI/UniXNU/Payloads/kernel-stable.macho.adt": old_adt,
            "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": shared_vroot,
            "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache": shared_tc,
            "EFI/UniXNU/Payloads/kernel-stable.macho.gpuaddon": shared_gpu,
            "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
            "EFI/UniXNU/Payloads/kernel-next.macho.adt": old_adt,
            "EFI/UniXNU/Payloads/kernel-next.macho.vroot": shared_vroot,
            "EFI/UniXNU/Payloads/kernel-next.macho.trustcache": shared_tc,
            "EFI/UniXNU/Payloads/kernel-next.macho.gpuaddon": shared_gpu,
        }

        # Create a REAL FAT32 image with an LFN entry attached to the volume label:
        # first try LC_ALL=C mformat (reproduces Homebrew mtools 4.0.51 directly), and if
        # host mtools is clean, inject a real LFN directory entry immediately before the
        # root volume-label entry (0x08 attr) so real /sbin/fsck_msdos -n reproduces rc=206.
        mformat_bin = shutil.which("mformat")
        created_lfn = False
        if mformat_bin and shutil.which("mmd") and shutil.which("mcopy"):
            c_env = dict(os.environ, LC_ALL="C", LANG="C")
            esp_img.write_bytes(b"\x00" * (36 * 1024 * 1024))
            subprocess.run([mformat_bin, "-i", str(esp_img), "-F", "-v", "UNIXNU_ESP", "::"], env=c_env, check=True)
            created_dirs: set[str] = set()
            for rel, data in esp_files.items():
                parts = rel.strip("/").split("/")
                cur = ""
                for d in parts[:-1]:
                    cur = f"{cur}/{d}" if cur else d
                    if cur not in created_dirs:
                        subprocess.run(["mmd", "-i", str(esp_img), f"::/{cur}"], env=c_env, check=True)
                        created_dirs.add(cur)
                with tempfile.NamedTemporaryFile(delete=False) as tf:
                    tf.write(data)
                    tmp_name = tf.name
                try:
                    subprocess.run(["mcopy", "-o", "-i", str(esp_img), tmp_name, f"::/{rel}"], env=c_env, check=True)
                finally:
                    os.unlink(tmp_name)
            probe = subprocess.run(["/sbin/fsck_msdos", "-n", str(esp_img)], capture_output=True, text=True)
            created_lfn = (
                probe.returncode != 0
                and "Warning: Invalid long filename entry for volume label" in probe.stdout
            )
        if not created_lfn:
            make_fat32_image(esp_img, 36, esp_files)
            raw = bytearray(esp_img.read_bytes())
            bps, spc, rsvd, nfats = struct.unpack_from("<HBHB", raw, 11)
            fatsz = struct.unpack_from("<I", raw, 36)[0]
            root_clus = struct.unpack_from("<I", raw, 44)[0]
            root_off = (rsvd + nfats * fatsz + (root_clus - 2) * spc) * bps
            # Shift existing root directory entries down by 32 bytes and insert an LFN entry
            # directly before the volume label entry at slot 0.
            root_cluster = bytearray(raw[root_off : root_off + bps * spc])
            vol_entry = bytes(root_cluster[0:32])
            # FAT32 volume label: ATTR_VOLUME_ID (0x08), optionally with ATTR_ARCHIVE (0x20)
            # as emitted by macOS newfs_msdos (0x28), never ATTR_LONG_NAME (0x0F),
            # ATTR_DIRECTORY (0x10), or reserved high bits (0x40/0x80).
            self.assertEqual(
                vol_entry[11] & 0xDF,
                0x08,
                f"expected FAT32 volume label at root entry 0 (got attr=0x{vol_entry[11]:02x})",
            )
            chk = 0
            for b in vol_entry[:11]:
                chk = (((chk & 1) << 7) + (chk >> 1) + b) & 0xFF
            lfn = bytearray(32)
            lfn[0] = 0x41  # last LFN entry #1
            lfn[11] = 0x0F  # ATTR_LONG_NAME
            lfn[13] = chk
            name_u16 = "UNIXNU_ESP\x00".encode("utf-16-le") + b"\xff\xff\xff\xff"
            lfn[1:11] = name_u16[0:10]
            lfn[14:26] = name_u16[10:22]
            lfn[28:32] = name_u16[22:26]
            new_cluster = bytes(lfn) + bytes(root_cluster[:-32])
            raw[root_off : root_off + len(new_cluster)] = new_cluster
            esp_img.write_bytes(bytes(raw))
            probe = subprocess.run(["/sbin/fsck_msdos", "-n", str(esp_img)], capture_output=True, text=True)
            self.assertNotEqual(probe.returncode, 0, "fixture must trigger fsck_msdos -n non-zero exit")
            self.assertIn("Warning: Invalid long filename entry for volume label", probe.stdout)

        # Build a signed .opdpkg containing a kernel + companion app
        seed = os.urandom(32)
        key_file = work / "test463.ed25519.key"
        key_file.write_text(seed.hex() + "\n", encoding="utf-8")
        apps_dir = work / "Apps"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.5.4", encoding="utf-8")
        new_app = work / "AppBuild" / "OPDTouchControl.app"
        (new_app / "Contents").mkdir(parents=True)
        (new_app / "Contents/version.txt").write_text("v0.5.5", encoding="utf-8")
        boot_img = work / "opd2515-v0.5.5-boot.img"
        make_synthetic_boot_img(
            boot_img,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": shared_vroot,
                "kernel.macho.trustcache": shared_tc,
                "kernel.macho.gpuaddon": shared_gpu,
            },
            "cpus=8 smp=1 opd-test=463",
        )
        ota_out = work / "ota-out"
        res_manifest = subprocess.run(
            [
                sys.executable, str(BUILD_MANIFEST_PY),
                "--boot-img", str(boot_img),
                "--release", "v0.5.5",
                "--channel", "stable",
                "--git-sha", "9f465b00",
                "--min-efi-version", "0x3d,0x3e-74ed59f",
                "--key", str(key_file),
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app}",
                "--out", str(ota_out),
                "--pack-opdpkg",
            ],
            capture_output=True, text=True, check=True,
        )
        pub_hex = [
            ln.split("->")[-1].strip()
            for ln in res_manifest.stdout.splitlines()
            if "Ed25519 Public Key" in ln
        ][0]
        opdpkg = ota_out / "opd2515-v0.5.5.opdpkg"

        env_base = {
            "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
            "OPD_OTA_SUPPORT_DIR": str(support_dir),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_MOCK_BUILD_INFO": "release=v0.5.4 git=11111111 abi=v1 boot=esp vroot=none esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0",
        }

        # 1. stage-next MUST succeed AND write pendingCommit (companions NOT skipped!)
        rc, st = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], env_base)
        self.assertEqual(rc, 0, st)
        self.assertTrue(st["ok"], st)
        self.assertEqual(st["data"]["defaultEntry"], "macos-next")
        self.assertIsNotNone(st["data"].get("pendingCommit"), "pendingCommit companions must be staged after benign LFN warning")
        self.assertEqual(st["data"]["pendingCommit"]["release"], "v0.5.5")

        # 2. promote-stable on the same legacy ESP MUST also succeed
        env_promote = dict(env_base)
        env_promote["OPD_OTA_MOCK_BUILD_INFO"] = "release=v0.5.5 git=9f465b00 abi=v1 boot=esp vroot=none esp_found=1 esp_rw=0"
        env_promote["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        # Clear pendingCommit as if commit-pending already ran on boot
        state_file = support_dir / "state.json"
        st_json = json.loads(state_file.read_text(encoding="utf-8"))
        st_json.pop("pendingCommit", None)
        state_file.write_text(json.dumps(st_json), encoding="utf-8")

        rc_p, st_p = self._run_updater(["promote-stable", "--json"], env_promote)
        self.assertEqual(rc_p, 0, st_p)
        self.assertTrue(st_p["ok"], st_p)
        self.assertEqual(st_p["data"]["defaultEntry"], "macos-stable")
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), new_kernel)

    def test_default_workspace_space_free_and_legacy_tool_fallback(self) -> None:
        """Issue #438: OPDLocalBuilderBridge.workspaceURL defaults to space-free /Library/OPDUpdater/builder,
        while honoring explicit overrides and finding legacy zstd/python before migration."""
        probe_src = self.td / "probe_ws.swift"
        probe_src.write_text(
            """import Foundation
@main struct ProbeWS {
    static func main() {
        print(OPDLocalBuilderBridge.defaultWorkspaceURL.path)
        print(OPDLocalBuilderBridge.legacyWorkspaceURL.path)
        print(OPDLocalBuilderBridge.workspaceURL.path)
    }
}
""",
            encoding="utf-8",
        )
        probe_bin = self.td / "probe_ws"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        subprocess.run(
            [
                "swiftc", "-parse-as-library", "-sdk", sdk,
                str(UPDATER_DIR.parent / "OPDTouchControl" / "OPDL10n.swift"),
                str(UPDATER_DIR / "OPDUpdaterCore.swift"),
                str(UPDATER_DIR / "OPDUpdaterSystem.swift"),
                str(probe_src),
                "-framework", "Foundation", "-framework", "CryptoKit",
                "-framework", "IOKit", "-framework", "Security",
                "-o", str(probe_bin),
            ],
            check=True,
        )
        clean_env = {k: v for k, v in os.environ.items() if k not in ("OPD_OTA_BUILDER_ROOT", "OPD_OTA_SUPPORT_DIR")}
        lines = subprocess.check_output([str(probe_bin)], env=clean_env, text=True).splitlines()
        self.assertEqual(lines, [
            "/Library/OPDUpdater/builder",
            "/Library/Application Support/OPDUpdater/builder",
            "/Library/OPDUpdater/builder",
        ])
        self.assertFalse(any(ch.isspace() for ch in lines[0]))

        # OPD_OTA_SUPPORT_DIR still isolates tests cleanly
        sup_env = dict(clean_env, OPD_OTA_SUPPORT_DIR="/tmp/opd-sup-test")
        sup_lines = subprocess.check_output([str(probe_bin)], env=sup_env, text=True).splitlines()
        self.assertEqual(sup_lines[2], "/tmp/opd-sup-test/builder")

        # OPD_OTA_BUILDER_ROOT wins over OPD_OTA_SUPPORT_DIR
        ov_env = dict(sup_env, OPD_OTA_BUILDER_ROOT="/tmp/opd-explicit-ws")
        ov_lines = subprocess.check_output([str(probe_bin)], env=ov_env, text=True).splitlines()
        self.assertEqual(ov_lines[2], "/tmp/opd-explicit-ws")


if __name__ == "__main__":
    unittest.main(verbosity=2)
