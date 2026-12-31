// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared macOS system utilities for opd-unlock-ctl and opd-unlockd:
//   - OpenDirectory ODRecordVerifyPassword (real macOS password verification)
//   - IOPlatformUUID hardware binding AAD
//   - CSPRNG salt/IV generation (SecRandomCopyBytes)
//   - Atomic 0600 root:wheel Vault & Lockout persistence
//   - AuthorizationDB backup/enable/disable with SHA-256 verification
//   - Zero-TCC root IOKit HID kDevControl (0x27c6:0x9969) touch mode save/restore

#pragma once

#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <OpenDirectory/OpenDirectory.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <Security/Security.h>
#import <os/log.h>

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "OPDUnlockCore.h"
#include "Opd2515TouchGesture.h"

namespace opd_unlock_sys {

static constexpr const char *kBaseDir         = "/Library/Application Support/org.unixnu.OPDUnlock";
static constexpr const char *kBackupDir       = "/Library/Application Support/org.unixnu.OPDUnlock/backup";
static constexpr const char *kVaultPath       = "/Library/Application Support/org.unixnu.OPDUnlock/vault.json";
static constexpr const char *kFaceVaultPath   = "/Library/Application Support/org.unixnu.OPDUnlock/face_vault.json";
static constexpr const char *kFaceModelsDir   = "/Library/Application Support/org.unixnu.OPDFace/models";
static constexpr const char *kFaceWorkerPath  = "/Library/Application Support/org.unixnu.OPDFace/opd-face-worker";
static constexpr const char *kLockoutPath     = "/Library/Application Support/org.unixnu.OPDUnlock/lockout.json";
static constexpr const char *kDisplayStatePath = "/Library/Application Support/org.unixnu.OPDUnlock/display_state.json";
static constexpr const char *kIdleDisplayPath  = "/Library/Application Support/org.unixnu.OPDUnlock/idle_display.json";
static constexpr const char *kLockIdlePath     = "/Library/Application Support/org.unixnu.OPDUnlock/lock_idle.json";
static constexpr const char *kSockPath            = "/var/run/org.unixnu.opdunlock.sock";
static constexpr const char *kBootAutoLoginMarker = "/var/run/org.unixnu.opdunlock.boot_autologin_done";
static constexpr const char *kKcPasswordPath      = "/etc/kcpassword";
static constexpr const char *kPluginBundle        = "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle";
static constexpr const char *kPluginMechanism     = "OPDUnlockPlugin:pin";

inline std::string getHardwareUuid() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOPlatformExpertDevice"));
    if (!svc) return "";
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return "";
    std::string out;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        const char *cstr = [(__bridge NSString *)prop UTF8String];
        if (cstr) out = cstr;
    }
    CFRelease(prop);
    return out;
}

inline bool randomBytes(uint8_t *buf, size_t len) {
    return SecRandomCopyBytes(kSecRandomDefault, len, buf) == errSecSuccess;
}

inline bool verifyMacOSPassword(const std::string &username, const std::string &password) {
    if (username.empty() || password.empty()) return false;
    @autoreleasepool {
        NSError *err = nil;
        ODSession *session = [ODSession defaultSession];
        ODNode *node = [ODNode nodeWithSession:session type:kODNodeTypeLocalNodes error:&err];
        if (!node) return false;
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!u || !p) return false;
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec) return false;
        BOOL ok = [rec verifyPassword:p error:&err];
        return ok == YES;
    }
}

inline bool ensureBaseDir() {
    struct stat st = {};
    if (stat(kBaseDir, &st) != 0) {
        if (mkdir(kBaseDir, 0700) != 0) return false;
    }
    chmod(kBaseDir, 0700);
    chown(kBaseDir, 0, 0);
    return true;
}

inline bool readTextFile(const char *path, std::string &out) {
    out.clear();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024 * 1024) { close(fd); out.clear(); return false; }
    }
    close(fd);
    return n == 0;
}

inline bool writeTextFileAtomic(const char *path, const std::string &content, mode_t mode) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(path) + ".tmp.XXXXXX";
    int fd = mkstemp(tmpPath.data());
    if (fd < 0) return false;
    if (fchown(fd, 0, 0) != 0 || fchmod(fd, mode) != 0) {
        close(fd);
        unlink(tmpPath.c_str());
        return false;
    }
    size_t off = 0;
    while (off < content.size()) {
        ssize_t w = write(fd, content.data() + off, content.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmpPath.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    const bool synced = fsync(fd) == 0;
    if (close(fd) != 0 || !synced || rename(tmpPath.c_str(), path) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

inline bool loadVault(opd_unlock::VaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kVaultPath, json)) return false;
    return opd_unlock::parseVaultJson(json, out);
}

inline bool saveVault(const opd_unlock::VaultEnvelope &v) {
    return writeTextFileAtomic(kVaultPath, opd_unlock::serializeVaultJson(v), 0600);
}

inline bool loadFaceVault(opd_unlock::FaceVaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kFaceVaultPath, json)) return false;
    return opd_unlock::parseFaceVaultJson(json, out);
}

inline bool saveFaceVault(const opd_unlock::FaceVaultEnvelope &v) {
    return writeTextFileAtomic(kFaceVaultPath, opd_unlock::serializeFaceVaultJson(v), 0600);
}

inline bool deleteFaceVault() {
    return (unlink(kFaceVaultPath) == 0 || errno == ENOENT);
}

inline bool faceWorkerReady() {
    return access(kFaceWorkerPath, X_OK) == 0;
}

inline bool faceModelsReady(bool requireLiveness = true) {
    struct stat st = {};
    for (size_t i = 0; i < opd_unlock::kFaceModelCount; ++i) {
        const auto &spec = opd_unlock::kFaceModelSpecs[i];
        if (!requireLiveness && std::strcmp(spec.filename, "minifasnet.mnn") == 0) {
            continue;
        }
        std::string p = std::string(kFaceModelsDir) + "/" + spec.filename;
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
            static_cast<uint64_t>(st.st_size) != spec.expectedSize) {
            return false;
        }
    }
    return true;
}

inline bool faceAssetsReady(bool requireLiveness = true) {
    return faceWorkerReady() && faceModelsReady(requireLiveness);
}

