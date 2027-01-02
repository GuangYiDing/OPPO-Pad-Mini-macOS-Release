// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the Wi-Fi 7 (802.11be) station codecs in board/opd2515/package/Opd2515WifiEht.h.
//
// Expected values come from IEEE 802.11be-2024 (bit positions, element layouts, rate formula) and from the
// layouts in Qualcomm's public firmware interface headers. Frames are written out by bit number here and never
// built with the code under test. Hostile frames: every cut-off length, random bytes, exact-size heap buffers
// so that AddressSanitizer sees each read past the end.

#include "Opd2515WifiEht.h"
#include "Opd2515Wpa2.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

using namespace opd2515_eht;
using Bytes = std::vector<uint8_t>;

static void put(Bytes &to, const Bytes &from) { to.insert(to.end(), from.begin(), from.end()); }

static void setBits(uint8_t *field, unsigned first, unsigned count, uint32_t value) {
    for (unsigned i = 0; i < count; ++i) {
        const unsigned bit = first + i;
        field[bit / 8] = uint8_t((field[bit / 8] & ~(1u << (bit % 8))) | (((value >> i) & 1u) << (bit % 8)));
    }
}

static Bytes element(uint8_t id, const Bytes &body) {
    assert(body.size() <= 255);
    Bytes e{ id, uint8_t(body.size()) };
    put(e, body);
    return e;
}

static Bytes extElement(uint8_t ext, const Bytes &body) {
    Bytes b{ ext };
    put(b, body);
    return element(255, b);
}

// Runs the parser on a heap copy of exactly the given size
static EhtApInfo parse(const Bytes &ies, bool is5g = true) {
    std::unique_ptr<uint8_t[]> copy(new uint8_t[ies.size()]);
    if (!ies.empty()) std::memcpy(copy.get(), ies.data(), ies.size());
    EhtApInfo info;
    parseEhtAp(copy.get(), uint32_t(ies.size()), is5g, &info);
    return info;
}

// HE Capabilities: 6 bytes MAC, 11 bytes PHY, stream maps. widthBits = B1 40 MHz in 2.4 GHz, B2 40/80, B3 160 in 5 GHz.
static Bytes heCap(uint8_t widthBits) {
    Bytes b(6 + 11 + 4, 0);
    b[6] = widthBits;
    if (widthBits & 0x08) b.insert(b.end(), 4, 0xfa);
    return extElement(35, b);
}

// PPE thresholds of 2 streams for the 242-, 484- and 996-tone sizes (mask 0b00111): 9 + 2*3*6 = 45 bits = 6 bytes
static const uint8_t kPpetValues[2][3] = { { 0x38, 0x31, 0x2a }, { 0x07, 0x15, 0x3f } };
static Bytes ppeThresholds() {
    Bytes b(6, 0);
    setBits(b.data(), 0, 4, 1);      // NSS - 1
    setBits(b.data(), 4, 5, 0x07);   // sizes
    unsigned bit = 9;
    for (auto &stream : kPpetValues) for (uint8_t v : stream) { setBits(b.data(), bit, 6, v); bit += 6; }
    return b;
}

struct CapSpec {
    bool sets160 = true, set320 = false, ppe = false;
};

// EHT Capabilities of a 2-stream router: beamformer, 4096-QAM, MCS 15 up to 160 MHz
static Bytes ehtCapBody(const CapSpec &s) {
    Bytes b(11, 0);
    uint8_t *mac = b.data(), *phy = b.data() + 2;
    setBits(mac, 1, 1, 1);          // EHT OM control
    setBits(mac, 6, 2, 2);          // longest MPDU 11454 (2.4 GHz)
    setBits(mac, 8, 1, 1);          // A-MPDU length exponent extension
    setBits(phy, 1, 1, s.set320);
    setBits(phy, 5, 1, 1);          // SU beamformer
    setBits(phy, 7, 3, 3);          // beamformee streams <= 80 MHz
    setBits(phy, 16, 3, 1);         // sounding dimensions <= 80 MHz
    setBits(phy, 43, 1, s.ppe);
    setBits(phy, 44, 2, 2);         // nominal padding 16 us
    setBits(phy, 51, 3, 7);         // MCS 15
    setBits(phy, 60, 2, 3);         // MU beamformer 80, 160
    setBits(phy, 65, 1, 1);         // B65: 4096-QAM in wider bandwidth
    put(b, { 0x22, 0x22, 0x22 });
    if (s.sets160) put(b, { 0x22, 0x22, 0x12 });
    if (s.set320) put(b, { 0x44, 0x34, 0x24 });
    if (s.ppe) put(b, ppeThresholds());
    return b;
}

// EHT Operation: parameters, basic streams, width code, two centre channels, punctured channels
static Bytes ehtOpBody(uint8_t widthCode, uint8_t ccfs0, uint8_t ccfs1, bool punctured = false, uint16_t map = 0) {
    Bytes b{ uint8_t(punctured ? 0x03 : 0x01), 0x11, 0x00, 0x00, 0x00, widthCode, ccfs0, ccfs1 };
    if (punctured) put(b, { uint8_t(map), uint8_t(map >> 8) });
    return b;
}

// Basic Multi-Link element with every optional common field and two per-station profiles
static Bytes multiLinkBody() {
    Bytes b{ 0xf0, 0x01 };                              // type 0; link id, change count, sync delay, EML, MLD capabilities
    put(b, { 15, 0x02, 0, 0, 0, 0, 1,                   // length, MLD address (locally administered dummy)
             0x01, 0x05, 0x11, 0x22, 0x33, 0x44, 0x62, 0x00 });
    put(b, { 0, 3, 0x02, 0x00, 0xaa });
    put(b, { 0, 2, 0x03, 0x00 });
    put(b, { 221, 1, 0x55 });
    return b;
}

static Bytes rsnBody(uint8_t group, const Bytes &pairwise, const Bytes &akms, uint16_t caps, int groupMgmt = -1) {
    Bytes b{ 1, 0, 0x00, 0x0f, 0xac, group, uint8_t(pairwise.size()), 0 };
    for (uint8_t c : pairwise) put(b, { 0x00, 0x0f, 0xac, c });
    put(b, { uint8_t(akms.size()), 0 });
    for (uint8_t a : akms) put(b, { 0x00, 0x0f, 0xac, a });
    put(b, { uint8_t(caps), uint8_t(caps >> 8) });
    if (groupMgmt >= 0) put(b, { 0, 0, 0x00, 0x0f, 0xac, uint8_t(groupMgmt) });
    return b;
}

static Bytes vhtOp(uint8_t width, uint8_t seg0, uint8_t seg1) { return element(192, { width, seg0, seg1, 0, 0 }); }

