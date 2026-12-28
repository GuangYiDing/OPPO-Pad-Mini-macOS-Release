// SPDX-License-Identifier: BSD-2-Clause-Patent
// The private Wi-Fi address, with a small model of the firmware and of the network stack: when the station gets another address, and that
// everybody has the same one afterwards, whatever goes wrong (Opd2515WifiAddress.h).
// Expected values: the bytes of the command, its answer and the service number were printed by a program built from OPPO's public driver
// (fw-api/fw/wmi_unified.h, wmi_tlv_defs.h, wmi_services.h); the record of the join is the one of macOS 26C5035r; the service words are those that
// this tablet's firmware sent.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "Opd2515WifiAddress.h"
#include "Opd2515WifiScan.h"

using namespace opd2515_address;
using Bytes = std::vector<uint8_t>;

static const Bytes kOwn = {0x02,0x25,0x15,0x77,0x50,0x01}, kHome = {0x3e,0x11,0x22,0x33,0x44,0x55}, kCafe = {0xf2,0x66,0x77,0x88,0x99,0xaa};
static const Bytes kAirDrop = {0x06,0x25,0x15,0x77,0x50,0x01};

static Bytes record(const Bytes &mac, uint8_t flags = 0x08) {
    Bytes r(656, 0);
    r[0] = 1;
    r[0x1d4] = flags;
    memcpy(&r[0x1fc], mac.data(), 6);
    return r;
}
static const Bytes kNone;   // macOS wants the card's own address

static bool wants(const Bytes &r, const Bytes &mac, uint32_t len = 656) {
    const uint8_t *w = readWish(r.data(), len);
    return w && memcmp(w, mac.data(), 6) == 0;
}

static void testRecord() {
    static_assert(sizeof(opd2515_a80211::AssocReq27) == 656, "the record that the driver takes");
    assert(wants(record(kHome), kHome) && wants(record(kHome, 0xff), kHome));
    for (uint32_t bit = 0; bit < 8; ++bit) assert((readWish(record(kHome, uint8_t(1u << bit)).data(), 656) != nullptr) == (bit == 3));
    Bytes r = record(kHome);
    r[0x1d4] = 0; r[0x1d5] = 0x48;             // the neighbour's bits do not count
    assert(!readWish(r.data(), 656));
    r = record(kHome);
    assert(!readWish(r.data(), 592));          // the older record ends elsewhere
    assert(!readWish(nullptr, 656));
    for (const Bytes &bad : { Bytes{0,0,0,0,0,0}, Bytes{0x3f,1,2,3,4,5}, Bytes{0xff,0xff,0xff,0xff,0xff,0xff}, Bytes{0x3c,1,2,3,4,5} }) {
        r = record(bad);
        assert(!readWish(r.data(), 656));
    }
}

static void testBytes() {
    assert(kWmiCmdUpdateMac == 0x5030 && kWmiEvtUpdateMacConf == 0x501a);
    uint8_t out[kUpdateMacBytes];
    memset(out, 0xee, sizeof(out));
    buildUpdateMac(out, 0, kHome.data());
    const Bytes want = { 0x14,0x00,0x07,0x04, 0,0,0,0, 0x3e,0x11,0x22,0x33,0x44,0x55,0,0, 0,0,0,0,0,0,0,0 };
    assert(sizeof(out) == want.size() && memcmp(out, want.data(), want.size()) == 0);
    buildUpdateMac(out, 2, kHome.data());
    assert(out[4] == 2 && out[5] == 0);

    const uint32_t tablet[8] = { 0xe3fcfe2e, 0xcf570003, 0x52cee756, 0x3cc8fc2e };
    assert(firmwareCan(tablet, 8) && firmwareCan(tablet, 2));
    assert(!firmwareCan(tablet, 1) && !firmwareCan(tablet, 0));
    uint32_t without[8];
    memset(without, 0xff, sizeof(without));
    without[1] &= ~(1u << (310 - 256 - 32));
    assert(!firmwareCan(without, 8));
}

// ---- The tablet: the firmware takes its commands in order; it may be slow, silent, or say no ----
struct Tablet {
    State    s = {};
    Bytes    firmware = kOwn, stack = kOwn;
    uint8_t  now[6];
    bool     busyNow = false, sendFails = false, stackFails = false;
    uint32_t refuse = 0;           // the status it answers with
    bool     silent = false;       // answers later, see wakeUp()
    std::deque<Bytes> queue;
    std::vector<std::string> log;

    Tablet() { memcpy(now, kOwn.data(), 6); s.supported = true; }

    void take(const Bytes &cmd) {
        const Bytes answer = { 0x08,0,0x08,0x04, 0,0,0,0, uint8_t(refuse),0,0,0 };
        if (!refuse) firmware.assign(cmd.begin() + 8, cmd.begin() + 14);
        s.answer(answer.data(), uint32_t(answer.size()));
    }
    void work() { while (!queue.empty()) { take(queue.front()); queue.pop_front(); } }