// Symlink-safe, single-pass SHA-256-verified installation of the 3 pinned open-source
// MNN face models into /Library/Application Support/org.unixnu.OPDFace/models/.
// Never trusts caller-supplied hashes or filenames; rolls back all staged temp files on any error.
inline bool installFaceModelsFromDir(const std::string &srcDir,
                                     std::string &errCode,
                                     std::string &errDetail) {
    errCode.clear();
    errDetail.clear();
    if (!opd_unlock::isSafeFaceModelStagingDir(srcDir)) {
        errCode = "invalid_staging_dir";
        errDetail = "staging dir path rejected";
        return false;
    }

    int srcDirFd = open(srcDir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (srcDirFd < 0) {
        errCode = "staging_dir_unavailable";
        errDetail = std::string("open staging dir failed: ") + std::strerror(errno);
        return false;
    }

    // Safely open/create /Library/Application Support/org.unixnu.OPDFace/models with O_NOFOLLOW.
    int appSupFd = open("/Library/Application Support", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (appSupFd < 0) {
        close(srcDirFd);
        errCode = "dest_parent_unavailable";
        errDetail = std::string("open /Library/Application Support failed: ") + std::strerror(errno);
        return false;
    }
    if (mkdirat(appSupFd, "org.unixnu.OPDFace", 0755) != 0 && errno != EEXIST) {
        int e = errno;
        close(appSupFd);
        close(srcDirFd);
        errCode = "dest_mkdir_failed";
        errDetail = std::string("mkdir org.unixnu.OPDFace failed: ") + std::strerror(e);
        return false;
    }
    int faceDirFd = openat(appSupFd, "org.unixnu.OPDFace", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(appSupFd);
    if (faceDirFd < 0) {
        close(srcDirFd);
        errCode = "dest_dir_invalid";
        errDetail = std::string("open org.unixnu.OPDFace failed: ") + std::strerror(errno);
        return false;
    }
    if (geteuid() == 0) {
        (void)fchown(faceDirFd, 0, 0);
    }
    (void)fchmod(faceDirFd, 0755);

    if (mkdirat(faceDirFd, "models", 0755) != 0 && errno != EEXIST) {
        int e = errno;
        close(faceDirFd);
        close(srcDirFd);
        errCode = "dest_mkdir_failed";
        errDetail = std::string("mkdir models failed: ") + std::strerror(e);
        return false;
    }
    int modelsDirFd = openat(faceDirFd, "models", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(faceDirFd);
    if (modelsDirFd < 0) {
        close(srcDirFd);
        errCode = "dest_dir_invalid";
        errDetail = std::string("open models dir failed: ") + std::strerror(errno);
        return false;
    }
    if (geteuid() == 0) {
        (void)fchown(modelsDirFd, 0, 0);
    }
    (void)fchmod(modelsDirFd, 0755);

    uint8_t nonceBytes[8] = {};
    if (!randomBytes(nonceBytes, sizeof(nonceBytes))) {
        close(modelsDirFd);
        close(srcDirFd);
        errCode = "rng_failed";
        errDetail = "failed to generate staging nonce";
        return false;
    }
    char nonceHex[17] = {};
    for (size_t i = 0; i < sizeof(nonceBytes); ++i) {
        std::snprintf(nonceHex + i * 2u, 3u, "%02x", static_cast<unsigned>(nonceBytes[i]));
    }

    std::vector<std::string> stagedNames;
    stagedNames.reserve(opd_unlock::kFaceModelCount);
    auto cleanupStaged = [&]() {
        for (const auto &tmpName : stagedNames) {
            (void)unlinkat(modelsDirFd, tmpName.c_str(), 0);
        }
    };

    std::vector<uint8_t> ioBuf(64u * 1024u);
    for (size_t i = 0; i < opd_unlock::kFaceModelCount; ++i) {
        const auto &spec = opd_unlock::kFaceModelSpecs[i];
        int srcFd = openat(srcDirFd, spec.filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (srcFd < 0) {
            cleanupStaged();
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_missing";
            errDetail = std::string("missing ") + spec.filename;
            return false;
        }
        struct stat st = {};
        if (fstat(srcFd, &st) != 0 || !S_ISREG(st.st_mode) ||
            static_cast<uint64_t>(st.st_size) != spec.expectedSize) {
            close(srcFd);
            cleanupStaged();
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_size_mismatch";
            errDetail = std::string(spec.filename) + " size mismatch";
            return false;
        }

        std::string tmpName = std::string(".tmp.") + spec.filename + "." + nonceHex;
        int dstFd = openat(modelsDirFd, tmpName.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (dstFd < 0) {
            int e = errno;
            close(srcFd);
            cleanupStaged();
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_io_error";
            errDetail = std::string("create temp failed: ") + std::strerror(e);
            return false;
        }
        stagedNames.push_back(tmpName);
        if (geteuid() == 0) {
            (void)fchown(dstFd, 0, 0);
        }
        (void)fchmod(dstFd, 0644);

        CC_SHA256_CTX shaCtx;
        CC_SHA256_Init(&shaCtx);
        uint64_t totalWritten = 0ULL;
        bool ioOk = true;
        while (true) {
            ssize_t r = read(srcFd, ioBuf.data(), ioBuf.size());
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { ioOk = false; break; }
            if (r == 0) break;
            if (totalWritten + static_cast<uint64_t>(r) > spec.expectedSize) {
                ioOk = false;
                break;
            }
            CC_SHA256_Update(&shaCtx, ioBuf.data(), static_cast<CC_LONG>(r));
            size_t off = 0;
            while (off < static_cast<size_t>(r)) {
                ssize_t w = write(dstFd, ioBuf.data() + off, static_cast<size_t>(r) - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) { ioOk = false; break; }
                off += static_cast<size_t>(w);
            }
            if (!ioOk) break;
            totalWritten += static_cast<uint64_t>(r);
        }
        close(srcFd);
        const bool synced = ioOk && (fsync(dstFd) == 0);
        const bool closed = (close(dstFd) == 0);
        if (!ioOk || !synced || !closed) {
            cleanupStaged();
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_io_error";
            errDetail = std::string("failed writing ") + spec.filename;
            return false;
        }

        uint8_t digest[CC_SHA256_DIGEST_LENGTH] = {};
        CC_SHA256_Final(digest, &shaCtx);
        if (!opd_unlock::faceModelDigestMatches(spec, totalWritten, digest)) {
            cleanupStaged();
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_hash_mismatch";
            errDetail = std::string(spec.filename) + " SHA-256 verification failed";
            return false;
        }
    }

    // All 3 files passed exact size + pinned SHA-256 + fsync; commit atomically.
    for (size_t i = 0; i < opd_unlock::kFaceModelCount; ++i) {
        const auto &spec = opd_unlock::kFaceModelSpecs[i];
        if (renameat(modelsDirFd, stagedNames[i].c_str(), modelsDirFd, spec.filename) != 0) {
            int e = errno;
            for (size_t j = i; j < stagedNames.size(); ++j) {
                (void)unlinkat(modelsDirFd, stagedNames[j].c_str(), 0);
            }
            close(modelsDirFd);
            close(srcDirFd);
            errCode = "model_commit_failed";
            errDetail = std::string("rename ") + spec.filename + " failed: " + std::strerror(e);
            return false;
        }
    }

    close(modelsDirFd);
    close(srcDirFd);
    return true;
}

inline opd_unlock::LockoutState loadLockout() {
    opd_unlock::LockoutState st;
    std::string json;
    if (readTextFile(kLockoutPath, json)) {
        opd_unlock::LockoutState parsed;
        if (opd_unlock::parseLockoutJson(json, parsed)) st = parsed;
    }
    return st;
}

inline bool saveLockout(const opd_unlock::LockoutState &st) {
    return writeTextFileAtomic(kLockoutPath, opd_unlock::serializeLockoutJson(st), 0600);
}

inline bool loadDisplayState(opd_unlock::DisplayAlignState &out) {
    out = opd_unlock::DisplayAlignState{};
    std::string json;
    if (!readTextFile(kDisplayStatePath, json)) return false;
    return opd_unlock::parseDisplayStateJson(json, out);
}

inline bool saveDisplayState(const opd_unlock::DisplayAlignState &st) {
    return writeTextFileAtomic(kDisplayStatePath, opd_unlock::serializeDisplayStateJson(st), 0600);
}

// Resolve the built-in BOE OLED's IOMFBUUID from IORegistry (NativeLegacyDisplay without external=true).
// Works even during early boot before WindowServer starts, preventing opd-unlockd from ever
// overwriting external USB-C DP/HDMI displays' Rotation or CurrentInfo in WindowServer plists.
inline std::string resolveBuiltinDisplayUuidFromIORegistry() {
    CFMutableDictionaryRef match = IOServiceMatching("NativeLegacyDisplay");
    if (!match) return {};
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
        return {};
    }
    std::string out;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef extRef = IORegistryEntryCreateCFProperty(svc, CFSTR("external"), kCFAllocatorDefault, 0);
        bool isExt = (extRef && CFGetTypeID(extRef) == CFBooleanGetTypeID() &&
                      CFBooleanGetValue(static_cast<CFBooleanRef>(extRef)));
        if (extRef) CFRelease(extRef);
        if (!isExt) {
            CFTypeRef uRef = IORegistryEntryCreateCFProperty(svc, CFSTR("IOMFBUUID"), kCFAllocatorDefault, 0);
            if (uRef && CFGetTypeID(uRef) == CFStringGetTypeID()) {
                char buf[96] = {};
                if (CFStringGetCString(static_cast<CFStringRef>(uRef), buf, sizeof(buf), kCFStringEncodingUTF8) &&
                    buf[0] != '\0') {
                    out = buf;
                }
            }
            if (uRef) CFRelease(uRef);
            IOObjectRelease(svc);
            if (!out.empty()) break;
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(iter);
    return out;
}

// The cave precedes SkyLight's __TEXT by 0x300, in the previous image's padding.
// Ask Mach to copy each range so an absent or unreadable mapping fails closed.
inline bool readMappedBytes(uintptr_t address, void *dest, size_t length) {
    mach_vm_size_t copied = 0;
    return mach_vm_read_overwrite(mach_task_self(), address, length,
                                  reinterpret_cast<mach_vm_address_t>(dest), &copied) == KERN_SUCCESS &&
           copied == length;
}

inline bool mappedImageMatches(uintptr_t textBase, intptr_t slide, uintptr_t textVmaddr,
                               size_t requiredTextSize, const std::array<uint8_t, 16> &expectedUuid) {
    if (!textBase || textBase > UINTPTR_MAX - requiredTextSize) return false;
    mach_header_64 header{};
    if (!readMappedBytes(textBase, &header, sizeof(header)) || header.magic != MH_MAGIC_64 ||
        !header.ncmds || header.sizeofcmds > 1024 * 1024 ||
        textBase > UINTPTR_MAX - sizeof(header) - header.sizeofcmds ||
        header.ncmds > header.sizeofcmds / sizeof(load_command)) return false;
    std::vector<uint8_t> commands(header.sizeofcmds);
    if (!readMappedBytes(textBase + sizeof(header), commands.data(), commands.size())) return false;
    bool uuidMatches = false, textCoversFixups = false;
    size_t offset = 0;
    for (uint32_t i = 0; i < header.ncmds; ++i) {
        load_command cmd{};
        if (commands.size() - offset < sizeof(cmd)) return false;
        const auto *bytes = commands.data() + offset;
        std::memcpy(&cmd, bytes, sizeof(cmd));
        if (cmd.cmdsize < sizeof(cmd) || cmd.cmdsize > commands.size() - offset) return false;
        if (cmd.cmd == LC_UUID) {
            uuid_command uuid{};
            if (cmd.cmdsize < sizeof(uuid)) return false;
            std::memcpy(&uuid, bytes, sizeof(uuid));
            if (std::memcmp(uuid.uuid, expectedUuid.data(), expectedUuid.size()) != 0) return false;
            uuidMatches = true;
        } else if (cmd.cmd == LC_SEGMENT_64) {
            segment_command_64 seg{};
            if (cmd.cmdsize < sizeof(seg)) return false;
            std::memcpy(&seg, bytes, sizeof(seg));
            // Subcache __TEXT.fileoff is nonzero. Match the slid virtual
            // address to the mapped Mach header.
            if (std::strncmp(seg.segname, SEG_TEXT, sizeof(seg.segname)) == 0) {
                textCoversFixups = seg.vmaddr == textVmaddr &&
                                   seg.vmaddr + static_cast<uintptr_t>(slide) == textBase &&
                                   seg.vmsize >= requiredTextSize;
            }
        }
        offset += cmd.cmdsize;
    }
    return uuidMatches && textCoversFixups && offset == commands.size();
}

inline bool mappedSkyLightHasFractionalBacking(uintptr_t textBase, intptr_t slide) {
    constexpr uintptr_t textVmaddr = 0x1826af000;
    constexpr uintptr_t hookOffset = 0x18291e45c - textVmaddr;
    constexpr uintptr_t ioSurfaceOffset = 0x1826efaa4 - textVmaddr;
    constexpr uintptr_t metalTextureOffset = 0x182886990 - textVmaddr;
    constexpr uintptr_t clearScissorOffset = 0x18292aa4c - textVmaddr;
    constexpr uintptr_t caveDistance = textVmaddr - 0x1826aed00;
    std::array<uint8_t, 8> clearScissor{};
    constexpr size_t requiredTextSize = clearScissorOffset + clearScissor.size();
    // SkyLight 26C5035r LC_UUID 331822b1-1c9f-367b-add2-310ddeeff7c9.
    constexpr std::array<uint8_t, 16> expectedUuid = {
        0x33, 0x18, 0x22, 0xb1, 0x1c, 0x9f, 0x36, 0x7b,
        0xad, 0xd2, 0x31, 0x0d, 0xde, 0xef, 0xf7, 0xc9
    };
    if (textBase < caveDistance ||
        !mappedImageMatches(textBase, slide, textVmaddr, requiredTextSize, expectedUuid)) return false;

    uint32_t hook = 0, ioSurfaceStore = 0, metalTextureStore = 0;
    std::array<uint8_t, 160> cave{};
    return readMappedBytes(textBase + hookOffset, &hook, sizeof(hook)) &&
           readMappedBytes(textBase - caveDistance, cave.data(), cave.size()) &&
           readMappedBytes(textBase + ioSurfaceOffset, &ioSurfaceStore, sizeof(ioSurfaceStore)) &&
           readMappedBytes(textBase + metalTextureOffset, &metalTextureStore, sizeof(metalTextureStore)) &&
           readMappedBytes(textBase + clearScissorOffset, clearScissor.data(), clearScissor.size()) &&
           opd_unlock::fractionalDisplayCodeMatches(hook, cave, ioSurfaceStore, metalTextureStore, clearScissor);
}

inline bool mappedQuartzCoreHasFractionalBacking(uintptr_t textBase, intptr_t slide) {
    constexpr uintptr_t textVmaddr = 0x18de24000;
    constexpr uintptr_t textFileOffset = 0x5a24000; // dyld_shared_cache_arm64e.03
    constexpr uintptr_t layersRoiOffset = 0x5b6d028;
    // QuartzCore 26C5035r LC_UUID 3d77a93f-c7f5-367c-9234-35d19bc44944.
    constexpr std::array<uint8_t, 16> expectedUuid = {
        0x3d, 0x77, 0xa9, 0x3f, 0xc7, 0xf5, 0x36, 0x7c,
        0x92, 0x34, 0x35, 0xd1, 0x9b, 0xc4, 0x49, 0x44
    };
    opd_unlock::QuartzCoreFractionalCode code;
    constexpr size_t requiredTextSize = layersRoiOffset - textFileOffset + code.layersRoi.size();
    auto read = [&](uintptr_t cacheOffset, auto &bytes) {
        return readMappedBytes(textBase + (cacheOffset - textFileOffset), bytes.data(), bytes.size());
    };
    return mappedImageMatches(textBase, slide, textVmaddr, requiredTextSize, expectedUuid) &&
           read(0x5acaad0, code.guard) && read(0x5acab60, code.body) &&
           read(0x5b3c5d4, code.clipBounds) && read(0x5b3cac8, code.dirtyShape) &&
           read(0x5abed94, code.imageGuard) && read(0x5abedd8, code.imageScale) &&
           read(0x5b6cad4, code.layerGuard) && read(0x5b6cb1c, code.layerScale) &&
           read(layersRoiOffset, code.layersRoi) && read(0x5abc7e0, code.framingScale) &&
           opd_unlock::quartzCoreFractionalCodeMatches(code);
}

// The daemon need not link AppKit. Its __TEXT shares QuartzCore's .03
// subcache slide. Check AppKit's own Mach header before reading _updateLayer.
inline bool mappedAppKitHasFractionalBacking(intptr_t slide) {
    constexpr uintptr_t textVmaddr = 0x18a3cd000;
    constexpr uintptr_t thresholdOffset = 0x18b0e675c - textVmaddr;
    // AppKit LC_UUID 988cb63b-b03c-318e-a135-19764aff636f.
    constexpr std::array<uint8_t, 16> expectedUuid = {
        0x98, 0x8c, 0xb6, 0x3b, 0xb0, 0x3c, 0x31, 0x8e,
        0xa1, 0x35, 0x19, 0x76, 0x4a, 0xff, 0x63, 0x6f
    };
    uintptr_t textBase = 0;
    std::array<uint8_t, 4> threshold{};
    constexpr size_t requiredTextSize = thresholdOffset + threshold.size();
    return !__builtin_add_overflow(textVmaddr, slide, &textBase) &&
           mappedImageMatches(textBase, slide, textVmaddr, requiredTextSize, expectedUuid) &&
           readMappedBytes(textBase + thresholdOffset, threshold.data(), threshold.size()) &&
           opd_unlock::appKitFractionalCodeMatches(threshold);
}

// Require all 36 fractional HiDPI entries in the ADT and their replacements
// in the live SkyLight, QuartzCore and AppKit mappings.
inline bool currentSlotSupportsFractionalDisplayBacking() {
    io_registry_entry_t chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
    if (!chosen) return false;
    CFTypeRef property = IORegistryEntryCreateCFProperty(chosen, CFSTR("text-fixups"), kCFAllocatorDefault, 0);
    IOObjectRelease(chosen);
    if (!property) return false;

    if (CFGetTypeID(property) == CFStringGetTypeID()) {
        CFDataRef utf8 = CFStringCreateExternalRepresentation(kCFAllocatorDefault,
            static_cast<CFStringRef>(property), kCFStringEncodingUTF8, 0);
        CFRelease(property);
        if (!utf8) return false;
        property = utf8;
    }
    bool supported = false;
    if (CFGetTypeID(property) == CFDataGetTypeID()) {
        const auto data = static_cast<CFDataRef>(property);
        const auto bytes = reinterpret_cast<const char *>(CFDataGetBytePtr(data));
        if (bytes) {
            supported = opd_unlock::adtTextFixupsSupportsFractionalHiDpi(
                std::string_view(bytes, static_cast<size_t>(CFDataGetLength(data))));
        }
    }
    CFRelease(property);
    if (!supported) return false;

    constexpr std::string_view skyLight = "/System/Library/PrivateFrameworks/SkyLight.framework/";
    constexpr std::string_view quartzCore = "/System/Library/Frameworks/QuartzCore.framework/";
    bool skyLightVerified = false, quartzCoreAndAppKitVerified = false;
    const auto count = _dyld_image_count();
    for (uint32_t i = 0; i < count; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        const std::string_view path(name);
        const auto leaf = path.substr(path.rfind('/') + 1);
        if (leaf == "SkyLight" && path.substr(0, skyLight.size()) == skyLight) {
            skyLightVerified = mappedSkyLightHasFractionalBacking(
                reinterpret_cast<uintptr_t>(_dyld_get_image_header(i)), _dyld_get_image_vmaddr_slide(i));
        } else if (leaf == "QuartzCore" && path.substr(0, quartzCore.size()) == quartzCore) {
            const auto slide = _dyld_get_image_vmaddr_slide(i);
            quartzCoreAndAppKitVerified = mappedQuartzCoreHasFractionalBacking(
                reinterpret_cast<uintptr_t>(_dyld_get_image_header(i)), slide) &&
                mappedAppKitHasFractionalBacking(slide);
        }
        if (skyLightVerified && quartzCoreAndAppKitVerified) return true;
    }
    return false;
}

enum class WsSyncStatus { Ok, SkippedStableCompat, Failed };

// Sync macOS system-wide /Library/Preferences/com.apple.windowserver.displays.plist
// ("DisplaySets" & "DisplayAnyUserSets") via native CFPreferences so WindowServer's
// pre-login / cold-boot & SACSwitchToLoginWindow display configuration strictly matches
// the desktop orientation AND HiDPI resolution/scale (preventing tiny 1x loginwindow UI
// and forced mode 0 <-> 4 display reconfigures on lock/unlock).
// Strictly scoped to the built-in display UUID so external DP/HDMI monitors are NEVER mutated.
inline WsSyncStatus syncSystemWindowServerDisplayRotation(const opd_unlock::DisplayAlignState &state,
                                                          bool *outChanged = nullptr) {
    if (outChanged) *outChanged = false;
    const int targetRot = static_cast<int>(opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(state.rotationDeg)));
    const uint32_t targetScale = opd_unlock::clampDisplayScaleMilli(state.scaleMilli);
    const std::string builtinUuid = !state.builtinDisplayUuid.empty()
                                        ? state.builtinDisplayUuid
                                        : resolveBuiltinDisplayUuidFromIORegistry();
    if (builtinUuid.empty()) {
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] Skipping WindowServer sync without a built-in display UUID");
        return WsSyncStatus::Failed;
    }
    @autoreleasepool {
        CFStringRef domain = CFSTR("com.apple.windowserver.displays");
        if (!CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost)) {
            return WsSyncStatus::Failed;
        }

        auto copyMutableDict = [&](CFStringRef key) -> NSMutableDictionary * {
            CFPropertyListRef raw = CFPreferencesCopyValue(key, domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
            if (!raw) return nil;
            NSMutableDictionary *mut = nil;
            if (CFGetTypeID(raw) == CFDictionaryGetTypeID()) {
                mut = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                    kCFAllocatorDefault, raw, kCFPropertyListMutableContainersAndLeaves));
            }
            CFRelease(raw);
            return [mut isKindOfClass:[NSMutableDictionary class]] ? mut : nil;
        };

        NSMutableDictionary *anyUserSets = copyMutableDict(CFSTR("DisplayAnyUserSets"));
        NSMutableDictionary *displaySets = copyMutableDict(CFSTR("DisplaySets"));
        if (!displaySets) return WsSyncStatus::Failed;

        // Never clone DisplayAnyUserSets into a missing DisplaySets: it can include
        // external displays and CurrentInfo dictionaries belonging to another slot.
        const bool allowFractionalScale = currentSlotSupportsFractionalDisplayBacking();
        std::vector<opd_unlock::DisplayConfigCandidate> candidates;
        std::vector<NSDictionary *> infos;
        auto number = [](NSNumber *value) {
            if (![value isKindOfClass:NSNumber.class] ||
                CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            return value.doubleValue;
        };
        auto logicalLength = [&](NSNumber *value) -> uint32_t {
            const double points = number(value);
            if (!std::isfinite(points) || points <= 0 || points > UINT32_MAX || points != std::trunc(points)) return 0u;
            return static_cast<uint32_t>(points);
        };
        auto parseInfo = [&](NSDictionary *info) -> opd_unlock::DisplayConfigCandidate {
            if (![info isKindOfClass:NSDictionary.class]) return {};
            // Keep the axes even if Scale is corrupt, for same-size repair.
            return {logicalLength(info[@"Wide"]), logicalLength(info[@"High"]), number(info[@"Scale"])};
        };
        auto usable = [&](const opd_unlock::DisplayConfigCandidate &c) {
            const auto [shortPt, longPt] = std::minmax(c.wide, c.high);
            return opd_unlock::validLogicalDisplaySize(shortPt, longPt) && c.scaleValid() &&
                   (allowFractionalScale || c.scale == std::trunc(c.scale));
        };
        NSArray *configs = anyUserSets[@"Configs"];
        if ([configs isKindOfClass:[NSArray class]]) {
            uint32_t cfgIdx = 0u;
            for (id cfgObj in configs) {
                const uint32_t thisIdx = cfgIdx++;
                if (![cfgObj isKindOfClass:[NSDictionary class]]) continue;
                NSArray *dcs = cfgObj[@"DisplayConfig"];
                if (![dcs isKindOfClass:[NSArray class]]) continue;
                const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                for (id dcObj in dcs) {
                    if (![dcObj isKindOfClass:[NSDictionary class]]) continue;
                    NSString *uuid = dcObj[@"UUID"];
                    NSDictionary *ci = dcObj[@"CurrentInfo"];
                    if (![uuid isKindOfClass:[NSString class]] || ![ci isKindOfClass:[NSDictionary class]]) continue;
                    if (!opd_unlock::shouldPatchWindowServerDisplayEntry([uuid UTF8String] ?: "", builtinUuid, dispCount)) continue;
                    auto candidate = parseInfo(ci);
                    if (!usable(candidate)) continue;
                    candidate.displayCount = dispCount;
                    candidate.configIndex = thisIdx;
                    candidates.push_back(candidate);
                    infos.push_back(ci);
                }
            }
        }
        const auto target = opd_unlock::computeDisplayScaleTarget(
            targetScale, false, 0.0, state.logicalShortPt, state.logicalLongPt);
        auto effectiveScale = [](uint32_t shortPt) {
            return shortPt ? (1680000u + shortPt / 2u) / shortPt : 0u;
        };
        const bool explicitOneX = state.scaleMilli == 1000u;
        auto candidateForSize = [&](uint32_t wide, uint32_t high, uint32_t scale) -> NSDictionary * {
            const auto [shortPt, longPt] = std::minmax(wide, high);
            if (!opd_unlock::validLogicalDisplaySize(shortPt, longPt)) return nil;
            if (allowFractionalScale || explicitOneX) {
                const int pick = opd_unlock::selectPreferredDisplayCandidateIndex(
                    candidates, scale, 1680u, allowFractionalScale, shortPt, longPt);
                if (pick >= 0 && candidates[pick].scale == scale / 1000.0) return infos[pick];
                if (explicitOneX) return nil;
            }
            const int legacy = opd_unlock::selectLegacyDisplayRepairIndex(candidates, shortPt, longPt);
            return legacy >= 0 ? infos[legacy] : nil;
        };
        const uint32_t requestedScale = targetScale ? targetScale : effectiveScale(target.width);
        NSDictionary *bestInfo = candidateForSize(target.width, target.height, requestedScale);
        const double bestScale = parseInfo(bestInfo).scale;
        auto matchesTarget = [&](const opd_unlock::DisplayConfigCandidate &info) {
            if (!target.width) return true;
            if (std::min(info.wide, info.high) != target.width ||
                std::max(info.wide, info.high) != target.height) return false;
            if (explicitOneX) return info.scale == 1.0;
            return info.scale == 2.0 || (allowFractionalScale && info.scale == requestedScale / 1000.0);
        };
        bool foundPanel = false;
        WsSyncStatus status = WsSyncStatus::Ok;
        auto patchSet = [&](NSMutableDictionary *root, bool systemSet) -> BOOL {
            if (!root) return NO;
            BOOL mutated = NO;
            NSMutableArray *configs = root[@"Configs"];
            if (![configs isKindOfClass:[NSMutableArray class]]) return NO;
            for (id cfgObj in configs) {
                if (![cfgObj isKindOfClass:[NSMutableDictionary class]]) continue;
                NSMutableArray *dcs = cfgObj[@"DisplayConfig"];
                if (![dcs isKindOfClass:[NSMutableArray class]]) continue;
                const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                for (id dcObj in dcs) {
                    if (![dcObj isKindOfClass:[NSMutableDictionary class]]) continue;
                    NSMutableDictionary *dc = (NSMutableDictionary *)dcObj;
                    NSString *uuid = dc[@"UUID"];
                    const std::string uuidStr([uuid isKindOfClass:[NSString class]] ? ([uuid UTF8String] ?: "") : "");
                    if (!opd_unlock::shouldPatchWindowServerDisplayEntry(uuidStr, builtinUuid, dispCount)) {
                        continue;
                    }
                    if (state.hasRotation && number(dc[@"Rotation"]) != targetRot) {
                        dc[@"Rotation"] = @(targetRot);
                        mutated = YES;
                    }
                    if (!systemSet) continue;
                    foundPanel = true;
                    for (NSString *key in @[@"CurrentInfo", @"UnmirrorInfo"]) {
                        NSDictionary *existing = dc[key];
                        if (!existing && [key isEqualToString:@"UnmirrorInfo"]) continue;
                        auto info = parseInfo(existing);
                        const bool valid = usable(info);
                        // Preserve unrelated metadata and never downgrade an already native mode.
                        if (valid && matchesTarget(info) && (!bestInfo || bestScale == 2.0 || info.scale == bestScale)) {
                            continue;
                        }
                        NSDictionary *replacement = bestInfo;
                        if (!replacement && !valid) {
                            replacement = candidateForSize(info.wide, info.high, effectiveScale(std::min(info.wide, info.high)));
                            if (!replacement) {
                                // Discard all staged DisplaySets edits, including rotation.
                                status = allowFractionalScale ? WsSyncStatus::Failed : WsSyncStatus::SkippedStableCompat;
                                return NO;
                            }
                        }
                        if (replacement) {
                            dc[key] = [replacement mutableCopy];
                            info = parseInfo(replacement);
                            mutated = YES;
                        }
                        // A successful same-size repair may still miss the requested mode.
                        if (!matchesTarget(info)) {
                            status = WsSyncStatus::Failed;
                            return NO;
                        }
                    }
                }
            }
            return mutated;
        };

        // Both keys are deep copies. A rejected mode must also discard any staged rotation.
        const BOOL dsChanged = patchSet(displaySets, true);
        if (!foundPanel) return WsSyncStatus::Failed;
        if (status != WsSyncStatus::Ok) return status;
        const BOOL auChanged = patchSet(anyUserSets, false);
        if (status != WsSyncStatus::Ok || (!dsChanged && !auChanged)) return status;
        if (dsChanged) {
            CFPreferencesSetValue(CFSTR("DisplaySets"), (__bridge CFPropertyListRef)displaySets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        if (anyUserSets && auChanged) {
            CFPreferencesSetValue(CFSTR("DisplayAnyUserSets"), (__bridge CFPropertyListRef)anyUserSets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        if (!CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost)) {
            return WsSyncStatus::Failed;
        }
        if (outChanged) *outChanged = true;
        return status;
    }
}

inline bool runTask(NSString *launchPath, NSArray<NSString *> *args, NSData *stdinData, std::string *outStdout) {
    @autoreleasepool {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launchPath];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = errPipe;
        NSPipe *inPipe = nil;
        if (stdinData) {
            inPipe = [NSPipe pipe];
            task.standardInput = inPipe;
        }
        NSError *err = nil;
        if (![task launchAndReturnError:&err]) return false;
        if (inPipe && stdinData) {
            [[inPipe fileHandleForWriting] writeData:stdinData];
            [[inPipe fileHandleForWriting] closeFile];
        }
        NSData *out = [[outPipe fileHandleForReading] readDataToEndOfFile];
        (void)[[errPipe fileHandleForReading] readDataToEndOfFile];
        [task waitUntilExit];
        if (outStdout) {
            if (out && out.length > 0) {
                outStdout->assign(static_cast<const char *>(out.bytes), out.length);
            } else {
                outStdout->clear();
            }
        }
        return task.terminationStatus == 0;
    }
}

inline bool isAuthDbEnabled() {
    @autoreleasepool {
        std::string xml;
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &xml) || xml.empty()) {
            return false;
        }
        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
        if (![plist isKindOfClass:[NSDictionary class]]) return false;
        NSArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSArray class]]) return false;
        return [mechs containsObject:@(kPluginMechanism)];
    }
}

