// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of tools/tablet/opd-hotspot/hotspot-core.h: settings, requests, travel-router channel/uplink/IPv6/tunnel
// controls, ZXing Wi-Fi QR formatting, PF anchor rule rendering (+ macOS pfctl -n syntax check), and state machine decisions.
// Sources of the expected values: name and passphrase lengths IEEE 802.11-2020 9.4.2.2 and J.4.1, channel center frequencies IEEE 802.11-2020
// Table 15-6 / 17-4, UTF-8 examples RFC 3629, IPv6 text representation RFC 5952, Wi-Fi QR escaping ZXing / Wi-Fi Alliance Easy Connect, ten
// minutes without a client Android's SoftApManager.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#ifdef __APPLE__
#include <cerrno>
#include <csignal>
#include <ctime>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "../tools/tablet/opd-hotspot/hotspot-core.h"

namespace {

HotAsk ask(const std::string &line) { return hotAsk(line.data(), line.size()); }
std::string hex(const std::string &s) { char t[600]; hotHex(t, sizeof(t), s.data(), s.size()); return t; }
std::string unhex(const std::string &s) {
    std::string out(s.size() / 2, '\0');
    const int n = hotUnhex(out.data(), out.size(), s.data(), s.size());
    assert(n >= 0);
    out.resize(static_cast<size_t>(n));
    return out;
}
bool nameOk(const std::string &s) { return hotNameOk(reinterpret_cast<const uint8_t *>(s.data()), s.size()); }
uint32_t ip(unsigned a, unsigned b, unsigned c, unsigned d) { return a << 24 | b << 16 | c << 8 | d; }
uint32_t candNet(unsigned third, unsigned host = 0u) { return (0xc0a8u << 16) | (third << 8) | host; }

void testNames() {
    assert(nameOk("a") && nameOk(std::string(32, 'x')) && !nameOk(std::string(33, 'x')) && !nameOk(""));
    assert(nameOk("My \"Pad\" 'x' = 1") && !nameOk("   ") && !nameOk("a\nb") && !nameOk(std::string("a\0b", 3)) && !nameOk("a\x7f"));
    assert(nameOk("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"));            // RFC 3629 section 7
    assert(nameOk("\xef\xbb\xbf\xf0\xa3\x8e\xb4"));
    assert(!nameOk("\xe6\x97") && !nameOk("a\xe6\x97") && !nameOk("\x80") && !nameOk("\xe6\x97x"));
    assert(!nameOk("\xc0\x80") && !nameOk("\xe0\x80\xaf") && !nameOk("\xf0\x80\x80\xaf"));   // longer than needed
    assert(!nameOk("\xed\xa1\x8c\xed\xbe\xb4") && !nameOk("\xf4\x90\x80\x80") && !nameOk("\xf5\x80\x80\x80") && !nameOk("\xff"));
    assert(!nameOk("a\xc2\x85"));                                      // a control character of two bytes
}

void testChannels() {
    for (uint32_t ok : { 0u, 2412u, 2417u, 2437u, 2462u, 2472u, 5180u, 5200u, 5220u, 5240u, 5745u, 5765u, 5785u, 5805u, 5825u }) {
        assert(hotChanOk(ok));
    }
    // Reject out-of-band, non-5MHz steps, ch 14 (2484), all DFS channels (5260..5720), 6 GHz.
    for (uint32_t bad : { 1u, 2407u, 2411u, 2413u, 2477u, 2484u, 5160u, 5179u, 5260u, 5320u, 5500u, 5700u, 5720u, 5725u, 5740u, 5845u, 5955u, 65535u }) {
        assert(!hotChanOk(bad));
    }
}

void testKernelSet() {
    OpdHotspotSet s = {};
    assert(!opdHotspotSetOk(&s));
    s.version = OPD_HOTSPOT_VERSION;
    assert(opdHotspotSetOk(&s));                                       // off needs nothing else
    s.on = 1u;
    assert(!opdHotspotSetOk(&s));
    s.nameLen = 32u;
    s.passLen = 63u;
    memset(s.pass, '~', 63u);
    assert(opdHotspotSetOk(&s));
    s.passLen = 64u; assert(!opdHotspotSetOk(&s));
    s.passLen = 7u;  assert(!opdHotspotSetOk(&s));
    s.passLen = 8u;  assert(opdHotspotSetOk(&s));
    s.pass[7] = 31;  assert(!opdHotspotSetOk(&s));
    s.pass[7] = 127; assert(!opdHotspotSetOk(&s));
    s.pass[7] = ' '; assert(opdHotspotSetOk(&s));
    s.nameLen = 33u; assert(!opdHotspotSetOk(&s));
    s.nameLen = 0u;  assert(!opdHotspotSetOk(&s));
    s.nameLen = 1u; s.on = 2u; assert(!opdHotspotSetOk(&s));
}

void testRequests() {
    char two[2];
    assert(hotUnhex(two, 2u, "6A6b", 4u) == 2 && two[0] == 'j' && two[1] == 'k' && hotUnhex(two, 2u, "6162", 3u) == -1 && hotUnhex(two, 1u, "6162", 4u) == -1);
    assert(ask("status\n").kind == ASK_STATUS && ask("on").kind == ASK_ON && ask("off\r\n").kind == ASK_OFF && ask("show\n").kind == ASK_SHOW);
    for (const char *bad : { "", "\n", "onn", "ON", "status x", "set", "set ", "set name", "set name=", "set foo1=1", "set keep=2", "set keep=",
                             "set idle=241", "set idle=-1", "set idle=1x", "set name=6", "set name=6g", "set pass=61626364656667",
                             "set keep=1 keep=0", "set  keep=1", "set keep=1 ", "set idle=99999999999999999999",
                             "set =1", "set chan=", "set chan=5260", "set chan=2484", "set chan=0 chan=5180", "set chan=999999999",
                             "set uplink=", "set uplink=en1", "set uplink=en00", "set uplink=en01", "set uplink=en1234", "set uplink=utun0",
                             "set uplink=bridge0", "set uplink=en0 uplink=auto", "set ipv6=", "set ipv6=2", "set ipv6=1 ipv6=0",
                             "set tunnel=", "set tunnel=2", "set tunnel=1 tunnel=0", "set tunnel=1 " }) {
        assert(ask(bad).kind == ASK_BAD && ask(bad).wrong);
    }
    assert(strcmp(ask("set name=" + hex(std::string(33, 'x'))).wrong, "name") == 0);
    assert(strcmp(ask("set pass=" + hex("1234567")).wrong, "pass") == 0);
    assert(strcmp(ask("set pass=" + hex(std::string(64, 'a'))).wrong, "pass") == 0);
    assert(strcmp(ask("set pass=" + hex("12345678\xc3\xa9")).wrong, "pass") == 0);
    assert(strcmp(ask("set chan=5260").wrong, "chan") == 0);
    assert(strcmp(ask("set uplink=en1").wrong, "uplink") == 0);
    assert(strcmp(ask("set ipv6=2").wrong, "ipv6") == 0);
    assert(strcmp(ask("set tunnel=2").wrong, "tunnel") == 0);
    assert(strcmp(ask("set foo=1").wrong, "request") == 0);

    // Valid travel-router keys
    for (const char *u : { "auto", "en0", "en2", "en3", "en10", "en999" }) {
        const HotAsk ua = ask(std::string("set uplink=") + u);
        assert(ua.kind == ASK_SET && ua.hasUplink);
        if (strcmp(u, "auto") == 0) assert(ua.set.uplink[0] == 0);
        else assert(strcmp(ua.set.uplink, u) == 0);
    }

    // The longest one still fits into HOT_TEXT.
    const std::string name = "a \"b\" ' \\ = \xe7\x83\xad\xe7\x82\xb9", pass = " p=\"a\\ss'  ~";
    assert(("set name=" + hex(std::string(32, 'x')) + " pass=" + hex(std::string(63, 'y')) + " keep=1 idle=240 chan=5825 uplink=en999 ipv6=1 tunnel=1\n").size() < HOT_TEXT);
    const HotAsk a = ask("set pass=" + hex(pass) + " name=" + hex(name) + " idle=30 keep=1 chan=5180 uplink=en3 ipv6=0 tunnel=0\n");
    assert(a.kind == ASK_SET && a.hasName && a.hasPass && a.hasKeep && a.hasIdle && a.hasChan && a.hasUplink && a.hasIpv6 && a.hasTunnel);
    assert(a.set.idleMin == 30 && a.set.keep && a.set.chan == 5180u && strcmp(a.set.uplink, "en3") == 0 && !a.set.ipv6 && !a.set.tunnel);
    assert(std::string(reinterpret_cast<const char *>(a.set.name), a.set.nameLen) == name && std::string(a.set.pass) == pass);

    HotConf c;
    hotConfStock(&c);
    assert(!hotConfOk(&c) && c.idleMin == 10 && !c.keep && !c.on && c.chan == 0u && c.uplink[0] == 0 && c.ipv6 && !c.tunnel);
    assert(hotTake(&c, &a) == (HOT_RENEW_AP | HOT_RENEW_SHARE) && hotConfOk(&c) && c.idleMin == 30 && c.chan == 5180u);
    assert(hotTake(&c, &a) == HOT_RENEW_NONE);                         // idempotent
    const HotAsk only = ask("set idle=0");
    assert(hotTake(&c, &only) == HOT_RENEW_NONE && c.idleMin == 0 && c.keep && std::string(c.pass) == pass);
    const HotAsk shorter = ask("set name=" + hex("a"));
    assert(hotTake(&c, &shorter) == HOT_RENEW_AP && c.nameLen == 1 && c.name[1] == 0);

    // hotTake renewal mask for tunnel + uplink interaction
    const HotAsk tunOn = ask("set tunnel=1");
    assert(hotTake(&c, &tunOn) == (HOT_RENEW_SHARE | HOT_RENEW_TUNNEL));  // c.uplink was "en3", tunnel forces effective uplink -> auto
    const HotAsk upWhileTun = ask("set uplink=en0");
    assert(hotTake(&c, &upWhileTun) == HOT_RENEW_NONE && strcmp(c.uplink, "en0") == 0);   // effective uplink stays auto while tunnel=1
    const HotAsk tunOff = ask("set tunnel=0");
    assert(hotTake(&c, &tunOff) == (HOT_RENEW_SHARE | HOT_RENEW_TUNNEL)); // effective uplink flips auto -> en0
    const HotAsk upAuto = ask("set uplink=auto");
    assert(hotTake(&c, &upAuto) == HOT_RENEW_SHARE && c.uplink[0] == 0);
    assert(hotTake(&c, &tunOn) == HOT_RENEW_TUNNEL);                      // uplink already auto -> no share rebuild!
    const HotAsk v6On = ask("set ipv6=1");
    assert(hotTake(&c, &v6On) == HOT_RENEW_SHARE && c.ipv6);

    const uint32_t staff[] = { 20u, 12u }, admin[] = { 20u, 80u };
    assert(hotMayAsk(0u, nullptr, 0) && !hotMayAsk(501u, staff, 2) && hotMayAsk(501u, admin, 2));
    assert(hotMaySee(0u, "") && !hotMaySee(501u, "") && !hotMaySee(501u, "/tmp/OPDTouchControl.app/Contents/MacOS/OPDTouchControl") && hotMaySee(501u, HOT_CONTROL_CENTRE));
}

void testFile() {
    HotConf c, d;
    hotConfStock(&c);
    const HotAsk a = ask("set name=" + hex(std::string(32, '\n' + 60)) + " pass=" + hex(std::string(63, '~')) + " keep=1 idle=240 chan=5745 uplink=en4 ipv6=0 tunnel=1");
    assert(hotTake(&c, &a) != HOT_RENEW_NONE);
    assert(c.credGen == 1u);
    c.credGen = 4200000001u;
    c.on = true;
    strcpy(c.boot, "01234567-89AB-CDEF-0123-456789ABCDEF");
    char text[HOT_TEXT];
    const size_t n = hotConfWrite(&c, text, sizeof(text));
    assert(n > 0 && n == strlen(text) && n < sizeof(text) - 1);
    hotConfRead(text, &d);
    assert(memcmp(&c.name, &d.name, sizeof(c.name)) == 0 && strcmp(c.pass, d.pass) == 0 && c.nameLen == d.nameLen && c.passLen == d.passLen);
    assert(d.keep && d.idleMin == 240 && d.on && strcmp(c.boot, d.boot) == 0);
    assert(d.chan == 5745u && strcmp(d.uplink, "en4") == 0 && !d.ipv6 && d.tunnel && d.credGen == 4200000001u);
    assert(hotConfWrite(&c, text, 100) == 0);

    // Backwards compatibility with legacy 6-key settings file (credGen defaults to 0)
    const std::string legacy = "name " + hex("LegacyPad") + "\npass " + hex("12345678") + "\nkeep 1\nidle 15\non 1\nboot BOOT-UUID\n";
    hotConfRead(legacy.c_str(), &d);
    assert(hotConfOk(&d) && d.keep && d.idleMin == 15 && d.on && strcmp(d.boot, "BOOT-UUID") == 0);
    assert(d.chan == 0u && d.uplink[0] == 0 && d.ipv6 && !d.tunnel && d.credGen == 0u);

    // Broken lines leave stock values
    hotConfRead("name zz\npass 6162\nidle 999\nkeep yes\non 1\nchan 5260\nuplink en1\nipv6 2\ntunnel yes\ncred 9999999999\nnonsense\n\nname", &d);
    assert(d.nameLen == 13 && d.passLen == 0 && !hotConfOk(&d) && d.idleMin == 10 && !d.keep && d.on);
    assert(d.chan == 0u && d.uplink[0] == 0 && d.ipv6 && !d.tunnel && d.credGen == 0u);
    hotConfRead("", &d);
    assert(!d.on && !hotConfOk(&d) && d.ipv6 && !d.tunnel);

    // Resume decision
    assert(hotResumes(&c, c.boot) && hotResumes(&c, "other"));
    c.keep = false;
    assert(hotResumes(&c, c.boot) && !hotResumes(&c, "other"));
    c.boot[0] = 0;
    assert(!hotResumes(&c, ""));
    c.keep = true;
    c.on = false;
    assert(!hotResumes(&c, "other"));
    c.on = true;
    c.passLen = 0;
    assert(!hotResumes(&c, "other"));
}

void testWifiQr() {
    char out[256];
    // Independent ZXing / Wi-Fi Alliance expected output for all 5 escaped characters
    const std::string ssid = "a\\b;c,d:e\"f";
    const std::string pass = "p\\;,: \"12";
    const size_t n = hotWifiQr(out, sizeof(out), reinterpret_cast<const uint8_t *>(ssid.data()), ssid.size(), pass.data(), pass.size());
    const std::string expected = "WIFI:T:WPA;S:a\\\\b\\;c\\,d\\:e\\\"f;P:p\\\\\\;\\,\\: \\\"12;;";
    assert(n == expected.size() && std::string(out, n) == expected);

    // UTF-8 SSID preserved verbatim
    const std::string zh = "\xe7\x83\xad\xe7\x82\xb9";
    const size_t zn = hotWifiQr(out, sizeof(out), reinterpret_cast<const uint8_t *>(zh.data()), zh.size(), "abcdefgh", 8);
    assert(std::string(out, zn) == "WIFI:T:WPA;S:\xe7\x83\xad\xe7\x82\xb9;P:abcdefgh;;");

    // Worst-case max 32-byte all-escaped SSID + max 63-byte all-escaped pass: 13 + 64 + 3 + 126 + 2 = 208 bytes
    const std::string maxSsid(32, ';'), maxPass(63, '\\');
    const size_t mn = hotWifiQr(out, sizeof(out), reinterpret_cast<const uint8_t *>(maxSsid.data()), maxSsid.size(), maxPass.data(), maxPass.size());
    assert(mn == 208u);
    assert(hotWifiQr(out, 208u, reinterpret_cast<const uint8_t *>(maxSsid.data()), maxSsid.size(), maxPass.data(), maxPass.size()) == 0u && out[0] == 0);
    assert(hotWifiQr(out, 209u, reinterpret_cast<const uint8_t *>(maxSsid.data()), maxSsid.size(), maxPass.data(), maxPass.size()) == 208u);

    // Invalid inputs rejected
    assert(hotWifiQr(out, sizeof(out), reinterpret_cast<const uint8_t *>("   "), 3, "12345678", 8) == 0u);
    assert(hotWifiQr(out, sizeof(out), reinterpret_cast<const uint8_t *>("ok"), 2, "short", 5) == 0u);
}

HotBridge bridge(const char *name, uint32_t addr, std::initializer_list<const char *> members) {
    HotBridge b = {};
    strcpy(b.name, name);
    b.addr = addr;
    for (const char *m : members) strcpy(b.member[b.members++], m);
    return b;
}

void testChoices() {
    assert(hotPickNet(nullptr, 0) == candNet(77));
    const HotNet home[] = { { ip(127, 0, 0, 1), ip(255, 0, 0, 0) }, { ip(198, 51, 100, 7), ip(255, 255, 255, 0) } };
    assert(hotPickNet(home, 2) == candNet(77));
    const HotNet same[] = { { candNet(77, 20), ip(255, 255, 255, 0) } }, part[] = { { candNet(77, 130), ip(255, 255, 255, 192) } };
    assert(hotPickNet(same, 1) == candNet(78) && hotPickNet(part, 1) == candNet(78));
    const HotNet wide[] = { { candNet(64, 1), ip(255, 255, 240, 0) } };        // 64 to 79
    assert(hotPickNet(wide, 1) == candNet(137));
    const HotNet all[] = { { candNet(0, 1), ip(255, 255, 0, 0) } };
    assert(hotPickNet(all, 1) == 0u);
    const HotNet odd[] = { { ip(203, 0, 113, 1), 0u }, { 0u, 0u } };           // no mask: one address; no address: nothing
    assert(hotPickNet(odd, 2) == candNet(77));

    // hotPickNetPrefer reuses preferred candidate when free, otherwise falls back
    assert(hotPickNetPrefer(home, 2, candNet(137)) == candNet(137));
    assert(hotPickNetPrefer(same, 1, candNet(77)) == candNet(78));
    assert(hotPickNetPrefer(home, 2, candNet(99)) == candNet(77));             // not in candidate list

    const uint32_t gateway = ip(198, 51, 100, 1);
    const HotBridge before[] = { bridge("bridge0", 0u, { "en1" }), bridge("bridge100", ip(203, 0, 113, 1), { "vmenet0" }) };
    const HotBridge now[] = { before[0], before[1], bridge("bridge101", gateway, { "vmenet1" }) };
    assert(hotPickBridge(before, 2, now, 3, gateway) == 2);
    assert(hotPickBridge(before, 2, now, 2, gateway) == -1);
    const HotBridge early[] = { before[0], bridge("bridge100", 0u, { "vmenet1" }) };
    assert(hotPickBridge(before, 1, early, 2, gateway) == -1);
    const HotBridge foreign[] = { bridge("bridge0", gateway, { "en1", "en9" }), bridge("bridge7", gateway, { "vmenet0" }) };
    assert(hotPickBridge(before, 2, foreign, 2, gateway) == -1);
    const HotBridge joined[] = { bridge("bridge100", gateway, { "en5", "vmenet3" }) };
    assert(hotPickBridge(before, 2, joined, 1, gateway) == 0);
    assert(hotPickBridge(before, 2, early, 2, 0u) == -1);
}

// The tablet: the driver as in Opd2515Wifi.cpp, vmnet, PF anchor, and the service that asks hotStep every half second.
struct Tablet {
    HotConf c = {};
    HotSeen s = {};
    HotRun h = {};
    int shareWorks = 1, unshareWorks = 1, joinWorks = 1, leaveWorks = 1, apWorks = 1, apOffWorks = 1, tunnelSyncWorks = 1, pfClearWorks = 1;
    bool pfClearFlushesOnPartialFail = false;                                  // simulates anchor flush succeeding while -k/-X fails
    double joinAdvanceSec = 0.0;                                               // optional clock advance per DO_JOIN to test per-turn guard
    uint32_t nextShareGen = 1u;
    uint32_t rejectChanMhz = 0;                                                // if > 0, AP returns EINVAL when mhz == rejectChanMhz
    double rejectChanUntil = 1e18;                                             // when regRules arrive and EINVAL stops
    uint32_t lastApMhz = 0;
    double interfaceAt = 0;
    int did[10] = {};
    std::string order;

