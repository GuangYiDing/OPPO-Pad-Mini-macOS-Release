// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C state machine for opd-brightd: binds display brightness to macOS's 3 Energy Modes
// (0 = Automatic, 1 = Low Power, 2 = High Power) instead of raw charger plug/unplug state,
// and neutralizes CoreBrightness CBDisplayModuleSKL's destructive 140-nit / 200-nit non-ALS Snapping.
// Zero macOS framework dependencies so Gate C compiles and tests production logic directly.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OPD_ENERGY_MODE_AUTO = 0,
    OPD_ENERGY_MODE_LOW  = 1,
    OPD_ENERGY_MODE_HIGH = 2,
    OPD_ENERGY_MODE_COUNT = 3,
};

enum {
    OPD_BRIGHT_PANEL_VENDOR  = 0x0610u,
    OPD_BRIGHT_PANEL_PRODUCT = 0x2515u,
};

// Portable bitmasks matching <CoreGraphics/CGDisplayConfiguration.h> (verified via _Static_assert in opd-brightd-cf.h).
enum {
    OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG   = (1u << 0),
    OPD_BRIGHT_CG_SET_MODE_FLAG       = (1u << 3),
    OPD_BRIGHT_CG_ADD_FLAG            = (1u << 4),
    OPD_BRIGHT_CG_REMOVE_FLAG         = (1u << 5),
    OPD_BRIGHT_CG_ENABLED_FLAG        = (1u << 8),
    OPD_BRIGHT_CG_DISABLED_FLAG       = (1u << 9),
    OPD_BRIGHT_CG_MIRROR_FLAG         = (1u << 10),
    OPD_BRIGHT_CG_UNMIRROR_FLAG       = (1u << 11),
    OPD_BRIGHT_CG_DESKTOP_SHAPE_FLAG  = (1u << 12),
    OPD_BRIGHT_CG_PANEL_RECONFIG_MASK = (OPD_BRIGHT_CG_SET_MODE_FLAG |
                                         OPD_BRIGHT_CG_ADD_FLAG |
                                         OPD_BRIGHT_CG_REMOVE_FLAG |
                                         OPD_BRIGHT_CG_ENABLED_FLAG |
                                         OPD_BRIGHT_CG_DISABLED_FLAG |
                                         OPD_BRIGHT_CG_MIRROR_FLAG |
                                         OPD_BRIGHT_CG_UNMIRROR_FLAG),
};

typedef struct {
    uint32_t displayID;
    uint32_t vendorID;
    uint32_t productID;
    bool isBuiltin;
} OpdBrightDisplayDesc;

#define OPD_BRIGHT_UNSET (-1.0f)
#define OPD_BRIGHT_EPS   (0.004f)

// Duration of the 60 Hz cosine ease-in-out brightness transition across Energy Modes (2.0 s).
#define OPD_BRIGHT_SMOOTH_TRANSITION_MS (2000ULL)

// Covers the 2.0 s smooth brightness transition + 400 ms post-glide settle margin.
#define OPD_BRIGHT_RAMP_GUARD_MS (2400ULL)

// Self-echo guard (outlasting the 2000 ms smooth transition) when Energy Mode switches manually
// without changing AC or ReduceBrightness.
#define OPD_BRIGHT_ECHO_GUARD_MS (2250ULL)

// Short self-echo guard after an instant post-FPS-switch `forceHardwareWrite` nudge.
#define OPD_BRIGHT_NUDGE_ECHO_GUARD_MS (350ULL)

// Post-refresh-rate-switch hardware resync delay: strictly exceeds Opd2515Backlight's 800 ms
// `kFpsSwitchGuardNs` so any write dropped by the kernel during `setDigitalOutMode()` is
// force-nudged to the physical panel once the kernel guard lifts.
#define OPD_BRIGHT_FPS_GUARD_RESYNC_MS (900ULL)

// Pre-transition settle window: user slider edits settle for >= 450 ms before committing to saved[mode],
// preventing early CoreBrightness ramp ticks (arriving a few ms before SCDynamicStore/notify) from
// corrupting the outgoing Energy Mode's saved brightness.
#define OPD_BRIGHT_PRE_TRANSITION_DISCARD_MS (450ULL)

// Maximum consecutive DisplayServicesSetBrightness retry attempts per transition (after initial attempt)
// before yielding until the next real environment, wake, or backlight-service-match event.
#define OPD_BRIGHT_MAX_APPLY_RETRIES (5u)

typedef struct {
    int activeMode;                // -1 until first environment sync, else 0..2
    int lastPersistedMode;         // -1 if none, else 0..2 from previous daemon run
    int lastPersistedAC;           // -1 if none, else 0 or 1 from previous daemon run
    int lastPersistedReduce;       // -1 if none, else 0 or 1 from previous daemon run
    int activeAC;                  // -1 until first sync, else 0 or 1
    int activeReduce;              // -1 until first sync, else 0 or 1
    bool isNewBootSession;         // true when kern.bootsessionuuid changed since last persisted session
    bool persistedDeferredPending; // true if previous daemon run exited with an unapplied restore
    bool unappliedRestore;         // true while target brightness has not yet been confirmed applied
    bool needsInitialLiveSync;     // true if daemon cold-started while display/backlight was inactive
    bool deferredApplyPending;     // true if a mode/power transition occurred while display/backlight was inactive
    bool deferredArmRampGuard;     // true if the deferred wake apply should arm the full 1600 ms ramp guard
    bool inReconfigBegin;          // true between BeginConfiguration and completion on the target panel
    uint64_t fpsGuardUntilMs;      // monotonic deadline (now + 900 ms) covering kernel's 800 ms kFpsSwitchGuardNs
    bool fpsResyncPending;         // true ONLY if a real brightness transition overlapped the 800 ms FPS guard window
    uint64_t fpsResyncAfterMs;     // monotonic deadline (>= 900 ms post-reconfig) for FPS hardware force-resync
    uint32_t applyFailures;        // consecutive failed apply attempts for current transition
    uint64_t retryNotBeforeMs;     // monotonic timestamp gating next retry during exponential backoff
    float saved[OPD_ENERGY_MODE_COUNT];
    bool dirtyPrefs;

    bool pendingValid;
    int pendingMode;
    float pendingValue;
    uint64_t pendingLastMs;

    bool guardActive;
    float guardTarget;
    uint64_t guardUntilMs;
    uint64_t transitionGuardUntilMs;    // real mode/power/restore transition guard (promotes to deferred on sleep)
    uint64_t panelReconfigGuardUntilMs; // confirmed panel SetMode/lifecycle guard (survives `!affectsPanel`, no sleep promote)
    uint64_t beginSpeculativeUntilMs;   // unconfirmed BeginConfiguration guard (released if completion is `!affectsPanel`)
} OpdBrightState;