inline bool getAutoLoginUser(std::string &outUser) {
    outUser.clear();
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *u = d[@"autoLoginUser"];
        if (![u isKindOfClass:[NSString class]] || u.length == 0) return false;
        const char *cs = [u UTF8String];
        if (!cs || !*cs) return false;
        outUser = cs;
        return true;
    }
}

inline bool isAutoLoginEnabled() {
    std::string u;
    return getAutoLoginUser(u);
}

inline std::string readBootArgs() {
    char buf[2048] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) {
        return "";
    }
    buf[len] = '\0';
    return std::string(buf);
}

inline bool isDevAutoLoginBootArgEnabled() {
    return opd_unlock::bootArgsHasFlag(readBootArgs(), "autologin", "1");
}

inline bool hasBootAutoLoginMarker() {
    return access(kBootAutoLoginMarker, F_OK) == 0;
}

inline bool markBootAutoLoginDone() {
    int fd = open(kBootAutoLoginMarker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    fchown(fd, 0, 0);
    const char msg[] = "1\n";
    (void)write(fd, msg, sizeof(msg) - 1);
    close(fd);
    return true;
}

inline bool readKcPasswordFile(std::string &outPass) {
    outPass.clear();
    int fd = open(kKcPasswordPath, O_RDONLY);
    if (fd < 0) return false;
    uint8_t buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        opd_unlock::secureZero(buf, sizeof(buf));
        return false;
    }
    bool ok = opd_unlock::decodeKcPassword(buf, static_cast<size_t>(n), outPass);
    opd_unlock::secureZero(buf, sizeof(buf));
    return ok;
}

