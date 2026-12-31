// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-hotcorners.m
// Zero-TCC, Zero-Polling, Zero-UI Rounded-Corner Hot-Corner Daemon for OPPO Pad Mini (OPD2515).

#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <math.h>
#include <notify.h>
#include <os/log.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "opd-hotcorners-core.h"

typedef int CGSConnectionID;
typedef CFTypeRef CGSRegionRef;

extern CGError CGSNewConnection(const void *attr, CGSConnectionID *outCid);
extern CGError CGSGetEventPort(CGSConnectionID cid, mach_port_t *portOut);
extern CGError CGSNewRegionWithRectList(const CGRect *rects, uint32_t rectCount, CGSRegionRef *outRegion);
extern CGError CGSReleaseRegion(CGSRegionRef region);
extern CGError CGSSetBackgroundEventMaskAndShape(CGSConnectionID cid, uint32_t mask, CGSRegionRef shape);
extern CGEventRef CGEventCreateNextEvent(CGSConnectionID cid);

typedef OSStatus (*CoreDockGetActionsFn)(uint32_t actions[4], uint32_t modifiers[4]);
typedef OSStatus (*CoreDockSendNotifFn)(CFStringRef notification, void *unused);
typedef CGError (*SLSDisplayGetCornerRadiiFn)(CGDirectDisplayID display,
                                              double *r0, double *r1, double *r2, double *r3);
typedef CGError (*SLSRequestDisplaysIdleFn)(void);
typedef int (*SACLockScreenImmediateFn)(void);

#define OPD_DEFAULT_BUILTIN_RADIUS_PT (58.72)
#define OPD_CURTAIN_STATE_PATH        "/var/run/opd-unlock-curtain.state"

static os_log_t gLog = NULL;
static CGSConnectionID gCid = 0;
static CGSRegionRef gEmptyRegion = NULL;
static CGSRegionRef gTightRegion = NULL;
static CGSRegionRef gExpandedRegion[4] = {NULL, NULL, NULL, NULL};

static CoreDockGetActionsFn gGetCornerActions = NULL;
static CoreDockSendNotifFn gSendCoreDockNotif = NULL;
static SLSDisplayGetCornerRadiiFn gGetCornerRadii = NULL;
static SLSRequestDisplaysIdleFn gRequestDisplaysIdle = NULL;
static SACLockScreenImmediateFn gLockScreenImmediate = NULL;

static OpdCornerRect gTargetBounds = {0.0, 0.0, 1260.0, 840.0};
static double gCornerRadius[4] = {0.0, 0.0, 0.0, 0.0};
static double gBackingScale = OPD_HOTCORNER_DEFAULT_SCALE;

static OpdHotCornerState gState;
static dispatch_source_t gDwellTimer = NULL;
static IOPMAssertionID gDisableSaverAssertion = kIOPMNullAssertionID;
static bool gRespawnScheduled = false;

static uint32_t gActions[4] = {1, 1, 1, 1};
static uint32_t gModifiers[4] = {0, 0, 0, 0};
static double gCustomDelay = 0.0;

static void drainPendingCGSEvents(void);
static void unlockHysteresisToTightRegion(void);

static uint64_t monotonicNowNs(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void capStderrLogIfNeeded(void) {
    struct stat st;
    if (fstat(STDERR_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > (256 * 1024)) {
        (void)ftruncate(STDERR_FILENO, 0);
        (void)lseek(STDERR_FILENO, 0, SEEK_SET);
    }
}

static int32_t findUserProcessByPathSubstring(const char *comm, const char *pathSubstr) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, (int)getuid()};
    size_t bytes = 0;
    if (sysctl(mib, 4, NULL, &bytes, NULL, 0) != 0 || bytes == 0) return 0;
    size_t allocBytes = bytes + 16 * sizeof(struct kinfo_proc);
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(allocBytes);
    if (!procs) return 0;
    int32_t foundPid = 0;
    if (sysctl(mib, 4, procs, &allocBytes, NULL, 0) == 0) {
        size_t count = allocBytes / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < count; ++i) {
            pid_t pid = procs[i].kp_proc.p_pid;
            if (pid <= 0) continue;
            if (!comm || strcmp(procs[i].kp_proc.p_comm, comm) == 0) {
                char pathBuf[PROC_PIDPATHINFO_MAXSIZE];
                int n = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
                if (n > 0 && strstr(pathBuf, pathSubstr) != NULL) {
                    foundPid = (int32_t)pid;
                    break;
                }
            }
        }
    }
    free(procs);
    return foundPid;
}