// A dual-band Wi-Fi 7 router on channel 44, 160 MHz (centres: 80 MHz = 42, 160 MHz = 50), WPA2-PSK
static Bytes router160(const CapSpec &s = {}) {
    Bytes b = element(0, { 't', 'e', 's', 't' });
    put(b, element(48, rsnBody(4, { 4 }, { 2 }, 0x0000)));
    put(b, vhtOp(1, 42, 50));
    put(b, heCap(0x0c));
    put(b, extElement(107, multiLinkBody()));
    put(b, extElement(108, ehtCapBody(s)));
    put(b, extElement(106, ehtOpBody(3, 42, 50)));
    return b;
}

static void testRouterOffer() {
    CapSpec s;
    s.ppe = true;
    const EhtApInfo a = parse(router160(s));
    assert(!a.truncated && a.badElements == 0 && a.hasHe && a.heWidths == 0x0c && a.vhtWidthMhz == 160);
    assert(a.caps.valid && a.caps.mac == (0x0002 | 0x0080 | 0x0100));
    // B5, B7..B9 = 3, B16; B43..B45, B51..B53, B60, B61; B65
    assert(a.caps.phy[0] == ((1u << 5) | (3u << 7) | (1u << 16)));
    assert(a.caps.phy[1] == ((1u << 11) | (2u << 12) | (7u << 19) | (3u << 28)));
    assert(a.caps.phy[2] == 0x02u);
    assert(a.caps.nMcs20 == 0 && a.caps.has80 && a.caps.has160 && !a.caps.has320);
    assert(a.caps.mcs80[2] == 0x22 && a.caps.mcs160[0] == 0x22 && a.caps.mcs160[2] == 0x12);
    assert(a.caps.ppet.present && a.caps.ppet.nssM1 == 1 && a.caps.ppet.ruMask == 7);
    for (int n = 0; n < 2; ++n)
        assert(a.caps.ppet.ppet[n] == (kPpetValues[n][0] | uint32_t(kPpetValues[n][1]) << 6 | uint32_t(kPpetValues[n][2]) << 12));
    assert(a.hasOp && a.opWidthMhz == 160 && a.opCcfs0 == 42 && a.opCcfs1 == 50 && a.disabledSubch == 0);
    assert(a.basicMcs[0] == 0x11 && a.basicMcs[1] == 0);
    assert(a.hasMl && a.mlLinkId == 1 && a.mlLinks == 3 && a.mlProfiles == 2);
    assert(a.hasRsn && a.groupCipher == 4 && a.pairwise == 0x10 && a.akms == 0x04 && !a.mfpc && !a.mfpr);
    assert(!a.h2e && !a.beaconProtection && a.rsnOverride == 0);
}

// The number of stream-map bytes follows the HE width bits of the band and the 320 MHz bit
static void testCapabilityLengths() {
    EhtCaps c;
    const Bytes fixed(11, 0);
    auto fits = [&](size_t maps, uint8_t widths, bool ap, bool mhz320 = false) {
        Bytes b = fixed;
        if (mhz320) setBits(b.data() + 2, 1, 1, 1);
        b.insert(b.end(), maps, 0x22);
        std::unique_ptr<uint8_t[]> copy(new uint8_t[b.size()]);
        std::memcpy(copy.get(), b.data(), b.size());
        return parseEhtCaps(copy.get(), uint32_t(b.size()), widths, ap, &c);
    };
    assert(!fits(2, 0x00, true) && fits(3, 0x00, true) && c.has80 && !c.has160);
    assert(!fits(3, 0x00, false) && fits(4, 0x00, false) && c.nMcs20 == 4 && !c.has80);
    assert(!fits(2, 0x02, true) && fits(3, 0x02, true));
    assert(fits(3, 0x02, true, true) && c.has80 && !c.has320); // the 320 MHz bit is reserved on 2.4 GHz
    assert(!fits(2, 0x04, true) && fits(3, 0x04, true));
    assert(!fits(5, 0x0c, true) && fits(6, 0x0c, true) && c.has160);
    assert(!fits(8, 0x0c, true, true) && fits(9, 0x0c, true, true) && c.has320);
    // On 2.4 GHz the 5 GHz width bits are reserved and must not ask for more maps
    Bytes b = heCap(0x0e);
    CapSpec s;
    s.sets160 = false;
    put(b, extElement(108, ehtCapBody(s)));
    EhtApInfo a = parse(b, false);
    assert(a.caps.valid && a.heWidths == 0x02 && a.caps.has80 && !a.caps.has160 && a.badElements == 0);
    a = parse(b, true);
    assert(!a.caps.valid && a.badElements == 1);
}

static void testOrderAndDuplicates() {
    // The capabilities may stand before the HE element
    Bytes b = extElement(108, ehtCapBody({}));
    put(b, heCap(0x0c));
    assert(parse(b).caps.has160);
    // The first of two operation elements counts
    b = extElement(106, ehtOpBody(2, 42, 0));
    put(b, extElement(106, ehtOpBody(3, 42, 50)));
    assert(parse(b).opWidthMhz == 80);
}

static void testOperation() {
    const uint16_t widths[5] = { 20, 40, 80, 160, 320 };
    for (uint8_t i = 0; i < 5; ++i) assert(parse(extElement(106, ehtOpBody(i, 1, 2))).opWidthMhz == widths[i]);
    for (uint8_t i = 5; i < 8; ++i) {
        const EhtApInfo a = parse(extElement(106, ehtOpBody(i, 1, 2)));
        assert(!a.hasOp && a.badElements == 1);
    }
    const EhtApInfo p = parse(extElement(106, ehtOpBody(3, 42, 50, true, 0x000c)));
    assert(p.hasOp && p.disabledSubch == 0x000c);
    // Without operation information there is no width; the puncturing bit then means nothing
    const EhtApInfo n = parse(extElement(106, { 0x42, 0x11, 0, 0, 0 }));
    assert(n.hasOp && n.opWidthMhz == 0 && n.disabledSubch == 0 && n.opParams == 0x42);
    assert(parse(extElement(106, { 0x01, 0x11, 0, 0, 0, 3, 42 })).badElements == 1);
    assert(parse(extElement(106, { 0x03, 0x11, 0, 0, 0, 3, 42, 50, 1 })).badElements == 1);
}

static void testMultiLink() {
    // Smallest common part: length 7, only the address
    EhtApInfo a = parse(extElement(107, { 0, 0, 7, 2, 0, 0, 0, 0, 1 }));
    assert(a.hasMl && a.mlLinkId == 0xff && a.mlLinks == 0 && a.mlProfiles == 0);
    // A common part shorter than the fields it announces, or longer than the element
    a = parse(extElement(107, { 0x10, 0, 7, 2, 0, 0, 0, 0, 1, 1 }));
    assert(!a.hasMl && a.badElements == 1);
    a = parse(extElement(107, { 0, 0, 9, 2, 0, 0, 0, 0, 1 }));
    assert(!a.hasMl && a.badElements == 1);
    a = parse(extElement(107, { 0, 0, 0, 2, 0, 0, 0, 0, 1 }));
    assert(!a.hasMl && a.badElements == 1);
    // Probe-request and reconfiguration types are no offer and no error
    a = parse(extElement(107, { 1, 0 }));
    assert(!a.hasMl && a.badElements == 0);
}

