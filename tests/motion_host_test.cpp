// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test of Opd2515Motion.h: lifting the tablet lights the dark screen.
// The meaning of the hub's numbers is that of the stock programs which listen to the same stream (0 = lifted, 1 = put down, in thousandths here). The
// times are what the feature promises: lit for 8 s without use, 30 s after a touch in front of the lock screen, for good after the unlock, and after
// three times in a row without an unlock 10 minutes of rest. IOConsoleLocked and HIDIdleTime behave as in the public sources of XNU and IOHIDFamily.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515ButtonsProto.h"
#include "../board/opd2515/package/Opd2515Motion.h"

using namespace opd2515_motion;

namespace {

constexpr uint64_t kNever = 0u;

// The tablet as the driver sees it, in milliseconds: every switch, whoever does it, makes a new number, and every request for the screen counts, also
// one that finds it lit. The steps of the button thread are those of Opd2515Buttons.cpp.
struct Tablet {
    Lifts lifts;
    opd2515_buttons::ButtonHoldState hold{};
    uint64_t ms = 1000000u, screen = 7u;
    uint32_t requests = 0u;
    bool dark = true, covered = false, key = false, asleep = false, locked = true, onTheWay = false;
    Signs signs{};
    uint64_t changes = 0u;   // of the screen, from dark to lit and back

