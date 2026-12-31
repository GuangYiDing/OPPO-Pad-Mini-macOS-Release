// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockMechanism.mm — Production macOS 27.3 AuthorizationPlugin for OPPO Pad Mini (OPD2515).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: OPDUnlockPlugin:pin, replacing loginwindow:login).
// Architecture empirically verified in Phase U1 on 26C5035r:
//   - Communicates with root LaunchDaemon opd-unlockd over /var/run/org.unixnu.opdunlock.sock
//   - Acquires direct touch mode via opd-unlockd (root kDevControl 0x27c6:0x9969) on Invoke,
//     and seamlessly restores trackpad mode on unlock/deactivate
//   - Renders fullscreen Liquid Glass NSWindow (canBecomeVisibleWithoutLogin=YES) supporting
//     4/6-digit PIN, 3x3 Pattern, and built-in Native Password + Touch QWERTY fallback
//   - Injects kAuthorizationEnvironmentUsername + kAuthorizationEnvironmentPassword into
//     AuthorizationContext and immediately wipes buffers with secureZero()
//   - Exposes OPDUnlockProvider callback abstraction for future Apple Watch BLE IRK proximity unlock

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <memory>
#include <string>

#include "OPDUnlockCore.h"
#include "OPDIdleDisplayStatus.h"
#include "OPDUnlockBridge.h"
#include "../../OPDFace/OPDFaceCore.h"

using namespace opd_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[OPDUnlockPlugin] %{public}s", msg);
}

bool daemonRpcWithTimeout(const std::string &reqJson, std::string &respJson, int timeoutSec) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { timeoutSec, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    return daemonRpcWithTimeout(reqJson, respJson, 4);
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

bool isVerifiedOpdBuiltinDisplay(CGDirectDisplayID d) {
    return d != kCGNullDirectDisplay && CGDisplayIsBuiltin(d) != 0 &&
           CGDisplayVendorNumber(d) == 0x0610 && CGDisplayModelNumber(d) == 0x2515;
}

CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    if (!isVerifiedOpdBuiltinDisplay(d)) return kCGErrorIllegalArgument;
    static SLSSetDisplayRotationFn fn = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = reinterpret_cast<SLSSetDisplayRotationFn>(dlsym(h, "SLSSetDisplayRotation"));
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

uint32_t readLiveDisplayRotationDeg(CGDirectDisplayID d) {
    if (d == kCGNullDirectDisplay) return 0u;
    return normalizeDisplayRotationDeg(static_cast<int>(llround(CGDisplayRotation(d))));
}

DisplayScaleTarget snapshotLivePortraitMode(CGDirectDisplayID d) {
    if (d == kCGNullDirectDisplay) return {};
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return {};
    const size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    const double hz = validRefreshRate(CGDisplayModeGetRefreshRate(cur));
    CGDisplayModeRelease(cur);
    if (!w || !h || w > UINT32_MAX || h > UINT32_MAX) return {};
    return {static_cast<uint32_t>(std::min(w, h)), static_cast<uint32_t>(std::max(w, h)), hz};
}

uint32_t readLiveEffectiveScaleMilli(CGDirectDisplayID d) {
    const uint32_t shortPt = snapshotLivePortraitMode(d).width;
    return shortPt ? clampDisplayScaleMilli(static_cast<uint32_t>(llround(1680000.0 / shortPt))) : 0u;
}

DisplayModeCandidate describeDisplayMode(CGDisplayModeRef mode) {
    return {CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
            CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode),
            CGDisplayModeGetRefreshRate(mode)};
}

