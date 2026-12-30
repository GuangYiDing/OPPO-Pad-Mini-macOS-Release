// SPDX-License-Identifier: BSD-2-Clause-Patent
// HiDPI Display Scale Switcher for OPD2515 (8.8" 1680x2520).
// Build: clang -arch arm64 -O2 -fobjc-arc -framework Cocoa -framework CoreGraphics opd-display-scale.m -o opd-display-scale
// Usage: opd-display-scale [status | list | 2.0 | 2.5 | 2.625 | <w_pt> <h_pt>] [--persist]

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ColorSync/ColorSync.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static NSString *opdDisplayUUID(CGDirectDisplayID display) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
    if (!uuid) return nil;
    NSString *result = CFBridgingRelease(CFUUIDCreateString(kCFAllocatorDefault, uuid));
    CFRelease(uuid);
    return result;
}

#if !defined(OPD_DISPLAY_SCALE_EMBEDDED) || defined(OPD_DISPLAY_SCALE_DAEMON)
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char kUnlockDaemonSockPath[] = "/var/run/org.unixnu.opdunlock.sock";

static NSDictionary *opdScaleRequest(uint32_t scaleMilli, uint32_t shortPt, uint32_t longPt,
                                     NSString *uuid) {
    return @{@"cmd": @"sync_display_state", @"persistScale": @YES,
             @"scaleMilli": @(scaleMilli), @"logicalShortPt": @(shortPt),
             @"logicalLongPt": @(longPt), @"builtinDisplayUuid": uuid};
}

// One request and one bounded, newline-terminated JSON reply per connection.
static NSData *opdExchangeDisplayLine(int fd, NSData *line) {
    const char *bytes = (const char *)line.bytes;
    for (size_t off = 0; off < line.length; ) {
        ssize_t n = write(fd, bytes + off, line.length - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nil;
        off += (size_t)n;
    }
    NSMutableData *reply = [NSMutableData data];
    while (reply.length < 8192) {
        char buf[1024];
        ssize_t n = read(fd, buf, MIN(sizeof(buf), 8192 - reply.length));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nil;
        const char *end = (const char *)memchr(buf, '\n', (size_t)n);
        [reply appendBytes:buf length:end ? (size_t)(end - buf) : (size_t)n];
        if (end) return reply;
    }
    return nil;
}

static BOOL opdDisplayInteger(NSNumber *number) {
    return [number isKindOfClass:NSNumber.class] &&
           CFGetTypeID((__bridge CFTypeRef)number) == CFNumberGetTypeID() &&
           !CFNumberIsFloatType((__bridge CFNumberRef)number);
}

// Return the daemon's JSON save result separately from the WindowServer outcome.
BOOL OPDDisplaySaveAcknowledged(NSDictionary *response, NSString **wsSync) {
    if (wsSync) *wsSync = nil;
    id ok = response[@"ok"];
    NSString *status = response[@"wsSync"];
    if (!response[@"jsonSaved"] && !status) {
        // v0.5.4 returned the saved snapshot without reporting WindowServer's result.
        NSNumber *rotation = response[@"rotationDeg"], *scale = response[@"scaleMilli"];
        if (ok != (__bridge id)kCFBooleanTrue || response[@"present"] != (__bridge id)kCFBooleanTrue ||
            !opdDisplayInteger(rotation) || rotation.unsignedLongLongValue > 270 || rotation.intValue % 90 ||
            !opdDisplayInteger(scale) || scale.longLongValue < 1000 || scale.unsignedLongLongValue > 4000) return NO;
        status = @"unconfirmed";
    } else {
        if (response[@"jsonSaved"] != (__bridge id)kCFBooleanTrue ||
            ![status isKindOfClass:NSString.class]) return NO;
        // The daemon commits its JSON before attempting the WindowServer transaction.
        if ([status isEqualToString:@"failed"]) {
            if (ok != (__bridge id)kCFBooleanFalse) return NO;
        } else if (ok != (__bridge id)kCFBooleanTrue ||
                   (![status isEqualToString:@"ok"] && ![status isEqualToString:@"skipped_stable_compat"])) {
            return NO;
        }
    }
    if (wsSync) *wsSync = status;
    return YES;
}

// Reads return the original JSON for the shared C++ display-state parser.
static NSData *opdDisplayDaemonRpc(NSDictionary *request, NSString **failure, NSString **wsSync) {
    if (failure) *failure = @"communication failed or incomplete reply";
    if (wsSync) *wsSync = nil;
    NSMutableData *line = [[NSJSONSerialization dataWithJSONObject:request options:0 error:nil] mutableCopy];
    if (!line) return nil;
    [line appendBytes:"\n" length:1];
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    int one = 1;
    struct timeval timeout = {1, 0};
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kUnlockDaemonSockPath, sizeof(addr.sun_path));
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
        close(fd);
        return nil;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        close(fd);
        if (failure) {
            if (err == ENOENT) *failure = @"daemon socket not found";
            else if (err == ECONNREFUSED) *failure = @"daemon not running";
            else *failure = [NSString stringWithUTF8String:strerror(err)];
        }
        return nil;
    }
    NSData *reply = opdExchangeDisplayLine(fd, line);
    close(fd);
    if (!reply) return nil;
    id json = [NSJSONSerialization JSONObjectWithData:reply options:0 error:nil];
    NSDictionary *response = [json isKindOfClass:NSDictionary.class] ? json : nil;
    if ([request[@"cmd"] isEqual:@"get_display_state"]) {
        if (response[@"ok"] == (__bridge id)kCFBooleanTrue) return reply;
    } else if (OPDDisplaySaveAcknowledged(response, wsSync)) {
        return reply;
    }
    if (failure) {
        NSString *message = response[@"error"];
        *failure = [message isKindOfClass:NSString.class] && message.length ? message : @"invalid or negative reply";
    }
    return nil;
}
#endif

