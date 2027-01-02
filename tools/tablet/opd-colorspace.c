/*
 * opd-colorspace — Enforce named Display P3 ColorSpace on OPD2515 synthetic EDID panel,
 * while preserving user-selected custom ICC profiles (e.g. ColorOS QDCM calibration).
 *
 * Background (E3 RCA verified, out/daily-workload/rca-120hz-graphics-thermal.md RC-1):
 *   The synthetic EDID (BOE/0x2515, DCI-P3 D65 primaries + gamma 2.2) generates an unnamed
 *   ICC profile (CGColorSpaceGetName == NULL), forcing WindowServer's CoreAnimation render-server
 *   to re-parse ICC curves via ColorSync/pow() on every Electron/Chromium IOSurface commit
 *   (54/76 render-server samples). Assigning macOS's built-in Display P3.icc keeps identical
 *   DCI-P3 D65 gamut while exposing kCGColorSpaceDisplayP3, eliminating 100% of pow()/ColorSync
 *   samples (22->0, 5->0).
 *
 *   Custom ICC profiles installed via System Settings -> Displays (such as profiles extracted
 *   with scripts/extract_display_icc.py) also return CGColorSpaceGetName() == NULL. Before
 *   enforcing Display P3, `ensure` inspects ColorSyncDeviceCopyDeviceInfo for the target user
 *   and preserves any valid, readable non-factory custom ICC profile.
 *
 * Usage:
 *   opd-colorspace [--uid <uid>] status   # print the panel's display ID, cs_name & custom profile state
 *   opd-colorspace [--uid <uid>] p3       # assign /System/Library/ColorSync/Profiles/Display P3.icc
 *   opd-colorspace [--uid <uid>] ensure   # keep named or valid custom ICC; else assign Display P3.icc
 *   opd-colorspace [--uid <uid>] reset    # restore default synthetic EDID ICC profile (for E3 A/B)
 */
#include <ApplicationServices/ApplicationServices.h>
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "opd-colorspace-policy.h"
#include "opd-panel.h"

static const char *kDisplayP3Path = OPD_COLORSPACE_DISPLAY_P3_PATH;

static bool drop_to_uid(uid_t target_uid) {
    if (getuid() == target_uid && geteuid() == target_uid) {
        return true;
    }
    errno = 0;
    struct passwd *pw = getpwuid(target_uid);
    if (!pw || !pw->pw_name || !pw->pw_dir) {
        fprintf(stderr, "opd-colorspace: getpwuid(%u) failed (errno=%d)\n",
                (unsigned)target_uid, errno);
        return false;
    }
    const uid_t uid = pw->pw_uid;
    const gid_t gid = pw->pw_gid;
    char user_name[256];
    char home_dir[PATH_MAX];
    const size_t name_len = strlen(pw->pw_name);
    const size_t dir_len = strlen(pw->pw_dir);
    if (name_len == 0 || name_len >= sizeof(user_name) ||
        dir_len == 0 || dir_len >= sizeof(home_dir)) {
        fprintf(stderr, "opd-colorspace: invalid passwd fields for uid %u\n",
                (unsigned)target_uid);
        return false;
    }
    memcpy(user_name, pw->pw_name, name_len + 1);
    memcpy(home_dir, pw->pw_dir, dir_len + 1);

    if (initgroups(user_name, (int)gid) != 0) {
        fprintf(stderr, "opd-colorspace: initgroups(%s, %u) failed: %s\n",
                user_name, (unsigned)gid, strerror(errno));
        return false;
    }
    if (setgid(gid) != 0) {
        fprintf(stderr, "opd-colorspace: setgid(%u) failed: %s\n",
                (unsigned)gid, strerror(errno));
        return false;
    }
    if (setuid(uid) != 0) {
        fprintf(stderr, "opd-colorspace: setuid(%u) failed: %s\n",
                (unsigned)uid, strerror(errno));
        return false;
    }
    if (getgid() != gid || getegid() != gid || getuid() != uid || geteuid() != uid) {
        fprintf(stderr, "opd-colorspace: failed to verify uid/gid transition to %u:%u\n",
                (unsigned)uid, (unsigned)gid);
        return false;
    }
    (void)setenv("HOME", home_dir, 1);
    (void)setenv("USER", user_name, 1);
    (void)setenv("LOGNAME", user_name, 1);
    return true;
}

