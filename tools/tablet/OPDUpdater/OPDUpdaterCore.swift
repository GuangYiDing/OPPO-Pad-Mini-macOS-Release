// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-UI OTA Core Engine for OPPO Pad Mini (OPD2515) native macOS.
// Shared directly between:
//   - opd-updater / opd-updaterd CLI & root daemon
//   - OPDTouchControl.app ("系统更新" Liquid Glass UI)
//   - Gate C Mac host unit tests (tests/ota_updater_swift_test.swift)

import CryptoKit
import Foundation

public enum OPDUpdaterConstants {
    public static let githubRepo = "GuangYiDing/OPPO-Pad-Mini-macOS-Release"
    public static let githubReleasesAPI = "https://api.github.com/repos/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases"
    public static let githubCommitsAPI = "https://api.github.com/repos/GuangYiDing/OPPO-Pad-Mini-macOS-Release/commits"
    public static let updaterVersion = "2.4.0"
    public static let supportedSchemaVersion = 2
    public static let currentAbiEpoch = 1
    public static let expectedTeamID = "NCZGHKR266"
    public static let trustedClientBundleID = "org.unixnu.OPDTouchControl"
    public static let socketPath = "/var/run/org.unixnu.opdupdater.sock"
    public static let supportDir = "/Library/Application Support/OPDUpdater"
    public static let pendingDirName = "pending"
    public static let rollbackSnapshotDirName = "rollback-snapshot"
    public static let stateFileName = "state.json"
    public static let efiVersionFileName = "efi_version.txt"
    public static let defaultLeaseSeconds: Int32 = 120
    public static let maxLeaseSeconds: Int32 = 180
    // Offline-generated Ed25519 public key (private key stored offline in gitignored capture/.ota_keys/)
    public static let defaultPublicKeyHex = "04b9d0d688a26abfcf2045794579697050623766800efe10643abd02779ecf1c"
    // Canonical VROOTC01 content digest for pinned macOS 27.3 (26C5035r) OS/SystemOS/App root windows
    public static let pinned26C5035rRootContentSha256 = "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1"
    // Minimum UniXNU.efi / SDAM Boot Guard capability required for safe dual-slot OTA
    public static let pinnedMinEfiVersion = "0x3d,0x3e-74ed59f"
    // Known maintainer-signed VROOTB01 bundle SHA-256 published in legacy v0.5.0/v0.5.1 manifests,
    // cryptographically proven to carry pinned26C5035rRootContentSha256
    public static let pinnedOfficial26C5035rVrootSha256 = "51a95d311f3d4174cb2aed739a45c3eb466b995d8d89a98d4fe26f65f3f1d620"
}

public enum OPDOtaChannel: String, Codable, CaseIterable, Sendable {
    case stable
    case prerelease
}

public enum OPDBreakingLevel: String, Codable, Sendable {
    case none
    case companion
    case efi
    case rootVroot = "root_vroot"
}

public struct OPDOtaFirmwareRequirement: Codable, Equatable, Sendable {
    public var path: String
    public var sha256: String
    public var label: String

    public init(path: String, sha256: String, label: String) {
        self.path = path
        self.sha256 = sha256
        self.label = label
    }
}

public struct OPDOtaComponent: Codable, Equatable, Sendable {
    public var id: String
    public var espRelpath: String
    public var stableRelpath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var required: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case espRelpath = "esp_relpath"
        case stableRelpath = "stable_relpath"
        case assetName = "asset_name"
        case size
        case sha256
        case required
    }

    public init(id: String, espRelpath: String, stableRelpath: String, assetName: String, size: UInt64, sha256: String, required: Bool = true) {
        self.id = id
        self.espRelpath = espRelpath
        self.stableRelpath = stableRelpath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.required = required
    }
}

public struct OPDOtaCompanion: Codable, Equatable, Sendable {
    public var id: String
    public var bundleId: String
    public var installPath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var teamId: String

    enum CodingKeys: String, CodingKey {
        case id
        case bundleId = "bundle_id"
        case installPath = "install_path"
        case assetName = "asset_name"
        case size
        case sha256
        case teamId = "team_id"
    }

    public init(id: String, bundleId: String, installPath: String, assetName: String, size: UInt64, sha256: String, teamId: String = OPDUpdaterConstants.expectedTeamID) {
        self.id = id
        self.bundleId = bundleId
        self.installPath = installPath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.teamId = teamId
    }
}

public struct OPDOtaSourceBuild: Codable, Equatable, Sendable {
    public var repoUrl: String
    public var ref: String
    public var commit: String
    public var sourceTarballAsset: String
    public var sourceTarballSha256: String
    public var sourceTarballSize: UInt64
    public var unixnuForkUrl: String
    public var unixnuCommit: String
    public var kernelArgs: String
    public var requiresLocalFirmwarePins: [String]

    enum CodingKeys: String, CodingKey {
        case repoUrl = "repo_url"
        case ref
        case commit
        case sourceTarballAsset = "source_tarball_asset"
        case sourceTarballSha256 = "source_tarball_sha256"
        case sourceTarballSize = "source_tarball_size"
        case unixnuForkUrl = "unixnu_fork_url"
        case unixnuCommit = "unixnu_commit"
        case kernelArgs = "kernel_args"
        case requiresLocalFirmwarePins = "requires_local_firmware_pins"
    }

    public init(
        repoUrl: String = "",
        ref: String = "",
        commit: String = "",
        sourceTarballAsset: String,
        sourceTarballSha256: String,
        sourceTarballSize: UInt64,
        unixnuForkUrl: String = "",
        unixnuCommit: String = "",
        kernelArgs: String = "",
        requiresLocalFirmwarePins: [String] = []
    ) {
        self.repoUrl = repoUrl
        self.ref = ref
        self.commit = commit
        self.sourceTarballAsset = sourceTarballAsset
        self.sourceTarballSha256 = sourceTarballSha256
        self.sourceTarballSize = sourceTarballSize
        self.unixnuForkUrl = unixnuForkUrl
        self.unixnuCommit = unixnuCommit
        self.kernelArgs = kernelArgs
        self.requiresLocalFirmwarePins = requiresLocalFirmwarePins
    }
}

public struct OPDOtaPrebuiltUnlinked: Codable, Equatable, Sendable {
    public var manifestAsset: String
    public var manifestSha256: String
    public var manifestSize: UInt64
    public var kernelObjsAsset: String
    public var kernelObjsSha256: String
    public var kernelObjsSize: UInt64
    public var bootAsset: String
    public var bootSha256: String
    public var bootSize: UInt64
    public var commit: String
    public var unixnuCommit: String
    public var fingerprints: [String: String]
    public var kernelArgs: String
    public var requiresLocalFirmwarePins: [String]

    enum CodingKeys: String, CodingKey {
        case manifestAsset = "manifest_asset"
        case manifestSha256 = "manifest_sha256"
        case manifestSize = "manifest_size"
        case kernelObjsAsset = "kernel_objs_asset"
        case kernelObjsSha256 = "kernel_objs_sha256"
        case kernelObjsSize = "kernel_objs_size"
        case bootAsset = "boot_asset"
        case bootSha256 = "boot_sha256"
        case bootSize = "boot_size"
        case commit
        case unixnuCommit = "unixnu_commit"
        case fingerprints
        case kernelArgs = "kernel_args"
        case requiresLocalFirmwarePins = "requires_local_firmware_pins"
    }

    public init(
        manifestAsset: String = "",
        manifestSha256: String = "",
        manifestSize: UInt64 = 0,
        kernelObjsAsset: String,
        kernelObjsSha256: String,
        kernelObjsSize: UInt64,
        bootAsset: String = "",
        bootSha256: String = "",
        bootSize: UInt64 = 0,
        commit: String = "",
        unixnuCommit: String = "",
        fingerprints: [String: String] = [:],
        kernelArgs: String = "",
        requiresLocalFirmwarePins: [String] = []
    ) {
        self.manifestAsset = manifestAsset
        self.manifestSha256 = manifestSha256
        self.manifestSize = manifestSize
        self.kernelObjsAsset = kernelObjsAsset
        self.kernelObjsSha256 = kernelObjsSha256
        self.kernelObjsSize = kernelObjsSize
        self.bootAsset = bootAsset
        self.bootSha256 = bootSha256
        self.bootSize = bootSize
        self.commit = commit
        self.unixnuCommit = unixnuCommit
        self.fingerprints = fingerprints
        self.kernelArgs = kernelArgs
        self.requiresLocalFirmwarePins = requiresLocalFirmwarePins
    }
}

public struct OPDLocalBuilderCheck: Codable, Equatable, Sendable {
    public var ready: Bool
    public var detail: String
    public var remediation: String

    public init(ready: Bool, detail: String = "", remediation: String = "") {
        self.ready = ready
        self.detail = detail
        self.remediation = remediation
    }
}

public struct OPDOtaManifest: Codable, Equatable, Sendable {
    public var schemaVersion: Int
    public var otaMode: String?
    public var release: String
    public var channel: String
    public var publishedAt: String
    public var gitSha: String
    public var abiEpoch: Int
    public var breakingLevel: String
    public var minUpdaterVersion: String
    public var minEfiVersion: String
    public var requiredRootVrootSha256: String
    public var requiredRootContentSha256: String?
    public var requiredFirmware: [OPDOtaFirmwareRequirement]
    public var kernelArgs: String
    public var changelogMd: String
    public var components: [OPDOtaComponent]
    public var companions: [OPDOtaCompanion]
    public var companionTrustBindings: [String: String]
    public var sourceBuild: OPDOtaSourceBuild?
    public var prebuiltUnlinked: OPDOtaPrebuiltUnlinked?

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case otaMode = "ota_mode"
        case release
        case channel
        case publishedAt = "published_at"
        case gitSha = "git_sha"
        case abiEpoch = "abi_epoch"
        case breakingLevel = "breaking_level"
        case minUpdaterVersion = "min_updater_version"
        case minEfiVersion = "min_efi_version"
        case requiredRootVrootSha256 = "required_root_vroot_sha256"
        case requiredRootContentSha256 = "required_root_content_sha256"
        case requiredFirmware = "required_firmware"
        case kernelArgs = "kernel_args"
        case changelogMd = "changelog_md"
        case components
        case companions
        case companionTrustBindings = "companion_trust_bindings"
        case sourceBuild = "source_build"
        case prebuiltUnlinked = "prebuilt_unlinked"
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        schemaVersion = try c.decode(Int.self, forKey: .schemaVersion)
        otaMode = try c.decodeIfPresent(String.self, forKey: .otaMode)
        release = try c.decode(String.self, forKey: .release)
        channel = try c.decode(String.self, forKey: .channel)
        publishedAt = try c.decode(String.self, forKey: .publishedAt)
        gitSha = try c.decode(String.self, forKey: .gitSha)
        abiEpoch = try c.decode(Int.self, forKey: .abiEpoch)
        breakingLevel = try c.decode(String.self, forKey: .breakingLevel)
        minUpdaterVersion = try c.decode(String.self, forKey: .minUpdaterVersion)
        minEfiVersion = try c.decode(String.self, forKey: .minEfiVersion)
        requiredRootVrootSha256 = try c.decode(String.self, forKey: .requiredRootVrootSha256)
        requiredRootContentSha256 = try c.decodeIfPresent(String.self, forKey: .requiredRootContentSha256)
        requiredFirmware = try c.decode([OPDOtaFirmwareRequirement].self, forKey: .requiredFirmware)
        kernelArgs = try c.decode(String.self, forKey: .kernelArgs)
        changelogMd = try c.decode(String.self, forKey: .changelogMd)
        components = try c.decode([OPDOtaComponent].self, forKey: .components)
        companions = try c.decode([OPDOtaCompanion].self, forKey: .companions)
        companionTrustBindings = try c.decodeIfPresent([String: String].self, forKey: .companionTrustBindings) ?? [:]
        sourceBuild = try c.decodeIfPresent(OPDOtaSourceBuild.self, forKey: .sourceBuild)
        prebuiltUnlinked = try c.decodeIfPresent(OPDOtaPrebuiltUnlinked.self, forKey: .prebuiltUnlinked)
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(schemaVersion, forKey: .schemaVersion)
        try c.encodeIfPresent(otaMode, forKey: .otaMode)
        try c.encode(release, forKey: .release)
        try c.encode(channel, forKey: .channel)
        try c.encode(publishedAt, forKey: .publishedAt)
        try c.encode(gitSha, forKey: .gitSha)
        try c.encode(abiEpoch, forKey: .abiEpoch)
        try c.encode(breakingLevel, forKey: .breakingLevel)
        try c.encode(minUpdaterVersion, forKey: .minUpdaterVersion)
        try c.encode(minEfiVersion, forKey: .minEfiVersion)
        try c.encode(requiredRootVrootSha256, forKey: .requiredRootVrootSha256)
        try c.encodeIfPresent(requiredRootContentSha256, forKey: .requiredRootContentSha256)
        try c.encode(requiredFirmware, forKey: .requiredFirmware)
        try c.encode(kernelArgs, forKey: .kernelArgs)
        try c.encode(changelogMd, forKey: .changelogMd)
        try c.encode(components, forKey: .components)
        try c.encode(companions, forKey: .companions)
        if !companionTrustBindings.isEmpty {
            try c.encode(companionTrustBindings, forKey: .companionTrustBindings)
        }
        try c.encodeIfPresent(sourceBuild, forKey: .sourceBuild)
        try c.encodeIfPresent(prebuiltUnlinked, forKey: .prebuiltUnlinked)
    }

    public init(
        schemaVersion: Int = 1,
        otaMode: String? = nil,
        release: String,
        channel: String = "stable",
        publishedAt: String = "",
        gitSha: String = "",
        abiEpoch: Int = 1,
        breakingLevel: String = "none",
        minUpdaterVersion: String = "1.0.0",
        minEfiVersion: String = "",
        requiredRootVrootSha256: String = "",
        requiredRootContentSha256: String? = nil,
        requiredFirmware: [OPDOtaFirmwareRequirement] = [],
        kernelArgs: String = "",
        changelogMd: String = "",
        components: [OPDOtaComponent] = [],
        companions: [OPDOtaCompanion] = [],
        companionTrustBindings: [String: String] = [:],
        sourceBuild: OPDOtaSourceBuild? = nil,
        prebuiltUnlinked: OPDOtaPrebuiltUnlinked? = nil
    ) {
        self.schemaVersion = schemaVersion
        self.otaMode = otaMode
        self.release = release
        self.channel = channel
        self.publishedAt = publishedAt
        self.gitSha = gitSha
        self.abiEpoch = abiEpoch
        self.breakingLevel = breakingLevel
        self.minUpdaterVersion = minUpdaterVersion
        self.minEfiVersion = minEfiVersion
        self.requiredRootVrootSha256 = requiredRootVrootSha256
        self.requiredRootContentSha256 = requiredRootContentSha256
        self.requiredFirmware = requiredFirmware
        self.kernelArgs = kernelArgs
        self.changelogMd = changelogMd
        self.components = components
        self.companions = companions
        self.companionTrustBindings = companionTrustBindings
        self.sourceBuild = sourceBuild
        self.prebuiltUnlinked = prebuiltUnlinked
    }

    func hasUpdate(for build: OPDBuildInfo, diff: OPDDiffPlan, installedCompanionHashes: [String: String]) -> Bool {
        let fallbackCommit = prebuiltUnlinked?.commit.isEmpty == false ? prebuiltUnlinked!.commit : (sourceBuild?.commit ?? "")
        let target = ((gitSha.isEmpty || gitSha == "unknown") ? fallbackCommit : gitSha)
            .trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let curGit = build.git.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let gitMatchesTarget = !target.isEmpty && target != "unknown" &&
            !curGit.isEmpty && curGit != "unknown" &&
            (curGit.hasPrefix(target) || target.hasPrefix(curGit))

        if build.release != "unknown",
           OPDSemVer.parse(release) != nil,
           OPDSemVer.parse(build.release) != nil {
            // An older SemVer release is never an update, although its revision differs as well.
            let order = OPDSemVer.compare(release, build.release)
            if order != 0 { return order > 0 }
            if !target.isEmpty && target != "unknown" {
                return !gitMatchesTarget
            }
            return false
        }

        // Non-SemVer revisions (e.g. Git `main` early-adopter `git-<sha>` or `unknown`):
        // if commit differs (or running commit is unknown), always offer the target revision.
        if !target.isEmpty && target != "unknown" {
            if !gitMatchesTarget { return true }
            // Same immutable non-SemVer release (e.g. `git-14d30f5a` == `git-14d30f5a`), OR a
            // tagged Stable build already running the exact commit that `git-<sha>` points to,
            // is already up to date (prevents unnecessary rebuilds & infinite re-offer when
            // optional kits are not installed or unprivileged `check` cannot read ESP hashes).
            if build.release != "unknown" &&
                (build.release.lowercased() == release.lowercased() || release.lowercased().hasPrefix("git-")) {
                return false
            }
        }
        // Tagless `unknown` builds fall back to checking whether EFI components or installed
        // companions changed.
        return diff.items.contains { item in
            guard item.action == "download" else { return false }
            return item.kind == "component" ||
                (item.kind == "companion" && installedCompanionHashes[item.id]?.lowercased() != item.sha256)
        }
    }
}

