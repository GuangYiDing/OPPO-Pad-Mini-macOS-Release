// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) Wi-Fi 7 (802.11be, EHT) codecs for the station.
//
// Reads what an access point offers (EHT Capabilities, EHT Operation, Multi-Link, security),
// reads what the chip can do (WMI_SERVICE_READY_EXT2), decides if a join may use EHT, and
// builds the pieces the join needs. One link only: no Multi-Link element is ever sent.
//
// Everything parsed here comes from the air or the firmware: each length is checked before use,
// and nothing returned by the parsers contains a MAC address or a network name.
// Bit numbers: IEEE 802.11be-2024 9.4.2.321 (operation), 9.4.2.322 (multi-link), 9.4.2.323 (capabilities).
// Shared by the kernel driver (Opd2515Wifi.cpp) and tests/wifi_eht_host_test.cpp.
#pragma once

#include "Opd2515WifiProto.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_eht {

using opd2515_wmi::rdLe16;
using opd2515_wmi::rdLe32;
using opd2515_wmi::wrLe32;

// ---- Element identifiers ----
constexpr uint8_t kIeRsn       = 48u;
constexpr uint8_t kIeExtCaps   = 127u;
constexpr uint8_t kIeVhtOp     = 192u;
constexpr uint8_t kIeVendor    = 221u;
constexpr uint8_t kIeRsnxe     = 244u;
constexpr uint8_t kIeExtension = 255u;
constexpr uint8_t kExtHeCap    = 35u;
constexpr uint8_t kExtEhtOp    = 106u;
constexpr uint8_t kExtMultiLink= 107u;
constexpr uint8_t kExtEhtCap   = 108u;

// ---- HE PHY capabilities, byte 0: supported channel widths ----
constexpr uint8_t kHeWidth40In2g   = 0x02u;
constexpr uint8_t kHeWidth80In5g   = 0x04u;
constexpr uint8_t kHeWidth160In5g  = 0x08u;
constexpr uint8_t kHeWidths5g      = 0x1cu; // B2 40/80, B3 160, B4 80+80 MHz

// ---- EHT PHY capabilities: 72 bits kept as three little-endian words ----
constexpr uint32_t kPhy0Mhz320       = 1u << 1;
constexpr uint32_t kPhy0SuBeamformer = 1u << 5;
constexpr uint32_t kPhy0SuBeamformee = 1u << 6;
constexpr uint32_t kPhy0BfeeSs160    = 7u << 10;
constexpr uint32_t kPhy0BfeeSs320    = 7u << 13;
constexpr uint32_t kPhy0SoundingDims = 0x1ffu << 16; // <=80, 160, 320 MHz: beamformer only
constexpr uint32_t kPhy1PpePresent   = 1u << 11;     // B43
constexpr uint32_t kPhy1PaddingShift = 12u;          // B44..B45 common nominal packet padding
constexpr uint32_t kPhy1Mcs15        = 0xfu << 19;   // B51..B54
constexpr uint32_t kPhy1Dup6g        = 1u << 23;     // B55
constexpr uint32_t kPhy1UlMuNonOfdma = 7u << 25;     // B57..B59
constexpr uint32_t kPhy1MuBeamformer = 7u << 28;     // B60..B62

// ---- Ciphers and key management of the RSN element, as bit masks by suite number ----
constexpr uint32_t suiteBit(uint8_t suite) { return suite < 32u ? 1u << suite : 0u; }
constexpr uint8_t kCipherTkip = 2u, kCipherCcmp = 4u, kCipherGcmp256 = 9u;
constexpr uint8_t kAkmSae = 8u, kAkmSaeExt = 24u;

enum : uint8_t {
    kRsnoWifi6 = 0x01u, // RSN Element Override
    kRsnoWifi7 = 0x02u, // RSN Element Override 2
    kRsnoRsnxe = 0x04u,
};

struct EhtPpet {
    bool     present;
    uint8_t  nssM1;
    uint8_t  ruMask;
    uint32_t ppet[8];   // 6 bits (PPETmax, PPET8) for each resource-unit size, one word per stream count
};

struct EhtCaps {
    bool     valid;
    uint16_t mac;
    uint32_t phy[3];
    uint8_t  nMcs20;     // 4 when the map of a 20 MHz-only station is present
    uint8_t  mcs20[4];   // MCS 0-7, 8-9, 10-11, 12-13: low nibble = receive streams, high = transmit
    bool     has80, has160, has320;
    uint8_t  mcs80[3];   // MCS 0-9, 10-11, 12-13
    uint8_t  mcs160[3];
    uint8_t  mcs320[3];
    EhtPpet  ppet;
};

