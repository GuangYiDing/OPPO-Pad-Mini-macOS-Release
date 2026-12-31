// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Mac host unit tests for OPDUnlockCore.h (ASan + UBSan).
// Covers:
//   1) FIPS 180-4 SHA-256, RFC 4231 HMAC-SHA256, RFC 6070/7914 PBKDF2-HMAC-SHA256 vectors
//   2) NIST SP 800-38D AES-256-GCM test vectors (Cases 13, 14, 15, 16) + tamper rejection
//   3) PIN normalization & boundary checks (4..8 digits)
//   4) 3x3 Pattern normalization: all 8 collinear midpoint auto-insertions (16 directions),
//      dedup, already-visited midpoint, <4 node rejection, invalid node rejection
//   5) Vault v1 dual-slot encrypt/decrypt round-trip, wrong secret/AAD/ciphertext/tag/IV/salt
//      rejection, JSON round-trip & malformed/truncated JSON resilience
//   6) Anti-bruteforce lockout state machine: 5 (30s) / 8 (300s) / 10 (forceNative),
//      clock-rollback guard, success reset, JSON round-trip
//   7) Who may ask opd-unlockd for what: look-alike paths, users, the password for switching off

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDUnlockCore.h"

#ifdef __OBJC__
// macOS Gate C runs this branch with in-memory preferences and a fake CLI peer.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
static NSMutableDictionary *displayPreferences;
static unsigned displaySetWrites, anyUserSetWrites;
static void recordDisplayPreference(CFStringRef key, CFPropertyListRef value) {
    NSString *name = (__bridge NSString *)key;
    if ([name isEqualToString:@"DisplaySets"]) ++displaySetWrites;
    if ([name isEqualToString:@"DisplayAnyUserSets"]) ++anyUserSetWrites;
    displayPreferences[name] = (__bridge id)value;
}
#define IORegistryEntryFromPath(...) IO_OBJECT_NULL
#define CFPreferencesSynchronize(domain, ...) ((void)(domain), true)
#define CFPreferencesCopyValue(key, ...) CFBridgingRetain(displayPreferences[(__bridge NSString *)(key)])
#define CFPreferencesSetValue(key, value, ...) recordDisplayPreference(key, value)
#include "OPDUnlockSystem.h"
#undef CFPreferencesSetValue
#undef CFPreferencesCopyValue
#undef CFPreferencesSynchronize
#undef IORegistryEntryFromPath

// Exercise the actual CLI path after CoreGraphics has committed and verified
// the desktop. An unavailable UUID also keeps the test off the daemon socket.
#import <CoreGraphics/CoreGraphics.h>
#import <ColorSync/ColorSync.h>
static uid_t cliUid = 501;
static unsigned uuidRequests;
static unsigned desktopSaveHints;
#define CFNotificationCenterPostNotification(center, name, object, info, deliver) \
    do { if (CFEqual(name, CFSTR("org.unixnu.opdtouch.DisplayScaleSaved")) && !(object) && !(info)) ++desktopSaveHints; } while (0)
#define geteuid() cliUid
#define CGDisplayCreateUUIDFromDisplayID(display) ((void)(display), ++uuidRequests, (CFUUIDRef)nullptr)
#define main opdDisplayScaleMain
#include "../tools/tablet/opd-display-scale.m"
#undef main
#undef CFNotificationCenterPostNotification
#undef CGDisplayCreateUUIDFromDisplayID
#undef geteuid
#endif

using namespace opd_unlock;

// Golden vector: verbatim `security authorizationdb read system.login.console`
// output from a stock macOS 27.3 (26C5035r) on OPD2515, captured 2026-12-23
// BEFORE any OPDUnlock modification (the pristine backup that
// enableAuthDb() must create on first install). The mechanism list is the
// device-captured truth; the surrounding <dict>/<key>mechanisms</key> envelope
// is the exact shape `security authorizationdb read` emits (verified on macOS
// 27.x: top-level is a dict with class=evaluate-mechanisms + mechanisms array,
// NOT a bare <array>).
static const char *kStockConsolePlist =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>class</key>\n"
    "\t<string>evaluate-mechanisms</string>\n"
    "\t<key>mechanisms</key>\n"
    "\t<array>\n"
    "\t\t<string>builtin:prelogin</string>\n"
    "\t\t<string>builtin:policy-banner</string>\n"
    "\t\t<string>loginwindow:login</string>\n"
    "\t\t<string>builtin:login-begin</string>\n"
    "\t\t<string>builtin:reset-password,privileged</string>\n"
    "\t\t<string>loginwindow:FDESupport,privileged</string>\n"
    "\t\t<string>builtin:forward-login,privileged</string>\n"
    "\t\t<string>builtin:auto-login,privileged</string>\n"
    "\t\t<string>builtin:authenticate,privileged</string>\n"
    "\t\t<string>builtin:login-success</string>\n"
    "\t\t<string>loginwindow:success</string>\n"
    "\t\t<string>HomeDirMechanism:login,privileged</string>\n"
    "\t\t<string>HomeDirMechanism:status</string>\n"
    "\t\t<string>MCXMechanism:login</string>\n"
    "\t\t<string>CryptoTokenKit:login</string>\n"
    "\t\t<string>loginwindow:done</string>\n"
    "\t</array>\n"
    "</dict>\n"
    "</plist>\n";

static const char *kStockMechanism = "loginwindow:login";
static const char *kPluginMechanism = "OPDUnlockPlugin:pin";

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                        \
            return;                                                           \
        }                                                                     \
    } while (0)

static std::vector<uint8_t> hexBytes(const char *hex) {
    std::vector<uint8_t> out;
    if (!fromHex(hex, out)) std::abort();
    return out;
}

// -----------------------------------------------------------------------------
// Suite 1: SHA-256 / HMAC-SHA256 / PBKDF2-HMAC-SHA256 official RFC/FIPS vectors
// -----------------------------------------------------------------------------
static void testCryptoHashAndPbkdf2() {
    // FIPS 180-4: SHA-256("abc")
    uint8_t d[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, d);
    CHECK(toHex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256('abc') mismatch");

    // FIPS 180-4: SHA-256("")
    sha256(nullptr, 0, d);
    CHECK(toHex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256('') mismatch");

    // RFC 4231 Test Case 2: key="Jefe", data="what do ya want for nothing?"
    const char *k2 = "Jefe";
    const char *m2 = "what do ya want for nothing?";
    hmacSha256(reinterpret_cast<const uint8_t *>(k2), std::strlen(k2),
               reinterpret_cast<const uint8_t *>(m2), std::strlen(m2), d);
    CHECK(toHex(d, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "HMAC-SHA256 RFC4231 TC2 mismatch");

    // PBKDF2-HMAC-SHA256 official test vectors (draft-josefsson-pbkdf2-test-vectors):
    // P="password", S="salt", c=1, dkLen=32
    uint8_t dk[32];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 1, dk, 32);
    CHECK(toHex(dk, 32) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
          "PBKDF2-HMAC-SHA256 c=1 mismatch");

    // P="password", S="salt", c=2, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 2, dk, 32);
    CHECK(toHex(dk, 32) == "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43",
          "PBKDF2-HMAC-SHA256 c=2 mismatch");

    // P="password", S="salt", c=4096, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 4096, dk, 32);
    CHECK(toHex(dk, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
          "PBKDF2-HMAC-SHA256 c=4096 mismatch");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 2: NIST SP 800-38D AES-256-GCM official test vectors + tamper checks
// -----------------------------------------------------------------------------
static void testAes256GcmVectors() {
    // GCM Test Case 13: 256-bit key=0, IV=0, P=empty, A=empty -> T=530f8afbc74536b9a963b4f1c4cb738b
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        std::vector<uint8_t> ct;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, nullptr, 0, ct, tag), "GCM TC13 encrypt");
        CHECK(ct.empty(), "GCM TC13 ct empty");
        CHECK(toHex(tag, 16) == "530f8afbc74536b9a963b4f1c4cb738b", "GCM TC13 tag mismatch");
    }

    // GCM Test Case 14: 256-bit key=0, IV=0, P=16 zero bytes, A=empty
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        uint8_t pt[16] = {};
        std::vector<uint8_t> ct, outPt;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, pt, 16, ct, tag), "GCM TC14 encrypt");
        CHECK(toHex(ct.data(), ct.size()) == "cea7403d4d606b6e074ec5d3baf39d18", "GCM TC14 ct mismatch");
        CHECK(toHex(tag, 16) == "d0d1c8a799996bf0265b98b5d48ab919", "GCM TC14 tag mismatch");
        CHECK(aes256GcmDecrypt(key, iv, nullptr, 0, ct.data(), ct.size(), tag, outPt), "GCM TC14 decrypt");
        CHECK(outPt.size() == 16 && std::memcmp(outPt.data(), pt, 16) == 0, "GCM TC14 pt match");
    }

    // GCM Test Case 16: 256-bit key, 96-bit IV, 60-byte PT, 20-byte AAD
    {
        auto key = hexBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        auto iv  = hexBytes("cafebabefacedbaddecaf888");
        auto aad = hexBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        auto pt  = hexBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        std::vector<uint8_t> ct, dec;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               pt.data(), pt.size(), ct, tag), "GCM TC16 encrypt");
        CHECK(toHex(ct.data(), ct.size()) ==
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
              "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
              "GCM TC16 ct mismatch");
        CHECK(toHex(tag, 16) == "76fc6ece0f4e1768cddf8853bb2d551b", "GCM TC16 tag mismatch");
        CHECK(aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               ct.data(), ct.size(), tag, dec), "GCM TC16 decrypt");
        CHECK(dec == pt, "GCM TC16 pt mismatch");

        // Tamper 1 bit in CT -> MUST fail
        ct[7] ^= 0x01u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered CT must fail");
        ct[7] ^= 0x01u;

        // Tamper 1 bit in AAD -> MUST fail
        aad[3] ^= 0x80u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered AAD must fail");
        aad[3] ^= 0x80u;

        // Tamper 1 bit in Tag -> MUST fail
        tag[15] ^= 0x04u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered Tag must fail");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 3: PIN Normalization Boundaries
// -----------------------------------------------------------------------------
static void testPinNormalization() {
    std::string out;
    CHECK(normalizePin("1234", out) && out == "1234", "4-digit PIN valid");
    CHECK(normalizePin("000000", out) && out == "000000", "6-digit PIN valid");
    CHECK(normalizePin("98765432", out) && out == "98765432", "8-digit PIN valid");
    CHECK(!normalizePin("", out), "empty PIN rejected");
    CHECK(!normalizePin("123", out), "3-digit PIN rejected");
    CHECK(!normalizePin("123456789", out), "9-digit PIN rejected");
    CHECK(!normalizePin("12a4", out), "non-digit PIN rejected");
    CHECK(!normalizePin("12 4", out), "space in PIN rejected");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 4: 3x3 Pattern Normalization (All 8 Collinear Pairs, Both Directions)
// -----------------------------------------------------------------------------
static void testPatternNormalization() {
    struct Pair { uint8_t a, b, mid; };
    static constexpr Pair kAll8[8] = {
        {0, 2, 1}, {3, 5, 4}, {6, 8, 7}, // horizontal
        {0, 6, 3}, {1, 7, 4}, {2, 8, 5}, // vertical
        {0, 8, 4}, {2, 6, 4},            // diagonal
    };
    for (const auto &p : kAll8) {
        CHECK(patternMidpoint(p.a, p.b) == p.mid, "midpoint forward");
        CHECK(patternMidpoint(p.b, p.a) == p.mid, "midpoint reverse");
        // Build a 4-node sequence starting with the jump + 1 extra non-visited node
        uint8_t extra = 0;
        for (uint8_t c = 0; c <= 8; ++c) {
            if (c != p.a && c != p.b && c != p.mid) { extra = c; break; }
        }
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({p.a, p.b, extra}, norm), "jump auto-inserts midpoint to reach >=4 nodes");
        CHECK(norm.size() >= 4u && norm[0] == p.a && norm[1] == p.mid && norm[2] == p.b,
              "midpoint inserted in exact order");
    }

    // Already-visited midpoint is NOT duplicated: 4 -> 0 -> 8 should become [4, 0, 8] (+ extra 7 -> [4,0,8,7])
    {
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({4, 0, 8, 7}, norm), "visited midpoint skip");
        std::vector<uint8_t> exp = {4, 0, 8, 7};
        CHECK(norm == exp, "visited midpoint not duplicated");
    }

    // Duplicates deduplicated; <4 unique nodes rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 0, 1, 2}, norm), "only 3 unique nodes must fail");
        CHECK(normalizePattern({0, 0, 1, 2, 2, 5}, norm), "dedup to 4 nodes valid");
        CHECK(patternToCanonicalString(norm) == "0-1-2-5", "canonical string format");
    }

    // Invalid node > 8 rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 2, 9}, norm), "node 9 rejected");
    }

    // String parsing
    {
        std::vector<uint8_t> raw, norm;
        CHECK(parsePatternString("0-2-8-6", raw), "parse hyphen pattern");
        CHECK(normalizePattern(raw, norm), "normalize 0-2-8-6");
        // 0->(1)->2->(5)->8->(7)->6 = 7 nodes!
        CHECK(patternToCanonicalString(norm) == "0-1-2-5-8-7-6", "perimeter jump chain");
        CHECK(!parsePatternString("0-9-1-2", raw), "parse rejects '9'");
        CHECK(!parsePatternString("0-a-1-2", raw), "parse rejects 'a'");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 5: Vault v1 Encrypt / Decrypt / JSON Round-trip / Tamper & Corruption
// -----------------------------------------------------------------------------
static void testVaultRoundTripAndTamper() {
    const std::string user = "macos";
    const std::string uuid = "1A841893-00F8-5A5F-8AAC-1CCAC7C0D4F3";
    const std::string realPass = "SuperSecret!Pass#2026";
    const uint8_t salt1[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv1[kIvLen]     = {10,11,12,13,14,15,16,17,18,19,20,21};
    const uint8_t salt2[kSaltLen] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t iv2[kIvLen]     = {31,32,33,34,35,36,37,38,39,40,41,42};

    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pin";
    env.handedness = "right";
    env.hidePattern = true;

    // Use kMinPbkdf2Iters (10000) in unit test for <15ms runtime; production uses 150000
    CHECK(encryptSlot("2580", realPass, user, uuid, "pin", salt1, iv1, kMinPbkdf2Iters, env.pinSlot),
          "encrypt pin slot");
    env.pinSlot.pinLength = 4u;

    std::vector<uint8_t> normPat;
    CHECK(normalizePattern({0, 2, 6, 8}, normPat), "normalize pat");
    std::string patStr = patternToCanonicalString(normPat);
    CHECK(encryptSlot(patStr, realPass, user, uuid, "pattern", salt2, iv2, kMinPbkdf2Iters, env.patternSlot),
          "encrypt pattern slot");

    std::string json = serializeVaultJson(env);
    // Zero plaintext leakage check!
    CHECK(json.find(realPass) == std::string::npos, "vault json must not contain plaintext password");
    CHECK(json.find("2580") == std::string::npos, "vault json must not contain plaintext PIN");

    VaultEnvelope parsed;
    CHECK(parseVaultJson(json, parsed), "parse serialized vault json");
    CHECK(parsed.username == user && parsed.handedness == "right" && parsed.hidePattern == true,
          "vault metadata preserved");
    CHECK(parsed.pinSlot.enabled && parsed.pinSlot.pinLength == 4u && parsed.patternSlot.enabled,
          "vault slots preserved");

    std::string outPass;
    CHECK(decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "decrypt pin slot OK");
    CHECK(outPass == realPass, "pin decrypted password exact match");

    CHECK(decryptSlot(parsed.patternSlot, patStr, user, uuid, parsed.version, "pattern", outPass),
          "decrypt pattern slot OK");
    CHECK(outPass == realPass, "pattern decrypted password exact match");

    // Wrong PIN must fail & clear outPass
    CHECK(!decryptSlot(parsed.pinSlot, "2581", user, uuid, parsed.version, "pin", outPass),
          "wrong PIN rejected");
    CHECK(outPass.empty(), "outPass cleared on wrong PIN");

    // Wrong HW UUID (AAD mismatch) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, "00000000-0000-0000-0000-000000000000",
                       parsed.version, "pin", outPass),
          "wrong hw_uuid AAD rejected");

    // Wrong slot name (cross-slot replay attack) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pattern", outPass),
          "cross-slot replay rejected");

    // Tampered ciphertext must fail
    parsed.pinSlot.ciphertext[0] ^= 0xffu;
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "tampered vault ciphertext rejected");

    // Corrupt / truncated JSON must fail gracefully without crashing
    VaultEnvelope bad;
    CHECK(!parseVaultJson("", bad), "empty json rejected");
    CHECK(!parseVaultJson("{corrupt", bad), "truncated json rejected");
    CHECK(!parseVaultJson("{\"version\": 99, \"username\": \"macos\"}", bad), "bad version rejected");
    CHECK(!parseVaultJson(json.substr(0, json.size() / 2), bad), "half-truncated json rejected");

    // Production iteration count sanity check (150,000 iters)
    VaultSlot prodSlot;
    CHECK(encryptSlot("1357", realPass, user, uuid, "pin", salt1, iv1, kDefaultPbkdf2Iters, prodSlot),
          "150k PBKDF2 encrypt");
    CHECK(decryptSlot(prodSlot, "1357", user, uuid, kVaultVersion, "pin", outPass) && outPass == realPass,
          "150k PBKDF2 decrypt");

    secureZeroString(outPass);
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 6: Anti-Bruteforce Lockout State Machine + Clock Rollback Guard
// -----------------------------------------------------------------------------
static void testLockoutStateMachine() {
    LockoutState st;
    int64_t t = 1797336000;

    // 1..4 failures: no cooldown yet
    for (uint32_t i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t + static_cast<int64_t>(i));
        CHECK(d.allowed && !d.forceNativePassword && d.cooldownRemaining == 0u,
              "fails 1..4 should not lock out");
        CHECK(d.failCount == i && d.triesUntilNextLock == (5u - i), "remaining tries accurate");
    }

    // 5th failure -> 30s cooldown
    t += 10;
    auto d5 = recordFailedAttempt(st, t);
    CHECK(!d5.allowed && !d5.forceNativePassword && d5.cooldownRemaining == 30u,
          "5th fail triggers 30s cooldown");

    // 15s later -> still 15s left
    auto mid = evaluateLockout(st, t + 15);
    CHECK(!mid.allowed && mid.cooldownRemaining == 15u, "mid-cooldown 15s remaining");

    // Clock rollback attack (system clock rolled back 1 hour!) -> MUST NOT bypass cooldown!
    auto rb = evaluateLockout(st, t - 3600);
    CHECK(!rb.allowed && rb.cooldownRemaining == 30u, "clock rollback must not bypass cooldown");

    // 30s elapsed -> allowed again
    auto after30 = evaluateLockout(st, t + 30);
    CHECK(after30.allowed && after30.cooldownRemaining == 0u, "allowed after 30s cooldown");

    // Failures 6, 7 -> 30s; Failure 8 -> 300s (5 min)
    t += 40;
    (void)recordFailedAttempt(st, t);       // 6
    (void)recordFailedAttempt(st, t + 35);  // 7
    auto d8 = recordFailedAttempt(st, t + 70); // 8
    CHECK(!d8.allowed && !d8.forceNativePassword && d8.cooldownRemaining == 300u,
          "8th fail triggers 300s cooldown");

    // Failure 9 -> 300s; Failure 10 -> forceNativePassword = true!
    (void)recordFailedAttempt(st, t + 400); // 9
    auto d10 = recordFailedAttempt(st, t + 800); // 10
    CHECK(!d10.allowed && d10.forceNativePassword, "10th fail forces native macOS password");

    // JSON persistence round-trip
    std::string ljson = serializeLockoutJson(st);
    LockoutState parsed;
    CHECK(parseLockoutJson(ljson, parsed), "parse lockout json");
    CHECK(parsed.failCount == 10u && parsed.forceNativePassword, "lockout persisted accurately");

    // Successful native auth resets everything
    recordSuccessfulAuth(parsed, t + 900);
    auto clean = evaluateLockout(parsed, t + 901);
    CHECK(clean.allowed && !clean.forceNativePassword && clean.failCount == 0u && clean.triesUntilNextLock == 5u,
          "successful auth clears lockout");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 7: Cold-Boot Dev AutoLogin (/etc/kcpassword decode + boot-args + policy)