public struct OPDBuildInfo: Codable, Equatable, Sendable {
    public var release: String
    public var git: String
    public var abi: String
    public var boot: String
    public var vroot: String
    public var vrootContent: String
    public var espFound: Bool
    public var espRw: Bool
    public var raw: String

    enum CodingKeys: String, CodingKey {
        case release, git, abi, boot, vroot, vrootContent, espFound, espRw, raw
    }

    public init(
        release: String = "unknown",
        git: String = "unknown",
        abi: String = "v1",
        boot: String = "ramdisk",
        vroot: String = "none",
        vrootContent: String = "none",
        espFound: Bool = false,
        espRw: Bool = false,
        raw: String = ""
    ) {
        self.release = release
        self.git = git
        self.abi = abi
        self.boot = boot
        self.vroot = vroot
        self.vrootContent = vrootContent
        self.espFound = espFound
        self.espRw = espRw
        self.raw = raw
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.release = try c.decodeIfPresent(String.self, forKey: .release) ?? "unknown"
        self.git = try c.decodeIfPresent(String.self, forKey: .git) ?? "unknown"
        self.abi = try c.decodeIfPresent(String.self, forKey: .abi) ?? "v1"
        self.boot = try c.decodeIfPresent(String.self, forKey: .boot) ?? "ramdisk"
        self.vroot = try c.decodeIfPresent(String.self, forKey: .vroot) ?? "none"
        self.vrootContent = try c.decodeIfPresent(String.self, forKey: .vrootContent) ?? "none"
        self.espFound = try c.decodeIfPresent(Bool.self, forKey: .espFound) ?? false
        self.espRw = try c.decodeIfPresent(Bool.self, forKey: .espRw) ?? false
        self.raw = try c.decodeIfPresent(String.self, forKey: .raw) ?? ""
    }

    public static func parse(_ raw: String) -> OPDBuildInfo {
        var info = OPDBuildInfo(raw: raw)
        let tokens = raw.split(whereSeparator: { $0.isWhitespace })
        for tok in tokens {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "release":       info.release = v
            case "git":           info.git = v
            case "sha":           if info.git == "unknown" { info.git = v }
            case "abi":           info.abi = v
            case "boot":          info.boot = v
            case "vroot":         info.vroot = v
            case "vroot_content": info.vrootContent = v
            case "esp_found":     info.espFound = (v == "1")
            case "esp_rw":        info.espRw = (v == "1")
            default: break
            }
        }
        return info
    }
}

public struct OPDBootGuardInfo: Codable, Equatable, Sendable {
    public var sdamOk: Bool
    public var state: String
    public var slot: String
    public var pending: Bool
    public var fails: Int
    public var tripped: Bool
    public var confirmed: Bool
    public var raw: String

    public init(
        sdamOk: Bool = false,
        state: String = "empty",
        slot: String = "none",
        pending: Bool = false,
        fails: Int = 0,
        tripped: Bool = false,
        confirmed: Bool = false,
        raw: String = ""
    ) {
        self.sdamOk = sdamOk
        self.state = state
        self.slot = slot
        self.pending = pending
        self.fails = fails
        self.tripped = tripped
        self.confirmed = confirmed
        self.raw = raw
    }

    public static func parse(_ raw: String) -> OPDBootGuardInfo {
        var info = OPDBootGuardInfo(raw: raw)
        for tok in raw.split(whereSeparator: { $0.isWhitespace }) {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "sdam":      info.sdamOk = (v == "1")
            case "state":     info.state = v
            case "slot":      info.slot = v
            case "pending":   info.pending = (v == "1")
            case "fails":     info.fails = Int(v) ?? 0
            case "tripped":   info.tripped = (v == "1")
            case "confirmed": info.confirmed = (v == "1")
            default: break
            }
        }
        return info
    }
}

public enum OPDBlockerCode: String, Codable, Sendable {
    case ramdiskBoot = "ramdisk_boot"
    case espNotFound = "esp_not_found"
    case schemaUnsupported = "schema_unsupported"
    case abiEpochMismatch = "abi_epoch_mismatch"
    case updaterTooOld = "updater_too_old"
    case efiVersionTooOld = "efi_version_too_old"
    case rootVrootMismatch = "root_vroot_mismatch"
    case missingFirmware = "missing_firmware"
    case breakingLevelUnsupported = "breaking_level_unsupported"
    case invalidSignature = "invalid_signature"
    case noNextCanaryConfirmed = "no_next_canary_confirmed"
    case builderNotReady = "builder_not_ready"
}

public struct OPDGateBlocker: Codable, Equatable, Sendable, Identifiable {
    public var id: String { "\(code.rawValue):\(title)" }
    public var code: OPDBlockerCode
    public var title: String
    public var detail: String
    public var remediation: String

    public init(code: OPDBlockerCode, title: String, detail: String, remediation: String) {
        self.code = code
        self.title = title
        self.detail = detail
        self.remediation = remediation
    }
}

public struct OPDDiffPlanItem: Codable, Equatable, Sendable, Identifiable {
    public var id: String
    public var kind: String // "component" | "companion"
    public var assetName: String
    public var espRelpath: String
    public var size: UInt64
    public var sha256: String
    public var action: String // "download" | "reuse_local" | "skip_installed"

    public init(id: String, kind: String, assetName: String, espRelpath: String, size: UInt64, sha256: String, action: String) {
        self.id = id
        self.kind = kind
        self.assetName = assetName
        self.espRelpath = espRelpath
        self.size = size
        self.sha256 = sha256
        self.action = action
    }
}

public struct OPDDiffPlan: Codable, Equatable, Sendable {
    public var items: [OPDDiffPlanItem]
    public var totalBytes: UInt64
    public var downloadBytes: UInt64
    public var reusedBytes: UInt64
    public var skippedCount: Int

    public init(items: [OPDDiffPlanItem], totalBytes: UInt64, downloadBytes: UInt64, reusedBytes: UInt64, skippedCount: Int) {
        self.items = items
        self.totalBytes = totalBytes
        self.downloadBytes = downloadBytes
        self.reusedBytes = reusedBytes
        self.skippedCount = skippedCount
    }
}

public struct OPDPendingCommitRecord: Codable, Equatable, Sendable {
    public var release: String
    public var gitSha: String
    public var stagedAt: String
    public var stagedBootSession: String?
    public var pendingDir: String
    public var companions: [OPDOtaCompanion]
    public var companionTrustBindings: [String: String]

    enum CodingKeys: String, CodingKey {
        case release, gitSha, stagedAt, stagedBootSession, pendingDir, companions, companionTrustBindings
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        release = try c.decode(String.self, forKey: .release)
        gitSha = try c.decode(String.self, forKey: .gitSha)
        stagedAt = try c.decode(String.self, forKey: .stagedAt)
        stagedBootSession = try c.decodeIfPresent(String.self, forKey: .stagedBootSession)
        pendingDir = try c.decode(String.self, forKey: .pendingDir)
        companions = try c.decode([OPDOtaCompanion].self, forKey: .companions)
        companionTrustBindings = try c.decodeIfPresent([String: String].self, forKey: .companionTrustBindings) ?? [:]
    }

    public init(
        release: String,
        gitSha: String,
        stagedAt: String,
        stagedBootSession: String? = nil,
        pendingDir: String,
        companions: [OPDOtaCompanion],
        companionTrustBindings: [String: String] = [:]
    ) {
        self.release = release
        self.gitSha = gitSha
        self.stagedAt = stagedAt
        self.stagedBootSession = stagedBootSession
        self.pendingDir = pendingDir
        self.companions = companions
        self.companionTrustBindings = companionTrustBindings
    }

    func stagedDuringBoot(session: String?, bootTime: Date, now: Date = Date()) -> Bool {
        if let stagedBootSession, let session { return stagedBootSession == session }
        // A 2.3 daemon recorded whole seconds without a boot ID. A clock reset
        // can put that timestamp after the current boot's entire time window.
        guard let date = ISO8601DateFormatter().date(from: stagedAt) else { return false }
        return date.timeIntervalSince1970 >= floor(bootTime.timeIntervalSince1970) && date <= now
    }
}

public struct OPDCompanionRollbackMember: Codable, Equatable, Sendable {
    public var companionId: String
    public var snapshotRelpath: String
    public var targetPath: String

    public init(companionId: String, snapshotRelpath: String, targetPath: String) {
        self.companionId = companionId
        self.snapshotRelpath = snapshotRelpath
        self.targetPath = targetPath
    }
}

public struct OPDCompanionRollbackSnapshot: Codable, Equatable, Sendable {
    public var previousRelease: String?
    public var previousGitSha: String?
    public var targetRelease: String
    public var capturedAt: String
    public var snapshotDir: String
    public var members: [OPDCompanionRollbackMember]
    public var previousCompanionSha256: [String: String]

    public init(
        previousRelease: String?,
        previousGitSha: String?,
        targetRelease: String,
        capturedAt: String,
        snapshotDir: String,
        members: [OPDCompanionRollbackMember],
        previousCompanionSha256: [String: String]
    ) {
        self.previousRelease = previousRelease
        self.previousGitSha = previousGitSha
        self.targetRelease = targetRelease
        self.capturedAt = capturedAt
        self.snapshotDir = snapshotDir
        self.members = members
        self.previousCompanionSha256 = previousCompanionSha256
    }
}

public enum OPDTrustCacheError: Error, LocalizedError, Equatable {
    case invalidFormat(String)

    public var errorDescription: String? {
        switch self {
        case .invalidFormat(let msg): return "Invalid TrustCache bundle: \(msg)"
        }
    }
}

/// Pure-Swift validator & CDHash extractor for DarwinBoot v2 multi-module TrustCache
/// bundles (`kernel-next.macho.trustcache` / `opd2515-owner-trust-gpu.bundle`).
/// Mirrors `scripts/prepare_runtime_inputs.py::validate_trust_bundle` byte-for-byte.
public enum OPDTrustCacheParser {
    private static func readU32LE(_ data: Data, at offset: Int) -> UInt32 {
        let b0 = UInt32(data[data.startIndex + offset])
        let b1 = UInt32(data[data.startIndex + offset + 1]) << 8
        let b2 = UInt32(data[data.startIndex + offset + 2]) << 16
        let b3 = UInt32(data[data.startIndex + offset + 3]) << 24
        return b0 | b1 | b2 | b3
    }

    public static func extractCDHashes(from data: Data) throws -> Set<String> {
        guard data.count >= 8 else {
            throw OPDTrustCacheError.invalidFormat("too small (\(data.count) B)")
        }
        let count = Int(readU32LE(data, at: 0))
        guard count >= 1 && count <= 128 && data.count >= 4 + 4 * count else {
            throw OPDTrustCacheError.invalidFormat("invalid module count \(count)")
        }
        var hashes = Set<String>()
        let headerEnd = 4 + 4 * count
        for i in 0..<count {
            let start = Int(readU32LE(data, at: 4 + 4 * i))
            let end = (i + 1 < count) ? Int(readU32LE(data, at: 8 + 4 * i)) : data.count
            guard start >= headerEnd, (start & 3) == 0, end > start, end <= data.count, end - start >= 24 else {
                throw OPDTrustCacheError.invalidFormat("invalid module[\(i)] bounds [\(start), \(end))")
            }
            let version = readU32LE(data, at: start)
            let entries = Int(readU32LE(data, at: start + 20))
            guard version == 2, entries >= 0, (end - start) == 24 + entries * 24 else {
                throw OPDTrustCacheError.invalidFormat("module[\(i)] invalid v2 layout (ver=\(version), entries=\(entries), len=\(end - start))")
            }
            var prev: Data? = nil
            var hexBuf = [UInt8](repeating: 0, count: 40)
            let hexTable: [UInt8] = [
                0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                0x38, 0x39, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66,
            ]
            for e in 0..<entries {
                let at = start + 24 + e * 24
                let sliceStart = data.startIndex + at
                let cdhash = data[sliceStart..<(sliceStart + 20)]
                let hashType = data[sliceStart + 20]
                guard hashType >= 1 && hashType <= 4 else {
                    throw OPDTrustCacheError.invalidFormat("module[\(i)] entry \(e) invalid hash_type=\(hashType)")
                }
                if let p = prev, cdhash.lexicographicallyPrecedes(p) || cdhash == p {
                    throw OPDTrustCacheError.invalidFormat("module[\(i)] entry \(e) CDHashes not strictly ascending")
                }
                prev = Data(cdhash)
                var j = 0
                for b in cdhash {
                    hexBuf[j] = hexTable[Int(b >> 4)]
                    hexBuf[j + 1] = hexTable[Int(b & 0x0F)]
                    j += 2
                }
                hashes.insert(String(decoding: hexBuf, as: UTF8.self))
            }
        }
        return hashes
    }
}

public enum OPDTrustBindingValidator {
    public static func isValidCDHash(_ raw: String) -> Bool {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard s.count == 40 else { return false }
        return s.unicodeScalars.allSatisfy { scalar in
            (scalar >= "0" && scalar <= "9") || (scalar >= "a" && scalar <= "f")
        }
    }

    /// Verify all `bindings` whose companion ID is in `activeCompanionIds` against `trustCacheData`.
    /// Returns an empty array on pass, or concrete failure diagnostics (fail-closed).
    public static func verifyBindings(
        _ bindings: [String: String],
        activeCompanionIds: Set<String>,
        trustCacheData: Data
    ) -> [String] {
        let relevant = bindings.filter { activeCompanionIds.contains($0.key) }
        if relevant.isEmpty { return [] }
        let trusted: Set<String>
        do {
            trusted = try OPDTrustCacheParser.extractCDHashes(from: trustCacheData)
        } catch {
            return ["TrustCache parse failed: \(error.localizedDescription)"]
        }
        var errors: [String] = []
        for (cid, rawHash) in relevant.sorted(by: { $0.key < $1.key }) {
            let norm = rawHash.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            if !isValidCDHash(norm) {
                errors.append("\(cid): malformed CDHash '\(rawHash)'")
                continue
            }
            if !trusted.contains(norm) {
                errors.append("\(cid): signed CDHash \(norm) missing from slot TrustCache")
            }
        }
        return errors
    }
}

public struct OPDRollbackRecord: Codable, Equatable, Sendable {
    public var failedRelease: String
    public var failedGitSha: String
    public var detectedAt: String
    public var fails: Int
    public var tripped: Bool
    public var reason: String

    public init(failedRelease: String, failedGitSha: String, detectedAt: String, fails: Int, tripped: Bool, reason: String) {
        self.failedRelease = failedRelease
        self.failedGitSha = failedGitSha
        self.detectedAt = detectedAt
        self.fails = fails
        self.tripped = tripped
        self.reason = reason
    }
}

/// A loaded KeepAlive job remains eligible during launchd throttling, even
/// when it does not have a PID yet. Never bootstrap an unloaded service.
enum OPDJobActivation {
    case start, skip, failed

    static func afterPrint(exitCode: Int32, error: String) -> Self {
        if exitCode == 0 { return .start }
        if exitCode == 113 || error.contains("Could not find") { return .skip }
        return .failed
    }
}

public struct OPDPendingPromotionRecord: Codable, Equatable, Sendable {
    public var targetRelease: String
    public var targetGitSha: String
    public var startedAt: String
    public var verified: Bool

    public init(
        targetRelease: String,
        targetGitSha: String,
        startedAt: String,
        verified: Bool = false
    ) {
        self.targetRelease = targetRelease
        self.targetGitSha = targetGitSha
        self.startedAt = startedAt
        self.verified = verified
    }

    private static func normalizedIdentifier(_ value: String?) -> String? {
        guard let raw = value else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty || trimmed.caseInsensitiveCompare("unknown") == .orderedSame {
            return nil
        }
        return trimmed
    }

