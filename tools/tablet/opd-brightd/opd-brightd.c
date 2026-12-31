// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-brightd: binds display brightness on OPPO Pad Mini (OPD2515) to macOS's 3 Energy Modes
// (0 = Automatic, 1 = Low Power, 2 = High Power) instead of raw charger plug/unplug state.
//
// Build:
//   clang -O2 -Wall -Wextra -Werror -o opd-brightd opd-brightd.c \
//     -framework CoreFoundation -framework CoreGraphics -framework IOKit -framework SystemConfiguration

#include "opd-brightd-cf.h"
#include "opd-brightd-core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <notify.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern CFDictionaryRef IOPMCopyActivePMPreferences(void);

typedef int (*DSGetBrightnessFn)(CGDirectDisplayID display, float *brightness);
typedef int (*DSSetBrightnessFn)(CGDirectDisplayID display, float brightness);
typedef int (*DSSetBrightnessSmoothFn)(CGDirectDisplayID display, float delta);
typedef int (*DSRegisterNotifyFn)(CGDirectDisplayID display, void *observer, CFNotificationCallback cb);
typedef int (*DSUnregisterNotifyFn)(CGDirectDisplayID display, void *observer);

#define OPD_BRIGHTD_PREFS_ID   CFSTR("org.unixnu.opd-brightd")
#define OPD_PM_CURRENT_KEY     CFSTR("State:/IOKit/PowerManagement/CurrentSettings")
#define OPD_CONSOLE_USER_KEY   CFSTR("State:/Users/ConsoleUser")
#define OPD_SCREEN_STATE_NOTE  "org.unixnu.opdunlock.screen-state"
#define OPD_ENERGY_NOTE        "org.unixnu.opd.energy"

static os_log_t gLog = NULL;
static DSGetBrightnessFn gDSGetBrightness = NULL;
static DSSetBrightnessFn gDSSetBrightness = NULL;
static DSSetBrightnessSmoothFn gDSSetBrightnessSmooth = NULL;
static DSRegisterNotifyFn gDSRegisterNotify = NULL;
static DSUnregisterNotifyFn gDSUnregisterNotify = NULL;

static SCDynamicStoreRef gStore = NULL;
static IONotificationPortRef gDisplayWranglerNotifyPort = NULL;
static io_object_t gDisplayWranglerNotifier = IO_OBJECT_NULL;
static IONotificationPortRef gBacklightNotifyPort = NULL;
static io_iterator_t gBacklightMatchIter = IO_OBJECT_NULL;
static IONotificationPortRef gSysPowerNotifyPort = NULL;
static io_object_t gSysPowerNotifier = IO_OBJECT_NULL;
static io_connect_t gSysPowerRootPort = IO_OBJECT_NULL;

static bool gBacklightReady = false;
static char gCurrentBootUuid[64] = "";
static int gScreenStateToken = NOTIFY_TOKEN_INVALID;
static CGDirectDisplayID gRegisteredDisplay = kCGNullDirectDisplay;
static OpdBrightState gState;
static dispatch_source_t gCommitTimer = NULL;
static dispatch_source_t gRampTimer = NULL;
static bool gRampActive = false;
static CGDirectDisplayID gRampTargetID = kCGNullDirectDisplay;
static float gRampOrigin = OPD_BRIGHT_UNSET;
static float gRampTarget = OPD_BRIGHT_UNSET;
static uint64_t gRampStartMs = 0ULL;
static float gVisualBrightness = OPD_BRIGHT_UNSET;
static uint64_t gGuardGeneration = 0;
static uint64_t gEnergyNoteGeneration = 0;
static uint64_t gRetryGeneration = 0;
static uint64_t gWakeSettleGeneration = 0;

// Matches kernel `mach_absolute_time()` (`Opd2515DpuProbe.cpp` `kFpsSwitchGuardNs = 800 ms`) and
// `dispatch_time(DISPATCH_TIME_NOW, ...)`: pauses during SS3 deep sleep so post-FPS-switch
// hardware resync deadlines never expire while the kernel's 800 ms guard is still paused in sleep.
static uint64_t monotonicMs(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

static void capStderrLogIfNeeded(void) {
    struct stat st;
    if (fstat(STDERR_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > (256 * 1024)) {
        (void)ftruncate(STDERR_FILENO, 0);
        (void)lseek(STDERR_FILENO, 0, SEEK_SET);
    }
}

static void queryCurrentBootUuid(char outBuf[64]) {
    memset(outBuf, 0, 64);
    size_t len = 63u;
    if (sysctlbyname("kern.bootsessionuuid", outBuf, &len, NULL, 0) == 0 && len > 0) {
        outBuf[len < 64u ? len : 63u] = '\0';
    } else {
        outBuf[0] = '\0';
    }
}

static CFMutableDictionaryRef createBacklightMatchingDict(void) {
    CFMutableDictionaryRef propDict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef matchDict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!propDict || !matchDict) {
        if (propDict) CFRelease(propDict);
        if (matchDict) CFRelease(matchDict);
        return NULL;
    }
    CFDictionarySetValue(propDict, CFSTR("backlight-control"), kCFBooleanTrue);
    CFDictionarySetValue(matchDict, CFSTR(kIOPropertyMatchKey), propDict);
    CFRelease(propDict);
    return matchDict;
}

// Checks whether Opd2515Backlight (`backlight-control = true`) has completed its 45s boot deferral.
static bool probeBacklightServiceReady(void) {
    if (gBacklightReady) return true;
    CFMutableDictionaryRef matchDict = createBacklightMatchingDict();
    if (!matchDict) return false;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matchDict);
    if (svc != IO_OBJECT_NULL) {
        IOObjectRelease(svc);
        gBacklightReady = true;
        return true;
    }
    return false;
}

static bool initDisplayServices(bool requireNotifications) {
    void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
    if (!ds) return false;
    gDSGetBrightness = (DSGetBrightnessFn)dlsym(ds, "DisplayServicesGetBrightness");
    gDSSetBrightness = (DSSetBrightnessFn)dlsym(ds, "DisplayServicesSetBrightness");
    gDSSetBrightnessSmooth = (DSSetBrightnessSmoothFn)dlsym(ds, "DisplayServicesSetBrightnessSmooth");
    gDSRegisterNotify = (DSRegisterNotifyFn)dlsym(ds, "DisplayServicesRegisterForBrightnessChangeNotifications");
    gDSUnregisterNotify = (DSUnregisterNotifyFn)dlsym(ds, "DisplayServicesUnregisterForBrightnessChangeNotifications");
    if (!gDSGetBrightness || !gDSSetBrightness) return false;
    if (requireNotifications && (!gDSRegisterNotify || !gDSUnregisterNotify)) return false;
    return true;
}