    void turn(bool off) {
        requests += off ? 0u : 1u;
        if (off == dark) return;
        dark = off;
        ++screen;
        ++changes;
        if (!off) signs.own = signs.macos = signs.pulse = ms;   // the wake's own key and nudge
        if (off) locked = true;                                 // whoever switches it off locks the session as well
    }
    Answer lift(uint64_t lightingMs = 0u, bool requestMeanwhile = false) {
        const Answer a = lifts.ask({dark, key, covered, screen, ms});
        if (a != Answer::kLight) return a;
        const uint32_t before = requests;
        if (asleep) {   // on the way into a sleep: remembered by the driver, the screen comes with the wake
            ++requests;
            ++screen;
            lifts.waits(before + 1u);
            return a;
        }
        turn(false);
        if (requestMeanwhile) turn(false);
        ms += lightingMs;
        lifts.shown(screen, before + 1u, lockScreenShown(locked, onTheWay), ms);
        return a;
    }
    // The parts are up again after a sleep, and the screen was found lit or somebody asked for it. person: a key is down, or one has ended the sleep.
    void wake(bool person) {
        asleep = false;
        const uint32_t before = requests;
        if (!person && lifts.alone(before)) return;
        const bool was = dark;
        turn(false);
        if (!person && lifts.comes(before) && was) lifts.shown(screen, before + 1u, false, ms);
        else lifts.somebody();
    }
    void look() {
        if (!lifts.due(screen, requests, ms)) return;
        if (!lifts.ends(locked, lastUse(signs, kPulseLateMs), ms)) return;
        turn(true);
        lifts.over(screen);
    }
    void wait(uint64_t s) {
        for (; s != 0u; --s) {
            ms += 1000u;
            look();
        }
    }
    void power(bool down) {
        const uint32_t was = hold.stableMask, now = down ? opd2515_buttons::kBtnPowerBit : 0u;
        const bool lights = down && lifts.pressLights(ms);
        if (!lifts.lit) lifts.somebody();   // the power key only
        signs.keys = ms;
        const auto step = opd2515_buttons::stepButtonTransition(hold, was, now, ms * 1000000u);
        if (lights) hold.comboUsed = true;
        if (step.triggerPowerShortTap) turn(!dark);
    }
};

void testStream() {
    assert(isLift(1u, 0) && isLift(2u, 0));
    assert(!isLift(1u, 1000));   // put down
    assert(!isLift(0u, 0));      // a message without numbers
    assert(!isLift(1u, 2000) && !isLift(1u, -1000));
    assert(streamWanted(true, false, true));                                                                    // dark and awake,
    assert(!streamWanted(false, false, true) && !streamWanted(true, true, true) && !streamWanted(true, false, false));   // and only then
    assert(!settled(5000u, 5000u) && !settled(5000u, 7999u) && settled(5000u, 8000u) && settled(0u, 8000u));
}

void testUnused() {
    Tablet t;
    assert(t.lift() == Answer::kLight && !t.dark);
    t.wait(7u);
    assert(!t.dark);
    t.wait(1u);
    assert(t.dark && t.lifts.unused == 1u);
    t.wait(3600u);
    assert(t.dark && t.changes == 2u);   // and it stays so
    // The same without a lock screen, as with an account that asks for no password.
    Tablet open;
    open.locked = false;
    assert(open.lift() == Answer::kLight);
    open.wait(8u);
    assert(open.dark && open.lifts.unused == 1u);
}

// Somebody types the password on a keyboard of Apple's driver and works on: neither the glass nor a device of this driver has seen anything.
void testUnlockedElsewhere() {
    Tablet t;
    assert(t.lift() == Answer::kLight);
    t.wait(5u);
    t.locked = false;
    t.wait(3600u);
    assert(!t.dark && t.changes == 1u && !t.lifts.lit && t.lifts.unused == 0u);
    // The password takes longer than eight seconds: macOS has heard the keys.
    Tablet slow;
    assert(slow.lift() == Answer::kLight);
    slow.wait(7u);
    slow.signs.macos = slow.ms;
    slow.wait(20u);
    assert(!slow.dark && slow.lifts.lit);
    slow.locked = false;
    slow.wait(3600u);
    assert(!slow.dark && slow.changes == 1u);
    // The session was never locked: the first use is enough.
    Tablet open;
    open.locked = false;
    assert(open.lift() == Answer::kLight);
    open.wait(5u);
    open.signs.macos = open.ms;
    open.wait(3600u);
    assert(!open.dark && open.changes == 1u && open.lifts.unused == 0u);
    // The lock screen came only after the light, as when the tablet is slow; then it is opened.
    Tablet late;
    late.locked = false;
    assert(late.lift() == Answer::kLight);
    late.wait(2u);
    late.locked = true;
    late.signs.touch = late.ms;
    late.wait(20u);
    late.locked = false;
    late.wait(3600u);
    assert(!late.dark);
}

// A thumb on the glass, the tablet goes into a bag: the time begins anew, and then it is dark.
void testTouchedButLocked() {
    Tablet t;
    assert(t.lift() == Answer::kLight);
    t.ms += 300u;
    t.signs.touch = t.ms;
    t.ms -= 300u;
    t.wait(30u);
    assert(!t.dark);
    t.wait(1u);
    assert(t.dark && t.changes == 2u && t.lifts.unused == 1u);   // nobody has unlocked it: a bag touches the glass as well
    // Every touch anew, however long somebody needs.
    t.wait(5u);
    assert(t.lift() == Answer::kLight);
    for (uint32_t k = 0u; k < 20u; ++k) {
        t.wait(7u);
        t.signs.touch = t.ms;
        t.wait(13u);
        assert(!t.dark);
    }
    t.wait(16u);
    assert(!t.dark);
    t.wait(1u);
    assert(t.dark);
    // A volume key is a use as well.
    t.wait(5u);
    assert(t.lift() == Answer::kLight);
    t.wait(6u);
    t.signs.keys = t.ms;
    t.wait(29u);
    assert(!t.dark);
    t.wait(1u);
    assert(t.dark);
}

// Lift and press the key, the old habit: whichever comes first, the screen ends lit, and a press a moment later still switches it off.
void testKeyWithTheLight() {
    for (uint64_t after : {0u, 40u, 500u, 999u}) {
        Tablet t;
        assert(t.lift(140u) == Answer::kLight);
        t.ms += after;
        t.power(true);
        t.ms += 80u;
        t.power(false);
        assert(!t.dark && t.changes == 1u);
        t.wait(3600u);
        assert(!t.dark && !t.lifts.lit);   // lit by the key, as without the lift
        t.power(true);
        t.ms += 80u;
        t.power(false);
        assert(t.dark);   // and the next press is an ordinary one
    }
    for (uint64_t after : {1000u, 3000u, 7000u}) {
        Tablet t;
        assert(t.lift(140u) == Answer::kLight);
        t.ms += after;
        t.power(true);
        t.ms += 80u;
        t.power(false);
        assert(t.dark && t.changes == 2u);
        t.wait(3600u);
        assert(t.dark && t.lifts.unused == 0u && !t.lifts.lit);
    }
    // Without a lift nothing is different.
    Tablet t;
    t.power(true);
    t.power(false);
    assert(!t.dark);
    t.power(true);
    t.power(false);
    assert(t.dark);
}

// The cover opens while the lift lights the screen: its request finds it lit, but it is the cover's from then on.
void testAskedForMeanwhile() {
    Tablet t;
    assert(t.lift(140u, true) == Answer::kLight);
    t.wait(3600u);
    assert(!t.dark && t.lifts.unused == 0u && !t.lifts.lit);
    Tablet later;
    assert(later.lift() == Answer::kLight);
    later.wait(4u);
    later.turn(false);
    later.wait(3600u);
    assert(!later.dark);
}

// Who counts as somebody that uses the tablet?
void testLastUse() {
    const uint64_t late = 100u, onTheWay = ~0ull;
    assert(lastUse({kNever, kNever, kNever, kNever, kNever}, late) == kNever);
    assert(lastUse({1001u, kNever, kNever, kNever, kNever}, late) == 1001u);                              // a finger
    assert(lastUse({1060u, 1050u, kNever, 1055u, onTheWay}, late) == 1060u);                              // also during a pulse
    assert(lastUse({kNever, kNever, 1070u, kNever, onTheWay}, late) == 1070u);                            // and a key
    assert(lastUse({kNever, 1050u, kNever, 1050u, onTheWay}, late) == kNever);                            // the wake's own key
    assert(lastUse({kNever, 1080u, kNever, 1090u, 1080u}, late) == kNever);
    assert(lastUse({kNever, 1080u, kNever, 1180u, 1085u}, late) == kNever);                               // macOS hears of it a little later
    assert(lastUse({kNever, 1080u, kNever, 1185u, 1085u}, late) == kNever && lastUse({kNever, 1080u, kNever, 1186u, 1085u}, late) == 1186u);
    assert(lastUse({kNever, 1200u, kNever, 1080u, 1085u}, late) == 1200u);                                // the on-screen keyboard after it
    assert(lastUse({900u, 1010u, 950u, 960u, 400u}, late) == 1010u);                                      // the latest of all, with an old pulse
    assert(lastUse({900u, 950u, 1010u, 960u, 400u}, late) == 1010u && lastUse({900u, 950u, 960u, 1010u, 400u}, late) == 1010u);
    // The wake's nudge reaches HIDIdleTime within a second: 900 ms after it is nobody.
    assert(lastUse({kNever, kNever, kNever, 1900u, 1000u}, kPulseLateMs) == kNever && lastUse({kNever, kNever, kNever, 2100u, 1000u}, kPulseLateMs) == 2100u);
    // A use counts from after the light on.
    Lifts l;
    l.shown(5u, 1u, true, 1000u);
    assert(l.due(5u, 1u, 9000u) && l.ends(true, 1000u, 9000u));
    assert(!l.ends(true, 1001u, 9000u) && !l.due(5u, 1u, 31000u) && l.due(5u, 1u, 31001u) && l.ends(true, 1001u, 31001u));
}

// What XNU's OSNumber::serialize writes, for 10 s and for less than 2^32 ns.
void testNumber() {
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x2540be400</integer>") == 10000000000ull);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x3b9aca00</integer>") == 1000000000ull);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0xffffffffffffffff</integer>") == ~0ull);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x0</integer>") == 0u && numberIn("<integer size=\"64\" IDREF=\"0\"/>") == 0u);
    assert(numberIn(nullptr) == 0u && numberIn("") == 0u && numberIn("<string>0") == 0u && numberIn("<x>12</x>") == 0u);
    assert(numberIn("<x>0x12 4</x>") == 0u && numberIn("<x>0x12345678123456789</x>") == 0u);
}

