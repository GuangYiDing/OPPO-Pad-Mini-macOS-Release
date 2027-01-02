// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-hotspot: the tablet's own hotspot and travel router, for other devices to use its internet or tunnel connection.
//
// Four parts belong together: the access point (kern.opd2515.hotspot, WPA2 on the tablet's Wi-Fi channel or chosen non-DFS channel), macOS's
// address server and translation (macOS 26+ vmnet_network_* in shared mode, which makes a bridge), the access point's interface as a member of
// that bridge, and an optional independent PF anchor (com.apple/org.unixnu.opd-hotspot) for transparent global tunnel exit. What to do when is
// decided in hotspot-core.h; this file does it.
//
// launchd holds the socket and starts the service when somebody asks (../OPDTouchControl/OPDHotspotView.swift, or this program with an argument).
// It ends by itself some seconds after the last question while the hotspot is off. SIGTERM takes everything down first.
// Name and passphrase are in a file that only root reads; they are in no log and no program's arguments, the passphrase in no answer to `status`.
// Administrators can get at the passphrase, see hotMaySee.
//
//   opd-hotspot status | on | off | show | keep <0|1> | idle <minutes, 0 = never> | chan <0|MHz> | uplink <auto|enN> | ipv6 <0|1> | tunnel <0|1> | set
// Build on macOS 26+:
//   clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -o opd-hotspot opd-hotspot.c -framework vmnet -framework IOKit -framework CoreFoundation
#define __STDC_WANT_LIB_EXT1__ 1   // memset_s
#include "hotspot-core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <launch.h>
#include <libproc.h>
#include <mach/mach.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <notify.h>
#include <poll.h>
#include <readpassphrase.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/qos.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vmnet/vmnet.h>
#include <xpc/xpc.h>

extern char **environ;

#define SOCKET_PATH   "/var/run/org.unixnu.opd-hotspot.sock"
#define SETTINGS_DIR  "/var/db/opd-hotspot"
#define SETTINGS      SETTINGS_DIR "/settings"
#define PF_TOKEN_FILE SETTINGS_DIR "/pf-token"
#define PF_LOCK_FILE  SETTINGS_DIR "/service.lock"
#define PFCTL_PATH    "/sbin/pfctl"
#define NOTE          "org.unixnu.opd.hotspot"   // posted when the state has changed
enum { LINGER = 15, PFCTL_TIMEOUT_MS = 5000 };

static dispatch_queue_t queue, vmQueue;          // everything below belongs to `queue`
static HotConf conf;
static HotRun run;
static char bootId[40];
static _Atomic bool leaving = false;
static double lastAsked;

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void say(const char *what, const char *detail) {
    char at[32];
    const time_t t = time(NULL);
    struct tm tm;
    strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&t, &tm));
    printf("%s %s%s%s\n", at, what, detail[0] ? ": " : "", detail);
    fflush(stdout);
    if (ftello(stdout) > 256 * 1024) { rewind(stdout); (void)ftruncate(fileno(stdout), 0); }
}

// ---- Settings ----

static void save(void) {
    char text[HOT_TEXT];
    strlcpy(conf.boot, bootId, sizeof(conf.boot));
    const size_t len = hotConfWrite(&conf, text, sizeof(text));
    (void)mkdir(SETTINGS_DIR, 0700);
    (void)unlink(SETTINGS ".new");
    const int fd = open(SETTINGS ".new", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && len > 0 && write(fd, text, len) == (ssize_t)len && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    ok = ok && rename(SETTINGS ".new", SETTINGS) == 0;
    memset_s(text, sizeof(text), 0, sizeof(text));
    if (!ok) say("settings not saved", strerror(errno));
}

static void load(void) {
    char text[HOT_TEXT] = "";
    const int fd = open(SETTINGS, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd >= 0) {
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 077) == 0) {
            const ssize_t n = read(fd, text, sizeof(text) - 1);
            text[n > 0 ? n : 0] = 0;
        } else {
            say("settings not used", "the file is not root's alone");
        }
        close(fd);
    }
    hotConfRead(text, &conf);
    memset_s(text, sizeof(text), 0, sizeof(text));
    if (hotConfOk(&conf)) return;
    for (int i = 0; i < HOT_FIRST_PASS; ++i) conf.pass[i] = hotAlphabet[arc4random_uniform(sizeof(hotAlphabet) - 1)];
    conf.pass[HOT_FIRST_PASS] = 0;
    conf.passLen = HOT_FIRST_PASS;
    save();
}

// ---- Interfaces and bridges ----
// The bridge's requests go through SIOCSDRVSPEC and SIOCGDRVSPEC. Their numbers and these two structures are those of xnu, bsd/net/if_bridgevar.h.

enum { BRIDGE_ADD = 0, BRIDGE_REMOVE = 1, BRIDGE_MEMBERS = 6 };
#pragma pack(4)
typedef struct {
    char     name[IFNAMSIZ];
    uint32_t flags, stpFlags, cost;
    uint8_t  port, priority, protocol, role, state;
    uint32_t addresses, addressesMost, addressesOver;
    uint8_t  pad[32];
} BridgeMember;
typedef struct { uint32_t len; void *list; } BridgeList;
#pragma pack()
_Static_assert(sizeof(BridgeMember) == 80 && sizeof(BridgeList) == 12, "if_bridgevar.h");

static int control(unsigned long request, void *with) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    const int rc = ioctl(fd, request, with), why = errno;
    close(fd);
    errno = why;
    return rc;
}

static int bridgeDo(const char *bridge, unsigned long what, void *with, size_t len) {
    struct ifdrv d;
    memset(&d, 0, sizeof(d));
    strlcpy(d.ifd_name, bridge, sizeof(d.ifd_name));
    d.ifd_cmd = what;
    d.ifd_len = len;
    d.ifd_data = with;
    return control(what == BRIDGE_MEMBERS ? SIOCGDRVSPEC : SIOCSDRVSPEC, &d);
}

static int bridgeMember(const char *bridge, const char *member, unsigned long what) {
    BridgeMember m;
    memset(&m, 0, sizeof(m));
    strlcpy(m.name, member, sizeof(m.name));
    return bridgeDo(bridge, what, &m, sizeof(m));
}

// All bridges with their members and first address, and (nets) the networks of all interfaces.
static int bridgesFromAddrs(const struct ifaddrs *all, HotBridge *out, HotNet *nets, int *numNets, int mostNets) {
    int n = 0;
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr) continue;
        if (a->ifa_addr->sa_family == AF_LINK && strncmp(a->ifa_name, "bridge", 6) == 0 && n < HOT_BRIDGES) {
            HotBridge *b = &out[n++];
            memset(b, 0, sizeof(*b));
            strlcpy(b->name, a->ifa_name, sizeof(b->name));
            BridgeMember list[HOT_MEMBERS];
            memset(list, 0, sizeof(list));
            BridgeList ask = { sizeof(list), list };
            if (bridgeDo(b->name, BRIDGE_MEMBERS, &ask, sizeof(ask)) != 0) {
                b->membersUnknown = true;
                continue;
            }
            for (; b->members < HOT_MEMBERS && (size_t)b->members < ask.len / sizeof(list[0]); ++b->members) {
                strlcpy(b->member[b->members], list[b->members].name, sizeof(b->member[0]));
            }
        }
        if (nets && a->ifa_addr->sa_family == AF_INET && a->ifa_netmask && *numNets < mostNets) {
            nets[*numNets].addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
            nets[(*numNets)++].mask = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_netmask)->sin_addr.s_addr);
        }
    }
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {   // the addresses come after the links of the same interface, but nobody promises it
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        for (int i = 0; i < n; ++i) {
            if (out[i].addr == 0 && strcmp(out[i].name, a->ifa_name) == 0) out[i].addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
        }
    }
    return n;
}

static int bridges(HotBridge *out, HotNet *nets, int *numNets, int mostNets) {
    struct ifaddrs *all = NULL;
    if (getifaddrs(&all) != 0) return 0;
    const int n = bridgesFromAddrs(all, out, nets, numNets, mostNets);
    freeifaddrs(all);
    return n;
}

// Enumerate active L2 uplinks (strict enN excluding en1, AP ifname, and bridge members) with usable IPv4 addresses.
static void scanUplinks(const struct ifaddrs *all, const HotBridge *bridgeList, int nBridges, const char *apIfname, HotSeen *s) {
    char found[16][16];
    int nFound = 0;
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if ((a->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) continue;
        const size_t nlen = strlen(a->ifa_name);
        if (strncmp(a->ifa_name, "en", 2) != 0 || !hotUplinkOk(a->ifa_name, nlen)) continue;
        if (apIfname[0] && strcmp(a->ifa_name, apIfname) == 0) continue;
        bool inBridge = false;
        for (int i = 0; i < nBridges && !inBridge; ++i) inBridge = hotHas(&bridgeList[i], a->ifa_name);
        if (inBridge) continue;
        const uint32_t addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
        if (addr == 0u || (addr >> 24) == 127u || (addr >> 16) == ((169u << 8) | 254u)) continue;
        bool dup = false;
        for (int i = 0; i < nFound && !dup; ++i) dup = strcmp(found[i], a->ifa_name) == 0;
        if (!dup && nFound < 16) strlcpy(found[nFound++], a->ifa_name, sizeof(found[0]));
    }
    // Simple insertion sort for deterministic output
    for (int i = 1; i < nFound; ++i) {
        char key[16];
        strlcpy(key, found[i], sizeof(key));
        int j = i - 1;
        while (j >= 0 && strcmp(found[j], key) > 0) {
            strlcpy(found[j + 1], found[j], sizeof(found[0]));
            --j;
        }
        strlcpy(found[j + 1], key, sizeof(found[0]));
    }
    s->uplinks[0] = 0;
    s->uplinkReady = false;
    for (int i = 0; i < nFound; ++i) {
        if (i > 0) strlcat(s->uplinks, ",", sizeof(s->uplinks));
        strlcat(s->uplinks, found[i], sizeof(s->uplinks));
        if (conf.uplink[0] && strcmp(found[i], conf.uplink) == 0) s->uplinkReady = true;
    }
    if (!conf.uplink[0]) s->uplinkReady = nFound > 0;
}