    Tablet() {
        hotConfStock(&c);
        s.kernel = true;
        s.now = 1000;
        s.ap.version = OPD_HOTSPOT_VERSION;
        s.ap.radio = s.ap.ready = s.ap.joined = 1u;
        s.ap.maxClients = 10u;
        s.uplinkReady = true;
        s.pfReady = true;
        s.allowScrub = true;
    }
    void name() { if (s.ap.starts && s.now >= interfaceAt) strcpy(s.ap.ifname, "en2"); }
    bool perform(HotDo what, bool &chanInvalid) {
        chanInvalid = false;
        did[what]++;
        order += "-SsAaJjVv"[what];
        switch (what) {
        case DO_SHARE:
            if (!shareWorks) return false;
            s.shared = true;
            s.shareGen = nextShareGen++;
            strcpy(s.shareUplink, c.tunnel ? "" : c.uplink);
            s.shareIpv6 = c.ipv6;
            if (c.ipv6 && !s.ipv6Prefix[0]) strcpy(s.ipv6Prefix, "fd12:3456:789a::/64");
            if (!c.ipv6) s.ipv6Prefix[0] = 0;
            return true;
        case DO_UNSHARE:
            if (!unshareWorks) return false;
            s.shared = false;
            s.shareStopping = false;
            s.joined = false;
            s.membersUnknown = false;
            s.shareGen = 0u;
            s.shareUplink[0] = 0;
            s.shareIpv6 = false;
            s.ipv6Prefix[0] = 0;
            return true;
        case DO_AP_ON: {
            const uint32_t mhz = hotEffectiveChan(&h, &c);
            lastApMhz = mhz;
            if (!apWorks) return false;
            if (rejectChanMhz != 0 && mhz == rejectChanMhz && s.now < rejectChanUntil) {
                chanInvalid = true;
                return false;
            }
            s.ap.want = 1u; s.ap.why = OPD_HOTSPOT_UP; s.ap.up = 1u; s.ap.starts++;
            s.ap.mhz = mhz ? mhz : 5180u;
            name();
            return true;
        }
        case DO_AP_OFF:
            if (!apOffWorks) return false;
            s.ap.want = 0u; s.ap.why = OPD_HOTSPOT_OFF; s.ap.up = 0u; s.ap.clients = 0u;
            return true;
        case DO_JOIN:    assert(s.shared && s.ap.ifname[0]); s.joined = joinWorks; return s.joined;
        case DO_LEAVE:
            if (!leaveWorks) return false;
            s.joined = false;
            s.membersUnknown = false;
            return true;
        case DO_TUNNEL_SYNC:
            if (!tunnelSyncWorks) return false;
            s.pfLoaded = true;
            s.pfDirty = true;
            return true;
        case DO_TUNNEL_CLEAR:
            if (!pfClearWorks) {
                if (pfClearFlushesOnPartialFail) s.pfLoaded = false;
                s.pfDirty = true;
                return false;
            }
            s.pfLoaded = false;
            s.pfDirty = false;
            return true;
        default: return true;
        }
    }
    void turn() {
        if (!s.shared) s.joined = false;
        name();
        bool joinedUnknown = false;
        for (int i = 0; i < 10; ++i) {
            const HotDo what = hotStep(&h, &s, &c);
            if (what == DO_NOTHING) return;
            if (what == DO_JOIN && !hotTurnAllowJoin(&joinedUnknown, s.membersUnknown)) return;
            bool chanInvalid = false;
            const bool ok = perform(what, chanInvalid);
            hotDone(&h, &c, what, ok, false, chanInvalid, s.now);
            if (what == DO_JOIN && s.membersUnknown && joinAdvanceSec > 0.0) s.now += joinAdvanceSec;
        }
        assert(!"it does not come to rest");
    }
    void run(double seconds) { for (double end = s.now + seconds; s.now < end; s.now += 0.5) turn(); turn(); }
    void on() { hotSwitch(&h, true, s.now); turn(); }
    void off() { hotSwitch(&h, false, s.now); turn(); }
    void lost(uint8_t why) { s.ap.up = 0u; s.ap.want = 0u; s.ap.clients = 0u; s.ap.why = why; }
    bool clean() const { return h.state == HOT_OFF && !h.want && !s.shared && !s.joined && !s.ap.want && !s.pfLoaded && !s.pfDirty && h.tunnelState == TUN_OFF && !hotAwake(&h, &s, c.idleMin); }
};

void testOnOff() {
    Tablet t;
    t.run(5);
    assert(t.order.empty() && t.h.state == HOT_OFF && !hotAwake(&t.h, &t.s, 10));
    t.on();
    assert(t.order == "SAJ" && t.h.state == HOT_UP && hotAwake(&t.h, &t.s, 10));
    t.run(60);
    assert(t.order == "SAJ");
    t.off();
    assert(t.order == "SAJajs" && t.clean() && t.h.ended == END_NONE);
    t.on();
    assert(t.h.state == HOT_UP);
    t.h.renew = true;
    t.turn();
    assert(t.order == "SAJajsSAJA" && t.h.state == HOT_UP);
}

void testNoInterface() {
    Tablet t;
    t.interfaceAt = t.s.now + 5;
    t.on();
    t.run(4);
    assert(t.order == "SA" && t.s.ap.up && !t.s.ap.ifname[0] && t.h.state == HOT_STARTING && t.h.want);
    t.run(1);
    assert(t.order == "SAJ" && t.h.state == HOT_UP);
    t.run(60);
    assert(t.order == "SAJ" && t.h.state == HOT_UP);

    Tablet never;
    never.interfaceAt = 1e9;
    for (int again = 0; again < 2; ++again) {
        never.on();
        never.run(HOT_INTERFACE - 1);
        assert(never.h.state == HOT_STARTING && never.h.want);
        never.run(2);
        assert(never.clean() && never.h.ended == END_INTERFACE && strcmp(hotEndWord(never.h.ended), "interface") == 0 && never.did[DO_JOIN] == 0);
    }
}

void testForeignAccessPoint() {
    Tablet t;
    t.s.ap.want = t.s.ap.up = 1u;
    t.run(5);
    assert(t.order.empty() && t.h.state == HOT_OFF);
    t.off();
    assert(t.order == "a" && t.clean());
}

void testGoodbye() {
    Tablet t;
    t.on();
    hotSwitch(&t.h, false, t.s.now);
    assert(hotStep(&t.h, &t.s, &t.c) == DO_AP_OFF);
    t.s.ap.want = 0u;
    assert(hotStep(&t.h, &t.s, &t.c) == DO_NOTHING && t.h.state == HOT_STOPPING);
    t.s.now += HOT_GOODBYE;
    assert(hotStep(&t.h, &t.s, &t.c) == DO_LEAVE);

    // Fast stop (during 3s goodbye) + uplink/IPv6 edit + restart MUST rebuild stale vmnet share!
    {
        Tablet fast;
        fast.on();
        assert(fast.s.shared && fast.s.shareIpv6 && fast.s.shareUplink[0] == 0);
        hotSwitch(&fast.h, false, fast.s.now);
        assert(hotStep(&fast.h, &fast.s, &fast.c) == DO_AP_OFF);
        fast.s.ap.want = 0u;                                                   // driver still broadcasting goodbye (ap.up == 1)
        assert(hotStep(&fast.h, &fast.s, &fast.c) == DO_NOTHING && fast.s.shared && fast.s.joined);
        // Edit ipv6=0 and uplink=en3 while stopped inside goodbye window, then immediately restart
        const HotAsk edit = ask("set ipv6=0 uplink=en3");
        assert(hotTake(&fast.c, &edit) == HOT_RENEW_SHARE);
        fast.order.clear();
        fast.on();
        // Must DO_LEAVE -> DO_UNSHARE -> DO_SHARE -> DO_AP_ON -> DO_JOIN (never reuse stale share!)
        assert(fast.order == "jsSAJ");
        assert(fast.h.state == HOT_UP && fast.s.shared && !fast.s.shareIpv6 && strcmp(fast.s.shareUplink, "en3") == 0);
    }
}

void testIdle() {
    Tablet t;
    t.on();
    t.s.ap.clients = 1u;
    t.run(3600);
    assert(t.h.state == HOT_UP && hotLeft(&t.h, &t.s, t.c.idleMin) == -1);
    t.s.ap.clients = 0u;
    t.run(599);
    assert(t.h.state == HOT_UP && hotAwake(&t.h, &t.s, t.c.idleMin) && hotLeft(&t.h, &t.s, t.c.idleMin) <= 2);
    t.run(3);
    assert(t.clean() && t.h.ended == END_IDLE);
    t.on();
    assert(t.h.ended == END_NONE && t.h.state == HOT_UP && hotLeft(&t.h, &t.s, t.c.idleMin) == 600);

    t.c.idleMin = 30;
    t.run(1700);
    assert(t.h.state == HOT_UP && hotAwake(&t.h, &t.s, t.c.idleMin));
    t.off();
    t.on();
    t.c.idleMin = 0;
    t.run(599);
    assert(hotAwake(&t.h, &t.s, t.c.idleMin));
    t.run(3);
    assert(t.h.state == HOT_UP && !hotAwake(&t.h, &t.s, t.c.idleMin));
    t.s.ap.clients = 2u;
    t.turn();
    assert(hotAwake(&t.h, &t.s, t.c.idleMin));
}

void testSleepAndWifi() {
    Tablet t;
    t.on();
    t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_WAITING; t.s.joined = false;
    t.turn();
    assert(t.did[DO_AP_ON] == 1 && t.did[DO_JOIN] == 2 && t.h.state == HOT_STARTING);
    t.s.ap.up = 1u; t.s.ap.why = OPD_HOTSPOT_UP;
    t.turn();
    assert(t.h.state == HOT_UP);
    t.s.now += 60;
    t.s.shared = false;
    t.s.shareStopping = true;                                                  // mirrors look() when bridge vanishes while shareRef != NULL
    t.s.joined = false;
    t.turn();
    assert(t.did[DO_UNSHARE] == 1 && t.did[DO_SHARE] == 2 && t.did[DO_JOIN] == 3 && t.did[DO_AP_ON] == 1 && t.did[DO_AP_OFF] == 0 && t.h.state == HOT_UP);
    t.s.ap.radio = 0u;
    t.run(5);
    assert(t.h.state == HOT_NO_WIFI && t.did[DO_AP_OFF] == 1 && t.h.want && !t.s.ap.want && !hotAwake(&t.h, &t.s, t.c.idleMin));
    t.s.ap.radio = 1u;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_AP_ON] == 2);
    t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_RADAR;
    t.run(30);
    assert(t.h.state == HOT_BAD_CHANNEL && t.h.want && !hotAwake(&t.h, &t.s, t.c.idleMin));
    t.s.ap.up = 1u; t.s.ap.why = OPD_HOTSPOT_UP;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_AP_ON] == 2);
    t.s.ap.ready = 0u;
    t.turn();
    assert(t.h.state == HOT_NOT_READY);
}