    public func matchesRunningKernel(_ buildInfo: OPDBuildInfo) -> Bool {
        guard let targetRel = Self.normalizedIdentifier(targetRelease),
              let runningRel = Self.normalizedIdentifier(buildInfo.release),
              runningRel == targetRel else {
            return false
        }
        guard let targetGit = Self.normalizedIdentifier(targetGitSha) else {
            return true
        }
        guard let runningGit = Self.normalizedIdentifier(buildInfo.git) else {
            return false
        }
        return runningGit.hasPrefix(targetGit) || targetGit.hasPrefix(runningGit)
    }

    public func confirmsPreviousStable(
        _ buildInfo: OPDBuildInfo,
        snapshot: OPDCompanionRollbackSnapshot
    ) -> Bool {
        guard !verified else { return false }
        guard !matchesRunningKernel(buildInfo) else { return false }
        guard let prevRelease = Self.normalizedIdentifier(snapshot.previousRelease),
              let runningRelease = Self.normalizedIdentifier(buildInfo.release),
              runningRelease == prevRelease else {
            return false
        }
        guard let normTargetRelease = Self.normalizedIdentifier(targetRelease) else {
            return false
        }
        if let prevGit = Self.normalizedIdentifier(snapshot.previousGitSha) {
            guard let runningGit = Self.normalizedIdentifier(buildInfo.git),
                  runningGit.hasPrefix(prevGit) || prevGit.hasPrefix(runningGit) else {
                return false
            }
            if normTargetRelease == prevRelease {
                guard let normTargetGit = Self.normalizedIdentifier(targetGitSha),
                      !prevGit.hasPrefix(normTargetGit),
                      !normTargetGit.hasPrefix(prevGit) else {
                    return false
                }
            }
            return true
        }
        // Without a previous git SHA, only a distinct release tag proves Stable is still old.
        return normTargetRelease != prevRelease
    }
}

public struct OPDUpdaterPersistentState: Codable, Equatable, Sendable {
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var lastCommittedRelease: String?
    public var lastCommittedGitSha: String?
    public var installedCompanionSha256: [String: String]
    // A committed archive and a successfully activated service are different facts.
    public var pendingReload: Set<String>?
    // Pre-commit snapshot of installed companions so rollback() after commitPending() restores stable companions cleanly.
    public var companionRollbackSnapshot: OPDCompanionRollbackSnapshot?
    // Persisted across promote-stable so fsck or receipt-save failures never let the next Stable boot restore an obsolete snapshot.
    public var pendingPromotion: OPDPendingPromotionRecord?

    public mutating func recordInstalled(_ hashes: [String: String]) {
        installedCompanionSha256.merge(hashes) { _, new in new }
        if !hashes.isEmpty {
            pendingReload = (pendingReload ?? []).union(hashes.keys)
        }
    }

    public mutating func activatePending(_ activate: (Set<String>) throws -> Void) rethrows {
        guard let pendingReload else { return }
        try activate(pendingReload)
        self.pendingReload = nil
    }

    public init(
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        lastCommittedRelease: String? = nil,
        lastCommittedGitSha: String? = nil,
        installedCompanionSha256: [String: String] = [:],
        companionRollbackSnapshot: OPDCompanionRollbackSnapshot? = nil,
        pendingPromotion: OPDPendingPromotionRecord? = nil
    ) {
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.lastCommittedRelease = lastCommittedRelease
        self.lastCommittedGitSha = lastCommittedGitSha
        self.installedCompanionSha256 = installedCompanionSha256
        self.companionRollbackSnapshot = companionRollbackSnapshot
        self.pendingPromotion = pendingPromotion
    }
}

public struct OPDUpdaterStatus: Codable, Equatable, Sendable {
    public var updaterVersion: String
    public var daemonReachable: Bool
    public var buildInfo: OPDBuildInfo
    public var bootGuard: OPDBootGuardInfo
    public var efiVersion: String
    public var currentSlot: String // "stable" | "next" | "ramdisk" | "unknown"
    public var defaultEntry: String
    public var fallbackEntry: String
    public var maxFailures: Int
    public var espDevice: String
    public var canPromoteStable: Bool
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var installedComponentSha256: [String: String]

    public init(
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        daemonReachable: Bool = false,
        buildInfo: OPDBuildInfo = OPDBuildInfo(),
        bootGuard: OPDBootGuardInfo = OPDBootGuardInfo(),
        efiVersion: String = "",
        currentSlot: String = "unknown",
        defaultEntry: String = "",
        fallbackEntry: String = "",
        maxFailures: Int = 0,
        espDevice: String = "",
        canPromoteStable: Bool = false,
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        installedComponentSha256: [String: String] = [:]
    ) {
        self.updaterVersion = updaterVersion
        self.daemonReachable = daemonReachable
        self.buildInfo = buildInfo
        self.bootGuard = bootGuard
        self.efiVersion = efiVersion
        self.currentSlot = currentSlot
        self.defaultEntry = defaultEntry
        self.fallbackEntry = fallbackEntry
        self.maxFailures = maxFailures
        self.espDevice = espDevice
        self.canPromoteStable = canPromoteStable
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.installedComponentSha256 = installedComponentSha256
    }
}

public struct OPDCheckResult: Codable, Equatable, Sendable {
    public var source: String // "github_releases" | "local_opdpkg" | "local_bootimg"
    public var releaseTag: String
    public var signatureVerified: Bool
    public var updateAvailable: Bool
    public var canInstall: Bool
    public var manifest: OPDOtaManifest
    public var blockers: [OPDGateBlocker]
    public var diffPlan: OPDDiffPlan
    public var assetUrls: [String: String]

    /// A repair must never turn an up-to-date (or newer) build into a downgrade.
    public func canRepairCompanions(on status: OPDUpdaterStatus) -> Bool {
        let current = status.buildInfo
        let git = current.git.lowercased()
        let target = manifest.gitSha.lowercased()
        let guardInfo = status.bootGuard
        // A cleared SDAM cell is normal after promotion; a failed read is not.
        let fields = Set(guardInfo.raw.split(whereSeparator: { $0.isWhitespace }))
        let stableBoot = guardInfo.sdamOk && fields.contains("state=" + guardInfo.state) &&
            fields.contains("slot=" + guardInfo.slot) && fields.contains("pending=0") &&
            !guardInfo.pending && !guardInfo.tripped &&
            ((guardInfo.state == "valid" && guardInfo.slot == "stable") ||
             (guardInfo.state == "empty" && guardInfo.slot == "none"))
        return stableBoot && blockers.allSatisfy { $0.code == .builderNotReady } &&
            source == "github_releases" && signatureVerified && !updateAvailable &&
            manifest.release == current.release && manifest.channel == "stable" &&
            !manifest.companions.isEmpty && status.pendingCommit == nil &&
            status.currentSlot == "stable" &&
            status.defaultEntry == "macos-stable" &&
            git.range(of: "^[0-9a-f]{8,40}$", options: .regularExpression) != nil &&
            target.range(of: "^[0-9a-f]{8,40}$", options: .regularExpression) != nil &&
            (target.hasPrefix(git) || git.hasPrefix(target))
    }

    public init(
        source: String,
        releaseTag: String,
        signatureVerified: Bool,
        updateAvailable: Bool,
        canInstall: Bool,
        manifest: OPDOtaManifest,
        blockers: [OPDGateBlocker],
        diffPlan: OPDDiffPlan,
        assetUrls: [String: String] = [:]
    ) {
        self.source = source
        self.releaseTag = releaseTag
        self.signatureVerified = signatureVerified
        self.updateAvailable = updateAvailable
        self.canInstall = canInstall
        self.manifest = manifest
        self.blockers = blockers
        self.diffPlan = diffPlan
        self.assetUrls = assetUrls
    }
}

public struct OPDProgressEvent: Codable, Equatable, Sendable {
    public var type: String
    public var stage: String
    public var message: String
    public var fraction: Double
    public var bytesDone: UInt64
    public var bytesTotal: UInt64

    public init(stage: String, message: String, fraction: Double, bytesDone: UInt64 = 0, bytesTotal: UInt64 = 0) {
        self.type = "progress"
        self.stage = stage
        self.message = message
        self.fraction = min(max(fraction, 0.0), 1.0)
        self.bytesDone = bytesDone
        self.bytesTotal = bytesTotal
    }
}

public struct OPDCommandEnvelope<T: Codable>: Codable {
    public var ok: Bool
    public var command: String
    public var data: T?
    public var error: String?
    public var detail: String?

    public init(ok: Bool, command: String, data: T? = nil, error: String? = nil, detail: String? = nil) {
        self.ok = ok
        self.command = command
        self.data = data
        self.error = error
        self.detail = detail
    }
}

// MARK: - Cryptography (Native Apple CryptoKit Ed25519 + SHA-256)

public enum OPDOtaCrypto {
    public static func hexToData(_ hex: String) -> Data? {
        let clean = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard clean.count % 2 == 0, !clean.isEmpty else { return nil }
        var out = Data()
        out.reserveCapacity(clean.count / 2)
        var idx = clean.startIndex
        while idx < clean.endIndex {
            let next = clean.index(idx, offsetBy: 2)
            guard let byte = UInt8(clean[idx..<next], radix: 16) else { return nil }
            out.append(byte)
            idx = next
        }
        return out
    }

    public static func dataToHex(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    public static func decodeSignature(_ raw: Data) -> Data? {
        if raw.count == 64 { return raw }
        if let str = String(data: raw, encoding: .utf8) {
            let trimmed = str.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.count == 128, let hex = hexToData(trimmed), hex.count == 64 {
                return hex
            }
            if let b64 = Data(base64Encoded: trimmed, options: .ignoreUnknownCharacters), b64.count == 64 {
                return b64
            }
        }
        return nil
    }

    public static func verifyEd25519(
        manifestData: Data,
        signatureData: Data,
        publicKeyHex: String = OPDUpdaterConstants.defaultPublicKeyHex
    ) -> Bool {
        guard let keyData = hexToData(publicKeyHex), keyData.count == 32,
              let sig = decodeSignature(signatureData), sig.count == 64 else {
            return false
        }
        guard let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: keyData) else {
            return false
        }
        return pubKey.isValidSignature(sig, for: manifestData)
    }

    public static func sha256Hex(data: Data) -> String {
        let digest = SHA256.hash(data: data)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    public static func sha256Hex(fileURL: URL) throws -> String {
        let fh = try FileHandle(forReadingFrom: fileURL)
        defer { try? fh.close() }
        var hasher = SHA256()
        // A pool per chunk: opd-updaterd's main thread never drains one, and a dispatch queue drains its own only when the request ends.
        while try autoreleasepool(invoking: {
            let chunk = try fh.read(upToCount: 1 << 20) ?? Data()
            hasher.update(data: chunk)
            return !chunk.isEmpty
        }) {}
        let digest = hasher.finalize()
        return digest.map { String(format: "%02x", $0) }.joined()
    }
}

// MARK: - Canonical VerifiedRoot Content Digest (VROOTC01)

public enum OPDVrootBundle {
    public static let maxPolicies = 16
    public static let headerBytes = 160
    public static let signatureBytes = 384
    public static let signedHeaderBytes = headerBytes + signatureBytes // 544 B
    public static let contentPrefixBytes = 120
    public static let blockBytes: UInt64 = 4096
    public static let volumeUuidOffset = 40
    public static let volumeUuidBytes = 16

    /// Computes canonical VROOTC01 SHA-256 over a serialized VROOTB01 bundle (`kernel.macho.vroot`),
    /// excluding per-installation RSA-3072 `key_sha256`, `generation`, and `signature`.
    /// Must match `Opd2515RootPoliciesProto.h` and `prepare_runtime_inputs.py` byte-for-byte.
    public static func contentSha256Hex(bundleData: Data) -> String? {
        return bundleData.withUnsafeBytes { raw -> String? in
            let n = raw.count
            guard n >= 32 else { return nil }
            let buf = raw.bindMemory(to: UInt8.self)

            func read32Le(_ off: Int) -> UInt32 {
                UInt32(buf[off]) |
                (UInt32(buf[off + 1]) << 8) |
                (UInt32(buf[off + 2]) << 16) |
                (UInt32(buf[off + 3]) << 24)
            }
            func read64Le(_ off: Int) -> UInt64 {
                var v: UInt64 = 0
                for i in 0..<8 { v |= UInt64(buf[off + i]) << UInt64(i * 8) }
                return v
            }
            func matchesMagic(_ off: Int, _ expected: [UInt8]) -> Bool {
                for i in 0..<expected.count {
                    if buf[off + i] != expected[i] { return false }
                }
                return true
            }

            let bundleMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x42, 0x30, 0x31] // "VROOTB01"
            let policyMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x30, 0x31, 0x00] // "VROOT01\0"
            guard matchesMagic(0, bundleMagic),
                  read64Le(8) == 1,
                  read64Le(24) == UInt64(n) else {
                return nil
            }
            let count64 = read64Le(16)
            guard count64 >= 1, count64 <= UInt64(maxPolicies) else { return nil }
            let count = Int(count64)
            let tableEnd = 32 + count * 16
            guard tableEnd <= n else { return nil }

            var entries: [(uuid: Data, prefix: Data)] = []
            entries.reserveCapacity(count)
            var cursor = tableEnd
            for i in 0..<count {
                let off64 = read64Le(32 + i * 16)
                let sz64 = read64Le(40 + i * 16)
                guard off64 == UInt64(cursor),
                      sz64 >= UInt64(signedHeaderBytes),
                      sz64 <= UInt64(n - cursor) else {
                    return nil
                }
                let p = cursor
                guard matchesMagic(p, policyMagic),
                      read32Le(p + 8) == 1,
                      read32Le(p + 12) == UInt32(headerBytes),
                      read32Le(p + 16) == UInt32(blockBytes),
                      read32Le(p + 20) == 0 else {
                    return nil
                }
                let imageBytes = read64Le(p + 24)
                let blocks = read64Le(p + 32)
                guard imageBytes > 0 else { return nil }
                let expectedBlocks = (imageBytes / blockBytes) + (imageBytes % blockBytes != 0 ? 1 : 0)
                guard blocks == expectedBlocks else { return nil }
                if sz64 != UInt64(signedHeaderBytes) {
                    let maxFullBlocks = (UInt64.max - UInt64(signedHeaderBytes)) / 32
                    guard blocks <= maxFullBlocks, sz64 == UInt64(signedHeaderBytes) + blocks * 32 else {
                        return nil
                    }
                }
                let prefix = Data(bytes: raw.baseAddress!.advanced(by: p), count: contentPrefixBytes)
                let uuid = Data(bytes: raw.baseAddress!.advanced(by: p + volumeUuidOffset), count: volumeUuidBytes)
                entries.append((uuid: uuid, prefix: prefix))
                cursor += Int(sz64)
            }
            guard cursor == n else { return nil }

            entries.sort { $0.uuid.lexicographicallyPrecedes($1.uuid) }
            for i in 1..<entries.count {
                if entries[i - 1].uuid == entries[i].uuid { return nil }
            }

            var hasher = SHA256()
            hasher.update(data: Data("VROOTC01".utf8))
            var countLe = UInt32(count).littleEndian
            withUnsafeBytes(of: &countLe) { hasher.update(bufferPointer: $0) }
            for e in entries {
                hasher.update(data: e.prefix)
            }
            let digest = hasher.finalize()
            return digest.map { String(format: "%02x", $0) }.joined()
        }
    }

    public static func contentSha256Hex(fileURL: URL) -> String? {
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: fileURL.path),
              let sz = (attrs[.size] as? NSNumber)?.uint64Value,
              sz >= 32, sz <= 128 * 1024 * 1024,
              let data = try? Data(contentsOf: fileURL) else {
            return nil
        }
        return contentSha256Hex(bundleData: data)
    }
}

// MARK: - SemVer & Version Comparison

public enum OPDSemVer {
    public struct Parsed: Comparable, Equatable {
        public let major: Int
        public let minor: Int
        public let patch: Int
        public let prerelease: String?

        public static func < (lhs: Parsed, rhs: Parsed) -> Bool {
            if lhs.major != rhs.major { return lhs.major < rhs.major }
            if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
            if lhs.patch != rhs.patch { return lhs.patch < rhs.patch }
            switch (lhs.prerelease, rhs.prerelease) {
            case (nil, nil): return false
            case (nil, .some): return false
            case (.some, nil): return true
            case (.some(let a), .some(let b)): return a.localizedStandardCompare(b) == .orderedAscending
            }
        }
    }

