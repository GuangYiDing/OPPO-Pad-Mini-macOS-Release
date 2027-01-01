// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency protocol & mutual access policy for OPDCamera's
// lockscreen-only front-camera frame bridge (Route B: zero kernel changes).
//
// Mutual authentication contract:
//   - Server (OPDCamera.systemextension) authenticates client via LOCAL_PEERTOKEN:
//     euid == 0 AND path in {kAllowedUnlockDaemon, kAllowedFaceWorker}.
//   - Client (opd-face-worker) authenticates server via LOCAL_PEERTOKEN BEFORE sending request:
//     server path MUST match <home>/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera
//     where <home> is the user's validated, realpath-canonicalized passwd home directory
//     (preventing any local process from spoofing the bridge socket to replay photos/video).
//   - Socket lives inside the user's ~/Library/OPDCamera/ directory (not world-writable /tmp)
//     with mode 0600, preventing other local users from unlinking or DoS-ing it.

#pragma once

#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>

namespace opd_cam_face_bridge {

constexpr const char *kBridgeRelSubpath = "/Library/OPDCamera/face-bridge.sock";
constexpr const char *kCameraExtRelPath = "/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera";

constexpr uint32_t kReqMagic       = 0x46425251u; // "FBRQ"
constexpr uint32_t kFrameMagic     = 0x46424652u; // "FBFR"
constexpr uint32_t kProtoVersion   = 1u;

// Hard upper bounds to prevent runaway camera power draw even if a client misbehaves.
constexpr uint32_t kMaxSessionMs   = 4500u;
constexpr uint32_t kMaxFrames      = 60u;
constexpr uint32_t kMinDetEdge     = 160u;
constexpr uint32_t kMaxDetEdge     = 480u;
constexpr uint32_t kDefaultDetEdge = 320u;

enum BridgeStatus : uint32_t {
    kStatusOk            = 0u,
    kStatusUnauthorized  = 1u,
    kStatusNotLocked     = 2u,
    kStatusCameraBusy    = 3u,
    kStatusHardwareError = 4u,
    kStatusDone          = 5u,
    kStatusScreenOff     = 6u,
};

constexpr uint32_t kFlagHasDisplayRot = 1u << 0;
constexpr uint32_t kFlagRotShift      = 8u;
constexpr uint32_t kFlagRotMask       = 3u;

inline uint32_t encodeDisplayRotFlags(bool hasRot, uint32_t displayRotDeg) {
    if (!hasRot) return 0u;
    const uint32_t q = ((displayRotDeg / 90u) % 4u) & kFlagRotMask;
    return kFlagHasDisplayRot | (q << kFlagRotShift);
}

inline uint32_t resolveEffectiveDisplayRot(uint32_t reqFlags, uint32_t kernelRotDeg) {
    if ((reqFlags & kFlagHasDisplayRot) != 0u) {
        return ((reqFlags >> kFlagRotShift) & kFlagRotMask) * 90u;
    }
    return ((kernelRotDeg / 90u) % 4u) * 90u;
}

struct BridgeRequest {
    uint32_t magic;       // kReqMagic
    uint32_t version;     // kProtoVersion
    uint32_t maxFrames;   // clamped to [1, kMaxFrames]
    uint32_t timeoutMs;   // clamped to [200, kMaxSessionMs]
    uint32_t detEdge;     // long edge of upright BGR frame, clamped [160, 480]
    uint32_t flags;       // kFlagHasDisplayRot | ((rotDeg/90)<<8)
};

struct BridgeFrameHeader {
    uint32_t magic;         // kFrameMagic
    uint32_t status;        // BridgeStatus (kStatusOk => payloadBytes BGR888 follows)
    uint32_t width;         // upright width (even)
    uint32_t height;        // upright height (even)
    uint32_t payloadBytes;  // width * height * 3 when status == kStatusOk, else 0
    uint32_t greenMean8;    // fast RAW10 green luma mean for AE/low-light detection
    uint32_t displayRotDeg; // current display CW rotation
    uint32_t reserved;
    uint64_t seq;           // monotonic kernel camera frame sequence
};

static_assert(sizeof(BridgeRequest) == 24u, "BridgeRequest wire size");
static_assert(sizeof(BridgeFrameHeader) == 40u, "BridgeFrameHeader wire size");

constexpr const char *kAllowedUnlockDaemon = "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd";
constexpr const char *kAllowedFaceWorker   = "/Library/Application Support/org.unixnu.OPDFace/opd-face-worker";

// Validate username token (no path traversal, no slashes, non-empty).
inline bool isSafeUnixUsername(const std::string &user) {
    if (user.empty() || user.size() > 64u) return false;
    if (user == "." || user == "..") return false;
    for (char c : user) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

// Validate & normalize a user's passwd home directory path:
//   - absolute, non-empty, <= 512 bytes, no control characters / NUL
//   - no trailing slash, no empty ("//"), ".", or ".." path components
//   - never root "/" and never under world-writable temp dirs or /var/empty or /dev
inline std::string normalizeUserHomeDir(const std::string &homeDir) {
    if (homeDir.empty() || homeDir.size() > 512u || homeDir[0] != '/') return "";
    for (char c : homeDir) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7fu) return "";
    }
    size_t end = homeDir.size();
    while (end > 1u && homeDir[end - 1u] == '/') --end;
    if (end <= 1u) return "";
    const std::string norm = homeDir.substr(0u, end);

