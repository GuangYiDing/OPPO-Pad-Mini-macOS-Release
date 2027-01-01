// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C pure Swift unit test for OPDTouchControl "系统更新" UI state machine
// (`OPDUpdateStateCore.swift` + `OPDUpdaterCore.swift`).

import Foundation

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testBannerOrderingAndCanaryPromote() {
    let rb = OPDRollbackRecord(
        failedRelease: "v0.3.3",
        failedGitSha: "deadbeef",
        detectedAt: "2026-12-20T00:00:00Z",
        fails: 2,
        tripped: true,
        reason: "Boot Guard tripped"
    )
    let st = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.3", git: "cafe1234", abi: "v1", boot: "esp", espFound: true),
        bootGuard: OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true),
        currentSlot: "next",
        defaultEntry: "macos-next",
        fallbackEntry: "macos-stable",
        maxFailures: 2,
        canPromoteStable: true,
        lastRollback: rb
    )
    let snap = OPDUpdateUIStateMachine.deriveSnapshot(status: st, checkResult: nil, phase: .idle)
    expect(snap.banners.count == 2, "must display rollback + canary promote banners (got \(snap.banners.count))")
    if case .autoRollbackDetected(let gotRb) = snap.banners[0] {
        expect(gotRb.failedRelease == "v0.3.3", "orange rollback warning must be first banner")
    } else {
        expect(false, "expected rollback banner first")
    }
    if case .canaryReadyToPromote(let rel, _) = snap.banners[1] {
        expect(rel == "v0.3.3", "canary promote banner must follow")
    } else {
        expect(false, "expected canary promote banner second")
    }
    expect(snap.slotBadgeText.contains("已验稳"), "confirmed next slot badge")
}

