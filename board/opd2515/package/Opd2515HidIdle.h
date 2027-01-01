// SPDX-License-Identifier: BSD-2-Clause-Patent
// How long ago macOS was last told that somebody uses an input device, a Bluetooth or USB one as well: IOHIDSystem's property
// "HIDIdleTime", nanoseconds.
// The property is not an OSNumber. It is an OSSerializer, a function that writes the number at the moment somebody reads it
// (apple-oss-distributions/IOHIDFamily, IOHIDSystem.cpp, _idleTimeSerializerCallback), so OSDynamicCast(OSNumber, ...) gives nullptr.
#ifndef OPD2515_HID_IDLE_H
#define OPD2515_HID_IDLE_H

#include <stdint.h>

namespace opd2515_hid_idle {

// The number in what such a property writes: <integer size="64" ID="0">0x2540be400</integer>. 0 = there is none.
inline uint64_t numberIn(const char *xml) {
    while (xml && *xml != '\0' && *xml != '>') ++xml;
    if (!xml || xml[0] != '>' || xml[1] != '0' || xml[2] != 'x') return 0u;
    uint64_t v = 0u;
    for (xml += 3; *xml != '<'; ++xml) {
        const char c = *xml;
        const uint32_t d = c >= '0' && c <= '9' ? static_cast<uint32_t>(c - '0') : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a') + 10u : 16u;
        if (d > 15u || (v >> 60) != 0u) return 0u;
        v = v << 4 | d;
    }
    return v;
}

// Property: OSObject. Text: OSSerialize, used again for each reading. 0 = not known: nobody listens to events yet (the function
// writes 0 then), no property, or something else in it.
template <class Property, class Text>
inline uint64_t idleNs(Property *idle, Text *text) {
    if (!idle || !text) return 0u;
    text->clearText();
    return idle->serialize(text) ? numberIn(text->text()) : 0u;
}

// While a pointer moves, macOS is told of it only every 250 ms (kIOHIDDeclareActivityThresholdMS, IOHIDNXEventTranslatorSessionFilter.mm), and
// the policy asks about every 50 ms. So a report this young means that the device may still be in use now.
constexpr uint64_t kStillUsedNs = 300000000ULL;
constexpr uint64_t kOldNs = 1000000000ULL;   // older ones are known already

// macOS also reports the driver's own touch screen and keys. Those have an exact time stamp already, set just before the report, and
// the rule above would only make each tap hold the GPU longer.
constexpr uint64_t kSameUseNs = 50000000ULL;

// How long before the reading an input device was last used that the driver does not know of. ownAgoNs: how long ago one of its own was,
// ~0 = never. false = nothing new.
inline bool lastUse(uint64_t idleNs, uint64_t ownAgoNs, uint64_t &agoNs) {
    if (idleNs == 0u || idleNs >= kOldNs || ownAgoNs <= idleNs + kSameUseNs) return false;
    agoNs = idleNs < kStillUsedNs ? 0u : idleNs;
    return true;
}

inline uint64_t later(uint64_t a, uint64_t b) { return a > b ? a : b; }

} // namespace opd2515_hid_idle
#endif