static void testSecurityElements() {
    Bytes b = element(48, rsnBody(4, { 4, 9 }, { 2, 8, 24 }, 0x0080, 12));
    put(b, element(244, { 0x20 }));
    Bytes ext(11, 0);
    setBits(ext.data(), 84, 1, 1);
    put(b, element(127, ext));
    EhtApInfo a = parse(b);
    assert(a.pairwise == ((1u << 4) | (1u << 9)) && a.akms == ((1u << 2) | (1u << 8) | (1u << 24)));
    assert(a.mfpc && !a.mfpr && a.groupMgmtCipher == 12 && a.h2e && a.beaconProtection);
    a = parse(element(48, rsnBody(4, { 4 }, { 8 }, 0x00c0)));
    assert(a.mfpc && a.mfpr && a.groupMgmtCipher == 0);
    // Extended capabilities that end before bit 84
    assert(!parse(element(127, Bytes(10, 0xff))).beaconProtection);
    // WPA3 compatibility mode: the stronger security stands in vendor elements
    b = element(221, { 0x50, 0x6f, 0x9a, 0x29, 1, 0 });
    assert(parse(b).rsnOverride == kRsnoWifi6);
    put(b, element(221, { 0x50, 0x6f, 0x9a, 0x2a, 1, 0 }));
    put(b, element(221, { 0x50, 0x6f, 0x9a, 0x2b, 0x20 }));
    assert(parse(b).rsnOverride == (kRsnoWifi6 | kRsnoWifi7 | kRsnoRsnxe));
    assert(parse(element(221, { 0x00, 0x50, 0xf2, 0x29 })).rsnOverride == 0);
    // Suite counts far beyond the element; suites of another vendor
    a = parse(element(48, { 1, 0, 0, 0x0f, 0xac, 4, 0xff, 0xff, 0, 0x0f, 0xac, 4 }));
    assert(a.hasRsn && a.pairwise == 0 && a.akms == 0);
    a = parse(element(48, { 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0x50, 0x6f, 0x9a, 2 }));
    assert(a.pairwise == 0x10 && a.akms == 0);
    a = parse(element(48, { 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 0xff }));
    assert(a.pairwise == 0);
    // PMKID count that would run past the end
    a = parse(element(48, { 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0, 0xff, 0xff, 1, 2, 3, 4 }));
    assert(a.akms == 4 && a.groupMgmtCipher == 0);
}

static void testVhtWidth() {
    assert(parse(vhtOp(0, 0, 0)).vhtWidthMhz == 20);
    assert(parse(vhtOp(1, 42, 0)).vhtWidthMhz == 80);
    assert(parse(vhtOp(1, 42, 50)).vhtWidthMhz == 160 && parse(vhtOp(1, 58, 50)).vhtWidthMhz == 160);
    assert(parse(vhtOp(1, 42, 155)).vhtWidthMhz == 80); // 80+80 MHz: one half only
    assert(parse(vhtOp(2, 50, 0)).vhtWidthMhz == 160);
}

static void testHostileFrames() {
    CapSpec full;
    full.set320 = full.ppe = true;
    Bytes good = router160(full);
    // Cut the frame at every byte
    for (size_t n = 0; n <= good.size(); ++n) {
        const EhtApInfo a = parse(Bytes(good.begin(), good.begin() + long(n)));
        assert(a.badElements == 0);
        if (n < good.size()) assert(!a.hasOp);
    }
    // Shorten the body of each EHT element with a matching length field: reported or parsed, never read past the end
    const std::pair<uint8_t, Bytes> bodies[] = { { 108, ehtCapBody(full) }, { 106, ehtOpBody(3, 42, 50, true, 1) }, { 107, multiLinkBody() } };
    for (const auto &e : bodies) {
        for (size_t n = 0; n < e.second.size(); ++n) {
            Bytes b = heCap(0x0c);
            put(b, extElement(e.first, Bytes(e.second.begin(), e.second.begin() + long(n))));
            const EhtApInfo a = parse(b);
            if (e.first != 107) assert(a.badElements == 1 && !a.caps.valid && !a.hasOp);
            else assert(a.hasMl == (n >= 17));
        }
    }
    // Random damage and random noise, fixed seed
    std::mt19937 rng(20261225u);
    for (int i = 0; i < 40000; ++i) {
        Bytes b = good;
        for (unsigned k = 1 + rng() % 6; k; --k) b[rng() % b.size()] = uint8_t(rng());
        b.resize(rng() % (b.size() + 1));
        (void)parse(b, rng() & 1);
        Bytes noise(rng() % 300);
        for (uint8_t &v : noise) v = uint8_t(rng());
        (void)parse(noise, rng() & 1);
    }
    EhtApInfo none;
    parseEhtAp(nullptr, 100, true, &none);
    assert(!none.hasHe && none.mlLinkId == 0xff);
}

// ---- WMI_SERVICE_READY_EXT2: offsets of WMI_MAC_PHY_CAPABILITIES_EXT in wmi_unified.h ----
static void put32(Bytes &b, uint32_t v) { put(b, { uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24) }); }
static void set32(Bytes &b, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + size_t(i)] = uint8_t(v >> (8 * i)); }

static Bytes macPhyExt(bool on2g, bool on5g) {
    Bytes e(0xbc, 0);
    set32(e, 0, (0x036fu << 16) | 0xb8u);
    if (on2g) {
        set32(e, 0x14, 0x0080);
        set32(e, 0x2c, 0x40); set32(e, 0x30, 0x1000); set32(e, 0x34, 0x3);
        set32(e, 0x98, 0x22222222); set32(e, 0x9c, 0x00222222);
    }
    if (on5g) {
        set32(e, 0x1c, 0x0100);
        set32(e, 0x38, 0x6c0); set32(e, 0x3c, 0x00382000); set32(e, 0x40, 0x3);
        set32(e, 0xa0, 0x22222222); set32(e, 0xa4, 0x00222222); set32(e, 0xa8, 0x00122222); set32(e, 0xac, 0);
    }
    return e;
}

static Bytes ext2Event(const std::vector<Bytes> &entries) {
    Bytes b;
    put32(b, (0x0334u << 16) | 8u); put32(b, 1); put32(b, 2);
    put32(b, (0x0012u << 16) | 0u);
    Bytes other;
    put32(other, (0x02ddu << 16) | 4u); put32(other, 0xffffffff);
    put32(b, (0x0012u << 16) | uint32_t(other.size())); put(b, other);
    Bytes all;
    for (const Bytes &e : entries) put(all, e);
    put32(b, (0x0012u << 16) | uint32_t(all.size())); put(b, all);
    put32(b, (0x0012u << 16) | 0u);
    return b;
}