struct EhtApInfo {
    bool     truncated;      // the last element runs past the end of the cached frame
    uint8_t  badElements;    // EHT or Multi-Link elements dropped as malformed
    bool     hasHe;
    uint8_t  heWidths;       // HE PHY capabilities byte 0, only the bits of this band
    uint16_t vhtWidthMhz;    // 0 = no VHT Operation

    EhtCaps  caps;
    bool     hasOp;
    uint8_t  opParams;
    uint8_t  basicMcs[4];
    uint16_t opWidthMhz;     // 0 = the operation element carries no width of its own
    uint8_t  opCcfs0, opCcfs1;
    uint16_t disabledSubch;  // 1 bit for each 20 MHz that is punctured

    bool     hasMl;
    uint8_t  mlLinkId;       // 0xff = not told
    uint8_t  mlLinks;        // simultaneous links the AP supports (0 = not told)
    uint8_t  mlProfiles;

    bool     hasRsn;
    uint8_t  groupCipher;
    uint8_t  groupMgmtCipher; // 0 = not told
    uint32_t pairwise;        // suiteBit()
    uint32_t akms;
    bool     mfpc, mfpr;
    bool     h2e;
    bool     beaconProtection;
    uint8_t  rsnOverride;     // kRsno*
};

inline uint32_t popcount5(uint32_t v) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < 5u; ++i) n += (v >> i) & 1u;
    return n;
}

// PPE thresholds: 4 bits NSS-1, 5 bits resource-unit mask, then 6 bits per stream count and unit. Bytes used, 0 = cut off.
inline uint32_t parsePpet(const uint8_t *p, uint32_t len, EhtPpet *out) {
    if (len < 2u) return 0u;
    const uint32_t hdr = rdLe16(p);
    const uint32_t nss = (hdr & 0xfu) + 1u;
    const uint32_t ruMask = (hdr >> 4) & 0x1fu;
    const uint32_t need = (9u + nss * popcount5(ruMask) * 6u + 7u) / 8u;
    if (need > len) return 0u;
    out->present = true;
    out->nssM1 = static_cast<uint8_t>(nss - 1u);
    out->ruMask = static_cast<uint8_t>(ruMask);
    uint32_t bit = 9u;
    for (uint32_t s = 0u; s < nss; ++s) {
        for (uint32_t ru = 0u; ru < 5u; ++ru) {
            if ((ruMask & (1u << ru)) == 0u) continue;
            uint32_t v = 0u;
            for (uint32_t i = 0u; i < 6u; ++i, ++bit) v |= static_cast<uint32_t>((p[bit / 8u] >> (bit % 8u)) & 1u) << i;
            if (s < 8u) out->ppet[s] |= v << (ru * 6u);
        }
    }
    return need;
}

// EHT Capabilities without the extension identifier. heWidths decides which stream maps follow; fromAp: no 20 MHz-only map.
inline bool parseEhtCaps(const uint8_t *b, uint32_t len, uint8_t heWidths, bool fromAp, EhtCaps *out) {
    EhtCaps c = {};
    if (len < 11u) return false;
    c.mac = rdLe16(b);
    c.phy[0] = rdLe32(b + 2u);
    c.phy[1] = rdLe32(b + 6u);
    c.phy[2] = b[10];
    uint32_t p = 11u;
    auto take = [&](uint8_t *dst, uint32_t n) -> bool {
        if (n > len - p) return false;
        memcpy(dst, b + p, n);
        p += n;
        return true;
    };
    if (!fromAp && heWidths == 0u && (c.phy[0] & kPhy0Mhz320) == 0u) {
        c.nMcs20 = 4u;
        if (!take(c.mcs20, 4u)) return false;
    } else {
        c.has160 = (heWidths & kHeWidth160In5g) != 0u;
        c.has320 = (c.phy[0] & kPhy0Mhz320) != 0u && (heWidths & kHeWidth40In2g) == 0u; // reserved on 2.4 GHz
        c.has80 = (heWidths & (kHeWidth40In2g | kHeWidth80In5g)) != 0u || (!c.has160 && !c.has320);
        if (c.has80 && !take(c.mcs80, 3u)) return false;
        if (c.has160 && !take(c.mcs160, 3u)) return false;
        if (c.has320 && !take(c.mcs320, 3u)) return false;
    }
    if ((c.phy[1] & kPhy1PpePresent) != 0u && parsePpet(b + p, len - p, &c.ppet) == 0u) return false;
    c.valid = true;
    *out = c;
    return true;
}