    public static func parse(_ raw: String) -> Parsed? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("v") || s.hasPrefix("V") {
            s.removeFirst()
        }
        let mainAndPre = s.split(separator: "-", maxSplits: 1)
        guard let head = mainAndPre.first else { return nil }   // "", "v", "-"
        let nums = head.split(separator: ".")
        guard !nums.isEmpty, let maj = Int(nums[0]) else { return nil }
        let min = nums.count > 1 ? (Int(nums[1]) ?? 0) : 0
        let pat = nums.count > 2 ? (Int(nums[2]) ?? 0) : 0
        let pre = mainAndPre.count > 1 ? String(mainAndPre[1]) : nil
        return Parsed(major: maj, minor: min, patch: pat, prerelease: pre)
    }

    /// Returns -1 if a < b, 0 if a == b, +1 if a > b.
    public static func compare(_ a: String, _ b: String) -> Int {
        if let pa = parse(a), let pb = parse(b) {
            if pa < pb { return -1 }
            if pb < pa { return 1 }
            return 0
        }
        let ord = a.localizedStandardCompare(b)
        switch ord {
        case .orderedAscending: return -1
        case .orderedDescending: return 1
        case .orderedSame: return 0
        }
    }
}

// MARK: - Breaking-Change Hard Gates

public enum OPDBreakingGate {
    public static func efiSatisfies(current: String, required: String) -> Bool {
        let req = required.trimmingCharacters(in: .whitespacesAndNewlines)
        if req.isEmpty { return true }
        let cur = current.trimmingCharacters(in: .whitespacesAndNewlines)
        if cur.isEmpty { return false }
        if cur == req { return true }
        // Support comma-separated capability tags like "0x3d,0x3e-74ed59f" or semver
        if let pCur = OPDSemVer.parse(cur), let pReq = OPDSemVer.parse(req) {
            return pCur >= pReq
        }
        return cur.contains(req)
    }

    public static func evaluate(
        manifest: OPDOtaManifest,
        buildInfo: OPDBuildInfo,
        efiVersion: String,
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        currentAbiEpoch: Int = OPDUpdaterConstants.currentAbiEpoch,
        firmwareVerifier: (OPDOtaFirmwareRequirement) -> (exists: Bool, shaMatches: Bool),
        allowRamdiskCheckOnly: Bool = false,
        builderVerifier: ((OPDOtaSourceBuild) -> OPDLocalBuilderCheck)? = nil,
        prebuiltBuilderVerifier: ((OPDOtaPrebuiltUnlinked) -> OPDLocalBuilderCheck)? = nil,
        ossOnly: Bool = false,
        rootContentDigestProvider: (() -> String?)? = nil
    ) -> [OPDGateBlocker] {
        var blockers: [OPDGateBlocker] = []

        if manifest.schemaVersion < 1 || manifest.schemaVersion > OPDUpdaterConstants.supportedSchemaVersion {
            blockers.append(OPDGateBlocker(
                code: .schemaUnsupported,
                title: OPDL10n.s(en: "Incompatible manifest protocol version (schema v\(manifest.schemaVersion))", zh: "清单协议版本不兼容 (schema v\(manifest.schemaVersion))"),
                detail: OPDL10n.s(en: "The current updater only supports schema_version 1..\(OPDUpdaterConstants.supportedSchemaVersion).", zh: "当前更新器仅支持 schema_version 1..\(OPDUpdaterConstants.supportedSchemaVersion)。"),
                remediation: OPDL10n.s(en: "Please upgrade OPPO Pad Control Center and opd-updater to the latest version first.", zh: "请先升级 OPPO Pad 控制中心与 opd-updater 至最新版本。")
            ))
        }

        if manifest.abiEpoch != currentAbiEpoch {
            blockers.append(OPDGateBlocker(
                code: .abiEpochMismatch,
                title: OPDL10n.s(en: "Kernel/user mode ABI generation mismatch (epoch \(manifest.abiEpoch) ≠ \(currentAbiEpoch))", zh: "内核/用户态 ABI 世代不匹配 (epoch \(manifest.abiEpoch) ≠ \(currentAbiEpoch))"),
                detail: OPDL10n.s(en: "The target version contains cross-generation ABI changes and cannot be directly switched in-place via incremental OTA.", zh: "目标版本包含跨代 ABI 变更，不可通过增量 OTA 直接原地切换。"),
                remediation: OPDL10n.s(en: "Please follow the upgrade guide to completely flash the boot and system image through the computer.", zh: "请按升级指南通过电脑端完整刷入引导与系统镜像。")
            ))
        }

        if OPDSemVer.compare(updaterVersion, manifest.minUpdaterVersion) < 0 {
            blockers.append(OPDGateBlocker(
                code: .updaterTooOld,
                title: OPDL10n.s(en: "The updater version is too low (requires >= \(manifest.minUpdaterVersion))", zh: "更新器版本过低 (需 >= \(manifest.minUpdaterVersion))"),
                detail: OPDL10n.s(en: "The current opd-updater is v\(updaterVersion) and cannot safely handle the target version format.", zh: "当前 opd-updater 为 v\(updaterVersion)，无法安全处理目标版本格式。"),
                remediation: OPDL10n.s(en: "Please install the new version of OPPO Pad Control Center (including opd-updater) and try again.", zh: "请先安装新版 OPPO Pad 控制中心（含 opd-updater）后再试。")
            ))
        }

        let isCompanionOnlyOss = (manifest.otaMode == "oss_only" && manifest.sourceBuild == nil && manifest.prebuiltUnlinked == nil && manifest.components.isEmpty)
        let skipEspGates = allowRamdiskCheckOnly || isCompanionOnlyOss || (ossOnly && (buildInfo.boot != "esp" || !buildInfo.espFound))
        if !skipEspGates {
            if buildInfo.boot != "esp" {
                blockers.append(OPDGateBlocker(
                    code: .ramdiskBoot,
                    title: OPDL10n.s(en: "Currently booted from fastboot RAMDisk while connected to a computer", zh: "当前为电脑联机 RAMDisk 启动"),
                    detail: OPDL10n.s(en: "The system is currently running from a fastboot boot ramdisk and is not booting offline from a physical p17 unixnu_esp.", zh: "系统当前通过 fastboot boot 内存盘运行，并非从物理 p17 unixnu_esp 脱线启动。"),
                    remediation: OPDL10n.s(en: "Please unplug the data cable and reboot into the offline dual system (p17 unixnu_esp) before performing the computer-free OTA update.", zh: "请拔掉数据线并重启进入脱线双系统（p17 unixnu_esp）后再执行免电脑 OTA 更新。")
                ))
            }
            if !buildInfo.espFound {
                blockers.append(OPDGateBlocker(
                    code: .espNotFound,
                    title: OPDL10n.s(en: "Controlled p17 unixnu_esp partition not detected", zh: "未检测到受控 p17 unixnu_esp 分区"),
                    detail: OPDL10n.s(en: "Kernel boot does not pass LUN0 unixnu_esp (requires 0700 Basic Data + 256MiB..1GiB + FAT32).", zh: "内核启动未校验通过 LUN0 unixnu_esp（需 0700 Basic Data + 256MiB..1GiB + FAT32）。"),
                    remediation: OPDL10n.s(en: "Please refer to docs/DUALBOOT_GUIDE.md first to create and initialize the p17 unixnu_esp dual-slot partition.", zh: "请先参照 docs/DUALBOOT_GUIDE.md 创建并初始化 p17 unixnu_esp 双槽分区。")
                ))
            }
        }

        let stagesKernel = !ossOnly || manifest.components.contains(where: { $0.espRelpath.contains("kernel-next.macho") })
        if stagesKernel && !skipEspGates && !efiSatisfies(current: efiVersion, required: manifest.minEfiVersion) {
            blockers.append(OPDGateBlocker(
                code: .efiVersionTooOld,
                title: OPDL10n.s(en: "UEFI / efisp boot version is too low (requires \(manifest.minEfiVersion))", zh: "UEFI / efisp 引导版本过低 (需 \(manifest.minEfiVersion))"),
                detail: OPDL10n.s(en: "The currently detected boot version is \(efiVersion.isEmpty ? "Unknown" : efiVersion).", zh: "当前检测到的引导版本为「\(efiVersion.isEmpty ? "未知" : efiVersion)」。"),
                remediation: OPDL10n.s(en: "Please update efisp / UniXNU.efi according to docs/UPGRADE_GUIDE.md before performing OTA.", zh: "请先按 docs/UPGRADE_GUIDE.md 更新 efisp / UniXNU.efi 后再进行 OTA。")
            ))
        }

        func normalizedDigest(_ s: String?) -> String {
            let t = (s ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            return (t.isEmpty || t == "none") ? "" : t
        }

        let explicitReqContent = normalizedDigest(manifest.requiredRootContentSha256)
        let reqVroot = normalizedDigest(manifest.requiredRootVrootSha256)
        // Legacy v0.5.0/v0.5.1 manifests omitted required_root_content_sha256; map ONLY the known
        // maintainer-signed 26C5035r VROOTB01 bundle hash to its proven VROOTC01 content digest.
        let mappedLegacyReqContent = (explicitReqContent.isEmpty && reqVroot == OPDUpdaterConstants.pinnedOfficial26C5035rVrootSha256)
            ? OPDUpdaterConstants.pinned26C5035rRootContentSha256
            : ""
        let reqContent = !explicitReqContent.isEmpty ? explicitReqContent : mappedLegacyReqContent
        if !ossOnly && (!reqContent.isEmpty || !reqVroot.isEmpty) {
            let curVroot = normalizedDigest(buildInfo.vroot)
            var liveContent = normalizedDigest(buildInfo.vrootContent)
            if liveContent.isEmpty, let provider = rootContentDigestProvider {
                liveContent = normalizedDigest(provider())
            }

            if !reqContent.isEmpty {
                // Prefer canonical content digest (VROOTC01): immune to per-installation RSA-3072 owner keys.
                let contentMatches = !liveContent.isEmpty && liveContent == reqContent
                let legacyExactMatches = liveContent.isEmpty && !reqVroot.isEmpty && !curVroot.isEmpty && curVroot == reqVroot
                if !contentMatches && !legacyExactMatches {
                    if liveContent.isEmpty && !curVroot.isEmpty {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "Unable to read this device's p16 root disk content digest (vroot_content)", zh: "未能读取本机 p16 根盘内容摘要 (vroot_content)"),
                            detail: OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but the current older kernel does not report vroot_content and this read-only check could not mount p17 to verify the active slot's .vroot (local signature fingerprint: \(String(curVroot.prefix(16)))…).", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前旧版内核未上报 vroot_content，且本次只读检查未能挂载 p17 校验当前槽位 .vroot（本机签名指纹为 \(String(curVroot.prefix(16)))…）。"),
                            remediation: OPDL10n.s(en: "No need to reflash the p16 root disk! First click 'Upgrade Daemon' above to upgrade/connect the root background service opd-updaterd (or run sudo opd-updater check in Terminal) and try again.", zh: "无需重刷 p16 根盘！请先点击上方「一键升级守护进程」升级/连接 root 后台服务 opd-updaterd（或在终端运行 sudo opd-updater check）后再重试。")
                        ))
                    } else {
                        let detail: String
                        if liveContent.isEmpty {
                            detail = OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but the current kernel does not provide vroot_content and the active slot's .vroot could not be verified from p17.", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前内核未提供 vroot_content 且未能从 p17 校验当前槽位 .vroot。")
                        } else {
                            detail = OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but this device is \(String(liveContent.prefix(16)))… (independent of the local RSA-3072 signing key; the p16 root disk image content differs).", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，当前设备为 \(String(liveContent.prefix(16)))…（与本机 RSA-3072 签名密钥无关，说明 p16 根盘镜像内容不同）。")
                        }
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "p16 root disk (VerifiedRoot) content version mismatch", zh: "p16 根盘 (VerifiedRoot) 内容版本不匹配"),
                            detail: detail,
                            remediation: OPDL10n.s(en: "Changes involve the first 20 GiB root disk image of p16; OTA is strictly prohibited from writing p16; please use a computer to flash the new root disk according to the installation guide.", zh: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。")
                        ))
                    }
                }
            } else {
                // Unknown legacy manifest without required_root_content_sha256: keep strict check, but clearly
                // distinguish local owner-key signature identity mismatch from an actual p16 content mismatch.
                if curVroot.isEmpty || curVroot != reqVroot {
                    if !liveContent.isEmpty && liveContent == OPDUpdaterConstants.pinned26C5035rRootContentSha256 {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "Legacy release manifest only pins the official signature fingerprint (vroot)", zh: "旧版发布清单仅锁定官方签名指纹 (vroot)"),
                            detail: OPDL10n.s(en: "The current p16 root disk content digest (vroot_content=\(String(liveContent.prefix(16)))…) matches the macOS 27.3 (26C5035r) baseline, but this legacy manifest does not provide required_root_content_sha256 and only compares the signed vroot=\(String(reqVroot.prefix(16)))… (this device's self-signed fingerprint is \(curVroot.isEmpty ? "Unknown" : String(curVroot.prefix(16)) + "…")).", zh: "当前 p16 根盘内容摘要 (vroot_content=\(String(liveContent.prefix(16)))…) 与 macOS 27.3 (26C5035r) 基线一致，但该旧版清单未提供 required_root_content_sha256，仅比对签名后的 vroot=\(String(reqVroot.prefix(16)))…（本机自签为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")）。"),
                            remediation: OPDL10n.s(en: "No need to reflash the p16 root disk! Please upgrade to a newer Release containing required_root_content_sha256, or use a locally built image from a computer and upgrade via offline import.", zh: "无需重刷 p16 根盘！请升级至包含 required_root_content_sha256 的新版 Release，或使用电脑端本地构建镜像经离线导入升级。")
                        ))
                    } else {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "p16 root disk (VerifiedRoot) version mismatch", zh: "p16 根盘 (VerifiedRoot) 版本不匹配"),
                            detail: OPDL10n.s(en: "This update requires the root disk vroot fingerprint to be \(String(reqVroot.prefix(16)))…, currently it is \(curVroot.isEmpty ? "Unknown" : String(curVroot.prefix(16)) + "…").", zh: "此更新要求根盘 vroot 指纹为 \(String(reqVroot.prefix(16)))…，当前为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")。"),
                            remediation: OPDL10n.s(en: "Changes involve the first 20 GiB root disk image of p16; OTA is strictly prohibited from writing p16; please use a computer to flash the new root disk according to the installation guide.", zh: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。")
                        ))
                    }
                }
            }
        }

        if manifest.breakingLevel == OPDBreakingLevel.rootVroot.rawValue && reqVroot.isEmpty && reqContent.isEmpty {
            blockers.append(OPDGateBlocker(
                code: .breakingLevelUnsupported,
                title: OPDL10n.s(en: "Target version is marked as a destructive root-disk upgrade (root_vroot)", zh: "目标版本标记为根盘破坏性升级 (root_vroot)"),
                detail: OPDL10n.s(en: "The p16 root disk image needs to be manually verified and updated, and cannot be automatically written by computer-free OTA.", zh: "需人工核验并更新 p16 根盘镜像，不能由免电脑 OTA 自动写入。"),
                remediation: OPDL10n.s(en: "Please check the Release Notes of this version and follow the computer upgrade steps.", zh: "请查看该版本 Release Notes，按电脑端升级步骤操作。")
            ))
        }

        for fw in manifest.requiredFirmware {
            let check = firmwareVerifier(fw)
            if !check.exists || !check.shaMatches {
                let why = check.exists ? OPDL10n.s(en: "SHA-256 checksum inconsistent", zh: "SHA-256 校验不一致") : OPDL10n.s(en: "Local files are missing", zh: "本地文件缺失")
                blockers.append(OPDGateBlocker(
                    code: .missingFirmware,
                    title: OPDL10n.s(en: "Missing original firmware: \(fw.label)", zh: "缺少原厂固件：\(fw.label)"),
                    detail: "\(fw.path)（\(why)）。",
                    remediation: OPDL10n.s(en: "Please follow docs/FIRST_TIME_INSTALL.md first to extract the original firmware from Android and place it in the corresponding path.", zh: "请先按 docs/FIRST_TIME_INSTALL.md 从本机 Android 提取原厂固件并放置到对应路径。")
                ))
            }
        }

        if !ossOnly, manifest.otaMode == "prebuilt_unlinked" || manifest.prebuiltUnlinked != nil {
            guard let pb = manifest.prebuiltUnlinked,
                  !pb.kernelObjsAsset.isEmpty,
                  let sb = manifest.sourceBuild,
                  !sb.sourceTarballAsset.isEmpty else {
                blockers.append(OPDGateBlocker(
                    code: .builderNotReady,
                    title: OPDL10n.s(en: "Invalid prebuilt OTA manifest (missing source or prebuilt metadata)", zh: "预构建 OTA 清单缺少源码或预构建元数据"),
                    detail: OPDL10n.s(en: "prebuilt_unlinked manifests must include prebuilt_unlinked.kernel_objs_asset and source_build.source_tarball_asset for local firmware binding and XnuPrelink.", zh: "prebuilt_unlinked 清单必须包含 prebuilt_unlinked.kernel_objs_asset 与 source_build.source_tarball_asset 以完成本机固件绑定与 XnuPrelink。"),
                    remediation: OPDL10n.s(en: "Please use an official release manifest built with `build_ota_manifest.py --mode prebuilt-unlinked`.", zh: "请使用 `build_ota_manifest.py --mode prebuilt-unlinked` 生成的官方发布清单。")
                ))
                return blockers
            }
            if let verifyPrebuilt = prebuiltBuilderVerifier {
                let bCheck = verifyPrebuilt(pb)
                if !bCheck.ready {
                    blockers.append(OPDGateBlocker(
                        code: .builderNotReady,
                        title: OPDL10n.s(en: "Local prebuilt-link environment is not ready yet", zh: "本机预构建链接环境尚未就绪"),
                        detail: bCheck.detail.isEmpty ? OPDL10n.s(en: "This version uses compliance-audited unlinked prebuilt objects with local XnuPrelink; the local workspace must be initialized first.", zh: "本版本采用合规未链接预构建目标文件与本地 XnuPrelink，需先初始化本机工作区。") : bCheck.detail,
                        remediation: bCheck.remediation.isEmpty
                            ? OPDL10n.s(en: "Run `sudo opd-updater init-builder` on the tablet terminal to initialize the local UniXNU workspace and firmware cache (only once).", zh: "在平板终端运行 `sudo opd-updater init-builder` 初始化本地 UniXNU 工作区与固件缓存（仅需一次）。")
                            : bCheck.remediation
                    ))
                }
            }
        } else if !ossOnly, let sb = manifest.sourceBuild, let verifyBuilder = builderVerifier {
            let bCheck = verifyBuilder(sb)
            if !bCheck.ready {
                blockers.append(OPDGateBlocker(
                    code: .builderNotReady,
                    title: OPDL10n.s(en: "Native compliance build environment is not ready yet", zh: "本机合规构建环境尚未就绪"),
                    detail: bCheck.detail.isEmpty ? OPDL10n.s(en: "This version uses open-source code to build the OTA natively and incrementally; the local workspace must be initialized first.", zh: "本版本采用开源源码本机增量编译 OTA，需先初始化本机工作区。") : bCheck.detail,
                    remediation: bCheck.remediation.isEmpty
                        ? OPDL10n.s(en: "Run `sudo opd-updater init-builder` on the tablet terminal to initialize the local UniXNU workspace and firmware cache (only once).", zh: "在平板终端运行 `sudo opd-updater init-builder` 初始化本地 UniXNU 工作区与固件缓存（仅需一次）。")
                        : bCheck.remediation
                ))
            }
        }

        return blockers
    }
}