DisplayScaleAlignmentResult applyHiDPIScaleForSession(CGDirectDisplayID d, const DisplayScaleTarget &target) {
    using Result = DisplayScaleAlignmentResult;
    if (!isVerifiedOpdBuiltinDisplay(d)) return Result::PermanentSkip;
    if (!target.width || !target.height) return Result::RetryableFailure;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return Result::RetryableFailure;
    const auto current = describeDisplayMode(cur);
    CGDisplayModeRelease(cur);

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return Result::RetryableFailure;
    auto modeAt = [modes](CFIndex index) {
        return reinterpret_cast<CGDisplayModeRef>(const_cast<void *>(CFArrayGetValueAtIndex(modes, index)));
    };
    const CFIndex count = CFArrayGetCount(modes);
    std::vector<DisplayModeCandidate> candidates;
    candidates.reserve(static_cast<size_t>(count));
    for (CFIndex i = 0; i < count; ++i) {
        candidates.push_back(describeDisplayMode(modeAt(i)));
    }

    const int index = chooseDisplayScaleTarget(candidates, target);
    if (index < 0) {
        CFRelease(modes);
        // During rotation a nonempty list can still contain only the old orientation.
        return Result::RetryableFailure;
    }
    const auto &best = candidates[index];
    if (!shouldReapplyDisplayMode(current, best)) {
        CFRelease(modes);
        return Result::AlreadyMatched;
    }

    if (!isVerifiedOpdBuiltinDisplay(d)) {
        CFRelease(modes);
        return Result::PermanentSkip;
    }
    CGDisplayConfigRef cfg = nullptr;
    CGError err = CGBeginDisplayConfiguration(&cfg);
    if (err == kCGErrorSuccess && !cfg) err = kCGErrorFailure;
    if (err == kCGErrorSuccess) {
        if (!isVerifiedOpdBuiltinDisplay(d)) {
            CGCancelDisplayConfiguration(cfg);
            CFRelease(modes);
            return Result::PermanentSkip;
        }
        err = CGConfigureDisplayWithDisplayMode(cfg, d, modeAt(index), nullptr);
        if (err == kCGErrorSuccess) {
            err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
        } else {
            CGCancelDisplayConfiguration(cfg);
        }
    }
    CFRelease(modes);
    if (err != kCGErrorSuccess) {
        pluginLog("Align HiDPI mode %zux%zu (%zux%zu px) failed err=%d",
                  best.width, best.height, best.pixelWidth, best.pixelHeight, static_cast<int>(err));
        return Result::RetryableFailure;
    }

    CGDisplayModeRef applied = CGDisplayCopyDisplayMode(d);
    if (!applied) {
        pluginLog("HiDPI mode unavailable after commit");
        return Result::RetryableFailure;
    }
    const auto actual = describeDisplayMode(applied);
    CGDisplayModeRelease(applied);
    if (shouldReapplyDisplayMode(actual, best)) {
        pluginLog("HiDPI readback %zux%zu (%zux%zu px) @ %.4f Hz, expected %zux%zu (%zux%zu px) @ %.4f Hz",
                  actual.width, actual.height, actual.pixelWidth, actual.pixelHeight, actual.refreshRate,
                  best.width, best.height, best.pixelWidth, best.pixelHeight, best.refreshRate);
        return Result::RetryableFailure;
    }
    pluginLog("Verified HiDPI mode %zux%zu (%zux%zu px) @ %.1f Hz",
              actual.width, actual.height, actual.pixelWidth, actual.pixelHeight, actual.refreshRate);
    return Result::AppliedVerified;
}

CGDirectDisplayID resolveBuiltinDisplayID(void) {
    CGDirectDisplayID ids[16] = {};
    uint32_t count = 0u;
    if (CGGetOnlineDisplayList(16u, ids, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (isVerifiedOpdBuiltinDisplay(ids[i])) return ids[i];
        }
    }
    return kCGNullDirectDisplay;
}

// Only the active flag is touched off the main queue. Delayed alignment and
// notification blocks retain this state independently of the mechanism's lifetime.
struct DisplayAlignmentSession {
    std::atomic<bool> active{true};
    uint32_t rotationRetries = 0u;
    DisplayScaleRetryState scaleRetries;
    DisplayScaleTarget lockedPortrait;

    // Capture before any rotation transaction, which can itself drop the rate.
    void lockScale(CGDirectDisplayID d, const DisplayAlignState &saved) {
        const auto live = snapshotLivePortraitMode(d);
        // A rotation-only snapshot must preserve both axes, including custom aspect ratios.
        const auto requested = computeLockscreenDisplayTarget(saved, 0u, 0u, live.refreshRate);
        lockedPortrait = requested.width ? requested : live;
    }
};

void alignSessionDisplayScale(std::shared_ptr<DisplayAlignmentSession> session, CGDirectDisplayID d, bool initial) {
    if (!session->active || !session->scaleRetries.begin()) return;
    // Retry a missing rotation-only snapshot until the first live mode is available.
    if (!initial && !session->lockedPortrait.width && isVerifiedOpdBuiltinDisplay(d)) {
        session->lockScale(d, {});
    }
    // Rotation can settle between the initial transaction and any retry.
    const uint32_t degrees = readLiveDisplayRotationDeg(d);
    auto target = session->lockedPortrait;
    if (degrees == 90u || degrees == 270u) std::swap(target.width, target.height);
    const auto result = applyHiDPIScaleForSession(d, target);
    const uint32_t delayMs = session->scaleRetries.finish(result, initial);
    if (!delayMs || !session->active) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (!session->active) return;
        session->scaleRetries.resume();
        // Re-resolve the built-in display and recheck the live backing before attempting a write.
        alignSessionDisplayScale(session, resolveBuiltinDisplayID(), false);
    });
}