inline bool parseEhtOperation(const uint8_t *b, uint32_t len, EhtApInfo *out) {
    if (len < 5u) return false;
    const uint8_t params = b[0];
    uint16_t width = 0u, disabled = 0u;
    uint8_t ccfs0 = 0u, ccfs1 = 0u;
    if (params & 0x01u) {
        if (len < 8u) return false;
        static const uint16_t kWidths[8] = { 20u, 40u, 80u, 160u, 320u, 0u, 0u, 0u };
        width = kWidths[b[5] & 7u];
        if (width == 0u) return false;
        ccfs0 = b[6];
        ccfs1 = b[7];
        if (params & 0x02u) {
            if (len < 10u) return false;
            disabled = rdLe16(b + 8u);
        }
    }
    out->hasOp = true;
    out->opParams = params;
    memcpy(out->basicMcs, b + 1u, 4u);
    out->opWidthMhz = width;
    out->opCcfs0 = ccfs0;
    out->opCcfs1 = ccfs1;
    out->disabledSubch = disabled;
    return true;
}

// Basic Multi-Link element (type 0). Other types are ignored, they are no offer.
inline bool parseMultiLink(const uint8_t *b, uint32_t len, EhtApInfo *out) {
    if (len < 2u) return false;
    const uint32_t control = rdLe16(b);
    if ((control & 7u) != 0u) return true;
    if (len < 3u) return false;
    const uint32_t commonLen = b[2];  // counts itself
    if (commonLen < 7u || commonLen > len - 2u) return false;
    const uint32_t commonEnd = 2u + commonLen;
    uint32_t p = 3u + 6u;             // length, MLD address (not kept)
    uint8_t linkId = 0xffu, links = 0u;
    auto skip = [&](uint32_t bit, uint32_t n, uint32_t *at) -> bool {
        *at = 0u;
        if ((control & bit) == 0u) return true;
        if (n > commonEnd - p) return false;
        *at = p;
        p += n;
        return true;
    };
    uint32_t at = 0u;
    if (!skip(0x0010u, 1u, &at)) return false;
    if (at) linkId = b[at] & 0x0fu;
    if (!skip(0x0020u, 1u, &at)) return false;  // BSS parameters change count
    if (!skip(0x0040u, 2u, &at)) return false;  // medium synchronisation delay
    if (!skip(0x0080u, 2u, &at)) return false;  // EML capabilities
    if (!skip(0x0100u, 2u, &at)) return false;  // MLD capabilities and operations
    if (at) links = static_cast<uint8_t>((b[at] & 0x0fu) + 1u);
    uint8_t profiles = 0u;
    for (uint32_t o = commonEnd; o + 2u <= len; o += 2u + b[o + 1u]) {
        if (b[o] == 0u && profiles < 0xffu) ++profiles;
    }
    out->hasMl = true;
    out->mlLinkId = linkId;
    out->mlLinks = links;
    out->mlProfiles = profiles;
    return true;
}

inline void parseRsn(const uint8_t *b, uint32_t len, EhtApInfo *out) {
    static const uint8_t kOui[3] = { 0x00u, 0x0fu, 0xacu };
    if (len < 6u || rdLe16(b) != 1u) return;
    out->hasRsn = true;
    if (memcmp(b + 2u, kOui, 3u) == 0) out->groupCipher = b[5];
    uint32_t p = 6u;
    for (uint32_t list = 0u; list < 2u; ++list) {
        if (len - p < 2u) return;
        const uint32_t n = rdLe16(b + p);
        p += 2u;
        if (n > (len - p) / 4u) return;
        for (uint32_t i = 0u; i < n; ++i, p += 4u) {
            if (memcmp(b + p, kOui, 3u) != 0) continue;
            if (list == 0u) out->pairwise |= suiteBit(b[p + 3u]);
            else out->akms |= suiteBit(b[p + 3u]);
        }
    }
    if (len - p < 2u) return;
    const uint32_t caps = rdLe16(b + p);
    p += 2u;
    out->mfpr = (caps & 0x0040u) != 0u;
    out->mfpc = (caps & 0x0080u) != 0u;
    if (len - p < 2u) return;
    const uint32_t pmkids = rdLe16(b + p);
    p += 2u;
    if (pmkids > (len - p) / 16u) return;
    p += pmkids * 16u;
    if (len - p >= 4u && memcmp(b + p, kOui, 3u) == 0) out->groupMgmtCipher = b[p + 3u];
}