static int32_t currentRunningDockPid(void) {
    return findUserProcessByPathSubstring("Dock", "/Dock.app/Contents/MacOS/Dock");
}

static bool isAppsLauncherBackendRunning(void) {
    if (findUserProcessByPathSubstring(NULL, "/Siri AI.app/Contents/MacOS/Siri AI") > 0) return true;
    if (findUserProcessByPathSubstring(NULL, "/Spotlight.app/Contents/MacOS/Spotlight") > 0) return true;
    if (findUserProcessByPathSubstring(NULL, "/Launchpad.app/Contents/MacOS/Launchpad") > 0) return true;
    return false;
}

static void kickstartCampoForAppsIfNeeded(void) {
    if (access("/System/Applications/Siri AI.app/Contents/MacOS/Siri AI", X_OK) != 0) return;
    char svc[64];
    snprintf(svc, sizeof(svc), "gui/%u/com.apple.campo", (unsigned)getuid());
    char *const argv[] = {"/bin/launchctl", "kickstart", svc, NULL};
    pid_t pid = 0;
    char **envp = _NSGetEnviron() ? *_NSGetEnviron() : NULL;
    if (posix_spawn(&pid, "/bin/launchctl", NULL, NULL, argv, envp) == 0 && pid > 0) {
        int status = 0;
        (void)waitpid(pid, &status, 0);
    }
}

static void releaseDisableSaverAssertion(void) {
    if (gDisableSaverAssertion != kIOPMNullAssertionID) {
        IOPMAssertionRelease(gDisableSaverAssertion);
        gDisableSaverAssertion = kIOPMNullAssertionID;
    }
}

static void acquireDisableSaverAssertion(void) {
    if (gDisableSaverAssertion != kIOPMNullAssertionID) return;
    IOPMAssertionID aid = kIOPMNullAssertionID;
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("opd-hotcorners Disable Screen Saver corner"),
                                    &aid) == kIOReturnSuccess) {
        gDisableSaverAssertion = aid;
    }
}

static void respawnForStaleIPC(const char *reason, int32_t code) {
    releaseDisableSaverAssertion();
    os_log_error(gLog, "%{public}s (%d); exiting for launchd respawn", reason, code);
    capStderrLogIfNeeded();
    fprintf(stderr, "[opd-hotcorners] %s (%d); exiting for launchd respawn\n", reason, code);
    fflush(stderr);
    _exit(1);
}

static void tryScheduleQuiescentRespawn(const char *reason) {
    if (!gState.pendingCoreDockRespawn || gRespawnScheduled) return;
    if (!opdHotCornerCanRespawnQuiescent(&gState,
                                         gDwellTimer != NULL,
                                         gDisableSaverAssertion != kIOPMNullAssertionID)) {
        return;
    }
    gRespawnScheduled = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200ULL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        gRespawnScheduled = false;
        if (opdHotCornerCanRespawnQuiescent(&gState,
                                            gDwellTimer != NULL,
                                            gDisableSaverAssertion != kIOPMNullAssertionID) &&
            currentRunningDockPid() > 0) {
            respawnForStaleIPC(reason, -4959);
        }
    });
}

static void cancelDwellTimer(void) {
    opdHotCornerCancelDwell(&gState);
    if (gDwellTimer) {
        dispatch_source_cancel(gDwellTimer);
        gDwellTimer = NULL;
    }
}

static bool anyMouseButtonPressed(void) {
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) return true;
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonRight)) return true;
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonCenter)) return true;
    return false;
}

static bool queryLiveCursor(OpdCornerPoint *outPt, uint64_t *outFlags) {
    CGEventRef curEv = CGEventCreate(NULL);
    if (!curEv) return false;
    CGPoint p = CGEventGetLocation(curEv);
    if (outPt) *outPt = opdCornerPointMake(p.x, p.y);
    if (outFlags) *outFlags = (uint64_t)CGEventGetFlags(curEv);
    CFRelease(curEv);
    return true;
}

