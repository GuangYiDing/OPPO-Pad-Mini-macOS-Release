// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of SoundRest (Opd2515RprocProto.h) with a model of the two graphs. The model knows the one hard rule of the hardware: the microphone
// graph records into the buffer and with the bit clock of the playback chain, so it must never run without it.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <atomic>
#include <chrono>
#include <thread>
#include "../board/opd2515/package/Opd2515RprocProto.h"

using namespace opd2515_rproc;

// How long a finished stream keeps its path: `static int pmdown_time = 5000;` in sound/soc/soc-core.c of Linux.
static const uint64_t kLinuxPmdownMs = 5000u;

struct Dsp {
    bool play = false, micGraph = false;
    int micMoves = 0;        // calls until the microphone thread is done
    int micBlocks = 0;       // calls since it records; the first one is without a block
    bool micWants = false, rest = false, busy = false;
    int failStarts = 0, failMics = 0, steps = 0;
    uint64_t ms = 100000u;
    uint32_t micState() const { return micMoves > 0 ? 1u : (micGraph ? 2u : 0u); }
    bool micFlows() const { return micGraph && micBlocks > 1; }
    SoundNow now(const SoundRest &r, bool sleeping) const {
        SoundNow n = {};
        n.ms = ms; n.sleeping = sleeping; n.rest = rest; n.busy = busy; n.running = play; n.micState = micState(); n.micFlows = micFlows(); n.users = r.users;
        return n;
    }
    SoundStep run(SoundRest &r, const SoundNow &n) {
        const SoundStep s = r.step(n);
        if (s != SoundStep::None) ++steps;
        if (s == SoundStep::StopMic) { assert(micGraph); micWants = false; micMoves = 3; }
        if (s == SoundStep::StartMic) { assert(!micGraph && play); micWants = true; micMoves = 3; }
        if (s == SoundStep::StopPlay) { assert(play && !micGraph && micMoves == 0); play = false; }
        if (s == SoundStep::StartPlay) { assert(!play && !n.sleeping); if (failStarts > 0) --failStarts; else play = true; }
        if (micGraph) ++micBlocks;
        if (micMoves > 0 && --micMoves == 0) { micGraph = micWants && (failMics == 0 || failMics-- == 0); micBlocks = 0; }
        assert(!micGraph || play);
        return s;
    }
    SoundStep run(SoundRest &r, bool sleeping, uint64_t pass = 5u) {
        const SoundStep s = run(r, now(r, sleeping));
        ms += pass;
        return s;
    }
    void runs(SoundRest &r, bool sleeping, int times = 20) { for (int i = 0; i < times; ++i) (void)run(r, sleeping); }
    bool quiet() const { return SoundRest::quiet(micState(), play); }
};

// Without the rest, or with it switched off: what ran before a sleep runs after it, nothing else is touched.
static void sleepOnly() {
    for (int mic = 0; mic < 2; ++mic) {
        for (int play = mic; play < 2; ++play) {
            Dsp d;
            SoundRest r = {};
            d.play = play != 0;
            d.micGraph = mic != 0;
            for (int i = 0; i < 20; ++i) (void)d.run(r, false, 60000u);   // hours without a user
            assert(d.steps == 0 && d.play == (play != 0) && d.micGraph == (mic != 0));
            d.runs(r, true);
            assert(d.quiet() && !d.play && !d.micGraph);
            const int after = d.steps;
            d.runs(r, true);
            assert(d.steps == after);   // asleep nothing more happens
            d.runs(r, false);
            assert(d.play == (play != 0) && d.micGraph == (mic != 0));
            const int back = d.steps;
            d.runs(r, false);
            assert(d.steps == back);
        }
    }
    for (int cut = 0; cut < 12; ++cut) {   // the sleep is called off at any moment
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        d.runs(r, true, cut);
        d.runs(r, false);
        assert(d.play && d.micGraph);
        d.runs(r, true);
        assert(d.quiet());
    }
    {   // the DSP refuses twice: tried again, and the microphone waits for it
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        d.runs(r, true);
        d.failStarts = 2;
        (void)d.run(r, false);
        assert(!d.play && !d.micGraph && r.waits(false));
        d.runs(r, false);
        assert(d.play && d.micGraph && !r.waits(false));
    }
    {   // the microphone does not start the first two times: tried again until it records, and then left alone
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        d.runs(r, true);
        d.failMics = 2;
        d.runs(r, false, 30);
        assert(d.play && d.micGraph && !r.mic);
        d.micGraph = false;   // stopped by hand later: stays off
        const int steps = d.steps;
        d.runs(r, false);
        assert(!d.micGraph && d.steps == steps);
    }
}