// ---- Global tunnel detection via PF_ROUTE RTM_GET (zero packets sent) ----

#define RT_ROUNDUP(a) ((a) > 0 ? (1u + (((size_t)(a) - 1u) | (sizeof(uint32_t) - 1u))) : sizeof(uint32_t))

static uint32_t routeQueryIfIndex(const struct sockaddr *dst, size_t dstLen) {
    static int seqCounter = 1;
    const int fd = socket(PF_ROUTE, SOCK_RAW, AF_UNSPEC);
    if (fd < 0) return 0u;
    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    uint8_t buf[512];
    memset(buf, 0, sizeof(buf));
    const pid_t pid = getpid();
    const int seq = ++seqCounter;
    struct rt_msghdr *rtm = (struct rt_msghdr *)(void *)buf;
    rtm->rtm_version = RTM_VERSION;
    rtm->rtm_type = RTM_GET;
    rtm->rtm_addrs = RTA_DST | RTA_IFP;
    rtm->rtm_pid = pid;
    rtm->rtm_seq = seq;

    size_t off = sizeof(struct rt_msghdr);
    memcpy(buf + off, dst, dstLen);
    off += RT_ROUNDUP(dstLen);

    struct sockaddr_dl sdl;
    memset(&sdl, 0, sizeof(sdl));
    sdl.sdl_len = sizeof(sdl);
    sdl.sdl_family = AF_LINK;
    memcpy(buf + off, &sdl, sizeof(sdl));
    off += RT_ROUNDUP(sizeof(sdl));
    rtm->rtm_msglen = (u_short)off;

    if (write(fd, buf, off) != (ssize_t)off) { close(fd); return 0u; }

    uint32_t ifindex = 0u;
    const double deadline = now() + 0.2;
    for (int tries = 0; tries < 32; ++tries) {
        const double rem = deadline - now();
        if (rem <= 0) break;
        struct pollfd pfd = { fd, POLLIN, 0 };
        const int pr = poll(&pfd, 1, (int)(rem * 1000.0) + 1);
        if (pr <= 0) break;
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n < (ssize_t)sizeof(struct rt_msghdr)) continue;
        const struct rt_msghdr *rep = (const struct rt_msghdr *)(const void *)buf;
        if (rep->rtm_version != RTM_VERSION || rep->rtm_type != RTM_GET || rep->rtm_pid != pid || rep->rtm_seq != seq) continue;
        if (rep->rtm_errno != 0 || !(rep->rtm_flags & RTF_UP) || (rep->rtm_flags & (RTF_REJECT | RTF_BLACKHOLE))) break;
        if (rep->rtm_index != 0) { ifindex = rep->rtm_index; break; }
        size_t pos = sizeof(struct rt_msghdr);
        for (int bit = 1; bit <= RTA_IFP && pos < (size_t)n; bit <<= 1) {
            if (!(rep->rtm_addrs & bit)) continue;
            const struct sockaddr *sa = (const struct sockaddr *)(const void *)(buf + pos);
            if (pos + sizeof(struct sockaddr) > (size_t)n) break;
            if (bit == RTA_IFP && sa->sa_family == AF_LINK && pos + sizeof(struct sockaddr_dl) <= (size_t)n) {
                ifindex = ((const struct sockaddr_dl *)(const void *)sa)->sdl_index;
                break;
            }
            pos += RT_ROUNDUP(sa->sa_len);
        }
        break;
    }
    close(fd);
    return ifindex;
}

static uint32_t routeIfIndex4(uint32_t dstHostOrder) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(dstHostOrder);
    return routeQueryIfIndex((const struct sockaddr *)(const void *)&sin, sizeof(sin));
}

static uint32_t routeIfIndex6(const uint8_t dst[16]) {
    struct sockaddr_in6 sin6;
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_len = sizeof(sin6);
    sin6.sin6_family = AF_INET6;
    memcpy(&sin6.sin6_addr, dst, 16);
    return routeQueryIfIndex((const struct sockaddr *)(const void *)&sin6, sizeof(sin6));
}

static HotTunnelTarget detectTunnel(const struct ifaddrs *all) {
    HotTunnelTarget t;
    memset(&t, 0, sizeof(t));
    // Probe both halves of IPv4 space (0/1: 1.1.1.1 and 128/1: 223.5.5.5) without sending packets.
    const uint32_t idxA = routeIfIndex4((1u << 24) | (1u << 16) | (1u << 8) | 1u);
    if (idxA == 0u) return t;
    const uint32_t idxB = routeIfIndex4((223u << 24) | (5u << 16) | (5u << 8) | 5u);
    if (idxA != idxB) return t;

    char ifname[IF_NAMESIZE] = "";
    if (!if_indextoname(idxA, ifname) || !hotTunnelIfOk(ifname)) return t;

    bool upRunning = false;
    uint32_t ipv4 = 0u;
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (strcmp(a->ifa_name, ifname) != 0) continue;
        if ((a->ifa_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)) upRunning = true;
        if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && ipv4 == 0u) {
            const uint32_t addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
            if (addr != 0u && (addr >> 24) != 127u) ipv4 = addr;
        }
    }
    if (!upRunning || ipv4 == 0u) return t;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name));
    uint16_t mtu = 1500u;
    if (control(SIOCGIFMTU, &ifr) == 0 && ifr.ifr_mtu > 0 && ifr.ifr_mtu <= 65535) mtu = (uint16_t)ifr.ifr_mtu;

    t.active = true;
    strlcpy(t.ifname, ifname, sizeof(t.ifname));
    t.ifindex = idxA;
    t.ipv4 = ipv4;
    t.mtu = mtu;

    // Check global IPv6 routes (2606:4700:4700::1111 and 2400:3200::1) onto the same tunnel interface.
    static const uint8_t dst6A[16] = { 0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 };
    static const uint8_t dst6B[16] = { 0x24, 0x00, 0x32, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01 };
    if (routeIfIndex6(dst6A) == idxA && routeIfIndex6(dst6B) == idxA) {
        for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
            if (strcmp(a->ifa_name, ifname) != 0 || !a->ifa_addr || a->ifa_addr->sa_family != AF_INET6) continue;
            const struct in6_addr *addr6 = &((const struct sockaddr_in6 *)(const void *)a->ifa_addr)->sin6_addr;
            if (!IN6_IS_ADDR_LINKLOCAL(addr6) && !IN6_IS_ADDR_LOOPBACK(addr6) && !IN6_IS_ADDR_UNSPECIFIED(addr6)) {
                t.hasIpv6 = true;
                memcpy(t.ipv6, addr6, 16);
                break;
            }
        }
    }
    return t;
}

// ---- Sharing: macOS 26+ vmnet ----

typedef struct {
    dispatch_semaphore_t sem;
    _Atomic int refs;
    _Atomic vmnet_return_t status;
} VmWait;

