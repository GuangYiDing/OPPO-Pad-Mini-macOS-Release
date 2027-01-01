// SPDX-License-Identifier: BSD-2-Clause-Patent
// The watch over the connection (Opd2515WifiWatch.h), with a small model of macOS, the access point and its network.
// Expected bytes: RFC 826 (ARP), IEEE 802.11-2020 9.6.4.4 (DELBA), read back with the driver's own parser as well.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "Opd2515WifiWatch.h"
#include "Opd2515Wpa2.h"

using namespace opd2515_watch;
using Bytes = std::vector<uint8_t>;

static const uint8_t kSta[6] = {0x02,0x25,0x15,0x77,0x50,0x01}, kAp[6] = {0x06,0xbb,0xcc,0xdd,0xee,0xff}, kPc[6] = {0x06,1,2,3,4,5};
static const uint8_t kAll[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
static const uint8_t kStaIp[4] = {192,0,2,20}, kApIp[4] = {192,0,2,1}, kPcIp[4] = {192,0,2,30};

static Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes b;
    for (const Bytes &p : parts) b.insert(b.end(), p.begin(), p.end());
    return b;
}
static Bytes six(const uint8_t *m) { return Bytes(m, m + 6); }
static Bytes four(const uint8_t *m) { return Bytes(m, m + 4); }

static Bytes arp(const uint8_t *to, const uint8_t *from, uint8_t op, const uint8_t *fromIp, const uint8_t *askMac, const uint8_t *askIp) {
    return cat({ six(to), six(from), { 8, 6, 0, 1, 8, 0, 6, 4, 0, op }, six(from), four(fromIp), six(askMac), four(askIp) });
}
static Bytes ip4(const uint8_t *to, const uint8_t *from, uint8_t proto, const uint8_t *fromIp, const uint8_t *toIp, const Bytes &body) {
    const uint32_t n = uint32_t(20 + body.size());
    return cat({ six(to), six(from), { 8, 0, 0x45, 0, uint8_t(n >> 8), uint8_t(n), 0, 0, 0x40, 0, 64, proto, 0, 0 }, four(fromIp), four(toIp), body });
}
static Bytes tcp(uint8_t flags, uint32_t data) {
    Bytes b(20 + data, 0);
    b[12] = 0x50; b[13] = flags;
    return b;
}
static const uint8_t kFar[4] = {198,51,100,7};
static Bytes request() { return ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x18, 100)); }
static Bytes answerFrame(const uint8_t *from = kAp) { return ip4(kSta, from, 6, kFar, kStaIp, tcp(0x18, 1000)); }