// MARK: - Component-Level Differential Planner

public enum OPDDiffPlanner {
    public static func plan(
        manifest: OPDOtaManifest,
        installedEspHashes: [String: String],
        installedCompanionHashes: [String: String],
        ossOnly: Bool = false,
        includeComponents: Bool = true
    ) -> OPDDiffPlan {
        var items: [OPDDiffPlanItem] = []
        var total: UInt64 = 0
        var download: UInt64 = 0
        var reused: UInt64 = 0
        var skipped = 0

        if !ossOnly, let pb = manifest.prebuiltUnlinked, !pb.kernelObjsAsset.isEmpty {
            total &+= pb.kernelObjsSize
            download &+= pb.kernelObjsSize
            items.append(OPDDiffPlanItem(
                id: "prebuilt-kernel-objs",
                kind: "prebuilt",
                assetName: pb.kernelObjsAsset,
                espRelpath: "builder/prebuilt",
                size: pb.kernelObjsSize,
                sha256: pb.kernelObjsSha256.lowercased(),
                action: "download"
            ))
            if !pb.manifestAsset.isEmpty {
                total &+= pb.manifestSize
                download &+= pb.manifestSize
                items.append(OPDDiffPlanItem(
                    id: "prebuilt-manifest",
                    kind: "prebuilt",
                    assetName: pb.manifestAsset,
                    espRelpath: "builder/prebuilt",
                    size: pb.manifestSize,
                    sha256: pb.manifestSha256.lowercased(),
                    action: "download"
                ))
            }
        }

        if !ossOnly, let sb = manifest.sourceBuild, !sb.sourceTarballAsset.isEmpty {
            total &+= sb.sourceTarballSize
            download &+= sb.sourceTarballSize
            items.append(OPDDiffPlanItem(
                id: "source-tarball",
                kind: "source",
                assetName: sb.sourceTarballAsset,
                espRelpath: "builder/src",
                size: sb.sourceTarballSize,
                sha256: sb.sourceTarballSha256.lowercased(),
                action: "download"
            ))
        }

        if includeComponents {
            for comp in manifest.components {
                total &+= comp.size
                let want = comp.sha256.lowercased()
                // Check if current `next` or `stable` slot on ESP already has an identical copy.
                let nextHash = installedEspHashes[comp.espRelpath]?.lowercased()
                let stableHash = installedEspHashes[comp.stableRelpath]?.lowercased()
                if nextHash == want || stableHash == want {
                    reused &+= comp.size
                    skipped += 1
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "reuse_local"
                    ))
                } else {
                    download &+= comp.size
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "download"
                    ))
                }
            }
        }

        for app in manifest.companions {
            total &+= app.size
            let want = app.sha256.lowercased()
            let cur = installedCompanionHashes[app.id]?.lowercased()
            if cur == want && (ossOnly || (manifest.sourceBuild == nil && manifest.prebuiltUnlinked == nil) || app.id != "OPDCamera") {
                reused &+= app.size
                skipped += 1
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "skip_installed"
                ))
            } else {
                download &+= app.size
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "download"
                ))
            }
        }

        return OPDDiffPlan(
            items: items,
            totalBytes: total,
            downloadBytes: download,
            reusedBytes: reused,
            skippedCount: skipped
        )
    }
}

// MARK: - Dual-Slot unixnu.toml Safe Surgical Patcher

enum OPDDuoBarSlot: String, Codable, Sendable {
    case stable, next

    init?(boot: String, guardInfo: OPDBootGuardInfo, defaultEntry: String = "") {
        guard boot == "esp", guardInfo.sdamOk else { return nil }
        if !guardInfo.raw.isEmpty {
            let tokens = guardInfo.raw.split(whereSeparator: \.isWhitespace)
            for field in ["sdam", "state", "slot"] {
                let values = tokens.filter { $0.hasPrefix(field + "=") }
                guard values.count == 1, let value = values.first, value.count > field.count + 1 else { return nil }
            }
        }
        // A manual choice or fallback takes precedence over the configured default.
        if guardInfo.state == "valid" {
            self.init(rawValue: guardInfo.slot)
            return
        }
        // Promotion and rollback both select Stable and clear Boot Guard before returning.
        guard guardInfo.state == "empty", guardInfo.slot == "none",
              defaultEntry == "macos-stable" else { return nil }
        self = .stable
    }
}

enum OPDESPMountLookup {
    enum Failure: Error { case invalidListing }

    static func path(for dev: String, required: Bool, listing: () throws -> String) throws -> String? {
        let output: String
        do { output = try listing() }
        catch {
            if required { throw error }
            return nil
        }
        if required && !output.contains(" on /") { throw Failure.invalidListing }
        for line in output.split(whereSeparator: \.isNewline) {
            // Match the complete device token even if the rest of its row was truncated.
            guard let device = line.split(maxSplits: 1, whereSeparator: \.isWhitespace).first,
                  device == dev else { continue }
            let prefix = dev + " on "
            guard line.hasPrefix(prefix + "/"), line.hasSuffix(")"),
                  let end = line.range(of: " (", options: .backwards),
                  line.distance(from: line.startIndex, to: end.lowerBound) > prefix.count else {
                if required { throw Failure.invalidListing }
                continue
            }
            return String(line[..<end.lowerBound].dropFirst(prefix.count))
        }
        return nil
    }
}

enum OPDEspLeaseRelock {
    // A verified write is durable even if revoking the lease fails. Retry the
    // revocation once, then record the write before reporting any relock error.
    static func finish(
        verificationError: Error?,
        relock: () -> Int32,
        onVerifiedWrite: () throws -> Void,
        makeLeaseError: (String) -> Error
    ) throws {
        let rc = relock()
        var relockFailure: String?
        if rc != 0 {
            let retry = relock()
            let result = retry == 0 ? "retry succeeded" : "retry errno=\(retry)"
            relockFailure = "relock errno=\(rc), \(result)"
        }
        do {
            if let verificationError { throw verificationError }
            try onVerifiedWrite()
        } catch {
            guard let relockFailure else { throw error }
            throw makeLeaseError("\(relockFailure). \(error.localizedDescription)")
        }
        if let relockFailure {
            throw makeLeaseError("write verified, \(relockFailure)")
        }
    }

    // Route mount failures through the same relock retry and error reporting path
    // instead of letting a defer silently discard revocation failures.
    static func runMounted<T>(
        writable: Bool,
        mount: () throws -> Void,
        relock: () -> Int32,
        makeLeaseError: (String) -> Error,
        body: () throws -> T
    ) throws -> T {
        do {
            try mount()
        } catch {
            if writable {
                try finish(
                    verificationError: error,
                    relock: relock,
                    onVerifiedWrite: {},
                    makeLeaseError: makeLeaseError
                )
            }
            throw error
        }
        return try body()
    }
}

struct OPDDuoBarChange: Sendable {
    let enabled: Bool
    let slot: OPDDuoBarSlot
    let deadline: TimeInterval

    func permits(_ current: OPDDuoBarSlot, now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> Bool {
        slot == current && deadline > now && deadline - now <= 30
    }
}

struct OPDDuoBarStatus: Codable, Equatable, Sendable {
    let slot: OPDDuoBarSlot
    let enabled: Bool
    let active: Bool

    // A missing field identifies a daemon that cannot enforce slot-bound writes.
    var checkedWrites: Bool? = true
    var needsRestart: Bool { enabled != active }
}

public enum OPDUnixnuTomlError: Error, LocalizedError, Equatable {
    case missingBootSection
    case missingEntry(String)
    case missingArgsLine(String)
    case ambiguousEntry(String)
    case argsTooLong
    case nonPlainBootArgs
    case dataReset

    public var errorDescription: String? {
        switch self {
        case .argsTooLong: return "Boot arguments exceed the DarwinBoot command line limit"
        case .ambiguousEntry(let id): return "Ambiguous unixnu.toml entry: \(id)"
        case .nonPlainBootArgs: return "Expected plain, unescaped XNU boot arguments for upgrade"
        case .dataReset: return "Refusing data-reset during upgrade: it can erase SHNGDATA. Use a non-install image."
        case .missingBootSection: return "unixnu.toml missing [boot] section"
        case .missingEntry(let id): return "unixnu.toml missing [[entry]] with id = \"\(id)\""
        case .missingArgsLine(let id): return "unixnu.toml entry \"\(id)\" missing args = \"...\""
        }
    }
}

public struct OPDParsedUnixnuToml: Equatable, Sendable {
    public var defaultEntry: String = ""
    public var fallbackEntry: String = ""
    public var maxFailures: Int = 0
    public var bootGuardPlatform: String = ""
    public var entryArgs: [String: String] = [:]
    public var entryPaths: [String: String] = [:]
}

public enum OPDUnixnuToml {
    static func validateUpgradeArgs(_ args: String) throws {
        // UniXNU emits plain tokens but decodes TOML escapes before boot.
        let invalid = CharacterSet(charactersIn: "\"\\\0").union(.newlines)
        guard args.rangeOfCharacter(from: invalid) == nil else { throw OPDUnixnuTomlError.nonPlainBootArgs }
        // RamBlock discards Data for 1 and 2. XNU accepts bare keys and alternate radices.
        for token in args.components(separatedBy: .whitespaces) where token != "data-reset=0" {
            if token == "data-reset" || token.hasPrefix("data-reset=") {
                throw OPDUnixnuTomlError.dataReset
            }
        }
    }

    private static func unquote(_ raw: String) -> String {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.count >= 2 && (s.first == "\"" || s.first == "'") && s.last == s.first {
            return String(s.dropFirst().dropLast())
        }
        return s
    }

    private static func splitKeyVal(_ line: String) -> (String, String)? {
        let s = line.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty || s.hasPrefix("#") || s.hasPrefix("[") { return nil }
        guard let eq = s.firstIndex(of: "=") else { return nil }
        let k = s[..<eq].trimmingCharacters(in: .whitespaces)
        let v = s[s.index(after: eq)...].trimmingCharacters(in: .whitespaces)
        return (k, v)
    }