    bool busy() { return busyNow; }
    bool taken(const uint8_t *mac) { return memcmp(mac, kAirDrop.data(), 6) == 0; }
    bool send(const uint8_t *mac) {
        log.push_back("send");
        if (sendFails) return false;
        uint8_t cmd[kUpdateMacBytes];
        buildUpdateMac(cmd, 0, mac);
        queue.push_back(Bytes(cmd, cmd + sizeof(cmd)));
        return true;
    }
    bool wait() {
        log.push_back("wait");
        if (!silent) work();
        return !s.owes();
    }
    bool stack_(const uint8_t *mac) {
        log.push_back("stack");
        if (stackFails) return false;
        stack.assign(mac, mac + 6);
        return true;
    }
    Result join(bool on, const Bytes &wish);
    bool allHave(const Bytes &mac) const { return firmware == mac && stack == mac && memcmp(now, mac.data(), 6) == 0; }
};
struct Io {   // change() calls stack(), which is a field up there
    Tablet &t;
    bool busy() { return t.busyNow; }
    bool taken(const uint8_t *m) { return t.taken(m); }
    bool send(const uint8_t *m) { return t.send(m); }
    bool wait() { return t.wait(); }
    bool stack(const uint8_t *m) { return t.stack_(m); }
};
Result Tablet::join(bool on, const Bytes &wish) {
    Io io{*this};
    s.on = on ? 1u : 0u;
    return change(s, wish.empty() ? nullptr : wish.data(), now, io);
}

static void testSwitchedOff() {
    Tablet t;
    for (int i = 0; i < 3; ++i) assert(t.join(false, kHome) == kSame);
    assert(t.log.empty() && t.allHave(kOwn) && !t.s.knowsOwn && t.s.joinsWith == 3);
    State fresh = {};
    assert(fresh.on == 1);                                                  // on by default
}

static void testNetworks() {
    Tablet t;
    assert(t.join(true, kNone) == kSame && t.log.empty());
    assert(t.join(true, kHome) == kChanged && t.allHave(kHome));
    assert((t.log == std::vector<std::string>{"send", "wait", "stack"}));   // first the firmware, then the stack
    t.log.clear();
    assert(t.join(true, kHome) == kSame && t.log.empty());         // the same network again
    assert(t.join(true, kCafe) == kChanged && t.allHave(kCafe));
    assert(memcmp(t.s.own, kOwn.data(), 6) == 0);                           // still the first one
    assert(t.join(true, kNone) == kChanged && t.allHave(kOwn));             // "off" for this network
    assert(t.join(true, kHome) == kChanged);
    assert(t.join(false, kHome) == kChanged && t.allHave(kOwn));   // the switch was turned off
    assert(t.s.results[kChanged] == 5 && t.s.results[kSame] == 2);
}

static void testNotNow() {
    Tablet t;
    t.busyNow = true;
    assert(t.join(true, kHome) == kBusy);
    t.busyNow = false;
    t.s.supported = false;
    assert(t.join(true, kHome) == kNoSupport);
    t.s.supported = true;
    assert(t.join(true, kAirDrop) == kBadAddress);
    assert(t.join(true, {0,0,0,0,0,0}) == kBadAddress);
    assert(t.log.empty() && t.allHave(kOwn) && !t.s.knowsOwn);
    t.sendFails = true;
    assert(t.join(true, kHome) == kNotSent && t.allHave(kOwn) && !t.s.owes());
    t.sendFails = false;
    assert(t.join(true, kHome) == kChanged && t.allHave(kHome));
}

static void testRefused() {
    for (uint32_t status : { 1u, 2u, 3u }) {
        for (const Bytes &from : { kOwn, kCafe }) {
            Tablet t;
            if (from != kOwn) assert(t.join(true, from) == kChanged);
            t.refuse = status;
            assert(t.join(true, kHome) == kRefused && t.s.status == status && t.allHave(from));
            t.refuse = 0;
            assert(t.join(true, kHome) == kChanged && t.allHave(kHome));
            assert(memcmp(t.s.own, kOwn.data(), 6) == 0);
        }
    }
    Tablet t;
    t.stackFails = true;
    assert(t.join(true, kHome) == kNoInterface && t.allHave(kOwn) && !t.s.knowsOwn && !t.s.owes());
}