static bool isCurtainLockActive(void) {
    int fd = open(OPD_CURTAIN_STATE_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    char ch = '\0';
    ssize_t n = read(fd, &ch, 1);
    close(fd);
    return (n == 1 && ch == '1');
}

static bool isSessionUnlockedOnConsole(void) {
    if (isCurtainLockActive()) return false;
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return false;
    bool ok = true;
    CFBooleanRef onConsole = (CFBooleanRef)CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
    if (!onConsole || CFGetTypeID(onConsole) != CFBooleanGetTypeID() || !CFBooleanGetValue(onConsole)) {
        ok = false;
    }
    CFBooleanRef locked = (CFBooleanRef)CFDictionaryGetValue(dict, CFSTR("CGSSessionScreenIsLocked"));
    if (locked && CFGetTypeID(locked) == CFBooleanGetTypeID() && CFBooleanGetValue(locked)) {
        ok = false;
    }
    CFRelease(dict);
    return ok;
}

static uint32_t readDockIntPref(CFStringRef key, uint32_t fallback) {
    CFPropertyListRef val = CFPreferencesCopyAppValue(key, CFSTR("com.apple.dock"));
    if (!val) return fallback;
    uint32_t out = fallback;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int32_t tmp = (int32_t)fallback;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &tmp) && tmp >= 0) {
            out = (uint32_t)tmp;
        }
    }
    CFRelease(val);
    return out;
}

static void refreshHotCornerConfig(bool allowCoreDock) {
    bool gotCoreDock = false;
    const int32_t dockPid = allowCoreDock ? currentRunningDockPid() : 0;
    if (allowCoreDock && dockPid > 0 && gState.boundDockPid > 0 && dockPid != gState.boundDockPid) {
        gState.pendingCoreDockRespawn = true;
    }
    if (allowCoreDock && dockPid > 0 && gGetCornerActions && !gState.pendingCoreDockRespawn) {
        uint32_t act[4] = {1, 1, 1, 1};
        uint32_t mod[4] = {0, 0, 0, 0};
        OSStatus st = gGetCornerActions(act, mod);
        opdHotCornerOnCoreDockResult(&gState, dockPid, (int32_t)st);
        if (st == noErr) {
            for (int i = 0; i < 4; ++i) {
                gActions[i] = act[i];
                gModifiers[i] = mod[i];
            }
            gotCoreDock = true;
        }
    }
    if (!gotCoreDock) {
        CFPreferencesAppSynchronize(CFSTR("com.apple.dock"));
        gActions[kOpdCornerTL] = readDockIntPref(CFSTR("wvous-tl-corner"), 1);
        gActions[kOpdCornerTR] = readDockIntPref(CFSTR("wvous-tr-corner"), 1);
        gActions[kOpdCornerBL] = readDockIntPref(CFSTR("wvous-bl-corner"), 1);
        gActions[kOpdCornerBR] = readDockIntPref(CFSTR("wvous-br-corner"), 1);
        gModifiers[kOpdCornerTL] = readDockIntPref(CFSTR("wvous-tl-modifier"), 0);
        gModifiers[kOpdCornerTR] = readDockIntPref(CFSTR("wvous-tr-modifier"), 0);
        gModifiers[kOpdCornerBL] = readDockIntPref(CFSTR("wvous-bl-modifier"), 0);
        gModifiers[kOpdCornerBR] = readDockIntPref(CFSTR("wvous-br-modifier"), 0);
    }

    CFPropertyListRef delayVal = CFPreferencesCopyAppValue(CFSTR("wvous-corner-action-delay"),
                                                           CFSTR("com.apple.dock"));
    double d = 0.0;
    if (delayVal) {
        if (CFGetTypeID(delayVal) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)delayVal, kCFNumberDoubleType, &d);
        }
        CFRelease(delayVal);
    }
    gCustomDelay = opdHotCornerSanitizeDelay(d);
}

static void applyBackgroundRegion(CGSRegionRef region, uint32_t mask, const char *tag) {
    if (gCid == 0) return;
    CGSRegionRef target = region ? region : gEmptyRegion;
    if (!target) return;
    CGError err = CGSSetBackgroundEventMaskAndShape(gCid, region ? mask : 0u, target);
    if (err != kCGErrorSuccess) {
        os_log_error(gLog, "CGSSetBackgroundEventMaskAndShape(%{public}s) failed: %d", tag, err);
    }
}

static uint32_t toCGRects(const OpdCornerRect *src, uint32_t n, CGRect *dst) {
    for (uint32_t i = 0; i < n; ++i) {
        dst[i] = CGRectMake(src[i].x, src[i].y, src[i].w, src[i].h);
    }
    return n;
}