// OPDHidBridge and opd-display-rotate embed these static helpers without the CLI entry point.
static BOOL isOPD2515Display(CGDirectDisplayID d) {
    return d != kCGNullDirectDisplay && CGDisplayIsBuiltin(d) != 0 &&
           CGDisplayVendorNumber(d) == 0x0610 && CGDisplayModelNumber(d) == 0x2515;
}

static CGDirectDisplayID resolveBuiltinDisplayID(void) {
    CGDirectDisplayID ids[16] = {0};
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; i++) {
            if (isOPD2515Display(ids[i])) return ids[i];
        }
    }
    return kCGNullDirectDisplay;
}

typedef enum {
    OPDBackingInvalid,
    OPDBackingLegacy,
    OPDBackingNative
} OPDBacking;

static OPDBacking opdModeBacking(CGDisplayModeRef mode) {
    size_t w = CGDisplayModeGetWidth(mode), h = CGDisplayModeGetHeight(mode);
    size_t pw = CGDisplayModeGetPixelWidth(mode), ph = CGDisplayModeGetPixelHeight(mode);
    BOOL landscape = w > h;
    size_t shortSide = landscape ? h : w, longSide = landscape ? w : h;
    BOOL preset = (shortSide == 840 && longSide == 1260) ||
                  (shortSide == 672 && longSide == 1008) ||
                  (shortSide == 640 && longSide == 960);
    if (preset && pw == (landscape ? 2520 : 1680) && ph == (landscape ? 1680 : 2520)) {
        return OPDBackingNative;
    }
    if (w && h && w <= SIZE_MAX / 2 && h <= SIZE_MAX / 2 && pw == w * 2 && ph == h * 2) {
        return OPDBackingLegacy;
    }
    return OPDBackingInvalid;
}

static double opdEffectiveScale(size_t width, size_t height) {
    size_t shortSide = MIN(width, height);
    return shortSide ? 1680.0 / (double)shortSide : 0.0;
}

static CFArrayRef opdCopyDisplayModes(CGDirectDisplayID d) {
    NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
    return CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
}

static BOOL opdValidRefreshRate(double hz) {
    return isfinite(hz) && hz > 0.0;
}

