// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Swift unit test for tools/tablet/OPDUpdater/OPDUpdaterCore.swift.
// Covers: Ed25519 signature verification, build_info/boot_guard parsing, breaking-change
// hard gates, component-level SHA-256 diff planner, dual-slot unixnu.toml surgical patcher,
// and two-stage deferred companion commit / Boot Guard rollback state machine.

import CryptoKit
import Foundation

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testEd25519SignatureVerification() {
    let priv = Curve25519.Signing.PrivateKey()
    let pubHex = OPDOtaCrypto.dataToHex(priv.publicKey.rawRepresentation)
    let payload = Data("{\"schema_version\":1,\"release\":\"v0.3.3\"}".utf8)
    let sigRaw = try! priv.signature(for: payload)

    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: pubHex),
           "valid raw 64B Ed25519 signature must pass")

    let sigB64 = Data((sigRaw.base64EncodedString() + "\n").utf8)
    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigB64, publicKeyHex: pubHex),
           "valid base64 Ed25519 signature must pass")

    let sigHex = Data((OPDOtaCrypto.dataToHex(sigRaw) + "\n").utf8)
    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigHex, publicKeyHex: pubHex),
           "valid hex Ed25519 signature must pass")

    var tampered = payload
    tampered[0] ^= 0x01
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: tampered, signatureData: sigRaw, publicKeyHex: pubHex),
           "tampered manifest MUST fail verification")

    let otherPriv = Curve25519.Signing.PrivateKey()
    let otherPubHex = OPDOtaCrypto.dataToHex(otherPriv.publicKey.rawRepresentation)
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: otherPubHex),
           "wrong public key MUST fail verification")

    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: Data([1, 2, 3]), publicKeyHex: pubHex),
           "truncated signature MUST fail verification")
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: "not-hex"),
           "malformed public key MUST fail verification")
}

private func testBuildInfoAndBootGuardParsing() {
    let rawBuild = "release=v0.3.2 git=1552facd sha=1552facd abi=v1 boot=esp vroot=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef vroot_content=01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1 esp_found=1 esp_rw=0 built=Dec_20_2026_07:45:00 model=OPD2515 klog_ring=262144"
    let bi = OPDBuildInfo.parse(rawBuild)
    expect(bi.release == "v0.3.2", "release parse")
    expect(bi.git == "1552facd", "git parse")
    expect(bi.abi == "v1", "abi parse")
    expect(bi.boot == "esp", "boot parse")
    expect(bi.vroot == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "vroot parse")
    expect(bi.vrootContent == OPDUpdaterConstants.pinned26C5035rRootContentSha256, "vroot_content parse")
    expect(bi.espFound && !bi.espRw, "esp flags parse")

    // Older kernel build_info without vroot_content defaults to "none"
    let oldBi = OPDBuildInfo.parse("release=v0.5.1 git=abcd1234 abi=v1 boot=esp vroot=deadbeef esp_found=1 esp_rw=0")
    expect(oldBi.vrootContent == "none", "missing vroot_content must default to none")

    // Older daemon JSON without vrootContent key must still decode cleanly
    let legacyJson = Data("{\"release\":\"v0.5.1\",\"git\":\"abcd1234\",\"abi\":\"v1\",\"boot\":\"esp\",\"vroot\":\"deadbeef\",\"espFound\":true,\"espRw\":false,\"raw\":\"\"}".utf8)
    let decodedLegacy = try! JSONDecoder().decode(OPDBuildInfo.self, from: legacyJson)
    expect(decodedLegacy.vrootContent == "none", "legacy OPDBuildInfo JSON decode must default vrootContent to none")

    let rawBg = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=245 confirmed=1 raw=0x82001847"
    let bg = OPDBootGuardInfo.parse(rawBg)
    expect(bg.sdamOk && bg.state == "valid" && bg.slot == "next", "boot_guard slot parse")
    expect(!bg.pending && !bg.tripped && bg.confirmed && bg.fails == 0, "boot_guard flags parse")
}

private func testBreakingGates() {
    let vrootSha = String(repeating: "a", count: 64)
    let goodBuild = OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "esp", vroot: vrootSha, espFound: true, espRw: false)
    let baseManifest = OPDOtaManifest(
        schemaVersion: 1,
        release: "v0.3.3",
        channel: "stable",
        gitSha: "22222222",
        abiEpoch: 1,
        breakingLevel: "none",
        minUpdaterVersion: "1.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootSha,
        requiredFirmware: [OPDOtaFirmwareRequirement(path: "/private/var/ngpu/firmware/vpu40_1v.mbn", sha256: "deadbeef", label: "Iris 4 VPU")],
        kernelArgs: "cpus=8 smp=1"
    )

    // 1. All checks pass -> 0 blockers
    let ok = OPDBreakingGate.evaluate(
        manifest: baseManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(ok.isEmpty, "clean manifest must produce 0 blockers, got \(ok)")

    // 2. Ramdisk boot + missing ESP
    let ramBuild = OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "ramdisk", vroot: vrootSha, espFound: false, espRw: false)
    let ramBlockers = OPDBreakingGate.evaluate(manifest: baseManifest, buildInfo: ramBuild, efiVersion: "0x3d,0x3e-74ed59f", firmwareVerifier: { _ in (true, true) })
    expect(ramBlockers.contains(where: { $0.code == .ramdiskBoot }), "ramdisk boot must be blocked")
    expect(ramBlockers.contains(where: { $0.code == .espNotFound }), "missing ESP must be blocked")

    // 3. Schema, ABI epoch, min_updater, min_efi, root vroot mismatch, missing firmware
    var bad = baseManifest
    bad.schemaVersion = 99
    bad.abiEpoch = 2
    bad.minUpdaterVersion = "2.5.0"
    bad.minEfiVersion = "0x3f-new-efi"
    bad.requiredRootVrootSha256 = String(repeating: "b", count: 64)
    let allBad = OPDBreakingGate.evaluate(manifest: bad, buildInfo: goodBuild, efiVersion: "0x3d-old", firmwareVerifier: { _ in (false, false) })
    let codes = Set(allBad.map(\.code))
    expect(codes.contains(.schemaUnsupported), "schema gate")
    expect(codes.contains(.abiEpochMismatch), "abi_epoch gate")
    expect(codes.contains(.updaterTooOld), "min_updater gate")
    expect(codes.contains(.efiVersionTooOld), "min_efi gate")
    expect(codes.contains(.rootVrootMismatch), "root_vroot gate")
    expect(codes.contains(.missingFirmware), "required_firmware gate")
}

private func testDifferentialPlanner() {
    let manifest = OPDOtaManifest(
        release: "v0.3.3",
        components: [
            OPDOtaComponent(id: "kernel.macho", espRelpath: "Payloads/kernel-next.macho", stableRelpath: "Payloads/kernel-stable.macho", assetName: "k", size: 40_000_000, sha256: "new_kernel_sha"),
            OPDOtaComponent(id: "kernel.macho.vroot", espRelpath: "Payloads/kernel-next.macho.vroot", stableRelpath: "Payloads/kernel-stable.macho.vroot", assetName: "v", size: 60_000_000, sha256: "same_vroot_sha"),
            OPDOtaComponent(id: "kernel.macho.gpuaddon", espRelpath: "Payloads/kernel-next.macho.gpuaddon", stableRelpath: "Payloads/kernel-stable.macho.gpuaddon", assetName: "g", size: 45_000_000, sha256: "same_gpu_sha"),
            OPDOtaComponent(id: "kernel.macho.trustcache", espRelpath: "Payloads/kernel-next.macho.trustcache", stableRelpath: "Payloads/kernel-stable.macho.trustcache", assetName: "t", size: 1_000_000, sha256: "same_tc_sha"),
        ],
        companions: [
            OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.gz", size: 5_000_000, sha256: "new_tc_app_sha"),
            OPDOtaCompanion(id: "OPDInputMethod", bundleId: "org.unixnu.OPDInputMethod", installPath: "/Library/Input Methods/OPDInputMethod.app", assetName: "im.tar.gz", size: 8_000_000, sha256: "same_im_app_sha"),
        ]
    )
    let installedEsp = [
        "Payloads/kernel-stable.macho": "old_kernel_sha",
        "Payloads/kernel-stable.macho.vroot": "same_vroot_sha",
        "Payloads/kernel-next.macho.gpuaddon": "same_gpu_sha",
        "Payloads/kernel-stable.macho.trustcache": "same_tc_sha",
    ]
    let installedApps = [
        "OPDTouchControl": "old_tc_app_sha",
        "OPDInputMethod": "same_im_app_sha",
    ]
    let plan = OPDDiffPlanner.plan(manifest: manifest, installedEspHashes: installedEsp, installedCompanionHashes: installedApps)
    expect(plan.downloadBytes == 45_000_000, "only changed kernel + changed app should download (got \(plan.downloadBytes))")
    expect(plan.reusedBytes == 114_000_000, "unchanged vroot + gpuaddon + trustcache + unchanged app should be reused (got \(plan.reusedBytes))")
    expect(plan.skippedCount == 4, "4 unchanged items skipped")

    // A tagless checkout (issue #139) may have the same SHA as a release
    // with a newly packaged companion. Never order "unknown" as version text.
    let local = OPDBuildInfo(release: "unknown", git: "64989a4e")
    var target = OPDOtaManifest(otaMode: "oss_only", release: "0.5.2", gitSha: local.git,
                                companions: [manifest.companions[0]])
    let upToDate = ["OPDTouchControl": "new_tc_app_sha"]
    func offered(_ apps: [String: String], build: OPDBuildInfo = local) -> Bool {
        let diff = OPDDiffPlanner.plan(manifest: target, installedEspHashes: [:], installedCompanionHashes: apps)
        return target.hasUpdate(for: build, diff: diff, installedCompanionHashes: apps)
    }
    for tag in ["0.5.2", "v0.5.2"] {
        target.release = tag
        for sha in [local.git, "", "unknown"] {
            target.gitSha = sha
            expect(offered(installedApps), "changed companion hidden for \(tag) git=\(sha)")
            expect(!offered(upToDate), "identical companion offered for \(tag) git=\(sha)")
        }
    }
    target.gitSha = local.git
    expect(offered(upToDate, build: OPDBuildInfo(release: "v0.5.1", git: local.git)), "known newer version")
    for git in [local.git, "0badc0de"] {
        expect(!offered(installedApps, build: OPDBuildInfo(release: "v0.5.3", git: git)), "older release offered over git=\(git)")
    }
    expect(offered(upToDate, build: OPDBuildInfo(release: "v0.5.2", git: "0badc0de")), "same release from another revision")
    target.gitSha = "unknown"   // what build_ota_manifest.py writes without git
    expect(!offered(upToDate, build: OPDBuildInfo(release: "v0.5.2", git: local.git)), "same release with an unknown revision offered")
    target.gitSha = local.git
    for raw in ["", " ", "v", "-"] {
        expect(OPDSemVer.parse(raw) == nil, "version \"\(raw)\" parsed")
    }
    expect(OPDSemVer.compare("", "0.5.2") < 0, "an empty version sorts before a release")
    target.otaMode = "source_build"
    target.sourceBuild = OPDOtaSourceBuild(commit: "64989a4ea8e8cab63a01ccf6b0073077da7ee955",
        sourceTarballAsset: "src.tar.gz", sourceTarballSha256: "src", sourceTarballSize: 42)
    expect(!offered(upToDate), "the planner always downloads source, even for the same commit")
    target.gitSha = ""
    expect(!offered(upToDate), "full source commit matches the local short SHA")
    target.sourceBuild?.commit = "8b534e70b544a03a980ab93ef0a2e378766ced30"
    expect(offered(upToDate), "different source commit with no short SHA")
    target.gitSha = "8b534e70"
    expect(offered(upToDate), "different git SHA")
    target.gitSha = local.git
    target.otaMode = "oss_only"
    target.sourceBuild = nil
    target.components = [manifest.components[0]]
    expect(offered(upToDate), "missing ESP component")
}