static void rebuildCornerRegions(void) {
    releaseDisableSaverAssertion();
    if (gTightRegion) {
        CGSReleaseRegion(gTightRegion);
        gTightRegion = NULL;
    }
    for (int i = 0; i < 4; ++i) {
        if (gExpandedRegion[i]) {
            CGSReleaseRegion(gExpandedRegion[i]);
            gExpandedRegion[i] = NULL;
        }
    }
    if (!gEmptyRegion) {
        CGRect zeroRect = CGRectZero;
        if (CGSNewRegionWithRectList(&zeroRect, 0, &gEmptyRegion) != kCGErrorSuccess) {
            gEmptyRegion = NULL;
        }
    }

    enum { kMaxScanRects = 1024 };
    OpdCornerRect coreRects[kMaxScanRects];
    CGRect cgRects[kMaxScanRects];
    uint32_t total = 0;
    for (int c = 0; c < 4; ++c) {
        total += opdHotCornerAppendRectsEx(c, false, gTargetBounds, gCornerRadius[c], gBackingScale,
                                           coreRects + total, kMaxScanRects - total);
    }
    if (total > 0) {
        toCGRects(coreRects, total, cgRects);
        CGError err = CGSNewRegionWithRectList(cgRects, total, &gTightRegion);
        if (err != kCGErrorSuccess) {
            os_log_error(gLog, "CGSNewRegionWithRectList(tight) failed: %d", err);
            gTightRegion = NULL;
        }
    }

    for (int locked = 0; locked < 4; ++locked) {
        uint32_t n = 0;
        for (int c = 0; c < 4; ++c) {
            n += opdHotCornerAppendRectsEx(c, (c == locked), gTargetBounds, gCornerRadius[c], gBackingScale,
                                           coreRects + n, kMaxScanRects - n);
        }
        if (n > 0) {
            toCGRects(coreRects, n, cgRects);
            CGError err = CGSNewRegionWithRectList(cgRects, n, &gExpandedRegion[locked]);
            if (err != kCGErrorSuccess) {
                os_log_error(gLog, "CGSNewRegionWithRectList(expanded[%d]) failed: %d", locked, err);
                gExpandedRegion[locked] = NULL;
            }
        }
    }

    opdHotCornerResetActive(&gState);
    applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "tight");
}

static double queryDisplayBackingScale(CGDirectDisplayID displayID, OpdCornerRect bounds) {
    double scale = OPD_HOTCORNER_DEFAULT_SCALE;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);
    if (mode) {
        size_t pxW = CGDisplayModeGetPixelWidth(mode);
        size_t ptW = CGDisplayModeGetWidth(mode);
        CFRelease(mode);
        if (pxW > 0 && ptW > 0) {
            scale = (double)pxW / (double)ptW;
        }
    } else if (bounds.w > 0.0) {
        size_t pxW = CGDisplayPixelsWide(displayID);
        if (pxW > 0) {
            scale = (double)pxW / bounds.w;
        }
    }
    return opdHotCornerSanitizeScale(scale);
}