    public static func parse(_ text: String) -> OPDParsedUnixnuToml {
        var res = OPDParsedUnixnuToml()
        var section = ""
        var curEntryId = ""
        var curArgs: String? = nil
        var curPath: String? = nil

        func flushEntry() {
            if !curEntryId.isEmpty {
                if let a = curArgs { res.entryArgs[curEntryId] = a }
                if let p = curPath { res.entryPaths[curEntryId] = p }
            }
            curEntryId = ""
            curArgs = nil
            curPath = nil
        }

        for rawLine in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            let s = rawLine.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if section == "[[entry]]" { flushEntry() }
                section = s
                continue
            }
            guard let (k, v) = splitKeyVal(s) else { continue }
            if section == "[boot]" {
                switch k {
                case "default":             res.defaultEntry = unquote(v)
                case "fallback":            res.fallbackEntry = unquote(v)
                case "max_failures":        res.maxFailures = Int(v) ?? 0
                case "boot_guard_platform": res.bootGuardPlatform = unquote(v)
                default: break
                }
            } else if section == "[[entry]]" {
                switch k {
                case "id":   curEntryId = unquote(v)
                case "args": curArgs = unquote(v)
                case "path": curPath = unquote(v)
                default: break
                }
            }
        }
        if section == "[[entry]]" { flushEntry() }
        return res
    }

    private static func isDuoBarToken(_ token: Substring) -> Bool {
        token == "duo-bar-px" || token.hasPrefix("duo-bar-px=")
    }

    static func duoBarPixels(in args: String) -> Int? {
        // Mirror sanitizeDuoBarPx in Opd2515DuoBarProto.h, including the 1 MiB buffer limit.
        guard let token = args.split(whereSeparator: \.isWhitespace).last(where: isDuoBarToken) else { return nil }
        let value = token.dropFirst("duo-bar-px=".count).lowercased()
        let px: Int?
        if value.hasPrefix("0x") { px = Int(value.dropFirst(2), radix: 16) }
        else if value.hasPrefix("0b") { px = Int(value.dropFirst(2), radix: 2) }
        else { px = Int(value, radix: value.hasPrefix("0") ? 8 : 10) }
        guard let px, (64...152).contains(px), px.isMultiple(of: 8) else { return nil }
        return px
    }

    private static func withDuoBarPixels(_ pixels: Int?, in args: String) throws -> String {
        try validateUpgradeArgs(args)
        var result = ""
        var start = args.startIndex
        for token in args.split(whereSeparator: \.isWhitespace) where isDuoBarToken(token) {
            var end = token.startIndex
            if end > start { end = args.index(before: end) }
            result += args[start..<end]
            start = token.endIndex
        }
        result += args[start...]
        if start != args.startIndex { result = result.trimmingCharacters(in: .whitespaces) }
        if let pixels {
            if !result.isEmpty { result += " " }
            result += "duo-bar-px=\(pixels)"
        }
        // An explicit zero keeps a previously non-empty Next entry promotable.
        if result.isEmpty && start != args.startIndex { result = "duo-bar-px=0" }
        // Leave room for the board's boot-time suffix and terminator.
        guard result.utf8.count < 1020 else { throw OPDUnixnuTomlError.argsTooLong }
        return result
    }

    // Keep the original String indices so a toggle can replace only the quoted value,
    // without rewriting [boot], comments, line endings, or the other slot.
    static func entryArgs(in text: String, id: String) throws -> Substring {
        var inEntry = false
        var entryID: Substring?
        var argsLines: [Substring] = []
        var match: Substring?

        func plainValue(_ line: Substring, key: String) throws -> Substring {
            let delimiter: Character = line.first(where: { $0 == "\"" || $0 == "'" }) ?? "\""
            let fields = line.split(separator: delimiter, maxSplits: 2, omittingEmptySubsequences: false)
            guard fields.count == 3, fields[0].filter({ !$0.isWhitespace }) == key + "=" else {
                throw OPDUnixnuTomlError.nonPlainBootArgs
            }
            let suffix = fields[2].drop(while: \.isWhitespace)
            guard (suffix.isEmpty || suffix.hasPrefix("#")), !fields[1].contains("\\") else {
                throw OPDUnixnuTomlError.nonPlainBootArgs
            }
            return fields[1]
        }

        func finishEntry() throws {
            if let entryID, entryID == id {
                guard match == nil else { throw OPDUnixnuTomlError.ambiguousEntry(id) }
                guard let line = argsLines.first else { throw OPDUnixnuTomlError.missingArgsLine(id) }
                guard argsLines.count == 1 else { throw OPDUnixnuTomlError.ambiguousEntry(id) }
                match = try plainValue(line, key: "args")
            }
            entryID = nil
            argsLines.removeAll(keepingCapacity: true)
        }

        for line in text.split(whereSeparator: \.isNewline) {
            let s = line.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                try finishEntry()
                inEntry = s.prefix(while: { $0 != "#" }).trimmingCharacters(in: .whitespaces) == "[[entry]]"
                continue
            }
            guard inEntry, let (key, _) = splitKeyVal(s), key == "id" || key == "args" else { continue }
            if key == "id" {
                guard entryID == nil else { throw OPDUnixnuTomlError.ambiguousEntry(id) }
                entryID = try plainValue(line, key: key)
            } else {
                argsLines.append(line)
            }
        }
        try finishEntry()
        guard let match else { throw OPDUnixnuTomlError.missingEntry(id) }
        return match
    }

    static func duoBar(_ existing: String, slot: OPDDuoBarSlot, liveArgs: String,
                       enabled: Bool? = nil) throws -> (toml: String, status: OPDDuoBarStatus) {
        let args = try entryArgs(in: existing, id: "macos-\(slot.rawValue)")
        let saved = duoBarPixels(in: String(args))
        let live = duoBarPixels(in: liveArgs)
        let desired = enabled ?? (saved != nil)
        let status = OPDDuoBarStatus(slot: slot, enabled: desired, active: live != nil)
        guard enabled != nil else { return (existing, status) }
        let width = desired ? (saved ?? live ?? 120) : nil
        let updated = try withDuoBarPixels(width, in: String(args))
        return (existing.replacingCharacters(in: args.startIndex..<args.endIndex, with: updated), status)
    }

    // The panel split belongs to the destination slot, even when promoting Next into Stable.
    private static func patchKernel(_ existing: String, entryId: String, args: String) throws -> String {
        let current = try entryArgs(in: existing, id: entryId)
        let merged = try withDuoBarPixels(duoBarPixels(in: String(current)), in: args)
        let updated = existing.replacingCharacters(in: current.startIndex..<current.endIndex, with: merged)
        let patched = try patch(updated, defaultEntry: entryId)
        guard try entryArgs(in: patched, id: entryId) == merged else {
            throw OPDUnixnuTomlError.ambiguousEntry(entryId)
        }
        return patched
    }

    /// Updates `[boot]` (`default`, enforcing `fallback = "macos-stable"` & `max_failures = 2`)
    /// and optionally updates ONLY `args = "..."` for `targetEntryId`.
    /// Leaves every other `[[entry]]` (including `macos-stable` during stage-next) untouched.
    public static func patch(
        _ existing: String,
        defaultEntry: String,
        targetEntryId: String? = nil,
        newArgs: String? = nil,
        fallbackEntry: String = "macos-stable",
        maxFailures: Int = 2,
        bootGuardPlatform: String = "qcom-sm8845"
    ) throws -> String {
        if let newArgs { try validateUpgradeArgs(newArgs) }
        let eol = existing.contains("\r\n") ? "\r\n" : "\n"
        // The boot header and entries can have different line endings after an ESP edit.
        // Match parse() and entryArgs() so a key never consumes the following sections.
        let rawLines = existing.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline)
        var out: [String] = []
        out.reserveCapacity(rawLines.count + 5)

        var inBoot = false
        var sawBoot = false
        var wroteDefault = false
        var wroteFallback = false
        var wroteMaxFail = false
        var wroteBgPlatform = bootGuardPlatform.isEmpty

        var inEntry = false
        var matchedTarget = false
        var sawTargetEntry = (targetEntryId == nil)
        var replacedArgs = (targetEntryId == nil || newArgs == nil)

        func flushBootKeys() {
            if !wroteDefault {
                out.append("default = \"\(defaultEntry)\"")
                wroteDefault = true
            }
            if !wroteFallback {
                out.append("fallback = \"\(fallbackEntry)\"")
                wroteFallback = true
            }
            if !wroteMaxFail {
                out.append("max_failures = \(maxFailures)")
                wroteMaxFail = true
            }
            if !wroteBgPlatform {
                out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                wroteBgPlatform = true
            }
        }

        for rawLine in rawLines {
            let line = String(rawLine)
            let s = line.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if inBoot { flushBootKeys() }
                inBoot = (s == "[boot]")
                if inBoot { sawBoot = true }
                inEntry = (s == "[[entry]]")
                matchedTarget = false
                out.append(line)
                continue
            }

            if inBoot, let (k, _) = splitKeyVal(s) {
                switch k {
                case "default":
                    out.append("default = \"\(defaultEntry)\"")
                    wroteDefault = true
                    continue
                case "fallback":
                    out.append("fallback = \"\(fallbackEntry)\"")
                    wroteFallback = true
                    continue
                case "max_failures":
                    out.append("max_failures = \(maxFailures)")
                    wroteMaxFail = true
                    continue
                case "boot_guard_platform":
                    if !bootGuardPlatform.isEmpty {
                        out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                        wroteBgPlatform = true
                        continue
                    }
                default:
                    break
                }
            }

            if inEntry, let wantId = targetEntryId, let (k, v) = splitKeyVal(s) {
                if k == "id" && unquote(v) == wantId {
                    matchedTarget = true
                    sawTargetEntry = true
                    out.append(line)
                    continue
                }
                if matchedTarget && k == "args", let argsVal = newArgs, !replacedArgs {
                    out.append("args = \"\(argsVal)\"")
                    replacedArgs = true
                    continue
                }
            }

            out.append(line)
        }

        if inBoot { flushBootKeys() }
        if !sawBoot { throw OPDUnixnuTomlError.missingBootSection }
        if let wantId = targetEntryId {
            if !sawTargetEntry { throw OPDUnixnuTomlError.missingEntry(wantId) }
            if newArgs != nil && !replacedArgs { throw OPDUnixnuTomlError.missingArgsLine(wantId) }
        }
        return out.joined(separator: eol)
    }

    public static func patchForStageNext(_ existing: String, nextArgs: String) throws -> String {
        try patchKernel(existing, entryId: "macos-next", args: nextArgs)
    }

    public static func patchForPromoteStable(_ existing: String, stableArgs: String) throws -> String {
        try patchKernel(existing, entryId: "macos-stable", args: stableArgs)
    }

    public static func patchForRollback(_ existing: String) throws -> String {
        try patch(existing, defaultEntry: "macos-stable", targetEntryId: nil, newArgs: nil)
    }
}

// MARK: - Deferred Two-Stage Companion Commit State Machine

public enum OPDCommitDecision: Equatable, Sendable {
    case noPending
    case commitNow
    case deferUntilTargetBoot
    case completePromotion
    case recordRollbackAndKeepOld(reason: String)
    case restoreSnapshotOnStableRollback(reason: String)

    public static func evaluate(
        pending: OPDPendingCommitRecord?,
        buildInfo: OPDBuildInfo,
        bootGuard: OPDBootGuardInfo,
        rollbackSnapshot: OPDCompanionRollbackSnapshot? = nil,
        pendingPromotion: OPDPendingPromotionRecord? = nil,
        stagedDuringCurrentBoot: Bool = false
    ) -> OPDCommitDecision {
        // Only the slot actually booted from the ESP can select a companion suite.
        // A configured default or a Boot Guard record left over on RAMDisk cannot.
        guard let slot = OPDDuoBarSlot(boot: buildInfo.boot, guardInfo: bootGuard) else {
            return (pending == nil && pendingPromotion == nil) ? .noPending : .deferUntilTargetBoot
        }
        if slot == .stable, let promo = pendingPromotion {
            if promo.matchesRunningKernel(buildInfo) {
                return .completePromotion
            }
            if pending == nil {
                if let snap = rollbackSnapshot,
                   promo.confirmsPreviousStable(buildInfo, snapshot: snap) {
                    if bootGuard.tripped {
                        return .restoreSnapshotOnStableRollback(
                            reason: OPDL10n.s(en: "Canary kernel \(snap.targetRelease) failed health confirmation (\(bootGuard.fails) failures); Boot Guard automatically rolled back to the stable slot and restored the previous companion suite.", zh: "试飞内核 \(snap.targetRelease) 未通过健康确认（失败 \(bootGuard.fails) 次），Boot Guard 已自动回退至稳定槽位并还原旧版随行套件。")
                        )
                    }
                    if !bootGuard.pending {
                        return .restoreSnapshotOnStableRollback(
                            reason: OPDL10n.s(en: "Booted back into the stable slot (\(buildInfo.release)) before promoting \(snap.targetRelease); previous stable companion suite has been restored.", zh: "在升格 \(snap.targetRelease) 前已回退启动至稳定槽位（\(buildInfo.release)），已自动还原稳定槽位随行套件。")
                        )
                    }
                }
                return .deferUntilTargetBoot
            }
            if let snap = rollbackSnapshot, !promo.confirmsPreviousStable(buildInfo, snapshot: snap) {
                return .deferUntilTargetBoot
            }
        }
        // Restarting the daemon cannot prove a reboot, even if the staged kernel
        // shares the running revision. Do not let this override .completePromotion.
        if pending != nil && stagedDuringCurrentBoot {
            return .deferUntilTargetBoot
        }
        guard let p = pending else {
            if let snap = rollbackSnapshot, slot == .stable {
                if bootGuard.tripped {
                    return .restoreSnapshotOnStableRollback(
                        reason: OPDL10n.s(en: "Canary kernel \(snap.targetRelease) failed health confirmation (\(bootGuard.fails) failures); Boot Guard automatically rolled back to the stable slot and restored the previous companion suite.", zh: "试飞内核 \(snap.targetRelease) 未通过健康确认（失败 \(bootGuard.fails) 次），Boot Guard 已自动回退至稳定槽位并还原旧版随行套件。")
                    )
                }
                if !bootGuard.pending {
                    return .restoreSnapshotOnStableRollback(
                        reason: OPDL10n.s(en: "Booted back into the stable slot (\(buildInfo.release)) before promoting \(snap.targetRelease); previous stable companion suite has been restored.", zh: "在升格 \(snap.targetRelease) 前已回退启动至稳定槽位（\(buildInfo.release)），已自动还原稳定槽位随行套件。")
                    )
                }
            }
            return .noPending
        }
        if slot == .next {
            let releaseMatch = !p.release.isEmpty && buildInfo.release == p.release
            let gitMatch = p.gitSha.isEmpty || buildInfo.git.hasPrefix(p.gitSha) || p.gitSha.hasPrefix(buildInfo.git)
            return releaseMatch && gitMatch && !bootGuard.tripped ? .commitNow : .deferUntilTargetBoot
        }
        if bootGuard.tripped {
            return .recordRollbackAndKeepOld(
                reason: OPDL10n.s(en: "New kernel \(p.release) failed to boot \(bootGuard.fails) consecutive times; Boot Guard automatically rolled back to the stable slot and kept the previous companion suite.", zh: "新内核 \(p.release) 连续启动失败 \(bootGuard.fails) 次，Boot Guard 已自动回退至稳定槽位，旧版随行套件已保留。")
            )
        }
        if !bootGuard.pending {
            return .recordRollbackAndKeepOld(
                reason: OPDL10n.s(en: "Currently rolled back to the stable slot (\(buildInfo.release)); the target kernel \(p.release) was not selected, and the previous companion kit was kept.", zh: "当前已回退至稳定槽位（\(buildInfo.release)），未切换到目标内核 \(p.release)，旧版随行套件已保留。")
            )
        }
        return .deferUntilTargetBoot
    }
}

// MARK: - GitHub Releases Rate-Limit Diagnostics & Direct Download Helpers

public struct OPDGitHubRateLimitInfo: Equatable, Sendable {
    public let statusCode: Int
    public let limit: Int?
    public let remaining: Int?
    public let used: Int?
    public let resetEpoch: TimeInterval?
    public let retryAfterSeconds: Int?
    public let resource: String?
    public let url: String

    public init(
        statusCode: Int,
        limit: Int? = nil,
        remaining: Int? = nil,
        used: Int? = nil,
        resetEpoch: TimeInterval? = nil,
        retryAfterSeconds: Int? = nil,
        resource: String? = nil,
        url: String = ""
    ) {
        self.statusCode = statusCode
        self.limit = limit
        self.remaining = remaining
        self.used = used
        self.resetEpoch = resetEpoch
        self.retryAfterSeconds = retryAfterSeconds
        self.resource = resource
        self.url = url
    }

    public func formattedMessage(nowEpoch: TimeInterval = Date().timeIntervalSince1970) -> String {
        var quotaParts: [String] = []
        if let rem = remaining, let lim = limit {
            quotaParts.append("剩余配额 \(rem)/\(lim)")
        } else if let rem = remaining {
            quotaParts.append("剩余配额 \(rem)")
        }
        if let res = resource, !res.isEmpty {
            quotaParts.append("resource=\(res)")
        }
        if let reset = resetEpoch {
            let delta = max(0, Int(ceil(reset - nowEpoch)))
            let mins = max(1, (delta + 59) / 60)
            let fmt = DateFormatter()
            fmt.locale = Locale(identifier: "en_US_POSIX")
            fmt.timeZone = TimeZone(secondsFromGMT: 0)
            fmt.dateFormat = "HH:mm:ss'Z'"
            let utcStr = fmt.string(from: Date(timeIntervalSince1970: reset))
            quotaParts.append("约 \(mins) 分钟后重置（UTC \(utcStr)）")
        } else if let retryAfter = retryAfterSeconds, retryAfter > 0 {
            quotaParts.append("建议等待 \(retryAfter) 秒后重试")
        }

        let quotaSummary = quotaParts.isEmpty ? "" : "（\(quotaParts.joined(separator: "，"))）"
        return "GitHub API 匿名请求触发限流 HTTP \(statusCode)\(quotaSummary)。" +
            "可选绕过方式：" +
            "1) 设置环境变量 OPD_GITHUB_TOKEN（或 GITHUB_TOKEN）提升限额；" +
            "2) 使用 --release <tag>（如 --release v0.5.2）直连 Release 下载地址跳过 API 查询；" +
            "3) 使用 --local <boot.img|.opdpkg> 离线写入双槽。"
    }
}

public enum OPDGitHubReleaseHelper {
    public static func apiHeaders(env: [String: String]) -> [String: String] {
        var headers: [String: String] = [
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
        ]
        let rawToken = env["OPD_GITHUB_TOKEN"] ?? env["GITHUB_TOKEN"] ?? ""
        let token = rawToken.trimmingCharacters(in: .whitespacesAndNewlines)
        if !token.isEmpty {
            headers["Authorization"] = "Bearer \(token)"
        }
        return headers
    }

    public static func parseRateLimit(
        statusCode: Int,
        headers: [String: String],
        body: Data?,
        url: String
    ) -> OPDGitHubRateLimitInfo? {
        guard statusCode == 403 || statusCode == 429 else { return nil }
        var lower: [String: String] = [:]
        lower.reserveCapacity(headers.count)
        for (k, v) in headers {
            lower[k.lowercased()] = v.trimmingCharacters(in: .whitespacesAndNewlines)
        }

        let limit = lower["x-ratelimit-limit"].flatMap(Int.init)
        let remaining = lower["x-ratelimit-remaining"].flatMap(Int.init)
        let used = lower["x-ratelimit-used"].flatMap(Int.init)
        let resetEpoch = lower["x-ratelimit-reset"].flatMap(Double.init)
        let retryAfter = lower["retry-after"].flatMap(Int.init)
        let resource = lower["x-ratelimit-resource"]
        let bodyLower = body.flatMap { String(data: $0, encoding: .utf8) }?.lowercased() ?? ""

        let isRateLimited =
            statusCode == 429 ||
            remaining == 0 ||
            bodyLower.contains("rate limit exceeded") ||
            bodyLower.contains("secondary rate limit")
        guard isRateLimited else { return nil }

        return OPDGitHubRateLimitInfo(
            statusCode: statusCode,
            limit: limit,
            remaining: remaining,
            used: used,
            resetEpoch: resetEpoch,
            retryAfterSeconds: retryAfter,
            resource: resource,
            url: url
        )
    }