static bool read_cs_name(CGDirectDisplayID did, char *buf, size_t len) {
    snprintf(buf, len, "(null)");
    CGColorSpaceRef cs = CGDisplayCopyColorSpace(did);
    if (!cs) return false;
    CFStringRef name = CGColorSpaceGetName(cs);
    bool named = false;
    if (name && CFStringGetCString(name, buf, (CFIndex)len, kCFStringEncodingUTF8)) {
        named = opdColorspaceIsNamed(buf);
    }
    if (!named) {
        snprintf(buf, len, "(null)");
    }
    CFRelease(cs);
    return named;
}

static bool extract_profile_path(CFTypeRef obj, char *out, size_t cap) {
    if (!obj || !out || cap == 0) return false;
    out[0] = '\0';
    char raw[PATH_MAX];
    raw[0] = '\0';
    if (CFGetTypeID(obj) == CFURLGetTypeID()) {
        if (!CFURLGetFileSystemRepresentation((CFURLRef)obj, true, (UInt8 *)raw, (CFIndex)sizeof(raw))) {
            return false;
        }
    } else if (CFGetTypeID(obj) == CFStringGetTypeID()) {
        if (!CFStringGetCString((CFStringRef)obj, raw, (CFIndex)sizeof(raw), kCFStringEncodingUTF8)) {
            return false;
        }
    } else {
        return false;
    }
    if (raw[0] != '/') return false;

    char resolved[PATH_MAX];
    const char *src = realpath(raw, resolved) ? resolved : raw;
    if (strlen(src) >= cap) return false;
    memcpy(out, src, strlen(src) + 1);
    return true;
}

static void read_device_profile_paths(CGDirectDisplayID did,
                                      char *custom_out, size_t custom_cap,
                                      char *factory_out, size_t factory_cap) {
    if (custom_out && custom_cap > 0) custom_out[0] = '\0';
    if (factory_out && factory_cap > 0) factory_out[0] = '\0';

    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(did);
    if (!uuid) return;
    CFDictionaryRef info = ColorSyncDeviceCopyDeviceInfo(kColorSyncDisplayDeviceClass, uuid);
    CFRelease(uuid);
    if (!info) return;

    CFTypeRef profile_id = NULL;
    CFDictionaryRef factory = NULL;
    CFTypeRef factory_raw = CFDictionaryGetValue(info, kColorSyncFactoryProfiles);
    if (factory_raw && CFGetTypeID(factory_raw) == CFDictionaryGetTypeID()) {
        factory = (CFDictionaryRef)factory_raw;
        profile_id = CFDictionaryGetValue(factory, kColorSyncDeviceDefaultProfileID);
    }
    if (!profile_id) {
        profile_id = CFSTR("1");
    }

    if (factory && factory_out && factory_cap > 0) {
        CFTypeRef fentry = CFDictionaryGetValue(factory, profile_id);
        if (fentry && CFGetTypeID(fentry) == CFDictionaryGetTypeID()) {
            CFTypeRef furl = CFDictionaryGetValue((CFDictionaryRef)fentry, kColorSyncDeviceProfileURL);
            (void)extract_profile_path(furl, factory_out, factory_cap);
        }
    }

    CFTypeRef custom_raw = CFDictionaryGetValue(info, kColorSyncCustomProfiles);
    if (custom_raw && CFGetTypeID(custom_raw) == CFDictionaryGetTypeID() &&
        custom_out && custom_cap > 0) {
        CFDictionaryRef custom = (CFDictionaryRef)custom_raw;
        CFTypeRef cval = CFDictionaryGetValue(custom, profile_id);
        if (!cval) {
            cval = CFDictionaryGetValue(custom, kColorSyncDeviceDefaultProfileID);
        }
        (void)extract_profile_path(cval, custom_out, custom_cap);
    }

    CFRelease(info);
}

