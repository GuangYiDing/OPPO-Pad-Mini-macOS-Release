// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency shared policy for Plan B Hybrid Dual-Track
// 120Hz Curtain Lock + 6 Mobile Sleep/Battery Iron Rules.
//
// Shared by:
//   - opd-unlockd (root authoritative lock state, crash watchdog, passive escalation)
//   - OPDIdleDisplayMonitor (12s lockscreen auto-screen-off + idle-lock session confirmation)
//   - OPDCameraExtension (verifies root-owned /var/run/opd-unlock-curtain.state for Face Bridge)
//   - tests/face_host_test.cpp (same-source Gate C host unit tests)

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace opd_curtain {

constexpr const char *kCurtainStateFilePath     = "/var/run/opd-unlock-curtain.state";
constexpr const char *kScreenStateNotifyName    = "org.unixnu.opdunlock.screen-state";

// Iron Rule #4: iOS-style short auto-screen-off while lockscreen curtain is lit & idle.
constexpr uint64_t kDefaultAutoScreenOffSec     = 12ULL;
// User-configurable lockscreen short auto-screen-off preference (0 = System/default, or 5/10/15/30s).
constexpr uint32_t kDefaultLockIdleAutoOffSec   = 0u;
// Iron Rule #6: Passive sleep-duration escalation (0 timer wakeups during deep sleep).
constexpr uint64_t kDefaultMaxSleepNoPinMs      = 4ULL * 3600ULL * 1000ULL;
// Server holds face token 5s longer than client's 30s visual expiry so a swipe started at 29.9s never races expiry.
constexpr uint64_t kFaceVerifiedTokenTtlMs      = 35000ULL;
constexpr uint32_t kMaxConsecutiveFaceFails     = 5u;

constexpr bool isValidLockIdleAutoOffSec(uint32_t sec) {
    return sec == 0u || sec == 5u || sec == 10u || sec == 15u || sec == 30u;
}

constexpr uint64_t effectiveCurtainAutoScreenOffSec(uint32_t userLockIdleSec) {
    if (userLockIdleSec == 0u || !isValidLockIdleAutoOffSec(userLockIdleSec)) {
        return kDefaultAutoScreenOffSec;
    }
    return static_cast<uint64_t>(userLockIdleSec);
}

struct CurtainConfig {
    uint64_t autoScreenOffSec   = kDefaultAutoScreenOffSec;
    uint64_t maxSleepNoPinMs    = kDefaultMaxSleepNoPinMs;
    uint64_t faceTokenTtlMs     = kFaceVerifiedTokenTtlMs;
    uint32_t maxConsecFaceFails = kMaxConsecutiveFaceFails;
};

struct CurtainSnapshot {
    bool     active            = false;
    int32_t  ownerPid          = -1;
    uint32_t ownerUid          = 0u;
    uint64_t ownerBirthUs      = 0ULL;
    uint64_t lockedMonoMs      = 0ULL;
    uint64_t lastTouchMonoMs   = 0ULL;
    uint64_t lockEpoch         = 0ULL;
    uint64_t faceToken         = 0ULL;
    uint64_t faceTokenIssuedMs = 0ULL;
};

enum class EscalationReason : uint32_t {
    None             = 0u,
    SleepDuration    = 1u,
    ConsecutiveFails = 2u,
    ClockRollback    = 3u,
};

class CurtainPolicy {
public:
    explicit CurtainPolicy(CurtainConfig cfg = {}) : cfg_(cfg) {}

    bool isActive() const { return st_.active; }
    const CurtainSnapshot &state() const { return st_; }
    const CurtainConfig &config() const { return cfg_; }

    void setAutoScreenOffSec(uint64_t sec) {
        cfg_.autoScreenOffSec = sec;
    }

    void activate(int32_t pid, uint32_t uid, uint64_t birthUs, uint64_t nowMonoMs, uint64_t hwEpoch) {
        st_.active            = true;
        st_.ownerPid          = pid;
        st_.ownerUid          = uid;
        st_.ownerBirthUs      = birthUs;
        st_.lockedMonoMs      = nowMonoMs;
        st_.lastTouchMonoMs   = nowMonoMs;
        st_.lockEpoch         = hwEpoch;
        st_.faceToken         = 0ULL;
        st_.faceTokenIssuedMs = 0ULL;
    }

    void deactivate() {
        st_ = CurtainSnapshot{};
    }

    bool isOwner(int32_t pid, uint32_t uid, uint64_t birthUs) const {
        return st_.active && pid > 1 && st_.ownerPid == pid &&
               st_.ownerUid == uid && birthUs != 0ULL && st_.ownerBirthUs == birthUs;
    }

    void recordTouch(uint64_t nowMonoMs) {
        if (!st_.active) return;
        if (nowMonoMs >= st_.lastTouchMonoMs) {
            st_.lastTouchMonoMs = nowMonoMs;
        }
    }

    // Iron Rule #2: Screen off immediately invalidates any pending verified face token.
    void onScreenOff() {
        st_.faceToken = 0ULL;
        st_.faceTokenIssuedMs = 0ULL;
    }

    uint64_t issueFaceVerifiedToken(uint64_t nowMonoMs, uint64_t nonce) {
        // Fail closed if CSPRNG returned 0 or curtain is inactive (never fall back to predictable timestamp).
        if (!st_.active || nonce == 0ULL) return 0ULL;
        st_.faceToken = nonce;
        st_.faceTokenIssuedMs = nowMonoMs;
        return nonce;
    }

    bool consumeFaceVerifiedToken(uint64_t token, uint64_t nowMonoMs) {
        if (!st_.active || token == 0ULL || st_.faceToken == 0ULL || token != st_.faceToken) {
            return false;
        }
        const bool valid = (nowMonoMs >= st_.faceTokenIssuedMs) &&
                           ((nowMonoMs - st_.faceTokenIssuedMs) < cfg_.faceTokenTtlMs);
        st_.faceToken = 0ULL;
        st_.faceTokenIssuedMs = 0ULL;
        return valid;
    }

    // Iron Rule #6: Zero-wakeup passive sleep-duration & failure-count escalation check on wake.
    EscalationReason checkPassiveEscalation(uint64_t nowMonoMs, uint32_t consecutiveFaceFails) const {
        if (!st_.active) return EscalationReason::None;
        if (consecutiveFaceFails >= cfg_.maxConsecFaceFails) {
            return EscalationReason::ConsecutiveFails;
        }
        if (nowMonoMs < st_.lockedMonoMs) {
            return EscalationReason::ClockRollback;
        }
        if (cfg_.maxSleepNoPinMs > 0ULL && (nowMonoMs - st_.lockedMonoMs) >= cfg_.maxSleepNoPinMs) {
            return EscalationReason::SleepDuration;
        }
        return EscalationReason::None;
    }

    // Iron Rule #4: iOS-style ~12s auto-screen-off when curtain is lit & idle without touch/face/DP.
    bool shouldAutoScreenOff(bool screenOff,
                             bool hwClear,
                             uint64_t wakeAgeSec,
                             uint64_t hidIdleSec,
                             uint64_t inputAgeSec,
                             uint64_t nowMonoMs) const {
        if (!st_.active || screenOff || !hwClear || cfg_.autoScreenOffSec == 0ULL) return false;
        uint64_t touchAgeSec = 0ULL;
        if (nowMonoMs >= st_.lastTouchMonoMs) {
            touchAgeSec = (nowMonoMs - st_.lastTouchMonoMs) / 1000ULL;
        }
        uint64_t minIdle = wakeAgeSec;
        if (hidIdleSec < minIdle) minIdle = hidIdleSec;
        if (inputAgeSec < minIdle) minIdle = inputAgeSec;
        if (touchAgeSec < minIdle) minIdle = touchAgeSec;
        return minIdle >= cfg_.autoScreenOffSec;
    }

    // Remaining seconds until 12s auto-screen-off (for smart zero-spin timer scheduling).
    uint64_t secondsUntilAutoScreenOff(uint64_t wakeAgeSec,
                                       uint64_t hidIdleSec,
                                       uint64_t inputAgeSec,
                                       uint64_t nowMonoMs) const {
        if (!st_.active || cfg_.autoScreenOffSec == 0ULL) return UINT64_MAX;
        uint64_t touchAgeSec = (nowMonoMs >= st_.lastTouchMonoMs)
                                   ? ((nowMonoMs - st_.lastTouchMonoMs) / 1000ULL)
                                   : 0ULL;
        uint64_t minIdle = wakeAgeSec;
        if (hidIdleSec < minIdle) minIdle = hidIdleSec;
        if (inputAgeSec < minIdle) minIdle = inputAgeSec;
        if (touchAgeSec < minIdle) minIdle = touchAgeSec;
        return (minIdle >= cfg_.autoScreenOffSec) ? 0ULL : (cfg_.autoScreenOffSec - minIdle);
    }

private:
    CurtainConfig   cfg_;
    CurtainSnapshot st_;
};

// Wire format for root-owned /var/run/opd-unlock-curtain.state (0644 root:wheel).
// Allows OPDCamera.systemextension to independently verify Hot Curtain lock state.
inline std::string serializeCurtainStateFile(bool active, int32_t pid, uint32_t uid, uint64_t epoch) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "active=%u pid=%d uid=%u epoch=%llu\n",
                  active ? 1u : 0u, static_cast<int>(pid), static_cast<unsigned>(uid),
                  static_cast<unsigned long long>(epoch));
    return std::string(buf);
}