    size_t pos = 1u;
    while (pos <= norm.size()) {
        const size_t slash = norm.find('/', pos);
        const size_t compEnd = (slash == std::string::npos) ? norm.size() : slash;
        const size_t compLen = compEnd - pos;
        if (compLen == 0u) return "";
        if ((compLen == 1u && norm[pos] == '.') ||
            (compLen == 2u && norm[pos] == '.' && norm[pos + 1u] == '.')) {
            return "";
        }
        if (slash == std::string::npos) break;
        pos = slash + 1u;
    }

    static constexpr const char *kForbiddenRoots[] = {
        "/tmp", "/private/tmp", "/var/tmp", "/private/var/tmp",
        "/var/empty", "/private/var/empty", "/dev", "/users/shared"
    };
    auto asciiLower = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto matchesRoot = [&](const std::string &path, const char *root) -> bool {
        const size_t rlen = std::strlen(root);
        if (path.size() < rlen) return false;
        for (size_t i = 0u; i < rlen; ++i) {
            if (asciiLower(path[i]) != root[i]) return false;
        }
        return path.size() == rlen || path[rlen] == '/';
    };

    // On macOS APFS, /System/Volumes/Data/<path> aliases the exact same on-disk inodes
    // as /<path> and realpath() preserves the prefix verbatim.
    std::string effective = norm;
    static constexpr const char *kApfsDataPrefix = "/system/volumes/data";
    if (matchesRoot(norm, kApfsDataPrefix)) {
        const size_t plen = std::strlen(kApfsDataPrefix);
        if (norm.size() == plen) return ""; // Reject "/System/Volumes/Data" itself
        effective = norm.substr(plen);
    }
    for (const char *root : kForbiddenRoots) {
        if (matchesRoot(effective, root)) {
            return "";
        }
    }
    return norm;
}

inline bool isSafeUserHomeDir(const std::string &homeDir) {
    return !normalizeUserHomeDir(homeDir).empty();
}

// Canonicalize a validated user home directory via a caller-supplied realpath resolver.
// Resolver contract: return canonical path on success, or "" on failure (setting fatalErr=true
// on non-ENOENT errors such as ELOOP/EACCES/ENOTDIR to fail closed).
// Security invariant: if realpath succeeds, the canonical target MUST also pass
// normalizeUserHomeDir() so a symlink targeting /tmp, /private/tmp, /private/var/empty,
// /Users/Shared, or /System/Volumes/Data/... equivalents is rejected.
template <typename ResolveFn>
inline std::string resolveTrustedUserHomeDir(const std::string &rawHomeDir,
                                             ResolveFn &&resolvePath) {
    const std::string norm = normalizeUserHomeDir(rawHomeDir);
    if (norm.empty()) return "";
    bool fatalErr = false;
    const std::string canonical = resolvePath(norm, fatalErr);
    if (fatalErr) return "";
    if (!canonical.empty()) return normalizeUserHomeDir(canonical);
    return norm;
}

// Production POSIX home-dir resolver shared by opd-face-worker (allowMissingNonSymlink=true,
// so absent homes yield bridge_unavailable on connect) and OPDCameraExtension
// (allowMissingNonSymlink=false, failing closed if the user's home does not exist).
// When allowMissingNonSymlink is true and realpath() returns ENOENT, walks each path prefix
// with lstat() so dangling leaf OR ancestor symlinks still fail closed.
inline std::string resolveUserHomeDirPosix(const std::string &rawHomeDir,
                                           bool allowMissingNonSymlink) {
    return resolveTrustedUserHomeDir(
        rawHomeDir,
        [allowMissingNonSymlink](const std::string &path, bool &fatalErr) -> std::string {
            char resolved[PATH_MAX] = {};
            if (::realpath(path.c_str(), resolved) != nullptr) {
                return std::string(resolved);
            }
            const int err = errno;
            if (!allowMissingNonSymlink || err != ENOENT) {
                fatalErr = true;
                return "";
            }
            size_t pos = 1u;
            while (pos <= path.size()) {
                const size_t slash = path.find('/', pos);
                const std::string prefix = (slash == std::string::npos) ? path : path.substr(0u, slash);
                struct stat st = {};
                if (::lstat(prefix.c_str(), &st) == 0) {
                    if (S_ISLNK(st.st_mode)) {
                        fatalErr = true;
                        return "";
                    }
                } else if (errno == ENOENT) {
                    break;
                } else {
                    fatalErr = true;
                    return "";
                }
                if (slash == std::string::npos) break;
                pos = slash + 1u;
            }
            return "";
        });
}

