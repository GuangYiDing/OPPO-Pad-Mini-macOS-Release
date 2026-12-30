// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Opd2515NpuPower.h"
#include "Opd2515CdspStart.h"
#include <cassert>
#include <cstdio>
#include <string>

using namespace opd_npu;

static bool pasAllowed;

static void testColdStart() {
    using namespace opd2515_cdsp;
    assert(!startWindow(89999999999ULL, false, true, true));
    assert(!startWindow(90000000000ULL, true, true, true));
    assert(!startWindow(90000000000ULL, false, false, true));
    assert(!startWindow(90000000000ULL, false, true, false));
    assert(startWindow(90000000000ULL, false, true, true));

    // Stop just as QMP or one of the RPMh requests returns. Only undo
    // requests that actually reached their transport, in reverse order.
    const char *expected[] = {"Ll", "LCcl", "LCBbcl", "LCBRrbcl"};
    for (unsigned stop = 1; stop <= 4; ++stop) {
        Power p{};
        ColdStart boot{};
        std::string trace;
        auto set = [&](Vote v, bool on) {
            const char c = v == Vote::Load ? 'L' : v == Vote::Ce0 ? 'C' : v == Vote::Bus ? 'B' : 'R';
            trace += on ? c : char(c + ('a' - 'A'));
            if (on && trace.size() == stop) assert(p.begin());
            return Result::Confirmed;
        };
        auto admit = [&] { return p.accepts(); };
        assert(!boot.acquire(admit, set));
        const PasGate gate{[] { return pasAllowed; }, boot.attempted};
        pasAllowed = admit();
        assert(!gate.admit() && !boot.attempted);
        assert(boot.release(true, set) && trace == expected[stop - 1]);
        assert(!p.drain([] {}, [] {}, [&] { return boot.pending; }));
        assert(p.checked(p.resume(), true));
        assert(boot.acquire(admit, set) && !boot.attempted);
        pasAllowed = admit();
        assert(gate.admit());
        gate.completed(-12); // Qualcomm SCM EBUSY
        assert(!boot.attempted);
        gate.completed(0);
        assert(boot.attempted);
        // A stop between authentication and reset or between the images
        // blocks the next secure call and preserves the one-shot latch.
        assert(p.begin());
        pasAllowed = admit();
        assert(!gate.admit());
        assert(boot.release(true, set) && !boot.acquire([] { return true; }, set));
    }

    auto yes = [] { return true; };
    for (auto failure : {Vote::Load, Vote::Ce0, Vote::Bus, Vote::Rails}) {
        ColdStart boot{};
        unsigned sent = 0, returned = 0;
        auto uncertain = [&](Vote v, bool on) {
            if (on) sent |= unsigned(v);
            else returned |= unsigned(v);
            return on && v == failure ? Result::Unconfirmed : Result::Confirmed;
        };
        assert(!boot.acquire(yes, uncertain) && boot.pending == sent && !boot.attempted);
        assert(boot.release(true, uncertain) && returned == sent && !boot.pending);

        // One unacknowledged release is retried, never a confirmed peer.
        unsigned drops[9]{};
        auto transient = [&](Vote v, bool on) {
            if (!on && ++drops[unsigned(v)] == 1 && v == failure) return Result::Unconfirmed;
            return Result::Confirmed;
        };
        assert(boot.acquire(yes, transient) && boot.release(true, transient));
        for (unsigned i : {1u, 2u, 4u, 8u}) assert(drops[i] == (i == unsigned(failure) ? 2 : 1));
    }

    // CE0 timeout consumed the software ref, not the hardware acknowledgement.
    // An unrelated consumer can arrive before the retry.
    for (bool peer : {false, true}) {
        ColdStart boot{};
        uint32_t refs = 0, writes = 0;
        auto ce = [&](Vote v, bool on) {
            if (v == Vote::Ce0 && ce0NeedsWrite(refs, on, boot.ceRetry) && !on) {
                if (++writes == 1) {
                    if (peer) assert(ce0NeedsWrite(refs, true));
                    return Result::Unconfirmed;
                }
            }
            return Result::Confirmed;
        };
        assert(boot.acquire(yes, ce) && refs == 1);
        PasGate{yes, boot.attempted}.completed(0);
        assert(!boot.commit(true)); // no handover yet
        assert(boot.release(false, ce) && boot.commit(true));
        assert(boot.running && !boot.pending && !boot.ceRetry);
        assert(refs == unsigned(peer) && writes == (peer ? 1u : 2u));
    }
    // WPSS can take CX between the two cleanup passes. Never replay a
    // confirmed CX/NSP drop just because MXC has not acknowledged yet.
    RailRelease rails{true};
    unsigned pairs = 0, memoryDrops = 0;
    auto pair = [&] { ++pairs; return 0; };
    auto memory = [&] { return ++memoryDrops < 3 ? -60 : 0; };
    assert(rails.drop(false, pair, memory) == Result::Unconfirmed);
    assert(rails.drop(true, pair, memory) == Result::Unconfirmed);
    assert(rails.drop(true, pair, memory) == Result::Confirmed);
    assert(pairs == 1 && memoryDrops == 3);
    rails.pairPending = true;
    assert(rails.drop(false, [] { return -60; }, memory) == Result::Unconfirmed);
    assert(rails.drop(true, pair, memory) == Result::Unconfirmed);
    assert(pairs == 1 && memoryDrops == 3);
    assert(rails.drop(false, pair, memory) == Result::Confirmed);
    assert(pairs == 2 && memoryDrops == 4);

    ColdStart failed{};
    Power sleep{};
    auto stuck = [](Vote v, bool on) {
        return !on && v == Vote::Rails ? Result::Unconfirmed : Result::Confirmed;
    };
    assert(failed.acquire(yes, stuck) && sleep.begin());
    assert(!failed.release(true, stuck) && !failed.acquire(yes, stuck));
    assert(sleep.drain([] {}, [] {}, [&] { return failed.pending; }) == 8);
    assert(failed.release(true, [](Vote v, bool on) {
        assert(!on && v == Vote::Rails);
        return Result::Confirmed;
    }));
    assert(!failed.pending && !failed.attempted);
    puts("PASS CDSP admission, stop at each vote/PAS boundary, retry, CE0 sharing, incomplete drain");
}