static EhtChip chip(const Bytes &ev) {
    std::unique_ptr<uint8_t[]> copy(new uint8_t[ev.size()]);
    if (!ev.empty()) std::memcpy(copy.get(), ev.data(), ev.size());
    EhtChip c;
    parseServiceReadyExt2(copy.get(), uint32_t(ev.size()), &c);
    return c;
}

static void testChipCaps() {
    const Bytes ev = ext2Event({ macPhyExt(true, false), macPhyExt(false, true), macPhyExt(false, true) });
    const EhtChip c = chip(ev);
    assert(c.entries == 3 && c.badTlvs == 0 && c.band2g.valid && c.band5g.valid);
    assert(c.band2g.mac == 0x80 && c.band2g.phy[0] == 0x40 && c.band2g.phy[1] == 0x1000 && c.band2g.phy[2] == 3);
    assert(c.band2g.has80 && !c.band2g.has160 && c.band2g.mcs20[3] == 0x22 && c.band2g.mcs80[2] == 0x22);
    assert(c.band5g.mac == 0x100 && c.band5g.phy[0] == 0x6c0 && c.band5g.phy[1] == 0x00382000);
    assert(c.band5g.has160 && !c.band5g.has320 && c.band5g.mcs160[0] == 0x22 && c.band5g.mcs160[2] == 0x12);
    // No EHT bits at all: nothing to offer
    const EhtChip none = chip(ext2Event({ macPhyExt(false, false) }));
    assert(none.entries == 1 && !none.band2g.valid && !none.band5g.valid);
    // Cut off at every byte, and an entry too short for its stream maps
    for (size_t n = 0; n < ev.size(); ++n) (void)chip(Bytes(ev.begin(), ev.begin() + long(n)));
    Bytes shortEntry(0x40, 0xff);
    set32(shortEntry, 0, (0x036fu << 16) | 0x3cu);
    const EhtChip s = chip(ext2Event({ shortEntry }));
    assert(s.entries == 0 && s.badTlvs == 1 && !s.band5g.valid);
    std::mt19937 rng(7u);
    for (int i = 0; i < 20000; ++i) {
        Bytes b = ev;
        for (unsigned k = 1 + rng() % 4; k; --k) b[rng() % b.size()] = uint8_t(rng());
        b.resize(rng() % (b.size() + 1));
        (void)chip(b);
    }
}

// ---- The decision ----
static EhtJoin join160() {
    EhtJoin j = {};
    j.enabled = j.is5g = j.he = j.encrypted = true;
    j.widthMhz = 160;
    return j;
}

static void testDecision() {
    const EhtChip c = chip(ext2Event({ macPhyExt(true, false), macPhyExt(false, true) }));
    const EhtApInfo good = parse(router160());
    const EhtJoin j = join160();
    assert(decideEht(j, good, c) == kEhtUse);
    // Everything that keeps the join at 802.11ax
    { EhtJoin x = j; x.enabled = false; assert(decideEht(x, good, c) == kEhtOff); }
    { EhtJoin x = j; x.refused = true; assert(decideEht(x, good, c) == kEhtRefused); }
    { EhtJoin x = j; x.he = false; assert(decideEht(x, good, c) == kEhtNoHe); }
    assert(decideEht(j, good, EhtChip{}) == kEhtNoChip);
    { EhtChip x = c; x.band5g.valid = false; assert(decideEht(j, good, x) == kEhtNoChip); }
    { EhtChip x = c; x.band5g.has160 = false; assert(decideEht(j, good, x) == kEhtWidth); }
    Bytes ax = element(48, rsnBody(4, { 4 }, { 2 }, 0));
    put(ax, heCap(0x0c));
    assert(decideEht(j, parse(ax), c) == kEhtNotOffered);
    { Bytes b = ax; put(b, extElement(108, ehtCapBody({}))); assert(decideEht(j, parse(b), c) == kEhtBadElement); }   // no operation
    { Bytes b = ax; put(b, extElement(106, ehtOpBody(3, 42, 50))); assert(decideEht(j, parse(b), c) == kEhtBadElement); } // no capabilities
    { Bytes b = router160(); put(b, extElement(107, { 0, 0, 1 })); EhtApInfo a = parse(b); assert(a.badElements == 0); }  // a second one is not read
    auto with = [&](uint8_t width, bool punct, uint16_t map, const Bytes &rsn, const Bytes &extra = {}) {
        Bytes b = element(48, rsn);
        put(b, heCap(0x0c));
        put(b, extElement(108, ehtCapBody({})));
        put(b, extElement(106, ehtOpBody(width, 42, 50, punct, map)));
        put(b, extra);
        return parse(b);
    };
    const Bytes psk = rsnBody(4, { 4 }, { 2 }, 0);
    assert(decideEht(j, with(2, false, 0, psk), c) == kEhtWidth);
    { EhtJoin x = j; x.widthMhz = 80; assert(decideEht(x, with(2, false, 0, psk), c) == kEhtUse); }
    { EhtJoin x = j; x.widthMhz = 80; assert(decideEht(x, with(4, false, 0, psk), c) == kEhtUse); }
    assert(decideEht(j, with(3, true, 0x0004, psk), c) == kEhtPunctured);
    assert(decideEht(j, with(3, true, 0, psk), c) == kEhtUse);
    assert(decideEht(j, with(3, false, 0, rsnBody(2, { 4 }, { 2 }, 0)), c) == kEhtCipher);          // TKIP group
    assert(decideEht(j, with(3, false, 0, rsnBody(9, { 9 }, { 24 }, 0x00c0)), c) == kEhtCipher);    // GCMP-256 only
    assert(decideEht(j, with(3, false, 0, rsnBody(4, { 9, 4 }, { 8, 24 }, 0x00c0)), c) == kEhtUse); // CCMP is still allowed
    assert(decideEht(j, with(3, false, 0, psk, element(221, { 0x50, 0x6f, 0x9a, 0x2a, 1, 0 })), c) == kEhtOverride);
    { EhtJoin x = j; x.needsPmf = true; assert(decideEht(x, good, c) == kEhtNoPmf); x.pmf = true; assert(decideEht(x, good, c) == kEhtUse); }
    { EhtJoin x = j; x.encrypted = false; Bytes b = heCap(0x0c); put(b, extElement(108, ehtCapBody({}))); put(b, extElement(106, ehtOpBody(3, 42, 50)));
      assert(decideEht(x, parse(b), c) == kEhtUse); }
    // Basic rates: three streams, or MCS 12-13 that the chip lacks
    { EhtApInfo a = good; a.basicMcs[0] = 0x13; assert(decideEht(j, a, c) == kEhtBasicRates); a.basicMcs[0] = 0x31; assert(decideEht(j, a, c) == kEhtBasicRates);
      a.basicMcs[0] = 0x22; a.basicMcs[3] = 0x22; assert(decideEht(j, a, c) == kEhtUse);
      EhtChip x = c; x.band5g.mcs80[2] = 0x11; assert(decideEht(j, a, x) == kEhtBasicRates); }
    for (uint8_t i = 0; i < kEhtWhyCount; ++i) assert(ehtWhyText(i) && ehtWhyText(i)[0] != '?');
    assert(ehtWhyText(kEhtWhyCount)[0] == '?');
}