static Dsp started() {   // as after the start of the system
    Dsp d;
    d.play = d.micGraph = true;
    d.micBlocks = 2;
    d.rest = true;
    return d;
}

static Dsp resting(SoundRest &r) {
    Dsp d = started();
    for (int i = 0; i < 20; ++i) (void)d.run(r, false, 1000u);
    assert(d.quiet());
    return d;
}

static void nobody() {
    Dsp d = started();
    SoundRest r = {};
    const uint64_t t0 = d.ms;
    (void)d.run(r, false, 0u);
    d.ms = t0 + kLinuxPmdownMs - 1u;
    d.runs(r, false, 1);
    assert(d.steps == 0);
    d.ms = t0 + kLinuxPmdownMs;
    assert(d.run(r, false) == SoundStep::StopMic && d.play);   // the microphone first
    d.runs(r, false);
    assert(d.quiet() && d.steps == 2 && !r.waits(true));
    d.runs(r, false, 1000);
    assert(d.steps == 2);                                      // and then nothing any more
    d.runs(r, true);
    d.runs(r, false);
    assert(d.steps == 2);                                      // a sleep of the system does not wake it either
}

static void plays() {
    SoundRest r = {};
    Dsp d = resting(r);
    const int before = d.steps;
    assert(!r.use(kSoundPlay) && r.waits(true));
    assert(d.run(r, false) == SoundStep::StartPlay && !r.up(kSoundPlay));   // the owner is not through with it yet
    (void)d.run(r, false);
    assert(r.up(kSoundPlay) && !r.up(kSoundMic) && d.play && !d.micGraph && d.steps == before + 1);
    for (int i = 0; i < 100; ++i) (void)d.run(r, false, 60000u);            // an open stream holds it, silent or not
    assert(d.play && d.steps == before + 1);
    assert(r.use(kSoundDp));
    r.leave(kSoundPlay);
    for (int i = 0; i < 100; ++i) (void)d.run(r, false, 60000u);            // sound of a monitor runs over the same worker and buffer
    assert(d.play);
    r.leave(kSoundDp);
    const uint64_t end = d.ms;
    while (d.play) (void)d.run(r, false);
    assert(d.ms - end >= kLinuxPmdownMs && d.ms - end < kLinuxPmdownMs + 20u);
}

static void records() {
    SoundRest r = {};
    Dsp d = resting(r);
    assert(!r.use(kSoundMic));
    int i = 0;
    for (; !r.up(kSoundMic) && i < 50; ++i) { assert(!d.micFlows() || d.micBlocks <= 2); (void)d.run(r, false); }
    assert(i < 50 && d.play && d.micFlows());                  // it has delivered, so its blocks come at their steady distance from now on
    r.leave(kSoundMic);
    d.runs(r, false, 10);
    assert(d.micGraph);
    assert(r.use(kSoundMic));                                  // a second recording soon after: at once
    r.leave(kSoundMic);
    (void)r.use(kSoundPlay);
    for (int k = 0; k < 20; ++k) (void)d.run(r, false, 1000u);
    assert(d.play && !d.micGraph && r.up(kSoundPlay) && !r.up(kSoundMic));   // only the microphone rests under a playing program
}

// A program starts after the owner has looked and before it acts, and the other way round.
static void meeting() {
    {
        SoundRest r = {};
        Dsp d = started();
        d.micGraph = false;
        (void)d.run(r, false, 10000u);
        const SoundNow seen = d.now(r, false);                 // nobody
        assert(r.use(kSoundPlay));                             // "it is up": so it has to stay
        assert(d.run(r, seen) == SoundStep::None && d.play && r.up(kSoundPlay));
        r.leave(kSoundPlay);
        (void)d.run(r, false, 10000u);
        assert(d.run(r, false) == SoundStep::StopPlay && !r.use(kSoundPlay));
        d.runs(r, false);
        assert(d.play && r.up(kSoundPlay));
    }
    {
        SoundRest r = {};
        Dsp d = started();
        (void)d.run(r, false, 10000u);
        const SoundNow seen = d.now(r, false);
        assert(r.use(kSoundMic));
        assert(d.run(r, seen) == SoundStep::None && d.micGraph && r.up(kSoundMic));
        r.leave(kSoundMic);
        (void)d.run(r, false, 10000u);
        assert(d.run(r, false) == SoundStep::StopMic && !r.use(kSoundMic));   // its thread needs a moment to stop
        d.runs(r, false);
        assert(d.micFlows() && r.up(kSoundMic));
    }
}

