// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host Gate C unit tests for tools/tablet/opd-colorspace-policy.h.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../tools/tablet/opd-colorspace-policy.h"

static int gFails = 0;

static void expectAction(const char *name, const OpdColorspaceState &s, OpdColorspaceAction want) {
    const OpdColorspaceAction got = opdColorspaceDecide(&s);
    if (got != want) {
        std::fprintf(stderr, "FAIL: action [%s]: got %d, want %d\n", name, (int)got, (int)want);
        ++gFails;
    }
}

static void expectStatus(const char *name, const OpdColorspaceState &s, OpdColorspaceStatusKind want) {
    const OpdColorspaceStatusKind got = opdColorspaceStatusKind(&s);
    if (got != want) {
        std::fprintf(stderr, "FAIL: status [%s]: got %d, want %d\n", name, (int)got, (int)want);
        ++gFails;
    }
}

static void expectBool(const char *name, bool got, bool want) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: bool [%s]: got %d, want %d\n", name, (int)got, (int)want);
        ++gFails;
    }
}

int main() {
    const char *kFactory = "/Library/ColorSync/Profiles/Displays/Color LCD-36B0FBC3-FD20-5221-BB18-33696DE066B8.icc";
    const char *kColorOS = "/Library/ColorSync/Profiles/OPD2515-BOE-XN254-ColorOS.icc";
    const char *kSRGB = "/System/Library/ColorSync/Profiles/sRGB Profile.icc";
    const char *kP3 = OPD_COLORSPACE_DISPLAY_P3_PATH;

    // 1. Defensive null input
    if (opdColorspaceDecide(nullptr) != kOpdColorspaceApplyP3) {
        std::fprintf(stderr, "FAIL: null state must apply P3\n");
        ++gFails;
    }
    if (opdColorspaceStatusKind(nullptr) != kOpdColorspaceStatusDefault) {
        std::fprintf(stderr, "FAIL: null state status must be default\n");
        ++gFails;
    }

    // 2. Stock synthetic EDID with no CustomProfiles entry
    expectAction("stock unnamed no custom",
                 {"(null)", nullptr, false, false, kFactory},
                 kOpdColorspaceApplyP3);
    expectStatus("stock unnamed no custom",
                 {"(null)", nullptr, false, false, kFactory},
                 kOpdColorspaceStatusDefault);

    // 3. Real OPD2515 trace: macOS populates CustomProfiles["1"] with the factory synthetic EDID URL
    expectAction("stock unnamed custom equals factory",
                 {"(null)", kFactory, true, true, kFactory},
                 kOpdColorspaceApplyP3);
    expectStatus("stock unnamed custom equals factory",
                 {"(null)", kFactory, true, true, kFactory},
                 kOpdColorspaceStatusDefault);

    // 4. Display P3 already active
    expectAction("display p3 active",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kP3, true, true, kFactory},
                 kOpdColorspaceKeepNamed);
    expectStatus("display p3 active",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kP3, true, true, kFactory},
                 kOpdColorspaceStatusDefault);

    // 5. Cold-boot race: Display P3 is configured in CustomProfiles but live display is still unnamed EDID
    expectAction("display p3 configured but unnamed live",
                 {"(null)", kP3, true, false, kFactory},
                 kOpdColorspaceApplyP3);
    expectStatus("display p3 configured but unnamed live",
                 {"(null)", kP3, true, false, kFactory},
                 kOpdColorspaceStatusDefault);

    // 6. User custom ICC (ColorOS QDCM) configured and active -> preserve without overwriting
    expectAction("custom icc active",
                 {"(null)", kColorOS, true, true, kFactory},
                 kOpdColorspaceKeepCustomIcc);
    expectStatus("custom icc active",
                 {"(null)", kColorOS, true, true, kFactory},
                 kOpdColorspaceStatusCustomActive);

    // 7. User custom ICC configured, cold-boot race left live display on synthetic EDID -> re-apply custom ICC
    expectAction("custom icc cold-boot race",
                 {"(null)", kColorOS, true, false, kFactory},
                 kOpdColorspaceApplyCustomIcc);
    expectStatus("custom icc cold-boot race",
                 {"(null)", kColorOS, true, false, kFactory},
                 kOpdColorspaceStatusCustomPending);

    // 8. Real OPD2515 trace: stale root Display P3 override while user CustomProfiles["1"] is ColorOS ICC
    expectAction("custom icc overridden by stale root P3",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kColorOS, true, false, kFactory},
                 kOpdColorspaceApplyCustomIcc);
    expectStatus("custom icc overridden by stale root P3",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kColorOS, true, false, kFactory},
                 kOpdColorspaceStatusCustomPending);

    // 9. User deleted the custom ICC file -> fall back to Display P3 instead of getting stuck on synthetic EDID
    expectAction("deleted custom icc falls back to P3",
                 {"(null)", kColorOS, false, false, kFactory},
                 kOpdColorspaceApplyP3);
    expectStatus("deleted custom icc falls back to P3",
                 {"(null)", kColorOS, false, false, kFactory},
                 kOpdColorspaceStatusDefault);

    // 10. User chose another built-in named profile (sRGB) -> keep named untouched
    expectAction("built-in sRGB active",
                 {"kCGColorSpaceSRGB", kSRGB, true, true, kFactory},
                 kOpdColorspaceKeepNamed);
    expectAction("built-in sRGB active even if bytes normalized",
                 {"kCGColorSpaceSRGB", kSRGB, true, false, kFactory},
                 kOpdColorspaceKeepNamed);
    expectStatus("built-in sRGB status",
                 {"kCGColorSpaceSRGB", kSRGB, true, false, kFactory},
                 kOpdColorspaceStatusDefault);

    // 11. User copied Display P3.icc to custom path (byte-identical) -> keep named without re-apply loop
    expectAction("byte-identical custom copy of P3",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kColorOS, true, true, kFactory},
                 kOpdColorspaceKeepNamed);
    expectStatus("byte-identical custom copy of P3",
                 {OPD_COLORSPACE_DISPLAY_P3_NAME, kColorOS, true, true, kFactory},
                 kOpdColorspaceStatusDefault);

    // 12. Malformed / relative custom profile path rejected
    expectAction("relative custom path rejected",
                 {"(null)", "OPD2515-BOE-XN254-ColorOS.icc", true, true, kFactory},
                 kOpdColorspaceApplyP3);
    expectAction("empty custom path rejected",
                 {"(null)", "", true, true, kFactory},
                 kOpdColorspaceApplyP3);

    // 13. Missing factory_profile_path still allows valid custom ICC
    expectAction("custom icc when factory path unavailable",
                 {"(null)", kColorOS, true, true, nullptr},
                 kOpdColorspaceKeepCustomIcc);

    // 14. ICC header validation (ISO 15076-1: >=128B, 'acsp' @ 36, big-endian size in [128, len])
    std::vector<uint8_t> icc(2424u, 0u);
    icc[0] = 0x00; icc[1] = 0x00; icc[2] = 0x09; icc[3] = 0x78; // 2424
    std::memcpy(&icc[36], "acsp", 4);
    expectBool("valid 2424B ColorOS ICC header", opdColorspaceIsValidIccHeader(icc.data(), icc.size()), true);
    expectBool("truncated <128B rejected", opdColorspaceIsValidIccHeader(icc.data(), 127u), false);
    expectBool("declared size > file len rejected", opdColorspaceIsValidIccHeader(icc.data(), 2000u), false);
    icc[36] = 'X';
    expectBool("bad magic rejected", opdColorspaceIsValidIccHeader(icc.data(), icc.size()), false);
    icc[36] = 'a';
    icc[0] = 0; icc[1] = 0; icc[2] = 0; icc[3] = 64;
    expectBool("declared size <128 rejected", opdColorspaceIsValidIccHeader(icc.data(), icc.size()), false);
    expectBool("null icc buf rejected", opdColorspaceIsValidIccHeader(nullptr, 256u), false);

    // 14b. ICC live-byte matching (exact size AND trailing-padding trimmed to declared size)
    std::vector<uint8_t> padded(540u, 0xAAu);
    padded[0] = 0x00; padded[1] = 0x00; padded[2] = 0x02; padded[3] = 0x18; // declared = 536
    std::memcpy(&padded[36], "acsp", 4);
    std::vector<uint8_t> live_trimmed(padded.begin(), padded.begin() + 536);
    expectBool("exact-size ICC matches",
               opdColorspaceIccMatches(padded.data(), padded.size(), padded.data(), padded.size()), true);
    expectBool("padded ICC matches declared-size live data",
               opdColorspaceIccMatches(padded.data(), padded.size(), live_trimmed.data(), live_trimmed.size()), true);
    live_trimmed[100] ^= 0x01u;
    expectBool("padded ICC rejects 1-byte body mismatch",
               opdColorspaceIccMatches(padded.data(), padded.size(), live_trimmed.data(), live_trimmed.size()), false);
    expectBool("padded ICC rejects intermediate length",
               opdColorspaceIccMatches(padded.data(), padded.size(), padded.data(), 538u), false);
    expectBool("ICC match rejects null/empty live",
               opdColorspaceIccMatches(padded.data(), padded.size(), nullptr, 536u), false);
    expectBool("ICC match rejects zero-length live",
               opdColorspaceIccMatches(padded.data(), padded.size(), padded.data(), 0u), false);

    // 15. Post-apply custom ICC verification (closes synthetic-EDID (null)->(null) blind spot)
    expectBool("apply custom verified active",
               opdColorspaceCustomApplySucceeded(true, "(null)", true, true), true);
    expectBool("apply custom synthetic-EDID still active must fail",
               opdColorspaceCustomApplySucceeded(true, "(null)", true, false), false);
    expectBool("apply custom stale Display P3 still active must fail",
               opdColorspaceCustomApplySucceeded(true, OPD_COLORSPACE_DISPLAY_P3_NAME, true, false), false);
    expectBool("apply custom named non-P3 profile (sRGB) succeeds",
               opdColorspaceCustomApplySucceeded(true, "kCGColorSpaceSRGB", true, false), true);
    expectBool("apply custom failed API call must fail",
               opdColorspaceCustomApplySucceeded(false, "(null)", true, true), false);
    expectBool("apply custom unreadable file must fail",
               opdColorspaceCustomApplySucceeded(true, "(null)", false, false), false);

    // 16. Strict UID parser
    uint32_t uid = 9999u;
    expectBool("uid 501", opdColorspaceParseUid("501", &uid) && uid == 501u, true);
    expectBool("uid 0", opdColorspaceParseUid("0", &uid) && uid == 0u, true);
    expectBool("uid 502", opdColorspaceParseUid("502", &uid) && uid == 502u, true);
    expectBool("uid empty rejected", opdColorspaceParseUid("", &uid), false);
    expectBool("uid negative rejected", opdColorspaceParseUid("-1", &uid), false);
    expectBool("uid space rejected", opdColorspaceParseUid(" 501", &uid), false);
    expectBool("uid trailing junk rejected", opdColorspaceParseUid("501x", &uid), false);
    expectBool("uid UINT32_MAX rejected", opdColorspaceParseUid("4294967295", &uid), false);
    expectBool("uid overflow rejected", opdColorspaceParseUid("99999999999999999999", &uid), false);

    if (gFails != 0) {
        return 1;
    }
    std::puts("colorspace_policy_host_test: ALL PASSED");
    return 0;
}