static void inspect_custom_icc_file(CGDirectDisplayID did, const char *path,
                                    bool *out_readable, bool *out_active) {
    *out_readable = false;
    *out_active = false;
    if (!path || path[0] != '/') return;

    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)OPD_COLORSPACE_ICC_HEADER_MIN ||
        st.st_size > (off_t)OPD_COLORSPACE_ICC_MAX_BYTES) {
        close(fd);
        return;
    }

    size_t file_len = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(file_len);
    if (!buf) {
        close(fd);
        return;
    }

    size_t total = 0;
    while (total < file_len) {
        ssize_t n = read(fd, buf + total, file_len - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);

    if (total != file_len || !opdColorspaceIsValidIccHeader(buf, file_len)) {
        free(buf);
        return;
    }

    // Verify CoreGraphics can parse the file as an RGB display profile (rejects corrupt
    // tag tables and CMYK/Gray/Lab profiles so ensure falls back cleanly to Display P3).
    CFDataRef file_data = CFDataCreateWithBytesNoCopy(
        kCFAllocatorDefault, buf, (CFIndex)file_len, kCFAllocatorNull);
    CGColorSpaceRef file_cs = file_data ? CGColorSpaceCreateWithICCData(file_data) : NULL;
    if (!file_cs || CGColorSpaceGetModel(file_cs) != kCGColorSpaceModelRGB) {
        if (file_cs) CFRelease(file_cs);
        if (file_data) CFRelease(file_data);
        free(buf);
        return;
    }
    CFDataRef norm_data = CGColorSpaceCopyICCData(file_cs);
    *out_readable = true;

    CGColorSpaceRef cs = CGDisplayCopyColorSpace(did);
    if (cs) {
        CFDataRef live = CGColorSpaceCopyICCData(cs);
        if (live) {
            const CFIndex live_len = CFDataGetLength(live);
            const UInt8 *live_ptr = CFDataGetBytePtr(live);
            if (live_ptr != NULL && live_len > 0) {
                if (opdColorspaceIccMatches(buf, file_len, live_ptr, (size_t)live_len)) {
                    *out_active = true;
                } else if (norm_data != NULL) {
                    const CFIndex norm_len = CFDataGetLength(norm_data);
                    const UInt8 *norm_ptr = CFDataGetBytePtr(norm_data);
                    if (norm_ptr != NULL && norm_len == live_len &&
                        memcmp(live_ptr, norm_ptr, (size_t)live_len) == 0) {
                        *out_active = true;
                    }
                }
            }
            CFRelease(live);
        }
        CFRelease(cs);
    }

    if (norm_data) CFRelease(norm_data);
    CFRelease(file_cs);
    CFRelease(file_data);
    free(buf);
}

static int apply_profile(CGDirectDisplayID did, const char *path_or_null, const char *custom_label) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(did);
    if (!uuid) {
        fprintf(stderr, "opd-colorspace: CGDisplayCreateUUIDFromDisplayID(%u) failed\n", did);
        return 1;
    }
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) {
        CFRelease(uuid);
        return 1;
    }
    if (path_or_null == NULL) {
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, kCFNull);
    } else {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(
            NULL, (const UInt8 *)path_or_null, (CFIndex)strlen(path_or_null), false);
        if (!url) {
            CFRelease(dict);
            CFRelease(uuid);
            return 1;
        }
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, url);
        CFRelease(url);
    }
    bool ok = ColorSyncDeviceSetCustomProfiles(kColorSyncDisplayDeviceClass, uuid, dict);
    CFRelease(dict);
    CFRelease(uuid);

    char after[256];
    read_cs_name(did, after, sizeof(after));

    if (custom_label != NULL) {
        bool after_readable = false;
        bool after_active = false;
        if (ok) {
            inspect_custom_icc_file(did, custom_label, &after_readable, &after_active);
        }
        if (opdColorspaceCustomApplySucceeded(ok, after, after_readable, after_active)) {
            printf("did=%u ok=1 cs_name=%s custom_profile=%s\n", did, after, custom_label);
            return 0;
        }
        printf("did=%u ok=%d cs_name=%s custom_profile_pending=%s\n",
               did, ok ? 1 : 0, after, custom_label);
        return 1;
    }

    printf("did=%u ok=%d cs_name=%s\n", did, ok ? 1 : 0, after);
    return ok ? 0 : 1;
}

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [--uid <uid>] [status|p3|ensure|reset]\n", prog);
}

