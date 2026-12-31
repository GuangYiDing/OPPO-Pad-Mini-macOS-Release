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

    def test_usbcon_cable_detach_patch(self) -> None:
        import tempfile

        patch_name = "0091-opd2515-usbcon-cable-detach.patch"
        entries = _parse_series(SERIES_FILE)
        self.assertIn(patch_name, entries)
        self.assertEqual(entries.index(patch_name), entries.index("0090-opd2515-usb-idle-waits.patch") + 1)
        source_path = "bsd/dev/sm8845_usbcon.c"
        with tempfile.TemporaryDirectory() as tmp:
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(Path(tmp).parent)
            for name in entries[:entries.index(patch_name) + 1]:
                apply_cmd = ["git", "apply", f"--include={source_path}"]
                if name == patch_name:
                    apply_cmd.append("--whitespace=error")
                apply_cmd.append(str(XNU_DIR / name))
                result = subprocess.run(
                    apply_cmd, cwd=tmp, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(result.returncode, 0, f"{name}: {result.stderr}")
            source = (Path(tmp) / source_path).read_text(encoding="utf-8")

        def extract_func(sig: str) -> str:
            i = source.index(sig)
            j = source.index("\n}\n", i) + len("\n}\n")
            return source[i:j].lstrip("\n")

        self.assertIn("#define USBCON_DETACH_CONFIRM_US 100000ULL", source)
        self.assertRegex(source, r"\nuint64_t\nsm8845_usbcon_configured_session\(void\)\n\{")
        self.assertRegex(source, r"\nvoid\nsm8845_usbcon_notify_detach\(uint64_t session\)\n\{")
        self.assertIn("return os_atomic_load(&u.configured_session, acquire);", source)
        self.assertIn("usbcon_commit_configuration(u.new_cfg);", source)
        self.assertIn("os_atomic_store(&u.configured_session, usbcon_allocate_session(), release);", source)

        for sig in (
            "\nstatic void\nunconfigure(void)\n{",
            "\nstatic void\nbus_reset(bool rearm)\n{",
            "\nstatic bool\ndevice_core_init(bool dwc31)\n{",
            "\nint\nsm8845_usbcon_suspend_for_host(void)\n{",
            "\nint\nsm8845_usbcon_resume_from_host(void)\n{",
        ):
            body = extract_func(sig)
            self.assertIn("os_atomic_store(&u.configured_session, 0ull, release);", body, sig)

        notify = extract_func("\nvoid\nsm8845_usbcon_notify_detach(uint64_t session)\n{")
        self.assertIn("if (session == 0u)", notify)
        self.assertIn("if (pending >= session)", notify)
        self.assertIn("os_atomic_cmpxchg(&usbcon_detach_req, pending, session, acq_rel)", notify)
        self.assertNotIn("usbcon_quiet_until", notify)

        inactive = extract_func("\nstatic bool\nusbcon_detach_link_inactive(uint32_t dsts)\n{")
        self.assertIn("(dsts & 0x7u) == 0u", inactive)
        self.assertIn("(dsts & DEVCTRLHLT) == 0u", inactive)
        self.assertIn("(link == 3u || link == 4u)", inactive)
        for link in (0, 1, 2, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15):
            self.assertNotIn(f"link == {link}u", inactive)

        delay_cap = extract_func(
            "\nstatic uint32_t\nusbcon_detach_delay_cap(uint32_t ms, bool watch_valid,\n"
            "    uint64_t watch_until, uint64_t now)\n{"
        )
        self.assertIn("watch_valid && watch_until != 0u && now < watch_until && ms > 4u", delay_cap)
        self.assertIn("return 4u;", delay_cap)
        self.assertIn("return ms;", delay_cap)
        self.assertNotIn("delay_for_interval", delay_cap)
        self.assertNotIn("for (", delay_cap)

        thread_src = source[source.index("\nusbcon_thread("):source.index("\nvoid\nsm8845_usbcon_init(void)")]
        self.assertIn("uint64_t detach_seen_session = 0;", thread_src)
        self.assertIn("uint64_t detach_watch_until = 0;", thread_src)
        cas = "os_atomic_cmpxchg(&in_op, 0u, 1u, acq_rel)"
        self.assertIn(cas, thread_src)
        self.assertNotIn("os_atomic_store(&in_op, 1", thread_src)
        cas_pos = thread_src.index(cas)
        recheck_pos = thread_src.index("os_atomic_load(&u.state, acquire) != S_RUN", cas_pos)
        detach_pos = thread_src.index("os_atomic_xchg(&usbcon_detach_req, 0ull, acq_rel)", recheck_pos)
        poll_pos = thread_src.index("uint32_t n = poll_events();", detach_pos)
        self.assertLess(cas_pos, recheck_pos)
        self.assertLess(recheck_pos, detach_pos)
        self.assertLess(detach_pos, poll_pos)
        busy_block = thread_src[cas_pos:recheck_pos]
        self.assertIn("delay_for_interval(1, NSEC_PER_MSEC);", busy_block)
        self.assertIn("continue;", busy_block)
        recheck_block = thread_src[recheck_pos:detach_pos]
        self.assertIn("detach_seen_session = 0u;", recheck_block)
        self.assertIn("detach_watch_until = 0u;", recheck_block)
        self.assertIn("os_atomic_store(&in_op, 0u, release);", recheck_block)
        self.assertIn("continue;", recheck_block)
        for needle in (
            "u.dwc != 0u && u.dma != NULL",
            "os_atomic_load(&u.state, acquire) == S_RUN",
            "u.configured && configured_session != 0ull",
            "detach_session == configured_session",
            "detach_session > detach_seen_session",
            "detach_seen_session != 0u",
            "now_us() >= detach_watch_until",
            "now_us() + USBCON_DETACH_CONFIRM_US",
            "usbcon_detach_link_inactive(dsts)",
            "detach_seen_session = 0u;",
        ):
            self.assertIn(needle, thread_src)
        detach_block = thread_src[detach_pos:poll_pos]
        self.assertNotIn("delay_for_interval", detach_block)
        self.assertNotIn("os_atomic_store(&in_op, 0u, release);", detach_block)
        expiry_pos = thread_src.index("now_us() >= detach_watch_until", detach_pos)
        expiry_clear_pos = thread_src.index("detach_seen_session = 0u;", expiry_pos)
        arm_pos = thread_src.index("detach_session > detach_seen_session", expiry_clear_pos)
        self.assertLess(expiry_clear_pos, arm_pos)
        watch_valid_pos = thread_src.index("const bool watch_valid =", detach_pos)
        dsts_pos = thread_src.index("const uint32_t dsts = rd(DWC(DSTS));", watch_valid_pos)
        accept_pos = thread_src.index("if (usbcon_detach_link_inactive(dsts))", dsts_pos)
        reset_pos = thread_src.index("bus_reset(true);", accept_pos)
        note_pos = thread_src.index("note(", reset_pos)
        self.assertLess(watch_valid_pos, dsts_pos)
        self.assertLess(dsts_pos, accept_pos)
        self.assertLess(accept_pos, reset_pos)
        self.assertLess(reset_pos, note_pos)
        self.assertNotIn("note(", thread_src[accept_pos:reset_pos])
        accepted = thread_src[accept_pos:]
        self.assertLess(
            accepted.index("bus_reset(true);"),
            accepted.index("os_atomic_store(&usbcon_quiet_until, 0ull, release);"),
            "quiet state must clear only after an accepted reset",
        )
        quiet_pos = thread_src.index("uint32_t ms = (n || moved) ? 1u : usbcon_idle_ms();", poll_pos)
        watch_active_pos = thread_src.index("const bool detach_watch_active = detach_watch_until != 0u", quiet_pos)
        cap_pos = thread_src.index("usbcon_detach_delay_cap(ms, detach_watch_active", watch_active_pos)
        delay_pos = thread_src.index("delay_for_interval(ms, NSEC_PER_MSEC);", cap_pos)
        self.assertLess(quiet_pos, watch_active_pos)
        self.assertLess(watch_active_pos, cap_pos)
        self.assertLess(cap_pos, delay_pos)
        active_guard = thread_src[watch_active_pos:cap_pos]
        self.assertIn("u.configured &&", active_guard)
        self.assertIn("os_atomic_load(&u.configured_session, acquire) == detach_seen_session;", active_guard)
        host_clear = "os_atomic_store(&usbcon_detach_req, 0ull, release);"
        host_branch = thread_src[thread_src.index("== S_HOST) {"):]
        host_prefix = host_branch[:host_branch.index("uint32_t sreq")]
        self.assertIn(host_clear, host_prefix)
        self.assertIn("detach_seen_session = 0u;", host_prefix)
        self.assertIn("detach_watch_until = 0u;", host_prefix)
        suspend_src = source[source.index("\nsm8845_usbcon_suspend_for_host(void)"):source.index("\nsm8845_usbcon_resume_from_host(void)")]
        self.assertIn(host_clear, suspend_src)
        self.assertIn(
            "for (uint32_t i = 0; i < 100u && os_atomic_load(&in_op, acquire) != 0u; i++)",
            suspend_src,
        )

    def test_usbcon_cable_detach_behavior(self) -> None:
        """Compile the layered usbcon session token, producer/consumer and DWC veto logic.

        The worker must consume a pending detach before poll_events(), preserve a
        matching session through a bounded ambiguous-DSTS confirmation window, reject
        stale/session-mismatched tokens and invalid controllers, and reset exactly
        once when link 4 is confirmed. Quiet/timer state clears only after that reset.
        """
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the usbcon detach behavior test")

        source_path = "bsd/dev/sm8845_usbcon.c"
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(tmp_dir.parent)
            for name in _parse_series(SERIES_FILE):
                if f"+++ b/{source_path}" not in (XNU_DIR / name).read_text(encoding="utf-8"):
                    continue
                res = subprocess.run(
                    ["git", "apply", f"--include={source_path}", str(XNU_DIR / name)],
                    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(res.returncode, 0, f"{name}: {res.stderr}")
            source = (tmp_dir / source_path).read_text(encoding="utf-8")

            def extract_func(sig: str) -> str:
                i = source.index(sig)
                j = source.index("\n}\n", i) + len("\n}\n")
                return source[i:j].lstrip("\n")

            confirm_timeout = re.search(r"#define USBCON_DETACH_CONFIRM_US (\d+ULL)", source)
            self.assertIsNotNone(confirm_timeout)
            confirm_us = confirm_timeout.group(1)
            idle_ms = extract_func("\nstatic uint32_t\nusbcon_idle_ms(void)\n{")
            allocate = extract_func("\nstatic uint64_t\nusbcon_allocate_session(void)\n{")
            commit = extract_func("\nstatic void\nusbcon_commit_configuration(uint8_t cfg)\n{")
            inactive = extract_func("\nstatic bool\nusbcon_detach_link_inactive(uint32_t dsts)\n{")
            delay_cap = extract_func(
                "\nstatic uint32_t\nusbcon_detach_delay_cap(uint32_t ms, bool watch_valid,\n"
                "    uint64_t watch_until, uint64_t now)\n{"
            )
            notify = extract_func("\nvoid\nsm8845_usbcon_notify_detach(uint64_t session)\n{")
            session_getter = extract_func("\nuint64_t\nsm8845_usbcon_configured_session(void)\n{")
            suspend = extract_func("\nint\nsm8845_usbcon_suspend_for_host(void)\n{")
            resume = extract_func("\nint\nsm8845_usbcon_resume_from_host(void)\n{")
            unconfigure = extract_func("\nstatic void\nunconfigure(void)\n{")
            bus_reset_impl = extract_func("\nstatic void\nbus_reset(bool rearm)\n{").replace(
                "bus_reset(bool rearm)", "usbcon_bus_reset_impl(bool rearm)", 1
            )
            loop_start = source.index("\tuint64_t detach_seen_session = 0;")
            loop_end = source.index("\t\trun_monitor_cmd();\n", loop_start) + len("\t\trun_monitor_cmd();\n")
            delay_start = source.index("\t\tuint32_t ms = (n || moved) ? 1u : usbcon_idle_ms();", loop_start)
            delay_end = source.index("\n\t\t/* Auto soft-reconnect", delay_start)
            loop = (
                source[loop_start:loop_end]
                + source[delay_start:delay_end]
                + "\n\t\tdelay_for_interval(ms, NSEC_PER_MSEC);\n\t}\n"
            )
            self.assertIn("uint64_t detach_seen_session = 0;", loop)
            self.assertIn("uint64_t detach_watch_until = 0;", loop)
            self.assertIn("usbcon_detach_delay_cap(ms, detach_watch_active", loop)

            harness = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define acquire __ATOMIC_ACQUIRE
#define release __ATOMIC_RELEASE
#define relaxed __ATOMIC_RELAXED
#define acq_rel __ATOMIC_ACQ_REL
#define os_atomic_load(p, order) __atomic_load_n((p), (order))
#define os_atomic_store(p, v, order) __atomic_store_n((p), (v), (order))
#define os_atomic_xchg(p, v, order) __atomic_exchange_n((p), (v), (order))
static uint32_t in_op;
static void (*g_in_op_cas_hook)(void);
static bool cmpxchg_u32(uint32_t *p, uint32_t o, uint32_t n) {
    if (p == &in_op && g_in_op_cas_hook) {
        void (*hook)(void) = g_in_op_cas_hook;
        g_in_op_cas_hook = NULL;
        hook();
    }
    return __atomic_compare_exchange_n(p, &o, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static bool cmpxchg_u64(uint64_t *p, uint64_t o, uint64_t n) {
    return __atomic_compare_exchange_n(p, &o, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#define os_atomic_cmpxchg(p, o, n, order) \
    _Generic((p), uint32_t *: cmpxchg_u32, uint64_t *: cmpxchg_u64)((p), (o), (n))

enum { S_OFF = 0, S_UP, S_RUN, S_FAIL, S_HOST };
enum { PH_IDLE = 0, PH_SETUP };
#define REBOOT_REASON_GBL 1
#define REBOOT_REASON_ANDROID 2
#define NSEC_PER_MSEC 1000000u
#define USBCON_DETACH_CONFIRM_US @CONFIRM_US@
#define DMA_BYTES 0x10000u
#define NPHYS 10u
#define DWC(reg) (reg)
enum { DCTL = 0, DSTS = 1, DEVTEN = 2, DCFG = 3, DALEPENA = 4 };
#define RUN_STOP (1u << 31)
#define DEVCTRLHLT (1u << 22)

static struct {
    uint32_t state;
    bool busy_wait;
    uint32_t dwc, qs;
    uint8_t *dma;
    uint32_t snpsid;
    uint8_t phase, configured, address, ecm_alt, ecm_notify_step;
    uint64_t configured_session;
    uint8_t pend_addr, pend_cfg;
    uint16_t line_state;
    uint32_t ev_pos;
    struct { uint8_t busy, res, zlp; uint32_t posted; uint64_t since; } ep[NPHYS];
    bool sdam_wr_ok;
    int32_t sdam_apid;
    uint32_t sdam_obs, sdam_chn;
} u;
static void host_changes_state_on_cas(void) { u.state = S_HOST; }
static uint32_t usbcon_sysctl_req;
static uint64_t usbcon_detach_req;
static uint64_t usbcon_session_seq;
static uint64_t usbcon_quiet_until;
static int opd2515_usb_idle;
static uint64_t usbcon_rounds, usbcon_last_io;
static uint32_t regs[8];
static uint8_t dma_buf[DMA_BYTES];

static uint64_t clock_us;
static int seq, bus_resets, poll_calls, reset_seq, poll_seq, poll_configured;
static uint64_t reset_clock;
static int xfer_ends, setup_rearms;
static bool exit_after_one;
static bool device_init_ok = true;
static uint64_t seen_uncfg, seen_susp, seen_still;
static int delay_calls;
static uint32_t delay_last_interval, delay_last_scale;
static uint32_t delay_history[8];
static int delay_history_count;
static uint32_t poll_result, pump_result;
static int release_in_op_on_delay;
static bool halt_while_in_op;
static bool reset_saw_in_op, poll_saw_in_op;
static int loop_iterations;
static void (*g_between_polls_hook)(void);
static bool return_to_run_after_host_delay;
static int hook_stage;
static uint64_t hook_session, hook_new_session;
static bool hook_unmap_dma;
static int invalid_dsts_reads;

static void note(const char *fmt, ...) { (void)fmt; }
static void dsb(void) {}
static void delay_for_interval(uint32_t interval, uint32_t scale) {
    delay_calls++;
    delay_last_interval = interval;
    delay_last_scale = scale;
    if (delay_history_count < 8) delay_history[delay_history_count++] = interval;
    if (release_in_op_on_delay > 0 && --release_in_op_on_delay == 0) {
        os_atomic_store(&in_op, 0u, release);
    }
    if (return_to_run_after_host_delay &&
        interval == 20u && scale == NSEC_PER_MSEC) {
        return_to_run_after_host_delay = false;
        u.state = S_RUN;
    }
    if (exit_after_one) { exit_after_one = false; u.state = S_FAIL; }
}
static uint32_t rd(uint32_t reg) {
    if (reg == DSTS && (u.dwc == 0u || u.dma == NULL)) {
        invalid_dsts_reads++;
    }
    return regs[reg];
}
static uint64_t now_us(void) { return clock_us; }
static uint64_t mach_absolute_time(void) { return clock_us; }
static void wr(uint32_t reg, uint32_t val) { regs[reg] = val; }
static void set_bits(uint32_t reg, uint32_t clr, uint32_t set) {
    if (reg == DCTL && (clr & RUN_STOP) != 0u && in_op != 0u) {
        halt_while_in_op = true;
    }
    regs[reg] = (regs[reg] & ~clr) | set;
}
static int wait_bits(uint32_t reg, uint32_t mask, uint32_t val, uint32_t timeout, uint32_t step) {
    (void)reg; (void)mask; (void)val; (void)timeout; (void)step; return 0;
}
static void flush_tx_before_reset(void) {}
static void reboot_with_sdam_reason(uint32_t reason, const char *why) { (void)reason; (void)why; }
static void psci_system_reset(void) {}
static void dma_sync(uint32_t off, uint32_t len) { (void)off; (void)len; }
static bool device_core_init(bool ss) { (void)ss; return device_init_ok; }
static void xfer_end(uint32_t phys) { (void)phys; xfer_ends++; }
static void arm_setup(void) { setup_rearms++; u.phase = PH_SETUP; }

uint64_t sm8845_usbcon_configured_session(void);
void sm8845_usbcon_notify_detach(uint64_t session);
int sm8845_usbcon_suspend_for_host(void);
int sm8845_usbcon_resume_from_host(void);

@IDLE_MS@
@ALLOCATE@
@COMMIT@
@INACTIVE@
@DELAY_CAP@
@UNCONFIGURE@
@BUS_RESET_IMPL@
@SESSION@
@NOTIFY@
@SUSPEND@
@RESUME@

static void hook_delayed_4(void) {
    regs[DSTS] = 4u << 18;
}
static void hook_permanent(void) {
    int stage = hook_stage++;
    clock_us = (stage == 0) ? 60000u : 1000u + USBCON_DETACH_CONFIRM_US;
}
static void hook_expire_4(void) {
    int stage = hook_stage++;
    if (stage == 0) {
        clock_us = 60000u;
    } else {
        clock_us = 1000u + USBCON_DETACH_CONFIRM_US;
        regs[DSTS] = 4u << 18;
    }
}
static void hook_repeat_token(void) {
    int stage = hook_stage++;
    if (stage == 0) {
        sm8845_usbcon_notify_detach(hook_session);
        clock_us = 60000u;
        regs[DSTS] = 5u << 18;
    } else if (stage == 1) {
        clock_us = 1000u + USBCON_DETACH_CONFIRM_US;
        regs[DSTS] = 4u << 18;
    } else {
        regs[DSTS] = 4u << 18;
    }
}
static void hook_expire_then_rearm(void) {
    int stage = hook_stage++;
    if (stage == 0) {
        clock_us = 1000u + USBCON_DETACH_CONFIRM_US;
        regs[DSTS] = 4u << 18;
    } else if (stage == 1) {
        clock_us = 2000u + USBCON_DETACH_CONFIRM_US;
        regs[DSTS] = 5u << 18;
        sm8845_usbcon_notify_detach(hook_session);
    } else if (stage == 2) {
        regs[DSTS] = 4u << 18;
    }
}
static void hook_reconfigure_stale(void) {
    usbcon_commit_configuration(1u);
    sm8845_usbcon_notify_detach(hook_session);
    regs[DSTS] = 4u << 18;
}
static void hook_new_token(void) {
    int stage = hook_stage++;
    if (stage == 0) {
        usbcon_commit_configuration(1u);
        hook_new_session = sm8845_usbcon_configured_session();
        sm8845_usbcon_notify_detach(hook_new_session);
        regs[DSTS] = 5u << 18;
        clock_us = 2000u;
    } else {
        regs[DSTS] = 4u << 18;
    }
}
static void hook_role_change(void) {
    u.state = S_HOST;
    return_to_run_after_host_delay = true;
    regs[DSTS] = 4u << 18;
}
static void hook_invalid_controller(void) {
    int stage = hook_stage++;
    if (stage == 0) {
        if (hook_unmap_dma) {
            u.dwc = 0x1000u;
            u.dma = NULL;
        } else {
            u.dwc = 0u;
            u.dma = dma_buf;
        }
    } else {
        u.dwc = 0x1000u;
        u.dma = dma_buf;
    }
    regs[DSTS] = 4u << 18;
}
static void hook_stale_token(void) {
    sm8845_usbcon_notify_detach(hook_session);
    regs[DSTS] = 4u << 18;
}

static void bus_reset(bool rearm) {
    if (in_op != 0u) reset_saw_in_op = true;
    bus_resets++;
    reset_seq = ++seq;
    reset_clock = clock_us;
    usbcon_bus_reset_impl(rearm);
}
static uint32_t poll_events(void) {
    if (in_op != 0u) poll_saw_in_op = true;
    poll_calls++;
    poll_seq = ++seq;
    poll_configured = u.configured;
    return poll_result;
}
static void ep0_watchdog(void) {}
static uint32_t pump(void) { return pump_result; }
static void run_monitor_cmd(void) {
    if (exit_after_one) {
        exit_after_one = false;
        u.state = S_FAIL;
        return;
    }
    if (loop_iterations > 0) {
        loop_iterations--;
        if (loop_iterations == 0) {
            u.state = S_FAIL;
        } else if (g_between_polls_hook) {
            g_between_polls_hook();
        }
    }
}

static void run_loop(void) {
    uint64_t uncfg_since = 111u, susp_since = 222u, still_since = 333u;
@LOOP@
    seen_uncfg = uncfg_since;
    seen_susp = susp_since;
    seen_still = still_since;
    (void)uncfg_since; (void)susp_since; (void)still_since;
}

static void reset_state(void) {
    memset(&u, 0, sizeof(u));
    memset(regs, 0, sizeof(regs));
    in_op = 0u; usbcon_sysctl_req = 0; usbcon_detach_req = 0;
    usbcon_session_seq = 0; usbcon_quiet_until = 0;
    opd2515_usb_idle = 0; usbcon_rounds = usbcon_last_io = 0;
    seq = bus_resets = poll_calls = reset_seq = poll_seq = poll_configured = 0;
    reset_clock = 0u;
    xfer_ends = setup_rearms = 0;
    exit_after_one = false; device_init_ok = true;
    seen_uncfg = seen_susp = seen_still = 0;
    delay_calls = 0; delay_last_interval = 0; delay_last_scale = 0;
    memset(delay_history, 0, sizeof(delay_history));
    delay_history_count = 0;
    poll_result = pump_result = 0u;
    release_in_op_on_delay = 0;
    halt_while_in_op = reset_saw_in_op = poll_saw_in_op = false;
    g_in_op_cas_hook = NULL;
    clock_us = 0u;
    loop_iterations = 0;
    g_between_polls_hook = NULL;
    return_to_run_after_host_delay = false;
    hook_stage = 0;
    hook_session = 0u;
    hook_new_session = 0u;
    hook_unmap_dma = false;
    invalid_dsts_reads = 0;
}

#define CHECK(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void) {
    /* Fresh identity on every nonzero commit, including same-value reconfiguration. */
    reset_state();
    usbcon_commit_configuration(1u);
    uint64_t a = sm8845_usbcon_configured_session();
    CHECK(a != 0u && u.configured == 1u);
    usbcon_commit_configuration(1u);
    uint64_t b = sm8845_usbcon_configured_session();
    CHECK(b != 0u && b != a);
    usbcon_commit_configuration(0u);
    CHECK(u.configured == 0u && sm8845_usbcon_configured_session() == 0u);

    /* Unconfigure and bus reset invalidate the session. */
    reset_state();
    usbcon_commit_configuration(1u);
    CHECK(sm8845_usbcon_configured_session() != 0u);
    unconfigure();
    CHECK(u.configured == 0u && sm8845_usbcon_configured_session() == 0u);
    usbcon_commit_configuration(1u);
    CHECK(sm8845_usbcon_configured_session() != 0u);
    usbcon_bus_reset_impl(true);
    CHECK(u.configured == 0u && sm8845_usbcon_configured_session() == 0u);

    /* Host transition invalidates identity and drops stale pending detach. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.qs = 0x3000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t host_session = sm8845_usbcon_configured_session();
    CHECK(host_session != 0u);
    usbcon_detach_req = host_session;
    CHECK(sm8845_usbcon_suspend_for_host() == 0);
    CHECK(u.state == S_HOST && u.configured == 0u);
    CHECK(sm8845_usbcon_configured_session() == 0u && usbcon_detach_req == 0u);
    CHECK(sm8845_usbcon_resume_from_host() == 0);
    CHECK(u.state == S_RUN && sm8845_usbcon_configured_session() == 0u);

    /* Capture -> same-value reconfiguration -> host roundtrip -> late publish:
     * the old token must not clear the new configured session. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.qs = 0x3000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t captured = sm8845_usbcon_configured_session();
    usbcon_commit_configuration(1u);
    uint64_t reconfigured = sm8845_usbcon_configured_session();
    CHECK(captured != 0u && reconfigured != 0u && reconfigured != captured);
    CHECK(sm8845_usbcon_suspend_for_host() == 0);
    CHECK(sm8845_usbcon_resume_from_host() == 0);
    usbcon_commit_configuration(1u);
    uint64_t current = sm8845_usbcon_configured_session();
    CHECK(current != 0u && current != reconfigured && current != captured);
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    regs[DSTS] = 4u << 18;
    sm8845_usbcon_notify_detach(captured);
    usbcon_quiet_until = 0x1234u;
    exit_after_one = true;
    run_loop();
    CHECK(bus_resets == 0 && poll_calls == 1 && poll_configured == 1);
    CHECK(usbcon_quiet_until == 0x1234u);
    CHECK(seen_uncfg == 111u && seen_susp == 222u && seen_still == 333u);
    CHECK(usbcon_detach_req == 0u);

    /* Active U0/ON DWC must preserve the matching configured session. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t active = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(active);
    regs[DSTS] = 0u;
    usbcon_quiet_until = 0x1234u;
    exit_after_one = true;
    run_loop();
    CHECK(bus_resets == 0 && poll_calls == 1 && poll_configured == 1);
    CHECK(usbcon_quiet_until == 0x1234u && usbcon_detach_req == 0u);
    CHECK(seen_uncfg == 111u && seen_susp == 222u && seen_still == 333u);

    /* USB2 link states other than Suspend/L2 (3) and Disconnected (4) never
     * reset; the bounded watch keeps normal polling and timer state unchanged. */
    for (uint32_t link = 0u; link < 16u; link++) {
        if (link == 3u || link == 4u) continue;
        reset_state();
        u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
        usbcon_commit_configuration(1u);
        uint64_t s = sm8845_usbcon_configured_session();
        sm8845_usbcon_notify_detach(s);
        regs[DSTS] = link << 18;
        usbcon_quiet_until = 0x1234u;
        exit_after_one = true;
        run_loop();
        CHECK(bus_resets == 0 && poll_calls == 1 && poll_configured == 1);
        CHECK(usbcon_quiet_until == 0x1234u && usbcon_detach_req == 0u);
        CHECK(seen_uncfg == 111u && seen_susp == 222u && seen_still == 333u);
        CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == s);
        CHECK(!reset_saw_in_op && poll_saw_in_op);
    }

    /* Halted, non-high-speed, and incomplete controller states veto reset and
     * clear any active watch. */
    {
        const struct {
            uint32_t dwc;
            uint8_t *dma;
            uint32_t dsts;
        } bad[] = {
            { 0x1000u, dma_buf, (4u << 18) | DEVCTRLHLT },
            { 0x1000u, dma_buf, (4u << 18) | 1u },
            { 0x1000u, dma_buf, (4u << 18) | 2u },
            { 0x1000u, dma_buf, 0xffffffffu },
            { 0u, dma_buf, 4u << 18 },
            { 0x1000u, NULL, 4u << 18 },
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            reset_state();
            u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
            usbcon_commit_configuration(1u);
            uint64_t s = sm8845_usbcon_configured_session();
            sm8845_usbcon_notify_detach(s);
            u.dwc = bad[i].dwc;
            u.dma = bad[i].dma;
            regs[DSTS] = bad[i].dsts;
            usbcon_quiet_until = 0x1234u;
            exit_after_one = true;
            run_loop();
            CHECK(bus_resets == 0 && poll_calls == 1 && poll_configured == 1);
            CHECK(usbcon_quiet_until == 0x1234u && usbcon_detach_req == 0u);
            CHECK(seen_uncfg == 111u && seen_susp == 222u && seen_still == 333u);
            CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == s);
            CHECK(!reset_saw_in_op && poll_saw_in_op);
            CHECK(invalid_dsts_reads == 0);
        }
    }

    /* A matching USB2 Disconnected link (4) resets exactly once before poll_events. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t matching = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(matching);
    regs[DSTS] = (4u << 18) | (0x1234u << 3);
    usbcon_quiet_until = 0x1234u;
    exit_after_one = true;
    run_loop();
    CHECK(bus_resets == 1 && poll_calls == 1);
    CHECK(reset_saw_in_op && poll_saw_in_op);
    CHECK(reset_seq > 0 && reset_seq < poll_seq);
    CHECK(poll_configured == 0);
    CHECK(usbcon_detach_req == 0u && usbcon_quiet_until == 0u);
    CHECK(seen_uncfg == 0u && seen_susp == 0u && seen_still == 0u);
    CHECK(sm8845_usbcon_configured_session() == 0u && u.configured == 0u);
    CHECK(in_op == 0u);

    /* Real-device cable-detach DSTS samples stay in USB2 HS Suspend/L2 (3)
     * while QSCRATCH keeps VBUS_VALID=1. A matching UCSI detach_session must
     * therefore reset for each observed vector. */
    {
        const uint32_t real_dsts[] = {
            0x008ffb58u, 0x008e13e8u, 0x008eed40u, 0x000f0518u,
        };
        for (size_t i = 0; i < sizeof(real_dsts) / sizeof(real_dsts[0]); i++) {
            reset_state();
            u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
            usbcon_commit_configuration(1u);
            uint64_t matching_suspend = sm8845_usbcon_configured_session();
            sm8845_usbcon_notify_detach(matching_suspend);
            regs[DSTS] = real_dsts[i];
            usbcon_quiet_until = 0x1234u;
            exit_after_one = true;
            run_loop();
            CHECK(bus_resets == 1 && poll_calls == 1);
            CHECK(reset_saw_in_op && poll_saw_in_op);
            CHECK(reset_seq > 0 && reset_seq < poll_seq);
            CHECK(poll_configured == 0);
            CHECK(usbcon_detach_req == 0u && usbcon_quiet_until == 0u);
            CHECK(sm8845_usbcon_configured_session() == 0u && u.configured == 0u);
            CHECK(in_op == 0u);
        }
    }

    /* An older publisher must not overwrite a newer pending request. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t older = sm8845_usbcon_configured_session();
    usbcon_commit_configuration(1u);
    uint64_t newer = sm8845_usbcon_configured_session();
    CHECK(newer > older);
    sm8845_usbcon_notify_detach(newer);
    sm8845_usbcon_notify_detach(older);
    CHECK(usbcon_detach_req == newer);
    regs[DSTS] = 4u << 18;
    usbcon_quiet_until = 0x1234u;
    exit_after_one = true;
    run_loop();
    CHECK(bus_resets == 1 && poll_calls == 1 && poll_configured == 0);
    CHECK(usbcon_quiet_until == 0u);

    /* Foreign in_op owner (host suspend flush): skip this iteration without
     * clearing in_op or consuming the pending detach.  exit_after_one breaks
     * the busy-defer branch in delay_for_interval() so the test stays bounded. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t foreign_owner = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(foreign_owner);
    regs[DSTS] = 4u << 18;
    in_op = 1u;
    usbcon_quiet_until = 0x1234u;
    exit_after_one = true;
    run_loop();
    CHECK(delay_calls == 1 && delay_last_interval == 1u && delay_last_scale == NSEC_PER_MSEC);
    CHECK(in_op == 1u);
    CHECK(bus_resets == 0 && poll_calls == 0 && !reset_saw_in_op && !poll_saw_in_op);
    CHECK(usbcon_detach_req == foreign_owner);
    CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == foreign_owner);
    CHECK(usbcon_quiet_until == 0x1234u);
    CHECK(seen_uncfg == 111u && seen_susp == 222u && seen_still == 333u);

    /* Host changes to S_HOST after the loop observes S_RUN but before CAS.
     * The worker acquires in_op, rechecks S_RUN, releases, and touches no DWC state. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t host_changed = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(host_changed);
    regs[DSTS] = 4u << 18;
    g_in_op_cas_hook = host_changes_state_on_cas;
    exit_after_one = true;
    run_loop();
    CHECK(in_op == 0u);
    CHECK(bus_resets == 0 && poll_calls == 0 && !reset_saw_in_op && !poll_saw_in_op);
    CHECK(u.state == S_FAIL);
    CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == host_changed);
    CHECK(usbcon_detach_req == 0u);
    CHECK(delay_calls == 1 && delay_last_interval == 20u && delay_last_scale == NSEC_PER_MSEC);

    /* Host suspend CAS with a foreign owner must preserve the 100 ms timeout,
     * state, pending detach, and avoid halting DWC while in_op is held. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.qs = 0x3000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t held_session = sm8845_usbcon_configured_session();
    usbcon_detach_req = held_session;
    in_op = 1u;
    CHECK(sm8845_usbcon_suspend_for_host() == -16);
    CHECK(u.state == S_RUN && in_op == 1u);
    CHECK(delay_calls == 100 && delay_last_interval == 1u && delay_last_scale == NSEC_PER_MSEC);
    CHECK(usbcon_detach_req == held_session && u.configured == 1u);
    CHECK(sm8845_usbcon_configured_session() == held_session);
    CHECK(!halt_while_in_op);

    /* Once the foreign owner releases, suspend may clear stale detach and halt. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.qs = 0x3000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t wait_session = sm8845_usbcon_configured_session();
    usbcon_detach_req = wait_session;
    in_op = 1u;
    release_in_op_on_delay = 1;
    CHECK(sm8845_usbcon_suspend_for_host() == 0);
    CHECK(delay_calls == 1 && delay_last_interval == 1u && delay_last_scale == NSEC_PER_MSEC);
    CHECK(u.state == S_HOST && in_op == 0u);
    CHECK(usbcon_detach_req == 0u && u.configured == 0u);
    CHECK(sm8845_usbcon_configured_session() == 0u);
    CHECK(!halt_while_in_op);

    /* Zero is unavailable; duplicate publication is harmless. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(0u);
    CHECK(usbcon_detach_req == 0u);
    sm8845_usbcon_notify_detach(s);
    sm8845_usbcon_notify_detach(s);
    CHECK(usbcon_detach_req == s);

    /* Quiet polling is capped to 4 ms only while a valid detach watch is
     * unexpired, so the 100 ms confirmation window is not skipped. */
    for (int idle = 0; idle <= 1; ++idle) {
        reset_state();
        u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
        usbcon_commit_configuration(1u);
        uint64_t quiet_watch_s = sm8845_usbcon_configured_session();
        sm8845_usbcon_notify_detach(quiet_watch_s);
        regs[DSTS] = 5u << 18;
        opd2515_usb_idle = idle;
        clock_us = 3200000u; /* Aligned to the 16 ms grid, past the idle threshold. */
        usbcon_quiet_until = clock_us + 1000000u;
        loop_iterations = 2;
        g_between_polls_hook = hook_delayed_4;
        run_loop();
        CHECK(bus_resets == 1 && poll_calls == 2);
        CHECK(delay_history_count == 2 && delay_history[0] == 4u);
        CHECK(delay_history[1] == (idle ? 16u : 4u));
        CHECK(usbcon_rounds == 2u);
        CHECK(usbcon_quiet_until == 0u);
    }

    /* Outside a pending watch, quiet mode stays at 250 ms and event-driven
     * polling stays at 1 ms. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    usbcon_quiet_until = clock_us + 1000000u;
    exit_after_one = true;
    run_loop();
    CHECK(delay_calls == 1 && delay_history[0] == 250u);
    CHECK(bus_resets == 0 && usbcon_quiet_until == clock_us + 1000000u);
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    clock_us = 1000u;
    usbcon_quiet_until = clock_us + 1000000u;
    poll_result = 1u;
    exit_after_one = true;
    run_loop();
    CHECK(delay_calls == 1 && delay_history[0] == 1u);
    CHECK(usbcon_quiet_until == 0u);

    /* A first ambiguous running high-speed USB2 DSTS (Early Suspend or U0) is
     * confirmed by link 4 on the next poll within the bounded worker window. */
    {
        const uint32_t first_dsts[] = { 5u << 18, 0u << 18 };
        for (size_t i = 0; i < sizeof(first_dsts) / sizeof(first_dsts[0]); i++) {
            reset_state();
            u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
            usbcon_commit_configuration(1u);
            uint64_t delayed_s = sm8845_usbcon_configured_session();
            sm8845_usbcon_notify_detach(delayed_s);
            regs[DSTS] = first_dsts[i];
            clock_us = 1000u;
            usbcon_quiet_until = 0x1234u;
            loop_iterations = 2;
            g_between_polls_hook = hook_delayed_4;
            run_loop();
            CHECK(bus_resets == 1 && poll_calls == 2);
            CHECK(reset_saw_in_op && poll_saw_in_op);
            CHECK(reset_seq > 0 && reset_seq < poll_seq);
            CHECK(poll_configured == 0);
            CHECK(usbcon_detach_req == 0u && usbcon_quiet_until == 0u);
            CHECK(seen_uncfg == 0u && seen_susp == 0u && seen_still == 0u);
            CHECK(sm8845_usbcon_configured_session() == 0u && u.configured == 0u);
            CHECK(in_op == 0u);
        }
    }

    /* Permanent Early Suspend (5), Reset (6), or U0 must never reset; the
     * bounded watch expires without touching the configured session. */
    {
        const uint32_t links[] = { 5u, 6u, 0u };
        for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
            reset_state();
            u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
            usbcon_commit_configuration(1u);
            uint64_t permanent_s = sm8845_usbcon_configured_session();
            sm8845_usbcon_notify_detach(permanent_s);
            regs[DSTS] = links[i] << 18;
            clock_us = 1000u;
            loop_iterations = 3;
            g_between_polls_hook = hook_permanent;
            run_loop();
            CHECK(bus_resets == 0 && poll_calls == 3);
            CHECK(usbcon_detach_req == 0u);
            CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == permanent_s);
            CHECK(in_op == 0u);
        }
    }

    /* A link-4 sample after the deadline expires cannot reset. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t expired_s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(expired_s);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    loop_iterations = 3;
    g_between_polls_hook = hook_expire_4;
    run_loop();
    CHECK(bus_resets == 0 && poll_calls == 3);
    CHECK(usbcon_detach_req == 0u);
    CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == expired_s);

    /* Re-publishing the same token during an active watch cannot extend its
     * deadline; expiry alone with DSTS link 4 must not reset. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t repeat_s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(repeat_s);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    hook_session = repeat_s;
    loop_iterations = 4;
    g_between_polls_hook = hook_repeat_token;
    run_loop();
    CHECK(bus_resets == 0 && poll_calls == 4);
    CHECK(usbcon_detach_req == 0u);
    CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == repeat_s);

    /* Expiry clears the watch identity without resetting.  A later fresh UCSI
     * edge for the same configured session must arm a new watch and confirm. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    hook_session = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(hook_session);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    loop_iterations = 4;
    g_between_polls_hook = hook_expire_then_rearm;
    run_loop();
    CHECK(bus_resets == 1 && poll_calls == 4);
    CHECK(reset_seq == poll_calls);
    CHECK(reset_clock == 2000u + USBCON_DETACH_CONFIRM_US);
    CHECK(usbcon_detach_req == 0u);
    CHECK(sm8845_usbcon_configured_session() == 0u && u.configured == 0u);

    /* A reconfigure and stale callback for the old session clear the watch
     * and cannot reset the new configured session. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t stale_s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(stale_s);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    hook_session = stale_s;
    loop_iterations = 2;
    g_between_polls_hook = hook_reconfigure_stale;
    run_loop();
    uint64_t reconfigured_s = sm8845_usbcon_configured_session();
    CHECK(bus_resets == 0 && poll_calls == 2);
    CHECK(reconfigured_s != 0u && reconfigured_s != stale_s);
    CHECK(u.configured == 1u && usbcon_detach_req == 0u);

    /* A role change clears the watch; returning to S_RUN with the same
     * configured session must not reset from the old token. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t role_s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(role_s);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    loop_iterations = 2;
    g_between_polls_hook = hook_role_change;
    run_loop();
    CHECK(bus_resets == 0 && poll_calls == 2);
    CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == role_s);
    CHECK(usbcon_detach_req == 0u);

    /* Losing the mapped controller clears the watch; restoring it must not
     * reset the preserved session from the old token. */
    {
        const bool unmap_dma[] = { false, true };
        for (size_t i = 0; i < sizeof(unmap_dma) / sizeof(unmap_dma[0]); i++) {
            reset_state();
            u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
            usbcon_commit_configuration(1u);
            uint64_t invalid_s = sm8845_usbcon_configured_session();
            sm8845_usbcon_notify_detach(invalid_s);
            regs[DSTS] = 5u << 18;
            clock_us = 1000u;
            hook_unmap_dma = unmap_dma[i];
            loop_iterations = 3;
            g_between_polls_hook = hook_invalid_controller;
            run_loop();
            CHECK(bus_resets == 0 && poll_calls == 3);
            CHECK(invalid_dsts_reads == 0);
            CHECK(u.configured == 1u && sm8845_usbcon_configured_session() == invalid_s);
            CHECK(in_op == 0u);
        }
    }

    /* A new active token supersedes the old watch and can confirm/reset the
     * new configured session exactly once. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t old_s = sm8845_usbcon_configured_session();
    sm8845_usbcon_notify_detach(old_s);
    regs[DSTS] = 5u << 18;
    clock_us = 1000u;
    loop_iterations = 3;
    g_between_polls_hook = hook_new_token;
    run_loop();
    CHECK(bus_resets == 1 && poll_calls == 3);
    CHECK(reset_seq > 0 && reset_seq < poll_seq);
    CHECK(hook_new_session != 0u && hook_new_session > old_s);
    CHECK(usbcon_detach_req == 0u);
    CHECK(u.configured == 0u && sm8845_usbcon_configured_session() == 0u);

    /* A late stale token must not evict a valid watched request. */
    reset_state();
    u.state = S_RUN; u.dwc = 0x1000u; u.dma = dma_buf;
    usbcon_commit_configuration(1u);
    uint64_t late_old = sm8845_usbcon_configured_session();
    usbcon_commit_configuration(1u);
    uint64_t late_new = sm8845_usbcon_configured_session();
    CHECK(late_new > late_old);
    sm8845_usbcon_notify_detach(late_new);
    regs[DSTS] = 5u << 18;
    usbcon_quiet_until = 0x1234u;
    clock_us = 1000u;
    hook_session = late_old;
    loop_iterations = 2;
    g_between_polls_hook = hook_stale_token;
    run_loop();
    CHECK(bus_resets == 1 && poll_calls == 2 && poll_configured == 0);
    CHECK(usbcon_detach_req == 0u && usbcon_quiet_until == 0u);
    CHECK(sm8845_usbcon_configured_session() == 0u && u.configured == 0u);

    /* Explicit predicate matrix: only high-speed USB2 Suspend/L2 (3) or
     * Disconnected (4), and never a halted controller. */
    CHECK(usbcon_detach_link_inactive(3u << 18));
    CHECK(usbcon_detach_link_inactive(4u << 18));
    CHECK(usbcon_detach_link_inactive((4u << 18) | (0x1234u << 3)));
    for (uint32_t link = 0u; link < 16u; link++) {
        if (link == 3u || link == 4u) continue;
        CHECK(!usbcon_detach_link_inactive(link << 18));
    }
    CHECK(!usbcon_detach_link_inactive((4u << 18) | DEVCTRLHLT));
    CHECK(!usbcon_detach_link_inactive((4u << 18) | 1u));
    CHECK(!usbcon_detach_link_inactive((4u << 18) | 2u));
    CHECK(!usbcon_detach_link_inactive(0xffffffffu));

    puts("usbcon detach behavior: all passed");
    return 0;
}
""".replace("@IDLE_MS@", idle_ms).replace("@ALLOCATE@", allocate).replace("@COMMIT@", commit).replace("@INACTIVE@", inactive).replace(
                "@UNCONFIGURE@", unconfigure
            ).replace("@DELAY_CAP@", delay_cap).replace("@BUS_RESET_IMPL@", bus_reset_impl).replace(
                "@SESSION@", session_getter
            ).replace(
                "@NOTIFY@", notify
            ).replace("@SUSPEND@", suspend).replace("@RESUME@", resume).replace("@LOOP@", loop).replace(
                "@CONFIRM_US@", confirm_us
            )

            c_file = tmp_dir / "usbcon_detach_behavior.c"
            bin_file = tmp_dir / "usbcon_detach_behavior"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wstrict-prototypes",
                 "-Wmissing-prototypes", "-Wcast-qual", "-fsanitize=address,undefined",
                 str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")
            self.assertIn("all passed", r_res.stdout)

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
    (void)detach_seen_session; (void)detach_watch_until;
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

    def test_usbnet_update_link_and_stop_barrier_behavior(self) -> None:
        """Exercise actual link, RX and callback shutdown code with host mocks."""
        import shutil
        import tempfile

        cxx = shutil.which("clang++") or shutil.which("c++")
        if not cxx:
            self.skipTest("No C++ compiler available for the usbnet behavior test")

        source = (BOARD_DIR / "package" / "Opd2515UsbNet.cpp").read_text(encoding="utf-8")
        start = source.index("\n", source.index("    OSDeclareDefaultStructors(Opd2515UsbNet)"))
        end = source.index("\npublic:\n", start)
        methods = source[start:end].replace("Opd2515UsbNet", "TestUsbNet")

        def extract_func(sig: str) -> str:
            i = source.index(sig)
            j = source.index("\n}\n", i) + len("\n}\n")
            return source[i:j]

        stop_fn = extract_func("void Opd2515UsbNet::stop(IOService *provider) {")
        stop_fn = stop_fn.replace("void Opd2515UsbNet::stop", "void stop", 1)
        stop_fn = stop_fn.replace("IOEthernetController::stop(provider);", "baseStop(provider);", 1)
        free_fn = extract_func("void Opd2515UsbNet::free() {")
        free_fn = free_fn.replace("void Opd2515UsbNet::free()", "void free()", 1)
        free_fn = free_fn.replace("IOEthernetController::free();", "baseFree();", 1)
        output_start = source.index("    UInt32 outputPacket(mbuf_t packet, void *) override {")
        output_end = source.index("\n    void printStatus()", output_start)
        output_fn = source[output_start:output_end]
        output_fn = output_fn.replace("    UInt32 outputPacket(mbuf_t packet, void *) override", "    UInt32 outputPacket(mbuf_t packet, void *)", 1)
        lifecycle_start = source.index("static bool ensureUsbNetLifecycleLock() {")
        lifecycle_end = source.index("\n\nstatic int opd2515UsbNetCmd", lifecycle_start)
        lifecycle = source[lifecycle_start:lifecycle_end].replace("Opd2515UsbNet", "TestUsbNet")
        start_fn = extract_func("bool Opd2515UsbNet::start(IOService *provider) {")
        self.assertIn("updateLink(false);", start_fn)
        self.assertNotIn("updateLink(sm8845_usbnet_active() != 0", start_fn)
        self.assertIn("fLinkUp = published ? want : kLinkUnknown;", methods)
        open_admission = start_fn.index("__atomic_store_n(&fAdmission, 0u, __ATOMIC_RELEASE);")
        self.assertLess(start_fn.rindex("return false;"), open_admission)
        self.assertLess(open_admission, start_fn.index("fInterface->registerService();"))

        harness = r"""
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using uint8_t = std::uint8_t;
using uint16_t = std::uint16_t;
using uint32_t = std::uint32_t;
using uint64_t = std::uint64_t;
using UInt32 = uint32_t;
using wait_result_t = int;

constexpr uint32_t kUsbNetFrameCap = 1536u;
constexpr uint32_t kLinkUnknown = 2u;
constexpr uint64_t kUsbNetLinkSpeedBps = 480ULL * 1000 * 1000;
constexpr uint32_t kIONetworkLinkValid = 1u;
constexpr uint32_t kIONetworkLinkActive = 2u;
constexpr int MBUF_DONTWAIT = 0;
constexpr int THREAD_UNINT = 0;
constexpr int THREAD_TIMED_OUT = 1;
constexpr uint32_t kMillisecondScale = 1000u;

struct IONetworkMedium {};
struct IOService {};
struct mbuf {
    size_t len = 60u;
    uint8_t bytes[kUsbNetFrameCap] = {};
};
using mbuf_t = mbuf *;

struct IOLock {
    std::mutex m;
    std::condition_variable cv;
    std::unordered_map<void *, uint64_t> epochs;
    std::atomic<int> waiters{0};
};

static std::mutex g_link_mu;
static std::condition_variable g_link_cv;

static IOLock *g_parked_lock = nullptr;
static thread_local bool g_park_before_lock = false;
static std::atomic<int> g_parked_lock_waiters{0};
static bool g_release_parked_lock = false;

static std::atomic<int> g_blocked_sleepers{0};
static std::atomic<int> g_sleep_timed_out{0};
static std::atomic<int> g_sleep_entered{0};

static IOLock *IOLockAlloc() { return new IOLock(); }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) {
    l->waiters.fetch_add(1);
    if (l == g_parked_lock && g_park_before_lock) {
        g_parked_lock_waiters.fetch_add(1);
        std::unique_lock<std::mutex> lk(g_link_mu);
        g_link_cv.wait(lk, [] { return g_release_parked_lock; });
        g_parked_lock_waiters.fetch_sub(1);
    }
    l->m.lock();
    l->waiters.fetch_sub(1);
}
static void IOLockUnlock(IOLock *l) { l->m.unlock(); }