NSRect currentBuiltinDisplayFrame(void) {
    CGDirectDisplayID d = resolveBuiltinDisplayID();
    // An external-only session still needs a login window.
    if (d == kCGNullDirectDisplay) d = CGMainDisplayID();
    for (NSScreen *scr in [NSScreen screens]) {
        NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
        if (num && num.unsignedIntValue == static_cast<uint32_t>(d)) {
            return scr.frame;
        }
    }
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    return scr ? scr.frame : NSMakeRect(0, 0, 672, 1008);
}

} // namespace

// Window subclass that accepts key/touch focus cleanly on the pre-login console
@interface OPDUnlockWindow : NSWindow
@end
@implementation OPDUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

// Future-proof unlock provider protocol (PIN / Pattern / Native / Apple Watch BLE IRK)
@protocol OPDUnlockProvider <NSObject>
@property (nonatomic, readonly) NSString *providerName;
- (void)startWithUnlockHandler:(void (^)(NSString *username, NSString *password))handler;
- (void)stop;
@end

struct OPDUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct OPDUnlockMechCtx {
    OPDUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    OPDUnlockWindow * __strong window;
    id __strong screenObserver;
    id __strong wakeObserver;
    id __strong sleepObserver;
    OPDUnlockFaceStateSink __strong faceStateSink;
    std::shared_ptr<std::atomic<bool>> alive;
    std::atomic<bool> completed{false};
    std::atomic<bool> deactivated{false};
    std::atomic<bool> touchAcquired{false};
    bool faceEnabled;
    bool faceEnrolled;
    bool faceRamArmed;
    bool faceAssetsReady;
    std::atomic<bool> faceScanInProgress{false};
    uint64_t faceScanGen = 0ULL;
    opd_unlock::PendingFaceUnlockHold pendingFaceHold;
    uint64_t pendingFaceGen = 0ULL;
    opd_face::FaceWakePolicy faceWakePolicy;
    std::shared_ptr<DisplayAlignmentSession> displaySession = std::make_shared<DisplayAlignmentSession>();
    std::vector<id<OPDUnlockProvider>> extraProviders;
};

static std::shared_ptr<std::string> makeSecureSecretPtr(std::string &&secret) {
    auto *p = new std::string(std::move(secret));
    return std::shared_ptr<std::string>(p, [](std::string *s) {
        if (s) {
            secureZeroString(*s);
            delete s;
        }
    });
}

static void cancelFaceScanAsync(OPDUnlockMechCtx *m) {
    if (!m) return;
    if (!m->faceScanInProgress.load(std::memory_order_acquire)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpcWithTimeout("{\"cmd\":\"cancel_face\"}", resp, 2);
    });
}

static void pushFaceState(OPDUnlockMechCtx *m, NSString *state, NSString *msg) {
    if (!m) return;
    OPDUnlockFaceStateSink sink = m->faceStateSink;
    if (!sink) return;
    if ([NSThread isMainThread]) {
        sink(state, msg);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            sink(state, msg);
        });
    }
}

static void completeUnlock(OPDUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag);

static void clearPendingFaceHoldOnMain(OPDUnlockMechCtx *m, bool resetUiToIdle) {
    if (!m) return;
    const bool wasArmed = m->pendingFaceHold.isArmed();
    m->pendingFaceHold.clear();
    m->pendingFaceGen++;
    if (resetUiToIdle && wasArmed &&
        !m->completed.load(std::memory_order_acquire) &&
        !m->deactivated.load(std::memory_order_acquire)) {
        pushFaceState(m, @"idle", @"轻点刷脸");
    }
}