inline bool parseCurtainStateFile(const std::string &text,
                                  bool &outActive,
                                  int32_t &outPid,
                                  uint32_t &outUid,
                                  uint64_t &outEpoch) {
    unsigned act = 0u, uid = 0u;
    int pid = -1;
    unsigned long long epoch = 0ULL;
    if (std::sscanf(text.c_str(), "active=%u pid=%d uid=%u epoch=%llu",
                    &act, &pid, &uid, &epoch) != 4) {
        return false;
    }
    if (act > 1u) return false;
    if (act == 1u && (pid <= 1 || uid < 500u)) return false;
    outActive = (act == 1u);
    outPid    = static_cast<int32_t>(pid);
    outUid    = static_cast<uint32_t>(uid);
    outEpoch  = static_cast<uint64_t>(epoch);
    return true;
}

// Single authoritative lockscreen auto-screen-off decision unified across:
//   - Plan B Hot Curtain Lock (default 12s when userLockIdleSec == 0; overridden to 5/10/15/30s otherwise)
//   - Non-curtain lockscreens (LoginWindow / Native Aqua): use the finite system timeout when userLockIdleSec == 0
//     (follows macOS Lock Screen Display Sleep Timer); active at 5/10/15/30s otherwise.
// Unlocked desktop (sessionLocked == false && curtainLocked == false) ALWAYS returns inactive/false.
struct LockAutoOffDecision {
    bool     active      = false;
    bool     shouldOff   = false;
    uint64_t secondsLeft = UINT64_MAX;
};

