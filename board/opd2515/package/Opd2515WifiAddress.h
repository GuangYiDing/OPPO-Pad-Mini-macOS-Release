// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opd2515WifiAddress.h: the private Wi-Fi address of macOS. macOS chooses one per network and puts it into the record of the join; the firmware
// can give a disconnected interface another address without taking the interface apart. No kernel, no radio in here; also built by
// tests/wifi_address_host_test.cpp.
#pragma once
#include <stdint.h>
#include <string.h>

#include "Opd2515WifiProto.h"

namespace opd2515_address {

// ---- What macOS asks for ----
// APPLE80211_IOC_ASSOCIATE, version 1, 656 bytes: bit 3 of the byte at +0x1d4 says that an address follows at +0x1fc. Read from both sides in
// macOS 26C5035r: _Apple80211Associate2 (IO80211.framework) writes it, WCLJoinRequest::getPrivateMacAddr (IO80211Family) reads it. Without the
// bit macOS expects the card's own address.
constexpr uint32_t kRecordBytes = 656u, kRecordFlags = 0x1d4u, kRecordAddress = 0x1fcu;
constexpr uint8_t  kRecordHasAddress = 0x08u;

inline bool usable(const uint8_t a[6]) {   // the address of one device
    return (a[0] & 1u) == 0u && (a[0] | a[1] | a[2] | a[3] | a[4] | a[5]) != 0u;
}

// The address in the record, nullptr = none. Only a private one, i.e. one that no manufacturer has given out (IEEE 802-2014 8.2: bit 1 of the
// first byte)
inline const uint8_t *readWish(const uint8_t *record, uint32_t len) {
    if (!record || len != kRecordBytes || (record[kRecordFlags] & kRecordHasAddress) == 0u) return nullptr;
    const uint8_t *const a = record + kRecordAddress;
    return usable(a) && (a[0] & 2u) != 0u ? a : nullptr;
}

// ---- What the firmware understands ----
// WMI_VDEV_UPDATE_MAC_ADDR_CMDID and its answer (OPPO's public driver, fw-api/fw/wmi_unified.h). Answer: interface at +4, status at +8, 0 = done,
// 1 = no such interface, 2 = not now or not at all, 3 = failed. The service bit says that the firmware has the command.
constexpr uint32_t kWmiCmdUpdateMac = 0x00005030u, kWmiEvtUpdateMacConf = 0x0000501au;
constexpr uint32_t kTlvUpdateMac = 0x0407u, kTlvUpdateMacConf = 0x0408u;
constexpr uint32_t kUpdateMacBytes = 0x18u;
constexpr uint32_t kServiceBit = 310u, kServiceWordsFrom = 256u;

inline void buildUpdateMac(uint8_t out[kUpdateMacBytes], uint32_t vdevId, const uint8_t mac[6]) {
    memset(out, 0, kUpdateMacBytes);
    opd2515_wmi::wrLe32(out, opd2515_wmi::makeTlvHdr(kTlvUpdateMac, kUpdateMacBytes - 4u));
    opd2515_wmi::wrLe32(out + 4u, vdevId);
    memcpy(out + 8u, mac, 6u);   // +0x10: the address of a connection over several links, not used here
}

// words: the services from number 256 on, as WMI_SERVICE_AVAILABLE_EVENTID lists them
inline bool firmwareCan(const uint32_t *words, uint32_t count) {
    const uint32_t bit = kServiceBit - kServiceWordsFrom;
    return bit / 32u < count && ((words[bit / 32u] >> (bit % 32u)) & 1u) != 0u;
}

// ---- The change itself ----
enum Result : uint8_t {
    kSame = 0,      // it has this address already
    kChanged,
    kBadAddress,    // another interface of the tablet has it
    kBusy,          // connected, joining or scanning
    kNoSupport,     // the firmware does not have the command
    kStillWaiting,  // it still owes an answer to an earlier one
    kNotSent,
    kNoAnswer,
    kRefused,
    kNoInterface,   // the network stack did not take it
    kResults,
};

struct State {
    volatile uint32_t on = 1u;   // s6 tune wifi.private
    uint8_t  own[6];             // the card's own address, known from the first change on
    bool     knowsOwn;
    bool     supported;          // these four until the firmware starts again
    uint32_t sent, answered;
    uint32_t status;
    uint32_t strays;             // answers that nobody waited for
    bool     unsure;             // the firmware may have another address than `now`: it is told again before the next join
    uint8_t  waited;             // so many joins have waited in vain for an old answer
    uint32_t joinsWith, joinsWithout;   // joins for which macOS wanted a private address, or not
    uint32_t results[kResults];
    uint8_t  last;

    bool owes() const { return sent != answered; }

    void firmwareStarts() {
        supported = false;
        sent = answered = status = 0u;
        unsure = false;          // the interface is made anew, with the address in use
    }

    void answer(const uint8_t *tlvs, uint32_t len) {
        if (!tlvs || len < 0x0cu || (opd2515_wmi::rdLe32(tlvs) >> 16) != kTlvUpdateMacConf) return;
        if (!owes()) {
            strays++;
            return;
        }
        status = opd2515_wmi::rdLe32(tlvs + 8u);
        answered++;
    }
};

// wish: what macOS wants for this join, nullptr = the card's own address. now: the address in use; it changes only if the firmware and the
// network stack have both taken the new one. Everything that has to do with the tablet comes through io:
//   bool busy()                  connected, joining or scanning
//   bool taken(const uint8_t *)  another interface of the tablet has this address
//   bool send(const uint8_t *)   the command to the firmware
//   bool wait()                  until nothing is owed; false = it took too long
//   bool stack(const uint8_t *)  the network interface of macOS
template <typename Io>
inline Result change(State &s, const uint8_t *wish, uint8_t now[6], Io &io) {
    auto say = [&s](Result r) {
        s.results[r]++;
        s.last = static_cast<uint8_t>(r);
        return r;
    };
    auto tell = [&s, &io](const uint8_t *mac) {
        if (!io.send(mac)) return false;
        s.sent++;
        return true;
    };
    (wish ? s.joinsWith : s.joinsWithout)++;
    if (!s.on) wish = nullptr;
    uint8_t to[6];
    memcpy(to, wish ? wish : (s.knowsOwn ? s.own : now), 6u);
    const bool same = memcmp(to, now, 6u) == 0;
    if (same && !s.unsure) return say(kSame);
    if (!usable(to) || (wish && io.taken(to))) return say(kBadAddress);
    if (io.busy()) return say(kBusy);
    if (!s.supported) return say(kNoSupport);
    if (s.owes() && !io.wait()) {
        if (++s.waited < 3u) return say(kStillWaiting);
        s.answered = s.sent;     // that one is lost, not every join is to wait for it
    }
    s.waited = 0u;
    if (!tell(to)) return say(kNotSent);
    if (!io.wait()) {
        // It may still do it later. It takes its commands in order, so after this one it has the old address in any case.
        (void)tell(now);
        s.unsure = true;
        return say(kNoAnswer);
    }
    if (s.status != 0u) return say(kRefused);
    s.unsure = false;
    if (same) return say(kSame);
    if (!io.stack(to)) {
        s.unsure = !tell(now) || !io.wait() || s.status != 0u;
        return say(kNoInterface);
    }
    if (!s.knowsOwn) {
        memcpy(s.own, now, 6u);
        s.knowsOwn = true;
    }
    memcpy(now, to, 6u);
    return say(kChanged);
}

} // namespace opd2515_address