// ---- What we send ----
static EhtCaps chipEverything() {
    EhtCaps c = {};
    c.valid = c.has80 = c.has160 = c.has320 = true;
    c.mac = 0xffff;
    c.phy[0] = c.phy[1] = 0xffffffff;
    c.phy[2] = 0xff;
    std::memset(c.mcs80, 0x44, 3);
    std::memset(c.mcs160, 0x22, 2);
    c.mcs160[2] = 0x12;
    std::memset(c.mcs320, 0x44, 3);
    return c;
}

static bool bitOf(const uint8_t *field, unsigned bit) { return ((field[bit / 8] >> (bit % 8)) & 1) != 0; }

static void testCapabilityElement() {
    const EhtCaps own = chipEverything();
    for (bool wide : { false, true }) {
        const uint32_t want = wide ? 20u : 17u;
        for (uint32_t cap = 0; cap < want; ++cap) {
            std::unique_ptr<uint8_t[]> small(new uint8_t[cap]);
            assert(buildEhtCapElement(small.get(), cap, own, wide) == 0);
        }
        std::unique_ptr<uint8_t[]> out(new uint8_t[want]);
        assert(buildEhtCapElement(out.get(), want, own, wide) == want);
        assert(out[0] == 255 && out[1] == want - 2 && out[2] == 108);
        assert(out[3] == 0 && out[4] == 0);
        const uint8_t *phy = &out[5];
        // Never claimed: reserved B0, 320 MHz and its fields, anything a beamformer does, 6 GHz duplicates
        for (unsigned b : { 0u, 1u, 5u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 43u, 54u, 55u, 57u, 58u, 59u, 60u, 61u, 62u }) assert(!bitOf(phy, b));
        for (unsigned b : { 6u, 7u, 8u, 9u, 25u, 44u, 45u, 51u, 52u, 64u, 65u }) assert(bitOf(phy, b));
        for (unsigned b : { 10u, 11u, 12u, 53u }) assert(bitOf(phy, b) == wide);
        assert(out[14] == 0x22 && out[15] == 0x22 && out[16] == 0x22); // two antennas, whatever the chip says
        if (wide) assert(out[17] == 0x22 && out[18] == 0x22 && out[19] == 0x12);
        // Our own request read as an access point reads it
        EhtCaps back;
        assert(parseEhtCaps(&out[3], want - 3, wide ? 0x0c : 0x04, false, &back) && back.has160 == wide && !back.ppet.present);
        assert(!parseEhtCaps(&out[3], want - 4, wide ? 0x0c : 0x04, false, &back));
    }
    EhtCaps none = own;
    none.valid = false;
    uint8_t buf[32];
    EhtCaps bare = own;
    bare.phy[0] = bare.phy[1] = bare.phy[2] = 0;
    assert(buildEhtCapElement(buf, sizeof(buf), bare, false) == 17 && buf[5] == 0 && buf[10] == 0x30); // B44, B45: 20 us padding
    assert(buildEhtCapElement(buf, sizeof(buf), none, false) == 0);
    none = own;
    none.has160 = false;
    assert(buildEhtCapElement(buf, sizeof(buf), none, true) == 0 && buildEhtCapElement(buf, sizeof(buf), none, false) == 17);
}

static void testPeer() {
    CapSpec s;
    s.ppe = true;
    const EhtApInfo ap = parse(router160(s));
    EhtCaps own = chip(ext2Event({ macPhyExt(false, true) })).band5g;
    opd2515_wmi::PeerEhtCap p;
    fillPeerEht(ap, own, &p);
    assert(p.macCap == 0x0182 && p.ops == 0x01);
    assert(p.phyCap[0] == ((1u << 5) | (3u << 7) | (1u << 16)));     // its beamformer stays: we answer sounding
    assert(p.phyCap[1] == ((1u << 11) | (2u << 12) | (7u << 19) | (3u << 28)));
    assert(p.phyCap[2] == 0x02);
    assert(p.ppetNssM1 == 1 && p.ppetRuMask == 7 && p.ppet[0] == ap.caps.ppet.ppet[0] && p.ppet[1] == ap.caps.ppet.ppet[1] && p.ppet[2] == 0);
    assert(p.rxMcs[0] == 0x2222 && p.txMcs[0] == 0x2222);
    // 160 MHz, MCS 12-13: map byte 0x12 = it receives 2 and sends 1; the chip's map is the same, so 1 both ways
    assert(p.rxMcs[1] == 0x1222 && p.txMcs[1] == 0x1222);
    own.phy[0] &= ~(1u << 6);                                        // we cannot answer sounding
    own.phy[1] &= ~(1u << 20);                                       // no MCS 15 in 80 MHz
    std::memset(own.mcs160, 0x42, 3);
    own.mcs160[2] = 0x40;
    fillPeerEht(ap, own, &p);
    assert(!(p.phyCap[0] & (1u << 5)) && !(p.phyCap[1] & (3u << 28)) && (p.phyCap[1] & (0xfu << 19)) == (5u << 19));
    assert(p.rxMcs[1] == 0x2222 && p.txMcs[1] == 0x0222);
    EhtApInfo wideAp = ap;
    wideAp.caps.phy[0] |= 0x42;                                      // 320 MHz and beamformee
    fillPeerEht(wideAp, own, &p);
    assert(!(p.phyCap[0] & 0x42));
    assert(ehtMuMode(own) == 0x30);
    own.phy[0] |= 1u << 6;
    assert(ehtMuMode(own) == 0x35); // the stock driver's sum for a station that only answers beamforming
}

static void testRates() {
    const struct { uint32_t mhz; double tones; } widths[] = { { 20, 234 }, { 40, 468 }, { 80, 980 }, { 160, 1960 } };
    const struct { uint32_t set; double bits; int nss; } mcs[] = {
        { 0x0002, 6 * 5 / 6.0, 2 }, { 0x0022, 8 * 5 / 6.0, 2 }, { 0x0222, 10 * 5 / 6.0, 2 }, { 0x2222, 12 * 5 / 6.0, 2 }, { 0x1111, 10, 1 } };
    for (const auto &w : widths) for (const auto &m : mcs) {
        const double mbps = w.tones * m.bits * m.nss / 13.6;
        assert(std::fabs(ehtMaxRate100k(w.mhz, m.set) / 10.0 - mbps) < 0.11);
    }
    assert(ehtMaxRate100k(160, 0x2222) == 28823);  // the 2882 Mbit/s of the stock system
    assert(ehtMaxRate100k(160, 0x1222) == 24019);  // one stream of MCS 13 is less than two of MCS 11
    assert(ehtMaxRate100k(80, 0) == 0);
}