static VmWait *vmWaitCreate(void) {
    VmWait *w = (VmWait *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->sem = dispatch_semaphore_create(0);
    atomic_init(&w->refs, 2);
    atomic_init(&w->status, VMNET_FAILURE);
    return w;
}

static void vmWaitRelease(VmWait *w) {
    if (atomic_fetch_sub(&w->refs, 1) == 1) {
        dispatch_release(w->sem);
        free(w);
    }
}

enum { SHARE_STOP_IDLE = 0, SHARE_STOP_IN_PROGRESS = 1, SHARE_STOP_DONE_LATE = 2 };

static interface_ref shareRef;
static vmnet_network_ref shareNetRef;
static HotShareLife shareLife;
static _Atomic int shareStopState = SHARE_STOP_IDLE;
static uint32_t shareSubnet;
static uint32_t shareGateway;
static uint32_t lastShareNet;
static uint32_t shareGen;
static char shareBridge[16];
static char shareIpv6Prefix[64];
static char shareAppliedUplink[16];
static bool shareAppliedIpv6;

static HotPfBook pfBook;
static HotNotifyTunnel notifyTunnel;
static char pfToken[32];
static char pfReleasedToken[32];
static bool pfChecked, pfReadyCache, pfAllowScrubCache;
static double pfCheckedAt;
static int serviceLockFd = -1;

static int acquireServiceLock(bool wait) {
    (void)mkdir(SETTINGS_DIR, 0700);
    const int fd = open(PF_LOCK_FILE, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    const int op = wait ? LOCK_EX : (LOCK_EX | LOCK_NB);
    while (flock(fd, op) != 0) {
        if (errno == EINTR) continue;
        const int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static void turn(void);

static void resetShareState(void) {
    shareRef = NULL;
    if (shareNetRef) {
        CFRelease(shareNetRef);
        shareNetRef = NULL;
    }
    shareLife.handleAlive = false;
    shareLife.startFailedSeq = 0u;
    shareLife.stopInProgress = false;
    shareLife.stopDoneLate = false;
    shareSubnet = 0;
    shareGateway = 0;
    shareBridge[0] = 0;
    shareIpv6Prefix[0] = 0;
    shareAppliedUplink[0] = 0;
    shareAppliedIpv6 = false;
}

static bool unshare(void) {
    const int ss = atomic_load(&shareStopState);
    shareLife.stopInProgress = (ss == SHARE_STOP_IN_PROGRESS);
    shareLife.stopDoneLate = (ss == SHARE_STOP_DONE_LATE);
    if (shareLife.stopInProgress) {
        say("sharing", "vmnet stop still in progress");
        return false;
    }
    if (hotShareCanCleanupNow(&shareLife)) {
        atomic_store(&shareStopState, SHARE_STOP_IDLE);
        resetShareState();
        return true;
    }
    if (!shareRef) {
        resetShareState();
        return true;
    }
    VmWait *w = vmWaitCreate();
    if (!w) {
        say("sharing", "vmnet stop allocation failed");
        return false;
    }
    const uint64_t stopSeq = shareLife.startSeq;
    atomic_store(&shareStopState, SHARE_STOP_IN_PROGRESS);
    const vmnet_return_t rc = vmnet_stop_interface(shareRef, vmQueue, ^(vmnet_return_t r) {
        atomic_store(&w->status, r);
        atomic_store(&shareStopState, r == VMNET_SUCCESS ? SHARE_STOP_DONE_LATE : SHARE_STOP_IDLE);
        dispatch_semaphore_signal(w->sem);
        dispatch_async(queue, ^{
            const int curSs = atomic_load(&shareStopState);
            if (hotShareOnStopCallback(&shareLife, stopSeq, curSs == SHARE_STOP_IN_PROGRESS, curSs == SHARE_STOP_DONE_LATE)) {
                atomic_store(&shareStopState, SHARE_STOP_IDLE);
                resetShareState();
                turn();
            }
        });
        vmWaitRelease(w);
    });
    if (rc != VMNET_SUCCESS) {
        atomic_store(&shareStopState, SHARE_STOP_IDLE);
        say("sharing", "vmnet did not stop");
        vmWaitRelease(w);   // block will not fire
        vmWaitRelease(w);
        return false;
    }
    if (dispatch_semaphore_wait(w->sem, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t)NSEC_PER_SEC)) != 0) {
        say("sharing", "vmnet stop timed out");
        vmWaitRelease(w);
        return false;
    }
    const vmnet_return_t st = atomic_load(&w->status);
    vmWaitRelease(w);
    if (st != VMNET_SUCCESS) {
        say("sharing", "vmnet stop refused");
        return false;
    }
    atomic_store(&shareStopState, SHARE_STOP_IDLE);
    resetShareState();
    return true;
}

static bool share(void) {
    static HotBridge before[HOT_BRIDGES], after[HOT_BRIDGES];
    HotNet nets[64];
    int numNets = 0;
    const uint32_t prevNet = lastShareNet;
    if (!unshare()) return false;
    if (atomic_load(&leaving)) return false;
    const int nBefore = bridges(before, nets, &numNets, 64);
    const uint32_t net = hotPickNetPrefer(nets, numNets, prevNet);
    if (net == 0u) { say("sharing", "no free network"); return false; }

    vmnet_return_t st = VMNET_FAILURE;
    vmnet_network_configuration_ref cfg = vmnet_network_configuration_create(VMNET_SHARED_MODE, &st);
    if (!cfg || st != VMNET_SUCCESS) {
        if (cfg) CFRelease(cfg);
        say("sharing", "vmnet_network_configuration_create failed");
        return false;
    }

    // macOS 26+ InternetSharing mis_network_validate rejects the .0 network address ("start addr is the network address");
    // pass the gateway/host address (.1) and mask, then normalize both /24 network and gateway via hotNormalizeIpv4Subnet.
    const struct in_addr gwReq = { htonl(net + 1u) }, maskReq = { htonl(0xffffff00u) };
    st = vmnet_network_configuration_set_ipv4_subnet(cfg, &gwReq, &maskReq);
    if (st != VMNET_SUCCESS) {
        CFRelease(cfg);
        say("sharing", "vmnet_network_configuration_set_ipv4_subnet failed");
        return false;
    }

    const char *const reqUplink = conf.tunnel ? "" : conf.uplink;
    if (reqUplink[0]) {
        st = vmnet_network_configuration_set_external_interface(cfg, reqUplink);
        if (st != VMNET_SUCCESS) {
            char msg[64];
            snprintf(msg, sizeof(msg), "external interface %s refused (%u)", reqUplink, (unsigned)st);
            say("sharing", msg);
            CFRelease(cfg);
            return false;
        }
    }

    if (!conf.ipv6) {
        vmnet_network_configuration_disable_nat66(cfg);
        vmnet_network_configuration_disable_router_advertisement(cfg);
    }

    vmnet_network_ref netRef = vmnet_network_create(cfg, &st);
    CFRelease(cfg);
    if (!netRef || st != VMNET_SUCCESS) {
        char msg[64];
        snprintf(msg, sizeof(msg), "vmnet_network_create failed (%u)", (unsigned)st);
        say("sharing", msg);
        if (netRef) CFRelease(netRef);
        return false;
    }

    struct in_addr gotSub = { 0 }, gotMask = { 0 };
    vmnet_network_get_ipv4_subnet(netRef, &gotSub, &gotMask);
    const uint32_t rawAddr = gotSub.s_addr ? ntohl(gotSub.s_addr) : (net + 1u);
    const uint32_t rawMask = gotMask.s_addr ? ntohl(gotMask.s_addr) : 0xffffff00u;
    uint32_t actualNet = 0u, actualGw = 0u;
    if (!hotNormalizeIpv4Subnet(rawAddr, rawMask, &actualNet, &actualGw)) {
        say("sharing", "vmnet returned invalid or non-/24 IPv4 subnet");
        CFRelease(netRef);
        return false;
    }
    char gotPfx6Text[64] = "";
    if (conf.ipv6) {
        struct in6_addr gotPfx6;
        uint8_t gotPfx6Len = 0;
        memset(&gotPfx6, 0, sizeof(gotPfx6));
        vmnet_network_get_ipv6_prefix(netRef, &gotPfx6, &gotPfx6Len);
        (void)hotIpv6PrefixFormat(gotPfx6.s6_addr, gotPfx6Len, gotPfx6Text);
    }

    if (atomic_load(&leaving)) { CFRelease(netRef); return false; }
    xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
    VmWait *w = vmWaitCreate();
    if (!w) { xpc_release(desc); CFRelease(netRef); return false; }
    const uint64_t mySeq = hotShareNextSeq(&shareLife);
    // Retain netRef across the async start completion callback and keep shareNetRef until
    // resetShareState() so the network reservation stays alive through start and stop teardown.
    CFRetain(netRef);
    shareRef = vmnet_interface_start_with_network(netRef, desc, vmQueue, ^(vmnet_return_t r, xpc_object_t params) {
        (void)params;
        atomic_store(&w->status, r);
        CFRelease(netRef);
        dispatch_semaphore_signal(w->sem);
        if (r != VMNET_SUCCESS) {
            dispatch_async(queue, ^{
                const int curSs = atomic_load(&shareStopState);
                shareLife.stopInProgress = (curSs == SHARE_STOP_IN_PROGRESS);
                shareLife.stopDoneLate = (curSs == SHARE_STOP_DONE_LATE);
                if (hotShareOnLateStartFail(&shareLife, mySeq)) {
                    atomic_store(&shareStopState, SHARE_STOP_IDLE);
                    resetShareState();
                    say("sharing", "late vmnet start failure cleared stale handle");
                    turn();
                }
            });
        }
        vmWaitRelease(w);
    });
    xpc_release(desc);

    if (!shareRef) {
        CFRelease(netRef);  // block will not fire
        CFRelease(netRef);  // caller ref
        vmWaitRelease(w);   // block will not fire
        vmWaitRelease(w);
        say("sharing", "vmnet_interface_start_with_network returned NULL");
        return false;
    }
    shareLife.handleAlive = true;
    shareNetRef = netRef;

    const bool answered = dispatch_semaphore_wait(w->sem, dispatch_time(DISPATCH_TIME_NOW, 15 * (int64_t)NSEC_PER_SEC)) == 0;
    const vmnet_return_t status = atomic_load(&w->status);
    vmWaitRelease(w);

    if (answered && status != VMNET_SUCCESS) {
        char text[64];
        snprintf(text, sizeof(text), "vmnet refused (%u)", (unsigned)status);
        say("sharing", text);
        resetShareState();
        return false;
    }
    if (!answered) { say("sharing", "vmnet did not answer"); (void)unshare(); return false; }

    char first[16], text[128];
    hotFormatIpv4(first, actualGw);
    for (int i = 0; i < 50; ++i) {      // the bridge has its address a moment later
        const int n = bridges(after, NULL, NULL, 0), mine = hotPickBridge(before, nBefore, after, n, actualGw);
        if (mine >= 0) {
            strlcpy(shareBridge, after[mine].name, sizeof(shareBridge));
            shareSubnet = actualNet;
            shareGateway = actualGw;
            strlcpy(shareIpv6Prefix, gotPfx6Text, sizeof(shareIpv6Prefix));
            strlcpy(shareAppliedUplink, reqUplink, sizeof(shareAppliedUplink));
            shareAppliedIpv6 = conf.ipv6;
            if (++shareGen == 0u) shareGen = 1u;
            pfChecked = false;
            if (prevNet != 0u && prevNet != actualNet && run.asked) run.renew = true;   // clients must re-DHCP
            lastShareNet = actualNet;
            snprintf(text, sizeof(text), "%s, %s%s%s", shareBridge, first,
                     shareIpv6Prefix[0] ? ", " : "", shareIpv6Prefix);
            say("sharing", text);
            return true;
        }
        usleep(100000);
    }
    say("sharing", "vmnet's bridge did not appear");
    (void)unshare();
    return false;
}

// ---- Independent PF Anchor Manager (com.apple/org.unixnu.opd-hotspot) ----

static int runPfctl(const char *const argv[], const char *stdinData, char *stdoutBuf, size_t stdoutCap) {
    if (stdoutBuf && stdoutCap > 0) stdoutBuf[0] = 0;
    int inPipe[2] = { -1, -1 }, outPipe[2] = { -1, -1 };
    if (stdinData && pipe(inPipe) != 0) return -1;
    if (stdoutBuf && pipe(outPipe) != 0) {
        if (inPipe[0] >= 0) { close(inPipe[0]); close(inPipe[1]); }
        return -1;
    }

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        if (inPipe[0] >= 0) { close(inPipe[0]); close(inPipe[1]); }
        if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
        return -1;
    }
    int faErr = 0;
    if (stdinData) {
        faErr |= posix_spawn_file_actions_adddup2(&fa, inPipe[0], STDIN_FILENO);
        faErr |= posix_spawn_file_actions_addclose(&fa, inPipe[0]);
        faErr |= posix_spawn_file_actions_addclose(&fa, inPipe[1]);
    } else {
        faErr |= posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    }
    if (stdoutBuf) {
        faErr |= posix_spawn_file_actions_adddup2(&fa, outPipe[1], STDOUT_FILENO);
        faErr |= posix_spawn_file_actions_adddup2(&fa, outPipe[1], STDERR_FILENO);
        faErr |= posix_spawn_file_actions_addclose(&fa, outPipe[0]);
        faErr |= posix_spawn_file_actions_addclose(&fa, outPipe[1]);
    } else {
        faErr |= posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        faErr |= posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (faErr != 0) {
        posix_spawn_file_actions_destroy(&fa);
        if (inPipe[0] >= 0) { close(inPipe[0]); close(inPipe[1]); }
        if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
        return -1;
    }

    char *args[16];
    size_t argc = 0;
    while (argv[argc] && argc < 15) {
        args[argc] = (char *)(uintptr_t)argv[argc];
        ++argc;
    }
    args[argc] = NULL;

    pid_t pid = -1;
    const int sp = posix_spawn(&pid, PFCTL_PATH, &fa, NULL, args, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (inPipe[0] >= 0) close(inPipe[0]);
    if (outPipe[1] >= 0) close(outPipe[1]);
    if (sp != 0) {
        if (inPipe[1] >= 0) close(inPipe[1]);
        if (outPipe[0] >= 0) close(outPipe[0]);
        return -1;
    }

    int inFd = inPipe[1], outFd = outPipe[0];
    size_t inOff = 0, inLen = stdinData ? strlen(stdinData) : 0;
    size_t outOff = 0;
    bool ioErr = false;
    if (inFd >= 0) {
        if (inLen == 0) { close(inFd); inFd = -1; }
        else if (fcntl(inFd, F_SETFL, O_NONBLOCK) != 0) { ioErr = true; close(inFd); inFd = -1; }
    }
    if (outFd >= 0 && fcntl(outFd, F_SETFL, O_NONBLOCK) != 0) { ioErr = true; close(outFd); outFd = -1; }

    const double deadline = now() + (double)PFCTL_TIMEOUT_MS / 1000.0;
    bool timedOut = false;
    while (!ioErr && (inFd >= 0 || outFd >= 0)) {
        const double rem = deadline - now();
        if (rem <= 0) { timedOut = true; break; }
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int inIdx = -1, outIdx = -1;
        if (inFd >= 0) { inIdx = (int)nfds; pfds[nfds++] = (struct pollfd){ inFd, POLLOUT, 0 }; }
        if (outFd >= 0) { outIdx = (int)nfds; pfds[nfds++] = (struct pollfd){ outFd, POLLIN, 0 }; }
        const int pr = poll(pfds, nfds, (int)(rem * 1000.0) + 1);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) { timedOut = true; break; }
        if (inIdx >= 0 && (pfds[inIdx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            const ssize_t w = write(inFd, stdinData + inOff, inLen - inOff);
            if (w > 0) {
                inOff += (size_t)w;
                if (inOff >= inLen) { close(inFd); inFd = -1; }
            } else if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
                // retry
            } else {
                ioErr = true;
                close(inFd); inFd = -1;
            }
        }
        if (outIdx >= 0 && (pfds[outIdx].revents & (POLLIN | POLLERR | POLLHUP))) {
            char chunk[512];
            const ssize_t r = read(outFd, chunk, sizeof(chunk));
            if (r > 0) {
                if (stdoutBuf && outOff + 1 < stdoutCap) {
                    const size_t avail = stdoutCap - 1 - outOff;
                    const size_t take = (size_t)r < avail ? (size_t)r : avail;
                    memcpy(stdoutBuf + outOff, chunk, take);
                    outOff += take;
                    stdoutBuf[outOff] = 0;
                }
            } else if (r == 0) {
                close(outFd); outFd = -1;
            } else if (errno == EAGAIN || errno == EINTR) {
                // retry
            } else {
                ioErr = true;
                close(outFd); outFd = -1;
            }
        }
    }
    if (inFd >= 0) close(inFd);
    if (outFd >= 0) close(outFd);
    if (stdinData && inOff < inLen) ioErr = true;

    int status = 0;
    if (timedOut || ioErr) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (now() >= deadline) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        usleep(10000);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void checkPfAnchors(bool *hasNatAndFilter, bool *hasScrub) {
    char bufNat[4096] = "", bufRules[4096] = "";
    const char *const argvNat[] = { PFCTL_PATH, "-sn", NULL };
    const char *const argvRules[] = { PFCTL_PATH, "-sr", NULL };
    const bool okNat = runPfctl(argvNat, NULL, bufNat, sizeof(bufNat)) == 0;
    const bool okRules = runPfctl(argvRules, NULL, bufRules, sizeof(bufRules)) == 0;
    const bool hasNat = okNat && hotPfRootHasAnchor(bufNat, "nat-anchor", "com.apple/*");
    const bool hasFilter = okRules && hotPfRootHasAnchor(bufRules, "anchor", "com.apple/*");
    *hasNatAndFilter = hasNat && hasFilter;
    *hasScrub = okRules && hotPfRootHasAnchor(bufRules, "scrub-anchor", "com.apple/*");
}

static bool refreshBootId(void) {
    if (bootId[0]) return true;
    size_t len = sizeof(bootId);
    if (sysctlbyname("kern.bootsessionuuid", bootId, &len, NULL, 0) != 0 || len <= 1) {
        bootId[0] = 0;
        return false;
    }
    bootId[sizeof(bootId) - 1] = 0;
    return bootId[0] != 0;
}

static bool tombstonePfTokenFile(void) {
    const size_t baseLen = strlen(HOT_PF_TOKEN_TOMBSTONE);
    // Prefer atomic temp-file rename so PF_TOKEN_FILE is never truncated or partially written on error.
    (void)unlink(PF_TOKEN_FILE ".new");
    int fd = open(PF_TOKEN_FILE ".new", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        const bool ok = write(fd, HOT_PF_TOKEN_TOMBSTONE, baseLen) == (ssize_t)baseLen && fsync(fd) == 0;
        close(fd);
        if (ok && rename(PF_TOKEN_FILE ".new", PF_TOKEN_FILE) == 0) return true;
        (void)unlink(PF_TOKEN_FILE ".new");
    }
    // Fallback if directory prevents creating/renaming: overwrite exact file size in-place (zero ftruncate needed!).
    fd = open(PF_TOKEN_FILE, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    char padded[80];
    bool ok = false;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 38 && st.st_size <= 70) {
        const size_t n = hotPfTokenFormatTombstone(padded, sizeof(padded), (size_t)st.st_size);
        ok = (n == (size_t)st.st_size && write(fd, padded, n) == (ssize_t)n && fsync(fd) == 0);
    }
    close(fd);
    return ok;
}

// Returns: 1 = current-boot token loaded/active, 0 = absent or strictly valid prior-boot token deleted,
//         -1 = token file exists but boot UUID or file is unreadable/malformed or stale released file cannot be unlinked.
static int loadPfToken(void) {
    if (pfBook.tokenActive && pfToken[0]) return 1;
    const int fd = open(PF_TOKEN_FILE, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            hotPfBookOnTokenFileCleaned(&pfBook);
            pfReleasedToken[0] = 0;
            return 0;
        }
        return -1;
    }
    struct stat st;
    char text[80] = "";
    size_t readLen = 0;
    bool readOk = false;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 &&
        (st.st_mode & 07077) == 0 && (st.st_mode & 0400) != 0 &&
        st.st_size >= 38 && st.st_size <= 70) {
        const ssize_t n = read(fd, text, sizeof(text) - 1);
        if (n == (ssize_t)st.st_size) { text[n] = 0; readLen = (size_t)n; readOk = true; }
    }
    close(fd);
    if (!readOk || !refreshBootId()) return -1;
    char tok[32] = "";
    const int pr = hotPfTokenParseLen(text, readLen, bootId, tok, sizeof(tok));
    if (pr == 1) {
        // Never reuse a token we already released in kernel when a previous unlink(PF_TOKEN_FILE) failed.
        if (pfReleasedToken[0] && strcmp(tok, pfReleasedToken) == 0) {
            if (unlink(PF_TOKEN_FILE) == 0 || errno == ENOENT) {
                hotPfBookOnTokenFileCleaned(&pfBook);
                pfReleasedToken[0] = 0;
                return 0;
            }
            if (!tombstonePfTokenFile()) say("tunnel pf", "could not tombstone stale PF token file");
            hotPfBookOnTokenUnlinkFailed(&pfBook);
            return -1;
        }
        strlcpy(pfToken, tok, sizeof(pfToken));
        hotPfBookOnTokenAcquired(&pfBook);
        hotPfBookOnTokenPersisted(&pfBook);
        return 1;
    }
    if (pr == 0) {
        if (unlink(PF_TOKEN_FILE) == 0 || errno == ENOENT) {
            hotPfBookOnTokenFileCleaned(&pfBook);
            pfReleasedToken[0] = 0;
            return 0;
        }
        hotPfBookOnTokenUnlinkFailed(&pfBook);
        return -1;
    }
    return -1;
}

static bool savePfToken(const char *tok) {
    char text[128];
    const int len = snprintf(text, sizeof(text), "%s %s\n", bootId, tok);
    if (len <= 0 || (size_t)len >= sizeof(text)) return false;
    (void)mkdir(SETTINGS_DIR, 0700);
    (void)unlink(PF_TOKEN_FILE ".new");
    const int fd = open(PF_TOKEN_FILE ".new", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && write(fd, text, (size_t)len) == (ssize_t)len && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    if (!ok) { (void)unlink(PF_TOKEN_FILE ".new"); return false; }
    if (rename(PF_TOKEN_FILE ".new", PF_TOKEN_FILE) != 0) { (void)unlink(PF_TOKEN_FILE ".new"); return false; }
    return true;
}

static bool pfReleaseToken(void) {
    if (!pfBook.tokenActive) {
        if (!pfBook.tokenFileDirty) return true;
        if (unlink(PF_TOKEN_FILE) == 0 || errno == ENOENT) {
            hotPfBookOnTokenFileCleaned(&pfBook);
            pfReleasedToken[0] = 0;
            return true;
        }
        if (!tombstonePfTokenFile()) say("tunnel pf", "could not tombstone stale PF token file");
        say("tunnel pf", "could not remove stale PF token file");
        return false;
    }
    if (!pfToken[0]) {
        hotPfBookOnTokenReleased(&pfBook, true);
        return !pfBook.tokenFileDirty;
    }
    const char *const argvRel[] = { PFCTL_PATH, "-X", pfToken, NULL };
    const bool relOk = runPfctl(argvRel, NULL, NULL, 0) == 0;
    hotPfBookOnTokenReleased(&pfBook, relOk);
    if (relOk) {
        strlcpy(pfReleasedToken, pfToken, sizeof(pfReleasedToken));
        pfToken[0] = 0;
        if (unlink(PF_TOKEN_FILE) == 0 || errno == ENOENT) {
            hotPfBookOnTokenFileCleaned(&pfBook);
            pfReleasedToken[0] = 0;
            return true;
        }
        // Erase the released token on disk atomically so a restarted daemon or cleanup-pf never reuses it.
        if (!tombstonePfTokenFile()) say("tunnel pf", "could not tombstone PF token file after release");
        hotPfBookOnTokenUnlinkFailed(&pfBook);
        say("tunnel pf", "could not remove PF token file after release");
        return false;
    }
    say("tunnel pf", "pfctl -X token release failed");
    return false;
}

static bool acquirePfToken(void) {
    if (!refreshBootId()) {
        say("tunnel pf", "kern.bootsessionuuid unavailable; refusing PF token");
        return false;
    }
    const int tokState = loadPfToken();
    if (tokState < 0) {
        say("tunnel pf", "cannot verify PF token file or boot UUID");
        return false;
    }
    if (pfBook.tokenActive && pfToken[0]) {
        if (!pfBook.tokenPersisted) {
            if (!savePfToken(pfToken)) {
                say("tunnel pf", "could not persist existing in-memory PF token");
                return false;
            }
            hotPfBookOnTokenPersisted(&pfBook);
        }
        return true;
    }

    char buf[2048] = "";
    const char *const argvEn[] = { PFCTL_PATH, "-E", NULL };
    if (runPfctl(argvEn, NULL, buf, sizeof(buf)) != 0) {
        say("tunnel pf", "pfctl -E failed");
        return false;
    }
    const char *p = strstr(buf, "Token : ");
    if (!p) {
        say("tunnel pf", "pfctl -E returned no token");
        return false;
    }
    p += 8;
    size_t n = 0;
    char tok[32];
    while (p[n] >= '0' && p[n] <= '9' && n + 1 < sizeof(tok)) { tok[n] = p[n]; ++n; }
    tok[n] = 0;
    if (n == 0) { say("tunnel pf", "pfctl -E token empty"); return false; }
    strlcpy(pfToken, tok, sizeof(pfToken));
    hotPfBookOnTokenAcquired(&pfBook);
    if (!savePfToken(tok)) {
        say("tunnel pf", "could not persist PF token; releasing");
        (void)pfReleaseToken();
        return false;
    }
    hotPfBookOnTokenPersisted(&pfBook);
    say("tunnel pf", "pf enabled with token");
    return true;
}

static bool pfKillCidr(const char *cidr) {
    if (!cidr || !cidr[0]) return true;
    const char *const argv[] = { PFCTL_PATH, "-k", cidr, NULL };
    const int rc = runPfctl(argv, NULL, NULL, 0);
    if (rc != 0) say("tunnel pf", "pfctl -k state kill failed");
    return rc == 0;
}

static bool pfKillScope(uint32_t subnet4, const char *pfx6) {
    bool ok = true;
    if (subnet4 != 0u) {
        char sub4[16], cidr4[24];
        hotFormatIpv4(sub4, subnet4);
        snprintf(cidr4, sizeof(cidr4), "%s/24", sub4);
        if (!pfKillCidr(cidr4)) ok = false;
    }
    if (pfx6 && pfx6[0] && !pfKillCidr(pfx6)) ok = false;
    return ok;
}

static bool cidrOwnedByOtherIface(struct ifaddrs *all, uint32_t subnet4, const char *pfx6) {
    if (!all) return false;
    struct in6_addr pfx6Addr;
    bool havePfx6 = false;
    if (pfx6 && pfx6[0]) {
        char base[64];
        strlcpy(base, pfx6, sizeof(base));
        char *slash = strchr(base, '/');
        if (slash) *slash = 0;
        havePfx6 = (inet_pton(AF_INET6, base, &pfx6Addr) == 1);
    }
    for (struct ifaddrs *p = all; p; p = p->ifa_next) {
        if (!p->ifa_addr || !p->ifa_name) continue;
        if (shareBridge[0] && strcmp(p->ifa_name, shareBridge) == 0) continue;
        if (!(p->ifa_flags & IFF_UP)) continue;
        if (subnet4 != 0u && p->ifa_addr->sa_family == AF_INET) {
            const uint32_t a = ntohl(((const struct sockaddr_in *)(const void *)p->ifa_addr)->sin_addr.s_addr);
            uint32_t m = 0xFFFFFFFFu;
            if (p->ifa_netmask && p->ifa_netmask->sa_family == AF_INET) {
                m = ntohl(((const struct sockaddr_in *)(const void *)p->ifa_netmask)->sin_addr.s_addr);
            }
            if (hotIpv4CidrsOverlap(subnet4, a, m)) return true;
        }
        if (havePfx6 && p->ifa_addr->sa_family == AF_INET6) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)(const void *)p->ifa_addr;
            const uint8_t *m6 = (p->ifa_netmask && p->ifa_netmask->sa_family == AF_INET6)
                ? ((const struct sockaddr_in6 *)(const void *)p->ifa_netmask)->sin6_addr.s6_addr
                : NULL;
            if (hotIpv6CidrsOverlap(pfx6Addr.s6_addr, sin6->sin6_addr.s6_addr, m6)) return true;
        }
    }
    return false;
}

static bool pfKillSubnetIfSafe(struct ifaddrs *all, bool haveAddrs, uint32_t subnet4) {
    if (subnet4 == 0u) return true;
    if (!haveAddrs) return false;
    if (cidrOwnedByOtherIface(all, subnet4, NULL)) {
        // Retire a stale prior subnet safely if another interface now owns it; fail-closed if current share collides.
        return subnet4 != shareSubnet;
    }
    return pfKillScope(subnet4, NULL);
}

static bool pfKillIpv6IfSafe(struct ifaddrs *all, bool haveAddrs, const char *pfx6) {
    if (!pfx6 || !pfx6[0]) return true;
    if (!haveAddrs) return false;
    if (cidrOwnedByOtherIface(all, 0u, pfx6)) {
        return !shareIpv6Prefix[0] || strcmp(pfx6, shareIpv6Prefix) != 0;
    }
    return pfKillScope(0u, pfx6);
}

static bool pfDrainKills(bool allowRemove) {
    if (!hotPfBookNeedsKill(&pfBook)) return true;
    struct ifaddrs *all = NULL;
    const bool haveAddrs = (getifaddrs(&all) == 0);
    bool allOk = true;
    for (uint8_t i = 0; i < pfBook.killCount4;) {
        if (pfKillSubnetIfSafe(all, haveAddrs, pfBook.kill4[i])) {
            if (allowRemove) hotPfBookRemove4(&pfBook, i);
            else ++i;
        } else {
            allOk = false;
            ++i;
        }
    }
    for (uint8_t i = 0; i < pfBook.killCount6;) {
        if (pfKillIpv6IfSafe(all, haveAddrs, pfBook.kill6[i])) {
            if (allowRemove) hotPfBookRemove6(&pfBook, i);
            else ++i;
        } else {
            allOk = false;
            ++i;
        }
    }
    if (haveAddrs) freeifaddrs(all);
    return allOk;
}

static bool pfClear(void) {
    const int tokState = loadPfToken();
    const bool wasLoaded = pfBook.loaded;
    hotPfBookBeginClear(&pfBook, shareSubnet, shareIpv6Prefix);

    bool flushOk = true;
    if (hotPfBookNeedsFlush(&pfBook)) {
        const char *const argvClear[] = { PFCTL_PATH, "-a", HOT_PF_ANCHOR, "-f", "-", NULL };
        flushOk = runPfctl(argvClear, "", NULL, 0) == 0;
        if (flushOk) {
            hotPfBookOnFlushed(&pfBook);
            if (wasLoaded) say("tunnel", "anchor cleared");
        } else {
            say("tunnel", "pfctl anchor flush failed");
        }
    }

    const bool killOk = pfDrainKills(flushOk);

    bool relOk = false;
    if (tokState < 0) {
        say("tunnel pf", "cannot verify PF token file or boot UUID; preserving token file");
        hotPfBookOnTokenCheckFailed(&pfBook);
        relOk = false;
    } else {
        hotPfBookOnTokenChecked(&pfBook);
        relOk = pfReleaseToken();
    }
    return flushOk && killOk && relOk;
}

static bool pfSync(const HotSeen *s) {
    HotPfSpec spec;
    memset(&spec, 0, sizeof(spec));
    strlcpy(spec.bridge, shareBridge, sizeof(spec.bridge));
    spec.subnet4 = shareSubnet;
    spec.gateway4 = shareGateway;
    spec.ipv6Enabled = conf.ipv6;
    if (conf.ipv6 && shareIpv6Prefix[0]) strlcpy(spec.ipv6Prefix, shareIpv6Prefix, sizeof(spec.ipv6Prefix));
    spec.allowScrub = s->allowScrub;
    spec.tunnel = s->tunnel;

    char rules[4096];
    if (hotPfRender(rules, sizeof(rules), &spec) == 0) {
        say("tunnel", "failed to render PF rules");
        return false;
    }
    if (!hotPfBookCanEnqueue(&pfBook, spec.subnet4, spec.ipv6Prefix)) {
        if (!pfDrainKills(true) || !hotPfBookCanEnqueue(&pfBook, spec.subnet4, spec.ipv6Prefix)) {
            say("tunnel pf", "pending state-kill queue full; deferring anchor reload");
            return false;
        }
    }
    const bool acquiredNow = !pfBook.tokenActive;
    if (!acquirePfToken()) return false;
    if (atomic_load(&leaving)) {
        if (acquiredNow) (void)pfReleaseToken();
        return false;
    }

    // Mark anchor dirty & record kill scopes BEFORE invoking pfctl -f so a timed-out/uncertain load + failed
    // rollback flush never forgets either the anchor or the IPv4/IPv6 state-kill scopes.
    hotPfBookOnLoadAttempt(&pfBook, spec.subnet4, spec.ipv6Prefix);
    const char *const argvLoad[] = { PFCTL_PATH, "-a", HOT_PF_ANCHOR, "-f", "-", NULL };
    if (runPfctl(argvLoad, rules, NULL, 0) != 0) {
        say("tunnel", "pfctl anchor load failed");
        pfChecked = false;
        if (acquiredNow) {
            const char *const argvFlush[] = { PFCTL_PATH, "-a", HOT_PF_ANCHOR, "-f", "-", NULL };
            if (runPfctl(argvFlush, "", NULL, 0) == 0) {
                hotPfBookOnFlushed(&pfBook);
                (void)pfDrainKills(true);
            }
            (void)pfReleaseToken();
        }
        return false;
    }

    (void)pfDrainKills(true);
    if (!hotPfBookOnSyncDone(&pfBook)) return false;
    say("tunnel", s->tunnel.active ? s->tunnel.ifname : "waiting (fail-closed)");
    return true;
}

// ---- The access point ----

static int accessPoint(bool on, uint32_t mhz) {
    OpdHotspotSet s;
    memset(&s, 0, sizeof(s));
    s.version = OPD_HOTSPOT_VERSION;
    if (on) {
        s.on = 1;
        s.nameLen = conf.nameLen;
        s.passLen = conf.passLen;
        s.mhz = mhz;
        memcpy(s.name, conf.name, sizeof(s.name));
        memcpy(s.pass, conf.pass, sizeof(s.pass));
    }
    const int rc = sysctlbyname("kern.opd2515.hotspot", NULL, NULL, &s, sizeof(s)), why = errno;
    memset_s(&s, sizeof(s), 0, sizeof(s));
    return rc == 0 ? 0 : why;
}

static bool join(const char *member) {
    struct ifreq r;
    memset(&r, 0, sizeof(r));
    strlcpy(r.ifr_name, member, sizeof(r.ifr_name));
    if (control(SIOCGIFFLAGS, &r) == 0 && !(r.ifr_flags & IFF_UP)) {
        r.ifr_flags |= IFF_UP;
        (void)control(SIOCSIFFLAGS, &r);
    }
    if (bridgeMember(shareBridge, member, BRIDGE_ADD) == 0 || errno == EEXIST) return true;
    say("the access point's interface did not get into the bridge", strerror(errno));
    return false;
}

static HotSeen look(void) {
    static HotBridge list[HOT_BRIDGES];
    HotSeen s;
    memset(&s, 0, sizeof(s));
    s.now = now();
    size_t len = sizeof(s.ap);
    s.kernel = sysctlbyname("kern.opd2515.hotspot", &s.ap, &len, NULL, 0) == 0 && len == sizeof(s.ap) && s.ap.version == OPD_HOTSPOT_VERSION;
    if (!s.kernel) memset(&s.ap, 0, sizeof(s.ap));
    s.ap.ifname[sizeof(s.ap.ifname) - 1] = 0;

    struct ifaddrs *all = NULL;
    int nBridges = 0;
    if (getifaddrs(&all) == 0) {
        nBridges = bridgesFromAddrs(all, list, NULL, NULL, 0);
        scanUplinks(all, list, nBridges, s.ap.ifname, &s);
        if (conf.tunnel) s.tunnel = detectTunnel(all);
        freeifaddrs(all);
    }

    const bool stopBusy = atomic_load(&shareStopState) != SHARE_STOP_IDLE;
    if (shareRef) {
        for (int i = 0; i < nBridges; ++i) {
            if (strcmp(list[i].name, shareBridge) != 0 || list[i].addr != shareGateway) continue;
            if (!stopBusy) s.shared = true;
            if (list[i].membersUnknown) {
                s.membersUnknown = true;
            } else {
                s.joined = s.ap.ifname[0] && hotHas(&list[i], s.ap.ifname);
            }
        }
        if (s.shared) {
            s.shareGen = shareGen;
            strlcpy(s.shareUplink, shareAppliedUplink, sizeof(s.shareUplink));
            s.shareIpv6 = shareAppliedIpv6;
            if (shareIpv6Prefix[0]) strlcpy(s.ipv6Prefix, shareIpv6Prefix, sizeof(s.ipv6Prefix));
        }
    }
    s.shareStopping = stopBusy || (!s.shared && shareRef != NULL);

    if (conf.tunnel && (!pfChecked || (s.now - pfCheckedAt >= (pfReadyCache ? 60.0 : 15.0)))) {
        checkPfAnchors(&pfReadyCache, &pfAllowScrubCache);
        if (pfBook.loaded) {
            char bufAnchor[4096] = "", bufNat[4096] = "";
            const char *const argvAnchor[] = { PFCTL_PATH, "-a", HOT_PF_ANCHOR, "-sr", NULL };
            const bool rulesOk = runPfctl(argvAnchor, NULL, bufAnchor, sizeof(bufAnchor)) == 0 && hotPfAnchorHasRules(bufAnchor);
            bool natOk = true;
            if (rulesOk && run.pfApplied && !run.pfAppliedWaiting) {
                const char *const argvNat[] = { PFCTL_PATH, "-a", HOT_PF_ANCHOR, "-sn", NULL };
                natOk = runPfctl(argvNat, NULL, bufNat, sizeof(bufNat)) == 0 && hotPfAnchorHasNat(bufNat);
            }
            if (!rulesOk || !natOk) {
                say("tunnel pf", "anchor filter/NAT rules missing or unreadable; marking for resync");
                pfBook.loaded = false;
            }
        }
        pfChecked = true;
        pfCheckedAt = s.now;
    }
    s.pfReady = pfReadyCache;
    s.allowScrub = pfAllowScrubCache;
    s.pfLoaded = pfBook.loaded;
    s.pfDirty = hotPfBookDirty(&pfBook);
    return s;
}

static bool perform(HotDo what, const HotSeen *s, bool *again, bool *chanInvalid) {
    if (atomic_load(&leaving) && (what == DO_SHARE || what == DO_AP_ON || what == DO_JOIN || what == DO_TUNNEL_SYNC)) {
        return false;
    }
    int rc = 0;
    switch (what) {
    case DO_SHARE:     return share();
    case DO_UNSHARE:   return unshare();
    case DO_AP_ON:
    case DO_AP_OFF: {
        const uint32_t mhz = what == DO_AP_ON ? hotEffectiveChan(&run, &conf) : 0u;
        rc = accessPoint(what == DO_AP_ON, mhz);
        *again = rc == ENXIO;          // the driver does not know its own address yet
        *chanInvalid = (what == DO_AP_ON && rc == EINVAL && mhz != 0u);
        if (rc != 0 && !*again && !*chanInvalid) say(what == DO_AP_ON ? "access point on" : "access point off", strerror(rc));
        else if (*chanInvalid) say("access point channel refused", "EINVAL; waiting or falling back to auto");
        return rc == 0;
    }
    case DO_JOIN:      return join(s->ap.ifname);
    case DO_LEAVE:
        if (bridgeMember(shareBridge, s->ap.ifname, BRIDGE_REMOVE) != 0) return unshare();   // the bridge goes and lets go of everything
        return true;
    case DO_TUNNEL_SYNC:  return pfSync(s);
    case DO_TUNNEL_CLEAR: return pfClear();
    default:           return true;
    }
}

static void stayAwake(bool on) {
    static IOPMAssertionID id = kIOPMNullAssertionID;
    if (on == (id != kIOPMNullAssertionID)) return;
    if (!on) { IOPMAssertionRelease(id); id = kIOPMNullAssertionID; return; }
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn, CFSTR("Hotspot is on"), &id) != kIOReturnSuccess) {
        id = kIOPMNullAssertionID;
    }
}