static void fillDisplayDesc(CGDirectDisplayID id, OpdBrightDisplayDesc *outDesc) {
    outDesc->displayID = (uint32_t)id;
    outDesc->vendorID = CGDisplayVendorNumber(id);
    outDesc->productID = CGDisplayModelNumber(id);
    outDesc->isBuiltin = (CGDisplayIsBuiltin(id) != 0);
}

static CGDirectDisplayID resolveTargetDisplayID(void) {
    enum { kMaxDisplays = 16 };
    CGDirectDisplayID ids[kMaxDisplays];
    OpdBrightDisplayDesc descs[kMaxDisplays];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(kMaxDisplays, ids, &count) != kCGErrorSuccess || count == 0) {
        return kCGNullDirectDisplay;
    }
    if (count > kMaxDisplays) count = kMaxDisplays;
    for (uint32_t i = 0; i < count; ++i) {
        fillDisplayDesc(ids[i], &descs[i]);
    }
    return (CGDirectDisplayID)opdBrightSelectTargetDisplay(descs, count);
}

static bool isSessionOnConsole(void) {
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return true;
    bool onConsole = true;
    CFBooleanRef val = (CFBooleanRef)CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
    if (val && CFGetTypeID(val) == CFBooleanGetTypeID() && !CFBooleanGetValue(val)) {
        onConsole = false;
    }
    CFRelease(dict);
    return onConsole;
}

static bool isOpdHardwareScreenOff(void) {
    char status[768];
    memset(status, 0, sizeof(status));
    size_t len = sizeof(status) - 1u;
    int rc = sysctlbyname("kern.opd2515.idle_display_status", status, &len, NULL, 0);
    if (rc != 0 && errno == EBUSY) {
        usleep(1000);
        memset(status, 0, sizeof(status));
        len = sizeof(status) - 1u;
        rc = sysctlbyname("kern.opd2515.idle_display_status", status, &len, NULL, 0);
    }
    if (rc == 0 && len > 0) {
        status[sizeof(status) - 1u] = '\0';
        bool screenOff = false;
        if (opdBrightParseScreenOffStatus(status, &screenOff)) {
            return screenOff;
        }
    }
    if (gScreenStateToken != NOTIFY_TOKEN_INVALID) {
        uint64_t packed = 0;
        if (notify_get_state(gScreenStateToken, &packed) == NOTIFY_STATUS_OK && packed != 0) {
            return (packed & 1ULL) != 0ULL;
        }
    }
    return false;
}

static bool isDisplayActive(CGDirectDisplayID targetID) {
    if (targetID == kCGNullDirectDisplay || CGDisplayIsAsleep(targetID)) return false;
    if (!probeBacklightServiceReady()) return false;
    if (isOpdHardwareScreenOff()) return false;
    return isSessionOnConsole();
}

static void disarmCommitTimer(void) {
    if (gCommitTimer) {
        dispatch_source_set_timer(gCommitTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    }
}

static void stopSmoothRamp(void) {
    gRampActive = false;
    if (gRampTimer) {
        dispatch_source_set_timer(gRampTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    }
}

static void armCommitTimer(uint64_t nowMs) {
    if (!gCommitTimer) return;
    uint64_t delayMs = opdBrightPendingRemainingMs(&gState, nowMs);
    if (delayMs == 0ULL) {
        delayMs = 25ULL;
    }
    dispatch_source_set_timer(gCommitTimer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delayMs * NSEC_PER_MSEC)),
                              DISPATCH_TIME_FOREVER,
                              15ULL * NSEC_PER_MSEC);
}

static bool cfDictGetInt(CFDictionaryRef dict, CFStringRef key, int *outVal) {
    if (!dict) return false;
    CFTypeRef raw = CFDictionaryGetValue(dict, key);
    if (!raw) return false;
    if (CFGetTypeID(raw) == CFNumberGetTypeID()) {
        int v = 0;
        if (CFNumberGetValue((CFNumberRef)raw, kCFNumberIntType, &v)) {
            *outVal = v;
            return true;
        }
    } else if (CFGetTypeID(raw) == CFBooleanGetTypeID()) {
        *outVal = CFBooleanGetValue((CFBooleanRef)raw) ? 1 : 0;
        return true;
    }
    return false;
}

static void queryEnvironment(int *outMode, int *outAC, int *outReduce) {
    int ac = 1;
    CFTypeRef psInfo = IOPSCopyPowerSourcesInfo();
    if (psInfo) {
        CFStringRef psType = IOPSGetProvidingPowerSourceType(psInfo);
        ac = (!psType || !CFEqual(psType, CFSTR(kIOPMBatteryPowerKey))) ? 1 : 0;
        CFRelease(psInfo);
    }

    bool prefsHasMode = false, prefsHasReduce = false;
    int prefsMode = 0, prefsReduce = 0;
    CFDictionaryRef allPrefs = IOPMCopyActivePMPreferences();
    if (allPrefs) {
        CFTypeRef sub = CFDictionaryGetValue(allPrefs, ac ? CFSTR(kIOPMACPowerKey) : CFSTR(kIOPMBatteryPowerKey));
        if (sub && CFGetTypeID(sub) == CFDictionaryGetTypeID()) {
            prefsHasMode = cfDictGetInt((CFDictionaryRef)sub, CFSTR("LowPowerMode"), &prefsMode);
            prefsHasReduce = cfDictGetInt((CFDictionaryRef)sub, CFSTR("ReduceBrightness"), &prefsReduce);
        }
        CFRelease(allPrefs);
    }

    bool curPresent = false, curHasMode = false, curHasReduce = false;
    int curMode = 0, curReduce = 0;
    if (gStore) {
        CFPropertyListRef cur = SCDynamicStoreCopyValue(gStore, OPD_PM_CURRENT_KEY);
        if (cur) {
            if (CFGetTypeID(cur) == CFDictionaryGetTypeID()) {
                curPresent = true;
                curHasMode = cfDictGetInt((CFDictionaryRef)cur, CFSTR("LowPowerMode"), &curMode);
                curHasReduce = cfDictGetInt((CFDictionaryRef)cur, CFSTR("ReduceBrightness"), &curReduce);
            }
            CFRelease(cur);
        }
    }

    int32_t kmode = -1;
    size_t len = sizeof(kmode);
    if (sysctlbyname("kern.opd2515.power_mode", &kmode, &len, NULL, 0) != 0) {
        kmode = -1;
    }

    opdBrightResolveEnvironment(ac, prefsHasMode, prefsMode, prefsHasReduce, prefsReduce,
                                curPresent, curHasMode, curMode, curHasReduce, curReduce,
                                (int)kmode, outMode, outAC, outReduce);
}