static void refreshDisplayGeometry(void) {
    enum { kMaxDisplays = 16 };
    CGDirectDisplayID displays[kMaxDisplays];
    OpdHotCornerDisplayDesc descs[kMaxDisplays];
    uint32_t dispCount = 0;
    bool isOpdPanel = false;
    CGDirectDisplayID targetID = kCGNullDirectDisplay;

    if (CGGetActiveDisplayList(kMaxDisplays, displays, &dispCount) == kCGErrorSuccess && dispCount > 0) {
        for (uint32_t i = 0; i < dispCount; ++i) {
            descs[i].displayID = displays[i];
            descs[i].vendorID = CGDisplayVendorNumber(displays[i]);
            descs[i].productID = CGDisplayModelNumber(displays[i]);
            descs[i].isBuiltin = CGDisplayIsBuiltin(displays[i]) ? true : false;
        }
        targetID = opdHotCornerSelectTargetDisplay(descs, dispCount, &isOpdPanel);
    } else {
        dispCount = 0;
    }

    if (targetID == kCGNullDirectDisplay) {
        for (int c = 0; c < 4; ++c) gCornerRadius[c] = 0.0;
        rebuildCornerRegions();
        return;
    }

    CGRect b = CGDisplayBounds(targetID);
    OpdCornerRect candidate = opdCornerRectMake(b.origin.x, b.origin.y, b.size.width, b.size.height);
    if (opdCornerRectIsValid(candidate)) {
        gTargetBounds = candidate;
    }
    gBackingScale = queryDisplayBackingScale(targetID, gTargetBounds);

    double queried[4] = {0.0, 0.0, 0.0, 0.0};
    bool gotRadii = false;
    if (gGetCornerRadii &&
        gGetCornerRadii(targetID, &queried[0], &queried[1], &queried[2], &queried[3]) == kCGErrorSuccess) {
        gotRadii = true;
    }
    opdHotCornerEffectiveRadii(isOpdPanel, gotRadii, queried, OPD_DEFAULT_BUILTIN_RADIUS_PT, gCornerRadius);

    if (dispCount > 1) {
        const CGDirectDisplayID targetPrimary = CGDisplayPrimaryDisplay(targetID);
        OpdCornerRect others[kMaxDisplays];
        uint32_t otherCount = 0;
        for (uint32_t i = 0; i < dispCount; ++i) {
            if (displays[i] == targetID ||
                CGDisplayPrimaryDisplay(displays[i]) == targetPrimary ||
                CGDisplayMirrorsDisplay(displays[i]) == targetID ||
                CGDisplayMirrorsDisplay(targetID) == displays[i]) {
                continue;
            }
            CGRect ob = CGDisplayBounds(displays[i]);
            OpdCornerRect orct = opdCornerRectMake(ob.origin.x, ob.origin.y, ob.size.width, ob.size.height);
            if (opdCornerRectIsValid(orct)) {
                others[otherCount++] = orct;
            }
        }
        for (int c = 0; c < 4; ++c) {
            if (opdHotCornerIsSharedEdgeCorner(c, gTargetBounds, gCornerRadius[c], others, otherCount)) {
                gCornerRadius[c] = 0.0;
            }
        }
    }

    rebuildCornerRegions();
    os_log_info(gLog, "display=0x%x panel=%d scale=%.2f bounds=(%.0f,%.0f %.0fx%.0f) radii=(%.2f,%.2f,%.2f,%.2f)",
                targetID, isOpdPanel ? 1 : 0, gBackingScale,
                gTargetBounds.x, gTargetBounds.y, gTargetBounds.w, gTargetBounds.h,
                gCornerRadius[0], gCornerRadius[1], gCornerRadius[2], gCornerRadius[3]);
    capStderrLogIfNeeded();
    fprintf(stderr, "[opd-hotcorners] display=0x%x scale=%.2f bounds=(%.0f,%.0f %.0fx%.0f) radii=(%.2f,%.2f,%.2f,%.2f)\n",
            targetID, gBackingScale, gTargetBounds.x, gTargetBounds.y, gTargetBounds.w, gTargetBounds.h,
            gCornerRadius[0], gCornerRadius[1], gCornerRadius[2], gCornerRadius[3]);
    fflush(stderr);
}

static void displayReconfigCallback(CGDirectDisplayID display,
                                    CGDisplayChangeSummaryFlags flags,
                                    void *userInfo) {
    (void)display;
    (void)userInfo;
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    @autoreleasepool {
        cancelDwellTimer();
        refreshDisplayGeometry();
        tryScheduleQuiescentRespawn("post-reconfig CoreDock reconnect");
    }
}

static void unlockHysteresisToTightRegion(void) {
    cancelDwellTimer();
    releaseDisableSaverAssertion();
    opdHotCornerResetActive(&gState);
    applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "restore-tight");
    tryScheduleQuiescentRespawn("post-exit CoreDock reconnect");
}

static void sendCoreDockAction(CFStringRef notifName) {
    if (!gSendCoreDockNotif) return;
    OSStatus st = gSendCoreDockNotif(notifName, NULL);
    const int32_t dockPid = currentRunningDockPid();
    opdHotCornerOnCoreDockResult(&gState, dockPid, (int32_t)st);
    if (st != noErr && gState.pendingCoreDockRespawn && dockPid > 0) {
        respawnForStaleIPC("CoreDockSendNotification failed against running Dock", (int32_t)st);
    }
}

static void openApplicationAtPath(NSString *path) {
    NSURL *url = [NSURL fileURLWithPath:path];
    if (!url) return;
    [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                          configuration:[NSWorkspaceOpenConfiguration configuration]
                                      completionHandler:nil];
}