// ---- The turn ----

static dispatch_source_t timer;

static void maybeNotify(const HotSeen *s) {
    static HotState toldState = HOT_OFF;
    static HotEnd toldEnd = END_NONE;
    static char toldUplinks[128] = "";
    static char toldIpv6Prefix[64] = "";
    static char toldConfUplink[16] = "";
    static uint8_t toldConfName[OPD_HOTSPOT_NAME_MAX] = { 0 };
    static uint8_t toldConfNameLen = 0u;
    static uint32_t toldMhz = 0u, toldConfChan = 0u, toldStarts = 0u, toldCredGen = 0u;
    static bool toldChanFallback = false, toldJoined = false, toldConfIpv6 = true, toldConfTunnel = false, toldConfKeep = false;
    static int toldClients = 0, toldConfIdle = HOT_IDLE_STOCK;

    const int clients = run.state == HOT_UP ? s->ap.clients : 0;
    const uint32_t mhz = run.state == HOT_UP ? s->ap.mhz : 0u;
    const bool joined = s->ap.joined != 0;
    const HotTunnelState effTunnelState = hotEffectiveTunnelState(conf.tunnel, &run, s);
    const char *const tunnelIf = (effTunnelState == TUN_ACTIVE && run.pfApplied && !run.pfAppliedWaiting) ? run.pfAppliedTarget.ifname : "";
    const bool nameChanged = conf.nameLen != toldConfNameLen || memcmp(conf.name, toldConfName, conf.nameLen) != 0;
    if (run.state != toldState || run.ended != toldEnd || clients != toldClients ||
        mhz != toldMhz || run.chanFallback != toldChanFallback || joined != toldJoined ||
        strcmp(s->ipv6Prefix, toldIpv6Prefix) != 0 ||
        conf.chan != toldConfChan || strcmp(conf.uplink, toldConfUplink) != 0 ||
        conf.ipv6 != toldConfIpv6 || conf.tunnel != toldConfTunnel ||
        conf.keep != toldConfKeep || conf.idleMin != toldConfIdle ||
        conf.credGen != toldCredGen || nameChanged ||
        hotNotifyTunnelChanged(&notifyTunnel, effTunnelState, tunnelIf) ||
        strcmp(s->uplinks, toldUplinks) != 0 || s->ap.starts != toldStarts) {
        char text[128];
        snprintf(text, sizeof(text), "%s%s%s, %d connected, %u MHz, tunnel=%s%s%s",
                 hotStateWord(run.state), run.ended ? " because: " : "", run.ended ? hotEndWord(run.ended) : "",
                 clients, mhz, hotTunnelStateWord(effTunnelState), tunnelIf[0] ? ":" : "", tunnelIf);
        if (notify_post(NOTE) != NOTIFY_STATUS_OK) {
            (void)hotNotifyTunnelCommit(&notifyTunnel, effTunnelState, tunnelIf, false);
            say("hotspot", "notify_post failed; will retry on next turn");
            return;
        }
        say("hotspot", text);
        toldState = run.state;
        toldEnd = run.ended;
        toldClients = clients;
        toldMhz = mhz;
        toldChanFallback = run.chanFallback;
        toldJoined = joined;
        strlcpy(toldIpv6Prefix, s->ipv6Prefix, sizeof(toldIpv6Prefix));
        toldConfChan = conf.chan;
        strlcpy(toldConfUplink, conf.uplink, sizeof(toldConfUplink));
        toldConfIpv6 = conf.ipv6;
        toldConfTunnel = conf.tunnel;
        toldConfKeep = conf.keep;
        toldConfIdle = conf.idleMin;
        toldCredGen = conf.credGen;
        memset(toldConfName, 0, sizeof(toldConfName));
        memcpy(toldConfName, conf.name, conf.nameLen);
        toldConfNameLen = conf.nameLen;
        (void)hotNotifyTunnelCommit(&notifyTunnel, effTunnelState, tunnelIf, true);
        strlcpy(toldUplinks, s->uplinks, sizeof(toldUplinks));
        toldStarts = s->ap.starts;
    }
}