// Match OPDDisplayScaleCore: select a backing first, then use the global minimum
// Hz error in that tier so a chain of near ties cannot drift past 0.01 Hz.
static CGDisplayModeRef opdBestMode(CFArrayRef modes, size_t tw, size_t th, double preferredHz) {
    OPDBacking backing = OPDBackingInvalid;
    if (!opdValidRefreshRate(preferredHz)) preferredHz = 0.0;
    CGDisplayModeRef best = NULL;
    double minError = INFINITY;
    CFIndex count = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < count; i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (CGDisplayModeGetWidth(mode) != tw || CGDisplayModeGetHeight(mode) != th) continue;
        OPDBacking tier = opdModeBacking(mode);
        if (tier == OPDBackingInvalid || tier < backing) continue;
        if (tier > backing) {
            backing = tier;
            best = mode;  // First in this tier if all refresh rates are unknown.
            minError = INFINITY;
        }
        double hz = CGDisplayModeGetRefreshRate(mode);
        if (preferredHz > 0.0 && opdValidRefreshRate(hz)) minError = fmin(minError, fabs(hz - preferredHz));
    }
    if (backing == OPDBackingInvalid) return NULL;

    double bestHz = 0.0;
    const double band = minError + 0.01;
    const double lo = preferredHz - band, hi = preferredHz + band;
    for (CFIndex i = 0; i < count; i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (CGDisplayModeGetWidth(mode) != tw || CGDisplayModeGetHeight(mode) != th ||
            opdModeBacking(mode) != backing) continue;
        double hz = CGDisplayModeGetRefreshRate(mode);
        if (opdValidRefreshRate(hz) && hz >= lo && hz <= hi && hz > bestHz) {
            best = mode;
            bestHz = hz;
        }
    }
    return best;
}

static BOOL opdModeMatches(CGDisplayModeRef current, CGDisplayModeRef target) {
    if (!current || CGDisplayModeGetWidth(current) != CGDisplayModeGetWidth(target) ||
        CGDisplayModeGetHeight(current) != CGDisplayModeGetHeight(target) ||
        CGDisplayModeGetPixelWidth(current) != CGDisplayModeGetPixelWidth(target) ||
        CGDisplayModeGetPixelHeight(current) != CGDisplayModeGetPixelHeight(target)) return NO;
    double hz = CGDisplayModeGetRefreshRate(current);
    double targetHz = CGDisplayModeGetRefreshRate(target);
    return !opdValidRefreshRate(targetHz) ||
           (opdValidRefreshRate(hz) && hz >= targetHz - 0.5 && hz <= targetHz + 0.5);
}

typedef BOOL (^OPDModeGuard)(void);

static CGError opdConfigureMode(CGDirectDisplayID d, CGDisplayModeRef best, CGConfigureOption option,
                                OPDModeGuard canCommit) {
    CGDisplayConfigRef cfg = NULL;
    CGError err = CGBeginDisplayConfiguration(&cfg);
    if (err != kCGErrorSuccess) return err;
    if (!cfg) return kCGErrorFailure;
    if (!isOPD2515Display(d)) {
        CGCancelDisplayConfiguration(cfg);
        return kCGErrorIllegalArgument;
    }
    err = CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
    if (err != kCGErrorSuccess) {
        CGCancelDisplayConfiguration(cfg);
        return err;
    }
    if (canCommit && !canCommit()) return CGCancelDisplayConfiguration(cfg);
    err = CGCompleteDisplayConfiguration(cfg, option);
    if (err != kCGErrorSuccess) return err;
    CGDisplayModeRef actual = CGDisplayCopyDisplayMode(d);
    BOOL matched = opdModeMatches(actual, best);
    if (actual) CGDisplayModeRelease(actual);
    return matched ? kCGErrorSuccess : kCGErrorFailure;
}

static CGError opdApplyScale(CGDirectDisplayID d, CGDisplayModeRef current, size_t tw, size_t th,
                             double preferredHz, CGConfigureOption option, BOOL forcePersist,
                             OPDModeGuard canCommit) {
    if (!isOPD2515Display(d)) return kCGErrorIllegalArgument;
    CFArrayRef modes = opdCopyDisplayModes(d);
    if (!modes) return kCGErrorFailure;
    CGDisplayModeRef best = opdBestMode(modes, tw, th, preferredHz);
    CGError err = kCGErrorSuccess;
    if (!best) {
        err = kCGErrorRangeCheck;
    } else if (forcePersist || !opdModeMatches(current, best)) {
        err = opdConfigureMode(d, best, option, canCommit);
    }
    CFRelease(modes);
    return err;
}

#ifdef OPD_DISPLAY_SCALE_EMBEDDED

// Prefer the current user's display set. Some systems publish only DisplayAnyUserSets.
static NSDictionary *opdSavedDesktopDisplaySets(void) {
    CFStringRef domain = CFSTR("com.apple.windowserver.displays");
    if (!CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost)) return nil;
    id sets = CFBridgingRelease(CFPreferencesCopyValue(CFSTR("DisplaySets"), domain,
                                                       kCFPreferencesCurrentUser, kCFPreferencesCurrentHost));
    if (!sets && CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost)) {
        sets = CFBridgingRelease(CFPreferencesCopyValue(CFSTR("DisplayAnyUserSets"), domain,
                                                       kCFPreferencesAnyUser, kCFPreferencesAnyHost));
    }
    return [sets isKindOfClass:NSDictionary.class] ? sets : nil;
}