private func testDuoBarBootEntry() {
    // Boot Guard records the entry UniXNU launched, even after a manual selection or fallback.
    let next = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next")
    let stable = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", tripped: true)
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: next) == .next, "booted Next")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: stable) == .stable, "fallback booted Stable")
    expect(OPDDuoBarSlot(boot: "ramdisk", guardInfo: next) == nil, "ignore stale slots on RAM boot")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: OPDBootGuardInfo()) == nil, "no guessing a slot")
    let cleared = OPDBootGuardInfo(sdamOk: true, state: "empty", slot: "none")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: cleared, defaultEntry: "macos-stable") == .stable,
           "online promotion selects Stable immediately after clearing Boot Guard")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: next, defaultEntry: "macos-stable") == .next,
           "a manual Next boot still takes precedence over the default")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: stable, defaultEntry: "macos-next") == .stable,
           "a newly staged Next kernel must not override the active Stable entry")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: cleared, defaultEntry: "macos-next") == nil,
           "staging does not prove Next is running")
    expect(OPDDuoBarSlot(boot: "ramdisk", guardInfo: cleared, defaultEntry: "macos-stable") == nil,
           "a default cannot select an entry on RAM boot")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: OPDBootGuardInfo(), defaultEntry: "macos-stable") == nil,
           "missing hardware data cannot authorize a write")

    let original = """
    [boot]
    default = "macos-stable"
    max_failures = 5
    [[entry]]
    id = "macos-stable"
    args = "-v cpus=8"
    [[entry]]
    id = "macos-next"
      args = "debug=0 duo-bar-px=120 other-duo-bar-px=1" # keep
    """.replacingOccurrences(of: "\n", with: "\r\n")
    expect(OPDDuoBarSlot(boot: "esp", guardInfo: .parse("sdam=1"), defaultEntry: "macos-stable") == nil,
           "incomplete guard cannot authorize Stable")
    expect(OPDUnixnuToml.duoBarPixels(in: "duo-bar-px=120 duo-bar-px=0") == nil, "last width wins")
    for value in ["0x78", "0170", "120"] {
        expect(OPDUnixnuToml.duoBarPixels(in: "duo-bar-px=\(value)") == 120, "boot argument radix")
    }
    let escaped = original.replacingOccurrences(of: "debug=0 duo-bar", with: "debug=0\\tduo-bar")
    expect((try? OPDUnixnuToml.duoBar(escaped, slot: .next, liveArgs: "")) == nil, "reject escaped Next before interpreting width")
    expect((try? OPDUnixnuToml.patchForStageNext(escaped, nextArgs: "-v")) == nil, "never drop an escaped Next width")
    let escapedStable = original.replacingOccurrences(of: "-v cpus=8", with: "-v\\tduo-bar-px=96")
    expect((try? OPDUnixnuToml.patchForPromoteStable(escapedStable, stableArgs: "-v")) == nil, "reject ambiguous Stable width")
    let only = original.replacingOccurrences(of: "debug=0 duo-bar-px=120 other-duo-bar-px=1", with: "duo-bar-px=120")
    let singleOff = try! OPDUnixnuToml.duoBar(only, slot: .next, liveArgs: "", enabled: false)
    expect((try? OPDUnixnuToml.entryArgs(in: singleOff.toml, id: "macos-next")) == "duo-bar-px=0", "Next remains promotable")
    let large = original.replacingOccurrences(of: "-v cpus=8", with: String(repeating: "x", count: 1005))
    expect((try? OPDUnixnuToml.duoBar(large, slot: .stable, liveArgs: "", enabled: true)) == nil, "1020 byte budget")
    let rescue = #"""
    [[entry]]
    args = "label=\"rescue\""
    id = "rescue"
    """#
    let extra = original + "\r\n" + rescue.replacingOccurrences(of: "\n", with: "\r\n")
    let suffix = String(extra.dropFirst(original.count))
    expect((try? OPDUnixnuToml.duoBar(extra, slot: .next, liveArgs: "", enabled: false))?.toml.hasSuffix(suffix) == true,
           "rescue args must not block a Next write")
    expect((try? OPDUnixnuToml.patchForStageNext(extra, nextArgs: "-v"))?.hasSuffix(suffix) == true,
           "staging preserves an unrelated escaped argument")
    expect((try? OPDUnixnuToml.patchForPromoteStable(extra, stableArgs: "-v"))?.hasSuffix(suffix) == true,
           "promotion preserves an unrelated escaped argument")
    let literal = extra.replacingOccurrences(of: "id = \"rescue\"", with: "id = 'rescue'")
    let literalSuffix = String(literal.dropFirst(original.count))
    expect((try? OPDUnixnuToml.duoBar(literal, slot: .next, liveArgs: "", enabled: false))?.toml.hasSuffix(literalSuffix) == true,
           "literal rescue ID survives a toggle")
    expect((try? OPDUnixnuToml.patchForStageNext(literal, nextArgs: "-v"))?.hasSuffix(literalSuffix) == true,
           "literal rescue ID survives staging")
    expect((try? OPDUnixnuToml.patchForPromoteStable(literal, stableArgs: "-v"))?.hasSuffix(literalSuffix) == true,
           "literal rescue ID survives promotion")
    let duplicateID = literal.replacingOccurrences(of: "'rescue'", with: "'macos-next'")
    expect((try? OPDUnixnuToml.duoBar(duplicateID, slot: .next, liveArgs: "", enabled: true)) == nil,
           "a literal ID cannot hide a duplicate target")
    let dev = "/dev/disk3s17"
    var leases = 0
    for listing in [nil, "", "invalid", "/dev/disk1 on / (apfs)\n/dev/disk3s17 on /bad",
                    "/dev/disk1 on / (apfs)\n/dev/disk3s17",
                    "/dev/disk1 on / (apfs)\n/dev/disk3s17\ton /Volumes/EFI (msdos)",
                    "/dev/disk1 on / (apfs)\n /dev/disk3s17 on /Volumes/EFI (msdos)",
                    "/dev/disk3s17 on /Volumes/EFI (external) (msdos)"] as [String?] {
        do {
            let mounted = try OPDESPMountLookup.path(for: dev, required: true) {
                guard let listing else { throw OPDESPMountLookup.Failure.invalidListing }
                return listing
            }
            if mounted == nil { leases += 1 }
        } catch {}
    }
    expect(leases == 0, "a failed or ambiguous mount query must not grant an ESP write lease")
    let free = try! OPDESPMountLookup.path(for: dev, required: true) {
        "/dev/disk1 on / (apfs)\n/dev/disk3s170 on /Volumes/Other (msdos)"
    }
    expect(free == nil, "valid mount table with no ESP mount")

    // Mount failure with a write lease armed must retry relock and report relock + mount errors.
    struct MockMountError: Error, LocalizedError {
        let message: String
        var errorDescription: String? { message }
    }
    for (relockFailures, expectedFragment) in [(0, "diskutil mount failed"), (1, "retry succeeded"), (2, "retry errno=5")] {
        var remaining = relockFailures
        var relockCalls = 0
        var bodyRan = false
        var caughtMessage = ""
        do {
            let _: Int = try OPDEspLeaseRelock.runMounted(
                writable: true,
                mount: { throw MockMountError(message: "diskutil mount failed") },
                relock: {
                    relockCalls += 1
                    if remaining > 0 { remaining -= 1; return 5 }
                    return 0
                },
                makeLeaseError: { MockMountError(message: "ESP RW lease failed: \($0)") },
                body: { bodyRan = true; return 1 }
            )
            expect(false, "mount failure must throw")
        } catch {
            caughtMessage = error.localizedDescription
        }
        expect(!bodyRan, "body must not execute when mount fails")
        expect(relockCalls == (relockFailures == 0 ? 1 : 2),
               "mount failure must invoke relock once on success or twice on retry (got \(relockCalls))")
        expect(caughtMessage.contains("diskutil mount failed"), "mount error must remain visible: \(caughtMessage)")
        expect(caughtMessage.contains(expectedFragment), "relock result must be visible: \(caughtMessage)")
        if relockFailures > 0 {
            expect(caughtMessage.contains("relock errno=5"), "initial relock errno must be reported: \(caughtMessage)")
        }
    }
    // Verified write with relock failure still runs onVerifiedWrite before throwing.
    var verifiedWriteRan = false
    var verifiedFailures = 1
    var verifiedRelockCalls = 0
    do {
        try OPDEspLeaseRelock.finish(
            verificationError: nil,
            relock: {
                verifiedRelockCalls += 1
                if verifiedFailures > 0 { verifiedFailures -= 1; return 5 }
                return 0
            },
            onVerifiedWrite: { verifiedWriteRan = true },
            makeLeaseError: { MockMountError(message: $0) }
        )
        expect(false, "relock failure after verified write must throw")
    } catch {
        expect(verifiedWriteRan, "onVerifiedWrite must run before reporting relock failure")
        expect(verifiedRelockCalls == 2, "relock must retry once")
        expect(error.localizedDescription.contains("write verified, relock errno=5, retry succeeded"),
               "verified write relock error must report retry result: \(error.localizedDescription)")
    }
    let change = OPDDuoBarChange(enabled: true, slot: .next, deadline: 30)
    expect(change.permits(.next, now: 5), "fresh Next request")
    expect(!change.permits(.stable, now: 5), "slot changed during authorization")
    expect(!change.permits(.next, now: 30), "expired request cannot write")
    let live = "debug=0 duo-bar-px=120"
    let off = try! OPDUnixnuToml.duoBar(original, slot: .next, liveArgs: live, enabled: false)
    expect(off.toml == original.replacingOccurrences(of: " duo-bar-px=120", with: ""),
           "only remove the Next token, preserving boot keys, Stable, comments and CRLF")
    expect(!off.status.enabled && off.status.needsRestart, "pending full panel")
    let read = try! OPDUnixnuToml.duoBar(off.toml, slot: .next, liveArgs: live)
    expect(read.status == off.status && read.toml == off.toml, "reopening shows the saved setting")
    let on = try! OPDUnixnuToml.duoBar(off.toml, slot: .next, liveArgs: live, enabled: true)
    expect(on.status.enabled && !on.status.needsRestart, "cancel before reboot")
    let again = try! OPDUnixnuToml.duoBar(on.toml, slot: .next, liveArgs: live, enabled: true)
    expect(again.toml == on.toml, "retry does not duplicate the token")
    let other = original.replacingOccurrences(of: "default = \"macos-stable\"", with: "default = \"macos-next\"")
    let enable = try! OPDUnixnuToml.duoBar(other, slot: .stable, liveArgs: "-v", enabled: true)
    expect(enable.toml == other.replacingOccurrences(of: "cpus=8", with: "cpus=8 duo-bar-px=120"),
           "enable Stable without changing default or Next")
    expect(enable.status.needsRestart && !enable.status.active, "pending strip on Stable")
    for invalid in [original + "\r\n" + original, original.replacingOccurrences(of: "cpus=8", with: "data-reset=1"),
                    original.replacingOccurrences(of: "macos-stable", with: "unknown"),
                    original.replacingOccurrences(of: "cpus=8", with: String(repeating: "x", count: 1010))] {
        expect((try? OPDUnixnuToml.duoBar(invalid, slot: .stable, liveArgs: "", enabled: true)) == nil,
               "reject ambiguous, unsafe, missing and oversized entries")
    }
}

private func testDualSlotUnixnuTomlPatcher() {
    testDuoBarBootEntry()
    let orig = """
    version = 1

    [boot]
    timeout = 3
    default = "macos-stable"

    [ui]
    scale = 4

    [[entry]]
    id = "macos-stable"
    title = "Stable"
    type = "xnu"
    path = "Payloads/kernel-stable.macho"
    initrd = "Payloads/scratch-data.img"
    args = "cpus=8 stable-old=1"

    [[entry]]
    id = "macos-next"
    title = "Next"
    type = "xnu"
    path = "Payloads/kernel-next.macho"
    initrd = "Payloads/scratch-data.img"
    args = "cpus=8 next-old=1"
    """

    // RamBlock 9e5962d NativeRamBlock.cpp:269-272 resets Data for 1 and 2.
    // XNU pexpert/gen/bootargs.c also accepts bare keys and other radices.
    for arg in [
        "data-reset=1", "data-reset=2", "data-reset", "data-reset=01",
        "data-reset=0x2", "data-reset=0b1", "data-reset=0 data-reset=1",
        "data-reset=1 data-reset=0", "data\\u002dreset=1", "-v\\tdata-reset=2",
        "bad\"quote", "bad\nline", "bad\rline", "bad\0arg",
    ] {
        let args = "-v\t\(arg) debug=0"
        expect((try? OPDUnixnuToml.patchForStageNext(orig, nextArgs: args)) == nil,
               "stage-next must refuse unsafe boot arguments")
        expect((try? OPDUnixnuToml.patchForPromoteStable(orig, stableArgs: args)) == nil,
               "promotion must refuse unsafe boot arguments")
    }
    let safe = "-v  data-reset=0 my-data-reset=1 data-reset-log=2 other=data-reset=1"
    let allowed = try! OPDUnixnuToml.patchForStageNext(orig, nextArgs: safe)
    expect(OPDUnixnuToml.parse(allowed).entryArgs["macos-next"] == safe, "preserve safe boot arguments")

    let staged = try! OPDUnixnuToml.patchForStageNext(orig, nextArgs: "cpus=8 next-new=2")
    let ps = OPDUnixnuToml.parse(staged)
    expect(ps.defaultEntry == "macos-next", "stage-next sets default=macos-next")
    expect(ps.fallbackEntry == "macos-stable", "stage-next enforces fallback=macos-stable")
    expect(ps.maxFailures == 2, "stage-next enforces max_failures=2")
    expect(ps.bootGuardPlatform == "qcom-sm8845", "stage-next enforces boot_guard_platform=qcom-sm8845")
    expect(ps.entryArgs["macos-stable"] == "cpus=8 stable-old=1", "stage-next MUST NOT touch macos-stable args")
    expect(ps.entryArgs["macos-next"] == "cpus=8 next-new=2", "stage-next updates macos-next args")

    let promoted = try! OPDUnixnuToml.patchForPromoteStable(staged, stableArgs: "cpus=8 next-new=2")
    let pp = OPDUnixnuToml.parse(promoted)
    expect(pp.defaultEntry == "macos-stable", "promote sets default=macos-stable")
    expect(pp.fallbackEntry == "macos-stable" && pp.maxFailures == 2, "promote keeps Boot Guard")
    expect(pp.bootGuardPlatform == "qcom-sm8845", "promote preserves boot_guard_platform=qcom-sm8845")
    expect(pp.entryArgs["macos-stable"] == "cpus=8 next-new=2", "promote updates macos-stable args")

    let rolled = try! OPDUnixnuToml.patchForRollback(staged)
    let pr = OPDUnixnuToml.parse(rolled)
    expect(pr.defaultEntry == "macos-stable", "rollback restores default=macos-stable")
    expect(pr.bootGuardPlatform == "qcom-sm8845", "rollback preserves boot_guard_platform=qcom-sm8845")
    expect(pr.entryArgs["macos-stable"] == "cpus=8 stable-old=1", "rollback preserves stable args")

    // Stable has the full panel, Next has the 120 px strip on the dual-boot device.
    let split = orig.replacingOccurrences(of: "next-old=1", with: "next-old=1 duo-bar-px=120")
    let mixed = split.replacingOccurrences(of: "version = 1\n\n[boot]\ntimeout = 3\n", with: "[boot]\r\n")
    let mixedNext = try! OPDUnixnuToml.patchForStageNext(mixed, nextArgs: "-v build=2")
    let mixedStable = try! OPDUnixnuToml.patchForPromoteStable(mixed, stableArgs: "-v build=2")
    let mixedRollback = try! OPDUnixnuToml.patchForRollback(mixed)
    for (text, boot) in [(mixedNext, "macos-next"), (mixedStable, "macos-stable"), (mixedRollback, "macos-stable")] {
        let config = OPDUnixnuToml.parse(text)
        expect(config.defaultEntry == boot && config.entryPaths == ps.entryPaths && config.entryArgs.count == 2,
               "mixed CRLF and LF must preserve both boot entries when changing the default")
    }
    expect(OPDUnixnuToml.parse(mixedNext).entryArgs == [
        "macos-stable": "cpus=8 stable-old=1", "macos-next": "-v build=2 duo-bar-px=120"
    ], "staging preserves both slot preferences across mixed line endings")
    expect(OPDUnixnuToml.parse(mixedStable).entryArgs["macos-stable"] == "-v build=2",
           "promotion updates the destination entry across mixed line endings")
    let update = try! OPDUnixnuToml.patchForStageNext(split, nextArgs: "-v build=2")
    expect(OPDUnixnuToml.parse(update).entryArgs["macos-next"] == "-v build=2 duo-bar-px=120",
           "staging a new kernel preserves the Next strip")
    let promote = try! OPDUnixnuToml.patchForPromoteStable(split, stableArgs: "-v build=2 duo-bar-px=120")
    expect(OPDUnixnuToml.parse(promote).entryArgs["macos-stable"] == "-v build=2",
           "promotion preserves the full Stable panel even when Next has a strip")
    let full = try! OPDUnixnuToml.patchForStageNext(orig, nextArgs: "-v duo-bar-px=120")
    expect(OPDUnixnuToml.parse(full).entryArgs["macos-next"] == "-v",
           "an incoming kernel cannot re-enable a disabled strip")
    let custom = orig.replacingOccurrences(of: "stable-old=1", with: "duo-bar-px=96")
    let preserved = try! OPDUnixnuToml.patchForPromoteStable(custom, stableArgs: "-v duo-bar-px=120")
    expect(OPDUnixnuToml.parse(preserved).entryArgs["macos-stable"] == "-v duo-bar-px=96",
           "preserve the destination's custom strip width")
    expect((try? OPDUnixnuToml.patchForStageNext(split, nextArgs: String(repeating: "x", count: 1010))) == nil,
           "the merged arguments must fit DarwinBoot")
}

private func testDeferredCommitAndRollbackStateMachine() {
    expect(OPDJobActivation.afterPrint(exitCode: 0, error: "") == .start,
           "A loaded job without a PID must be kicked again")
    expect(OPDJobActivation.afterPrint(exitCode: 113, error: "Could not find service") == .skip,
           "Do not enable an unloaded agent")
    expect(OPDJobActivation.afterPrint(exitCode: 9, error: "") == .failed,
           "A timed-out launchctl probe must keep activation pending")
    var receipts = OPDUpdaterPersistentState()
    receipts.recordInstalled(["OPDTouchControl": "new", "OPDUnlock": "new"])
    do {
        try receipts.activatePending { _ in throw POSIXError(.ETIMEDOUT) }
        expect(false, "A failed activation must be reported")
    } catch {
        expect(receipts.installedCompanionSha256["OPDTouchControl"] == "new", "Keep the swapped disk receipt")
    }
    var retried = Set<String>()
    receipts.activatePending { retried = $0 }
    expect(retried == ["OPDTouchControl", "OPDUnlock"], "Retry must include the IPC endpoints")
    receipts.activatePending { _ in expect(false, "Successful activation must not repeat") }

    let pending = OPDPendingCommitRecord(release: "v0.3.3", gitSha: "abcd1234", stagedAt: "2026-12-20T00:00:00Z", pendingDir: "/tmp/p", companions: [])
    let stagedAt = ISO8601DateFormatter().date(from: pending.stagedAt)!
    expect(pending.stagedDuringBoot(session: "a", bootTime: stagedAt.addingTimeInterval(-30), now: stagedAt),
           "2.3 pending record must survive daemon restart on either slot")
    expect(!pending.stagedDuringBoot(session: "a", bootTime: stagedAt.addingTimeInterval(-30), now: stagedAt.addingTimeInterval(-5)),
           "a future 2.3 timestamp after clock reversal is not evidence of same-boot staging")
    expect(!pending.stagedDuringBoot(session: "b", bootTime: stagedAt.addingTimeInterval(30)),
           "evaluate legacy rollback after a real reboot")
    var modern = pending
    modern.stagedBootSession = "a"
    expect(modern.stagedDuringBoot(session: "a", bootTime: stagedAt.addingTimeInterval(30)),
           "a clock change must not simulate a reboot")
    expect(!modern.stagedDuringBoot(session: "b", bootTime: stagedAt.addingTimeInterval(-30)),
           "a new boot takes precedence over wall time")

    // 1. Rebooted into matching new kernel on next slot -> commitNow
    let matchBuild = OPDBuildInfo(release: "v0.3.3", git: "abcd1234", abi: "v1", boot: "esp", espFound: true)
    let nextConfirmed = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true)
    expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: matchBuild, bootGuard: nextConfirmed) == .commitNow,
           "matching build_info must commit pending companions")
    let manualStable = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable")
    if case .recordRollbackAndKeepOld = OPDCommitDecision.evaluate(
        pending: pending, buildInfo: matchBuild, bootGuard: manualStable
    ) {
        // Same kernel revision, different kit.
    } else {
        expect(false, "a manual Stable boot with the same revision must keep Stable companions")
    }
    var ramdisk = matchBuild
    ramdisk.boot = "ramdisk"
    for stale in [nextConfirmed, manualStable] {
        expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: ramdisk, bootGuard: stale) == .deferUntilTargetBoot,
               "RAMDisk must ignore a stale ESP slot")
    }
    for unknown in [OPDBootGuardInfo(), OPDBootGuardInfo(sdamOk: false, state: "valid", slot: "next")] {
        expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: matchBuild, bootGuard: unknown) == .deferUntilTargetBoot,
               "a matching release without a valid Next boot is insufficient")
    }

    // 2. Boot Guard tripped back to stable -> recordRollbackAndKeepOld
    let oldBuild = OPDBuildInfo(release: "v0.3.2", git: "99998888", abi: "v1", boot: "esp", espFound: true)
    let trippedBg = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", pending: false, fails: 2, tripped: true, confirmed: false)
    if case .recordRollbackAndKeepOld = OPDCommitDecision.evaluate(pending: pending, buildInfo: matchBuild, bootGuard: trippedBg) {
        // A failed canary may have the same version but a different companion kit.
    } else {
        expect(false, "Boot Guard rollback must precede a matching release and git revision")
    }
    if case .recordRollbackAndKeepOld = OPDCommitDecision.evaluate(pending: pending, buildInfo: oldBuild, bootGuard: trippedBg) {
        // expected
    } else {
        expect(false, "tripped Boot Guard must record rollback and keep old companions")
    }

    // 3. Before reboot (still on old kernel with pending=true) -> deferUntilTargetBoot
    let preRebootBg = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: true, fails: 0, tripped: false, confirmed: false)
    expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: matchBuild, bootGuard: preRebootBg) == .commitNow,
           "a matching Next boot installs companions before desktop confirmation")
    expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: oldBuild, bootGuard: preRebootBg) == .deferUntilTargetBoot,
           "before reboot must defer commit")

    expect(OPDCommitDecision.evaluate(pending: nil, buildInfo: matchBuild, bootGuard: nextConfirmed) == .noPending,
           "no pending must return noPending")

    // 4. Pending promotion state machine (fsck launch/verify failure or receipt save failure recovery)
    let promoSnap = OPDCompanionRollbackSnapshot(
        previousRelease: "v0.3.2",
        previousGitSha: "99998888",
        targetRelease: "v0.3.3",
        capturedAt: "2026-12-20T00:05:00Z",
        snapshotDir: "/tmp/rollback-snapshot",
        members: [],
        previousCompanionSha256: ["OPDTouchControl": "old"]
    )
    let verifiedPromo = OPDPendingPromotionRecord(
        targetRelease: "v0.3.3",
        targetGitSha: "abcd1234",
        startedAt: "2026-12-20T00:10:00Z",
        verified: true
    )
    let unverifiedPromo = OPDPendingPromotionRecord(
        targetRelease: "v0.3.3",
        targetGitSha: "abcd1234",
        startedAt: "2026-12-20T00:10:00Z",
        verified: false
    )
    let stableBoot = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", pending: false, fails: 0, tripped: false, confirmed: true)

    // 4a. Rebooted into promoted Stable kernel matching target -> completePromotion (never restore old suite)
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: matchBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo
    ) == .completePromotion,
           "promoted Stable kernel after verified promotion must complete promotion instead of restoring snapshot")
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: matchBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: unverifiedPromo
    ) == .completePromotion,
           "promoted Stable kernel after unverified promotion must still complete promotion when version matches")

    // 4b. Unidentifiable / mismatched Stable kernel when promotion was verified -> defer (block auto-restore)
    let unknownBuild = OPDBuildInfo(release: "", git: "", abi: "v1", boot: "esp", espFound: true)
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: unknownBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo
    ) == .deferUntilTargetBoot,
           "unknown Stable version with pending promotion must block automatic snapshot restoration")
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: oldBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo
    ) == .deferUntilTargetBoot,
           "verified promotion must block automatic restoration even if buildInfo differs")

    // 4c. Unverified promotion + confirmed old Stable kernel -> allow safe snapshot restoration
    if case .restoreSnapshotOnStableRollback = OPDCommitDecision.evaluate(
        pending: nil, buildInfo: oldBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: unverifiedPromo
    ) {
        // expected: Stable was confirmed to still run the distinct previous release
    } else {
        expect(false, "unverified promotion on confirmed previous Stable release should restore old snapshot")
    }

    // 4d. Unverified promotion where previous and target release/git are ambiguous -> block auto-restore
    let ambiguousSnap = OPDCompanionRollbackSnapshot(
        previousRelease: "v0.3.3",
        previousGitSha: "abcd1234",
        targetRelease: "v0.3.3",
        capturedAt: "2026-12-20T00:05:00Z",
        snapshotDir: "/tmp/rollback-snapshot",
        members: [],
        previousCompanionSha256: ["OPDTouchControl": "old"]
    )
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: unknownBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: unverifiedPromo
    ) == .deferUntilTargetBoot,
           "unverified promotion with unknown Stable version must block automatic restoration")
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: oldBuild, bootGuard: stableBoot,
        rollbackSnapshot: ambiguousSnap, pendingPromotion: unverifiedPromo
    ) == .deferUntilTargetBoot,
           "unverified promotion with non-matching previous snapshot must block automatic restoration")

    // 4d2. "unknown" sentinel (default OPDBuildInfo() / OPDBuildInfo.parse("release= git= "))
    //      must be treated as unrecognized in both matchesRunningKernel and confirmsPreviousStable.
    let defaultUnknownBuild = OPDBuildInfo()
    let parsedEmptyBuild = OPDBuildInfo.parse("release= git= boot=esp esp_found=1")
    let parsedUpperUnknownBuild = OPDBuildInfo.parse("release=UNKNOWN git=UNKNOWN boot=esp esp_found=1")
    let unknownTargetPromo = OPDPendingPromotionRecord(
        targetRelease: "unknown",
        targetGitSha: "  UNKNOWN ",
        startedAt: "2026-12-20T00:10:00Z",
        verified: false
    )
    let unknownPrevSnap = OPDCompanionRollbackSnapshot(
        previousRelease: "unknown",
        previousGitSha: "unknown",
        targetRelease: "v0.3.3",
        capturedAt: "2026-12-20T00:05:00Z",
        snapshotDir: "/tmp/rollback-snapshot",
        members: [],
        previousCompanionSha256: ["OPDTouchControl": "old"]
    )
    expect(!unknownTargetPromo.matchesRunningKernel(defaultUnknownBuild),
           "unknown targetRelease must never match default OPDBuildInfo() unknown sentinel")
    expect(!unknownTargetPromo.matchesRunningKernel(parsedEmptyBuild),
           "unknown targetRelease must never match OPDBuildInfo.parse(\"release= git= ...\")")
    expect(!unknownTargetPromo.matchesRunningKernel(parsedUpperUnknownBuild),
           "unknown sentinel comparison must be case-insensitive")
    expect(!unknownTargetPromo.confirmsPreviousStable(defaultUnknownBuild, snapshot: unknownPrevSnap),
           "unknown previousRelease must never confirm previous Stable")
    expect(!unverifiedPromo.confirmsPreviousStable(parsedEmptyBuild, snapshot: unknownPrevSnap),
           "parsed empty release/git must never confirm previous Stable")
    expect(!unknownTargetPromo.confirmsPreviousStable(oldBuild, snapshot: promoSnap),
           "promotion with unknown targetRelease must never confirm previous Stable")
    let parsedMissingGitForTarget = OPDBuildInfo.parse("release=v0.3.3 git= boot=esp esp_found=1")
    expect(!verifiedPromo.matchesRunningKernel(parsedMissingGitForTarget),
           "missing git sentinel must not match a promotion expecting a specific targetGitSha")
    let parsedMissingGitForPrev = OPDBuildInfo.parse("release=v0.3.2 git= boot=esp esp_found=1")
    expect(!unverifiedPromo.confirmsPreviousStable(parsedMissingGitForPrev, snapshot: promoSnap),
           "missing git sentinel must not confirm previous Stable when snapshot has previousGitSha")
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: parsedEmptyBuild, bootGuard: stableBoot,
        rollbackSnapshot: unknownPrevSnap, pendingPromotion: unknownTargetPromo
    ) == .deferUntilTargetBoot,
           "unknown sentinel on both promotion record and running kernel must defer fail-closed")

    // 4e. Still running Next slot after failed promotion -> noPending (keep pendingPromotion for retry/reboot)
    expect(OPDCommitDecision.evaluate(
        pending: nil, buildInfo: matchBuild, bootGuard: nextConfirmed,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo
    ) == .noPending,
           "staying on Next after failed promotion must not prematurely mutate state")

    // 4f. Pending promotion with a subsequent pendingCommit on promoted Stable -> completePromotion first,
    //     even if pendingCommit was staged during the current boot, then settle pendingCommit on follow-up eval.
    let nextPending = OPDPendingCommitRecord(release: "v0.3.4", gitSha: "deadbeef", stagedAt: "2026-12-20T00:20:00Z", pendingDir: "/tmp/p2", companions: [])
    expect(OPDCommitDecision.evaluate(
        pending: nextPending, buildInfo: matchBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo
    ) == .completePromotion,
           "promoted Stable kernel with a subsequent pendingCommit must complete promotion before touching snapshots")
    expect(OPDCommitDecision.evaluate(
        pending: nextPending, buildInfo: matchBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo,
        stagedDuringCurrentBoot: true
    ) == .completePromotion,
           "stagedDuringCurrentBoot on a coexisting pendingCommit must not defer completing pendingPromotion")
    expect(OPDCommitDecision.evaluate(
        pending: nextPending, buildInfo: matchBuild, bootGuard: stableBoot,
        rollbackSnapshot: nil, pendingPromotion: nil,
        stagedDuringCurrentBoot: true
    ) == .deferUntilTargetBoot,
           "after promotion completes, a same-boot pendingCommit must still defer until target boot")
    if case .recordRollbackAndKeepOld = OPDCommitDecision.evaluate(
        pending: nextPending, buildInfo: matchBuild, bootGuard: trippedBg,
        rollbackSnapshot: nil, pendingPromotion: nil,
        stagedDuringCurrentBoot: false
    ) {
        // expected: intact tripped Boot Guard settles coexisting prior-boot pendingCommit in the same pass
    } else {
        expect(false, "after promotion completes, intact tripped Boot Guard must settle coexisting pendingCommit")
    }
    expect(OPDCommitDecision.evaluate(
        pending: nextPending, buildInfo: unknownBuild, bootGuard: stableBoot,
        rollbackSnapshot: promoSnap, pendingPromotion: unverifiedPromo
    ) == .deferUntilTargetBoot,
           "unconfirmed Stable kernel with pendingPromotion + pendingCommit must block snapshot rollback")

    // 4g. Persistent state JSON round-trip with pendingPromotion & backward compatibility without it
    var promoState = OPDUpdaterPersistentState(companionRollbackSnapshot: promoSnap, pendingPromotion: verifiedPromo)
    let encodedState = try! JSONEncoder().encode(promoState)
    let decodedState = try! JSONDecoder().decode(OPDUpdaterPersistentState.self, from: encodedState)
    expect(decodedState.pendingPromotion == verifiedPromo, "pendingPromotion must survive state.json round-trip")
    promoState.pendingPromotion = nil
    let legacyJson = Data("{\"installedCompanionSha256\":{}}".utf8)
    let decodedLegacy = try! JSONDecoder().decode(OPDUpdaterPersistentState.self, from: legacyJson)
    expect(decodedLegacy.pendingPromotion == nil, "legacy state.json without pendingPromotion must decode cleanly")
}

func testCompliantSchemaV2SourceBuildAndOssOnly() {
    let sb = OPDOtaSourceBuild(
        repoUrl: "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git",
        ref: "v0.4.1",
        commit: "e897fb21",
        sourceTarballAsset: "opd2515-v0.4.1-src.tar.gz",
        sourceTarballSha256: "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        sourceTarballSize: 2_500_000,
        unixnuForkUrl: "https://github.com/GuangYiDing/UniXNU.git",
        unixnuCommit: "8a9f5f3d",
        kernelArgs: "rootdev=md0 armcpu-edge=1",
        requiresLocalFirmwarePins: ["board/opd2515/configs/gpu-firmware.pins"]
    )
    let srcManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.4.1",
        gitSha: "e897fb21",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        components: [],
        companions: [],
        sourceBuild: sb
    )
    let goodBuild = OPDBuildInfo(release: "v0.4.0", git: "1111aaaa", abi: "v1", boot: "esp", vroot: "vroot", espFound: true, espRw: false)

    // 1. Uninitialized local builder MUST emit builder_not_ready blocker
    let blocked = OPDBreakingGate.evaluate(
        manifest: srcManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: false, detail: "missing UniXNU", remediation: "run init-builder") }
    )
    expect(blocked.contains(where: { $0.code == .builderNotReady }), "source_build must block when local builder not ready")

    // 2. Ready local builder passes cleanly & diffPlan includes source-tarball
    let okBlockers = OPDBreakingGate.evaluate(
        manifest: srcManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: true, detail: "ready", remediation: "") }
    )
    expect(okBlockers.isEmpty, "ready local builder must have 0 blockers")
    let plan = OPDDiffPlanner.plan(manifest: srcManifest, installedEspHashes: [:], installedCompanionHashes: [:])
    expect(plan.downloadBytes == 2_500_000, "diffPlan must include source tarball download bytes")
    expect(plan.items.contains(where: { $0.id == "source-tarball" && $0.kind == "source" }), "diffPlan must list source-tarball")

    // 3. Companion-only oss_only manifest allowed even on ramdisk boot
    let ossCompOnly = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "oss_only",
        release: "v0.4.1",
        gitSha: "e897fb21",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "",
        components: [],
        companions: [OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "OPDTouchControl-v0.4.1.tar.gz", size: 3_000_000, sha256: "bbbb")]
    )
    let ramBuild = OPDBuildInfo(release: "v0.4.0", git: "1111aaaa", abi: "v1", boot: "ramdisk", vroot: "vroot", espFound: false, espRw: false)
    let ossBlockers = OPDBreakingGate.evaluate(
        manifest: ossCompOnly,
        buildInfo: ramBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(ossBlockers.isEmpty, "companion-only oss_only OTA should not require ESP boot")

    // 4. Explicit ossOnly fallback on a source_build manifest bypasses builder_not_ready & ramdisk_boot and skips source-tarball
    var srcWithComp = srcManifest
    srcWithComp.companions = ossCompOnly.companions
    let ossFallbackBlockers = OPDBreakingGate.evaluate(
        manifest: srcWithComp,
        buildInfo: ramBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: false, detail: "no llvm", remediation: "init") },
        ossOnly: true
    )
    expect(ossFallbackBlockers.isEmpty, "explicit ossOnly fallback must allow companion update even without builder/ESP")
    let ossPlan = OPDDiffPlanner.plan(
        manifest: srcWithComp,
        installedEspHashes: [:],
        installedCompanionHashes: [:],
        ossOnly: true,
        includeComponents: false
    )
    expect(ossPlan.downloadBytes == 3_000_000, "ossOnly diffPlan must only download companions (got \(ossPlan.downloadBytes))")
    expect(!ossPlan.items.contains(where: { $0.kind == "source" }), "ossOnly diffPlan must omit source-tarball")
}

private func makeSignedVrootHeader(
    uuidHex: String,
    imageBytes: UInt64,
    blocks: UInt64,
    imageShaHex: String,
    tableShaHex: String,
    keyFill: UInt8,
    generation: UInt64,
    sigFill: UInt8
) -> Data {
    var d = Data()
    d.reserveCapacity(544)
    d.append(contentsOf: [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x30, 0x31, 0x00]) // "VROOT01\0"
    func appendLE32(_ v: UInt32) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    func appendLE64(_ v: UInt64) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    appendLE32(1)
    appendLE32(160)
    appendLE32(4096)
    appendLE32(0)
    appendLE64(imageBytes)
    appendLE64(blocks)
    d.append(OPDOtaCrypto.hexToData(uuidHex.replacingOccurrences(of: "-", with: ""))!)
    d.append(OPDOtaCrypto.hexToData(imageShaHex)!)
    d.append(OPDOtaCrypto.hexToData(tableShaHex)!)
    d.append(Data(repeating: keyFill, count: 32))
    appendLE64(generation)
    d.append(Data(repeating: sigFill, count: 384))
    expect(d.count == 544, "VROOT01 signed header must be 544 bytes")
    return d
}

private func packVrootBundle(_ policies: [Data]) -> Data {
    var d = Data()
    func appendLE64(_ v: UInt64) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    let headerAndTable = 32 + policies.count * 16
    let total = headerAndTable + policies.reduce(0) { $0 + $1.count }
    d.append(Data("VROOTB01".utf8))
    appendLE64(1)
    appendLE64(UInt64(policies.count))
    appendLE64(UInt64(total))
    var cursor = headerAndTable
    for p in policies {
        appendLE64(UInt64(cursor))
        appendLE64(UInt64(p.count))
        cursor += p.count
    }
    for p in policies { d.append(p) }
    return d
}

private func testVrootContentDigestAndLocalOwnerKeyCompatibility() {
    let windows: [(String, UInt64, UInt64, String, String)] = [
        ("84581E99-85BE-4957-AC53-2947E887B3E4", 14493417472, 3538432,
         "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
         "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0"),
        ("6678E466-2F88-4C56-9408-DC7361BAA0BA", 2917138432, 712192,
         "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
         "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608"),
        ("F2AEA010-C8EB-4AF8-92A9-4B90781CD668", 54525952, 13312,
         "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
         "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62"),
    ]

    // Two installations with DIFFERENT RSA-3072 keys, generations, signatures, and entry orderings
    let bundleMaintainer = packVrootBundle(windows.map {
        makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x11, generation: 1, sigFill: 0xaa)
    })
    let bundleSelfBuilt = packVrootBundle([windows[2], windows[0], windows[1]].map {
        makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x77, generation: 3, sigFill: 0x55)
    })

    let vrootMaintainer = OPDOtaCrypto.sha256Hex(data: bundleMaintainer)
    let vrootSelfBuilt = OPDOtaCrypto.sha256Hex(data: bundleSelfBuilt)
    expect(vrootMaintainer != vrootSelfBuilt, "different owner keys MUST yield different full vroot hashes")

    let contentMaintainer = OPDVrootBundle.contentSha256Hex(bundleData: bundleMaintainer)
    let contentSelfBuilt = OPDVrootBundle.contentSha256Hex(bundleData: bundleSelfBuilt)
    expect(contentMaintainer == OPDUpdaterConstants.pinned26C5035rRootContentSha256,
           "Swift VROOTC01 digest must match C++/Python pinned constant (got \(contentMaintainer ?? "nil"))")
    expect(contentSelfBuilt == contentMaintainer, "different owner keys/orderings MUST yield identical VROOTC01 digest")

    // Flipping 1 bit in image_sha256, table_sha256, or volume_uuid MUST change digest
    for bitOff in [40, 56, 88] {
        var mutated = windows.map {
            makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x77, generation: 1, sigFill: 0x55)
        }
        mutated[0][bitOff] ^= 0x01
        let mDigest = OPDVrootBundle.contentSha256Hex(bundleData: packVrootBundle(mutated))
        expect(mDigest != nil && mDigest != contentMaintainer, "1-bit mutation at offset \(bitOff) must change VROOTC01")
    }

    // 1. Self-built device with DIFFERENT vroot signature hash but MATCHING vroot_content MUST PASS new manifest
    let newManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.2",
        gitSha: "feed1234",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootMaintainer,
        requiredRootContentSha256: contentMaintainer
    )
    let selfBuiltNewKernel = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: contentSelfBuilt!, espFound: true, espRw: false
    )
    let passNew = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(passNew.isEmpty, "local owner-key build with matching vroot_content must PASS gate, got \(passNew)")

    // 2. Older v0.5.1 kernel (vroot_content=none) passes via injected ESP fallback provider
    let selfBuiltOldKernel = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: "none", espFound: true, espRw: false
    )
    let passFallback = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: selfBuiltOldKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        rootContentDigestProvider: { contentSelfBuilt }
    )
    expect(passFallback.isEmpty, "older kernel with verified local .vroot fallback must PASS gate, got \(passFallback)")

    // 3. 1-bit flipped p16 root content MUST be BLOCKED with .rootVrootMismatch
    var mutatedHdr = makeSignedVrootHeader(
        uuidHex: windows[0].0, imageBytes: windows[0].1, blocks: windows[0].2,
        imageShaHex: windows[0].3, tableShaHex: windows[0].4, keyFill: 0x77, generation: 1, sigFill: 0x55
    )
    mutatedHdr[60] ^= 0x01
    let badContent = OPDVrootBundle.contentSha256Hex(bundleData: packVrootBundle([
        mutatedHdr,
        makeSignedVrootHeader(uuidHex: windows[1].0, imageBytes: windows[1].1, blocks: windows[1].2, imageShaHex: windows[1].3, tableShaHex: windows[1].4, keyFill: 0x77, generation: 1, sigFill: 0x55),
        makeSignedVrootHeader(uuidHex: windows[2].0, imageBytes: windows[2].1, blocks: windows[2].2, imageShaHex: windows[2].3, tableShaHex: windows[2].4, keyFill: 0x77, generation: 1, sigFill: 0x55),
    ]))!
    let badContentBuild = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: badContent, espFound: true, espRw: false
    )
    let blockedMutated = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: badContentBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(blockedMutated.contains(where: { $0.code == .rootVrootMismatch }), "1-bit content mutation MUST be blocked")

    // 4. Unknown legacy manifest WITHOUT required_root_content_sha256: still safely blocks mismatched vroot,
    //    but clearly explains owner-key mismatch instead of instructing user to reflash p16!
    let legacyManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        gitSha: "abcd1234",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootMaintainer,
        requiredRootContentSha256: nil
    )
    let legacyBlocked = OPDBreakingGate.evaluate(
        manifest: legacyManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(legacyBlocked.count == 1 && legacyBlocked[0].code == .rootVrootMismatch, "unknown legacy manifest must still block mismatched vroot")
    expect(legacyBlocked[0].remediation.contains("无需重刷 p16"), "legacy owner-key mismatch must not instruct p16 reflash")

    // 5. Known official legacy v0.5.0/v0.5.1 manifest (51a95d31... without required_root_content_sha256)
    //    maps cryptographically to pinned26C5035rRootContentSha256: matching self-signed device PASSES,
    //    while 1-bit mutated content MUST STILL BLOCK!
    let officialLegacyVrootLiteral = "51a95d311f3d4174cb2aed739a45c3eb466b995d8d89a98d4fe26f65f3f1d620"
    expect(OPDUpdaterConstants.pinnedOfficial26C5035rVrootSha256 == officialLegacyVrootLiteral, "pinned official legacy vroot must match published v0.5.0/v0.5.1 manifest")
    let officialLegacyManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        gitSha: "8b534e70",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: officialLegacyVrootLiteral,
        requiredRootContentSha256: nil
    )
    let officialLegacyPass = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(officialLegacyPass.isEmpty, "known official 26C5035r legacy manifest must PASS when VROOTC01 matches, got \(officialLegacyPass)")

    let officialLegacyPassFallback = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: selfBuiltOldKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        rootContentDigestProvider: { contentSelfBuilt }
    )
    expect(officialLegacyPassFallback.isEmpty, "known official legacy manifest must PASS via ESP fallback, got \(officialLegacyPassFallback)")

    let officialLegacyMutated = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: badContentBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(officialLegacyMutated.contains(where: { $0.code == .rootVrootMismatch }), "known official legacy manifest MUST still block mutated p16 content")

    // 6. Older kernel without vroot_content AND unavailable ESP fallback (e.g. non-root GUI check before daemon upgrade):
    //    must fail closed, yet clearly guide user to upgrade/connect opd-updaterd instead of reflashing p16.
    for (label, m) in [("modern", newManifest), ("official-legacy", officialLegacyManifest)] {
        let unreadable = OPDBreakingGate.evaluate(
            manifest: m,
            buildInfo: selfBuiltOldKernel,
            efiVersion: "0x3d,0x3e-74ed59f",
            firmwareVerifier: { _ in (true, true) },
            rootContentDigestProvider: { nil }
        )
        expect(unreadable.count == 1 && unreadable[0].code == .rootVrootMismatch, "\(label): unavailable vroot_content must still fail closed")
        expect(unreadable[0].title.contains("未能读取"), "\(label): unavailable vroot_content must report unreadable digest, got \(unreadable[0].title)")
        expect(unreadable[0].remediation.contains("opd-updaterd") && unreadable[0].remediation.contains("无需重刷 p16"), "\(label): remediation must guide opd-updaterd upgrade instead of p16 reflash")
    }
}

private func testGitHubRateLimitAndDirectReleaseFallback() {
    // 1. Issue #86 exact anonymous HTTP 403 rate-limit response headers + body
    let body403 = Data("{\"message\":\"API rate limit exceeded for 1.2.3.4.\"}".utf8)
    let nowEpoch: TimeInterval = 1_798_000_000
    let resetEpoch: TimeInterval = nowEpoch + 1_800 // +30 min
    let headers403: [String: String] = [
        "X-RateLimit-Limit": "60",
        "X-RateLimit-Remaining": "0",
        "X-RateLimit-Used": "60",
        "X-RateLimit-Reset": String(Int(resetEpoch)),
        "X-RateLimit-Resource": "core",
    ]
    let rl = OPDGitHubReleaseHelper.parseRateLimit(
        statusCode: 403,
        headers: headers403,
        body: body403,
        url: OPDUpdaterConstants.githubReleasesAPI
    )
    expect(rl != nil, "HTTP 403 with x-ratelimit-remaining=0 must be detected as rate limit")
    expect(rl?.limit == 60 && rl?.remaining == 0 && rl?.used == 60, "rate-limit counters parsed accurately")
    expect(rl?.resource == "core", "rate-limit resource parsed accurately")
    let msg = rl!.formattedMessage(nowEpoch: nowEpoch)
    expect(msg.contains("HTTP 403"), "rate-limit message must mention HTTP 403")
    expect(msg.contains("0/60"), "rate-limit message must include remaining/limit quota")
    expect(msg.contains("30 分钟"), "rate-limit message must include reset countdown")
    expect(msg.contains("OPD_GITHUB_TOKEN"), "rate-limit message must mention token option")
    expect(msg.contains("--release"), "rate-limit message must mention --release direct option")
    expect(msg.contains("--local"), "rate-limit message must mention --local offline fallback")

    // 2. HTTP 429 with Retry-After must also be classified as rate limit
    let rl429 = OPDGitHubReleaseHelper.parseRateLimit(
        statusCode: 429,
        headers: ["Retry-After": "120"],
        body: nil,
        url: OPDUpdaterConstants.githubReleasesAPI
    )
    expect(rl429 != nil && rl429?.retryAfterSeconds == 120, "HTTP 429 Retry-After must parse")
    expect(rl429!.formattedMessage(nowEpoch: nowEpoch).contains("120 秒"), "HTTP 429 message must show retry-after seconds")

    // 3. Non-rate-limit HTTP 403 (remaining > 0 and unrelated body) and HTTP 404 must NOT be misclassified
    let normal403 = OPDGitHubReleaseHelper.parseRateLimit(
        statusCode: 403,
        headers: ["x-ratelimit-limit": "60", "x-ratelimit-remaining": "42"],
        body: Data("{\"message\":\"Resource not accessible\"}".utf8),
        url: OPDUpdaterConstants.githubReleasesAPI
    )
    expect(normal403 == nil, "non-rate-limit HTTP 403 must return nil")
    let notFound = OPDGitHubReleaseHelper.parseRateLimit(
        statusCode: 404,
        headers: ["x-ratelimit-remaining": "0"],
        body: nil,
        url: OPDUpdaterConstants.githubReleasesAPI
    )
    expect(notFound == nil, "HTTP 404 must not be classified as rate limit")

    // 4. Optional token header resolution (OPD_GITHUB_TOKEN > GITHUB_TOKEN > anonymous)
    let anonHeaders = OPDGitHubReleaseHelper.apiHeaders(env: [:])
    expect(anonHeaders["Authorization"] == nil, "anonymous env must not emit Authorization header")
    expect(anonHeaders["Accept"] == "application/vnd.github+json", "Accept header present")

    let ghHeaders = OPDGitHubReleaseHelper.apiHeaders(env: ["GITHUB_TOKEN": "  ghp_example_1  "])
    expect(ghHeaders["Authorization"] == "Bearer ghp_example_1", "GITHUB_TOKEN trimmed into Bearer auth")

    let opdHeaders = OPDGitHubReleaseHelper.apiHeaders(env: [
        "GITHUB_TOKEN": "ghp_lower_prio",
        "OPD_GITHUB_TOKEN": "ghp_higher_prio",
    ])
    expect(opdHeaders["Authorization"] == "Bearer ghp_higher_prio", "OPD_GITHUB_TOKEN takes precedence over GITHUB_TOKEN")

    let blankHeaders = OPDGitHubReleaseHelper.apiHeaders(env: ["OPD_GITHUB_TOKEN": "   \n "])
    expect(blankHeaders["Authorization"] == nil, "whitespace-only token must be ignored")

    // 5. Direct release download URLs, tag validation, and /releases/latest redirect parsing
    expect(OPDGitHubReleaseHelper.isValidReleaseTag("v0.5.2"), "v0.5.2 valid tag")
    expect(OPDGitHubReleaseHelper.isValidReleaseTag("v0.5.2-rc1"), "v0.5.2-rc1 valid tag")
    expect(!OPDGitHubReleaseHelper.isValidReleaseTag(""), "empty tag rejected")
    expect(!OPDGitHubReleaseHelper.isValidReleaseTag("../v0.5.2"), "path traversal tag rejected")
    expect(!OPDGitHubReleaseHelper.isValidReleaseTag("v0.5.2/evil"), "slash tag rejected")
    expect(!OPDGitHubReleaseHelper.isValidReleaseTag("v0.5.2?foo=1"), "query tag rejected")

    let directManifest = OPDGitHubReleaseHelper.directDownloadURL(tag: "v0.5.2", assetName: "manifest.json")
    expect(
        directManifest == "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/download/v0.5.2/manifest.json",
        "direct download URL mismatch: \(String(describing: directManifest))"
    )
    expect(OPDGitHubReleaseHelper.directDownloadURL(tag: "v0.5.2", assetName: "../etc/passwd") == nil, "path traversal asset rejected")

    let parsedTag = OPDGitHubReleaseHelper.parseTagFromReleaseWebURL(
        "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2?ref=ota"
    )
    expect(parsedTag == "v0.5.2", "redirect URL must resolve v0.5.2, got \(String(describing: parsedTag))")
    expect(OPDGitHubReleaseHelper.parseTagFromReleaseWebURL("https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases") == nil, "non-tag URL must return nil")

    let manifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.2",
        components: [
            OPDOtaComponent(id: "efi.UniXNU", espRelpath: "UniXNU.efi", stableRelpath: "UniXNU.efi", assetName: "UniXNU.efi", size: 100, sha256: "aa"),
        ],
        companions: [
            OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "OPDTouchControl-kit.tar.zst", size: 200, sha256: "bb"),
        ],
        sourceBuild: OPDOtaSourceBuild(
            sourceTarballAsset: "opd2515-source-v0.5.2.tar.gz",
            sourceTarballSha256: "cc",
            sourceTarballSize: 300
        )
    )
    let directUrls = OPDGitHubReleaseHelper.buildDirectAssetURLs(tag: "v0.5.2", manifest: manifest)
    expect(directUrls["UniXNU.efi"] == "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/download/v0.5.2/UniXNU.efi", "component direct URL")
    expect(directUrls["OPDTouchControl-kit.tar.zst"] == "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/download/v0.5.2/OPDTouchControl-kit.tar.zst", "companion direct URL")
    expect(directUrls["opd2515-source-v0.5.2.tar.gz"] == "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/download/v0.5.2/opd2515-source-v0.5.2.tar.gz", "source tarball direct URL")
}

private func physicalFootprint() -> UInt64 {
    var info = task_vm_info_data_t()
    var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
    let rc = withUnsafeMutablePointer(to: &info) {
        $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
            task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
        }
    }
    return rc == KERN_SUCCESS ? info.phys_footprint : 0
}

/// Hashing a boot image must not leave the image's bytes in the memory of a daemon that runs for weeks.
/// This thread, like the daemon's, has no autorelease pool that is drained while it works.
private func testFileHashReleasesChunks() {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent("ota-hash-\(getpid()).bin")
    defer { try? FileManager.default.removeItem(at: url) }
    let size = 128 << 20
    expect(FileManager.default.createFile(atPath: url.path, contents: nil), "create the hash test file")
    do {
        let fh = try FileHandle(forWritingTo: url)
        try fh.truncate(atOffset: UInt64(size))
        try fh.close()
    } catch { expect(false, "write the hash test file: \(error)") }
    let before = physicalFootprint()
    let digest = try? OPDOtaCrypto.sha256Hex(fileURL: url)
    let after = physicalFootprint()
    expect(digest == OPDOtaCrypto.sha256Hex(data: Data(count: size)), "file and data digests must match")
    expect(before > 0 && after < before + (32 << 20), "hashing 128 MB kept \((after &- before) >> 20) MB")
}

private func testGitMainEarlyAdopterHelpers() {
    // 1. Strict 40-hex commit & 64-hex sha256 validators
    let commitA = "14d30f5a2b3c4d5e6f708192a3b4c5d6e7f80910"
    let commitB = "abcdef0123456789abcdef0123456789abcdef01"
    expect(OPDGitMainHelper.isValidCommitSha(commitA), "40-hex commit must be valid")
    expect(!OPDGitMainHelper.isValidCommitSha("14d30f5a"), "8-hex short sha rejected")
    expect(!OPDGitMainHelper.isValidCommitSha(commitA.uppercased()), "uppercase commit rejected by strict validator")
    expect(!OPDGitMainHelper.isValidCommitSha(String(repeating: "z", count: 40)), "non-hex rejected")

    let shaGood1 = String(repeating: "a", count: 64)
    let shaGood2 = String(repeating: "b", count: 64)
    let shaGood3 = String(repeating: "c", count: 64)
    expect(OPDGitMainHelper.isValidSha256(shaGood1), "64-hex sha256 valid")
    expect(!OPDGitMainHelper.isValidSha256("abcd"), "short sha256 rejected")

    // 2. normalizeGitMainRef: routes main/git-main/40-hex/git-<40-hex> to Git main, explicit release tags to nil
    expect(OPDGitMainHelper.normalizeGitMainRef(nil) == "main", "nil ref -> main")
    expect(OPDGitMainHelper.normalizeGitMainRef("") == "main", "empty ref -> main")
    expect(OPDGitMainHelper.normalizeGitMainRef("  main ") == "main", "main -> main")
    expect(OPDGitMainHelper.normalizeGitMainRef("git-main") == "main", "git-main -> main")
    expect(OPDGitMainHelper.normalizeGitMainRef("refs/heads/main") == "main", "refs/heads/main -> main")
    expect(OPDGitMainHelper.normalizeGitMainRef(commitA.uppercased()) == commitA, "40-hex normalized to lowercase")
    expect(OPDGitMainHelper.normalizeGitMainRef("git-\(commitA)") == commitA, "git-<40-hex> normalized")
    expect(OPDGitMainHelper.normalizeGitMainRef("v0.5.4-rc1") == nil, "explicit semver prerelease tag must return nil to hit GitHub Releases")
    expect(OPDGitMainHelper.normalizeGitMainRef("git-14d30f5a") == nil, "ambiguous short git-<8hex> must return nil")

    // 3. Git Smart HTTP pkt-line parser (independent RFC / Git HTTP protocol wire vector)
    func pktLine(_ body: [UInt8]) -> [UInt8] {
        let len = body.count + 4
        let hdr = String(format: "%04x", len)
        return Array(hdr.utf8) + body
    }
    var wire: [UInt8] = []
    wire += pktLine(Array("# service=git-upload-pack\n".utf8))
    wire += Array("0000".utf8)
    wire += pktLine(Array("\(commitB) HEAD".utf8) + [0] + Array("multi_ack thin-pack symref=HEAD:refs/heads/main\n".utf8))
    wire += pktLine(Array("\(commitA) refs/heads/main\n".utf8))
    wire += pktLine(Array("\(commitB) refs/tags/v0.5.3\n".utf8))
    wire += Array("0000".utf8)
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data(wire)) == commitA, "must extract refs/heads/main from pkt-line wire")
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data(wire), refName: "refs/heads/other") == nil, "missing ref must return nil")

    // First line directly advertises refs/heads/main with NUL capabilities
    var wireMainFirst: [UInt8] = []
    wireMainFirst += pktLine(Array("# service=git-upload-pack\n".utf8))
    wireMainFirst += Array("0000".utf8)
    wireMainFirst += pktLine(Array("\(commitA) refs/heads/main".utf8) + [0] + Array("side-band-64k\n".utf8))
    wireMainFirst += Array("0000".utf8)
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data(wireMainFirst)) == commitA, "must strip NUL capabilities on refs/heads/main line")

    // Malformed / truncated / non-strict-hex pkt-line must fail closed with nil
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data("zzzz".utf8)) == nil, "non-hex length rejected")
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data("+004".utf8)) == nil, "leading '+' length rejected")
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data("00ffshort".utf8)) == nil, "truncated packet rejected")
    expect(OPDGitMainHelper.parseGitUploadPackRef(Data("0002".utf8)) == nil, "len < 4 rejected")

    // 4. parseUnixnuCommit (real 7-hex scripts/setup_build.sh format + 40-hex + invalid) & parseReleaseChecksums
    let setupShort = """
    #!/usr/bin/env bash
    # UNIXNU_COMMIT=0000000
    UNIXNU_COMMIT="cfc16f5"  # real repo 7-hex pin
    """
    expect(OPDGitMainHelper.parseUnixnuCommit(fromSetupBuild: setupShort) == "cfc16f5", "must parse real 7-hex UNIXNU_COMMIT from setup_build.sh")
    let setupScript = """
    #!/usr/bin/env bash
    # UNIXNU_COMMIT=0000000000000000000000000000000000000000
    UNIXNU_COMMIT="\(commitB.uppercased())"  # pinned UniXNU opd2515
    """
    expect(OPDGitMainHelper.parseUnixnuCommit(fromSetupBuild: setupScript) == commitB, "must parse quoted 40-hex UNIXNU_COMMIT ignoring comments")
    expect(OPDGitMainHelper.parseUnixnuCommit(fromSetupBuild: "UNIXNU_COMMIT=abc123\n") == "", "6-hex too-short UNIXNU_COMMIT rejected")
    expect(OPDGitMainHelper.parseUnixnuCommit(fromSetupBuild: "UNIXNU_COMMIT=notasha\n") == "", "invalid UNIXNU_COMMIT returns empty")

    let sumsTxt = """
    # comment
    \(shaGood1)  efi/UniXNU.efi
    \(shaGood2) *./efi/DarwinBoot.efi
    \(shaGood3)  companion/OPDTouchControl.app.tar.zst
    \(shaGood1)  ../escape.bin
    badhash  companion/opd-hw-check.tar.zst
    """
    let parsedSums = OPDGitMainHelper.parseReleaseChecksums(sumsTxt)
    expect(parsedSums["efi/UniXNU.efi"] == shaGood1, "efi/UniXNU.efi checksum parsed")
    expect(parsedSums["efi/DarwinBoot.efi"] == shaGood2, "leading *./ stripped")
    expect(parsedSums["companion/OPDTouchControl.app.tar.zst"] == shaGood3, "companion checksum parsed")
    expect(parsedSums["../escape.bin"] == nil, "path traversal entry rejected")
    expect(parsedSums["companion/opd-hw-check.tar.zst"] == nil, "invalid sha256 entry rejected")

    // 5. buildManifest produces compliant schema v2 source_build manifest with Team NCZGHKR266 companions
    let fullSums: [String: String] = [
        "efi/UniXNU.efi": shaGood1,
        "efi/DarwinBoot.efi": shaGood2,
        "companion/OPDTouchControl.app.tar.zst": shaGood3,
        "companion/OPDPenBridge-kit.tar.zst": shaGood1,
        "companion/OPDCamera-kit.tar.zst": shaGood2,
        "companion/OPDUnlock-kit.tar.zst": shaGood3,
        "companion/opd-hw-check.tar.zst": shaGood1,
    ]
    let built = OPDGitMainHelper.buildManifest(
        commit: commitA,
        publishedAt: "2026-12-27T12:00:00Z",
        commitMessage: "feat: test early adopter\n\nbody line",
        unixnuCommit: commitB,
        checksums: fullSums
    )
    expect(built != nil, "buildManifest must succeed for valid commit")
    let (m, urls) = built!
    expect(m.schemaVersion == 2 && m.otaMode == "source_build", "schema v2 source_build")
    expect(m.release == "git-14d30f5a" && m.channel == "prerelease" && m.gitSha == "14d30f5a", "git-<8hex> release metadata")
    expect(m.requiredRootContentSha256 == OPDUpdaterConstants.pinned26C5035rRootContentSha256, "pins 26C5035r VROOTC01")
    expect(m.minEfiVersion == OPDUpdaterConstants.pinnedMinEfiVersion, "Git main manifest MUST pin SDAM Boot Guard minEfiVersion")
    expect(m.sourceBuild?.commit == commitA && m.sourceBuild?.unixnuCommit == commitB, "sourceBuild commit + unixnuCommit wired")

    // 5b. OPDBreakingGate MUST block Git main manifest on older EFI without SDAM Boot Guard (efiVersion == "")
    let validEspBuild = OPDBuildInfo(
        release: "v0.5.3", git: "deadbeef", abi: "v1", boot: "esp",
        vroot: "any", vrootContent: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        espFound: true, espRw: false
    )
    let efiBlockers = OPDBreakingGate.evaluate(
        manifest: m,
        buildInfo: validEspBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(efiBlockers.contains(where: { $0.code == .efiVersionTooOld }),
           "Git main manifest must block outdated/missing SDAM EFI with .efiVersionTooOld, got \(efiBlockers)")
    let ossOnlyBlockers = OPDBreakingGate.evaluate(
        manifest: m,
        buildInfo: validEspBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) },
        ossOnly: true
    )
    expect(ossOnlyBlockers.isEmpty,
           "ossOnly fallback on ESP boot with older EFI must pass (updates EFI + companions without staging kernel), got \(ossOnlyBlockers)")

    // 5c. buildZstdPath hygiene: never emit empty/trailing-colon or relative `.` entries under root
    let pEmpty = OPDGitMainHelper.buildZstdPath(zstdDir: "/opt/homebrew/bin", existingPath: "")
    expect(pEmpty == "/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin", "empty PATH must fall back cleanly without trailing colon: \(pEmpty)")
    let pRel = OPDGitMainHelper.buildZstdPath(zstdDir: "/opt/homebrew/bin", existingPath: ".:./bin::/usr/bin:/opt/homebrew/bin")
    expect(pRel == "/opt/homebrew/bin:/usr/bin", "relative & duplicate PATH entries must be stripped: \(pRel)")
    expect(m.components.count == 2 && m.components[1].espRelpath == "Drivers/DarwinBoot.efi", "both EFIs wired with Drivers/DarwinBoot.efi")
    expect(m.companions.count == 5 && m.companions.allSatisfy { $0.teamId == OPDUpdaterConstants.expectedTeamID }, "all 5 companions pinned to Team NCZGHKR266")
    expect(urls["opd2515-git-14d30f5a-src.tar.gz"] == "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/archive/\(commitA).tar.gz", "GitHub archive URL")
    expect(urls["OPDTouchControl.app.tar.zst"] == "https://raw.githubusercontent.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/\(commitA)/releases/companion/OPDTouchControl.app.tar.zst", "raw companion URL")

    // 6. hasUpdate across all Stable <-> git-<8hex> transitions (no false downgrade, no empty-prefix bug!)
    let emptyDiff = OPDDiffPlan(items: [], totalBytes: 0, downloadBytes: 0, reusedBytes: 0, skippedCount: 0)
    let matchedCompHashes: [String: String] = Dictionary(uniqueKeysWithValues: m.companions.map { ($0.id, $0.sha256) })

    // 6a. Stable v0.5.3 -> Git main (different commit): MUST offer update (previously SemVer string-compared "g" < "v"!)
    let onStableOld = OPDBuildInfo(release: "v0.5.3", git: "deadbeef", abi: "v1", boot: "esp", espFound: true)
    expect(m.hasUpdate(for: onStableOld, diff: emptyDiff, installedCompanionHashes: matchedCompHashes), "Stable -> newer Git main must report updateAvailable=true")

    // 6a2. Stable v0.5.3 ALREADY AT the exact same commit as main HEAD: MUST report up-to-date (no unnecessary rebuild!)
    let onStableSameSha = OPDBuildInfo(release: "v0.5.3", git: "14d30f5a", abi: "v1", boot: "esp", espFound: true)
    let diffOnSameSha = OPDDiffPlanner.plan(manifest: m, installedEspHashes: [:], installedCompanionHashes: ["OPDTouchControl": shaGood3])
    expect(!m.hasUpdate(for: onStableSameSha, diff: diffOnSameSha, installedCompanionHashes: ["OPDTouchControl": shaGood3]),
           "Stable v0.5.3 already at main HEAD commit must report up-to-date for git-<same>")

    // 6b. Same Git main commit + REAL OPDDiffPlanner with uninstalled optional kits & unprivileged empty ESP hashes:
    //     MUST STILL be up-to-date (no infinite re-offer loop when OPDUnlock/OPDCamera/OPDPenBridge/opd-hw-check are absent!)
    let onSameGit = OPDBuildInfo(release: "git-14d30f5a", git: "14D30F5A", abi: "v1", boot: "esp", espFound: true)
    let onlyTouchInstalled: [String: String] = ["OPDTouchControl": shaGood3]
    let realDiffUnprivileged = OPDDiffPlanner.plan(
        manifest: m,
        installedEspHashes: [:],
        installedCompanionHashes: onlyTouchInstalled
    )
    expect(!m.hasUpdate(for: onSameGit, diff: realDiffUnprivileged, installedCompanionHashes: onlyTouchInstalled),
           "same git-<8hex> (even with uppercase build.git, uninstalled optional kits, and empty ESP hashes) must report up-to-date")

    // 6c. Older Git main commit -> Newer Git main commit: MUST offer update
    let onOlderGit = OPDBuildInfo(release: "git-00001111", git: "00001111", abi: "v1", boot: "esp", espFound: true)
    expect(m.hasUpdate(for: onOlderGit, diff: emptyDiff, installedCompanionHashes: matchedCompHashes), "older git-<8hex> -> newer git-<8hex> must report updateAvailable=true")

    // 6d. Empty or "unknown" build.git MUST NOT match via Swift hasPrefix("") == true
    let onUnknownGit = OPDBuildInfo(release: "v0.5.3", git: "", abi: "v1", boot: "esp", espFound: true)
    expect(m.hasUpdate(for: onUnknownGit, diff: emptyDiff, installedCompanionHashes: matchedCompHashes), "empty build.git must not falsely match manifest.gitSha")
    let onUnknownLiteral = OPDBuildInfo(release: "v0.5.3", git: "unknown", abi: "v1", boot: "esp", espFound: true)
    expect(m.hasUpdate(for: onUnknownLiteral, diff: emptyDiff, installedCompanionHashes: matchedCompHashes), "unknown build.git must not falsely match")

    // 6e. Git main -> Official Stable release (switching back to Stable): MUST offer update when commit differs
    let stableManifest = OPDOtaManifest(schemaVersion: 2, otaMode: "source_build", release: "v0.5.4", channel: "stable", gitSha: "99887766")
    expect(stableManifest.hasUpdate(for: onSameGit, diff: emptyDiff, installedCompanionHashes: [:]), "Git main -> Stable release with different SHA must allow switching back")

    // 6f. Stable v0.5.4 -> older Stable v0.5.3: MUST STILL block SemVer downgrade (#240 regression guard)
    let olderStableManifest = OPDOtaManifest(schemaVersion: 2, otaMode: "source_build", release: "v0.5.3", channel: "stable", gitSha: "11223344")
    let onNewerStable = OPDBuildInfo(release: "v0.5.4", git: "99887766", abi: "v1", boot: "esp", espFound: true)
    expect(!olderStableManifest.hasUpdate(for: onNewerStable, diff: emptyDiff, installedCompanionHashes: [:]), "SemVer downgrade v0.5.4 -> v0.5.3 must still return false")

    // 7. Zero-CLT softwareupdate -l parser picks newest Command Line Tools label
    let suList = """
    Software Update Tool
    Finding available software
    Software Update found the following new or updated software:
    * Label: Command Line Tools for Xcode-27.0
    \tTitle: Command Line Tools for Xcode, Version: 27.0, Size: 750000KiB
    * Label: Command Line Tools for Xcode-27.3
    \tTitle: Command Line Tools for Xcode, Version: 27.3, Size: 780000KiB
    """
    expect(OPDGitMainHelper.parseSoftwareUpdateCLILabel(suList) == "Command Line Tools for Xcode-27.3",
           "must pick latest Command Line Tools label")
    expect(OPDGitMainHelper.parseSoftwareUpdateCLILabel("No new software available.") == nil,
           "empty softwareupdate list must return nil")
}

private func testKitOwnershipNormalization() {
    // launchd rejects /Library/LaunchDaemons plists that are not root:wheel
    // (bootstrap EIO) — a user-owned plist silently kills opd-unlockd and
    // therefore autologin/unlock handoff after every companion update.
    let rootWheel: OPDKitOwner? = OPDKitOwner(uid: 0, gid: 0)
    expect(OPDKitOwnership.ownerFor(targetPath: "/Library/LaunchDaemons/org.unixnu.opd-unlockd.plist") == rootWheel,
           "LaunchDaemons plist must normalize to root:wheel")
    expect(OPDKitOwnership.ownerFor(targetPath: "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle") == rootWheel,
           "system plugin bundle must normalize to root:wheel")
    expect(OPDKitOwnership.ownerFor(targetPath: "/usr/local/bin/opd-unlock-ctl") == rootWheel,
           "system bin must normalize to root:wheel")
    expect(OPDKitOwnership.ownerFor(targetPath: "/usr/lib/opd2515/foo") == rootWheel,
           "the whole /usr system domain must normalize to root:wheel")
    expect(OPDKitOwnership.ownerFor(targetPath: "/Library/LaunchAgents/org.unixnu.example.plist") == rootWheel,
           "LaunchAgents plist must normalize to root:wheel")
    expect(OPDKitOwnership.ownerFor(targetPath: "~/Library/OPDCamera/OPDCamera.systemextension") == nil,
           "user-home destination must inherit owner")
    expect(OPDKitOwnership.ownerFor(targetPath: "/Applications/OPDTouchControl.app") == nil,
           "Applications destination keeps inherited owner")
    expect(OPDKitOwnership.ownerFor(targetPath: "/LibraryFoo/bin/x") == nil,
           "prefix match must be path-exact (/Library/ not /LibraryFoo/)")
}

private func testKitOwnerRecursiveAssignment() {
    // A directory swap installs the WHOLE bundle tree: normalizing only the
    // top-level member would leave Contents/MacOS/<exe> and _CodeSignature on
    // the staging owner inside /Library/. The shared helper must lchown every
    // descendant and surface lchown failures instead of swallowing them.
    let fm = FileManager.default
    let root = fm.temporaryDirectory.appendingPathComponent("opd-kit-owner-\(getpid())")
    defer { try? fm.removeItem(at: root) }
    let inner = root.appendingPathComponent("Contents/MacOS")
    try! fm.createDirectory(at: inner, withIntermediateDirectories: true)
    let exe = inner.appendingPathComponent("OPDUnlockPlugin")
    try! Data("exe".utf8).write(to: exe)
    let owner = try! fm.attributesOfItem(atPath: root.path)
    let uid = (owner[.ownerAccountID] as! NSNumber).uint32Value
    let gid = (owner[.groupOwnerAccountID] as! NSNumber).uint32Value
    try! OPDKitOwnerAssignment.apply(root, uid: uid, gid: gid)
    for path in [root, inner, exe] {
        let attrs = try! fm.attributesOfItem(atPath: path.path)
        expect((attrs[.ownerAccountID] as! NSNumber).uint32Value == uid &&
               (attrs[.groupOwnerAccountID] as! NSNumber).uint32Value == gid,
               "every bundle member must carry the requested owner")
    }
    do {
        try OPDKitOwnerAssignment.apply(root.appendingPathComponent("missing"), uid: uid, gid: gid)
        expect(false, "missing member must throw, not pass silently")
    } catch {
        expect(true, "missing member throws")
    }
}

func testSleepdBundleSymlinkValidation() {
    let fm = FileManager.default
    let tmp = fm.temporaryDirectory.appendingPathComponent("opd-sleepd-val-\(UUID().uuidString)")
    defer { try? fm.removeItem(at: tmp) }

    func makeValidApp(at app: URL) {
        let helpers = app.appendingPathComponent("Contents/Helpers")
        let sleepdRes = app.appendingPathComponent("Contents/Resources/opd-sleepd")
        try! fm.createDirectory(at: helpers, withIntermediateDirectories: true)
        try! fm.createDirectory(at: sleepdRes, withIntermediateDirectories: true)
        let bin = helpers.appendingPathComponent("opd-sleepd")
        let inst = sleepdRes.appendingPathComponent("install.sh")
        try! "#!/bin/sh\n".write(to: bin, atomically: true, encoding: .utf8)
        try! "#!/bin/sh\n".write(to: inst, atomically: true, encoding: .utf8)
        try! fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: bin.path)
        try! fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: inst.path)
    }

    // 1. Valid real bundle passes
    let good = tmp.appendingPathComponent("Good.app")
    makeValidApp(at: good)
    expect(OPDSleepdBundleValidator.validateAppBundle(good) != nil, "valid app bundle passes sleepd validator")

    // 2. Top-level symlink to valid app is rejected (TOCTOU escape)
    let topLink = tmp.appendingPathComponent("Link.app")
    try! fm.createSymbolicLink(at: topLink, withDestinationURL: good)
    expect(OPDSleepdBundleValidator.validateAppBundle(topLink) == nil, "top-level symlink app must be rejected")

    // 3. Intermediate directory symlink (Contents/Resources/opd-sleepd) is rejected
    let midLinkApp = tmp.appendingPathComponent("MidLink.app")
    makeValidApp(at: midLinkApp)
    let realRes = tmp.appendingPathComponent("outside-res")
    try! fm.createDirectory(at: realRes, withIntermediateDirectories: true)
    try! "#!/bin/sh\n".write(to: realRes.appendingPathComponent("install.sh"), atomically: true, encoding: .utf8)
    let midDir = midLinkApp.appendingPathComponent("Contents/Resources/opd-sleepd")
    try! fm.removeItem(at: midDir)
    try! fm.createSymbolicLink(at: midDir, withDestinationURL: realRes)
    expect(OPDSleepdBundleValidator.validateAppBundle(midLinkApp) == nil, "intermediate symlink dir must be rejected")

    // 4. Leaf symlink on install.sh or directory at opd-sleepd is rejected
    let leafLinkApp = tmp.appendingPathComponent("LeafLink.app")
    makeValidApp(at: leafLinkApp)
    let leafInst = leafLinkApp.appendingPathComponent("Contents/Resources/opd-sleepd/install.sh")
    try! fm.removeItem(at: leafInst)
    try! fm.createSymbolicLink(at: leafInst, withDestinationURL: realRes.appendingPathComponent("install.sh"))
    expect(OPDSleepdBundleValidator.validateAppBundle(leafLinkApp) == nil, "leaf symlink install.sh must be rejected")

    let dirBinApp = tmp.appendingPathComponent("DirBin.app")
    makeValidApp(at: dirBinApp)
    let binPath = dirBinApp.appendingPathComponent("Contents/Helpers/opd-sleepd")
    try! fm.removeItem(at: binPath)
    try! fm.createDirectory(at: binPath, withIntermediateDirectories: false)
    expect(OPDSleepdBundleValidator.validateAppBundle(dirBinApp) == nil, "directory at opd-sleepd binary must be rejected")
}

func testUnlockKitFaceWorkerAndDirectoryEnsure() {
    let members = OPDKitManifestRules.members(
        for: "OPDUnlock",
        installPath: "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle",
        bundleId: "org.unixnu.OPDUnlockPlugin"
    )
    let worker = members.first(where: { $0.name == "opd-face-worker" })
    expect(worker != nil, "OPDUnlock kit must include opd-face-worker")
    expect(worker?.target == "/Library/Application Support/org.unixnu.OPDFace/opd-face-worker",
           "opd-face-worker installs into /Library/Application Support/org.unixnu.OPDFace/")
    expect(worker?.codeID == "opd-face-worker", "opd-face-worker enforces Developer ID identifier")
    expect(worker?.mode == 0o755, "opd-face-worker mode must be 0755")
    expect(worker?.optional == true, "opd-face-worker must remain optional for legacy kits")
    expect(worker?.ensureParentDir == true, "opd-face-worker must ensure org.unixnu.OPDFace parent dir")
    expect(OPDKitOwnership.ownerFor(targetPath: worker!.target) == OPDKitOwner(uid: 0, gid: 0),
           "opd-face-worker target must normalize to root:wheel")

    let fm = FileManager.default
    let tmp = fm.temporaryDirectory.appendingPathComponent("opd-dir-ensure-\(UUID().uuidString)")
    try! fm.createDirectory(at: tmp, withIntermediateDirectories: true)
    defer { try? fm.removeItem(at: tmp) }

    // 1. Creates missing leaf dir cleanly & is idempotent on repeat
    let leaf = tmp.appendingPathComponent("org.unixnu.OPDFace")
    try! OPDKitDirectoryEnsure.ensureLeafDirectory(at: leaf, mode: 0o755, applyRootOwner: false)
    var isDir: ObjCBool = false
    expect(fm.fileExists(atPath: leaf.path, isDirectory: &isDir) && isDir.boolValue, "leaf dir created")
    try! OPDKitDirectoryEnsure.ensureLeafDirectory(at: leaf, mode: 0o755, applyRootOwner: false)

    // 2. Rejects symlink at leaf path
    let outside = tmp.appendingPathComponent("outside")
    try! fm.createDirectory(at: outside, withIntermediateDirectories: true)
    let symLeaf = tmp.appendingPathComponent("sym-leaf")
    try! fm.createSymbolicLink(at: symLeaf, withDestinationURL: outside)
    var threwLeaf = false
    do {
        try OPDKitDirectoryEnsure.ensureLeafDirectory(at: symLeaf, mode: 0o755, applyRootOwner: false)
    } catch {
        threwLeaf = true
    }
    expect(threwLeaf, "symlink leaf directory must be rejected")

    // 3. Rejects symlink at parent path (O_NOFOLLOW_ANY)
    let symParent = tmp.appendingPathComponent("sym-parent")
    try! fm.createSymbolicLink(at: symParent, withDestinationURL: outside)
    var threwParent = false
    do {
        try OPDKitDirectoryEnsure.ensureLeafDirectory(at: symParent.appendingPathComponent("child"), mode: 0o755, applyRootOwner: false)
    } catch {
        threwParent = true
    }
    expect(threwParent, "symlink parent directory must be rejected")
}

func testPrebuiltUnlinkedManifestGateAndDiff() {
    let pb = OPDOtaPrebuiltUnlinked(
        manifestAsset: "opd2515-v0.6.0-prebuilt-manifest.json",
        manifestSha256: String(repeating: "a", count: 64),
        manifestSize: 2048,
        kernelObjsAsset: "opd2515-v0.6.0-prebuilt-kernel-objs.tar.zst",
        kernelObjsSha256: String(repeating: "b", count: 64),
        kernelObjsSize: 12_000_000,
        bootAsset: "opd2515-v0.6.0-prebuilt-boot.tar.zst",
        bootSha256: String(repeating: "c", count: 64),
        bootSize: 180_000,
        commit: "1234567890abcdef",
        unixnuCommit: "deabd0d",
        fingerprints: ["board_toml": String(repeating: "d", count: 64)],
        kernelArgs: "serial=3",
        requiresLocalFirmwarePins: ["board/opd2515/configs/gpu-firmware.pins"]
    )
    let sb = OPDOtaSourceBuild(
        commit: "1234567890abcdef",
        sourceTarballAsset: "opd2515-v0.6.0-src.tar.gz",
        sourceTarballSha256: String(repeating: "e", count: 64),
        sourceTarballSize: 5_000_000,
        unixnuCommit: "deabd0d"
    )
    let manifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.0",
        gitSha: "12345678",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        sourceBuild: sb,
        prebuiltUnlinked: pb
    )
    let data = try! JSONEncoder().encode(manifest)
    let decoded = try! JSONDecoder().decode(OPDOtaManifest.self, from: data)
    expect(decoded.otaMode == "prebuilt_unlinked", "prebuilt_unlinked otaMode round-trips")
    expect(decoded.prebuiltUnlinked == pb, "OPDOtaPrebuiltUnlinked round-trips cleanly")

    let build = OPDBuildInfo(
        release: "v0.5.2",
        git: "00000000",
        boot: "esp",
        vrootContent: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        espFound: true,
        espRw: false
    )
    let blocked = OPDBreakingGate.evaluate(
        manifest: decoded,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: false, detail: "missing cache", remediation: "init") }
    )
    expect(blocked.contains(where: { $0.code == .builderNotReady }), "unready prebuilt builder must block")

    let ready = OPDBreakingGate.evaluate(
        manifest: decoded,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true, detail: "ready", remediation: "") }
    )
    expect(ready.isEmpty, "ready prebuilt builder + matching root/efi must pass breaking gates")

    let oldUpdater = OPDBreakingGate.evaluate(
        manifest: decoded,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        updaterVersion: "2.2.2",
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true) }
    )
    expect(oldUpdater.contains(where: { $0.code == .updaterTooOld }), "updater v2.2.2 must be blocked on prebuilt_unlinked requiring 2.3.0")

    let diff = OPDDiffPlanner.plan(manifest: decoded, installedEspHashes: [:], installedCompanionHashes: [:])
    expect(diff.items.contains(where: { $0.kind == "prebuilt" && $0.id == "prebuilt-kernel-objs" }), "diff plan includes prebuilt kernel objs")
    expect(diff.items.contains(where: { $0.kind == "prebuilt" && $0.id == "prebuilt-manifest" }), "diff plan includes prebuilt manifest")
    expect(diff.items.contains(where: { $0.kind == "source" && $0.id == "source-tarball" }), "diff plan includes source metadata tarball")

    let urls = OPDGitHubReleaseHelper.buildDirectAssetURLs(tag: "v0.6.0", manifest: decoded)
    expect(urls[pb.kernelObjsAsset] != nil, "direct URL map includes prebuilt kernel objs asset")
    expect(urls[pb.manifestAsset] != nil, "direct URL map includes prebuilt manifest asset")

    // Manifest with prebuilt_unlinked but missing source_build MUST be blocked (never silent no-op).
    let noSourceManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.0",
        gitSha: "12345678",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        sourceBuild: nil,
        prebuiltUnlinked: pb
    )
    let noSourceBlocked = OPDBreakingGate.evaluate(
        manifest: noSourceManifest,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true) }
    )
    expect(noSourceBlocked.contains(where: { $0.code == .builderNotReady }), "prebuilt_unlinked without source_build must be blocked")

    // Manifest with prebuilt_unlinked and empty kernel_objs_asset MUST be blocked at gate time.
    var emptyPb = pb
    emptyPb.kernelObjsAsset = ""
    let emptyObjsManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.0",
        gitSha: "12345678",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        sourceBuild: sb,
        prebuiltUnlinked: emptyPb
    )
    let emptyObjsBlocked = OPDBreakingGate.evaluate(
        manifest: emptyObjsManifest,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true) }
    )
    expect(emptyObjsBlocked.contains(where: { $0.code == .builderNotReady }), "prebuilt_unlinked with empty kernel_objs_asset must be blocked")

    // Manifest with ota_mode == "prebuilt_unlinked" but nil prebuiltUnlinked MUST be blocked (fail-closed).
    let nilPbManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.0",
        gitSha: "12345678",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        sourceBuild: sb,
        prebuiltUnlinked: nil
    )
    let nilPbBlocked = OPDBreakingGate.evaluate(
        manifest: nilPbManifest,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true) }
    )
    expect(nilPbBlocked.contains(where: { $0.code == .builderNotReady }), "ota_mode=prebuilt_unlinked with nil prebuiltUnlinked must be blocked")

    // Manifest with prebuilt_unlinked and empty source_tarball_asset MUST be blocked at gate time.
    var emptySb = sb
    emptySb.sourceTarballAsset = ""
    let emptySrcManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.0",
        gitSha: "12345678",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        sourceBuild: emptySb,
        prebuiltUnlinked: pb
    )
    let emptySrcBlocked = OPDBreakingGate.evaluate(
        manifest: emptySrcManifest,
        buildInfo: build,
        efiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        firmwareVerifier: { _ in (true, true) },
        prebuiltBuilderVerifier: { _ in OPDLocalBuilderCheck(ready: true) }
    )
    expect(emptySrcBlocked.contains(where: { $0.code == .builderNotReady }), "prebuilt_unlinked with empty source_tarball_asset must be blocked")
}

// MARK: - Suite 17: TrustCache v2 Parser, Companion Trust Bindings & Rollback Snapshot Codable

private func buildSyntheticTrustCacheV2Module(cdhashes: [[UInt8]], version: UInt32 = 2, hashType: UInt8 = 2) -> Data {
    var out = Data()
    var ver = version.littleEndian
    withUnsafeBytes(of: &ver) { out.append(contentsOf: $0) }
    out.append(contentsOf: [UInt8](repeating: 0xAB, count: 16)) // UUID
    var cnt = UInt32(cdhashes.count).littleEndian
    withUnsafeBytes(of: &cnt) { out.append(contentsOf: $0) }
    for h in cdhashes {
        out.append(contentsOf: h)
        out.append(hashType)
        out.append(0)
        out.append(0)
        out.append(0)
    }
    return out
}

private func buildSyntheticTrustCacheBundle(modules: [Data]) -> Data {
    var out = Data()
    var count = UInt32(modules.count).littleEndian
    withUnsafeBytes(of: &count) { out.append(contentsOf: $0) }
    var off = UInt32(4 + 4 * modules.count)
    for m in modules {
        var o = off.littleEndian
        withUnsafeBytes(of: &o) { out.append(contentsOf: $0) }
        off += UInt32(m.count)
    }
    for m in modules {
        out.append(m)
    }
    return out
}

private func testTrustCacheParserAndCompanionTrustBindings() {
    let h1 = [UInt8](repeating: 0x11, count: 20)
    let h2 = [UInt8](repeating: 0x22, count: 20)
    let h3 = [UInt8](repeating: 0x33, count: 20)
    let h1Hex = String(repeating: "11", count: 20)
    let h2Hex = String(repeating: "22", count: 20)
    let h3Hex = String(repeating: "33", count: 20)
    let missingHex = String(repeating: "ff", count: 20)

    // 1. Valid single-module TrustCache v2 bundle
    let mod1 = buildSyntheticTrustCacheV2Module(cdhashes: [h1, h2])
    let bundle1 = buildSyntheticTrustCacheBundle(modules: [mod1])
    let parsed1 = try! OPDTrustCacheParser.extractCDHashes(from: bundle1)
    expect(parsed1 == Set([h1Hex, h2Hex]), "single-module trustcache must extract both CDHashes")

    // 2. Valid multi-module TrustCache v2 bundle
    let mod2 = buildSyntheticTrustCacheV2Module(cdhashes: [h3])
    let bundle = buildSyntheticTrustCacheBundle(modules: [mod1, mod2])
    let parsedBundle = try! OPDTrustCacheParser.extractCDHashes(from: bundle)
    expect(parsedBundle == Set([h1Hex, h2Hex, h3Hex]), "multi-module trustcache must extract all 3 CDHashes")

    // 3. Fail-closed checks: empty, truncated, bad version, bad hashType, unsorted, duplicate
    var threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: Data()) } catch { threw = true }
    expect(threw, "empty trustcache must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: bundle1.prefix(16)) } catch { threw = true }
    expect(threw, "truncated header trustcache must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: bundle1.dropLast(4)) } catch { threw = true }
    expect(threw, "truncated entries trustcache must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: buildSyntheticTrustCacheBundle(modules: [buildSyntheticTrustCacheV2Module(cdhashes: [h1], version: 1)])) } catch { threw = true }
    expect(threw, "unsupported trustcache version=1 must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: buildSyntheticTrustCacheBundle(modules: [buildSyntheticTrustCacheV2Module(cdhashes: [h1], hashType: 0)])) } catch { threw = true }
    expect(threw, "invalid hash_type=0 must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: buildSyntheticTrustCacheBundle(modules: [buildSyntheticTrustCacheV2Module(cdhashes: [h2, h1])])) } catch { threw = true }
    expect(threw, "unsorted CDHashes must throw")

    threw = false
    do { _ = try OPDTrustCacheParser.extractCDHashes(from: buildSyntheticTrustCacheBundle(modules: [buildSyntheticTrustCacheV2Module(cdhashes: [h1, h1])])) } catch { threw = true }
    expect(threw, "duplicate CDHashes must throw")

    // 4. OPDTrustBindingValidator
    let okErrs = OPDTrustBindingValidator.verifyBindings(
        ["OPDCamera": h3Hex.uppercased()],
        activeCompanionIds: ["OPDTouchControl", "OPDCamera"],
        trustCacheData: bundle
    )
    expect(okErrs.isEmpty, "matching active OPDCamera CDHash must validate cleanly")

    let missErrs = OPDTrustBindingValidator.verifyBindings(
        ["OPDCamera": missingHex],
        activeCompanionIds: ["OPDCamera"],
        trustCacheData: bundle
    )
    expect(!missErrs.isEmpty && missErrs[0].contains("OPDCamera"), "missing CDHash for active OPDCamera must fail closed")

    let skipErrs = OPDTrustBindingValidator.verifyBindings(
        ["OPDCamera": missingHex],
        activeCompanionIds: ["OPDTouchControl"],
        trustCacheData: bundle
    )
    expect(skipErrs.isEmpty, "inactive optional OPDCamera must be skipped")

    let badHexErrs = OPDTrustBindingValidator.verifyBindings(
        ["OPDCamera": "not-a-cdhash"],
        activeCompanionIds: ["OPDCamera"],
        trustCacheData: bundle
    )
    expect(!badHexErrs.isEmpty, "malformed CDHash must fail closed")

    // 5. Codable round-trip & legacy compatibility for manifest + pendingCommit + rollbackSnapshot
    let manifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "prebuilt_unlinked",
        release: "v0.6.1",
        gitSha: "deadbeef",
        minUpdaterVersion: "2.3.0",
        minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
        requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
        companionTrustBindings: ["OPDCamera": h3Hex]
    )
    let encodedM = try! JSONEncoder().encode(manifest)
    let decodedM = try! JSONDecoder().decode(OPDOtaManifest.self, from: encodedM)
    expect(decodedM.companionTrustBindings["OPDCamera"] == h3Hex, "manifest companion_trust_bindings must round-trip")

    var legacyObj = try! JSONSerialization.jsonObject(with: encodedM) as! [String: Any]
    legacyObj.removeValue(forKey: "companion_trust_bindings")
    let legacyData = try! JSONSerialization.data(withJSONObject: legacyObj)
    let decodedLegacy = try! JSONDecoder().decode(OPDOtaManifest.self, from: legacyData)
    expect(decodedLegacy.companionTrustBindings.isEmpty, "legacy manifest without companion_trust_bindings must decode empty")

    let pending = OPDPendingCommitRecord(
        release: "v0.6.1",
        gitSha: "deadbeef",
        stagedAt: "2026-12-31T00:00:00Z",
        pendingDir: "/tmp/pending",
        companions: [],
        companionTrustBindings: ["OPDCamera": h3Hex]
    )
    let pendingRT = try! JSONDecoder().decode(OPDPendingCommitRecord.self, from: try! JSONEncoder().encode(pending))
    expect(pendingRT.companionTrustBindings["OPDCamera"] == h3Hex, "pendingCommit companion_trust_bindings must round-trip")

    let snap = OPDCompanionRollbackSnapshot(
        previousRelease: "v0.6.0",
        previousGitSha: "aaaa1111",
        targetRelease: "v0.6.1",
        capturedAt: "2026-12-31T00:00:00Z",
        snapshotDir: "/tmp/support/companion-rollback",
        members: [
            OPDCompanionRollbackMember(companionId: "OPDCamera", snapshotRelpath: "00_OPDCamera_OPDCamera.app", targetPath: "/Applications/OPDCamera.app")
        ],
        previousCompanionSha256: ["OPDCamera": String(repeating: "a", count: 64)]
    )
    var st = OPDUpdaterPersistentState()
    st.companionRollbackSnapshot = snap
    let stRT = try! JSONDecoder().decode(OPDUpdaterPersistentState.self, from: try! JSONEncoder().encode(st))
    expect(stRT.companionRollbackSnapshot?.previousRelease == "v0.6.0", "state rollback snapshot previousRelease must round-trip")
    expect(stRT.companionRollbackSnapshot?.members.count == 1, "state rollback snapshot members must round-trip")

    // 6. Single-canary auto-rollback & UEFI stable fallback when pendingCommit == nil && rollbackSnapshot != nil
    let espStableBuild = OPDBuildInfo(release: "v0.6.0", git: "aaaa1111", boot: "esp", espFound: true)
    let ramBuild = OPDBuildInfo(release: "v0.6.0", git: "aaaa1111", boot: "ramdisk", espFound: true)
    let bgTripped = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", pending: false, fails: 2, tripped: true)
    let bgStable = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", pending: false, fails: 0, tripped: false)
    let bgNext = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true)

    let dTrip = OPDCommitDecision.evaluate(pending: nil, buildInfo: espStableBuild, bootGuard: bgTripped, rollbackSnapshot: snap)
    if case .restoreSnapshotOnStableRollback(let r) = dTrip {
        expect(r.contains("v0.6.1"), "tripped rollback reason must name targetRelease")
    } else {
        expect(false, "single-canary Boot Guard trip with pending==nil MUST restore rollback snapshot, got \(dTrip)")
    }

    let dManualStable = OPDCommitDecision.evaluate(pending: nil, buildInfo: espStableBuild, bootGuard: bgStable, rollbackSnapshot: snap)
    if case .restoreSnapshotOnStableRollback = dManualStable {
        // expected
    } else {
        expect(false, "UEFI boot back to macos-stable with pending==nil MUST restore rollback snapshot, got \(dManualStable)")
    }

    let dStillNext = OPDCommitDecision.evaluate(pending: nil, buildInfo: espStableBuild, bootGuard: bgNext, rollbackSnapshot: snap)
    expect(dStillNext == .noPending, "remaining on macos-next must NOT restore rollback snapshot")

    let dRamdisk = OPDCommitDecision.evaluate(pending: nil, buildInfo: ramBuild, bootGuard: bgTripped, rollbackSnapshot: snap)
    expect(dRamdisk == .noPending, "ramdisk boot must NOT restore ESP rollback snapshot")
}

private func testFsckMsdosEvaluator() {
    // 1. Clean exit code 0
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 0, stdout: "** /dev/rdisk7\n", stderr: "") == .clean,
           "exitCode 0 must be clean")

    // 2. Exact real macOS 27.3 / Issue #463 benign legacy volume-label LFN warning (exit 206 & exit 8)
    let benignOutput = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: benignOutput, stderr: "") == .benignVolumeLabelLFNWarning,
           "Issue #463 exact macOS 27 fsck_msdos -n rc=206 volume-label LFN warning must be tolerated")
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 8, stdout: benignOutput, stderr: "") == .benignVolumeLabelLFNWarning,
           "BSD FSCK_EXIT_CHECK_FAILED=8 volume-label LFN warning must be tolerated")

    // Single-line `Remove? no` format and summary without `Warning:` prefix
    let singleLinePrompt = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove? no
    ** Phase 3 - Checking for Orphan Clusters
    0 files, 36280 KiB free (72561 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: singleLinePrompt, stderr: "") == .benignVolumeLabelLFNWarning,
           "single-line Remove? no volume-label LFN warning must be tolerated")

    // Preamble with `Warning: (NO WRITE)` when device is opened read-only
    let noWritePreamble = """
    ** /dev/rdisk7
    Warning: (NO WRITE)
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: noWritePreamble, stderr: "") == .benignVolumeLabelLFNWarning,
           "preamble Warning: (NO WRITE) with benign volume-label LFN warning must be tolerated")

    // 3. Fail-closed negative vectors (MUST all return .failed)
    // 3a. Unexpected exit code (e.g. signal/crash/I/O error) even with benign stdout
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 1, stdout: benignOutput, stderr: "") == .failed,
           "unexpected exit code 1 must fail closed")
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 139, stdout: benignOutput, stderr: "") == .failed,
           "crash exit code 139 must fail closed")

    // 3b. Non-empty stderr
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: benignOutput, stderr: "Can't open /dev/rdisk7: Permission denied\n") == .failed,
           "non-empty stderr must fail closed")

    // 3c. Bad clusters reported in Phase 3 summary
    let badClusters = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters), 4 KiB bad (1 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: badClusters, stderr: "") == .failed,
           "bad clusters in Phase 3 summary must fail closed")

    // 3d. Invalid LFN for a real file/directory (NOT volume label!)
    let realFileLfn = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for /EFI/UniXNU/Payloads/kernel-next.macho
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: realFileLfn, stderr: "") == .failed,
           "LFN error on a real file must fail closed")

    // 3e. Phase 1 FAT mismatch alongside benign volume-label warning
    let fatMismatch = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    FATs don't match
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: fatMismatch, stderr: "") == .failed,
           "Phase 1 FAT mismatch must fail closed")

    // 3f. Phase 3 orphan cluster alongside benign volume-label warning
    let orphanCluster = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Lost cluster chain at cluster 42
    1 Cluster(s) lost
    Clear?
    : no
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: orphanCluster, stderr: "") == .failed,
           "Phase 3 orphan cluster must fail closed")

    // 3g. Truncated output (Phase 3 missing)
    let truncated = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Warning: Invalid long filename entry for volume label
    Remove?
    : no
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: truncated, stderr: "") == .failed,
           "truncated fsck output missing Phase 3 must fail closed")

    // 3h. Dangling Remove? without preceding volume-label warning
    let danglingRemove = """
    ** /dev/rdisk7
    ** Phase 1 - Preparing FAT
    ** Phase 2 - Checking Directories
    Remove?
    : no
    ** Phase 3 - Checking for Orphan Clusters
    Warning: 12 files, 480000 KiB free (120000 clusters)
    """
    expect(OPDFsckMsdosEvaluator.evaluate(exitCode: 206, stdout: danglingRemove, stderr: "") == .failed,
           "dangling Remove? without volume-label warning must fail closed")
}