static void startFaceScanOnMain(OPDUnlockMechCtx *m, const char *reason) {
    if (!m || !m->alive || !m->alive->load(std::memory_order_acquire) ||
        m->completed.load(std::memory_order_acquire) ||
        m->deactivated.load(std::memory_order_acquire)) return;
    if (!m->faceEnabled || !m->faceEnrolled || !m->faceRamArmed || !m->faceAssetsReady) return;
    if (m->pendingFaceHold.isValid(opd_idle::uptimeMs())) return; // already verified, waiting for swipe-up
    bool expected = false;
    if (!m->faceScanInProgress.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    const uint64_t myScanGen = ++m->faceScanGen;
    const uint32_t liveDispRot = readLiveDisplayRotationDeg(resolveBuiltinDisplayID());
    pushFaceState(m, @"scanning", @"正在识别面容...");
    pluginLog("Face scan started (reason=%s dispRot=%u)", reason, liveDispRot);

    std::shared_ptr<std::atomic<bool>> alive = m->alive;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (!alive->load(std::memory_order_acquire)) return;
        std::string resp;
        std::string req = "{\"cmd\":\"verify_face\",\"displayRotDeg\":" + std::to_string(liveDispRot) + "}";
        bool rpcOk = daemonRpcWithTimeout(req, resp, 8);

        bool ok = false;
        bool stillArmed = true;
        std::string errCode = rpcOk ? "timeout" : "daemon_unreachable";
        std::string user = "macos";
        std::string pass;
        if (rpcOk) {
            (void)json_detail::findJsonBool(resp, "ok", ok);
            (void)json_detail::findJsonString(resp, "error", errCode);
            (void)json_detail::findJsonString(resp, "username", user);
            (void)json_detail::findJsonString(resp, "password", pass);
            (void)json_detail::findJsonBool(resp, "faceRamArmed", stillArmed);
        }
        secureZeroString(resp);

        auto secretPass = makeSecureSecretPtr(std::move(pass));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!alive->load(std::memory_order_acquire)) return;
            m->faceScanInProgress.store(false, std::memory_order_release);
            if (m->completed.load(std::memory_order_acquire) ||
                m->deactivated.load(std::memory_order_acquire)) return;
            // Reject stale/cancelled scan results or results arriving after display turned off!
            opd_idle::Hardware hwNow = {};
            const bool screenNowOff = opd_idle::readHardware(hwNow) && (hwNow.screenOff != 0u);
            if (myScanGen != m->faceScanGen || screenNowOff) {
                pluginLog("Face scan result discarded (stale=%d screenOff=%d)",
                          (myScanGen != m->faceScanGen) ? 1 : 0, screenNowOff ? 1 : 0);
                if (screenNowOff) {
                    clearPendingFaceHoldOnMain(m, false);
                    pushFaceState(m, @"idle", @"轻点刷脸");
                }
                return;
            }
            if (ok && secretPass && !secretPass->empty()) {
                // iOS Face ID UX: hold verified credentials securely in RAM and wait for upward swipe.
                // Auto-expire after 30s or immediately on display sleep / PIN entry / teardown.
                const uint64_t nowMs = opd_idle::uptimeMs();
                m->pendingFaceHold.arm(user, std::move(*secretPass), nowMs);
                const uint64_t myGen = ++m->pendingFaceGen;
                pushFaceState(m, @"verified", @"已识别面容 · 向上轻扫以解锁");
                pluginLog("Face verified OK (iOS swipe-to-open ready, auto-expire=30s)");

                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                             static_cast<int64_t>(opd_unlock::kPendingFaceSwipeTimeoutMs) *
                                                 static_cast<int64_t>(NSEC_PER_MSEC)),
                               dispatch_get_main_queue(), ^{
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (m->pendingFaceGen == myGen &&
                        !m->completed.load(std::memory_order_acquire) &&
                        !m->deactivated.load(std::memory_order_acquire)) {
                        pluginLog("Pending face unlock expired after 30s without swipe");
                        clearPendingFaceHoldOnMain(m, true);
                    }
                });
            } else {
                if (errCode == "system_password_changed") {
                    m->faceRamArmed = false;
                    pushFaceState(m, @"need_pin", @"系统密码已变更，请输入系统登录密码");
                } else if (!stillArmed || errCode == "face_requires_pin_first") {
                    m->faceRamArmed = false;
                    pushFaceState(m, @"need_pin", @"需输入 PIN 以重新启用面容");
                } else if (errCode == "locked_out") {
                    pushFaceState(m, @"need_pin", @"已锁定，请稍后或输 PIN");
                } else if (errCode == "screen_off" || errCode == "cancelled") {
                    pushFaceState(m, @"idle", @"轻点刷脸");
                } else if (errCode == "spoof") {
                    pushFaceState(m, @"spoof", @"未通过活体检测，请输 PIN");
                } else if (errCode == "bridge_unavailable" || errCode == "camera_busy" ||
                           errCode == "bridge_untrusted_server") {
                    pushFaceState(m, @"unavailable", @"摄像头暂不可用，请输 PIN");
                } else {
                    pushFaceState(m, @"failed", @"未能识别，轻点重试");
                }
            }
        });
    });
}