private func testPrimaryActionsAndBlockers() {
    let stEsp = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let plan = OPDDiffPlan(items: [], totalBytes: 145_000_000, downloadBytes: 38_000_000, reusedBytes: 107_000_000, skippedCount: 3)
    let manifest = OPDOtaManifest(release: "v0.3.3")

    // 1. Clean online update available
    let resOk = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: true,
        manifest: manifest,
        blockers: [],
        diffPlan: plan
    )
    let snapOk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .available)
    expect(snapOk.primaryAction == .installUpdate(release: "v0.3.3", downloadBytes: 38_000_000, isLocal: false),
           "clean check must yield installUpdate action")
    expect(snapOk.diffSummary.contains("已跳过 3 项"), "diff summary must report skipped count")

    // 2. Blocked by ramdisk + missing firmware + efi + root vroot
    let blockers = [
        OPDGateBlocker(code: .ramdiskBoot, title: "RAMDisk", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .missingFirmware, title: "FW", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .efiVersionTooOld, title: "EFI", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .rootVrootMismatch, title: "VRoot", detail: "d", remediation: "r"),
    ]
    let resBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifest,
        blockers: blockers,
        diffPlan: plan
    )
    let snapBlk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resBlocked, phase: .blocked)
    expect(snapBlk.blockerCards.count == 4, "all 4 blocker cards must map cleanly")
    if case .blocked(let why) = snapBlk.primaryAction {
        expect(why == "RAMDisk", "primary action must surface first blocker")
    } else {
        expect(false, "blocked check must produce .blocked action")
    }

    // 3. Staged ready to reboot
    let snapStaged = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .stagedReadyToReboot(release: "v0.3.3"))
    expect(snapStaged.primaryAction == .rebootToTryCanary(release: "v0.3.3"), "staged state must show reboot CTA")
    expect(snapStaged.banners.contains(where: {
        if case .stagedAwaitingReboot(let r) = $0 { return r == "v0.3.3" }
        return false
    }), "staged awaiting reboot banner")

    // 4. Outdated v1.0.0 daemon banner + ossOnly fallback when source_build blocked by builder_not_ready
    let stOldDaemon = OPDUpdaterStatus(
        updaterVersion: "1.0.0",
        daemonReachable: true,
        buildInfo: OPDBuildInfo(release: "v0.5.0", git: "d5e45ff2", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let manifestWithComp = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        companions: [OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.gz", size: 4_200_000, sha256: "aaaa")]
    )
    let resBuilderBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.1",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifestWithComp,
        blockers: [OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r")],
        diffPlan: plan
    )
    let snapFallback = OPDUpdateUIStateMachine.deriveSnapshot(status: stOldDaemon, checkResult: resBuilderBlocked, phase: .blocked)
    expect(snapFallback.daemonNeedsUpgrade, "v1.0.0 reachable daemon must trigger daemonNeedsUpgrade")
    expect(snapFallback.banners.contains(where: {
        if case .daemonNeedsUpgrade(let cur, _, _) = $0 { return cur == "1.0.0" }
        return false
    }), "daemonNeedsUpgrade banner must be present")
    expect(snapFallback.canInstallOssOnly && snapFallback.ossOnlyBytes == 4_200_000, "builder_not_ready with signed companions must enable ossOnly fallback")
    expect(snapFallback.canInitBuilder, "builder_not_ready-only blocker must enable 1-click init-builder CTA")

    // 5. Fresh install: daemon not installed yet (real probe returns daemonReachable=false with current updaterVersion)
    let stFreshInstall = OPDUpdaterStatus(
        updaterVersion: OPDUpdaterConstants.updaterVersion,
        daemonReachable: false,
        buildInfo: OPDBuildInfo(release: "v0.5.3", git: "abcdef12", abi: "v1", boot: "esp", espFound: true, raw: "release=v0.5.3 git=abcdef12 abi=v1 boot=esp"),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let snapFresh = OPDUpdateUIStateMachine.deriveSnapshot(status: stFreshInstall, checkResult: resOk, phase: .available)
    expect(snapFresh.daemonNeedsUpgrade, "fresh install with daemonReachable=false must trigger daemonNeedsUpgrade")
    expect(!snapFresh.canRunPrimaryInstall, "primary install MUST be disabled when daemonReachable=false even if updaterVersion matches current")
    expect(snapFresh.banners.contains(where: {
        if case .daemonNeedsUpgrade(let cur, _, let reachable) = $0 { return cur.isEmpty && !reachable }
        return false
    }), "fresh install must emit daemonNeedsUpgrade banner with reachable=false")

    let stReachable = OPDUpdaterStatus(
        updaterVersion: OPDUpdaterConstants.updaterVersion,
        daemonReachable: true,
        buildInfo: OPDBuildInfo(release: "v0.5.3", git: "abcdef12", abi: "v1", boot: "esp", espFound: true, raw: "release=v0.5.3 git=abcdef12 abi=v1 boot=esp"),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let snapReachable = OPDUpdateUIStateMachine.deriveSnapshot(status: stReachable, checkResult: resOk, phase: .available)
    expect(snapReachable.canRunPrimaryInstall, "reachable up-to-date daemon must allow primary install")

    // 6. Ramdisk + builderNotReady must NOT enable canInitBuilder
    let resRamdiskAndBuilder = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.1",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifestWithComp,
        blockers: [
            OPDGateBlocker(code: .ramdiskBoot, title: "RAMDisk", detail: "d", remediation: "r"),
            OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r"),
        ],
        diffPlan: plan
    )
    let snapRamdiskBlk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resRamdiskAndBuilder, phase: .blocked)
    expect(!snapRamdiskBlk.canInitBuilder, "ramdiskBoot + builderNotReady must keep canInitBuilder=false")
}

private func testLocalDropFilteringAndFormatting() {
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-v0.3.3.opdpkg")), ".opdpkg accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-macos-27.3-boot.img.zst")), ".img.zst accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/boot.img")), ".img accepted")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/readme.txt")), ".txt rejected")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/foo.dmg")), ".dmg rejected")

    expect(OPDUpdateUIStateMachine.formatBytes(512) == "512 B", "bytes format")
    expect(OPDUpdateUIStateMachine.formatBytes(10 * 1024 * 1024) == "10.0 MiB", "MiB format")
}