void testTroubles() {
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_RESTART); t.turn();
      assert(t.h.want && t.did[DO_AP_ON] == 1);
      t.run(1);
      hotSwitch(&t.h, true, t.s.now);                                          // duplicate `on` MUST NOT clear 15s restart wait!
      t.run(13); assert(t.did[DO_AP_ON] == 1);
      t.run(2); assert(t.did[DO_AP_ON] == 2 && t.h.state == HOT_UP);
      t.lost(OPD_HOTSPOT_RESTART); t.turn(); assert(t.clean() && t.h.ended == END_RESTARTS); }
    { Tablet t; t.c.idleMin = 0; t.on(); t.lost(OPD_HOTSPOT_RESTART); t.run(700); t.lost(OPD_HOTSPOT_RESTART); t.run(20);
      assert(t.h.state == HOT_UP); }
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_FIRMWARE); t.turn(); assert(t.clean() && t.h.ended == END_REFUSED); }
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_OFF); t.turn(); assert(t.clean() && t.h.ended == END_OUTSIDE && t.did[DO_AP_ON] == 1); }
    { Tablet t; t.shareWorks = 0; t.on(); assert(t.h.want && t.did[DO_SHARE] == 1);
      t.run(60); assert(t.clean() && t.h.ended == END_SHARE && t.did[DO_SHARE] == HOT_TRIES && t.did[DO_AP_ON] == 0);
      t.shareWorks = 1; t.on(); assert(t.h.state == HOT_UP && t.h.ended == END_NONE); }
    { Tablet t; t.joinWorks = 0; t.on(); t.run(60); assert(t.clean() && t.h.ended == END_BRIDGE && t.did[DO_JOIN] == HOT_TRIES); }
    { Tablet t; t.apWorks = 0; t.on(); t.run(60); assert(t.clean() && t.h.ended == END_REFUSED && t.did[DO_AP_ON] == HOT_TRIES); }
    { Tablet t; t.s.ap.stuck = 1u; t.on(); assert(t.clean() && t.h.ended == END_STUCK && t.did[DO_AP_ON] == 0); }
    { Tablet t; t.s.kernel = false; t.on(); assert(t.clean() && t.h.ended == END_KERNEL && t.order.empty()); }
    HotRun h = {};
    hotSwitch(&h, true, 0);
    for (int i = 0; i < 20; ++i) hotDone(&h, nullptr, DO_AP_ON, false, true, false, i);
    assert(h.want && !h.asked);

    // unshareWorks = 0 and leaveWorks = 0 back off cleanly without spinning and recover once succeeding
    {
        Tablet t;
        t.on();
        t.leaveWorks = 0;
        t.unshareWorks = 0;
        t.off();
        assert(t.h.state == HOT_STOPPING && t.s.joined && t.did[DO_LEAVE] == 1 && t.did[DO_UNSHARE] == 0);
        t.run(1.5);
        assert(t.did[DO_LEAVE] == 1 && t.s.joined);                            // still inside backoff
        t.leaveWorks = 1;
        t.run(1.0);
        assert(!t.s.joined && t.s.shared && t.did[DO_UNSHARE] == 1 && t.h.state == HOT_STOPPING);
        t.run(4.0);
        assert(t.did[DO_UNSHARE] == 1 && t.s.shared);                          // still inside 5s unshare backoff
        t.unshareWorks = 1;
        t.run(2.0);
        assert(t.clean() && t.did[DO_UNSHARE] == 2);
    }

    // DO_AP_OFF failure respects HOT_AP_AGAIN backoff in BOTH hotDown() and !ap.radio (never spins 10x in one turn)
    {
        Tablet t;
        t.on();
        t.apOffWorks = 0;
        t.off();
        assert(t.h.state == HOT_STOPPING && t.did[DO_AP_OFF] == 1 && t.s.ap.want);
        t.run(1.5);
        assert(t.did[DO_AP_OFF] == 1);                                         // still inside 2s backoff
        t.apOffWorks = 1;
        t.run(1.0);
        assert(t.clean() && t.did[DO_AP_OFF] == 2);
    }
    {
        Tablet t;
        t.on();
        t.apOffWorks = 0;
        t.s.ap.radio = 0u;
        t.turn();
        assert(t.h.state == HOT_NO_WIFI && t.did[DO_AP_OFF] == 1 && t.s.ap.want);
        t.run(1.5);
        assert(t.did[DO_AP_OFF] == 1);
        t.apOffWorks = 1;
        t.run(1.0);
        assert(t.h.state == HOT_NO_WIFI && !t.s.ap.want && t.did[DO_AP_OFF] == 2);
    }

    // membersUnknown == true on startup MUST NOT report HOT_UP, MUST emit DO_JOIN only ONCE per turn even with +3s
    // clock jump inside turn() (via hotTurnAllowJoin), and on teardown MUST emit DO_LEAVE
    {
        Tablet t;
        t.on();
        assert(t.h.state == HOT_UP);
        t.s.joined = false;
        t.s.membersUnknown = true;
        t.joinAdvanceSec = 3.0;                                                // > HOT_JOIN_AGAIN (2s), proves hotTurnAllowJoin blocks 2nd join!
        t.order.clear();
        t.turn();
        assert(t.order == "J" && t.h.state == HOT_STARTING);
        t.joinAdvanceSec = 0.0;
        t.s.membersUnknown = false;
        t.s.now += HOT_JOIN_AGAIN;
        t.turn();
        assert(t.h.state == HOT_UP);

        // Teardown with membersUnknown == true and joined == false MUST emit DO_LEAVE
        t.s.joined = false;
        t.s.membersUnknown = true;
        t.h.want = false;
        t.s.ap.want = 0u;
        t.s.ap.up = 0u;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_LEAVE);
    }

    // shareStopping == true with shared == false MUST prevent hotDown() from returning HOT_OFF (emits DO_UNSHARE)
    // and startup hotStep() MUST emit DO_UNSHARE instead of DO_SHARE!
    {
        Tablet t;
        t.s.shared = false;
        t.s.shareStopping = true;
        t.h.want = false;
        t.unshareWorks = 0;
        t.order.clear();
        t.turn();
        assert(t.order == "s" && t.h.state == HOT_STOPPING && t.s.shareStopping);
        t.unshareWorks = 1;
        t.run(5.5);
        assert(t.clean() && !t.s.shareStopping && t.did[DO_UNSHARE] == 2);

        Tablet startStop;
        startStop.s.shared = false;
        startStop.s.shareStopping = true;
        hotSwitch(&startStop.h, true, startStop.s.now);
        assert(hotStep(&startStop.h, &startStop.s, &startStop.c) == DO_UNSHARE && startStop.h.state == HOT_STARTING);
    }
}

void testChanFallback() {
    // 1. Early-boot EINVAL grace (< 15s): regRules arrive at t+6s -> succeeds on chosen channel without fallback.
    {
        Tablet t;
        t.c.chan = 5180u;
        t.rejectChanMhz = 5180u;
        t.rejectChanUntil = t.s.now + 6.0;
        t.on();
        t.run(4.0);
        assert(t.h.want && t.h.state == HOT_STARTING && !t.h.chanFallback && hotEffectiveChan(&t.h, &t.c) == 5180u);
        t.run(4.0);
        assert(t.h.state == HOT_UP && !t.h.chanFallback && t.lastApMhz == 5180u && t.s.ap.mhz == 5180u && t.h.ended == END_NONE);
    }
    // 2. Persistent country EINVAL (>= 15s): falls back to auto (mhz=0, chanFallback=true) instead of END_REFUSED.
    {
        Tablet t;
        t.c.chan = 5825u;
        t.rejectChanMhz = 5825u;
        t.on();
        t.run(14.0);
        assert(t.h.want && t.h.state == HOT_STARTING && !t.h.chanFallback);
        t.run(4.0);
        assert(t.h.state == HOT_UP && t.h.chanFallback && hotEffectiveChan(&t.h, &t.c) == 0u && t.lastApMhz == 0u && t.h.ended == END_NONE);
        char text[HOT_TEXT];
        assert(hotAnswer(text, sizeof(text), &t.h, &t.s, &t.c, false) > 0);
        assert(std::string(text).find(" chan=5825 chanbad=1 ") != std::string::npos);
    }
    // 3. Async driver OPD_HOTSPOT_CHANNEL while not joined triggers fallback to auto;
    //    switching from a rejected channel to a new channel (renew == true) MUST try the new channel first!
    {
        Tablet t;
        t.c.chan = 5745u;
        t.s.ap.joined = 0u;
        t.on();
        assert(t.h.state == HOT_UP && t.lastApMhz == 5745u);
        t.s.ap.up = 0u;
        t.s.ap.why = OPD_HOTSPOT_CHANNEL;
        // User switches from rejected 5745 -> 5180 while kernel still reports stale OPD_HOTSPOT_CHANNEL:
        t.c.chan = 5180u;
        t.h.chanFallback = false;
        t.h.renew = true;
        t.turn();
        assert(t.lastApMhz == 5180u && !t.h.chanFallback && t.h.state == HOT_UP);
        // If 5180 itself later reports OPD_HOTSPOT_CHANNEL (h.asked && !h.renew), fallback triggers cleanly:
        t.s.ap.up = 0u;
        t.s.ap.why = OPD_HOTSPOT_CHANNEL;
        t.turn();
        assert(t.h.chanFallback && t.lastApMhz == 0u && t.h.state == HOT_UP);
    }
    // 4. Running AP whose password + channel are changed together to an EINVAL channel:
    //    MUST immediately stop the old-password AP (DO_AP_OFF) during the 15s grace window instead of leaving it up!
    {
        Tablet t;
        t.on();
        assert(t.h.state == HOT_UP && t.s.ap.want && t.s.ap.up);
        const HotAsk edit = ask("set pass=" + hex("RotatedPass77") + " chan=5825");
        assert((hotTake(&t.c, &edit) & HOT_RENEW_AP) != 0u);
        t.h.renew = true;
        t.rejectChanMhz = 5825u;
        t.order.clear();
        t.turn();
        assert(t.order == "Aa" && !t.s.ap.want && !t.s.ap.up && t.h.state == HOT_STARTING && !t.h.chanFallback);
        // After 15s grace window, falls back cleanly to Auto and brings up the new-password AP:
        t.run(18.0);
        assert(t.h.state == HOT_UP && t.h.chanFallback && t.lastApMhz == 0u && t.s.ap.want);
    }
    // 5. Fast off (DO_AP_OFF fails) -> password + EINVAL channel edit -> immediate restart:
    //    MUST also immediately stop the stale old-password AP on first EINVAL (and respect nextApOff backoff if DO_AP_OFF fails)!
    {
        Tablet t;
        t.on();
        t.apOffWorks = 0;
        t.off();
        assert(!t.h.want && !t.h.asked && t.s.ap.want);
        const HotAsk edit = ask("set pass=" + hex("RotatedPass88") + " chan=5825");
        assert((hotTake(&t.c, &edit) & HOT_RENEW_AP) != 0u);
        t.rejectChanMhz = 5825u;
        t.order.clear();
        t.on();
        assert(t.order == "Aa" && t.s.ap.want && t.h.state == HOT_STARTING);   // DO_AP_OFF failed -> backed off (no spin!)
        t.apOffWorks = 1;
        t.s.now += HOT_AP_AGAIN;
        t.order.clear();
        t.turn();
        assert(t.order == "aA" && !t.s.ap.want && !t.s.ap.up && t.h.state == HOT_STARTING);
    }
    // 6. First EINVAL sets nextAp backoff, then on the very next poll pinned uplink drops AND/OR bridge vanishes
    //    (shareStopping=true): DO_AP_OFF uses independent nextApOff and MUST stop old AP immediately (0s delay, before DO_UNSHARE)!
    {
        Tablet t;
        strcpy(t.c.uplink, "en5");
        t.on();
        const HotAsk edit = ask("set pass=" + hex("RotatedPass99") + " chan=5825");
        assert((hotTake(&t.c, &edit) & HOT_RENEW_AP) != 0u);
        t.h.renew = true;
        t.rejectChanMhz = 5825u;
        // Simulate first EINVAL returning (nextAp = now + 2, nextApOff = 0), followed immediately by uplink drop
        bool chanInvalid = false;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_AP_ON);
        assert(!t.perform(DO_AP_ON, chanInvalid) && chanInvalid);
        hotDone(&t.h, &t.c, DO_AP_ON, false, false, true, t.s.now);
        assert(t.h.nextAp > t.s.now && t.h.nextApOff <= t.s.now);
        t.s.uplinkReady = false;
        t.s.joined = false;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_AP_OFF);
        // Also when uplink stays up but bridge vanishes (shareStopping=true) right after EINVAL:
        t.s.uplinkReady = true;
        t.s.shared = false;
        t.s.shareStopping = true;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_AP_OFF);
        // If that DO_AP_OFF fails and 0.5s later user toggles IPv6 (renewShare=true) while still in nextApOff backoff:
        // MUST return DO_NOTHING (never fall through to 5s DO_UNSHARE!), then DO_AP_OFF once backoff expires!
        hotDone(&t.h, &t.c, DO_AP_OFF, false, false, false, t.s.now);
        t.s.now += 0.5;
        t.c.ipv6 = false;
        t.h.renewShare = true;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_NOTHING);
        // Even if the bridge reappears (shared=true, shareStopping=false) during nextApOff backoff:
        // MUST STILL return DO_NOTHING (never DO_LEAVE/DO_UNSHARE) and retry DO_AP_OFF once backoff expires!
        t.s.shared = true;
        t.s.shareStopping = false;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_NOTHING);
        t.s.now += HOT_AP_AGAIN;
        assert(hotStep(&t.h, &t.s, &t.c) == DO_AP_OFF);
    }
    // 7. DO_AP_OFF fails (sets nextApOff > 0), then driver stops AP on its own (ap.want = 0), then new DO_AP_ON succeeds:
    //    stale nextApOff MUST be cleared (both on !ap.want and on DO_AP_ON success) and NEVER shut down the newly started AP!
    {
        // 7a. Wi-Fi radio off -> DO_AP_OFF fails -> driver stops AP on its own -> radio returns -> stays HOT_UP!
        Tablet t;
        t.on();
        t.apOffWorks = 0;
        t.s.ap.radio = 0u;
        t.turn();
        assert(t.h.nextApOff > 0 && t.s.ap.want);
        t.s.ap.want = 0u; t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_OFF; t.s.joined = false;
        t.s.ap.radio = 1u;
        t.apOffWorks = 1;
        t.order.clear();
        t.turn();
        assert(t.h.state == HOT_UP && t.h.ended == END_NONE && t.h.nextApOff == 0 && t.did[DO_AP_OFF] == 1);
    }
    {
        // 7b. Channel EINVAL + DO_AP_OFF fails -> driver stops AP on its own -> regRules arrive -> stays HOT_UP!
        Tablet t;
        t.on();
        const HotAsk edit = ask("set pass=" + hex("FreshPass11") + " chan=5825");
        assert((hotTake(&t.c, &edit) & HOT_RENEW_AP) != 0u);
        t.h.renew = true;
        t.rejectChanMhz = 5825u;
        t.apOffWorks = 0;
        t.turn();
        assert(t.h.nextApOff > 0 && t.s.ap.want);
        t.s.ap.want = 0u; t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_OFF; t.s.joined = false;
        t.rejectChanMhz = 0u;
        t.apOffWorks = 1;
        t.s.now += HOT_AP_AGAIN;
        t.order.clear();
        t.turn();
        assert(t.h.state == HOT_UP && t.h.ended == END_NONE && t.h.nextApOff == 0 && t.order == "AJ");
    }
}

void testUplinkPinning() {
    Tablet t;
    strcpy(t.c.uplink, "en5");
    t.s.uplinkReady = false;
    t.on();
    t.run(10.0);
    // Must stay in HOT_NO_UPLINK and never silently start sharing on another interface.
    assert(t.h.state == HOT_NO_UPLINK && t.h.want && t.did[DO_SHARE] == 0 && !hotAwake(&t.h, &t.s, t.c.idleMin));
    // Pinned uplink returns -> comes up cleanly.
    t.s.uplinkReady = true;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_SHARE] == 1 && t.did[DO_AP_ON] == 1 && t.did[DO_JOIN] == 1);
    // Switching uplink renews vmnet share WITHOUT stopping AP!
    const HotAsk sw = ask("set uplink=en3");
    assert(hotTake(&t.c, &sw) == HOT_RENEW_SHARE);
    t.h.renewShare = true;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_UNSHARE] == 1 && t.did[DO_SHARE] == 2 && t.did[DO_JOIN] == 2 && t.did[DO_AP_OFF] == 0 && t.did[DO_AP_ON] == 1);

    // HOT_NO_UPLINK with credential renew stops stale AP (DO_LEAVE -> DO_AP_OFF) instead of leaving old credentials live
    t.s.uplinkReady = false;
    const HotAsk newPass = ask("set pass=" + hex("NewSecret99"));
    assert((hotTake(&t.c, &newPass) & HOT_RENEW_AP) != 0);
    t.h.renew = true;
    t.order.clear();
    t.turn();
    assert(t.order == "ja" && !t.s.joined && !t.s.ap.want && !t.s.ap.up && t.h.state == HOT_NO_UPLINK);
    t.s.uplinkReady = true;
    t.order.clear();
    t.turn();
    assert(t.order == "AJ" && t.h.state == HOT_UP && t.s.ap.up && t.s.joined);

    // HOT_NO_UPLINK with shareStopping == true & ap.want == 1 emits DO_AP_OFF; AP stopped + PF clear fail MUST NOT retain HOT_UP!
    {
        Tablet noUpStop;
        strcpy(noUpStop.c.uplink, "en5");
        noUpStop.on();
        assert(noUpStop.h.state == HOT_UP && noUpStop.s.ap.want);
        noUpStop.s.uplinkReady = false;
        noUpStop.s.shareStopping = true;
        noUpStop.s.pfDirty = true;
        noUpStop.pfClearWorks = 0;
        noUpStop.order.clear();
        noUpStop.turn();
        assert(noUpStop.order == "jav" && !noUpStop.s.joined && !noUpStop.s.ap.want && noUpStop.h.state == HOT_NO_UPLINK);
    }
}