    public static func isValidReleaseTag(_ tag: String) -> Bool {
        let trimmed = tag.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed == tag else { return false }
        if trimmed.contains("..") || trimmed.contains("/") || trimmed.contains("\\") ||
            trimmed.contains("?") || trimmed.contains("#") {
            return false
        }
        for scalar in trimmed.unicodeScalars {
            if CharacterSet.whitespacesAndNewlines.contains(scalar) || CharacterSet.controlCharacters.contains(scalar) {
                return false
            }
        }
        return true
    }

    public static func isValidAssetName(_ name: String) -> Bool {
        guard !name.isEmpty else { return false }
        if name.contains("..") || name.contains("/") || name.contains("\\") ||
            name.contains("?") || name.contains("#") {
            return false
        }
        return true
    }

    public static func directDownloadURL(
        repo: String = OPDUpdaterConstants.githubRepo,
        tag: String,
        assetName: String
    ) -> String? {
        guard isValidReleaseTag(tag), isValidAssetName(assetName) else { return nil }
        guard let encTag = tag.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed),
              let encAsset = assetName.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) else {
            return nil
        }
        return "https://github.com/\(repo)/releases/download/\(encTag)/\(encAsset)"
    }

    public static func latestReleaseWebURL(repo: String = OPDUpdaterConstants.githubRepo) -> String {
        "https://github.com/\(repo)/releases/latest"
    }

    public static func parseTagFromReleaseWebURL(_ urlString: String) -> String? {
        guard let url = URL(string: urlString),
              let comps = URLComponents(url: url, resolvingAgainstBaseURL: false) else {
            return nil
        }
        let parts = comps.path.split(separator: "/").map(String.init)
        guard parts.count >= 5,
              parts[parts.count - 3] == "releases",
              parts[parts.count - 2] == "tag" else {
            return nil
        }
        let tag = parts[parts.count - 1]
        return isValidReleaseTag(tag) ? tag : nil
    }

    public static func buildDirectAssetURLs(
        repo: String = OPDUpdaterConstants.githubRepo,
        tag: String,
        manifest: OPDOtaManifest
    ) -> [String: String] {
        guard isValidReleaseTag(tag) else { return [:] }
        var urls: [String: String] = [:]
        var names: [String] = ["manifest.json", "manifest.json.sig"]
        names.append(contentsOf: manifest.components.map(\.assetName))
        names.append(contentsOf: manifest.companions.map(\.assetName))
        if let sb = manifest.sourceBuild, !sb.sourceTarballAsset.isEmpty {
            names.append(sb.sourceTarballAsset)
        }
        if let pb = manifest.prebuiltUnlinked {
            if !pb.kernelObjsAsset.isEmpty { names.append(pb.kernelObjsAsset) }
            if !pb.manifestAsset.isEmpty { names.append(pb.manifestAsset) }
            if !pb.bootAsset.isEmpty { names.append(pb.bootAsset) }
        }
        for name in names {
            if let u = directDownloadURL(repo: repo, tag: tag, assetName: name) {
                urls[name] = u
            }
        }
        return urls
    }
}

// MARK: - Git `main` Early-Adopter Channel Helpers (Zero Cloud Secrets)

public enum OPDGitMainHelper {
    public static let sourceKind = "github_git_main"
    public static let defaultBranch = "main"

    public static func isOnlineSource(_ source: String) -> Bool {
        source == "github_releases" || source == sourceKind
    }

    public static func isValidCommitSha(_ sha: String) -> Bool {
        guard sha.count == 40 else { return false }
        for scalar in sha.unicodeScalars {
            let v = scalar.value
            let isDigit = (v >= 0x30 && v <= 0x39)
            let isLowerHex = (v >= 0x61 && v <= 0x66)
            if !isDigit && !isLowerHex { return false }
        }
        return true
    }

    public static func isValidShortOrFullCommitSha(_ sha: String) -> Bool {
        guard sha.count >= 7 && sha.count <= 40 else { return false }
        for scalar in sha.unicodeScalars {
            let v = scalar.value
            let isDigit = (v >= 0x30 && v <= 0x39)
            let isLowerHex = (v >= 0x61 && v <= 0x66)
            if !isDigit && !isLowerHex { return false }
        }
        return true
    }

    public static func isValidSha256(_ sha: String) -> Bool {
        guard sha.count == 64 else { return false }
        for scalar in sha.unicodeScalars {
            let v = scalar.value
            let isDigit = (v >= 0x30 && v <= 0x39)
            let isLowerHex = (v >= 0x61 && v <= 0x66)
            if !isDigit && !isLowerHex { return false }
        }
        return true
    }

    /// Normalize a prerelease target ref for Git `main` tracking.
    /// Returns "main" or a strict 40-char lowercase hex commit SHA, or nil when the caller
    /// explicitly asked for a GitHub Release tag such as "v0.5.4-rc1".
    public static func normalizeGitMainRef(_ ref: String?) -> String? {
        guard let raw = ref?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else {
            return defaultBranch
        }
        let lower = raw.lowercased()
        if lower == "main" || lower == "git-main" || lower == "refs/heads/main" {
            return defaultBranch
        }
        if isValidCommitSha(lower) {
            return lower
        }
        if lower.hasPrefix("git-") {
            let suffix = String(lower.dropFirst(4))
            if isValidCommitSha(suffix) {
                return suffix
            }
        }
        return nil
    }

    public static func infoRefsURL(repo: String = OPDUpdaterConstants.githubRepo) -> String {
        "https://github.com/\(repo).git/info/refs?service=git-upload-pack"
    }

    /// Parse Git Smart HTTP `info/refs?service=git-upload-pack` pkt-line response and
    /// extract the 40-hex commit SHA for `refName` (default `refs/heads/main`).
    public static func parseGitUploadPackRef(_ data: Data, refName: String = "refs/heads/main") -> String? {
        let bytes = [UInt8](data)
        var pos = 0
        while pos + 4 <= bytes.count {
            let lenSlice = bytes[pos..<(pos + 4)]
            let isStrictHex = lenSlice.allSatisfy { b in
                (b >= UInt8(ascii: "0") && b <= UInt8(ascii: "9")) ||
                (b >= UInt8(ascii: "a") && b <= UInt8(ascii: "f")) ||
                (b >= UInt8(ascii: "A") && b <= UInt8(ascii: "F"))
            }
            guard isStrictHex,
                  let lenStr = String(bytes: lenSlice, encoding: .ascii),
                  let pktLen = Int(lenStr, radix: 16) else {
                return nil
            }
            if pktLen == 0 {
                pos += 4
                continue
            }
            guard pktLen >= 4, pos + pktLen <= bytes.count else {
                return nil
            }
            let payloadBytes = Array(bytes[(pos + 4)..<(pos + pktLen)])
            pos += pktLen
            // Strip optional NUL-delimited capabilities suffix on the first advertisement line
            let cleanBytes: [UInt8]
            if let nulIdx = payloadBytes.firstIndex(of: 0) {
                cleanBytes = Array(payloadBytes[..<nulIdx])
            } else {
                cleanBytes = payloadBytes
            }
            guard var line = String(bytes: cleanBytes, encoding: .utf8) else { continue }
            while line.hasSuffix("\n") || line.hasSuffix("\r") { line.removeLast() }
            if line.hasPrefix("#") { continue }
            let parts = line.split(separator: " ", maxSplits: 1, omittingEmptySubsequences: true)
            guard parts.count == 2 else { continue }
            let sha = String(parts[0]).lowercased()
            let name = String(parts[1])
            if name == refName && isValidCommitSha(sha) {
                return sha
            }
        }
        return nil
    }

    /// Extract 7..40-hex `UNIXNU_COMMIT` from `scripts/setup_build.sh`.
    public static func parseUnixnuCommit(fromSetupBuild content: String) -> String {
        for rawLine in content.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line.isEmpty || line.hasPrefix("#") { continue }
            guard line.hasPrefix("UNIXNU_COMMIT=") else { continue }
            var val = String(line.dropFirst("UNIXNU_COMMIT=".count))
            if let hashIdx = val.firstIndex(of: "#") {
                val = String(val[..<hashIdx])
            }
            val = val.trimmingCharacters(in: .whitespacesAndNewlines)
            if (val.hasPrefix("\"") && val.hasSuffix("\"")) || (val.hasPrefix("'") && val.hasSuffix("'")) {
                if val.count >= 2 {
                    val = String(val.dropFirst().dropLast())
                }
            }
            let lower = val.lowercased()
            if isValidShortOrFullCommitSha(lower) {
                return lower
            }
        }
        return ""
    }

    /// Parse `releases/SHA256SUMS.txt` (`<64-hex>  <relpath>`) into a relpath -> lowercase sha256 map.
    public static func parseReleaseChecksums(_ content: String) -> [String: String] {
        var result: [String: String] = [:]
        for rawLine in content.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line.isEmpty || line.hasPrefix("#") { continue }
            let parts = line.split(maxSplits: 1, omittingEmptySubsequences: true, whereSeparator: { $0 == " " || $0 == "\t" })
            guard parts.count == 2 else { continue }
            let sha = String(parts[0]).lowercased()
            var rel = String(parts[1]).trimmingCharacters(in: .whitespaces)
            if rel.hasPrefix("*") { rel.removeFirst() }
            if rel.hasPrefix("./") { rel = String(rel.dropFirst(2)) }
            guard isValidSha256(sha),
                  !rel.isEmpty,
                  !rel.hasPrefix("/"),
                  !rel.contains(".."),
                  !rel.contains("\\") else {
                continue
            }
            result[rel] = sha
        }
        return result
    }

    public static func rawFileURL(
        repo: String = OPDUpdaterConstants.githubRepo,
        commit: String,
        relpath: String,
        baseOverride: String? = nil
    ) -> String? {
        let sha = commit.lowercased()
        guard isValidCommitSha(sha),
              !relpath.isEmpty,
              !relpath.hasPrefix("/"),
              !relpath.contains(".."),
              !relpath.contains("\\"),
              !relpath.contains("?"),
              !relpath.contains("#") else {
            return nil
        }
        if let custom = baseOverride?.trimmingCharacters(in: .whitespacesAndNewlines), !custom.isEmpty {
            let trimmed = custom.hasSuffix("/") ? String(custom.dropLast()) : custom
            return "\(trimmed)/\(sha)/\(relpath)"
        }
        return "https://raw.githubusercontent.com/\(repo)/\(sha)/\(relpath)"
    }

    public static func sourceArchiveURL(
        repo: String = OPDUpdaterConstants.githubRepo,
        commit: String,
        baseOverride: String? = nil
    ) -> String? {
        let sha = commit.lowercased()
        guard isValidCommitSha(sha) else { return nil }
        if let custom = baseOverride?.trimmingCharacters(in: .whitespacesAndNewlines), !custom.isEmpty {
            let trimmed = custom.hasSuffix("/") ? String(custom.dropLast()) : custom
            return "\(trimmed)/\(sha).tar.gz"
        }
        return "https://github.com/\(repo)/archive/\(sha).tar.gz"
    }

    private struct CompanionSpec {
        let id: String
        let bundleId: String
        let installPath: String
        let assetName: String
        let checksumKey: String
    }

    private static let canonicalCompanions: [CompanionSpec] = [
        CompanionSpec(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "OPDTouchControl.app.tar.zst", checksumKey: "companion/OPDTouchControl.app.tar.zst"),
        CompanionSpec(id: "OPDPenBridge", bundleId: "org.unixnu.opd-pen-bridge", installPath: "/Applications/OPDPenBridge.app", assetName: "OPDPenBridge-kit.tar.zst", checksumKey: "companion/OPDPenBridge-kit.tar.zst"),
        CompanionSpec(id: "OPDCamera", bundleId: "org.unixnu.opd-camera", installPath: "~/Library/OPDCamera/OPDCamera.systemextension", assetName: "OPDCamera-kit.tar.zst", checksumKey: "companion/OPDCamera-kit.tar.zst"),
        CompanionSpec(id: "OPDUnlock", bundleId: "org.unixnu.OPDUnlockPlugin", installPath: "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle", assetName: "OPDUnlock-kit.tar.zst", checksumKey: "companion/OPDUnlock-kit.tar.zst"),
        CompanionSpec(id: "opd-hw-check", bundleId: "opd-hw-check", installPath: "~/bin/opd-hw-check", assetName: "opd-hw-check.tar.zst", checksumKey: "companion/opd-hw-check.tar.zst"),
    ]

    /// Assemble a compliant `source_build` manifest targeting an immutable 40-hex `main` commit.
    /// Kernel payloads are compiled locally on-device into `macos-next`; EFI loaders and
    /// companion kits are pinned to `releases/SHA256SUMS.txt` at the same commit and
    /// remain strictly verified against Developer ID Team `NCZGHKR266`.
    public static func buildManifest(
        commit: String,
        publishedAt: String,
        commitMessage: String,
        unixnuCommit: String,
        checksums: [String: String],
        repo: String = OPDUpdaterConstants.githubRepo,
        rawBaseOverride: String? = nil,
        archiveBaseOverride: String? = nil
    ) -> (manifest: OPDOtaManifest, assetUrls: [String: String])? {
        let sha = commit.lowercased()
        guard isValidCommitSha(sha),
              let archiveURL = sourceArchiveURL(repo: repo, commit: sha, baseOverride: archiveBaseOverride) else {
            return nil
        }
        let shortSha = String(sha.prefix(8))
        let releaseName = "git-\(shortSha)"
        let srcAsset = "opd2515-\(releaseName)-src.tar.gz"
        var assetUrls: [String: String] = [srcAsset: archiveURL]

        var components: [OPDOtaComponent] = []
        let efiSpecs: [(id: String, espRel: String, asset: String, key: String)] = [
            ("UniXNU.efi", "UniXNU.efi", "opd2515-\(releaseName)-UniXNU.efi", "efi/UniXNU.efi"),
            ("DarwinBoot.efi", "Drivers/DarwinBoot.efi", "opd2515-\(releaseName)-DarwinBoot.efi", "efi/DarwinBoot.efi"),
        ]
        for efi in efiSpecs {
            if let digest = checksums[efi.key],
               let url = rawFileURL(repo: repo, commit: sha, relpath: "releases/\(efi.key)", baseOverride: rawBaseOverride) {
                components.append(OPDOtaComponent(
                    id: efi.id,
                    espRelpath: efi.espRel,
                    stableRelpath: efi.espRel,
                    assetName: efi.asset,
                    size: 0,
                    sha256: digest,
                    required: false
                ))
                assetUrls[efi.asset] = url
            }
        }

        var companions: [OPDOtaCompanion] = []
        for spec in canonicalCompanions {
            if let digest = checksums[spec.checksumKey],
               let url = rawFileURL(repo: repo, commit: sha, relpath: "releases/\(spec.checksumKey)", baseOverride: rawBaseOverride) {
                companions.append(OPDOtaCompanion(
                    id: spec.id,
                    bundleId: spec.bundleId,
                    installPath: spec.installPath,
                    assetName: spec.assetName,
                    size: 0,
                    sha256: digest,
                    teamId: OPDUpdaterConstants.expectedTeamID
                ))
                assetUrls[spec.assetName] = url
            }
        }

        let cleanMsg = commitMessage.trimmingCharacters(in: .whitespacesAndNewlines)
        let subject = cleanMsg.components(separatedBy: .newlines).first ?? ""
        let header = OPDL10n.s(
            en: "Early-Adopter Git `main` snapshot (`\(shortSha)`): compiles kernel locally into `macos-next` with Boot Guard auto-rollback; companion kits use the latest Team \(OPDUpdaterConstants.expectedTeamID)-signed packages committed on `main`.",
            zh: "尝鲜版 Git `main` 实时构建（`\(shortSha)`）：本机增量编译写入 `macos-next` 双槽并受 Boot Guard 自动回滚保护；随行套件采用 `main` 最新提交的官方签名包（Team \(OPDUpdaterConstants.expectedTeamID)）。"
        )
        let changelog = subject.isEmpty ? header : "\(subject)\n\n\(header)"

        let sb = OPDOtaSourceBuild(
            repoUrl: "https://github.com/\(repo).git",
            ref: defaultBranch,
            commit: sha,
            sourceTarballAsset: srcAsset,
            sourceTarballSha256: "",
            sourceTarballSize: 0,
            unixnuForkUrl: "https://github.com/GuangYiDing/UniXNU.git",
            unixnuCommit: unixnuCommit,
            kernelArgs: "",
            requiresLocalFirmwarePins: [
                "board/opd2515/configs/gpu-firmware.pins",
                "board/opd2515/configs/wifi-bdf.pins",
            ]
        )

        let manifest = OPDOtaManifest(
            schemaVersion: 2,
            otaMode: "source_build",
            release: releaseName,
            channel: OPDOtaChannel.prerelease.rawValue,
            publishedAt: publishedAt,
            gitSha: shortSha,
            abiEpoch: OPDUpdaterConstants.currentAbiEpoch,
            breakingLevel: OPDBreakingLevel.none.rawValue,
            minUpdaterVersion: "2.2.0",
            minEfiVersion: OPDUpdaterConstants.pinnedMinEfiVersion,
            requiredRootVrootSha256: "",
            requiredRootContentSha256: OPDUpdaterConstants.pinned26C5035rRootContentSha256,
            requiredFirmware: [],
            kernelArgs: "",
            changelogMd: changelog,
            components: components,
            companions: companions,
            sourceBuild: sb
        )
        return (manifest, assetUrls)
    }

    /// Build a sanitized absolute-only `PATH` placing `zstdDir` first for `/usr/bin/tar` `.tar.zst`
    /// extraction under root / `launchd` (never emits empty or relative `.` entries).
    public static func buildZstdPath(zstdDir: String, existingPath: String?) -> String {
        let defaultFallback = ["/usr/bin", "/bin", "/usr/sbin", "/sbin"]
        var out: [String] = []
        var seen: Set<String> = []
        func appendAbs(_ raw: String) {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard trimmed.hasPrefix("/"), !seen.contains(trimmed) else { return }
            seen.insert(trimmed)
            out.append(trimmed)
        }
        appendAbs(zstdDir)
        let rawParts = (existingPath ?? "").split(separator: ":").map(String.init)
        let absExisting = rawParts.filter { $0.trimmingCharacters(in: .whitespacesAndNewlines).hasPrefix("/") }
        if absExisting.isEmpty {
            for d in defaultFallback { appendAbs(d) }
        } else {
            for d in absExisting { appendAbs(d) }
        }
        return out.joined(separator: ":")
    }

    /// Parse the newest `Command Line Tools` package label from `/usr/sbin/softwareupdate -l` output.
    public static func parseSoftwareUpdateCLILabel(_ output: String) -> String? {
        var found: [String] = []
        for raw in output.components(separatedBy: .newlines) {
            let line = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            if let range = line.range(of: "Label:") {
                let label = line[range.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines)
                if label.hasPrefix("Command Line Tools") {
                    found.append(label)
                }
            } else if line.hasPrefix("* ") {
                let label = line.dropFirst(2).trimmingCharacters(in: .whitespacesAndNewlines)
                if label.hasPrefix("Command Line Tools") {
                    found.append(label)
                }
            }
        }
        return found.last
    }
}