static void byHandAndBusy() {
    {   // the closed loop of the amplifiers, or the test tone: the chain stays, the microphone goes
        SoundRest r = {};
        Dsp d = started();
        d.busy = true;
        for (int i = 0; i < 100; ++i) (void)d.run(r, false, 1000u);
        assert(d.play && !d.micGraph);
        d.runs(r, true);
        assert(d.quiet());                                     // the system's sleep ends it
    }
    {   // stopped by hand: no program starts it and none waits for it
        SoundRest r = {};
        Dsp d = started();
        d.play = d.micGraph = false;
        d.runs(r, false);
        assert(r.use(kSoundPlay));
        d.runs(r, false);
        assert(!d.play && d.steps == 0);
    }
    {   // the chain stopped by hand while everything rested: a recording does not start the microphone without it
        SoundRest r = {};
        Dsp d = resting(r);
        const int before = d.steps;
        r.play = false;
        assert(!r.use(kSoundMic));
        d.runs(r, false);
        assert(d.quiet() && d.steps == before);
        d.play = true;                                         // and started by hand again
        d.runs(r, false);
        assert(d.micFlows() && r.up(kSoundMic));
    }
    {   // a recording from the console starts and stops the microphone itself; a program can record afterwards
        SoundRest r = {};
        Dsp d = resting(r);
        const int before = d.steps;
        assert(!r.use(kSoundMicByHand));
        d.runs(r, false);
        assert(d.play && !d.micGraph && r.up(kSoundMicByHand) && d.steps == before + 1);
        d.micGraph = true;
        for (int i = 0; i < 100; ++i) (void)d.run(r, false, 1000u);
        assert(d.micGraph && d.steps == before + 1);
        d.micGraph = false;
        r.leave(kSoundMicByHand);
        (void)d.run(r, false);
        assert(!r.use(kSoundMic));
        d.runs(r, false);
        assert(d.micFlows() && r.up(kSoundMic));
    }
}

static void switched() {
    SoundRest r = {};
    Dsp d = resting(r);
    d.rest = false;
    assert(r.waits(false));
    d.runs(r, false);
    assert(d.play && d.micGraph && r.up(kSoundPlay | kSoundMic));   // off: both run for nobody, as before
    for (int i = 0; i < 100; ++i) (void)d.run(r, false, 60000u);
    assert(d.play && d.micGraph);
    d.rest = true;
    const uint64_t on = d.ms;
    while (d.micGraph) (void)d.run(r, false);
    assert(d.ms - on >= kLinuxPmdownMs);
    d.runs(r, false);
    assert(d.quiet());
}

static void sleeps() {
    for (int cut = 0; cut < 40; ++cut) {   // a program plays through a sleep of any length; the microphone nobody needs stays off after it
        SoundRest r = {};
        Dsp d = started();
        assert(r.use(kSoundPlay));
        d.runs(r, true, cut);
        d.runs(r, false, 40);
        assert(d.play && r.up(kSoundPlay));
        for (int i = 0; i < 20; ++i) (void)d.run(r, false, 1000u);
        assert(!d.micGraph && d.play);
    }
    for (int cut = 0; cut < 40; ++cut) {   // and one that records
        SoundRest r = {};
        Dsp d = started();
        assert(r.use(kSoundMic));
        d.runs(r, true, cut);
        d.runs(r, false, 40);
        assert(d.play && d.micFlows() && r.up(kSoundMic));
    }
    SoundRest r = {};                      // it ends during the sleep: nothing starts
    Dsp d = started();
    (void)r.use(kSoundPlay);
    d.runs(r, true);
    r.leave(kSoundPlay);
    d.runs(r, false);
    assert(d.quiet());
}