inline bool setAutoLogin(bool enable, const std::string &username = "macos") {
    @autoreleasepool {
        if (enable) {
            return runTask(@"/usr/bin/defaults",
                           @[@"write", @"/Library/Preferences/com.apple.loginwindow",
                             @"autoLoginUser", @"-string", @(username.c_str())],
                           nil, nil);
        } else {
            // Delete key; returns non-zero if already absent, so check after
            (void)runTask(@"/usr/bin/defaults",
                          @[@"delete", @"/Library/Preferences/com.apple.loginwindow", @"autoLoginUser"],
                          nil, nil);
            return !isAutoLoginEnabled();
        }
    }
}

inline bool ensureAuthDbBackupDir(std::string &errMsg) {
    // Ensure the parent (/Library/Application Support/org.unixnu.OPDUnlock)
    // first: mkdir(kBackupDir) alone fails ENOENT when the base dir is absent
    // (standalone call / future vault-less mode).
    if (!ensureBaseDir()) {
        errMsg = std::string("ensure parent dir ") + kBaseDir + " failed";
        return false;
    }
    if (mkdir(kBackupDir, 0700) != 0) {
        if (errno != EEXIST) {
            errMsg = std::string("mkdir ") + kBackupDir + " failed: " + std::strerror(errno);
            return false;
        }
        // EEXIST: validate it is actually a directory (concurrent callers / a
        // stray file must not make later backup writes fail obscurely).
        struct stat st = {};
        if (stat(kBackupDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            errMsg = std::string(kBackupDir) + " exists and is not a directory";
            return false;
        }
    }
    (void)chmod(kBackupDir, 0700);
    (void)chown(kBackupDir, 0, 0);
    return true;
}

// Ensure the pristine AuthorizationDB backup for one right exists. An existing
// backup is the immutable restore point and is never overwritten. When missing,
// snapshot the LIVE right via `security authorizationdb read`; for
// system.login.console the pure planConsoleBackup() policy refuses to snapshot
// an already-plugin-modified DB (which would destroy the ability to restore the
// stock mechanism). The blob is validated as a plist and written atomically
// with 0600 root:wheel permissions. This closes the first-install gap where
// enable-authdb required backups that no shipped step ever created.
inline bool ensureAuthDbBackup(const char *right, const char *backupPath,
                                std::string &errMsg) {
    @autoreleasepool {
        if (!right || !*right || !backupPath || !*backupPath) {
            errMsg = "ensureAuthDbBackup: bad arguments";
            return false;
        }
        // Self-contained: ensure the backup directory (and its parent) even if
        // this helper is invoked without enableAuthDb()'s explicit preparation.
        std::string dirErr;
        if (!ensureAuthDbBackupDir(dirErr)) {
            errMsg = dirErr;
            return false;
        }
        // A backup is the immutable restore point: accept only a real,
        // non-empty regular file. lstat (instead of fileExistsAtPath:) rejects
        // a symlink/directory placeholder, and st_size>0 rejects truncated
        // leftovers from a crashed writer. Anything else fails closed rather
        // than being silently reused as the "pristine" restore point.
        struct stat bakSt = {};
        if (lstat(backupPath, &bakSt) == 0) {
            if (S_ISREG(bakSt.st_mode) && bakSt.st_size > 0) return true;
            errMsg = std::string("backup path ") + backupPath +
                     " exists but is not a non-empty regular file; refusing to reuse";
            return false;
        } else if (errno != ENOENT) {
            errMsg = std::string("lstat ") + backupPath + " failed: " + std::strerror(errno);
            return false;
        }

        std::string xml;
        if (!runTask(@"/usr/bin/security",
                     @[@"authorizationdb", @"read", [NSString stringWithUTF8String:right]],
                     nil, &xml) || xml.empty()) {
            errMsg = std::string("failed to read current ") + right + " for pristine backup";
            return false;
        }

        if (std::strcmp(right, "system.login.console") == 0) {
            opd_unlock::AuthDbBackupPlan plan = opd_unlock::planConsoleBackup(
                false, xml, "loginwindow:login", kPluginMechanism);
            if (plan.action != opd_unlock::AuthDbBackupAction::CreateFromCurrent) {
                errMsg = std::string("refusing to snapshot ") + right + " as pristine backup: " +
                         (plan.reason ? plan.reason : "unrecognized authorizationdb");
                return false;
            }
        }

        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSError *perr = nil;
        id plist = [NSPropertyListSerialization propertyListWithData:data
                                                             options:0 format:nil error:&perr];
        if (!plist) {
            errMsg = std::string("current ") + right + " is not a valid plist: " +
                     (perr ? perr.localizedDescription.UTF8String : "unknown error");
            return false;
        }
        // Shape validation. Every authorizationdb right entry is a dictionary.
        // system.login.console additionally carries the `mechanisms` array that
        // enableAuthDb() rewrites. system.login.screensaver instead carries a
        // `rule` array (verified verbatim on macOS 27), so requiring
        // `mechanisms` for it would reject a valid stock screensaver backup.
        if (![plist isKindOfClass:[NSDictionary class]]) {
            errMsg = std::string("current ") + right + " plist is not a dictionary";
            return false;
        }
        if (std::strcmp(right, "system.login.console") == 0) {
            id mechanisms = [(NSDictionary *)plist objectForKey:@"mechanisms"];
            if (![mechanisms isKindOfClass:[NSArray class]]) {
                errMsg = "current system.login.console plist lacks an NSArray mechanisms";
                return false;
            }
        }

        // Atomic 0600 root:wheel write. writeTextFileAtomic() fchmod/fchown the
        // temp fd BEFORE rename, so there is no transient world-readable 0644
        // window (NSDataWritingAtomic + post-hoc chmod had one under umask).
        if (!writeTextFileAtomic(backupPath, xml, 0600)) {
            errMsg = std::string("failed writing backup ") + backupPath;
            return false;
        }
        return true;
    }
}

inline bool enableAuthDb(std::string &errMsg) {
    @autoreleasepool {
        // Safety check: refuse to enable if plugin bundle or backup is missing or no vault slot is enabled
        if (access(kPluginBundle, R_OK) != 0) {
            errMsg = "OPDUnlockPlugin.bundle is not installed in /Library/Security/SecurityAgentPlugins/";
            return false;
        }
        opd_unlock::VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            errMsg = "No PIN or pattern configured in vault";
            return false;
        }

        // Self-heal the pristine AuthDB backups. First-time installs used to
        // fail here with "Missing backup ..." because no install step created
        // them; snapshot the live stock rights now (never clobber an existing
        // backup). Both rights are needed by restore_authdb.sh / disableAuthDb.
        std::string backupErr;
        const std::string consoleBak = std::string(kBackupDir) + "/system.login.console.plist";
        const std::string screensaverBak = std::string(kBackupDir) + "/system.login.screensaver.plist";
        if (!ensureAuthDbBackupDir(backupErr) ||
            !ensureAuthDbBackup("system.login.console", consoleBak.c_str(), backupErr) ||
            !ensureAuthDbBackup("system.login.screensaver", screensaverBak.c_str(), backupErr)) {
            errMsg = backupErr;
            return false;
        }

        NSString *bakPath = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSData *bakData = [NSData dataWithContentsOfFile:bakPath];
        if (!bakData) {
            errMsg = "Missing backup system.login.console.plist after auto-backup";
            return false;
        }

        NSError *err = nil;
        NSMutableDictionary *plist = [NSPropertyListSerialization
            propertyListWithData:bakData
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nil
                           error:&err];
        if (![plist isKindOfClass:[NSMutableDictionary class]]) {
            errMsg = "Failed to parse backup system.login.console.plist";
            return false;
        }
        NSMutableArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) {
            errMsg = "Invalid mechanisms array in backup";
            return false;
        }

        // Replace loginwindow:login with OPDUnlockPlugin:pin
        NSUInteger idx = [mechs indexOfObject:@"loginwindow:login"];
        if (idx == NSNotFound) {
            errMsg = "loginwindow:login not found in backup mechanisms";
            return false;
        }
        [mechs replaceObjectAtIndex:idx withObject:@(kPluginMechanism)];

        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&err];
        if (!xml) {
            errMsg = "Failed to serialize modified system.login.console plist";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], xml, nil)) {
            errMsg = "security authorizationdb write system.login.console failed";
            return false;
        }
        // Disable AutoLogin so cold boot lands on our PIN/Pattern screen
        setAutoLogin(false);
        return isAuthDbEnabled();
    }
}