static void turn(void) {
    HotSeen s = look();
    bool joinedUnknown = false;
    for (int i = 0; i < 10; ++i) {
        if (atomic_load(&leaving)) run.want = false;
        const HotDo what = hotStep(&run, &s, &conf);
        if (what == DO_NOTHING) break;
        if (what == DO_JOIN && !hotTurnAllowJoin(&joinedUnknown, s.membersUnknown)) break;
        bool again = false, chanInvalid = false;
        const bool ok = perform(what, &s, &again, &chanInvalid);
        hotDone(&run, &conf, what, ok, again, chanInvalid, now());
        s = look();
    }
    const bool isLeaving = atomic_load(&leaving);
    stayAwake(!isLeaving && hotAwake(&run, &s, conf.idleMin));
    if (!isLeaving && conf.on != run.want) { conf.on = run.want; save(); }   // it has ended by itself
    maybeNotify(&s);
    double next = run.state == HOT_STOPPING ? 0.2 : run.state == HOT_STARTING ? 0.5 : 2;
    if (run.state == HOT_OFF && !run.want) {
        next = lastAsked + LINGER - s.now;
        if (isLeaving || next <= 0) exit(0);   // launchd keeps the socket
    }
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(next * NSEC_PER_SEC)), DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);
}

// ---- Requests ----