static int IOLockSleep(IOLock *l, void *event, int interruptible) {
    (void)interruptible;
    uint64_t start = l->epochs[event];
    std::unique_lock<std::mutex> lk(l->m, std::adopt_lock);
    g_blocked_sleepers.fetch_add(1);
    l->cv.wait(lk, [&] { return l->epochs[event] != start; });
    g_blocked_sleepers.fetch_sub(1);
    lk.release();
    return 0;
}

static void clock_interval_to_deadline(uint32_t ms, uint32_t scale, uint64_t *out) {
    (void)scale;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    *out = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count()) + ms;
}

static int IOLockSleepDeadline(IOLock *l, void *event, uint64_t deadline, int interruptible) {
    (void)interruptible;
    g_sleep_entered.store(1);
    uint64_t start = l->epochs[event];
    std::unique_lock<std::mutex> lk(l->m, std::adopt_lock);
    const auto tp = std::chrono::steady_clock::time_point(std::chrono::milliseconds(deadline));
    const bool woke = l->cv.wait_until(lk, tp, [&] { return l->epochs[event] != start; });
    lk.release();
    if (!woke) {
        g_sleep_timed_out.store(1);
        return THREAD_TIMED_OUT;
    }
    return 0;
}

static void IOLockWakeup(IOLock *l, void *event, bool oneThread) {
    (void)oneThread;
    l->epochs[event]++;
    l->cv.notify_all();
}