// All elements of a beacon or probe response. The first of several equal elements counts.
inline void parseEhtAp(const uint8_t *ies, uint32_t ieLen, bool is5g, EhtApInfo *out) {
    memset(out, 0, sizeof(*out));
    out->mlLinkId = 0xffu;
    if (!ies) return;
    const uint8_t *cap = nullptr;
    uint32_t capLen = 0u;
    uint32_t o = 0u;
    while (ieLen - o >= 2u) {
        const uint8_t id = ies[o];
        const uint32_t len = ies[o + 1u];
        const uint8_t *b = ies + o + 2u;
        if (len > ieLen - o - 2u) { out->truncated = true; break; }
        o += 2u + len;
        if (id == kIeRsn) {
            if (!out->hasRsn) parseRsn(b, len, out);
        } else if (id == kIeExtCaps) {
            if (len > 10u && (b[10] & 0x10u) != 0u) out->beaconProtection = true; // bit 84
        } else if (id == kIeVhtOp && len >= 3u) {
            // Width 1 with a second segment 8 channels away is 160 MHz
            const int gap = static_cast<int>(b[2]) - static_cast<int>(b[1]);
            const bool wide = b[0] == 2u || (b[0] == 1u && b[2] != 0u && (gap == 8 || gap == -8));
            out->vhtWidthMhz = b[0] == 0u ? 20u : (wide ? 160u : 80u);
        } else if (id == kIeRsnxe && len >= 1u) {
            if (b[0] & 0x20u) out->h2e = true;
        } else if (id == kIeVendor && len >= 4u && b[0] == 0x50u && b[1] == 0x6fu && b[2] == 0x9au) {
            if (b[3] == 0x29u) out->rsnOverride |= kRsnoWifi6;
            if (b[3] == 0x2au) out->rsnOverride |= kRsnoWifi7;
            if (b[3] == 0x2bu) out->rsnOverride |= kRsnoRsnxe;
        } else if (id == kIeExtension && len >= 1u) {
            const uint8_t *e = b + 1u;
            const uint32_t eLen = len - 1u;
            if (b[0] == kExtHeCap && eLen >= 17u && !out->hasHe) {
                out->hasHe = true;
                out->heWidths = e[6] & (is5g ? kHeWidths5g : kHeWidth40In2g); // the other band's bits are reserved
            } else if (b[0] == kExtEhtCap && !cap) {
                cap = e;
                capLen = eLen;
            } else if (b[0] == kExtEhtOp && !out->hasOp) {
                if (!parseEhtOperation(e, eLen, out) && out->badElements < 0xffu) ++out->badElements;
            } else if (b[0] == kExtMultiLink && !out->hasMl) {
                if (!parseMultiLink(e, eLen, out) && out->badElements < 0xffu) ++out->badElements;
            }
        }
    }
    if (ieLen - o == 1u) out->truncated = true;
    // The stream maps depend on the HE element, wherever it stands
    if (cap && !parseEhtCaps(cap, capLen, out->heWidths, true, &out->caps) && out->badElements < 0xffu) ++out->badElements;
}

// The elements of an association response: 802.11be is agreed only if the access point says so there as well
inline bool answersEht(const uint8_t *ies, uint32_t ieLen) {
    uint32_t o = 0u;
    while (ieLen - o >= 2u) {
        const uint32_t len = ies[o + 1u];
        if (len > ieLen - o - 2u) return false;
        if (ies[o] == kIeExtension && len >= 1u + 2u + 9u && ies[o + 2u] == kExtEhtCap) return true;
        o += 2u + len;
    }
    return false;
}

// ---- The chip: WMI_SERVICE_READY_EXT2 (0x4022) ----
constexpr uint16_t kTlvMacPhyCapsExt    = 0x036fu; // WMI_MAC_PHY_CAPABILITIES_EXT
constexpr uint32_t kMacPhyCapsExtMinLen = 0xb0u;   // up to the 5 GHz stream maps, header included

struct EhtChip {
    uint8_t entries;    // WMI_MAC_PHY_CAPABILITIES_EXT seen
    uint8_t badTlvs;
    EhtCaps band2g;
    EhtCaps band5g;
};

inline bool anyBits(const uint8_t *p, uint32_t n) {
    uint8_t v = 0u;
    for (uint32_t i = 0u; i < n; ++i) v = static_cast<uint8_t>(v | p[i]);
    return v != 0u;
}

inline void readChipCaps(const uint8_t *e, bool is5g, EhtCaps *out) {
    const uint8_t *mac = e + (is5g ? 0x1cu : 0x14u);
    const uint8_t *phy = e + (is5g ? 0x38u : 0x2cu);
    const uint8_t *mcs = e + (is5g ? 0xa0u : 0x98u);
    if (out->valid || !anyBits(phy, 9u) || !anyBits(mcs + 4u, 3u)) return;
    out->mac = rdLe16(mac);
    out->phy[0] = rdLe32(phy);
    out->phy[1] = rdLe32(phy + 4u);
    out->phy[2] = phy[8];
    out->nMcs20 = 4u;
    memcpy(out->mcs20, mcs, 4u);
    out->has80 = true;
    memcpy(out->mcs80, mcs + 4u, 3u);
    if (is5g) {
        out->has160 = anyBits(mcs + 8u, 3u);
        memcpy(out->mcs160, mcs + 8u, 3u);
        out->has320 = anyBits(mcs + 12u, 3u);
        memcpy(out->mcs320, mcs + 12u, 3u);
    }
    out->valid = true;
}