static void executeCornerAction(int corner, uint32_t action, OpdCornerPoint nowPt) {
    if (anyMouseButtonPressed() || !isSessionUnlockedOnConsole()) {
        unlockHysteresisToTightRegion();
        return;
    }
    if (!opdHotCornerTryCommitTriggerEx(&gState, corner, nowPt, gTargetBounds,
                                        gCornerRadius, gBackingScale, monotonicNowNs())) {
        if (gState.lockedCorner < 0 && gState.dwellCorner < 0) {
            applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "cooldown-restore-tight");
            tryScheduleQuiescentRespawn("cooldown CoreDock reconnect");
        }
        return;
    }

    if (gExpandedRegion[corner] != NULL) {
        applyBackgroundRegion(gExpandedRegion[corner], kOpdHotCornerBgEventMask, "expanded");
    }
    OpdCornerPoint postShapePt = nowPt;
    if (queryLiveCursor(&postShapePt, NULL) &&
        !opdHotCornerHysteresisArcContainsEx(corner, gTargetBounds, gCornerRadius[corner],
                                             gBackingScale, postShapePt)) {
        unlockHysteresisToTightRegion();
        return;
    }

    os_log_info(gLog, "trigger corner=%d action=%u at (%.1f, %.1f)", corner, action, nowPt.x, nowPt.y);
    capStderrLogIfNeeded();
    fprintf(stderr, "[opd-hotcorners] trigger corner=%d action=%u at (%.1f, %.1f)\n",
            corner, action, nowPt.x, nowPt.y);
    fflush(stderr);

    switch (action) {
        case 2: // Mission Control
        case 8:
            sendCoreDockAction(CFSTR("com.apple.expose.awake"));
            return;
        case 3: // Application Windows
            sendCoreDockAction(CFSTR("com.apple.expose.front.awake"));
            return;
        case 4: // Show Desktop
            sendCoreDockAction(CFSTR("com.apple.showdesktop.awake"));
            return;
        case 11: { // Launchpad / Apps (hosted by com.apple.campo on macOS 27+)
            if (!isAppsLauncherBackendRunning()) {
                kickstartCampoForAppsIfNeeded();
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 650ULL * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{
                    if (isSessionUnlockedOnConsole()) {
                        sendCoreDockAction(CFSTR("com.apple.launchpad.toggle"));
                    }
                });
                return;
            }
            sendCoreDockAction(CFSTR("com.apple.launchpad.toggle"));
            return;
        }
        case 5: // Start Screen Saver
            openApplicationAtPath(@"/System/Library/CoreServices/ScreenSaverEngine.app");
            return;
        case 6: // Disable Screen Saver while resting in corner
            acquireDisableSaverAssertion();
            return;
        case 10: // Put Display to Sleep
            if (gRequestDisplaysIdle) {
                (void)gRequestDisplaysIdle();
            }
            unlockHysteresisToTightRegion();
            return;
        case 12: // Notification Center
            openApplicationAtPath(@"/System/Library/CoreServices/NotificationCenter.app");
            return;
        case 13: // Lock Screen
            if (gLockScreenImmediate) {
                gLockScreenImmediate();
            }
            unlockHysteresisToTightRegion();
            return;
        case 14: { // Quick Note
            NSURL *qn = [NSURL URLWithString:@"applenotes://quicknote"];
            if (qn) {
                [[NSWorkspace sharedWorkspace] openURL:qn];
            }
            return;
        }
        default:
            return;
    }
}