private func testGitMainChannelUIStates() {
    let stEsp = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.5.3", git: "deadbeef", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let gitManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "git-14d30f5a",
        channel: "prerelease",
        gitSha: "14d30f5a",
        companions: [
            OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "OPDTouchControl.app.tar.zst", size: 0, sha256: String(repeating: "a", count: 64), teamId: OPDUpdaterConstants.expectedTeamID)
        ]
    )
    // Unsized GitHub archive tarball (downloadBytes == 0, 1 download item, 2 skipped)
    let unsizedPlan = OPDDiffPlan(
        items: [
            OPDDiffPlanItem(id: "source_tarball", kind: "source", assetName: "opd2515-git-14d30f5a-src.tar.gz", espRelpath: "", size: 0, sha256: "", action: "download"),
            OPDDiffPlanItem(id: "UniXNU.efi", kind: "component", assetName: "UniXNU.efi", espRelpath: "UniXNU.efi", size: 0, sha256: "aa", action: "skip_installed"),
            OPDDiffPlanItem(id: "DarwinBoot.efi", kind: "component", assetName: "DarwinBoot.efi", espRelpath: "Drivers/DarwinBoot.efi", size: 0, sha256: "bb", action: "skip_installed"),
        ],
        totalBytes: 0,
        downloadBytes: 0,
        reusedBytes: 0,
        skippedCount: 2
    )

    // 1. Online Git main update available -> isLocal MUST be false, diffSummary must not say "0 B"
    let resAvail = OPDCheckResult(
        source: OPDGitMainHelper.sourceKind,
        releaseTag: "14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910",
        signatureVerified: false,
        updateAvailable: true,
        canInstall: true,
        manifest: gitManifest,
        blockers: [],
        diffPlan: unsizedPlan
    )
    let snapAvail = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resAvail, phase: .available)
    expect(snapAvail.primaryAction == .installUpdate(release: "git-14d30f5a", downloadBytes: 0, isLocal: false),
           "github_git_main must set isLocal=false, got \(snapAvail.primaryAction)")
    expect(!snapAvail.diffSummary.contains("0 B") && snapAvail.diffSummary.contains("2"),
           "unsized Git main diffSummary must avoid '0 B' and preserve skipped count, got \(snapAvail.diffSummary)")

    // 2. Online Git main already up-to-date with REAL OPDDiffPlanner output (which still includes source_tarball download):
    //    MUST yield .checkNow AND render an up-to-date diffSummary (NOT "Downloads Git main..." or "0 B"!)
    let gitManifestWithSource = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "git-14d30f5a",
        channel: "prerelease",
        gitSha: "14d30f5a",
        companions: gitManifest.companions,
        sourceBuild: OPDOtaSourceBuild(
            sourceTarballAsset: "opd2515-git-14d30f5a-src.tar.gz",
            sourceTarballSha256: "",
            sourceTarballSize: 0
        )
    )
    let realUpToDatePlan = OPDDiffPlanner.plan(
        manifest: gitManifestWithSource,
        installedEspHashes: [:],
        installedCompanionHashes: [:]
    )
    let resUpToDate = OPDCheckResult(
        source: OPDGitMainHelper.sourceKind,
        releaseTag: "14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910",
        signatureVerified: false,
        updateAvailable: false,
        canInstall: true,
        manifest: gitManifestWithSource,
        blockers: [],
        diffPlan: realUpToDatePlan
    )
    let snapUpToDate = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resUpToDate, phase: .upToDate)
    expect(snapUpToDate.primaryAction == .checkNow, "up-to-date Git main must show .checkNow, got \(snapUpToDate.primaryAction)")
    expect(!snapUpToDate.diffSummary.contains("0 B") && !snapUpToDate.diffSummary.contains("拉取") && !snapUpToDate.diffSummary.contains("Downloads"),
           "up-to-date Git main diffSummary must not contradict upToDate status, got \(snapUpToDate.diffSummary)")

    for item in realUpToDatePlan.items where item.action == "download" {
        expect(OPDUpdateUIStateMachine.displayAction(item, result: resUpToDate) == "not_required",
               "Current release must not label build inputs as outstanding downloads")
        expect(OPDUpdateUIStateMachine.displayAction(item, result: resAvail) == "download",
               "Actual upgrade still needs its build inputs")
    }
    expect(!resUpToDate.canRepairCompanions(on: stEsp), "Unsigned Git main must not offer stable repair")

    var current = resUpToDate
    current.source = "github_releases"
    current.signatureVerified = true
    current.manifest.release = stEsp.buildInfo.release
    current.manifest.gitSha = stEsp.buildInfo.git
    current.manifest.channel = "stable"
    var stable = stEsp
    stable.bootGuard = OPDBootGuardInfo.parse("sdam=1 state=empty slot=none pending=0")
    expect(current.canRepairCompanions(on: stable), "Default Stable boot should allow signed repair")
    var truncated = stable
    truncated.bootGuard = OPDBootGuardInfo.parse("sdam=1")
    expect(!current.canRepairCompanions(on: truncated), "Truncated SDAM response cannot establish a stable boot")
    stable.bootGuard.pending = true
    expect(!current.canRepairCompanions(on: stable), "Pending boot must block repair")
    stable.bootGuard.pending = false

    // 3. Git main blocked only by builder_not_ready -> MUST enable Team-verified ossOnly fallback
    let resBuilderBlocked = OPDCheckResult(
        source: OPDGitMainHelper.sourceKind,
        releaseTag: "14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910",
        signatureVerified: false,
        updateAvailable: true,
        canInstall: false,
        manifest: gitManifest,
        blockers: [OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r")],
        diffPlan: unsizedPlan
    )
    current.blockers = resBuilderBlocked.blockers
    expect(current.canRepairCompanions(on: stable), "Builder-only block should still allow repair")
    let snapBlocked = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resBuilderBlocked, phase: .blocked)
    expect(snapBlocked.canInstallOssOnly, "Git main builder_not_ready with signed companions must enable ossOnly fallback")

    // 4. Unsized --oss-only plan (no source item, all size == 0) must ALSO avoid "0 B"
    let unsizedOssPlan = OPDDiffPlan(
        items: [
            OPDDiffPlanItem(id: "OPDTouchControl", kind: "companion", assetName: "OPDTouchControl.app.tar.zst", espRelpath: "/Applications/OPDTouchControl.app", size: 0, sha256: "aa", action: "download"),
            OPDDiffPlanItem(id: "UniXNU.efi", kind: "component", assetName: "UniXNU.efi", espRelpath: "UniXNU.efi", size: 0, sha256: "bb", action: "skip_installed"),
        ],
        totalBytes: 0,
        downloadBytes: 0,
        reusedBytes: 0,
        skippedCount: 1
    )
    let ossSummary = OPDUpdateUIStateMachine.diffSummaryText(unsizedOssPlan)
    expect(!ossSummary.contains("0 B") && ossSummary.contains("1"), "unsized oss-only summary must avoid '0 B', got \(ossSummary)")
}