// A confirmed lock owns the panel timeout. Desktop power assertions remain
// effective everywhere else, including unlocked grace-period wakes.
struct DisplayEligibility {
    bool desktop, locked;
};

inline DisplayEligibility displayEligibility(const LockAutoOffDecision &lock,
                                              bool valid, bool assertionsClear) {
    return {valid && !lock.active && assertionsClear, valid && lock.active && lock.shouldOff};
}

inline LockAutoOffDecision evaluateLockScreenAutoOff(bool sessionLocked,
                                                     bool curtainLocked,
                                                     bool curtainShouldOff,
                                                     uint64_t curtainSecondsLeft,
                                                     uint32_t userLockIdleSec,
                                                     bool screenOff,
                                                     bool hwClear,
                                                     uint64_t wakeAgeSec,
                                                     uint64_t hidIdleSec,
                                                     uint64_t inputAgeSec,
                                                     uint64_t systemTimeout = UINT64_MAX) {
    LockAutoOffDecision d;
    if (curtainLocked) {
        d.active      = (curtainSecondsLeft != UINT64_MAX);
        // A due result sampled under a shorter preset cannot override the current minimum.
        const uint64_t minimum = effectiveCurtainAutoScreenOffSec(userLockIdleSec);
        d.shouldOff = sessionLocked && !screenOff && hwClear && curtainShouldOff &&
                      wakeAgeSec >= minimum && hidIdleSec >= minimum && inputAgeSec >= minimum;
        d.secondsLeft = curtainSecondsLeft;
        return d;
    }
    if (!sessionLocked || !isValidLockIdleAutoOffSec(userLockIdleSec)) {
        return d;
    }
    const uint64_t targetSec = userLockIdleSec ? userLockIdleSec : systemTimeout;
    if (!targetSec || targetSec == UINT64_MAX) return d;
    uint64_t minIdle = wakeAgeSec;
    if (hidIdleSec < minIdle) minIdle = hidIdleSec;
    if (inputAgeSec < minIdle) minIdle = inputAgeSec;
    d.active      = true;
    d.secondsLeft = (minIdle >= targetSec) ? 0ULL : (targetSec - minIdle);
    d.shouldOff   = !screenOff && hwClear && (minIdle >= targetSec);
    return d;
}