static float readLiveBrightness(CGDirectDisplayID targetID) {
    float b = OPD_BRIGHT_UNSET;
    if (gDSGetBrightness && targetID != kCGNullDirectDisplay) {
        if (gDSGetBrightness(targetID, &b) != 0) {
            b = OPD_BRIGHT_UNSET;
        }
    }
    return b;
}

static void neutralizeCoreBrightnessRampsAt(CGDirectDisplayID targetID, float holdBrightness, float liveReported) {
    if (gDSSetBrightnessSmooth && opdBrightValid(liveReported)) {
        // Replaces any active `SLOPER_RAMP` (`-> 140 nits`) with `holdBrightness`:
        (void)gDSSetBrightnessSmooth(targetID, holdBrightness - liveReported);
    }
    // Stops any active `SDR_RAMP` (`-> 200 nits`) and pins `nitsSDR` at `holdBrightness`:
    (void)gDSSetBrightness(targetID, holdBrightness);
}

static bool applyBrightness(CGDirectDisplayID targetID, float target, bool forceHardwareWrite, const char *reason) {
    if (!gDSSetBrightness || !isDisplayActive(targetID) || !opdBrightValid(target)) return false;
    const float cur = readLiveBrightness(targetID);
    int rc = -1;

    if (forceHardwareWrite || !gRampTimer) {
        stopSmoothRamp();
        if (forceHardwareWrite && (!opdBrightValid(cur) || fabsf(cur - target) <= OPD_BRIGHT_EPS)) {
            (void)gDSSetBrightness(targetID, opdBrightNudgeTarget(target));
        }
        if (gDSSetBrightnessSmooth && opdBrightValid(cur)) {
            (void)gDSSetBrightnessSmooth(targetID, target - cur);
        }
        rc = gDSSetBrightness(targetID, target);
        if (rc == 0) {
            gVisualBrightness = target;
        }
    } else if (gRampActive && gRampTargetID == targetID && fabsf(gRampTarget - target) <= 0.001f) {
        // An external CoreBrightness ramp tried to hijack brightness while our 1.1s glide is already running:
        // neutralize CoreBrightness at the exact current glide position without restarting the 1.1s curve.
        const float hold = opdBrightValid(gVisualBrightness) ? gVisualBrightness : target;
        neutralizeCoreBrightnessRampsAt(targetID, hold, cur);
        rc = 0;
    } else {
        const float origin = opdBrightValid(gVisualBrightness) ? gVisualBrightness : cur;
        if (!opdBrightValid(origin) || fabsf(target - origin) <= OPD_BRIGHT_EPS) {
            stopSmoothRamp();
            neutralizeCoreBrightnessRampsAt(targetID, target, cur);
            rc = gDSSetBrightness(targetID, target);
            if (rc == 0) {
                gVisualBrightness = target;
            }
        } else {
            neutralizeCoreBrightnessRampsAt(targetID, origin, cur);
            rc = gDSSetBrightness(targetID, origin);
            if (rc == 0) {
                gRampActive = true;
                gRampTargetID = targetID;
                gRampOrigin = origin;
                gRampTarget = target;
                gRampStartMs = monotonicMs();
                gVisualBrightness = origin;
                dispatch_source_set_timer(gRampTimer,
                                          dispatch_time(DISPATCH_TIME_NOW, (int64_t)(16ULL * NSEC_PER_MSEC)),
                                          16ULL * NSEC_PER_MSEC,
                                          4ULL * NSEC_PER_MSEC);
            }
        }
    }

    if (rc == 0) {
        os_log_info(gLog, "%{public}s -> mode=%d ac=%d reduce=%d brightness=%.4f",
                    reason, gState.activeMode, gState.activeAC, gState.activeReduce, (double)target);
        capStderrLogIfNeeded();
        fprintf(stderr, "[opd-brightd] %s -> mode=%d ac=%d reduce=%d brightness=%.4f\n",
                reason, gState.activeMode, gState.activeAC, gState.activeReduce, (double)target);
        fflush(stderr);
        return true;
    }
    const unsigned attemptNum = gState.applyFailures + 1u;
    const unsigned maxTotalAttempts = (unsigned)OPD_BRIGHT_MAX_APPLY_RETRIES + 1u;
    os_log_error(gLog, "%{public}s -> DisplayServicesSetBrightness(0x%x, %.4f) failed (rc=%d, attempt=%u/%u)",
                 reason, targetID, (double)target, rc, attemptNum, maxTotalAttempts);
    capStderrLogIfNeeded();
    fprintf(stderr, "[opd-brightd] %s -> setBrightness(0x%x, %.4f) failed (rc=%d, attempt=%u/%u)\n",
            reason, targetID, (double)target, rc, attemptNum, maxTotalAttempts);
    fflush(stderr);
    return false;
}

static int loadPersistedIntPref(CFStringRef key, int minVal, int maxVal) {
    int out = -1;
    CFPropertyListRef raw = CFPreferencesCopyAppValue(key, OPD_BRIGHTD_PREFS_ID);
    if (raw) {
        if (CFGetTypeID(raw) == CFNumberGetTypeID()) {
            int v = -1;
            if (CFNumberGetValue((CFNumberRef)raw, kCFNumberIntType, &v) && v >= minVal && v <= maxVal) {
                out = v;
            }
        } else if (CFGetTypeID(raw) == CFBooleanGetTypeID()) {
            int v = CFBooleanGetValue((CFBooleanRef)raw) ? 1 : 0;
            if (v >= minVal && v <= maxVal) {
                out = v;
            }
        }
        CFRelease(raw);
    }
    return out;
}