static void evaluateFaceWakeOnMain(OPDUnlockMechCtx *m, const char *source) {
    if (!m || !m->alive || !m->alive->load(std::memory_order_acquire) ||
        m->completed.load(std::memory_order_acquire) ||
        m->deactivated.load(std::memory_order_acquire)) return;
    const bool ready = m->faceEnabled && m->faceEnrolled && m->faceRamArmed && m->faceAssetsReady;
    opd_idle::Hardware hw = {};
    const bool hwOk = opd_idle::readHardware(hw);
    const bool isOff = hwOk ? (hw.screenOff != 0u) : false;

    // Display turned off while waiting for swipe or scanning -> invalidate scan gen & wipe secret.
    if (isOff) {
        m->faceScanGen++;
        clearPendingFaceHoldOnMain(m, true);
    }

    opd_face::FaceWakeObservation obs;
    obs.nowMs          = opd_idle::uptimeMs();
    obs.hwValid        = hwOk;
    obs.screenOff      = isOff;
    obs.hwEpoch        = hwOk ? hw.epoch : 0ULL;
    obs.faceReady      = ready;
    obs.scanInProgress = m->faceScanInProgress.load(std::memory_order_acquire) ||
                         m->pendingFaceHold.isValid(obs.nowMs);

    const auto act = m->faceWakePolicy.evaluate(obs);
    if (!ready) {
        if (m->faceEnabled && m->faceEnrolled && !m->faceRamArmed) {
            pushFaceState(m, @"need_pin", @"开机后需先输入 PIN");
        }
        return;
    }
    if (act == opd_face::FaceWakeAction::AbortActiveScan) {
        pluginLog("Face scan aborted on screenOff (src=%s)", source);
        cancelFaceScanAsync(m);
        clearPendingFaceHoldOnMain(m, false);
        pushFaceState(m, @"idle", @"轻点刷脸");
    } else if (act == opd_face::FaceWakeAction::StartAutoScan) {
        startFaceScanOnMain(m, source);
    }
}

static void releaseTouchAsync(OPDUnlockMechCtx *m) {
    if (!m) return;
    if (!m->touchAcquired.exchange(false, std::memory_order_acq_rel)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpc("{\"cmd\":\"touch_release\"}", resp);
    });
}

static void teardownUnlockWindow(OPDUnlockMechCtx *m) {
    if (!m) return;
    void (^closeBlock)(void) = ^{
        OPDUnlockWindow *win = m->window;
        id obs = m->screenObserver;
        id wakeObs = m->wakeObserver;
        id sleepObs = m->sleepObserver;
        m->window = nil;
        m->screenObserver = nil;
        m->wakeObserver = nil;
        m->sleepObserver = nil;
        m->faceStateSink = nil;
        clearPendingFaceHoldOnMain(m, false);
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        if (wakeObs) {
            [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:wakeObs];
        }
        if (sleepObs) {
            [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:sleepObs];
        }
        if (win) {
            [win orderOut:nil];
            [win close];
        }
    };
    if ([NSThread isMainThread]) {
        closeBlock();
    } else {
        dispatch_async(dispatch_get_main_queue(), closeBlock);
    }
}

static void completeUnlock(OPDUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->completed.exchange(true, std::memory_order_acq_rel)) {
        secureZeroString(password);
        return;
    }
    m->displaySession->active = false;
    m->pendingFaceHold.clear();
    m->pendingFaceGen++;
    m->faceScanGen++;
    cancelFaceScanAsync(m);

    for (auto &prov : m->extraProviders) {
        [prov stop];
    }
    m->extraProviders.clear();

    // Release touch mode asynchronously so main-thread SetResult(Allow) never blocks on daemon mutex.
    releaseTouchAsync(m);

    // Keep the fullscreen frosted-wallpaper window visible showing the "已解锁，正在进入桌面..."
    // state during the ~0.5s authd handoff; opdMechDestroy/opdMechDeactivate immediately orderOut+close it.

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    // Immediately erase decrypted password from heap before returning to authd
    secureZeroString(password);

    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

