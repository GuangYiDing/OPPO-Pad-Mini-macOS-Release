// SPDX-License-Identifier: BSD-2-Clause-Patent
// True Tone: the screen's white follows the colour of the light in the room, a little. The colour light sensor (tcs3720, stream wise_rgb) gives a
// colour temperature; this decides which readings count and how the white moves. No kernel dependency: tests/tone_host_test.cpp builds this file.
//
// Everything is in hundredths of a mired (1e8 / kelvin): equal steps there look about equally large, in kelvin they do not.
#pragma once
#include <stdint.h>
#include "Opd2515AuxProto.h"
#include "Opd2515Colour.h"

namespace opd2515_tone {

inline uint32_t mired(uint32_t kelvin) { return kelvin == 0u ? 0u : (100000000u + kelvin / 2u) / kelvin; }
inline uint32_t kelvinOf(uint32_t m) { return m == 0u ? 0u : (100000000u + m / 2u) / m; }

// How far the white goes with the light: a fifth of the way. Measured on the first iPad with True Tone (9.7-inch Pro, 2016) in the light of 3000 K
// lamps: 5500 K instead of 6945 K (DisplayMate) and 5388 K (AnandTech 10265), at 5000 K 6404 K (AnandTech). From this panel's 6940 K a fifth
// gives 5496 K and 6440 K.
constexpr uint32_t kFollowPct = 20u;
constexpr uint32_t kMaxShift  = 6000u;             // 60 mired, so 4900 K at the warmest: candles and a wrong reading change nothing beyond that
constexpr uint32_t kNeutral   = 100000000u / opd2515_colour::kNeutralK;

// Light that is no light to go by. The sensor sits under the panel and sees that as well: at most half of the light may be the panel's.
constexpr uint32_t kMinK = 1800u, kMaxK = 20000u;  // a candle .. blue sky; outside it is a wrong value
constexpr int32_t  kMinMilliLux = 10000;           // less of the room's own light: too dark to know a colour, and the eye does not adapt to it either

// What a reading has to differ by to count: 12 mired in the room are 2.4 on the screen. The figure usually given for the smallest visible
// difference is 5.5.
constexpr uint32_t kSmall = 1200u;

// The way there in steps of 0.5 mired, four a second: less than one of 255 levels of blue each, and the 38 mired from daylight to lamps take 19 s.
// The eye itself needs about a minute for 90 % of its adaptation (Fairchild and Reniff, 1995). Four times as fast after a switch or a wake-up:
// then the new light is already there.
constexpr uint32_t kStepMs = 250u, kStep = 50u, kFastStep = 200u;

inline uint32_t whiteFor(uint32_t ambient) {
    if (ambient <= kNeutral) return kNeutral;      // the panel is not made bluer than it is
    const uint32_t shift = (ambient - kNeutral) * kFollowPct / 100u;
    return kNeutral + (shift > kMaxShift ? kMaxShift : shift);
}

struct Tone {
    bool     on      = false;
    bool     anew    = true;       // the next good reading counts, however small the difference
    bool     fast    = false;
    uint32_t ambient = 0u;         // 0 = no good reading yet
    uint32_t shown   = kNeutral;
    uint32_t used = 0u, small = 0u, range = 0u, dark = 0u, ownLight = 0u;

    uint32_t goal() const { return on && ambient != 0u ? whiteFor(ambient) : kNeutral; }
    bool     moving() const { return shown != goal(); }
    // For the panel: 0 = as it is.
    uint32_t kelvin() const { return shown == kNeutral ? 0u : kelvinOf(shown); }

    void set(bool want) {
        if (on == want) return;
        on = want;
        anew = fast = true;
    }
    void woke() { anew = fast = true; }
    // The sensor is gone: slowly back to the panel's own white. When it is there again its first good reading counts.
    void lost() {
        ambient = 0u;
        anew = true;
        fast = false;
    }

    // A reading of the sensor; the panel's drive level says how much of the light is its own.
    void reading(int32_t k, int32_t rawMilliLux, uint32_t oledDbv) {
        if (k < static_cast<int32_t>(kMinK) || k > static_cast<int32_t>(kMaxK)) { ++range; return; }
        const int32_t room = opd2515_aux::compensateUnderOledLuxDbv(rawMilliLux, oledDbv);
        if (room < kMinMilliLux) { ++dark; return; }
        if (room < rawMilliLux - room) { ++ownLight; return; }
        const uint32_t m = mired(static_cast<uint32_t>(k));
        const uint32_t d = m > ambient ? m - ambient : ambient - m;
        if (!anew && d < kSmall) { ++small; return; }
        anew = false;
        ambient = m;
        ++used;
        if (!moving()) fast = false;               // the light is the same as before the wake-up: the next change is an ordinary one
    }

    // Every kStepMs while moving().
    void step() {
        const uint32_t to = goal(), most = fast ? kFastStep : kStep;
        const uint32_t d = shown > to ? shown - to : to - shown;
        if (d <= most) shown = to;
        else shown = shown > to ? shown - most : shown + most;
        if (shown == to) fast = false;
    }
};

// One white for the panel. `asked`: the user's own colour temperature. 0 = none. Both say "warmer than usual" about the same white, so the warmer
// one counts and they are never added up.
inline uint32_t whiteOf(uint32_t asked, uint32_t tone) {
    return asked == 0u || (tone != 0u && tone < asked) ? tone : asked;
}

}  // namespace opd2515_tone