static void loadPersistedPrefs(
    float outSaved[OPD_ENERGY_MODE_COUNT],
    int *outLastMode,
    int *outLastAC,
    int *outLastReduce,
    bool *outDeferredPending,
    char outLastBootUuid[64]
) {
    outLastBootUuid[0] = '\0';
    CFPreferencesAppSynchronize(OPD_BRIGHTD_PREFS_ID);
    static CFStringRef const kKeys[OPD_ENERGY_MODE_COUNT] = {
        CFSTR("mode0_brightness"),
        CFSTR("mode1_brightness"),
        CFSTR("mode2_brightness"),
    };
    for (int i = 0; i < OPD_ENERGY_MODE_COUNT; ++i) {
        outSaved[i] = OPD_BRIGHT_UNSET;
        CFPropertyListRef val = CFPreferencesCopyAppValue(kKeys[i], OPD_BRIGHTD_PREFS_ID);
        if (val) {
            if (CFGetTypeID(val) == CFNumberGetTypeID()) {
                float f = OPD_BRIGHT_UNSET;
                if (CFNumberGetValue((CFNumberRef)val, kCFNumberFloatType, &f) && opdBrightValid(f)) {
                    outSaved[i] = f;
                }
            }
            CFRelease(val);
        }
    }
    *outLastMode = loadPersistedIntPref(CFSTR("last_active_mode"), 0, OPD_ENERGY_MODE_COUNT - 1);
    *outLastAC = loadPersistedIntPref(CFSTR("last_active_ac"), 0, 1);
    *outLastReduce = loadPersistedIntPref(CFSTR("last_active_reduce"), 0, 1);
    *outDeferredPending = (loadPersistedIntPref(CFSTR("deferred_apply_pending"), 0, 1) == 1);

    CFPropertyListRef bootVal = CFPreferencesCopyAppValue(CFSTR("last_boot_uuid"), OPD_BRIGHTD_PREFS_ID);
    if (bootVal) {
        if (CFGetTypeID(bootVal) == CFStringGetTypeID()) {
            if (!CFStringGetCString((CFStringRef)bootVal, outLastBootUuid, 64, kCFStringEncodingUTF8)) {
                outLastBootUuid[0] = '\0';
            }
        }
        CFRelease(bootVal);
    }
}

static void saveIntPref(CFStringRef key, int val) {
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &val);
    if (num) {
        CFPreferencesSetAppValue(key, num, OPD_BRIGHTD_PREFS_ID);
        CFRelease(num);
    }
}

static void savePrefsIfDirty(void) {
    if (!gState.dirtyPrefs || !opdBrightCanPersistSessionState(&gState)) return;
    static CFStringRef const kKeys[OPD_ENERGY_MODE_COUNT] = {
        CFSTR("mode0_brightness"),
        CFSTR("mode1_brightness"),
        CFSTR("mode2_brightness"),
    };
    for (int i = 0; i < OPD_ENERGY_MODE_COUNT; ++i) {
        if (opdBrightValid(gState.saved[i])) {
            CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &gState.saved[i]);
            if (num) {
                CFPreferencesSetAppValue(kKeys[i], num, OPD_BRIGHTD_PREFS_ID);
                CFRelease(num);
            }
        }
    }
    saveIntPref(CFSTR("deferred_apply_pending"), gState.unappliedRestore ? 1 : 0);
    if (gState.activeMode >= 0 && gState.activeMode < OPD_ENERGY_MODE_COUNT) {
        saveIntPref(CFSTR("last_active_mode"), gState.activeMode);
    }
    if (gState.activeAC == 0 || gState.activeAC == 1) {
        saveIntPref(CFSTR("last_active_ac"), gState.activeAC);
    }
    if (gState.activeReduce == 0 || gState.activeReduce == 1) {
        saveIntPref(CFSTR("last_active_reduce"), gState.activeReduce);
    }
    if (gCurrentBootUuid[0] != '\0') {
        CFStringRef bootStr = CFStringCreateWithCString(kCFAllocatorDefault, gCurrentBootUuid, kCFStringEncodingUTF8);
        if (bootStr) {
            CFPreferencesSetAppValue(CFSTR("last_boot_uuid"), bootStr, OPD_BRIGHTD_PREFS_ID);
            CFRelease(bootStr);
        }
    }
    if (CFPreferencesAppSynchronize(OPD_BRIGHTD_PREFS_ID)) {
        gState.dirtyPrefs = false;
    } else {
        os_log_error(gLog, "CFPreferencesAppSynchronize failed; retaining dirtyPrefs for retry");
    }
}

static void refreshDisplayNotificationRegistrationFor(CGDirectDisplayID targetID);
static void scheduleGuardVerificationChecks(void);
static void syncEnvironmentNow(const char *source);

static void scheduleBoundedApplyRetry(uint64_t delayMs) {
    if (delayMs == 0ULL) return;
    const uint64_t gen = ++gRetryGeneration;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delayMs * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        if (gRetryGeneration != gen || !gState.deferredApplyPending) return;
        syncEnvironmentNow("apply-retry");
    });
}

static void handleApplyAttempt(CGDirectDisplayID targetID, float target, bool forceHardwareWrite,
                               uint64_t nowMs, const char *source) {
    if (applyBrightness(targetID, target, forceHardwareWrite, source)) {
        opdBrightNoteApplySucceeded(&gState);
    } else {
        uint64_t retryDelayMs = 0ULL;
        if (opdBrightNoteApplyFailed(&gState, nowMs, &retryDelayMs)) {
            scheduleBoundedApplyRetry(retryDelayMs);
        } else {
            os_log_error(gLog, "DisplayServicesSetBrightness retry budget exhausted; awaiting next event");
        }
    }
}