static inline bool opdBrightValid(float b) {
    return isfinite(b) && b >= 0.0f && b <= 1.0f;
}

static inline float opdBrightClamp(float b) {
    if (!isfinite(b)) return 0.5f;
    if (b < 0.0f) return 0.0f;
    if (b > 1.0f) return 1.0f;
    return b;
}

static inline int opdBrightClampMode(int mode) {
    return (mode >= 0 && mode < OPD_ENERGY_MODE_COUNT) ? mode : OPD_ENERGY_MODE_AUTO;
}

static inline bool opdBrightObserverMatchesDisplay(uintptr_t observerRaw, uint32_t expectedDisplayID) {
    return expectedDisplayID != 0u && observerRaw == (uintptr_t)expectedDisplayID;
}

// Matches tools/tablet/opd-panel.h (`opdPanel()`): scores +2 for OPD2515 vendor:product
// (0x0610:0x2515) and +1 for built-in, returning 0 (`kCGNullDirectDisplay`) when only external
// monitors are online so external USB-C/DP displays are never targeted.
static inline uint32_t opdBrightSelectTargetDisplay(
    const OpdBrightDisplayDesc *displays,
    uint32_t count
) {
    if (!displays || count == 0u) return 0u;
    uint32_t bestID = 0u;
    int bestScore = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (displays[i].displayID == 0u) continue;
        int score = displays[i].isBuiltin ? 1 : 0;
        if (displays[i].vendorID == OPD_BRIGHT_PANEL_VENDOR &&
            displays[i].productID == OPD_BRIGHT_PANEL_PRODUCT) {
            score += 2;
        }
        if (score > bestScore) {
            bestScore = score;
            bestID = displays[i].displayID;
        }
    }
    return bestID;
}

// Returns true iff `desc` identifies OPD2515's own panel (physical built-in or WindowServer's
// 0x0610:0x2515 virtual panel copy), never an external USB-C/DP monitor.
static inline bool opdBrightIsPanelDisplay(const OpdBrightDisplayDesc *desc) {
    if (!desc || desc->displayID == 0u) return false;
    if (desc->isBuiltin) return true;
    return (desc->vendorID == OPD_BRIGHT_PANEL_VENDOR &&
            desc->productID == OPD_BRIGHT_PANEL_PRODUCT);
}

static inline bool opdBrightReconfigFlagsAffectPanel(uint32_t cgFlags) {
    return (cgFlags & (uint32_t)OPD_BRIGHT_CG_PANEL_RECONFIG_MASK) != 0u;
}

// Session metadata (`last_boot_uuid`, `last_active_*`, `deferred_apply_pending`) must not be flushed
// to disk before the initial `startup` environment sync has consumed `isNewBootSession`.
static inline bool opdBrightCanPersistSessionState(const OpdBrightState *st) {
    return st != NULL && st->activeMode >= 0 && !st->isNewBootSession;
}
// Filters CoreGraphics `displayReconfigCallback` events by display identity:
// - External USB-C/DP monitors are always ignored.
// - When a physical built-in panel (`resolvedTargetID`) is online alongside WindowServer's virtual
//   copy (`4u`, `isBuiltin == false`), sibling `4u` callbacks are ignored so `4u`'s `!affectsPanel`
//   completion cannot cancel `1u`'s `inReconfigBegin`, `guardActive`, or `fpsResyncPending`, while
//   physical `1u` (`reconfigIsBuiltin == true`) always passes even during `4u -> 1u` BeginConfiguration.
static inline bool opdBrightShouldHandleDisplayReconfigEx(
    uint32_t reconfigDisplayID,
    bool reconfigIsPanel,
    bool reconfigIsBuiltin,
    uint32_t resolvedTargetID,
    uint32_t registeredDisplayID
) {
    if (reconfigDisplayID == 0u) return false;
    if (resolvedTargetID != 0u) {
        return (reconfigDisplayID == resolvedTargetID) || reconfigIsBuiltin;
    }
    if (reconfigIsPanel) return true;
    if (registeredDisplayID != 0u && reconfigDisplayID == registeredDisplayID) return true;
    return false;
}

static inline bool opdBrightShouldHandleDisplayReconfig(
    uint32_t reconfigDisplayID,
    bool reconfigIsPanel,
    uint32_t resolvedTargetID,
    uint32_t registeredDisplayID
) {
    return opdBrightShouldHandleDisplayReconfigEx(reconfigDisplayID, reconfigIsPanel,
                                                  false, resolvedTargetID, registeredDisplayID);
}

static inline int opdBrightModeRank(int mode) {
    switch (opdBrightClampMode(mode)) {
        case OPD_ENERGY_MODE_LOW:  return 0;
        case OPD_ENERGY_MODE_AUTO: return 1;
        case OPD_ENERGY_MODE_HIGH: return 2;
        default:                   return 1;
    }
}