static void testRefusals() {
    EhtRefusals r = {};
    uint8_t mac[6] = { 2, 0, 0, 0, 0, 0 };
    const uint32_t wrong = passTag("wrong one", 9), right = passTag("right one", 9);
    assert(wrong != right && passTag("", 0) == passTag(nullptr, 0));
    const uint64_t day = 24u * 3600u * 1000u;
    assert(!r.refuses(mac, right, 5));
    r.add(mac, kFailAssoc, 37, right, 5);
    assert(r.refuses(mac, right, 5) && r.refuses(mac, wrong, 4 + day) && r.find(mac, 5)->status == 37 && r.count[kFailAssoc] == 1);
    assert(!r.refuses(mac, right, 5 + day) && !r.find(mac, 6));   // over after a day

    r.add(mac, kFailKeys, 15, wrong, 5);
    assert(r.refuses(mac, wrong, 6) && !r.refuses(mac, right, 6)); // typed again: 802.11be gets its chance
    r.add(mac, kFailKeys, 15, right, 7);                           // same network again: no second entry
    assert(r.refuses(mac, right, 8) && r.entry[0].used && !r.entry[1].used);

    for (uint8_t why : { kFailAssoc, kFailKeys }) {                // failed without 802.11be too
        r.add(mac, why, 1, right, 8);
        assert(r.refuses(mac, right, 9));
        r.failedWithout(mac, 9);
        assert(!r.refuses(mac, right, 9));
    }
    for (uint8_t why : { kFailStart, kFailPeer, kFailCrash }) {    // but the firmware's own word stays
        r.add(mac, why, 1, right, 9);
        r.failedWithout(mac, 9);
        assert(r.refuses(mac, right, 9));
    }

    r.add(mac, kFailCrash, 1, right, 10 + day / 2);                // again: the day begins anew
    r.held(mac, 10 + day / 2);
    assert(r.refuses(mac, right, 11 + day));
    r.add(mac, kFailLost, 3, right, 12 + day);
    assert(r.refuses(mac, right, 13 + day));                       // a crash is not forgotten over a lost link
    r.failedWithout(mac, 13 + day);
    assert(r.find(mac, 13 + day)->why == kFailCrash && r.find(mac, 13 + day)->lost == 0);

    r.clear();
    r.add(mac, kFailLost, 3, right, 10);
    assert(!r.refuses(mac, right, 11));                            // out of the house, once
    r.held(mac, 12);
    r.add(mac, kFailLost, 3, right, 13);
    assert(!r.refuses(mac, right, 14));
    r.add(mac, kFailLost, 3, right, 15);
    assert(r.refuses(mac, right, 16));
    r.add(mac, kFailLost, 3, right, 15 + day);
    assert(!r.refuses(mac, right, 16 + day));

    r.clear();                                                     // a link that breaks early and silence take turns
    r.add(mac, kFailLost, 3, right, 10);
    r.add(mac, kFailOther, kNoAnswer, right, 11);
    r.answered(mac, 12);
    assert(!r.refuses(mac, right, 12));
    r.add(mac, kFailLost, 3, right, 13);
    assert(r.refuses(mac, right, 14));
    r.held(mac, 15);
    assert(!r.find(mac, 15));
    for (uint32_t i = 0; i < 2u; ++i) r.add(mac, kFailOther, 15, right, 16);
    r.held(mac, 16);                                               // is about lost links only
    r.add(mac, kFailOther, 15, right, 16);
    assert(r.refuses(mac, right, 17) && !r.refuses(mac, wrong, 17));
    r.add(mac, kFailOther, 15, wrong, 17);                         // another passphrase: counted anew
    assert(!r.refuses(mac, wrong, 18) && !r.refuses(mac, right, 18));

    r.clear();                                                     // notes that are over leave room for others
    r.add(mac, kFailCrash, 1, right, 20);
    for (uint8_t i = 1; i <= 20; ++i) { mac[5] = i; r.add(mac, kFailOther, 1, right, 20); r.answered(mac, 20); }
    mac[5] = 0; assert(r.refuses(mac, right, 21));

    r.clear();
    for (uint8_t i = 1; i <= 9; ++i) { mac[5] = i; r.add(mac, kFailCrash, i, right, 20); }
    mac[5] = 1; assert(!r.find(mac, 21));                          // the oldest gives way
    mac[5] = 2; assert(r.find(mac, 21));
    mac[5] = 9; assert(r.find(mac, 21));
    r.clear();
    assert(!r.find(mac, 21) && r.count[kFailCrash] == 0);
}

// What the driver does with one join of macOS: how often does it try, and what is remembered?
struct Network { EhtFailure with, without; };   // how a try ends; phase kPhaseEarly in `without` = it succeeds
struct Outcome { uint32_t tries, withEht; bool joined; };

static const uint8_t kMac[6] = { 2, 0, 0, 0, 1, 0 };

static Outcome joinOnce(const Network &n, EhtRefusals *r, uint32_t pass, uint64_t now) {
    Outcome o = {};
    EhtAttempts join = { pass, false, 0u };
    for (bool again = true; again && o.tries < 50u;) {
        const bool with = !join.without && !r->refuses(kMac, pass, now);
        ++o.tries;
        o.withEht += with ? 1u : 0u;
        o.joined = !with && n.without.phase == kPhaseEarly;
        again = !o.joined && join.again(with ? n.with : n.without, with, kMac, r, now);
    }
    return o;
}