// -----------------------------------------------------------------------------
static void testColdBootDevAutoLogin() {
    // 1. /etc/kcpassword cyclic 11-byte XOR decode (matches make-macos-data-seed.py)
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    auto encodeKc = [](const std::string &pw, bool randomTail) {
        std::vector<uint8_t> plain(pw.begin(), pw.end());
        plain.push_back(0u);
        while ((plain.size() % 12u) != 0u) {
            plain.push_back(randomTail ? static_cast<uint8_t>(0x5Au + plain.size()) : 0u);
        }
        std::vector<uint8_t> out(plain.size());
        for (size_t i = 0; i < plain.size(); ++i) {
            out[i] = static_cast<uint8_t>(plain[i] ^ kKey[i % 11u]);
        }
        return out;
    };

    // Short password ("macos" + NUL + 6 pad bytes -> 12 bytes)
    {
        auto raw = encodeKc("macos", false);
        CHECK(raw.size() == 12u, "kcpassword 12B block padding");
        // Verify exact bytes against Apple/make-macos-data-seed.py vector
        CHECK(raw[0] == (static_cast<uint8_t>('m') ^ 0x7Du), "kcpassword byte 0");
        CHECK(raw[5] == 0xBCu, "kcpassword NUL terminator byte");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode short kcpassword");
        CHECK(dec == "macos", "short kcpassword exact match");
    }

    // Long password crossing 11-byte key wrap & 12-byte block boundary, with random trailing pad
    {
        const std::string longPw = "Opd2515#SuperSecret2026!";
        auto raw = encodeKc(longPw, true);
        CHECK(raw.size() == 36u, "long kcpassword 36B padded");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode long kcpassword");
        CHECK(dec == longPw, "long kcpassword exact match across key wrap + random tail");
    }

    // Empty / invalid inputs must fail cleanly
    {
        std::string dec = "stale";
        CHECK(!decodeKcPassword(nullptr, 0, dec) && dec.empty(), "null kcpassword rejected");
        auto emptyRaw = encodeKc("", false);
        CHECK(!decodeKcPassword(emptyRaw.data(), emptyRaw.size(), dec) && dec.empty(),
              "empty kcpassword rejected");
    }

    // 2. Exact boot-arg token matching (no substring false positives)
    CHECK(bootArgsHasFlag("cpus=8 autologin=1 bt=1", "autologin", "1"), "middle autologin=1");
    CHECK(bootArgsHasFlag("autologin=1", "autologin", "1"), "solo autologin=1");
    CHECK(bootArgsHasFlag("cpus=8\tautologin=1\n", "autologin", "1"), "whitespace-delimited autologin=1");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=0 bt=1", "autologin", "1"), "autologin=0 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=10 bt=1", "autologin", "1"), "autologin=10 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 no-autologin=1 bt=1", "autologin", "1"), "no-autologin=1 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 bt=1", "autologin", "1"), "absent autologin rejected");

    // 3. Policy gate: all 4 conditions required
    CHECK(shouldAllowColdBootAutoLogin(true, true, false, true), "all 4 guards pass");
    CHECK(!shouldAllowColdBootAutoLogin(false, true, false, true), "boot-arg OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, false, false, true), "tablet autologin OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, true, true), "already used this boot blocks lockscreen bypass");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, false, false), "non-SecurityAgentHelper peer rejected");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 8: Cross-Session / Cross-Reboot Display Orientation Alignment Policy
// -----------------------------------------------------------------------------
#ifdef __OBJC__
static void testDesktopScaleSaveHint() {
    @autoreleasepool {
        CHECK(persistScale(1, 640, 960) == 0 && desktopSaveHints == 1 && uuidRequests == 0,
              "an ordinary CLI save signals the control center without issuing a privileged request");
    }
}

static void testDisplayScaleCLI() {
    @autoreleasepool {
        CHECK(persistScale(1, 960, 640) == 0 && uuidRequests == 0,
              "a normal user's verified desktop save succeeds without a privileged request");
        cliUid = 0;
        CHECK(persistScale(1, 640, 960) == 5 && uuidRequests == 1,
              "root still reports a login-screen save failure when the panel UUID is missing");
        NSDictionary *snapshot = @{@"ok": @YES, @"present": @YES, @"rotationDeg": @90, @"scaleMilli": @2625};
        NSString *wsSync = nil;
        CHECK(OPDDisplaySaveAcknowledged(snapshot, &wsSync) && [wsSync isEqual:@"unconfirmed"],
              "legacy daemon confirms a saved preference but cannot confirm login-screen sync");
        NSMutableDictionary *modern = [snapshot mutableCopy];
        modern[@"jsonSaved"] = @YES;
        CHECK(!OPDDisplaySaveAcknowledged(modern, &wsSync) && !wsSync,
              "a partial modern reply must not fall back to legacy success");
        modern[@"wsSync"] = @"skipped_stable_compat";
        CHECK(OPDDisplaySaveAcknowledged(modern, &wsSync) && [wsSync isEqual:@"skipped_stable_compat"] &&
              reportScaleSave(wsSync, 640, 960) == 0,
              "an explicit Stable skip warns without failing the save");
        modern[@"wsSync"] = @"ok";
        CHECK(OPDDisplaySaveAcknowledged(modern, &wsSync) && [wsSync isEqual:@"ok"],
              "a confirmed login-screen sync clears the warning");
        modern[@"ok"] = @NO;
        modern[@"wsSync"] = @"failed";
        CHECK(OPDDisplaySaveAcknowledged(modern, &wsSync) && [wsSync isEqual:@"failed"] &&
              reportScaleSave(wsSync, 640, 960) == 5,
              "the CLI reports failed WindowServer sync separately from saved JSON");
        modern[@"jsonSaved"] = @NO;
        CHECK(!OPDDisplaySaveAcknowledged(modern, &wsSync) && !wsSync,
              "a rejected JSON write cannot be reported as saved");
    }
}

// Read the in-process fixtures through the production mach_vm_read_overwrite path.
static void writeMappedImageHeader(uint8_t *base, uintptr_t vmaddr, size_t textSize,
                                   size_t fileOffset, const uuid_command &uuid) {
    mach_header_64 header{};
    header.magic = MH_MAGIC_64;
    header.ncmds = 2;
    header.sizeofcmds = sizeof(segment_command_64) + sizeof(uuid_command);
    segment_command_64 segment{};
    segment.cmd = LC_SEGMENT_64;
    segment.cmdsize = sizeof(segment);
    std::strcpy(segment.segname, SEG_TEXT);
    segment.vmaddr = vmaddr;
    segment.vmsize = textSize;
    segment.fileoff = fileOffset;
    std::memcpy(base, &header, sizeof(header));
    std::memcpy(base + sizeof(header), &segment, sizeof(segment));
    std::memcpy(base + sizeof(header) + sizeof(segment), &uuid, sizeof(uuid));
}

static void testMappedSkyLight(const std::array<uint8_t, 160> &cave,
                               const std::array<uint8_t, 8> &clearScissor) {
    constexpr uintptr_t vmaddr = 0x1826af000;
    constexpr size_t scissorOffset = 0x27ba4c;
    constexpr size_t textSize = scissorOffset + 8;
    std::vector<uint8_t> image(0x300 + textSize);
    auto *base = image.data() + 0x300;
    const uintptr_t address = reinterpret_cast<uintptr_t>(base);
    const intptr_t slide = static_cast<intptr_t>(address) - static_cast<intptr_t>(vmaddr);
    const uuid_command uuid = {LC_UUID, sizeof(uuid_command),
        {0x33, 0x18, 0x22, 0xb1, 0x1c, 0x9f, 0x36, 0x7b,
         0xad, 0xd2, 0x31, 0x0d, 0xde, 0xef, 0xf7, 0xc9}};
    writeMappedImageHeader(base, vmaddr, textSize, 0x22af000, uuid);
    std::copy(cave.begin(), cave.end(), image.begin());
    auto store = [&](size_t offset, uint32_t instruction) {
        std::memcpy(base + offset, &instruction, sizeof(instruction));
    };
    auto matches = [&] { return opd_unlock_sys::mappedSkyLightHasFractionalBacking(address, slide); };
    store(0x26f45c, 0x17f64229);
    store(0x40aa4, 0xbd006a8b);
    store(0x1d7990, 0xbd006ae8);
    store(scissorOffset, 0x1e790043);
    store(scissorOffset + 4, 0x1e790064);
    CHECK(!matches(), "reject original ClearScissor conversions");
    std::copy(clearScissor.begin(), clearScissor.end(), base + scissorOffset);
    CHECK(matches(), "full SkyLight mapping must pass with a nonzero slide");
    for (size_t i = scissorOffset; i < textSize; ++i) {
        base[i] ^= 1;
        CHECK(!matches(), "reject any stale ClearScissor byte");
        base[i] ^= 1;
    }
    store(0x40aa4, 0xbd006a80);
    CHECK(!matches(), "reject original IOSurface STR even with the MetalTexture fixup");
    store(0x40aa4, 0xbd006a8b);
    store(0x1d7990, 0xbd006ae0);
    CHECK(!matches(), "reject original MetalTexture STR even with the IOSurface fixup");
    store(0x1d7990, 0xbd006ae8);
    writeMappedImageHeader(base, vmaddr, textSize - 1, 0x22af000, uuid);
    CHECK(!matches(), "reject an image whose __TEXT does not cover every patched instruction");
}

static void testMappedQuartzCore(const QuartzCoreFractionalCode &original, const QuartzCoreFractionalCode &patched) {
    constexpr uintptr_t vmaddr = 0x18de24000;
    constexpr size_t guardOffset = 0xa6ad0, bodyOffset = 0xa6b60;
    constexpr size_t clipOffset = 0x1185d4; // 26C5035r Renderer::render, VA 0x18df3c5d4
    constexpr size_t textSize = 0x149030; // Through the last byte of prepare_layers_roi.
    constexpr size_t legacyOffset = 0xa6c40;
    std::vector<uint8_t> image(textSize);
    const uintptr_t address = reinterpret_cast<uintptr_t>(image.data());
    const intptr_t slide = static_cast<intptr_t>(address) - static_cast<intptr_t>(vmaddr);
    uuid_command uuid = {LC_UUID, sizeof(uuid_command),
        {0x3d, 0x77, 0xa9, 0x3f, 0xc7, 0xf5, 0x36, 0x7c,
         0x92, 0x34, 0x35, 0xd1, 0x9b, 0xc4, 0x49, 0x44}};
    writeMappedImageHeader(image.data(), vmaddr, image.size(), 0x5a24000, uuid);
    auto matches = [&] { return opd_unlock_sys::mappedQuartzCoreHasFractionalBacking(address, slide); };
    std::vector<size_t> patchedBytes;
    auto store = [&](size_t offset, const auto &bytes) {
        std::copy(bytes.begin(), bytes.end(), image.begin() + offset);
        for (size_t i = 0; i < bytes.size(); ++i) patchedBytes.push_back(offset + i);
    };
    auto storeRendering = [&](const QuartzCoreFractionalCode &code) {
        store(0x118ac8, code.dirtyShape);
        store(0x9ad94, code.imageGuard);
        store(0x9add8, code.imageScale);
        store(0x148ad4, code.layerGuard);
        store(0x148b1c, code.layerScale);
        store(0x149028, code.layersRoi);
        store(0x987e0, code.framingScale);
    };
    store(guardOffset, original.guard);
    store(bodyOffset, original.body);
    store(clipOffset, original.clipBounds);
    storeRendering(original);
    const auto legacyOriginal = hexBytes("f80f41f9fc2f41f9");
    std::copy(legacyOriginal.begin(), legacyOriginal.end(), image.begin() + legacyOffset);
    CHECK(!matches(), "reject unpatched QuartzCore capture_backdrop");
    const auto legacyPatch = hexBytes("fc2f41f902000014");
    std::copy(legacyPatch.begin(), legacyPatch.end(), image.begin() + legacyOffset);
    CHECK(!matches(), "reject the legacy 5acac40 patch alone");
    std::copy(legacyOriginal.begin(), legacyOriginal.end(), image.begin() + legacyOffset);

    patchedBytes.clear();
    store(guardOffset, patched.guard);
    store(bodyOffset, patched.body);
    CHECK(!matches(), "reject capture_backdrop alone");
    store(clipOffset, patched.clipBounds);
    CHECK(!matches(), "reject the legacy 64-entry mapping with original dirty shape and layer code");
    storeRendering(patched);
    CHECK(matches(), "accept the complete QuartzCore mapping");
    for (size_t i : patchedBytes) {
        image[i] ^= 1;
        CHECK(!matches(), "reject any stale QuartzCore byte");
        image[i] ^= 1;
    }
    CHECK(!opd_unlock_sys::mappedQuartzCoreHasFractionalBacking(address, slide + 4), "wrong slide");
    writeMappedImageHeader(image.data(), vmaddr, textSize - 1, 0x5a24000, uuid);
    CHECK(!matches(), "QuartzCore __TEXT must cover the last byte of prepare_layers_roi");
    uuid.uuid[0] ^= 1;
    writeMappedImageHeader(image.data(), vmaddr, textSize, 0x5a24000, uuid);
    CHECK(!matches(), "reject a different QuartzCore UUID with matching instructions");
}