private func testOssOnlyWithoutBlockers() {
    let stNext = OPDUpdaterStatus(
        updaterVersion: OPDUpdaterConstants.updaterVersion,
        daemonReachable: true,
        buildInfo: OPDBuildInfo(release: "v0.5.5", git: "9f465b00", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "next",
        defaultEntry: "macos-next",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let companions = [
        OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.zst", size: 1_721_443, sha256: "1111"),
        OPDOtaCompanion(id: "OPDCamera", bundleId: "org.unixnu.OPDCamera", installPath: "/Applications/OPDCamera.app", assetName: "cam.tar.zst", size: 7_270_342, sha256: "2222"),
    ]
    let sourceBuildManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.5",
        companions: companions,
        sourceBuild: OPDOtaSourceBuild(commit: "abcdef1234567890", sourceTarballAsset: "src.tar.gz", sourceTarballSha256: "3333", sourceTarballSize: 50_000_000)
    )
    let companionDiffPlan = OPDDiffPlan(
        items: [
            OPDDiffPlanItem(id: "source-tarball", kind: "source", assetName: "src.tar.gz", espRelpath: "builder/src", size: 50_000_000, sha256: "3333", action: "download"),
            OPDDiffPlanItem(id: "OPDTouchControl", kind: "companion", assetName: "tc.tar.zst", espRelpath: "/Applications/OPDTouchControl.app", size: 1_721_443, sha256: "1111", action: "download"),
            OPDDiffPlanItem(id: "OPDCamera", kind: "companion", assetName: "cam.tar.zst", espRelpath: "/Applications/OPDCamera.app", size: 7_270_342, sha256: "2222", action: "skip_installed"),
        ],
        totalBytes: 58_991_785,
        downloadBytes: 51_721_443,
        reusedBytes: 7_270_342,
        skippedCount: 1
    )

    // 1. Issue #515: unblocked signed release with pending companion download MUST show oss-only option with pending companion bytes only
    let resUnblocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.5",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: true,
        manifest: sourceBuildManifest,
        blockers: [],
        diffPlan: companionDiffPlan
    )
    let snapUnblocked = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUnblocked, phase: .available)
    expect(snapUnblocked.canInstallOssOnly, "unblocked update with pending companion download must enable canInstallOssOnly")
    expect(snapUnblocked.ossOnlyBytes == 1_721_443, "unblocked ossOnlyBytes must sum only pending companions, got \(snapUnblocked.ossOnlyBytes)")

    // 2. All companions already installed (skip_installed) -> must NOT show oss-only button when unblocked
    let allSkippedPlan = OPDDiffPlan(
        items: [
            OPDDiffPlanItem(id: "source-tarball", kind: "source", assetName: "src.tar.gz", espRelpath: "builder/src", size: 50_000_000, sha256: "3333", action: "download"),
            OPDDiffPlanItem(id: "OPDTouchControl", kind: "companion", assetName: "tc.tar.zst", espRelpath: "/Applications/OPDTouchControl.app", size: 1_721_443, sha256: "1111", action: "skip_installed"),
            OPDDiffPlanItem(id: "OPDCamera", kind: "companion", assetName: "cam.tar.zst", espRelpath: "/Applications/OPDCamera.app", size: 7_270_342, sha256: "2222", action: "skip_installed"),
        ],
        totalBytes: 58_991_785,
        downloadBytes: 50_000_000,
        reusedBytes: 8_991_785,
        skippedCount: 2
    )
    var resAllSkipped = resUnblocked
    resAllSkipped.diffPlan = allSkippedPlan
    let snapAllSkipped = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resAllSkipped, phase: .available)
    expect(!snapAllSkipped.canInstallOssOnly && snapAllSkipped.ossOnlyBytes == 0, "no pending companions must keep canInstallOssOnly false")

    // 3. Pure oss_only manifest without blockers -> primary button already updates open-source components, must NOT duplicate oss-only button
    let pureOssManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "oss_only",
        release: "v0.5.5",
        companions: companions
    )
    let resPureOss = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.5",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: true,
        manifest: pureOssManifest,
        blockers: [],
        diffPlan: companionDiffPlan
    )
    let snapPureOss = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resPureOss, phase: .available)
    expect(!snapPureOss.canInstallOssOnly, "pure oss_only manifest without blockers must not duplicate oss-only CTA")

    // 4. Up-to-date, unsigned, local package, or canInstall=false -> must NOT enable canInstallOssOnly
    var resUpToDate = resUnblocked
    resUpToDate.updateAvailable = false
    expect(!OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUpToDate, phase: .upToDate).canInstallOssOnly,
           "up-to-date check must keep canInstallOssOnly false")

    var resUnsigned = resUnblocked
    resUnsigned.signatureVerified = false
    expect(!OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUnsigned, phase: .available).canInstallOssOnly,
           "unsigned github_releases must keep canInstallOssOnly false")

    var resLocal = resUnblocked
    resLocal.source = "local_opdpkg"
    expect(!OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resLocal, phase: .available).canInstallOssOnly,
           "local package must keep canInstallOssOnly false")

    var resCannotInstall = resUnblocked
    resCannotInstall.canInstall = false
    expect(!OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resCannotInstall, phase: .available).canInstallOssOnly,
           "canInstall=false without blockers must keep canInstallOssOnly false")

    // 5. Unblocked Git main update with unsized pending companion -> enables canInstallOssOnly with 0 bytes
    let gitPendingPlan = OPDDiffPlan(
        items: [
            OPDDiffPlanItem(id: "OPDTouchControl", kind: "companion", assetName: "tc.tar.zst", espRelpath: "/Applications/OPDTouchControl.app", size: 0, sha256: "1111", action: "download"),
        ],
        totalBytes: 0,
        downloadBytes: 0,
        reusedBytes: 0,
        skippedCount: 0
    )
    let resGitMain = OPDCheckResult(
        source: OPDGitMainHelper.sourceKind,
        releaseTag: "abcdef1234567890",
        signatureVerified: false,
        updateAvailable: true,
        canInstall: true,
        manifest: sourceBuildManifest,
        blockers: [],
        diffPlan: gitPendingPlan
    )
    let snapGitMain = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resGitMain, phase: .available)
    expect(snapGitMain.canInstallOssOnly && snapGitMain.ossOnlyBytes == 0, "unblocked Git main with pending companion must enable canInstallOssOnly")

    // 6. Helper ossOnlyDownloadBytes matches pending companions vs repairCompanions full manifest sum
    expect(OPDUpdateUIStateMachine.ossOnlyDownloadBytes(for: resUnblocked) == 1_721_443,
           "ossOnlyDownloadBytes must report pending companion bytes")
    expect(OPDUpdateUIStateMachine.ossOnlyDownloadBytes(for: resUnblocked, repairCompanions: true) == 8_991_785,
           "ossOnlyDownloadBytes(repairCompanions: true) must report all manifest companions")
    expect(OPDUpdateUIStateMachine.ossOnlyDownloadBytes(for: resAllSkipped) == 8_991_785,
           "ossOnlyDownloadBytes falls back to manifest companion total when no pending companion item is listed")

    // 7. Disallowed blocker must still keep canInstallOssOnly false even with pending companions
    var resBadBlocker = resUnblocked
    resBadBlocker.canInstall = false
    resBadBlocker.blockers = [OPDGateBlocker(code: .abiEpochMismatch, title: "ABI", detail: "d", remediation: "r")]
    expect(!OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resBadBlocker, phase: .blocked).canInstallOssOnly,
           "disallowed blocker must keep canInstallOssOnly false")

    // 8. Stale updateAvailable=true combined with phase=.upToDate must stay consistent (never emit .installUpdate or canInstallOssOnly)
    let snapStaleUpToDate = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUnblocked, phase: .upToDate)
    expect(snapStaleUpToDate.primaryAction == .checkNow,
           "phase=.upToDate must emit .checkNow even if checkResult still has updateAvailable=true, got \(snapStaleUpToDate.primaryAction)")
    expect(!snapStaleUpToDate.canInstallOssOnly,
           "phase=.upToDate must keep canInstallOssOnly false")

    // 9. Busy phases (.checking / .staging) and .stagedReadyToReboot must not leave unblocked canInstallOssOnly dangling
    let snapChecking = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUnblocked, phase: .checking)
    expect(!snapChecking.canInstallOssOnly, "checking phase must suppress unblocked canInstallOssOnly")
    let snapStaging = OPDUpdateUIStateMachine.deriveSnapshot(
        status: stNext,
        checkResult: resUnblocked,
        phase: .staging(stage: "download", message: "Downloading", fraction: 0.5, bytesDone: 500, bytesTotal: 1000)
    )
    expect(!snapStaging.canInstallOssOnly, "staging phase must suppress unblocked canInstallOssOnly")
    let snapReboot = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resUnblocked, phase: .stagedReadyToReboot(release: "v0.5.5"))
    expect(!snapReboot.canInstallOssOnly, "stagedReadyToReboot must suppress canInstallOssOnly")

    // 10. Blocked fallback with mixed download + skip_installed companions must align snap.ossOnlyBytes with ossOnlyDownloadBytes
    var resAllowedBlockerMixed = resUnblocked
    resAllowedBlockerMixed.canInstall = false
    resAllowedBlockerMixed.blockers = [OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r")]
    let snapBlockedMixed = OPDUpdateUIStateMachine.deriveSnapshot(status: stNext, checkResult: resAllowedBlockerMixed, phase: .blocked)
    expect(snapBlockedMixed.canInstallOssOnly && snapBlockedMixed.ossOnlyBytes == 1_721_443,
           "blocked fallback ossOnlyBytes must align with pending companion bytes (got \(snapBlockedMixed.ossOnlyBytes))")
    expect(snapBlockedMixed.ossOnlyBytes == OPDUpdateUIStateMachine.ossOnlyDownloadBytes(for: resAllowedBlockerMixed),
           "blocked fallback ossOnlyBytes must match ossOnlyDownloadBytes(for:)")
    let snapBlockedReboot = OPDUpdateUIStateMachine.deriveSnapshot(
        status: stNext,
        checkResult: resAllowedBlockerMixed,
        phase: .stagedReadyToReboot(release: "v0.5.5")
    )
    expect(!snapBlockedReboot.canInstallOssOnly, "stagedReadyToReboot must suppress blocked canInstallOssOnly")
}

@main
struct UpdateUIStateSwiftTestMain {
    static func main() {
        testBannerOrderingAndCanaryPromote()
        testPrimaryActionsAndBlockers()
        testLocalDropFilteringAndFormatting()
        testGitMainChannelUIStates()
        testOssOnlyWithoutBlockers()
        print("PASS: update_ui_state_swift_test (5/5 suites: banner priority/canary promote, primary actions/4-gate blocker cards, local drop filter/format, Git main early-adopter UI states, unblocked oss-only companion update 100% GREEN)")
    }
}
