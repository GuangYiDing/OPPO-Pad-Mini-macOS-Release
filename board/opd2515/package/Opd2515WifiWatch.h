// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Opd2515WifiWatch.h: notices a Wi-Fi connection that looks fine and on which nothing comes back any more, and what is done about it.
//
// The stock driver's detector (wlan_dp_nud_tracking.c, NUD = "neighbour unreachable") asks the same question: the system got no answer from
// its router; was anything sent, was it acknowledged, did anything come back? It is off in OPPO's configuration (gEnableNUDTracking=0),
// because Android looks after it above the driver. macOS counts on the driver.
//
// It costs no radio time while all is well: it only listens to what goes by. A connection is suspicious when the system asked at least
// kAskSeconds different seconds in at least kAskMs and not one frame came back for this device alone. Then it asks the neighbours known from
// before (at most kNeighbours of them, normally the router alone) with an ordinary ARP request each. Anybody's answer ends it: a server that is
// down, or a router without internet, is not our fault.
//
// No kernel and no radio in here; the driver and tests/wifi_watch_host_test.cpp compile this file.
#pragma once
#include <stdint.h>
#include <string.h>

namespace opd2515_watch {

constexpr uint32_t kAskSeconds = 5u, kAskMs = 8000u;
constexpr uint32_t kNeighbours = 4u;
constexpr uint32_t kProbeMs = 1500u, kRepairMs = 2000u;
constexpr uint32_t kQuietMs = 60000u;                                         // after a round that changed nothing
constexpr uint32_t kHoldFirstMs = 5u * 60000u, kHoldMostMs = 60u * 60000u;   // between two joins, doubled each time it did not help

inline uint16_t be16(const uint8_t *p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

// Does the sender of this Ethernet frame wait for an answer?
inline bool expectsAnswer(const uint8_t *f, uint32_t n) {
    if (!f || n < 34u) return false;
    const uint16_t type = be16(f + 12u);
    if (type == 0x0806u) {   // ARP request that is not an announcement of the own address
        return n >= 42u && be16(f + 20u) == 1u && memcmp(f + 28u, f + 38u, 4u) != 0;
    }
    if (f[0] & 1u) return false;
    const uint8_t *l4 = nullptr;
    uint32_t len = 0u;
    uint8_t proto = 0u;
    if (type == 0x0800u) {
        const uint32_t ihl = (f[14] & 0x0fu) * 4u, total = be16(f + 16u);
        if (ihl < 20u || total < ihl || 14u + ihl > n || (be16(f + 20u) & 0x1fffu) != 0u) return false;
        proto = f[23];
        l4 = f + 14u + ihl;
        len = total - ihl;
        if (len > n - 14u - ihl) len = n - 14u - ihl;
    } else if (type == 0x86ddu && n >= 54u) {
        proto = f[20];
        l4 = f + 54u;
        len = be16(f + 18u);
        if (len > n - 54u) len = n - 54u;
    } else {
        return false;
    }
    if (proto == 6u && len >= 20u) {   // TCP: SYN, FIN or data
        const uint32_t head = (l4[12] >> 4) * 4u;
        return (l4[13] & 0x04u) == 0u && ((l4[13] & 0x03u) != 0u || len > head);
    }
    if (proto == 17u && len >= 8u) return be16(l4 + 2u) == 53u;             // DNS
    if (proto == 1u && len >= 1u) return l4[0] == 8u;                      // echo request
    if (proto == 58u && len >= 1u) return l4[0] == 128u || l4[0] == 135u;  // echo request, neighbour solicitation
    return false;
}

// An ARP request of an ordinary station (RFC 826), to one address only
inline void buildArpRequest(uint8_t out[42], const uint8_t ownMac[6], const uint8_t ownIp[4], const uint8_t mac[6], const uint8_t ip[4]) {
    static const uint8_t kHead[10] = { 0x08u, 0x06u, 0x00u, 0x01u, 0x08u, 0x00u, 0x06u, 0x04u, 0x00u, 0x01u };
    memset(out, 0, 42u);
    memcpy(out, mac, 6u);
    memcpy(out + 6u, ownMac, 6u);
    memcpy(out + 12u, kHead, 10u);
    memcpy(out + 22u, ownMac, 6u);
    memcpy(out + 28u, ownIp, 4u);
    memcpy(out + 38u, ip, 4u);
}

// IEEE 802.11-2020 9.6.4.4: the receiver (initiator = 0) ends a block-ack session. 24 bytes of header, with `prot` room for the cipher's
// 8 bytes before and after, as in buildAddbaRespFrame().
inline uint32_t buildDelba(uint8_t *out, uint32_t cap, const uint8_t ap[6], const uint8_t own[6], uint16_t seq, uint8_t tid, bool prot) {
    const uint32_t off = prot ? 32u : 24u, total = off + 6u + (prot ? 8u : 0u);
    if (!out || cap < total) return 0u;
    memset(out, 0, total);
    out[0] = 0xd0u;
    out[1] = prot ? 0x40u : 0u;
    memcpy(out + 4u, ap, 6u);
    memcpy(out + 10u, own, 6u);
    memcpy(out + 16u, ap, 6u);
    out[22] = static_cast<uint8_t>(seq << 4);
    out[23] = static_cast<uint8_t>(seq >> 4);
    out[off] = 3u;             // block ack
    out[off + 1u] = 2u;        // DELBA
    out[off + 3u] = static_cast<uint8_t>((tid & 0x0fu) << 4);
    out[off + 4u] = 39u;       // reason: timeout
    return total;
}

enum Mode : uint8_t { kOff = 0, kRepair = 1, kLook = 2 };   // kLook only counts, for tests

// What the driver has to do now. The first three also ask the neighbours (again).
enum Step : uint8_t {
    kNothing = 0,
    kAsk,          // only ask the neighbours
    kWakeUp,       // leave power save: the access point hears that we are awake and hands out what it holds back
    kBlockAck,     // end the block-ack sessions in which we receive: the access point starts new ones with a window of its own
    kJoinAgain,    // let go; macOS joins again
    kBackToNormal, // the round is over without a new join: power save again
    kSteps
};

struct Neighbour {
    uint8_t  mac[6];
    uint8_t  ip[4];
    uint64_t heardMs;   // 0: free. Any frame from it counts, not only ARP
    uint8_t  rank;      // who has to make room first, see below
};
// A device that asked for our address, one that has answered us (macOS has to ask the router before anything else), and the one through which
// frames of others come to us: that is the router. A new one never takes the place of a higher one, however long nothing came from there.
enum : uint8_t { kAsker = 0, kAnswered = 1, kRouter = 2 };

struct Counters {
    uint32_t suspicions;       // the system asked and nobody answered
    uint32_t blind;            // ... and no neighbour is known that could be asked
    uint32_t answered;         // the first question was answered: nothing wrong with the connection
    uint32_t dead;             // nobody answered it
    uint32_t steps[kSteps];    // how often each was done
    uint32_t helped[kSteps];   // the first answer came after this one
    uint32_t held;             // joining again would have been next, but it had not helped before
    uint32_t notAcked, acked;  // our frames during the last suspicion, by what the radio said
    uint32_t group;            // frames for everybody during the last suspicion
};

// Two threads: a sender only touches `ask...`, `own...` (sent()) and two counts (ended()), the worker the rest. A torn time costs one second at most.
struct Watch {
    Mode      mode = kRepair;
    Counters  n = {};
    // since the last frame for this device
    uint32_t  askSeconds = 0u;
    uint64_t  firstAskMs = 0u, lastAskMs = 0u;
    uint8_t   ownIp[4] = {};
    bool      haveIp = false;
    Neighbour who[kNeighbours] = {};
    Step      at = kNothing; // the last step done, kNothing = no suspicion
    uint64_t  dueMs = 0u;
    uint64_t  quietUntilMs = 0u;
    uint64_t  holdUntilMs = 0u;
    uint32_t  holdMs = 0u;
    bool      joined = false;   // this connection is one that the watch asked for, and nobody has spoken yet

    bool on() const { return mode != kOff; }
    bool busy() const { return at != kNothing; }

    void linkUp() {
        askSeconds = 0u;
        firstAskMs = lastAskMs = 0u;
        haveIp = false;
        memset(who, 0, sizeof(who));
        at = kNothing;
        quietUntilMs = 0u;
        heardWhileBusy = false;
    }

    void sent(const uint8_t *f, uint32_t len, uint64_t nowMs) {
        if (len >= 42u && be16(f + 12u) == 0x0806u) learnIp(f + 28u);
        else if (len >= 34u && be16(f + 12u) == 0x0800u) learnIp(f + 26u);
        if (!expectsAnswer(f, len)) return;
        if (askSeconds == 0u) firstAskMs = nowMs;
        else if (nowMs < lastAskMs + 1000u) return;
        lastAskMs = nowMs;
        askSeconds++;
    }

    // A frame out of the air, already decrypted
    void heard(const uint8_t *f, uint32_t len, uint64_t nowMs) {
        if (len < 14u) return;
        if (len >= 42u && be16(f + 12u) == 0x0806u) learn(f + 22u, f + 28u, nowMs, (f[0] & 1u) == 0u || (haveIp && memcmp(f + 38u, ownIp, 4u) == 0), be16(f + 20u) == 2u ? kAnswered : kAsker);
        if (f[0] & 1u) {
            if (busy()) n.group++;
            return;
        }
        known(f, len, nowMs);
        askSeconds = 0u;
        quietUntilMs = 0u;
        if (joined) {
            joined = false;
            n.helped[kJoinAgain]++;   // the hold stays: every new connection hears somebody, this alone does not show that it was worth it
        }
        if (busy()) heardWhileBusy = true;
    }

    void ended(bool acknowledged) {
        if (!busy()) return;
        if (acknowledged) n.acked++; else n.notAcked++;
    }

    // `s6 wifi watch clear`
    void forget() {
        n = {};
        holdMs = 0u;
        holdUntilMs = 0u;
    }

    // It is switched off, or there is no link. true: power save has been switched off for the suspicion.
    bool stop() {
        const bool awake = at == kWakeUp || at == kBlockAck;
        at = kNothing;
        askSeconds = 0u;
        heardWhileBusy = false;
        return awake;
    }

    // Now and then while the link is up. away: the radio is on another channel, for a scan or for AirDrop, so nobody can be heard.
    Step tick(uint64_t nowMs, bool away) {
        if (!on()) { at = kNothing; return kNothing; }
        if (busy() && heardWhileBusy) {
            const Step was = at;
            heardWhileBusy = false;
            at = kNothing;
            if (was == kAsk) { n.answered++; return kNothing; }
            n.helped[was]++;
            return done(kBackToNormal);
        }
        if (away) { if (busy()) dueMs = nowMs + kProbeMs; return kNothing; }
        if (!busy()) {
            if (askSeconds < kAskSeconds || nowMs < firstAskMs + kAskMs || nowMs < quietUntilMs) return kNothing;
            n.suspicions++;
            n.acked = n.notAcked = n.group = 0u;
            if (!haveIp || !anybody()) { n.blind++; askSeconds = 0u; return kNothing; }
            heardWhileBusy = false;
            return go(kAsk, nowMs + kProbeMs);
        }
        if (nowMs < dueMs) return kNothing;
        if (at == kAsk) {
            n.dead++;
            if (mode != kRepair) return rest(nowMs);
            return go(kWakeUp, nowMs + kRepairMs);
        }
        if (at == kWakeUp) return go(kBlockAck, nowMs + kRepairMs);
        if (nowMs < holdUntilMs) {
            n.held++;
            (void)rest(nowMs);
            return done(kBackToNormal);
        }
        if (nowMs >= holdUntilMs + kHoldMostMs) holdMs = 0u;   // it has been good for long
        holdMs = holdMs == 0u ? kHoldFirstMs : (holdMs * 2u > kHoldMostMs ? kHoldMostMs : holdMs * 2u);
        holdUntilMs = nowMs + holdMs;
        joined = true;
        at = kNothing;
        askSeconds = 0u;
        return done(kJoinAgain);
    }

    bool anybody() const {
        for (const Neighbour &w : who) if (w.heardMs) return true;
        return false;
    }

private:
    bool heardWhileBusy = false;

    Step done(Step s) { n.steps[s]++; return s; }
    Step go(Step s, uint64_t until) { at = s; dueMs = until; return done(s); }
    Step rest(uint64_t nowMs) {
        at = kNothing;
        askSeconds = 0u;
        quietUntilMs = nowMs + kQuietMs;
        return kNothing;
    }
    void learnIp(const uint8_t *ip) {
        if ((ip[0] | ip[1] | ip[2] | ip[3]) == 0u) return;
        memcpy(ownIp, ip, 4u);
        haveIp = true;
    }
    // toUs: only somebody who has spoken to us is worth asking. What strangers tell everybody may only change what is known: four of them who
    // never answer would push out the router.
    void learn(const uint8_t *mac, const uint8_t *ip, uint64_t nowMs, bool toUs, uint8_t rank) {
        if ((mac[0] & 1u) || (ip[0] | ip[1] | ip[2] | ip[3]) == 0u) return;
        Neighbour *to = &who[0];
        for (Neighbour &w : who) {
            if (w.heardMs && memcmp(w.ip, ip, 4u) == 0) { to = &w; break; }
            if (w.heardMs == 0u ? to->heardMs != 0u : to->heardMs != 0u && (w.rank < to->rank || (w.rank == to->rank && w.heardMs < to->heardMs))) to = &w;
        }
        const bool same = to->heardMs && memcmp(to->ip, ip, 4u) == 0;
        if (!same && (!toUs || (to->heardMs && to->rank > rank))) return;
        if (!same || (toUs && rank > to->rank)) to->rank = rank;
        memcpy(to->mac, mac, 6u);
        memcpy(to->ip, ip, 4u);
        to->heardMs = nowMs ? nowMs : 1u;
    }
    // A frame for us alone, from somebody in the list?
    void known(const uint8_t *f, uint32_t len, uint64_t nowMs) {
        for (Neighbour &w : who) {
            if (w.heardMs == 0u || memcmp(w.mac, f + 6u, 6u) != 0) continue;
            w.heardMs = nowMs ? nowMs : 1u;
            if (len < 34u || be16(f + 12u) != 0x0800u || memcmp(f + 26u, w.ip, 4u) == 0) continue;
            for (Neighbour &o : who) if (o.rank == kRouter) o.rank = kAnswered;   // only one at a time
            w.rank = kRouter;
        }
    }
};

inline const char *stepName(uint8_t s) {
    static const char *const kNames[kSteps] = { "nothing", "ask", "wake up", "new block-ack sessions", "join again", "back to normal" };
    return s < kSteps ? kNames[s] : "?";
}

}  // namespace opd2515_watch