// Any order of everything: who was told that the chain is up has it until the end, and who asked for it gets it.
static void anyOrder() {
    uint32_t x = 2463534242u;
    auto dice = [&x](uint32_t n) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x % n; };
    static const uint32_t kWho[3] = { kSoundPlay, kSoundMic, kSoundDp };
    SoundRest r = {};
    Dsp d = started();
    bool sleeping = false, told[3] = {};
    int waited[3] = {}, rests = 0;
    for (int i = 0; i < 400000; ++i) {
        const SoundNow seen = d.now(r, sleeping);
        const uint32_t w = dice(3u);
        if (dice(20u) == 0u) {
            if (r.users & kWho[w]) { r.leave(kWho[w]); told[w] = false; }
            else told[w] = r.use(kWho[w]) && !sleeping;
            waited[w] = 0;
        }
        if (dice(200u) == 0u) d.failStarts = 1;
        const SoundStep s = d.run(r, seen);
        if (s == SoundStep::StopPlay && !sleeping) ++rests;
        for (int k = 0; k < 3; ++k) {
            if (sleeping) { told[k] = false; waited[k] = 0; }
            else if ((r.users & kWho[k]) && !told[k]) { told[k] = r.up(kWho[k]); assert(++waited[k] < 30); }
            if (told[k]) assert(d.play && r.up(kWho[k]) && (k != 1 || d.micFlows()));
        }
        d.ms += dice(4u) == 0u ? dice(4000u) : 5u;
        if (dice(sleeping ? 15u : 300u) == 0u) sleeping = !sleeping;
    }
    assert(rests > 100);
}

// The driver's thread that owns the chain, in virtual time and reduced to what decides when it looks again: its wait (waitEvents), its wake-up
// (wakeWorker) and the answers of the DSP. Every wait for an answer takes the wake-ups that come meanwhile (waitUntil). One thing happens at one
// given moment.
struct Owner {
    static constexpr uint32_t kAnswerMs = 5u, kAmpsMs = 45u, kStopAnswers = 5u, kStartAnswers = 7u;
    static constexpr uint32_t kStopMs = kAmpsMs + kStopAnswers * kAnswerMs, kStartMs = kStartAnswers * kAnswerMs, kPollMs = 5u;
    SoundRest r = {};
    uint64_t ms = 100000u, at = 0u, upAt = 0u, quietAt = 0u;
    void (*happens)(Owner &) = nullptr;
    bool play = true, sleeping = false, rest = true, woken = false;
    int looks = 0;

    void pass(uint32_t n, bool untilWoken) {
        for (; n != 0u && !(untilWoken && woken); --n) {
            ++ms;
            if (ms == at) happens(*this);
            if (at != 0u && ms >= at && upAt == 0u && r.up(kSoundPlay)) upAt = ms;
        }
    }
    void answers(uint32_t n) { for (; n != 0u; --n) { pass(kAnswerMs, false); woken = false; } }
    void look() {
        ++looks;
        r.hear();
        const bool asleep = sleeping;
        SoundNow n = {};
        n.ms = ms; n.sleeping = asleep; n.rest = rest; n.running = play; n.users = r.users;
        const SoundStep s = r.step(n);
        if (s == SoundStep::StopPlay) { play = false; pass(kAmpsMs, false); answers(kStopAnswers); }
        if (s == SoundStep::StartPlay) { answers(kStartAnswers); play = true; }
        if (asleep && SoundRest::quiet(0u, play) && quietAt == 0u) quietAt = ms;
    }
    void runs(uint32_t for_) {
        for (const uint64_t end = ms + for_; ms < end;) {
            look();
            assert(looks < 100000);   // it never sleeps
            pass(play ? kPollMs : r.waitMs(rest), true);
            woken = false;
        }
    }
    void wake() { woken = true; }
};

// Whatever comes while the owner is in the middle of a stop or a start gets its turn right after it, not at the owner's next look some seconds later.
static void wakeUps() {
    static const uint32_t kWorst = Owner::kStopMs + Owner::kStartMs + 2u * Owner::kPollMs;
    for (uint64_t k = 0; k < 300u; ++k) {   // the rest begins at about k = 100
        const uint64_t at = 100000u + kLinuxPmdownMs - 100u + k;
        Owner o;                            // a program starts
        o.at = at;
        o.happens = [](Owner &x) { if (!x.r.use(kSoundPlay)) x.wake(); };
        o.runs(9000u);
        assert(o.play && o.upAt != 0u && o.upAt - at <= kWorst);

        Owner s;                            // the system goes to sleep: opd2515_audio_sleep() waits for 4 s at the most
        s.at = at;
        s.happens = [](Owner &x) { x.sleeping = true; x.r.call(); x.wake(); };
        s.runs(12000u);
        assert(!s.play && s.quietAt != 0u && s.quietAt - at <= kWorst);

        Owner t;                            // the rest is switched off
        t.at = at;
        t.happens = [](Owner &x) { x.rest = false; x.r.call(); x.wake(); };
        t.runs(9000u);
        assert(t.play && t.upAt != 0u && t.upAt - at <= kWorst);
    }
    for (uint64_t k = 0; k < 100u; ++k) {   // the system goes to sleep while the chain comes up for a program
        Owner o;
        o.runs(8000u);
        assert(!o.play);
        (void)o.r.use(kSoundPlay);
        o.at = o.ms + 1u + k;
        o.happens = [](Owner &x) { x.sleeping = true; x.r.call(); x.wake(); };
        o.runs(12000u);
        assert(!o.play && o.quietAt != 0u && o.quietAt - o.at <= kWorst);
    }
    Owner o;                                // and without anybody it sleeps: a look every 5 s
    o.runs(8000u);
    const int looks = o.looks;
    o.runs(600000u);
    assert(!o.play && o.looks - looks <= 121);
}