static void IOSleep(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

static void *current_thread() { return nullptr; }
static std::atomic<int> g_thread_terminated{0};
static void thread_terminate(void *) { g_thread_terminated.store(1); }

static std::atomic<int> g_active{0};
static int opd2515_usb_idle;
static uint64_t opd2515_usbnet_rounds;
static std::atomic<int> g_lpm_sleeping{0};
static std::atomic<uint32_t> g_quiet_delay_ms{0};
static int sm8845_usbnet_active(void) { return g_active.load(); }
static int opd2515_lpm_is_sleeping(void) { return g_lpm_sleeping.load(); }
static uint32_t opd2515_quiet_delay_ms(uint32_t) { return g_quiet_delay_ms.load(); }

static std::function<uint32_t(void *, uint32_t)> g_rx_hook;
static uint32_t sm8845_usbnet_rx(void *buf, uint32_t cap) {
    return g_rx_hook ? g_rx_hook(buf, cap) : 0u;
}
static std::function<int(const void *, uint32_t)> g_tx_hook;
static std::atomic<int> g_tx_calls{0};
static std::atomic<int> g_tx_inflight{0};
static std::atomic<int> g_tx_entered{0};
static int sm8845_usbnet_tx(const void *buf, uint32_t len) {
    (void)buf;
    (void)len;
    g_tx_calls.fetch_add(1);
    g_tx_inflight.fetch_add(1);
    g_tx_entered.store(1);
    const int result = g_tx_hook ? g_tx_hook(buf, len) : 1;
    g_tx_inflight.fetch_sub(1);
    return result;
}
static mbuf *allocatePacket(uint32_t) { return reinterpret_cast<mbuf *>(0x1); }
static int mbuf_copyback(mbuf_t, size_t, size_t, const void *, int) { return 0; }
static size_t mbuf_pkthdr_len(mbuf_t packet) { return packet->len; }
static int mbuf_copydata(mbuf_t packet, size_t offset, size_t len, void *out) {
    std::memcpy(out, packet->bytes + offset, len);
    return 0;
}
static std::atomic<int> g_freed_packets{0};
static void freePacket(mbuf_t) { g_freed_packets.fetch_add(1); }

static std::atomic<int> g_in_input{0};
static std::atomic<int> g_uaf_detected{0};
static std::atomic<int> g_detach_during_input{0};
static std::atomic<int> g_detach_calls{0};
static std::atomic<int> g_detach_saw_exited{0};
static std::atomic<int> g_detach_saw_link_down{0};
static std::atomic<int> g_detach_saw_tx_idle{0};

struct IOEthernetInterface {
    bool detached = false;
    std::function<void(uint32_t)> input_hook;
    int inputPacket(mbuf_t, uint32_t len) {
        g_in_input.fetch_add(1);
        if (detached) g_uaf_detected.store(1);
        if (input_hook) input_hook(len);
        if (detached) g_uaf_detected.store(1);
        g_in_input.fetch_sub(1);
        return 0;
    }
};

struct TestUsbNet;
static TestUsbNet *volatile gUsbNetController = nullptr;
static IOLock *gUsbNetLifecycleLock = nullptr;
static void clearUsbNetController(TestUsbNet *controller);
#define OSSafeReleaseNULL(p) do { (p) = nullptr; } while (0)
#define IOFreeData(p, n) std::free(p)

static int g_link_calls = 0;
static bool g_link_paused = false;
static int g_pause_on_link_call = 0;
static int g_release_link_call = 0;
static int g_fail_on_link_call = 0;
static uint32_t g_last_link_flags = 0;
static const IONetworkMedium *g_last_link_medium = nullptr;
static uint64_t g_last_link_speed = 0;
static std::vector<bool> g_link_seq;
static std::vector<bool> g_link_ok;

struct TestUsbNet {
    std::atomic<int> refs{1};
    void retain() { refs.fetch_add(1); }
    void release() { refs.fetch_sub(1); }
@METHODS@
@OUTPUT@

    void baseStop(IOService *) {}
    void baseFree() {}

    void detachInterface(IOEthernetInterface *iface) {
        if (g_in_input.load() > 0) g_detach_during_input.store(1);
        if (__atomic_load_n(&fRxExited, __ATOMIC_ACQUIRE) != 0u) g_detach_saw_exited.store(1);
        if (g_tx_inflight.load() == 0) g_detach_saw_tx_idle.store(1);
        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            if (!g_link_seq.empty() && !g_link_seq.back()) {
                g_detach_saw_link_down.store(1);
            }
        }
        g_detach_calls.fetch_add(1);
        if (iface) iface->detached = true;
    }

    bool setLinkStatus(uint32_t flags, const IONetworkMedium *medium, uint64_t speed = 0) {
        std::unique_lock<std::mutex> lk(g_link_mu);
        g_link_calls++;
        const int call = g_link_calls;
        const bool ok = call != g_fail_on_link_call;
        g_link_seq.push_back((flags & kIONetworkLinkActive) != 0u);
        g_link_ok.push_back(ok);
        g_last_link_flags = flags;
        g_last_link_medium = medium;
        g_last_link_speed = speed;
        if (g_pause_on_link_call == call) {
            g_link_paused = true;
            g_link_cv.notify_all();
            g_link_cv.wait(lk, [&] { return g_release_link_call >= call; });
        }
        return ok;
    }

@STOP@
@FREE@
};