// ---- Frames ----
static void testFrames() {
    const auto asks = [](const Bytes &f) { return expectsAnswer(f.data(), uint32_t(f.size())); };
    assert(asks(arp(kAll, kSta, 1, kStaIp, (const uint8_t *)"\0\0\0\0\0", kApIp)));
    assert(!asks(arp(kAll, kSta, 1, kStaIp, (const uint8_t *)"\0\0\0\0\0", kStaIp)));   // an announcement
    assert(!asks(arp(kAp, kSta, 2, kStaIp, kAp, kApIp)));                               // an answer
    assert(asks(request()) && asks(ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x02, 0))));
    assert(!asks(ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x10, 0))));                       // only confirms
    assert(!asks(ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x14, 0))));                       // reset
    assert(!asks(ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x14, 20))) && !asks(ip4(kAp, kSta, 6, kStaIp, kFar, tcp(0x04, 20))));   // it may carry text (RFC 9293, 3.5.2)
    assert(asks(ip4(kAp, kSta, 17, kStaIp, kFar, { 0xc0, 0, 0, 53, 0, 8, 0, 0 })));     // DNS
    assert(!asks(ip4(kAp, kSta, 17, kStaIp, kFar, { 0xc0, 0, 0x13, 0x88, 0, 8, 0, 0 })));   // a stream may go one way
    assert(!asks(ip4(kAll, kSta, 17, kStaIp, kFar, { 0xc0, 0, 0, 53, 0, 8, 0, 0 })));
    assert(asks(ip4(kAp, kSta, 1, kStaIp, kFar, { 8, 0, 0, 0 })) && !asks(ip4(kAp, kSta, 1, kStaIp, kFar, { 0, 0, 0, 0 })));
    Bytes six6(14 + 40 + 24, 0);
    six6[12] = 0x86; six6[13] = 0xdd; six6[19] = 24; six6[20] = 58; six6[54] = 135;
    assert(asks(six6));
    six6[54] = 136;
    assert(!asks(six6));
    const Bytes r = request();
    for (uint32_t n = 0; n < 54; ++n) (void)expectsAnswer(r.data(), n);                 // nothing is read behind the end (address sanitizer)

    uint8_t a[42];
    buildArpRequest(a, kSta, kStaIp, kAp, kApIp);
    assert(Bytes(a, a + 42) == arp(kAp, kSta, 1, kStaIp, (const uint8_t *)"\0\0\0\0\0", kApIp));

    uint8_t d[64];
    assert(buildDelba(d, sizeof(d), kAp, kSta, 0x123, 5, false) == 30 && buildDelba(d, 29, kAp, kSta, 1, 5, false) == 0);
    assert(Bytes(d, d + 30) == cat({ { 0xd0, 0, 0, 0 }, six(kAp), six(kSta), six(kAp), { 0x30, 0x12, 3, 2, 0, 0x50, 39, 0 } }));
    assert(buildDelba(d, sizeof(d), kAp, kSta, 1, 3, true) == 46);
    const auto back = opd2515_wpa2::parseDelbaFrame(d, 46);
    assert(back.valid && !back.initiator && back.tid == 3 && back.reason == 39 && d[1] == 0x40);
}

// ---- The watch ----
// A tablet in a network: macOS on top, the watch, and what may be broken below
struct Net {
    Watch w;
    uint64_t t = 1000;
    bool keysLost = false;        // nobody understands anybody any more
    bool apThinksAsleep = false;  // frames for us wait in the access point
    bool holeInWindow = false;    // frames for us wait in the reorder queue
    bool routerDead = false, serverDead = false;
    bool pcHere = false;
    uint32_t arps = 0, joins = 0, psOff = 0, psOn = 0;
    bool joinHelps = true;

    explicit Net(Mode mode) {
        w.mode = mode;
        linkUp();
    }
    bool deaf() const { return keysLost || apThinksAsleep || holeInWindow; }
    void hears(const Bytes &f) { w.heard(f.data(), uint32_t(f.size()), t); }
    void linkUp() {
        w.linkUp();
        send(arp(kAll, kSta, 1, kStaIp, (const uint8_t *)"\0\0\0\0\0", kApIp));
    }
    void send(const Bytes &f) {   // from macOS
        w.sent(f.data(), uint32_t(f.size()), t);
        travels(f);
    }
    void travels(const Bytes &f) {
        w.ended(true);   // the access point acknowledges before it looks at the contents
        if (keysLost) return;
        const bool isArp = f[12] == 8 && f[13] == 6;
        const bool forPc = isArp ? !memcmp(&f[38], kPcIp, 4) : !memcmp(&f[0], kPc, 6);
        if (deaf()) return;
        if (forPc) { if (pcHere) hears(isArp ? arp(kSta, kPc, 2, kPcIp, kSta, kStaIp) : answerFrame(kPc)); return; }
        if (routerDead || (isArp && memcmp(&f[38], kApIp, 4) != 0)) return;   // nobody else speaks for a silent one
        if (isArp) hears(arp(kSta, kAp, 2, kApIp, kSta, kStaIp));
        else if (!serverDead) hears(answerFrame());
    }
    void step(bool away = false) {
        const Step s = w.tick(t, away);
        if (s == kWakeUp) { psOff++; apThinksAsleep = false; }
        if (s == kBlockAck) holeInWindow = false;
        if (s == kBackToNormal) psOn++;
        if (s == kAsk || s == kWakeUp || s == kBlockAck) {
            for (const Neighbour &n : w.who) {
                if (!n.heardMs) continue;
                uint8_t a[42];
                buildArpRequest(a, kSta, w.ownIp, n.mac, n.ip);
                arps++;
                travels(Bytes(a, a + 42));
            }
        }
        if (s == kJoinAgain) {
            joins++;
            if (joinHelps) keysLost = apThinksAsleep = holeInWindow = false;
            t += 4000;
            linkUp();
        }
    }
    // macOS asks something every `every` ms (0: it is idle)
    void run(uint32_t ms, uint32_t every) {
        for (uint32_t i = 0; i < ms; i += 100) {
            t += 100;
            if (every && i % every == 0) send(request());
            step();
        }
    }
    bool works() { const uint32_t before = w.askSeconds; send(request()); return !deaf() && w.askSeconds <= before; }
};