// Two real threads: the owner takes the chain down whenever it sees nobody, a program starts and stops.
static void threads() {
    SoundRest r = {};
    std::atomic<bool> path{ true }, end{ false };
    std::atomic<uint64_t> rests{ 0 };
    std::thread owner([&] {
        SoundNow n = {};
        n.rest = true;
        while (!end.load(std::memory_order_relaxed)) {
            n.ms += 5001u;
            n.running = path.load(std::memory_order_relaxed);
            n.users = __atomic_load_n(&r.users, __ATOMIC_SEQ_CST);
            const SoundStep s = r.step(n);
            if (s == SoundStep::StopPlay) { path.store(false); ++rests; }
            if (s == SoundStep::StartPlay) path.store(true);
        }
    });
    uint64_t early = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; rests.load() < 3000u && std::chrono::steady_clock::now() - start < std::chrono::seconds(5); ++i) {
        if (!r.use(kSoundPlay)) while (!r.up(kSoundPlay)) std::this_thread::yield();
        for (int k = 0; k < 20; ++k) early += path.load() ? 0u : 1u;
        r.leave(kSoundPlay);
        for (volatile int k = 0; k < (i & 63); k = k + 1) {}
        if ((i & 255) == 0) std::this_thread::yield();
    }
    end = true;
    owner.join();
    printf("two threads: %llu rests, %llu times without a chain\n", (unsigned long long)rests.load(), (unsigned long long)early);
    assert(early == 0u && rests.load() != 0u);
}

static void mapHandleInvalidation() {
    assert(!shouldInvalidateMapHandle(false, false, 0u));
    assert(!shouldInvalidateMapHandle(false, true,  0u));
    assert(!shouldInvalidateMapHandle(false, false, 2u));
    assert( shouldInvalidateMapHandle(true,  false, 0u));
    assert(!shouldInvalidateMapHandle(true,  true,  0u));
    assert(!shouldInvalidateMapHandle(true,  false, 1u));
    assert(!shouldInvalidateMapHandle(true,  false, 2u));
    assert(!shouldInvalidateMapHandle(true,  true,  2u));
}