static OSStatus opdMechInvoke(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // 0. Dev cold-boot auto-login fast path: active ONLY when boot-arg autologin=1 AND
    //    macOS native autoLoginUser + /etc/kcpassword are enabled, and strictly once per cold boot.
    //    Subsequent power-button locks (SACSwitchToLoginWindow) / logouts still show PIN/Pattern UI.
    {
        // Fast UFS 4.0 QD=16 cold boots can launch SecurityAgentHelper ~0.5-1.5s before launchd finishes
        // starting opd-unlockd; retry RPC briefly (up to 4s) until the daemon answers, with 0ms wait when ready.
        std::string autoResp;
        bool rpcOk = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (access(kDaemonSockPath, F_OK) == 0 &&
                daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                rpcOk = true;
                break;
            }
            usleep(100000);
        }
        if (rpcOk) {
            bool ok = false;
            std::string user, pass;
            (void)json_detail::findJsonBool(autoResp, "ok", ok);
            (void)json_detail::findJsonString(autoResp, "username", user);
            (void)json_detail::findJsonString(autoResp, "password", pass);
            secureZeroString(autoResp);
            if (ok && !user.empty() && !pass.empty()) {
                completeUnlock(m, user, pass, "boot_autologin");
                return noErr;
            }
            secureZeroString(pass);
        }
    }

    // 1. Acquire direct touch mode (switches trackpad -> touch inside root opd-unlockd)
    std::string acqResp;
    if (daemonRpc("{\"cmd\":\"touch_acquire\"}", acqResp)) {
        m->touchAcquired.store(true, std::memory_order_release);
        pluginLog("touch_acquire OK: %s", acqResp.c_str());
    } else {
        pluginLog("touch_acquire skipped (daemon unreachable)");
    }

    // 2. Fetch initial status JSON (fallback to safe native password JSON if daemon unreachable)
    std::string statusResp;
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"macos\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }

    // Parse persisted desktop display alignment state (strictly aligns lockscreen to last desktop orientation)
    DisplayAlignState savedDisplay;
    {
        bool hasDisp = false;
        uint64_t sc = 0;
        bool autoRot = true, locked = false, dynVol = true;
        if (json_detail::findJsonBool(statusResp, "displayStatePresent", hasDisp) && hasDisp) {
            (void)readDisplayRotationJson(statusResp, "displayRotationDeg", savedDisplay);
            (void)json_detail::findJsonU64(statusResp, "displayScaleMilli", sc);
            (void)json_detail::findJsonBool(statusResp, "autoRotateEnable", autoRot);
            (void)json_detail::findJsonBool(statusResp, "rotationLocked", locked);
            (void)json_detail::findJsonBool(statusResp, "dynamicVolumeKeys", dynVol);
            savedDisplay.hasSaved          = true;
            savedDisplay.scaleMilli        = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
            readDisplayLogicalSizeJson(statusResp, savedDisplay);
            savedDisplay.autoRotateEnable  = autoRot;
            savedDisplay.rotationLocked    = locked;
            savedDisplay.dynamicVolumeKeys = dynVol;
        }
    }
    auto displaySession = m->displaySession;

    // Parse Face Unlock status & arm sleep/wake low-power policy
    m->faceEnabled = false;
    m->faceEnrolled = false;
    m->faceRamArmed = false;
    m->faceAssetsReady = false;
    m->faceScanInProgress.store(false, std::memory_order_release);
    (void)json_detail::findJsonBool(statusResp, "faceEnabled", m->faceEnabled);
    (void)json_detail::findJsonBool(statusResp, "faceEnrolled", m->faceEnrolled);
    (void)json_detail::findJsonBool(statusResp, "faceRamArmed", m->faceRamArmed);
    (void)json_detail::findJsonBool(statusResp, "faceAssetsReady", m->faceAssetsReady);
    {
        opd_idle::Hardware hw = {};
        const bool hwOk = opd_idle::readHardware(hw);
        m->faceWakePolicy.onLockScreenInvoked(opd_idle::uptimeMs(), hwOk,
                                              hwOk ? (hw.screenOff != 0u) : false,
                                              hwOk ? hw.epoch : 0ULL);
    }

    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";
    std::shared_ptr<std::atomic<bool>> invokeAlive = m->alive;

    dispatch_async(dispatch_get_main_queue(), ^{
        if (!invokeAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
        if (!displaySession->active) return;
        // 3. Strictly align loginwindow built-in display rotation & HiDPI scale to the pre-shutdown/pre-lock
        //    desktop orientation BEFORE creating OPDUnlockWindow so the very first frame is aligned.
        CGDirectDisplayID mainDisp = resolveBuiltinDisplayID();
        uint32_t liveDeg = readLiveDisplayRotationDeg(mainDisp);
        uint32_t targetDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(liveDeg));

        if (savedDisplay.hasSaved && mainDisp != kCGNullDirectDisplay) {
            displaySession->lockScale(mainDisp, savedDisplay);
            if (targetDeg != liveDeg) {
                CGError rotErr = callSLSSetDisplayRotation(mainDisp, targetDeg);
                uint32_t afterDeg = readLiveDisplayRotationDeg(mainDisp);
                pluginLog("Align display rotation: %u -> %u deg (err=%d after=%u)",
                          liveDeg, targetDeg, static_cast<int>(rotErr), afterDeg);
                if (rotErr == 1014) {
                    // WindowServer blocks SLSSetDisplayRotation on loginwindow sessions;
                    // pre-login alignment is driven by system DisplaySets synced by opd-unlockd.
                    displaySession->rotationRetries = 2u;
                }
                liveDeg = afterDeg;
            }
            alignSessionDisplayScale(displaySession, mainDisp, true);
        }
        if (savedDisplay.hasRotation && mainDisp != kCGNullDirectDisplay) {
            // Keep kernel Opd2515DisplayRotation + dynamic volume keys aligned during lockscreen.
            uint32_t kernelRot = liveDeg;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(kernelRot) + "}", resp);
            });
        }

        NSRect scrFrame = currentBuiltinDisplayFrame();
        NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];

        OPDUnlockWindow *win = [[OPDUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        std::shared_ptr<std::atomic<bool>> verifyAlive = m->alive;
        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, OPDUnlockVerifyCallback done) {
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    if (!verifyAlive->load(std::memory_order_acquire)) return;
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = "macos";
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        auto passPtr = makeSecureSecretPtr(std::move(pass));
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) done(YES, nil, 0, 0, 5, NO);
                            std::string pLocal = passPtr ? *passPtr : std::string();
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, OPDUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : "macos";
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (!verifyAlive->load(std::memory_order_acquire)) return;
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                }
                secureZeroString(resp);

                // Even if opd-unlockd is dead, allow direct credential handoff to builtin:authenticate
                // so a crashed daemon can NEVER lock the user out!
                if (ok || !rpcOk) {
                    auto passPtr = makeSecureSecretPtr(std::string(pStr));
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(YES, nil, 0, 0, 5, NO);
                        std::string pPass = passPtr ? *passPtr : std::string();
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
                    });
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pin";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(OPDUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        std::shared_ptr<std::atomic<bool>> mechAlive = m->alive;
        auto onFaceBind = ^(OPDUnlockFaceStateSink sink) {
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceStateSink = sink;
            if (!m->faceEnabled || !m->faceEnrolled) {
                pushFaceState(m, @"hidden", nil);
            } else if (!m->faceAssetsReady) {
                pushFaceState(m, @"unavailable", @"面容组件未就绪");
            } else if (!m->faceRamArmed) {
                pushFaceState(m, @"need_pin", @"开机后需先输入 PIN");
            } else {
                pushFaceState(m, @"idle", @"准备识别面容");
                // Re-check after initial 380ms power-key lock grace window (0 camera power-up if screen turned off!)
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 380LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                    if (!mechAlive->load(std::memory_order_acquire)) return;
                    evaluateFaceWakeOnMain(m, "initial_grace");
                });
            }
        };

        auto onFaceRetry = ^{
            if (!mechAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
            opd_idle::Hardware hw = {};
            const bool hwOk = opd_idle::readHardware(hw);
            const bool off = hwOk ? (hw.screenOff != 0u) : false;
            const bool ready = m->faceEnabled && m->faceEnrolled && m->faceRamArmed && m->faceAssetsReady;
            if (m->faceWakePolicy.canManualRetry(opd_idle::uptimeMs(), off, ready,
                                                 m->faceScanInProgress.load(std::memory_order_acquire))) {
                startFaceScanOnMain(m, "manual_tap");
            }
        };

        auto onFaceSwipeUnlock = ^{
            if (!mechAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
            std::string user, pass;
            if (m->pendingFaceHold.consume(opd_idle::uptimeMs(), user, pass)) {
                m->pendingFaceGen++;
                pushFaceState(m, @"unlocked", @"正在进入桌面...");
                completeUnlock(m, user, pass, "face_swipe");
            } else {
                // Expired right before swipe -> return to idle so user can tap retry or enter PIN
                pushFaceState(m, @"idle", @"已过期，轻点重新刷脸");
            }
        };

        auto onFaceHeartbeat = ^{
            if (!mechAlive->load(std::memory_order_acquire)) return;
            // Reuses the existing 1Hz lockscreen clock tick (zero extra timers; frozen in sleep)
            evaluateFaceWakeOnMain(m, "clock_1hz");
        };

        auto onFaceCancel = ^{
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceScanGen++;
            cancelFaceScanAsync(m);
            clearPendingFaceHoldOnMain(m, false);
        };

        NSView *rootView = OPDCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative, onUpdatePrefs, onFetchStatus,
            onFaceBind, onFaceRetry, onFaceSwipeUnlock, onFaceHeartbeat, onFaceCancel);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        m->window = win;

        // Event-driven display sleep/wake observers (zero high-frequency polling)
        m->wakeObserver = [[[NSWorkspace sharedWorkspace] notificationCenter]
            addObserverForName:NSWorkspaceScreensDidWakeNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            evaluateFaceWakeOnMain(m, "screens_did_wake");
        }];
        m->sleepObserver = [[[NSWorkspace sharedWorkspace] notificationCenter]
            addObserverForName:NSWorkspaceScreensDidSleepNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            m->faceScanGen++;
            m->faceWakePolicy.onScreenSleep();
            clearPendingFaceHoldOnMain(m, true);
            if (!m->completed.load(std::memory_order_acquire) &&
                m->faceScanInProgress.load(std::memory_order_acquire)) {
                pluginLog("Face scan aborted on NSWorkspaceScreensDidSleep");
                cancelFaceScanAsync(m);
                pushFaceState(m, @"idle", @"轻点刷脸");
            }
        }];

        // Track display scale & rotation parameter updates (and guard against late loginwindow reset)
        __weak OPDUnlockWindow *weakWin = win;
        m->screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!mechAlive->load(std::memory_order_acquire)) return;
            OPDUnlockWindow *w = weakWin;
            if (!w || !displaySession->active || m->completed.load(std::memory_order_acquire)) return;
            CGDirectDisplayID d = resolveBuiltinDisplayID();
            uint32_t curDeg = readLiveDisplayRotationDeg(d);
            if (d != kCGNullDirectDisplay && savedDisplay.hasSaved) {
                // A late-arriving panel needs the same pre-rotation snapshot as at startup.
                const bool initial = !displaySession->lockedPortrait.width;
                if (initial) displaySession->lockScale(d, savedDisplay);
                const uint32_t wantDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(curDeg));
                if (curDeg != wantDeg && displaySession->rotationRetries < 2u) {
                    ++displaySession->rotationRetries;
                    CGError err = callSLSSetDisplayRotation(d, wantDeg);
                    pluginLog("Re-aligned display after screen-param drift: %u -> %u deg (err=%d try=%u)",
                              curDeg, wantDeg, static_cast<int>(err), displaySession->rotationRetries);
                    if (err == 1014) {
                        displaySession->rotationRetries = 2u;
                    }
                    curDeg = readLiveDisplayRotationDeg(d);
                }
                alignSessionDisplayScale(displaySession, d, initial);
            }
            NSRect f = currentBuiltinDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
            if (d == kCGNullDirectDisplay || !savedDisplay.hasRotation) return;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(curDeg) + "}", resp);
            });
        }];

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u backing=%.2f saved=%d",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  readLiveEffectiveScaleMilli(mainDisp),
                  scr ? (double)scr.backingScaleFactor : 2.0,
                  savedDisplay.hasSaved ? 1 : 0);
    });

    return errAuthorizationSuccess;
}