inline bool disableAuthDb(bool reenableAutoLogin, std::string &errMsg) {
    @autoreleasepool {
        NSString *bakConsole = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSString *bakSS = [NSString stringWithFormat:@"%s/system.login.screensaver.plist", kBackupDir];
        NSData *cData = [NSData dataWithContentsOfFile:bakConsole];
        NSData *sData = [NSData dataWithContentsOfFile:bakSS];
        if (!cData || !sData) {
            errMsg = "Missing AuthDB backup plists";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], cData, nil)) {
            errMsg = "Failed to restore system.login.console";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.screensaver"], sData, nil)) {
            errMsg = "Failed to restore system.login.screensaver";
            return false;
        }
        if (reenableAutoLogin) {
            setAutoLogin(true, "macos");
        }
        return !isAuthDbEnabled();
    }
}

// -----------------------------------------------------------------------------
// Root IOKit HID kDevControl (0x27c6:0x9969) Touch Mode Guard
// Opt-in L1 macOS VM Sandbox Mock: if `OPD_UNLOCK_MOCK_HID_PATH` is explicitly
// set in the environment, read/write a JSON state file at that path instead of
// opening physical 0x27c6:0x9969 IOHIDDevice. Strictly inactive when unset.
// -----------------------------------------------------------------------------
class HidTouchModeGuard {
    static const char *mockHidPath() {
        const char *p = getenv("OPD_UNLOCK_MOCK_HID_PATH");
        return (p && p[0] != '\0') ? p : nullptr;
    }