// Carried about in a bag: a lift every minute, nobody looks.
void testBag() {
    Tablet t;
    uint32_t lit = 0u, rests = 0u;
    for (uint32_t minute = 0u; minute < 60u; ++minute) {
        const Answer a = t.lift();
        lit += a == Answer::kLight ? 1u : 0u;
        rests += a == Answer::kRests ? 1u : 0u;
        t.wait(60u);
        assert(t.dark);
    }
    // Lit in the minutes 0, 1 and 2, then not before minute 12, ten after the last light: five such rounds an hour.
    assert(lit == 15u && rests == 45u);
    // The same with something that touches the glass each time.
    Tablet touched;
    lit = 0u;
    for (uint32_t minute = 0u; minute < 60u; ++minute) {
        if (touched.lift() == Answer::kLight) {
            ++lit;
            touched.ms += 2000u;
            touched.signs.touch = touched.ms;
        }
        touched.wait(58u);
        assert(touched.dark);
    }
    assert(lit == 15u);
    // Somebody who looks at the lock screen now and then never comes to the pause.
    Tablet looks;
    for (uint32_t k = 0u; k < 50u; ++k) {
        assert(looks.lift() == Answer::kLight);
        looks.wait(601u);
        assert(looks.dark);
    }
    // Two in a row, a long time nothing, and the count begins anew.
    Tablet two;
    for (uint32_t k = 0u; k < 5u; ++k) {
        assert(two.lift() == Answer::kLight);
        two.wait(k == 1u ? 601u : 20u);
    }
    assert(two.lift() == Answer::kRests);
}