int main() {
    testColdStart();
    Power p{};
    std::string trace;
    auto sleep = [&] {
        if (!p.begin()) return;
        assert(!p.accepts() && p.permits(true) && !p.permits(false));
        trace += "stop ";
        const auto pending = p.drain([&] { trace += "cancel "; },
                [&] { closeInOrder([&] { trace += "release "; }, [&] { trace += "revoke "; }); },
                [&] { trace += "votes "; return 0u; });
        assert(!pending);
        assert(!p.permits(true));
    };
    assert(p.accepts() && !p.resume());
    sleep();
    sleep(); // announced and goDown
    assert(trace == "stop cancel release revoke votes ");
    const auto first = p.resume();
    assert(first && !p.accepts() && !p.resume());
    assert(p.checked(first, true) && p.accepts()); // wake or an aborted sleep
    assert(!p.checked(first, false) && p.accepts());

    sleep();
    const auto stale = p.resume();
    sleep(); // dark wake slept again before the probe finished
    assert(!p.checked(stale, true) && !p.accepts());
    const auto next = p.resume();
    assert(next != stale && !p.checked(stale, true));
    assert(p.checked(next, false) && !p.accepts() && p.lost());
    assert(!p.begin() && !p.resume()); // link loss is terminal for this boot

    Power cold{};
    const auto queued = cold.load();
    assert(cold.admitsCommand(queued));
    assert(cold.begin());
    assert(!cold.drain([] {}, [] {}, [] { return 0u; }));
    assert(cold.checked(cold.resume(), true) && cold.accepts()); // no cold start on wake
    assert(!cold.admitsCommand(queued) && cold.admitsCommand(cold.load()));
    int old = 1, fresh = 2;
    int *slot = &fresh;
    assert(!detachIfCurrent(slot, &old) && slot == &fresh);
    assert(detachIfCurrent(slot, &fresh) && !slot);
    Spin spin{};
    assert(!spin.budget(false) && spin.budget(true) <= 48);
    spin.sample(600);
    assert(!spin.budget(true));
    spin.sample(18);
    assert(spin.budget(true) >= 18 && spin.budget(true) <= 48);
    spin.sample(0);
    assert(!spin.budget(true));
    puts("PASS NPU cancel, release, revoke, votes, abort, wake probe, lost link, bounded foreground spin");
}
