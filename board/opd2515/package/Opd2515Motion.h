// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lifting the tablet lights the dark screen: what the sensor hub in the audio processor says about it, and what follows. No kernel in here
// (Opd2515Sensors.cpp, Opd2515Buttons.cpp, tests/motion_host_test.cpp).
//
// The hub does the recognising, as in the stock system; the driver only decides whether the screen may come on, and makes it dark again when nobody
// uses it. What the numbers of pick_up_motion mean comes from the stock programs that listen to the same stream: 0 = lifted, 1 = put down.
#ifndef OPD2515_MOTION_H
#define OPD2515_MOTION_H
#include <stdint.h>

namespace opd2515_motion {

// The numbers of an event come in thousandths.
constexpr bool isLift(uint32_t count, int32_t milli) { return count >= 1u && milli == 0; }

// The hub looks out for a lift only while the screen is dark and the system awake: asleep, the audio processor has to rest as well.
constexpr bool streamWanted(bool on, bool asleep, bool dark) { return on && !asleep && dark; }

// The stream begins with the last state, which is no movement, and somebody who has just pressed the power key still has the tablet in the hand.
// By then the lock screen is drawn as well (opd2515_buttons_is_sleep_paced).
constexpr uint64_t kSettleMs = 3000u;
constexpr bool settled(uint64_t sinceMs, uint64_t ms) { return ms - sinceMs >= kSettleMs; }

constexpr uint64_t kShownMs = 8000u;     // lit for so long when nobody uses the tablet
constexpr uint64_t kUsedMs = 30000u;     // after the last touch or key, while the lock screen is still there; the unlock ends it for good
constexpr uint64_t kPressMs = 1000u;     // a press this soon after the light was meant to light the screen
constexpr uint32_t kUnusedMost = 3u;     // so often in a row without an unlock, as in a bag that is carried about (where the glass is touched, too),
constexpr uint64_t kPauseMs = 600000u;   // then no more for ten minutes, or until somebody has switched the screen

// When was the tablet used last? Ticks of one clock, 0 = never or not known. The wake itself sends a key and a nudge of the pointer, and both count
// as input everywhere: `pulse` is when they were through, ~0 = they are on their way. Read it after the others.
struct Signs {
    uint64_t touch;   // the glass
    uint64_t own;     // this driver's keyboard, trackpad, mouse and pen
    uint64_t keys;    // the tablet's own keys
    uint64_t macos;   // whatever macOS takes for input, keyboards and mice of Apple's drivers among it; it hears of the pulse up to `late` later
    uint64_t pulse;
};
constexpr uint64_t lastUse(const Signs &s, uint64_t late) {
    uint64_t at = s.touch > s.keys ? s.touch : s.keys;
    if (s.own > s.pulse && s.own > at) at = s.own;
    if (s.macos > s.pulse && s.macos - s.pulse > late && s.macos > at) at = s.macos;
    return at;
}
constexpr uint64_t kPulseLateMs = 1000u;

// The number in what a property writes: <integer size="64" ID="0">0x2540be400</integer>. 0 = none.
inline uint64_t numberIn(const char *xml) {
    while (xml && *xml != '\0' && *xml != '>') ++xml;
    if (!xml || xml[0] != '>' || xml[1] != '0' || xml[2] != 'x') return 0u;
    uint64_t v = 0u;
    for (xml += 3; *xml != '\0' && *xml != '<'; ++xml) {
        const uint32_t d = *xml >= '0' && *xml <= '9' ? static_cast<uint32_t>(*xml - '0') : *xml >= 'a' && *xml <= 'f' ? static_cast<uint32_t>(*xml - 'a') + 10u : 16u;
        if (d > 15u || (v >> 60) != 0u) return 0u;
        v = v << 4 | d;
    }
    return v;
}

enum class Answer : uint32_t { kLight, kLit, kKey, kCovered, kRests, kCount };
struct Now {
    bool dark;
    bool key;          // the power key is down: it decides by itself
    bool covered;      // under a closed cover nobody looks at the screen
    uint64_t screen;   // the number of the screen's present state: every switch makes a new one, whoever it was
    uint64_t ms;
};

// The lock screen is there. On the way into a sleep XNU calls every session locked, also one without a password: not to be taken for a lock screen,
// or its end would look like an unlock.
constexpr bool lockScreenShown(bool consoleLocked, bool sleepOnItsWay) { return consoleLocked && !sleepOnItsWay; }

// One lift after the other. All of it belongs to one thread.
struct Lifts {
    bool lit = false;       // by a lift, and it is still this one's to make it dark again
    bool later = false;     // a lift came while the system went to sleep: the screen comes on with the wake
    bool locked = false;    // the lock screen was there when it was lit
    uint32_t asked = 0u;    // how often the screen had been asked for, this lift included
    uint64_t made = 0u;     // the state that was made last here, lit or dark again
    uint64_t atMs = 0u;     // when it was lit
    uint64_t endMs = 0u;    // when to look whether it is still needed
    uint32_t unused = 0u;   // in a row, never more than ten minutes apart

