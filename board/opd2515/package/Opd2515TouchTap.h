// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch controller (GT9966) while the screen is dark: it sleeps, or a single or double tap lights the screen. What it is told, what it answers, and when it
// needs a reset. Nothing of the kernel in here (Opd2515TouchProbe.cpp, tests/touch_tap_host_test.cpp).
//
// The controller has a second firmware for the dark screen. Command 0xA6 starts it; the 32-bit mask behind it names what must NOT be reported, low
// byte first. It then scans by itself, pulls its interrupt line (GPIO 55) low when it has seen a gesture, and leaves 42 bytes. Only a reset ends it.
// Read in OPPO's public driver (gt99x6_core.c: gt_chip_get_irq_reason, gt_chip_get_gesture); the numbers of the mask's bits are those of the stock
// touch service. Seen on the tablet: after the command the firmware's name is "GEST", after a reset "9966" again.
//
// Command 0x84 puts it to sleep (goodix_brl_core.c of OPPO's public oplus_touchscreen_v2 driver: goodix_enter_sleep, sent when the panel goes off). It has
// no answer, and again only a reset ends it.
#pragma once
#include "Opd2515TouchProto.h"

namespace opd2515_touch {

constexpr uint32_t kGestureLen = 42u, kGestureHeadLen = 8u;
constexpr uint32_t kGestureDoubleTapBit = 7u, kGestureSingleTapBit = 12u;
constexpr uint8_t  kGestureCmd = 0xa6u, kGestureThere = 0x20u, kGestureDoubleTap = 0xccu, kGestureSingleTap = 0x4cu;
constexpr uint32_t kFwVersionLen = 28u, kFwPatchAt = 10u;

enum TapWakeMode : uint32_t { kTapWakeOff = 0u, kTapWakeDouble = 1u, kTapWakeSingle = 2u };

inline uint32_t gestureBitForWakeMode(uint32_t mode) {
    return mode == kTapWakeSingle ? kGestureSingleTapBit : kGestureDoubleTapBit;
}

inline uint32_t effectiveTapWakeMode(uint32_t configuredMode, bool coverClosed) {
    if (coverClosed) return kTapWakeOff;
    return (configuredMode == kTapWakeDouble || configuredMode == kTapWakeSingle) ? configuredMode : kTapWakeOff;
}

// As it goes to the command address: state, answer, length, command, the sum of the last two in two bytes.
constexpr uint8_t kSleepPacket[6] = {0x00u, 0x00u, 0x04u, 0x84u, 0x88u, 0x00u};

// The low 32 bits carry the display-sleep level and its entry generation. The
// high bit is the level; the low 31 bits advance only on an actual awake -> asleep edge.
// Repeated setters are no-ops, and a sleep/wake pulse still leaves one generation for the
// touch thread to consume before it resumes publishing input.
struct TouchSleepTransition {
    uint64_t word;
};

constexpr uint32_t kTouchSleepLevelBit = 0x80000000u;
constexpr uint32_t kTouchSleepEpochMask = kTouchSleepLevelBit - 1u;

inline uint32_t loadTouchSleepTransition(const TouchSleepTransition &state) {
    return static_cast<uint32_t>(__atomic_load_n(&state.word, __ATOMIC_ACQUIRE));
}

inline bool touchSleeping(uint32_t word) {
    return (word & kTouchSleepLevelBit) != 0u;
}

inline uint32_t touchSleepEpoch(uint32_t word) {
    return word & kTouchSleepEpochMask;
}

inline bool touchSleepTransitionPending(const TouchSleepTransition &state, uint32_t seenEpoch) {
    return touchSleepEpoch(loadTouchSleepTransition(state)) != seenEpoch;
}

// The same keyboard queue also carries non-touch commands, including UI actions.
static inline bool queuedTouchEventCurrent(const TouchSleepTransition &state, bool gesture, uint32_t epoch) {
    return !gesture || loadTouchSleepTransition(state) == epoch;
}

inline bool setTouchSleepTransition(TouchSleepTransition &state, bool sleep) {
    uint64_t old = __atomic_load_n(&state.word, __ATOMIC_ACQUIRE);
    for (;;) {
        if (touchSleeping(static_cast<uint32_t>(old)) == sleep) return false;
        uint32_t next = old & kTouchSleepEpochMask;
        if (sleep) {
            next = ((next + 1u) & kTouchSleepEpochMask) | kTouchSleepLevelBit;
        }
        const uint64_t updated = (old & ~0xffffffffULL) | next;
        if (__atomic_compare_exchange_n(&state.word, &old, updated, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

// Worker admission and report submission compete with sleep on the SAME word.
// Sleep never waits for IOKit. It invalidates later submissions while preserving
// the current writer until its in-flight report and state commit have finished.
constexpr uint64_t kTouchDispatchBusy = 1ULL << 32;
constexpr uint64_t kTouchReporting = 1ULL << 33;
constexpr uint32_t kTouchUnconditional = 0xffffffffu;  // cancellation / maintenance only
enum class TouchAdmission { Ready, Busy, Stale };

static inline TouchAdmission tryTouchDispatch(TouchSleepTransition &state, uint32_t epoch) {
    uint64_t old = __atomic_load_n(&state.word, __ATOMIC_ACQUIRE);
    for (;;) {
        if (epoch != kTouchUnconditional && static_cast<uint32_t>(old) != epoch)
            return TouchAdmission::Stale;
        if (old & kTouchDispatchBusy) return TouchAdmission::Busy;
        if (__atomic_compare_exchange_n(&state.word, &old, old | kTouchDispatchBusy, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return TouchAdmission::Ready;
    }
}

static inline void endTouchDispatch(TouchSleepTransition &state) {
    __atomic_fetch_and(&state.word, ~kTouchDispatchBusy, __ATOMIC_RELEASE);
}

// Called inside the device gate, after any wait and descriptor copy. A successful
// CAS orders this report before a racing sleep edge. Never wait inside the gate.
static inline bool beginTouchReport(TouchSleepTransition &state, uint32_t epoch) {
    uint64_t expected = kTouchDispatchBusy | epoch;
    return __atomic_compare_exchange_n(&state.word, &expected, expected | kTouchReporting, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline void endTouchReport(TouchSleepTransition &state) {
    __atomic_fetch_and(&state.word, ~kTouchReporting, __ATOMIC_RELEASE);
}

constexpr uint32_t kTouchCancelTouch    = 1u << 0;
constexpr uint32_t kTouchCancelStylus   = 1u << 1;
constexpr uint32_t kTouchCancelTrackpad = 1u << 2;
constexpr uint32_t kTouchCancelMouse    = 1u << 3;
constexpr uint32_t kTouchCancelAll      = kTouchCancelTouch | kTouchCancelStylus |
                                          kTouchCancelTrackpad | kTouchCancelMouse;

// One handoff object is shared by the touch thread and the HID sink.  The touch
// thread binds the sleep epoch before publishing a frame; HID rechecks it after
// reading the full seqlock snapshot so an old lift/down or tick is never acted on
// after a sleep edge (including an immediate sleep/wake pulse).
struct TouchHidHandoff {
    const TouchSleepTransition *sleep = nullptr;
    uint32_t epoch = 0u;
    uint32_t fullCancel = 0u;
    uint32_t delivered = 0u;
    uint32_t deliveredDevices = 0u;
    uint32_t remaining = 0u;
    uint32_t pendingDevices = 0u;
    uint32_t deferred = 0u;
    uint32_t stylusRelease = 0u;
    uint16_t stylusX = 0u;
    uint16_t stylusY = 0u;
    uint64_t captureAbs = 0ULL;
};

inline bool touchHandoffCurrent(const TouchHidHandoff &handoff) {
    if (!handoff.sleep) return false;
    const uint32_t current = loadTouchSleepTransition(*handoff.sleep);
    return !touchSleeping(current) && touchSleepEpoch(current) == handoff.epoch;
}

// Touch-thread-only cancellation latch.  A full lifecycle cancel is distinct
// from an ordinary per-slot cancelMask; it stays pending until HID acknowledges
// delivery, and a queued stylus release is never duplicated by a later cancel.
struct TouchLifecycleCancel {
    bool pending = false;
    bool stylusRelease = false;
    uint32_t pendingDevices = 0u;
    uint16_t stylusX = 0u;
    uint16_t stylusY = 0u;
    uint64_t captureAbs = 0ULL;

    void deferPenRelease(uint32_t failed, uint64_t stamp) {
        if (!failed || (pending && !pendingDevices)) return; // preserve full discovery
        pending = true;
        pendingDevices |= failed;
        captureAbs = stamp;
    }
};

inline void requestTouchLifecycleCancel(TouchLifecycleCancel &cancel, uint64_t captureAbs,
                                        bool hadStylus, uint16_t stylusX, uint16_t stylusY) {
    // Every new lifecycle edge must rediscover devices that became held since the
    // previous edge.  Keep any already-queued stylus release and its coordinates.
    cancel.pendingDevices = 0u;
    cancel.pending = true;
    cancel.captureAbs = captureAbs;
    if (hadStylus && !cancel.stylusRelease) {
        cancel.stylusRelease = true;
        cancel.stylusX = stylusX;
        cancel.stylusY = stylusY;
    }
}

inline void clearTouchLifecycleCancel(TouchLifecycleCancel &cancel) {
    cancel = TouchLifecycleCancel{};
}

inline void bindTouchLifecycleCancel(TouchHidHandoff &handoff,
                                     const TouchLifecycleCancel &cancel,
                                     const TouchSleepTransition &sleep) {
    handoff.sleep = &sleep;
    handoff.epoch = touchSleepEpoch(loadTouchSleepTransition(sleep));
    handoff.fullCancel = 1u;
    handoff.delivered = 0u;
    handoff.deliveredDevices = 0u;
    handoff.remaining = 0u;
    handoff.pendingDevices = cancel.pendingDevices;
    handoff.stylusRelease = cancel.stylusRelease ? 1u : 0u;
    handoff.stylusX = cancel.stylusX;
    handoff.stylusY = cancel.stylusY;
    handoff.captureAbs = cancel.captureAbs;
}

inline bool ackTouchLifecycleCancel(TouchLifecycleCancel &cancel, const TouchHidHandoff &handoff) {
    if (!cancel.pending) return false;
    const uint32_t requested = cancel.pendingDevices;
    const bool stylusInScope = requested == 0u || (requested & kTouchCancelStylus) != 0u;
    if ((handoff.delivered != 0u || handoff.remaining != 0u) && stylusInScope &&
        cancel.stylusRelease && (handoff.remaining & kTouchCancelStylus) == 0u) {
        cancel.stylusRelease = false;
        cancel.stylusX = 0u;
        cancel.stylusY = 0u;
    }
    if (handoff.remaining != 0u) {
        cancel.pendingDevices = handoff.remaining;
        return false;
    }
    if (handoff.delivered == 0u) return false;
    clearTouchLifecycleCancel(cancel);
    return true;
}

inline bool touchLifecycleFullDiscovery(const TouchHidHandoff &handoff) {
    return handoff.fullCancel != 0u && handoff.pendingDevices == 0u;
}

// A lifecycle cancel defers only the device(s) whose release is still pending.
// Before the first HID pass the device mask is unknown, so conservatively keep
// normal dispatch behind the cancel until the sink discovers actual state.
inline bool touchLifecycleBlocks(const TouchLifecycleCancel &cancel, uint32_t devices) {
    if (!cancel.pending) return false;
    return cancel.pendingDevices == 0u || (cancel.pendingDevices & devices) != 0u;
}

inline uint32_t touchLifecycleDeferredMask(const TouchLifecycleCancel &cancel) {
    if (!cancel.pending) return 0u;
    return cancel.pendingDevices == 0u ? kTouchCancelAll : cancel.pendingDevices;
}

// Only the HID sink knows the mode and can split a frame across destinations.
static inline bool canRouteFingerFrame(const TouchLifecycleCancel &cancel) {
    constexpr uint32_t fingers = kTouchCancelTouch | kTouchCancelTrackpad | kTouchCancelMouse;
    return (touchLifecycleDeferredMask(cancel) & fingers) != fingers;
}

inline void gestureCommand(uint32_t bit, uint8_t out[5]) {
    const uint32_t mask = ~(1u << bit);
    out[0] = kGestureCmd;
    for (uint32_t i = 0u; i < 4u; ++i) out[1u + i] = static_cast<uint8_t>(mask >> (8u * i));
}
// version: kFwVersionLen bytes at 0x10014
inline bool gestureFirmwareRuns(const uint8_t *version) { return memcmp(version + kFwPatchAt, "GEST", 4u) == 0; }

enum class Tap : uint32_t { kNothing, kDamaged, kOther, kDouble, kSingle };
inline Tap tapOf(const uint8_t d[kGestureLen]) {
    if ((d[0] & kGestureThere) == 0u) return Tap::kNothing;
    if (!goodixChecksum16LeValid(d, kGestureHeadLen) || !goodixChecksum16LeValid(d + kGestureHeadLen, kGestureLen - kGestureHeadLen)) return Tap::kDamaged;
    if (d[4] == kGestureDoubleTap) return Tap::kDouble;
    if (d[4] == kGestureSingleTap) return Tap::kSingle;
    return Tap::kOther;
}
inline bool tapMatchesWakeMode(Tap tap, uint32_t mode) {
    return (mode == kTapWakeDouble && tap == Tap::kDouble) ||
           (mode == kTapWakeSingle && tap == Tap::kSingle);
}

// GEST may change the HBP layout. Do not change the active scanner's
// protocol lock. A reset in either checksum-valid layout takes priority.
inline GoodixHbpHeader tapFrameHeader(const uint8_t head[16], uint16_t maxLen) {
    auto proto = kHbpProtoAuto;
    auto h = parseGoodixHbpHeader(head, proto, maxLen);
    if (h.status == kHbpHdrOk && h.proto == kHbpProtoLegacy14 && !h.hasReset) {
        const auto modern = parseGoodixHbpHeaderAs(head, kHbpProtoNew16, maxLen);
        if (modern.status == kHbpHdrOk && modern.hasReset) return modern;
    }
    return h;
}

// A second event may arrive during the frame burst or ACK. Retain a
// verified tap of the armed mode even if the next packet is empty or damaged.
struct TapDrain {
    const uint32_t mode;
    Tap seen = Tap::kNothing;
    bool gesture = false;
    unsigned frames = 0;
    static constexpr unsigned kMaxFrames = 2;

    bool matched() const { return tapMatchesWakeMode(seen, mode); }
    void observe(const uint8_t packet[kGestureLen]) {
        const Tap next = tapOf(packet);
        gesture = next != Tap::kNothing;
        if (gesture && !matched()) seen = next;
    }
};

// The first picture after a reset is memory that nobody has written: nearly all 0, some 0xffff. It looks like a finger. A cell of the living panel
// reads about 10000.
inline bool pictureUnwritten(const uint8_t *cells, uint32_t n) {
    uint32_t none = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t v = cells[2u * i] | static_cast<uint32_t>(cells[2u * i + 1u]) << 8u;
        none += v == 0u || v == 0xffffu ? 1u : 0u;
    }
    return none > n / 8u;
}

// What the pen has set up in the controller over Bluetooth (commands 0x69 to 0x6e; 0x6d has two forms, told apart by the low bits of its first byte).
// The pen says it once, when it connects, and a reset forgets it: so the last one of each is kept and said again.
struct PenSetup {
    static constexpr uint32_t kSlots = 7u, kMax = 16u;
    uint8_t len[kSlots] = {}, data[kSlots][kMax] = {};
    bool on = false;      // the controller has been told to look for the pen
    bool lost = false;    // a reset of ours since
    uint32_t tries = 0u;  // to say it again; one without an answer takes a tenth of a second, and nothing is read meanwhile
    void forgotten() { lost = true; tries = 0u; }
    bool due() const { return on && lost && tries < 3u; }
    void keep(const uint8_t *cmd, uint32_t n) {
        if (n == 0u || n > kMax || cmd[0] < 0x69u || cmd[0] > 0x6eu) return;
        const uint32_t slot = cmd[0] == 0x6du && n > 1u && (cmd[1] & 3u) == 2u ? kSlots - 1u : cmd[0] - 0x69u;
        len[slot] = static_cast<uint8_t>(n);
        memcpy(data[slot], cmd, n);
    }
};

// How the controller spends the time. kUnknown: something has failed on the way, nobody knows what it does now; the next look tries again.
enum Rest : uint8_t { kRunning, kWaitsForTap, kUnknown, kAsleep };

// The touch thread's part. It looks about five times a second while the screen is dark, and at once when the line falls. The chip's methods:
//   reset()     false = it does not answer             gestures()  1 = armed, 0 = failed cleanly, negative = rollback pending
//   lineOff()   true = the route is off                listen()    has the line fallen? take what is there; false = start over
//   wake()      a reset with several tries, true = it scans as usual      sleep()    only for one that scans; false = the bus reports an error
struct TapWatch {
    static constexpr uint32_t kAtOnce = 10u, kThen = 50u;
    static constexpr uint8_t kWakePolls = 15u; // 3 seconds at the 200 ms dark cadence
    Rest is = kRunning;
    bool cleanupPending = false; // the SPI/PDC route still needs restoring, even if the display is coming back
    uint32_t armedMode = kTapWakeOff; // kTapWakeDouble or kTapWakeSingle while is == kWaitsForTap
    bool refused = false;    // since the screen went dark: not asked again, or it would be reset five times a second all night
    bool wasReset = false;   // by us, and no good picture since
    bool wakeRequested = false; // tap delivered or display already returning
    uint8_t waking = 0u;
    uint32_t looks = 0u, lost = 0u;

    // tapOn/mode: double or single tap wake comes first. sleepOn: otherwise it sleeps, also after cover close or gesture refusal.
    template <class Chip> void dark(Chip &chip, bool tapOn, bool sleepOn = false) {
        darkMode(chip, tapOn ? kTapWakeDouble : kTapWakeOff, sleepOn);
    }
    template <class Chip> void darkMode(Chip &chip, uint32_t mode, bool sleepOn = false) {
        if (wakeRequested) {
            if (++waking < kWakePolls) {
                if (cleanupPending && retryDue()) disarm(chip);
                return;
            }
            wakeRequested = false;
            waking = 0u;
            if (!cleanupPending) looks = 0u;
        }
        const bool readFailed = is == kWaitsForTap && !chip.listen();
        if (readFailed) {
            is = kUnknown;
            armedMode = kTapWakeOff;
            if (wakeRequested) {
                // A failed HBP read may still deliver the wake. Leave reset
                // to lit() rather than starting GEST again on the way out.
                disarm(chip);
                return;
            }
            if (++lost > kAtOnce) refused = true;   // it does not stay with it
        }
        if (wakeRequested) return;
        const uint32_t wantMode = (!refused && (mode == kTapWakeDouble || mode == kTapWakeSingle)) ? mode : kTapWakeOff;
        const Rest want = wantMode != kTapWakeOff ? kWaitsForTap : sleepOn ? kAsleep : kRunning;
        if (is == want && (want != kWaitsForTap || armedMode == wantMode)) { looks = 0u; return; }
        if (!retryDue()) {
            // go() normally disarms the failed frame. Do it now if reset is deferred.
            if (readFailed) disarm(chip);
            return;
        }
        go(chip, want, wantMode);
    }
    template <class Chip> void lit(Chip &chip) {
        refused = false;
        lost = 0u;
        if (is != kRunning && (!cleanupPending || retryDue())) go(chip, kRunning, kTapWakeOff);
        if (!cleanupPending) looks = 0u;
        wakeRequested = false;
        waking = 0u;
    }

private:
    // Ten immediate attempts, then every 50 polls (10 s dark, 200 ms lit).
    bool retryDue() { return ++looks <= kAtOnce || looks % kThen == 0u; }

    template <class Chip> bool disarm(Chip &chip) {
        armedMode = kTapWakeOff;
        if (chip.lineOff()) {
            cleanupPending = false;
            return true;
        }
        if (!cleanupPending) looks = 1u;
        cleanupPending = true;
        is = kUnknown;
        return false;
    }
    template <class Chip> void go(Chip &chip, Rest want, uint32_t wantMode) {
        // Scanning also asserts INT. Restore the route before any mode change.
        if (!disarm(chip)) return;
        wasReset = true;
        if (want == kWaitsForTap) {
            if (!chip.reset()) { is = kUnknown; return; }
            const int armed = chip.gestures();
            if (armed > 0) { is = kWaitsForTap; armedMode = wantMode; return; }
            cleanupPending = armed < 0;
            refused = !wakeRequested;
            if (cleanupPending || wakeRequested) { is = kUnknown; return; }
        }
        const bool scans = (want == kAsleep && is == kRunning) || chip.wake();
        // A command that failed on the bus may have got out all the same: nobody knows then, and only a reset helps.
        is = !scans ? kUnknown : want != kAsleep ? kRunning : chip.sleep() ? kAsleep : kUnknown;
    }
};
static_assert(sizeof(TapWatch) == 20, "keep the existing touch watch footprint");

}  // namespace opd2515_touch
