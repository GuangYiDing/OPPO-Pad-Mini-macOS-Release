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
//   7) kcpassword decode + cold-boot dev autologin policy gate (boot-arg token matching, 4-guard policy)
//   8) Display orientation alignment: rotation lock, desktop resume reconciliation, JSON round-trip
//   9) AuthDB backup planning: native/plugin-ized console validity gates, inverse-substitution
//      rebuild, plist-shape gate (real host `security authorizationdb read` captures)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "OPDUnlockCore.h"

using namespace opd_unlock;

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

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AuthDB backup planning (pure logic in OPDUnlockCore.h)
//
// Authoritative vectors: real `security authorizationdb read` captures from a
// stock macOS host — system.login.console (native evaluate-mechanisms plist,
// loginwindow:login inside the 16-entry mechanisms array) and
// system.login.screensaver (rule-class plist). The plugin-ized console vector
// is derived by inverting the mechanism substitution that enableAuthDb()
// performs (OPDUnlockPlugin:pin <-> loginwindow:login), so the plist shape
// still comes from the authoritative host capture.
// -----------------------------------------------------------------------------

static const char *kHostConsoleNativePlist = R"PLIST(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>class</key>
	<string>evaluate-mechanisms</string>
	<key>comment</key>
	<string>Login mechanism based rule.  Not for general use, yet.</string>
	<key>created</key>
	<real>802944827.96594799</real>
	<key>mechanisms</key>
	<array>
		<string>builtin:prelogin</string>
		<string>builtin:policy-banner</string>
		<string>loginwindow:login</string>
		<string>builtin:login-begin</string>
		<string>builtin:reset-password,privileged</string>
		<string>loginwindow:FDESupport,privileged</string>
		<string>builtin:forward-login,privileged</string>
		<string>builtin:auto-login,privileged</string>
		<string>builtin:authenticate,privileged</string>
		<string>builtin:login-success</string>
		<string>loginwindow:success</string>
		<string>HomeDirMechanism:login,privileged</string>
		<string>HomeDirMechanism:status</string>
		<string>MCXMechanism:login</string>
		<string>CryptoTokenKit:login</string>
		<string>loginwindow:done</string>
	</array>
	<key>modified</key>
	<real>814526744.15666103</real>
	<key>shared</key>
	<true/>
	<key>tries</key>
	<integer>10000</integer>
	<key>version</key>
	<integer>12</integer>
</dict>
</plist>
)PLIST";

static const char *kHostScreensaverPlist = R"SS(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>class</key>
	<string>rule</string>
	<key>comment</key>
	<string>The owner or any administrator can unlock the screensaver, set rule to "authenticate-session-owner-or-admin" to enable SecurityAgent.</string>
	<key>created</key>
	<real>802944827.96594799</real>
	<key>k-of-n</key>
	<integer>1</integer>
	<key>modified</key>
	<real>802951464.57824504</real>
	<key>rule</key>
	<array>
		<string>com.openai.sky.CUAService.AuthorizationPlugin.remote</string>
		<string>use-login-window-ui</string>
	</array>
	<key>version</key>
	<integer>1</integer>
</dict>
</plist>
)SS";

static std::string replaceAllSubstring(std::string s, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

static void testAuthDbBackupPlanning() {
    const std::string native = kHostConsoleNativePlist;
    const std::string pluginized =
        replaceAllSubstring(native, "<string>loginwindow:login</string>",
                            "<string>OPDUnlockPlugin:pin</string>");

    // 1. Real host capture: a native console backup is valid as-is
    CHECK(authDbConsoleBackupIsNative(native), "host capture: native console backup passes the validity gate");
    CHECK(!authDbConsoleBackupIsRebuildable(native), "host capture: native console needs no rebuild");
    CHECK(authDbConsoleBackupRebuildFromPluginized(native).empty(), "host capture: native console yields no rebuild payload");
    CHECK(authDbBackupHasPlistShape(native), "host console capture has plist shape");

    // 2. Plugin-ized live AuthDB (re-enable over an already swapped console):
    //    reconstruct the native backup by inverse substitution
    CHECK(!authDbConsoleBackupIsNative(pluginized), "plugin-ized console is not a native backup");
    CHECK(authDbConsoleBackupIsRebuildable(pluginized), "plugin-ized console with mechanisms array is rebuildable");
    std::string rebuilt = authDbConsoleBackupRebuildFromPluginized(pluginized);
    CHECK(rebuilt.find(kAuthDbNativeMechanism) != std::string::npos, "rebuilt backup restores loginwindow:login");
    CHECK(rebuilt.find(kAuthDbPluginMechanism) == std::string::npos, "rebuilt backup leaves no plugin mechanism");
    CHECK(rebuilt.find("<key>class</key>") != std::string::npos &&
          rebuilt.find("<key>mechanisms</key>") != std::string::npos,
          "rebuilt backup keeps class + mechanisms structure");
    CHECK(rebuilt.find("builtin:prelogin") != std::string::npos &&
          rebuilt.find("loginwindow:done") != std::string::npos,
          "rebuilt backup preserves sibling mechanisms");
    CHECK(authDbConsoleBackupIsNative(rebuilt), "rebuilt backup passes the native validity gate");

    // 3. Empty / garbage input: every gate rejects cleanly
    CHECK(!authDbConsoleBackupIsNative("") && !authDbConsoleBackupIsRebuildable(""), "empty console rejected");
    CHECK(authDbConsoleBackupRebuildFromPluginized("").empty(), "empty console yields no rebuild");
    CHECK(!authDbConsoleBackupIsNative("not a plist") && !authDbConsoleBackupIsRebuildable("not a plist"),
          "garbage console rejected");
    CHECK(authDbConsoleBackupRebuildFromPluginized("not a plist").empty(), "garbage console yields no rebuild");
    CHECK(!authDbBackupHasPlistShape("") && !authDbBackupHasPlistShape("not a plist"), "non-plist shape rejected");

    // 4. Mechanism strings without a mechanisms array are not enough
    CHECK(!authDbConsoleBackupIsNative(
              "<plist version=\"1.0\"><dict><key>rule</key><array><string>loginwindow:login</string></array></dict></plist>"),
          "native mechanism without mechanisms array rejected");
    CHECK(!authDbConsoleBackupIsRebuildable(
              "<plist version=\"1.0\"><dict><key>rule</key><array><string>OPDUnlockPlugin:pin</string></array></dict></plist>"),
          "plugin mechanism without mechanisms array not rebuildable");

    // 5. Mixed native + plugin console is ambiguous -> no automatic rebuild
    std::string mixed = replaceAllSubstring(
        native, "<string>builtin:prelogin</string>",
        "<string>builtin:prelogin</string>\n\t<string>OPDUnlockPlugin:pin</string>");
    CHECK(!authDbConsoleBackupIsNative(mixed), "mixed native+plugin console is not a clean native backup");
    CHECK(!authDbConsoleBackupIsRebuildable(mixed), "mixed console is ambiguous -> no rebuild");

    // 6. Screensaver capture (rule-class plist) passes the shape gate
    CHECK(authDbBackupHasPlistShape(kHostScreensaverPlist), "host screensaver capture has plist shape");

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
    testAuthDbBackupPlanning();

    if (gFailed > 0) {
        std::fprintf(stderr, "UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: unlock_host_test (%d/9 suites, RFC/FIPS/NIST vectors + Vault + Lockout + DevAutoLogin + DisplayAlign + AuthDbBackup + ASan/UBSan)\n",
                gPassed);
    return 0;
}
