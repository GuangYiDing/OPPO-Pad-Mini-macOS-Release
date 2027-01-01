// SPDX-License-Identifier: BSD-2-Clause-Patent
// A Bluetooth touchpad, mouse or keyboard counts as use of the tablet. Objects and text are written after Apple's published sources: XNU's
// OSNumber::serialize, OSSerialize and OSSerializer, IOHIDFamily's IOHIDSystem::_idleTimeSerializerCallback.
#include <cassert>
#include <cstdio>
#include <string>
#include "../board/opd2515/package/Opd2515DispIdle.h"
#include "../board/opd2515/package/Opd2515HidIdle.h"
using namespace opd2515_hid_idle;

constexpr uint64_t kMs = 1000000ULL;

struct Text {   // OSSerialize
    std::string data;
    unsigned cleared = 0;
    void clearText() { data.clear(); ++cleared; }
    const char *text() const { return data.c_str(); }
};
struct Object {   // OSObject
    virtual ~Object() = default;
    virtual bool serialize(Text *s) const = 0;
};
struct Number : Object {   // OSNumber
    uint64_t value;
    explicit Number(uint64_t v) : value(v) {}
    bool serialize(Text *s) const override {
        char b[80];
        std::snprintf(b, sizeof b, "<integer size=\"64\" ID=\"0\">0x%llx</integer>", static_cast<unsigned long long>(value));
        s->data += b;
        return true;
    }
};
struct Serializer : Object {   // OSSerializer with the idle time of IOHIDSystem
    bool listens = true, fails = false;
    uint64_t nowNs = 0, lastEventNs = 0;
    bool serialize(Text *s) const override { return !fails && Number(listens ? nowNs - lastEventNs : 0u).serialize(s); }
};

int main() {
    Text text;
    Serializer hid;
    hid.nowNs = 100000u * kMs;

    // What the driver did before: as a number the property is nothing, however fresh the input is.
    hid.lastEventNs = hid.nowNs - 10u * kMs;
    const Object *property = &hid;
    assert(dynamic_cast<const Number *>(property) == nullptr);

    // Read as what it is, it gives the time of the last input, each time anew and with nothing left of the reading before.
    assert(idleNs(property, &text) == 10u * kMs && text.cleared == 1u);
    hid.lastEventNs = hid.nowNs - 123456789u;
    assert(idleNs(property, &text) == 123456789u && text.cleared == 2u);
    const Number plain(7u * kMs);   // should it ever become a number
    assert(idleNs(static_cast<const Object *>(&plain), &text) == 7u * kMs);

    // Nobody listens yet, the function fails, no property, no memory for the text: not known, and no input.
    hid.listens = false;
    assert(idleNs(property, &text) == 0u);
    hid.listens = true;
    hid.fails = true;
    assert(idleNs(property, &text) == 0u);
    hid.fails = false;
    assert(idleNs(static_cast<const Object *>(nullptr), &text) == 0u && idleNs(property, static_cast<Text *>(nullptr)) == 0u);
    // A young report: in use now. An older one: used then. Not known, or long known: nothing new.
    uint64_t ago = 77u;
    const uint64_t never = ~0ULL;   // the driver's own devices
    assert(!lastUse(0u, never, ago) && !lastUse(1000u * kMs, never, ago) && ago == 77u);
    assert(lastUse(1u, never, ago) && ago == 0u && lastUse(300u * kMs - 1u, never, ago) && ago == 0u);
    assert(lastUse(300u * kMs, never, ago) && ago == 300u * kMs && lastUse(999u * kMs, never, ago) && ago == 999u * kMs);
    assert(later(1u, 2u) == 2u && later(2u, 1u) == 2u && later(3u, 3u) == 3u);

    // Other texts.
    assert(numberIn(nullptr) == 0u && numberIn("") == 0u && numberIn("<true/>") == 0u && numberIn("<string>0x12</string>") == 0x12u);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x2540be400</integer>") == 10000000000ULL);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0xffffffffffffffff</integer>") == ~0ULL);
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x1ffffffffffffffff</integer>") == 0u);   // more than 64 bits
    assert(numberIn("<integer size=\"64\" ID=\"0\">0x12") == 0u);                            // cut off
    assert(numberIn("<integer>12</integer>") == 0u && numberIn("<integer>0x1g</integer>") == 0u);

    // A finger moves on a Bluetooth touchpad for ten seconds and nobody touches the screen. macOS is told every 250 ms, the policy asks every 50 ms.
    // It has to look like use without a gap to everybody who asks: the GPU looks 200 ms back, the CPU 400 ms, the picture (rule "Balanced": 30 a
    // second) 3 s. `report` is the time of the report itself: for the GPU that has gaps.
    uint64_t used = 0u, report = 0u;
    unsigned reportGaps = 0u;
    const auto pace = [](uint64_t now, uint64_t last) { return opd2515_dispidle::computeIdlePaceNs(30u, 3000u, 120u, 120u, now, 0u, last, false, false); };
    for (uint64_t now = 10000u * kMs; now < 20000u * kMs; now += kMs) {
        if (now % (50u * kMs) == 7u * kMs) {
            hid.nowNs = now;
            hid.lastEventNs = now - now % (250u * kMs);
            const uint64_t ns = idleNs(property, &text);
            assert(lastUse(ns, now - 9000u * kMs, ago));   // the screen was touched one second before
            used = later(used, now - ago);
            report = now - ns;
        }
        if (now < 10010u * kMs) continue;
        assert(now - used < 200u * kMs && pace(now, used) == 0u);
        assert(pace(now, 0u) != 0u);   // before: never heard of it
        if (now - report >= 200u * kMs) ++reportGaps;
    }
    assert(reportGaps > 1000u);
    // The finger is gone: the last report was at 19750 ms. At most 300 ms longer than without the rule above, then everything rests again.
    for (uint64_t now = 20007u * kMs; now < 21000u * kMs; now += 50u * kMs) {
        hid.nowNs = now;
        if (lastUse(idleNs(property, &text), now - 9000u * kMs, ago)) used = later(used, now - ago);
    }
    assert(used >= 19750u * kMs && used < 19750u * kMs + kStillUsedNs);
    assert(pace(used + 2999u * kMs, used) == 0u && pace(used + 3000u * kMs, used) != 0u);

    // A tap on the screen: the driver stamps it from 30000 to 30060 ms, macOS reports it 5 ms after the first contact. Not one reading of it
    // is somebody else's input, so the tap holds nothing longer than before. A touchpad used after that counts again.
    for (uint64_t now = 30007u * kMs; now < 31500u * kMs; now += 50u * kMs) {
        hid.nowNs = now;
        hid.lastEventNs = now < 30500u * kMs ? 30005u * kMs : 30500u * kMs + (now - 30500u * kMs) / (250u * kMs) * (250u * kMs);
        const uint64_t own = now < 30060u * kMs ? now : 30060u * kMs;
        const bool other = lastUse(idleNs(property, &text), now - own, ago);
        assert(other == (now >= 30500u * kMs));
    }

    // One key press of the driver's own: stamped once, and reported 5 ms later.
    for (uint64_t late = 1u; late < 1000u; late += 50u) assert(!lastUse(late * kMs, (late + 5u) * kMs, ago));

    std::puts("hid_idle_host_test: OK");
    return 0;
}