static inline float opdBrightDefaultForUnsetMode(int fromMode, float fromBrightness, int targetMode) {
    const float base = opdBrightValid(fromBrightness) ? fromBrightness : 0.65f;
    const int deltaRank = opdBrightModeRank(targetMode) - opdBrightModeRank(fromMode);
    const float candidate = base + 0.12f * (float)deltaRank;
    const float floorVal = (base < 0.10f) ? base : 0.10f;
    if (candidate < floorVal) return floorVal;
    if (candidate > 1.0f) return 1.0f;
    return candidate;
}

// Parses `screenOff=0` or `screenOff=1` from `kern.opd2515.idle_display_status` without positional coupling.
static inline bool opdBrightParseScreenOffStatus(const char *status, bool *outScreenOff) {
    if (!status || !outScreenOff) return false;
    static const char kKey[] = "screenOff=";
    const size_t keyLen = sizeof(kKey) - 1u;
    const char *p = status;
    while ((p = strstr(p, kKey)) != NULL) {
        const bool atTokenStart = (p == status) || (p[-1] == ' ') || (p[-1] == '\t') || (p[-1] == '\n');
        if (atTokenStart) {
            const char v = p[keyLen];
            const char next = p[keyLen + 1u];
            const bool atTokenEnd = (next == '\0') || (next == ' ') || (next == '\t') ||
                                    (next == '\r') || (next == '\n');
            if ((v == '0' || v == '1') && atTokenEnd) {
                *outScreenOff = (v == '1');
                return true;
            }
        }
        p += keyLen;
    }
    return false;
}

// Computes a C1-continuous cosine ease-in-out interpolation `0.5 * (1 - cos(pi * u))` between
// `origin` and `target` over `durationMs`, clamping cleanly at endpoints.
static inline float opdBrightSmoothStep(
    float origin,
    float target,
    uint64_t elapsedMs,
    uint64_t durationMs
) {
    const float a = opdBrightClamp(origin);
    const float b = opdBrightClamp(target);
    if (durationMs == 0ULL || elapsedMs >= durationMs) {
        return b;
    }
    if (elapsedMs == 0ULL) {
        return a;
    }
    const double u = (double)elapsedMs / (double)durationMs;
    const double s = 0.5 * (1.0 - cos(3.14159265358979323846 * u));
    return opdBrightClamp((float)((double)a + ((double)b - (double)a) * s));
}

// Computes an intermediate nudge brightness distinct from `target` so CoreBrightness cannot
// deduplicate a hardware write after `Opd2515Backlight` dropped writes during `screenOff=1`
// or `kFpsSwitchGuardNs`.
static inline float opdBrightNudgeTarget(float target) {
    const float t = opdBrightClamp(target);
    return (t >= 0.5f) ? opdBrightClamp(t - 0.01f) : opdBrightClamp(t + 0.01f);
}

static inline void opdBrightResolveEnvironment(
    int ac,
    bool prefsHasMode,
    int prefsMode,
    bool prefsHasReduce,
    int prefsReduce,
    bool curDictPresent,
    bool curHasMode,
    int curMode,
    bool curHasReduce,
    int curReduce,
    int kernelPowerMode,
    int *outMode,
    int *outAC,
    int *outReduce
) {
    const int normAC = ac ? 1 : 0;
    int mode = -1;
    if (prefsHasMode) {
        mode = prefsMode;
    } else if (curDictPresent && curHasMode) {
        mode = curMode;
    } else if (kernelPowerMode >= 0 && kernelPowerMode < OPD_ENERGY_MODE_COUNT) {
        mode = kernelPowerMode;
    } else {
        mode = OPD_ENERGY_MODE_AUTO;
    }

    int reduce = 0;
    if (curDictPresent) {
        reduce = (curHasReduce && curReduce != 0) ? 1 : 0;
    } else if (prefsHasReduce) {
        reduce = (prefsReduce != 0) ? 1 : 0;
    }

    if (outMode) *outMode = opdBrightClampMode(mode);
    if (outAC) *outAC = normAC;
    if (outReduce) *outReduce = reduce;
}

static inline void opdBrightSetSaved(OpdBrightState *st, int mode, float val) {
    if (!st || !opdBrightValid(val)) return;
    const int m = opdBrightClampMode(mode);
    if (!opdBrightValid(st->saved[m]) || fabsf(st->saved[m] - val) > 0.001f) {
        st->saved[m] = val;
        st->dirtyPrefs = true;
    }
}

static inline void opdBrightSetUnappliedRestore(OpdBrightState *st, bool pending) {
    if (!st) return;
    if (st->unappliedRestore != pending) {
        st->unappliedRestore = pending;
        st->dirtyPrefs = true;
    }
}

static inline void opdBrightInitBootEx(
    OpdBrightState *st,
    const float persisted[OPD_ENERGY_MODE_COUNT],
    int lastPersistedMode,
    int lastPersistedAC,
    int lastPersistedReduce,
    bool isNewBootSession,
    bool lastDeferredPending
) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->activeMode = -1;
    st->lastPersistedMode = (lastPersistedMode >= 0 && lastPersistedMode < OPD_ENERGY_MODE_COUNT)
                                ? lastPersistedMode
                                : -1;
    st->lastPersistedAC = (lastPersistedAC == 0 || lastPersistedAC == 1) ? lastPersistedAC : -1;
    st->lastPersistedReduce = (lastPersistedReduce == 0 || lastPersistedReduce == 1) ? lastPersistedReduce : -1;
    st->activeAC = -1;
    st->activeReduce = -1;
    st->isNewBootSession = isNewBootSession;
    st->persistedDeferredPending = lastDeferredPending;
    st->unappliedRestore = lastDeferredPending;
    for (int i = 0; i < OPD_ENERGY_MODE_COUNT; ++i) {
        st->saved[i] = (persisted && opdBrightValid(persisted[i])) ? persisted[i] : OPD_BRIGHT_UNSET;
    }
}

static inline void opdBrightInitBoot(
    OpdBrightState *st,
    const float persisted[OPD_ENERGY_MODE_COUNT],
    int lastPersistedMode,
    int lastPersistedAC,
    int lastPersistedReduce,
    bool isNewBootSession
) {
    opdBrightInitBootEx(st, persisted, lastPersistedMode, lastPersistedAC, lastPersistedReduce, isNewBootSession, false);
}