static void writeHealthAndBackoff() {
    // Independent AudioReach GPR status constants: 0x0 = AR_EOK, 0x2 = AR_EBADPARAM (observed on AudioPD PDR).
    static constexpr uint32_t kArEok = 0x0u;
    static constexpr uint32_t kArEbadparam = 0x2u;

    AudioWriteHealth h = {};
    assert(h.shouldPump());
    assert(!h.needsRecover(1000u));
    assert(h.cooldownRemainingMs(1000u) == 0u);

    // 7 transient errors (< threshold 8) do not block pumping; a single OK resets the streak.
    for (uint32_t i = 0; i < kAudioWriteErrThresh - 1u; ++i) {
        assert(h.onWriteDone(kArEbadparam, 1000u + i) == WriteDoneAction::TransientErr);
        assert(h.shouldPump());
        assert(!h.needsRecover(1000u + i));
    }
    // Time-advance invariance: silence after a sub-threshold burst must never escalate.
    assert(h.shouldPump());
    assert(!h.needsRecover(61000u));
    assert(h.cooldownRemainingMs(61000u) == 0u);

    assert(h.onWriteDone(kArEok, 61000u) == WriteDoneAction::Ok);
    assert(h.consecErrs == 0u && h.shouldPump());

    // Full 8-slot burst of AR_EBADPARAM immediately halts pumping and schedules recovery #1.
    for (uint32_t i = 0; i < kAudioWriteErrThresh - 1u; ++i) {
        assert(h.onWriteDone(kArEbadparam, 70000u + i) == WriteDoneAction::TransientErr);
    }
    assert(h.onWriteDone(kArEbadparam, 70010u) == WriteDoneAction::TriggerRecover);
    assert(!h.shouldPump());
    assert(h.needsRecover(70010u));
    assert(h.takeRecover(70010u));
    assert(h.consecFailRecoveries == 1u && h.totalRecoveries == 1u);
    assert(!h.takeRecover(70010u));

    // Pipeline restart clears per-run error/block flags but preserves failure budget & cooldown (2000 ms).
    h.onPipelineRestart();
    assert(h.shouldPump() && h.consecErrs == 0u && h.consecFailRecoveries == 1u);

    // If the restarted pipeline still hits 8 consecutive errors before cooldown ends, pump halts and waits.
    for (uint32_t i = 0; i < kAudioWriteErrThresh - 1u; ++i) {
        assert(h.onWriteDone(kArEbadparam, 70500u + i) == WriteDoneAction::TransientErr);
    }
    assert(h.onWriteDone(kArEbadparam, 70510u) == WriteDoneAction::TriggerRecover);
    assert(!h.shouldPump());
    assert(!h.needsRecover(70510u));
    assert(h.cooldownRemainingMs(70510u) == 1500u);
    assert(!h.takeRecover(71999u));
    assert(h.needsRecover(72010u));
    assert(h.takeRecover(72010u));   // recovery #2 -> 4000 ms cooldown (until 76010)
    assert(h.consecFailRecoveries == 2u);

    h.onPipelineRestart();
    for (uint32_t i = 0; i < kAudioWriteErrThresh; ++i) {
        (void)h.onWriteDone(kArEbadparam, 72500u + i);
    }
    assert(!h.shouldPump() && !h.needsRecover(75999u));
    assert(h.cooldownRemainingMs(75010u) == 1000u);
    assert(h.takeRecover(76010u));   // recovery #3 (max) -> 8000 ms cooldown
    assert(h.consecFailRecoveries == kAudioWriteMaxRecoveries);

    // Exhausted budget: pump halts permanently (Throttle) with zero further recovery thrashing.
    h.onPipelineRestart();
    for (uint32_t i = 0; i < kAudioWriteErrThresh - 1u; ++i) {
        assert(h.onWriteDone(kArEbadparam, 90000u + i) == WriteDoneAction::TransientErr);
    }
    assert(h.onWriteDone(kArEbadparam, 90010u) == WriteDoneAction::Throttle);
    assert(!h.shouldPump());
    assert(!h.needsRecover(200000u));
    assert(!h.takeRecover(200000u));
    assert(h.cooldownRemainingMs(200000u) == 0u);

    // Explicit session reset (sleep or manual stop) restores a fresh recovery budget.
    h.onSessionReset();
    assert(h.shouldPump() && h.consecFailRecoveries == 0u && h.consecErrs == 0u);
    for (uint32_t i = 0; i < kAudioWriteErrThresh; ++i) (void)h.onWriteDone(kArEbadparam, 210000u + i);
    assert(h.takeRecover(210010u));
    h.onPipelineRestart();
    // Healthy write resets failure budget back to 0.
    assert(h.onWriteDone(kArEok, 210050u) == WriteDoneAction::Ok);
    assert(h.consecFailRecoveries == 0u && h.shouldPump());
}

static void micReadHealthAndFlow() {
    MicReadHealth m = {};
    assert(m.goodPeriods == 0u && !m.aborted);
    for (uint32_t i = 0; i < kMicReadErrThresh - 1u; ++i) {
        assert(m.onReadDone(0x2u) == MicReadAction::TransientErr);
        assert(m.goodPeriods == 0u && !m.aborted);
    }
    assert(m.onReadDone(0x0u) == MicReadAction::Ok);
    assert(m.goodPeriods == 1u && m.consecErrs == 0u && !m.aborted);

    for (uint32_t i = 0; i < kMicReadErrThresh - 1u; ++i) {
        assert(m.onReadDone(0x2u) == MicReadAction::TransientErr);
    }
    assert(m.onReadDone(0x2u) == MicReadAction::Abort);
    assert(m.aborted && m.goodPeriods == 1u);
    assert(m.onReadDone(0x2u) == MicReadAction::Abort);
    m.reset();
    assert(m.goodPeriods == 0u && m.consecErrs == 0u && !m.aborted);
}