void testPauseEndsWithSomebody() {
    Tablet t;
    uint64_t last = 0u;
    for (uint32_t k = 0u; k < 3u; ++k) {
        last = t.ms;
        assert(t.lift() == Answer::kLight);
        t.wait(20u);
    }
    assert(t.lift() == Answer::kRests);
    Tablet other = t;
    other.ms = last + 599999u;   // ten minutes from the last light, to the millisecond
    assert(other.lift() == Answer::kRests);
    other.ms = last + 600000u;
    assert(other.lift() == Answer::kLight);
    t.turn(false);   // the power key, the cover
    t.wait(30u);
    assert(!t.dark && t.lift() == Answer::kLit);   // not ours, so it does not go dark
    t.turn(true);
    t.wait(5u);
    assert(t.lift() == Answer::kLight);
    // Two for nothing, then one that is used: the count begins again.
    t.wait(20u);
    assert(t.lift() == Answer::kLight);
    t.locked = false;
    t.wait(20u);
    assert(!t.dark);
    t.turn(true);
    for (uint32_t k = 0u; k < 3u; ++k) {
        assert(t.lift() == Answer::kLight);
        t.wait(20u);
    }
    assert(t.lift() == Answer::kRests);
}

void testKeyAndCover() {
    Tablet t;
    t.key = true;
    assert(t.lift() == Answer::kKey && t.dark);
    t.key = false;
    t.covered = true;
    assert(t.lift() == Answer::kCovered && t.dark);
    t.covered = false;
    // Switched twice by somebody else between two looks: the screen is lit as before, but no longer by the lift.
    assert(t.lift() == Answer::kLight);
    t.turn(true);
    t.turn(false);
    t.wait(60u);
    assert(!t.dark && t.lifts.unused == 0u);
    // Made dark by somebody else, as by a sleep: not one that nobody has used.
    t.turn(true);
    assert(t.lift() == Answer::kLight);
    t.wait(2u);
    t.turn(true);
    t.wait(60u);
    assert(t.dark && t.lifts.unused == 0u && !t.lifts.lit);
    // Somebody was faster than the end of the eight seconds.
    assert(t.lift() == Answer::kLight);
    t.ms += 8000u;
    assert(t.lifts.due(t.screen, t.requests, t.ms) && t.lifts.ends(true, kNever, t.ms));
    t.lifts.over(0u);
    assert(!t.lifts.lit && t.lifts.unused == 0u);
}

