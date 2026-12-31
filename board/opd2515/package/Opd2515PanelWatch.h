// SPDX-License-Identifier: BSD-2-Clause-Patent
// A look at the panel while it is lit: does its controller still say that it is on and awake? A static discharge can put it out of step; it then
// shows nothing until somebody turns the screen off and on. The stock system looks too: its device tree for this panel names DCS 0x0a
// (get_power_mode) as the status command and 0x9c as the right answer, and any other answer restarts the panel. No kernel dependency
// (tests/panel_watch_host_test.cpp builds the same code).
#pragma once
#include <stdint.h>

namespace opd2515_panelwatch {

constexpr uint32_t kEveryMs   = 5000u;
constexpr uint32_t kAgainMs   = 200u;    // after an answer that is not right: once more, soon
constexpr uint32_t kSettleMs  = 2000u;   // the panel was lit just now
constexpr uint32_t kBadInARow = 3u;      // one odd answer is no reason to darken a screen that works
constexpr uint32_t kRestarts  = 2u;      // restarts without a right answer after them, then it is left alone
constexpr uint32_t kModeOn    = 0x9cu;   // booster on, awake, normal mode, display on

// The first word of the DSI host's read-back registers: the packet's first byte on top. 0x21 = the answer to a DCS read, one byte.
inline bool answer(uint32_t word, uint32_t &mode) {
    if ((word >> 24) != 0x21u) return false;
    mode = (word >> 16) & 0xffu;
    return true;
}

enum class Do : uint32_t { Nothing, Read, Restart };

struct Watch {
    uint32_t dueMs;      // the next look
    uint32_t bad;        // answers in a row that were not right
    uint32_t restarts;   // since the last right answer
    bool     lit;        // was lit at the last call
    bool     known;      // it has given the right answer since it was lit: only then a wrong one means something. After a sleep without
                         // power, reading back might fail although the picture is there.
    bool     alone;      // nothing more until the screen was off once
    uint32_t looks, odd, silent, restarted, helped;   // counted for `dpu watch`
};

// Called all the time: what is to be done now? `lit`: the panel is on, and nobody is just turning it on or off.
inline Do step(Watch &w, uint32_t nowMs, bool lit) {
    if (!lit) {
        w.lit = w.known = w.alone = false;
        w.bad = w.restarts = 0u;
        return Do::Nothing;
    }
    if (!w.lit) {
        w.lit = true;
        w.dueMs = nowMs + kSettleMs;
        return Do::Nothing;
    }
    if (w.alone || static_cast<int32_t>(nowMs - w.dueMs) < 0) return Do::Nothing;
    return w.bad >= kBadInARow ? Do::Restart : Do::Read;
}

// The answer of a look. `said` = the panel answered at all; no answer is wrong too.
inline void heard(Watch &w, uint32_t nowMs, bool said, uint32_t mode) {
    ++w.looks;
    if (said && mode == kModeOn) {
        if (w.restarts != 0u) ++w.helped;
        w.bad = w.restarts = 0u;
        w.known = true;
        w.dueMs = nowMs + kEveryMs;
        return;
    }
    if (said) ++w.odd; else ++w.silent;
    w.dueMs = nowMs + kAgainMs;
    if (++w.bad < kBadInARow) return;
    if (!w.known || w.restarts == kRestarts) w.alone = true;   // it does not say 0x9c, or restarts do not help: no blinking for ever
}

inline void restarted(Watch &w, uint32_t nowMs) {
    ++w.restarted;
    ++w.restarts;
    w.bad = 0u;
    w.dueMs = nowMs + kAgainMs;
}

}  // namespace opd2515_panelwatch