typedef struct { uint32_t uid; bool may, maySee; } Peer;

static Peer peerOf(int fd) {
    Peer p = { UINT32_MAX, false, false };
    struct xucred who;
    socklen_t len = sizeof(who);
    memset(&who, 0, sizeof(who));
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &who, &len) != 0 || who.cr_version != XUCRED_VERSION) return p;
    uint32_t groups[NGROUPS];
    int n = 0;
    for (; n < who.cr_ngroups && n < NGROUPS; ++n) groups[n] = who.cr_groups[n];
    p.uid = who.cr_uid;
    p.may = hotMayAsk(p.uid, groups, n);
    audit_token_t token;
    char program[PROC_PIDPATHINFO_MAXSIZE] = "";
    len = sizeof(token);
    // The token names the program for sure; a process number may belong to another one by now.
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &len) != 0 || len != sizeof(token) || proc_pidpath_audittoken(&token, program, sizeof(program)) <= 0) program[0] = 0;
    p.maySee = p.may && hotMaySee(p.uid, program);
    return p;
}

static size_t answer(const char *line, size_t len, Peer who, char *text, size_t size) {
    lastAsked = now();
    if (!who.may) return (size_t)snprintf(text, size, "ok=0 error=rights\n");
    HotAsk a = hotAsk(line, len);
    const char *const wrong = hotRefuse(&a, who.maySee, atomic_load(&leaving));
    if (wrong) {
        memset_s(&a, sizeof(a), 0, sizeof(a));
        return (size_t)snprintf(text, size, "ok=0 error=%s\n", wrong);
    }
    if (a.kind == ASK_SET) {
        const bool wasChanFallback = run.chanFallback;
        const unsigned renew = hotTake(&conf, &a);
        if (a.hasChan) { run.chanFallback = false; run.chanTryBy = 0; }
        if (a.hasTunnel) { if (conf.tunnel) pfChecked = false; run.nextTunnel = 0; }
        if (run.want) {
            if ((renew & HOT_RENEW_AP) || (a.hasChan && wasChanFallback && conf.chan != 0u)) run.renew = true;
            if (renew & HOT_RENEW_SHARE) run.renewShare = true;
            if (renew & HOT_RENEW_TUNNEL) run.nextTunnel = 0;
        }
        save();
    } else if (a.kind == ASK_ON || a.kind == ASK_OFF) {
        hotSwitch(&run, a.kind == ASK_ON, now());
        if (a.kind == ASK_ON && conf.tunnel) pfChecked = false;
        conf.on = run.want;
        save();
        say(a.kind == ASK_ON ? "switched on" : "switched off", "");
        run.state = a.kind == ASK_ON ? HOT_STARTING : HOT_STOPPING;   // the answer does not wait for it
    }
    const bool show = a.kind == ASK_SHOW;
    const bool mutating = (a.kind != ASK_STATUS && a.kind != ASK_SHOW);
    memset_s(&a, sizeof(a), 0, sizeof(a));
    const HotSeen s = look();
    const bool pfDegraded = hotAnswerPfDegraded(conf.tunnel, &run, &s);
    if (pfDegraded) maybeNotify(&s);
    if (mutating || pfDegraded) dispatch_async(queue, ^{ turn(); });
    return hotAnswer(text, size, &run, &s, &conf, show);
}