// MARK: - Companion kit install ownership

// launchd rejects /Library/LaunchDaemons plists whose files are not root-owned
// (bootstrap fails with EIO), which silently kills the daemon — and with it
// autologin/unlock handoff — after every companion update that re-swaps the
// plist with a user-owned inode. Kit installs must therefore normalize the
// owner of system-domain destinations instead of inheriting the /tmp staging
// directory's owner.

public struct OPDKitOwner: Equatable, Sendable {
    public let uid: UInt32
    public let gid: UInt32
}

public enum OPDKitOwnership {
    /// Ownership a staged kit member must carry at `targetPath`, or `nil` when
    /// the install should keep the staged owner. System domains (`/Library/`,
    /// `/usr/`) are root:wheel so launchd accepts LaunchDaemons/LaunchAgents
    /// plists across reboots; `~/...` user-home targets are wired separately
    /// to `inheritKitOwner` (destination-parent owner), and other paths (e.g.
    /// `/Applications/...`) keep the staged owner.
    public static func ownerFor(targetPath: String) -> OPDKitOwner? {
        if targetPath.hasPrefix("/Library/") || targetPath.hasPrefix("/usr/") {
            return OPDKitOwner(uid: 0, gid: 0)
        }
        return nil
    }
}

// A directory swap installs the WHOLE bundle tree, so normalizing only the
// top-level member would leave every inner file (Contents/MacOS/<exe>,
// _CodeSignature, …) on the staging owner inside /Library/. Shared by the
// system-domain install path and the staged updater helpers; never follows a
// kit symlink (lchown everywhere, matching the /tmp staging contract).
public enum OPDKitOwnerAssignment {
    public static func apply(_ file: URL, uid: UInt32, gid: UInt32) throws {
        let fm = FileManager.default
        guard lchown(file.path, uid, gid) == 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
        }
        guard try file.resourceValues(forKeys: [.isDirectoryKey]).isDirectory == true else { return }
        var traversalError: Error?
        guard let entries = fm.enumerator(at: file, includingPropertiesForKeys: nil, errorHandler: { _, error in
            traversalError = error
            return false
        }) else {
            throw POSIXError(POSIXErrorCode(rawValue: EIO) ?? .EIO)
        }
        for case let member as URL in entries {
            guard lchown(member.path, uid, gid) == 0 else {
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
        }
        if let traversalError { throw traversalError }
    }
}

/// Validates that a staged `OPDTouchControl.app` bundle has no symlinks anywhere along
/// the path chains to `Contents/Helpers/opd-sleepd` and `Contents/Resources/opd-sleepd/install.sh`,
/// preventing symlink TOCTOU escapes when `opd-updater` runs `install.sh` as root.
public enum OPDSleepdBundleValidator {
    public struct ValidatedPaths: Equatable, Sendable {
        public let binary: URL
        public let installer: URL
    }

    private static func isRealDirectory(_ url: URL) -> Bool {
        guard let vals = try? url.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey]) else {
            return false
        }
        return vals.isDirectory == true && vals.isSymbolicLink == false
    }

    private static func isRealRegularFile(_ url: URL) -> Bool {
        guard let vals = try? url.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey]) else {
            return false
        }
        return vals.isRegularFile == true && vals.isSymbolicLink == false
    }

    public static func validateAppBundle(_ appURL: URL) -> ValidatedPaths? {
        guard isRealDirectory(appURL) else { return nil }
        let contents = appURL.appendingPathComponent("Contents")
        let helpers = contents.appendingPathComponent("Helpers")
        let resources = contents.appendingPathComponent("Resources")
        let sleepdDir = resources.appendingPathComponent("opd-sleepd")
        guard isRealDirectory(contents),
              isRealDirectory(helpers),
              isRealDirectory(resources),
              isRealDirectory(sleepdDir) else {
            return nil
        }
        let binary = helpers.appendingPathComponent("opd-sleepd")
        let installer = sleepdDir.appendingPathComponent("install.sh")
        let fm = FileManager.default
        guard isRealRegularFile(binary),
              isRealRegularFile(installer),
              fm.isExecutableFile(atPath: binary.path),
              fm.isReadableFile(atPath: installer.path) else {
            return nil
        }
        return ValidatedPaths(binary: binary, installer: installer)
    }
}

/// Declarative companion kit member mapping shared between `opd-updater` and Gate C host tests.
public struct OPDKitMemberSpec: Equatable, Sendable {
    public let name: String
    public let target: String
    public let codeID: String?
    public let mode: mode_t?
    public let optional: Bool
    public let ensureParentDir: Bool

    public init(_ target: String,
                codeID: String? = nil,
                mode: mode_t? = nil,
                name: String? = nil,
                optional: Bool = false,
                ensureParentDir: Bool = false) {
        self.target = target
        self.name = name ?? URL(fileURLWithPath: target).lastPathComponent
        self.codeID = codeID
        self.mode = mode
        self.optional = optional
        self.ensureParentDir = ensureParentDir
    }
}

public enum OPDKitManifestRules {
    public static let unlockSupportDir = "/Library/Application Support/org.unixnu.OPDUnlock"
    public static let faceSupportDir = "/Library/Application Support/org.unixnu.OPDFace"

    public static func members(for id: String, installPath: String, bundleId: String) -> [OPDKitMemberSpec] {
        switch id {
        case "OPDUnlock":
            return [
                OPDKitMemberSpec("/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle", codeID: "org.unixnu.OPDUnlockPlugin"),
                OPDKitMemberSpec("\(unlockSupportDir)/opd-unlockd", codeID: "opd-unlockd", mode: 0o700),
                OPDKitMemberSpec("/usr/local/bin/opd-unlock-ctl", codeID: "opd-unlock-ctl", mode: 0o755),
                OPDKitMemberSpec("\(unlockSupportDir)/restore_authdb.sh", mode: 0o700),
                OPDKitMemberSpec("/Library/LaunchDaemons/org.unixnu.opd-unlockd.plist", mode: 0o644),
                OPDKitMemberSpec("\(faceSupportDir)/opd-face-worker",
                                 codeID: "opd-face-worker",
                                 mode: 0o755,
                                 optional: true,
                                 ensureParentDir: true),
            ]
        case "OPDPenBridge":
            return [
                OPDKitMemberSpec("/Applications/OPDPenBridge.app", codeID: "org.unixnu.opd-pen-bridge"),
                OPDKitMemberSpec("~/Library/LaunchAgents/org.unixnu.opd-pen-bridge.plist", mode: 0o644),
            ]
        case "OPDCamera":
            return [
                OPDKitMemberSpec("~/Library/OPDCamera/OPDCamera.systemextension", codeID: "org.unixnu.opd-camera"),
                OPDKitMemberSpec("~/Library/LaunchAgents/org.unixnu.opd-camera.plist",
                                 mode: 0o644,
                                 name: "org.unixnu.opd-camera.user.plist"),
            ]
        case "opd-hw-check":
            return [OPDKitMemberSpec("~/bin/opd-hw-check", codeID: "opd-hw-check", mode: 0o755)]
        default:
            return [OPDKitMemberSpec(installPath, codeID: bundleId)]
        }
    }
}

/// Symlink-safe creation of a single leaf directory (e.g. `/Library/Application Support/org.unixnu.OPDFace`)
/// inside an already-existing non-symlink parent directory before atomic `renameatx_np`.
public enum OPDKitDirectoryEnsure {
    public static func ensureLeafDirectory(at dirURL: URL, mode: mode_t = 0o755, applyRootOwner: Bool = false) throws {
        let std = dirURL.standardizedFileURL
        let leaf = std.lastPathComponent
        guard !leaf.isEmpty, leaf != ".", leaf != "..", !leaf.contains("/") else {
            throw POSIXError(.EINVAL)
        }
        let parentPath = std.deletingLastPathComponent().path
        let normalizedParent: String
        if parentPath == "/var" || parentPath == "/tmp" || parentPath.hasPrefix("/var/") || parentPath.hasPrefix("/tmp/") {
            normalizedParent = "/private" + parentPath
        } else {
            normalizedParent = parentPath
        }
        let parentFd = open(normalizedParent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC)
        guard parentFd >= 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .ENOENT)
        }
        defer { close(parentFd) }

        if mkdirat(parentFd, leaf, mode) != 0 && errno != EEXIST {
            throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
        }
        let leafFd = openat(parentFd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        guard leafFd >= 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .ENOTDIR)
        }
        defer { close(leafFd) }
        if applyRootOwner && geteuid() == 0 {
            guard fchown(leafFd, 0, 0) == 0 else {
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EPERM)
            }
        }
        guard fchmod(leafFd, mode) == 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EPERM)
        }
    }
}

// MARK: - Fail-Closed fsck_msdos -n Post-Write Verification Evaluator

public enum OPDFsckMsdosVerdict: Equatable, Sendable {
    case clean
    case benignVolumeLabelLFNWarning
    case failed
}

/// Strict fail-closed evaluator for `/sbin/fsck_msdos -n` post-write verification.
///
/// Legacy dual-boot ESPs formatted before #340 (or touched by macOS FSKit `msdos` /
/// mtools 4.0.51 under `LC_ALL=C`) carry an LFN directory entry on the FAT32 volume
/// label. Legacy `/sbin/fsck_msdos -n` flags ONLY that entry with:
///   `Warning: Invalid long filename entry for volume label`
///   `Remove?` / `: no`
/// and exits non-zero (206 or 8) even when Phase 1/2/3 find zero FAT errors, zero
/// file/directory corruption, zero orphan clusters, and zero bad clusters.
///
/// Fail-closed invariant: every non-empty output line MUST match the strict allowlist,
/// all 3 phases MUST run in order to completion, the Phase 3 summary MUST report zero
/// bad clusters, and ANY other warning/error/prompt/stderr/unrecognized line returns `.failed`.
public enum OPDFsckMsdosEvaluator {
    private static let phase1Header = "** Phase 1 - Preparing FAT"
    private static let phase2Header = "** Phase 2 - Checking Directories"
    private static let phase3Header = "** Phase 3 - Checking for Orphan Clusters"
    private static let noWriteWarning = "Warning: (NO WRITE)"
    private static let benignVolumeLabelWarning = "Warning: Invalid long filename entry for volume label"
    // Matches `Warning: 12 files, 480000 KiB free (120000 clusters)` (or without `Warning: `),
    // while strictly rejecting any `, X KiB bad (Y clusters)` suffix.
    private static let cleanSummaryRegex = #"^(?:Warning:\s+)?\d+\s+files,\s+\d+\s+(?:bytes?|[KMGT]i?B)\s+free\s+\(\d+\s+clusters\)$"#

    public static func evaluate(exitCode: Int32, stdout: String, stderr: String) -> OPDFsckMsdosVerdict {
        if exitCode == 0 {
            return .clean
        }
        // Only known non-fatal fsck_msdos -n check-failed exit codes may be classified as benign
        // (macOS fsck_msdos returns 206 or BSD FSCK_EXIT_CHECK_FAILED=8 when answering "no" to
        // a non-fatal prompt; crashes, signals, or other exit statuses always fail closed).
        guard exitCode == 8 || exitCode == 206 else {
            return .failed
        }
        if !stderr.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return .failed
        }

        enum Phase: Int {
            case preamble = 0
            case phase1 = 1
            case phase2 = 2
            case phase3 = 3
        }

        var phase: Phase = .preamble
        var sawDeviceHeader = false
        var sawBenignWarning = false
        var sawCleanSummary = false
        var awaitingRemovePrompt = false
        var awaitingNoAnswer = false

        let normalized = stdout
            .replacingOccurrences(of: "\r\n", with: "\n")
            .replacingOccurrences(of: "\r", with: "\n")
        for rawLine in normalized.split(separator: "\n", omittingEmptySubsequences: false) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.isEmpty { continue }

            if awaitingNoAnswer {
                if line == ": no" || line == "no" {
                    awaitingNoAnswer = false
                    continue
                }
                return .failed
            }

            if awaitingRemovePrompt {
                if line == "Remove?" {
                    awaitingRemovePrompt = false
                    awaitingNoAnswer = true
                    continue
                }
                if line == "Remove? no" || line == "Remove?: no" || line == "Remove? [yn] no" {
                    awaitingRemovePrompt = false
                    continue
                }
                awaitingRemovePrompt = false
            }

            if line == phase1Header {
                guard phase == .preamble else { return .failed }
                phase = .phase1
                continue
            }
            if line == phase2Header {
                guard phase == .phase1 else { return .failed }
                phase = .phase2
                continue
            }
            if line == phase3Header {
                guard phase == .phase2 else { return .failed }
                phase = .phase3
                continue
            }

            switch phase {
            case .preamble:
                if !sawDeviceHeader && line.hasPrefix("** ") && line.count > 3 {
                    sawDeviceHeader = true
                    continue
                }
                if line == noWriteWarning {
                    continue
                }
                return .failed

            case .phase1:
                // Phase 1 must be completely clean (no FAT errors, warnings, or prompts).
                return .failed

            case .phase2:
                if line == benignVolumeLabelWarning {
                    sawBenignWarning = true
                    awaitingRemovePrompt = true
                    continue
                }
                return .failed

            case .phase3:
                if !sawCleanSummary &&
                    line.range(of: cleanSummaryRegex, options: .regularExpression) != nil {
                    sawCleanSummary = true
                    continue
                }
                return .failed
            }
        }

        guard phase == .phase3,
              sawBenignWarning,
              sawCleanSummary,
              !awaitingNoAnswer else {
            return .failed
        }
        return .benignVolumeLabelLFNWarning
    }
}