static inline void opdBrightInitEx(
    OpdBrightState *st,
    const float persisted[OPD_ENERGY_MODE_COUNT],
    int lastPersistedMode,
    int lastPersistedAC,
    int lastPersistedReduce
) {
    opdBrightInitBootEx(st, persisted, lastPersistedMode, lastPersistedAC, lastPersistedReduce, false, false);
}

static inline void opdBrightInit(
    OpdBrightState *st,
    const float persisted[OPD_ENERGY_MODE_COUNT],
    int lastPersistedMode
) {
    opdBrightInitBootEx(st, persisted, lastPersistedMode, -1, -1, false, false);
}

// Returns remaining delay in ms (>= 25 ms) until `pendingValue` reaches the 450 ms settle threshold,
// or 0 if no pending slider candidate exists or it is already due for commit.
static inline uint64_t opdBrightPendingRemainingMs(const OpdBrightState *st, uint64_t nowMs) {
    if (!st || !st->pendingValid) return 0ULL;
    if (st->pendingMode < 0 || st->pendingMode >= OPD_ENERGY_MODE_COUNT || st->pendingMode != st->activeMode) {
        return 0ULL;
    }
    const uint64_t elapsed = (nowMs >= st->pendingLastMs) ? (nowMs - st->pendingLastMs) : 0ULL;
    if (elapsed >= OPD_BRIGHT_PRE_TRANSITION_DISCARD_MS) return 0ULL;
    return (OPD_BRIGHT_PRE_TRANSITION_DISCARD_MS - elapsed) + 25ULL;
}

static inline void opdBrightCommitPendingIfDue(OpdBrightState *st, uint64_t nowMs) {
    if (!st || !st->pendingValid) return;
    if (st->pendingMode < 0 || st->pendingMode >= OPD_ENERGY_MODE_COUNT || st->pendingMode != st->activeMode) {
        st->pendingValid = false;
        return;
    }
    if (nowMs >= st->pendingLastMs &&
        (nowMs - st->pendingLastMs) >= OPD_BRIGHT_PRE_TRANSITION_DISCARD_MS) {
        opdBrightSetSaved(st, st->pendingMode, st->pendingValue);
        st->fpsResyncPending = false;
        st->fpsResyncAfterMs = 0ULL;
        opdBrightSetUnappliedRestore(st, false);
        st->pendingValid = false;
    }
}

static inline void opdBrightClearAllGuards(OpdBrightState *st) {
    if (!st) return;
    st->guardActive = false;
    st->guardUntilMs = 0ULL;
    st->transitionGuardUntilMs = 0ULL;
    st->panelReconfigGuardUntilMs = 0ULL;
    st->beginSpeculativeUntilMs = 0ULL;
}

static inline void opdBrightSyncGuardCeiling(OpdBrightState *st, float target, uint64_t nowMs) {
    if (!st) return;
    if (st->transitionGuardUntilMs <= nowMs) st->transitionGuardUntilMs = 0ULL;
    if (st->panelReconfigGuardUntilMs <= nowMs) st->panelReconfigGuardUntilMs = 0ULL;
    if (st->beginSpeculativeUntilMs <= nowMs) st->beginSpeculativeUntilMs = 0ULL;

    uint64_t maxUntil = st->transitionGuardUntilMs;
    if (st->panelReconfigGuardUntilMs > maxUntil) maxUntil = st->panelReconfigGuardUntilMs;
    if (st->beginSpeculativeUntilMs > maxUntil) maxUntil = st->beginSpeculativeUntilMs;

    if (maxUntil > nowMs) {
        st->guardActive = true;
        st->guardTarget = opdBrightClamp(target);
        st->guardUntilMs = maxUntil;
    } else {
        opdBrightClearAllGuards(st);
    }
}

// Clears uncommitted slider candidates and promotes in-flight (`nowMs < transitionGuardUntilMs`)
// transition ramp guards, unapplied restores, or pending FPS resyncs into `deferredApplyPending`
// when display/panel goes inactive. Reconfig-only guards (`panelReconfigGuardUntilMs` /
// `beginSpeculativeUntilMs`, where no mode/power transition occurred) are dropped cleanly without
// forcing a wake write over tcs3720 ALS.
static inline void opdBrightOnDisplayInactive(OpdBrightState *st, uint64_t nowMs) {
    if (!st) return;
    st->pendingValid = false;
    st->inReconfigBegin = false;
    bool promoteToDeferred = st->unappliedRestore;
    if (st->fpsResyncPending) {
        promoteToDeferred = true;
        if (nowMs >= st->fpsResyncAfterMs) {
            st->fpsResyncPending = false;
            st->fpsResyncAfterMs = 0ULL;
        }
    }
    if (st->transitionGuardUntilMs > nowMs) {
        promoteToDeferred = true;
    }
    opdBrightClearAllGuards(st);
    if (promoteToDeferred && st->activeMode >= 0 && opdBrightValid(st->saved[st->activeMode])) {
        st->deferredApplyPending = true;
        st->deferredArmRampGuard = true;
        opdBrightSetUnappliedRestore(st, true);
    }
}

static inline void opdBrightArmGuard(OpdBrightState *st, float target, uint64_t nowMs, uint64_t durationMs) {
    const uint64_t candidateUntil = (UINT64_MAX - nowMs < durationMs) ? UINT64_MAX : (nowMs + durationMs);
    if (candidateUntil > st->transitionGuardUntilMs) {
        st->transitionGuardUntilMs = candidateUntil;
    }
    opdBrightSyncGuardCeiling(st, target, nowMs);
}