    static bool mockReadState(const char *path, uint32_t &mode, opd2515_touch::GestureConfig &cfg) {
        mode = opd2515_touch::kModeTrackpad;
        cfg = opd2515_touch::defaultGestureConfig();
        struct stat st = {};
        if (lstat(path, &st) != 0) {
            return errno == ENOENT; // only missing file defaults to fresh state; other errors fail
        }
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            return false; // refuse symlinks and non-regular files (root safety)
        }
        int fd = open(path, O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return false;
        std::string txt;
        char buf[1024];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            txt.append(buf, static_cast<size_t>(n));
            if (txt.size() > 65536u) { close(fd); return false; }
        }
        close(fd);
        if (n < 0) return false;
        if (txt.empty()) return false;

        @autoreleasepool {
            NSData *data = [NSData dataWithBytes:txt.data() length:txt.size()];
            NSError *err = nil;
            id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
            if (!obj || ![obj isKindOfClass:[NSDictionary class]]) return false;
            NSDictionary *dict = (NSDictionary *)obj;
            if ([dict[@"mode"] isKindOfClass:[NSNumber class]]) {
                mode = [dict[@"mode"] unsignedIntValue];
            }
            if ([dict[@"rot"] isKindOfClass:[NSNumber class]]) {
                uint32_t norm = opd_unlock::normalizeDisplayRotationDeg([dict[@"rot"] intValue]);
                cfg.displayRotation = static_cast<uint8_t>((norm / 90u) & 3u);
            }
            if ([dict[@"auto_rot"] isKindOfClass:[NSNumber class]]) {
                cfg.autoRotateEnable = [dict[@"auto_rot"] boolValue];
            }
            if ([dict[@"rot_lock"] isKindOfClass:[NSNumber class]]) {
                cfg.rotationLocked = [dict[@"rot_lock"] boolValue];
            }
            if ([dict[@"dyn_vol"] isKindOfClass:[NSNumber class]]) {
                cfg.dynamicVolumeKeys = [dict[@"dyn_vol"] boolValue];
            }
        }
        return true;
    }

    static bool mockWriteState(const char *path, uint32_t mode, const opd2515_touch::GestureConfig &cfg) {
        struct stat st = {};
        if (lstat(path, &st) == 0 && (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode))) {
            return false; // never follow or overwrite symlinks
        }
        char buf[192];
        int n = snprintf(buf, sizeof(buf),
                         "{\"mode\":%u,\"rot\":%u,\"auto_rot\":%u,\"rot_lock\":%u,\"dyn_vol\":%u}\n",
                         mode,
                         static_cast<unsigned>(cfg.displayRotation & 3u) * 90u,
                         cfg.autoRotateEnable ? 1u : 0u,
                         cfg.rotationLocked ? 1u : 0u,
                         cfg.dynamicVolumeKeys ? 1u : 0u);
        if (n <= 0 || n >= static_cast<int>(sizeof(buf))) return false;

        std::string tmpPath = std::string(path) + ".tmp.XXXXXX";
        std::vector<char> tmpl(tmpPath.begin(), tmpPath.end());
        tmpl.push_back('\0');
        int fd = mkstemp(tmpl.data());
        if (fd < 0) return false;
        (void)fchmod(fd, 0600);
        size_t off = 0u;
        const size_t total = static_cast<size_t>(n);
        while (off < total) {
            ssize_t w = write(fd, buf + off, total - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                close(fd);
                unlink(tmpl.data());
                return false;
            }
            off += static_cast<size_t>(w);
        }
        close(fd);
        if (rename(tmpl.data(), path) != 0) {
            unlink(tmpl.data());
            return false;
        }
        return true;
    }