static void handleMouseEntered(CGPoint pt, CGEventFlags flags) {
    if (!isSessionUnlockedOnConsole()) {
        if (gState.lockedCorner >= 0 || gState.dwellCorner >= 0) {
            unlockHysteresisToTightRegion();
        }
        return;
    }

    OpdCornerPoint entryPt = opdCornerPointMake(pt.x, pt.y);
    OpdCornerPoint livePt = entryPt;
    if (!queryLiveCursor(&livePt, NULL)) {
        livePt = entryPt;
    }

    // Reconcile any stale cross-corner dwell/lock BEFORE early returns:
    bool clearedDwell = false;
    bool clearedLock = false;
    if (opdHotCornerReconcileStaleActiveEx(&gState, livePt, gTargetBounds, gCornerRadius,
                                           gBackingScale, &clearedDwell, &clearedLock)) {
        if (clearedDwell) cancelDwellTimer();
        if (clearedLock) releaseDisableSaverAssertion();
        if (gState.dwellCorner < 0 && gState.lockedCorner < 0) {
            applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "stale-active-reset");
        }
    }

    if (anyMouseButtonPressed()) {
        tryScheduleQuiescentRespawn("button-held CoreDock reconnect");
        return;
    }

    int corner = opdHotCornerClassifyEx(entryPt, gTargetBounds, gCornerRadius, gBackingScale);
    if (corner < 0) return;

    bool clearedStaleActive = false;
    const bool canEnter = opdHotCornerCanEnterEx(&gState, corner, livePt, gTargetBounds,
                                                 gCornerRadius, gBackingScale, &clearedStaleActive);
    if (clearedStaleActive) {
        cancelDwellTimer();
        releaseDisableSaverAssertion();
        applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "stale-lock-reset");
    }
    if (!canEnter) {
        tryScheduleQuiescentRespawn("idle CoreDock reconnect");
        return;
    }

    refreshHotCornerConfig(true);
    uint32_t action = gActions[corner];
    uint32_t reqMods = gModifiers[corner];
    if (action <= 1) {
        tryScheduleQuiescentRespawn("unconfigured-corner CoreDock reconnect");
        return;
    }
    if (!opdHotCornerModifiersMatch((uint64_t)flags, reqMods)) {
        return;
    }

    cancelDwellTimer();
    opdHotCornerBeginDwell(&gState, corner);
    if (gExpandedRegion[corner] != NULL) {
        applyBackgroundRegion(gExpandedRegion[corner], kOpdHotCornerBgEventMask, "dwell-expanded");
    }
    OpdCornerPoint postShapePt = livePt;
    if (queryLiveCursor(&postShapePt, NULL) &&
        !opdHotCornerHysteresisArcContainsEx(corner, gTargetBounds, gCornerRadius[corner],
                                             gBackingScale, postShapePt)) {
        unlockHysteresisToTightRegion();
        return;
    }

    double dwell = opdHotCornerComputeDwell(action, gCustomDelay);
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!timer) {
        unlockHysteresisToTightRegion();
        return;
    }
    gDwellTimer = timer;
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(dwell * (double)NSEC_PER_SEC)),
                              DISPATCH_TIME_FOREVER,
                              8ULL * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(timer, ^{
        @autoreleasepool {
            drainPendingCGSEvents();
            if (gDwellTimer == timer) {
                gDwellTimer = NULL;
                OpdCornerPoint nowPt = entryPt;
                uint64_t nowFlags = (uint64_t)flags;
                (void)queryLiveCursor(&nowPt, &nowFlags);
                if (opdHotCornerHysteresisArcContainsEx(corner, gTargetBounds, gCornerRadius[corner],
                                                        gBackingScale, nowPt) &&
                    opdHotCornerModifiersMatch(nowFlags, reqMods) &&
                    !anyMouseButtonPressed()) {
                    executeCornerAction(corner, action, nowPt);
                } else {
                    opdHotCornerCancelDwell(&gState);
                    if (gState.lockedCorner < 0) {
                        applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "aborted-dwell-tight");
                    }
                    tryScheduleQuiescentRespawn("aborted-dwell CoreDock reconnect");
                }
            }
            dispatch_source_cancel(timer);
        }
    });
    dispatch_resume(timer);
}

static void handleMouseExited(CGPoint pt) {
    OpdCornerPoint exitPt = opdCornerPointMake(pt.x, pt.y);
    OpdCornerPoint livePt = exitPt;
    const bool hasLive = queryLiveCursor(&livePt, NULL);
    bool cancelledDwell = false;
    bool unlockedCorner = false;
    if (opdHotCornerOnExitArcEx(&gState, exitPt, hasLive, livePt, gTargetBounds,
                                gCornerRadius, gBackingScale,
                                &cancelledDwell, &unlockedCorner)) {
        unlockHysteresisToTightRegion();
    } else {
        if (cancelledDwell) {
            cancelDwellTimer();
        }
        tryScheduleQuiescentRespawn("mouse-exit CoreDock reconnect");
    }
}

static void drainPendingCGSEvents(void) {
    if (gCid == 0) return;
    CGEventRef ev = NULL;
    while ((ev = CGEventCreateNextEvent(gCid)) != NULL) {
        CGEventType type = CGEventGetType(ev);
        CGPoint pt = CGEventGetLocation(ev);
        CGEventFlags flags = CGEventGetFlags(ev);
        if ((uint32_t)type == (uint32_t)NSEventTypeMouseEntered) {
            handleMouseEntered(pt, flags);
        } else if ((uint32_t)type == (uint32_t)NSEventTypeMouseExited) {
            handleMouseExited(pt);
        } else if (type == kCGEventLeftMouseDown) {
            if (gDwellTimer != NULL) {
                cancelDwellTimer();
                if (gState.lockedCorner < 0) {
                    applyBackgroundRegion(gTightRegion, kOpdHotCornerBgEventMask, "mousedown-restore-tight");
                }
            }
        }
        CFRelease(ev);
    }
}

static void cgsEventPortCallback(CFMachPortRef port, void *msg, CFIndex size, void *info) {
    (void)port;
    (void)msg;
    (void)size;
    (void)info;

    @autoreleasepool {
        drainPendingCGSEvents();
    }
}

static void cgsPortInvalidatedCallback(CFMachPortRef port, void *info) {
    (void)port;
    (void)info;
    respawnForStaleIPC("WindowServer CGS event port invalidated", -1);
}