// The first entry with EHT bits for a band counts; the hardware modes of this chip differ only in which radio they use.
inline void parseServiceReadyExt2(const uint8_t *tlvs, uint32_t len, EhtChip *out) {
    memset(out, 0, sizeof(*out));
    if (!tlvs) return;
    uint32_t o = 0u;
    while (len - o >= 4u) {
        const uint32_t hdr = rdLe32(tlvs + o);
        const uint32_t body = hdr & 0xffffu;
        o += 4u;
        if (body > len - o) { if (out->badTlvs < 0xffu) ++out->badTlvs; return; }
        if ((hdr >> 16) == opd2515_wmi::kTlvArrayStruc) {
            const uint8_t *a = tlvs + o;
            uint32_t p = 0u;
            while (body - p >= 4u) {
                const uint32_t eh = rdLe32(a + p);
                const uint32_t total = 4u + (eh & 0xffffu);
                if ((eh >> 16) != kTlvMacPhyCapsExt) break;
                if (total > body - p || total < kMacPhyCapsExtMinLen) { if (out->badTlvs < 0xffu) ++out->badTlvs; break; }
                if (out->entries < 0xffu) ++out->entries;
                readChipCaps(a + p, false, &out->band2g);
                readChipCaps(a + p, true, &out->band5g);
                p += total;
            }
        }
        const uint32_t step = (body + 3u) & ~3u;
        if (step > len - o) return;
        o += step;
    }
}

// ---- May this join use 802.11be? ----
enum EhtWhy : uint8_t {
    kEhtUse = 0,
    kEhtOff,         // the switch
    kEhtNoChip,      // the firmware reported nothing for this band
    kEhtNoHe,        // the join does not even use 802.11ax
    kEhtNotOffered,
    kEhtBadElement,  // offered, but the elements are damaged or one is missing
    kEhtRefused,     // it failed with this access point before
    kEhtWidth,       // narrower than the 802.11ax join would be
    kEhtPunctured,   // parts of the channel are left out: not supported here
    kEhtBasicRates,  // the network demands streams or rates we lack
    kEhtCipher,      // needs a cipher the software supplicant has not got, or still uses TKIP
    kEhtOverride,    // the network keeps its real security in RSN override elements, which we do not read
    kEhtNoPmf,       // WPA3 or enterprise without protected management frames
    kEhtNotTaken,    // the association was accepted, but without 802.11be
    kEhtWhyCount,
};

inline const char *ehtWhyText(uint8_t why) {
    static const char *const kText[kEhtWhyCount] = {
        "use", "switched off", "chip has none", "join without 11ax", "not offered", "damaged element", "refused before",
        "narrower than 11ax", "punctured channel", "basic rates", "cipher", "RSN override", "no PMF",
        "not in the answer",
    };
    return why < kEhtWhyCount ? kText[why] : "?";
}

struct EhtJoin {
    bool     enabled;
    bool     refused;
    bool     is5g;
    bool     he;
    uint16_t widthMhz;   // what the 802.11ax join would use: 20, 80 or 160
    bool     encrypted;
    bool     needsPmf;   // SAE or enterprise
    bool     pmf;
};

inline uint8_t low4(uint8_t v) { return static_cast<uint8_t>(v & 0x0fu); }
inline uint8_t high4(uint8_t v) { return static_cast<uint8_t>(v >> 4); }
inline uint8_t least(uint8_t a, uint8_t b) { return a < b ? a : b; }
constexpr uint8_t kMaxStreams = 2u;