@LIFECYCLE@

static TestUsbNet *make_net() {
    TestUsbNet *n = new TestUsbNet();
    if (!ensureUsbNetLifecycleLock()) std::abort();
    n->fMedium = new IONetworkMedium();
    n->fTxLock = IOLockAlloc();
    n->fLinkLock = IOLockAlloc();
    n->fRxLock = IOLockAlloc();
    n->fTxBuf = static_cast<uint8_t *>(std::malloc(kUsbNetFrameCap));
    n->fRxBuf = static_cast<uint8_t *>(std::malloc(kUsbNetFrameCap));
    n->fInterface = new IOEthernetInterface();
    n->fEnabled = 1;
    n->fAdmission = 0u;
    return n;
}

static void reset_link_state(TestUsbNet *n) {
    std::lock_guard<std::mutex> lk(g_link_mu);
    g_link_calls = 0;
    g_link_paused = false;
    g_pause_on_link_call = 0;
    g_release_link_call = 0;
    g_fail_on_link_call = 0;
    g_last_link_flags = 0;
    g_last_link_medium = nullptr;
    g_last_link_speed = 0;
    g_link_seq.clear();
    g_link_ok.clear();
    g_detach_saw_link_down.store(0);
    n->fLinkUp = kLinkUnknown;
    n->fEnabled = 1;
    g_active.store(1);
}