void testTunnelLifecycle() {
    HotTunnelTarget u4 = {}, u5 = {}, u5New = {};
    u4.active = true; strcpy(u4.ifname, "utun4"); u4.ifindex = 12u; u4.ipv4 = ip(203, 0, 113, 2); u4.mtu = 1420u;
    u5.active = true; strcpy(u5.ifname, "utun5"); u5.ifindex = 13u; u5.ipv4 = ip(203, 0, 113, 3); u5.mtu = 1400u;
    u5New = u5; u5New.ifindex = 14u;
    assert(hotTunnelSame(&u4, &u4) && !hotTunnelSame(&u4, &u5) && !hotTunnelSame(&u5, &u5New));

    Tablet t;
    t.c.tunnel = true;
    t.s.tunnel = u4;
    t.on();
    assert(t.order == "SVAJ" && t.h.state == HOT_UP && t.h.tunnelState == TUN_ACTIVE && t.h.pfApplied && !t.h.pfAppliedWaiting);
    assert(t.did[DO_TUNNEL_SYNC] == 1 && t.h.pfAppliedShareGen == t.s.shareGen && t.h.pfAppliedAllowScrub);

    // Tunnel drops -> fail-closed waiting rules synced; AP and vmnet stay alive (zero client kick)!
    t.s.tunnel = {};
    t.turn();
    assert(t.h.state == HOT_UP && t.h.tunnelState == TUN_WAITING && t.h.pfApplied && t.h.pfAppliedWaiting);
    assert(t.did[DO_TUNNEL_SYNC] == 2 && t.did[DO_LEAVE] == 0 && t.did[DO_AP_OFF] == 0 && t.did[DO_UNSHARE] == 0);

    // Bridge rebuild (IPv6 toggle) during tunnel waiting -> MUST run DO_TUNNEL_SYNC BEFORE DO_JOIN!
    t.c.ipv6 = false;
    t.order.clear();
    t.turn();
    assert(t.order == "jsSVJ");
    assert(t.h.state == HOT_UP && t.h.tunnelState == TUN_WAITING && t.h.pfAppliedShareGen == t.s.shareGen);
    assert(t.did[DO_AP_OFF] == 0);

    // Tunnel reconnects on utun5 -> hot-swapped seamlessly
    t.s.tunnel = u5;
    t.turn();
    assert(t.h.state == HOT_UP && t.h.tunnelState == TUN_ACTIVE && !t.h.pfAppliedWaiting && t.did[DO_TUNNEL_SYNC] == 4);
    assert(t.did[DO_AP_OFF] == 0 && t.did[DO_UNSHARE] == 1);

    // allowScrub change forces DO_TUNNEL_SYNC re-sync
    t.s.allowScrub = false;
    t.order.clear();
    t.turn();
    assert(t.order == "V" && !t.h.pfAppliedAllowScrub && t.h.tunnelState == TUN_ACTIVE);
    t.s.allowScrub = true;
    t.turn();
    assert(t.h.pfAppliedAllowScrub);

    // Bridge rebuild (IPv6 re-enabled) during tunnel active -> MUST run DO_TUNNEL_SYNC BEFORE DO_JOIN!
    t.c.ipv6 = true;
    t.order.clear();
    t.turn();
    assert(t.order == "jsSVJ");
    assert(t.h.state == HOT_UP && t.h.tunnelState == TUN_ACTIVE && t.h.pfAppliedShareGen == t.s.shareGen);

    // ULA prefix change on same share -> forces DO_TUNNEL_SYNC
    strcpy(t.s.ipv6Prefix, "fd99:8877:6655::/64");
    t.order.clear();
    t.turn();
    assert(t.order == "V" && strcmp(t.h.pfAppliedIpv6Prefix, "fd99:8877:6655::/64") == 0);

    // utun5 recreated with new ifindex -> triggers resync
    t.s.tunnel = u5New;
    t.order.clear();
    t.turn();
    assert(t.order == "V" && t.did[DO_AP_OFF] == 0);

    // Disable tunnel while hotspot stays up -> DO_TUNNEL_CLEAR without AP/share teardown
    t.c.tunnel = false;
    t.turn();
    assert(t.h.state == HOT_UP && t.h.tunnelState == TUN_OFF && !t.s.pfLoaded && !t.s.pfDirty && !t.h.pfApplied && t.did[DO_TUNNEL_CLEAR] == 1);
    assert(t.did[DO_AP_OFF] == 0);

    // Re-enable tunnel, then turn hotspot off -> DO_AP_OFF -> DO_LEAVE -> DO_UNSHARE -> DO_TUNNEL_CLEAR
    t.c.tunnel = true;
    t.turn();
    assert(t.s.pfLoaded && t.h.pfApplied && t.h.tunnelState == TUN_ACTIVE);
    t.off();
    assert(t.clean() && t.did[DO_TUNNEL_CLEAR] == 2);

    // PF partial clear failure (anchor flushed, kill/token release failed) -> re-enabling tunnel MUST force DO_TUNNEL_SYNC!
    {
        Tablet pc;
        pc.c.tunnel = true;
        pc.s.tunnel = u4;
        pc.on();
        assert(pc.h.state == HOT_UP && pc.h.tunnelState == TUN_ACTIVE && pc.h.pfApplied);
        pc.c.tunnel = false;
        pc.pfClearWorks = 0;
        pc.pfClearFlushesOnPartialFail = true;
        pc.order.clear();
        pc.turn();
        // Anchor was flushed (pfLoaded=false) while pfDirty=true; pfApplied MUST be false and tunnelState MUST report TUN_ERROR until clear succeeds!
        assert(pc.order == "v" && !pc.s.pfLoaded && pc.s.pfDirty && !pc.h.pfApplied && pc.h.tunnelState == TUN_ERROR);
        // Re-enable tunnel immediately -> must NOT skip DO_TUNNEL_SYNC!
        pc.c.tunnel = true;
        pc.h.nextTunnel = 0;
        pc.order.clear();
        pc.turn();
        assert(pc.order == "V" && pc.s.pfLoaded && pc.h.pfApplied && pc.h.tunnelState == TUN_ACTIVE);
    }

    // DO_UNSHARE resets tunnelState (never reports stale TUN_ACTIVE while recreate fails!)
    {
        Tablet un;
        un.c.tunnel = true;
        un.s.tunnel = u4;
        un.on();
        assert(un.h.tunnelState == TUN_ACTIVE);
        un.c.ipv6 = false;
        un.shareWorks = 0;
        un.order.clear();
        un.turn();
        assert(un.order == "jsS" && !un.s.shared && !un.h.pfApplied && un.h.tunnelState == TUN_ERROR && un.h.state == HOT_STARTING);
    }

    // hotDown with pfDirty = true, pfLoaded = false (token-only rollback residue) MUST run DO_TUNNEL_CLEAR before HOT_OFF
    {
        Tablet dirty;
        dirty.c.tunnel = true;
        dirty.s.pfLoaded = false;
        dirty.s.pfDirty = true;
        dirty.h.want = false;
        dirty.order.clear();
        dirty.turn();
        assert(dirty.order == "v" && dirty.clean());
    }

    // Wi-Fi off emits DO_LEAVE BEFORE DO_TUNNEL_CLEAR
    {
        Tablet wifiOff;
        wifiOff.c.tunnel = true;
        wifiOff.s.tunnel = u4;
        wifiOff.on();
        assert(wifiOff.s.joined && wifiOff.s.pfLoaded);
        wifiOff.s.ap.radio = 0u;
        wifiOff.order.clear();
        wifiOff.turn();
        assert(wifiOff.order == "ajv" && !wifiOff.s.joined && !wifiOff.s.pfLoaded && !wifiOff.s.pfDirty && wifiOff.h.state == HOT_NO_WIFI && wifiOff.h.tunnelState == TUN_OFF);
    }

    // Cold-start with missing root PF anchor -> TUN_ERROR, NEVER starts AP or joins bridge!
    {
        Tablet noPf;
        noPf.c.tunnel = true;
        noPf.s.pfReady = false;
        noPf.s.tunnel = u4;
        noPf.on();
        assert(noPf.h.state == HOT_STARTING && noPf.h.tunnelState == TUN_ERROR && noPf.did[DO_TUNNEL_SYNC] == 0 && noPf.did[DO_AP_ON] == 0 && noPf.did[DO_JOIN] == 0 && !noPf.s.pfLoaded);
    }

    // Hot-enable tunnel on running hotspot with missing root anchor -> TUN_ERROR + DO_LEAVE (fail-closed!)
    {
        Tablet hotNoPf;
        hotNoPf.on();
        assert(hotNoPf.h.state == HOT_UP && hotNoPf.s.joined);
        hotNoPf.c.tunnel = true;
        hotNoPf.s.pfReady = false;
        hotNoPf.s.tunnel = u4;
        hotNoPf.order.clear();
        hotNoPf.turn();
        assert(hotNoPf.order == "j" && !hotNoPf.s.joined && hotNoPf.h.tunnelState == TUN_ERROR && hotNoPf.h.state == HOT_STARTING);
        // Never advertises tunnelif while in error state
        char text[HOT_TEXT];
        assert(hotAnswer(text, sizeof(text), &hotNoPf.h, &hotNoPf.s, &hotNoPf.c, false) > 0);
        assert(std::string(text).find(" tunstate=error tunif= ") != std::string::npos);
    }

    // Hot-enable tunnel on running hotspot when first DO_TUNNEL_SYNC fails -> TUN_ERROR + DO_LEAVE, recovers after 2s!
    {
        Tablet hotFail;
        hotFail.on();
        assert(hotFail.h.state == HOT_UP && hotFail.s.joined);
        hotFail.c.tunnel = true;
        hotFail.s.tunnel = u4;
        hotFail.tunnelSyncWorks = 0;
        hotFail.order.clear();
        hotFail.turn();
        assert(hotFail.order == "Vj" && !hotFail.s.joined && !hotFail.h.pfApplied && hotFail.h.tunnelState == TUN_ERROR && hotFail.h.state == HOT_STARTING);
        // Verify premature ACTIVE/WAITING is never reported before sync succeeds
        char text[HOT_TEXT];
        assert(hotAnswer(text, sizeof(text), &hotFail.h, &hotFail.s, &hotFail.c, false) > 0);
        assert(std::string(text).find(" tunstate=error tunif= ") != std::string::npos);
        // PF succeeds after retry window -> TUN_ACTIVE + DO_JOIN -> HOT_UP
        hotFail.tunnelSyncWorks = 1;
        hotFail.order.clear();
        hotFail.run(2.5);
        assert(hotFail.order == "VJ" && hotFail.h.state == HOT_UP && hotFail.s.joined && hotFail.h.tunnelState == TUN_ACTIVE && hotFail.h.pfApplied);
    }

    // Initial DO_TUNNEL_SYNC failure must NOT bring AP up before PF anchor loads; sets TUN_ERROR and retries after 2s
    {
        Tablet retryPf;
        retryPf.c.tunnel = true;
        retryPf.s.tunnel = u4;
        retryPf.tunnelSyncWorks = 0;
        retryPf.on();
        assert(retryPf.h.state == HOT_STARTING && retryPf.h.tunnelState == TUN_ERROR && retryPf.did[DO_TUNNEL_SYNC] == 1 && retryPf.did[DO_AP_ON] == 0);
        retryPf.tunnelSyncWorks = 1;
        retryPf.run(2.5);
        assert(retryPf.h.state == HOT_UP && retryPf.h.tunnelState == TUN_ACTIVE && retryPf.did[DO_TUNNEL_SYNC] == 2 && retryPf.did[DO_AP_ON] == 1 && retryPf.s.pfLoaded);
    }

    // Implicit DO_LEAVE -> unshare() (shared drops to false without DO_UNSHARE) resets pfApplied and tunnelState
    {
        Tablet imp;
        imp.c.tunnel = true;
        imp.s.tunnel = u4;
        imp.on();
        assert(imp.h.pfApplied && imp.h.tunnelState == TUN_ACTIVE);
        imp.s.shared = false;
        imp.s.joined = false;
        imp.shareWorks = 0;
        imp.order.clear();
        imp.turn();
        assert(!imp.h.pfApplied && imp.h.tunnelState == TUN_ERROR && imp.h.state == HOT_STARTING);
        imp.s.now += HOT_SHARE_AGAIN;
        imp.turn();
        assert(imp.order == "S" && !imp.h.pfApplied && imp.h.tunnelState == TUN_ERROR && imp.h.state == HOT_STARTING);
    }

    // PF-error (!pfReady and sync-fail backoff) with renew == true stops stale running AP (DO_LEAVE -> DO_AP_OFF)
    {
        Tablet pfRenew;
        pfRenew.c.tunnel = true;
        pfRenew.s.tunnel = u4;
        pfRenew.on();
        assert(pfRenew.h.state == HOT_UP && pfRenew.s.ap.up && pfRenew.s.joined && pfRenew.s.pfLoaded);
        pfRenew.s.pfReady = false;
        pfRenew.pfClearWorks = 0;                                              // PF cleanup fails after AP stops!
        pfRenew.s.joined = false;
        pfRenew.s.membersUnknown = true;                                       // also tests membersUnknown -> DO_LEAVE on PF error
        pfRenew.h.renew = true;
        pfRenew.order.clear();
        pfRenew.turn();
        assert(pfRenew.order == "jav" && !pfRenew.s.joined && !pfRenew.s.membersUnknown && !pfRenew.s.ap.want && pfRenew.h.tunnelState == TUN_ERROR && pfRenew.h.state == HOT_STARTING);

        Tablet syncRenew;
        syncRenew.on();
        syncRenew.c.tunnel = true;
        syncRenew.s.tunnel = u4;
        syncRenew.tunnelSyncWorks = 0;
        syncRenew.h.renew = true;
        syncRenew.order.clear();
        syncRenew.turn();
        assert(syncRenew.order == "Vja" && !syncRenew.s.joined && !syncRenew.s.ap.want && syncRenew.h.tunnelState == TUN_ERROR && syncRenew.h.state == HOT_STARTING);

        // Active tunnel losing !pfReady WITHOUT renew: leave succeeds, PF clear fails -> MUST set HOT_STARTING (not HOT_UP)
        // and invalidate pfApplied so recovering pfReady on the SAME tunnel re-runs DO_TUNNEL_SYNC and restores TUN_ACTIVE!
        Tablet pfDropNoRenew;
        pfDropNoRenew.c.tunnel = true;
        pfDropNoRenew.s.tunnel = u4;
        pfDropNoRenew.on();
        assert(pfDropNoRenew.h.state == HOT_UP && pfDropNoRenew.h.tunnelState == TUN_ACTIVE && pfDropNoRenew.h.pfApplied);
        pfDropNoRenew.s.pfReady = false;
        pfDropNoRenew.pfClearWorks = 0;
        pfDropNoRenew.order.clear();
        pfDropNoRenew.turn();
        assert(pfDropNoRenew.order == "jv" && !pfDropNoRenew.s.joined && !pfDropNoRenew.h.pfApplied && pfDropNoRenew.h.tunnelState == TUN_ERROR && pfDropNoRenew.h.state == HOT_STARTING);
        // Now PF recovers on the exact same tunnel u4 (even after a failed clear left pfLoaded=true): must resync!
        pfDropNoRenew.s.pfReady = true;
        pfDropNoRenew.s.now += 5;
        pfDropNoRenew.order.clear();
        pfDropNoRenew.turn();
        assert(pfDropNoRenew.order == "VJ" && pfDropNoRenew.h.pfApplied && pfDropNoRenew.h.tunnelState == TUN_ACTIVE && pfDropNoRenew.h.state == HOT_UP);
    }

    // !c->tunnel persistent PF clear failure + renew stops stale AP (DO_LEAVE -> DO_AP_OFF) and MUST report TUN_ERROR & HOT_STARTING!
    {
        Tablet clrRenew;
        clrRenew.c.tunnel = true;
        clrRenew.s.tunnel = u4;
        clrRenew.on();
        assert(clrRenew.h.state == HOT_UP && clrRenew.s.pfLoaded);
        clrRenew.c.tunnel = false;
        clrRenew.pfClearWorks = 0;
        clrRenew.h.renew = true;
        clrRenew.order.clear();
        clrRenew.turn();
        assert(clrRenew.order == "jav" && !clrRenew.s.joined && !clrRenew.s.ap.want && clrRenew.s.pfDirty && clrRenew.h.tunnelState == TUN_ERROR && clrRenew.h.state == HOT_STARTING);

        // Without renew too: turning off tunnel when PF clear fails MUST NOT claim HOT_UP or TUN_OFF while pfLoaded remains true!
        Tablet clrFail;
        clrFail.c.tunnel = true;
        clrFail.s.tunnel = u4;
        clrFail.on();
        assert(clrFail.h.state == HOT_UP && clrFail.s.pfLoaded);
        clrFail.c.tunnel = false;
        clrFail.pfClearWorks = 0;
        clrFail.order.clear();
        clrFail.turn();
        assert(clrFail.order == "v" && clrFail.s.pfLoaded && clrFail.h.tunnelState == TUN_ERROR && clrFail.h.state == HOT_STARTING);
        // Once PF clear succeeds on retry, tunnelState returns to TUN_OFF and hotspot resumes HOT_UP!
        clrFail.pfClearWorks = 1;
        clrFail.s.now += HOT_TUNNEL_AGAIN;
        clrFail.order.clear();
        clrFail.turn();
        assert(clrFail.order == "v" && !clrFail.s.pfLoaded && !clrFail.s.pfDirty && clrFail.h.tunnelState == TUN_OFF && clrFail.h.state == HOT_UP);

        // Tunnel off -> offline pinned uplink while AP stays up & PF clear fails MUST report HOT_NO_UPLINK (never HOT_UP)!
        Tablet offUplink;
        offUplink.c.tunnel = true;
        strcpy(offUplink.c.uplink, "en9");
        offUplink.s.uplinkReady = false;
        offUplink.s.tunnel = u4;
        offUplink.on();
        assert(offUplink.h.state == HOT_UP && offUplink.s.pfLoaded);
        offUplink.c.tunnel = false;
        offUplink.pfClearWorks = 0;
        offUplink.order.clear();
        offUplink.turn();
        assert(offUplink.order == "jsv" && offUplink.s.ap.up && offUplink.h.state == HOT_NO_UPLINK && offUplink.h.tunnelState == TUN_ERROR);
    }

    // shareStopping == true + ap.want == 1 during PF-error MUST emit DO_AP_OFF before DO_UNSHARE!
    {
        Tablet stopAp;
        stopAp.c.tunnel = true;
        stopAp.s.tunnel = u4;
        stopAp.on();
        assert(stopAp.h.state == HOT_UP && stopAp.s.ap.want);
        stopAp.s.shared = false;
        stopAp.s.joined = false;
        stopAp.s.shareStopping = true;
        stopAp.unshareWorks = 0;
        stopAp.order.clear();
        stopAp.turn();
        assert(stopAp.order == "as" && !stopAp.s.ap.want && stopAp.h.state == HOT_STARTING);
    }

    // renewShare (uplink/tunnel switch) + leaveWorks == 0 MUST emit DO_AP_OFF during nextLeave backoff!
    {
        Tablet rsLeaveFail;
        rsLeaveFail.on();
        assert(rsLeaveFail.h.state == HOT_UP && rsLeaveFail.s.joined && rsLeaveFail.s.ap.want);
        rsLeaveFail.h.renewShare = true;
        rsLeaveFail.leaveWorks = 0;
        rsLeaveFail.order.clear();
        rsLeaveFail.turn();
        assert(rsLeaveFail.order == "ja" && rsLeaveFail.s.joined && !rsLeaveFail.s.ap.want && rsLeaveFail.h.state == HOT_STARTING);
    }

    // Combined credential renew + renewShare with unshareWorks == 0 MUST emit DO_AP_OFF and NOT retain HOT_UP!
    {
        Tablet rsUnshareFail;
        rsUnshareFail.on();
        assert(rsUnshareFail.h.state == HOT_UP && rsUnshareFail.s.ap.want);
        rsUnshareFail.h.renew = true;
        rsUnshareFail.h.renewShare = true;
        rsUnshareFail.unshareWorks = 0;
        rsUnshareFail.order.clear();
        rsUnshareFail.turn();
        assert(rsUnshareFail.order == "jsa" && !rsUnshareFail.s.joined && !rsUnshareFail.s.ap.want && rsUnshareFail.h.state == HOT_STARTING);

        // Standalone share rebuild (IPv6/uplink toggle, renew == false) where DO_LEAVE succeeds and DO_UNSHARE fails:
        // AP stays broadcasting, but MUST NOT falsely retain HOT_UP while unbridged!
        Tablet rsShareOnlyFail;
        rsShareOnlyFail.on();
        assert(rsShareOnlyFail.h.state == HOT_UP && rsShareOnlyFail.s.joined && rsShareOnlyFail.s.ap.up);
        rsShareOnlyFail.h.renewShare = true;
        rsShareOnlyFail.unshareWorks = 0;
        rsShareOnlyFail.order.clear();
        rsShareOnlyFail.turn();
        assert(rsShareOnlyFail.order == "js" && !rsShareOnlyFail.s.joined && rsShareOnlyFail.s.ap.up && rsShareOnlyFail.h.state == HOT_STARTING);
        // Combined credential renew + renewShare where DO_UNSHARE succeeds and DO_SHARE fails:
        // MUST emit DO_AP_OFF so the old-password AP does not keep broadcasting during share retry!
        Tablet rsShareFail;
        rsShareFail.on();
        assert(rsShareFail.h.state == HOT_UP && rsShareFail.s.ap.want);
        rsShareFail.h.renew = true;
        rsShareFail.h.renewShare = true;
        rsShareFail.shareWorks = 0;
        rsShareFail.order.clear();
        rsShareFail.turn();
        assert(rsShareFail.order == "jsaS" && !rsShareFail.s.shared && !rsShareFail.s.ap.want && rsShareFail.h.state == HOT_STARTING);

        // Combined credential renew + renewShare where DO_UNSHARE succeeds and DO_AP_OFF fails:
        // MUST back off with DO_NOTHING (never fall through to DO_SHARE while old-password AP is still broadcasting!)
        Tablet rsApOffFail;
        rsApOffFail.on();
        rsApOffFail.h.renew = true;
        rsApOffFail.h.renewShare = true;
        rsApOffFail.apOffWorks = 0;
        rsApOffFail.order.clear();
        rsApOffFail.turn();
        assert(rsApOffFail.order == "jsa" && !rsApOffFail.s.shared && rsApOffFail.s.ap.want && rsApOffFail.h.state == HOT_STARTING);
        // Once DO_AP_OFF succeeds after backoff, DO_SHARE runs cleanly:
        rsApOffFail.apOffWorks = 1;
        rsApOffFail.s.now += HOT_AP_AGAIN;
        rsApOffFail.order.clear();
        rsApOffFail.turn();
        assert(rsApOffFail.order == "aSAJ" && rsApOffFail.h.state == HOT_UP);

        // Fast off (DO_AP_OFF fails) -> password edit while !want -> restart on offline pinned uplink:
        // !h.asked MUST still tear down the stale old-password AP in HOT_NO_UPLINK!
        Tablet fastOffUplink;
        strcpy(fastOffUplink.c.uplink, "en5");
        fastOffUplink.on();
        fastOffUplink.apOffWorks = 0;
        fastOffUplink.off();
        assert(!fastOffUplink.h.want && !fastOffUplink.h.asked && fastOffUplink.s.ap.want);
        const HotAsk rotPass = ask("set pass=" + hex("NewSecret99"));
        assert(hotTake(&fastOffUplink.c, &rotPass) == HOT_RENEW_AP);
        fastOffUplink.s.uplinkReady = false;
        fastOffUplink.apOffWorks = 1;
        fastOffUplink.order.clear();
        fastOffUplink.on();
        assert(fastOffUplink.h.state == HOT_NO_UPLINK && !fastOffUplink.s.ap.want && !fastOffUplink.s.joined);

        // Same fast off (DO_AP_OFF fails) -> password edit + tunnel=1 -> restart with !pfReady / sync fail:
        // apNeedsRenew (!h.asked) MUST tear down the stale old-password AP on PF error too!
        Tablet fastOffPf;
        fastOffPf.on();
        fastOffPf.apOffWorks = 0;
        fastOffPf.off();
        assert(!fastOffPf.h.want && !fastOffPf.h.asked && fastOffPf.s.ap.want);
        const HotAsk rotTun = ask("set pass=" + hex("NewSecret88") + " tunnel=1");
        assert((hotTake(&fastOffPf.c, &rotTun) & HOT_RENEW_AP) != 0u);
        fastOffPf.s.pfReady = false;
        fastOffPf.apOffWorks = 1;
        fastOffPf.order.clear();
        fastOffPf.on();
        assert(!fastOffPf.s.ap.want && !fastOffPf.s.joined && fastOffPf.h.tunnelState == TUN_ERROR && fastOffPf.h.state == HOT_STARTING);
    }

    // c->tunnel PF-error with leaveWorks = 0 (bridgeDel + unshare fallback both failed) MUST emit DO_AP_OFF during nextLeave backoff!
    {
        Tablet leaveFail;
        leaveFail.on();
        assert(leaveFail.h.state == HOT_UP && leaveFail.s.joined && leaveFail.s.ap.want);
        leaveFail.c.tunnel = true;
        leaveFail.s.tunnel = u4;
        leaveFail.tunnelSyncWorks = 0;
        leaveFail.leaveWorks = 0;
        leaveFail.order.clear();
        leaveFail.turn();
        // DO_TUNNEL_SYNC fails -> DO_LEAVE fails -> enters nextLeave backoff -> DO_AP_OFF tears down live AP!
        assert(leaveFail.order == "Vja" && leaveFail.s.joined && !leaveFail.s.ap.want && !leaveFail.s.ap.up && leaveFail.h.tunnelState == TUN_ERROR && leaveFail.h.state == HOT_STARTING);

        // Slow DO_TUNNEL_SYNC (3s fail) + slow DO_LEAVE (3s fail) exceeding each other's 2s backoff:
        // MUST emit DO_AP_OFF after failed DO_LEAVE instead of looping SYNC -> LEAVE -> SYNC -> LEAVE while HOT_UP!
        Tablet slowFail;
        slowFail.on();
        slowFail.c.tunnel = true;
        slowFail.s.tunnel = u4;
        slowFail.tunnelSyncWorks = 0;
        slowFail.leaveWorks = 0;
        bool ci = false;
        assert(hotStep(&slowFail.h, &slowFail.s, &slowFail.c) == DO_TUNNEL_SYNC);
        slowFail.s.now += 3.0;
        assert(!slowFail.perform(DO_TUNNEL_SYNC, ci));
        hotDone(&slowFail.h, &slowFail.c, DO_TUNNEL_SYNC, false, false, false, slowFail.s.now);
        assert(hotStep(&slowFail.h, &slowFail.s, &slowFail.c) == DO_LEAVE);
        slowFail.s.now += 3.0;                                                 // now > nextTunnel!
        assert(!slowFail.perform(DO_LEAVE, ci));
        hotDone(&slowFail.h, &slowFail.c, DO_LEAVE, false, false, false, slowFail.s.now);
        assert(hotStep(&slowFail.h, &slowFail.s, &slowFail.c) == DO_AP_OFF && slowFail.h.state == HOT_STARTING);

        // Same invariant when !pfReady and leaveWorks = 0
        Tablet noPfLeaveFail;
        noPfLeaveFail.on();
        noPfLeaveFail.c.tunnel = true;
        noPfLeaveFail.s.pfReady = false;
        noPfLeaveFail.leaveWorks = 0;
        noPfLeaveFail.order.clear();
        noPfLeaveFail.turn();
        assert(noPfLeaveFail.order == "ja" && noPfLeaveFail.s.joined && !noPfLeaveFail.s.ap.want && noPfLeaveFail.h.tunnelState == TUN_ERROR && noPfLeaveFail.h.state == HOT_STARTING);
    }
}

