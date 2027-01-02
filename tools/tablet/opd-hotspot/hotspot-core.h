// SPDX-License-Identifier: BSD-2-Clause-Patent
// hotspot-core.h: everything opd-hotspot decides, without a call to macOS: settings file, requests of the control centre, which network and which
// bridge, PF tunnel exit rules, and what to do next. opd-hotspot.c does it; tests/hotspot_host_test.cpp runs it against a small model of the tablet.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../board/opd2515/package/Opd2515HotspotProto.h"

#define HOT_PF_ANCHOR "com.apple/org.unixnu.opd-hotspot"

// ---- Small things ----

// Text ends with its last character here; a buffer that is too small gives an empty text.
static inline bool hotCopy(char *to, size_t size, const char *from, size_t len) {
    to[0] = 0;
    if (len >= size) return false;
    memcpy(to, from, len);
    to[len] = 0;
    return true;
}

static inline void hotHex(char *to, size_t size, const void *from, size_t len) {
    static const char digit[] = "0123456789abcdef";
    const uint8_t *p = (const uint8_t *)from;
    size_t at = 0;
    for (size_t i = 0; i < len && at + 2 < size; ++i) {
        to[at++] = digit[p[i] >> 4];
        to[at++] = digit[p[i] & 15];
    }
    to[at] = 0;
}

static inline int hotDigit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