public:
    bool readMode(uint32_t &outMode, opd2515_touch::GestureConfig *outCfg = nullptr) {
        if (const char *mp = mockHidPath()) {
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            if (!mockReadState(mp, outMode, cfg)) return false;
            if (outCfg) *outCfg = cfg;
            return true;
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            std::vector<IOHIDDeviceRef> arr(devs ? (size_t)CFSetGetCount(devs) : 0u, NULL);
            if (!arr.empty()) {
                CFSetGetValues(devs, (const void **)arr.data());
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    CFIndex len = sizeof(buf);
                    if (IOHIDDeviceGetReport(arr[0], kIOHIDReportTypeFeature,
                                             opd2515_touch::kTouchCtrlReportId, buf, &len) == kIOReturnSuccess &&
                        len == (CFIndex)sizeof(buf)) {
                        opd2515_touch::TouchControlDecoded dec = {};
                        if (opd2515_touch::decodeTouchControlReport(buf, opd2515_touch::defaultGestureConfig(), dec)) {
                            outMode = dec.mode;
                            if (outCfg) *outCfg = dec.cfg;
                            ok = true;
                        }
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    bool writeMode(uint32_t newMode) {
        if (const char *mp = mockHidPath()) {
            uint32_t curMode = 0u;
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            (void)mockReadState(mp, curMode, cfg);
            return mockWriteState(mp, newMode, cfg);
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            std::vector<IOHIDDeviceRef> arr(devs ? (size_t)CFSetGetCount(devs) : 0u, NULL);
            if (!arr.empty()) {
                CFSetGetValues(devs, (const void **)arr.data());
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        newMode, 0u, opd2515_touch::defaultGestureConfig(),
                        opd2515_touch::kCtrlApplyMode, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Sync rotation & dynamic-volume-key flags to kernel kDevControl (0x27c6:0x9969)
    // using ONLY kCtrlApplyRotation so existing trackpad gesture settings stay untouched.
    bool writeRotation(uint32_t rotDeg, bool autoRotate, bool rotLocked, bool dynVol) {
        if (const char *mp = mockHidPath()) {
            uint32_t curMode = opd2515_touch::kModeTrackpad;
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            (void)mockReadState(mp, curMode, cfg);
            uint32_t norm = opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg));
            cfg.displayRotation   = static_cast<uint8_t>((norm / 90u) & 3u);
            cfg.autoRotateEnable  = autoRotate;
            cfg.rotationLocked    = rotLocked;
            cfg.dynamicVolumeKeys = dynVol;
            return mockWriteState(mp, curMode, cfg);
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            std::vector<IOHIDDeviceRef> arr(devs ? (size_t)CFSetGetCount(devs) : 0u, NULL);
            if (!arr.empty()) {
                CFSetGetValues(devs, (const void **)arr.data());
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
                    uint32_t norm = opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg));
                    cfg.displayRotation   = static_cast<uint8_t>((norm / 90u) & 3u);
                    cfg.autoRotateEnable  = autoRotate;
                    cfg.rotationLocked    = rotLocked;
                    cfg.dynamicVolumeKeys = dynVol;
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        opd2515_touch::kModeTouch, 0u, cfg,
                        opd2515_touch::kCtrlApplyRotation, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    if (!ok) {
                        ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                                   opd2515_touch::kTouchCtrlReportId,
                                                   buf + 1, sizeof(buf) - 1) == kIOReturnSuccess);
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Acquire direct touch for lockscreen: if currently trackpad (4), save and switch to touch (1).
    uint32_t acquireDirectTouch() {
        uint32_t cur = opd2515_touch::kModeTouch;
        if (!readMode(cur)) return 0u;
        if (cur == opd2515_touch::kModeTrackpad) {
            savedMode_ = cur;
            hasSaved_ = true;
            writeMode(opd2515_touch::kModeTouch);
        }
        return cur;
    }

    // Restore previous mode (e.g., trackpad) when leaving unlock UI.
    uint32_t releaseDirectTouch() {
        if (!hasSaved_) return 0u;
        uint32_t target = savedMode_;
        hasSaved_ = false;
        savedMode_ = 0u;
        writeMode(target);
        return target;
    }

private:
    bool     hasSaved_  = false;
    uint32_t savedMode_ = 0u;
};

} // namespace opd_unlock_sys