void testPfBook() {
    // 1. Cold-start / crash-recovery all-zero HotPfBook + loaded current-boot token MUST STILL require anchor flush!
    {
        HotPfBook b = {};
        assert(hotPfBookNeedsFlush(&b) && hotPfBookDirty(&b) && !hotPfBookNeedsKill(&b));
        hotPfBookOnTokenAcquired(&b);
        hotPfBookOnTokenPersisted(&b);
        // Even with recovered tokenActive=true and empty kill queues, anchorClean is false -> MUST flush crashed anchor!
        assert(hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b));
        hotPfBookOnFlushed(&b);
        hotPfBookOnTokenReleased(&b, true);
        assert(!hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b) && !hotPfBookDirty(&b));
    }

    // 2. First-load -k failure followed by unshare() -> pfClear() STILL has exact kill4 & kill6 scopes!
    {
        HotPfBook b = {};
        hotPfBookOnFlushed(&b);
        assert(!hotPfBookDirty(&b));
        hotPfBookOnTokenAcquired(&b);
        assert(b.tokenActive && hotPfBookDirty(&b));
        hotPfBookOnLoadAttempt(&b, ip(198, 51, 100, 0), "fd12:3456:789a::/64");
        assert(!b.anchorClean && b.killCount4 == 1u && b.kill4[0] == ip(198, 51, 100, 0));
        assert(b.killCount6 == 1u && strcmp(b.kill6[0], "fd12:3456:789a::/64") == 0);
        // Sync finishes with kills still pending -> loaded remains false, scopes preserved even after unshare (shareSubnet=0)!
        assert(!hotPfBookOnSyncDone(&b) && !b.loaded && hotPfBookNeedsKill(&b) && hotPfBookDirty(&b));
        hotPfBookBeginClear(&b, 0u, "");
        assert(hotPfBookNeedsFlush(&b) && b.killCount4 == 1u && b.killCount6 == 1u);
        hotPfBookOnFlushed(&b);
        hotPfBookRemove4(&b, 0u);
        hotPfBookRemove6(&b, 0u);
        hotPfBookOnTokenReleased(&b, true);
        assert(!hotPfBookDirty(&b) && !hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b));
    }

    // 3. Dual-stack partial clear failure (flush ok, IPv4 kill ok, IPv6 kill fails):
    //    Next hotPfBookBeginClear(shareSubnet, shareIpv6) MUST NOT re-enqueue IPv4 (no re-killing live IPv4 clients)!
    {
        HotPfBook b = {};
        hotPfBookOnTokenAcquired(&b);
        hotPfBookOnLoadAttempt(&b, ip(198, 51, 100, 0), "fd12::/64");
        hotPfBookRemove4(&b, 0u);
        hotPfBookRemove6(&b, 0u);
        assert(hotPfBookOnSyncDone(&b) && b.loaded);

        // Pass 1: flush ok, IPv4 kill ok, IPv6 kill fails, token release ok
        hotPfBookBeginClear(&b, ip(198, 51, 100, 0), "fd12::/64");
        assert(hotPfBookNeedsFlush(&b) && b.killCount4 == 1u && b.killCount6 == 1u);
        hotPfBookOnFlushed(&b);
        hotPfBookRemove4(&b, 0u);                                              // IPv4 cleared!
        // IPv6 kill fails -> stays in kill6[0]
        hotPfBookOnTokenReleased(&b, true);
        assert(!hotPfBookNeedsFlush(&b) && hotPfBookNeedsKill(&b) && b.killCount4 == 0u && b.killCount6 == 1u);

        // Pass 2: normal sharing is active on same shareSubnet/shareIpv6; retry MUST NOT touch IPv4 or flush again!
        hotPfBookBeginClear(&b, ip(198, 51, 100, 0), "fd12::/64");
        assert(!hotPfBookNeedsFlush(&b) && b.killCount4 == 0u && b.killCount6 == 1u);
        hotPfBookRemove6(&b, 0u);
        assert(!hotPfBookDirty(&b) && !hotPfBookNeedsKill(&b));
    }

    // 4. Flush-ok + kills-ok + -X fail -> token-only retry MUST NOT flush or kill active non-tunnel clients!
    {
        HotPfBook b = {};
        hotPfBookOnTokenAcquired(&b);
        hotPfBookOnLoadAttempt(&b, ip(198, 51, 100, 0), "fd12::/64");
        hotPfBookRemove4(&b, 0u);
        hotPfBookRemove6(&b, 0u);
        assert(hotPfBookOnSyncDone(&b));

        hotPfBookBeginClear(&b, ip(198, 51, 100, 0), "fd12::/64");
        hotPfBookOnFlushed(&b);
        hotPfBookRemove4(&b, 0u);
        hotPfBookRemove6(&b, 0u);
        hotPfBookOnTokenReleased(&b, false);                                   // -X failed
        assert(!b.loaded && b.anchorClean && b.tokenActive && hotPfBookDirty(&b));
        assert(!hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b));
        // Next retry with active shareSubnet MUST still be token-only!
        hotPfBookBeginClear(&b, ip(198, 51, 100, 0), "fd12::/64");
        assert(!hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b) && hotPfBookDirty(&b));
    }

    // 5. Multi-subnet A -> B -> C ... -> H consecutive kill failures preserve ALL entries without overwrite,
    //    and reject a 9th distinct subnet cleanly via hotPfBookCanEnqueue()! (Uses RFC 2544 198.18.0.0/15 test range.)
    {
        HotPfBook b = {};
        hotPfBookOnTokenAcquired(&b);
        for (uint8_t i = 0; i < HOT_PF_KILL_MAX; ++i) {
            char pfx[64];
            snprintf(pfx, sizeof(pfx), "fd%02x::/64", (unsigned)(i + 1u));
            const uint32_t sub = ip(198, 18, i, 0);
            assert(hotPfBookCanEnqueue(&b, sub, pfx));
            hotPfBookOnLoadAttempt(&b, sub, pfx);
            assert(!hotPfBookOnSyncDone(&b));
        }
        assert(b.killCount4 == HOT_PF_KILL_MAX && b.killCount6 == HOT_PF_KILL_MAX);
        // Existing entry still allowed, brand-new 9th entry MUST be rejected instead of silently overwriting!
        assert(hotPfBookCanEnqueue(&b, ip(198, 18, 0, 0), "fd01::/64"));
        assert(!hotPfBookCanEnqueue(&b, ip(203, 0, 113, 0), "fd01::/64"));
        assert(!hotPfBookCanEnqueue(&b, ip(198, 18, 0, 0), "fdff::/64"));
        // Verify none of the 8 entries were lost
        for (uint8_t i = 0; i < HOT_PF_KILL_MAX; ++i) {
            assert(b.kill4[i] == ip(198, 18, i, 0));
        }
    }

    // 6. Cold-start flush-ok + unreadable token file (hotPfBookOnTokenCheckFailed) stays dirty & token-only,
    //    AND when the file subsequently verifies absent/prior-boot (hotPfBookOnTokenChecked), clears cleanly!
    {
        HotPfBook b = {};
        hotPfBookOnFlushed(&b);
        hotPfBookOnTokenCheckFailed(&b);
        assert(!b.loaded && b.anchorClean && !b.tokenActive && b.tokenCheckDirty && hotPfBookDirty(&b));
        assert(!hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b));
        // Retry verifies token file absent or prior-boot -> clears cleanly (never stuck in HOT_STOPPING!)
        hotPfBookOnTokenChecked(&b);
        assert(!b.tokenCheckDirty && !b.tokenActive && !hotPfBookDirty(&b));
    }

    // 6a. -X succeeded but unlink(PF_TOKEN_FILE) failed -> tokenFileDirty stays dirty while tokenActive == false,
    //     and clears cleanly once stale file is removed!
    {
        HotPfBook b = {};
        hotPfBookOnFlushed(&b);
        hotPfBookOnTokenAcquired(&b);
        hotPfBookOnTokenReleased(&b, true);
        hotPfBookOnTokenUnlinkFailed(&b);
        assert(!b.tokenActive && b.tokenFileDirty && hotPfBookDirty(&b) && !hotPfBookNeedsFlush(&b) && !hotPfBookNeedsKill(&b));
        hotPfBookOnTokenFileCleaned(&b);
        assert(!b.tokenFileDirty && !hotPfBookDirty(&b));
    }

    // 6b. First load attempt timeout + rollback flush failure + token release success MUST preserve BOTH
    //     anchorClean == false AND IPv4/IPv6 state-kill scopes!
    {
        HotPfBook b = {};
        hotPfBookOnFlushed(&b);
        assert(!hotPfBookDirty(&b));
        hotPfBookOnTokenAcquired(&b);
        hotPfBookOnLoadAttempt(&b, ip(198, 51, 100, 0), "fd12::/64");
        // Simulated load timeout + rollback flush failure + token release success
        hotPfBookOnTokenReleased(&b, true);
        assert(!b.tokenActive && !b.anchorClean && hotPfBookNeedsFlush(&b) && hotPfBookNeedsKill(&b) && hotPfBookDirty(&b));
        assert(b.killCount4 == 1u && b.kill4[0] == ip(198, 51, 100, 0));
        assert(b.killCount6 == 1u && strcmp(b.kill6[0], "fd12::/64") == 0);
        // Subsequent confirmed flush + kill drain clears everything cleanly
        hotPfBookOnFlushed(&b);
        hotPfBookRemove4(&b, 0u);
        hotPfBookRemove6(&b, 0u);
        assert(!hotPfBookDirty(&b));
    }

    // 6c. Wider netmask overlap checks (IPv4 /0, /20, /24, /32 and IPv6 /48, /64, /128)
    {
        // /0 overlaps every IPv4 subnet; /20 (198.18.16.0/20 covers 198.18.16.0..198.18.31.255)
        const uint32_t m20 = ip(255, 255, 240, 0), m24 = ip(255, 255, 255, 0), m32 = ip(255, 255, 255, 255);
        assert(hotIpv4CidrsOverlap(ip(198, 18, 20, 0), ip(203, 0, 113, 1), 0u));
        assert(hotIpv4CidrsOverlap(ip(198, 18, 20, 0), ip(198, 18, 16, 5), m20));
        assert(hotIpv4CidrsOverlap(ip(198, 18, 31, 0), ip(198, 18, 16, 5), m20));
        assert(!hotIpv4CidrsOverlap(ip(198, 18, 32, 0), ip(198, 18, 16, 5), m20));
        assert(hotIpv4CidrsOverlap(ip(198, 18, 20, 0), ip(198, 18, 20, 9), m32));
        assert(!hotIpv4CidrsOverlap(ip(198, 18, 21, 0), ip(198, 18, 20, 9), m24));

        const uint8_t pfx64[8]  = { 0xfd, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde };
        const uint8_t ifSame48[16] = { 0xfd, 0x12, 0x34, 0x56, 0x78, 0x9a, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 1 };
        const uint8_t ifDiff48[16] = { 0xfd, 0x12, 0x34, 0x56, 0x78, 0x9b, 0xbc, 0xde, 0, 0, 0, 0, 0, 0, 0, 1 };
        const uint8_t mask48[16]   = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 };
        const uint8_t mask64[16]   = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0 };
        assert(hotIpv6CidrsOverlap(pfx64, ifSame48, mask48));
        assert(!hotIpv6CidrsOverlap(pfx64, ifDiff48, mask48));
        assert(!hotIpv6CidrsOverlap(pfx64, ifSame48, mask64));
        assert(!hotIpv6CidrsOverlap(pfx64, ifSame48, nullptr));
    }

    // 7. hotPfAnchorHasRules & hotPfAnchorHasNat (RFC 5737 doc ranges only)
    {
        assert(!hotPfAnchorHasRules(""));
        assert(!hotPfAnchorHasRules("No ALTQ support in kernel\nALTQ related functions disabled\n"));
        assert(hotPfAnchorHasRules("No ALTQ support in kernel\npass in quick on bridge100 inet from 198.51.100.0/24 to any keep state\n"));
        assert(hotPfAnchorHasRules("  block return in quick on bridge100 inet from 198.51.100.0/24 to any\n"));
        assert(!hotPfAnchorHasNat(""));
        assert(!hotPfAnchorHasNat("No ALTQ support in kernel\npass in quick on bridge100 inet from 198.51.100.0/24 to any\n"));
        assert(hotPfAnchorHasNat("No ALTQ support in kernel\nnat on utun4 inet from 198.51.100.0/24 to any -> 203.0.113.2\n"));
    }

    // 8. savePfToken fail + -X fail preserves tokenActive (with tokenPersisted == false), then retry persistence succeeds!
    {
        HotPfBook b = {};
        hotPfBookOnFlushed(&b);
        hotPfBookOnTokenAcquired(&b);
        assert(b.tokenActive && !b.tokenPersisted && hotPfBookDirty(&b));
        hotPfBookOnTokenReleased(&b, false);                                   // rollback -X also failed
        assert(b.tokenActive && !b.tokenPersisted && hotPfBookDirty(&b));
        hotPfBookOnTokenPersisted(&b);                                         // retry savePfToken succeeds
        assert(b.tokenActive && b.tokenPersisted && hotPfBookDirty(&b));
        hotPfBookOnTokenReleased(&b, true);
        assert(!b.tokenActive && !b.tokenPersisted && !hotPfBookDirty(&b));
    }

    // 5. Strict PF token file parser (hotPfTokenParse)
    {
        const char *cur = "01234567-89AB-CDEF-0123-456789ABCDEF";
        const char *old = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
        char tok[32];
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 987654321\n", cur, tok, sizeof(tok)) == 1 && strcmp(tok, "987654321") == 0);
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 42\r\n", cur, tok, sizeof(tok)) == 1 && strcmp(tok, "42") == 0);
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 7", cur, tok, sizeof(tok)) == 1 && strcmp(tok, "7") == 0);
        assert(hotPfTokenParse("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE 12345\n", cur, tok, sizeof(tok)) == 0 && tok[0] == 0);
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 12345\n", old, tok, sizeof(tok)) == 0 && tok[0] == 0);
        // Released-token tombstone (including exact-length in-place padded tombstones without ftruncate)
        // MUST NEVER be treated as active (even across restarts!)
        assert(hotPfTokenParse(HOT_PF_TOKEN_TOMBSTONE, cur, tok, sizeof(tok)) == 0 && tok[0] == 0);
        assert(hotPfTokenParse(HOT_PF_TOKEN_TOMBSTONE, "00000000-0000-0000-0000-000000000000", tok, sizeof(tok)) == 0 && tok[0] == 0);
        for (size_t targetLen : { (size_t)38, (size_t)39, (size_t)47, (size_t)69, (size_t)70 }) {
            char padded[80];
            assert(hotPfTokenFormatTombstone(padded, sizeof(padded), targetLen) == targetLen);
            assert(strlen(padded) == targetLen);
            assert(hotPfTokenParse(padded, cur, tok, sizeof(tok)) == 0 && tok[0] == 0);
        }
        char padded[80];
        assert(hotPfTokenFormatTombstone(padded, sizeof(padded), 37u) == 0u);
        assert(hotPfTokenFormatTombstone(padded, sizeof(padded), 71u) == 0u);
        // Embedded NUL byte or oversized rawLen (>70) MUST be rejected by hotPfTokenParseLen!
        const std::string withNul = std::string("01234567-89AB-CDEF-0123-456789ABCDEF 42\n") + '\0' + "trailing";
        assert(hotPfTokenParseLen(withNul.data(), withNul.size(), cur, tok, sizeof(tok)) == -1 && tok[0] == 0);
        const std::string max70 = std::string("01234567-89AB-CDEF-0123-456789ABCDEF ") + std::string(31, '9') + "\r\n";
        assert(max70.size() == 70u && hotPfTokenParseLen(max70.data(), max70.size(), cur, tok, sizeof(tok)) == 1 && strcmp(tok, std::string(31, '9').c_str()) == 0);
        const std::string over71 = std::string("01234567-89AB-CDEF-0123-456789ABCDEF ") + std::string(32, '9') + "\r\n";
        assert(over71.size() == 71u && hotPfTokenParseLen(over71.data(), over71.size(), cur, tok, sizeof(tok)) == -1 && tok[0] == 0);
        const std::string bareCr = "01234567-89AB-CDEF-0123-456789ABCDEF 7\r";
        assert(hotPfTokenParseLen(bareCr.data(), bareCr.size(), cur, tok, sizeof(tok)) == -1 && tok[0] == 0);
        // Empty, truncated, malformed, non-RFC4122 UUID, double spaces, extra fields, multi-line, missing curBootUuid -> -1 (preserve!)
        for (const char *bad : { "", "\n", " ", "bad 123\n", "01234567-89AB-CDEF-0123-456789ABCDEG 123\n",
                                 "01234567-89AB-CDEF-0123-456789ABCDEF", "01234567-89AB-CDEF-0123-456789ABCDEF ",
                                 "01234567-89AB-CDEF-0123-456789ABCDEF 123abc\n", "01234567-89AB-CDEF-0123-456789ABCDEF 123 extra\n",
                                 "01234567-89AB-CDEF-0123-456789ABCDEF  123\n", " 01234567-89AB-CDEF-0123-456789ABCDEF 123\n",
                                 "01234567-89AB-CDEF-0123-456789ABCDEF 123\n456\n", "bad$uuid 123\n", " 123\n" }) {
            assert(hotPfTokenParse(bad, cur, tok, sizeof(tok)) == -1 && tok[0] == 0);
        }
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 12345\n", "not-a-uuid", tok, sizeof(tok)) == -1);
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 12345\n", "", tok, sizeof(tok)) == -1);
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 12345\n", nullptr, tok, sizeof(tok)) == -1);
        char tiny[4];
        assert(hotPfTokenParse("01234567-89AB-CDEF-0123-456789ABCDEF 12345\n", cur, tiny, sizeof(tiny)) == -1 && tiny[0] == 0);
    }
}

