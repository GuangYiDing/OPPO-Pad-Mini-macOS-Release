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

} // namespace opd2515_eht