// Security follows the stock driver's rule with this tablet's settings (wlan_cm_is_eht_allowed_for_current_security,
// oem_eht_mlo_crypto_bitmap=0x0003800F): open and WPA2 are allowed, WPA3 and enterprise with PMF only.
inline EhtWhy decideEht(const EhtJoin &j, const EhtApInfo &ap, const EhtChip &chip) {
    if (!j.enabled) return kEhtOff;
    const EhtCaps &own = j.is5g ? chip.band5g : chip.band2g;
    if (!own.valid) return kEhtNoChip;
    if (!j.he || !ap.hasHe) return kEhtNoHe;
    if (ap.badElements != 0u) return kEhtBadElement;
    if (!ap.caps.valid) return ap.hasOp ? kEhtBadElement : kEhtNotOffered;
    if (!ap.hasOp) return kEhtBadElement;
    if (j.refused) return kEhtRefused;
    if (ap.opWidthMhz != 0u && ap.opWidthMhz < j.widthMhz) return kEhtWidth;
    if (j.widthMhz == 160u && (!own.has160 || !ap.caps.has160)) return kEhtWidth;
    if (ap.disabledSubch != 0u) return kEhtPunctured;
    const uint8_t have[4] = { own.mcs80[0], own.mcs80[0], own.mcs80[1], own.mcs80[2] };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (low4(ap.basicMcs[i]) > least(low4(have[i]), kMaxStreams) ||
            high4(ap.basicMcs[i]) > least(high4(have[i]), kMaxStreams)) return kEhtBasicRates;
    }
    if (ap.rsnOverride != 0u) return kEhtOverride;
    if (j.encrypted && ((ap.pairwise & suiteBit(kCipherCcmp)) == 0u || ap.groupCipher != kCipherCcmp)) return kEhtCipher;
    if (j.needsPmf && !j.pmf) return kEhtNoPmf;
    return kEhtUse;
}

inline uint8_t clampStreams(uint8_t both) {
    return static_cast<uint8_t>(least(low4(both), kMaxStreams) | (least(high4(both), kMaxStreams) << 4));
}

// Our own EHT Capabilities element, header included. The stream maps fit the HE element of the same request
// (B2 on 5 GHz, plus B3 for 160 MHz; B1 on 2.4 GHz). Returns the length, 0 when it does not fit or there is nothing to say.
// Left out on purpose: every MAC feature (rTWT, SCS, TXOP sharing, EHT OM control need host support), 320 MHz,
// beamforming towards the access point, and our PPE thresholds; instead the longest padding (20 us) is asked for.
inline uint32_t buildEhtCapElement(uint8_t *out, uint32_t cap, const EhtCaps &own, bool width160) {
    const uint32_t body = 1u + 2u + 9u + 3u + (width160 ? 3u : 0u);
    if (!own.valid || cap < 2u + body || (width160 && !own.has160)) return 0u;
    uint32_t phy0 = own.phy[0] & ~(1u | kPhy0Mhz320 | kPhy0SuBeamformer | kPhy0BfeeSs320 | kPhy0SoundingDims); // B0 is reserved
    uint32_t phy1 = own.phy[1] & ~(kPhy1PpePresent | kPhy1Dup6g | kPhy1UlMuNonOfdma | kPhy1MuBeamformer | (1u << 22));
    if (!width160) {
        phy0 &= ~kPhy0BfeeSs160;
        phy1 &= ~(1u << 21); // MCS 15 in 160 MHz
    }
    phy1 |= 3u << kPhy1PaddingShift;
    out[0] = kIeExtension;
    out[1] = static_cast<uint8_t>(body);
    out[2] = kExtEhtCap;
    out[3] = 0u;
    out[4] = 0u;
    wrLe32(out + 5u, phy0);
    wrLe32(out + 9u, phy1);
    out[13] = static_cast<uint8_t>(own.phy[2] & 0x03u);
    uint32_t p = 14u;
    for (uint32_t i = 0u; i < 3u; ++i) out[p++] = clampStreams(own.mcs80[i]);
    if (width160) for (uint32_t i = 0u; i < 3u; ++i) out[p++] = clampStreams(own.mcs160[i]);
    return p;
}

inline uint32_t rateSet(const uint8_t map[3], const uint8_t own[3], bool peerReceives) {
    uint32_t v = 0u;
    static const uint8_t kFrom[4] = { 0u, 0u, 1u, 2u };
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint8_t a = map[kFrom[i]], b = own[kFrom[i]];
        const uint8_t n = peerReceives ? least(low4(a), high4(b)) : least(high4(a), low4(b));
        v |= static_cast<uint32_t>(least(n, kMaxStreams)) << (i * 4u);
    }
    return v;
}

// What the firmware is told about the access point in WMI_PEER_ASSOC
inline void fillPeerEht(const EhtApInfo &ap, const EhtCaps &own, opd2515_wmi::PeerEhtCap *out) {
    memset(out, 0, sizeof(*out));
    const bool bfee = (own.phy[0] & kPhy0SuBeamformee) != 0u;
    out->macCap = ap.caps.mac;
    // We never beamform, so its beamformee bit goes; it may beamform towards us only if we can answer its sounding
    out->phyCap[0] = ap.caps.phy[0] & ~(kPhy0Mhz320 | kPhy0SuBeamformee | (bfee ? 0u : kPhy0SuBeamformer));
    out->phyCap[1] = (ap.caps.phy[1] & ~(kPhy1Mcs15 | (bfee ? 0u : kPhy1MuBeamformer))) | (ap.caps.phy[1] & own.phy[1] & kPhy1Mcs15);
    out->phyCap[2] = ap.caps.phy[2];
    out->ops = ap.opParams;
    if (ap.caps.ppet.present) {
        out->ppetNssM1 = ap.caps.ppet.nssM1;
        out->ppetRuMask = ap.caps.ppet.ruMask;
        memcpy(out->ppet, ap.caps.ppet.ppet, sizeof(out->ppet));
    }
    out->rxMcs[0] = rateSet(ap.caps.mcs80, own.mcs80, true);
    out->txMcs[0] = rateSet(ap.caps.mcs80, own.mcs80, false);
    if (ap.caps.has160 && own.has160) {
        out->rxMcs[1] = rateSet(ap.caps.mcs160, own.mcs160, true);
        out->txMcs[1] = rateSet(ap.caps.mcs160, own.mcs160, false);
    }
}

