// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDAirplane.h: airplane mode of the control centre: Wi-Fi and Bluetooth off with one switch, and later each as it was before.
//
// What was on is one number that is stored before anything is switched, so neither a restart nor a program that ends in between forgets it.
// Kept free of macOS for tests/airplane_host_test.cpp; OPDAirplaneView.swift does what opdAirplaneStep() says.
#pragma once

// The number: the mode, and what was on before it. The hotspot is no part of it: it goes off the air with Wi-Fi and comes back with it.
enum { OPD_AIR_ON = 1, OPD_AIR_WIFI = 2, OPD_AIR_BLUETOOTH = 4, OPD_AIR_ALL = 6, OPD_AIR_BEGUN = 16 };

// 1 on, 0 off, -1 not known: no such part, no service, or macOS does not let the program see it.
typedef struct { int wifi, bluetooth; } OpdRadios;

// The number as it was stored. Anything that this file has not made counts as "airplane mode is off".
// OPD_AIR_BEGUN comes with it while the parts are being switched off: found at a start, the program ended in the middle and some may still be on.
static inline int opdAirplaneBegun(long stored) { return stored > OPD_AIR_BEGUN && stored <= (OPD_AIR_BEGUN | OPD_AIR_ALL | OPD_AIR_ON) && (stored & OPD_AIR_ON); }
static inline int opdAirplaneKept(long stored) {
    if (opdAirplaneBegun(stored)) stored -= OPD_AIR_BEGUN;
    return stored > 0 && stored <= (OPD_AIR_ON | OPD_AIR_ALL) && (stored & OPD_AIR_ON) ? (int)stored : 0;
}

static inline int opdAirplaneOnNow(OpdRadios now) {
    return (now.wifi == 1 ? OPD_AIR_WIFI : 0) | (now.bluetooth == 1 ? OPD_AIR_BLUETOOTH : 0);
}

// The switch is turned on. A mode that is on already keeps what it knows: looked at again, everything would be off "before".
static inline int opdAirplaneBegin(int kept, OpdRadios now) {
    return kept ? kept : OPD_AIR_ON | opdAirplaneOnNow(now);
}

// What still differs from what the switch asks for. off: into airplane mode. The way back only turns on, and only what was on before: a part that
// somebody has turned on meanwhile stays on, one that was off before stays off.
static inline int opdAirplaneOpen(int kept, int off, OpdRadios now) {
    return off ? opdAirplaneOnNow(now) : kept & OPD_AIR_ALL & ~opdAirplaneOnNow(now);
}

// The next part to switch, 0 = there is none. tried: the parts that have had their turn.
static inline int opdAirplaneStep(int kept, int off, OpdRadios now, int tried) {
    const int open = opdAirplaneOpen(kept, off, now) & ~tried;
    return open & OPD_AIR_WIFI ? OPD_AIR_WIFI : open & OPD_AIR_BLUETOOTH;
}

// What the page has to say after all had their turn. told: the parts that were really asked to switch.
typedef struct {
    int failed;            // the parts that answered and did not do it, or could not be asked
    int silent;            // Bluetooth was told and is not to be seen yet. Its controller starts anew for that: "not yet" is no "no"
    int left;              // Bluetooth could not be seen, and nothing was tried: it is as it was
} OpdAirplaneEnd;
static inline OpdAirplaneEnd opdAirplaneEnd(int kept, int off, OpdRadios now, int told) {
    const int unseen = now.bluetooth < 0, silent = unseen && (told & OPD_AIR_BLUETOOTH);
    OpdAirplaneEnd e = { opdAirplaneOpen(kept, off, now) & ~(silent ? OPD_AIR_BLUETOOTH : 0), silent, unseen && !silent };
    return e;
}