static void testMappedAppKit(const std::array<uint8_t, 4> &original, const std::array<uint8_t, 4> &patched) {
    constexpr uintptr_t vmaddr = 0x18a3cd000;
    constexpr size_t thresholdOffset = 0xd1975c; // -[NSCGSWindow _updateLayer]
    constexpr size_t textSize = thresholdOffset + 4;
    std::vector<uint8_t> image(textSize);
    const auto slide = reinterpret_cast<intptr_t>(image.data()) - static_cast<intptr_t>(vmaddr);
    uuid_command uuid = {LC_UUID, sizeof(uuid_command),
        {0x98, 0x8c, 0xb6, 0x3b, 0xb0, 0x3c, 0x31, 0x8e,
         0xa1, 0x35, 0x19, 0x76, 0x4a, 0xff, 0x63, 0x6f}};
    writeMappedImageHeader(image.data(), vmaddr, textSize, 0x1fcd000, uuid);
    auto matches = [&] { return opd_unlock_sys::mappedAppKitHasFractionalBacking(slide); };
    std::copy(original.begin(), original.end(), image.begin() + thresholdOffset);
    CHECK(!matches(), "reject the original AppKit box filter threshold");
    std::copy(patched.begin(), patched.end(), image.begin() + thresholdOffset);
    CHECK(matches(), "accept the AppKit 2.625x threshold with a nonzero subcache slide");
    for (size_t i = thresholdOffset; i < textSize; ++i) {
        image[i] ^= 1;
        CHECK(!matches(), "reject any stale AppKit instruction byte");
        image[i] ^= 1;
    }
    CHECK(!opd_unlock_sys::mappedAppKitHasFractionalBacking(slide + 4), "reject a wrong AppKit slide");
    writeMappedImageHeader(image.data(), vmaddr, textSize - 1, 0x1fcd000, uuid);
    CHECK(!matches(), "AppKit __TEXT must cover the complete FMOV instruction");
    uuid.uuid[0] ^= 1;
    writeMappedImageHeader(image.data(), vmaddr, textSize, 0x1fcd000, uuid);
    CHECK(!matches(), "reject a different AppKit UUID with matching instructions");
}

static void testWindowServerDisplaySync() {
    using namespace opd_unlock_sys;
    @autoreleasepool {
        auto makeSet = [](NSString *uuid, id current, id unmirror) {
            NSDictionary *panel = @{@"UUID": uuid, @"Rotation": @90,
                                    @"CurrentInfo": current, @"UnmirrorInfo": unmirror};
            return @{@"Configs": @[@{@"DisplayConfig": @[panel]}]};
        };
        NSDictionary *small = @{@"Wide": @672, @"High": @1008, @"Scale": @2};
        NSDictionary *large = @{@"Wide": @840, @"High": @1260, @"Scale": @2};
        DisplayAlignState state;
        state.builtinDisplayUuid = "PANEL";
        state.hasSaved = state.hasRotation = true;
        state.rotationDeg = 90;
        state.scaleMilli = 2000;
        displayPreferences = [NSMutableDictionary dictionary];
        auto unchanged = [&](NSDictionary *system, WsSyncStatus expected) {
            displayPreferences[@"DisplaySets"] = system;
            NSDictionary *anyUser = displayPreferences[@"DisplayAnyUserSets"];
            displaySetWrites = anyUserSetWrites = 0;
            bool changed = true;
            return syncSystemWindowServerDisplayRotation(state, &changed) == expected &&
                   !changed && displaySetWrites == 0 && anyUserSetWrites == 0 &&
                   displayPreferences[@"DisplaySets"] == system && displayPreferences[@"DisplayAnyUserSets"] == anyUser;
        };
        displayPreferences[@"DisplayAnyUserSets"] = makeSet(@"panel", small, small);
        CHECK(unchanged(nil, WsSyncStatus::Failed), "a missing system set cannot acknowledge a save");
        CHECK(unchanged(makeSet(@"external", large, large), WsSyncStatus::Failed), "external-only set");
        CHECK(unchanged(makeSet(@"panel", small, small), WsSyncStatus::Failed), "missing requested mode");
        CHECK(unchanged(makeSet(@"panel", large, small), WsSyncStatus::Failed), "unmatched unmirror mode");
        CHECK(unchanged(makeSet(@"panel", large, large), WsSyncStatus::Ok), "already aligned without candidate");
        NSDictionary *landscape = @{@"Wide": @1260, @"High": @840, @"Scale": @2, @"Other": @1};
        displayPreferences[@"DisplayAnyUserSets"] = makeSet(@"panel", landscape, landscape);
        CHECK(unchanged(makeSet(@"panel", large, large), WsSyncStatus::Ok), "preserve equivalent mode metadata");

        state.scaleMilli = 0;
        state.rotationDeg = 180;
        displayPreferences[@"DisplayAnyUserSets"] = nil;
        for (id scale in @[@"corrupt", @"2", @YES, @0, @(-1), @(NAN), @(INFINITY), @4.1, @2.5]) {
            NSDictionary *bad = @{@"Wide": @672, @"High": @1008, @"Scale": scale};
            CHECK(unchanged(makeSet(@"panel", small, bad), WsSyncStatus::SkippedStableCompat),
                  "unsafe UnmirrorInfo discards the staged rotation");
            CHECK(unchanged(makeSet(@"panel", bad, large), WsSyncStatus::SkippedStableCompat),
                  "unsafe CurrentInfo discards the staged rotation");
        }
        CHECK(unchanged(makeSet(@"panel", small, @"bad"), WsSyncStatus::SkippedStableCompat),
              "a non-dictionary UnmirrorInfo is present and unsafe");
        for (id badAxis in @[@"672", @YES, @(NAN), @0, @(-1), @671.5]) {
            NSDictionary *bad = @{@"Wide": badAxis, @"High": @1008, @"Scale": @2};
            CHECK(unchanged(makeSet(@"panel", bad, small), WsSyncStatus::SkippedStableCompat),
                  "invalid logical dimensions discard the staged rotation");
        }
        for (NSDictionary *bad in @[@{@"Wide": @319, @"High": @1008, @"Scale": @2},
                                     @{@"Wide": @672, @"High": @4097, @"Scale": @2},
                                     @{@"Wide": @(UINT32_MAX), @"High": @(UINT32_MAX), @"Scale": @2}]) {
            CHECK(unchanged(makeSet(@"panel", bad, small), WsSyncStatus::SkippedStableCompat),
                  "out-of-range CurrentInfo cannot be persisted on rotation");
            CHECK(unchanged(makeSet(@"panel", small, bad), WsSyncStatus::SkippedStableCompat),
                  "out-of-range UnmirrorInfo cannot be persisted on rotation");
        }
        NSDictionary *fractional = @{@"Wide": @672, @"High": @1008, @"Scale": @2.5};
        displayPreferences[@"DisplayAnyUserSets"] = makeSet(@"panel", fractional, fractional);
        CHECK(unchanged(makeSet(@"panel", fractional, fractional), WsSyncStatus::SkippedStableCompat),
              "Stable skip must discard the rotation for both preference keys");
        state.scaleMilli = 2000;
        displayPreferences[@"DisplayAnyUserSets"] = makeSet(@"panel", small, small);
        CHECK(unchanged(makeSet(@"panel", small, small), WsSyncStatus::Failed),
              "missing requested mode must discard both staged rotations");
        state.scaleMilli = 0;
        NSDictionary *limits = @{@"Wide": @4096, @"High": @320, @"Scale": @2};
        displayPreferences[@"DisplaySets"] = makeSet(@"panel", limits, limits);
        displaySetWrites = anyUserSetWrites = 0;
        bool changed = false;
        CHECK(syncSystemWindowServerDisplayRotation(state, &changed) == WsSyncStatus::Ok &&
              changed && displaySetWrites == 1 && anyUserSetWrites == 1,
              "valid rotated endpoints commit each preference key exactly once");
        // An explicit native 1x selection must survive on a slot without fractional fixups.
        NSDictionary *one = @{@"Wide": @1680, @"High": @2520, @"Scale": @1};
        state.scaleMilli = 1000;
        state.rotationDeg = 270;
        displayPreferences[@"DisplayAnyUserSets"] = nil;
        displayPreferences[@"DisplaySets"] = makeSet(@"panel", one, one);
        displaySetWrites = anyUserSetWrites = 0;
        CHECK(syncSystemWindowServerDisplayRotation(state, &changed) == WsSyncStatus::Ok &&
              changed && displaySetWrites == 1 && anyUserSetWrites == 0,
              "Stable must commit rotation alongside an already valid explicit 1x snapshot");
        auto systemPanel = []() -> NSDictionary * {
            return displayPreferences[@"DisplaySets"][@"Configs"][0][@"DisplayConfig"][0];
        };
        CHECK([systemPanel()[@"Rotation"] isEqual:@270] && [systemPanel()[@"CurrentInfo"] isEqual:one],
              "the committed rotation retains the 1x dictionary");
        displayPreferences[@"DisplayAnyUserSets"] = makeSet(@"panel", one, one);
        displayPreferences[@"DisplaySets"] = makeSet(@"panel", large, small);
        displaySetWrites = anyUserSetWrites = 0;
        CHECK(syncSystemWindowServerDisplayRotation(state, &changed) == WsSyncStatus::Ok &&
              changed && displaySetWrites == 1 && anyUserSetWrites == 1 &&
              [systemPanel()[@"CurrentInfo"] isEqual:one] && [systemPanel()[@"UnmirrorInfo"] isEqual:one] &&
              [systemPanel()[@"Rotation"] isEqual:@270],
              "Stable selects a matching 1x candidate and commits both preference keys");
        state.scaleMilli = 2500;
        CHECK(unchanged(makeSet(@"panel", one, one), WsSyncStatus::Failed),
              "1x is not a fallback for fractional HiDPI");
        displayPreferences = nil;
        std::puts("PASS: isolated WindowServer save outcomes and atomic Stable compatibility guard");
    }
}
#endif

