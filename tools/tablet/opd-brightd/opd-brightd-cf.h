// SPDX-License-Identifier: BSD-2-Clause-Patent
// Testable CoreFoundation bridge for DisplayServices CFNotificationCallback
// (`DisplayServicesRegisterForBrightnessChangeNotifications` 5-arg ABI).
#pragma once

#include "opd-brightd-core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#ifdef __cplusplus
extern "C" {
#endif

_Static_assert((uint32_t)OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG == (uint32_t)kCGDisplayBeginConfigurationFlag,
               "CGDisplayBeginConfigurationFlag ABI match");
_Static_assert((uint32_t)OPD_BRIGHT_CG_PANEL_RECONFIG_MASK ==
               (uint32_t)(kCGDisplaySetModeFlag | kCGDisplayAddFlag | kCGDisplayRemoveFlag |
                          kCGDisplayEnabledFlag | kCGDisplayDisabledFlag |
                          kCGDisplayMirrorFlag | kCGDisplayUnMirrorFlag),
               "CGDisplayChangeSummaryFlags panel reconfig mask ABI match");

static inline void *opdBrightEncodeDisplayObserver(CGDirectDisplayID displayID) {
    return (void *)(uintptr_t)displayID;
}

// Synchronously extracts `"value"` from `DisplayServicesBrightness` `userInfo` BEFORE
// `DisplayServices` releases the temporary NSDictionary upon callback return.
// Returns false if `observer` does not match `expectedDisplayID` (or `kCGNullDirectDisplay`).
// Sets `*outHasValue = true` and `*outBrightness` iff `userInfo[@"value"]` is a valid [0.0, 1.0] CFNumber;
// otherwise sets `*outHasValue = false` so the caller can fall back to `DisplayServicesGetBrightness`.
static inline bool opdBrightExtractNotificationValue(
    const void *observer,
    CGDirectDisplayID expectedDisplayID,
    CFDictionaryRef userInfo,
    bool *outHasValue,
    float *outBrightness
) {
    if (outHasValue) *outHasValue = false;
    if (outBrightness) *outBrightness = OPD_BRIGHT_UNSET;
    if (!opdBrightObserverMatchesDisplay((uintptr_t)observer, (uint32_t)expectedDisplayID)) {
        return false;
    }
    if (!userInfo || CFGetTypeID(userInfo) != CFDictionaryGetTypeID()) {
        return true;
    }
    CFTypeRef raw = CFDictionaryGetValue(userInfo, CFSTR("value"));
    if (!raw || CFGetTypeID(raw) != CFNumberGetTypeID()) {
        return true;
    }
    float val = OPD_BRIGHT_UNSET;
    if (CFNumberGetValue((CFNumberRef)raw, kCFNumberFloatType, &val) && opdBrightValid(val)) {
        if (outHasValue) *outHasValue = true;
        if (outBrightness) *outBrightness = val;
    }
    return true;
}

static inline bool opdBrightRunCfBridgeSelfTest(void) {
    const CGDirectDisplayID kTarget = (CGDirectDisplayID)1u;
    void *const kObs = opdBrightEncodeDisplayObserver(kTarget);
    bool hasVal = false;
    float val = OPD_BRIGHT_UNSET;

    // 1. Valid `@{ @"value": @(0.72f) }` with matching observer:
    const float expected = 0.72f;
    CFNumberRef numValid = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &expected);
    if (!numValid) return false;
    const void *kKey = CFSTR("value");
    const void *vValid = numValid;
    CFDictionaryRef dictValid = CFDictionaryCreate(
        kCFAllocatorDefault, &kKey, &vValid, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(numValid);
    if (!dictValid) return false;
    const bool okValid = opdBrightExtractNotificationValue(kObs, kTarget, dictValid, &hasVal, &val) &&
                         hasVal && fabsf(val - expected) <= 1e-5f;
    // 2. Wrong observer (e.g. arbitrary state pointer or another display ID) must be rejected:
    int dummyState = 0;
    const bool okWrongObs = !opdBrightExtractNotificationValue(&dummyState, kTarget, dictValid, &hasVal, &val);
    const bool okOtherDisp = !opdBrightExtractNotificationValue(opdBrightEncodeDisplayObserver(2u), kTarget, dictValid, &hasVal, &val);
    const bool okNullDisp = !opdBrightExtractNotificationValue(kObs, kCGNullDirectDisplay, dictValid, &hasVal, &val);
    CFRelease(dictValid);
    if (!okValid || !okWrongObs || !okOtherDisp || !okNullDisp) return false;

    // 3. NULL userInfo and empty dictionary match observer but signal fallback (`hasVal == false`):
    if (!opdBrightExtractNotificationValue(kObs, kTarget, NULL, &hasVal, &val) || hasVal) return false;
    CFDictionaryRef dictEmpty = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dictEmpty) return false;
    const bool okEmpty = opdBrightExtractNotificationValue(kObs, kTarget, dictEmpty, &hasVal, &val) && !hasVal;
    CFRelease(dictEmpty);
    if (!okEmpty) return false;

    // 4. Out-of-range float (`1.5f`) and wrong value type (`CFString`) signal fallback (`hasVal == false`):
    const float outOfRange = 1.5f;
    CFNumberRef numBad = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &outOfRange);
    if (!numBad) return false;
    const void *vBad = numBad;
    CFDictionaryRef dictBad = CFDictionaryCreate(
        kCFAllocatorDefault, &kKey, &vBad, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(numBad);
    if (!dictBad) return false;
    const bool okOutRange = opdBrightExtractNotificationValue(kObs, kTarget, dictBad, &hasVal, &val) && !hasVal;
    CFRelease(dictBad);
    if (!okOutRange) return false;

    const void *vStr = CFSTR("0.72");
    CFDictionaryRef dictStr = CFDictionaryCreate(
        kCFAllocatorDefault, &kKey, &vStr, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dictStr) return false;
    const bool okWrongType = opdBrightExtractNotificationValue(kObs, kTarget, dictStr, &hasVal, &val) && !hasVal;
    CFRelease(dictStr);
    return okWrongType;
}

#ifdef __cplusplus
}
#endif