void testOnTheWayToSleep() {
    Tablet t;
    t.asleep = true;
    assert(t.lift() == Answer::kLight && t.dark && !t.lifts.lit && t.lifts.later);
    t.wait(20u);
    assert(t.dark);
    t.wake(false);                      // the wake lights the screen, and from then on it is an ordinary lift
    assert(!t.dark && t.lifts.lit && !t.lifts.later);
    t.wait(7u);
    assert(!t.dark);
    t.wait(1u);
    assert(t.dark && t.lifts.unused == 1u);
    // XNU calls the session locked while the system sleeps. Without a password it never was, and that is no unlock.
    Tablet open;
    open.asleep = true;
    assert(open.lift() == Answer::kLight);
    open.wake(false);
    open.locked = false;
    open.wait(8u);
    assert(open.dark);
    // A key has ended the sleep, or somebody has asked for the screen after the lift: it stays lit.
    for (uint32_t how = 0u; how < 2u; ++how) {
        Tablet key;
        key.asleep = true;
        assert(key.lift() == Answer::kLight);
        if (how == 1u) ++key.requests;
        key.wake(how == 0u);
        assert(!key.dark && !key.lifts.lit && !key.lifts.later);
        key.wait(3600u);
        assert(!key.dark);
    }
}

// The lift lights the screen when macOS has dropped graphics already: the sleep finds it lit and ends at once. That is nobody at the tablet.
void testSleepFindsItLit() {
    for (uint64_t after : {0u, 40u, 3000u}) {
        Tablet t;
        assert(t.lift() == Answer::kLight);
        t.ms += after;
        t.wake(false);
        assert(!t.dark && t.lifts.lit);
        t.wait(8u);
        assert(t.dark && t.changes == 2u && t.lifts.unused == 1u);
        t.wait(36000u);
        assert(t.dark);
    }
    Tablet twice;   // and a second sleep that begins meanwhile
    assert(twice.lift() == Answer::kLight);
    twice.wake(false);
    twice.ms += 2000u;
    twice.wake(false);
    twice.wait(8u);
    assert(twice.dark);
    // The light is over before the parts are up again, unused, after a touch in front of the lock screen, or by the power key: it stays dark.
    for (uint32_t how = 0u; how < 3u; ++how) {
        Tablet t;
        assert(t.lift() == Answer::kLight);
        t.wait(2u);
        if (how == 1u) t.signs.touch = t.ms;
        if (how == 2u) {
            t.power(true);
            t.power(false);
        }
        t.wait(40u);
        assert(t.dark && t.changes == 2u);
        t.wake(false);
        t.wait(3600u);
        assert(t.dark && t.changes == 2u);
    }
    // The first look at the session comes on the way into the sleep, when XNU calls it locked: without a password that ends with the wake, and is no unlock.
    for (const bool password : {false, true}) {
        Tablet t;
        t.onTheWay = true;
        assert(t.lift() == Answer::kLight);
        t.onTheWay = false;
        t.locked = password;
        t.wake(false);
        t.wait(8u);
        assert(t.dark && t.changes == 2u);
    }
    // Made dark by the sleep itself, and lifted once more before anybody has looked: that lift's light is the new one, and it ends too.
    Tablet again;
    assert(again.lift() == Answer::kLight);
    again.turn(true);
    again.asleep = true;
    assert(again.lift() == Answer::kLight && !again.lifts.lit);
    again.look();
    again.wake(false);
    assert(!again.dark && again.lifts.lit);
    again.wait(8u);
    assert(again.dark);
    // A screen that no lift has ever lit is not a lift's.
    Tablet boot;
    boot.wake(false);
    assert(!boot.dark && !boot.lifts.lit);
    // A key is down, or the cover was opened meanwhile, or the key had lit it: the screen stays lit as before.
    for (uint32_t how = 0u; how < 3u; ++how) {
        Tablet t;
        if (how == 2u) t.turn(false);
        else assert(t.lift() == Answer::kLight);
        if (how == 1u) t.turn(false);
        t.wake(how == 0u);
        t.wait(3600u);
        assert(!t.dark && !t.lifts.lit);
    }
}

}  // namespace

int main() {
    static_assert(kSettleMs >= 3000u, "the lock screen needs 3 s to be drawn: opd2515_buttons_is_sleep_paced");
    testStream();
    testUnused();
    testUnlockedElsewhere();
    testTouchedButLocked();
    testKeyWithTheLight();
    testAskedForMeanwhile();
    testLastUse();
    testNumber();
    testBag();
    testPauseEndsWithSomebody();
    testKeyAndCover();
    testOnTheWayToSleep();
    testSleepFindsItLit();
    std::puts("PASS: motion_host_test");
    return 0;
}