static void syncEnvironmentNow(const char *source) {
    CGDirectDisplayID targetID = resolveTargetDisplayID();
    if (gRegisteredDisplay != targetID && probeBacklightServiceReady()) {
        refreshDisplayNotificationRegistrationFor(targetID);
    }
    const bool displayActive = isDisplayActive(targetID);
    const uint64_t nowMs = monotonicMs();
    if (!displayActive) {
        stopSmoothRamp();
        disarmCommitTimer();
    }

    int mode = 0, ac = 1, reduce = 0;
    queryEnvironment(&mode, &ac, &reduce);
    float live = displayActive ? readLiveBrightness(targetID) : OPD_BRIGHT_UNSET;
    // Only refresh `gVisualBrightness` on initial cold sync or when environment `(mode, ac, reduce)`
    // is completely steady — NEVER right as AC unplugs (when CoreBrightness's `SLOPER_RAMP` makes
    // `readLiveBrightness` prematurely report `0.50` while the physical panel is still at `0.875`).
    const bool envSteady = (gState.activeMode >= 0 &&
                            mode == gState.activeMode &&
                            ac == gState.activeAC &&
                            reduce == gState.activeReduce &&
                            !gState.deferredApplyPending);
    if (displayActive && !gRampActive && !gState.guardActive && opdBrightValid(live) &&
        (!opdBrightValid(gVisualBrightness) || envSteady)) {
        gVisualBrightness = live;
    }
    // While our own 1.1s smooth glide is actively stepping toward `gRampTarget` in the same
    // environment, do not let intermediate `+120/+550/+950 ms` `guard-verify` checks snap early;
    // if CoreBrightness hijacked brightness away from `gVisualBrightness`, report `live` so override fires.
    if (displayActive && gRampActive && !gState.deferredApplyPending &&
        mode == gState.activeMode && ac == gState.activeAC && reduce == gState.activeReduce &&
        opdBrightValid(live) && opdBrightValid(gVisualBrightness) &&
        fabsf(live - gVisualBrightness) <= 0.025f) {
        live = gRampTarget;
    }
    const bool wasGuarded = gState.guardActive;
    const uint64_t prevUntil = gState.guardUntilMs;
    const bool wasFpsResync = gState.fpsResyncPending;
    const uint64_t prevFpsAfter = gState.fpsResyncAfterMs;

    float target = OPD_BRIGHT_UNSET;
    bool forceHardwareWrite = false;
    if (opdBrightOnEnvironmentExWithForce(&gState, mode, ac, reduce, displayActive, live,
                                          nowMs, &target, &forceHardwareWrite)) {
        handleApplyAttempt(targetID, target, forceHardwareWrite, nowMs, source);
    }
    if (!gState.pendingValid) {
        disarmCommitTimer();
    }
    savePrefsIfDirty();

    const bool guardChanged = gState.guardActive && (!wasGuarded || gState.guardUntilMs != prevUntil);
    const bool fpsResyncChanged = gState.fpsResyncPending && (!wasFpsResync || gState.fpsResyncAfterMs != prevFpsAfter);
    if (displayActive && (guardChanged || fpsResyncChanged)) {
        scheduleGuardVerificationChecks();
    }
}

// Includes +950 ms (> 800 ms `kFpsSwitchGuardNs` / 900 ms `OPD_BRIGHT_FPS_GUARD_RESYNC_MS`) and
// a final check at 1650 ms (>= `OPD_BRIGHT_RAMP_GUARD_MS` = 1600 ms) so post-FPS-switch resync and
// `gState.guardActive` expiry settle deterministically without requiring a subsequent slider event.
static void scheduleGuardVerificationChecks(void) {
    const uint64_t gen = ++gGuardGeneration;
    static const uint64_t kDelaysMs[5] = {120ULL, 550ULL, 950ULL, 2150ULL, 2450ULL};
    for (int i = 0; i < 5; ++i) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kDelaysMs[i] * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            if (gGuardGeneration != gen || (!gState.guardActive && !gState.fpsResyncPending)) return;
            syncEnvironmentNow("guard-verify");
        });
    }
}

static void handleWakeOrSessionEvent(const char *source) {
    if (probeBacklightServiceReady()) {
        refreshDisplayNotificationRegistrationFor(resolveTargetDisplayID());
    }
    syncEnvironmentNow(source);
    const uint64_t gen = ++gWakeSettleGeneration;
    static const uint64_t kSettleMs[3] = {120ULL, 400ULL, 1100ULL};
    for (int i = 0; i < 3; ++i) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kSettleMs[i] * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            if (gWakeSettleGeneration != gen) return;
            CGDirectDisplayID settleTarget = resolveTargetDisplayID();
            const bool displayMismatch = (gRegisteredDisplay != settleTarget);
            if (displayMismatch && probeBacklightServiceReady()) {
                refreshDisplayNotificationRegistrationFor(settleTarget);
            }
            if (displayMismatch || gState.deferredApplyPending || gState.needsInitialLiveSync ||
                gState.guardActive || gState.fpsResyncPending || gRegisteredDisplay == kCGNullDirectDisplay) {
                syncEnvironmentNow("wake-settle");
            }
        });
    }
}

// `DisplayServicesRegisterForBrightnessChangeNotifications` invokes a 5-arg `CFNotificationCallback`
// on `com.apple.DisplayServicesClient` and immediately releases `userInfo` upon callback return.
// Extract `userInfo[@"value"]` synchronously here before hopping to the main queue.
static void onDisplayBrightnessNotification(CFNotificationCenterRef center,
                                            void *observer,
                                            CFNotificationName name,
                                            const void *object,
                                            CFDictionaryRef userInfo) {
    (void)center;
    (void)name;
    (void)object;
    const uintptr_t observerRaw = (uintptr_t)observer;
    bool hasNotifBrightness = false;
    float notifBrightness = OPD_BRIGHT_UNSET;
    // Validate `userInfo[@"value"]` against the observer's own encoded display ID synchronously;
    // on the main queue we verify `observerRaw` matches the current `resolveTargetDisplayID()`.
    (void)opdBrightExtractNotificationValue(observer, (CGDirectDisplayID)observerRaw, userInfo,
                                            &hasNotifBrightness, &notifBrightness);

    dispatch_async(dispatch_get_main_queue(), ^{
        CGDirectDisplayID targetID = resolveTargetDisplayID();
        if (!opdBrightObserverMatchesDisplay(observerRaw, (uint32_t)targetID)) return;
        const uint64_t nowMs = monotonicMs();
        if (!isDisplayActive(targetID)) {
            stopSmoothRamp();
            opdBrightOnDisplayInactive(&gState, nowMs);
            disarmCommitTimer();
            savePrefsIfDirty();
            return;
        }

        float brightness = hasNotifBrightness ? notifBrightness : readLiveBrightness(targetID);
        if (gRampActive && targetID == gRampTargetID && opdBrightValid(gVisualBrightness)) {
            if (opdBrightValid(brightness) && fabsf(brightness - gVisualBrightness) <= 0.025f) {
                return; // ignore our own 60 Hz smooth-ramp step echo
            }
            const float liveNow = readLiveBrightness(targetID);
            if (opdBrightValid(liveNow) && fabsf(liveNow - gVisualBrightness) <= 0.025f) {
                return;
            }
        }
        if (gState.guardActive && opdBrightValid(brightness) &&
            fabsf(brightness - gState.guardTarget) > OPD_BRIGHT_EPS) {
            // Confirm against current live brightness so an earlier queued self-nudge notification
            // (`target +/- 0.01f` already followed by `target`) never triggers a redundant write.
            const float liveNow = readLiveBrightness(targetID);
            if (opdBrightValid(liveNow)) {
                brightness = liveNow;
            }
        }

        int mode = 0, ac = 1, reduce = 0;
        queryEnvironment(&mode, &ac, &reduce);
        const bool wasGuarded = gState.guardActive;
        const uint64_t prevUntil = gState.guardUntilMs;

        float target = OPD_BRIGHT_UNSET;
        bool forceHardwareWrite = false;
        bool scheduleCommit = false;
        if (opdBrightOnBrightnessChangedEx(&gState, mode, ac, reduce, brightness, nowMs,
                                           &target, &forceHardwareWrite, &scheduleCommit)) {
            handleApplyAttempt(targetID, target, forceHardwareWrite, nowMs, "override-ramp");
        }
        if (scheduleCommit) {
            if (!gRampActive && opdBrightValid(brightness)) {
                gVisualBrightness = brightness;
            }
            armCommitTimer(nowMs);
        } else if (!gState.pendingValid) {
            disarmCommitTimer();
        }
        savePrefsIfDirty();

        if (gState.guardActive && (!wasGuarded || gState.guardUntilMs != prevUntil)) {
            scheduleGuardVerificationChecks();
        }
    });
}