typedef struct {
    double shortPt, longPt, backing;
} OPDPanelPreference;

// Only the MRU configuration describes the user's permanent desktop.
static OPDPanelPreference opdPanelPreference(NSDictionary *sets, NSString *uuid) {
    const OPDPanelPreference missing = {0, 0, 0};
    if (![sets isKindOfClass:NSDictionary.class] || !uuid.length) return missing;
    NSArray *configs = sets[@"Configs"];
    if (![configs isKindOfClass:NSArray.class]) return missing;
    NSDictionary *latest = configs.firstObject;
    if (![latest isKindOfClass:NSDictionary.class]) return missing;
    NSArray *displays = latest[@"DisplayConfig"];
    if (![displays isKindOfClass:NSArray.class]) return missing;
    for (NSDictionary *entry in displays) {
        if (![entry isKindOfClass:NSDictionary.class]) continue;
        NSString *identifier = entry[@"UUID"];
        if (![identifier isKindOfClass:NSString.class] ||
            [identifier caseInsensitiveCompare:uuid] != NSOrderedSame) continue;
        NSDictionary *info = entry[@"CurrentInfo"];
        if (![info isKindOfClass:NSDictionary.class]) return missing;
        for (NSString *key in @[@"Wide", @"High", @"Scale"]) {
            NSNumber *value = info[key];
            if (![value isKindOfClass:NSNumber.class] ||
                CFGetTypeID((__bridge CFTypeRef)value) != CFNumberGetTypeID() ||
                !isfinite(value.doubleValue) || value.doubleValue <= 0) return missing;
        }
        double w = [info[@"Wide"] doubleValue], h = [info[@"High"] doubleValue];
        OPDPanelPreference saved = {MIN(w, h), MAX(w, h), [info[@"Scale"] doubleValue]};
        return saved;
    }
    return missing;
}

// Capture the preference before sampling the live mode. An older, unrelated
// preference must not displace a temporary size, and rotation can swap axes.
static OPDModeGuard opdRotationPreferenceGuard(NSString *uuid, NSDictionary *(^readSets)(void)) {
    OPDPanelPreference before = opdPanelPreference(readSets(), uuid);
    return ^BOOL{
        OPDPanelPreference now = opdPanelPreference(readSets(), uuid);
        return now.shortPt == before.shortPt && now.longPt == before.longPt && now.backing == before.backing;
    };
}

static BOOL opdLiveModeUnchanged(CGDirectDisplayID d, CGDisplayModeRef expected) {
    if (!isOPD2515Display(d)) return NO;
    CGDisplayModeRef live = CGDisplayCopyDisplayMode(d);
    if (!live) return NO;
    BOOL unchanged = opdModeMatches(live, expected) &&
                     CGDisplayModeGetIODisplayModeID(live) == CGDisplayModeGetIODisplayModeID(expected);
    CGDisplayModeRelease(live);
    return unchanged;
}

typedef struct {
    size_t width;
    size_t height;
    double hz;
    BOOL hiDPI;
} OPDModeSnapshot;

static OPDModeSnapshot opdSnapshotDisplayMode(CGDirectDisplayID d) {
    OPDModeSnapshot saved = {0, 0, 0.0, NO};
    if (!isOPD2515Display(d)) return saved;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return saved;
    saved.width = CGDisplayModeGetWidth(cur);
    saved.height = CGDisplayModeGetHeight(cur);
    double hz = CGDisplayModeGetRefreshRate(cur);
    if (opdValidRefreshRate(hz)) saved.hz = hz;
    saved.hiDPI = opdModeBacking(cur) != OPDBackingInvalid;
    CGDisplayModeRelease(cur);
    return saved;
}

