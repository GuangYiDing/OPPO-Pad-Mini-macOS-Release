// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Portions Copyright (c) 2026 yzddMr6 and contributors.
// The sleep of a thread that waits for an interrupt, with a watch over lost ones. The camera's thread uses it (Opd2515Camera.cpp).
// No kernel dependency: tests/camera_ring_host_test.cpp builds this file too.
//
// Adapted from yzddmr6's OnePlus Pad 2 Pro port (github.com/yzddmr6/onepluspad-2pro-macos, Sm8750Wifi/WifiIrq.h, f5787f23a,
// BSD-2-Clause-Patent).
#pragma once

#include <stdint.h>

namespace opd2515_irq_sleep {

// The longest sleep. Nothing should need it.
constexpr uint32_t kSleepMaxMs = 100u;
constexpr uint32_t kSleepLostMs = 8u;     // after a lost interrupt, until one comes again: as without interrupts
constexpr uint32_t kTurnsMax = 64u;       // turns in a row without a sleep, in case an entry cannot be taken yet
constexpr uint32_t kSleepJudgedMs = 5u;   // an entry is announced after 4 ms at most: a shorter sleep says nothing about a lost one

enum class Slept : uint8_t { no, interrupt, kick, clock, lost };

struct Watch {
    uint32_t lost = 0, inARow = 0;   // since the start, and since the last interrupt that came
    uint32_t turns = 0;              // in a row without a sleep
    uint64_t taken = 0;
    uint32_t longest() const { return inARow != 0u ? kSleepLostMs : kSleepMaxMs; }
};

// The thread's sleep after a turn, `ms` at most (0: as long as it may). `port`:
//   kicked()      an interrupt or another thread came since the turn began
//   entries()     there is something for the next turn
//   arm()         the line may fire again
//   wait(ms)      sleeps until kicked() or until the time is up; true when kicked
//   pause()       gives the other threads a millisecond
//   interrupts()  how many have come
template <class Port>
inline Slept sleepForWork(Watch &watch, Port &port, uint32_t ms) {
    bool more = port.kicked() || port.entries();
    if (!more) {
        port.arm();
        more = port.entries();   // written while the lines were off
    }
    if (more) {
        if (++watch.turns >= kTurnsMax) { watch.turns = 0u; port.pause(); }
        return Slept::no;
    }
    watch.turns = 0u;
    const uint32_t longest = watch.longest();
    if (ms == 0u || ms > longest) ms = longest;
    const bool kicked = port.wait(ms);
    const uint64_t taken = port.interrupts();
    const bool interrupted = taken != watch.taken;
    watch.taken = taken;
    if (interrupted) { watch.inARow = 0u; return Slept::interrupt; }
    if (kicked) return Slept::kick;
    if (ms < kSleepJudgedMs || !port.entries()) return Slept::clock;
    if (port.interrupts() != taken) return Slept::clock;   // it came just now, with its interrupt
    ++watch.lost;
    ++watch.inARow;
    return Slept::lost;
}

}  // namespace opd2515_irq_sleep