static void unregisterDisplayNotifications(void) {
    if (gRegisteredDisplay != kCGNullDirectDisplay && gDSUnregisterNotify) {
        gDSUnregisterNotify(gRegisteredDisplay, opdBrightEncodeDisplayObserver(gRegisteredDisplay));
    }
    gRegisteredDisplay = kCGNullDirectDisplay;
}

static void refreshDisplayNotificationRegistrationFor(CGDirectDisplayID targetID) {
    if (!gDSRegisterNotify || !gDSUnregisterNotify) return;
    if (targetID == gRegisteredDisplay) return;
    unregisterDisplayNotifications();
    if (targetID != kCGNullDirectDisplay) {
        int rc = gDSRegisterNotify(targetID, opdBrightEncodeDisplayObserver(targetID),
                                   onDisplayBrightnessNotification);
        if (rc == 0) {
            gRegisteredDisplay = targetID;
        } else {
            os_log_error(gLog, "DisplayServicesRegisterForBrightnessChangeNotifications(0x%x) failed: %d", targetID, rc);
        }
    }
}

static void displayReconfigCallback(CGDirectDisplayID display,
                                    CGDisplayChangeSummaryFlags flags,
                                    void *userInfo) {
    (void)userInfo;
    const uint32_t rawFlags = (uint32_t)flags;
    const bool isBegin = (rawFlags & (uint32_t)kCGDisplayBeginConfigurationFlag) != 0u;
    const bool affectsPanel = opdBrightReconfigFlagsAffectPanel(rawFlags);
    dispatch_async(dispatch_get_main_queue(), ^{
        OpdBrightDisplayDesc reconfigDesc;
        memset(&reconfigDesc, 0, sizeof(reconfigDesc));
        if (display != kCGNullDirectDisplay) {
            fillDisplayDesc(display, &reconfigDesc);
        }
        CGDirectDisplayID targetID = resolveTargetDisplayID();
        if (!isBegin && gRegisteredDisplay != targetID && probeBacklightServiceReady()) {
            refreshDisplayNotificationRegistrationFor(targetID);
        }
        if (!opdBrightShouldHandleDisplayReconfigEx((uint32_t)display,
                                                    opdBrightIsPanelDisplay(&reconfigDesc),
                                                    reconfigDesc.isBuiltin,
                                                    (uint32_t)targetID,
                                                    (uint32_t)gRegisteredDisplay)) {
            return;
        }
        const bool active = isDisplayActive(targetID);
        const uint64_t nowMs = monotonicMs();
        opdBrightOnDisplayReconfigEx(&gState, rawFlags, active, nowMs);
        if (!gState.pendingValid) {
            disarmCommitTimer();
        }
        savePrefsIfDirty();
        if (isBegin) {
            if (active && gState.guardActive) {
                scheduleGuardVerificationChecks();
            }
            return;
        }
        if (!affectsPanel) {
            if (gRegisteredDisplay != targetID && probeBacklightServiceReady()) {
                refreshDisplayNotificationRegistrationFor(targetID);
            }
            return;
        }
        handleWakeOrSessionEvent("display-reconfig");
        if (active && (gState.guardActive || gState.fpsResyncPending)) {
            scheduleGuardVerificationChecks();
        }
    });
}

static void displayWranglerCallback(void *refcon, io_service_t service, natural_t messageType, void *messageArgument) {
    (void)refcon;
    (void)service;
    (void)messageArgument;
    if (messageType == kIOMessageDeviceWillPowerOff) {
        stopSmoothRamp();
        opdBrightOnDisplayInactive(&gState, monotonicMs());
        disarmCommitTimer();
        savePrefsIfDirty();
    } else if (messageType == kIOMessageDeviceHasPoweredOn) {
        opdBrightOnWakeOrServiceReady(&gState);
        handleWakeOrSessionEvent("display-wake");
    }
}

static void systemPowerCallback(void *refcon, io_service_t service, natural_t messageType, void *messageArgument) {
    (void)refcon;
    (void)service;
    if (messageType == kIOMessageCanSystemSleep || messageType == kIOMessageSystemWillSleep) {
        if (messageType == kIOMessageSystemWillSleep) {
            stopSmoothRamp();
            opdBrightOnDisplayInactive(&gState, monotonicMs());
            disarmCommitTimer();
            savePrefsIfDirty();
        }
        if (gSysPowerRootPort != IO_OBJECT_NULL) {
            IOAllowPowerChange(gSysPowerRootPort, (long)messageArgument);
        }
    } else if (messageType == kIOMessageSystemHasPoweredOn) {
        opdBrightOnWakeOrServiceReady(&gState);
        handleWakeOrSessionEvent("system-wake");
    }
}

static bool drainIterator(io_iterator_t iter) {
    if (iter == IO_OBJECT_NULL) return false;
    bool foundAny = false;
    io_service_t svc = IO_OBJECT_NULL;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        foundAny = true;
        IOObjectRelease(svc);
    }
    return foundAny;
}

static void backlightMatchedCallback(void *refcon, io_iterator_t iterator) {
    (void)refcon;
    if (!drainIterator(iterator)) return;
    gBacklightReady = true;
    opdBrightOnWakeOrServiceReady(&gState);
    unregisterDisplayNotifications();
    handleWakeOrSessionEvent("backlight-matched");
}

