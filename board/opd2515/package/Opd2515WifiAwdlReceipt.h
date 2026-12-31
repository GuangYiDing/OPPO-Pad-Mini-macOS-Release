// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace opd_awdl_watch {
// One bounded automatic pause. Only the Wi-Fi worker operates the radio.
struct Receipt {
    enum State : uint8_t { Idle, Pending, Stopping, Paused, Waking, Done, Cancelled, Failed };
    enum Reason : uint8_t { None, Timeout, System, Activity, Unsafe, Stop, Start, Stale,
                            Operator, Blocked, Reset, StaLight };
    struct Status {
        uint64_t stoppedAt, startAt, upAt;
        State state;
        Reason reason;
        uint64_t nativeAt, dataAt, actionAt;
        uint32_t native;
    } view;
    enum Input : uint8_t { Data, Action, Off, Other };
    enum Request : uint8_t { NoRequest, Traffic, Asquic, Airdrop, Browse, Resolve, Sync, Presence };
    Request first;
    bool waitingReply, demandSeen, probePause;
    uint32_t staMhz;
    uint64_t since, run, wakeAt, failedAt, lastStaBusyAt;
    // All instants use mach_continuous_time in ns, including sleep.
    static constexpr uint64_t Ms = 1000000, Fresh = 1500 * Ms, Window = 25000 * Ms;
    static constexpr uint64_t Hold = 30000 * Ms, Probe = 2200 * Ms;
    static constexpr uint64_t ProbeQuiet = 1200 * Ms, ProbeMax = 5000 * Ms;
    static constexpr uint64_t AirdropEdge = 30000 * Ms;

    bool timeoutWake() const {
        return view.state == Done && view.reason == Timeout && !demandSeen;
    }
    uint64_t holdDuration(bool probing) const {
        return (probing && timeoutWake()) ? Probe : Hold;
    }

    // TX producers only report validated, directed frames.
    void input(Input code, uint64_t at) {
        if (code == Off || code == Other) request(code == Off ? System : Unsafe, at);
        else if (live()) {
            demandSeen = true;
            if (!view.startAt) {
                auto &when = code == Data ? view.dataAt : view.actionAt;
                if (!when) when = at;
                request(Activity, at);
            }
        }
    }
    bool pause(uint64_t now, uint64_t id, uint32_t sta, bool probing = false) {
        if (live() || !id || !sta ||
            (view.upAt && (now < view.upAt || now - view.upAt < holdDuration(probing)))) return false;
        const bool fromProbe = probing && timeoutWake();
        *this = {};
        run = id;
        staMhz = sta;
        since = now;
        probePause = fromProbe;
        view.state = Pending;
        return true;
    }
    bool resume(uint64_t now) {
        if (view.state != Pending && view.state != Stopping && !paused()) return false;
        request(Operator, now);
        return true;
    }
    void systemRequest(Request kind, uint32_t set, uint64_t at) {
        if (!kind || view.state < Pending || view.state > Waking) return;
        demandSeen = true;
        if (view.state == Waking) return;
        if (!first) {
            first = kind;
            view.native = set;
            view.nativeAt = at;
        }
        request(Activity, at);
    }
    const char *requestText() const {
        static const char *const names[] = {"none","traffic+","asquic+","airdrop+","browse+","resolve","sync+","presence+"};
        static_assert(sizeof(names) / sizeof(names[0]) == Presence + 1, "request names");
        return names[first];
    }
    bool live() const { return view.state >= Pending && view.state <= Waking; }
    bool paused() const { return view.state == Paused; }
    void cancel(Reason why = System) {
        if (live()) { view.state = Cancelled; view.reason = why; }
    }
    void request(Reason why, uint64_t at) {
        if (view.state == Pending) cancel(why);
        else if (view.reason == None && (view.state == Stopping || paused())) {
            wakeAt = at;
            view.reason = why;
        }
    }
    void expire(uint64_t now, bool staBusy = false) {
        if (view.state == Pending && (now < since || now - since >= Fresh)) cancel(Stale);
        if (paused() && (now < view.stoppedAt || now - view.stoppedAt >= Window)) request(Timeout, now);
        // Scanning and joining have their own deadlines. Preserve the wake
        // timestamp, but only charge START for time after STA releases the radio.
        if (staBusy && wakeBeforeScan()) lastStaBusyAt = now;
    }
    bool beginStop(uint64_t now, bool eligible) {
        expire(now);
        if (view.state != Pending) return false;
        if (!eligible) { cancel(Unsafe); return false; }
        view.state = Stopping;
        return true;
    }
    void stopped(bool ok, uint64_t now, bool outstanding = false) {
        if (view.state != Stopping) return;
        if (!ok) { view.state = Failed; view.reason = Stop; failedAt = now; waitingReply = outstanding; }
        else { view.stoppedAt = now; view.state = Paused; expire(now); }
    }
    bool beginWake(uint64_t now) {
        expire(now);
        if (!paused() || view.reason == None) return false;
        view.state = Waking;
        return true;
    }
    bool wakeBeforeScan() const { return paused() && view.reason != None; }
    // A contended system snapshot or key install can defer a requested START.
    bool wakeBlocked(uint64_t now) {
        if (!paused()) return false;
        if (view.reason == None) request(Unsafe, now);
        auto from = wakeAt < view.stoppedAt ? view.stoppedAt : wakeAt;
        if (lastStaBusyAt > from) from = lastStaBusyAt;
        if (now >= from && now - from < Fresh) return false;
        view.state = Failed;
        view.reason = Blocked;
        failedAt = now;
        return true;
    }
    void finished(bool ok, uint64_t now, bool outstanding = false) {
        if (view.state != Waking) return;
        if (!ok) { view.state = Failed; view.reason = Start; failedAt = now; waitingReply = outstanding; }
        else view.state = Done;
    }
    const char *stateText() const {
        static const char *const names[] = {"idle","pending","stopping","paused","waking","done","cancelled","failed"};
        return names[view.state];
    }
    const char *reasonText() const {
        static const char *const names[] = {"none","timeout","system","activity","unsafe","stop","start",
            "stale","off","blocked","reset","sta_light"};
        static_assert(sizeof(names) / sizeof(names[0]) == StaLight + 1, "reason names");
        return names[view.reason];
    }
};
bool requested();
bool receiptLive();
void systemRequest(Receipt::Request kind, uint32_t set);
uint64_t queueTicket(bool *queuedOnly = nullptr);
void input(Receipt::Input code);
} // namespace opd_awdl_watch