@main
struct OtaUpdaterSwiftTestMain {
    static func main() {
        testEd25519SignatureVerification()
        testBuildInfoAndBootGuardParsing()
        testBreakingGates()
        testDifferentialPlanner()
        testDualSlotUnixnuTomlPatcher()
        testDeferredCommitAndRollbackStateMachine()
        testCompliantSchemaV2SourceBuildAndOssOnly()
        testVrootContentDigestAndLocalOwnerKeyCompatibility()
        testGitHubRateLimitAndDirectReleaseFallback()
        testFileHashReleasesChunks()
        testGitMainEarlyAdopterHelpers()
        testKitOwnershipNormalization()
        testKitOwnerRecursiveAssignment()
        testSleepdBundleSymlinkValidation()
        testUnlockKitFaceWorkerAndDirectoryEnsure()
        testPrebuiltUnlinkedManifestGateAndDiff()
        testTrustCacheParserAndCompanionTrustBindings()
        testFsckMsdosEvaluator()
        print("PASS: ota_updater_swift_test (18/18 suites: Ed25519 sig, build_info/boot_guard parse, breaking gates, SHA-256 diff planner, dual-slot toml, deferred commit/rollback, schema v2 compliant source_build & oss_only, VROOTC01 local-key compatibility, GitHub 403 rate-limit & direct release fallback, file hash memory, Git main early-adopter channel, kit ownership normalization, recursive kit-owner assignment, sleepd symlink/TOCTOU validation, OPDUnlock face-worker & leaf dir ensure, prebuilt_unlinked manifest/gate/diff, trustcache v2 parser & companion trust bindings, fsck_msdos fail-closed LFN evaluator 100% GREEN)")
    }
}