// A custom mode need not have an exact 2:3 aspect ratio. Preserve both axes.
static CGError opdRestoreRotatedMode(CGDirectDisplayID d, OPDModeSnapshot saved, int fromDeg, int toDeg,
                                     OPDModeGuard preferenceUnchanged) {
    if (!isOPD2515Display(d) || !saved.width || !saved.height) return kCGErrorIllegalArgument;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return kCGErrorFailure;
    BOOL swap = (toDeg - fromDeg) % 180 != 0;
    size_t tw = swap ? saved.height : saved.width;
    size_t th = swap ? saved.width : saved.height;
    double hz = opdValidRefreshRate(saved.hz) ? saved.hz : CGDisplayModeGetRefreshRate(cur);
    // A save during rotation can already be visible in cur. A later save
    // can change the live mode while the restore transaction is staged.
    CGError err = opdApplyScale(d, cur, tw, th, hz, kCGConfigureForSession, NO, ^BOOL{
        return preferenceUnchanged() && llround(CGDisplayRotation(d)) == toDeg && opdLiveModeUnchanged(d, cur);
    });
    CGDisplayModeRelease(cur);
    return err;
}

#ifndef OPD_DISPLAY_SCALE_DAEMON
static CGError opdRestoreHiDPIScaleMilli(CGDirectDisplayID d, uint32_t scaleMilli, double targetHz,
                                         size_t shortTarget, size_t longTarget, CGConfigureOption option) {
    if (!isOPD2515Display(d)) return kCGErrorIllegalArgument;
    if (shortTarget < 320 || shortTarget > longTarget || longTarget > 4096) {
        if (!scaleMilli) return kCGErrorIllegalArgument;
        shortTarget = ((uint64_t)1680 * 1000 + scaleMilli / 2) / scaleMilli;
        longTarget = ((uint64_t)2520 * 1000 + scaleMilli / 2) / scaleMilli;
    }
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return kCGErrorFailure;
    BOOL landscape = llround(CGDisplayRotation(d)) % 180 != 0;
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    double preferredHz = opdValidRefreshRate(targetHz) ? targetHz : CGDisplayModeGetRefreshRate(cur);
    CGError err = opdApplyScale(d, cur, tw, th, preferredHz, option, NO, nil);
    CGDisplayModeRelease(cur);
    return err;
}

// opd-display-rotate accepts a decimal --scale argument.
static CGError opdRestoreHiDPIScale(CGDirectDisplayID d, double targetEff, double targetHz,
                                    size_t shortTarget, size_t longTarget, CGConfigureOption option) {
    if (!isfinite(targetEff) || targetEff <= 0.5 || targetEff > UINT32_MAX / 1000.0) {
        return kCGErrorIllegalArgument;
    }
    return opdRestoreHiDPIScaleMilli(d, (uint32_t)llround(targetEff * 1000.0), targetHz,
                                      shortTarget, longTarget, option);
}
#endif

#else

static void printMode(const char *tag, CGDisplayModeRef mode) {
    size_t w = CGDisplayModeGetWidth(mode), h = CGDisplayModeGetHeight(mode);
    size_t pw = CGDisplayModeGetPixelWidth(mode), ph = CGDisplayModeGetPixelHeight(mode);
    double backing = w ? (double)pw / (double)w : 0.0;
    double eff = opdEffectiveScale(w, h);
    printf("%s %zux%zu pt (%zux%zu px @ %.1f Hz, backing=%.3fx, eff=%.3fx)\n",
           tag, w, h, pw, ph, CGDisplayModeGetRefreshRate(mode), backing, eff);
}

static int listModes(CGDirectDisplayID d) {
    CFArrayRef modes = opdCopyDisplayModes(d);
    if (!modes) return 1;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(mode), h = CGDisplayModeGetHeight(mode);
        if (w * 3 != h * 2 && h * 3 != w * 2) continue;
        OPDBacking backing = opdModeBacking(mode);
        if (backing != OPDBackingInvalid) {
            printMode(backing == OPDBackingNative ? "  HiDPI native" : "  HiDPI legacy", mode);
        }
    }
    CFRelease(modes);
    return 0;
}

static size_t parseDimension(const char *arg) {
    if (*arg < '0' || *arg > '9') return 0;
    char *end = NULL;
    unsigned long long value = strtoull(arg, &end, 10);
    return *end || value > UINT32_MAX ? 0 : (size_t)value;
}

static int reportScaleSave(NSString *wsSync, size_t width, size_t height) {
    if ([wsSync isEqualToString:@"failed"]) {
        fprintf(stderr, "Desktop and opd-unlockd JSON preference saved. WindowServer login-screen sync failed.\n");
        return 5;
    }
    if ([wsSync isEqualToString:@"skipped_stable_compat"]) {
        fprintf(stderr, "Preference saved. Login-screen sync was skipped for Stable compatibility.\n");
    } else if ([wsSync isEqualToString:@"ok"]) {
        printf("WindowServer and opd-unlockd saved %zux%zu pt\n", width, height);
    } else {
        fprintf(stderr, "Legacy opd-unlockd saved the preference. Login-screen sync is unconfirmed.\n");
    }
    return 0;
}