static void recoveryWithSoundRest() {
    // Scenario A: active Chrome + SmartPA + Mic hit AudioPD PDR -> StopMic -> StopPlay (invalidate handle) -> StartPlay (new handle) -> StartMic.
    {
        SoundRest r = {};
        Dsp d = started();
        d.busy = true;
        assert(r.use(kSoundPlay | kSoundMic));
        uint32_t mapHandle = 0xb0cb85a8u;
        bool recovering = true;
        bool invalidated = false;
        for (int i = 0; i < 40; ++i) {
            SoundNow n = d.now(r, false);
            n.recovering = recovering;
            const SoundStep s = d.run(r, n);
            if (s == SoundStep::StopPlay) {
                assert(shouldInvalidateMapHandle(recovering, false, d.micState()));
                mapHandle = 0u;
                invalidated = true;
                recovering = false;
            }
            if (s == SoundStep::StartPlay && mapHandle == 0u) {
                mapHandle = 0xc0001234u;
            }
            d.ms += 5u;
        }
        assert(invalidated && !recovering);
        assert(mapHandle == 0xc0001234u);
        assert(d.play && d.micFlows() && r.up(kSoundPlay | kSoundMic));
    }

    // Scenario B: MicReadHealth aborts mic before SoundRest steps StopMic -> SoundRest still preserves mic restart intent.
    {
        SoundRest r = {};
        Dsp d = started();
        assert(r.use(kSoundPlay | kSoundMic));
        // MicReadHealth aborts mic asynchronously before SoundRest observes micState==2.
        d.micWants = false;
        d.micMoves = 2;
        bool micAborted = true;
        bool recovering = true;
        uint32_t mapHandle = 0xb0cb85a8u;
        for (int i = 0; i < 40; ++i) {
            SoundNow n = d.now(r, false);
            n.recovering = recovering;
            n.micAborted = micAborted;
            micAborted = false;
            const SoundStep s = d.run(r, n);
            if (s == SoundStep::StopPlay) {
                mapHandle = 0u;
                recovering = false;
            }
            if (s == SoundStep::StartPlay && mapHandle == 0u) mapHandle = 0xc0005678u;
            d.ms += 5u;
        }
        assert(mapHandle == 0xc0005678u);
        assert(d.play && d.micFlows() && r.up(kSoundPlay | kSoundMic));
    }

    // Scenario C: system sleep arrives mid-recovery -> sleeping takes strict precedence, never starts graphs while asleep.
    {
        SoundRest r = {};
        Dsp d = started();
        assert(r.use(kSoundPlay | kSoundMic));
        bool recovering = true;
        // First tick starts StopMic under recovering=true.
        SoundNow n0 = d.now(r, false);
        n0.recovering = recovering;
        assert(d.run(r, n0) == SoundStep::StopMic);
        // Sleep arrives while mic is stopping; recovering stays set until StopPlay executes.
        for (int i = 0; i < 20; ++i) {
            SoundNow n = d.now(r, true);
            n.recovering = recovering;
            const SoundStep s = d.run(r, n);
            assert(s != SoundStep::StartPlay && s != SoundStep::StartMic);
            if (s == SoundStep::StopPlay) recovering = false;
            d.ms += 5u;
        }
        assert(d.quiet() && !d.play && !d.micGraph && !recovering);
    }

    // Scenario D ([OPEN-1]): system sleep arrives AND cancels while mic is still stopping (micState==1).
    // gSoundRecover MUST remain true until StopPlay runs so pumpBlocked cannot permanently wedge playback.
    {
        SoundRest r = {};
        Dsp d = started();
        d.rest = false;   // default gSoundRestOn == 0
        AudioWriteHealth wh = {};
        for (uint32_t i = 0; i < kAudioWriteErrThresh; ++i) (void)wh.onWriteDone(0x2u, 1000u + i);
        assert(!wh.shouldPump() && wh.takeRecover(1010u));
        bool recovering = true;
        uint32_t mapHandle = 0xb0cb85a8u;

        // Tick 1 (awake): StopMic begins (micState becomes 1).
        SoundNow n1 = d.now(r, false);
        n1.recovering = recovering;
        assert(d.run(r, n1) == SoundStep::StopMic);
        assert(d.micState() == 1u && d.play);

        // Tick 2 (sleep arrives while micState==1): recovering is NOT cleared before StopPlay!
        SoundNow n2 = d.now(r, true);
        n2.recovering = recovering;
        assert(d.run(r, n2) == SoundStep::None);
        assert(recovering && d.play);

        // Tick 3+ (sleep cancelled before StopPlay): recovery finishes StopPlay -> StartPlay -> StartMic!
        for (int i = 0; i < 40; ++i) {
            SoundNow n = d.now(r, false);
            n.recovering = recovering;
            const SoundStep s = d.run(r, n);
            if (s == SoundStep::StopPlay) {
                mapHandle = 0u;
                recovering = false;
                wh.onPipelineRestart();
            }
            if (s == SoundStep::StartPlay && mapHandle == 0u) {
                mapHandle = 0xc0009999u;
                wh.onPipelineRestart();
            }
            d.ms += 5u;
        }
        assert(!recovering && wh.shouldPump() && mapHandle == 0xc0009999u && d.play && d.micFlows());
    }

    // Scenario E ([OPEN-2]): simultaneous speaker + DP audio PDR recovery (including idle-open DP).
    {
        assert( shouldDpDeferForSpeakerRecovery(true,  true,  false, false));
        assert( shouldDpDeferForSpeakerRecovery(true,  false, true,  false));
        assert( shouldDpDeferForSpeakerRecovery(true,  false, false, true));
        assert(!shouldDpDeferForSpeakerRecovery(true,  false, false, false));
        assert(!shouldDpDeferForSpeakerRecovery(false, true,  true,  true));

        assert( shouldCloseDpForSpeakerRecovery(true,  true));
        assert(!shouldCloseDpForSpeakerRecovery(true,  false));
        assert(!shouldCloseDpForSpeakerRecovery(false, true));

        // Simulate both speaker and DP open when AudioPD PDR invalidates mapHandle:
        // DP defers reopen/recovery while speaker is blocked/recovering; speaker StopPlay closes DP,
        // invalidates mapHandle, StartPlay remaps, and DP reopens cleanly against the new handle.
        SoundRest r = {};
        Dsp d = started();
        assert(r.use(kSoundPlay | kSoundDp));
        AudioWriteHealth spkH = {}, dpH = {};
        bool dpOpen = true;
        uint32_t mapHandle = 0xb0cb85a8u;
        for (uint32_t i = 0; i < kAudioWriteErrThresh; ++i) {
            (void)spkH.onWriteDone(0x2u, 2000u + i);
            (void)dpH.onWriteDone(0x2u, 2000u + i);
        }
        assert(!spkH.shouldPump() && !dpH.shouldPump());
        // DP tick runs BEFORE soundRestTick: must defer while speaker recovery is pending!
        assert(shouldDpDeferForSpeakerRecovery(d.play, false, !spkH.shouldPump(), spkH.recoverPending));
        assert(dpH.totalRecoveries == 0u);

        assert(spkH.takeRecover(2010u));
        bool recovering = true;
        for (int i = 0; i < 40; ++i) {
            // DP tick must continue deferring until speaker StopPlay completes.
            if (!dpOpen && !shouldDpDeferForSpeakerRecovery(d.play, recovering, !spkH.shouldPump(), spkH.recoverPending) &&
                mapHandle != 0u) {
                dpOpen = true;
                dpH.onPipelineRestart();
            }
            SoundNow n = d.now(r, false);
            n.recovering = recovering;
            const SoundStep s = d.run(r, n);
            if (s == SoundStep::StopPlay) {
                if (shouldCloseDpForSpeakerRecovery(dpOpen, recovering)) {
                    dpOpen = false;
                    dpH.onPipelineRestart();
                }
                assert(shouldInvalidateMapHandle(recovering, dpOpen, d.micState()));
                mapHandle = 0u;
                recovering = false;
                spkH.onPipelineRestart();
            }
            if (s == SoundStep::StartPlay && mapHandle == 0u) {
                mapHandle = 0xc000aaaau;
                spkH.onPipelineRestart();
            }
            d.ms += 5u;
        }
        assert(!recovering && mapHandle == 0xc000aaaau && d.play && dpOpen && spkH.shouldPump() && dpH.shouldPump());
        assert(dpH.totalRecoveries == 0u);
    }

    // Scenario F ([OPEN-4]): s6 mic stop / byHand / non-live abort must never trigger SoundRest auto-restart.
    {
        assert( shouldSignalAutoMicAbort(true,  false, false));   // managed live mic running -> auto-restart
        assert(!shouldSignalAutoMicAbort(true,  false, true));    // user already called `s6 mic stop` -> do NOT undo
        assert(!shouldSignalAutoMicAbort(true,  true,  false));   // `s6 mic live` by-hand -> do NOT hijack SoundRest
        assert(!shouldSignalAutoMicAbort(false, false, false));   // 2s test capture -> do NOT restart
        assert(!shouldSignalAutoMicAbort(false, true,  true));
    }
}

int main() {
    sleepOnly();
    nobody();
    plays();
    records();
    meeting();
    byHandAndBusy();
    switched();
    sleeps();
    anyOrder();
    wakeUps();
    threads();
    mapHandleInvalidation();
    writeHealthAndBackoff();
    micReadHealthAndFlow();
    recoveryWithSoundRest();
    printf("sound_rest_host_test: ALL PASS\n");
    return 0;
}
