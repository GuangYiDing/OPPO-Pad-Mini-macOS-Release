// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-colorspace-policy.h: pure policy helpers for opd-colorspace (no Apple framework
// dependencies so Gate C host tests run identically on macOS and Linux).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OPD_COLORSPACE_DISPLAY_P3_PATH "/System/Library/ColorSync/Profiles/Display P3.icc"
#define OPD_COLORSPACE_DISPLAY_P3_NAME "kCGColorSpaceDisplayP3"
#define OPD_COLORSPACE_ICC_HEADER_MIN  128u
#define OPD_COLORSPACE_ICC_MAX_BYTES   (16u * 1024u * 1024u)

typedef enum {
    kOpdColorspaceApplyP3 = 0,        // unnamed synthetic EDID / missing / factory / unapplied P3 -> apply Display P3
    kOpdColorspaceKeepNamed = 1,      // already on desired named colorspace (Display P3, sRGB, etc.)
    kOpdColorspaceKeepCustomIcc = 2,  // user custom ICC is configured, valid, and currently active on the panel
    kOpdColorspaceApplyCustomIcc = 3, // user custom ICC is configured & valid, but live display has not applied it yet
} OpdColorspaceAction;

typedef enum {
    kOpdColorspaceStatusDefault = 0,       // plain `did=%u cs_name=%s`
    kOpdColorspaceStatusCustomActive = 1,  // append ` custom_profile=%s`
    kOpdColorspaceStatusCustomPending = 2, // append ` custom_profile_pending=%s`
} OpdColorspaceStatusKind;

typedef struct {
    const char *cs_name;              // CGColorSpaceGetName(cs) UTF-8, or NULL / "" / "(null)" when unnamed
    const char *custom_profile_path;  // canonicalized path from CustomProfiles[defaultID], or NULL / ""
    bool custom_profile_readable;     // custom_profile_path exists as a readable regular valid ICC file
    bool custom_profile_active;       // live display CGColorSpace ICC bytes match custom_profile_path
    const char *factory_profile_path; // canonicalized path from FactoryProfiles[defaultID].DeviceProfileURL, or NULL / ""
} OpdColorspaceState;

static inline bool opdColorspaceIsNamed(const char *cs_name) {
    return cs_name != NULL && cs_name[0] != '\0' && strcmp(cs_name, "(null)") != 0;
}

static inline bool opdColorspaceHasValidCustom(const OpdColorspaceState *s) {
    if (s == NULL) {
        return false;
    }
    if (s->custom_profile_path == NULL || s->custom_profile_path[0] != '/') {
        return false;
    }
    if (!s->custom_profile_readable) {
        return false;
    }
    if (strcmp(s->custom_profile_path, OPD_COLORSPACE_DISPLAY_P3_PATH) == 0) {
        return false;
    }
    if (s->factory_profile_path != NULL && s->factory_profile_path[0] != '\0' &&
        strcmp(s->custom_profile_path, s->factory_profile_path) == 0) {
        return false;
    }
    return true;
}

static inline OpdColorspaceAction opdColorspaceDecide(const OpdColorspaceState *s) {
    if (s == NULL) {
        return kOpdColorspaceApplyP3;
    }
    const bool named = opdColorspaceIsNamed(s->cs_name);
    const bool has_custom = opdColorspaceHasValidCustom(s);

    if (has_custom) {
        if (s->custom_profile_active) {
            return named ? kOpdColorspaceKeepNamed : kOpdColorspaceKeepCustomIcc;
        }
        if (named) {
            // Leave other built-in named profiles (e.g. sRGB / Adobe RGB) untouched; only recover
            // when live display is Display P3 (e.g. stale root override from older opd-colorspace-boot.sh).
            if (strcmp(s->cs_name, OPD_COLORSPACE_DISPLAY_P3_NAME) != 0) {
                return kOpdColorspaceKeepNamed;
            }
            return kOpdColorspaceApplyCustomIcc;
        }
        return kOpdColorspaceApplyCustomIcc;
    }

    if (named) {
        return kOpdColorspaceKeepNamed;
    }
    return kOpdColorspaceApplyP3;
}