static bool wait_until(const std::function<bool()> &pred, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); std::exit(1); } } while (0)

int main() {
    /* Before a successful start, callbacks can reject without allocated resources. */
    {
        TestUsbNet n;
        mbuf packet;
        n.setEnabledAndRefresh(true);
        CHECK(n.outputPacket(&packet, nullptr) == static_cast<UInt32>(ENOBUFS));
        CHECK(n.fEnabled == 0u && g_link_calls == 0 && g_tx_calls.load() == 0);
        n.free();
    }

    /* 1: updateLink serializes fLinkUp transitions and setLinkStatus side effects. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        g_pause_on_link_call = 1;
        std::thread a([&] { n->updateLink(true); });
        {
            std::unique_lock<std::mutex> lk(g_link_mu);
            g_link_cv.wait(lk, [&] { return g_link_paused; });
        }
        std::thread b([&] { n->updateLink(false); });
        CHECK(wait_until([&] { return n->fLinkLock->waiters.load() > 0; }, 1000));
        CHECK(g_link_calls == 1);
        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_link_call = 1;
        }
        g_link_cv.notify_all();
        a.join();
        b.join();
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && g_link_seq[0] && !g_link_seq[1]);
        CHECK(n->fLinkUp == 0u);
        CHECK((g_last_link_flags & kIONetworkLinkActive) == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 2: refreshLink evaluates fEnabled under fLinkLock; disable wins over an in-flight enable. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 1;
        g_active.store(1);
        g_pause_on_link_call = 1;
        std::thread a([&] { (void)n->refreshLink(); });
        {
            std::unique_lock<std::mutex> lk(g_link_mu);
            g_link_cv.wait(lk, [&] { return g_link_paused; });
        }
        __atomic_store_n(&n->fEnabled, 0u, __ATOMIC_RELEASE);
        std::thread b([&] { (void)n->refreshLink(true); });
        CHECK(wait_until([&] { return n->fLinkLock->waiters.load() > 0; }, 1000));
        CHECK(g_link_calls == 1);
        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_link_call = 1;
        }
        g_link_cv.notify_all();
        a.join();
        b.join();
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && g_link_seq[0] && !g_link_seq[1]);
        CHECK(n->fLinkUp == 0u);
        CHECK((g_last_link_flags & kIONetworkLinkActive) == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 3: coalescing and force semantics. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        (void)n->refreshLink();
        (void)n->refreshLink();
        CHECK(g_link_calls == 1);
        g_active.store(0);
        (void)n->refreshLink();
        CHECK(g_link_calls == 2);
        (void)n->refreshLink(true);
        CHECK(g_link_calls == 3);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 4: failed up publication is not cached; the next poll retries and USB stays live. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 1;
        g_active.store(1);
        g_fail_on_link_call = 1;
        CHECK(n->refreshLink());
        CHECK(g_link_calls == 1);
        CHECK(g_link_seq.size() == 1 && g_link_seq[0]);
        CHECK(g_link_ok.size() == 1 && !g_link_ok[0]);
        CHECK(n->fLinkUp == kLinkUnknown);
        CHECK(n->refreshLink());
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && g_link_seq[0] && g_link_seq[1]);
        CHECK(g_link_ok.size() == 2 && !g_link_ok[0] && g_link_ok[1]);
        CHECK(n->fLinkUp == 1u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 5: failed down publication is not cached and retries even while disabled. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 0;
        g_active.store(1);
        g_fail_on_link_call = 1;
        CHECK(!n->refreshLink());
        CHECK(g_link_calls == 1);
        CHECK(g_link_seq.size() == 1 && !g_link_seq[0]);
        CHECK(g_link_ok.size() == 1 && !g_link_ok[0]);
        CHECK(n->fLinkUp == kLinkUnknown);
        CHECK(!n->refreshLink());
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && !g_link_seq[0] && !g_link_seq[1]);
        CHECK(g_link_ok.size() == 2 && !g_link_ok[0] && g_link_ok[1]);
        CHECK(n->fLinkUp == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 6: disabling after active never publishes active again and retries failed down. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 1;
        g_active.store(1);
        CHECK(n->refreshLink());
        CHECK(n->fLinkUp == 1u);
        n->fEnabled = 0;
        g_fail_on_link_call = 2;
        CHECK(!n->refreshLink(true));
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && g_link_seq[0] && !g_link_seq[1]);
        CHECK(g_link_ok.size() == 2 && g_link_ok[0] && !g_link_ok[1]);
        CHECK(n->fLinkUp == kLinkUnknown);
        CHECK(!n->refreshLink());
        CHECK(g_link_calls == 3);
        CHECK(g_link_seq.size() == 3 && !g_link_seq[1] && !g_link_seq[2]);
        CHECK(g_link_ok.size() == 3 && g_link_ok[2]);
        CHECK(n->fLinkUp == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 7: a forced same-state failure invalidates the cache and the next poll retries. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 1;
        g_active.store(1);
        CHECK(n->refreshLink());
        g_fail_on_link_call = 2;
        CHECK(n->refreshLink(true));
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && g_link_seq[0] && g_link_seq[1]);
        CHECK(g_link_ok.size() == 2 && g_link_ok[0] && !g_link_ok[1]);
        CHECK(n->fLinkUp == kLinkUnknown);
        CHECK(n->refreshLink());
        CHECK(g_link_calls == 3);
        CHECK(g_link_ok.size() == 3 && g_link_ok[2]);
        CHECK(n->fLinkUp == 1u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 8: forced same-state down failure also invalidates and retries. */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 0;
        g_active.store(1);
        CHECK(!n->refreshLink());
        g_fail_on_link_call = 2;
        CHECK(!n->refreshLink(true));
        CHECK(g_link_calls == 2);
        CHECK(g_link_seq.size() == 2 && !g_link_seq[0] && !g_link_seq[1]);
        CHECK(g_link_ok.size() == 2 && g_link_ok[0] && !g_link_ok[1]);
        CHECK(n->fLinkUp == kLinkUnknown);
        CHECK(!n->refreshLink());
        CHECK(g_link_calls == 3);
        CHECK(g_link_ok.size() == 3 && g_link_ok[2]);
        CHECK(n->fLinkUp == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 9: updateLink cannot publish active while disabled (start-time invariant). */
    {
        TestUsbNet *n = make_net();
        reset_link_state(n);
        n->fEnabled = 0;
        g_active.store(1);
        n->updateLink(true);
        CHECK(g_link_calls == 1);
        CHECK(g_link_seq.size() == 1 && !g_link_seq[0]);
        CHECK(n->fLinkUp == 0u);
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    /* 10: stop() waits for an in-flight rxLoop inputPacket before detach/free. */
    {
        TestUsbNet *n = make_net();
        IOEthernetInterface *iface = n->fInterface;
        g_active.store(1);
        n->fEnabled = 1;
        n->fStopping = 0;
        n->fRxStarted = 1;
        n->fRxExited = 0;
        g_in_input.store(0);
        g_uaf_detected.store(0);
        g_detach_during_input.store(0);
        g_detach_calls.store(0);
        g_detach_saw_exited.store(0);
        g_thread_terminated.store(0);

        std::mutex input_mu;
        std::condition_variable input_cv;
        bool input_entered = false;
        bool release_input = false;
        n->fInterface->input_hook = [&](uint32_t) {
            std::unique_lock<std::mutex> lk(input_mu);
            input_entered = true;
            input_cv.notify_all();
            input_cv.wait(lk, [&] { return release_input; });
        };
        g_rx_hook = [](void *buf, uint32_t) -> uint32_t {
            std::memset(buf, 0, 64);
            return 60u;
        };

        std::thread worker([&] { TestUsbNet::rxWorkerEntry(n, 0); });
        {
            std::unique_lock<std::mutex> lk(input_mu);
            input_cv.wait(lk, [&] { return input_entered; });
        }
        std::atomic<bool> stop_done{false};
        std::thread stopper([&] { n->stop(nullptr); stop_done.store(true); });
        CHECK(wait_until([] { return g_blocked_sleepers.load() > 0; }, 1000));
        CHECK(g_detach_calls.load() == 0);
        CHECK(!stop_done.load());
        {
            std::lock_guard<std::mutex> lk(input_mu);
            release_input = true;
        }
        input_cv.notify_all();
        stopper.join();
        CHECK(stop_done);
        CHECK(g_detach_calls.load() == 1);
        CHECK(g_detach_during_input.load() == 0);
        CHECK(g_detach_saw_exited.load() == 1);
        CHECK(g_uaf_detected.load() == 0);
        CHECK(__atomic_load_n(&n->fRxExited, __ATOMIC_ACQUIRE) == 1u);
        n->free();
        worker.join();
        CHECK(g_thread_terminated.load() == 1);
        delete iface;
        delete n->fMedium;
        delete n;
    }

    /* 11: stop() wakes a sleeping rxLoop via fStopping without waiting for the full timeout. */
    {
        TestUsbNet *n = make_net();
        IOEthernetInterface *iface = n->fInterface;
        g_active.store(0);
        n->fEnabled = 1;
        n->fStopping = 0;
        n->fRxStarted = 1;
        n->fRxExited = 0;
        g_lpm_sleeping.store(1);
        g_sleep_timed_out.store(0);
        g_sleep_entered.store(0);
        g_detach_calls.store(0);
        g_detach_during_input.store(0);
        g_detach_saw_exited.store(0);
        g_rx_hook = nullptr;

        std::thread worker([&] { TestUsbNet::rxWorkerEntry(n, 0); });
        CHECK(wait_until([] { return g_sleep_entered.load() == 1; }, 1000));
        n->stop(nullptr);
        worker.join();
        CHECK(g_sleep_timed_out.load() == 0);
        CHECK(g_detach_calls.load() == 1);
        CHECK(g_detach_saw_exited.load() == 1);
        n->free();
        delete iface;
        delete n->fMedium;
        delete n;
    }

    /* 12: stop drains RX and an enable parked before fLinkLock, then retries final down. */
    {
        TestUsbNet *n = make_net();
        IOEthernetInterface *iface = n->fInterface;
        reset_link_state(n);
        n->fStopping = 0;
        n->fRxStarted = 1;
        n->fRxExited = 0;
        g_in_input.store(0);
        g_uaf_detected.store(0);
        g_detach_during_input.store(0);
        g_detach_calls.store(0);
        g_detach_saw_exited.store(0);
        g_detach_saw_link_down.store(0);
        g_thread_terminated.store(0);
        g_blocked_sleepers.store(0);
        g_fail_on_link_call = 2; /* first final-down publication fails; stop retries */
        g_pause_on_link_call = 1;
        g_rx_hook = nullptr;
        g_parked_lock = n->fLinkLock;

        std::thread worker([&] { TestUsbNet::rxWorkerEntry(n, 0); });
        CHECK(wait_until([] {
            std::lock_guard<std::mutex> lk(g_link_mu);
            return g_link_paused;
        }, 1000));

        std::thread queued_enable([&] {
            g_park_before_lock = true;
            n->setEnabledAndRefresh(true);
        });
        CHECK(wait_until([] { return g_parked_lock_waiters.load() == 1; }, 1000));

        std::atomic<bool> stop_done{false};
        std::thread stopper([&] { n->stop(nullptr); stop_done.store(true); });
        CHECK(wait_until([] { return g_blocked_sleepers.load() == 1; }, 1000));
        std::atomic<bool> late_done{false};
        std::thread late_link([&] {
            n->setEnabledAndRefresh(false);
            n->setEnabledAndRefresh(true);
            late_done.store(true);
        });
        CHECK(wait_until([&] { return late_done.load(); }, 1000));
        late_link.join();
        CHECK(g_link_calls == 1);
        CHECK(!stop_done.load());
        CHECK(g_detach_calls.load() == 0);

        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_link_call = 1;
        }
        g_link_cv.notify_all();
        CHECK(wait_until([&] { return __atomic_load_n(&n->fRxExited, __ATOMIC_ACQUIRE) == 1u; }, 1000));
        CHECK(!wait_until([&] { return stop_done.load(); }, 100));
        CHECK(g_detach_calls.load() == 0);
        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_parked_lock = true;
        }
        g_link_cv.notify_all();
        CHECK(wait_until([&] { return stop_done.load(); }, 1000));
        worker.join();
        queued_enable.join();
        stopper.join();
        g_parked_lock = nullptr;

        CHECK(stop_done.load());
        CHECK(__atomic_load_n(&n->fStopping, __ATOMIC_ACQUIRE) == 1u &&
              __atomic_load_n(&n->fEnabled, __ATOMIC_ACQUIRE) == 0u && n->fLinkUp == 0u);
        CHECK(g_detach_calls.load() == 1);
        CHECK(g_detach_saw_exited.load() == 1);
        CHECK(g_detach_saw_link_down.load() == 1);
        CHECK(g_link_calls == 3);
        CHECK(g_link_seq.size() == 3 && g_link_seq[0] && !g_link_seq[1] && !g_link_seq[2]);
        CHECK(g_link_ok.size() == 3 && g_link_ok[0] && !g_link_ok[1] && g_link_ok[2]);
        CHECK((g_last_link_flags & kIONetworkLinkActive) == 0u);

        n->setEnabledAndRefresh(true);
        CHECK(n->fEnabled == 0u && n->fLinkUp == 0u && g_link_calls == 3);

        n->free();
        delete iface;
        delete n->fMedium;
        delete n;
    }

    /* 13: stop waits for TX parked before fTxLock even after the active send returns. */
    {
        TestUsbNet *n = make_net();
        IOEthernetInterface *iface = n->fInterface;
        reset_link_state(n);
        n->fRxStarted = 0;
        n->fRxExited = 1;
        g_detach_calls.store(0);
        g_detach_saw_tx_idle.store(0);
        g_freed_packets.store(0);
        g_tx_calls.store(0);
        g_tx_entered.store(0);
        g_tx_inflight.store(0);
        g_parked_lock_waiters.store(0);
        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_parked_lock = false;
        }
        g_parked_lock = n->fTxLock;

        std::mutex tx_mu;
        std::condition_variable tx_cv;
        bool release_tx = false;
        g_tx_hook = [&](const void *, uint32_t) {
            std::unique_lock<std::mutex> lk(tx_mu);
            tx_cv.wait(lk, [&] { return release_tx; });
            return 1;
        };

        mbuf first;
        mbuf queued;
        std::atomic<UInt32> first_result{EINVAL};
        std::atomic<UInt32> queued_result{EINVAL};
        std::atomic<bool> first_done{false};
        std::atomic<bool> queued_done{false};
        std::thread first_sender([&] {
            first_result.store(n->outputPacket(&first, nullptr));
            first_done.store(true);
        });
        CHECK(wait_until([] { return g_tx_inflight.load() == 1 && g_tx_entered.load() == 1; }, 1000));
        CHECK(__atomic_load_n(&n->fTxCalls, __ATOMIC_ACQUIRE) == 1u);

        std::thread queued_sender([&] {
            g_park_before_lock = true;
            queued_result.store(n->outputPacket(&queued, nullptr));
            g_park_before_lock = false;
            queued_done.store(true);
        });
        CHECK(wait_until([] { return g_parked_lock_waiters.load() == 1; }, 1000));
        CHECK(__atomic_load_n(&n->fTxCalls, __ATOMIC_ACQUIRE) == 2u);

        std::atomic<bool> stop_done{false};
        std::thread stopper([&] { n->stop(nullptr); stop_done.store(true); });
        CHECK(wait_until([&] {
            return __atomic_load_n(&n->fStopping, __ATOMIC_ACQUIRE) == 1u &&
                   (g_blocked_sleepers.load() == 1 || n->fTxLock->waiters.load() == 2);
        }, 1000));
        CHECK(!stop_done.load());
        CHECK(g_detach_calls.load() == 0);
        CHECK(g_tx_inflight.load() == 1);
        CHECK(g_parked_lock_waiters.load() == 1);

        mbuf late;
        std::atomic<UInt32> late_result{EINVAL};
        std::atomic<bool> late_done{false};
        std::thread late_sender([&] {
            late_result.store(n->outputPacket(&late, nullptr));
            late_done.store(true);
        });
        CHECK(wait_until([&] { return late_done.load(); }, 1000));
        late_sender.join();
        CHECK(late_result.load() == static_cast<UInt32>(ENOBUFS));
        CHECK(g_tx_calls.load() == 1);

        {
            std::lock_guard<std::mutex> lk(tx_mu);
            release_tx = true;
        }
        tx_cv.notify_all();
        CHECK(wait_until([&] { return first_done.load() && g_tx_inflight.load() == 0; }, 1000));
        CHECK(!wait_until([&] { return stop_done.load(); }, 100));
        CHECK(g_detach_calls.load() == 0);
        CHECK(g_detach_saw_tx_idle.load() == 0);
        CHECK(g_tx_calls.load() == 1);

        {
            std::lock_guard<std::mutex> lk(g_link_mu);
            g_release_parked_lock = true;
        }
        g_link_cv.notify_all();
        CHECK(wait_until([&] { return queued_done.load(); }, 1000));
        CHECK(wait_until([&] { return stop_done.load(); }, 1000));
        first_sender.join();
        queued_sender.join();
        stopper.join();

        CHECK(first_result.load() == 0u);
        CHECK(queued_result.load() == static_cast<UInt32>(ENOBUFS));
        CHECK(g_tx_calls.load() == 1);
        CHECK(g_freed_packets.load() == 3);
        CHECK(__atomic_load_n(&n->fTxCalls, __ATOMIC_ACQUIRE) == 3u);
        CHECK(g_detach_calls.load() == 1);
        CHECK(g_detach_saw_tx_idle.load() == 1);
        CHECK(g_detach_saw_link_down.load() == 1);
        CHECK(iface->detached);

        n->free();
        g_tx_hook = nullptr;
        g_parked_lock = nullptr;
        delete iface;
        delete n->fMedium;
        delete n;
    }

    /* 14: status lookup retains the controller across stop and clears the global safely. */
    {
        TestUsbNet *n = make_net();
        IOEthernetInterface *iface = n->fInterface;
        reset_link_state(n);
        n->fRxStarted = 0;
        n->fRxExited = 1;
        g_detach_calls.store(0);
        publishUsbNetController(n);
        TestUsbNet *held = retainUsbNetForStatus();
        CHECK(held == n && n->refs.load() == 2);
        n->stop(nullptr);
        CHECK(gUsbNetController == nullptr);
        CHECK(retainUsbNetForStatus() == nullptr);
        CHECK(n->refs.load() == 2);
        held->release();
        CHECK(n->refs.load() == 1);
        n->free();
        delete iface;
        delete n->fMedium;
        delete n;
    }

    /* 15: lookup and pointer clear serialize, so a late status caller cannot revive the pointer. */
    {
        TestUsbNet *n = make_net();
        publishUsbNetController(n);
        std::atomic<bool> go{false};
        TestUsbNet *held = nullptr;
        std::thread lookup([&] {
            while (!go.load()) {}
            held = retainUsbNetForStatus();
        });
        std::thread clear([&] {
            while (!go.load()) {}
            clearUsbNetController(n);
        });
        go.store(true);
        lookup.join();
        clear.join();
        CHECK(gUsbNetController == nullptr);
        CHECK(retainUsbNetForStatus() == nullptr);
        if (held) held->release();
        n->free();
        delete n->fInterface;
        delete n->fMedium;
        delete n;
    }

    if (gUsbNetLifecycleLock) {
        IOLockFree(gUsbNetLifecycleLock);
        gUsbNetLifecycleLock = nullptr;
    }
    std::puts("usbnet updateLink/stop barrier: all passed");
    return 0;
}
"""
        harness = (
            harness.replace("@METHODS@", methods)
            .replace("@OUTPUT@", output_fn)
            .replace("@STOP@", stop_fn)
            .replace("@FREE@", free_fn)
            .replace("@LIFECYCLE@", lifecycle)
        )
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            c_file = tmp_dir / "usbnet_behavior.cpp"
            exe = tmp_dir / "usbnet_behavior"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-fsanitize=address,undefined", "-pthread", str(c_file), "-o", str(exe)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")
            self.assertIn("all passed", r_res.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