static void testSilent() {
    Tablet t;
    t.silent = true;
    assert(t.join(true, kHome) == kNoAnswer && t.stack == kOwn && memcmp(t.now, kOwn.data(), 6) == 0);
    assert(t.queue.size() == 2);                      // the change, and back again
    const size_t said = t.queue.size();
    assert(t.join(true, kHome) == kStillWaiting && t.queue.size() == said);   // does not pile up
    t.work();                                         // now it does both
    assert(t.allHave(kOwn) && !t.s.owes());
    t.silent = false;
    assert(t.join(true, kHome) == kChanged && t.allHave(kHome));

    // late, but before the next join asks: the answers of last time do not count for this one
    Tablet u;
    u.silent = true;
    assert(u.join(true, kHome) == kNoAnswer);
    u.silent = false;
    u.log.clear();
    assert(u.join(true, kCafe) == kChanged && u.allHave(kCafe));
    assert((u.log == std::vector<std::string>{"wait", "send", "wait", "stack"}));

    // it never answers: a new start of the firmware begins with the address that the driver has
    Tablet v;
    v.silent = true;
    assert(v.join(true, kHome) == kNoAnswer);
    v.queue.clear();
    v.s.firmwareStarts();
    assert(!v.s.owes() && !v.s.supported);
    v.s.supported = true;
    v.silent = false;
    assert(v.join(true, kHome) == kChanged && v.allHave(kHome));
    v.s.firmwareStarts();
    assert(v.s.knowsOwn && memcmp(v.s.own, kOwn.data(), 6) == 0);   // that one stays known
}

// The driver does not know which address the firmware has: it says it again before the next join, also when nothing is to change.
static void testUnsure() {
    Tablet t;
    t.silent = true;
    assert(t.join(true, kHome) == kNoAnswer && t.s.unsure);
    assert(t.queue.size() == 2);
    t.take(t.queue.front());                          // it did the change, and the way back got lost
    t.queue.clear();
    assert(t.firmware == kHome && t.stack == kOwn);
    t.silent = false;
    t.log.clear();
    assert(t.join(true, kNone) == kStillWaiting && t.join(true, kNone) == kStillWaiting && t.log.size() == 2);
    assert(t.join(true, kNone) == kSame);             // the third time the lost answer is given up
    assert(t.allHave(kOwn) && !t.s.unsure && !t.s.owes());
    t.log.clear();
    assert(t.join(true, kNone) == kSame && t.log.empty());

    // Each lost answer is waited for from the start: joins that waited for an earlier one do not count.
    Tablet w;
    w.silent = true;
    assert(w.join(true, kHome) == kNoAnswer && w.join(true, kHome) == kStillWaiting && w.join(true, kHome) == kStillWaiting && w.s.waited == 2);
    w.work();
    w.silent = false;
    assert(w.join(true, kHome) == kChanged && w.allHave(kHome));
    w.silent = true;
    assert(w.join(true, kCafe) == kNoAnswer && w.join(true, kCafe) == kStillWaiting && w.join(true, kCafe) == kStillWaiting);
    w.queue.clear();
    w.s.firmwareStarts();                             // the same after a new start of the firmware
    w.s.supported = true;
    assert(w.join(true, kCafe) == kNoAnswer && w.join(true, kCafe) == kStillWaiting && w.join(true, kCafe) == kStillWaiting);

    // The network stack refuses, and the firmware does not answer on the way back.
    Tablet u;
    u.stackFails = true;
    struct Half {
        Tablet &t;
        int waits = 0;
        bool busy() { return false; }
        bool taken(const uint8_t *) { return false; }
        bool send(const uint8_t *m) { return t.send(m); }
        bool wait() { if (++waits == 2) return false; return t.wait(); }
        bool stack(const uint8_t *m) { return t.stack_(m); }
    } half{u};
    assert(change(u.s, kHome.data(), u.now, half) == kNoInterface && u.s.unsure && u.firmware == kHome);
    u.stackFails = false;
    assert(u.join(false, kNone) == kSame && u.allHave(kOwn) && !u.s.unsure);

    // A new start of the firmware ends it: it gets the address in use anyway.
    Tablet v;
    v.silent = true;
    assert(v.join(true, kHome) == kNoAnswer && v.s.unsure);
    v.s.firmwareStarts();
    assert(!v.s.unsure);
}

static void testAnswers() {
    State s = {};
    const Bytes ok = { 0x08,0,0x08,0x04, 0,0,0,0, 0,0,0,0 };
    s.answer(ok.data(), 12);
    assert(s.answered == 0 && s.strays == 1 && !s.owes());
    s.sent = 1;
    s.status = 7;
    s.answer(ok.data(), 11);                          // cut off
    s.answer(nullptr, 12);
    const Bytes other = { 0x08,0,0x07,0x04, 0,0,0,0, 0,0,0,0 };
    s.answer(other.data(), 12);
    assert(s.owes() && s.status == 7 && s.strays == 1);
    s.answer(ok.data(), 12);
    assert(!s.owes() && s.status == 0);
}

int main() {
    testRecord();
    testBytes();
    testSwitchedOff();
    testNetworks();
    testNotNow();
    testRefused();
    testSilent();
    testUnsure();
    testAnswers();
    puts("PASS: wifi_address_host_test (the record of the join, the command, changes of address with a model of firmware and network stack)");
    return 0;
}