static void initDynamicSymbols(void) {
    void *appSvc = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
    if (appSvc) {
        gGetCornerActions = (CoreDockGetActionsFn)dlsym(appSvc, "CoreDockGetExposeCornerActionsWithModifiers");
        gSendCoreDockNotif = (CoreDockSendNotifFn)dlsym(appSvc, "CoreDockSendNotification");
    }
    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    if (sl) {
        gGetCornerRadii = (SLSDisplayGetCornerRadiiFn)dlsym(sl, "SLSDisplayGetCornerRadii");
        gRequestDisplaysIdle = (SLSRequestDisplaysIdleFn)dlsym(sl, "SLSDisplayManagerRequestDisplaysIdle");
    }
    void *login = dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY);
    if (login) {
        gLockScreenImmediate = (SACLockScreenImmediateFn)dlsym(login, "SACLockScreenImmediate");
    }
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        capStderrLogIfNeeded();
        gLog = os_log_create("org.unixnu.opd-hotcorners", "daemon");
        opdHotCornerStateInit(&gState);
        initDynamicSymbols();

        if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
            refreshDisplayGeometry();
            refreshHotCornerConfig(false);
            const double maxR = fmax(fmax(gCornerRadius[0], gCornerRadius[1]),
                                     fmax(gCornerRadius[2], gCornerRadius[3]));
            printf("TightRegion=%p Scale=%.2f DockPid=%d Actions: TL=%u TR=%u BL=%u BR=%u\n",
                   (void *)gTightRegion, gBackingScale, currentRunningDockPid(),
                   gActions[0], gActions[1], gActions[2], gActions[3]);
            return (gTightRegion != NULL || maxR <= 5.0) ? 0 : 1;
        }

        CGError ce = CGSNewConnection(NULL, &gCid);
        if (ce != kCGErrorSuccess || gCid == 0) {
            fprintf(stderr, "[opd-hotcorners] ERROR: CGSNewConnection failed (%d)\n", ce);
            return 1;
        }

        refreshDisplayGeometry();
        refreshHotCornerConfig(true);

        mach_port_t mp = MACH_PORT_NULL;
        CGError pe = CGSGetEventPort(gCid, &mp);
        if (pe != kCGErrorSuccess || mp == MACH_PORT_NULL) {
            fprintf(stderr, "[opd-hotcorners] ERROR: CGSGetEventPort failed (%d)\n", pe);
            return 1;
        }

        CFMachPortRef cfPort = CFMachPortCreateWithPort(kCFAllocatorDefault, mp, cgsEventPortCallback, NULL, NULL);
        if (!cfPort) {
            fprintf(stderr, "[opd-hotcorners] ERROR: CFMachPortCreateWithPort failed\n");
            return 1;
        }
        CFMachPortSetInvalidationCallBack(cfPort, cgsPortInvalidatedCallback);
        CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, cfPort, 0);
        if (!src) {
            CFRelease(cfPort);
            fprintf(stderr, "[opd-hotcorners] ERROR: CFMachPortCreateRunLoopSource failed\n");
            return 1;
        }
        CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopCommonModes);
        CFRelease(src);

        int screenToken = NOTIFY_TOKEN_INVALID;
        (void)notify_register_dispatch("org.unixnu.opdunlock.screen-state",
                                       &screenToken,
                                       dispatch_get_main_queue(),
                                       ^(int t) {
            uint64_t packed = 0;
            if (notify_get_state(t, &packed) == NOTIFY_STATUS_OK && (packed & 3ULL) != 0ULL) {
                unlockHysteresisToTightRegion();
            }
        });
        [[NSDistributedNotificationCenter defaultCenter] addObserverForName:@"com.apple.screenIsLocked"
                                                                     object:nil
                                                                      queue:[NSOperationQueue mainQueue]
                                                                 usingBlock:^(NSNotification *note) {
            (void)note;
            unlockHysteresisToTightRegion();
        }];

        CGDisplayRegisterReconfigurationCallback(displayReconfigCallback, NULL);

        os_log_info(gLog, "ready cid=%d dockPid=%d scale=%.2f (TL=%u TR=%u BL=%u BR=%u)",
                    gCid, gState.boundDockPid, gBackingScale,
                    gActions[0], gActions[1], gActions[2], gActions[3]);
        capStderrLogIfNeeded();
        fprintf(stderr, "[opd-hotcorners] ready cid=%d dockPid=%d scale=%.2f (TL=%u TR=%u BL=%u BR=%u)\n",
                gCid, gState.boundDockPid, gBackingScale,
                gActions[0], gActions[1], gActions[2], gActions[3]);
        fflush(stderr);

        CFRunLoopRun();
        releaseDisableSaverAssertion();
        CFRelease(cfPort);
    }
    return 0;
}