static void testTries() {
    const EhtFailure fine = {};
    const auto fails = [](EhtPhase phase, uint16_t status) { return EhtFailure{ false, phase, status }; };
    const uint32_t pass = 7u;
    for (EhtPhase phase : { kPhaseSae, kPhaseAuth }) {             // 802.11be was not mentioned yet
        for (uint16_t status : { uint16_t(kNoAnswer), uint16_t(0), uint16_t(1), uint16_t(37) }) {
            EhtRefusals r = {};
            const Network n = { fails(phase, status), fine };
            for (uint32_t i = 0; i < 3u; ++i) {                    // macOS has to look around: one try each time
                const Outcome o = joinOnce(n, &r, pass, 1);
                assert(o.tries == 1 && o.withEht == 1 && !o.joined && r.refuses(kMac, pass, 2) == (i == 2u));
            }
            assert(!r.refuses(kMac, pass + 1u, 2));                // three wrong passwords say nothing about the right one
            const Outcome o = joinOnce(n, &r, pass, 3);            // the fourth goes without
            assert(o.tries == 1 && o.withEht == 0 && o.joined);
            assert(!r.refuses(kMac, pass, 1u + EhtRefusals::kKeepMs));
            EhtRefusals away = {};                                 // out of reach: 802.11be was not the reason
            for (uint32_t i = 0; i < 4u; ++i) (void)joinOnce({ n.with, n.with }, &away, pass, 1);
            assert(!away.find(kMac, 2));
            EhtRefusals busy = {};                                 // now and then only
            for (uint32_t i = 0; i < 20u; ++i) {
                for (uint32_t k = 0; k < 2u; ++k) assert(joinOnce(n, &busy, pass, 1).withEht == 1);
                busy.answered(kMac, 1);
                assert(!busy.find(kMac, 2));
            }
        }
    }
    {   // silence to the association request: at once without
        EhtRefusals r = {};
        for (uint32_t i = 0; i < 3u; ++i) {
            const Outcome o = joinOnce({ fails(kPhaseAssoc, kNoAnswer), fine }, &r, pass, 1);
            assert(o.tries == 2 && o.withEht == 1 && o.joined && r.refuses(kMac, pass, 2) == (i == 2u));
        }
    }
    for (uint16_t later : { 17, 30 }) {
        EhtRefusals r = {};
        const Outcome o = joinOnce({ fails(kPhaseAssoc, later), fine }, &r, pass, 1);
        assert(o.tries == 2 && o.withEht == 1 && o.joined && !r.find(kMac, 2));
    }
    for (const EhtFailure &f : { fails(kPhaseAssoc, 37), fails(kPhasePeer, kNoAnswer), fails(kPhasePeer, 17) }) {
        EhtRefusals r = {};
        const Outcome o = joinOnce({ f, fine }, &r, pass, 1);
        assert(o.tries == 2 && o.joined && r.refuses(kMac, pass, 2));
        assert(r.find(kMac, 2)->why == (f.phase == kPhasePeer ? kFailPeer : kFailAssoc));
    }
    {   // upset by the request with 802.11be, it refuses the one straight after it too: the next join begins without
        EhtRefusals r = {};
        Outcome o = joinOnce({ fails(kPhaseAssoc, 37), fails(kPhaseAuth, kNoAnswer) }, &r, pass, 1);
        assert(o.tries == 2 && !o.joined && r.refuses(kMac, pass, 2));
        o = joinOnce({ fails(kPhaseAssoc, 37), fine }, &r, pass, 2);
        assert(o.tries == 1 && o.withEht == 0 && o.joined && r.refuses(kMac, pass, 3));
        o = joinOnce({ fails(kPhaseAssoc, 37), fails(kPhaseAssoc, 37) }, &r, pass, 3);   // it refuses everybody
        assert(o.tries == 1 && !r.find(kMac, 4));
    }
    for (EhtPhase phase : { kPhaseEarly, kPhaseAuth, kPhaseAssoc, kPhasePeer }) {   // a crash looks like silence
        EhtRefusals r = {};
        EhtFailure f = fails(phase, kNoAnswer);
        f.crashed = true;
        assert(joinOnce({ f, fine }, &r, pass, 1).tries == 1 && r.find(kMac, 2)->why == kFailCrash && r.refuses(kMac, pass, 2));
    }
    {   // a crash in the join without is no proof that the access point refuses everybody
        EhtRefusals r = {};
        r.add(kMac, kFailAssoc, 37, pass, 1);
        EhtFailure f = fails(kPhaseAssoc, kNoAnswer);
        f.crashed = true;
        assert(joinOnce({ fine, f }, &r, pass, 2).withEht == 0 && r.refuses(kMac, pass, 3));
    }
    EhtRefusals r = {};
    assert(joinOnce({ fails(kPhaseEarly, kNoAnswer), fine }, &r, pass, 1).tries == 1 && !r.find(kMac, 2));
}

static void testUptime() {
    EhtUptime u = {};
    assert(u.ends(5) == kEndKnown);
    for (uint64_t from : { 0u, 1000u }) {
        u.up(from);
        assert(u.ends(from + kEhtTrialMs - 1u) == kEndShort && u.ends(from + kEhtTrialMs) == kEndKnown); // a second goodbye
        u.up(from);
        assert(u.ends(from + kEhtTrialMs + 1u) == kEndHeld && u.ends(from + kEhtTrialMs + 2u) == kEndKnown);
    }
}

static void testAnswer() {
    std::vector<uint8_t> ies = { 1, 2, 0x8c, 0x98, 255, 13, 108, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0 };
    assert(answersEht(ies.data(), static_cast<uint32_t>(ies.size())));
    for (uint32_t n = 0; n < ies.size(); ++n) {
        std::unique_ptr<uint8_t[]> cut(new uint8_t[n]);
        if (n) memcpy(cut.get(), ies.data(), n);
        assert(!answersEht(cut.get(), n));
    }
    ies[6] = 106;                                                  // the operation element alone is no answer
    assert(!answersEht(ies.data(), static_cast<uint32_t>(ies.size())));
    ies[6] = 108;
    ies[4] = 221;                                                  // nor is a vendor's element that begins with 108
    assert(!answersEht(ies.data(), static_cast<uint32_t>(ies.size())));
    const uint8_t tiny[] = { 255, 1, 108 };
    assert(!answersEht(tiny, sizeof(tiny)));
}

// ---- The firmware commands and the association request ----
static uint32_t rd(const uint8_t *b, size_t at) { return opd2515_wmi::rdLe32(b + at); }