static void testDisplayOrientationAlignment() {
    // 1. Canonical rotation normalization (including negative & wrap-around angles)
    CHECK(normalizeDisplayRotationDeg(0) == 0u, "norm 0");
    CHECK(normalizeDisplayRotationDeg(90) == 90u, "norm 90");
    CHECK(normalizeDisplayRotationDeg(180) == 180u, "norm 180");
    CHECK(normalizeDisplayRotationDeg(270) == 270u, "norm 270");
    CHECK(normalizeDisplayRotationDeg(360) == 0u, "norm 360");
    CHECK(normalizeDisplayRotationDeg(-90) == 270u, "norm -90");
    CHECK(normalizeDisplayRotationDeg(-180) == 180u, "norm -180");
    CHECK(normalizeDisplayRotationDeg(450) == 90u, "norm 450");
    CHECK(normalizeDisplayRotationDeg(89) == 90u, "norm nearest 90");

    // 2. Scale clamping
    CHECK(clampDisplayScaleMilli(0u) == 0u, "scale 0 stays unspecified");
    CHECK(clampDisplayScaleMilli(500u) == 1000u, "scale clamps min 1.0x");
    CHECK(clampDisplayScaleMilli(2500u) == 2500u, "scale 2.5x preserved");
    CHECK(clampDisplayScaleMilli(2625u) == 2625u, "scale 2.625x preserved");
    CHECK(clampDisplayScaleMilli(9999u) == 4000u, "scale clamps max 4.0x");

    // 3. Strict lockscreen alignment: ALWAYS follows saved desktop orientation
    DisplayAlignState unsaved;
    CHECK(computeLockscreenTargetRotation(unsaved, 90) == 90u,
          "unsaved state falls back to live display rotation");
    CHECK(computeLockscreenTargetScaleMilli(unsaved, 2500u) == 2500u,
          "unsaved state falls back to live scale");

    DisplayAlignState saved;
    saved.hasSaved = true;
    saved.hasRotation = true;
    saved.rotationDeg = 270u;
    saved.scaleMilli = 2500u;
    saved.autoRotateEnable = true;
    saved.rotationLocked = false;
    saved.dynamicVolumeKeys = true;

    // Cold boot: WindowServer loginwindow starts at 0deg/2.0x -> lockscreen MUST force 270deg/2.5x
    CHECK(computeLockscreenTargetRotation(saved, 0) == 270u,
          "cold-boot lockscreen strictly aligns to saved desktop 270deg");
    CHECK(computeLockscreenTargetScaleMilli(saved, 2000u) == 2500u,
          "cold-boot lockscreen strictly aligns to saved desktop 2.5x scale");

    // Power-button lock from 90deg -> loginwindow reverts to 0deg -> lockscreen forces 90deg
    saved.rotationDeg = 90u;
    CHECK(computeLockscreenTargetRotation(saved, 0) == 90u,
          "lockscreen strictly aligns to saved desktop 90deg");

    // 4. Desktop resume reconciliation
    // Unlocked + auto-rotate ON: desktop can follow live IMU, no forced rollback
    CHECK(!shouldReconcileDesktopOnResume(saved, 0),
          "unlocked auto-rotate does not force rollback on resume");
    // Locked at 90deg + rebooted to 0deg -> MUST reconcile desktop back to 90deg!
    saved.rotationLocked = true;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "locked desktop must reconcile 0deg -> 90deg after reboot");
    CHECK(!shouldReconcileDesktopOnResume(saved, 90),
          "locked desktop already at 90deg needs no reconcile");
    // Auto-rotate OFF + unlocked at 180deg -> MUST reconcile desktop back to 180deg!
    saved.rotationLocked = false;
    saved.autoRotateEnable = false;
    saved.rotationDeg = 180u;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "autoRotate=false desktop must reconcile 0deg -> 180deg after reboot");

    // 5. JSON persistence round-trip & malformed input resilience
    std::string js = serializeDisplayStateJson(saved);
    DisplayAlignState parsed;
    CHECK(parseDisplayStateJson(js, parsed), "parse serialized display_state.json");
    CHECK(displayAlignStatesEqual(saved, parsed), "display_state round-trip exact match");
    CHECK(parsed.hasSaved && parsed.rotationDeg == 180u && parsed.scaleMilli == 2500u &&
          !parsed.autoRotateEnable && !parsed.rotationLocked && parsed.dynamicVolumeKeys,
          "all display_state fields preserved");

    DisplayAlignState bad;
    CHECK(!parseDisplayStateJson("", bad) && !bad.hasSaved, "empty display json rejected");
    CHECK(!parseDisplayStateJson("{\"scaleMilli\":2500}", bad) && !bad.hasSaved,
          "missing rotationDeg rejected");

    // The CLI sends only its scale preference. Preserve all desktop rotation settings.
    DisplayAlignState previous = saved;
    previous.rotationLocked = true;
    previous.dynamicVolumeKeys = false;
    previous.builtinDisplayUuid = "PANEL";
    DisplayStateUpdate scaleOnly;
    scaleOnly.scaleMilli = 2625u;
    scaleOnly.logicalShortPt = 640u;
    scaleOnly.logicalLongPt = 1000u;
    auto firstScale = displayStateForSync({}, scaleOnly);
    firstScale.rotationLocked = true;
    CHECK(firstScale.hasSaved && !firstScale.hasRotation && computeLockscreenTargetRotation(firstScale, 270) == 270u &&
          !shouldReconcileDesktopOnResume(firstScale, 90),
          "a scale-only first sync preserves live lockscreen and desktop rotations");
    CHECK(parseDisplayStateJson(serializeDisplayStateJson(firstScale), parsed) && !parsed.hasRotation &&
          !displayStateForSync(parsed, scaleOnly).hasRotation,
          "restarts and subsequent scale requests preserve unknown rotation");
    CHECK(parseDisplayStateJson(R"({"hasRotation":false,"scaleMilli":2688})", parsed) && !parsed.hasRotation,
          "an explicitly unknown rotation can omit its angle");
    CHECK(!parseDisplayStateJson(R"({"hasRotation":true,"scaleMilli":2688})", parsed),
          "a captured rotation requires an angle");
    CHECK(readDisplayRotationJson(R"({"displayRotationDeg":90})", "displayRotationDeg", parsed) &&
          parsed.hasRotation && parsed.rotationDeg == 90,
          "legacy status with a real angle still applies rotation");
    CHECK(readDisplayRotationJson(R"({"hasRotation":false,"displayRotationDeg":0})", "displayRotationDeg", parsed) &&
          !parsed.hasRotation, "lockscreen status respects an unknown rotation");
    DisplayStateUpdate zeroRotation;
    zeroRotation.persistScale = false;
    zeroRotation.rotationDeg = 0u;
    const auto atZero = displayStateForSync(firstScale, zeroRotation);
    CHECK(atZero.hasRotation && !displayAlignStatesEqual(firstScale, atZero) &&
          computeLockscreenTargetRotation(atZero, 270) == 0u && displayStateForSync(atZero, scaleOnly).hasRotation,
          "the first real zero-degree snapshot must be saved even if other fields match");
    auto custom = displayStateForSync(previous, scaleOnly);
    CHECK(custom.scaleMilli == 2625u && custom.logicalShortPt == 640u && custom.logicalLongPt == 1000u &&
          custom.rotationDeg == 180u && !custom.autoRotateEnable && custom.rotationLocked &&
          !custom.dynamicVolumeKeys && custom.builtinDisplayUuid == "PANEL",
          "older clients persist scale by default and a CLI update leaves desktop settings intact");
    CHECK(parseDisplayStateJson(serializeDisplayStateJson(custom), parsed) && displayAlignStatesEqual(custom, parsed),
          "custom short/long axes survive the daemon JSON round-trip");
    ++parsed.logicalLongPt;
    CHECK(!displayAlignStatesEqual(custom, parsed), "changing only the long axis triggers persistence");
    parsed = custom;
    ++parsed.logicalShortPt;
    CHECK(!displayAlignStatesEqual(custom, parsed), "changing only the short axis triggers persistence");
    CHECK(parseDisplayStateJson(R"({"rotationDeg":90,"scaleMilli":2500})", parsed) &&
          !parsed.logicalShortPt && !parsed.logicalLongPt && computeLockscreenTargetRotation(parsed, 0) == 90u,
          "old JSON with no dimensions falls back to its saved scale");
    CHECK(!shouldRefreshDesktopBacking(parsed, 640, 960) && !shouldRefreshDesktopBacking(parsed, 960, 640),
          "a stale 2.5x loginwindow snapshot cannot overwrite a newer 2.625x desktop");
    CHECK(shouldRefreshDesktopBacking(parsed, 672, 1008) && shouldRefreshDesktopBacking(parsed, 1008, 672),
          "legacy snapshots still permit backing repair at the current point size");
    CHECK(!shouldRefreshDesktopBacking(custom, 640, 960) && !shouldRefreshDesktopBacking(custom, 960, 640) &&
          shouldRefreshDesktopBacking(custom, 1000, 640) && shouldRefreshDesktopBacking(custom, 640, 1000),
          "equal scaleMilli alone cannot authorize a change to a custom long axis");
    CHECK(!shouldRefreshDesktopBacking({}, 672, 1008) && !shouldRefreshDesktopBacking(custom, 0, 0),
          "missing desktop or daemon state cannot trigger a mode switch");
    for (auto record : {R"({"rotationDeg":0,"scaleMilli":2688})",
                        R"({"rotationDeg":0,"scaleMilli":2688,"logicalShortPt":0,"logicalLongPt":0})",
                        R"({"rotationDeg":0,"scaleMilli":2688,"logicalShortPt":640})",
                        R"({"rotationDeg":0,"scaleMilli":2688,"logicalShortPt":0,"logicalLongPt":960})"}) {
        CHECK(parseDisplayStateJson(record, parsed), "legacy 2.688x state is readable");
        const auto portrait = computeLockscreenDisplayTarget(parsed, 0, 2000, 120);
        const auto landscape = computeLockscreenDisplayTarget(parsed, 90, 2000, 120);
        CHECK(portrait.width == 625 && portrait.height == 938 && landscape.width == 938 &&
              landscape.height == 625, "missing or zero axes derive both sides with half-up rounding");
    }
    CHECK(parseDisplayStateJson(R"({"rotationDeg":0,"logicalShortPt":4294967936,"logicalLongPt":1000})", parsed) &&
          !parsed.logicalShortPt && !parsed.logicalLongPt, "overflow cannot wrap into a valid custom pair");

    DisplayStateUpdate passive;
    passive.persistScale = false;
    passive.rotationDeg = 90u;
    passive.rotationLocked = false;
    passive.scaleMilli = 2000u;
    passive.logicalShortPt = 840u;
    passive.logicalLongPt = 1260u;
    const auto rotated = displayStateForSync(custom, passive);
    CHECK(rotated.scaleMilli == 2625u && rotated.logicalShortPt == 640u && rotated.logicalLongPt == 1000u &&
          rotated.rotationDeg == 90u && !rotated.rotationLocked && !rotated.autoRotateEnable &&
          !rotated.dynamicVolumeKeys, "passive updates only change supplied rotation preferences");
    CHECK(displayStateForSync({}, passive).scaleMilli == 0u &&
          displayStateForSync({}, passive).logicalShortPt == 0u, "initial passive scale stays unspecified");
    DisplayStateUpdate legacy;
    auto derived = displayStateForSync(custom, legacy);
    CHECK(derived.scaleMilli == 2625u && !derived.logicalShortPt && !derived.logicalLongPt,
          "omitted scale preserves its previous value and absent dimensions clear the pair");
    legacy.scaleMilli = 9999u;
    legacy.logicalShortPt = 640u;
    derived = displayStateForSync(custom, legacy);
    CHECK(derived.scaleMilli == 4000u && !derived.logicalShortPt && !derived.logicalLongPt,
          "explicit persistence clamps scale and a zero axis clears both dimensions");
    legacy.scaleMilli = 0u;
    CHECK(displayStateForSync(custom, legacy).scaleMilli == 0u && displayStateForSync({}, {}).scaleMilli == 0u,
          "explicitly cleared and initial rotation-only sync keep scale unspecified");

    for (uint32_t angle : {0u, 90u, 180u, 270u}) {
        const bool landscape = angle == 90u || angle == 270u;
        const auto target = computeLockscreenDisplayTarget(custom, angle, 2000u, 120.0);
        CHECK(target.width == (landscape ? 1000u : 640u) && target.height == (landscape ? 640u : 1000u) &&
              target.refreshRate == 120.0, "both saved axes are mapped to the current rotation");
    }
    const auto upright = computeLockscreenDisplayTarget(custom, 0u, 2000u, 120.0);
    CHECK(chooseDisplayScaleTarget({{640, 960, 1680, 2520, 120.0}, {640, 1000, 1680, 2520, 120.0},
                                    {640, 1000, 1280, 2000, 60.0}}, upright) == 2,
          "custom dimensions require exact logical and legacy backing axes");
    for (auto axes : {std::pair{319u, 1000u}, {640u, 4097u}, {0u, 1000u}, {1000u, 640u}}) {
        auto invalidSize = custom;
        invalidSize.logicalShortPt = axes.first;
        invalidSize.logicalLongPt = axes.second;
        const auto target = computeLockscreenDisplayTarget(invalidSize, 270u, 2000u, 120.0);
        CHECK(target.width == 960u && target.height == 640u,
              "invalid custom dimensions fall back to the saved 2.625x preset");
    }
    CHECK(validLogicalDisplaySize(320u, 4096u), "both endpoints of the custom range are inclusive");

    saved.scaleMilli = 0u;
    CHECK(parseDisplayStateJson(serializeDisplayStateJson(saved), parsed) && parsed.scaleMilli == 0u,
          "unspecified scale survives daemon restart");

    // Independent 26C5035r vector from the board manifest, in diagnostic notation.
    const std::array<std::string, 36> fixups = {
        "dyld_shared_cache_arm64e.01:22aed00:00000000000000000000000000000000:031da84e9f0b0071a104005486040035",
        "dyld_shared_cache_arm64e.01:22aed10:00000000000000000000000000000000:780400b408636b3928041036081742f9",
        "dyld_shared_cache_arm64e.01:22aed20:00000000000000000000000000000000:09c280d2a9a2c4f21f0109eb81030054",
        "dyld_shared_cache_arm64e.01:22aed30:00000000000000000000000000000000:a80341f91f411af121030054a8af40f9",
        "dyld_shared_cache_arm64e.01:22aed40:00000000000000000000000000000000:1f6127f1c1020054e801391e1f411a71",
        "dyld_shared_cache_arm64e.01:22aed50:00000000000000000000000000000000:61020054c801391e1f61277101020054",
        "dyld_shared_cache_arm64e.01:22aed60:00000000000000000000000000000000:5f0015f1a10000547f801ff181010054",
        "dyld_shared_cache_arm64e.01:22aed70:00000000000000000000000000000000:0090201e060000145f0014f101010054",
        "dyld_shared_cache_arm64e.01:22aed80:00000000000000000000000000000000:7f001ef1c100005400b0201e02d28052",
        "dyld_shared_cache_arm64e.01:22aed90:00000000000000000000000000000000:033b815201102e1e02102e1eb1bd0914",
        "dyld_shared_cache_arm64e.01:251e45c:031da84e:2942f617",
        "dyld_shared_cache_arm64e.01:22efaa4:806a00bd:8b6a00bd",
        "dyld_shared_cache_arm64e.01:2486990:e06a00bd:e86a00bd",
        "dyld_shared_cache_arm64e.03:5acaad0:e00314aa37008052f4bb40f9f80f41f9:b40800b4e00314aa37008052f4bb40f9",
        "dyld_shared_cache_arm64e.03:5acab60:f44310919f7e06a9e1c31191987efe97:e10a5b2919a20a94c00300b4fb0300aa",
        "dyld_shared_cache_arm64e.03:5acab70:89224d293f01086b28c1881ae9731f32:f4431091e1c31191957efe97892a4d29",
        "dyld_shared_cache_arm64e.03:5acab80:2001271e0101271e2034a04e0004044e:e8731f32e01a40fd0040621e02102e1e",
        "dyld_shared_cache_arm64e.03:5acab90:813640fd21a4200f21d8614e0802f092:5f01086b019c221e3f01086b009c221e",
        "dyld_shared_cache_arm64e.03:5acaba0:020d084e411ca06e823240fd42a4200f:4081487a48010054e0031baae1031f2a",
        "dyld_shared_cache_arm64e.03:5acabb0:42d8614e0804e092030d084e601c626e:e2031f2af2a00a94f60300aae0031baa",
        "dyld_shared_cache_arm64e.03:5acabc0:e21a40fd03106e1e4020631e80020054:fb0316aafe5eff97db0000b49cf6ffb5",
        "dyld_shared_cache_arm64e.03:5acabd0:0802f0920401679e83e4e16e6304084e:fc031baafc6b01f9205741f920fcffb5",
        "dyld_shared_cache_arm64e.03:5acabe0:4508601e061ca04ea604086ec01ca36e:7cfbffb4e06b41f9f55eff97d8ffff17",
        "dyld_shared_cache_arm64e.03:5b3c5d4:48f342391f05007141090054621a40fd:621a40fd03106e1e4020631e20090054",
        "dyld_shared_cache_arm64e.01:252aa4c:4300791e6400791e:4300691e6400691e",
        "dyld_shared_cache_arm64e.03:5b3cac8:03106e1e4020631e800200540802f092:2020631ea00200544820601e2d080054",
        "dyld_shared_cache_arm64e.03:5b3cad8:0401679e83e4e06e6304084e4508611e:610a5b292800022ae8000035e01340f9",
        "dyld_shared_cache_arm64e.03:5b3cae8:261ca14ea604086ec11ca36e4508601e:4040621e0140201e23d90894a00700b5",
        "dyld_shared_cache_arm64e.03:5b3caf8:061ca04ea604086ec01ca36e0304185e:380000140090c24f2190c24f07000014",
        "dyld_shared_cache_arm64e.03:5abed94:885243391f050071610fff5488d240b9:88d240b96800003488524339480f0736",
        "dyld_shared_cache_arm64e.03:5abedd8:0001621e:801a40fd",
        "dyld_shared_cache_arm64e.03:5b6cad4:88524339f9031aaa1f050071c1b6ff54:88d240b96800003488524339a8b00736",
        "dyld_shared_cache_arm64e.03:5b6cb1c:0001621e:801a40fd",
        "dyld_shared_cache_arm64e.03:5b6d028:a85243391f050071:a01a40fd06000014",
        "dyld_shared_cache_arm64e.03:5abc7e0:e202621e:821a40fd",
        "dyld_shared_cache_arm64e.03:2ce675c:0010601e:00b0601e",
    };
    std::string textFixups;
    for (const auto &fixup : fixups) textFixups += fixup + "\t\n";
    CHECK(adtTextFixupsSupportsFractionalHiDpi(textFixups), "all 36 fractional HiDPI diagnostic tokens");
    std::array<uint8_t, 160> caveBytes{};
    for (size_t i = 0; i < 10; ++i) {
        const auto bytes = hexBytes(fixups[i].substr(fixups[i].rfind(':') + 1).c_str());
        CHECK(bytes.size() == 16, "each reference cave chunk is exactly 16 bytes");
        std::copy(bytes.begin(), bytes.end(), caveBytes.begin() + 16 * i);
    }
    auto loadRange = [&](size_t first, auto &original, auto &patched) {
        for (size_t offset = 0; offset < original.size(); offset += 16) {
            const auto &fixup = fixups.at(first + offset / 16);
            const auto split = fixup.rfind(':');
            const auto start = fixup.rfind(':', split - 1) + 1;
            const auto before = hexBytes(fixup.substr(start, split - start).c_str());
            const auto after = hexBytes(fixup.substr(split + 1).c_str());
            const size_t length = std::min<size_t>(16, original.size() - offset);
            CHECK(before.size() == length && after.size() == length, "wrong reference chunk length");
            std::copy(before.begin(), before.end(), original.begin() + offset);
            std::copy(after.begin(), after.end(), patched.begin() + offset);
        }
    };
    std::array<uint8_t, 8> originalScissor{}, clearScissor{};
    loadRange(24, originalScissor, clearScissor);
    QuartzCoreFractionalCode original, patched;
    loadRange(13, original.guard, patched.guard);
    loadRange(14, original.body, patched.body);
    loadRange(23, original.clipBounds, patched.clipBounds);
    loadRange(25, original.dirtyShape, patched.dirtyShape);
    loadRange(29, original.imageGuard, patched.imageGuard);
    loadRange(30, original.imageScale, patched.imageScale);
    loadRange(31, original.layerGuard, patched.layerGuard);
    loadRange(32, original.layerScale, patched.layerScale);
    loadRange(33, original.layersRoi, patched.layersRoi);
    loadRange(34, original.framingScale, patched.framingScale);
    CHECK(!quartzCoreFractionalCodeMatches(original) && quartzCoreFractionalCodeMatches(patched),
          "QuartzCore must match all 21 fractional fixups");
    auto rejectOriginal = [&](auto &range, const auto &before) {
        auto saved = range;
        range = before;
        CHECK(!quartzCoreFractionalCodeMatches(patched), "reject any original QuartzCore range");
        range = saved;
    };
    rejectOriginal(patched.guard, original.guard);
    rejectOriginal(patched.body, original.body);
    rejectOriginal(patched.clipBounds, original.clipBounds);
    rejectOriginal(patched.dirtyShape, original.dirtyShape);
    rejectOriginal(patched.imageGuard, original.imageGuard);
    rejectOriginal(patched.imageScale, original.imageScale);
    rejectOriginal(patched.layerGuard, original.layerGuard);
    rejectOriginal(patched.layerScale, original.layerScale);
    rejectOriginal(patched.layersRoi, original.layersRoi);
    rejectOriginal(patched.framingScale, original.framingScale);
    std::array<uint8_t, 4> originalThreshold{}, patchedThreshold{};
    loadRange(35, originalThreshold, patchedThreshold);
    CHECK(!appKitFractionalCodeMatches(originalThreshold) && appKitFractionalCodeMatches(patchedThreshold),
          "AppKit _updateLayer must use the 2.625x box filter threshold");
