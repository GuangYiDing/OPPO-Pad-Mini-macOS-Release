#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline L0/L1 regression checks for OPD2515 UniXNU kernel & submodule patches.

Validates:
  1. board/opd2515/patches/xnu/series integrity (no missing, orphaned, duplicate,
     or out-of-order patches; every patch contains valid unified-diff headers).
  2. Safety invariants for critical kernel patches (0023..0029) and exclusion of
     known-conflicting upstream patches (e.g. macos-owner-volume-group alongside
     0022, or macos-gpu-bundle-stale-dylib-cleanup alongside Turnip).
  3. Submodule patch directories (unixnu, darwinboot, xnuprelink, ramblock,
     armsmmu4k) are non-empty, valid unified diffs, and wired into setup_build.sh.
  4. board.toml retains required safety settings (gpu_backend stays m2v/Turnip;
     no accidental sleep-disabled/rosv regression).
  5. When work/UniXNU is checked out locally:
     - NativeRamBlock.cpp preserves all 7 RamPagePool inline-patch anchors used
       by build-opd2515-drivers.py (and leaves zero unpatched IOMallocZero(4096)).
     - XnuPrelink Python unit tests (test_*.py) pass.
     - setup_build.sh passes `bash -n`.
"""
from __future__ import annotations

import ast
import json
import os
import plistlib
import re
import struct
import subprocess
import sys
import tomllib
import unittest
from pathlib import Path
from unittest import mock

RELEASE_ROOT = Path(__file__).resolve().parents[1]
BOARD_DIR = RELEASE_ROOT / "board" / "opd2515"
PATCHES_DIR = BOARD_DIR / "patches"
XNU_DIR = PATCHES_DIR / "xnu"
SERIES_FILE = XNU_DIR / "series"
SETUP_SH = RELEASE_ROOT / "scripts" / "setup_build.sh"
BUILD_DRIVERS_PY = BOARD_DIR / "scripts" / "build-opd2515-drivers.py"
UNIXNU_DIR = RELEASE_ROOT / "work" / "UniXNU"


def _parse_series(path: Path) -> list[str]:
    entries: list[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line)
    return entries


def _is_valid_unified_diff(path: Path) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"^---\s+\S+", text, re.M) and re.search(r"^\+\+\+\s+\S+", text, re.M))


class UniXnuKernelPatchTests(unittest.TestCase):
    def test_xnu_series_matches_disk_and_is_ordered(self) -> None:
        self.assertTrue(SERIES_FILE.is_file(), f"Missing {SERIES_FILE}")
        entries = _parse_series(SERIES_FILE)
        self.assertGreater(len(entries), 10, "XNU patch series unexpectedly short")
        self.assertEqual(len(entries), len(set(entries)), "Duplicate entries in XNU patch series")

        on_disk = sorted(p.name for p in XNU_DIR.glob("*.patch"))
        self.assertEqual(sorted(entries), on_disk, "Mismatch between series file and *.patch files on disk")

        # Monotonic 4-digit numeric prefix ordering
        nums = []
        for name in entries:
            m = re.match(r"^(\d{4})-", name)
            self.assertIsNotNone(m, f"Patch missing 4-digit prefix: {name}")
            nums.append(int(m.group(1)))
            self.assertTrue(_is_valid_unified_diff(XNU_DIR / name), f"Invalid unified diff: {name}")
        self.assertEqual(nums, sorted(nums), f"XNU patch series out of numeric order: {nums}")

    def test_no_conflicting_upstream_patches(self) -> None:
        entries = _parse_series(SERIES_FILE)
        joined = "\n".join(entries)
        forbidden = [
            "macos-owner-volume-group",          # conflicts with 0022-opd2515-system-data-flag-and-bindfs-root-name
            "macos-gpu-bundle-stale-dylib",      # deletes libvulkan_freedreno.dylib needed by Adreno 829 Turnip
            "native-wifi-association-event",     # duplicates 0012-wifi-kev-cluster-mbuf
            "macos-dyld-16k-image-alignment",    # overlaps 0021-opd2515-vm-align-64bit-user-va-16k
        ]
        for bad in forbidden:
            self.assertNotIn(bad, joined, f"Conflicting upstream patch must not be added to series: {bad}")

    def test_critical_patch_invariants(self) -> None:
        entries = set(_parse_series(SERIES_FILE))
        required = {
            "0022-opd2515-system-data-flag-and-bindfs-root-name.patch": [
                "vfs_setmntsystemdata",
                "VOL_CAP_FMT_VOL_GROUPS",
            ],
            "0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch": [
                "UPL_HAS_NEEDED",
                "ml_timebase_user_fixup",
            ],
            "0024-upstream-native-ktrace-bg-policy.patch": [
                "ktrace-bg",
                "native_ktrace_bg_allowed",
            ],
            "0025-upstream-arm64-connectivity-tg-isolation.patch": [
                "THREAD_GROUP_FLAGS_STRICT_TIMERS",
                "splsched",
                "native_task_isolate_thread_group",
            ],
            "0026-upstream-native-non-cprotect-compat.patch": [
                "MNT_CPROTECT",
                "*retval = 4;",
            ],
            "0027-upstream-bindfs-stable-fsid-uuid-and-ls-store-persist.patch": [
                "bindfs_stable_boot_fsid",
                "ATTR_VOL_UUID",
            ],
            "0028-upstream-macos-jetsam-swap-policy.patch": [
                "swap_high_pct",
                "XNU_TARGET_OS_OSX",
                "vm: macOS proactive swap watermark",
            ],
            "0029-upstream-macos-gpu-bundles-sandbox-map.patch": [
                "gpu-bundle-mmap",
                "gpu-addon",
                "/Library/GPUBundles",
            ],
            "0030-opd2515-rosv-shared-space-and-iokit-volgroup.patch": [
                "native_union_apply_data_space",
                "native_union_get_paired_bsd_names",
                "native_rosv_copy_property",
                "native_rosv_wrap_child_iterator",
                "native_rosv_volgroup_excluded_proc",
                "native_owner_macos_materialize_library_apple",
            ],
            "0033-opd2515-arm64-amp-edge-scheduler.patch": [
                "#define __ARM_AMP__",
                "opd2515_amp_mode",
                "opd2515_amp_ready",
                "opd2515_cluster_qos_mask",
                "opd2515_sched_get_amp_status",
            ],
            "0034-opd2515-ufs-ddr-qos-guard.patch": [
                "sm8845_ufs_get_io_ops",
                "sm8845_ufs_get_inflight",
                "sm8845_ufs_set_io_boost_hook",
                "g_ufs_read_active",
            ],
            "0035-opd2515-builtin-boot-args.patch": [
                "extern char PE_builtin_boot_args[];",
                "PE_parse_boot_argn_internal(PE_builtin_boot_args",
            ],
            "0036-opd2515-reboot-android-0x3e-and-bootguard.patch": [
                "REBOOT_REASON_ANDROID",
                "0x3eu",
                "reboot android",
                "sm8845_usbcon_psci_reset",
            ],
            "0037-opd2515-ufs-esp-write-window.patch": [
                "opd_ufs_is_gpt_basic_data_guid",
                "opd_ufs_validate_fat32_bpb",
                "opd_ufs_validate_esp_geometry",
                "sm8845_ufs_esp_get_info",
                "sm8845_ufs_esp_set_lease",
                "sm8845_ufs_esp_write_blocks",
                "OPD_UFS_ESP_MAX_LEASE_S",
            ],
            "0040-opd2515-necp-standalone-signing-identifier.patch": [
                "NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER",
                "kernel_policy->cond_signing_identifier != NULL",
                "cs_identity_get",
            ],
            "0041-opd2515-vmm-hide-1024-and-space-escape.patch": [
                "static char vmm_hide[1024];",
                "item[i] == '+' && pname[i] == ' '",
                "__builtin_arm_yield()",
            ],
            "0042-opd2515-hide-zero-cpu-frequency-sysctls.patch": [
                "sysctl_cpu_frequency",
                "OPD2515",
                "#if 0",
                "ENOENT",
            ],
            "0043-opd2515-osproductversion-cap-proc-filter.patch": [
                "opd2515_osver_cap.h",
                "opd2515_osver_cap_resolve",
                "opd2515_osver_cap_hits",
                "osver-cap",
                "26C5035r",
                "27.2",
                "__builtin_arm_yield()",
            ],
            "0044-opd2515-cs-bitmap-skip-text-fixup-pages.patch": [
                "cs_text_fixup_page_targeted",
                "cs_timebase_page_has_fixup",
                "fixup_skip_bitmap",
                "CS_BITMAP_CHECK",
                "CS_BITMAP_SET",
            ],
            "0049-opd2515-gear-picture-in-data.patch": [
                "pexpert/pexpert/GearImage.h",
                '__attribute__((section("__DATA,__data")))',
            ],
            "0060-opd2515-busy-threads-to-prime.patch": [
                "unsigned int opd2515_amp_busy = 1;",
                "thread->th_sched_bucket != TH_BUCKET_SHARE_DF || opd2515_amp_busy == 0",
                "get_threadtask(thread) == kernel_task",
            ],
            "0061-opd2515-prime-ui-guard.patch": [
                "unsigned int opd2515_prime_ui_guard = 0;",
                "unsigned int opd2515_prime_ui_hint = 0;",
                "opd2515_prime_ui_active",
                "opd2515_prime_ui_blocks",
                "<= OPD2515_AMP_BUSY_ENTER",
            ],
            "0050-opd2515-platform-sleep.patch": [
                "arm64_platform_sleep_hook(TRUE);",
                "arm_init_cpu(cpu_data_ptr, 0);",
                "arm64_platform_sleep_hook(FALSE);",
                "gSleepDisabledFlag && opd2515_sleep_ready == 0",
            ],
            "0051-opd2515-usbcon-frames-stopped.patch": [
                "now - still_since >= 2000000ULL",
                "now - last_reconn_us >= 10000000ULL",
                'usbcon_soft_reconnect("frames stopped");',
            ],
            "0052-opd2515-sleep-late-clients.patch": [
                "if (IS_ROOT_DOMAIN && fNotifyClientArray) {",
                "fResponseArray->getObject(i) != kOSBooleanTrue && client != NULL",
                "getPMRootDomain()->getNotificationClientName(client)",
                # Every line names the service, its power state change and the notification phase.
                '[pm] late (%s %u->%lu, %s): %s',
                "getName(), getPowerState(), fHeadNotePowerState, getNotificationPhaseString(fOutOfBandParameter),",
                # logAppTimeouts and logClientTimeouts: programs by pid, root domain drivers by name
                '[pm] no answer (%s %u->%lu, %s): pid %d %s',
                '[pm] no answer (%s %u->%lu, %s): %s',
                "getNotificationPhaseString(context->notifyType), clientName);",
            ],
            "0087-opd2515-cs-lazy-fetch-skip-pagein-throttle.patch": [
                "!(fault_info != NULL && fault_info->fi_cs_lazy_fetch)",
                "object->paging_in_progress > vm_object_pagein_throttle",
            ],
            "0088-opd2515-timebase-user-fixup-page-tail.patch": [
                "for (unsigned int i = 0; i + 9 <= nwords; i++)",
                "os_atomic_add(&ml_timebase_user_fixups, changed, release);",
                "CS_TB_TAIL_WORDS 9",
                "os_atomic_load(&ml_timebase_user_fixups, acquire)",
                "page_off > PAGE_SIZE - CS_TB_TAIL_LEN",
                "cs_timebase_find_hits(source, length, (uint64_t)offset, tb_hits);",
                "cs_timebase_find_hits(source, length, base_offset, tb_hits);",
            ],
            "0089-opd2515-shared-auth-cache.patch": [
                # Only where the whole boot has one set of keys, and with a way back.
                "+#if HAS_NATIVE_PAC\n",
                '+static TUNABLE(bool, shared_region_common_auth, "shared-auth", true);',
                "+static const bool shared_region_common_auth = false;",
                # The way back: with shared-auth=0 a signed section is only recorded, as before.
                "+\t\tif (!shared_region_common_auth) {\n+\t\t\tkr = KERN_SUCCESS;\n+\t\t\tgoto done;\n+\t\t}\n",
                "+\t\tos_atomic_inc(&shared_region_auth_remaps, relaxed);",
                # arm64 programs do not authenticate: they keep their private, unsigned mapping.
                "+\tif (shared_region_common_auth && use_ptr_auth) {\n+\t\tgoto done;",
                # The pager of the shared mapping signs, and holds no reference to the region that holds it.
                "+\t\t*si = *recorded;\n+\t\tsi->si_slide_info_entry = slide_info_entry;\n+\t\tsi->si_shared_region = NULL;\n"
                "+\t\tvm_object_reference(si->si_slide_object);\n+\t\tjop_key = ml_default_jop_pid();",
                "VME_OFFSET(tmp_entry), si, jop_key);",
            ],
        }
        for name, needles in required.items():
            self.assertIn(name, entries, f"Required patch missing from series: {name}")
            text = (XNU_DIR / name).read_text(encoding="utf-8")
            for needle in needles:
                self.assertIn(needle, text, f"Expected invariant {needle!r} missing in {name}")
        # SM8845 Aff1=0..5/Aff2=0..1 MUST NOT define HAS_CLUSTER (breaks phys_cluster_id assert).
        amp_patch = (XNU_DIR / "0033-opd2515-arm64-amp-edge-scheduler.patch").read_text(encoding="utf-8")
        self.assertNotIn("#define HAS_CLUSTER", amp_patch, "0033 must never define HAS_CLUSTER on SM8845")
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn('"armcpu-edge=1"', board_toml, "board.toml must pass armcpu-edge=1 for sched_edge_cpu_init_completed")

    def test_upstream_p0_patches_do_not_overlap_each_other(self) -> None:
        touched: dict[str, list[str]] = {}
        for p in sorted(XNU_DIR.glob("002[4-9]-*.patch")):
            for m in re.finditer(r"^\+\+\+ b/(.+)$", p.read_text(encoding="utf-8"), re.M):
                touched.setdefault(m.group(1), []).append(p.name)
        overlaps = {f: ps for f, ps in touched.items() if len(ps) > 1}
        self.assertEqual(overlaps, {}, f"Unexpected file overlaps among 0024..0029: {overlaps}")

    def test_unixnu_fork_wired_into_setup_build(self) -> None:
        self.assertTrue(SETUP_SH.is_file(), f"Missing {SETUP_SH}")
        setup_text = SETUP_SH.read_text(encoding="utf-8")
        self.assertIn('UNIXNU_URL="https://github.com/GuangYiDing/UniXNU.git"', setup_text)
        self.assertIn('UNIXNU_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'UNIXNU_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn('GBL_URL="https://github.com/GuangYiDing/gbl_root_canoe.git"', setup_text)
        self.assertIn('GBL_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'GBL_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn("submodule sync --recursive", setup_text)
        self.assertIn("submodule update --init --recursive", setup_text)

        # Migrated patch directories must not linger to avoid dual-source drift.
        for migrated in ("unixnu", "darwinboot", "xnuprelink", "ramblock", "armsmmu4k", "adrenometal", "efisp"):
            self.assertFalse(
                (PATCHES_DIR / migrated).exists(),
                f"Stale migrated patch dir still exists: {PATCHES_DIR / migrated}",
            )

        gitmodules = UNIXNU_DIR / ".gitmodules"
        if gitmodules.is_file():
            gm_text = gitmodules.read_text(encoding="utf-8")
            for sub, name in (
                ("drivers/ArmCpu", "ArmCpu"),
                ("drivers/DarwinBoot", "DarwinBoot"),
                ("drivers/RamBlock", "RamBlock"),
                ("kits/ArmSmmu4K", "ArmSmmu4K"),
                ("kits/XnuPrelink", "XnuPrelink"),
                ("drivers/AdrenoMetal", "AdrenoMetal"),
            ):
                self.assertIn(
                    f"url = https://github.com/GuangYiDing/{name}.git",
                    gm_text,
                    f".gitmodules missing GuangYiDing fork URL for {sub}",
                )

        res = subprocess.run(["bash", "-n", str(SETUP_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, f"setup_build.sh syntax error: {res.stderr}")

    def test_ramblock_inline_patch_anchors_match(self) -> None:
        rb_cpp = UNIXNU_DIR / "drivers" / "RamBlock" / "NativeRamBlock.cpp"
        if not rb_cpp.is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        rb = rb_cpp.read_text(encoding="utf-8")
        anchors = [
            '#include "SparseDisk.h"',
            '  SeedDisk big = {};',
            '              if (!self->sparse.pages[i]) {\n                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));',
            '    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;',
            '  if(sparse.pages||isBig){\n    struct Operations {\n      IOMemoryDescriptor *buffer;\n      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}\n      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}\n      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}\n    } ops={buffer};',
            '    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);',
            '    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);\n    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};',
        ]
        for idx, anchor in enumerate(anchors):
            self.assertIn(anchor, rb, f"NativeRamBlock.cpp missing build-opd2515-drivers.py anchor #{idx}")
            rb = rb.replace(anchor, "/*PATCHED*/", 1)
        self.assertNotIn("IOMallocZero(4096)", rb, "Unpatched IOMallocZero(4096) remains in NativeRamBlock.cpp")

    def test_ramblock_disk_anchors_match(self) -> None:
        rb_cpp = UNIXNU_DIR / "drivers" / "RamBlock" / "NativeRamBlock.cpp"
        if not rb_cpp.is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        rb = rb_cpp.read_text(encoding="utf-8")
        for anchor in (
            "          stageFree = (1u << stageCount) - 1;",
            "    uint64_t done = 0, waited = gated - entered;\n",
            "    completion->action(completion->target, completion->parameter, result, done);\n",
            "// A direct-mode request, without the gate (see stagePool for what it locks).",
            "  uint8_t *buf = takeStage();\n",
            "  StoreOps store; store.cached = writeBack;\n",
            "  if (!write && bytes > (uint64_t) kStagePages * 4096) {",
            "  giveStage(buf);\n  return *actual == bytes",
            "    bool cached = false;\n    bool read(uint64_t b, uint32_t n, void *d) { ",
            "    bool write(uint64_t b, uint32_t n, const void *s) { return cached",
            "  static constexpr unsigned kReadExtra = 3;",
        ):
            self.assertEqual(rb.count(anchor), 1, f"build-opd2515-drivers.py needs exactly one: {anchor!r}")

    def test_xnuprelink_unit_tests_pass(self) -> None:
        xp_dir = UNIXNU_DIR / "kits" / "XnuPrelink"
        if not xp_dir.is_dir():
            self.skipTest("work/UniXNU/kits/XnuPrelink not checked out")
        env = dict(os.environ)
        env.pop("SDKROOT", None)
        res = subprocess.run(
            [sys.executable, "-m", "unittest", "discover", "-s", str(xp_dir), "-p", "test_*.py"],
            cwd=str(xp_dir),
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(res.returncode, 0, f"XnuPrelink unit tests failed:\n{res.stdout}\n{res.stderr}")

    def test_apple_id_vmm_hide_and_identity_contracts(self) -> None:
        # 1. PE_builtin_boot_args in KeyStoreProbe.cpp: strong symbol, required Apple ID + Continuity daemons,
        #    and vmm-hide value strictly within 0041's 1023-byte buffer cap (with AMFI/WindowServer/watchdogd excluded).
        ks = (BOARD_DIR / "package" / "KeyStoreProbe.cpp").read_text(encoding="utf-8")
        m = re.search(
            r'char\s+PE_builtin_boot_args\s*\[\s*\]\s*=\s*((?:"[^"]*"\s*)+);',
            ks,
        )
        self.assertIsNotNone(m, "KeyStoreProbe.cpp missing strong PE_builtin_boot_args[] definition")
        self.assertNotIn("__attribute__((weak))", ks, "Kernel drivers must not define weak symbols")
        builtin_val = "".join(re.findall(r'"([^"]*)"', m.group(1)))
        vm = re.search(r'(?:^|\s)vmm-hide=(\S+)', builtin_val)
        self.assertIsNotNone(vm, f"PE_builtin_boot_args missing vmm-hide=...: {builtin_val!r}")
        vmm_hide = vm.group(1)
        self.assertLessEqual(
            len(vmm_hide), 1023,
            f"vmm-hide value exceeds 0041 1023-byte truncation cap ({len(vmm_hide)} bytes)",
        )
        procs = set(vmm_hide.split(","))
        for req in (
            "adid", "fairplayd", "fairplaydeviceidentityd", "akd", "apsd", "bluetoothd",
            "useractivityd", "UniversalControl", "AirPlay+Receiver",
            "ContinuityCaptureAgent", "SidecarRelay", "SidecarDisplayAgent",
            "avconferenced", "callservicesd", "chronod", "iPhone+Mirroring",
        ):
            self.assertIn(req, procs, f"vmm-hide missing required daemon {req!r}")
        for forbidden in ("amfid", "WindowServer", "watchdogd"):
            self.assertNotIn(forbidden, procs, f"vmm-hide must never hide {forbidden!r}")
        for tok in procs:
            self.assertLessEqual(len(tok), 31, f"vmm-hide token exceeds 31-char proc_best_name limit: {tok!r}")

        oc = re.search(r'(?:^|\s)osver-cap=(\S+)', builtin_val)
        self.assertIsNotNone(oc, f"PE_builtin_boot_args missing osver-cap=...: {builtin_val!r}")
        osver_cap = oc.group(1)
        self.assertLessEqual(
            len(osver_cap), 1023,
            f"osver-cap value exceeds 0043 1023-byte truncation cap ({len(osver_cap)} bytes)",
        )
        cap_procs = set(osver_cap.split(","))
        for req in ("Skydive", "SkydiveHelper", "SkyComputerUseService", "SkyComputerUseClient", "CUALockScreenGuardian"):
            self.assertIn(req, cap_procs, f"osver-cap missing required process {req!r}")
        words = builtin_val.split(" ")   # a missing blank between two of the strings would swallow a switch
        for switch in ("platform-sleep=1", "opd-gpu-restart=1", "opd-dispidle=1", "opd-quiet=1"):
            self.assertIn(switch, words, f"PE_builtin_boot_args missing {switch}")
        self.assertNotIn("opd-dog", builtin_val, "patch 0048 reads opd-dog from the loader's line only: it belongs into board.toml")
        for forbidden in ("launchd", "WindowServer", "amfid", "watchdogd", "ChatGPT"):
            self.assertNotIn(forbidden, cap_procs, f"osver-cap must not cap {forbidden!r}")
        for tok in cap_procs:
            self.assertLessEqual(len(tok), 31, f"osver-cap token exceeds 31-char proc_best_name limit: {tok!r}")
        self.assertNotIn("Skydive", procs, "vmm-hide must never hide Skydive (breaks ParavirtualizedVideoEncoder)")

        # 1b. VideoToolbox LowLatencyRateControl three-gate contract:
        #     Gate 1: VtHost advertises Apple AVE encoder IDs (VideoProcessing whitelist);
        #     Gate 2: Opd2515VideoProbe publishes exact 14-char "arm-io,vmapple" (NOT "arm-io,vmapple1")
        #             on IODeviceTree:/arm-io for VCPRealtimeEncoder passthrough.
        vt_wire = (BOARD_DIR / "package" / "qcom_iris" / "kernel" / "VtWire.h").read_text(encoding="utf-8")
        vt_host = (BOARD_DIR / "package" / "qcom_iris" / "kernel" / "VtHost.cpp").read_text(encoding="utf-8")
        vid_probe = (BOARD_DIR / "package" / "Opd2515VideoProbe.cpp").read_text(encoding="utf-8")
        self.assertIn("com.apple.videotoolbox.videoencoder.ave.avc", vt_wire)
        self.assertIn("com.apple.videotoolbox.videoencoder.ave.hevc", vt_wire)
        self.assertNotIn("com.unixnu.videoencoder.iris.avc", vt_host)
        self.assertNotIn("com.unixnu.videoencoder.iris.hevc", vt_host)
        self.assertIn('kArmIoVmappleCompat[15] = "arm-io,vmapple";', vt_wire)
        self.assertNotIn('"arm-io,vmapple1"', vid_probe)
        self.assertIn("kArmIoVmappleCompat", vid_probe)

        # 2. board.toml kernel_args stays well under DarwinBoot's 1023-byte CommandLine limit
        #    and carries the appstoreagent cross-container fixup.
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn("appstoreagent,6d3388,412a009021801f91,c12a009021803391", board_toml)
        ka_m = re.search(r'kernel_args\s*=\s*\[(.*?)\]', board_toml, re.S)
        self.assertIsNotNone(ka_m, "board.toml missing kernel_args array")
        args_list = re.findall(r'"([^"]+)"', ka_m.group(1))
        cmdline = " ".join(args_list)
        self.assertLess(
            len(cmdline), 1000,
            f"board.toml kernel_args too close to 1023-byte DarwinBoot cap ({len(cmdline)} bytes)",
        )

        # 3. Opd2515Ethernet prefers /chosen/mac-address-wifi0 and publishes IOPrimaryInterface on en0.
        eth = (BOARD_DIR / "package" / "Opd2515Ethernet.cpp").read_text(encoding="utf-8")
        self.assertIn('"mac-address-wifi0"', eth)
        self.assertIn('"IOPrimaryInterface"', eth)

        # 4. Opd2515BtService derives per-device Bluetooth MAC from /chosen/unique-chip-id.
        bt_svc = (BOARD_DIR / "package" / "Opd2515BtService.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2515_bt_default_mac", bt_svc)
        self.assertIn('"unique-chip-id"', bt_svc)

    def test_dualboot_ux_0x3e_scale4_and_boot_guard_contracts(self) -> None:
        # 1. Both unixnu.toml.template copies stay in sync and carry [ui] scale = 4 + Boot Guard.
        rel_tmpl = (RELEASE_ROOT / "releases" / "efi" / "unixnu.toml.template").read_text(encoding="utf-8")
        brd_tmpl = (BOARD_DIR / "configs" / "unixnu.toml.template").read_text(encoding="utf-8")
        self.assertEqual(rel_tmpl, brd_tmpl, "releases/efi and board/opd2515/configs unixnu.toml.template drifted")
        self.assertRegex(rel_tmpl, r"(?m)^\[ui\]\s*$")
        self.assertRegex(rel_tmpl, r"(?m)^scale\s*=\s*4\s*$")
        self.assertRegex(rel_tmpl, r'(?m)^fallback\s*=\s*"macos-stable"\s*$')
        self.assertRegex(rel_tmpl, r"(?m)^max_failures\s*=\s*2\s*$")

        # 2. gbl_root_canoe fork (opd2515 branch) supports both 0x3d (GBL Fastboot)
        #    and 0x3e (one-shot Normal Boot / Android) when checked out locally.
        gbl_dir = next(
            (
                cand
                for cand in (
                    RELEASE_ROOT / "work" / "gbl_root_canoe",
                    RELEASE_ROOT.parent / "work" / "gbl_root_canoe",
                )
                if (cand / "submodules" / "uefi" / "edk2" / "QcomModulePkg").is_dir()
            ),
            None,
        )
        if gbl_dir is not None:
            qcom_pkg = gbl_dir / "submodules" / "uefi" / "edk2" / "QcomModulePkg"
            gbl_src = "\n".join(
                (qcom_pkg / rel).read_text(encoding="utf-8")
                for rel in (
                    "Application/LinuxLoader/LinuxLoader.c",
                    "Application/LinuxLoader/SuperFbEntries.c",
                    "Application/LinuxLoader/SuperFbMenu.h",
                    "Library/FastbootLib/FastbootCmds.c",
                    "Library/FastbootLib/FastbootMain.c",
                )
            )
            for needle in (
                "ResetReason == 0x3d",
                "ResetReason == 0x3e",
                "SfbLaunchNormalBootEntry",
                "ABL_normal.efi",
                "SfbLaunchEntry (&Menu.Entry[Match], TRUE, FALSE)",
                "0x3d,0x3e-74ed59f",
            ):
                self.assertIn(needle, gbl_src, f"gbl_root_canoe fork missing {needle!r}")

        # 3. prepare_esp_upgrade.ensure_ui_scale injects or updates [ui] scale cleanly.
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu
        sample_no_ui = 'version = 1\n\n[boot]\ntimeout = 3\n\n[kits]\nautoload = false\n'
        patched, changed = peu.ensure_ui_scale(sample_no_ui, 4)
        self.assertTrue(changed)
        self.assertIn("[ui]\nscale = 4\n", patched)
        patched2, changed2 = peu.ensure_ui_scale(patched, 4)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)
        bg_patched, bg_changed = peu.ensure_boot_guard(patched2)
        self.assertTrue(bg_changed)
        self.assertIn('fallback = "macos-stable"\n', bg_patched)
        self.assertIn("max_failures = 2\n", bg_patched)
        bg_patched2, bg_changed2 = peu.ensure_boot_guard(bg_patched)
        self.assertFalse(bg_changed2)
        self.assertEqual(bg_patched2, bg_patched)

    def test_esp_upgrade_rejects_data_reset_args(self) -> None:
        with mock.patch.object(sys, "path", [str(RELEASE_ROOT / "scripts"), *sys.path]):
            import prepare_esp_upgrade as peu

        # RamBlock 9e5962d NativeRamBlock.cpp:269-272 discards the Data overlay for
        # 1 and 2. XNU pexpert/gen/bootargs.c also accepts bare keys and other radices.
        entry = '[[entry]]\ntype = "xnu"\nargs = "{}"\n'
        for arg in (
            "data-reset=1", "data-reset=2", "data-reset", "data-reset=01",
            "data-reset=0x2", "data-reset=0b1", "data-reset=1 data-reset=0",
            "data-reset=0 data-reset=2", r"data\u002dreset=1", r"-v\tdata-reset=2",
        ):
            with self.subTest(arg=arg), self.assertRaises(ValueError):
                peu.parse_xnu_args(entry.format(f"-v\t{arg} debug=0"))

        # Only the selected XNU args are staged. An install menu can have its
        # own confirmation arguments, and unrelated keys/values must survive.
        safe = "-v  data-reset=0 my-data-reset=1 data-reset-log=2 other=data-reset=1"
        menu = entry.format(safe) + '[[entry]]\nid = "install"\nconfirm_args = ["data-reset=1"]\n'
        self.assertEqual(peu.parse_xnu_args(menu), safe)

    def test_esp_upgrade_refuses_reset_before_staging(self) -> None:
        import io
        import tempfile

        with mock.patch.object(sys, "path", [str(RELEASE_ROOT / "scripts"), *sys.path]):
            import prepare_esp_upgrade as peu

        def extract(_image: Path, dest: Path) -> str:
            for name in peu.PAYLOAD_FILES:
                (dest / name).write_bytes(b"payload")
            return '[[entry]]\ntype = "xnu"\nargs = "-v data-reset=1"\n'

        with tempfile.TemporaryDirectory() as tmp:
            image, out = Path(tmp) / "once.img", Path(tmp) / "stage"
            image.touch()
            argv = ["prepare_esp_upgrade.py", str(image), "--out", str(out)]
            with (
                mock.patch.object(sys, "argv", argv),
                mock.patch.object(sys, "stdout", io.StringIO()),
                mock.patch.object(sys, "stderr", io.StringIO()) as err,
                mock.patch.object(peu, "extract_ramdisk_bytes", return_value=b""),
                mock.patch.object(peu, "extract_from_fat32", extract),
            ):
                self.assertNotEqual(peu.main(), 0)
            self.assertIn("data-reset", err.getvalue())
            self.assertFalse(out.exists())

    def test_esp_restage_checks_menu_before_replacing_outputs(self) -> None:
        import io
        import tempfile

        with mock.patch.object(sys, "path", [str(RELEASE_ROOT / "scripts"), *sys.path]):
            import prepare_esp_upgrade as peu

        def extract(_image: Path, dest: Path) -> str:
            for name in peu.PAYLOAD_FILES:
                (dest / name).write_bytes(b"new " + name.encode())
            return '[[entry]]\ntype = "xnu"\nargs = "-v generation=B"\n'

        def snapshot(folder: Path) -> dict[Path, bytes]:
            return {p.relative_to(folder): p.read_bytes() for p in folder.rglob("*") if p.is_file()}

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / "new.img"
            image.touch()
            prior = root / "previous.toml"
            prior.write_bytes(b'[[entry]]\r\nid = "macos-stable"\r\nargs = "stable"\r\n'
                              b'[[entry]]\r\nid = "macos-next"\r\nargs = "old"\r\n')
            bad = root / "bad.toml"
            bad.write_bytes(b"\xff")
            other = root / "other.toml"
            other.write_text('[[entry]]\nid = "other"\nargs = "old"\n', encoding="utf-8")

            def stage(out: Path, menu: Path, scale: int) -> tuple[int, str]:
                argv = ["prepare_esp_upgrade.py", str(image), "--out", str(out), "--slot", "next",
                        "--existing-toml", str(menu), "--set-ui-scale", str(scale), "--enable-boot-guard"]
                with (
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(sys, "stdout", io.StringIO()),
                    mock.patch.object(sys, "stderr", io.StringIO()) as err,
                    mock.patch.object(peu, "extract_ramdisk_bytes", return_value=b""),
                    mock.patch.object(peu, "extract_from_fat32", side_effect=extract),
                ):
                    return peu.main(), err.getvalue()

            missing = root / "missing.toml"
            for menu, scale, expected in ((missing, 4, 1), (other, 4, 1), (bad, 4, 1),
                                          (prior, 0, 2), (prior, 13, 2)):
                with self.subTest(menu=menu.name, scale=scale):
                    out = root / f"stage-{menu.name}-{scale}"
                    (out / "Payloads").mkdir(parents=True)
                    (out / "Payloads/kernel-next.macho").write_bytes(b"old kernel")
                    (out / "Payloads/SHA256SUMS-next.txt").write_bytes(b"old checksums")
                    (out / "kernel-args.txt").write_bytes(b"old args")
                    (out / "unixnu.toml").write_bytes(prior.read_bytes())
                    before = snapshot(out)
                    rc, error = stage(out, menu, scale)
                    self.assertEqual(rc, expected)
                    self.assertIn("ERROR:", error)
                    self.assertEqual(snapshot(out), before)

            fresh = root / "fresh"
            self.assertEqual(stage(fresh, missing, 4)[0], 1)
            self.assertFalse(fresh.exists())
            self.assertEqual(stage(fresh, prior, 4), (0, ""))
            doc = tomllib.loads((fresh / "unixnu.toml").read_text(encoding="utf-8"))
            self.assertEqual([e["args"] for e in doc["entry"]], ["stable", "-v generation=B"])
            self.assertEqual(doc["ui"]["scale"], 4)
            self.assertEqual(doc["boot"]["fallback"], "macos-stable")
            self.assertEqual((fresh / "Payloads/kernel-next.macho").read_bytes(), b"new kernel.macho")

    def test_esp_ui_scale_with_inline_comment(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        original = 'version = 1\r\n[ui] # menu\r\nscale = 7 # portrait\r\n[kits]\r\nautoload = false\r\n'
        updated, changed = peu.ensure_ui_scale(original, 4)
        self.assertTrue(changed)
        self.assertEqual(tomllib.loads(updated), {
            "version": 1, "ui": {"scale": 4}, "kits": {"autoload": False},
        })
        self.assertIn("# portrait", updated)
        self.assertIn("[kits]\r\nautoload = false\r\n", updated)
        self.assertEqual(peu.ensure_ui_scale(updated, 4), (updated, False))

    def test_esp_option_insertion_after_unterminated_line(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1\n[ui]', 'version = 1\n[ui]\n# menu'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_ui_scale(source, 4)
                self.assertEqual(tomllib.loads(updated)["ui"]["scale"], 4)
        for source in ('version = 1\n[boot]', 'version = 1\n[boot]\ntimeout = 3',
                       'version = 1\n[boot] # menu\ntimeout = 3'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_boot_guard(source)
                self.assertEqual(tomllib.loads(updated)["boot"]["fallback"], "macos-stable")
                self.assertEqual(tomllib.loads(updated)["boot"]["max_failures"], 2)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_esp_boot_guard_preserves_root_keys_and_slots(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1', 'version = 1\n\n[[entry]]\nid = "macos-stable"\nargs = "old"\n'):
            with self.subTest(source=source):
                before = tomllib.loads(source)
                updated, changed = peu.ensure_boot_guard(source)
                after = tomllib.loads(updated)
                self.assertTrue(changed)
                self.assertEqual(after.pop("boot"), {
                    "fallback": "macos-stable", "max_failures": 2,
                    "boot_guard_platform": "qcom-sm8845",
                })
                self.assertEqual(after, before)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_panel_mask_matches_coloros_codec(self) -> None:
        import hashlib
        import runpy
        import struct

        # Independent reference: ColorOS 17.0.2.300 RcMaskEncodeImage on the
        # fitted 1680x2520 A8 mask, four 420 px slices. No vendor assets needed.
        mask = runpy.run_path(str(BOARD_DIR / "package" / "panel_mask.py"))
        offsets, words = mask["encode_panel"]()
        self.assertEqual(offsets, [0, 242, 355, 468, 710, 954, 956, 958])
        self.assertEqual(len(words), 1202)
        data = struct.pack("<1202Q", *words)
        self.assertEqual(hashlib.sha256(data).hexdigest(),
                         "e34f2c58d3a3c94162a214066a7f99e85575a5ec3c7353dabcddb531495113e7")

    @unittest.skipUnless(os.environ.get("OPD_DSC_DIR"), "OPD_DSC_DIR: folder with the 26C5035r dyld_shared_cache files")
    def test_shared_cache_text_fixups_match_the_cache(self) -> None:
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        body = re.search(r"(?m)^text_fixups\s*=\s*\[(.*?)^\]", board_toml, re.S).group(1)
        entries = re.findall(r'"(dyld_shared_cache_[^"]+)"', re.sub(r"#.*", "", body))
        self.assertTrue(entries)
        for entry in entries:
            name, off, orig, _ = entry.split(",")
            with self.subTest(entry=entry), open(Path(os.environ["OPD_DSC_DIR"]) / name, "rb") as f:
                f.seek(int(off, 16))
                self.assertEqual(f.read(len(orig) // 2).hex(), orig)

    def test_display_rounded_corners_text_fixups_and_adt(self) -> None:
        import hashlib

        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")

        # 1. [adt.product.u32] invariants for OPD2515's 4-corner rounded display (no camera notch/island)
        prod_m = re.search(r"\[adt\.product\.u32\](.*?)(?:\n\[|\Z)", board_toml, re.S)
        self.assertIsNotNone(prod_m, "board.toml missing [adt.product.u32] section")
        prod_sec = prod_m.group(1)
        self.assertRegex(prod_sec, r'(?m)^"artwork-device-subtype"\s*=\s*1986\b')
        self.assertRegex(prod_sec, r'(?m)^"has-round-cornered-mac-display"\s*=\s*1\b')
        self.assertRegex(prod_sec, r'(?m)^"partially-occluded-display"\s*=\s*0\b')

        # 2. Validate every text_fixups entry against XNU native-text-fixup.patch constraints
        entries = tomllib.loads(board_toml)["payload"]["text_fixups"]
        # 41 base + 3 WiFi/audio (#250) + 36 fractional HiDPI (#450) + 12 AirPlay mirror (#447) = 92/128.
        self.assertEqual(len(entries), 92)
        self.assertLessEqual(len(entries), 128)
        self.assertEqual(len(set(entries)), len(entries))
        limit_patch = "0038-opd2515-text-fixup-max-64.patch"
        self.assertIn(limit_patch, _parse_series(SERIES_FILE))
        patch = (XNU_DIR / limit_patch).read_text(encoding="utf-8")
        self.assertIn("+#define CS_TEXT_FIXUP_MAX 128", patch.splitlines())
        occupied: set[tuple[str, int]] = set()
        parsed: dict[tuple[str, int], tuple[bytes, bytes]] = {}
        for entry in entries:
            self.assertLess(len(entry), 160, f"text_fixup entry exceeds 160-byte XNU buffer: {entry}")
            parts = entry.split(",")
            self.assertEqual(len(parts), 4, f"Malformed text_fixup entry: {entry}")
            name, off_hex, orig_hex, repl_hex = parts
            self.assertTrue(name, f"Empty target name in text_fixup: {entry}")
            off = int(off_hex, 16)
            self.assertEqual(off % 4, 0, f"Unaligned ARM64 instruction offset 0x{off:x} in {entry}")
            orig = bytes.fromhex(orig_hex)
            repl = bytes.fromhex(repl_hex)
            self.assertEqual(len(orig), len(repl), f"Mismatched orig/repl length in {entry}")
            self.assertGreater(len(orig), 0, f"Empty patch bytes in {entry}")
            self.assertLessEqual(len(orig), 16, f"Fixup exceeds CS_TEXT_FIXUP_BYTES=16: {entry}")
            self.assertNotEqual(orig, repl, f"No-op text_fixup entry: {entry}")
            self.assertLessEqual(
                (off & 0xFFF) + len(orig), 0x1000,
                f"text_fixup crosses 4K page boundary: {entry}",
            )
            for pos in range(off, off + len(orig)):
                self.assertNotIn((name, pos), occupied, f"Overlapping text_fixups at {name}+0x{pos:x}")
                occupied.add((name, pos))
            parsed[name, off] = (orig, repl)

        # SkyLight 26C5035r: ten cave chunks, the emplace hook, two stores and ClearScissor.
        cache = "dyld_shared_cache_arm64e.01"
        rx_base = 0x180400000
        cave_va, hook_va = 0x1826AED00, 0x18291E45C
        cave = bytearray()
        for va in range(cave_va, cave_va + 160, 16):
            self.assertIn((cache, va - rx_base), parsed, f"Missing SkyLight cave chunk at {va:#x}")
            orig, repl = parsed[cache, va - rx_base]
            self.assertEqual(orig, bytes(16), f"Expected zero padding at {va:#x}")
            cave.extend(repl)
        self.assertEqual(hashlib.sha256(cave).hexdigest(),
                         "28cf3ad02b81163e129b5ed9546f57a5666f316222341dae24809002ee696fb5")

        self.assertIn((cache, hook_va - rx_base), parsed, f"Missing SkyLight hook at {hook_va:#x}")
        original, hook = parsed[cache, hook_va - rx_base]
        self.assertEqual(original, bytes.fromhex("031da84e"))
        self.assertEqual(cave[:4], original)  # Replay mov v3.16b, v8.16b before the guards.
        self._assert_arm64_branch(hook_va, int.from_bytes(hook, "little"), cave_va)
        self._assert_arm64_branch(cave_va + 156, int.from_bytes(cave[-4:], "little"), hook_va + 4)

        # STR St, [Xn, #0x68] uses a four-byte scaled immediate. Only St changes.
        for va, base_reg, scale_reg in ((0x1826EFAA4, 20, 11), (0x182886990, 23, 8)):
            with self.subTest(composite_destination=hex(va)):
                self.assertIn((cache, va - rx_base), parsed)
                store_s0 = 0xBD000000 | ((0x68 // 4) << 10) | (base_reg << 5)
                self.assertEqual(parsed[cache, va - rx_base],
                                 (struct.pack("<I", store_s0), struct.pack("<I", store_s0 | scale_reg)))

        self.assertEqual(parsed[cache, 0x252AA4C],
                         (bytes.fromhex("4300791e6400791e"), bytes.fromhex("4300691e6400691e")))
        self._assert_quartzcore_backdrop(parsed)
        self._assert_quartzcore_fractional_rendering(parsed)

        # AppKit -[NSCGSWindow _updateLayer]: FMOV D0, #2.0 -> #2.625.
        appkit_offset = 0x18B0E675C - 0x188400000
        self.assertEqual(entries[-1], "dyld_shared_cache_arm64e.03,2ce675c,0010601e,00b0601e")
        self.assertEqual(parsed["dyld_shared_cache_arm64e.03", appkit_offset],
                         (struct.pack("<I", 0x1E601000), struct.pack("<I", 0x1E60B000)))

        # 3. Required rounded-corner, orientation-aware Menu Bar height, ATLM cursor & DP mirroring fixups (26C5035r)
        # QuartzCore IOMFBDisplay::clone_update: allow MetalContext::copy_surface GPU fallback for Display Mirroring
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x5DFDE50), parsed)
        # QuartzCore IOMFBDisplay::use_assembly_surface: force GPU assembly when render rect != output rect
        # (enables 2.5x 1344x2016 / 2.625x 1280x1920 HiDPI without patching detachable_layer_impl)
        self.assertIn("dyld_shared_cache_arm64e.03,5de5d24,09030037,18000014", entries)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x5DE5D24), parsed)
        self.assertNotIn(("dyld_shared_cache_arm64e.03", 0x5AFAC80), parsed)
        self.assertEqual(0x5DE5D24 % 4, 0)
        use_asm_orig, use_asm_repl = parsed[("dyld_shared_cache_arm64e.03", 0x5DE5D24)]
        self.assertEqual((len(use_asm_orig), len(use_asm_repl)), (4, 4))
        self.assertEqual(
            (use_asm_orig, use_asm_repl),
            (bytes.fromhex("09030037"), bytes.fromhex("18000014")),
        )
        # CoreUI part=9 (Dynamic Island) suppression
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD28C), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD7B4), parsed)
        # SkyLight evaluate_display_parts 4-corner geometric-mean 117px radius
        for base in (0x246C398, 0x246C40C, 0x246C480, 0x246C4F4):
            self.assertIn(("dyld_shared_cache_arm64e.01", base), parsed)
            self.assertIn(("dyld_shared_cache_arm64e.01", base + 0x10), parsed)
        # SkyLight evaluate_display_parts orientation-aware Menu Bar height (Portrait 62pt / Landscape 40pt,
        # external flat displays fall through to default 30pt)
        for off in (0x246C614, 0x246C624, 0x246C634):
            self.assertIn(("dyld_shared_cache_arm64e.01", off), parsed)
        # SkyLight WS::Displays::AspectRatio::AspectRatio synthetic 4:3 letterbox suppression (Issue #338):
        # +0x2518c74: `cmp x8, #4` (0xf100111f) -> `b +0x8c` (0x14000023 -> +0x2518d00 loop increment)
        self.assertIn("dyld_shared_cache_arm64e.01,2518c74,1f1100f1,23000014", entries)
        self.assertEqual(
            parsed[("dyld_shared_cache_arm64e.01", 0x2518C74)],
            (bytes.fromhex("1f1100f1"), bytes.fromhex("23000014")),
        )
        orig_w = int.from_bytes(parsed[("dyld_shared_cache_arm64e.01", 0x2518C74)][0], "little")
        repl_w = int.from_bytes(parsed[("dyld_shared_cache_arm64e.01", 0x2518C74)][1], "little")
        self.assertEqual(orig_w, 0xF100111F)  # cmp x8, #4
        self.assertEqual(repl_w & 0xFC000000, 0x14000000)  # ARM64 unconditional B
        self.assertEqual(0x2518C74 + ((repl_w & 0x03FFFFFF) << 2), 0x2518D00)
        # SkyLight ATLM 117px 4-corner cursor clamping (get_simplified_corner_path 9 chunks + WSCursorRestriction commit)
        for idx in range(9):
            self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C06E4 + idx * 16), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C0AF8), parsed)
        self.assertEqual(parsed[("dyld_shared_cache_arm64e.01", 0x24C0AF8)], (bytes.fromhex("60010037"), bytes.fromhex("20010037")))
        # MenuBarAgent (+/-31.0 pt) + AppKit NSMenuBarRepresentation (+31.0 pt) outer horizontal padding
        for off in (0x436410, 0x447874, 0x44802C, 0x448604, 0x448E74, 0x448E9C):
            self.assertIn(("MenuBarAgent", off), parsed)
            orig, repl = parsed[("MenuBarAgent", off)]
            self.assertEqual(len(orig), 4)
            o_word = int.from_bytes(orig, "little")
            r_word = int.from_bytes(repl, "little")
            self.assertEqual(o_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(r_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(o_word & 0x1F, r_word & 0x1F)
            self.assertIn((o_word >> 13) & 0xFF, (0x34, 0xB4))
            self.assertEqual((r_word >> 13) & 0xFF, ((o_word >> 13) & 0xFF) + 0x0B)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x263F27C), parsed)
        # Sharing.framework -[SFDevice updateWithRPIdentity:] case 2 (SameAccountDevice) DF 0x08 <MyiCloud> fixup
        self.assertIn(("dyld_shared_cache_arm64e.07", 0x62C9FF8), parsed)
        self.assertEqual(
            parsed[("dyld_shared_cache_arm64e.07", 0x62C9FF8)],
            (bytes.fromhex("60010036"), bytes.fromhex("1f2003d5")),
        )
        # sharingd -[SDHotspotAgent _companionLinkShouldStart] Instant Hotspot bypass for empty IDS count
        self.assertIn(("sharingd", 0x116E8), parsed)
        self.assertEqual(
            parsed[("sharingd", 0x116E8)],
            (bytes.fromhex("8b000054"), bytes.fromhex("1f2003d5")),
        )
        # rapportd RPRemoteDisplayDaemon BLE MyiCloud peer null-safe IDS fallback + camera capabilities query
        self.assertIn(("rapportd", 0xCF2EC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xCF2EC)],
            (bytes.fromhex("740500b5"), bytes.fromhex("2b000014")),
        )
        self.assertIn(("rapportd", 0xDB3BC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xDB3BC)],
            (bytes.fromhex("c0110054"), bytes.fromhex("1f2003d5")),
        )
        # rapportd AirDrop _appSvcPrePair._tcp bidirectional discovery fixups
        self.assertIn(("rapportd", 0xF77CC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xF77CC)],
            (bytes.fromhex("c1050054"), bytes.fromhex("61000054")),
        )
        self.assertIn(("rapportd", 0x1290B4), parsed)
        self.assertEqual(
            parsed[("rapportd", 0x1290B4)],
            (bytes.fromhex("e0031aaa"), bytes.fromhex("e0031faa")),
        )
        # WiFiCloudSyncEngine readStoreValueForKey: both waitUntilDone arguments become NO (mov w5, #1 -> mov w5, #0).
        # Each entry also matches `mov x2; mov x4` before and the bl after; only the w5 word changes.
        for off, orig_hex in (
            (0x6D0FFD8, "e20314aae40315aa25008052e7223d94"),
            (0x6D10070, "e20315aae40314aa25008052c1223d94"),
        ):
            orig, repl = parsed[("dyld_shared_cache_arm64e.40", off)]
            self.assertEqual(orig.hex(), orig_hex)
            self.assertEqual(orig[8:12], bytes.fromhex("25008052"))
            self.assertEqual(orig[15] & 0xFC, 0x94, "the call after it is a bl")
            self.assertEqual(repl, orig[:8] + bytes.fromhex("05008052") + orig[12:])
        # AudioAccessoryServices _ensureXPCStarted: "no console user" is not reported as a server death.
        # Only the bl to _handleServerDied changes; the instructions around it identify the branch.
        self.assertIn(("dyld_shared_cache_arm64e.17", 0x162DCAC), parsed)
        orig, repl = parsed[("dyld_shared_cache_arm64e.17", 0x162DCAC)]
        self.assertEqual(orig.hex(), "e00314aa14599895a8624db91fc90071")
        self.assertEqual(orig[7] & 0xFC, 0x94, "the replaced instruction is a bl")
        self.assertEqual(repl, orig[:4] + bytes.fromhex("1f2003d5") + orig[8:])
        # UniXNU 26C5035r profile includes zero-conflict USB-C networking / iOS host kexts when checked out
        prof_toml = UNIXNU_DIR / "profiles" / "os" / "macos-27.3-26C5035r" / "profile.toml"
        if prof_toml.is_file():
            prof_txt = prof_toml.read_text(encoding="utf-8")
            for kext_id in (
                "com.apple.driver.usb.cdc.ncm",
                "com.apple.driver.usb.cdc.ecm",
                "com.apple.driver.usb.AppleUSBHostiOSDevice",
                "com.apple.macos.driver.AppleUSBEthernetHost",
            ):
                self.assertIn(f'"{kext_id}"', prof_txt, f"profile.toml missing USB-C Continuity kext {kext_id}")

    def _assert_arm64_branch(self, pc: int, word: int, target: int, *, link: bool = False) -> None:
        self.assertEqual(word >> 26, 0b100101 if link else 0b000101, hex(pc))  # BL or B
        imm26 = word & 0x03FFFFFF
        if imm26 & (1 << 25):
            imm26 -= 1 << 26
        self.assertEqual(pc + 4 * imm26, target, hex(pc))

    def _assert_quartzcore_backdrop(self, parsed: dict[tuple[str, int], tuple[bytes, bytes]]) -> None:
        # 26C5035r .03, UUID 12c09024-bd03-321f-989a-28512b5971dd. The null
        # exit at 0x18decac48 must stay reachable from the other render paths.
        cache = "dyld_shared_cache_arm64e.03"
        self.assertNotIn((cache, 0x5ACAC40), parsed)
        expected = {
            0x5ACAAD0: ("e00314aa37008052f4bb40f9f80f41f9", "b40800b4e00314aa37008052f4bb40f9"),
            0x5ACAB60: ("f44310919f7e06a9e1c31191987efe97", "e10a5b2919a20a94c00300b4fb0300aa"),
            0x5ACAB70: ("89224d293f01086b28c1881ae9731f32", "f4431091e1c31191957efe97892a4d29"),
            0x5ACAB80: ("2001271e0101271e2034a04e0004044e", "e8731f32e01a40fd0040621e02102e1e"),
            0x5ACAB90: ("813640fd21a4200f21d8614e0802f092", "5f01086b019c221e3f01086b009c221e"),
            0x5ACABA0: ("020d084e411ca06e823240fd42a4200f", "4081487a48010054e0031baae1031f2a"),
            0x5ACABB0: ("42d8614e0804e092030d084e601c626e", "e2031f2af2a00a94f60300aae0031baa"),
            0x5ACABC0: ("e21a40fd03106e1e4020631e80020054", "fb0316aafe5eff97db0000b49cf6ffb5"),
            0x5ACABD0: ("0802f0920401679e83e4e16e6304084e", "fc031baafc6b01f9205741f920fcffb5"),
            0x5ACABE0: ("4508601e061ca04ea604086ec01ca36e", "7cfbffb4e06b41f9f55eff97d8ffff17"),
        }
        words = {}
        for off, (preimage, replacement) in expected.items():
            self.assertIn((cache, off), parsed)
            original, patched = parsed[cache, off]
            self.assertEqual((original.hex(), patched.hex()), (preimage, replacement), hex(off))
            for i, word in enumerate(struct.unpack("<4I", patched)):
                words[0x188400000 + off + 4 * i] = word

        # Decode the signed PC-relative displacements, including the backward
        # loop for shape B, the original intersection block and both exits.
        cbz, cbnz, b_hi = 0xB4000000, 0xB5000000, 0x54000008
        for pc, opcode, target in (
            (0x18DECAAD0, cbz | 20, 0x18DECABE4),   # Release A if the intersection is NULL.
            (0x18DECAB68, cbz | 0, 0x18DECABE0),    # Translation failed.
            (0x18DECABA4, b_hi, 0x18DECABCC),       # Both axes infinite, keep the translated shape.
            (0x18DECABC8, cbz | 27, 0x18DECABE0),   # Scaling failed.
            (0x18DECABCC, cbnz | 28, 0x18DECAA9C),  # Intersect B with the exterior.
            (0x18DECABDC, cbnz | 0, 0x18DECAB60),   # Process group + 0x2a8 as B.
            (0x18DECABE0, cbz | 28, 0x18DECAB4C),   # A absent, nothing to release.
        ):
            word = words[pc]
            self.assertEqual(word & 0xFF00001F, opcode, hex(pc))
            imm19 = (word >> 5) & 0x7FFFF
            if imm19 & (1 << 18):
                imm19 -= 1 << 19
            self.assertEqual(pc + 4 * imm19, target, hex(pc))

        for pc, target in (
            (0x18DECAB64, 0x18E1733C8),  # translate
            (0x18DECAB78, 0x18DE6A5CC),  # get_bounds
            (0x18DECABB4, 0x18E172F7C),  # scale
            (0x18DECABC4, 0x18DEA27BC),  # unref translated temporary
            (0x18DECABE8, 0x18DEA27BC),  # unref A on failure
        ):
            self._assert_arm64_branch(pc, words[pc], target, link=True)
        self._assert_arm64_branch(0x18DECABEC, words[0x18DECABEC], 0x18DECAB4C)

        # Translate by Renderer.d8/dc. Select float(device_scale) for each
        # finite axis and 1.0 for the 0x3fffffff sentinel, with zero offsets.
        self.assertEqual(words[0x18DECAB60], 0x29400000 | ((0xD8 // 4) << 15) | (2 << 10) | (23 << 5) | 1)
        self.assertEqual(words[0x18DECAB80], 0x321F73E8)  # mov w8, #0x3ffffffe
        self.assertEqual(words[0x18DECAB84], 0xFD400000 | ((0x30 // 8) << 10) | (23 << 5))
        self.assertEqual(words[0x18DECAB88], 0x1E624000)  # fcvt s0, d0
        self.assertEqual(words[0x18DECAB8C], 0x1E2E1002)  # fmov s2, #1.0
        self.assertEqual(words[0x18DECAB94], 0x1E229C01)  # fcsel s1, s0, s2, ls
        self.assertEqual(words[0x18DECAB9C], 0x1E229C00)  # fcsel s0, s0, s2, ls
        self.assertEqual(words[0x18DECABA0], 0x7A488140)  # ccmp w10, w8, #0, hi
        self.assertEqual((words[0x18DECABAC], words[0x18DECABB0]), (0x2A1F03E1, 0x2A1F03E2))

        # Save owned A on the stack, fetch B from the group and release A
        # from the same stack slot if B or the intersection is NULL.
        self.assertEqual(words[0x18DECABD4], 0xF9000000 | ((0x2D0 // 8) << 10) | (31 << 5) | 28)
        self.assertEqual(words[0x18DECABD8], 0xF9400000 | ((0x2A8 // 8) << 10) | (25 << 5))
        self.assertEqual(words[0x18DECABE4], 0xF9400000 | ((0x2D0 // 8) << 10) | (31 << 5))
        original, guard = parsed[cache, 0x5ACAAD0]
        self.assertEqual(guard[4:], original[:12])  # restore x0, edge replication and x20 on success

    def _assert_quartzcore_fractional_rendering(self, parsed: dict[tuple[str, int], tuple[bytes, bytes]]) -> None:
        # 26C5035r .03: clip_bounds, guarded sparse dirty shape, prepare_layer_image,
        # prepare_layer, prepare_layers_roi and the framing geometryScale divisor.
        cache = "dyld_shared_cache_arm64e.03"
        expected = {
            0x5B3C5D4: ("48f342391f05007141090054621a40fd", "621a40fd03106e1e4020631e20090054"),
            0x5B3CAC8: ("03106e1e4020631e800200540802f092", "2020631ea00200544820601e2d080054"),
            0x5B3CAD8: ("0401679e83e4e06e6304084e4508611e", "610a5b292800022ae8000035e01340f9"),
            0x5B3CAE8: ("261ca14ea604086ec11ca36e4508601e", "4040621e0140201e23d90894a00700b5"),
            0x5B3CAF8: ("061ca04ea604086ec01ca36e0304185e", "380000140090c24f2190c24f07000014"),
            0x5ABED94: ("885243391f050071610fff5488d240b9", "88d240b96800003488524339480f0736"),
            0x5ABEDD8: ("0001621e", "801a40fd"),
            0x5B6CAD4: ("88524339f9031aaa1f050071c1b6ff54", "88d240b96800003488524339a8b00736"),
            0x5B6CB1C: ("0001621e", "801a40fd"),
            0x5B6D028: ("a85243391f050071", "a01a40fd06000014"),
            0x5ABC7E0: ("e202621e", "821a40fd"),
        }
        for offset, (before, after) in expected.items():
            with self.subTest(quartzcore_offset=hex(offset)):
                self.assertEqual(parsed[cache, offset], (bytes.fromhex(before), bytes.fromhex(after)))

    @unittest.skipUnless(sys.platform == "darwin", "CoreGraphics and AppKit required")
    def test_rotate_cli_probe_without_opd_panel(self) -> None:
        import tempfile

        # Compile the real command dispatcher with no panel and a headless probe.
        tablet = RELEASE_ROOT / "tools" / "tablet"
        source = (tablet / "opd-display-rotate.m").read_text(encoding="utf-8")
        before, main, after = source.partition("int main(")
        self.assertTrue(main)
        stubs = """