static constexpr Watch kDelivered = {};   // in the kernel nothing runs before main: it has to be ready as it lies in the file
static_assert(kDelivered.mode == kRepair && kDelivered.at == kNothing, "on as delivered");

static void testWatchCostsNothing() {
    Net n(kRepair);
    n.run(3600000, 700);                       // an hour of use
    n.run(8 * 3600000u, 0);                    // a night without
    assert(n.arps == 0 && n.w.n.suspicions == 0 && n.joins == 0);
    // Idle and dead: nobody asks, so nobody finds out, and nothing goes on the air
    n.keysLost = true;
    n.run(3600000, 0);
    assert(n.arps == 0 && n.joins == 0);
    Net off(kOff);
    off.keysLost = true;
    off.run(600000, 500);
    assert(off.arps == 0 && off.joins == 0 && off.w.n.suspicions == 0);
}

static void testNotOurFault() {
    Net n(kRepair);
    n.serverDead = true;                       // or no internet behind the router
    n.run(600000, 500);
    assert(n.w.n.suspicions > 0 && n.w.n.answered == n.w.n.suspicions && n.joins == 0 && n.psOff == 0);
    assert(n.arps <= 600000 / kAskMs);         // one question in eight seconds, and only while macOS asks in vain itself
    // The router is off, a computer in the same network answers: the radio is all right
    Net m(kRepair);
    m.pcHere = true;
    m.hears(arp(kAll, kPc, 1, kPcIp, (const uint8_t *)"\0\0\0\0\0", kStaIp));
    m.routerDead = true;
    m.run(600000, 500);
    assert(m.w.n.answered > 0 && m.joins == 0 && m.w.n.dead == 0);
    assert(m.psOn == 0);                       // power save was never touched, so it is not switched on either
    // Two questions without an answer, half a minute apart: too little to suspect anything
    Net f(kRepair);
    f.serverDead = true;
    for (int i = 0; i < 2; ++i) { f.send(request()); f.run(30000, 0); }
    assert(f.w.n.suspicions == 0 && f.arps == 0);
    // Nobody is known yet: nothing can be asked, nothing is done
    Net b(kRepair);
    b.w.linkUp();
    b.routerDead = true;
    b.run(100000, 500);
    assert(b.w.n.blind > 0 && b.arps == 0 && b.joins == 0);
}

static void testRepairs() {
    Net k(kRepair);
    k.run(60000, 500);
    k.keysLost = true;
    const uint64_t since = k.t;
    while (k.joins == 0 && k.t < since + 60000) k.run(100, 100);
    assert(k.joins == 1 && k.t - since <= kAskMs + kProbeMs + 2 * kRepairMs + 1000 + 4000);
    assert(k.works() && k.w.n.helped[kJoinAgain] == 1 && k.w.n.steps[kWakeUp] == 1 && k.w.n.steps[kBlockAck] == 1);
    k.run(600000, 500);
    assert(k.joins == 1 && k.w.n.suspicions == 1);

    Net p(kRepair);
    p.apThinksAsleep = true;
    p.run(30000, 500);
    assert(p.works() && p.joins == 0 && p.w.n.helped[kWakeUp] == 1 && p.psOff == 1 && p.psOn == 1 && p.w.n.steps[kBlockAck] == 0);

    Net h(kRepair);
    h.holeInWindow = true;
    h.run(30000, 500);
    assert(h.works() && h.joins == 0 && h.w.n.helped[kBlockAck] == 1 && h.psOn == 1);

    // Only looks: tells it, repairs nothing
    Net l(kLook);
    l.keysLost = true;
    l.run(300000, 500);
    assert(l.w.n.dead >= 3 && l.w.n.dead <= 6 && l.joins == 0 && l.psOff == 0 && l.arps == l.w.n.suspicions);
    l.keysLost = false;
    assert(l.works());
}