static void testCommands() {
    using namespace opd2515_wmi;
    static const uint8_t mac[6] = { 2, 0, 0, 0, 0, 1 }, bssid[6] = { 2, 0, 0, 0, 0, 2 };
    const EhtApInfo ap = parse(router160());
    const EhtCaps own = chip(ext2Event({ macPhyExt(false, true) })).band5g;
    PeerEhtCap eht;
    fillPeerEht(ap, own, &eht);
    eht.ppetNssM1 = 1; eht.ppetRuMask = 7; eht.ppet[0] = 0xa0a0a0a0; eht.ppet[7] = 0xb0b0b0b0;
    eht.txMcs[0] = 0x0122; eht.txMcs[1] = 0x0012;
    const PeerHeCap he = { 0x1a080001, 0x1044, { 0x9202200c, 0x102f126e, 0xc00 } };
    uint8_t plain[1024], with[1024];
    const struct { bool is5, vht, h160; uint32_t mode, rates; } cases[] = {
        { true, true, true, 28, 2 }, { true, true, false, 26, 1 }, { true, false, false, 24, 1 }, { false, false, false, 31, 1 } };
    for (const auto &k : cases) {
        const uint32_t n0 = buildWmiPeerAssocCmd(plain, sizeof(plain), 0, bssid, 5, 0x431, k.is5, true, true, k.vht, false, true, k.h160, 0x3ff4, &he);
        const uint32_t n1 = buildWmiPeerAssocCmd(with, sizeof(with), 0, bssid, 5, 0x431, k.is5, true, true, k.vht, false, true, k.h160, 0x3ff4, &he,
                                                 kWmiAuthWpa2Psk, &eht);
        assert(n1 == n0 + 12 * k.rates);
        assert(rd(with, 0x3c) == k.mode && rd(plain, 0x3c) == (k.is5 ? (k.h160 ? 20u : k.vht ? 18u : 16u) : 21u));
        assert(rd(with, 0xb0) == 1 && rd(plain, 0xb0) == 0 && rd(with, 0xb4) == 0xffffffff);
        assert(rd(with, 0xb8) == eht.macCap && rd(with, 0xbc) == 0 && rd(with, 0xc0) == eht.phyCap[0] && rd(with, 0xc4) == eht.phyCap[1] &&
               rd(with, 0xc8) == eht.phyCap[2] && rd(with, 0xcc) == eht.ops);
        assert(rd(with, 0xd0) == 1 && rd(with, 0xd4) == 7 && rd(with, 0xd8) == 0xa0a0a0a0 && rd(with, 0xf4) == 0xb0b0b0b0);
        // Outside the mode, the 802.11be words and the rate array nothing may differ
        for (uint32_t i = 0; i < 0x118; i += 4) if (i != 0x3c && (i < 0xb0 || i > 0xf4 || i == 0xb4)) assert(rd(with, i) == rd(plain, i));
        const uint32_t arr = n0 - 12; // EHT rates, partner links, link mapping: three empty arrays without it
        assert(std::memcmp(with + 0x118, plain + 0x118, arr - 0x118) == 0);
        assert(rd(plain, arr) == 0x00120000 && rd(with, arr) == (0x00120000u | (12 * k.rates)));
        for (uint32_t i = 0; i < k.rates; ++i) {
            const uint32_t at = arr + 4 + 12 * i;
            assert(rd(with, at) == 0x03c40008 && rd(with, at + 4) == eht.rxMcs[i] && rd(with, at + 8) == eht.txMcs[i]);
        }
        assert(rd(with, n1 - 8) == 0x00120000 && rd(with, n1 - 4) == 0x00120000);
        assert(buildWmiPeerAssocCmd(with, n1 - 1, 0, bssid, 5, 0x431, k.is5, true, true, k.vht, false, true, k.h160, 0x3ff4, &he, kWmiAuthWpa2Psk, &eht) == 0);
        // Without 802.11ax there is no 802.11be
        const uint32_t v = buildWmiPeerAssocCmd(with, sizeof(with), 0, bssid, 5, 0x431, k.is5, true, true, k.vht, false, false, false, 0, nullptr,
                                                kWmiAuthWpa2Psk, &eht);
        assert(v && rd(with, 0xb0) == 0 && rd(with, 0x3c) < 16);
    }
    uint8_t start[0xc0];
    static const uint8_t ssid[4] = { 't', 'e', 's', 't' };
    buildWmiVdevStartCmd(start, 0, 5220, kWmiPhyMode11beEht160, ssid, 4, 100, 0, 5210, 5250, 0x3ff4);
    assert(rd(start, 0x54) == 0x3ff4 && rd(start, 0x6c) == 0 && rd(start, 0x70) == 0xffffffff);
    assert(rd(start, 0x90) == 5220 && rd(start, 0x94) == 5210 && rd(start, 0x98) == 5250);
    assert((rd(start, 0x9c) & 0x3f) == 28 && (rd(start, 0x9c) & ~0x3fu) == ((1u << 11) | (1u << 12) | (1u << 17)));
    buildWmiVdevStartCmd(start, 0, 2437, kWmiPhyMode11beEht20, ssid, 4);
    assert((rd(start, 0x9c) & 0x3f) == 31); // the firmware stops with an assertion on a 5 GHz mode here
    const uint32_t freqs[3] = { 2412, 5180, 5260 };
    uint8_t l0[256], l1[256];
    const uint32_t len = buildWmiScanChanListCmd(l0, sizeof(l0), freqs, 3);
    assert(len == buildWmiScanChanListCmd(l1, sizeof(l1), freqs, 3, 0, false, true));
    for (uint32_t i = 0; i < len; i += 4) {
        const bool flags = i >= 0x14 && (i - 0x14) % 28 == 0x10;
        assert(rd(l1, i) == (rd(l0, i) | (flags ? 1u << 21 : 0u)));
    }

    // Association request: the element stands before the vendor elements, everything else stays
    uint8_t element160[24];
    const uint32_t en = buildEhtCapElement(element160, sizeof(element160), own, true);
    uint8_t a0[384], a1[384];
    auto request = [&](uint8_t *out, uint32_t cap, bool he11ax, const uint8_t *e, uint32_t n) {
        return opd2515_wpa2::buildAssocReqFrame(out, cap, mac, bssid, ssid, 4, true, true, 7, 4, true, 2, false, false, he11ax, he11ax,
                                                false, 2, 0xffff, e, n);
    };
    const uint32_t n0 = request(a0, sizeof(a0), true, nullptr, 0), n1 = request(a1, sizeof(a1), true, element160, en);
    assert(n1 == n0 + en);
    const uint32_t at = n0 - 9; // the WMM element is last
    assert(a0[at] == 0xdd && std::memcmp(a0, a1, at) == 0 && std::memcmp(a1 + at, element160, en) == 0 && std::memcmp(a1 + at + en, a0 + at, 9) == 0);
    assert(request(a1, sizeof(a1), false, element160, en) == request(a0, sizeof(a0), false, nullptr, 0));
    assert(request(a1, 224 + en - 1, true, element160, en) == 0 && request(a1, 224 + en, true, element160, en) == n1);
    EhtApInfo self = parse(Bytes(a1 + 28, a1 + n1));
    assert(self.caps.valid && self.caps.has160 && !self.truncated && self.badElements == 0);
}

// Digests of all builder outputs over a grid of arguments, taken from the revision before 802.11be was added:
// with the switch off each byte that goes to the firmware or on the air is the same as before.
#include "wifi_eht_golden.h"
static void testUnchangedWhenOff() {
    const GoldenDigests d = goldenDigests();
    if (d.start != kGoldenStart || d.assoc != kGoldenAssoc || d.request != kGoldenRequest || d.channels != kGoldenChannels) {
        std::fprintf(stderr, "digests %016llx %016llx %016llx %016llx\n", (unsigned long long)d.start, (unsigned long long)d.assoc,
                     (unsigned long long)d.request, (unsigned long long)d.channels);
        assert(false);
    }
}

int main() {
    testRouterOffer();
    testCapabilityLengths();
    testOrderAndDuplicates();
    testOperation();
    testMultiLink();
    testSecurityElements();
    testVhtWidth();
    testHostileFrames();
    testChipCaps();
    testDecision();
    testCapabilityElement();
    testPeer();
    testRates();
    testRefusals();
    testTries();
    testUptime();
    testAnswer();
    testCommands();
    testUnchangedWhenOff();
    std::printf("PASS: Wi-Fi 7 station codecs\n");
    return 0;
}