// WMI_VDEV_PARAM_SET_EHT_MU_MODE as the stock driver sets it for a station
inline uint32_t ehtMuMode(const EhtCaps &own) {
    return 0x30u | ((own.phy[0] & kPhy0SuBeamformee) ? 0x05u : 0u);
}

// Highest transmit rate in 100 kbit/s: data tones * bits * streams / (12.8 us + 0.8 us)
inline uint32_t ehtMaxRate100k(uint32_t widthMhz, uint32_t mcsSet) {
    const uint32_t tones = widthMhz >= 160u ? 1960u : (widthMhz >= 80u ? 980u : (widthMhz >= 40u ? 468u : 234u));
    static const uint8_t kSixBits[4] = { 30u, 40u, 50u, 60u }; // 6 * coded bits per tone at MCS 7, 9, 11, 13
    uint32_t best = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t v = ((mcsSet >> (i * 4u)) & 0xfu) * kSixBits[i];
        if (v > best) best = v;
    }
    return tones * best * 100u / (6u * 136u);
}

// ---- A join with 802.11be has failed: what now? ----
enum EhtFail : uint8_t {
    kFailStart = 1,   // the firmware did not start the interface
    kFailAssoc,       // the association request was refused
    kFailPeer,        // the firmware did not take the peer
    kFailKeys,        // no keys: also what a wrong password looks like
    kFailCrash,       // the Wi-Fi processor crashed
    kFailLost,        // the link broke within kEhtTrialMs: counts from the second time in a row
    kFailOther,       // may have nothing to do with 802.11be: counts from the third time in a row
};
constexpr uint64_t kEhtTrialMs = 60000u;
constexpr uint16_t kNoAnswer = 0xfffeu;

enum EhtPhase : uint8_t { kPhaseEarly = 0, kPhaseSae, kPhaseAuth, kPhaseAssoc, kPhasePeer };
struct EhtFailure {
    bool     crashed;   // the Wi-Fi processor or one of its rings
    uint8_t  phase;
    uint16_t status;    // from the other side, or kNoAnswer
};
enum EhtNext : uint8_t { kEhtStop = 0, kEhtWithout };
struct EhtVerdict {
    EhtNext next;       // macOS hears that the join failed, or the same join again at once without 802.11be. Never more than these two tries.
    uint8_t refuse;     // an EhtFail to remember for this access point, 0 = none
};

inline EhtVerdict ehtJudge(const EhtFailure &f) {
    if (f.crashed) return { kEhtStop, kFailCrash };
    if (f.phase == kPhaseEarly) return { kEhtStop, 0u };                       // nothing of 802.11be was used yet
    // WPA3 and authentication frames do not mention 802.11be: silence or a refusal there means a wrong password, or an access point that is
    // busy or wants the station at another one of its network. macOS hears about it and looks around, as without 802.11be.
    if (f.phase == kPhaseSae || f.phase == kPhaseAuth) return { kEhtStop, kFailOther };
    if (f.phase == kPhasePeer) return { kEhtWithout, kFailPeer };
    if (f.status == kNoAnswer) return { kEhtWithout, kFailOther };
    // 17: full. 30: later, usual with protected management frames while the old session is still there. Most likely not about 802.11be.
    return { kEhtWithout, static_cast<uint8_t>(f.status == 17u || f.status == 30u ? 0u : kFailAssoc) };
}

// How long a link was up. Its end is told once, however many goodbyes the access point sends, and not at all when we end it early.
enum EhtEnd : uint8_t { kEndKnown = 0, kEndShort, kEndHeld };
struct EhtUptime {
    uint64_t sinceMs;   // 0 = no link, or its end is known
    void up(uint64_t nowMs) { sinceMs = nowMs != 0u ? nowMs : 1u; }
    EhtEnd ends(uint64_t nowMs) {
        const uint64_t since = sinceMs;
        sinceMs = 0u;
        return since == 0u ? kEndKnown : nowMs - since < kEhtTrialMs ? kEndShort : kEndHeld;
    }
};