// Latches a post-800ms hardware resync ONLY when an actual target transition executes while the
// kernel's 800 ms `kFpsSwitchGuardNs` window may be active (`inReconfigBegin` or `nowMs < fpsGuardUntilMs`),
// avoiding spurious `+900 ms` hardware writes on pure 90-degree rotations or when `tcs3720` ALS is active.
static inline void opdBrightLatchFpsResyncIfInWindow(OpdBrightState *st, uint64_t nowMs) {
    if (!st) return;
    uint64_t deadline = 0ULL;
    if (st->fpsGuardUntilMs != 0ULL && nowMs < st->fpsGuardUntilMs) {
        deadline = st->fpsGuardUntilMs;
    } else if (st->inReconfigBegin) {
        deadline = (UINT64_MAX - nowMs < OPD_BRIGHT_FPS_GUARD_RESYNC_MS)
                       ? UINT64_MAX
                       : (nowMs + OPD_BRIGHT_FPS_GUARD_RESYNC_MS);
    }
    if (deadline != 0ULL) {
        st->fpsResyncPending = true;
        if (deadline > st->fpsResyncAfterMs) {
            st->fpsResyncAfterMs = deadline;
        }
        opdBrightSetUnappliedRestore(st, true);
    }
}

static inline uint64_t opdBrightRetryDelayMs(uint32_t failureCount) {
    if (failureCount == 0u || failureCount > OPD_BRIGHT_MAX_APPLY_RETRIES) return 0ULL;
    return 250ULL << (failureCount - 1u); // 250, 500, 1000, 2000, 4000 ms
}

static inline void opdBrightResetRetryBudget(OpdBrightState *st) {
    if (!st) return;
    st->applyFailures = 0u;
    st->retryNotBeforeMs = 0ULL;
}

static inline void opdBrightOnWakeOrServiceReady(OpdBrightState *st) {
    if (!st) return;
    opdBrightResetRetryBudget(st);
    if (st->unappliedRestore && st->activeMode >= 0 && opdBrightValid(st->saved[st->activeMode])) {
        st->deferredApplyPending = true;
        st->deferredArmRampGuard = true;
    }
}

static inline void opdBrightNoteApplySucceeded(OpdBrightState *st) {
    if (!st) return;
    st->applyFailures = 0u;
    st->retryNotBeforeMs = 0ULL;
    if (!st->deferredApplyPending && !st->fpsResyncPending) {
        opdBrightSetUnappliedRestore(st, false);
    }
}

// Re-latches deferred apply with enforced `retryNotBeforeMs` exponential backoff up to
// OPD_BRIGHT_MAX_APPLY_RETRIES; once exhausted, clears deferredApplyPending and guardActive
// while retaining `unappliedRestore = true` so a subsequent wake/restart still restores saved[mode].
static inline bool opdBrightNoteApplyFailed(OpdBrightState *st, uint64_t nowMs, uint64_t *outRetryDelayMs) {
    if (outRetryDelayMs) *outRetryDelayMs = 0ULL;
    if (!st || st->activeMode < 0) return false;
    opdBrightSetUnappliedRestore(st, true);
    if (st->applyFailures < UINT32_MAX) {
        st->applyFailures += 1u;
    }
    if (st->applyFailures <= OPD_BRIGHT_MAX_APPLY_RETRIES) {
        const uint64_t delay = opdBrightRetryDelayMs(st->applyFailures);
        st->deferredApplyPending = true;
        st->deferredArmRampGuard = true;
        opdBrightClearAllGuards(st);
        st->retryNotBeforeMs = (UINT64_MAX - nowMs < delay) ? UINT64_MAX : (nowMs + delay);
        if (outRetryDelayMs) *outRetryDelayMs = delay;
        return true;
    }
    st->deferredApplyPending = false;
    st->deferredArmRampGuard = false;
    st->fpsResyncPending = false;
    st->fpsResyncAfterMs = 0ULL;
    opdBrightClearAllGuards(st);
    st->retryNotBeforeMs = 0ULL;
    return false;
}

// Handles CoreGraphics `displayReconfigCallback` with full `CGDisplayChangeSummaryFlags`:
// - On `BeginConfiguration`: arms `beginSpeculativeUntilMs` so any early `0.6225445f` reset is caught.
// - On completion WITHOUT panel mode/lifecycle flags (`DesktopShapeChanged` / `Moved` / `SetMain` / `0`):
//   clears ONLY `beginSpeculativeUntilMs`, preserving any active `transitionGuardUntilMs` or confirmed
//   `panelReconfigGuardUntilMs` while immediately unlocking the built-in slider when no real guard exists.
// - On completion WITH panel mode/lifecycle flags (`kCGDisplaySetModeFlag`, etc.): arms confirmed
//   `panelReconfigGuardUntilMs` (1600 ms) and records `fpsGuardUntilMs = now + 900 ms` WITHOUT scheduling
//   a `+900 ms` `forceHardwareWrite` unless a real mode/power/restore transition overlapped the window.
static inline void opdBrightOnDisplayReconfigEx(
    OpdBrightState *st,
    uint32_t cgFlags,
    bool displayActive,
    uint64_t nowMs
) {
    if (!st) return;
    const bool isBeginConfig = (cgFlags & (uint32_t)OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG) != 0u;
    const bool affectsPanel = opdBrightReconfigFlagsAffectPanel(cgFlags);

    if (isBeginConfig) {
        if (st->pendingValid) {
            opdBrightCommitPendingIfDue(st, nowMs);
            st->pendingValid = false;
        }
        st->inReconfigBegin = true;
        if (st->activeMode < 0 || !opdBrightValid(st->saved[st->activeMode])) {
            return;
        }
        if (!displayActive) {
            opdBrightOnDisplayInactive(st, nowMs);
            st->inReconfigBegin = true;
            return;
        }
        st->beginSpeculativeUntilMs = (UINT64_MAX - nowMs < OPD_BRIGHT_RAMP_GUARD_MS)
                                          ? UINT64_MAX
                                          : (nowMs + OPD_BRIGHT_RAMP_GUARD_MS);
        opdBrightSyncGuardCeiling(st, st->saved[st->activeMode], nowMs);
        return;
    }

    // Completion callback (`!isBeginConfig`):
    const bool wasInBegin = st->inReconfigBegin;
    st->inReconfigBegin = false;
    st->beginSpeculativeUntilMs = 0ULL;
    if (!affectsPanel) {
        if (st->activeMode >= 0 && opdBrightValid(st->saved[st->activeMode])) {
            opdBrightSyncGuardCeiling(st, st->saved[st->activeMode], nowMs);
        } else {
            opdBrightClearAllGuards(st);
        }
        if (wasInBegin && st->fpsResyncPending &&
            (st->fpsGuardUntilMs == 0ULL || nowMs >= st->fpsGuardUntilMs)) {
            st->fpsResyncPending = false;
            st->fpsResyncAfterMs = 0ULL;
            if (!st->deferredApplyPending) {
                opdBrightSetUnappliedRestore(st, false);
            }
        }
        return;
    }

    if (st->pendingValid) {
        opdBrightCommitPendingIfDue(st, nowMs);
        st->pendingValid = false;
    }
    opdBrightResetRetryBudget(st);
    if (st->activeMode < 0 || !opdBrightValid(st->saved[st->activeMode])) {
        return;
    }

    const uint64_t guardDeadline = (UINT64_MAX - nowMs < OPD_BRIGHT_FPS_GUARD_RESYNC_MS)
                                       ? UINT64_MAX
                                       : (nowMs + OPD_BRIGHT_FPS_GUARD_RESYNC_MS);
    st->fpsGuardUntilMs = guardDeadline;
    if (st->fpsResyncPending && guardDeadline > st->fpsResyncAfterMs) {
        st->fpsResyncAfterMs = guardDeadline;
    }

    if (!displayActive) {
        opdBrightOnDisplayInactive(st, nowMs);
        return;
    }
    st->panelReconfigGuardUntilMs = (UINT64_MAX - nowMs < OPD_BRIGHT_RAMP_GUARD_MS)
                                        ? UINT64_MAX
                                        : (nowMs + OPD_BRIGHT_RAMP_GUARD_MS);
    opdBrightSyncGuardCeiling(st, st->saved[st->activeMode], nowMs);
}