inline std::string bridgeSockPathForHomeDir(const std::string &homeDir) {
    const std::string norm = normalizeUserHomeDir(homeDir);
    if (norm.empty()) return "";
    return norm + kBridgeRelSubpath;
}

inline std::string expectedCameraExtPathForHomeDir(const std::string &homeDir) {
    const std::string norm = normalizeUserHomeDir(homeDir);
    if (norm.empty()) return "";
    return norm + kCameraExtRelPath;
}

inline std::string bridgeSockPathForUser(const std::string &username) {
    if (!isSafeUnixUsername(username)) return "";
    return bridgeSockPathForHomeDir("/Users/" + username);
}

inline std::string expectedCameraExtPathForUser(const std::string &username) {
    if (!isSafeUnixUsername(username)) return "";
    return expectedCameraExtPathForHomeDir("/Users/" + username);
}

// Server-side check: only root opd-unlockd or opd-face-worker (verified via LOCAL_PEERTOKEN)
// may connect to the lockscreen front-camera frame bridge.
inline bool peerMayUseFaceBridge(uint32_t euid, const std::string &auditProgramPath) {
    if (euid != 0u) return false;
    return auditProgramPath == kAllowedUnlockDaemon || auditProgramPath == kAllowedFaceWorker;
}

// Client-side mutual check: opd-face-worker MUST verify via LOCAL_PEERTOKEN that the listening
// server is the exact OPDCamera.systemextension binary owned by the expected user (UID >= 500)
// inside that user's validated home directory before trusting any video frames from the socket.
inline bool peerIsTrustedCameraExtensionForHome(uint32_t serverEuid,
                                                uint32_t expectedUserUid,
                                                const std::string &serverAuditPath,
                                                const std::string &expectedHomeDir) {
    if (expectedUserUid < 500u || serverEuid != expectedUserUid) return false;
    const std::string expectPath = expectedCameraExtPathForHomeDir(expectedHomeDir);
    if (expectPath.empty()) return false;
    return serverAuditPath == expectPath;
}

inline bool peerIsTrustedCameraExtension(uint32_t serverEuid,
                                         uint32_t expectedUserUid,
                                         const std::string &serverAuditPath,
                                         const std::string &expectedUsername) {
    if (!isSafeUnixUsername(expectedUsername)) return false;
    return peerIsTrustedCameraExtensionForHome(serverEuid, expectedUserUid, serverAuditPath,
                                               "/Users/" + expectedUsername);
}

// Validate & clamp client request parameters so a peer can never force unbounded streaming.
inline BridgeRequest sanitizeBridgeRequest(const BridgeRequest &in) {
    BridgeRequest out = in;
    if (out.maxFrames < 1u) out.maxFrames = 1u;
    if (out.maxFrames > kMaxFrames) out.maxFrames = kMaxFrames;
    if (out.timeoutMs < 200u) out.timeoutMs = 200u;
    if (out.timeoutMs > kMaxSessionMs) out.timeoutMs = kMaxSessionMs;
    if (out.detEdge < kMinDetEdge) out.detEdge = kMinDetEdge;
    if (out.detEdge > kMaxDetEdge) out.detEdge = kMaxDetEdge;
    return out;
}

inline void computeBridgeDims(uint32_t rotCwDeg, uint32_t detEdge, uint32_t &outW, uint32_t &outH) {
    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    const uint32_t longSide = ((detEdge < kMinDetEdge ? kMinDetEdge : (detEdge > kMaxDetEdge ? kMaxDetEdge : detEdge)) + 1u) & ~1u;
    // Front SC820CS binned aspect ratio is 4:3 (1632x1224 -> 816x612)
    const uint32_t shortSide = ((longSide * 3u / 4u) + 1u) & ~1u;
    if (rot == 90u || rot == 270u) {
        outW = shortSide;
        outH = longSide;
    } else {
        outW = longSide;
        outH = shortSide;
    }
}

} // namespace opd_cam_face_bridge