void testShareLife() {
    // 1. Start timeout + stop refused + late start failure -> clears stale handle cleanly.
    {
        HotShareLife l = {};
        const uint64_t seq1 = hotShareNextSeq(&l);
        l.handleAlive = true;
        // Stop was refused -> stopInProgress == false, handleAlive still true.
        assert(!hotShareCanCleanupNow(&l));
        assert(hotShareOnLateStartFail(&l, seq1));
        assert(!l.handleAlive && l.startFailedSeq == 0u);
        // Repeated / duplicate late failure callback is a no-op.
        assert(!hotShareOnLateStartFail(&l, seq1));
    }

    // 2. Timely start failure already cleaned synchronously -> queued async callback is a no-op.
    {
        HotShareLife l = {};
        const uint64_t seq1 = hotShareNextSeq(&l);
        l.handleAlive = false;   // resetShareState already ran on queue
        assert(!hotShareOnLateStartFail(&l, seq1));
        assert(!l.handleAlive && l.startFailedSeq == 0u);
    }

    // 3. Start timeout + stop in progress + late start failure -> deferred until stop callback fires
    //    even when hotStep() cannot emit DO_UNSHARE (Wi-Fi off, idleMin=0, or missing pinned uplink).
    {
        HotShareLife l = {};
        const uint64_t seq1 = hotShareNextSeq(&l);
        l.handleAlive = true;
        l.stopInProgress = true;
        assert(!hotShareOnLateStartFail(&l, seq1));
        assert(l.handleAlive && l.startFailedSeq == seq1);

        // Confirm hotStep() returns DO_NOTHING when Wi-Fi is off and idleMin=0.
        HotConf c = {};
        c.idleMin = 0;
        HotRun r = {};
        hotSwitch(&r, true, 100);
        HotSeen s = {};
        s.now = 100;
        s.kernel = true;
        s.ap.version = OPD_HOTSPOT_VERSION;
        s.ap.radio = 0u;
        s.shareStopping = true;
        assert(hotStep(&r, &s, &c) == DO_NOTHING);

        // If a newer stop is still in progress, stop callback helper stays deferred.
        assert(!hotShareOnStopCallback(&l, seq1, true, false));
        assert(l.handleAlive);

        // Late stop callback fails (stopInProgress=false, stopDoneLate=false) -> callback reconciles immediately!
        assert(hotShareOnStopCallback(&l, seq1, false, false));
        assert(!l.handleAlive && l.startFailedSeq == 0u);
        // Duplicate/already-cleaned stop callback is a no-op.
        assert(!hotShareOnStopCallback(&l, seq1, false, true));
    }

    // 3b. Late stop success while pinned uplink is offline and idleMin=0 -> stop callback cleans up directly.
    {
        HotShareLife l = {};
        const uint64_t seq1 = hotShareNextSeq(&l);
        l.handleAlive = true;
        l.stopInProgress = true;

        HotConf c = {};
        c.idleMin = 0;
        strlcpy(c.uplink, "en9", sizeof(c.uplink));
        HotRun r = {};
        hotSwitch(&r, true, 100);
        HotSeen s = {};
        s.now = 100;
        s.kernel = true;
        s.ap.version = OPD_HOTSPOT_VERSION;
        s.ap.radio = 1u;
        s.ap.ready = 1u;
        s.uplinkReady = false;
        s.shareStopping = true;
        assert(hotStep(&r, &s, &c) == DO_NOTHING);

        // Stop callback succeeds late (stopDoneLate=true) -> cleans up without waiting for hotStep() DO_UNSHARE.
        assert(hotShareOnStopCallback(&l, seq1, false, true));
        assert(!l.handleAlive && !l.stopDoneLate);
    }

    // 4. Stale late start failure from generation N arriving after generation N+1 started MUST NOT touch N+1!
    {
        HotShareLife l = {};
        const uint64_t seq1 = hotShareNextSeq(&l);
        l.handleAlive = true;
        // Generation 1 stopped via late stop completion.
        l.stopDoneLate = true;
        assert(hotShareCanCleanupNow(&l));
        assert(!l.handleAlive);
        // Generation 2 starts.
        const uint64_t seq2 = hotShareNextSeq(&l);
        assert(seq2 != seq1);
        l.handleAlive = true;
        // Old seq1 late start failure AND stale seq1 stop callbacks arrive while seq2 is stopping -> MUST all be ignored without altering any seq2 field!
        l.stopInProgress = true;
        assert(!hotShareOnLateStartFail(&l, seq1));
        assert(l.handleAlive && l.stopInProgress && !l.stopDoneLate && l.startFailedSeq == 0u && l.startSeq == seq2);
        assert(!hotShareOnStopCallback(&l, seq1, false, true));
        assert(l.handleAlive && l.stopInProgress && !l.stopDoneLate && l.startFailedSeq == 0u && l.startSeq == seq2);
        assert(!hotShareOnStopCallback(&l, seq1, false, false));
        assert(l.handleAlive && l.stopInProgress && !l.stopDoneLate && l.startFailedSeq == 0u && l.startSeq == seq2);
        // Live Gen 2 (start did NOT fail) whose stop is refused MUST keep handleAlive == true!
        assert(!hotShareOnStopCallback(&l, seq2, false, false));
        assert(l.handleAlive && !l.stopInProgress && !l.stopDoneLate && l.startFailedSeq == 0u && l.startSeq == seq2);
        // Gen 2 itself is untouched.
        assert(!hotShareCanCleanupNow(&l));
        assert(l.handleAlive);
    }
}