static inline void opdBrightOnDisplayReconfig(
    OpdBrightState *st,
    bool isBeginConfig,
    bool displayActive,
    uint64_t nowMs
) {
    const uint32_t flags = isBeginConfig
                               ? (uint32_t)OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG
                               : (uint32_t)OPD_BRIGHT_CG_SET_MODE_FLAG;
    opdBrightOnDisplayReconfigEx(st, flags, displayActive, nowMs);
}

static inline bool opdBrightOnEnvironmentExWithForce(
    OpdBrightState *st,
    int rawMode,
    int rawAC,
    int rawReduce,
    bool displayActive,
    float liveBrightness,
    uint64_t nowMs,
    float *outApplyBrightness,
    bool *outForceHardwareWrite
) {
    if (outForceHardwareWrite) *outForceHardwareWrite = false;
    if (!st || !outApplyBrightness) return false;
    const int m = opdBrightClampMode(rawMode);
    const int ac = rawAC ? 1 : 0;
    const int reduce = rawReduce ? 1 : 0;

    if (!displayActive) {
        opdBrightOnDisplayInactive(st, nowMs);
    }

    // 1. Initial sync on daemon startup:
    if (st->activeMode < 0) {
        st->activeMode = m;
        st->activeAC = ac;
        st->activeReduce = reduce;
        opdBrightResetRetryBudget(st);
        const bool newBoot = st->isNewBootSession;
        const bool pendingFromPrevRun = st->persistedDeferredPending;
        st->isNewBootSession = false;
        st->persistedDeferredPending = false;
        const bool crossModeStart = (st->lastPersistedMode >= 0 && st->lastPersistedMode != m);
        const bool powerChangedSinceLastSession =
            (st->lastPersistedMode == m) &&
            ((st->lastPersistedAC >= 0 && st->lastPersistedAC != ac) ||
             (st->lastPersistedReduce >= 0 && st->lastPersistedReduce != reduce) ||
             (st->lastPersistedAC < 0 && st->lastPersistedReduce < 0 &&
              reduce == 1 && opdBrightValid(st->saved[m]) && st->saved[m] > 0.6225f &&
              opdBrightValid(liveBrightness) && fabsf(liveBrightness - 0.50f) <= 0.01f));
        // Restore `saved[m]` on a new kernel boot (`newBoot`), an unapplied transition carried across
        // daemon restart (`pendingFromPrevRun`), cross-mode login, or AC<->Battery change across sessions.
        // On a clean mid-session KeepAlive respawn (`!newBoot && !pendingFromPrevRun`, same mode/ac/reduce),
        // adopt `liveBrightness`.
        const bool shouldRestoreSaved =
            (newBoot || pendingFromPrevRun || crossModeStart || powerChangedSinceLastSession) &&
            opdBrightValid(st->saved[m]);

        if (newBoot || pendingFromPrevRun ||
            st->lastPersistedMode != m || st->lastPersistedAC != ac || st->lastPersistedReduce != reduce) {
            st->dirtyPrefs = true;
        }
        st->lastPersistedMode = m;
        st->lastPersistedAC = ac;
        st->lastPersistedReduce = reduce;

        if (!displayActive) {
            if (shouldRestoreSaved) {
                st->deferredApplyPending = true;
                st->deferredArmRampGuard = true;
                opdBrightSetUnappliedRestore(st, true);
            } else {
                opdBrightSetUnappliedRestore(st, false);
                st->needsInitialLiveSync = true;
            }
            return false;
        }

        if (shouldRestoreSaved) {
            opdBrightArmGuard(st, st->saved[m], nowMs, OPD_BRIGHT_RAMP_GUARD_MS);
            const bool forceSync = newBoot || pendingFromPrevRun;
            if (forceSync || !opdBrightValid(liveBrightness) ||
                fabsf(liveBrightness - st->saved[m]) > OPD_BRIGHT_EPS) {
                opdBrightSetUnappliedRestore(st, true);
                opdBrightLatchFpsResyncIfInWindow(st, nowMs);
                *outApplyBrightness = st->saved[m];
                if (forceSync && outForceHardwareWrite) *outForceHardwareWrite = true;
                return true;
            }
            opdBrightSetUnappliedRestore(st, false);
            return false;
        }
        opdBrightSetUnappliedRestore(st, false);
        if (opdBrightValid(liveBrightness)) {
            opdBrightSetSaved(st, m, liveBrightness);
        } else {
            st->needsInitialLiveSync = true;
        }
        return false;
    }

    const bool powerOrReduceChanged = (ac != st->activeAC) || (reduce != st->activeReduce);
    const bool modeChanged = (m != st->activeMode);

    // 2. Settle or discard any uncommitted slider candidate before transitioning:
    if (st->pendingValid) {
        opdBrightCommitPendingIfDue(st, nowMs);
        if (st->pendingValid && (modeChanged || powerOrReduceChanged)) {
            st->pendingValid = false;
        }
    }

    // 3. Energy Mode changed:
    if (modeChanged) {
        const bool hadPendingHardwareSync =
            st->deferredApplyPending || (st->unappliedRestore && !st->fpsResyncPending);
        const int oldMode = st->activeMode;
        if (displayActive && !opdBrightValid(st->saved[oldMode]) && opdBrightValid(liveBrightness)) {
            opdBrightSetSaved(st, oldMode, liveBrightness);
        }
        const float oldBase = opdBrightValid(st->saved[oldMode])
                                  ? st->saved[oldMode]
                                  : ((displayActive && opdBrightValid(liveBrightness)) ? liveBrightness : 0.65f);
        if (!opdBrightValid(st->saved[m])) {
            opdBrightSetSaved(st, m, opdBrightDefaultForUnsetMode(oldMode, oldBase, m));
        }
        const float target = st->saved[m];
        st->activeMode = m;
        st->lastPersistedMode = m;
        st->activeAC = ac;
        st->lastPersistedAC = ac;
        st->activeReduce = reduce;
        st->lastPersistedReduce = reduce;
        st->needsInitialLiveSync = false;
        opdBrightResetRetryBudget(st);
        opdBrightSetUnappliedRestore(st, true);
        st->dirtyPrefs = true;

        if (!displayActive) {
            if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
                st->fpsResyncPending = false;
                st->fpsResyncAfterMs = 0ULL;
            }
            st->deferredApplyPending = true;
            if (powerOrReduceChanged || hadPendingHardwareSync) st->deferredArmRampGuard = true;
            return false;
        }

        st->deferredApplyPending = false;
        st->deferredArmRampGuard = false;
        bool forceNow = hadPendingHardwareSync;
        if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
            st->fpsResyncPending = false;
            st->fpsResyncAfterMs = 0ULL;
            forceNow = true;
        }
        opdBrightLatchFpsResyncIfInWindow(st, nowMs);
        const uint64_t guardMs = (powerOrReduceChanged || hadPendingHardwareSync || st->fpsResyncPending)
                                     ? OPD_BRIGHT_RAMP_GUARD_MS
                                     : OPD_BRIGHT_ECHO_GUARD_MS;
        st->transitionGuardUntilMs = 0ULL;
        opdBrightArmGuard(st, target, nowMs, guardMs);
        *outApplyBrightness = target;
        if (forceNow && outForceHardwareWrite) *outForceHardwareWrite = true;
        return true;
    }

    // 4. Energy Mode is UNCHANGED, but power/ReduceBrightness changed:
    if (powerOrReduceChanged) {
        const bool hadPendingHardwareSync =
            st->deferredApplyPending || (st->unappliedRestore && !st->fpsResyncPending);
        st->activeAC = ac;
        st->lastPersistedAC = ac;
        st->activeReduce = reduce;
        st->lastPersistedReduce = reduce;
        opdBrightResetRetryBudget(st);
        st->dirtyPrefs = true;
        if (displayActive && !opdBrightValid(st->saved[m]) && opdBrightValid(liveBrightness)) {
            opdBrightSetSaved(st, m, liveBrightness);
            st->needsInitialLiveSync = false;
        }
        if (!displayActive) {
            if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
                st->fpsResyncPending = false;
                st->fpsResyncAfterMs = 0ULL;
            }
            if (opdBrightValid(st->saved[m])) {
                st->deferredApplyPending = true;
                st->deferredArmRampGuard = true;
                opdBrightSetUnappliedRestore(st, true);
            }
            return false;
        }
        st->deferredApplyPending = false;
        st->deferredArmRampGuard = false;
        if (opdBrightValid(st->saved[m])) {
            const float target = st->saved[m];
            bool forceNow = hadPendingHardwareSync;
            if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
                st->fpsResyncPending = false;
                st->fpsResyncAfterMs = 0ULL;
                forceNow = true;
            }
            st->transitionGuardUntilMs = 0ULL;
            opdBrightArmGuard(st, target, nowMs, OPD_BRIGHT_RAMP_GUARD_MS);
            if (forceNow || !opdBrightValid(liveBrightness) || fabsf(liveBrightness - target) > OPD_BRIGHT_EPS) {
                opdBrightSetUnappliedRestore(st, true);
                opdBrightLatchFpsResyncIfInWindow(st, nowMs);
                *outApplyBrightness = target;
                if (forceNow && outForceHardwareWrite) *outForceHardwareWrite = true;
                return true;
            }
            if (!st->fpsResyncPending) {
                opdBrightSetUnappliedRestore(st, false);
            }
        }
        return false;
    }

    if (!displayActive) {
        return false;
    }

    // 5. Display / OPD2515 hardware panel / 45s backlight service became active with deferred apply pending:
    if (st->deferredApplyPending) {
        if (st->applyFailures > 0u && nowMs < st->retryNotBeforeMs) {
            return false;
        }
        const bool fullGuard = st->deferredArmRampGuard;
        st->deferredApplyPending = false;
        st->deferredArmRampGuard = false;
        if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
            st->fpsResyncPending = false;
            st->fpsResyncAfterMs = 0ULL;
        }
        st->needsInitialLiveSync = false;
        if (opdBrightValid(st->saved[m])) {
            const float target = st->saved[m];
            opdBrightSetUnappliedRestore(st, true);
            opdBrightLatchFpsResyncIfInWindow(st, nowMs);
            st->transitionGuardUntilMs = 0ULL;
            opdBrightArmGuard(st, target, nowMs,
                              (fullGuard || st->fpsResyncPending) ? OPD_BRIGHT_RAMP_GUARD_MS : OPD_BRIGHT_ECHO_GUARD_MS);
            *outApplyBrightness = target;
            if (outForceHardwareWrite) *outForceHardwareWrite = true;
            return true;
        } else if (opdBrightValid(liveBrightness)) {
            st->fpsResyncPending = false;
            st->fpsResyncAfterMs = 0ULL;
            opdBrightSetSaved(st, m, liveBrightness);
            opdBrightSetUnappliedRestore(st, false);
        }
        return false;
    }

    // 6. Adopt live brightness once display/backlight becomes active after first-time cold start:
    if ((st->needsInitialLiveSync || !opdBrightValid(st->saved[m])) && opdBrightValid(liveBrightness)) {
        opdBrightSetSaved(st, m, liveBrightness);
        st->needsInitialLiveSync = false;
    }

    // 7. Post-800ms FPS-switch hardware resync once Opd2515Backlight's `kFpsSwitchGuardNs` lifts:
    if (st->fpsResyncPending && nowMs >= st->fpsResyncAfterMs) {
        st->fpsResyncPending = false;
        st->fpsResyncAfterMs = 0ULL;
        if (opdBrightValid(st->saved[m])) {
            const float target = st->saved[m];
            opdBrightSetUnappliedRestore(st, true);
            opdBrightArmGuard(st, target, nowMs, OPD_BRIGHT_NUDGE_ECHO_GUARD_MS);
            *outApplyBrightness = target;
            if (outForceHardwareWrite) *outForceHardwareWrite = true;
            return true;
        }
        opdBrightSetUnappliedRestore(st, false);
    }

    // 8. Scheduled guard verification / expiry check:
    if (st->guardActive) {
        if (nowMs >= st->guardUntilMs) {
            opdBrightClearAllGuards(st);
        } else if (opdBrightValid(liveBrightness) && fabsf(liveBrightness - st->guardTarget) > OPD_BRIGHT_EPS) {
            *outApplyBrightness = st->guardTarget;
            return true;
        }
    }
    return false;
}