static inline OpdColorspaceStatusKind opdColorspaceStatusKind(const OpdColorspaceState *s) {
    if (!opdColorspaceHasValidCustom(s)) {
        return kOpdColorspaceStatusDefault;
    }
    if (opdColorspaceIsNamed(s->cs_name)) {
        if (strcmp(s->cs_name, OPD_COLORSPACE_DISPLAY_P3_NAME) == 0 && !s->custom_profile_active) {
            return kOpdColorspaceStatusCustomPending;
        }
        return kOpdColorspaceStatusDefault;
    }
    return s->custom_profile_active ? kOpdColorspaceStatusCustomActive : kOpdColorspaceStatusCustomPending;
}

// Verify that applying a user custom ICC actually took effect on the live display.
// Both synthetic EDID and custom ICCs have cs_name="(null)", so after_active must be
// verified for unnamed profiles instead of assuming any non-Display-P3 cs_name succeeded.
static inline bool opdColorspaceCustomApplySucceeded(bool set_ok,
                                                     const char *after_cs_name,
                                                     bool after_readable,
                                                     bool after_active) {
    if (!set_ok || !after_readable) {
        return false;
    }
    if (after_active) {
        return true;
    }
    if (opdColorspaceIsNamed(after_cs_name) &&
        strcmp(after_cs_name, OPD_COLORSPACE_DISPLAY_P3_NAME) != 0) {
        return true;
    }
    return false;
}

// Validate standard ISO 15076-1 ICC profile header (>= 128 bytes, 'acsp' signature at offset 36,
// big-endian declared profile size in [128, len]).
static inline bool opdColorspaceIsValidIccHeader(const uint8_t *buf, size_t len) {
    if (buf == NULL || len < OPD_COLORSPACE_ICC_HEADER_MIN || len > OPD_COLORSPACE_ICC_MAX_BYTES) {
        return false;
    }
    if (buf[36] != 'a' || buf[37] != 'c' || buf[38] != 's' || buf[39] != 'p') {
        return false;
    }
    const uint32_t declared =
        ((uint32_t)buf[0] << 24) |
        ((uint32_t)buf[1] << 16) |
        ((uint32_t)buf[2] << 8) |
        (uint32_t)buf[3];
    return declared >= OPD_COLORSPACE_ICC_HEADER_MIN && (size_t)declared <= len;
}

// Match live CGColorSpaceCopyICCData bytes against an on-disk ICC file, accepting either full
// file_len equality or ISO 15076-1 header declared-length equality (CoreGraphics trims trailing
// padding bytes past the declared profile size).
static inline bool opdColorspaceIccMatches(const uint8_t *file_buf, size_t file_len,
                                           const uint8_t *live_buf, size_t live_len) {
    if (!opdColorspaceIsValidIccHeader(file_buf, file_len) || live_buf == NULL || live_len == 0) {
        return false;
    }
    if (live_len == file_len && memcmp(live_buf, file_buf, file_len) == 0) {
        return true;
    }
    const uint32_t declared =
        ((uint32_t)file_buf[0] << 24) |
        ((uint32_t)file_buf[1] << 16) |
        ((uint32_t)file_buf[2] << 8) |
        (uint32_t)file_buf[3];
    return live_len == (size_t)declared && memcmp(live_buf, file_buf, (size_t)declared) == 0;
}

// Strict unsigned decimal UID parser (rejects empty, signs, whitespace, overflow, and UINT32_MAX).
static inline bool opdColorspaceParseUid(const char *str, uint32_t *out_uid) {
    if (str == NULL || out_uid == NULL || str[0] == '\0') {
        return false;
    }
    uint64_t val = 0;
    for (size_t i = 0; str[i] != '\0'; i++) {
        const unsigned char c = (unsigned char)str[i];
        if (c < '0' || c > '9') {
            return false;
        }
        val = val * 10u + (uint64_t)(c - '0');
        if (val >= (uint64_t)UINT32_MAX) {
            return false;
        }
    }
    *out_uid = (uint32_t)val;
    return true;
}