#ifdef __APPLE__
bool pfctlCheckSyntax(const std::string &rules) {
    int p[2];
    if (pipe(p) != 0) return false;
    const pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return false; }
    if (pid == 0) {
        dup2(p[0], STDIN_FILENO);
        close(p[0]);
        close(p[1]);
        const int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); dup2(devnull, STDERR_FILENO); close(devnull); }
        char *const argv[] = { const_cast<char *>("/sbin/pfctl"), const_cast<char *>("-n"), const_cast<char *>("-f"), const_cast<char *>("-"), nullptr };
        execv("/sbin/pfctl", argv);
        _exit(127);
    }
    close(p[0]);
    size_t off = 0;
    while (off < rules.size()) {
        const ssize_t w = write(p[1], rules.data() + off, rules.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    close(p[1]);
    assert(off == rules.size());
    int status = 0;
    const struct timespec start = [] { struct timespec ts{}; clock_gettime(CLOCK_MONOTONIC, &ts); return ts; }();
    for (;;) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        struct timespec cur{};
        clock_gettime(CLOCK_MONOTONIC, &cur);
        const double elapsed = (cur.tv_sec - start.tv_sec) + (cur.tv_nsec - start.tv_nsec) / 1e9;
        if (elapsed >= 5.0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return false;
        }
        usleep(10000);
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

void testPfRootAnchorAndNormalize() {
    // hotPfRootHasAnchor: scrub-anchor MUST NOT false-match anchor!
    const char *scrubOnly = "scrub-anchor \"com.apple/*\" all fragment reassemble\n";
    assert(hotPfRootHasAnchor(scrubOnly, "scrub-anchor", "com.apple/*"));
    assert(!hotPfRootHasAnchor(scrubOnly, "anchor", "com.apple/*"));
    assert(!hotPfRootHasAnchor(scrubOnly, "nat-anchor", "com.apple/*"));

    const char *commented = "# anchor \"com.apple/*\"\n  # nat-anchor \"com.apple/*\"\n";
    assert(!hotPfRootHasAnchor(commented, "anchor", "com.apple/*"));
    assert(!hotPfRootHasAnchor(commented, "nat-anchor", "com.apple/*"));

    const char *subOnly = "anchor \"com.apple/*/sub\"\nanchor\"com.apple/*\"\n";
    assert(!hotPfRootHasAnchor(subOnly, "anchor", "com.apple/*"));

    const char *realRules =
        "scrub-anchor \"com.apple/*\" all fragment reassemble\n"
        "  anchor \t\"com.apple/*\" all\r\n"
        "nat-anchor \"com.apple/*\"#comment\n";
    assert(hotPfRootHasAnchor(realRules, "scrub-anchor", "com.apple/*"));
    assert(hotPfRootHasAnchor(realRules, "anchor", "com.apple/*"));
    assert(hotPfRootHasAnchor(realRules, "nat-anchor", "com.apple/*"));

    // hotNormalizeIpv4Subnet: handles .0, .1, and host addresses; rejects non-/24 and zero
    uint32_t outNet = 0u, outGw = 0u;
    assert(hotNormalizeIpv4Subnet(ip(198, 51, 100, 0), ip(255, 255, 255, 0), &outNet, &outGw));
    assert(outNet == ip(198, 51, 100, 0) && outGw == ip(198, 51, 100, 1));
    assert(hotNormalizeIpv4Subnet(ip(198, 51, 100, 1), ip(255, 255, 255, 0), &outNet, &outGw));
    assert(outNet == ip(198, 51, 100, 0) && outGw == ip(198, 51, 100, 1));
    assert(hotNormalizeIpv4Subnet(ip(198, 51, 100, 42), ip(255, 255, 255, 0), &outNet, &outGw));
    assert(outNet == ip(198, 51, 100, 0) && outGw == ip(198, 51, 100, 1));
    assert(!hotNormalizeIpv4Subnet(ip(198, 51, 100, 1), ip(255, 255, 0, 0), &outNet, &outGw) && outNet == 0u && outGw == 0u);
    assert(!hotNormalizeIpv4Subnet(0u, ip(255, 255, 255, 0), &outNet, &outGw));

    // hotIpv6PrefixFormat: binary validation & canonical /64 formatting (masks host bits)
    char pfx[64];
    const uint8_t validUla[16] = { 0xfd, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    assert(hotIpv6PrefixFormat(validUla, 64u, pfx) && strcmp(pfx, "fd12:3456:789a:bcde::/64") == 0);
    assert(!hotIpv6PrefixFormat(validUla, 48u, pfx) && pfx[0] == 0);
    const uint8_t zero6[16] = {};
    const uint8_t loop6[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    const uint8_t ll6[16]   = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    const uint8_t mc6[16]   = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    const uint8_t doc6[16]  = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
    assert(!hotIpv6PrefixFormat(zero6, 64u, pfx));
    assert(!hotIpv6PrefixFormat(loop6, 64u, pfx));
    assert(!hotIpv6PrefixFormat(ll6, 64u, pfx));
    assert(!hotIpv6PrefixFormat(mc6, 64u, pfx));
    assert(!hotIpv6PrefixFormat(doc6, 64u, pfx));
}

void testPfRender() {
    // Validators & formatters
    assert(hotTunnelIfOk("utun0") && hotTunnelIfOk("utun1234") && hotTunnelIfOk("ipsec0") && hotTunnelIfOk("ppp12"));
    for (const char *bad : { "", "utun", "utun12345", "utun4 ", "utun4\npass", "utun4;rm", "en0", "bridge0", "utun-1" }) assert(!hotTunnelIfOk(bad));
    assert(hotBridgeIfOk("bridge0") && hotBridgeIfOk("bridge100") && hotBridgeIfOk("bridge9999"));
    for (const char *bad : { "", "bridge", "bridge10000", "bridge0;rm", "bridge0\n", "en0" }) assert(!hotBridgeIfOk(bad));
    assert(hotIpv6PrefixOk("fd12:3456:789a::/64") && hotIpv6PrefixOk("fc00::/64") && hotIpv6PrefixOk("fd12:3456:789a:bcde::/64"));
    assert(hotIpv6PrefixOk("fd12:3456:789a:bcde:0:0:0:0/64") && hotIpv6PrefixOk("fd00:1:2:3:4:5:6::/64"));
    for (const char *bad : { "", "2001:db8::/64", "fe80::/64", "fd12::/48", "fd12::/64\npass", "fd12:::1/64",
                             "fd12345::/64", "fd/64", "fd12:1/64", "fd12:3456:/64", "fd12::1::2/64",
                             "fd12:1:2:3:4:5:6:7::/64", "fd12:1:2:3:4:5:6:7:8/64" }) {
        assert(!hotIpv6PrefixOk(bad));
    }

    assert(hotMss4(0) == 1460 && hotMss4(1500) == 1460 && hotMss4(1420) == 1380 && hotMss4(576) == 536 && hotMss4(400) == 536 && hotMss4(9000) == 1460);
    assert(hotMss6(0) == 1440 && hotMss6(1500) == 1440 && hotMss6(1420) == 1360 && hotMss6(1280) == 1220 && hotMss6(900) == 1220 && hotMss6(9000) == 1440);

    char ip4[16], ip6[46];
    hotFormatIpv4(ip4, ip(198, 51, 100, 1));
    assert(strcmp(ip4, "198.51.100.1") == 0);
    const uint8_t a6_1[16] = { 0xfd, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
    hotFormatIpv6(ip6, a6_1);
    assert(strcmp(ip6, "fd00:1::2") == 0);
    const uint8_t a6_2[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1 };
    hotFormatIpv6(ip6, a6_2);
    assert(strcmp(ip6, "2001:db8:0:1:1:1:1:1") == 0);   // RFC 5952 §4.2.2: single zero not shortened

    char rules[4096];
    HotPfSpec base = {};
    strcpy(base.bridge, "bridge100");
    base.subnet4 = ip(198, 51, 100, 0);
    base.gateway4 = ip(198, 51, 100, 1);
    base.allowScrub = true;
    base.tunnel.active = true;
    strcpy(base.tunnel.ifname, "utun4");
    base.tunnel.ipv4 = ip(203, 0, 113, 2);
    base.tunnel.mtu = 1420u;

    // Injection & validation rejections
    { HotPfSpec b = base; strcpy(b.tunnel.ifname, "utun4\npass"); assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; strcpy(b.tunnel.ifname, "utun4 "); assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; strcpy(b.bridge, "bridge0;rm"); assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; b.ipv6Enabled = true; strcpy(b.ipv6Prefix, "2001:db8::/64"); assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; b.ipv6Enabled = true; strcpy(b.ipv6Prefix, "fd12:1/64"); assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; b.tunnel.ipv4 = 0u; assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; b.subnet4 = 0u; assert(hotPfRender(rules, sizeof(rules), &b) == 0); }
    { HotPfSpec b = base; b.ipv6Enabled = true; strcpy(b.ipv6Prefix, "fd12:3456:789a::/64"); b.tunnel.hasIpv6 = true; assert(hotPfRender(rules, sizeof(rules), &b) == 0); }

    // 1. Active IPv4-only (scrub scoped to hotspot bridge, NOT global utun4)
    const size_t n1 = hotPfRender(rules, sizeof(rules), &base);
    const std::string exp1 =
        "scrub in on bridge100 inet proto tcp from 198.51.100.0/24 to ! 198.51.100.0/24 max-mss 1380\n"
        "scrub out on bridge100 inet proto tcp from ! 198.51.100.0/24 to 198.51.100.0/24 max-mss 1380\n"
        "nat on utun4 inet from 198.51.100.0/24 to any -> 203.0.113.2\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to 198.51.100.0/24 keep state\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to { 224.0.0.0/4, 255.255.255.255 } keep state\n"
        "pass in quick on bridge100 route-to utun4 inet from 198.51.100.0/24 to any keep state\n";
    assert(n1 == exp1.size() && std::string(rules, n1) == exp1);

    // 2. Active dual-stack (bridge-scoped scrub + link-local NDP/RA/DHCPv6 preserved before route-to)
    HotPfSpec dual = base;
    dual.ipv6Enabled = true;
    strcpy(dual.ipv6Prefix, "fd12:3456:789a::/64");
    dual.tunnel.hasIpv6 = true;
    memcpy(dual.tunnel.ipv6, a6_1, 16);
    const size_t n2 = hotPfRender(rules, sizeof(rules), &dual);
    const std::string exp2 =
        "scrub in on bridge100 inet proto tcp from 198.51.100.0/24 to ! 198.51.100.0/24 max-mss 1380\n"
        "scrub out on bridge100 inet proto tcp from ! 198.51.100.0/24 to 198.51.100.0/24 max-mss 1380\n"
        "scrub in on bridge100 inet6 proto tcp from fd12:3456:789a::/64 to ! fd12:3456:789a::/64 max-mss 1360\n"
        "scrub out on bridge100 inet6 proto tcp from ! fd12:3456:789a::/64 to fd12:3456:789a::/64 max-mss 1360\n"
        "nat on utun4 inet from 198.51.100.0/24 to any -> 203.0.113.2\n"
        "nat on utun4 inet6 from fd12:3456:789a::/64 to any -> fd00:1::2\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to 198.51.100.0/24 keep state\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to { 224.0.0.0/4, 255.255.255.255 } keep state\n"
        "pass in quick on bridge100 route-to utun4 inet from 198.51.100.0/24 to any keep state\n"
        "pass in quick on bridge100 inet6 from fe80::/10 to { fe80::/10, ff02::/16 } keep state\n"
        "pass in quick on bridge100 inet6 from fd12:3456:789a::/64 to { fe80::/10, ff02::/16 } keep state\n"
        "pass in quick on bridge100 route-to utun4 inet6 from fd12:3456:789a::/64 to ! fd12:3456:789a::/64 keep state\n";
    assert(n2 == exp2.size() && std::string(rules, n2) == exp2);

    // 3. Active IPv4-only tunnel with IPv6 LAN -> preserves link-local & blocks IPv6 internet leak
    HotPfSpec leakBlock = dual;
    leakBlock.tunnel.hasIpv6 = false;
    const size_t n3 = hotPfRender(rules, sizeof(rules), &leakBlock);
    const std::string r3(rules, n3);
    assert(n3 > 0 && r3.find("pass in quick on bridge100 inet6 from fe80::/10 to { fe80::/10, ff02::/16 } keep state\n") != std::string::npos);
    assert(r3.find("block return in quick on bridge100 inet6 from fd12:3456:789a::/64 to ! fd12:3456:789a::/64\n") != std::string::npos);

    // 4. Active tunnel with ipv6Enabled=true & empty ipv6Prefix -> allows :: DAD/RS + fe80::/10, fail-closed routed IPv6!
    HotPfSpec activeNoPfx = base;
    activeNoPfx.ipv6Enabled = true;
    const size_t n4a = hotPfRender(rules, sizeof(rules), &activeNoPfx);
    const std::string r4a(rules, n4a);
    assert(n4a > 0);
    assert(r4a.find("pass in quick on bridge100 inet6 from { ::, fe80::/10 } to { fe80::/10, ff02::/16 } keep state\n"
                    "block return in quick on bridge100 inet6 from any to any\n") != std::string::npos);

    // 5. Waiting fail-closed (dual-stack)
    HotPfSpec wait = dual;
    wait.tunnel = {};
    const size_t n5 = hotPfRender(rules, sizeof(rules), &wait);
    const std::string exp5 =
        "block return in quick on bridge100 inet proto { tcp, udp } from 198.51.100.0/24 to 198.51.100.1 port 53\n"
        "block return in quick on bridge100 inet6 proto { tcp, udp } from any to any port 53\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to 198.51.100.0/24 keep state\n"
        "pass in quick on bridge100 inet from 198.51.100.0/24 to { 224.0.0.0/4, 255.255.255.255 } keep state\n"
        "block return in quick on bridge100 inet from 198.51.100.0/24 to any\n"
        "pass in quick on bridge100 inet6 from fe80::/10 to { fe80::/10, ff02::/16 } keep state\n"
        "pass in quick on bridge100 inet6 from fd12:3456:789a::/64 to { fe80::/10, ff02::/16 } keep state\n"
        "block return in quick on bridge100 inet6 from fd12:3456:789a::/64 to ! fd12:3456:789a::/64\n";
    assert(n5 == exp5.size() && std::string(rules, n5) == exp5);

    // 6. Waiting with ipv6Enabled=true & empty ipv6Prefix -> blocks port 53 + allows :: DAD/RS + fail-closed inet6
    HotPfSpec waitNoPfx = activeNoPfx;
    waitNoPfx.tunnel = {};
    const size_t n6 = hotPfRender(rules, sizeof(rules), &waitNoPfx);
    const std::string r6(rules, n6);
    assert(n6 > 0);
    assert(r6.find("block return in quick on bridge100 inet6 proto { tcp, udp } from any to any port 53\n") != std::string::npos);
    assert(r6.find("pass in quick on bridge100 inet6 from { ::, fe80::/10 } to { fe80::/10, ff02::/16 } keep state\n"
                   "block return in quick on bridge100 inet6 from any to any\n") != std::string::npos);

    // 7. allowScrub == false omits scrub lines
    HotPfSpec noScrub = dual;
    noScrub.allowScrub = false;
    const size_t n7 = hotPfRender(rules, sizeof(rules), &noScrub);
    const std::string r7(rules, n7);
    assert(n7 > 0 && r7.find("scrub ") == std::string::npos);

#ifdef __APPLE__
    assert(pfctlCheckSyntax(exp1));
    assert(pfctlCheckSyntax(exp2));
    assert(pfctlCheckSyntax(r3));
    assert(pfctlCheckSyntax(r4a));
    assert(pfctlCheckSyntax(exp5));
    assert(pfctlCheckSyntax(r6));
    assert(pfctlCheckSyntax(r7));
#endif
}

void testLeaving() {
    for (const char *line : { "on", "off", "status", "set idle=5", "set name=41" }) {
        const HotAsk a = ask(line);
        assert(!hotRefuse(&a, false, false) && !hotRefuse(&a, true, false));
        Tablet t;
        t.on();
        t.s.ap.clients = 2u;
        t.turn();
        t.h.want = false;
        const char *const word = hotRefuse(&a, true, true);
        assert((word != nullptr) == (a.kind == ASK_ON) && (!word || strcmp(word, "leaving") == 0));
        if (!word && (a.kind == ASK_ON || a.kind == ASK_OFF)) hotSwitch(&t.h, a.kind == ASK_ON, t.s.now);
        t.run(5);
        assert(t.clean() && t.did[DO_AP_ON] == 1);
    }
    const HotAsk show = ask("show"), bad = ask("set idle=1x");
    assert(!hotRefuse(&show, true, true) && strcmp(hotRefuse(&show, false, false), "rights") == 0 && strcmp(hotRefuse(&bad, true, true), "idle") == 0);
}

void testAnswer() {
    Tablet t;
    t.c.chan = 5180u;
    strcpy(t.c.uplink, "en0");
    t.c.ipv6 = true;
    t.c.tunnel = true;
    t.s.tunnel.active = true;
    strcpy(t.s.tunnel.ifname, "utun4");
    t.s.tunnel.ifindex = 12u;
    t.s.tunnel.ipv4 = ip(203, 0, 113, 2);
    strcpy(t.s.uplinks, "en0,en3");
    strcpy(t.s.ipv6Prefix, "fd12:3456:789a::/64");
    t.on();
    t.s.ap.clients = 3u;
    t.s.ap.mhz = 5180u;
    t.turn();

    assert(t.c.credGen == 0u);
    const std::string pass(63, '~'), name(32, 'n');
    const HotAsk a = ask("set pass=" + hex(pass) + " name=" + hex(name) + " idle=240");
    hotTake(&t.c, &a);
    assert(t.c.credGen == 1u);
    char text[HOT_TEXT];
    assert(hotAnswer(text, sizeof(text), &t.h, &t.s, &t.c, false) > 0);
    std::string got = text;
    assert(got.find("ok=1 on=1 state=up ended=none name=" + hex(name)) == 0);
    assert(got.find(" clients=3 most=10 joined=1 mhz=5180 chan=5180 chanbad=0 uplink=en0 uplinks=en0,en3 ipv6=1 ipv6pfx=fd12:3456:789a::/64 tunnel=1 tunstate=active tunif=utun4 starts=1 cred=1 awake=1\n") != std::string::npos);
    assert(got.find("pass") == std::string::npos && got.find("qr=") == std::string::npos && got.find(hex(pass)) == std::string::npos);

    const size_t n = hotAnswer(text, sizeof(text), &t.h, &t.s, &t.c, true);
    got = text;
    assert(n == got.size() && got.find(" pass=" + hex(pass) + " qr=") != std::string::npos && got.back() == '\n');
    const size_t qrPos = got.find(" qr=") + 4;
    const std::string qrHex = got.substr(qrPos, got.size() - qrPos - 1);
    // Independent fixed ZXing Wi-Fi QR expected payload (non-self-proving)
    const std::string fixedExpectedQr = "WIFI:T:WPA;S:" + std::string(32, 'n') + ";P:" + std::string(63, '~') + ";;";
    assert(unhex(qrHex) == fixedExpectedQr);

    // If look() detects missing anchor rules (pfLoaded == false) OR missing root anchor (pfReady == false)
    // before next turn(), hotAnswer MUST NOT report stale active or waiting!
    {
        HotSeen drop = t.s;
        drop.pfLoaded = false;
        assert(hotEffectiveTunnelState(t.c.tunnel, &t.h, &drop) == TUN_ERROR);
        assert(hotAnswer(text, sizeof(text), &t.h, &drop, &t.c, false) > 0);
        assert(std::string(text).find(" tunstate=error tunif= ") != std::string::npos);

        HotSeen rootDrop = t.s;
        rootDrop.pfReady = false;
        assert(hotEffectiveTunnelState(t.c.tunnel, &t.h, &rootDrop) == TUN_ERROR);
        assert(hotAnswer(text, sizeof(text), &t.h, &rootDrop, &t.c, false) > 0);
        assert(std::string(text).find(" tunstate=error tunif= ") != std::string::npos);

        // Tunnel vanishes while ap.ready == 0 (hotStep returns HOT_NOT_READY early) -> MUST NOT keep reporting active/utun4!
        HotSeen tunVanished = t.s;
        tunVanished.ap.ready = 0u;
        tunVanished.tunnel = {};
        assert(hotEffectiveTunnelState(t.c.tunnel, &t.h, &tunVanished) == TUN_ERROR);
        assert(hotAnswerPfDegraded(t.c.tunnel, &t.h, &tunVanished));
        assert(hotAnswer(text, sizeof(text), &t.h, &tunVanished, &t.c, false) > 0);
        assert(std::string(text).find(" tunstate=error tunif= ") != std::string::npos);

        // Intentional `set tunnel=0` immediate reply BEFORE first turn() skips detectTunnel (s.tunnel = {}):
        // 1) From TUN_ACTIVE -> MUST report tunnel=0 tunstate=off (never false-alarm cleanup error!)
        HotConf disabledConf = t.c;
        disabledConf.tunnel = false;
        HotSeen disabledSeen = t.s;
        disabledSeen.tunnel = {};
        assert(hotEffectiveTunnelState(disabledConf.tunnel, &t.h, &disabledSeen) == TUN_OFF);
        assert(!hotAnswerPfDegraded(disabledConf.tunnel, &t.h, &disabledSeen));
        assert(hotAnswer(text, sizeof(text), &t.h, &disabledSeen, &disabledConf, false) > 0);
        assert(std::string(text).find(" tunnel=0 tunstate=off tunif= ") != std::string::npos);

        // 2) From pre-existing enable-time TUN_ERROR (!pfReady, no rules loaded, pfClearFailed == false) ->
        //    `set tunnel=0` MUST report tunnel=0 tunstate=off (never false-alarm cleanup failure!)
        {
            Tablet noPf;
            noPf.c.tunnel = true;
            noPf.s.pfReady = false;
            noPf.on();
            assert(noPf.h.tunnelState == TUN_ERROR && !noPf.h.pfClearFailed && !noPf.s.pfLoaded && !noPf.s.pfDirty);
            noPf.c.tunnel = false;
            HotSeen noPfSeen = noPf.s;
            noPfSeen.tunnel = {};
            assert(hotEffectiveTunnelState(noPf.c.tunnel, &noPf.h, &noPfSeen) == TUN_OFF);
            assert(hotAnswer(text, sizeof(text), &noPf.h, &noPfSeen, &noPf.c, false) > 0);
            assert(std::string(text).find(" tunnel=0 tunstate=off tunif= ") != std::string::npos);
        }

        // 3) Genuine DO_TUNNEL_CLEAR failure sets pfClearFailed=true -> reports tunnel=0 tunstate=error EVEN IF
        //    vmnet rebuilds (DO_UNSHARE succeeds!) during backoff, and clears to tunstate=off only when clear succeeds!
        {
            Tablet clr;
            clr.c.tunnel = true;
            clr.s.tunnel = t.s.tunnel;
            clr.on();
            assert(clr.h.tunnelState == TUN_ACTIVE && clr.s.pfLoaded);
            clr.c.tunnel = false;
            clr.pfClearWorks = 0;
            clr.turn();
            assert(clr.h.pfClearFailed && clr.h.tunnelState == TUN_ERROR && clr.s.pfDirty);
            // Toggle IPv6 while PF clear is in backoff -> DO_UNSHARE succeeds, MUST NOT hide pfClearFailed!
            clr.c.ipv6 = false;
            clr.h.renewShare = true;
            clr.turn();
            assert(clr.h.pfClearFailed && clr.s.pfDirty);
            assert(hotEffectiveTunnelState(clr.c.tunnel, &clr.h, &clr.s) == TUN_ERROR);
            assert(hotAnswer(text, sizeof(text), &clr.h, &clr.s, &clr.c, false) > 0);
            assert(std::string(text).find(" tunnel=0 tunstate=error tunif= ") != std::string::npos);
            // Now PF clear succeeds -> clears pfClearFailed & restores TUN_OFF!
            clr.pfClearWorks = 1;
            clr.s.now += HOT_TUNNEL_AGAIN;
            clr.turn();
            assert(!clr.h.pfClearFailed && !clr.s.pfLoaded && !clr.s.pfDirty && clr.h.tunnelState == TUN_OFF);
            assert(hotEffectiveTunnelState(clr.c.tunnel, &clr.h, &clr.s) == TUN_OFF);
        }

        // 4) Cold-start pfClear() failure fed into hotDone() while tunnel=0, idle=0, and ap.ready=0:
        //    MUST report TUN_ERROR and keep retrying DO_TUNNEL_CLEAR even while Wi-Fi stays HOT_NOT_READY!
        {
            Tablet cold;
            cold.c.tunnel = false;
            cold.c.idleMin = 0;
            cold.s.ap.ready = 0u;
            cold.s.pfDirty = true;
            cold.pfClearWorks = 0;
            hotDone(&cold.h, &cold.c, DO_TUNNEL_CLEAR, false, false, false, cold.s.now);
            hotSwitch(&cold.h, true, cold.s.now);
            assert(cold.h.pfClearFailed && hotEffectiveTunnelState(cold.c.tunnel, &cold.h, &cold.s) == TUN_ERROR);
            cold.order.clear();
            cold.turn();
            assert(cold.h.state == HOT_NOT_READY && cold.order == "v" && cold.h.pfClearFailed);
            cold.pfClearWorks = 1;
            cold.s.now += HOT_TUNNEL_AGAIN;
            cold.order.clear();
            cold.turn();
            assert(cold.h.state == HOT_NOT_READY && cold.order == "v" && !cold.h.pfClearFailed && !cold.s.pfDirty);
            assert(hotEffectiveTunnelState(cold.c.tunnel, &cold.h, &cold.s) == TUN_OFF);
        }

        // 5) Cold-start pfClear() SUCCEEDS while tunnel=1 and ap.ready=0 (before hotSwitch(true)):
        //    MUST report TUN_OFF (NOT bogus TUN_ERROR!) while waiting for Wi-Fi ready!
        {
            Tablet coldTun;
            coldTun.c.tunnel = true;
            coldTun.s.ap.ready = 0u;
            hotDone(&coldTun.h, &coldTun.c, DO_TUNNEL_CLEAR, true, false, false, coldTun.s.now);
            hotSwitch(&coldTun.h, true, coldTun.s.now);
            coldTun.turn();
            assert(coldTun.h.state == HOT_NOT_READY && coldTun.h.tunnelState == TUN_OFF && !coldTun.h.pfClearFailed);
            assert(hotEffectiveTunnelState(coldTun.c.tunnel, &coldTun.h, &coldTun.s) == TUN_OFF);
        }

        // 6) Cold-start pfClear() FAILS while tunnel=1, idle=0, and ap.ready=0:
        //    MUST keep retrying DO_TUNNEL_CLEAR while HOT_NOT_READY, and clear to TUN_OFF once succeeded!
        {
            Tablet coldTunFail;
            coldTunFail.c.tunnel = true;
            coldTunFail.c.idleMin = 0;
            coldTunFail.s.ap.ready = 0u;
            coldTunFail.s.pfDirty = true;
            coldTunFail.pfClearWorks = 0;
            hotDone(&coldTunFail.h, &coldTunFail.c, DO_TUNNEL_CLEAR, false, false, false, coldTunFail.s.now);
            hotSwitch(&coldTunFail.h, true, coldTunFail.s.now);
            coldTunFail.order.clear();
            coldTunFail.turn();
            assert(coldTunFail.h.state == HOT_NOT_READY && coldTunFail.order == "v" && coldTunFail.h.pfClearFailed && coldTunFail.h.tunnelState == TUN_ERROR);
            coldTunFail.pfClearWorks = 1;
            coldTunFail.s.now += HOT_TUNNEL_AGAIN;
            coldTunFail.order.clear();
            coldTunFail.turn();
            assert(coldTunFail.h.state == HOT_NOT_READY && coldTunFail.order == "v" && !coldTunFail.h.pfClearFailed && !coldTunFail.s.pfDirty && coldTunFail.h.tunnelState == TUN_OFF);
        }

        HotRun waitingRun = t.h;
        waitingRun.tunnelState = TUN_WAITING;
        assert(hotEffectiveTunnelState(t.c.tunnel, &waitingRun, &drop) == TUN_ERROR);
        assert(hotEffectiveTunnelState(t.c.tunnel, &waitingRun, &rootDrop) == TUN_ERROR);

        // Multi-client notification broadcast, failed notify_post retry & deduplication across HOT_NOT_READY (!ap.ready):
        // 1) steady active -> CLI status detects PF drop under HOT_NOT_READY -> hotAnswerPfDegraded() == true!
        // 2) failed notify_post(NOTE) does NOT commit cache -> next turn retries cleanly!
        // 3) once notify_post succeeds -> Control Center receives degradation ONCE; subsequent refreshes/turns emit ZERO (no loop!)
        // 4) recovery back to TUN_ACTIVE ("utun4") emits ONE recovery broadcast!
        HotSeen notReadyDrop = drop;
        notReadyDrop.ap.ready = 0u;
        assert(hotAnswerPfDegraded(t.c.tunnel, &t.h, &notReadyDrop));
        assert(hotAnswerPfDegraded(t.c.tunnel, &t.h, &rootDrop));
        assert(!hotAnswerPfDegraded(t.c.tunnel, &t.h, &t.s));

        HotNotifyTunnel nt = {};
        assert(hotNotifyTunnelCommit(&nt, TUN_ACTIVE, "utun4", true));
        assert(!hotNotifyTunnelChanged(&nt, TUN_ACTIVE, "utun4"));
        // Failed notify_post on degradation MUST NOT suppress retry!
        assert(hotNotifyTunnelCommit(&nt, TUN_ERROR, "", false));
        assert(hotNotifyTunnelChanged(&nt, TUN_ERROR, ""));
        // Retry succeeds -> broadcasts ONCE & commits cache!
        assert(hotNotifyTunnelCommit(&nt, TUN_ERROR, "", true));
        // Control Center refresh & turn() while !ap.ready -> ZERO extra broadcasts!
        assert(!hotNotifyTunnelCommit(&nt, TUN_ERROR, "", true));
        assert(!hotNotifyTunnelChanged(&nt, TUN_ERROR, ""));
        // Recovery back to TUN_ACTIVE ("utun4") broadcasts ONCE!
        assert(hotNotifyTunnelCommit(&nt, TUN_ACTIVE, "utun4", true));
        assert(!hotNotifyTunnelCommit(&nt, TUN_ACTIVE, "utun4", true));
        // Failed degradation broadcast followed IMMEDIATELY by fast recovery back to TUN_ACTIVE ("utun4")
        // MUST STILL broadcast once via retryPost so a UI that received the error reply never stays stale!
        assert(hotNotifyTunnelCommit(&nt, TUN_ERROR, "", false));
        assert(nt.retryPost && hotNotifyTunnelChanged(&nt, TUN_ACTIVE, "utun4"));
        assert(hotNotifyTunnelCommit(&nt, TUN_ACTIVE, "utun4", true));
        assert(!nt.retryPost && !hotNotifyTunnelChanged(&nt, TUN_ACTIVE, "utun4"));
    }

    // Password-only change increments credGen even when hotspot is OFF (while non-credential edits do not)
    t.off();
    const HotAsk idleOnly = ask("set idle=30");
    hotTake(&t.c, &idleOnly);
    assert(t.c.credGen == 1u);
    const HotAsk passOnly = ask("set pass=" + hex("RotatedPass42"));
    hotTake(&t.c, &passOnly);
    assert(t.c.credGen == 2u);
    assert(hotAnswer(text, sizeof(text), &t.h, &t.s, &t.c, false) > 0);
    assert(std::string(text).find(" cred=2 ") != std::string::npos);

    // Worst-case all-escaped 32-byte SSID + 63-byte pass still fits inside HOT_TEXT (1024)
    const HotAsk worst = ask("set name=" + hex(std::string(32, ';')) + " pass=" + hex(std::string(63, '\\')));
    hotTake(&t.c, &worst);
    assert(t.c.credGen == 3u);
    assert(hotAnswer(text, sizeof(text), &t.h, &t.s, &t.c, true) > 0);
}

// The control centre has a sentence for every word the service can say (checked within each dedicated switch).
void testWords() {
    const std::string here = __FILE__;
    const size_t slash = here.find_last_of('/');
    const std::string dir = (slash == std::string::npos ? std::string(".") : here.substr(0, slash)) + "/../tools/tablet/OPDTouchControl/";
    std::ifstream f(dir + "OPDHotspotCore.swift", std::ios::binary);
    std::string page((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    assert(!page.empty());
    const size_t pSentence = page.find("var sentence: String {");
    const size_t pTunnel   = page.find("var tunnelSentence: String {");
    const size_t pError    = page.find("static func errorSentence(");
    assert(pSentence != std::string::npos && pTunnel != std::string::npos && pError != std::string::npos);
    assert(pSentence < pTunnel && pTunnel < pError);
    const std::string stateAndEnd = page.substr(pSentence, pTunnel - pSentence);
    const std::string tunnelSec   = page.substr(pTunnel, pError - pTunnel);
    const std::string errorSec    = page.substr(pError);
    const size_t pEnded = stateAndEnd.find("switch ended {");
    assert(pEnded != std::string::npos);
    const std::string stateSec = stateAndEnd.substr(0, pEnded);
    const std::string endedSec = stateAndEnd.substr(pEnded);

    for (int s = HOT_STARTING; s <= HOT_STOPPING; ++s) {
        const std::string w = hotStateWord(static_cast<HotState>(s));
        assert(stateSec.find("case \"" + w + "\": ") != std::string::npos ||
               stateSec.find("case \"" + w + "\":\n") != std::string::npos);
    }
    for (int e = END_IDLE; e <= END_OUTSIDE; ++e) {
        assert(endedSec.find(std::string("case \"") + hotEndWord(static_cast<HotEnd>(e)) + "\": return") != std::string::npos);
    }
    for (int v = TUN_OFF; v <= TUN_ERROR; ++v) {
        const std::string w = hotTunnelStateWord(static_cast<HotTunnelState>(v));
        assert(tunnelSec.find("case \"" + w + "\":") != std::string::npos);
    }
    for (const char *refused : { "rights", "name", "pass", "keep", "idle", "chan", "uplink", "ipv6", "tunnel", "leaving" }) {
        assert(errorSec.find(std::string("case \"") + refused + "\": return") != std::string::npos);
    }
}

}  // namespace

int main() {
    testNames();
    testChannels();
    testKernelSet();
    testRequests();
    testFile();
    testWifiQr();
    testChoices();
    testOnOff();
    testNoInterface();
    testForeignAccessPoint();
    testGoodbye();
    testIdle();
    testSleepAndWifi();
    testTroubles();
    testChanFallback();
    testUplinkPinning();
    testTunnelLifecycle();
    testPfBook();
    testShareLife();
    testPfRootAnchorAndNormalize();
    testPfRender();
    testLeaving();
    testAnswer();
    testWords();
    printf("hotspot_host_test: ALL PASSED\n");
    return 0;
}