static OSStatus opdMechDeactivate(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    m->deactivated.store(true, std::memory_order_release);
    m->displaySession->active = false;
    cancelFaceScanAsync(m);
    dispatch_async(dispatch_get_main_queue(), ^{
        m->faceScanGen++;
        releaseTouchAsync(m);
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus opdMechDestroy(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DESTROY mech=%s", m->mechId);
    if (m->alive) m->alive->store(false, std::memory_order_release);
    m->displaySession->active = false;
    cancelFaceScanAsync(m);
    releaseTouchAsync(m);
    // Critical: on Allow, authd invokes Destroy directly without Deactivate.
    // Explicitly orderOut + close the window so AppKit/WindowServer do not keep
    // the NSScreenSaverWindowLevel+10 window covering the desktop until SecurityAgent exits (~11s).
    teardownUnlockWindow(m);
    // Defer delete onto main queue after any already-enqueued main-queue UI blocks drain
    // with alive == false, guaranteeing zero use-after-free.
    dispatch_async(dispatch_get_main_queue(), ^{
        delete m;
    });
    return errAuthorizationSuccess;
}

static OSStatus opdMechCreate(AuthorizationPluginRef inPlugin,
                              AuthorizationEngineRef inEngine,
                              AuthorizationMechanismId mechanismId,
                              AuthorizationMechanismRef *outMechanism) {
    OPDUnlockMechCtx *m = new OPDUnlockMechCtx();
    m->plugin = static_cast<OPDUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->alive = std::make_shared<std::atomic<bool>>(true);
    m->completed.store(false, std::memory_order_relaxed);
    m->touchAcquired.store(false, std::memory_order_relaxed);
    m->faceEnabled = false;
    m->faceEnrolled = false;
    m->faceRamArmed = false;
    m->faceAssetsReady = false;
    m->faceScanInProgress.store(false, std::memory_order_relaxed);
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus opdPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<OPDUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gOpdPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    opdPluginDestroy,
    opdMechCreate,
    opdMechInvoke,
    opdMechDeactivate,
    opdMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    OPDUnlockPluginCtx *p = new OPDUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gOpdPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