// The access point is there and the router behind it is gone: joining again does not help, so it must become rare
static void testNoEndlessJoins() {
    Net n(kRepair);
    n.routerDead = true;
    n.joinHelps = false;
    uint32_t inFirstHour = 0;
    for (int i = 0; i < 360; ++i) {
        n.w.who[0].heardMs = 1;                // it still knows the router from before
        memcpy(n.w.who[0].mac, kAp, 6);
        memcpy(n.w.who[0].ip, kApIp, 4);
        n.run(60000, 500);
        if (i == 59) inFirstHour = n.joins;
    }
    assert(inFirstHour >= 1 && inFirstHour <= 4 && n.joins <= 10 && n.w.n.held > 0);
    n.routerDead = false;
    n.run(120000, 500);
    assert(n.works());
    n.run(3 * 3600000u, 700);                  // good for long: the next time it need not wait, and the hold time begins anew with five minutes
    const uint32_t before = n.joins;
    n.keysLost = n.joinHelps = true;
    n.run(60000, 500);
    assert(n.joins == before + 1 && n.works());
    n.run(kHoldFirstMs, 700);
    n.keysLost = true;
    n.run(60000, 500);
    assert(n.joins == before + 2 && n.works());
}

// No internet, the router is alive, and four others are in the network who say something to everybody and never answer: nothing is wrong with the
// connection, so it stays. They must not take the router's place.
static void testSilentNeighbours() {
    Net n(kRepair);
    n.run(10000, 500);
    n.serverDead = true;
    for (int i = 0; i < 3600; ++i) {
        const uint8_t mac[6] = { 0x02, 7, 7, 7, 7, static_cast<uint8_t>(i % 4) }, ip[4] = { 192, 0, 2, static_cast<uint8_t>(100 + i % 4) };
        n.hears(arp(kAll, mac, 1, ip, (const uint8_t *)"\0\0\0\0\0", kApIp));
        n.run(1000, 500);
    }
    assert(n.joins == 0 && n.w.n.answered > 0 && n.w.n.dead == 0);
}