static int persistScale(CGDirectDisplayID d, size_t width, size_t height) {
    if (geteuid() != 0) {
        // A wakeup only. The control center verifies the panel and its saved mode independently.
        CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(),
            CFSTR("org.unixnu.opdtouch.DisplayScaleSaved"), NULL, NULL, true);
        fprintf(stderr, "Saved %zux%zu pt for this user's desktop. Open OPDTouchControl to sync the "
                        "login screen if it is not running. Login-screen sync is unconfirmed.\n", width, height);
        return 0;
    }
    uint32_t scaleMilli = (uint32_t)llround(opdEffectiveScale(width, height) * 1000.0);
    NSString *uuid = opdDisplayUUID(d);
    NSString *failure = @"built-in display UUID unavailable";
    if (uuid.length) {
        NSDictionary *request = opdScaleRequest(scaleMilli, (uint32_t)MIN(width, height),
                                                (uint32_t)MAX(width, height), uuid);
        NSString *wsSync = nil;
        if (opdDisplayDaemonRpc(request, &failure, &wsSync)) {
            return reportScaleSave(wsSync, width, height);
        }
    }
    fprintf(stderr, "WindowServer saved the user's display mode. "
                    "opd-unlockd did not confirm login-screen persistence (%s).\n", failure.UTF8String);
    return 5;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CGDirectDisplayID d = resolveBuiltinDisplayID();
        if (!d) {
            fprintf(stderr, "OPD2515 built-in display unavailable\n");
            return 1;
        }
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        if (!cur) return 1;
        if (argc < 2 || (argc == 2 && (strcmp(argv[1], "status") == 0 || strcmp(argv[1], "list") == 0))) {
            printMode("current:", cur);
            CGDisplayModeRelease(cur);
            return argc >= 2 && strcmp(argv[1], "list") == 0 ? listModes(d) : 0;
        }

        BOOL persist = strcmp(argv[argc - 1], "--persist") == 0;
        int argCount = argc - (persist ? 1 : 0);
        BOOL landscape = CGDisplayModeGetWidth(cur) > CGDisplayModeGetHeight(cur);
        size_t tw = 0, th = 0;
        if (argCount == 2 && (strcmp(argv[1], "2.0") == 0 || strcmp(argv[1], "2") == 0)) {
            tw = landscape ? 1260 : 840; th = landscape ? 840 : 1260;
        } else if (argCount == 2 && (strcmp(argv[1], "2.5") == 0 || strcmp(argv[1], "sweet") == 0)) {
            tw = landscape ? 1008 : 672; th = landscape ? 672 : 1008;
        } else if (argCount == 2 && (strcmp(argv[1], "2.625") == 0 || strcmp(argv[1], "large") == 0)) {
            tw = landscape ? 960 : 640; th = landscape ? 640 : 960;
        } else if (argCount == 3) {
            tw = parseDimension(argv[1]);
            th = parseDimension(argv[2]);
        }
        if (!tw || !th) {
            fprintf(stderr, "Usage: %s [status|list|2.0|2.5|2.625|<w> <h>] [--persist]\n", argv[0]);
            CGDisplayModeRelease(cur);
            return 2;
        }

        CGConfigureOption option = persist ? kCGConfigurePermanently : kCGConfigureForSession;
        CGError err = opdApplyScale(d, cur, tw, th, CGDisplayModeGetRefreshRate(cur), option, persist, nil);
        CGDisplayModeRelease(cur);
        if (err == kCGErrorRangeCheck) {
            fprintf(stderr, "HiDPI mode %zux%zu not found\n", tw, th);
            return 3;
        }
        printf("set %zux%zu -> err=%d\n", tw, th, err);
        CGDisplayModeRef actual = CGDisplayCopyDisplayMode(d);
        if (actual) {
            printMode("current:", actual);
            CGDisplayModeRelease(actual);
        }
        if (err != kCGErrorSuccess) return 4;
        // opdApplyScale forced the permanent transaction and verified both axes.
        return persist ? persistScale(d, tw, th) : 0;
    }
}
#endif