static void registerWakeAndBacklightNotifications(void) {
    io_service_t wrangler = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("IODisplayWrangler"));
    if (wrangler != IO_OBJECT_NULL) {
        gDisplayWranglerNotifyPort = IONotificationPortCreate(kIOMainPortDefault);
        if (gDisplayWranglerNotifyPort) {
            IONotificationPortSetDispatchQueue(gDisplayWranglerNotifyPort, dispatch_get_main_queue());
            kern_return_t kr = IOServiceAddInterestNotification(gDisplayWranglerNotifyPort,
                                                                wrangler,
                                                                kIOGeneralInterest,
                                                                displayWranglerCallback,
                                                                NULL,
                                                                &gDisplayWranglerNotifier);
            if (kr != KERN_SUCCESS) {
                os_log_error(gLog, "IOServiceAddInterestNotification(IODisplayWrangler) failed: 0x%x", kr);
            }
        }
        IOObjectRelease(wrangler);
    }

    gBacklightNotifyPort = IONotificationPortCreate(kIOMainPortDefault);
    if (gBacklightNotifyPort) {
        IONotificationPortSetDispatchQueue(gBacklightNotifyPort, dispatch_get_main_queue());
        CFMutableDictionaryRef matchDict = createBacklightMatchingDict();
        if (matchDict) {
            kern_return_t bkr = IOServiceAddMatchingNotification(gBacklightNotifyPort,
                                                                 kIOFirstMatchNotification,
                                                                 matchDict,
                                                                 backlightMatchedCallback,
                                                                 NULL,
                                                                 &gBacklightMatchIter);
            if (bkr == KERN_SUCCESS) {
                if (drainIterator(gBacklightMatchIter)) {
                    gBacklightReady = true;
                }
            } else {
                os_log_error(gLog, "IOServiceAddMatchingNotification(backlight-control) failed: 0x%x", bkr);
            }
        }
    }

    gSysPowerRootPort = IORegisterForSystemPower(NULL, &gSysPowerNotifyPort, systemPowerCallback, &gSysPowerNotifier);
    if (gSysPowerRootPort != IO_OBJECT_NULL && gSysPowerNotifyPort != NULL) {
        IONotificationPortSetDispatchQueue(gSysPowerNotifyPort, dispatch_get_main_queue());
    } else {
        os_log_error(gLog, "IORegisterForSystemPower failed");
    }
}

static void scDynamicStoreCallback(SCDynamicStoreRef store, CFArrayRef changedKeys, void *info) {
    (void)store;
    (void)info;
    bool consoleChanged = false;
    if (changedKeys) {
        const CFIndex n = CFArrayGetCount(changedKeys);
        for (CFIndex i = 0; i < n; ++i) {
            CFTypeRef k = CFArrayGetValueAtIndex(changedKeys, i);
            if (k && CFEqual(k, OPD_CONSOLE_USER_KEY)) {
                consoleChanged = true;
                break;
            }
        }
    }
    if (consoleChanged) {
        opdBrightOnWakeOrServiceReady(&gState);
        handleWakeOrSessionEvent("sc-console-user");
    } else {
        syncEnvironmentNow("sc-store");
    }
}