int main(int argc, char **argv) {
    const char *cmd = "status";
    bool have_cmd = false;
    bool have_uid = false;
    uint32_t target_uid = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--uid") == 0) {
            if (i + 1 >= argc || !opdColorspaceParseUid(argv[i + 1], &target_uid)) {
                fprintf(stderr, "opd-colorspace: invalid --uid argument\n");
                usage(argv[0]);
                return 2;
            }
            have_uid = true;
            i++;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!have_cmd) {
            cmd = argv[i];
            have_cmd = true;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    const bool is_status = (strcmp(cmd, "status") == 0);
    const bool is_p3 = (strcmp(cmd, "p3") == 0);
    const bool is_ensure = (strcmp(cmd, "ensure") == 0);
    const bool is_reset = (strcmp(cmd, "reset") == 0);
    if (!is_status && !is_p3 && !is_ensure && !is_reset) {
        usage(argv[0]);
        return 2;
    }

    // Drop to target user BEFORE touching CoreFoundation/CoreGraphics/ColorSync so
    // per-user ColorSync preferences match System Settings instead of root's domain.
    if (have_uid && !drop_to_uid((uid_t)target_uid)) {
        return 1;
    }

    CGDirectDisplayID did = opdPanel();   // not the main display: that may be a monitor, whose own profile must stay
    if (did == kCGNullDirectDisplay) {
        fprintf(stderr, "opd-colorspace: the tablet's own display is not online\n");
        return 1;   // opd-colorspace-boot.sh tries again
    }

    if (is_p3) {
        return apply_profile(did, kDisplayP3Path, NULL);
    }
    if (is_reset) {
        return apply_profile(did, NULL, NULL);
    }

    char cur[256];
    read_cs_name(did, cur, sizeof(cur));

    char custom_path[PATH_MAX];
    char factory_path[PATH_MAX];
    read_device_profile_paths(did, custom_path, sizeof(custom_path),
                              factory_path, sizeof(factory_path));

    bool custom_readable = false;
    bool custom_active = false;
    if (custom_path[0] == '/' &&
        strcmp(custom_path, kDisplayP3Path) != 0 &&
        (factory_path[0] == '\0' || strcmp(custom_path, factory_path) != 0)) {
        inspect_custom_icc_file(did, custom_path, &custom_readable, &custom_active);
    }

    OpdColorspaceState state = {
        .cs_name = cur,
        .custom_profile_path = custom_path[0] != '\0' ? custom_path : NULL,
        .custom_profile_readable = custom_readable,
        .custom_profile_active = custom_active,
        .factory_profile_path = factory_path[0] != '\0' ? factory_path : NULL,
    };

    if (is_status) {
        OpdColorspaceStatusKind kind = opdColorspaceStatusKind(&state);
        if (kind == kOpdColorspaceStatusCustomActive) {
            printf("did=%u cs_name=%s custom_profile=%s\n", did, cur, custom_path);
        } else if (kind == kOpdColorspaceStatusCustomPending) {
            printf("did=%u cs_name=%s custom_profile_pending=%s\n", did, cur, custom_path);
        } else {
            printf("did=%u cs_name=%s\n", did, cur);
        }
        return 0;
    }

    OpdColorspaceAction action = opdColorspaceDecide(&state);
    switch (action) {
        case kOpdColorspaceKeepNamed:
            printf("did=%u unchanged cs_name=%s\n", did, cur);
            return 0;
        case kOpdColorspaceKeepCustomIcc:
            printf("did=%u unchanged cs_name=%s custom_profile=%s\n", did, cur, custom_path);
            return 0;
        case kOpdColorspaceApplyCustomIcc:
            return apply_profile(did, custom_path, custom_path);
        case kOpdColorspaceApplyP3:
        default:
            return apply_profile(did, kDisplayP3Path, NULL);
    }
}