// A passphrase to compare with the one before. Not printed anywhere.
inline uint32_t passTag(const char *pass, uint32_t len) {
    uint32_t v = 2166136261u;
    for (uint32_t i = 0u; i < len; ++i) v = (v ^ static_cast<uint8_t>(pass[i])) * 16777619u;
    return v;
}

// ---- Access points where 802.11be went wrong: for a day joins there are ordinary 802.11ax ones ----
struct EhtRefusals {
    struct Entry {
        bool     used;
        uint8_t  bssid[6];
        uint8_t  why;       // enough by itself; 0 = so far only counted
        uint8_t  lost;      // in a row
        uint8_t  other;     // in a row, with this passphrase
        uint16_t status;
        uint32_t pass;
        uint64_t atMs;
    };
    static constexpr uint32_t kMax = 8u;
    static constexpr uint64_t kKeepMs = 24u * 3600u * 1000u;
    Entry    entry[kMax];
    uint32_t next;
    uint32_t count[kFailOther + 1u];

    Entry *find(const uint8_t bssid[6], uint64_t nowMs) {
        for (Entry &e : entry) {
            if (e.used && nowMs - e.atMs >= kKeepMs) e.used = false;
            if (e.used && memcmp(e.bssid, bssid, 6u) == 0) return &e;
        }
        return nullptr;
    }
    bool refuses(const uint8_t bssid[6], uint32_t pass, uint64_t nowMs) {
        const Entry *e = find(bssid, nowMs);
        if (!e) return false;
        if (e->lost >= 2u || (e->other >= 3u && e->pass == pass)) return true;  // once may have been a walk out of the house
        return e->why != 0u && (e->why != kFailKeys || e->pass == pass);        // another passphrase: it was the passphrase
    }
    void add(const uint8_t bssid[6], uint8_t why, uint16_t status, uint32_t pass, uint64_t nowMs) {
        ++count[why];
        Entry *e = find(bssid, nowMs);
        if (!e) {
            for (Entry &free : entry) if (!free.used && !e) e = &free;
            if (!e) e = &entry[next++ % kMax];
            memset(e, 0, sizeof(*e));
            e->used = true;
            memcpy(e->bssid, bssid, 6u);
        } else if (e->pass != pass) {
            e->other = 0u;
            if (e->why == kFailKeys) e->why = 0u;
        }
        if (why == kFailLost) e->lost += e->lost < 255u ? 1u : 0u;
        else if (why == kFailOther) e->other += e->other < 255u ? 1u : 0u;
        else e->why = why;
        e->status = status;
        e->pass = pass;
        e->atMs = nowMs;
    }
    // Without 802.11be it failed as well, so 802.11be gets another chance. What the firmware itself said stays.
    void failedWithout(const uint8_t bssid[6], uint64_t nowMs) {
        Entry *e = find(bssid, nowMs);
        if (!e) return;
        e->lost = e->other = 0u;
        if (e->why == kFailAssoc || e->why == kFailKeys) e->why = 0u;
        e->used = e->why != 0u;
    }
    // A link with 802.11be is up
    void answered(const uint8_t bssid[6], uint64_t nowMs) {
        Entry *e = find(bssid, nowMs);
        if (!e) return;
        e->other = 0u;
        e->used = e->why != 0u || e->lost != 0u;
    }
    // It has held for kEhtTrialMs
    void held(const uint8_t bssid[6], uint64_t nowMs) {
        Entry *e = find(bssid, nowMs);
        if (!e) return;
        e->lost = 0u;
        e->used = e->why != 0u || e->other != 0u;
    }
    void clear() { memset(this, 0, sizeof(*this)); }
};

// The tries of one join of macOS
struct EhtAttempts {
    uint32_t pass;      // passTag()
    bool     without;   // the rest of it does without 802.11be
    uint8_t  noted;     // what the last failed try was put down as, an EhtFail or 0

    // A try has failed; `with`: it was one with 802.11be. True: the same join again at once, without.
    bool again(const EhtFailure &f, bool with, const uint8_t bssid[6], EhtRefusals *r, uint64_t nowMs) {
        noted = 0u;
        if (!with) {
            // Straight after a try with 802.11be this proves nothing: the access point may not have got over that one yet.
            if (!without && !f.crashed && f.phase != kPhaseEarly) r->failedWithout(bssid, nowMs);
            return false;
        }
        const EhtVerdict v = ehtJudge(f);
        noted = v.refuse;
        if (v.refuse != 0u) r->add(bssid, v.refuse, f.status, pass, nowMs);
        without = v.next == kEhtWithout;
        return without;
    }
};

} // namespace opd2515_eht