static bool sendAll(int fd, const char *text, size_t len) {
    while (len > 0) {
        const ssize_t n = write(fd, text, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        text += n;
        len -= (size_t)n;
    }
    return true;
}

// Up to the end of the line; 0 = nothing useful came
static size_t readLine(int fd, char *line, size_t size) {
    size_t len = 0;
    while (len < size) {
        const ssize_t n = read(fd, line + len, size - len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        len += (size_t)n;
        const char *const end = memchr(line, '\n', len);
        if (end) return (size_t)(end - line) + 1;
    }
    return 0;
}

static void patience(int fd, int seconds) {
    const struct timeval most = { seconds, 0 };
    const int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof(most));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof(most));
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

static void serve(int fd) {
    static dispatch_semaphore_t seats;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ seats = dispatch_semaphore_create(8); });
    if (dispatch_semaphore_wait(seats, DISPATCH_TIME_NOW) != 0) { close(fd); return; }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{   // somebody who sends nothing holds up only himself
        char line[HOT_TEXT], text[HOT_TEXT];
        patience(fd, 2);
        const Peer who = peerOf(fd);
        const size_t len = readLine(fd, line, sizeof(line));
        if (len > 0) {
            __block size_t n = 0;
            char *const to = text;
            const char *const from = line;
            dispatch_sync(queue, ^{ n = answer(from, len, who, to, HOT_TEXT); });
            (void)sendAll(fd, text, n < sizeof(text) ? n : sizeof(text) - 1);
        }
        memset_s(line, sizeof(line), 0, sizeof(line));
        memset_s(text, sizeof(text), 0, sizeof(text));
        close(fd);
        dispatch_semaphore_signal(seats);
    });
}

