// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of tools/tablet/OPDTouchControl/OPDAirplane.h: a tablet with two radios goes through airplane mode, with restarts,
// hands on the other switches and parts that refuse. What must come out is what the user had, written down before and not computed by the header.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "../tools/tablet/OPDTouchControl/OPDAirplane.h"

namespace {

struct Tablet {
    OpdRadios is = {};
    int refuses = 0;             // parts that do not do what they are told
    long stored = 0;             // the preference
    std::vector<int> switched;   // in this order; negative = off

    int *part(int bit) { return bit == OPD_AIR_WIFI ? &is.wifi : bit == OPD_AIR_BLUETOOTH ? &is.bluetooth : nullptr; }
    void turn(int bit, int on) {
        assert(part(bit));
        switched.push_back(on ? bit : -bit);
        if (!(refuses & bit) && *part(bit) >= 0) *part(bit) = on;
    }
    // What OPDAirplaneStore.turn() does. steps: the program ends after so many of them, counted with the stores; -1 = it gets to the end.
    void press(bool off, int steps = -1) {
        int kept = opdAirplaneKept(stored);
        if (off) {
            kept = opdAirplaneBegin(kept, is);
            if (steps-- == 0) return;
            stored = kept | OPD_AIR_BEGUN;
        }
        for (int tried = 0, bit; (bit = opdAirplaneStep(kept, off, is, tried)) != 0; tried |= bit) {
            assert((tried & bit) == 0);
            if (steps-- == 0) return;
            turn(bit, !off);
        }
        if (steps-- == 0) return;
        stored = off ? kept : 0;
    }
};

bool same(OpdRadios a, OpdRadios b) { return a.wifi == b.wifi && a.bluetooth == b.bluetooth; }

template <typename F> void everyState(F f) {
    for (int w = -1; w <= 1; ++w) for (int b = -1; b <= 1; ++b) f(OpdRadios{ w, b });
}

void testThereAndBack() {
    everyState([](OpdRadios before) {
        Tablet t;
        t.is = before;
        t.press(true);
        assert(t.is.wifi != 1 && t.is.bluetooth != 1 && t.stored != 0);
        // a restart: only `stored` and the radios are left of it, and that is all that press() uses
        t.press(false);
        assert(same(t.is, before) && t.stored == 0);
    });
}

void testEndsInBetween() {
    // The program or the tablet goes down after any step on the way in or on the way out. Pressing again must still lead back to the state before.
    everyState([](OpdRadios before) {
        for (int in = 0; in <= 4; ++in) for (int out = 0; out <= 4; ++out) {
            Tablet t;
            t.is = before;
            t.press(true, in);
            if (in == 0) { assert(t.stored == 0 && same(t.is, before)); continue; }   // nothing is switched before it is written down
            t.press(true);   // or the user presses once more: what it knows must not get lost
            assert(t.is.wifi != 1 && t.is.bluetooth != 1);
            t.press(false, out);
            t.press(false);
            assert(same(t.is, before) && t.stored == 0);
        }
    });
}

void testOrder() {
    Tablet t;
    t.is = { 1, 1 };
    t.press(true);
    t.press(true);   // it is on already: nothing is switched twice
    t.press(false);
    assert((t.switched == std::vector<int>{ -OPD_AIR_WIFI, -OPD_AIR_BLUETOOTH, OPD_AIR_WIFI, OPD_AIR_BLUETOOTH }));
}

void testHandsOnTheSwitches() {
    // Wi-Fi on in the plane, by hand: it stays on at the end, although it was off before, and what was on before comes back.
    Tablet t;
    t.is = { 0, 1 };
    t.press(true);
    t.is.wifi = 1;
    t.switched.clear();
    t.press(false);
    assert(same(t.is, OpdRadios{ 1, 1 }) && t.switched == std::vector<int>{ OPD_AIR_BLUETOOTH });   // and Wi-Fi is not touched at all
    // What was off before stays off.
    t = Tablet();
    t.press(true);
    t.press(false);
    assert(same(t.is, OpdRadios{ 0, 0 }) && t.switched.empty());
}

void testRefusals() {
    // A part that refuses is asked once, the others are switched all the same, and it does not hold the mode.
    for (int refuses = 0; refuses <= OPD_AIR_ALL; refuses += 2) {
        Tablet t;
        t.is = { 1, 1 };
        t.refuses = refuses;
        t.press(true);
        assert(t.switched.size() == 2 && !opdAirplaneBegun(t.stored) && opdAirplaneOpen(opdAirplaneKept(t.stored), 1, t.is) == refuses);
        t.refuses = 0;
        t.press(false);
        assert(same(t.is, OpdRadios{ 1, 1 }) && t.stored == 0);
        t.switched.clear();
        t.press(true);
        t.refuses = refuses;
        const int kept = opdAirplaneKept(t.stored);
        t.press(false);
        assert(t.stored == 0 && opdAirplaneOpen(kept, 0, t.is) == refuses);   // what the page then names
    }
    // Bluetooth was on, and at the end macOS no longer lets the program see it: it is tried, it is named.
    OpdRadios blind = { 1, -1 };
    const int kept = OPD_AIR_ON | OPD_AIR_BLUETOOTH;
    assert(opdAirplaneStep(kept, 0, blind, 0) == OPD_AIR_BLUETOOTH && opdAirplaneStep(kept, 0, blind, OPD_AIR_BLUETOOTH) == 0 && opdAirplaneOpen(kept, 0, blind) == OPD_AIR_BLUETOOTH);
    // Not seen when the mode begins: not switched and not promised.
    assert(opdAirplaneStep(opdAirplaneBegin(0, blind), 1, blind, 0) == OPD_AIR_WIFI && opdAirplaneBegin(0, blind) == 3);
}

void testWhatThePageSays() {
    auto is = [](OpdAirplaneEnd e, int failed, int silent, int left) { return e.failed == failed && !e.silent == !silent && !e.left == !left; };
    // Off, both told. Bluetooth's controller starts anew and is not to be seen yet: it was switched, so "left as it is" would be a lie.
    assert(is(opdAirplaneEnd(7, 1, OpdRadios{ 0, 0 }, 6), 0, 0, 0));
    assert(is(opdAirplaneEnd(7, 1, OpdRadios{ 0, -1 }, 6), 0, 1, 0));
    assert(is(opdAirplaneEnd(7, 1, OpdRadios{ 0, 1 }, 6), OPD_AIR_BLUETOOTH, 0, 0));
    assert(is(opdAirplaneEnd(7, 1, OpdRadios{ 1, -1 }, 6), OPD_AIR_WIFI, 1, 0));
    // Never seen, so never told.
    assert(is(opdAirplaneEnd(3, 1, OpdRadios{ 0, -1 }, 2), 0, 0, 1));
    // On again: "not yet" is not "could not be turned on". When macOS did not let it be asked at all, it is.
    assert(is(opdAirplaneEnd(7, 0, OpdRadios{ 1, -1 }, 6), 0, 1, 0));
    assert(is(opdAirplaneEnd(7, 0, OpdRadios{ 1, -1 }, 2), OPD_AIR_BLUETOOTH, 0, 1));
    assert(is(opdAirplaneEnd(7, 0, OpdRadios{ 0, 1 }, 2), OPD_AIR_WIFI, 0, 0));
    assert(is(opdAirplaneEnd(3, 0, OpdRadios{ 1, 0 }, 2), 0, 0, 0));   // it was off before
}

void testStored() {
    // 1 the mode, 2 Wi-Fi, 4 Bluetooth: these numbers are in the preferences of installed tablets and must not change.
    assert(opdAirplaneBegin(0, OpdRadios{ 1, 0 }) == 3 && opdAirplaneBegin(0, OpdRadios{ 0, 1 }) == 5 && opdAirplaneBegin(0, OpdRadios{ 1, 1 }) == 7 && opdAirplaneBegin(0, OpdRadios{ 0, 0 }) == 1);
    assert(opdAirplaneBegin(0, OpdRadios{ -1, -1 }) == 1);   // what is not there was not on
    // 16 more: begun and not finished.
    for (long v = -40; v <= 40; ++v) {
        const bool done = v == 1 || v == 3 || v == 5 || v == 7, begun = v == 17 || v == 19 || v == 21 || v == 23;
        assert(opdAirplaneKept(v) == (done ? v : begun ? v - 16 : 0));
        assert((opdAirplaneBegun(v) != 0) == begun);
    }
    assert(opdAirplaneKept(0x100000001L) == 0 && opdAirplaneKept(-1L) == 0);
}

}  // namespace

int main() {
    testThereAndBack();
    testEndsInBetween();
    testOrder();
    testHandsOnTheSwitches();
    testRefusals();
    testWhatThePageSays();
    testStored();
    printf("airplane_host_test: ALL PASSED\n");
    return 0;
}