int main(int argc, const char *argv[]) {
    const bool isUnitTest = (argc > 1 && strcmp(argv[1], "--unit-test") == 0);
    const bool isSelfTest = (argc > 1 && strcmp(argv[1], "--self-test") == 0);
    gLog = os_log_create("org.unixnu.opd-brightd", "daemon");

    if (!initDisplayServices(true)) {
        fprintf(stderr, "[opd-brightd] ERROR: DisplayServices symbols unavailable\n");
        return 1;
    }

    if (isUnitTest || isSelfTest) {
        if (!opdBrightRunCfBridgeSelfTest()) {
            fprintf(stderr, "[opd-brightd] ERROR: CFNotificationCallback bridge self-test failed\n");
            return 1;
        }
        if (isUnitTest) {
            printf("PASS: opd_brightd_cf_bridge_test (DisplayServices symbols + 5-arg CFNotificationCallback bridge OK)\n");
            return 0;
        }
    }

    gStore = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("org.unixnu.opd-brightd"), scDynamicStoreCallback, NULL);
    if (!gStore && !isSelfTest) {
        fprintf(stderr, "[opd-brightd] ERROR: SCDynamicStoreCreate failed\n");
        return 1;
    }

    if (isSelfTest) {
        int mode = 0, ac = 1, reduce = 0;
        queryEnvironment(&mode, &ac, &reduce);
        float live = readLiveBrightness(resolveTargetDisplayID());
        printf("mode=%d ac=%d reduce=%d backlight=%d screenOff=%d smooth=%d brightness=%.4f\n",
               mode, ac, reduce, probeBacklightServiceReady() ? 1 : 0,
               isOpdHardwareScreenOff() ? 1 : 0, gDSSetBrightnessSmooth ? 1 : 0, (double)live);
        if (gStore) CFRelease(gStore);
        return 0;
    }

    capStderrLogIfNeeded();

    queryCurrentBootUuid(gCurrentBootUuid);
    float persisted[OPD_ENERGY_MODE_COUNT];
    int lastMode = -1, lastAC = -1, lastReduce = -1;
    bool lastDeferredPending = false;
    char lastBootUuid[64] = "";
    loadPersistedPrefs(persisted, &lastMode, &lastAC, &lastReduce, &lastDeferredPending, lastBootUuid);
    const bool hasAnySaved = opdBrightValid(persisted[0]) ||
                             opdBrightValid(persisted[1]) ||
                             opdBrightValid(persisted[2]);
    const bool bootUuidChanged = (gCurrentBootUuid[0] != '\0') &&
                                 (lastBootUuid[0] == '\0' || strcmp(gCurrentBootUuid, lastBootUuid) != 0);
    const bool isNewBootSession = hasAnySaved && (bootUuidChanged || !probeBacklightServiceReady());
    opdBrightInitBootEx(&gState, persisted, lastMode, lastAC, lastReduce, isNewBootSession, lastDeferredPending);
    if (bootUuidChanged) {
        gState.dirtyPrefs = true;
    }

    gRampTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (gRampTimer) {
        dispatch_source_set_timer(gRampTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_source_set_event_handler(gRampTimer, ^{
            if (!gRampActive) {
                stopSmoothRamp();
                return;
            }
            const uint64_t nowMs = monotonicMs();
            if (!isDisplayActive(gRampTargetID)) {
                stopSmoothRamp();
                opdBrightOnDisplayInactive(&gState, nowMs);
                disarmCommitTimer();
                savePrefsIfDirty();
                return;
            }
            const uint64_t elapsed = (nowMs >= gRampStartMs) ? (nowMs - gRampStartMs) : 0ULL;
            const float stepVal = opdBrightSmoothStep(gRampOrigin, gRampTarget,
                                                      elapsed, OPD_BRIGHT_SMOOTH_TRANSITION_MS);
            gVisualBrightness = stepVal;
            if (gDSSetBrightnessSmooth && elapsed <= 450ULL) {
                const float curLive = readLiveBrightness(gRampTargetID);
                if (opdBrightValid(curLive)) {
                    (void)gDSSetBrightnessSmooth(gRampTargetID, stepVal - curLive);
                }
            }
            (void)gDSSetBrightness(gRampTargetID, stepVal);
            if (elapsed >= OPD_BRIGHT_SMOOTH_TRANSITION_MS) {
                gVisualBrightness = gRampTarget;
                stopSmoothRamp();
            }
        });
        dispatch_resume(gRampTimer);
    }

    gCommitTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!gCommitTimer) {
        fprintf(stderr, "[opd-brightd] ERROR: dispatch_source_create failed\n");
        CFRelease(gStore);
        return 1;
    }
    dispatch_source_set_timer(gCommitTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(gCommitTimer, ^{
        disarmCommitTimer();
        const uint64_t nowMs = monotonicMs();
        if (!isDisplayActive(resolveTargetDisplayID())) {
            opdBrightOnDisplayInactive(&gState, nowMs);
            savePrefsIfDirty();
            return;
        }
        opdBrightCommitPendingIfDue(&gState, nowMs);
        if (gState.pendingValid) {
            armCommitTimer(nowMs);
        }
        savePrefsIfDirty();
    });
    dispatch_resume(gCommitTimer);

    const void *watchedKeys[2] = {OPD_PM_CURRENT_KEY, OPD_CONSOLE_USER_KEY};
    CFArrayRef keysArr = CFArrayCreate(kCFAllocatorDefault, watchedKeys, 2, &kCFTypeArrayCallBacks);
    if (keysArr) {
        SCDynamicStoreSetNotificationKeys(gStore, keysArr, NULL);
        CFRelease(keysArr);
    }
    if (!SCDynamicStoreSetDispatchQueue(gStore, dispatch_get_main_queue())) {
        fprintf(stderr, "[opd-brightd] ERROR: SCDynamicStoreSetDispatchQueue failed\n");
        CFRelease(gStore);
        return 1;
    }

    static const char *const kNotifyNames[3] = {
        "com.apple.system.powersources.source",
        "com.apple.system.lowpowermode",
        "com.apple.system.highpowermode",
    };
    int tokens[4] = {0, 0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        const char *noteName = kNotifyNames[i];
        uint32_t nrc = notify_register_dispatch(noteName, &tokens[i], dispatch_get_main_queue(), ^(int t) {
            (void)t;
            syncEnvironmentNow(noteName);
        });
        if (nrc != NOTIFY_STATUS_OK) {
            os_log_error(gLog, "notify_register_dispatch(%{public}s) failed: %u", noteName, nrc);
        }
    }

    uint32_t erc = notify_register_dispatch(OPD_ENERGY_NOTE, &tokens[3], dispatch_get_main_queue(), ^(int t) {
        (void)t;
        syncEnvironmentNow(OPD_ENERGY_NOTE);
        const uint64_t gen = ++gEnergyNoteGeneration;
        static const uint64_t kFollowMs[2] = {120ULL, 350ULL};
        for (int k = 0; k < 2; ++k) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kFollowMs[k] * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                if (gEnergyNoteGeneration != gen) return;
                syncEnvironmentNow("org.unixnu.opd.energy-followup");
            });
        }
    });
    if (erc != NOTIFY_STATUS_OK) {
        os_log_error(gLog, "notify_register_dispatch(org.unixnu.opd.energy) failed: %u", erc);
    }

    uint32_t src = notify_register_dispatch(OPD_SCREEN_STATE_NOTE, &gScreenStateToken, dispatch_get_main_queue(), ^(int t) {
        uint64_t packed = 0;
        if (notify_get_state(t, &packed) == NOTIFY_STATUS_OK && (packed & 1ULL) != 0ULL) {
            stopSmoothRamp();
            opdBrightOnDisplayInactive(&gState, monotonicMs());
            disarmCommitTimer();
            savePrefsIfDirty();
            return;
        }
        opdBrightOnWakeOrServiceReady(&gState);
        handleWakeOrSessionEvent("opd-screen-wake");
    });
    if (src != NOTIFY_STATUS_OK) {
        gScreenStateToken = NOTIFY_TOKEN_INVALID;
        os_log_error(gLog, "notify_register_dispatch(org.unixnu.opdunlock.screen-state) failed: %u", src);
    }

    registerWakeAndBacklightNotifications();
    if (gBacklightReady) {
        refreshDisplayNotificationRegistrationFor(resolveTargetDisplayID());
    }
    CGDisplayRegisterReconfigurationCallback(displayReconfigCallback, NULL);

    dispatch_async(dispatch_get_main_queue(), ^{
        syncEnvironmentNow("startup");
        os_log_info(gLog, "ready mode=%d ac=%d reduce=%d backlight=%d smooth=%d saved=(%.3f, %.3f, %.3f)",
                    gState.activeMode, gState.activeAC, gState.activeReduce, gBacklightReady ? 1 : 0,
                    gDSSetBrightnessSmooth ? 1 : 0,
                    (double)gState.saved[0], (double)gState.saved[1], (double)gState.saved[2]);
        capStderrLogIfNeeded();
        fprintf(stderr, "[opd-brightd] ready mode=%d ac=%d reduce=%d backlight=%d smooth=%d saved=(%.3f, %.3f, %.3f)\n",
                gState.activeMode, gState.activeAC, gState.activeReduce, gBacklightReady ? 1 : 0,
                gDSSetBrightnessSmooth ? 1 : 0,
                (double)gState.saved[0], (double)gState.saved[1], (double)gState.saved[2]);
        fflush(stderr);
    });

    CFRunLoopRun();
    return 0;
}