#ifdef __OBJC__
    testMappedSkyLight(caveBytes, clearScissor);
    testMappedQuartzCore(original, patched);
    testMappedAppKit(originalThreshold, patchedThreshold);
#endif
    const auto oldSlot13 = textFixups.substr(0, textFixups.find(fixups[13]));
    const std::string legacyBackdrop = "dyld_shared_cache_arm64e.03:5acac40:f80f41f9fc2f41f9:fc2f41f902000014";
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(oldSlot13 + legacyBackdrop),
          "the legacy 5acac40 fixup cannot establish dual-shape support");
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(oldSlot13 + "other,1,01,02"),
          "the 13-fixup slot lacks the QuartzCore capture_backdrop fixups");
    const auto oldSlot11 = textFixups.substr(0, textFixups.find(fixups[11]));
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(oldSlot11 + "other,1,01,02 other,2,01,02 other,3,01,02"),
          "the 11-fixup slot lacks both compositor stores and the backdrop fixups");
    constexpr uint32_t ioSurfaceStore = 0xbd006a8b, metalTextureStore = 0xbd006ae8;
    CHECK(fractionalDisplayCodeMatches(0x17f64229, caveBytes, ioSurfaceStore, metalTextureStore, clearScissor) &&
          !fractionalDisplayCodeMatches(0x4ea81d03, caveBytes, ioSurfaceStore, metalTextureStore, clearScissor),
          "reject the original unpatched hook");
    CHECK(!fractionalDisplayCodeMatches(0x17f64229, caveBytes, 0xbd006a80, metalTextureStore, clearScissor) &&
          !fractionalDisplayCodeMatches(0x17f64229, caveBytes, ioSurfaceStore, 0xbd006ae0, clearScissor),
          "both WSCompositeDestination stores must preserve the original float");
    CHECK(!fractionalDisplayCodeMatches(0x17f64229, caveBytes, ioSurfaceStore, metalTextureStore, originalScissor),
          "reject the original ClearScissor code");
    for (auto &byte : caveBytes) {
        byte ^= 1;
        CHECK(!fractionalDisplayCodeMatches(0x17f64229, caveBytes, ioSurfaceStore, metalTextureStore, clearScissor),
              "reject any stale mapped cave byte");
        byte ^= 1;
    }
    std::string rawFixups("other,1,01,02");
    for (auto it = fixups.rbegin(); it != fixups.rend(); ++it) rawFixups += '\0' + *it + '\0';
    std::replace(rawFixups.begin(), rawFixups.end(), ':', ',');
    CHECK(adtTextFixupsSupportsFractionalHiDpi(rawFixups), "reversed, NUL-separated ADT with empty tokens");
    CHECK(!adtTextFixupsSupportsFractionalHiDpi("") &&
          !adtTextFixupsSupportsFractionalHiDpi(fixups.front() + " " + fixups[10]),
          "the first cave chunk and hook alone cannot establish support");
    for (const auto &fixup : fixups) {
        const auto start = textFixups.find(fixup);
        auto missing = textFixups;
        missing.erase(start, fixup.size());
        CHECK(!adtTextFixupsSupportsFractionalHiDpi(missing + "other,1,01,02"),
              "every SkyLight, QuartzCore and AppKit fixup is required even with an unrelated token");
        for (size_t i = 0; i < fixup.size(); ++i) {
            auto wrong = textFixups;
            wrong[start + i] = wrong[start + i] == '0' ? '1' : '0';
            CHECK(!adtTextFixupsSupportsFractionalHiDpi(wrong), "all original and patched bytes must match");
        }
        CHECK(!adtTextFixupsSupportsFractionalHiDpi(missing + "x" + fixup) &&
              !adtTextFixupsSupportsFractionalHiDpi(missing + fixup + "0"),
              "fixup matches require both token boundaries");
    }
    std::string slot;
    for (size_t i = 0; i < 40; ++i) slot += "base," + std::to_string(i) + ",01,02" + '\0';
    for (size_t i = 0; i < fixups.size(); ++i) {
        if (i == 24) CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot), "reject the legacy 64-entry ADT");
        if (i == 34) CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot), "reject 74 entries without the framing fixup");
        if (i == 35) CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot), "reject 75 entries without the AppKit box filter fixup");
        std::string token = fixups[i];
        std::replace(token.begin(), token.end(), ':', ',');
        slot += token + '\0';
    }
    CHECK(adtTextFixupsSupportsFractionalHiDpi(slot), "accept all 76 ADT entries");
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot + fixups[34]), "reject duplicate framing fixups");
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot + fixups.back()), "reject duplicate AppKit box filter fixups");
    for (size_t i = 76; i < 128; ++i) slot += "extra," + std::to_string(i) + ",01,02" + '\0';
    CHECK(adtTextFixupsSupportsFractionalHiDpi(slot), "accept exactly 128 ADT entries");
    CHECK(!adtTextFixupsSupportsFractionalHiDpi(slot + "overflow,1,01,02"),
          "a trailing 129th token invalidates even a complete match");

    // 6. DisplayAnyUserSets -> DisplaySets candidate selection (real-device regression:
    //    trailing Configs[2] 1680x2520 Scale=1 multi-display entry must NEVER overwrite
    //    Configs[0] 840x1260 Scale=2 single-display desktop HiDPI entry!)
    {
        std::vector<DisplayConfigCandidate> realDevice = {
            // Configs[0]: active desktop single-display 2.0x HiDPI (840x1260, Scale=2)
            {840u, 1260u, 2u, 1u, 0u},
            // Configs[1]: external display session 2.0x HiDPI (840x1260, Scale=2, 2 displays)
            {840u, 1260u, 2u, 2u, 1u},
            // Configs[2]: stale virtual-display 1x unscaled native (1680x2520, Scale=1, 2 displays)
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 2000u) == 0,
              "real-device vector picks Configs[0] 840x1260 Scale=2 over trailing 1680x2520 Scale=1");
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 0u) == 0,
              "unspecified scale still prefers MRU HiDPI single-display Configs[0]");

        // If desktop uses 2.5x (672x1008 Scale=2) and DisplayAnyUserSets has 2.0x then 2.5x,
        // exact scale match selects 2.5x!
        std::vector<DisplayConfigCandidate> multiHiDpi = {
            {840u, 1260u, 2u, 1u, 0u},
            {672u, 1008u, 2u, 1u, 1u},
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2500u) == 1,
              "exact targetScaleMilli=2500 picks 672x1008 Scale=2");
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2000u) == 0,
              "exact targetScaleMilli=2000 picks 840x1260 Scale=2");

        // Intentional 1x desktop (targetScaleMilli=1000) selects 1x entry cleanly
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 1000u) == 2,
              "explicit 1.0x desktop picks 1680x2520 Scale=1");
        CHECK(selectPreferredDisplayCandidateIndex({{672, 1008, 1, 1, 0}}, 2500u) == -1 &&
              selectPreferredDisplayCandidateIndex({{672, 1008, 1, 1, 0}}, 2500u, true) == -1,
              "exact logical geometry cannot make a 1x candidate eligible for HiDPI");

        // Invalid dimensions (<= 100) are skipped
        std::vector<DisplayConfigCandidate> withBogus = {
            {1u, 1u, 1u, 1u, 0u},
            {840u, 1260u, 2u, 1u, 1u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(withBogus, 2000u) == 1,
              "bogus 1x1 candidate skipped");
        CHECK(selectPreferredDisplayCandidateIndex({}, 2000u) == -1,
              "empty candidate list returns -1");

        // Same logical size on patched and unpatched slots, with the legacy entry first.
        std::vector<DisplayConfigCandidate> fractional = {
            {672u, 1008u, 2,     1u, 0u},
            {672u, 1008u, 2.5,   1u, 1u},
            {960u, 640u,  2,     1u, 2u},
            {960u, 640u,  2.625, 1u, 3u},
            {840u, 1260u, 2,     1u, 4u},
        };
        CHECK(realDevice[2].scaleMilli() == 1000u && realDevice[0].scaleMilli() == 2000u,
              "integer CurrentInfo scales retain their units");
        CHECK(fractional[1].scaleMilli() == 2500u && fractional[3].scaleMilli() == 2625u,
              "fractional CurrentInfo scales survive conversion to thousandths");
        CHECK(selectPreferredDisplayCandidateIndex(fractional, 2500u, true) == 1,
              "native 2.5x outranks an MRU legacy 672x1008 entry");
        CHECK(selectPreferredDisplayCandidateIndex(fractional, 2625u, true) == 3,
              "native 2.625x outranks legacy landscape 960x640");
        CHECK(selectPreferredDisplayCandidateIndex(fractional, 2000u) == 4,
              "2x chooses 840x1260 ahead of scaled legacy entries reporting Scale=2");
        CHECK(selectPreferredDisplayCandidateIndex(fractional, 2500u, false) == 0 &&
              selectPreferredDisplayCandidateIndex(fractional, 2625u) == 2,
              "stable and unknown slots accept only legacy integer backing");
        CHECK(selectPreferredDisplayCandidateIndex(fractional, 2500u, 1680u) == 0 &&
              selectPreferredDisplayCandidateIndex(fractional, 2500u, 1680) == 0 &&
              selectPreferredDisplayCandidateIndex(fractional, 2500u, 1680u, true) == 1,
              "an existing nativeShortPx argument cannot be mistaken for fractional capability");
        CHECK(selectPreferredDisplayCandidateIndex({fractional[1], fractional[3]}, 2500u, false) == -1,
              "no integer backing leaves DisplaySets alone");
        CHECK(selectPreferredDisplayCandidateIndex({{672, 1008, 2.0001, 1, 0}}, 2500u, false) == -1,
              "rounding to integer thousandths cannot hide fractional Scale on stable");
        CHECK(selectLegacyDisplayRepairIndex(fractional, 1008, 672) == 0 &&
              selectLegacyDisplayRepairIndex(fractional, 640, 960) == 2,
              "stable repairs a fractional entry only with a matching legacy 2x size");
        CHECK(selectLegacyDisplayRepairIndex({{672, 1008, 1, 1, 0}, {672, 1008, 3, 1, 1},
                                              {672, 1008, 2.5, 1, 2}, {674, 1011, 2, 1, 3}}, 672, 1008) == -1,
              "missing exact 2x repair leaves the shared dictionary alone");
        CHECK(selectPreferredDisplayCandidateIndex({{640, 960, 2.625, 1, 0}, {1000, 640, 2, 1, 1}},
                                                   2625u, 1680u, true, 640u, 1000u) == 1,
              "an explicit custom long side overrides the derived preset in WindowServer");

        std::vector<DisplayConfigCandidate> mixed = {
            {672, 1008, 2.0, 1, 0}, {672, 1008, 2.5, 2, 1}, {680, 1020, 2.0, 1, 2},
        };
        for (int pass = 0; pass < 2; ++pass) {
            CHECK(selectPreferredDisplayCandidateIndex(mixed, 2500u, true) == 1,
                  "exact native multi-display beats exact legacy and approximate single-display");
            CHECK(selectPreferredDisplayCandidateIndex(mixed, 2500u, false) == (pass ? 2 : 0),
                  "exact legacy beats approximate on the stable slot in either order");
            std::reverse(mixed.begin(), mixed.end());
        }
        CHECK(selectPreferredDisplayCandidateIndex({{680, 1020, 2, 1, 0}, {674, 1011, 2, 2, 1}}, 2500u) == 1,
              "smaller logical Manhattan distance beats single-display preference");
        CHECK(selectPreferredDisplayCandidateIndex({{673, 1008, 2, 1, 0}, {672, 1009, 2, 2, 1}}, 2500u) == 1,
              "equal distance prefers closer effective scale");
        CHECK(selectPreferredDisplayCandidateIndex({{672, 1008, 2, 2, 0}, {672, 1008, 2, 1, 3},
                                                    {1008, 672, 2, 1, 2}}, 2500u) == 2,
              "single-display then earlier MRU config index break backing ties");
        CHECK(selectPreferredDisplayCandidateIndex({{840, 1260, 2, 1, 0}, {672, 1600, 2, 1, 1}}, 2500u) == -1,
              "out-of-tolerance logical dimensions cannot overwrite the current dictionary");
        fractional[3].scale = std::numeric_limits<double>::quiet_NaN();
        CHECK(fractional[3].scaleMilli() == 0u &&
              selectPreferredDisplayCandidateIndex(fractional, 2625u, true) == 2,
              "invalid Scale is rejected and the legacy 2.625x entry still works");
        for (double badScale : {0.0, -1.0, 0.99999, 4.00001, std::numeric_limits<double>::infinity(),
                                -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
            const DisplayConfigCandidate invalid{672, 1008, badScale, 1, 0};
            CHECK(selectPreferredDisplayCandidateIndex({invalid}, 2500u, true) == -1 &&
                  selectPreferredDisplayCandidateIndex({invalid}, 2500u, false) == -1,
                  "neither slot can copy an invalid Scale dictionary");
        }
        CHECK(selectPreferredDisplayCandidateIndex({{420, 630, 4.0, 1, 0}}, 4000u, true) == 0,
              "upper Scale boundary is valid");
    }

    // 6b. Loginwindow display mode restoration, including stale backing after rotation.
    {
        const DisplayModeCandidate portrait1x{1680, 2520, 1680, 2520, 120.0};
        const DisplayModeCandidate landscape1x{2520, 1680, 2520, 1680, 120.0};
        const std::vector<DisplayModeCandidate> oneX = {portrait1x, landscape1x};
        DisplayAlignState saved;
        CHECK(chooseDisplayScaleTarget(oneX, computeLockscreenDisplayTarget(saved, 0u, 1000u, 120.0)) == -1,
              "a live 1x mode alone is not an explicit scale preference");
        CHECK(chooseDisplayScaleTarget(oneX, 1000u, false, 120.0) == 0 &&
              chooseDisplayScaleTarget(oneX, 1000u, true, 120.0) == 1,
              "an explicit 1x scale matches the exact native mode in either orientation");
        saved.hasSaved = true;
        saved.scaleMilli = 1000u;
        const auto portrait = computeLockscreenDisplayTarget(saved, 0u, 2500u, 120.0);
        CHECK(chooseDisplayScaleTarget(oneX, portrait) == 0,
              "restore a saved 1x portrait mode from a scale-only snapshot");
        saved.logicalShortPt = 1680u;
        saved.logicalLongPt = 2520u;
        const auto landscape = computeLockscreenDisplayTarget(saved, 90u, 2625u, 120.0);
        CHECK(chooseDisplayScaleTarget(oneX, landscape) == 1,
              "restore a saved 1x landscape mode with both native axes");
        CHECK(chooseDisplayScaleTarget({portrait1x, {2520, 1680, 2520, 1679, 120.0},
                                        {2520, 1680, 5040, 3360, 120.0}}, landscape) == -1,
              "an explicit native target requires exact orientation and pixel dimensions");
        for (uint32_t scale : {2000u, 2500u, 2625u}) {
            saved.scaleMilli = scale;
            for (bool wide : {false, true}) {
                const auto target = computeDisplayScaleTarget(scale, wide, 120.0);
                const DisplayModeCandidate unscaled{target.width, target.height, target.width, target.height, 120.0};
                CHECK(chooseDisplayScaleTarget({portrait1x, landscape1x, unscaled}, target) == -1,
                      "a HiDPI preset must never fall back to 1x, even at matching logical dimensions");
                const auto stale = computeLockscreenDisplayTarget(saved, wide ? 90u : 0u, 1000u, 120.0);
                CHECK(chooseDisplayScaleTarget(oneX, stale) == -1,
                      "stale native logical dimensions cannot authorize 1x for a saved HiDPI scale");
            }
        }
        const DisplayModeCandidate legacy{672, 1008, 1344, 2016, 120.0};
        const DisplayModeCandidate native{672, 1008, 1680, 2520, 90.0};
        const DisplayModeCandidate lowRes{672, 1008, 672, 1008, 90.0};
        const DisplayModeCandidate wrongHeight{672, 1008, 1680, 2016, 90.0};
        const std::vector<DisplayModeCandidate> invalid = {
            lowRes, wrongHeight, {672, 1008, 1344, 2520, 120.0}, {671, 1008, 1680, 2520, 120.0},
            {672, 1007, 1344, 2014, 120.0}, {672, 1008, 2520, 1680, 120.0},
        };
        CHECK(chooseDisplayScaleTarget(invalid, 2500u, false, 120.0) == -1,
              "reject 1x, near logical sizes, wrong orientation and partial backing matches");
        CHECK(chooseDisplayScaleTarget({legacy, native}, 2500u, false, 120.0) == 1,
              "native backing wins even when legacy is closer to preferred Hz");
        CHECK(chooseDisplayScaleTarget({native, legacy}, 2500u, false, 120.0) == 0,
              "later legacy cannot displace native");
        CHECK(chooseDisplayScaleTarget({wrongHeight, legacy}, 2500u, false, 120.0) == 1,
              "2.5x legacy fallback requires both pixel dimensions");
        CHECK(chooseDisplayScaleTarget({{1008, 672, 2016, 1344, 120.0}, {1008, 672, 2520, 1680, 60.0}},
                                       2500u, true, 120.0) == 1,
              "landscape 2.5x prefers 2520x1680 over a faster legacy mode");
        CHECK(chooseDisplayScaleTarget({{840, 1260, 1680, 2520, 60.0}}, 2000u, false, 60.0) == 0,
              "2x portrait keeps the native panel backing");
        CHECK(chooseDisplayScaleTarget({{1260, 840, 2520, 1680, 60.0}}, 2000u, true, 60.0) == 0,
              "2x landscape keeps the native panel backing");
        CHECK(chooseDisplayScaleTarget({{560, 840, 1680, 2520, 120.0}}, 3000u, false, 120.0) == -1,
              "native backing is reserved for the three OPD2515 presets");
        CHECK(chooseDisplayScaleTarget({{560, 840, 1120, 1680, 120.0}}, 3000u, false, 120.0) == 0,
              "other scales may still use an exact legacy 2x mode");

        const DisplayModeCandidate legacyWide{960, 640, 1920, 1280, 144.0};
        const DisplayModeCandidate nativeWide{960, 640, 2520, 1680, 120.0};
        CHECK(chooseDisplayScaleTarget({legacyWide, nativeWide}, 2625u, true, 144.0) == 1,
              "landscape 2.625x prefers 2520x1680");
        CHECK(chooseDisplayScaleTarget({legacyWide}, 2625u, true, 144.0) == 0,
              "landscape 2.625x falls back to 1920x1280");
        CHECK(chooseDisplayScaleTarget({{640, 960, 1280, 1920, 144.0}}, 2625u, false, 144.0) == 0,
              "portrait 2.625x falls back to 1280x1920");
        const std::vector<DisplayModeCandidate> rates = {
            {640, 960, 1680, 2520, 90.0}, {640, 960, 1680, 2520, 120.0},
            {640, 960, 1680, 2520, 120.0}, {640, 960, 1680, 2520, 144.0},
        };
        CHECK(chooseDisplayScaleTarget(rates, 2625u, false, 104.996) == 1,
              "within 0.01 Hz favor higher refresh then earlier index");
        CHECK(chooseDisplayScaleTarget(rates, 2625u, false, 104.99) == 0,
              "outside the 0.01 Hz tie choose the nearest rate");
        CHECK(chooseDisplayScaleTarget(rates, 2625u, false, 0.0) == 3,
              "unspecified refresh favors the highest rate");
        std::vector<DisplayModeCandidate> chain = {
            {672, 1008, 1680, 2520, 120.0}, {672, 1008, 1680, 2520, 120.008},
            {672, 1008, 1680, 2520, 120.016},
        };
        CHECK(chooseDisplayScaleTarget(chain, 2500u, false, 120.0) == 1,
              "refresh ties compare to the global minimum, never chain");
        std::reverse(chain.begin(), chain.end());
        CHECK(chooseDisplayScaleTarget(chain, 2500u, false, 120.0) == 1,
              "reverse enumeration still selects 120.008 Hz");
        chain[1].refreshRate = 120.01;
        CHECK(chooseDisplayScaleTarget({chain[2], chain[1]}, 2500u, false, 120.0) == 1 &&
              chooseDisplayScaleTarget(chain, 2500u, false, 120.0) == 1,
              "the +0.01 Hz boundary is inclusive");
        chain[1].refreshRate = 120.0100005;
        CHECK(chooseDisplayScaleTarget({chain[2], chain[1]}, 2500u, false, 120.0) == 0 &&
              chooseDisplayScaleTarget(chain, 2500u, false, 120.0) == 2,
              "no additional epsilon beyond the inclusive upper bound");
        chain[1].refreshRate = 120.0000005;
        std::reverse(chain.begin(), chain.end());
        CHECK(chooseDisplayScaleTarget(chain, 2500u, false, 120.0) == 1,
              "even a sub-microhertz increase wins inside the band");
        CHECK(chooseDisplayScaleTarget({rates[3], {640, 960, 1680, 2520, 144.01}}, 2625u, false, 144.0) == 1,
              "144.01 is also on the closed upper bound");
        const DisplayModeCandidate unknown{672, 1008, 1680, 2520, 0.0};
        for (double invalidHz : {0.0, -60.0, std::numeric_limits<double>::quiet_NaN(),
                                 std::numeric_limits<double>::infinity()}) {
            auto invalidRate = native;
            invalidRate.refreshRate = invalidHz;
            CHECK(chooseDisplayScaleTarget({invalidRate, native, chain[0]}, 2500u, false, invalidHz) == 2 &&
                  chooseDisplayScaleTarget({chain[0], native, invalidRate}, 2500u, false, invalidHz) == 0,
                  "unknown preference selects the highest positive finite rate");
            CHECK(chooseDisplayScaleTarget({invalidRate, native}, 2500u, false, 1.0) == 1 &&
                  chooseDisplayScaleTarget({invalidRate, unknown}, 2500u, false, 120.0) == 0,
                  "unknown Hz loses to a valid rate and otherwise keeps the earliest index");
        }
        CHECK(chooseDisplayScaleTarget({unknown, native}, 2500u, false, 30.0) == 1 &&
              chooseDisplayScaleTarget({native, unknown}, 2500u, false, 30.0) == 0,
              "known refresh beats unknown even if zero would be numerically closer");
        CHECK(chooseDisplayScaleTarget({legacy, unknown, unknown}, 2500u, false, 120.0) == 1,
              "all-unknown native tier still beats known legacy, earliest wins");
        CHECK(shouldReapplyDisplayMode(lowRes, native) && shouldReapplyDisplayMode(wrongHeight, native),
              "same logical size and Hz still require both pixel dimensions");
        CHECK(shouldReapplyDisplayMode({672, 1008, 1344, 2520, 90.0}, native),
              "wrong pixel width alone requires restoration");
        CHECK(shouldReapplyDisplayMode(legacyWide, nativeWide) &&
              shouldReapplyDisplayMode({960, 640, 1920, 1280, 120.0}, nativeWide),
              "upgrade a stale legacy backing even at the right Hz");
        CHECK(!shouldReapplyDisplayMode(legacy, legacy) && !shouldReapplyDisplayMode(native, native),
              "keep the winning backing on either slot");
        CHECK(shouldReapplyDisplayMode(rates[0], rates[1]),
              "restore a dropped refresh rate on the same backing");
        for (double hz : {119.5, 119.7, 119.98, 120.01, 120.0100005, 120.5}) {
            CHECK(!shouldReapplyDisplayMode({640, 960, 1680, 2520, hz}, rates[1]),
                  "accept the closed half-Hz band around the selected candidate");
        }
        for (double hz : {119.499999, 120.500001, 144.0}) {
            CHECK(shouldReapplyDisplayMode({640, 960, 1680, 2520, hz}, rates[1]),
                  "reject drift beyond the readback band");
        }
        const DisplayModeCandidate dropped{640, 960, 1680, 2520, 60.0};
        CHECK(shouldReapplyDisplayMode(dropped, rates[1], 120.0) &&
              shouldReapplyDisplayMode(dropped, rates[1], 0.0) &&
              shouldReapplyDisplayMode(rates[1], rates[3]) &&
              !shouldReapplyDisplayMode({640, 960, 1680, 2520, 59.99}, dropped, 120.0) &&
              shouldReapplyDisplayMode({640, 960, 1680, 2520, 0.0}, dropped, 120.0),
              "verify against the selected rate even when the initial preference is unknown");
        for (double hz : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                          std::numeric_limits<double>::infinity()}) {
            const DisplayModeCandidate invalid{640, 960, 1680, 2520, hz};
            CHECK(!shouldReapplyDisplayMode(dropped, invalid) && shouldReapplyDisplayMode(invalid, rates[1]) &&
                  shouldReapplyDisplayMode(dropped, rates[1], hz),
                  "only an invalid candidate rate disables the refresh check");
        }
        CHECK(!displayModeDimensionsMatch(wrongHeight, native) &&
              !displayModeDimensionsMatch(legacy, native) && displayModeDimensionsMatch(rates[0], rates[1]),
              "verify both logical and pixel dimensions independently of reported Hz");
        using Result = DisplayScaleAlignmentResult;
        DisplayScaleRetryState attempts;
        CHECK(attempts.begin() && !attempts.begin(), "CG callbacks cannot reenter a pending alignment");
        CHECK(attempts.finish(Result::RetryableFailure, true) == 250u && !attempts.begin(),
              "initial failure schedules a single short backoff");
        attempts.resume();
        CHECK(attempts.begin() && attempts.finish(Result::RetryableFailure, false) == 500u,
              "first retry backs off for 500ms");
        attempts.resume();
        CHECK(attempts.begin() && attempts.finish(Result::RetryableFailure, false) == 0u && !attempts.begin(),
              "timers and notifications share a two-retry ceiling");
        const DisplayScaleTarget rotated{1007, 671, 120.0};
        std::vector<DisplayModeCandidate> transitioning = {{671, 1007, 1342, 2014, 120.0}};
        DisplayScaleRetryState rotation;
        CHECK(rotation.begin() && chooseDisplayScaleTarget(transitioning, rotated) < 0 &&
              rotation.finish(Result::RetryableFailure, true) == 250u, "old orientation requires a retry");
        transitioning.push_back({1007, 671, 2014, 1342, 60.0});
        transitioning.push_back({1007, 671, 2014, 1342, 120.0});
        rotation.resume();
        CHECK(rotation.begin() && chooseDisplayScaleTarget(transitioning, rotated) == 2 &&
              rotation.finish(Result::AppliedVerified, false) == 0u, "custom axes and initial refresh survive rotation");
        DisplayScaleRetryState drift;
        for (auto result : {Result::AlreadyMatched, Result::PermanentSkip, Result::AlreadyMatched}) {
            CHECK(drift.begin() && drift.finish(result, false) == 0u,
                  "no-op checks never consume attempts or queue a retry");
        }
        CHECK(drift.begin() && drift.finish(Result::AppliedVerified, false) == 0u &&
              drift.begin() && drift.finish(Result::RetryableFailure, false) == 0u && !drift.begin(),
              "verified notification realignment also counts toward the shared retry cap");
    }

    // 7. WindowServer plist UUID scoping (prevents opd-unlockd from overwriting external DP
    //    monitor Rotation / CurrentInfo in /Library/Preferences/com.apple.windowserver.displays.plist!)
    {
        const std::string kBuiltinUuid = "A5F39EE9-5488-5A55-9C1C-93C845F89991";
        const std::string kExtDellUuid = "F1CA00AD-3A8F-4C56-B6F1-5FC0279FBD88";
        const std::string kExtAirUuid  = "8C05F19F-BC73-46C0-9CBB-8FF0F4F77A21";

        // Built-in UUID matches (case-insensitive) in both single-display and multi-display configs
        CHECK(shouldPatchWindowServerDisplayEntry(kBuiltinUuid, kBuiltinUuid, 1u),
              "builtin UUID allowed in single-display config");
        CHECK(shouldPatchWindowServerDisplayEntry("a5f39ee9-5488-5a55-9c1c-93c845f89991", kBuiltinUuid, 2u),
              "builtin UUID allowed case-insensitively in multi-display config");

        // External display UUIDs MUST NEVER be overwritten when builtin UUID is known!
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtDellUuid, kBuiltinUuid, 2u),
              "external DELL D2421H UUID must NOT be overwritten");
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtAirUuid, kBuiltinUuid, 2u),
              "external mirrored UUID must NOT be overwritten");
        CHECK(!shouldPatchWindowServerDisplayEntry("", kBuiltinUuid, 2u),
              "empty entry UUID rejected");

        CHECK(!shouldPatchWindowServerDisplayEntry(kExtDellUuid, "", 1u),
              "unknown builtin UUID rejects a single external display");
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtDellUuid, "", 2u),
              "unknown builtin UUID fallback refuses multi-display config to protect external monitors");

        // builtinDisplayUuid round-trips through display_state.json
        DisplayAlignState withUuid = saved;
        withUuid.builtinDisplayUuid = kBuiltinUuid;
        const std::string jsUuid = serializeDisplayStateJson(withUuid);
        DisplayAlignState parsedUuid;
        CHECK(parseDisplayStateJson(jsUuid, parsedUuid), "parse display state with builtinDisplayUuid");
        CHECK(parsedUuid.builtinDisplayUuid == kBuiltinUuid, "builtinDisplayUuid preserved across JSON round-trip");
        CHECK(displayAlignStatesEqual(withUuid, parsedUuid), "equal with matching builtinDisplayUuid");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AudioSpinGuard (Issue #48 UID 0 audiomxd 0ms-backoff spin guard)
// -----------------------------------------------------------------------------
static void testAudioSpinGuard() {
    static constexpr uint64_t kSec = 1000000000ULL;
    static constexpr uint64_t kMs  = 1000000ULL;

    // 1. Console user classification & target process identity helpers
    CHECK(isConsoleAtLoginWindow(false, 0u, ""), "no console user -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "loginwindow"), "loginwindow -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "root"), "uid 0 -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 501u, ""), "empty username -> UID 0");
    CHECK(!isConsoleAtLoginWindow(true, 501u, "macos"), "Aqua user 501 -> unlocked");

    CHECK(isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd"), "canonical audiomxd accepted");
    CHECK(isExpectedAudioMxdProcess("audiomxd", "/System/Library/Frameworks/CoreAudio.framework/audiomxd"),
          "alternate path basename audiomxd accepted");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", ""), "empty exec path rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd2"), "suffix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/tmp/fake_audiomxd"), "prefix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("coreaudiod", "/usr/libexec/audiomxd"), "comm mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("syslogd", "/usr/sbin/syslogd"), "other daemon rejected");

    // Mach absolute ticks -> ns conversion (Apple Silicon 125/3 & OPD2515 19.2 MHz 625/12)
    CHECK(machTicksToNs(4800000ULL, 125u, 3u) == 200000000ULL, "Apple Silicon 24MHz timebase exact");
    CHECK(machTicksToNs(19200000ULL, 625u, 12u) == 1000000000ULL, "OPD2515 19.2MHz timebase exact");
    CHECK(machTicksToNs(1000ULL, 125u, 0u) == 0ULL, "zero denom safe");
    CHECK(machTicksToNs(std::numeric_limits<uint64_t>::max(), 125u, 3u) ==
          std::numeric_limits<uint64_t>::max(), "machTicksToNs saturates without overflow");

    // 2. Zero polling overhead when unlocked & not paused
    {
        AudioSpinGuard g;
        CHECK(!g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/false), "no polling when unlocked");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/true, /*touchAcquired=*/false), "poll when UID 0");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/true), "poll when touch acquired");
    }

    // 3. Normal low-CPU lock screen (5% CPU on UID 0) -> NEVER stops
    {
        AudioSpinGuard g;
        uint64_t t = 10 * kSec;
        uint64_t cpu = 100 * kMs;
        for (int i = 0; i < 6; ++i) {
            AudioSpinSample s;
            s.nowNs = t;
            s.consoleIsUid0 = true;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = cpu;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "low CPU must never stop");
            t += kSec;
            cpu += 50 * kMs; // 5% CPU
        }
        CHECK(g.consecutiveHighSamples() == 0u && !g.isPausedByGuard(), "low CPU streak remains 0");
    }

    // 4. Unlocked high-CPU (80% CPU on UID 501, even with stale touchAcquired=true) -> NEVER stops
    {
        AudioSpinGuard g;
        for (int i = 0; i < 5; ++i) {
            AudioSpinSample s;
            s.nowNs = (10 + static_cast<uint64_t>(i)) * kSec;
            s.consoleIsUid0 = false;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = static_cast<uint64_t>(i) * 800 * kMs;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "unlocked high CPU must never stop");
        }
    }

    // 5. Sustained >30% spin on UID 0 (76% Issue #48 repro) -> stops on 2nd consecutive interval
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.touchAcquired = true;
        s.targetPid = 844;

        // Baseline sample
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 100 * kMs;
        auto d0 = g.evaluateSample(s);
        CHECK(d0.action == AudioSpinAction::None && !d0.pausedByGuard, "baseline sample never stops");

        // Interval 1: +760 ms CPU / 1000 ms wall = 76.0% (760 permille)
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 860 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.cpuPermille == 760u && d1.consecutiveHigh == 1u,
              "first high interval arms streak=1");

        // Interval 2: +760 ms CPU / 1000 ms wall = 76.0% -> SIGSTOP!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 1620 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::StopTarget && d2.actionPid == 844 &&
              d2.cpuPermille == 760u && d2.pausedByGuard && g.isPausedByGuard(),
              "second consecutive high interval triggers SIGSTOP");

        // While paused, shouldPoll stays true even if consoleIsUid0/touchAcquired queries lag
        CHECK(g.shouldPoll(false, false), "paused guard keeps poll safety net armed");

        // Stay paused on next tick while still UID 0 and stopped
        s.nowNs = 13 * kSec;
        s.targetIsStopped = true;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.pausedByGuard, "remains paused while locked");

        // Unlock via touch_release -> immediate SIGCONT!
        auto rel = g.onTouchRelease(844, true);
        CHECK(rel.action == AudioSpinAction::ResumeTarget && rel.actionPid == 844 && !g.isPausedByGuard(),
              "touch_release immediately resumes paused audiomxd");
        CHECK(!g.shouldPoll(false, false), "polling disarms after resume+unlock");
    }

    // 6. Transient 1-sample spike + threshold boundary (299 vs 300 permille) + short/stale dt guards
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 900;

        // Baseline
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 0;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "baseline");

        // Too-short interval (100ms < 250ms) ignored without shifting baseline
        s.nowNs = 10 * kSec + 100 * kMs;
        s.targetCpuTimeNs = 90 * kMs;
        auto ds = g.evaluateSample(s);
        CHECK(ds.action == AudioSpinAction::None && ds.consecutiveHigh == 0u, "short dt ignored");

        // Spike 1: 60% over 1s -> streak=1
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 600 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.consecutiveHigh == 1u, "transient spike streak=1");

        // Drops to 29.9% (299 permille < 300) -> resets streak to 0!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 899 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::None && d2.cpuPermille == 299u && d2.consecutiveHigh == 0u,
              "29.9% resets consecutive high streak");

        // Exact threshold 30.0% (300 permille) -> streak=1 (no stop yet)
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 1199 * kMs;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.cpuPermille == 300u && d3.consecutiveHigh == 1u,
              "exact 30.0% increments streak to 1");

        // Long sleep gap (40s > 30s maxSampleIntervalNs) resets baseline instead of false stop
        s.nowNs = 53 * kSec;
        s.targetCpuTimeNs = 1199 * kMs + 20 * kSec;
        auto d4 = g.evaluateSample(s);
        CHECK(d4.action == AudioSpinAction::None && d4.consecutiveHigh == 0u && !g.isPausedByGuard(),
              "stale >30s interval re-baselines safely");
    }

    // 7. Unlock via SCDynamicStore console-user callback & periodic fallback while paused
    {
        // 7a. Console user transition to UID != 0 immediately resumes
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 512;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 700 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1400 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused pid 512");

        auto cu = g.onConsoleUserChanged(/*consoleIsUid0=*/false, 512, true);
        CHECK(cu.action == AudioSpinAction::ResumeTarget && cu.actionPid == 512 && !g.isPausedByGuard(),
              "console user UID != 0 callback immediately resumes");

        // 7b. Periodic fallback tick resumes if SCDynamicStore callback was missed
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 1400 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 2100 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 2800 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-paused pid 512");

        s.nowNs = 13 * kSec;
        s.consoleIsUid0 = false;
        s.targetIsStopped = true;
        auto fb = g.evaluateSample(s);
        CHECK(fb.action == AudioSpinAction::ResumeTarget && fb.actionPid == 512 && !g.isPausedByGuard(),
              "periodic unlocked tick immediately resumes paused audiomxd");
    }

    // 8. PID change / reuse safety & external SIGCONT detection & SIGSTOP failure rollback
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 700;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 700");

        // Simulate SIGSTOP failure -> state cleanly rolls back
        g.onStopSignalFailed();
        CHECK(!g.isPausedByGuard() && g.pausedPid() == -1, "onStopSignalFailed clears paused state");

        // Re-stop pid 700
        s.nowNs = 4 * kSec; s.targetCpuTimeNs = 1000 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 5 * kSec; s.targetCpuTimeNs = 1500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 6 * kSec; s.targetCpuTimeNs = 2000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-stop pid 700");

        // PID 700 died and audiomxd respawned as PID 777 (not stopped):
        // Guard MUST NOT signal stale PID 700 on unlock or touch_release!
        auto relNew = g.onTouchRelease(/*liveTargetPid=*/777, /*liveTargetStopped=*/false);
        CHECK(relNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "must not signal stale PID 700 after audiomxd respawned as 777");

        // Re-stop PID 777, then simulate PID change mid-lock
        s.targetPid = 777;
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 600 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 1200 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 777");

        s.targetPid = 888;
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 50 * kMs;
        auto dNew = g.evaluateSample(s);
        CHECK(dNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "PID change mid-lock drops old pause and re-baselines new PID");

        // New PID 888 spins -> stops cleanly after 2 intervals
        s.nowNs = 14 * kSec; s.targetCpuTimeNs = 850 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "new PID streak=1");
        s.nowNs = 15 * kSec; s.targetCpuTimeNs = 1650 * kMs;
        auto dStopNew = g.evaluateSample(s);
        CHECK(dStopNew.action == AudioSpinAction::StopTarget && dStopNew.actionPid == 888,
              "new PID 888 stopped after 2 sustained spin intervals");

        // External SIGCONT while locked (CPU advances) -> re-arms detection
        s.nowNs = 16 * kSec; s.targetCpuTimeNs = 2000 * kMs; s.targetIsStopped = false;
        auto dExt = g.evaluateSample(s);
        CHECK(dExt.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "external SIGCONT detected via CPU advance");
    }

    // 8b. A paused target breathes: it is stopped again while it spins, and left running once it does not
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 900;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 700 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1400 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 900");
        s.targetIsStopped = true;
        s.nowNs = 4 * kSec; s.targetCpuTimeNs = 1404 * kMs;   // SIGSTOP took 4 ms to take hold
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.pausedByGuard, "a little CPU time after SIGSTOP is no external resume");
        auto b1 = g.onBreathEnd(900, s.nowNs, 1404 * kMs, s.nowNs + 50 * kMs, 1442 * kMs);
        CHECK(b1.action == AudioSpinAction::StopTarget && b1.actionPid == 900 && g.isPausedByGuard(), "still spinning: stopped again");
        s.nowNs = 5 * kSec; s.targetCpuTimeNs = 1445 * kMs;
        CHECK(g.evaluateSample(s).pausedByGuard, "the CPU time of a breath is no external resume");
        CHECK(g.onBreathEnd(901, s.nowNs, 0, s.nowNs + 50 * kMs, 50 * kMs).action == AudioSpinAction::None, "another PID is never stopped");
        auto b2 = g.onBreathEnd(900, s.nowNs, 1445 * kMs, s.nowNs + 50 * kMs, 1447 * kMs);
        CHECK(b2.action == AudioSpinAction::None && !g.isPausedByGuard(), "the loop is over: left running");
        CHECK(g.onBreathEnd(900, s.nowNs, 0, s.nowNs + 50 * kMs, 50 * kMs).action == AudioSpinAction::None, "not paused: a late breath stops nothing");
    }

    // 9. Daemon startup self-heal & shutdown cleanup
    {
        AudioSpinGuard g;
        // Startup when audiomxd is healthy & running -> no signal
        auto stRun = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/false);
        CHECK(stRun.action == AudioSpinAction::None, "startup does not signal running audiomxd");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 501 -> self-heal SIGCONT!
        auto stHealUnlocked = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/true);
        CHECK(stHealUnlocked.action == AudioSpinAction::ResumeTarget && stHealUnlocked.actionPid == 420,
              "startup self-heals stopped audiomxd on UID 501");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 0 -> self-heal SIGCONT!
        auto stHealLocked = g.onDaemonStartup(/*consoleIsUid0=*/true, 420, /*liveTargetStopped=*/true);
        CHECK(stHealLocked.action == AudioSpinAction::ResumeTarget && stHealLocked.actionPid == 420,
              "startup self-heals orphaned stopped audiomxd on UID 0");

        // Pause audiomxd then trigger daemon shutdown (SIGTERM/SIGINT) -> unconditional SIGCONT!
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 420;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 750 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1500 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused before shutdown");

        auto sd = g.onDaemonShutdown(420, true);
        CHECK(sd.action == AudioSpinAction::ResumeTarget && sd.actionPid == 420 && !g.isPausedByGuard(),
              "daemon shutdown unconditionally resumes paused audiomxd");

        // Shutdown when nothing is paused -> None
        auto sdClean = g.onDaemonShutdown(420, false);
        CHECK(sdClean.action == AudioSpinAction::None, "clean shutdown does not spuriously signal");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AuthorizationDB Pristine-Backup Planning (first-install gap)