static int service(void) {
    int *fds = NULL;
    size_t count = 0;
    const int rc = launch_activate_socket("Listener", &fds, &count);
    if (rc != 0 || count == 0) { fprintf(stderr, "opd-hotspot: started by launchd only, see install.sh (%s)\n", strerror(rc)); return 2; }
    serviceLockFd = acquireServiceLock(true);
    if (serviceLockFd < 0) {
        fprintf(stderr, "opd-hotspot: cannot acquire service lock %s (%s)\n", PF_LOCK_FILE, strerror(errno));
        free(fds);
        return 1;
    }
    size_t len = sizeof(bootId);
    if (sysctlbyname("kern.bootsessionuuid", bootId, &len, NULL, 0) != 0) bootId[0] = 0;
    queue = dispatch_queue_create("org.unixnu.opd-hotspot", DISPATCH_QUEUE_SERIAL);
    vmQueue = dispatch_queue_create("org.unixnu.opd-hotspot.vmnet", DISPATCH_QUEUE_SERIAL);
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_event_handler(timer, ^{ turn(); });
    dispatch_source_set_timer(timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_resume(timer);
    signal(SIGPIPE, SIG_IGN);
    static const int ends[] = { SIGTERM, SIGINT };
    for (int i = 0; i < 2; ++i) {
        signal(ends[i], SIG_IGN);
        dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)ends[i], 0,
                                                     dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_source_set_event_handler(s, ^{
            atomic_store(&leaving, true);          // immediate, never blocked behind turn()/vmnet/pfctl
            dispatch_async(queue, ^{
                run.want = false;
                turn();
            });
        });
        dispatch_resume(s);
    }
    dispatch_async(queue, ^{
        lastAsked = now();
        load();
        hotDone(&run, &conf, DO_TUNNEL_CLEAR, pfClear(), false, false, now()); // clean any crashed anchor / matching-boot PF token before resuming
        if (!atomic_load(&leaving) && hotResumes(&conf, bootId)) { say("goes on", ""); hotSwitch(&run, true, now()); }
        else if (conf.on && !atomic_load(&leaving)) { conf.on = false; save(); }
        turn();
    });
    for (size_t i = 0; i < count; ++i) {
        const int listener = fds[i];
        (void)fcntl(listener, F_SETFL, O_NONBLOCK);
        dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)listener, 0, queue);
        dispatch_source_set_event_handler(s, ^{
            for (int fd; (fd = accept(listener, NULL, NULL)) >= 0;) {
                (void)fcntl(fd, F_SETFL, 0);
                (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
                lastAsked = now();
                serve(fd);
            }
        });
        dispatch_resume(s);
    }
    free(fds);
    dispatch_main();
}

// ---- With an argument: ask the service ----

static int ask(const char *line) {
    struct sockaddr_un to;
    char text[HOT_TEXT] = "";
    memset(&to, 0, sizeof(to));
    to.sun_family = AF_UNIX;
    strlcpy(to.sun_path, SOCKET_PATH, sizeof(to.sun_path));
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (const struct sockaddr *)(const void *)&to, sizeof(to)) != 0) { perror("opd-hotspot"); return 1; }
    patience(fd, 30);
    const size_t n = sendAll(fd, line, strlen(line)) ? readLine(fd, text, sizeof(text) - 1) : 0;
    close(fd);
    if (n == 0) { fprintf(stderr, "no answer\n"); return 1; }
    text[n] = 0;
    fputs(text, stdout);
    return strncmp(text, "ok=1", 4) == 0 ? 0 : 1;
}

static int askSet(void) {
    char name[128] = "", pass[128] = "", hex[256], line[HOT_TEXT] = "set";
    (void)setvbuf(stdin, NULL, _IONBF, 0);      // readpassphrase reads past stdio: nothing of the second line may be in its buffer
    if (isatty(STDIN_FILENO)) fprintf(stderr, "name: ");
    if (!fgets(name, sizeof(name), stdin)) return 2;
    if (!readpassphrase("passphrase: ", pass, sizeof(pass), RPP_STDIN)) return 2;
    name[strcspn(name, "\r\n")] = 0;
    pass[strcspn(pass, "\r\n")] = 0;
    if (name[0]) { hotHex(hex, sizeof(hex), name, strlen(name)); strlcat(line, " name=", sizeof(line)); strlcat(line, hex, sizeof(line)); }
    if (pass[0]) { hotHex(hex, sizeof(hex), pass, strlen(pass)); strlcat(line, " pass=", sizeof(line)); strlcat(line, hex, sizeof(line)); }
    strlcat(line, "\n", sizeof(line));
    const int rc = ask(line);
    memset_s(pass, sizeof(pass), 0, sizeof(pass));
    memset_s(hex, sizeof(hex), 0, sizeof(hex));
    memset_s(line, sizeof(line), 0, sizeof(line));
    return rc;
}

int main(int argc, char **argv) {
    if (argc == 1) return service();
    if (argc == 2 && strcmp(argv[1], "cleanup-pf") == 0) {
        if (geteuid() != 0) { fprintf(stderr, "opd-hotspot: cleanup-pf needs root\n"); return 1; }
        const int lockFd = acquireServiceLock(false);
        if (lockFd < 0) {
            fprintf(stderr, "opd-hotspot: service is running (or lock unavailable: %s); stop it before cleanup-pf\n", strerror(errno));
            return 1;
        }
        size_t len = sizeof(bootId);
        if (sysctlbyname("kern.bootsessionuuid", bootId, &len, NULL, 0) != 0) bootId[0] = 0;
        const bool ok = pfClear();
        close(lockFd);
        return ok ? 0 : 1;
    }
    char line[64];
    if (argc == 2 && strcmp(argv[1], "set") == 0) return askSet();
    if (argc == 2 && (strcmp(argv[1], "status") == 0 || strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0 || strcmp(argv[1], "show") == 0)) {
        snprintf(line, sizeof(line), "%s\n", argv[1]);
        return ask(line);
    }
    if (argc == 3 && (strcmp(argv[1], "keep") == 0 || strcmp(argv[1], "idle") == 0 || strcmp(argv[1], "chan") == 0 ||
                      strcmp(argv[1], "uplink") == 0 || strcmp(argv[1], "ipv6") == 0 || strcmp(argv[1], "tunnel") == 0)) {
        snprintf(line, sizeof(line), "set %s=%.16s\n", argv[1], argv[2]);
        return ask(line);
    }
    fprintf(stderr,
            "opd-hotspot status | on | off | show | keep <0|1> | idle <minutes, 0 = never> | "
            "chan <0|MHz> | uplink <auto|enN> | ipv6 <0|1> | tunnel <0|1> | set | cleanup-pf\n");
    return 2;
}