// Devices that ask for our address, by a frame for all or for us alone, and are gone later. The router answers ARP all the time and only the
// internet fails: it must still be in the list, or a good connection is cut.
static void testAskersDoNotPushOutTheRouter() {
    const auto ask = [](Net &n, int i, bool all) {
        const uint8_t mac[6] = { 0x02, 7, 7, 7, 7, static_cast<uint8_t>(i) }, ip[4] = { 192, 0, 2, static_cast<uint8_t>(100 + i) };
        n.hears(arp(all ? kAll : kSta, mac, 1, ip, (const uint8_t *)"\0\0\0\0\0", kStaIp));
    };
    const auto hasRouter = [](const Net &n) {
        for (const Neighbour &w : n.w.who) if (w.heardMs && !memcmp(w.mac, kAp, 6) && !memcmp(w.ip, kApIp, 4)) return true;
        return false;
    };
    for (const bool all : { true, false }) {
        for (const uint32_t used : { 0u, 60000u }) {     // right after the connection came up, and after a minute of use
            Net n(kRepair);
            n.run(used, 500);
            for (int i = 0; i < 200; ++i) { n.t += 60000; ask(n, i % 9, all); }   // the tablet itself is idle meanwhile
            assert(hasRouter(n));
            n.serverDead = true;
            n.run(600000, 500);
            assert(n.w.n.suspicions > 0 && n.w.n.answered == n.w.n.suspicions && n.joins == 0);
        }
    }
    // The same with devices that have answered us: the router has brought frames of others, or it answered later
    Net n(kRepair);
    n.run(60000, 500);
    for (int i = 0; i < 200; ++i) {
        const uint8_t mac[6] = { 0x02, 7, 7, 7, 7, static_cast<uint8_t>(i % 9) }, ip[4] = { 192, 0, 2, static_cast<uint8_t>(100 + i % 9) };
        n.t += 60000;
        n.hears(arp(kSta, mac, 2, ip, kSta, kStaIp));
    }
    assert(hasRouter(n));
    // The router spoke first itself (it asks whether our address is free) and has only answered since, three others have answered later, and then
    // somebody asks who has not been seen before
    Net f(kRepair);
    f.w.linkUp();
    f.w.sent(arp(kAll, kSta, 1, kStaIp, (const uint8_t *)"\0\0\0\0\0", kApIp).data(), 42, f.t);
    f.hears(arp(kSta, kAp, 1, kApIp, (const uint8_t *)"\0\0\0\0\0", kStaIp));
    f.hears(arp(kSta, kAp, 2, kApIp, kSta, kStaIp));
    for (int i = 0; i < 12; ++i) {
        const uint8_t mac[6] = { 0x02, 7, 7, 7, 7, static_cast<uint8_t>(i) }, ip[4] = { 192, 0, 2, static_cast<uint8_t>(100 + i) };
        f.t += 60000;
        f.hears(arp(kSta, mac, i >= 6 && i < 9 ? 2 : 1, ip, kSta, kStaIp));
        assert(hasRouter(f));
    }
    // Another router takes over with an address of its own: it gets a place, and the mark with its first frame from outside
    const uint8_t mac[6] = { 0x02, 8, 8, 8, 8, 8 }, ip[4] = { 192, 0, 2, 200 };
    n.hears(arp(kSta, mac, 2, ip, kSta, kStaIp));
    n.hears(answerFrame(mac));
    unsigned routers = 0;
    for (const Neighbour &w : n.w.who) if (w.rank == kRouter) { ++routers; assert(!memcmp(w.mac, mac, 6)); }
    assert(routers == 1);
}

// Even when every new connection hears somebody at first: not more often than the hold time allows
static void testJoinsStayRare() {
    Net n(kRepair);
    for (int i = 0; i < 3600; ++i) {
        n.keysLost = true;
        n.run(1000, 500);
    }
    assert(n.joins >= 1 && n.joins <= 4);
}

// Switched off in the middle of a suspicion: nothing stays behind
static void testStopInBetween() {
    for (const uint8_t at : { kNothing, kAsk, kWakeUp, kBlockAck }) {
        Net n(kRepair);
        n.run(5000, 500);
        n.keysLost = true;
        n.joinHelps = false;
        for (int i = 0; i < 4000 && n.w.at != at; ++i) n.run(10, 500);
        assert(n.w.at == at);
        assert(n.w.stop() == (at == kWakeUp || at == kBlockAck) && !n.w.busy());
    }
}

static void testScanInBetween() {
    Net n(kRepair);
    n.keysLost = true;
    n.run(9000, 500);
    assert(n.w.busy() || n.w.n.suspicions == 1);
    const uint32_t steps = n.w.n.steps[kWakeUp] + n.w.n.steps[kBlockAck];
    for (int i = 0; i < 100; ++i) { n.t += 100; n.step(true); }   // ten seconds on other channels
    assert(n.w.n.steps[kWakeUp] + n.w.n.steps[kBlockAck] == steps && n.joins == 0);
    n.run(20000, 500);
    assert(n.joins == 1);
}

int main() {
    testFrames();
    testWatchCostsNothing();
    testNotOurFault();
    testRepairs();
    testNoEndlessJoins();
    testScanInBetween();
    testSilentNeighbours();
    testAskersDoNotPushOutTheRouter();
    testJoinsStayRare();
    testStopInBetween();
    puts("PASS: wifi_watch_host_test (what expects an answer, ARP and DELBA bytes, the watch with a model of the network)");
    return 0;
}