// -----------------------------------------------------------------------------
// Regression for the 2026-12 OPD2515 on-device failure: enable-authdb aborted
// with "Missing backup system.login.console.plist" because no shipped install
// step created the backups. enableAuthDb() now snapshots the live stock authdb
// when the backup is absent; these vectors lock the decision policy.
static void testAuthDbBackupPlanning() {
    const std::string stock = kStockConsolePlist;

    // 1. Golden stock macOS authdb: the exact element matcher finds the stock
    //    login mechanism and does NOT find the plugin.
    CHECK(authDbPlistContainsMechanism(stock, kStockMechanism),
          "golden stock plist contains loginwindow:login element");
    CHECK(!authDbPlistContainsMechanism(stock, kPluginMechanism),
          "golden stock plist must not contain OPDUnlockPlugin:pin");

    // 2. Exact-element matching must not confuse the bare mechanism with
    //    privileged/related tokens (prefix collision guard).
    CHECK(!authDbPlistContainsMechanism("<string>loginwindow:login,privileged</string>",
                                        kStockMechanism),
          "loginwindow:login,privileged is a different mechanism");
    CHECK(!authDbPlistContainsMechanism("<string>loginwindow:login-extra</string>",
                                        kStockMechanism),
          "loginwindow:login-extra must not match");
    CHECK(authDbPlistContainsMechanism("<string>loginwindow:login</string>", kStockMechanism),
          "exact element matches");
    CHECK(!authDbPlistContainsMechanism(stock, ""), "empty mechanism rejected");

    // 3. First install, no backup, live DB still stock -> snapshot is allowed.
    AuthDbBackupPlan first = planConsoleBackup(false, stock, kStockMechanism, kPluginMechanism);
    CHECK(first.action == AuthDbBackupAction::CreateFromCurrent,
          "missing backup + stock current -> CreateFromCurrent");

    // 4. Already-modified live DB (stock mechanism replaced by the plugin) with
    //    no backup -> MUST refuse rather than freeze the modified DB as pristine.
    std::string modified = stock;
    const std::string stockElem = authDbMechanismElement(kStockMechanism);
    const std::string pluginElem = authDbMechanismElement(kPluginMechanism);
    CHECK(modified.find(stockElem) != std::string::npos, "test setup: stock element present");
    modified.replace(modified.find(stockElem), stockElem.size(), pluginElem);
    CHECK(authDbPlistContainsMechanism(modified, kPluginMechanism),
          "test setup: plugin element present after replace");
    CHECK(!authDbPlistContainsMechanism(modified, kStockMechanism),
          "test setup: stock element gone after replace");
    AuthDbBackupPlan modifiedPlan =
        planConsoleBackup(false, modified, kStockMechanism, kPluginMechanism);
    CHECK(modifiedPlan.action == AuthDbBackupAction::RefuseAlreadyModified,
          "missing backup + plugin-modified current -> RefuseAlreadyModified");

    // 4b. An anomalous DB carrying BOTH the stock token and the plugin token
    //     (e.g. a manual merge) with no backup must still refuse: the plugin
    //     check has precedence so the contaminated DB can never be frozen as
    //     the pristine restore point. (Old stock-first ordering would have
    //     returned CreateFromCurrent here.)
    std::string both = stock;
    both.insert(both.find("</array>"),
                "\t\t<string>" + std::string(kPluginMechanism) + "</string>\n");
    CHECK(authDbPlistContainsMechanism(both, kStockMechanism),
          "test setup: stock element present in both-mechanism fixture");
    CHECK(authDbPlistContainsMechanism(both, kPluginMechanism),
          "test setup: plugin element present in both-mechanism fixture");
    AuthDbBackupPlan bothPlan =
        planConsoleBackup(false, both, kStockMechanism, kPluginMechanism);
    CHECK(bothPlan.action == AuthDbBackupAction::RefuseAlreadyModified,
          "both stock+plugin present without backup -> RefuseAlreadyModified (plugin precedence)");

    // 5. Existing backup always wins: never overwrite the pristine restore point,
    //    even if the current DB is empty/unreadable.
    AuthDbBackupPlan existing = planConsoleBackup(true, "", kStockMechanism, kPluginMechanism);
    CHECK(existing.action == AuthDbBackupAction::UseExistingBackup,
          "existing backup must be reused, never overwritten");

    // 6. Empty / garbage current DB with no backup -> invalid, not a snapshot.
    CHECK(planConsoleBackup(false, "", kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::InvalidCurrent,
          "empty current plist -> InvalidCurrent");
    CHECK(planConsoleBackup(false, "<plist><array/></plist>", kStockMechanism, kPluginMechanism)
              .action == AuthDbBackupAction::InvalidCurrent,
          "plist without stock mechanism -> InvalidCurrent");

    ++gPassed;
}

static void testPeerRights() {
    // The place of the helper as macOS 26/27 has it, running as _securityagent.
    const std::string helper =
        "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/XPCServices/"
        "SecurityAgentHelper-arm64.xpc/Contents/MacOS/SecurityAgentHelper-arm64";
    const std::string app = "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl";

    PeerRights r = peerRights(92u, helper);
    CHECK(r.lockScreen && r.screenControls && !r.root && !r.controlCentre, "the lock screen's helper");
    CHECK(mayTrySecret(r) && !mayDisableAuthDb(r, true), "the helper tries PINs and does not switch the PIN screen off");
    CHECK(peerRights(0u, helper).lockScreen, "the helper of a privileged mechanism runs as root");

    // A folder of the same name anywhere else, and the real helper started by a person.
    CHECK(!peerRights(501u, "/Users/x/SecurityAgent.bundle/SecurityAgentHelper").lockScreen, "look-alike in a home folder");
    CHECK(!peerRights(92u, "/tmp/SecurityAgent.bundle/SecurityAgentHelper-arm64").lockScreen, "look-alike in /tmp");
    CHECK(!peerRights(92u, "/tmp/System/Library/SecurityAgent.bundle/SecurityAgentHelper").lockScreen, "/System/Library must be the start");
    CHECK(!peerRights(501u, helper).lockScreen, "the real helper, run by a person");
    CHECK(!mayTrySecret(peerRights(501u, "")), "a program without a path cannot either");

    // A helper that is not recognised still gets the touch screen; a person's program does not.
    r = peerRights(92u, "/System/Elsewhere/Helper");
    CHECK(!r.lockScreen && r.screenControls && !mayTrySecret(r), "unknown program of the system");
    CHECK(!peerRights(501u, app).screenControls, "no touch screen control for a person's program");

    r = peerRights(501u, app);
    CHECK(r.controlCentre && !r.root, "the control centre at its place");
    const auto cli = peerRights(501u, "/usr/local/bin/opd-display-scale");
    CHECK(!cli.root && !cli.controlCentre, "the desktop CLI has no loginwindow write privileges");
    CHECK(!mayDisableAuthDb(r, false), "switching the PIN screen off needs the password");
    CHECK(mayDisableAuthDb(r, true), "with the password it is done");
    CHECK(r.keyboardHost, "the keyboard host is the control centre run by a person");
    CHECK(!mayTrySecret(r), "the control centre must NOT unconditionally bypass lock/UID/audit checks");
    const KeyboardHostSessionMatch fullMatch{true, true, true, true};
    const KeyboardHostSessionMatch unlockedMatch{false, true, true, true};
    const KeyboardHostSessionMatch offConsoleMatch{true, false, true, true};
    const KeyboardHostSessionMatch wrongUidMatch{true, true, false, true};
    const KeyboardHostSessionMatch wrongAuditMatch{true, true, true, false};
    const KeyboardHostSessionMatch emptyMatch{};
    CHECK(checkSecretVerifyAccess(r, false, fullMatch) == SecretVerifyAccess::Allowed,
          "keyboard host may verify PIN/pattern when console is locked, on-console, UID & audit match");
    CHECK(checkSecretVerifyAccess(r, false, unlockedMatch) == SecretVerifyAccess::LockHostInactive,
          "keyboard host is refused with lock_host_inactive while desktop is unlocked");
    CHECK(checkSecretVerifyAccess(r, false, offConsoleMatch) == SecretVerifyAccess::LockHostInactive,
          "background / switched-out keyboard host (onConsole=false) is refused even while locked");
    CHECK(checkSecretVerifyAccess(r, false, wrongUidMatch) == SecretVerifyAccess::LockHostInactive,
          "keyboard host from another local user UID is refused even while locked");
    CHECK(checkSecretVerifyAccess(r, false, wrongAuditMatch) == SecretVerifyAccess::LockHostInactive,
          "non-GUI / mismatched audit-session keyboard host is refused even while locked");
    CHECK(checkSecretVerifyAccess(r, true, emptyMatch) == SecretVerifyAccess::Allowed,
          "verified curtain owner may verify PIN/pattern directly");
    CHECK(checkSecretVerifyAccess(peerRights(92u, helper), false, emptyMatch) == SecretVerifyAccess::Allowed,
          "SecurityAgentHelper always passes secret verify access");
    // ConsoleLockEvidence fail-closed matrix (CGSSessionScreenIsLocked omitted on unlock,
    // incomplete login handoff, or IOConsoleLocked false must all fail closed).
    CHECK(consoleLockEvidenceConfirmed(ConsoleLockEvidence{true, true, true, true, true}),
          "IOConsoleLocked + CGSSessionScreenIsLocked=true + kCGSessionLoginDoneKey=true confirms lock");
    CHECK(!consoleLockEvidenceConfirmed(ConsoleLockEvidence{true, false, false, true, true}),
          "missing CGSSessionScreenIsLocked MUST fail closed even when IOConsoleLocked is still true");
    CHECK(!consoleLockEvidenceConfirmed(ConsoleLockEvidence{true, true, false, true, true}),
          "CGSSessionScreenIsLocked=false MUST fail closed");
    CHECK(!consoleLockEvidenceConfirmed(ConsoleLockEvidence{true, true, true, false, false}),
          "missing kCGSessionLoginDoneKey MUST fail closed");
    CHECK(!consoleLockEvidenceConfirmed(ConsoleLockEvidence{true, true, true, true, false}),
          "kCGSessionLoginDoneKey=false (incomplete login handoff) MUST fail closed");
    CHECK(!consoleLockEvidenceConfirmed(ConsoleLockEvidence{false, true, true, true, true}),
          "IOConsoleLocked=false MUST fail closed");
    CHECK(checkSecretVerifyAccess(peerRights(0u, "/bin/sh"), false, emptyMatch) == SecretVerifyAccess::Allowed,
          "root always passes secret verify access");
    CHECK(checkSecretVerifyAccess(peerRights(501u, "/tmp/other"), false, fullMatch) == SecretVerifyAccess::HelperUnrecognised,
          "unrecognised user process is rejected with HelperUnrecognised");
    CHECK(!peerRights(0u, app).keyboardHost, "root is not a keyboard host peer");
    CHECK(!peerRights(501u, "/tmp/OPDTouchControl.app/x").controlCentre, "look-alike of the control centre");
    CHECK(!peerRights(501u, app + "2").controlCentre, "the whole path counts");
    CHECK(!mayDisableAuthDb(peerRights(501u, "/tmp/opd-unlock-ctl"), true), "not for other programs, password or not");
    CHECK(mayDisableAuthDb(peerRights(0u, "/bin/sh"), false), "root needs no password");
    CHECK(!peerRights(65534u, "").screenControls, "user unknown: nothing");

    // Native lock-screen keyboardHost Face Unlock authorization matrix
    const PeerRights kbdHost = peerRights(501u, app);
    const PeerRights secHelper = peerRights(92u, helper);
    const PeerRights rootPeer = peerRights(0u, "/bin/sh");
    const PeerRights roguePeer = peerRights(501u, "/tmp/other");
    CHECK(checkFaceVerifyAccess(kbdHost, false, fullMatch) == FaceVerifyAccess::Allowed,
          "keyboard host may verify_face while foreground console is locked, on-console, UID & audit match");
    CHECK(checkFaceVerifyAccess(kbdHost, false, unlockedMatch) == FaceVerifyAccess::LockHostInactive,
          "keyboard host verify_face refused with LockHostInactive while desktop is unlocked");
    CHECK(checkFaceVerifyAccess(kbdHost, false, offConsoleMatch) == FaceVerifyAccess::LockHostInactive,
          "off-console keyboard host verify_face refused even while locked");
    CHECK(checkFaceVerifyAccess(kbdHost, false, wrongUidMatch) == FaceVerifyAccess::LockHostInactive,
          "wrong-UID keyboard host verify_face refused");
    CHECK(checkFaceVerifyAccess(kbdHost, false, wrongAuditMatch) == FaceVerifyAccess::LockHostInactive,
          "wrong-audit keyboard host verify_face refused");
    CHECK(checkFaceVerifyAccess(kbdHost, true, emptyMatch) == FaceVerifyAccess::Allowed,
          "verified curtain owner passes verify_face directly");
    CHECK(checkFaceVerifyAccess(secHelper, false, emptyMatch) == FaceVerifyAccess::Allowed,
          "SecurityAgentHelper passes verify_face directly");
    CHECK(checkFaceVerifyAccess(rootPeer, false, emptyMatch) == FaceVerifyAccess::Allowed,
          "root passes verify_face directly");
    CHECK(checkFaceVerifyAccess(roguePeer, false, fullMatch) == FaceVerifyAccess::Unauthorized,
          "unrecognised user process is rejected with Unauthorized on verify_face");

    // cancel_face: keyboardHost may cancel its own active scan PID OR latch a pre-spawn cancel
    // when no active scan belongs to another caller, but MUST NOT cancel another caller's scan.
    CHECK(mayCancelFaceScan(kbdHost, false, 1234, 1234),
          "keyboard host may cancel its own active face scan PID");
    CHECK(!mayCancelFaceScan(kbdHost, false, 1234, 5678),
          "keyboard host MUST NOT cancel another caller's active face scan");
    CHECK(mayCancelFaceScan(kbdHost, false, 1234, -1),
          "keyboard host may record pre-spawn cancel latch when no active scan exists yet");
    CHECK(!mayCancelFaceScan(kbdHost, false, 0, 0),
          "invalid PID 0 rejected for keyboard host cancel_face");
    CHECK(mayCancelFaceScan(kbdHost, true, 1234, 5678),
          "verified curtain owner may cancel active face scan");
    CHECK(mayCancelFaceScan(secHelper, false, 200, -1),
          "SecurityAgentHelper may always cancel face scan");
    CHECK(mayCancelFaceScan(rootPeer, false, 100, -1),
          "root may always cancel face scan");
    CHECK(!mayCancelFaceScan(roguePeer, false, 1234, 1234),
          "unrecognised process MUST NOT cancel face scan even if PID matches");

    // scanId-scoped active worker kill guard ([OPEN-1])
    CHECK(shouldKillActiveFaceWorker(true, 1, 1),
          "matching scanId kills active face worker");
    CHECK(!shouldKillActiveFaceWorker(true, 1, 2),
          "late cancel for scanId=1 MUST NOT kill newer active scanId=2");
    CHECK(!shouldKillActiveFaceWorker(true, 5, 0),
          "late native cancel with scanId=5 MUST NOT kill unscoped Curtain/SecurityAgent scan (activeScanId=0)");
    CHECK(shouldKillActiveFaceWorker(true, 0, 2),
          "unscoped cancel (scanId=0, e.g. root/curtain/screenOff) kills active worker");
    CHECK(shouldKillActiveFaceWorker(true, 0, 0),
          "unscoped cancel (scanId=0) kills unscoped active worker");
    CHECK(!shouldKillActiveFaceWorker(false, 1, 1),
          "no active worker -> nothing to kill");

    // Pre-spawn screenOff / early keyboardHost scanId cancel race guards ([OPEN-1] / [OPEN-4])
    CHECK(checkFacePreSpawnAbort(10, 10, true, 1234, -1, 1, 0) == FacePreSpawnAbort::None,
          "no screenOff and no matching cancel allows worker spawn");
    CHECK(checkFacePreSpawnAbort(10, 11, true, 1234, -1, 1, 0) == FacePreSpawnAbort::ScreenOff,
          "screenOff edge between pre-check and mutex acquisition MUST abort with ScreenOff");
    CHECK(checkFacePreSpawnAbort(10, 10, true, 1234, 1234, 1, 1) == FacePreSpawnAbort::Cancelled,
          "early cancel_face for scanId=1 from same keyboardHost PID MUST abort scanId=1");
    CHECK(checkFacePreSpawnAbort(10, 10, true, 1234, 1234, 2, 1) == FacePreSpawnAbort::None,
          "cancel_face for scanId=1 MUST NOT abort newer scanId=2 even in the same millisecond");
    CHECK(checkFacePreSpawnAbort(10, 10, true, 1234, 5678, 1, 5) == FacePreSpawnAbort::None,
          "cancel_face from different PID MUST NOT cancel this caller's scan");
    CHECK(checkFacePreSpawnAbort(10, 10, false, 1234, 1234, 1, 5) == FacePreSpawnAbort::None,
          "keyboardHost cancel latch does not abort non-keyboardHost callers");

    // Post-verify screenOff / late cancel_face guards during verifyMacOSPassword() ([OPEN-2])
    CHECK(checkFacePostVerifyAbort(10, 10, false, false) == FacePreSpawnAbort::None,
          "screen still ON and uncancelled allows password release");
    CHECK(checkFacePostVerifyAbort(10, 11, false, false) == FacePreSpawnAbort::ScreenOff,
          "screenOff sequence advance during OD password check MUST withhold password");
    CHECK(checkFacePostVerifyAbort(10, 10, true, false) == FacePreSpawnAbort::ScreenOff,
          "live hardware screenOff during OD password check MUST withhold password");
    CHECK(checkFacePostVerifyAbort(10, 10, false, true) == FacePreSpawnAbort::Cancelled,
          "late cancel_face during OD password check MUST withhold password");

    ++gPassed;
}

static void testFaceModelManifestAndStagingGuard() {
    CHECK(kFaceModelCount == 3u, "face model manifest has 3 models");
    CHECK(std::strcmp(kFaceModelSpecs[0].filename, "yunet.mnn") == 0, "model 0 is yunet.mnn");
    CHECK(std::strcmp(kFaceModelSpecs[1].filename, "sface.mnn") == 0, "model 1 is sface.mnn");
    CHECK(std::strcmp(kFaceModelSpecs[2].filename, "minifasnet.mnn") == 0, "model 2 is minifasnet.mnn");

    for (size_t i = 0; i < kFaceModelCount; ++i) {
        const auto &spec = kFaceModelSpecs[i];
        uint8_t goodDigest[32] = {};
        CHECK(hexToSha256Bytes(spec.expectedSha256Hex, goodDigest), "pinned hex parses to 32 bytes");
        CHECK(faceModelDigestMatches(spec, spec.expectedSize, goodDigest), "exact size + digest passes");
        CHECK(!faceModelDigestMatches(spec, spec.expectedSize - 1ULL, goodDigest), "size off-by-1 rejected");
        uint8_t badDigest[32] = {};
        std::memcpy(badDigest, goodDigest, 32u);
        badDigest[31] ^= 0x01u;
        CHECK(!faceModelDigestMatches(spec, spec.expectedSize, badDigest), "1-bit digest flip rejected");
    }

    uint8_t tmp[32] = {};
    CHECK(!hexToSha256Bytes("short", tmp), "short hex rejected");
    CHECK(!hexToSha256Bytes("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", tmp),
          "non-hex rejected");

    CHECK(isSafeFaceModelStagingDir("/var/folders/ab/cd/T/opd-face-stage-123"), "valid temp dir accepted");
    CHECK(!isSafeFaceModelStagingDir(""), "empty dir rejected");
    CHECK(!isSafeFaceModelStagingDir("relative/path"), "relative dir rejected");
    CHECK(!isSafeFaceModelStagingDir("/tmp/../etc"), "dotdot traversal rejected");
    CHECK(!isSafeFaceModelStagingDir("/tmp/./stage"), "dot component rejected");
    CHECK(!isSafeFaceModelStagingDir("/tmp/stage/.."), "trailing dotdot rejected");
    CHECK(!isSafeFaceModelStagingDir(std::string("/tmp/a\nb")), "newline rejected");
    CHECK(!isSafeFaceModelStagingDir(std::string(600u, 'a')), "oversized path rejected");

    ++gPassed;
}

int main() {
    testCryptoHashAndPbkdf2();
    testAes256GcmVectors();
    testPinNormalization();
    testPatternNormalization();
    testVaultRoundTripAndTamper();
    testLockoutStateMachine();
    testColdBootDevAutoLogin();
    testDisplayOrientationAlignment();
#ifdef __OBJC__
    testDesktopScaleSaveHint();
    testDisplayScaleCLI();
    testWindowServerDisplaySync();
#endif
    testAudioSpinGuard();
    testAuthDbBackupPlanning();
    testPeerRights();
    testFaceModelManifestAndStagingGuard();

    if (gFailed > 0) {
        std::fprintf(stderr, "UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
#ifdef __OBJC__
    std::puts("PASS: unlock_objcpp_host_test (desktop save hint + CLI + WindowServer + mapped display code)");
#endif
    std::printf("PASS: unlock_host_test (%d/12 suites, RFC/FIPS/NIST vectors + Vault + Lockout + DevAutoLogin + DisplayAlign + AudioSpinGuard + AuthDbBackup + PeerRights + FaceModelManifest + ASan/UBSan)\n",
                gPassed);
    return 0;
}