// Native Aqua can lock without a panel edge. Only cap polling on a lit,
// unblocked panel with an explicit preset. Locked sessions use their deadline.
inline uint32_t lockDiscoveryMs(uint32_t preset, bool transitioning, bool locked) {
    if (!preset || locked || !isValidLockIdleAutoOffSec(preset)) return UINT32_MAX;
    return transitioning ? 500u : 4000u;
}

inline bool lockSubmissionValid(uint32_t preset, uint32_t currentPreset,
                                bool curtain, bool currentCurtain, bool stillDue) {
    return stillDue && preset == currentPreset && curtain == currentCurtain;
}

// Strict single-field JSON wire format for 0600 root:wheel lock_idle.json.
// Truncated, duplicate, leading-zero, or out-of-range values fail closed to 0 (System/default).
inline std::string serializeLockIdleJson(uint32_t sec) {
    const uint32_t safe = isValidLockIdleAutoOffSec(sec) ? sec : kDefaultLockIdleAutoOffSec;
    return "{\"lockIdleAutoOffSec\":" + std::to_string(safe) + "}\n";
}

inline uint32_t parseLockIdleJson(std::string_view json) {
    auto trim = [&] {
        auto start = json.find_first_not_of(" \t\r\n");
        json.remove_prefix(start == json.npos ? json.size() : start);
    };
    auto consume = [&](std::string_view token) {
        if (json.substr(0, token.size()) != token) return false;
        json.remove_prefix(token.size());
        trim();
        return true;
    };
    trim();
    if (!consume("{") || !consume("\"lockIdleAutoOffSec\"") || !consume(":") || json.empty()) {
        return kDefaultLockIdleAutoOffSec;
    }
    const bool leadingZero = (json.front() == '0');
    uint32_t val = 0u;
    size_t digits = 0u;
    while (!json.empty() && json.front() >= '0' && json.front() <= '9') {
        if (digits >= 4u) return kDefaultLockIdleAutoOffSec;
        val = val * 10u + static_cast<uint32_t>(json.front() - '0');
        json.remove_prefix(1);
        ++digits;
    }
    if (digits == 0u || (leadingZero && digits > 1u)) return kDefaultLockIdleAutoOffSec;
    trim();
    if (!consume("}") || !json.empty()) return kDefaultLockIdleAutoOffSec;
    return isValidLockIdleAutoOffSec(val) ? val : kDefaultLockIdleAutoOffSec;
}

// Pack hardware (epoch, screenOff) into a 64-bit notify_set_state payload.
inline uint64_t packScreenNotifyState(uint64_t epoch, bool screenOff) {
    return (epoch << 1) | (screenOff ? 1ULL : 0ULL);
}

inline void unpackScreenNotifyState(uint64_t packed, uint64_t &outEpoch, bool &outScreenOff) {
    outScreenOff = (packed & 1ULL) != 0ULL;
    outEpoch     = (packed >> 1);
}

} // namespace opd_curtain