    Answer ask(const Now &n) {
        if (n.screen != made) unused = 0u;   // somebody else has switched it since
        if (!n.dark) return Answer::kLit;
        if (n.key) return Answer::kKey;
        if (n.covered) return Answer::kCovered;
        if (n.ms - atMs >= kPauseMs) unused = 0u;
        return unused >= kUnusedMost ? Answer::kRests : Answer::kLight;
    }
    void somebody() {
        lit = later = false;
        unused = 0u;
    }
    void shown(uint64_t screen, uint32_t requests, bool lockScreen, uint64_t ms) {
        lit = true;
        later = false;
        locked = lockScreen;
        asked = requests;
        made = screen;
        atMs = ms;
        endMs = ms + kShownMs;
    }
    // The lift came too late, the system is going to sleep: its request, the last one so far, is carried out with the wake.
    void waits(uint32_t requests) {
        lit = false;   // the light before it is over, whoever has ended it
        later = true;
        asked = requests;
    }
    bool comes(uint32_t requests) const { return later && requests == asked; }
    // A sleep that has found the screen lit ends at once. Has nobody asked for the screen since the lift that lit it? Then it stays as it is, lit or dark
    // again meanwhile.
    bool alone(uint32_t requests) const { return !later && requests != 0u && requests == asked; }
    // Is the light still this one's? Whoever has switched the screen since, or asked for it once more, has taken it over.
    bool keeps(uint64_t screen, uint32_t requests) const { return lit && screen == made && requests == asked; }
    // A press of the power key that was begun before its owner could see the light: it has lit the screen, as it would have without the lift.
    bool pressLights(uint64_t ms) {
        if (!lit || ms - atMs >= kPressMs) return false;
        somebody();
        return true;
    }
    // Time to look.
    bool due(uint64_t screen, uint32_t requests, uint64_t ms) {
        if (!lit) return false;
        if (!keeps(screen, requests)) {
            somebody();
            return false;
        }
        return ms >= endMs;
    }
    // When due: true = make it dark again, and say with over() what came of it. useMs: the last use. Somebody who has unlocked the tablet works with it,
    // and it is no longer this one's business. In front of the lock screen a touch only begins the time anew: it may have been a thumb on the glass.
    bool ends(bool lockScreen, uint64_t useMs, uint64_t ms) {
        const bool used = useMs > atMs;
        if (!lockScreen && (locked || used)) {
            somebody();
            return false;
        }
        if (used && useMs + kUsedMs > ms) {
            endMs = useMs + kUsedMs;
            return false;
        }
        return true;
    }
    void over(uint64_t screen) {   // the number of the dark state, 0 = somebody else was faster
        lit = false;
        unused = screen != 0u ? unused + 1u : 0u;
        made = screen;
    }
};

}  // namespace opd2515_motion
#endif