#define resolveBuiltinDisplayID() kCGNullDirectDisplay
#define runTouchProbe(seconds, limit) ((seconds) == 2.5 && (limit) == 7 ? 0 : 9)
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "rotate"
            subprocess.run(["clang", "-fobjc-arc", "-x", "objective-c", "-I", str(tablet), "-",
                            "-framework", "Cocoa", "-framework", "CoreGraphics", "-o", str(exe)],
                           input=before + stubs + main + after, text=True, check=True)
            for args, expected in [(("probe-touch", "2.5", "--max-events=7"), 0),
                                   (("status",), 1), (("90",), 1)]:
                with self.subTest(args=args):
                    run = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=5)
                    self.assertEqual(run.returncode, expected, run.stderr)

    def test_display_override_plist_contents(self) -> None:
        """Directly parse tools/tablet/DisplayVendorID-610/DisplayProductID-2515 via plistlib."""
        override_plist = (
            RELEASE_ROOT
            / "tools"
            / "tablet"
            / "DisplayVendorID-610"
            / "DisplayProductID-2515"
        )
        self.assertTrue(override_plist.is_file(), f"missing display override plist: {override_plist}")
        data = plistlib.loads(override_plist.read_bytes())
        self.assertIsInstance(data, dict)
        self.assertEqual(data.get("DisplayVendorID"), 0x610)
        self.assertEqual(data.get("DisplayProductID"), 0x2515)

        product_name = data.get("DisplayProductName")
        self.assertIsInstance(product_name, str)
        self.assertTrue(product_name.strip(), "DisplayProductName must be non-empty")
        self.assertEqual(data.get("IOGFlags"), 4)

        # Default resolution: 840x1260 logical (native 2.0x HiDPI on 1680x2520 panel)
        self.assertEqual(
            data.get("default-resolution"),
            struct.pack(">III", 840, 1260, 0),
        )

        # Scaled HiDPI backing resolutions: 1344x2016 (2.5x) and 1280x1920 (2.625x)
        scale_res = data.get("scale-resolutions")
        self.assertIsInstance(scale_res, list)
        expected_entries = [
            struct.pack(">II", 1344, 2016),  # 2.5x HiDPI backing (672x1008 @ 2x)
            struct.pack(">II", 1280, 1920),  # 2.625x HiDPI backing (640x960 @ 2x)
        ]
        self.assertEqual(scale_res, expected_entries)
        for entry in scale_res:
            self.assertIsInstance(entry, bytes)
            self.assertEqual(len(entry), 8)
            w, h = struct.unpack(">II", entry)
            self.assertGreater(w, 0)
            self.assertGreater(h, 0)
            self.assertLessEqual(w, 1680, f"backing width {w} exceeds native 1680 px")
            self.assertLessEqual(h, 2520, f"backing height {h} exceeds native 2520 px")

    def test_legacy_display_content_protection_abi_and_overrides(self) -> None:
        """Verify IOMobileFramebufferLegacy slots 301 & 367 ptrauth ABI and NativeLegacyDisplay zero-protection overrides."""
        abi_path = BOARD_DIR / "scripts" / "legacy-display-26C5035r.json"
        drv_script = BOARD_DIR / "scripts" / "build-opd2515-drivers.py"
        abi = json.loads(abi_path.read_text(encoding="utf-8"))
        drv_src = drv_script.read_text(encoding="utf-8")

        def ptrauth_string_discriminator(name: str) -> int:
            """Independent LLVM CGPointerAuth SipHash-2-4 string discriminator (key b5d4c9eb...428781d4)."""
            mask = (1 << 64) - 1
            rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
            k0, k1 = struct.unpack(
                "<2Q",
                bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4]),
            )
            v = [
                0x736F6D6570736575 ^ k0,
                0x646F72616E646F6D ^ k1,
                0x6C7967656E657261 ^ k0,
                0x7465646279746573 ^ k1,
            ]

            def rounds(n: int) -> None:
                for _ in range(n):
                    v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
                    v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
                    v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
                    v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

            raw = name.encode("ascii")
            full = len(raw) & ~7
            for off in range(0, full, 8):
                m = struct.unpack_from("<Q", raw, off)[0]
                v[3] ^= m; rounds(2); v[0] ^= m
            b = (len(raw) << 56) & mask
            for idx, byte in enumerate(raw[full:]):
                b |= byte << (8 * idx)
            v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xFF; rounds(4)
            return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1

        # Ground-truth 26C5035r kernelcache IOMobileFramebuffer base-class virtual method discriminators
        slot_301_target, slot_301_div = (int(x, 16) for x in abi["slots"][301])
        slot_367_target, slot_367_div = (int(x, 16) for x in abi["slots"][367])
        self.assertEqual(slot_301_target, 0xFFFFFE000AC2F2B8)
        self.assertEqual(slot_301_div, 0xD85A)
        self.assertEqual(slot_367_target, 0xFFFFFE000AC337E8)
        self.assertEqual(slot_367_div, 0x3EDE)
        self.assertEqual(ptrauth_string_discriminator("_ZN19IOMobileFramebuffer22get_protection_optionsEPy"), 0xD85A)
        self.assertEqual(ptrauth_string_discriminator("_ZN19IOMobileFramebuffer15protection_bitsEv"), 0x3EDE)

        # Both slots must be classified (no leftover opaque301 / opaque367 entries) with matching collision aliases
        self.assertNotIn("opaque301", abi["names"])
        self.assertNotIn("opaque367", abi["names"])
        self.assertEqual(abi["methods"].get("getProtectionOptions"), 301)
        self.assertEqual(abi["methods"].get("protectionBits"), 367)
        self.assertEqual(abi["prototypes"].get("getProtectionOptions"), "IOReturn getProtectionOptions(uint64_t *)")
        self.assertEqual(abi["prototypes"].get("protectionBits"), "uint64_t protectionBits()")

        alias_301, sig_301 = abi["names"]["getProtectionOptions"]
        alias_367, sig_367 = abi["names"]["protectionBits"]
        self.assertEqual(sig_301, "EPy")
        self.assertEqual(sig_367, "Ev")
        self.assertEqual(
            ptrauth_string_discriminator(f"_ZN25IOMobileFramebufferLegacy{len(alias_301)}{alias_301}{sig_301}"),
            slot_301_div,
        )
        self.assertEqual(
            ptrauth_string_discriminator(f"_ZN25IOMobileFramebufferLegacy{len(alias_367)}{alias_367}{sig_367}"),
            slot_367_div,
        )

        # NativeLegacyDisplay must override both slots via zero-kernel-dependency opd2515_disp helpers
        self.assertIn("uint64_t protectionBits() override", drv_src)
        self.assertIn("opd2515_disp::displayProtectionBits(primary,dpout)", drv_src)
        self.assertIn("IOReturn getProtectionOptions(uint64_t *options) override", drv_src)
        self.assertIn("opd2515_disp::fillDisplayProtectionOptions(primary,dpout,options)", drv_src)

        # Parse `nld_patches` AST from build-opd2515-drivers.py and verify all anchors apply cleanly to NativeLegacyDisplay.cpp
        drv_tree = ast.parse(drv_src)
        nld_patches_list: list[tuple[str, str]] | None = None
        for node in drv_tree.body:
            if isinstance(node, ast.Assign) and any(
                isinstance(t, ast.Name) and t.id == "nld_patches" for t in node.targets
            ):
                nld_patches_list = ast.literal_eval(node.value)
                break
        self.assertIsNotNone(nld_patches_list, "Failed to locate literal nld_patches list in build-opd2515-drivers.py")
        assert nld_patches_list is not None
        self.assertGreater(len(nld_patches_list), 0)

        nld_cpp = UNIXNU_DIR / "drivers" / "GopFramebuffer" / "NativeLegacyDisplay.cpp"
        if nld_cpp.is_file():
            nld_text = nld_cpp.read_text(encoding="utf-8")
            for idx, (old_s, new_s) in enumerate(nld_patches_list):
                self.assertIn(old_s, nld_text, f"NativeLegacyDisplay.cpp missing nld_patches anchor #{idx}")
                nld_text = nld_text.replace(old_s, new_s, 1)
            self.assertIn("uint64_t protectionBits() override {", nld_text)
            self.assertIn("IOReturn getProtectionOptions(uint64_t *options) override {", nld_text)

    def test_build_identity_without_release_tags(self) -> None:
        import ast
        import hashlib
        import tempfile
        from unittest import mock

        # Importing the whole driver builder would start a macOS kernel build.
        # Compile just the production identity function against real Git checkouts.
        tree = ast.parse(BUILD_DRIVERS_PY.read_text(encoding="utf-8"))
        fn = next(n for n in tree.body if isinstance(n, ast.FunctionDef)
                  and n.name == "_detect_opd_build_identity")
        ns = dict(os=os, subprocess=subprocess, hashlib=hashlib, Path=Path)
        exec(compile(ast.Module(body=[fn], type_ignores=[]), str(BUILD_DRIVERS_PY), "exec"), ns)
        detect = ns[fn.name]

        def git(repo: Path, *args: str) -> str:
            return subprocess.check_output(["git", "-C", str(repo), *args], text=True).strip()

        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(
            os.environ, {"HOME": tmp, "PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1"}, clear=True
        ):
            tagged, shallow = Path(tmp) / "source", Path(tmp) / "shallow"
            package = Path("board/opd2515/package")
            (tagged / package).mkdir(parents=True)
            (tagged / package / "driver.cpp").write_text("original")
            git(tagged, "init", "-q")
            git(tagged, "add", "board")
            git(tagged, "config", "user.name", "Test")
            git(tagged, "config", "user.email", "test@example.invalid")
            git(tagged, "commit", "-qm", "fixture")
            git(tagged, "tag", "v0.5.2")
            git(tagged, "clone", "-q", "--depth=1", "--no-tags", tagged.as_uri(), str(shallow))
            sha = git(shallow, "rev-parse", "--short=8", "HEAD")
            script = Path("board/opd2515/scripts") / BUILD_DRIVERS_PY.name
            ns["__file__"] = str(shallow / script)
            ns["KITS"] = tagged / package
            self.assertEqual(detect(), (sha, "v0.5.2", f"{sha}-clean", False))

            # A tagless personal build must not claim v0.5.0 (issue #139).
            ns["KITS"] = shallow / package
            with self.subTest(case="no tags"):
                self.assertEqual(detect(), (sha, "unknown", f"{sha}-clean", False))

            # A second checkout must not supply a tag or hide dirty board sources.
            git(tagged, "commit", "--allow-empty", "-qm", "unrelated version")
            git(tagged, "tag", "v0.6.0")
            ns["__file__"] = str(tagged / script)
            (shallow / package / "driver.cpp").write_text("edited")
            with self.subTest(case="separate script checkout"):
                actual_sha, release, build_id, dirty = detect()
                self.assertEqual((actual_sha, release, dirty), (sha, "unknown", True))
                self.assertRegex(build_id, rf"^{sha}-[0-9a-f]{{8}}$")

            os.environ.update(OPD_BUILD_SHA="abcd1234", OPD_BUILD_RELEASE="v0.5.3")
            self.assertEqual(detect()[:2], ("abcd1234", "v0.5.3"))
            os.environ["OPD_BUILD_ID"] = "ota-test"
            self.assertEqual(detect(), ("abcd1234", "v0.5.3", "ota-test", False))

    def test_build_identity_wiring_and_parser(self) -> None:
        # 1. Static invariants across build-opd2515-drivers.py, Opd2515HwMon.cpp, and build_and_audit.sh
        drv_py = BUILD_DRIVERS_PY.read_text(encoding="utf-8")
        self.assertIn("OPD2515_BUILD_ID", drv_py)
        self.assertIn("build-identity.json", drv_py)
        self.assertIn("dirty_tag", drv_py)

        hwmon_cpp = (BOARD_DIR / "package" / "Opd2515HwMon.cpp").read_text(encoding="utf-8")
        self.assertIn("build_id=%s slot=%s", hwmon_cpp)
        self.assertIn("[opd-id] build_id=%s", hwmon_cpp)
        self.assertIn("opd2515_boot_guard_slot_name", hwmon_cpp)

        build_sh = (RELEASE_ROOT / "scripts" / "build_and_audit.sh").read_text(encoding="utf-8")
        self.assertIn(".meta.json", build_sh)
        self.assertIn("build-identity.json", build_sh)

        # 2. Functional parser & mismatch tests against workspace scripts/pad_connect.py (if present)
        pad_connect_py = RELEASE_ROOT.parent / "scripts" / "pad_connect.py"
        if pad_connect_py.is_file():
            import importlib.util
            spec = importlib.util.spec_from_file_location("_opd_pad_connect_test", pad_connect_py)
            assert spec and spec.loader
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)

            # New format with build_id + slot + spaces in __DATE__
            p_new = mod.parse_build_info(
                "release=v0.5.0 git=19719f5a sha=19719f5a abi=v1 boot=ramdisk vroot=abc123 "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_09:20:01 model=OPD2515 klog_ring=524288 "
                "build_id=19719f5a-7c3e91b2 slot=ramdisk",
                boottime_raw="{ sec = 1797873600, usec = 0 } Mon Dec 21 09:20:00 2026",
            )
            self.assertEqual(p_new["build_id"], "19719f5a-7c3e91b2")
            self.assertEqual(p_new["boot"], "ramdisk")
            self.assertEqual(p_new["slot"], "ramdisk")
            self.assertEqual(p_new["built"], "Dec 21 2026_09:20:01")
            self.assertEqual(p_new["boottime_sec"], 1797873600)

            # Legacy v0.5.0 ESP format without build_id= or slot=
            p_old = mod.parse_build_info(
                "release=v0.5.0 git=a1c5002f sha=a1c5002f abi=v1 boot=esp vroot=51a95d "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_02:12:33 model=OPD2515 klog_ring=524288",
                boot_guard_raw="sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 confirmed=1",
            )
            self.assertEqual(p_old["build_id"], "a1c5002f")
            self.assertEqual(p_old["boot"], "esp")
            self.assertEqual(p_old["slot"], "stable")

            # Serial [opd-id] line
            p_ser = mod.parse_build_info(
                "build_id=19719f5a-clean release=v0.5.0 git=19719f5a boot=ramdisk slot=ramdisk built=Dec 21 2026_09:25:00"
            )
            self.assertEqual(p_ser["build_id"], "19719f5a-clean")
            self.assertEqual(p_ser["slot"], "ramdisk")

            # Comparison logic: match vs build_id mismatch vs boot mismatch
            meta = {"build_id": "19719f5a-7c3e91b2"}
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="ramdisk")["status"], "match")
            self.assertEqual(mod.compare_build_identity(p_old, meta)["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="esp")["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity({}, meta)["status"], "offline")

    def test_dyld_pager_peek_propagates_interrupted_and_busy(self) -> None:
        """Regression guard: 4K dyld_pager_peek must propagate VM_FAULT_INTERRUPTED /
        VM_FAULT_BUSY to vm_fault (MACH_SEND_INTERRUPTED / KERN_ALREADY_WAITING)
        instead of turning async signals (e.g. Go SIGURG) into fatal SIGBUS,
        and must put peeked backing pages on the speculative queue so they are reclaimable.
        """
        patch = (XNU_DIR / "0009-darwin26-4k-dyld-pager-and-abi.patch").read_text(encoding="utf-8")

        peek_m = re.search(
            r"^\+dyld_pager_peek\((.*?)\n\+\}\n",
            patch,
            re.S | re.M,
        )
        self.assertIsNotNone(peek_m, "dyld_pager_peek() block missing in 0009 patch")
        assert peek_m is not None
        peek_body = peek_m.group(1)

        # Must re-init local_fault and top_page inside retry: so shadow offsets don't accumulate
        self.assertRegex(
            peek_body,
            r"\+retry:\s*\n\+\tlocal_fault = \*fault_info;\s*\n\+\tlocal_fault\.lo_offset = backing_offset;\s*\n\+\tlocal_fault\.hi_offset = backing_offset \+ PAGE_SIZE;",
        )
        self.assertIn("+\ttop_page = VM_PAGE_NULL;", peek_body)

        # Must mirror dyld_pager_data_request()'s vm_fault_page() return-code mapping
        for needle in (
            "+\tcase VM_FAULT_INTERRUPTED:\n+\t\treturn MACH_SEND_INTERRUPTED;",
            "+\tcase VM_FAULT_MEMORY_ERROR:\n+\t\treturn error_code ? error_code : KERN_MEMORY_ERROR;",
            "+\tcase VM_FAULT_BUSY:\n+\t\treturn KERN_ALREADY_WAITING;",
            "+\t\t\tvm_page_speculate(page, FALSE);",
        ):
            self.assertIn(needle, peek_body, f"Missing {needle!r} in dyld_pager_peek()")
        self.assertNotIn("return KERN_RESOURCE_SHORTAGE;", peek_body)

        # dyld_pager_data_request() must bypass SLIDE_ERROR / panic_on_dyld_issue on transient retry codes
        req_idx = patch.find("dyld_pager_data_request(")
        self.assertGreater(req_idx, 0)
        req_body = patch[req_idx:]
        self.assertIn(
            "+\t\t\t\t\tif (kr == MACH_SEND_INTERRUPTED || kr == KERN_ALREADY_WAITING) {\n+\t\t\t\t\t\tgoto done;\n+\t\t\t\t\t}",
            req_body,
        )

    def test_osproductversion_cap_same_source_host_behavior(self) -> None:
        """Compile and run the exact opd2515_osver_cap.h from patch 0043 under ASan+UBSan."""
        import shutil
        import tempfile

        patch_path = XNU_DIR / "0043-opd2515-osproductversion-cap-proc-filter.patch"
        patch_text = patch_path.read_text(encoding="utf-8")

        # Extract bsd/kern/opd2515_osver_cap.h verbatim from the unified diff.
        m = re.search(
            r"^diff --git a/bsd/kern/opd2515_osver_cap\.h b/bsd/kern/opd2515_osver_cap\.h\n"
            r"(?:[^\n]*\n)*?@@ [^\n]+ @@\n(.*?)(?=^diff --git |\Z)",
            patch_text,
            re.M | re.S,
        )
        self.assertIsNotNone(m, "0043 patch missing bsd/kern/opd2515_osver_cap.h diff block")
        assert m is not None
        header_lines = [
            line[1:] for line in m.group(1).splitlines()
            if line.startswith("+") and not line.startswith("+++")
        ]
        header_src = "\n".join(header_lines) + "\n"
        self.assertIn("opd2515_osver_cap_resolve", header_src)

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available for same-source opd2515_osver_cap.h test")

        harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "opd2515_osver_cap.h"

int main(void) {
    const char *list = "Skydive,SkydiveHelper,SkyComputerUseService,CUALockScreenGuardian,Codex+Computer+Use";

    /* Positive cases on macOS 27.3 Beta 1 (26C5035r) */
    const char *r1 = opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.3");
    assert(r1 != NULL && strcmp(r1, "27.2") == 0);
    const char *r2 = opd2515_osver_cap_resolve(list, "SkydiveHelper", "26C5035r", "27.3.0");
    assert(r2 != NULL && strcmp(r2, "27.2") == 0);
    const char *r3 = opd2515_osver_cap_resolve(list, "SkyComputerUseService", "26C5035r", "27.3");
    assert(r3 != NULL && strcmp(r3, "27.2") == 0);
    const char *r4 = opd2515_osver_cap_resolve(list, "CUALockScreenGuardian", "26C5035r", "27.3");
    assert(r4 != NULL && strcmp(r4, "27.2") == 0);

    /* '+' space escape matches space in proc_best_name, not literal '+' or '_' */
    const char *r5 = opd2515_osver_cap_resolve(list, "Codex Computer Use", "26C5035r", "27.3");
    assert(r5 != NULL && strcmp(r5, "27.2") == 0);
    assert(opd2515_osver_cap_resolve(list, "Codex_Computer_Use", "26C5035r", "27.3") == NULL);

    /* Non-matching processes and prefix/suffix traps must stay uncapped */
    assert(opd2515_osver_cap_resolve(list, "launchd", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "WindowServer", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "ChatGPT", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Sky", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive2", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, NULL, "26C5035r", "27.3") == NULL);

    /* Self-disables automatically on any other OS build (e.g. 26C5056a Beta 3 / 26C62 final) */
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C62", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5056a", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26A434", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", NULL, "27.3") == NULL);

    /* Self-disables on any other product version (including "27.30" prefix trap) */
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.2") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.4") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.30") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "26.5") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", NULL) == NULL);

    /* Hot-disable tokens and malformed comma lists */
    assert(opd2515_osver_cap_resolve("0", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve("none", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve("", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(NULL, "Skydive", "26C5035r", "27.3") == NULL);
    const char *r6 = opd2515_osver_cap_resolve(",,Skydive,,", "Skydive", "26C5035r", "27.3");
    assert(r6 != NULL && strcmp(r6, "27.2") == 0);
    assert(opd2515_osver_cap_resolve(",,,", "Skydive", "26C5035r", "27.3") == NULL);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            (tmp_dir / "opd2515_osver_cap.h").write_text(header_src, encoding="utf-8")
            c_file = tmp_dir / "test_osver_cap.c"
            bin_file = tmp_dir / "test_osver_cap"
            c_file.write_text(harness, encoding="utf-8")
            compile_cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wstrict-prototypes",
                "-Wmissing-prototypes", "-Wcast-qual", "-fsanitize=address,undefined",
                f"-I{tmp_dir}", str(c_file), "-o", str(bin_file),
            ]
            c_res = subprocess.run(compile_cmd, capture_output=True, text=True, timeout=30)
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stdout}\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=30)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_usbcon_reconnect_backoff_same_source_host_behavior(self) -> None:
        """Run the self-heal block of usbcon_thread() as the patch series leaves it, on a simulated clock.

        Expected values: the first retries keep the 6 s and 8 s of patch 0016. A wall charger never sends a
        SETUP packet (USB 2.0, 9.3: only a host does), so the retries have to become rare there, but must not end.
        """
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the same-source usbcon test")

        source_path = "bsd/dev/sm8845_usbcon.c"
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(tmp_dir.parent)
            # The series creates this file, so it can be put together without the XNU sources.
            for name in _parse_series(SERIES_FILE):
                if f"+++ b/{source_path}" not in (XNU_DIR / name).read_text(encoding="utf-8"):
                    continue
                res = subprocess.run(
                    ["git", "apply", f"--include={source_path}", str(XNU_DIR / name)],
                    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(res.returncode, 0, f"{name}: {res.stderr}")
            source = (tmp_dir / source_path).read_text(encoding="utf-8")

            thread = source[source.index("\nusbcon_thread(__unused void *arg"):]
            locals_c = thread[thread.index("{") + 1:thread.index("\twhile (")]
            block = thread[thread.index("\t\t/* Auto soft-reconnect on sustained disconnect"):
                           thread.index("\t\tdelay_for_interval(ms, NSEC_PER_MSEC);")]
            manual = thread[thread.index("sreq == 3u) {") + len("sreq == 3u) {"):]
            manual = manual[:manual.index("\n\t\t}")]

            harness = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define os_atomic_load(p, order) (*(p))
#define PE_parse_boot_argn(name, value, size) ((void)(value), 0)
#define DWC(reg) (reg)
#define DSTS 0u
#define S 1000000ull
static struct { uint32_t configured, setups; } u;
static uint64_t usbcon_quiet_until, clock_us, at[4096];
static uint32_t dsts, count, failed;
static uint64_t now_us(void) { return clock_us; }
static uint32_t rd(uint32_t reg) { (void)reg; return dsts; }
static void usbcon_soft_reconnect(const char *why) {
    (void)why;
    if (count < 4096u) at[count++] = clock_us;
    clock_us += 60000u; /* the detach time of the real one */
}
static int manual;
static void host_side(void);
static void run(uint64_t end) {
    memset(&u, 0, sizeof(u));
    clock_us = S; dsts = 0; count = 0; manual = 0;
    @LOCALS@
    for (; clock_us < end; clock_us += 4000u) { /* the thread's idle step */
        host_side();
        if (manual) { /* sysctl kern.opd2515_usbcon_reconnect=1 */
            manual = 0;
            @MANUAL@
        }
        @BLOCK@
    }
}
static int scene;
static void host_side(void) {
    if (scene == 1) { u.configured = 1; dsts = (uint32_t)((clock_us / 125u) & 0x3fffu) << 3; } /* frames go on */
    if (scene == 2 && clock_us > 3600 * S) u.setups = 5; /* a host that gives up in the middle */
    if (scene == 3) { u.configured = 1; dsts = 3u << 18; } /* U3, the frame number stands still */
    if (scene == 4 && clock_us > 3600 * S && clock_us <= 3600 * S + 4000u) manual = 1;
}
#define CHECK(c) do { if (!(c)) { printf("FAIL scene %d: %s (count=%u)\n", scene, #c, count); failed = 1; } } while (0)
int main(void) {
    /* 0: one hour on a wall charger. */
    scene = 0; run(3601 * S);
    CHECK(count >= 4u && at[0] <= 8 * S);
    for (uint32_t i = 1; i < count; i++) {
        uint64_t gap = at[i] - at[i - 1];
        if (i < 4u) CHECK(gap >= 8 * S && gap < 9 * S);
        if (i > 1u) CHECK(gap + 100000u >= at[i - 1] - at[i - 2]);
        if (gap > 65 * S) CHECK(!"no attempt for more than 65 s");
    }
    if (count) CHECK(3601 * S - at[count - 1] <= 65 * S);
    CHECK(count <= 3600u / 60u + 12u);
    printf("wall charger, 1 h: %u reconnects\n", count);

    /* 1: a configured link in use is left alone. */
    scene = 1; run(600 * S);
    CHECK(count == 0u);

    /* 2: after an hour on the charger a host talks once, but never configures: quick attempts again, then rare ones. */
    scene = 2; run(7201 * S);
    uint32_t i = 0;
    while (i < count && at[i] <= 3600 * S) i++;
    CHECK(i + 3u < count && at[i] <= 3665 * S);
    if (i + 3u < count) CHECK(at[i + 3u] - at[i] < 27 * S);
    CHECK(count - i <= 3600u / 60u + 12u);

    /* 3: the suspended link keeps its own 8 s and 10 s. */
    scene = 3; run(100 * S);
    CHECK(count >= 8u && count <= 10u);

    /* 4: the sysctl after an hour on the charger: at once, and quick attempts after it. */
    scene = 4; run(3800 * S);
    for (i = 0; i < count && at[i] <= 3600 * S; i++) { }
    CHECK(i + 3u < count && at[i] <= 3601 * S);
    if (i + 3u < count) CHECK(at[i + 3u] - at[i] < 27 * S);
    return failed;
}
'''.replace("@LOCALS@", locals_c).replace("@MANUAL@", manual).replace("@BLOCK@", block)
            c_file = tmp_dir / "usbcon_backoff.c"
            bin_file = tmp_dir / "usbcon_backoff"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_dlil_compat_rx_stats_same_source_host_behavior(self) -> None:
        """Compile and run all patched code paths of patch 0091 verbatim on the host.

        Covers Issue #459: push-TX IONetworkInterface drivers (en0, awdl0, en1, ap1)
        receive IFCAP_SKYWALK from the compat netif nexus without attaching a
        flowswitch. Splitting fsw_host_sendup() onto dlil_input_skywalk_handler()
        attributes RX stats and LPW strictly by actual receive path with zero
        races across concurrent Skywalk attach/detach transitions.
        """
        import re
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available for same-source dlil_input test")

        patch_name = "0091-opd2515-dlil-compat-rx-stats.patch"
        series = _parse_series(SERIES_FILE)
        self.assertIn(patch_name, series)
        patch_text = (XNU_DIR / patch_name).read_text(encoding="utf-8")

        # Verify all 3 patched files and the fsw_host_sendup -> dlil_input_skywalk_handler wiring.
        self.assertIn("+++ b/bsd/net/dlil.h", patch_text)
        self.assertIn("+++ b/bsd/net/dlil_input.c", patch_text)
        self.assertIn("+++ b/bsd/skywalk/nexus/flowswitch/fsw_dp.c", patch_text)
        self.assertIn("+extern errno_t dlil_input_skywalk_handler(", patch_text)
        self.assertIn("-\tdlil_input_handler(ifp, mbufq_first(host_mq), mbufq_last(host_mq), &s, FALSE, NULL);", patch_text)
        self.assertIn("+\tdlil_input_skywalk_handler(ifp, mbufq_first(host_mq), mbufq_last(host_mq), &s, FALSE, NULL);", patch_text)

        # Slice the bsd/net/dlil_input.c diff section and reconstruct each hunk's post-patch text.
        in_section = patch_text.split("diff --git a/bsd/net/dlil_input.c b/bsd/net/dlil_input.c\n", 1)[1]
        in_section = in_section.split("diff --git ", 1)[0]
        raw_hunks = re.split(r"(?m)^@@ [^\n]+ @@[^\n]*\n", in_section)[1:]
        self.assertEqual(len(raw_hunks), 11, f"Expected 11 dlil_input.c hunks in {patch_name}, found {len(raw_hunks)}")

        hunks: list[str] = []
        for raw in raw_hunks:
            post_lines: list[str] = []
            for ln in raw.splitlines():
                if ln.startswith("-"):
                    continue
                if ln.startswith("+") or ln.startswith(" "):
                    post_lines.append(ln[1:])
            hunks.append("\n".join(post_lines))

        # Hunks 1+2: dlil_input_stats_pending + dlil_input_handler_common + dlil_input_handler + dlil_input_skywalk_handler
        m_h1 = re.search(
            r"(#if SKYWALK\nstatic inline boolean_t\ndlil_input_stats_pending\(.*?dlil_threading_info_ref_t inp = ifp->if_inp;)",
            hunks[1],
            re.DOTALL,
        )
        m_h2 = re.search(
            r"(#if \(DEVELOPMENT \|\| DEBUG\).*?dlil_input_skywalk_handler\(.*?#endif /\* SKYWALK \*/)",
            hunks[2],
            re.DOTALL,
        )
        self.assertIsNotNone(m_h1, "Failed to extract dlil_input_stats_pending/handler header from hunk 1")
        self.assertIsNotNone(m_h2, "Failed to extract handler bodies from hunk 2")
        handlers_src = (
            m_h1.group(1)
            + "\n\tif (__improbable(inp == NULL)) { inp = dlil_main_input_thread; }\n"
            + m_h2.group(1)
        )

        # Hunks 3+4+5+6: dlil_input_async wrapper, trim capture, stats+LPW+trim_dropped add block & main-thread sync block
        m_async_wrap = re.search(
            r"(return dlil_input_async_common\([^\n]+\);)",
            hunks[3],
        )
        m_async_trim = re.search(
            r"(\t\t\ttrim_dropped = dlil_trim_overcomitted_queue_locked\(input_queue, &freeq, &s_adj\);)",
            hunks[4],
        )
        m_async_add = re.search(
            r"(/\* NOTE: use the adjusted parameter, vs the original one \*/\n\tif \(count_stats\) \{.*?\n\t\} else if \(__improbable\(trim_dropped != 0\)\) \{.*?\n\t\})",
            hunks[5],
            re.DOTALL,
        )
        m_async_main = re.search(
            r"(\tif \(inp == dlil_main_input_thread\) \{.*?\n\t\})",
            hunks[6],
            re.DOTALL,
        )
        self.assertIsNotNone(m_async_wrap, "Failed to extract dlil_input_async wrapper from hunk 3")
        self.assertIsNotNone(m_async_trim, "Failed to extract dlil_input_async_common trim_dropped capture from hunk 4")
        self.assertIsNotNone(m_async_add, "Failed to extract dlil_input_async_common add block from hunk 5")
        self.assertIsNotNone(m_async_main, "Failed to extract dlil_input_async_common main-thread sync from hunk 6")
        async_wrap_src = m_async_wrap.group(1)
        async_body_src = (
            "\tif (g_trim_drop > 0) {\n" + m_async_trim.group(1) + "\n\t}\n"
            + m_async_add.group(1) + "\n" + m_async_main.group(1)
        )

        # Hunks 7+8+9: dlil_input_sync wrapper, trim capture + stats/LPW/trim_dropped + sync block
        m_sync_wrap = re.search(
            r"(return dlil_input_sync_common\([^\n]+\);)",
            hunks[7],
        )
        m_sync_trim = re.search(
            r"(\t\ttrim_dropped = dlil_trim_overcomitted_queue_locked\(&inp->dlth_pkts, &freeq, &s_adj\);)",
            hunks[8],
        )
        m_sync = re.search(
            r"(/\* NOTE: use the adjusted parameter, vs the original one \*/\n\tif \(count_stats\) \{.*?"
            r"notify = dlil_input_stats_sync\(ifp, inp\);)",
            hunks[9],
            re.DOTALL,
        )
        self.assertIsNotNone(m_sync_wrap, "Failed to extract dlil_input_sync wrapper from hunk 7")
        self.assertIsNotNone(m_sync_trim, "Failed to extract dlil_input_sync_common trim_dropped capture from hunk 8")
        self.assertIsNotNone(m_sync, "Failed to extract dlil_input_sync_common block from hunk 9")
        sync_wrap_src = m_sync_wrap.group(1)
        sync_body_src = (
            "\tif (g_trim_drop > 0) {\n" + m_sync_trim.group(1) + "\n\t}\n"
            + m_sync.group(1)
        )

        # Hunk 10: dlil_input_thread_cont sync block
        m_thr = re.search(
            r"(#if SKYWALK\n.*?notify = dlil_input_stats_sync\(ifp, inp\);)",
            hunks[10],
            re.DOTALL,
        )
        self.assertIsNotNone(m_thr, "Failed to extract dlil_input_thread_cont block from hunk 10")
        thr_sync_src = m_thr.group(1)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int boolean_t;
typedef int errno_t;
typedef uint32_t u_int32_t;
#define TRUE 1
#define FALSE 0
#define DEVELOPMENT 1
#define NET_THREAD_SYNC_RX 1
#define __improbable(x) (x)
/* Match XNU bsd/net/if.h and bsd/net/if_var_private.h bit values */
#define IFCAP_SKYWALK        0x00000400u
#define IFEF_SKYWALK_NATIVE  0x04000000u
#define os_atomic_add(p, v, order) (*(p) += (v))

struct ifnet;
struct mbuf { int dummy; };
struct thread { int dummy; };
struct dlil_threading_info;

struct ifnet_stat_increment_param {
    uint64_t packets_in, bytes_in, errors_in;
    uint64_t packets_out, bytes_out, errors_out;
    uint64_t collisions, dropped;
};
struct ifnet_stats {
    uint64_t ifi_ipackets;
    uint64_t ifi_ibytes;
    uint64_t ifi_ierrors;
    uint64_t ifi_opackets;
    uint64_t ifi_obytes;
    uint64_t ifi_oerrors;
    uint64_t ifi_collisions;
    uint64_t ifi_iqdrops;
    uint64_t ifi_lpw_ipackets;
};
typedef errno_t (*dlil_input_func)(struct ifnet *, struct mbuf *, struct mbuf *,
    const struct ifnet_stat_increment_param *, boolean_t, struct thread *);
typedef errno_t (*dlil_strategy_func)(struct dlil_threading_info *, struct ifnet *,
    struct mbuf *, struct mbuf *, const struct ifnet_stat_increment_param *,
    boolean_t, struct thread *);

struct dlil_threading_info {
    dlil_strategy_func dlth_strategy;
    struct ifnet_stat_increment_param dlth_stats;
    int dlth_pkts;
};
typedef struct dlil_threading_info *dlil_threading_info_ref_t;

struct ifnet {
    uint32_t if_capabilities;
    uint32_t if_eflags;
    dlil_threading_info_ref_t if_inp;
    volatile dlil_input_func if_input_dlil;
    struct ifnet_stats if_data;
};

static struct { uint64_t ifpu_lpw_rx_packets; } if_ports_used_stats;
static struct dlil_threading_info main_inp_obj;
static struct dlil_threading_info *dlil_main_input_thread = &main_inp_obj;
#if SKYWALK
static int g_lpw_mode = 0;
#endif
static int g_sync_rx_thread = 0;
static uint32_t g_sync_calls = 0;
static uint32_t g_trim_drop = 0;
static uint32_t g_trim_drop_bytes = 0;
#ifndef bzero
#define bzero(p, n) memset((p), 0, (n))
#endif

static uint32_t dlil_trim_overcomitted_queue_locked(int *input_queue, int *freeq,
    struct ifnet_stat_increment_param *stat_delta) {
    (void)freeq;
    uint32_t d = g_trim_drop;
    if ((int)d > *input_queue) d = (uint32_t)*input_queue;
    *input_queue -= (int)d;
    uint32_t db = g_trim_drop_bytes;
    stat_delta->dropped += d;
    if (d < stat_delta->packets_in) stat_delta->packets_in -= d;
    else stat_delta->packets_in = 0;
    if (db < stat_delta->bytes_in) stat_delta->bytes_in -= db;
    else stat_delta->bytes_in = 0;
    return d;
}

#if SKYWALK
static int is_net_lpw_mode(void) { return g_lpw_mode; }
#endif
static int net_thread_is_marked(int flag) { (void)flag; return g_sync_rx_thread; }
static uint32_t qlen(int *q) { (void)q; return 0; }
static void _getq_all(int *q, void *h, void *a, void *b, void *c) {
    (void)q; (void)h; (void)a; (void)b; (void)c;
}

static void dlil_input_stats_add(const struct ifnet_stat_increment_param *s,
    struct dlil_threading_info *inp, struct ifnet *ifp, boolean_t poll) {
    (void)ifp; (void)poll;
    inp->dlth_stats.packets_in += s->packets_in;
    inp->dlth_stats.bytes_in += s->bytes_in;
    inp->dlth_stats.errors_in += s->errors_in;
    inp->dlth_stats.packets_out += s->packets_out;
    inp->dlth_stats.bytes_out += s->bytes_out;
    inp->dlth_stats.errors_out += s->errors_out;
    inp->dlth_stats.collisions += s->collisions;
    inp->dlth_stats.dropped += s->dropped;
}

static boolean_t dlil_input_stats_sync(struct ifnet *ifp, struct dlil_threading_info *inp) {
    g_sync_calls++;
    ifp->if_data.ifi_ipackets += inp->dlth_stats.packets_in;
    ifp->if_data.ifi_ibytes += inp->dlth_stats.bytes_in;
    ifp->if_data.ifi_ierrors += inp->dlth_stats.errors_in;
    ifp->if_data.ifi_opackets += inp->dlth_stats.packets_out;
    ifp->if_data.ifi_obytes += inp->dlth_stats.bytes_out;
    ifp->if_data.ifi_oerrors += inp->dlth_stats.errors_out;
    ifp->if_data.ifi_collisions += inp->dlth_stats.collisions;
    ifp->if_data.ifi_iqdrops += inp->dlth_stats.dropped;
    memset(&inp->dlth_stats, 0, sizeof(inp->dlth_stats));
    return TRUE;
}

static errno_t dlil_input_async_common(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp, boolean_t count_stats);
static errno_t dlil_input_async(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp);
static errno_t dlil_input_sync_common(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp, boolean_t count_stats);
static errno_t dlil_input_sync(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp);

@HANDLERS@

static errno_t dlil_input_async(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp) {
    @ASYNC_WRAP@
}

static errno_t dlil_input_async_common(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp, boolean_t count_stats) {
    (void)m_head; (void)m_tail; (void)tp;
    u_int32_t trim_dropped = 0;
    int *input_queue = &inp->dlth_pkts;
    int freeq = 0;
    struct ifnet_stat_increment_param s_adj = *s;
    boolean_t notify = FALSE;
    inp->dlth_pkts += (int)s->packets_in;
@ASYNC_BODY@
    (void)notify; (void)input_queue; (void)freeq;
    return 0;
}

static errno_t dlil_input_sync(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp) {
    @SYNC_WRAP@
}

static errno_t dlil_input_sync_common(struct dlil_threading_info *inp, struct ifnet *ifp,
    struct mbuf *m_head, struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp, boolean_t count_stats) {
    (void)m_head; (void)m_tail; (void)tp;
    u_int32_t trim_dropped = 0;
    int freeq = 0;
    struct ifnet_stat_increment_param s_adj = *s;
    boolean_t notify = FALSE;
    uint32_t m_cnt = 0;
    int head = 0;
    inp->dlth_pkts += (int)s->packets_in;
@SYNC_BODY@
    (void)m_cnt; (void)head; (void)notify; (void)freeq;
    return 0;
}

static boolean_t sim_thread_cont_dequeue(struct dlil_threading_info *inp, struct ifnet *ifp) {
    boolean_t notify = FALSE;
    inp->dlth_pkts = 0;
@THR_SYNC@
    return notify;
}

#if SKYWALK
static errno_t nx_netif_compat_receive(struct ifnet *ifp, struct mbuf *m_head,
    struct mbuf *m_tail, const struct ifnet_stat_increment_param *s,
    boolean_t poll, struct thread *tp) {
    (void)m_head; (void)m_tail; (void)poll; (void)tp;
    ifp->if_data.ifi_ipackets += s->packets_in;
    ifp->if_data.ifi_ibytes += s->bytes_in;
    if (g_lpw_mode) {
        ifp->if_data.ifi_lpw_ipackets += s->packets_in;
        if_ports_used_stats.ifpu_lpw_rx_packets += s->packets_in;
    }
    return 0;
}
#endif

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void) {
    struct dlil_threading_info inp;
    struct ifnet ifp;
    struct mbuf mb = {0};
    struct ifnet_stat_increment_param s;

    /* 1. Legacy non-Skywalk interface: 1x async/sync; LPW left to dlil_input_packet_list_common. */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    memset(&if_ports_used_stats, 0, sizeof(if_ports_used_stats));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_input_dlil = dlil_input_handler;
#if SKYWALK
    g_lpw_mode = 1;
#endif
    g_sync_rx_thread = 0; g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 3, .bytes_in = 450, .dropped = 1 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_stats.packets_in == 3 && ifp.if_data.ifi_ipackets == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(ifp.if_data.ifi_ipackets == 3 && ifp.if_data.ifi_ibytes == 450 && ifp.if_data.ifi_iqdrops == 1);
    /* Legacy IFCAP_SKYWALK==0 must NOT increment LPW in async/sync (dlil_input_packet_list_common does). */
    CHECK(ifp.if_data.ifi_lpw_ipackets == 0 && if_ports_used_stats.ifpu_lpw_rx_packets == 0);
    inp.dlth_strategy = dlil_input_sync;
    s = (struct ifnet_stat_increment_param){ .packets_in = 2, .bytes_in = 200 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 2 && ifp.if_data.ifi_ipackets == 5 && ifp.if_data.ifi_ibytes == 650 && ifp.if_data.ifi_lpw_ipackets == 0);

    /* 1b. Direct calls to dlil_input_async()/dlil_input_sync() wrappers (hunks 3 & 7) MUST count_stats=TRUE. */
    s = (struct ifnet_stat_increment_param){ .packets_in = 1, .bytes_in = 64 };
    CHECK(dlil_input_async(&inp, &ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(dlil_input_sync(&inp, &ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(ifp.if_data.ifi_ipackets == 7 && ifp.if_data.ifi_ibytes == 778);

    /* 2. Compat netif WITHOUT flowswitch (en0, awdl0, en1, ap1): Issue #459 regression case. */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    memset(&if_ports_used_stats, 0, sizeof(if_ports_used_stats));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    ifp.if_eflags = 0;
    ifp.if_input_dlil = dlil_input_handler;
#if SKYWALK
    g_lpw_mode = 1;
#endif
    g_sync_rx_thread = 0; g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 10, .bytes_in = 15000 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    inp.dlth_strategy = dlil_input_sync;
    s = (struct ifnet_stat_increment_param){ .packets_in = 2, .bytes_in = 128 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 2 && ifp.if_data.ifi_ipackets == 12 && ifp.if_data.ifi_ibytes == 15128 && ifp.if_data.ifi_iqdrops == 0);
    CHECK(inp.dlth_stats.packets_in == 0 && inp.dlth_stats.bytes_in == 0);
#if SKYWALK
    CHECK(ifp.if_data.ifi_lpw_ipackets == 12 && if_ports_used_stats.ifpu_lpw_rx_packets == 12);

    /* 3. Compat netif WITH flowswitch active (fsw_host_sendup -> dlil_input_skywalk_handler). */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    memset(&if_ports_used_stats, 0, sizeof(if_ports_used_stats));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    ifp.if_eflags = 0;
    ifp.if_input_dlil = nx_netif_compat_receive;
    g_lpw_mode = 1; g_sync_rx_thread = 0; g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 100, .bytes_in = 120000 };
    CHECK(nx_netif_compat_receive(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_stats.packets_in == 0 && inp.dlth_stats.bytes_in == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == FALSE);
    inp.dlth_strategy = dlil_input_sync;
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 0);
    CHECK(ifp.if_data.ifi_ipackets == 100 && ifp.if_data.ifi_ibytes == 120000);
    CHECK(ifp.if_data.ifi_lpw_ipackets == 100 && if_ports_used_stats.ifpu_lpw_rx_packets == 100);

    /* 3b. Mid-flight attach race at dlil.c:2105 (both async & sync): input_func selected as
     * dlil_input_handler, then Skywalk flips if_input_dlil BEFORE input_func runs -> MUST still
     * count 1x packets, bytes, AND LPW, and drain promptly on dequeue! */
    inp.dlth_strategy = dlil_input_async;
    ifp.if_input_dlil = dlil_input_handler;
    dlil_input_func selected = ifp.if_input_dlil;
    ifp.if_input_dlil = nx_netif_compat_receive; /* concurrent attach! */
    s = (struct ifnet_stat_increment_param){ .packets_in = 5, .bytes_in = 500 };
    CHECK(selected(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_stats.packets_in == 5);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(g_sync_calls == 1 && ifp.if_data.ifi_ipackets == 105 && ifp.if_data.ifi_ibytes == 120500);
    CHECK(ifp.if_data.ifi_lpw_ipackets == 105);
    /* Same race under NET_THREAD_SYNC_RX: */
    g_sync_rx_thread = 1;
    s = (struct ifnet_stat_increment_param){ .packets_in = 3, .bytes_in = 300 };
    CHECK(selected(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(ifp.if_data.ifi_ipackets == 108 && ifp.if_data.ifi_ibytes == 120800 && ifp.if_data.ifi_lpw_ipackets == 108);
    g_sync_rx_thread = 0;

    /* 3c. Mid-flight detach race: flowswitch detaches (if_input_dlil reset to dlil_input_handler)
     * BEFORE fsw_host_sendup() calls dlil_input_skywalk_handler() -> MUST NOT double-count! */
    ifp.if_input_dlil = dlil_input_handler;
    g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 7, .bytes_in = 700 };
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == FALSE);
    CHECK(g_sync_calls == 0 && ifp.if_data.ifi_ipackets == 108 && ifp.if_data.ifi_lpw_ipackets == 108);

    /* 4. Native Skywalk interface: never counted in DLIL via either handler. */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    memset(&if_ports_used_stats, 0, sizeof(if_ports_used_stats));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    ifp.if_eflags = IFEF_SKYWALK_NATIVE;
    ifp.if_input_dlil = dlil_input_handler;
    g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 4, .bytes_in = 400 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == FALSE);
    inp.dlth_strategy = dlil_input_sync;
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 0 && ifp.if_data.ifi_ipackets == 0 && ifp.if_data.ifi_lpw_ipackets == 0);

    /* 5. Every single field in dlil_input_stats_pending() triggers sync when non-zero. */
    const struct ifnet_stat_increment_param field_cases[8] = {
        { .packets_in = 1 }, { .bytes_in = 1 }, { .errors_in = 1 },
        { .packets_out = 1 }, { .bytes_out = 1 }, { .errors_out = 1 },
        { .collisions = 1 }, { .dropped = 1 },
    };
    for (int i = 0; i < 8; ++i) {
        memset(&inp, 0, sizeof(inp));
        CHECK(dlil_input_stats_pending(&inp) == FALSE);
        inp.dlth_stats = field_cases[i];
        CHECK(dlil_input_stats_pending(&inp) == TRUE);
    }

    /* 6. dlil_main_input_thread: direct compat counts 1x, skywalk_handler does not double-count. */
    memset(&ifp, 0, sizeof(ifp));
    memset(dlil_main_input_thread, 0, sizeof(*dlil_main_input_thread));
    dlil_main_input_thread->dlth_strategy = dlil_input_async;
    ifp.if_inp = NULL;
    ifp.if_capabilities = IFCAP_SKYWALK;
    g_sync_calls = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 2, .bytes_in = 200 };
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 0 && ifp.if_data.ifi_ipackets == 0);
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 1 && ifp.if_data.ifi_ipackets == 2 && ifp.if_data.ifi_ibytes == 200);

    /* 7. LPW disabled negative case: compat netif counts Ipkts/Ibytes but 0 LPW packets. */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    memset(&if_ports_used_stats, 0, sizeof(if_ports_used_stats));
    inp.dlth_strategy = dlil_input_sync;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    g_lpw_mode = 0; g_sync_calls = 0; g_trim_drop = 0; g_trim_drop_bytes = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 6, .bytes_in = 600 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(ifp.if_data.ifi_ipackets == 6 && ifp.if_data.ifi_ibytes == 600);
    CHECK(ifp.if_data.ifi_lpw_ipackets == 0 && if_ports_used_stats.ifpu_lpw_rx_packets == 0);

    /* 8. DLIL local burst-limit queue trimming under count_stats==FALSE (skywalk_handler):
     * MUST record newly trimmed drops into ifi_iqdrops without double-counting upstream packets/bytes. */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    g_sync_calls = 0; g_trim_drop = 4; g_trim_drop_bytes = 400;
    s = (struct ifnet_stat_increment_param){ .packets_in = 10, .bytes_in = 1000 };
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_stats.packets_in == 0 && inp.dlth_stats.bytes_in == 0 && inp.dlth_stats.dropped == 4);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(g_sync_calls == 1 && ifp.if_data.ifi_ipackets == 0 && ifp.if_data.ifi_ibytes == 0 && ifp.if_data.ifi_iqdrops == 4);
    /* Same trim case on dlil_input_sync_common: */
    inp.dlth_strategy = dlil_input_sync;
    g_trim_drop = 3; g_trim_drop_bytes = 300;
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 2 && ifp.if_data.ifi_ipackets == 0 && ifp.if_data.ifi_ibytes == 0 && ifp.if_data.ifi_iqdrops == 7);
    /* Same trim case on dlil_main_input_thread: */
    memset(dlil_main_input_thread, 0, sizeof(*dlil_main_input_thread));
    dlil_main_input_thread->dlth_strategy = dlil_input_async;
    ifp.if_inp = NULL;
    g_trim_drop = 2; g_trim_drop_bytes = 200;
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(g_sync_calls == 3 && ifp.if_data.ifi_ipackets == 0 && ifp.if_data.ifi_ibytes == 0 && ifp.if_data.ifi_iqdrops == 9);
    g_trim_drop = 0; g_trim_drop_bytes = 0;

    /* 8b. Mixed-source queue trimming checks:
     * (i) Skywalk (5x100B) -> Direct (2x100B), trim 2 oldest (200B):
     *     delivered remaining == 5, ifi_ipackets == 5, ifi_iqdrops == 2 (delivered + dropped == 7). */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    s = (struct ifnet_stat_increment_param){ .packets_in = 5, .bytes_in = 500 };
    CHECK(nx_netif_compat_receive(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_pkts == 5 && ifp.if_data.ifi_ipackets == 5);
    g_trim_drop = 2; g_trim_drop_bytes = 200;
    s = (struct ifnet_stat_increment_param){ .packets_in = 2, .bytes_in = 200 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_pkts == 5);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(inp.dlth_pkts == 0 && ifp.if_data.ifi_ipackets == 5 && ifp.if_data.ifi_iqdrops == 2);
    CHECK(ifp.if_data.ifi_ipackets + ifp.if_data.ifi_iqdrops == 7);
    /* (ii) Reverse order Direct (5x1500B unsynced) -> Skywalk (2x64B already ingress-counted),
     *      trim 2 oldest (3000B): matches stock XNU monotonic non-decrementing dlth_stats/if_data
     *      semantics (records trim drops without subtracting prior batches or double-counting Skywalk). */
    memset(&ifp, 0, sizeof(ifp));
    memset(&inp, 0, sizeof(inp));
    inp.dlth_strategy = dlil_input_async;
    ifp.if_inp = &inp;
    ifp.if_capabilities = IFCAP_SKYWALK;
    g_trim_drop = 0; g_trim_drop_bytes = 0;
    s = (struct ifnet_stat_increment_param){ .packets_in = 5, .bytes_in = 7500 };
    CHECK(dlil_input_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_pkts == 5 && inp.dlth_stats.packets_in == 5 && inp.dlth_stats.bytes_in == 7500);
    g_trim_drop = 2; g_trim_drop_bytes = 3000;
    s = (struct ifnet_stat_increment_param){ .packets_in = 2, .bytes_in = 128 };
    CHECK(nx_netif_compat_receive(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(dlil_input_skywalk_handler(&ifp, &mb, &mb, &s, FALSE, NULL) == 0);
    CHECK(inp.dlth_pkts == 5 && inp.dlth_stats.packets_in == 5 && inp.dlth_stats.dropped == 2);
    CHECK(sim_thread_cont_dequeue(&inp, &ifp) == TRUE);
    CHECK(inp.dlth_pkts == 0 && ifp.if_data.ifi_ipackets == 7 && ifp.if_data.ifi_ibytes == 7628 && ifp.if_data.ifi_iqdrops == 2);
    g_trim_drop = 0; g_trim_drop_bytes = 0;
#endif
    return 0;
}
'''
            harness = (
                harness.replace("@HANDLERS@", handlers_src)
                .replace("@ASYNC_WRAP@", async_wrap_src)
                .replace("@ASYNC_BODY@", async_body_src)
                .replace("@SYNC_WRAP@", sync_wrap_src)
                .replace("@SYNC_BODY@", sync_body_src)
                .replace("@THR_SYNC@", thr_sync_src)
            )
            c_file = tmp_dir / "dlil_compat_rx_stats.c"
            c_file.write_text(harness, encoding="utf-8")
            for skywalk_val in (1, 0):
                bin_file = tmp_dir / f"dlil_compat_rx_stats_sw{skywalk_val}"
                c_res = subprocess.run(
                    [cc, "-std=c11", f"-DSKYWALK={skywalk_val}", "-Wall", "-Wextra", "-Werror",
                     "-fsanitize=address,undefined", str(c_file), "-o", str(bin_file)],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(c_res.returncode, 0, f"Compile SKYWALK={skywalk_val} failed:\n{c_res.stderr}")
                r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
                self.assertEqual(r_res.returncode, 0, f"Host test SKYWALK={skywalk_val} failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_usbnet_output_packet_same_source_tx_stats(self) -> None:
        """Verify Opd2515UsbNet::outputPacket() increments Opkts/Oerrs without double-counting Obytes."""
        import re
        import shutil
        import tempfile

        cxx = shutil.which("clang++") or shutil.which("c++")
        if not cxx:
            self.skipTest("No C++ compiler available for same-source UsbNet TX stats test")

        usbnet_src = (RELEASE_ROOT / "board/opd2515/package/Opd2515UsbNet.cpp").read_text(encoding="utf-8")
        m_cap = re.search(r"constexpr\s+(?:uint32_t|size_t)\s+kUsbNetFrameCap\s*=\s*(\d+u?)\s*;", usbnet_src)
        self.assertIsNotNone(m_cap, "Failed to extract kUsbNetFrameCap from Opd2515UsbNet.cpp")
        frame_cap = int(m_cap.group(1).rstrip("u"))
        self.assertEqual(frame_cap, 1536, f"Unexpected kUsbNetFrameCap={frame_cap}")

        m = re.search(
            r"(UInt32 outputPacket\(mbuf_t packet, void \*\) override \{.*?\n    \})",
            usbnet_src,
            re.DOTALL,
        )
        self.assertIsNotNone(m, "Failed to extract Opd2515UsbNet::outputPacket()")
        method_src = m.group(1).replace(" override", "")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            harness = r'''
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

using UInt32 = uint32_t;
struct FakeMbuf { size_t len; uint8_t data[2048]; };
using mbuf_t = FakeMbuf *;
struct FakeIfnet { uint64_t opkts = 0, obytes = 0, oerrs = 0; };
using ifnet_t = FakeIfnet *;
struct FakeIface {
    ifnet_t ifp = nullptr;
    ifnet_t getIfnet() const { return ifp; }
};
using IOEthernetInterface = FakeIface;

static int gActive = 1, gTxRet = 1, gCopyRc = 0, gFreed = 0;
static int sm8845_usbnet_active() { return gActive; }
static int sm8845_usbnet_tx(const void *, uint32_t) { return gTxRet; }
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->len; }
static int mbuf_copydata(mbuf_t m, size_t off, size_t len, void *dst) {
    if (gCopyRc != 0) return gCopyRc;
    memcpy(dst, m->data + off, len);
    return 0;
}
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static void ifnet_stat_increment_out(ifnet_t ifp, uint32_t pkts, uint32_t bytes, uint32_t errs) {
    ifp->opkts += pkts;
    ifp->obytes += bytes;
    ifp->oerrs += errs;
}

struct MockUsbNet {
    static constexpr size_t kUsbNetFrameCap = @FRAME_CAP@u;
    IOEthernetInterface *fInterface = nullptr;
    uint8_t fTxBufArr[2048] = {};
    uint8_t *fTxBuf = fTxBufArr;
    int fLockDummy = 0;
    void *fTxLock = &fLockDummy;
    volatile uint32_t fEnabled = 1u;
    volatile uint32_t fStopping = 0u;
    uint64_t fTxCalls = 0u;
    uint16_t fLastTxEth = 0u;
    void freePacket(mbuf_t) { gFreed++; }

    @METHOD@
};

// Model IONetworkInterface::if_output() under the push output model (counts Obytes once).
static UInt32 push_if_output(MockUsbNet &nic, FakeIfnet &ifp, mbuf_t pkt) {
    if (pkt) ifp.obytes += pkt->len;
    return nic.outputPacket(pkt, nullptr);
}

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main() {
    FakeIfnet ifp;
    FakeIface iface{&ifp};
    MockUsbNet nic;
    nic.fInterface = &iface;
    FakeMbuf pkt{};
    pkt.len = 64u;
    pkt.data[12] = 0x86u; pkt.data[13] = 0xddu;

    /* 1. Normal TX: 1x Opkts, 1x Obytes (not 2x), 0 Oerrs. */
    gActive = 1; gTxRet = 1; gCopyRc = 0; gFreed = 0;
    CHECK(push_if_output(nic, ifp, &pkt) == 0u);
    CHECK(ifp.opkts == 1u && ifp.obytes == 64u && ifp.oerrs == 0u && gFreed == 1);

    /* 2. Ring busy drop: 0 extra Opkts, +64B from if_output() only (0 from outputPacket), +1 Oerrs. */
    gTxRet = 0;
    CHECK(push_if_output(nic, ifp, &pkt) == static_cast<UInt32>(ENOBUFS));
    CHECK(ifp.opkts == 1u && ifp.obytes == 128u && ifp.oerrs == 1u && gFreed == 2);

    /* 3. mbuf_copydata failure: returns ENOBUFS, 0 extra Opkts, +1 Oerrs. */
    gTxRet = 1; gCopyRc = EINVAL;
    CHECK(push_if_output(nic, ifp, &pkt) == static_cast<UInt32>(ENOBUFS));
    CHECK(ifp.opkts == 1u && ifp.obytes == 192u && ifp.oerrs == 2u && gFreed == 3);
    gCopyRc = 0;

    /* 4. Disabled NIC: returns ENOBUFS, +1 Oerrs. */
    nic.fEnabled = 0u; gTxRet = 1;
    CHECK(push_if_output(nic, ifp, &pkt) == static_cast<UInt32>(ENOBUFS));
    CHECK(ifp.opkts == 1u && ifp.oerrs == 3u && gFreed == 4);
    nic.fEnabled = 1u;

    /* 5. Exact min (14 B) and cap (@FRAME_CAP@ B) accepted; 13 B and @FRAME_CAP@+1 B rejected. */
    pkt.len = 14u;
    CHECK(push_if_output(nic, ifp, &pkt) == 0u);
    CHECK(ifp.opkts == 2u && ifp.oerrs == 3u && gFreed == 5);
    pkt.len = @FRAME_CAP@u;
    CHECK(push_if_output(nic, ifp, &pkt) == 0u);
    CHECK(ifp.opkts == 3u && ifp.oerrs == 3u && gFreed == 6);
    pkt.len = 13u;
    CHECK(push_if_output(nic, ifp, &pkt) == static_cast<UInt32>(EINVAL));
    pkt.len = @FRAME_CAP@u + 1u;
    CHECK(push_if_output(nic, ifp, &pkt) == static_cast<UInt32>(EINVAL));
    CHECK(ifp.opkts == 3u && ifp.oerrs == 5u && gFreed == 8);

    /* 6. Stopping NIC: returns ENOBUFS without touching ifp; null ifnet no crash; null interface returns ENOBUFS. */
    pkt.len = 64u;
    nic.fStopping = 1u;
    CHECK(nic.outputPacket(&pkt, nullptr) == static_cast<UInt32>(ENOBUFS));
    CHECK(ifp.opkts == 3u && ifp.oerrs == 5u && gFreed == 9);
    nic.fStopping = 0u;
    iface.ifp = nullptr;
    CHECK(nic.outputPacket(&pkt, nullptr) == 0u);
    nic.fInterface = nullptr;
    CHECK(nic.outputPacket(&pkt, nullptr) == static_cast<UInt32>(ENOBUFS));

    /* 7. Null packet: returns EINVAL without touching stats. */
    CHECK(nic.outputPacket(nullptr, nullptr) == static_cast<UInt32>(EINVAL));
    return 0;
}
'''.replace("@FRAME_CAP@", str(frame_cap)).replace("@METHOD@", method_src)
            cpp_file = tmp_dir / "usbnet_tx_stats.cpp"
            bin_file = tmp_dir / "usbnet_tx_stats"
            cpp_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                 str(cpp_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_usbnet_rx_loop_same_source_queued_flush_avoids_iqdrops_poison(self) -> None:
        """Verify Opd2515UsbNet::rxLoop() queues + flushes instead of pushInputPacket().

        On macOS 27.3 26C5035r IONetworkingFamily, IONetworkInterface::pushInputPacket()
        leaves stack inputDeltas.dropped uninitialized (0xaaaaaaaa). Once patch 0091
        enables DLIL RX stat sync on en1, unqueued inputPacket() poisons ifi_iqdrops.
        Queuing with kInputOptionQueuePacket and calling flushInputQueue() routes through
        pushInputQueue() with zero-initialized _inputDeltas, including on early break.
        """
        import re
        import shutil
        import tempfile

        cxx = shutil.which("clang++") or shutil.which("c++")
        if not cxx:
            self.skipTest("No C++ compiler available for same-source UsbNet RX queue test")

        usbnet_src = (RELEASE_ROOT / "board/opd2515/package/Opd2515UsbNet.cpp").read_text(encoding="utf-8")
        m_entry = re.search(r"(static void rxWorkerEntry\(void \*arg, wait_result_t\) \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_loop = re.search(r"(void rxLoop\(\) \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_en = re.search(r"(IOReturn enable\(IONetworkInterface \*\) override \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_dis = re.search(r"(IOReturn disable\(IONetworkInterface \*\) override \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_out = re.search(r"(UInt32 outputPacket\(mbuf_t packet, void \*\) override \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_stat = re.search(r"(void beginStatusRead\(\).*?void waitStatusReadersDrain\(\) \{.*?\n    \})", usbnet_src, re.DOTALL)
        m_ctrl = re.search(
            r"(static IOLock \*volatile gUsbNetCtrlLock = nullptr;.*?static void unpublishUsbNetController\(Opd2515UsbNet \*c\) \{.*?\n\})",
            usbnet_src, re.DOTALL,
        )
        m_start = re.search(r"(bool Opd2515UsbNet::start\(IOService \*provider\) \{.*?\n\})", usbnet_src, re.DOTALL)
        m_stop = re.search(r"(void Opd2515UsbNet::stop\(IOService \*provider\) \{.*?\n\})", usbnet_src, re.DOTALL)
        for label, mm in (
            ("rxWorkerEntry", m_entry), ("rxLoop", m_loop), ("enable", m_en), ("disable", m_dis),
            ("outputPacket", m_out), ("status helpers", m_stat), ("ctrl helpers", m_ctrl),
            ("start", m_start), ("stop", m_stop),
        ):
            self.assertIsNotNone(mm, f"Failed to extract Opd2515UsbNet {label}")
        rx_entry_src = m_entry.group(1)
        rx_loop_src = m_loop.group(1)
        en_src = m_en.group(1).replace(" override", "")
        dis_src = m_dis.group(1).replace(" override", "")
        out_src = m_out.group(1).replace(" override", "")
        stat_src = m_stat.group(1)
        ctrl_src = m_ctrl.group(1)
        start_src = m_start.group(1)
        stop_src = m_stop.group(1)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            harness = r'''
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using UInt32 = uint32_t;
using UInt64 = uint64_t;
using IOReturn = int;
using IOMediumType = uint32_t;
enum {
    kIOReturnSuccess = 0,
    kIOReturnOffline = -536870185,
    KERN_SUCCESS = 0,
    KERN_FAILURE = 5,
    MBUF_DONTWAIT = 1,
    kIOMediumEthernetAuto = 1,
    kIOMediumOptionFullDuplex = 2,
    kIONetworkLinkValid = 1,
    kIONetworkLinkActive = 2,
};

struct FakeMbuf { uint32_t len; uint8_t data[2048]; };
using mbuf_t = FakeMbuf *;
using wait_result_t = int;
struct IOService {};
struct FakeIfnet { uint64_t opkts = 0, obytes = 0, oerrs = 0; };
using ifnet_t = FakeIfnet *;
struct IOLock { std::mutex mtx; };
static IOLock *IOLockAlloc() { return new IOLock(); }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) { l->mtx.lock(); }
static void IOLockUnlock(IOLock *l) { l->mtx.unlock(); }
static void *IOMallocData(size_t n) { return calloc(1, n); }
static void IOFreeData(void *p, size_t) { free(p); }

static std::atomic<bool> gPauseBeforeFlush{false};
static std::atomic<bool> gInMidBatch{false};
static std::atomic<bool> gReleaseMidBatch{false};
static std::atomic<bool> gDetachedBeforeFlush{false};
static std::atomic<bool> gPauseInTx{false};
static std::atomic<bool> gInTx{false};
static std::atomic<bool> gReleaseTx{false};
static std::atomic<bool> gPauseInLinkStatus{false};
static std::atomic<bool> gPauseInLinkDown{false};
static std::atomic<bool> gInLinkStatus{false};
static std::atomic<bool> gReleaseLinkStatus{false};
static std::atomic<bool> gLinkActiveAfterStop{false};
static std::atomic<uint32_t> gLinkStatusCalls{0u};
static std::atomic<bool> gDetachSeen{false};
static std::atomic<bool> gStopEnteredRxWait{false};
static std::atomic<bool> gStopEnteredStatusWait{false};
static std::atomic<bool> gStopEnteredLinkWait{false};
static std::thread::id gStopThreadId{};
static std::atomic<bool> gTrackStopSleep{false};
static std::atomic<bool> gFailThreadStart{false};
static std::vector<std::thread> gKernelThreads;
struct FakeThreadHandle { size_t idx; };
using thread_t = FakeThreadHandle *;

struct IONetworkInterface {
    static constexpr uint32_t kInputOptionQueuePacket = 1u;
    FakeIfnet ifnetObj{};
    uint64_t ipackets = 0, ibytes = 0, iqdrops = 0;
    uint32_t queuedPkts = 0;
    uint64_t queuedBytes = 0;
    uint32_t flushCalls = 0;
    std::atomic<bool> alive{true};
    bool registered = false;

    ifnet_t getIfnet() {
        if (!alive.load(std::memory_order_acquire)) gDetachedBeforeFlush.store(true);
        return &ifnetObj;
    }
    void setProperty(const char *, bool) {}
    void setProperty(const char *, const char *) {}
    void registerService() { registered = true; }

    void inputPacket(mbuf_t, uint32_t len, uint32_t options = 0u) {
        if (!alive.load(std::memory_order_acquire)) gDetachedBeforeFlush.store(true);
        if (options & kInputOptionQueuePacket) {
            queuedPkts++;
            queuedBytes += len;
            if (gPauseBeforeFlush.exchange(false)) {
                gInMidBatch.store(true, std::memory_order_release);
                while (!gReleaseMidBatch.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        } else {
            /* Model 26C5035r pushInputPacket(): uninitialized stack inputDeltas.dropped = 0xaaaaaaaa. */
            ipackets += 1u;
            ibytes += len;
            iqdrops += 0xaaaaaaaau;
        }
    }
    uint32_t flushInputQueue() {
        if (!alive.load(std::memory_order_acquire)) gDetachedBeforeFlush.store(true);
        flushCalls++;
        uint32_t n = queuedPkts;
        __atomic_add_fetch(&ipackets, queuedPkts, __ATOMIC_RELEASE);
        ibytes += queuedBytes;
        queuedPkts = 0u;
        queuedBytes = 0u;
        return n;
    }
};
using IOEthernetInterface = IONetworkInterface;

struct OSDictionary { static OSDictionary *withCapacity(int) { return new OSDictionary(); } };
struct IONetworkMedium {
    IOMediumType t = 1;
    static IONetworkMedium *medium(IOMediumType t, UInt64) { auto *m = new IONetworkMedium(); m->t = t; return m; }
    static bool addMedium(OSDictionary *, IONetworkMedium *) { return true; }
    static const IONetworkMedium *getMediumWithType(OSDictionary *, IOMediumType) { static IONetworkMedium k; return &k; }
    IOMediumType getType() const { return t; }
};
struct OSData {
    static OSData *withBytes(const void *, size_t) { return new OSData(); }
    void release() { delete this; }
};

static int opd2515_usb_idle = 0;
static uint64_t opd2515_usbnet_rounds = 0;
static int opd2515_lpm_is_sleeping() { return 0; }
static uint32_t opd2515_quiet_delay_ms(uint32_t) { return 0u; }
static int sm8845_usbnet_active() { return 1; }
static void *current_thread() { return nullptr; }
static void thread_terminate(void *) {}
static void sm8845_usbcon_register_cmd(int (*)(const char *)) {}
static void sm8845_usbcon_printf(const char *, ...) {}
static void IOLog(const char *, ...) {}
static int opd2515UsbNetCmd(const char *) { return 0; }
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->len; }
static int mbuf_copydata(mbuf_t m, size_t off, size_t len, void *dst) { memcpy(dst, m->data + off, len); return 0; }
static void ifnet_stat_increment_out(ifnet_t ifp, uint32_t pkts, uint32_t bytes, uint32_t errs) {
    ifp->opkts += pkts;
    ifp->obytes += bytes;
    ifp->oerrs += errs;
}
static int sm8845_usbnet_tx(const void *, uint32_t) {
    if (gPauseInTx.exchange(false)) {
        gInTx.store(true, std::memory_order_release);
        while (!gReleaseTx.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return 1;
}

static int kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *out) {
    if (gFailThreadStart.load(std::memory_order_acquire)) return KERN_FAILURE;
    gKernelThreads.emplace_back([fn, arg] { fn(arg, 0); });
    *out = new FakeThreadHandle{gKernelThreads.size() - 1u};
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t t) { delete t; }

struct RxScenario {
    uint32_t framesLeft;
    uint32_t failAllocOn;
    uint32_t failCopyOn;
    uint32_t seen;
    uint32_t sleeps;
    bool stopOnSleep;
};
static RxScenario gScen{};
static volatile uint32_t *gStoppingPtr = nullptr;

static uint32_t sm8845_usbnet_rx(void *buf, uint32_t cap) {
    if (gScen.framesLeft == 0u || cap < 64u) return 0u;
    gScen.framesLeft--;
    gScen.seen++;
    memset(buf, 0, 64u);
    static_cast<uint8_t *>(buf)[12] = 0x86u;
    static_cast<uint8_t *>(buf)[13] = 0xddu;
    return 64u;
}
static int mbuf_copyback(mbuf_t, int, uint32_t, const void *, int) {
    if (gScen.failCopyOn != 0u && gScen.seen == gScen.failCopyOn) return -1;
    return 0;
}
static void IOSleep(uint32_t ms) {
    if (gTrackStopSleep.load(std::memory_order_acquire) && std::this_thread::get_id() == gStopThreadId) {
        if (ms == 1u) gStopEnteredStatusWait.store(true, std::memory_order_release);
        else if (ms == 3u) gStopEnteredLinkWait.store(true, std::memory_order_release);
        else gStopEnteredRxWait.store(true, std::memory_order_release);
    }
    if (gScen.stopOnSleep) {
        gScen.sleeps++;
        if (gStoppingPtr) *gStoppingPtr = 1u;
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms > 2u ? 2u : ms));
    }
}

static IONetworkInterface *gNextAttachIface = nullptr;
static uint32_t gDetachCount = 0u;
static uint32_t gSuperStartCount = 0u;
static uint32_t gSuperStopCount = 0u;
static std::atomic<uint32_t> gLastLinkStatus{0u};

struct IOEthernetController {
    bool start(IOService *) { gSuperStartCount++; return true; }
    void stop(IOService *) { gSuperStopCount++; }
    bool publishMediumDictionary(OSDictionary *) { return true; }
    OSDictionary *getMediumDictionary() { return nullptr; }
    bool setSelectedMedium(const IONetworkMedium *) { return true; }
    void setLinkStatus(UInt32 st, const IONetworkMedium *, UInt64 = 0) {
        gLinkStatusCalls.fetch_add(1u, std::memory_order_acq_rel);
        if ((st & kIONetworkLinkActive) && gPauseInLinkStatus.exchange(false)) {
            gInLinkStatus.store(true, std::memory_order_release);
            while (!gReleaseLinkStatus.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else if (!(st & kIONetworkLinkActive) && gPauseInLinkDown.exchange(false)) {
            gInLinkStatus.store(true, std::memory_order_release);
            while (!gReleaseLinkStatus.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if ((st & kIONetworkLinkActive) && gDetachSeen.load(std::memory_order_acquire)) {
            gLinkActiveAfterStop.store(true, std::memory_order_release);
        }
        gLastLinkStatus.store(st, std::memory_order_release);
    }
    void setProperty(const char *, bool) {}
    void setProperty(const char *, OSData *) {}
    bool attachInterface(IONetworkInterface **out, bool) {
        if (!gNextAttachIface) return false;
        gDetachSeen.store(false, std::memory_order_release);
        gNextAttachIface->alive.store(true, std::memory_order_release);
        *out = gNextAttachIface;
        return true;
    }
    void detachInterface(IONetworkInterface *iface) {
        gDetachCount++;
        gDetachSeen.store(true, std::memory_order_release);
        if (iface) iface->alive.store(false, std::memory_order_release);
    }
};

static inline void releaseObj(OSDictionary *&p) { delete p; p = nullptr; }
static inline void releaseObj(IONetworkMedium *&p) { delete p; p = nullptr; }
static inline void releaseObj(IONetworkInterface *&p) {
    if (p) { p->alive.store(false, std::memory_order_release); p = nullptr; }
}
#define OSSafeReleaseNULL(p) releaseObj(p)

constexpr UInt64 kUsbNetLinkSpeedBps = 480ULL * 1000 * 1000;
constexpr uint32_t kUsbNetFrameCap = 1536u;
constexpr uint8_t kUsbNetMac[6] = { 0x02, 0x4f, 0x50, 0x44, 0x25, 0x17 };

class Opd2515UsbNet : public IOEthernetController {
public:
    IOEthernetInterface *fInterface = nullptr;
    const IONetworkMedium *fMedium = nullptr;
    IOLock *fTxLock = nullptr;
    uint8_t *fTxBuf = nullptr;
    uint8_t *fRxBuf = nullptr;
    uint8_t fAddress[6] = {};
    volatile uint32_t fEnabled = 0u;
    volatile uint32_t fStopping = 0u;
    volatile uint32_t fRxRunning = 0u;
    volatile uint32_t fStatusUsers = 0u;
    volatile uint32_t fLinkOps = 0u;
    uint64_t fTxCalls = 0u;
    uint64_t fRxDelivered = 0u;
    uint64_t fRxErrs = 0u;
    uint16_t fLastTxEth = 0u;
    uint16_t fLastRxEth = 0u;
    uint32_t fLastRxLen = 0u;
    FakeMbuf pool[32]{};
    uint32_t poolIdx = 0u;

    mbuf_t allocatePacket(uint32_t len) {
        if (gScen.failAllocOn != 0u && gScen.seen == gScen.failAllocOn) return nullptr;
        FakeMbuf *m = &pool[poolIdx++ & 31u];
        m->len = len;
        return m;
    }
    void freePacket(mbuf_t) {}

    @RX_ENTRY@
    @RX_LOOP@
    @ENABLE@
    @DISABLE@
    @OUTPUT@
    @STATUS_HELPERS@
    bool start(IOService *provider);
    void stop(IOService *provider);
    ~Opd2515UsbNet() {
        if (fTxBuf) { IOFreeData(fTxBuf, kUsbNetFrameCap); fTxBuf = nullptr; }
        if (fRxBuf) { IOFreeData(fRxBuf, kUsbNetFrameCap); fRxBuf = nullptr; }
        if (fTxLock) { IOLockFree(fTxLock); fTxLock = nullptr; }
    }
};

@CTRL_HELPERS@
@START@
@STOP@

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); _Exit(1); } } while (0)

static void joinKernelThreads() {
    for (auto &t : gKernelThreads) {
        if (t.joinable()) t.join();
    }
    gKernelThreads.clear();
}

static bool isControllerPublished() {
    IOLock *l = __atomic_load_n(&gUsbNetCtrlLock, __ATOMIC_ACQUIRE);
    if (!l) return false;
    IOLockLock(l);
    bool pub = (gUsbNetController != nullptr);
    IOLockUnlock(l);
    return pub;
}

int main() {
    uint8_t localRx[2048] = {};

    /* 1. Normal 3-frame batch: flushed with 0 iqdrops (never hits 0xaaaaaaaa pushInputPacket). */
    IONetworkInterface iface1;
    Opd2515UsbNet nic1;
    nic1.fInterface = &iface1; nic1.fRxBuf = localRx; nic1.fEnabled = 1u;
    gStoppingPtr = &nic1.fStopping;
    gScen = { 3u, 0u, 0u, 0u, 0u, true };
    nic1.rxLoop();
    nic1.fRxBuf = nullptr;
    CHECK(iface1.ipackets == 3u && iface1.ibytes == 192u && iface1.iqdrops == 0u);
    CHECK(iface1.queuedPkts == 0u && iface1.flushCalls == 1u && nic1.fRxDelivered == 3u);

    /* 2. Mid-batch allocatePacket failure on frame #3: first 2 frames MUST still flush with 0 iqdrops. */
    IONetworkInterface iface2;
    Opd2515UsbNet nic2;
    nic2.fInterface = &iface2; nic2.fRxBuf = localRx; nic2.fEnabled = 1u;
    gStoppingPtr = &nic2.fStopping;
    gScen = { 4u, 3u, 0u, 0u, 0u, true };
    nic2.rxLoop();
    nic2.fRxBuf = nullptr;
    CHECK(iface2.ipackets == 2u && iface2.ibytes == 128u && iface2.iqdrops == 0u);
    CHECK(iface2.queuedPkts == 0u && iface2.flushCalls == 1u && nic2.fRxErrs == 1u);

    /* 3. Mid-batch mbuf_copyback failure on frame #2: frame #1 MUST still flush with 0 iqdrops. */
    IONetworkInterface iface3;
    Opd2515UsbNet nic3;
    nic3.fInterface = &iface3; nic3.fRxBuf = localRx; nic3.fEnabled = 1u;
    gStoppingPtr = &nic3.fStopping;
    gScen = { 3u, 0u, 2u, 0u, 0u, true };
    nic3.rxLoop();
    nic3.fRxBuf = nullptr;
    CHECK(iface3.ipackets == 1u && iface3.ibytes == 64u && iface3.iqdrops == 0u);
    CHECK(iface3.queuedPkts == 0u && iface3.flushCalls == 1u && nic3.fRxErrs == 1u);

    /* 4. Empty batch: zero flush calls, zero iqdrops. */
    IONetworkInterface iface4;
    Opd2515UsbNet nic4;
    nic4.fInterface = &iface4; nic4.fRxBuf = localRx; nic4.fEnabled = 1u;
    gStoppingPtr = &nic4.fStopping;
    gScen = { 0u, 0u, 0u, 0u, 0u, true };
    nic4.rxLoop();
    nic4.fRxBuf = nullptr;
    CHECK(iface4.ipackets == 0u && iface4.iqdrops == 0u && iface4.flushCalls == 0u);

    /* 5. Real start() + concurrent stop() mid-batch: proves start() arms fRxRunning=1 & fStopping=0,
     * and stop() deterministically blocks in the RX barrier until flushInputQueue() finishes. */
    IONetworkInterface iface5;
    Opd2515UsbNet nic5;
    gNextAttachIface = &iface5;
    gFailThreadStart.store(false);
    gScen = { 2u, 0u, 0u, 0u, 0u, false };
    gPauseBeforeFlush.store(true);
    gInMidBatch.store(false);
    gReleaseMidBatch.store(false);
    gDetachedBeforeFlush.store(false);
    CHECK(nic5.start(nullptr));
    CHECK(nic5.fInterface == &iface5 && iface5.registered && gUsbNetController == &nic5);
    CHECK(nic5.enable(&iface5) == kIOReturnSuccess);
    while (!gInMidBatch.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::atomic<bool> stopFinished{false};
    gStopEnteredRxWait.store(false);
    std::thread stopTh5([&] {
        gStopThreadId = std::this_thread::get_id();
        gTrackStopSleep.store(true, std::memory_order_release);
        nic5.stop(nullptr);
        gTrackStopSleep.store(false, std::memory_order_release);
        stopFinished.store(true, std::memory_order_release);
    });
    while (!gStopEnteredRxWait.load(std::memory_order_acquire) && !stopFinished.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(gStopEnteredRxWait.load(std::memory_order_acquire));
    CHECK(!stopFinished.load(std::memory_order_acquire));
    CHECK(nic5.fInterface == &iface5 && iface5.alive.load(std::memory_order_acquire));
    CHECK(nic5.enable(&iface5) == kIOReturnOffline);
    gReleaseMidBatch.store(true, std::memory_order_release);
    stopTh5.join();
    joinKernelThreads();
    CHECK(stopFinished.load(std::memory_order_acquire));
    CHECK(!gDetachedBeforeFlush.load());
    CHECK(nic5.fInterface == nullptr && nic5.fRxRunning == 0u && gUsbNetController == nullptr);
    CHECK(iface5.ipackets == 1u && iface5.ibytes == 64u && iface5.iqdrops == 0u && iface5.flushCalls == 1u);

    /* 6. Warm restart (stop -> start -> enable -> RX -> stop) on the SAME controller instance:
     * catches missing fStopping=0 reset in start() and verifies lock/buffer reuse. */
    IOLock *savedLock = nic5.fTxLock;
    uint8_t *savedTxBuf = nic5.fTxBuf;
    uint8_t *savedRxBuf = nic5.fRxBuf;
    IONetworkInterface iface6;
    gNextAttachIface = &iface6;
    gScen = { 2u, 0u, 0u, 0u, 0u, false };
    gPauseBeforeFlush.store(false);
    gDetachedBeforeFlush.store(false);
    CHECK(nic5.start(nullptr));
    CHECK(nic5.fTxLock == savedLock && nic5.fTxBuf == savedTxBuf && nic5.fRxBuf == savedRxBuf);
    CHECK(nic5.enable(&iface6) == kIOReturnSuccess);
    for (int w = 0; w < 500 && __atomic_load_n(&iface6.ipackets, __ATOMIC_ACQUIRE) < 2u; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(__atomic_load_n(&iface6.ipackets, __ATOMIC_ACQUIRE) == 2u);
    nic5.stop(nullptr);
    joinKernelThreads();
    CHECK(iface6.ipackets == 2u && iface6.ibytes == 128u && iface6.iqdrops == 0u);
    CHECK(nic5.fInterface == nullptr && nic5.fRxRunning == 0u && gUsbNetController == nullptr);

    /* 7. kernel_thread_start() failure in start(): MUST return false, roll back fInterface, fRxRunning=0,
     * and call IOEthernetController::stop(provider), never publish gUsbNetController, and not hang stop(). */
    IONetworkInterface iface7;
    gNextAttachIface = &iface7;
    gFailThreadStart.store(true);
    uint32_t detBefore = gDetachCount;
    uint32_t supStartBefore = gSuperStartCount;
    uint32_t supStopBefore = gSuperStopCount;
    CHECK(!nic5.start(nullptr));
    CHECK(nic5.fInterface == nullptr && nic5.fRxRunning == 0u && !isControllerPublished());
    CHECK(gSuperStartCount == supStartBefore + 1u && gSuperStopCount == supStopBefore + 1u);
    CHECK(!iface7.registered && !iface7.alive.load(std::memory_order_acquire) && gDetachCount == detBefore + 1u);
    nic5.stop(nullptr);
    gFailThreadStart.store(false);

    /* 8. Concurrent TX outputPacket() holding fTxLock during stop():
     * stop() MUST wait for TX + ifnet_stat_increment_out() before detaching/releasing fInterface. */
    IONetworkInterface iface8;
    gNextAttachIface = &iface8;
    gScen = { 0u, 0u, 0u, 0u, 0u, false };
    gDetachedBeforeFlush.store(false);
    CHECK(nic5.start(nullptr));
    CHECK(nic5.enable(&iface8) == kIOReturnSuccess);
    FakeMbuf txPkt{};
    txPkt.len = 64u;
    gPauseInTx.store(true);
    gInTx.store(false);
    gReleaseTx.store(false);
    UInt32 txRc = 99u;
    std::thread txTh([&] { txRc = nic5.outputPacket(&txPkt, nullptr); });
    while (!gInTx.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::atomic<bool> stop8Done{false};
    std::thread stopTh8([&] {
        nic5.stop(nullptr);
        stop8Done.store(true, std::memory_order_release);
    });
    for (int w = 0; w < 500 && (__atomic_load_n(&nic5.fRxRunning, __ATOMIC_ACQUIRE) != 0u || isControllerPublished()); ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(__atomic_load_n(&nic5.fRxRunning, __ATOMIC_ACQUIRE) == 0u && !isControllerPublished());
    CHECK(!stop8Done.load(std::memory_order_acquire));
    CHECK(nic5.fInterface == &iface8 && iface8.alive.load(std::memory_order_acquire));
    gReleaseTx.store(true, std::memory_order_release);
    txTh.join();
    stopTh8.join();
    joinKernelThreads();
    CHECK(txRc == 0u && iface8.ifnetObj.opkts == 1u && iface8.ifnetObj.oerrs == 0u);
    CHECK(!gDetachedBeforeFlush.load() && nic5.fInterface == nullptr);
    CHECK(nic5.outputPacket(&txPkt, nullptr) == static_cast<UInt32>(ENOBUFS));

    /* 9. Concurrent status reader during stop(): stop() MUST unpublish gUsbNetController and
     * block in waitStatusReadersDrain() until the active reader finishes. */
    IONetworkInterface iface9;
    gNextAttachIface = &iface9;
    CHECK(nic5.start(nullptr));
    Opd2515UsbNet *reader = acquireUsbNetController();
    CHECK(reader == &nic5 && nic5.fStatusUsers == 1u);
    std::atomic<bool> stop9Done{false};
    gStopEnteredStatusWait.store(false);
    std::thread stopTh9([&] {
        gStopThreadId = std::this_thread::get_id();
        gTrackStopSleep.store(true, std::memory_order_release);
        nic5.stop(nullptr);
        gTrackStopSleep.store(false, std::memory_order_release);
        stop9Done.store(true, std::memory_order_release);
    });
    while (!gStopEnteredStatusWait.load(std::memory_order_acquire) && !stop9Done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(gStopEnteredStatusWait.load(std::memory_order_acquire));
    CHECK(!stop9Done.load(std::memory_order_acquire));
    CHECK(acquireUsbNetController() == nullptr);
    CHECK(nic5.fInterface == &iface9 && iface9.alive.load(std::memory_order_acquire));
    releaseUsbNetController(reader);
    stopTh9.join();
    joinKernelThreads();
    CHECK(stop9Done.load(std::memory_order_acquire));
    CHECK(nic5.fInterface == nullptr && nic5.fStatusUsers == 0u && !isControllerPublished());

    /* 10. Concurrent enable() mid-setLinkStatus() during stop(): stop() MUST wait for in-flight
     * fLinkOps before publishing link-down and detaching iface, so Active never fires post-detach. */
    IONetworkInterface iface10;
    gNextAttachIface = &iface10;
    CHECK(nic5.start(nullptr));
    gPauseInLinkStatus.store(true);
    gInLinkStatus.store(false);
    gReleaseLinkStatus.store(false);
    gLinkActiveAfterStop.store(false);
    IOReturn enRc = -1;
    std::thread enTh([&] { enRc = nic5.enable(&iface10); });
    while (!gInLinkStatus.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::atomic<bool> stop10Done{false};
    gStopEnteredLinkWait.store(false);
    std::thread stopTh10([&] {
        gStopThreadId = std::this_thread::get_id();
        gTrackStopSleep.store(true, std::memory_order_release);
        nic5.stop(nullptr);
        gTrackStopSleep.store(false, std::memory_order_release);
        stop10Done.store(true, std::memory_order_release);
    });
    while (!gStopEnteredLinkWait.load(std::memory_order_acquire) && !stop10Done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(gStopEnteredLinkWait.load(std::memory_order_acquire));
    CHECK(!stop10Done.load(std::memory_order_acquire));
    CHECK(iface10.alive.load(std::memory_order_acquire));
    gReleaseLinkStatus.store(true, std::memory_order_release);
    enTh.join();
    stopTh10.join();
    joinKernelThreads();
    CHECK(enRc == kIOReturnSuccess);
    CHECK(!gLinkActiveAfterStop.load(std::memory_order_acquire));
    CHECK(gLastLinkStatus.load(std::memory_order_acquire) == kIONetworkLinkValid);
    CHECK(nic5.fLinkOps == 0u && nic5.fInterface == nullptr);

    /* 11. disable() lifecycle & concurrency:
     * (a) normal disable() clears fEnabled and publishes link-down;
     * (b) concurrent disable() mid-setLinkStatus() blocks stop() via fLinkOps before detach;
     * (c) post-stop disable() skips setLinkStatus() entirely. */
    IONetworkInterface iface11;
    gNextAttachIface = &iface11;
    CHECK(nic5.start(nullptr));
    CHECK(nic5.enable(&iface11) == kIOReturnSuccess);
    CHECK(__atomic_load_n(&nic5.fEnabled, __ATOMIC_ACQUIRE) == 1u);
    uint32_t callsBeforeDis = gLinkStatusCalls.load(std::memory_order_acquire);
    CHECK(nic5.disable(&iface11) == kIOReturnSuccess);
    CHECK(__atomic_load_n(&nic5.fEnabled, __ATOMIC_ACQUIRE) == 0u);
    CHECK(gLinkStatusCalls.load(std::memory_order_acquire) == callsBeforeDis + 1u);
    CHECK(gLastLinkStatus.load(std::memory_order_acquire) == kIONetworkLinkValid);

    CHECK(nic5.enable(&iface11) == kIOReturnSuccess);
    gPauseInLinkDown.store(true);
    gInLinkStatus.store(false);
    gReleaseLinkStatus.store(false);
    IOReturn disRc = -1;
    std::thread disTh([&] { disRc = nic5.disable(&iface11); });
    while (!gInLinkStatus.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::atomic<bool> stop11Done{false};
    gStopEnteredLinkWait.store(false);
    std::thread stopTh11([&] {
        gStopThreadId = std::this_thread::get_id();
        gTrackStopSleep.store(true, std::memory_order_release);
        nic5.stop(nullptr);
        gTrackStopSleep.store(false, std::memory_order_release);
        stop11Done.store(true, std::memory_order_release);
    });
    while (!gStopEnteredLinkWait.load(std::memory_order_acquire) && !stop11Done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(gStopEnteredLinkWait.load(std::memory_order_acquire));
    CHECK(!stop11Done.load(std::memory_order_acquire));
    CHECK(iface11.alive.load(std::memory_order_acquire));
    gReleaseLinkStatus.store(true, std::memory_order_release);
    disTh.join();
    stopTh11.join();
    joinKernelThreads();
    CHECK(disRc == kIOReturnSuccess && nic5.fLinkOps == 0u && nic5.fInterface == nullptr);
    uint32_t callsAfterStop = gLinkStatusCalls.load(std::memory_order_acquire);
    CHECK(nic5.disable(&iface11) == kIOReturnSuccess);
    CHECK(gLinkStatusCalls.load(std::memory_order_acquire) == callsAfterStop);
    return 0;
}
'''.replace("@RX_ENTRY@", rx_entry_src).replace("@RX_LOOP@", rx_loop_src).replace("@ENABLE@", en_src).replace("@DISABLE@", dis_src).replace("@OUTPUT@", out_src).replace("@STATUS_HELPERS@", stat_src).replace("@CTRL_HELPERS@", ctrl_src).replace("@START@", start_src).replace("@STOP@", stop_src)
            cpp_file = tmp_dir / "usbnet_rx_queue.cpp"
            bin_file = tmp_dir / "usbnet_rx_queue"
            cpp_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cxx, "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                 str(cpp_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