static inline bool opdBrightOnEnvironmentEx(
    OpdBrightState *st,
    int rawMode,
    int rawAC,
    int rawReduce,
    bool displayActive,
    float liveBrightness,
    uint64_t nowMs,
    float *outApplyBrightness
) {
    return opdBrightOnEnvironmentExWithForce(st, rawMode, rawAC, rawReduce, displayActive,
                                             liveBrightness, nowMs, outApplyBrightness, NULL);
}

static inline bool opdBrightOnEnvironment(
    OpdBrightState *st,
    int rawMode,
    int rawAC,
    int rawReduce,
    float liveBrightness,
    uint64_t nowMs,
    float *outApplyBrightness
) {
    return opdBrightOnEnvironmentExWithForce(st, rawMode, rawAC, rawReduce, true,
                                             liveBrightness, nowMs, outApplyBrightness, NULL);
}

static inline bool opdBrightOnBrightnessChangedEx(
    OpdBrightState *st,
    int liveMode,
    int liveAC,
    int liveReduce,
    float newBrightness,
    uint64_t nowMs,
    float *outApplyBrightness,
    bool *outForceHardwareWrite,
    bool *outScheduleCommitTimer
) {
    if (outForceHardwareWrite) *outForceHardwareWrite = false;
    if (outScheduleCommitTimer) *outScheduleCommitTimer = false;
    if (!st || !outApplyBrightness) return false;

    const int m = opdBrightClampMode(liveMode);
    const int ac = liveAC ? 1 : 0;
    const int reduce = liveReduce ? 1 : 0;

    if (st->pendingValid) {
        opdBrightCommitPendingIfDue(st, nowMs);
    }

    if (st->activeMode < 0 || st->deferredApplyPending ||
        m != st->activeMode || ac != st->activeAC || reduce != st->activeReduce) {
        return opdBrightOnEnvironmentExWithForce(st, m, ac, reduce, true, newBrightness, nowMs,
                                                 outApplyBrightness, outForceHardwareWrite);
    }

    if (!opdBrightValid(newBrightness)) return false;

    st->needsInitialLiveSync = false;

    if (st->guardActive) {
        if (nowMs < st->guardUntilMs) {
            if (fabsf(newBrightness - st->guardTarget) <= OPD_BRIGHT_EPS) {
                return false;
            }
            *outApplyBrightness = st->guardTarget;
            return true;
        }
        opdBrightClearAllGuards(st);
    }

    st->pendingValid = true;
    st->pendingMode = st->activeMode;
    st->pendingValue = newBrightness;
    st->pendingLastMs = nowMs;
    if (outScheduleCommitTimer) *outScheduleCommitTimer = true;
    return false;
}

static inline bool opdBrightOnBrightnessChanged(
    OpdBrightState *st,
    int liveMode,
    int liveAC,
    int liveReduce,
    float newBrightness,
    uint64_t nowMs,
    float *outApplyBrightness,
    bool *outScheduleCommitTimer
) {
    return opdBrightOnBrightnessChangedEx(st, liveMode, liveAC, liveReduce, newBrightness, nowMs,
                                          outApplyBrightness, NULL, outScheduleCommitTimer);
}

#ifdef __cplusplus
}
#endif