// Bytes written, or -1: not hexadecimal, half a byte, or more than fits.
static inline int hotUnhex(void *to, size_t size, const char *from, size_t len) {
    if (len % 2 != 0 || len / 2 > size) return -1;
    for (size_t i = 0; i < len; i += 2) {
        const int hi = hotDigit(from[i]), lo = hotDigit(from[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        ((uint8_t *)to)[i / 2] = (uint8_t)(hi << 4 | lo);
    }
    return (int)(len / 2);
}

static inline bool hotNumber(const char *from, size_t len, long most, long *out) {
    long v = 0;
    if (len == 0 || len > 6) return false;
    for (size_t i = 0; i < len; ++i) {
        if (from[i] < '0' || from[i] > '9') return false;
        v = v * 10 + (from[i] - '0');
    }
    if (v > most) return false;
    *out = v;
    return true;
}

static inline bool hotU32(const char *from, size_t len, uint32_t *out) {
    if (len == 0 || len > 10) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (from[i] < '0' || from[i] > '9') return false;
        v = v * 10u + (uint64_t)(from[i] - '0');
    }
    if (v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static inline void hotWipe(void *buf, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

// ---- Validators ----

// 1 to 32 bytes of proper UTF-8 without control characters (RFC 3629: no surrogates, no longer form than needed), and not only spaces.
static inline bool hotNameOk(const uint8_t *s, size_t len) {
    if (!opdHotspotNameOk((uint32_t)len)) return false;
    bool seen = false;
    for (size_t i = 0; i < len;) {
        const uint8_t c = s[i];
        const size_t n = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : (c & 0xf0) == 0xe0 ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (n == 0 || n > len - i) return false;
        uint32_t v = n == 1 ? c : c & (0xffu >> (n + 1));
        for (size_t k = 1; k < n; ++k) {
            if ((s[i + k] & 0xc0) != 0x80) return false;
            v = v << 6 | (s[i + k] & 0x3f);
        }
        if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10ffff)) || (v >= 0xd800 && v <= 0xdfff)) return false;
        if (v < 0x20 || (v >= 0x7f && v < 0xa0)) return false;
        if (v != ' ') seen = true;
        i += n;
    }
    return seen;
}

// 0 = auto, 2.4 GHz ch 1..13 (2412..2472), 5 GHz UNII-1 (5180..5240) or UNII-3 (5745..5825). Rejects DFS, ch 14, out-of-band.
static inline bool hotChanOk(uint32_t mhz) {
    if (mhz == 0u) return true;
    if (mhz >= 2412u && mhz <= 2472u && (mhz - 2407u) % 5u == 0u) return true;
    if (mhz == 5180u || mhz == 5200u || mhz == 5220u || mhz == 5240u) return true;
    if (mhz == 5745u || mhz == 5765u || mhz == 5785u || mhz == 5805u || mhz == 5825u) return true;
    return false;
}

// "auto" or strict "enN" (1..3 ASCII digits, no leading zero except en0), rejecting en1 (OPD2515 USB-ECM management link).
static inline bool hotUplinkOk(const char *s, size_t len) {
    if (!s) return false;
    if (len == 4 && memcmp(s, "auto", 4) == 0) return true;
    if (len < 3 || len > 5 || s[0] != 'e' || s[1] != 'n') return false;
    for (size_t i = 2; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    if (len > 3 && s[2] == '0') return false;
    if (len == 3 && s[2] == '1') return false;
    return true;
}

// Strict virtual tunnel interface name: utun/ipsec/ppp + 1..4 ASCII digits, max 15 chars.
static inline bool hotTunnelIfOk(const char *s) {
    if (!s) return false;
    size_t plen = 0;
    if (strncmp(s, "utun", 4) == 0) plen = 4;
    else if (strncmp(s, "ipsec", 5) == 0) plen = 5;
    else if (strncmp(s, "ppp", 3) == 0) plen = 3;
    else return false;
    const size_t len = strlen(s);
    const size_t dlen = len - plen;
    if (len > 15 || dlen < 1 || dlen > 4) return false;
    for (size_t i = plen; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

// Strict bridge interface name: "bridge" + 1..4 ASCII digits only.
static inline bool hotBridgeIfOk(const char *s) {
    if (!s || strncmp(s, "bridge", 6) != 0) return false;
    const size_t len = strlen(s);
    const size_t dlen = len - 6;
    if (dlen < 1 || dlen > 4) return false;
    for (size_t i = 6; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

// Strict ULA /64 IPv6 prefix: starts with "fd" or "fc", valid IPv6 syntax (8 hextets without "::" or
// single "::" with <8 hextets), ends with "/64", max 48 chars.
static inline bool hotIpv6PrefixOk(const char *s) {
    if (!s) return false;
    const size_t len = strlen(s);
    if (len < 7 || len > 48) return false;
    if ((s[0] != 'f' && s[0] != 'F') || (s[1] != 'd' && s[1] != 'D' && s[1] != 'c' && s[1] != 'C')) return false;
    if (memcmp(s + len - 3, "/64", 3) != 0) return false;
    const size_t body = len - 3;
    bool hasDcolon = false;
    int groups = 0;
    size_t i = 0;
    while (i < body) {
        if (s[i] == ':') {
            if (i + 1 < body && s[i + 1] == ':') {
                if (i + 2 < body && s[i + 2] == ':') return false;   // ":::"
                if (hasDcolon) return false;
                hasDcolon = true;
                i += 2;
                continue;
            }
            if (i == 0 || i + 1 == body) return false;                // leading or trailing single ':'
            ++i;
            if (hotDigit(s[i]) < 0) return false;
        }
        int runHex = 0;
        while (i < body && hotDigit(s[i]) >= 0) {
            if (++runHex > 4) return false;
            ++i;
        }
        if (runHex == 0) return false;
        ++groups;
        if (i < body && s[i] != ':') return false;
    }
    return hasDcolon ? (groups >= 1 && groups < 8) : (groups == 8);
}

// Normalizes a /24 IPv4 subnet (whether .0 network or .1 host) to canonical network and .1 gateway.
static inline bool hotNormalizeIpv4Subnet(uint32_t addrHostOrder, uint32_t maskHostOrder, uint32_t *outNet, uint32_t *outGw) {
    if (outNet) *outNet = 0u;
    if (outGw) *outGw = 0u;
    if (addrHostOrder == 0u || maskHostOrder != 0xffffff00u) return false;
    const uint32_t net = addrHostOrder & maskHostOrder;
    if (net == 0u) return false;
    if (outNet) *outNet = net;
    if (outGw) *outGw = net + 1u;
    return true;
}

// Matches a PF root anchor directive at line start (after optional spaces/tabs), followed by
// whitespace and quoted anchorName. Prevents "scrub-anchor \"com.apple/*\"" from matching "anchor".
static inline bool hotPfRootHasAnchor(const char *rulesText, const char *directive, const char *anchorName) {
    if (!rulesText || !directive || !directive[0] || !anchorName || !anchorName[0]) return false;
    const size_t dlen = strlen(directive);
    const size_t alen = strlen(anchorName);
    for (const char *p = rulesText; *p;) {
        const char *end = strchr(p, '\n');
        const char *lineEnd = end ? end : p + strlen(p);
        const char *q = p;
        while (q < lineEnd && (*q == ' ' || *q == '\t')) ++q;
        if ((size_t)(lineEnd - q) > dlen && memcmp(q, directive, dlen) == 0 && (q[dlen] == ' ' || q[dlen] == '\t')) {
            q += dlen;
            while (q < lineEnd && (*q == ' ' || *q == '\t')) ++q;
            if ((size_t)(lineEnd - q) >= alen + 2 && q[0] == '"' && memcmp(q + 1, anchorName, alen) == 0 && q[1 + alen] == '"') {
                const char *after = q + 2 + alen;
                if (after == lineEnd || *after == ' ' || *after == '\t' || *after == '\r' || *after == '#') return true;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return false;
}

// A first passphrase from random numbers: twelve characters that nobody mixes up (no 0 o 1 l i), about 59 bits.
enum { HOT_FIRST_PASS = 12 };
static const char hotAlphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";

// ---- Settings, readable by root only ----

typedef struct {
    uint8_t  name[OPD_HOTSPOT_NAME_MAX];
    uint8_t  nameLen;
    char     pass[OPD_HOTSPOT_PASS_MAX + 1];
    uint8_t  passLen;
    bool     keep;        // on again after a restart of the tablet, if it was on
    int      idleMin;     // off after so many minutes without a client, 0 = never
    bool     on;          // the switch as it was left
    char     boot[40];    // in which run of the system: kern.bootsessionuuid
    uint32_t chan;        // 0 = auto, or non-DFS MHz
    char     uplink[16];  // "" = auto, or strict enN excluding en1
    bool     ipv6;        // IPv6 NAT66 + RA (default true)
    bool     tunnel;         // transparent tunnel exit via PF anchor (default false)
    uint32_t credGen;     // monotonic counter bumped whenever name or pass changes
} HotConf;
enum { HOT_IDLE_STOCK = 10, HOT_IDLE_MOST = 240, HOT_TEXT = 1024 };

static inline void hotConfStock(HotConf *c) {
    static const char name[] = "OPPO Pad mini";
    memset(c, 0, sizeof(*c));
    memcpy(c->name, name, sizeof(name) - 1);
    c->nameLen = sizeof(name) - 1;
    c->idleMin = HOT_IDLE_STOCK;
    c->ipv6 = true;
    c->tunnel = false;
}

static inline bool hotConfOk(const HotConf *c) { return hotNameOk(c->name, c->nameLen) && opdHotspotPassOk(c->pass, c->passLen) != 0; }

// One "key value" per line; name and passphrase as hexadecimal numbers, so that nothing in them needs a quote.
static inline size_t hotConfWrite(const HotConf *c, char *text, size_t size) {
    char name[2 * OPD_HOTSPOT_NAME_MAX + 1], pass[2 * OPD_HOTSPOT_PASS_MAX + 1];
    hotHex(name, sizeof(name), c->name, c->nameLen);
    hotHex(pass, sizeof(pass), c->pass, c->passLen);
    const char *const uplink = c->uplink[0] ? c->uplink : "auto";
    const int n = snprintf(text, size, "name %s\npass %s\nkeep %d\nidle %d\non %d\nboot %s\nchan %u\nuplink %s\nipv6 %d\ntunnel %d\ncred %u\n",
                           name, pass, c->keep, c->idleMin, c->on, c->boot, c->chan, uplink, c->ipv6 ? 1 : 0, c->tunnel ? 1 : 0, c->credGen);
    hotWipe(pass, sizeof(pass));
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

// What is missing or wrong keeps its stock value; a passphrase that is missing stays empty, and hotConfOk says so.
static inline void hotConfRead(const char *text, HotConf *c) {
    hotConfStock(c);
    for (const char *p = text; *p;) {
        const char *end = strchr(p, '\n');
        const size_t line = end ? (size_t)(end - p) : strlen(p);
        const char *space = (const char *)memchr(p, ' ', line);
        if (space) {
            const char *v = space + 1;
            const size_t key = (size_t)(space - p), len = line - key - 1;
            uint8_t raw[OPD_HOTSPOT_PASS_MAX];
            long n = 0;
            uint32_t u = 0;
            if (key == 4 && memcmp(p, "name", 4) == 0) {
                const int got = hotUnhex(raw, OPD_HOTSPOT_NAME_MAX, v, len);
                if (got > 0 && hotNameOk(raw, (size_t)got)) { memset(c->name, 0, sizeof(c->name)); memcpy(c->name, raw, (size_t)got); c->nameLen = (uint8_t)got; }
            } else if (key == 4 && memcmp(p, "pass", 4) == 0) {
                const int got = hotUnhex(raw, sizeof(raw), v, len);
                if (got > 0 && opdHotspotPassOk((const char *)raw, (uint32_t)got)) { memset(c->pass, 0, sizeof(c->pass)); memcpy(c->pass, raw, (size_t)got); c->passLen = (uint8_t)got; }
                hotWipe(raw, sizeof(raw));
            } else if (key == 4 && memcmp(p, "keep", 4) == 0 && hotNumber(v, len, 1, &n)) {
                c->keep = n != 0;
            } else if (key == 4 && memcmp(p, "idle", 4) == 0 && hotNumber(v, len, HOT_IDLE_MOST, &n)) {
                c->idleMin = (int)n;
            } else if (key == 2 && memcmp(p, "on", 2) == 0 && hotNumber(v, len, 1, &n)) {
                c->on = n != 0;
            } else if (key == 4 && memcmp(p, "boot", 4) == 0) {
                (void)hotCopy(c->boot, sizeof(c->boot), v, len);
            } else if (key == 4 && memcmp(p, "chan", 4) == 0 && hotNumber(v, len, 65535, &n) && hotChanOk((uint32_t)n)) {
                c->chan = (uint32_t)n;
            } else if (key == 6 && memcmp(p, "uplink", 6) == 0 && hotUplinkOk(v, len)) {
                if (len == 4 && memcmp(v, "auto", 4) == 0) c->uplink[0] = 0;
                else (void)hotCopy(c->uplink, sizeof(c->uplink), v, len);
            } else if (key == 4 && memcmp(p, "ipv6", 4) == 0 && hotNumber(v, len, 1, &n)) {
                c->ipv6 = n != 0;
            } else if (key == 6 && memcmp(p, "tunnel", 6) == 0 && hotNumber(v, len, 1, &n)) {
                c->tunnel = n != 0;
            } else if (key == 4 && memcmp(p, "cred", 4) == 0 && hotU32(v, len, &u)) {
                c->credGen = u;
            }
        }
        if (!end) break;
        p = end + 1;
    }
}

// The service begins. In the run of the system where it was switched on it goes on: it was replaced, or it fell over. After a restart only if the
// user wants that.
static inline bool hotResumes(const HotConf *c, const char *boot) { return c->on && hotConfOk(c) && (c->keep || (boot[0] && strcmp(c->boot, boot) == 0)); }

// ---- Requests ----
// One line for one connection:
//   status | on | off | show | set name=<hex> pass=<hex> keep=<0|1> idle=<min> chan=<0|mhz> uplink=<auto|enN> ipv6=<0|1> tunnel=<0|1>

typedef enum { ASK_BAD, ASK_STATUS, ASK_ON, ASK_OFF, ASK_SHOW, ASK_SET } HotAskKind;
typedef struct {
    HotAskKind kind;
    bool    hasName, hasPass, hasKeep, hasIdle, hasChan, hasUplink, hasIpv6, hasTunnel;
    HotConf set;
    const char *wrong;        // request, name, pass, keep, idle, chan, uplink, ipv6, tunnel
} HotAsk;

static inline HotAsk hotAsk(const char *line, size_t len) {
    HotAsk a;
    memset(&a, 0, sizeof(a));
    a.wrong = "request";
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) --len;
    static const struct { const char *word; HotAskKind kind; } plain[] = { { "status", ASK_STATUS }, { "on", ASK_ON }, { "off", ASK_OFF }, { "show", ASK_SHOW } };
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); ++i) {
        if (len == strlen(plain[i].word) && memcmp(line, plain[i].word, len) == 0) { a.kind = plain[i].kind; a.wrong = NULL; return a; }
    }
    if (len < 4 || memcmp(line, "set ", 4) != 0) return a;
    for (size_t at = 4; at < len;) {
        size_t end = at;
        while (end < len && line[end] != ' ') ++end;
        const char *const w = line + at;
        const size_t n = end - at;
        const char *const eq = (const char *)memchr(w, '=', n);
        if (!eq || eq == w) return a;
        const size_t klen = (size_t)(eq - w);
        const char *const v = eq + 1;
        const size_t vlen = n - klen - 1;
        long number = 0;
        if (klen == 4 && memcmp(w, "name", 4) == 0 && !a.hasName) {
            const int got = hotUnhex(a.set.name, sizeof(a.set.name), v, vlen);
            if (got < 0 || !hotNameOk(a.set.name, (size_t)got)) { a.wrong = "name"; return a; }
            a.set.nameLen = (uint8_t)got;
            a.hasName = true;
        } else if (klen == 4 && memcmp(w, "pass", 4) == 0 && !a.hasPass) {
            const int got = hotUnhex(a.set.pass, OPD_HOTSPOT_PASS_MAX, v, vlen);
            if (got < 0 || !opdHotspotPassOk(a.set.pass, (uint32_t)got)) { a.wrong = "pass"; return a; }
            a.set.passLen = (uint8_t)got;
            a.hasPass = true;
        } else if (klen == 4 && memcmp(w, "keep", 4) == 0 && !a.hasKeep) {
            if (!hotNumber(v, vlen, 1, &number)) { a.wrong = "keep"; return a; }
            a.set.keep = number != 0;
            a.hasKeep = true;
        } else if (klen == 4 && memcmp(w, "idle", 4) == 0 && !a.hasIdle) {
            if (!hotNumber(v, vlen, HOT_IDLE_MOST, &number)) { a.wrong = "idle"; return a; }
            a.set.idleMin = (int)number;
            a.hasIdle = true;
        } else if (klen == 4 && memcmp(w, "chan", 4) == 0 && !a.hasChan) {
            if (!hotNumber(v, vlen, 65535, &number) || !hotChanOk((uint32_t)number)) { a.wrong = "chan"; return a; }
            a.set.chan = (uint32_t)number;
            a.hasChan = true;
        } else if (klen == 6 && memcmp(w, "uplink", 6) == 0 && !a.hasUplink) {
            if (!hotUplinkOk(v, vlen)) { a.wrong = "uplink"; return a; }
            if (vlen == 4 && memcmp(v, "auto", 4) == 0) a.set.uplink[0] = 0;
            else (void)hotCopy(a.set.uplink, sizeof(a.set.uplink), v, vlen);
            a.hasUplink = true;
        } else if (klen == 4 && memcmp(w, "ipv6", 4) == 0 && !a.hasIpv6) {
            if (!hotNumber(v, vlen, 1, &number)) { a.wrong = "ipv6"; return a; }
            a.set.ipv6 = number != 0;
            a.hasIpv6 = true;
        } else if (klen == 6 && memcmp(w, "tunnel", 6) == 0 && !a.hasTunnel) {
            if (!hotNumber(v, vlen, 1, &number)) { a.wrong = "tunnel"; return a; }
            a.set.tunnel = number != 0;
            a.hasTunnel = true;
        } else {
            return a;
        }
        if (end < len && end + 1 == len) return a;   // trailing space
        at = end < len ? end + 1 : end;
    }
    if (!a.hasName && !a.hasPass && !a.hasKeep && !a.hasIdle && !a.hasChan && !a.hasUplink && !a.hasIpv6 && !a.hasTunnel) return a;
    a.kind = ASK_SET;
    a.wrong = NULL;
    return a;
}

enum { HOT_RENEW_NONE = 0, HOT_RENEW_AP = 1, HOT_RENEW_SHARE = 2, HOT_RENEW_TUNNEL = 4 };

// Returns bitmask of what must be renewed while the hotspot is running.
static inline unsigned hotTake(HotConf *c, const HotAsk *a) {
    unsigned renew = HOT_RENEW_NONE;
    bool credChanged = false;
    char oldEff[sizeof(c->uplink)];
    (void)hotCopy(oldEff, sizeof(oldEff), c->tunnel ? "" : c->uplink, c->tunnel ? 0 : strlen(c->uplink));
    if (a->hasName && (a->set.nameLen != c->nameLen || memcmp(a->set.name, c->name, sizeof(c->name)) != 0)) {
        memcpy(c->name, a->set.name, sizeof(c->name));
        c->nameLen = a->set.nameLen;
        renew |= HOT_RENEW_AP;
        credChanged = true;
    }
    if (a->hasPass && (a->set.passLen != c->passLen || memcmp(a->set.pass, c->pass, sizeof(c->pass)) != 0)) {
        memcpy(c->pass, a->set.pass, sizeof(c->pass));
        c->passLen = a->set.passLen;
        renew |= HOT_RENEW_AP;
        credChanged = true;
    }
    if (credChanged) ++c->credGen;
    if (a->hasChan && a->set.chan != c->chan) {
        c->chan = a->set.chan;
        renew |= HOT_RENEW_AP;
    }
    if (a->hasKeep) c->keep = a->set.keep;
    if (a->hasIdle) c->idleMin = a->set.idleMin;
    if (a->hasUplink) {
        (void)hotCopy(c->uplink, sizeof(c->uplink), a->set.uplink, strlen(a->set.uplink));
    }
    if (a->hasIpv6 && a->set.ipv6 != c->ipv6) {
        c->ipv6 = a->set.ipv6;
        renew |= HOT_RENEW_SHARE;
    }
    if (a->hasTunnel && a->set.tunnel != c->tunnel) {
        c->tunnel = a->set.tunnel;
        renew |= HOT_RENEW_TUNNEL;
    }
    const char *const newEff = c->tunnel ? "" : c->uplink;
    if (strcmp(oldEff, newEff) != 0) renew |= HOT_RENEW_SHARE;
    return renew;
}

// Formats ZXing / Wi-Fi Alliance QR payload: WIFI:T:WPA;S:<escaped>;P:<escaped>;;
// Escapes '\', ';', ',', ':', '"' with '\'. Returns bytes written (> 0), or 0 on error/overflow.
static inline size_t hotWifiQr(char *out, size_t size, const uint8_t *name, size_t nameLen, const char *pass, size_t passLen) {
    if (!out || size == 0) return 0;
    out[0] = 0;
    if (!name || !pass || !hotNameOk(name, nameLen) || !opdHotspotPassOk(pass, (uint32_t)passLen)) return 0;
    static const char head[] = "WIFI:T:WPA;S:";
    static const char mid[] = ";P:";
    static const char tail[] = ";;";
    size_t pos = 0;
    if (sizeof(head) - 1 >= size) return 0;
    memcpy(out + pos, head, sizeof(head) - 1);
    pos += sizeof(head) - 1;
    for (size_t i = 0; i < nameLen; ++i) {
        const uint8_t ch = name[i];
        const bool esc = (ch == '\\' || ch == ';' || ch == ',' || ch == ':' || ch == '"');
        if (pos + (esc ? 2u : 1u) >= size) { out[0] = 0; return 0; }
        if (esc) out[pos++] = '\\';
        out[pos++] = (char)ch;
    }
    if (pos + sizeof(mid) - 1 >= size) { out[0] = 0; return 0; }
    memcpy(out + pos, mid, sizeof(mid) - 1);
    pos += sizeof(mid) - 1;
    for (size_t i = 0; i < passLen; ++i) {
        const char ch = pass[i];
        const bool esc = (ch == '\\' || ch == ';' || ch == ',' || ch == ':' || ch == '"');
        if (pos + (esc ? 2u : 1u) >= size) { out[0] = 0; return 0; }
        if (esc) out[pos++] = '\\';
        out[pos++] = ch;
    }
    if (pos + sizeof(tail) - 1 >= size) { out[0] = 0; return 0; }
    memcpy(out + pos, tail, sizeof(tail) - 1);
    pos += sizeof(tail) - 1;
    out[pos] = 0;
    return pos;
}

// Who may ask: root and administrators (group 80), as for the other settings of the tablet. The passphrase is shown to root and the control centre only.
// That keeps it out of the way of other programs, and it is no secret from an administrator: /Applications belongs to that group, so a program of an
// administrator can put itself at this path. The code signature would not help. The app is signed ad hoc where no identity is there, which anybody can do, and it runs without the
// hardened runtime, so a library can be loaded into the real one.
enum { HOT_ADMIN_GROUP = 80 };
#define HOT_CONTROL_CENTRE "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl"
static inline bool hotMayAsk(uint32_t uid, const uint32_t *groups, int n) {
    if (uid == 0) return true;
    for (int i = 0; i < n; ++i) if (groups[i] == HOT_ADMIN_GROUP) return true;
    return false;
}
static inline bool hotMaySee(uint32_t uid, const char *program) { return uid == 0 || strcmp(program, HOT_CONTROL_CENTRE) == 0; }

// Why a request is not done, as the word for the answer; NULL = do it. `leaving`: launchd has told the service to end, and it is taking everything down.
// Switched on now, the hotspot would come up again under a service that never ends; the next one, some seconds later, can do it.
static inline const char *hotRefuse(const HotAsk *a, bool maySee, bool leaving) {
    if (a->kind == ASK_BAD) return a->wrong;
    if (a->kind == ASK_SHOW && !maySee) return "rights";
    if (a->kind == ASK_ON && leaving) return "leaving";
    return NULL;
}

// ---- Which network, which bridge ----

typedef struct { uint32_t addr, mask; } HotNet;   // in the machine's byte order

static inline bool hotNetFree(const HotNet *used, int n, uint32_t net) {
    for (int k = 0; k < n; ++k) {
        const uint32_t both = (used[k].mask ? used[k].mask : 0xffffffffu) & 0xffffff00u;
        if (used[k].addr != 0 && ((used[k].addr ^ net) & both) == 0) return false;
    }
    return true;
}

static const uint8_t kHotNets[] = { 77, 78, 79, 137, 173, 211, 249 };

// The /24 network for the clients: the first one that no other interface has a part of. 0 = all are taken.
static inline uint32_t hotPickNet(const HotNet *used, int n) {
    for (size_t i = 0; i < sizeof(kHotNets); ++i) {
        const uint32_t net = (192u << 24) | (168u << 16) | ((uint32_t)kHotNets[i] << 8);
        if (hotNetFree(used, n, net)) return net;
    }
    return 0;
}

// Like hotPickNet, but reuses `preferred` if it is one of our /24 candidates and currently free.
static inline uint32_t hotPickNetPrefer(const HotNet *used, int n, uint32_t preferred) {
    for (size_t i = 0; i < sizeof(kHotNets); ++i) {
        const uint32_t net = (192u << 24) | (168u << 16) | ((uint32_t)kHotNets[i] << 8);
        if (net == preferred) {
            if (hotNetFree(used, n, net)) return net;
            break;
        }
    }
    return hotPickNet(used, n);
}

enum { HOT_BRIDGES = 16, HOT_MEMBERS = 16 };
typedef struct {
    char     name[16];
    uint32_t addr;                       // 0 = none
    int      members;
    bool     membersUnknown;             // BRIDGE_MEMBERS ioctl failed; callers must fail closed
    char     member[HOT_MEMBERS][16];
} HotBridge;

static inline bool hotHas(const HotBridge *b, const char *member) {
    for (int i = 0; i < b->members; ++i) if (strcmp(b->member[i], member) == 0) return true;
    return false;
}

// vmnet does not say which bridge it has made, and its number may be any: a virtual machine has bridges too. Ours has the address that we asked for
// and a vmenetN that was in no bridge before. -1 = not there (yet).
static inline int hotPickBridge(const HotBridge *before, int nBefore, const HotBridge *now, int nNow, uint32_t gateway) {
    for (int i = 0; i < nNow; ++i) {
        if (gateway == 0 || now[i].addr != gateway) continue;
        for (int m = 0; m < now[i].members; ++m) {
            if (strncmp(now[i].member[m], "vmenet", 6) != 0) continue;
            bool old = false;
            for (int k = 0; k < nBefore; ++k) old |= hotHas(&before[k], now[i].member[m]);
            if (!old) return i;
        }
    }
    return -1;
}

// ---- Virtual tunnel & PF anchor renderer ----

typedef enum { TUN_OFF = 0, TUN_ACTIVE, TUN_WAITING, TUN_UNAVAILABLE, TUN_ERROR } HotTunnelState;

static inline const char *hotTunnelStateWord(HotTunnelState s) {
    static const char *const w[] = { "off", "active", "waiting", "unavailable", "error" };
    return (unsigned)s <= (unsigned)TUN_ERROR ? w[s] : "off";
}

typedef struct {
    bool     active;
    char     ifname[16];
    uint32_t ifindex;
    uint32_t ipv4;       // host byte order
    bool     hasIpv6;
    uint8_t  ipv6[16];   // network byte order
    uint16_t mtu;
} HotTunnelTarget;

static inline bool hotTunnelSame(const HotTunnelTarget *a, const HotTunnelTarget *b) {
    if (a->active != b->active) return false;
    if (!a->active) return true;
    if (a->ifindex != b->ifindex || a->ipv4 != b->ipv4 || a->hasIpv6 != b->hasIpv6 || a->mtu != b->mtu) return false;
    if (strncmp(a->ifname, b->ifname, sizeof(a->ifname)) != 0) return false;
    if (a->hasIpv6 && memcmp(a->ipv6, b->ipv6, 16) != 0) return false;
    return true;
}

static inline uint16_t hotMss4(uint16_t mtu) {
    if (mtu == 0u) return 1460u;
    if (mtu <= 576u) return 536u;
    const uint32_t mss = (uint32_t)mtu - 40u;
    return (uint16_t)(mss > 1460u ? 1460u : mss);
}

static inline uint16_t hotMss6(uint16_t mtu) {
    if (mtu == 0u) return 1440u;
    if (mtu <= 1280u) return 1220u;
    const uint32_t mss = (uint32_t)mtu - 60u;
    return (uint16_t)(mss > 1440u ? 1440u : mss);
}

static inline void hotFormatIpv4(char out[16], uint32_t hostOrderIp) {
    (void)snprintf(out, 16, "%u.%u.%u.%u",
                   (hostOrderIp >> 24) & 0xffu, (hostOrderIp >> 16) & 0xffu,
                   (hostOrderIp >> 8) & 0xffu, hostOrderIp & 0xffu);
}

// Pure C RFC 5952 canonical IPv6 formatter (no OS headers).
static inline void hotFormatIpv6(char out[46], const uint8_t addr[16]) {
    uint16_t g[8];
    for (int i = 0; i < 8; ++i) g[i] = (uint16_t)(((uint16_t)addr[2 * i] << 8) | addr[2 * i + 1]);
    int bestStart = -1, bestLen = 0;
    for (int i = 0; i < 8;) {
        if (g[i] != 0) { ++i; continue; }
        int j = i;
        while (j < 8 && g[j] == 0) ++j;
        if (j - i >= 2 && j - i > bestLen) { bestStart = i; bestLen = j - i; }
        i = j;
    }
    size_t pos = 0;
    for (int i = 0; i < 8;) {
        if (i == bestStart) {
            out[pos++] = ':';
            out[pos++] = ':';
            i += bestLen;
            continue;
        }
        if (i > 0 && !(bestStart >= 0 && i == bestStart + bestLen)) out[pos++] = ':';
        const int n = snprintf(out + pos, 46 - pos, "%x", (unsigned)g[i]);
        if (n > 0) pos += (size_t)n;
        ++i;
    }
    out[pos] = 0;
}

// Validates prefixLen == 64 and non-zero/non-link-local/non-multicast/non-loopback ULA prefix on raw bytes,
// then masks host bits and formats canonical "<ipv6>/64".
static inline bool hotIpv6PrefixFormat(const uint8_t addr[16], uint8_t prefixLen, char out[64]) {
    if (!out) return false;
    out[0] = 0;
    if (!addr || prefixLen != 64u) return false;
    uint8_t anyPrefix = 0u;
    for (int i = 0; i < 8; ++i) anyPrefix |= addr[i];
    if (anyPrefix == 0u) return false;                                     // unspecified :: or loopback ::1
    if (addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u) return false;      // link-local fe80::/10
    if (addr[0] == 0xffu) return false;                                    // multicast ff00::/8
    if ((addr[0] & 0xfeu) != 0xfcu) return false;                          // require ULA fc00::/7
    uint8_t norm[16];
    memset(norm, 0, sizeof(norm));
    memcpy(norm, addr, 8);
    char ip6[46];
    hotFormatIpv6(ip6, norm);
    const int n = snprintf(out, 64, "%s/64", ip6);
    if (n <= 0 || n >= 64 || !hotIpv6PrefixOk(out)) {
        out[0] = 0;
        return false;
    }
    return true;
}

typedef struct {
    char         bridge[16];
    uint32_t     subnet4;
    uint32_t     gateway4;
    bool         ipv6Enabled;
    char         ipv6Prefix[64];
    bool         allowScrub;
    HotTunnelTarget tunnel;
} HotPfSpec;

static inline bool hotPfAppend(char *out, size_t size, size_t *pos, const char *line) {
    const size_t n = strlen(line);
    if (*pos + n >= size) { out[0] = 0; return false; }
    memcpy(out + *pos, line, n);
    *pos += n;
    out[*pos] = 0;
    return true;
}

static inline size_t hotPfRender(char *out, size_t size, const HotPfSpec *spec) {
    if (!out || size == 0 || !spec) return 0;
    out[0] = 0;
    if (!hotBridgeIfOk(spec->bridge) || spec->subnet4 == 0u || spec->gateway4 == 0u) return 0;
    if (spec->ipv6Prefix[0] && !hotIpv6PrefixOk(spec->ipv6Prefix)) return 0;
    const bool hasPfx6 = spec->ipv6Enabled && spec->ipv6Prefix[0] != 0;
    if (spec->tunnel.active && (!hotTunnelIfOk(spec->tunnel.ifname) || spec->tunnel.ipv4 == 0u)) return 0;
    if (spec->tunnel.active && hasPfx6 && spec->tunnel.hasIpv6) {
        uint8_t any = 0;
        for (int i = 0; i < 16; ++i) any |= spec->tunnel.ipv6[i];
        if (any == 0) return 0;
    }

    char sub4[16], gw4[16], line[256];
    hotFormatIpv4(sub4, spec->subnet4);
    hotFormatIpv4(gw4, spec->gateway4);
    size_t pos = 0;

    if (spec->tunnel.active) {
        char tun4[16], tun6[46] = "";
        hotFormatIpv4(tun4, spec->tunnel.ipv4);
        const bool dualTunnel = hasPfx6 && spec->tunnel.hasIpv6;
        if (dualTunnel) hotFormatIpv6(tun6, spec->tunnel.ipv6);

        if (spec->allowScrub) {
            const unsigned mss4 = (unsigned)hotMss4(spec->tunnel.mtu);
            snprintf(line, sizeof(line), "scrub in on %s inet proto tcp from %s/24 to ! %s/24 max-mss %u\n",
                     spec->bridge, sub4, sub4, mss4);
            if (!hotPfAppend(out, size, &pos, line)) return 0;
            snprintf(line, sizeof(line), "scrub out on %s inet proto tcp from ! %s/24 to %s/24 max-mss %u\n",
                     spec->bridge, sub4, sub4, mss4);
            if (!hotPfAppend(out, size, &pos, line)) return 0;
            if (dualTunnel) {
                const unsigned mss6 = (unsigned)hotMss6(spec->tunnel.mtu);
                snprintf(line, sizeof(line), "scrub in on %s inet6 proto tcp from %s to ! %s max-mss %u\n",
                         spec->bridge, spec->ipv6Prefix, spec->ipv6Prefix, mss6);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "scrub out on %s inet6 proto tcp from ! %s to %s max-mss %u\n",
                         spec->bridge, spec->ipv6Prefix, spec->ipv6Prefix, mss6);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
            }
        }
        snprintf(line, sizeof(line), "nat on %s inet from %s/24 to any -> %s\n", spec->tunnel.ifname, sub4, tun4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        if (dualTunnel) {
            snprintf(line, sizeof(line), "nat on %s inet6 from %s to any -> %s\n", spec->tunnel.ifname, spec->ipv6Prefix, tun6);
            if (!hotPfAppend(out, size, &pos, line)) return 0;
        }
        snprintf(line, sizeof(line), "pass in quick on %s inet from %s/24 to %s/24 keep state\n", spec->bridge, sub4, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        snprintf(line, sizeof(line), "pass in quick on %s inet from %s/24 to { 224.0.0.0/4, 255.255.255.255 } keep state\n", spec->bridge, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        snprintf(line, sizeof(line), "pass in quick on %s route-to %s inet from %s/24 to any keep state\n", spec->bridge, spec->tunnel.ifname, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        if (spec->ipv6Enabled) {
            if (hasPfx6) {
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from fe80::/10 to { fe80::/10, ff02::/16 } keep state\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from %s to { fe80::/10, ff02::/16 } keep state\n",
                         spec->bridge, spec->ipv6Prefix);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                if (dualTunnel) {
                    snprintf(line, sizeof(line), "pass in quick on %s route-to %s inet6 from %s to ! %s keep state\n",
                             spec->bridge, spec->tunnel.ifname, spec->ipv6Prefix, spec->ipv6Prefix);
                } else {
                    snprintf(line, sizeof(line), "block return in quick on %s inet6 from %s to ! %s\n",
                             spec->bridge, spec->ipv6Prefix, spec->ipv6Prefix);
                }
                if (!hotPfAppend(out, size, &pos, line)) return 0;
            } else {
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from { ::, fe80::/10 } to { fe80::/10, ff02::/16 } keep state\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "block return in quick on %s inet6 from any to any\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
            }
        }
    } else {
        snprintf(line, sizeof(line), "block return in quick on %s inet proto { tcp, udp } from %s/24 to %s port 53\n", spec->bridge, sub4, gw4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        if (spec->ipv6Enabled) {
            snprintf(line, sizeof(line), "block return in quick on %s inet6 proto { tcp, udp } from any to any port 53\n", spec->bridge);
            if (!hotPfAppend(out, size, &pos, line)) return 0;
        }
        snprintf(line, sizeof(line), "pass in quick on %s inet from %s/24 to %s/24 keep state\n", spec->bridge, sub4, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        snprintf(line, sizeof(line), "pass in quick on %s inet from %s/24 to { 224.0.0.0/4, 255.255.255.255 } keep state\n", spec->bridge, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        snprintf(line, sizeof(line), "block return in quick on %s inet from %s/24 to any\n", spec->bridge, sub4);
        if (!hotPfAppend(out, size, &pos, line)) return 0;
        if (spec->ipv6Enabled) {
            if (hasPfx6) {
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from fe80::/10 to { fe80::/10, ff02::/16 } keep state\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from %s to { fe80::/10, ff02::/16 } keep state\n",
                         spec->bridge, spec->ipv6Prefix);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "block return in quick on %s inet6 from %s to ! %s\n",
                         spec->bridge, spec->ipv6Prefix, spec->ipv6Prefix);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
            } else {
                snprintf(line, sizeof(line), "pass in quick on %s inet6 from { ::, fe80::/10 } to { fe80::/10, ff02::/16 } keep state\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
                snprintf(line, sizeof(line), "block return in quick on %s inet6 from any to any\n", spec->bridge);
                if (!hotPfAppend(out, size, &pos, line)) return 0;
            }
        }
    }
    return pos;
}

// Strict RFC 4122 36-char hex UUID check (8-4-4-4-12).
static inline bool hotUuidOk(const char *s, size_t n) {
    if (!s || n != 36u) return false;
    for (size_t i = 0; i < 36u; ++i) {
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (s[i] != '-') return false;
        } else if (hotDigit(s[i]) < 0) {
            return false;
        }
    }
    return true;
}

// Written in-place when `pfctl -X` succeeded but `unlink(PF_TOKEN_FILE)` failed, so a restarted process
// or `cleanup-pf` / `install.sh` NEVER reuses an already-released PF token from disk.
#define HOT_PF_TOKEN_TOMBSTONE "00000000-0000-0000-0000-000000000000 0\n"

// Formats an exact `targetLen`-byte tombstone for in-place overwrite without needing ftruncate().
// Matches the exact byte-length range [38, 70] accepted by hotPfTokenParse():
//   38      -> "00000000-0000-0000-0000-000000000000 0" (no newline)
//   39..69  -> "00000000-0000-0000-0000-000000000000 0...0\n"
//   70      -> "00000000-0000-0000-0000-000000000000 0...0\r\n" (31 digits + CRLF)
static inline size_t hotPfTokenFormatTombstone(char *buf, size_t cap, size_t targetLen) {
    if (!buf || targetLen < 38u || targetLen > 70u || targetLen >= cap) return 0u;
    memcpy(buf, "00000000-0000-0000-0000-000000000000 ", 37u);
    if (targetLen == 38u) {
        buf[37u] = '0';
    } else if (targetLen == 70u) {
        memset(buf + 37u, '0', 31u);
        buf[68u] = '\r';
        buf[69u] = '\n';
    } else {
        const size_t digits = targetLen - 38u;
        memset(buf + 37u, '0', digits);
        buf[targetLen - 1u] = '\n';
    }
    buf[targetLen] = 0;
    return targetLen;
}

// Strict length-bounded parser for /var/db/opd-hotspot/pf-token ("<RFC4122-uuid> <1..31 digits>[\r\n|\n]").
// Rejects files outside [38, 70] bytes and any embedded NUL byte.
// Returns:  1 = valid token matching curBootUuid (copied to outToken),
//           0 = valid token from a different boot UUID or released tombstone (safe to unlink),
//          -1 = missing/invalid curBootUuid or empty/truncated/malformed file (preserve & fail closed).
static inline int hotPfTokenParseLen(const char *text, size_t rawLen, const char *curBootUuid, char *outToken, size_t cap) {
    if (outToken && cap > 0) outToken[0] = 0;
    if (!text || !curBootUuid || !hotUuidOk(curBootUuid, strlen(curBootUuid))) return -1;
    if (rawLen < 38u || rawLen > 70u || memchr(text, '\0', rawLen) != NULL) return -1;

    size_t len = rawLen;
    if (len > 0 && text[len - 1] == '\n') {
        --len;
        if (len > 0 && text[len - 1] == '\r') --len;
    }
    if (len == 0) return -1;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] == '\n' || text[i] == '\r') return -1;
    }

    const char *sp = (const char *)memchr(text, ' ', len);
    if (!sp || sp == text) return -1;
    const size_t bootLen = (size_t)(sp - text);
    const char *tok = sp + 1;
    const size_t tokLen = len - bootLen - 1;
    if (!hotUuidOk(text, bootLen) || tokLen == 0 || tokLen >= 32) return -1;
    for (size_t i = 0; i < tokLen; ++i) {
        if (tok[i] < '0' || tok[i] > '9') return -1;
    }

    if (memcmp(text, "00000000-0000-0000-0000-000000000000", 36u) == 0) return 0;
    if (memcmp(text, curBootUuid, 36u) == 0) {
        if (outToken) {
            if (tokLen >= cap) return -1;
            memcpy(outToken, tok, tokLen);
            outToken[tokLen] = 0;
        }
        return 1;
    }
    return 0;
}

static inline int hotPfTokenParse(const char *text, const char *curBootUuid, char *outToken, size_t cap) {
    return hotPfTokenParseLen(text, text ? strlen(text) : 0u, curBootUuid, outToken, cap);
}

// Per-turn guard: allows at most one DO_JOIN per turn() when membersUnknown is true, even if time advances > 2s.
static inline bool hotTurnAllowJoin(bool *joinedUnknown, bool membersUnknown) {
    if (!membersUnknown) return true;
    if (*joinedUnknown) return false;
    *joinedUnknown = true;
    return true;
}

// Check whether `pfctl -a <anchor> -sr` output still contains active filter rules (ignoring pfctl warnings).
static inline bool hotPfAnchorHasRules(const char *rulesOut) {
    if (!rulesOut) return false;
    const char *p = rulesOut;
    while (*p) {
        const char *lineEnd = p;
        while (*lineEnd && *lineEnd != '\n' && *lineEnd != '\r') ++lineEnd;
        const char *q = p;
        while (q < lineEnd && (*q == ' ' || *q == '\t')) ++q;
        if ((size_t)(lineEnd - q) >= 5 && memcmp(q, "pass ", 5) == 0) return true;
        if ((size_t)(lineEnd - q) >= 6 && memcmp(q, "block ", 6) == 0) return true;
        p = lineEnd;
        while (*p == '\n' || *p == '\r') ++p;
    }
    return false;
}

// Check whether `pfctl -a <anchor> -sn` output still contains active NAT rules (ignoring pfctl warnings).
static inline bool hotPfAnchorHasNat(const char *natOut) {
    if (!natOut) return false;
    const char *p = natOut;
    while (*p) {
        const char *lineEnd = p;
        while (*lineEnd && *lineEnd != '\n' && *lineEnd != '\r') ++lineEnd;
        const char *q = p;
        while (q < lineEnd && (*q == ' ' || *q == '\t')) ++q;
        if ((size_t)(lineEnd - q) >= 7 && memcmp(q, "nat on ", 7) == 0) return true;
        p = lineEnd;
        while (*p == '\n' || *p == '\r') ++p;
    }
    return false;
}

static inline bool hotIpv4CidrsOverlap(uint32_t net24, uint32_t ifAddr, uint32_t ifMask) {
    const uint32_t effMask = ifMask & 0xFFFFFF00u;
    return (net24 & effMask) == (ifAddr & effMask);
}

static inline bool hotIpv6CidrsOverlap(const uint8_t pfx64[8], const uint8_t ifAddr[16], const uint8_t ifMask[16]) {
    if (!pfx64 || !ifAddr) return false;
    for (int i = 0; i < 8; ++i) {
        const uint8_t m = ifMask ? ifMask[i] : 0xFFu;
        if ((pfx64[i] & m) != (ifAddr[i] & m)) return false;
    }
    return true;
}

enum { HOT_PF_KILL_MAX = 8 };

// Pure PF anchor/token/state-kill bookkeeping shared between opd-hotspot.c and Gate C host tests.
// Zero-initialized state has anchorClean == false so cold start / crash recovery / cleanup-pf ALWAYS flush first.
typedef struct {
    bool     anchorClean;
    bool     loaded;
    bool     tokenActive;
    bool     tokenPersisted;
    bool     tokenCheckDirty;
    bool     tokenFileDirty;
    uint32_t activeSubnet4;
    char     activeIpv6Prefix[64];
    uint32_t kill4[HOT_PF_KILL_MAX];
    uint8_t  killCount4;
    char     kill6[HOT_PF_KILL_MAX][64];
    uint8_t  killCount6;
} HotPfBook;

static inline bool hotPfBookDirty(const HotPfBook *b) {
    return b && (!b->anchorClean || b->loaded || b->tokenActive || b->tokenCheckDirty || b->tokenFileDirty || b->killCount4 > 0u || b->killCount6 > 0u);
}

static inline bool hotPfBookNeedsFlush(const HotPfBook *b) {
    return b && (!b->anchorClean || b->loaded);
}

static inline bool hotPfBookNeedsKill(const HotPfBook *b) {
    return b && (b->killCount4 > 0u || b->killCount6 > 0u);
}

static inline bool hotPfBookHas4(const HotPfBook *b, uint32_t subnet4) {
    if (!b || subnet4 == 0u) return true;
    for (uint8_t i = 0; i < b->killCount4; ++i) if (b->kill4[i] == subnet4) return true;
    return false;
}

static inline bool hotPfBookHas6(const HotPfBook *b, const char *pfx6) {
    if (!b || !pfx6 || !pfx6[0]) return true;
    for (uint8_t i = 0; i < b->killCount6; ++i) if (strcmp(b->kill6[i], pfx6) == 0) return true;
    return false;
}

static inline bool hotPfBookCanEnqueue(const HotPfBook *b, uint32_t subnet4, const char *pfx6) {
    if (!b) return false;
    uint8_t need4 = 0u, need6 = 0u;
    if (b->activeSubnet4 != 0u && !hotPfBookHas4(b, b->activeSubnet4)) ++need4;
    if (subnet4 != 0u && subnet4 != b->activeSubnet4 && !hotPfBookHas4(b, subnet4)) ++need4;
    if (b->activeIpv6Prefix[0] && !hotPfBookHas6(b, b->activeIpv6Prefix)) ++need6;
    if (pfx6 && pfx6[0] && strcmp(pfx6, b->activeIpv6Prefix) != 0 && !hotPfBookHas6(b, pfx6)) ++need6;
    return (uint8_t)(b->killCount4 + need4) <= HOT_PF_KILL_MAX &&
           (uint8_t)(b->killCount6 + need6) <= HOT_PF_KILL_MAX;
}

static inline bool hotPfBookEnqueue4(HotPfBook *b, uint32_t subnet4) {
    if (!b || subnet4 == 0u) return true;
    if (hotPfBookHas4(b, subnet4)) return true;
    if (b->killCount4 >= HOT_PF_KILL_MAX) return false;
    b->kill4[b->killCount4++] = subnet4;
    return true;
}

static inline bool hotPfBookEnqueue6(HotPfBook *b, const char *pfx6) {
    if (!b || !pfx6 || !pfx6[0]) return true;
    if (hotPfBookHas6(b, pfx6)) return true;
    if (b->killCount6 >= HOT_PF_KILL_MAX) return false;
    if (!hotCopy(b->kill6[b->killCount6], sizeof(b->kill6[0]), pfx6, strlen(pfx6))) return false;
    ++b->killCount6;
    return true;
}

static inline void hotPfBookRemove4(HotPfBook *b, uint8_t idx) {
    if (!b || idx >= b->killCount4) return;
    for (uint8_t i = idx; (uint8_t)(i + 1u) < b->killCount4; ++i) b->kill4[i] = b->kill4[i + 1u];
    b->kill4[--b->killCount4] = 0u;
}

static inline void hotPfBookRemove6(HotPfBook *b, uint8_t idx) {
    if (!b || idx >= b->killCount6) return;
    for (uint8_t i = idx; (uint8_t)(i + 1u) < b->killCount6; ++i) {
        memcpy(b->kill6[i], b->kill6[i + 1u], sizeof(b->kill6[0]));
    }
    b->kill6[--b->killCount6][0] = 0;
}

static inline void hotPfBookOnTokenAcquired(HotPfBook *b) {
    if (!b) return;
    b->tokenActive = true;
    b->tokenPersisted = false;
}

static inline void hotPfBookOnTokenPersisted(HotPfBook *b) {
    if (b && b->tokenActive) b->tokenPersisted = true;
}

static inline void hotPfBookOnTokenReleased(HotPfBook *b, bool relOk) {
    if (!b || !relOk) return;
    b->tokenActive = false;
    b->tokenPersisted = false;
}

static inline void hotPfBookOnLoadAttempt(HotPfBook *b, uint32_t subnet4, const char *pfx6) {
    if (!b) return;
    b->anchorClean = false;
    b->loaded = false;
    (void)hotPfBookEnqueue4(b, b->activeSubnet4);
    (void)hotPfBookEnqueue6(b, b->activeIpv6Prefix);
    (void)hotPfBookEnqueue4(b, subnet4);
    (void)hotPfBookEnqueue6(b, pfx6);
    b->activeSubnet4 = subnet4;
    if (pfx6 && pfx6[0]) (void)hotCopy(b->activeIpv6Prefix, sizeof(b->activeIpv6Prefix), pfx6, strlen(pfx6));
    else b->activeIpv6Prefix[0] = 0;
}

static inline bool hotPfBookOnSyncDone(HotPfBook *b) {
    if (!b) return false;
    b->loaded = (!b->anchorClean && b->killCount4 == 0u && b->killCount6 == 0u);
    return b->loaded;
}

// Prepare pending kill queues for a clear pass. Only enqueues active/current hotspot scopes while rules may still
// exist; once flushed, retries ONLY drain scopes that previously failed without re-killing already-cleared families.
static inline void hotPfBookBeginClear(HotPfBook *b, uint32_t shareSubnet4, const char *sharePfx6) {
    if (!b) return;
    if (b->loaded || b->activeSubnet4 != 0u || b->activeIpv6Prefix[0] != 0) {
        (void)hotPfBookEnqueue4(b, b->activeSubnet4);
        (void)hotPfBookEnqueue6(b, b->activeIpv6Prefix);
        (void)hotPfBookEnqueue4(b, shareSubnet4);
        (void)hotPfBookEnqueue6(b, sharePfx6);
    }
}

static inline void hotPfBookOnFlushed(HotPfBook *b) {
    if (!b) return;
    b->anchorClean = true;
    b->loaded = false;
    b->activeSubnet4 = 0u;
    b->activeIpv6Prefix[0] = 0;
}

static inline void hotPfBookOnTokenCheckFailed(HotPfBook *b) {
    if (!b) return;
    b->tokenCheckDirty = true;
}

static inline void hotPfBookOnTokenChecked(HotPfBook *b) {
    if (!b) return;
    b->tokenCheckDirty = false;
}

static inline void hotPfBookOnTokenUnlinkFailed(HotPfBook *b) {
    if (!b) return;
    b->tokenFileDirty = true;
}

static inline void hotPfBookOnTokenFileCleaned(HotPfBook *b) {
    if (!b) return;
    b->tokenFileDirty = false;
}

// ---- vmnet async start/stop handle lifetime ----

typedef struct {
    uint64_t startSeq;
    uint64_t startFailedSeq;
    bool handleAlive;
    bool stopInProgress;
    bool stopDoneLate;
} HotShareLife;

static inline uint64_t hotShareNextSeq(HotShareLife *l) {
    if (!l) return 0u;
    if (++l->startSeq == 0u) l->startSeq = 1u;
    l->startFailedSeq = 0u;
    return l->startSeq;
}

static inline bool hotShareCanCleanupNow(HotShareLife *l) {
    if (!l || l->stopInProgress) return false;
    if (l->stopDoneLate) {
        l->stopDoneLate = false;
        l->handleAlive = false;
        l->startFailedSeq = 0u;
        return true;
    }
    if (l->handleAlive && l->startFailedSeq != 0u && l->startFailedSeq == l->startSeq) {
        l->handleAlive = false;
        l->startFailedSeq = 0u;
        return true;
    }
    return false;
}

static inline bool hotShareOnLateStartFail(HotShareLife *l, uint64_t seq) {
    if (!l || seq == 0u || seq != l->startSeq || !l->handleAlive) return false;
    l->startFailedSeq = seq;
    return hotShareCanCleanupNow(l);
}

static inline bool hotShareOnStopCallback(HotShareLife *l, uint64_t seq, bool stopInProgress, bool stopDoneLate) {
    if (!l || seq == 0u || seq != l->startSeq || !l->handleAlive) return false;
    l->stopInProgress = stopInProgress;
    l->stopDoneLate = stopDoneLate;
    return hotShareCanCleanupNow(l);
}

// ---- What to do next ----

typedef enum { HOT_OFF, HOT_STARTING, HOT_UP, HOT_NO_WIFI, HOT_NOT_READY, HOT_BAD_CHANNEL, HOT_NO_UPLINK, HOT_STOPPING } HotState;
typedef enum { END_NONE, END_IDLE, END_KERNEL, END_SHARE, END_BRIDGE, END_REFUSED, END_RESTARTS, END_STUCK, END_INTERFACE, END_OUTSIDE } HotEnd;
typedef enum { DO_NOTHING, DO_SHARE, DO_UNSHARE, DO_AP_ON, DO_AP_OFF, DO_JOIN, DO_LEAVE, DO_TUNNEL_SYNC, DO_TUNNEL_CLEAR } HotDo;

static inline const char *hotStateWord(HotState s) {
    static const char *const w[] = { "off", "starting", "up", "no-wifi", "not-ready", "bad-channel", "no-uplink", "stopping" };
    return w[s];
}
static inline const char *hotEndWord(HotEnd e) {
    static const char *const w[] = { "none", "idle", "kernel", "share", "bridge", "refused", "restarts", "stuck", "interface", "outside" };
    return w[e];
}

// Seconds. Time stands still while the tablet sleeps, so a client that was there before has its full time after it.
static const double HOT_GRACE = 600, HOT_SHARE_AGAIN = 5, HOT_JOIN_AGAIN = 2, HOT_AP_AGAIN = 2, HOT_RESTART_WAIT = 15, HOT_RESTART_AGAIN = 600, HOT_GOODBYE = 3, HOT_INTERFACE = 15, HOT_CHAN_GRACE = 15, HOT_TUNNEL_AGAIN = 2;
enum { HOT_TRIES = 3 };

typedef struct {
    double       now;
    bool         kernel;          // kern.opd2515.hotspot answers
    OpdHotspotState ap;
    bool         shared;          // vmnet runs and its bridge is there with the address
    uint32_t     shareGen;        // generation of current vmnet share (0 = none)
    char         shareUplink[16]; // actual active vmnet uplink ("" = auto)
    bool         shareIpv6;       // actual active vmnet IPv6 mode
    bool         shareStopping;   // vmnet_stop_interface is still in flight or awaiting late completion
    bool         joined;          // the access point's interface is in that bridge
    bool         membersUnknown;  // BRIDGE_MEMBERS ioctl failed on shareBridge; callers must fail closed
    bool         uplinkReady;     // pinned uplink (when !tunnel && uplink[0]) is active
    char         uplinks[128];    // comma-separated active L2 uplinks
    char         ipv6Prefix[64];  // active vmnet ULA /64 prefix, or empty
    bool         pfReady;         // com.apple/* nat-anchor & anchor present in PF
    bool         allowScrub;      // com.apple/* scrub-anchor present in PF
    bool         pfLoaded;        // our PF anchor currently holds rules
    bool         pfDirty;         // pfLoaded || pfTokenActive || pfKillPending
    HotTunnelTarget tunnel;             // live detected global tunnel target
} HotSeen;

typedef struct {
    bool         want;            // the switch
    bool         ours;            // it was switched by us: only then it may be taken down. Somebody may test with the console.
    bool         asked;           // the driver has been told to start
    bool         renew;           // with another name, passphrase, or channel
    bool         renewShare;      // rebuild vmnet share (uplink / ipv6 changed) without stopping AP
    bool         chanFallback;    // chosen channel rejected by country regRules; fell back to auto for this run
    bool         joinWasUnknown;  // last DO_JOIN was emitted while membersUnknown was true
    HotState     state;
    HotEnd       ended;           // why it is off, if not by the user
    HotTunnelState  tunnelState;
    bool         pfClearFailed;
    bool         pfApplied;
    uint32_t     pfAppliedShareGen;
    bool         pfAppliedWaiting;
    bool         pfAppliedAllowScrub;
    HotTunnelTarget pfAppliedTarget;
    char         pfAppliedIpv6Prefix[64];
    uint32_t     pfPendingShareGen;
    bool         pfPendingWaiting;
    bool         pfPendingAllowScrub;
    HotTunnelTarget pfPendingTarget;
    char         pfPendingIpv6Prefix[64];
    int          shareFails, joinFails, apFails, restarts;
    double       lastUse, nextShare, nextUnshare, nextJoin, nextLeave, nextAp, nextApOff, restartAt, offAt;
    double       interfaceBy;     // 0 = it is there, or not waited for
    double       chanTryBy;       // 0 = not waiting for boot regRules
    double       nextTunnel;         // backoff for PF sync/clear retries
} HotRun;

static inline uint32_t hotEffectiveChan(const HotRun *h, const HotConf *c) {
    return h->chanFallback ? 0u : c->chan;
}

static inline void hotClearPfApplied(HotRun *h) {
    h->pfApplied = false;
    h->pfAppliedShareGen = 0u;
    h->pfAppliedWaiting = false;
    h->pfAppliedAllowScrub = false;
    memset(&h->pfAppliedTarget, 0, sizeof(h->pfAppliedTarget));
    h->pfAppliedIpv6Prefix[0] = 0;
}

static inline void hotSwitch(HotRun *h, bool on, double now) {
    h->ours = true;
    h->ended = END_NONE;
    if (on != h->want) {
        h->nextTunnel = 0;
        h->nextUnshare = 0;
        h->nextLeave = 0;
        h->nextAp = 0;
        h->nextApOff = 0;
    }
    if (on && !h->want) {
        h->shareFails = h->joinFails = h->apFails = h->restarts = 0;
        h->nextShare = h->nextJoin = h->chanTryBy = 0;
        h->asked = h->renew = h->renewShare = h->chanFallback = h->joinWasUnknown = false;
        h->lastUse = now;
    }
    h->want = on;
}

static inline void hotEnd(HotRun *h, HotEnd why) { h->want = false; h->ended = why; }

static inline HotDo hotDown(HotRun *h, const HotSeen *s) {
    h->asked = h->renew = h->renewShare = h->chanFallback = false;
    h->chanTryBy = 0;
    if (!s->ap.want) h->nextApOff = 0;
    h->state = HOT_STOPPING;
    if (h->ours && s->ap.want) {
        if (s->now < h->nextApOff) return DO_NOTHING;
        h->offAt = s->now;
        return DO_AP_OFF;
    }
    if (h->ours && s->ap.up && s->now - h->offAt < HOT_GOODBYE) return DO_NOTHING;   // the driver tells the clients
    if (s->joined || s->membersUnknown) return s->now < h->nextLeave ? DO_NOTHING : DO_LEAVE;
    if (s->shared || s->shareStopping) return s->now < h->nextUnshare ? DO_NOTHING : DO_UNSHARE;
    if (s->pfLoaded || s->pfDirty) return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
    hotClearPfApplied(h);
    h->tunnelState = TUN_OFF;
    h->state = HOT_OFF;
    return DO_NOTHING;
}

// Sharing first, PF tunnel anchor second (if enabled), access point third, bridge join fourth. Down in the reverse order.
static inline HotDo hotStep(HotRun *h, const HotSeen *s, const HotConf *c) {
    const double interfaceBy = h->interfaceBy > 0 ? h->interfaceBy : s->now + HOT_INTERFACE;
    h->interfaceBy = 0;
    if (!s->ap.want) h->nextApOff = 0;
    if (!s->pfLoaded && !s->pfDirty) h->pfClearFailed = false;
    if (!s->pfLoaded) hotClearPfApplied(h);
    if (!s->shared && (h->pfApplied || h->tunnelState == TUN_ACTIVE || h->tunnelState == TUN_WAITING)) {
        hotClearPfApplied(h);
        h->tunnelState = c->tunnel ? TUN_ERROR : (h->pfClearFailed ? TUN_ERROR : TUN_OFF);
    }
    if (h->want && !s->kernel) hotEnd(h, END_KERNEL);
    if (s->ap.up && s->ap.clients) h->lastUse = s->now;
    if (h->want && c->idleMin > 0 && s->now - h->lastUse >= c->idleMin * 60.0) hotEnd(h, END_IDLE);
    if (!h->want) return hotDown(h, s);
    if (!s->ap.radio) {
        h->state = HOT_NO_WIFI;
        h->asked = false;
        if (s->ap.want) return s->now < h->nextApOff ? DO_NOTHING : DO_AP_OFF;
        if (s->joined || s->membersUnknown) return s->now < h->nextLeave ? DO_NOTHING : DO_LEAVE;
        if (s->pfLoaded || s->pfDirty) return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
        hotClearPfApplied(h);
        h->tunnelState = TUN_OFF;
        return DO_NOTHING;
    }
    if (!s->ap.ready) {
        h->state = HOT_NOT_READY;
        if ((!c->tunnel || h->pfClearFailed) && (s->pfLoaded || s->pfDirty)) {
            return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
        }
        return DO_NOTHING;
    }   // it comes back by itself; the driver keeps what it was told
    if (s->ap.stuck && !s->ap.up) { hotEnd(h, END_STUCK); return hotDown(h, s); }
    // Once a DO_AP_OFF fails while the stale AP is still running, finish stopping it before any slow vmnet/PF work.
    if (h->nextApOff > 0 && s->ap.want) {
        h->state = HOT_STARTING;
        return s->now < h->nextApOff ? DO_NOTHING : DO_AP_OFF;
    }
    const bool apNeedsRenew = !h->asked || h->renew;
    const char *const wantUplink = c->tunnel ? "" : c->uplink;
    const bool shareMismatch = s->shared && (strcmp(wantUplink, s->shareUplink) != 0 || c->ipv6 != s->shareIpv6);
    if (h->renewShare || shareMismatch) {
        if (s->shared || s->shareStopping) {
            if (s->joined || s->membersUnknown) {
                if (s->now >= h->nextLeave) return DO_LEAVE;
                if (s->ap.want && s->now >= h->nextApOff) { h->asked = false; h->state = HOT_STARTING; return DO_AP_OFF; }
                h->state = HOT_STARTING;
                return DO_NOTHING;
            }
            if (s->shareStopping && s->ap.want && (c->tunnel || apNeedsRenew)) {
                if (s->now >= h->nextApOff) { h->asked = false; h->state = HOT_STARTING; return DO_AP_OFF; }
                if (apNeedsRenew) { h->state = HOT_STARTING; return DO_NOTHING; }
            }
            if (s->now >= h->nextUnshare) return DO_UNSHARE;   // AP stays up while vmnet rebuilds
            if (apNeedsRenew && s->ap.want && s->now >= h->nextApOff) {
                h->asked = false;
                h->state = HOT_STARTING;
                return DO_AP_OFF;
            }
            if (!s->ap.up || !s->ap.want || !s->joined) h->state = HOT_STARTING;
            return DO_NOTHING;
        }
        h->renewShare = false;
    }
    if (!c->tunnel && c->uplink[0] && !s->uplinkReady) {
        h->state = HOT_NO_UPLINK;
        if ((apNeedsRenew || s->shareStopping) && (s->ap.want || s->ap.up)) {
            h->asked = false;
            if (s->joined || s->membersUnknown) {
                if (s->now >= h->nextLeave) return DO_LEAVE;
                if (s->ap.want && s->now >= h->nextApOff) return DO_AP_OFF;
                return DO_NOTHING;
            }
            if (s->ap.want && s->now >= h->nextApOff) return DO_AP_OFF;
        }
        if (s->pfLoaded || s->pfDirty) return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
        hotClearPfApplied(h);
        h->tunnelState = TUN_OFF;
        return DO_NOTHING;
    }
    if (s->shareStopping) {
        h->state = HOT_STARTING;
        if (s->ap.want && (c->tunnel || apNeedsRenew)) {
            if (s->now >= h->nextApOff) { h->asked = false; return DO_AP_OFF; }
            if (apNeedsRenew) return DO_NOTHING;
        }
        return s->now < h->nextUnshare ? DO_NOTHING : DO_UNSHARE;
    }
    if (!s->shared) {
        h->state = HOT_STARTING;
        if (apNeedsRenew && s->ap.want) {
            if (s->now < h->nextApOff) return DO_NOTHING;
            h->asked = false;
            return DO_AP_OFF;
        }
        return s->now < h->nextShare ? DO_NOTHING : DO_SHARE;
    }
    // tunnel anchor management: never advertise ACTIVE/WAITING before DO_TUNNEL_SYNC succeeds;
    // fail-closed (DO_LEAVE + block AP start/join; DO_AP_OFF if leave failed) if PF is unavailable or sync fails.
    if (c->tunnel) {
        if (!s->pfReady) {
            h->pfApplied = false;
            h->state = HOT_STARTING;
            h->tunnelState = TUN_ERROR;
            if (s->joined || s->membersUnknown) {
                if (s->now >= h->nextLeave) return DO_LEAVE;
                if (s->ap.want && s->now >= h->nextApOff) { h->asked = false; return DO_AP_OFF; }
                return DO_NOTHING;
            }
            if (apNeedsRenew && (s->ap.want || s->ap.up)) {
                h->asked = false;
                if (s->ap.want && s->now >= h->nextApOff) return DO_AP_OFF;
            }
            if (s->pfLoaded || s->pfDirty) return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
            return DO_NOTHING;
        }
        const bool pfCurrent = h->pfApplied && s->pfLoaded && h->pfAppliedShareGen == s->shareGen &&
                               h->pfAppliedAllowScrub == s->allowScrub;
        const bool needSync = !pfCurrent ||
            strcmp(h->pfAppliedIpv6Prefix, s->ipv6Prefix) != 0 ||
            (s->tunnel.active ? (h->pfAppliedWaiting || !hotTunnelSame(&s->tunnel, &h->pfAppliedTarget))
                           : !h->pfAppliedWaiting);
        if (needSync) {
            if ((s->joined || s->membersUnknown) && s->now < h->nextLeave) {
                h->state = HOT_STARTING;
                if (s->ap.want && s->now >= h->nextApOff) { h->asked = false; return DO_AP_OFF; }
                return DO_NOTHING;
            }
            if (s->now >= h->nextTunnel) {
                h->pfPendingShareGen = s->shareGen;
                h->pfPendingWaiting = !s->tunnel.active;
                h->pfPendingAllowScrub = s->allowScrub;
                h->pfPendingTarget = s->tunnel;
                (void)hotCopy(h->pfPendingIpv6Prefix, sizeof(h->pfPendingIpv6Prefix), s->ipv6Prefix, strlen(s->ipv6Prefix));
                return DO_TUNNEL_SYNC;
            }
            if (s->joined || s->membersUnknown) {
                if (s->now >= h->nextLeave) return DO_LEAVE;
                if (s->ap.want && s->now >= h->nextApOff) { h->asked = false; return DO_AP_OFF; }
                h->state = HOT_STARTING;
                return DO_NOTHING;
            }
            if (apNeedsRenew && (s->ap.want || s->ap.up)) {
                h->asked = false;
                if (s->ap.want && s->now >= h->nextApOff) return DO_AP_OFF;
            }
            h->state = HOT_STARTING;
            return DO_NOTHING;
        }
    } else {
        if (s->pfLoaded || s->pfDirty) {
            if (apNeedsRenew && (s->ap.want || s->ap.up)) {
                h->asked = false;
                if (s->joined || s->membersUnknown) {
                    if (s->now >= h->nextLeave) return DO_LEAVE;
                    if (s->ap.want && s->now >= h->nextApOff) { h->state = HOT_STARTING; return DO_AP_OFF; }
                    h->state = HOT_STARTING;
                    return DO_NOTHING;
                }
                if (s->ap.want && s->now >= h->nextApOff) { h->state = HOT_STARTING; return DO_AP_OFF; }
            }
            if (s->pfLoaded || !s->ap.up || !s->ap.want || !s->joined) h->state = HOT_STARTING;
            return s->now < h->nextTunnel ? DO_NOTHING : DO_TUNNEL_CLEAR;
        }
        h->tunnelState = TUN_OFF;
        hotClearPfApplied(h);
    }
    if (h->asked && !s->ap.want) {   // the driver has given up, or somebody else has switched it off
        h->asked = false;
        if (s->ap.why == OPD_HOTSPOT_RESTART && (h->restarts == 0 || s->now - h->restartAt >= HOT_RESTART_AGAIN)) {
            h->restarts++;           // once is bad luck, and the driver leaves it to us; twice in ten minutes, and the hotspot may be the reason
            h->restartAt = s->now;
            h->nextAp = s->now + HOT_RESTART_WAIT;
        } else {
            hotEnd(h, s->ap.why == OPD_HOTSPOT_RESTART ? END_RESTARTS : s->ap.why == OPD_HOTSPOT_FIRMWARE ? END_REFUSED : END_OUTSIDE);
            return hotDown(h, s);
        }
    }
    if (h->asked && !h->renew && !s->ap.joined && s->ap.why == OPD_HOTSPOT_CHANNEL && c->chan != 0u && !h->chanFallback) {
        h->chanFallback = true;
        h->renew = true;
    }
    if (!h->asked || h->renew) {
        h->state = HOT_STARTING;
        if (s->now < h->nextAp) {
            if (s->ap.want && s->now >= h->nextApOff) {
                h->asked = false;
                return DO_AP_OFF;
            }
            return DO_NOTHING;
        }
        return DO_AP_ON;
    }
    if (!s->ap.ifname[0]) {          // macOS has not made the interface yet, and without it the clients reach nothing; the driver goes on trying
        h->state = HOT_STARTING;
        h->interfaceBy = interfaceBy;
        if (s->now < interfaceBy) return DO_NOTHING;
        hotEnd(h, END_INTERFACE);
        return hotDown(h, s);
    }
    if (!s->joined || s->membersUnknown) {
        h->state = HOT_STARTING;
        if (s->now < h->nextJoin) return DO_NOTHING;
        h->joinWasUnknown = s->membersUnknown;
        return DO_JOIN;
    }
    h->state = s->ap.up ? HOT_UP : s->ap.why == OPD_HOTSPOT_RADAR || s->ap.why == OPD_HOTSPOT_CHANNEL ? HOT_BAD_CHANNEL : HOT_STARTING;
    return DO_NOTHING;
}

// How it went. again: it was only too early; chanInvalid: chosen channel returned EINVAL.
static inline void hotDone(HotRun *h, const HotConf *c, HotDo what, bool ok, bool again, bool chanInvalid, double now) {
    switch (what) {
    case DO_SHARE:
        h->nextShare = now + HOT_SHARE_AGAIN * (ok ? 1 : h->shareFails + 1);
        if (ok) h->shareFails = 0; else if (++h->shareFails >= HOT_TRIES) hotEnd(h, END_SHARE);
        break;
    case DO_UNSHARE:
        if (ok) {
            hotClearPfApplied(h);
            h->tunnelState = (c && c->tunnel) ? TUN_ERROR : (h->pfClearFailed ? TUN_ERROR : TUN_OFF);
            h->nextShare = 0;
            h->renewShare = false;
            h->nextUnshare = 0;
        } else {
            h->nextUnshare = now + HOT_SHARE_AGAIN;
        }
        break;
    case DO_AP_ON:
        if (ok) {
            h->renew = false;
            h->asked = true;
            h->nextAp = 0;
            h->nextApOff = 0;
            h->apFails = 0;
            h->chanTryBy = 0;
        } else if (chanInvalid) {
            h->asked = false;
            if (h->chanTryBy == 0) {
                h->chanTryBy = now + HOT_CHAN_GRACE;
                h->nextAp = now + HOT_AP_AGAIN;
            } else if (now >= h->chanTryBy) {
                h->chanFallback = true;
                h->renew = true;
                h->apFails = 0;
                h->chanTryBy = 0;
                h->nextAp = now;
            } else {
                h->nextAp = now + HOT_AP_AGAIN;
            }
        } else {
            h->asked = false;
            h->nextAp = now + HOT_AP_AGAIN;
            if (!again && ++h->apFails >= HOT_TRIES) hotEnd(h, END_REFUSED);
        }
        break;
    case DO_AP_OFF:
        h->nextApOff = ok ? 0 : now + HOT_AP_AGAIN;
        break;
    case DO_JOIN:
        h->nextJoin = (!ok || h->joinWasUnknown) ? now + HOT_JOIN_AGAIN : 0;
        h->joinWasUnknown = false;
        if (ok) h->joinFails = 0; else if (++h->joinFails >= HOT_TRIES) hotEnd(h, END_BRIDGE);
        break;
    case DO_LEAVE:
        h->nextLeave = ok ? 0 : now + HOT_JOIN_AGAIN;
        break;
    case DO_TUNNEL_SYNC:
        if (ok) {
            h->pfClearFailed = false;
            h->pfApplied = true;
            h->pfAppliedShareGen = h->pfPendingShareGen;
            h->pfAppliedWaiting = h->pfPendingWaiting;
            h->pfAppliedAllowScrub = h->pfPendingAllowScrub;
            h->pfAppliedTarget = h->pfPendingTarget;
            (void)hotCopy(h->pfAppliedIpv6Prefix, sizeof(h->pfAppliedIpv6Prefix),
                          h->pfPendingIpv6Prefix, strlen(h->pfPendingIpv6Prefix));
            h->tunnelState = h->pfAppliedWaiting ? TUN_WAITING : TUN_ACTIVE;
            h->nextTunnel = 0;
        } else {
            hotClearPfApplied(h);
            h->tunnelState = TUN_ERROR;
            h->nextTunnel = now + HOT_TUNNEL_AGAIN;
        }
        break;
    case DO_TUNNEL_CLEAR:
        hotClearPfApplied(h);
        h->pfClearFailed = !ok;
        if (c && c->tunnel && h->want && h->state != HOT_NOT_READY) h->tunnelState = TUN_ERROR;
        else h->tunnelState = ok ? TUN_OFF : TUN_ERROR;
        h->nextTunnel = ok ? 0 : now + HOT_TUNNEL_AGAIN;
        break;
    default:
        break;
    }
}

// Shall the tablet stay awake? A sleep switches the Wi-Fi processor off, and every client would be thrown out. Stock Android can sleep, because there
// the processor goes on by itself, and it ends the hotspot after ten minutes without a client. So here: awake while it is on the air, and the same ten
// minutes bound it. If the user has switched that limit off, the tablet may sleep ten minutes after the last client; the hotspot is back after it.
static inline bool hotAwake(const HotRun *h, const HotSeen *s, int idleMin) {
    if (!h->want || (h->state != HOT_UP && h->state != HOT_STARTING)) return false;
    return idleMin > 0 || (s->ap.up && s->ap.clients) || s->now - h->lastUse < HOT_GRACE;
}

// Seconds until it switches itself off, -1 = it does not, or somebody is there
static inline long hotLeft(const HotRun *h, const HotSeen *s, int idleMin) {
    if (!h->want || idleMin <= 0 || (s->ap.up && s->ap.clients)) return -1;
    const double left = idleMin * 60.0 - (s->now - h->lastUse);
    return left > 0 ? (long)left : 0;
}

static inline HotTunnelState hotEffectiveTunnelState(bool tunnelConf, const HotRun *h, const HotSeen *s) {
    if (!tunnelConf) {
        return (h->pfClearFailed && (s->pfLoaded || s->pfDirty)) ? TUN_ERROR : TUN_OFF;
    }
    if ((h->tunnelState == TUN_ACTIVE || h->tunnelState == TUN_WAITING) && (!s->pfLoaded || !s->pfReady)) {
        return TUN_ERROR;
    }
    if (h->tunnelState == TUN_ACTIVE && (!s->tunnel.active || (h->pfApplied && !hotTunnelSame(&s->tunnel, &h->pfAppliedTarget)))) {
        return TUN_ERROR;
    }
    return h->tunnelState;
}

static inline bool hotAnswerPfDegraded(bool tunnelConf, const HotRun *h, const HotSeen *s) {
    return tunnelConf && h && s && h->want && (hotEffectiveTunnelState(tunnelConf, h, s) != h->tunnelState);
}

typedef struct {
    HotTunnelState toldTunnelState;
    char           toldTunnelIf[16];
    bool           retryPost;
} HotNotifyTunnel;

static inline bool hotNotifyTunnelChanged(const HotNotifyTunnel *nt, HotTunnelState effState, const char *effIf) {
    if (!nt) return false;
    const char *const curIf = effIf ? effIf : "";
    return nt->retryPost || effState != nt->toldTunnelState || strcmp(curIf, nt->toldTunnelIf) != 0;
}

// Commits broadcast cache ONLY when `postOk` is true. On failure, sets `retryPost = true` so even an immediate
// recovery back to the previously broadcast state still emits one broadcast once notify_post() succeeds.
static inline bool hotNotifyTunnelCommit(HotNotifyTunnel *nt, HotTunnelState effState, const char *effIf, bool postOk) {
    if (!nt) return false;
    const bool changed = hotNotifyTunnelChanged(nt, effState, effIf);
    if (!postOk) {
        nt->retryPost = true;
        return changed;
    }
    nt->retryPost = false;
    nt->toldTunnelState = effState;
    if (effIf && effIf[0]) (void)hotCopy(nt->toldTunnelIf, sizeof(nt->toldTunnelIf), effIf, strlen(effIf));
    else nt->toldTunnelIf[0] = 0;
    return changed;
}

// The answer to status and show; the passphrase and QR payload only if `withPass`.
static inline size_t hotAnswer(char *text, size_t size, const HotRun *h, const HotSeen *s, const HotConf *c, bool withPass) {
    char name[2 * OPD_HOTSPOT_NAME_MAX + 1], pass[2 * OPD_HOTSPOT_PASS_MAX + 1] = "";
    char qrRaw[256] = "", qrHex[513] = "";
    hotHex(name, sizeof(name), c->name, c->nameLen);
    if (withPass) {
        hotHex(pass, sizeof(pass), c->pass, c->passLen);
        const size_t qlen = hotWifiQr(qrRaw, sizeof(qrRaw), c->name, c->nameLen, c->pass, c->passLen);
        if (qlen > 0) hotHex(qrHex, sizeof(qrHex), qrRaw, qlen);
    }
    const bool up = h->state == HOT_UP;
    const char *const uplink = c->uplink[0] ? c->uplink : "auto";
    const HotTunnelState tunSt = hotEffectiveTunnelState(c->tunnel, h, s);
    const char *const tunnelif = (tunSt == TUN_ACTIVE && h->pfApplied && !h->pfAppliedWaiting) ? h->pfAppliedTarget.ifname : "";
    const int n = snprintf(
        text, size,
        "ok=1 on=%d state=%s ended=%s name=%s keep=%d idle=%d left=%ld clients=%d most=%d joined=%d "
        "mhz=%u chan=%u chanbad=%d uplink=%s uplinks=%s ipv6=%d ipv6pfx=%s tunnel=%d tunstate=%s tunif=%s starts=%u cred=%u awake=%d%s%s%s%s\n",
        h->want, hotStateWord(h->state), hotEndWord(h->ended), name, c->keep, c->idleMin,
        hotLeft(h, s, c->idleMin), up ? s->ap.clients : 0, s->ap.maxClients, s->ap.joined,
        up ? s->ap.mhz : 0u, c->chan, h->chanFallback ? 1 : 0, uplink, s->uplinks,
        c->ipv6 ? 1 : 0, s->ipv6Prefix, c->tunnel ? 1 : 0, hotTunnelStateWord(tunSt), tunnelif,
        s->ap.starts, c->credGen, hotAwake(h, s, c->idleMin),
        withPass ? " pass=" : "", pass,
        withPass ? " qr=" : "", qrHex);
    hotWipe(pass, sizeof(pass));
    hotWipe(qrRaw, sizeof(qrRaw));
    hotWipe(qrHex, sizeof(qrHex));
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}
