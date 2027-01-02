// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): independent USB-C CDC-ECM management NIC en1
// (IOEthernetController of com.apple.iokit.IONetworkingFamily, verified against net-ether-26C5035r.json).
//
// Physically isolated from built-in Wi-Fi en0 (Opd2515Ethernet):
//   - Consumes board.toml usbnet=1 + sm8845_usbnet_* DWC3 CDC-ECM ring
//   - Plain IOEthernetController (no IO80211Controller / IFNET_SUBFAMILY_WIFI)
//   - Explicit IOBuiltin = false, fixed unit en1 (network-interface-unit-en = 1)
//   - Fixed locally administered MAC 02:4f:50:44:25:17 (distinct from Wi-Fi en0 and host-side ECM
//     02:4f:50:44:25:16) -> deterministic IPv6 Link-Local fe80::4f:50ff:fe44:2517 (zero sudo/DHCP/route impact).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <net/kpi_interface.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == OPD2515_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size must match 26C5035r collection");

extern kmod_info_t g_kernel_kmod_info;
extern "C" int opd2515_lpm_is_sleeping(void);
extern "C" int opd2515_usb_idle;            // XNU patch 0110: kern.opd2515_usb_idle, 0 = the short steps for ever
extern "C" uint64_t opd2515_usbnet_rounds;  // XNU patch 0110: kern.opd2515_usbnet_rounds
extern "C" {
void opd2515_usbnet_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515UsbNet.cpp");
volatile int opd2515_usbnet_state = 0;
int      sm8845_usbnet_active(void);
uint32_t opd2515_quiet_delay_ms(uint32_t mult);
int      sm8845_usbnet_tx(const void *buf, uint32_t len);
uint32_t sm8845_usbnet_rx(void *buf, uint32_t cap);
void     sm8845_usbnet_get_stats(uint32_t *active, uint32_t *alt, uint32_t *filter,
                                 uint64_t *tx_ok, uint64_t *tx_drop, uint64_t *tx_bytes,
                                 uint64_t *rx_ok, uint64_t *rx_drop, uint64_t *rx_bytes);
void     sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void     sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

namespace {

constexpr UInt64   kUsbNetLinkSpeedBps = 480ULL * 1000 * 1000; // USB 2.0 HS CDC-ECM
constexpr uint32_t kUsbNetFrameCap     = 1536u;
constexpr uint32_t kLinkUnknown        = 2u;
// Locally administered device MAC -> EUI-64 IPv6 Link-Local fe80::4f:50ff:fe44:2517
constexpr uint8_t  kUsbNetMac[6]       = { 0x02, 0x4f, 0x50, 0x44, 0x25, 0x17 };

}  // namespace

class Opd2515UsbNet : public IOEthernetController {
    OSDeclareDefaultStructors(Opd2515UsbNet)

    IOEthernetInterface   *fInterface = nullptr;
    const IONetworkMedium *fMedium    = nullptr;
    IOLock                *fTxLock    = nullptr;
    IOLock                *fLinkLock  = nullptr;
    IOLock                *fRxLock    = nullptr;
    uint8_t               *fTxBuf     = nullptr;
    uint8_t               *fRxBuf     = nullptr;
    uint8_t                fAddress[6] = {};
    volatile uint32_t      fEnabled   = 0;
    volatile uint32_t      fStopping  = 0;
    static constexpr uint32_t kAdmissionClosed = 0x80000000u;
    uint32_t               fAdmission = kAdmissionClosed;
    uint32_t               fRxStarted = 0;
    uint32_t               fRxExited  = 0;
    uint32_t               fLinkUp    = kLinkUnknown;
    uint64_t               fTxCalls   = 0;
    uint64_t               fRxDelivered = 0;
    uint64_t               fRxErrs    = 0;
    uint16_t               fLastTxEth = 0;
    uint16_t               fLastRxEth = 0;
    uint32_t               fLastRxLen = 0;

    // The closed bit and callback count share one word so admission cannot race closure.
    bool admitCallback() {
        uint32_t state = __atomic_load_n(&fAdmission, __ATOMIC_RELAXED);
        while (state < kAdmissionClosed - 1u) {
            if (__atomic_compare_exchange_n(&fAdmission, &state, state + 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return true;
            }
        }
        return false;
    }

    void releaseCallback() {
        // Keep the final decrement and wakeup under the same lock as the drain.
        IOLockLock(fRxLock);
        if (__atomic_fetch_sub(&fAdmission, 1u, __ATOMIC_RELEASE) == (kAdmissionClosed | 1u)) {
            IOLockWakeup(fRxLock, &fAdmission, false);
        }
        IOLockUnlock(fRxLock);
    }

    static void rxWorkerEntry(void *arg, wait_result_t) {
        Opd2515UsbNet *self = static_cast<Opd2515UsbNet *>(arg);
        self->rxLoop();
        // Signal exit under fRxLock: stop() sleeps on fRxLock and cannot detach or free
        // this controller until the last access to self below has completed.
        if (self->fRxLock) {
            IOLockLock(self->fRxLock);
            __atomic_store_n(&self->fRxExited, 1u, __ATOMIC_RELEASE);
            IOLockWakeup(self->fRxLock, &self->fRxExited, false);
            IOLockUnlock(self->fRxLock);
        } else {
            __atomic_store_n(&self->fRxExited, 1u, __ATOMIC_RELEASE);
        }
        thread_terminate(current_thread());
    }

    // All fLinkUp transitions and their setLinkStatus() side effects are serialized
    // under fLinkLock so concurrent enable/disable/rxLoop callers cannot reorder the
    // final link state relative to the last successfully published fLinkUp value.
    void applyLinkLocked(bool up, bool force) {
        const uint32_t want = up ? 1u : 0u;
        if (fLinkUp == want && !force) return;
        const bool published = up
            ? setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, kUsbNetLinkSpeedBps)
            : setLinkStatus(kIONetworkLinkValid, nullptr);
        fLinkUp = published ? want : kLinkUnknown;
    }

    void setEnabledAndRefresh(bool enabled) {
        if (!admitCallback()) return;
        IOLockLock(fLinkLock);
        if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fEnabled, enabled ? 1u : 0u, __ATOMIC_RELEASE);
            const bool live = enabled && sm8845_usbnet_active() != 0;
            applyLinkLocked(live, true);
        }
        IOLockUnlock(fLinkLock);
        releaseCallback();
    }

    void updateLink(bool up, bool force = false) {
        if (!fLinkLock) return;
        IOLockLock(fLinkLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(fLinkLock);
            return;
        }
        const bool enabled = __atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) != 0;
        applyLinkLocked(enabled && up, force);
        IOLockUnlock(fLinkLock);
    }

    // Re-evaluate fEnabled and the USB link under fLinkLock; returns true only when
    // both are up so rxLoop cannot keep receiving after disable()/stop().
    bool refreshLink(bool force = false) {
        if (!fLinkLock) {
            if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
            }
            return false;
        }
        IOLockLock(fLinkLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(fLinkLock);
            return false;
        }
        const bool enabled = __atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) != 0;
        const bool live = enabled && sm8845_usbnet_active() != 0;
        applyLinkLocked(live, force);
        IOLockUnlock(fLinkLock);
        return live;
    }

    // Stop() calls this only after the RX worker has exited. The lock serializes
    // the final down with any in-flight refresh, and a bounded retry prevents a
    // single transient publication failure from leaving en1 active at detach.
    void publishFinalLinkDown() {
        if (fLinkLock) IOLockLock(fLinkLock);
        for (uint32_t i = 0; i < 4u; ++i) {
            applyLinkLocked(false, true);
            if (fLinkUp == 0u) break;
        }
        if (fLinkLock) IOLockUnlock(fLinkLock);
    }

    // Wait for the next RX poll or a stop() wakeup. IOLockSleepDeadline is used
    // instead of IOSleep so stop() can wake the worker immediately.
    void rxWait(uint32_t ms) {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        if (!fRxLock) {
            IOSleep(ms);
            return;
        }
        uint64_t deadline = 0u;
        clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
        IOLockLock(fRxLock);
        if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            (void)IOLockSleepDeadline(fRxLock, const_cast<uint32_t *>(&fStopping), deadline, THREAD_UNINT);
        }
        IOLockUnlock(fRxLock);
    }

    void rxLoop() {
        uint32_t empty = 0; // rounds in a row without a frame: a running transfer is never slowed down
        while (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            const bool idle = __atomic_load_n(&opd2515_usb_idle, __ATOMIC_RELAXED) != 0;
            opd2515_usbnet_rounds = opd2515_usbnet_rounds + 1u;
            const bool live = refreshLink();
            if (!live || !fInterface || !fRxBuf) {
                rxWait(idle || opd2515_lpm_is_sleeping() ? 250u : 20u); // no host has the interface open
                continue;
            }
            uint32_t batch = 0;
            while (batch < 16u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
                uint32_t len = sm8845_usbnet_rx(fRxBuf, kUsbNetFrameCap);
                if (len < 14u) break;
                mbuf_t m = allocatePacket(len);
                if (!m) { fRxErrs++; break; }
                if (mbuf_copyback(m, 0, len, fRxBuf, MBUF_DONTWAIT) != 0) {
                    freePacket(m);
                    fRxErrs++;
                    break;
                }
                fLastRxEth = static_cast<uint16_t>((fRxBuf[12] << 8) | fRxBuf[13]);
                fLastRxLen = len;
                fInterface->inputPacket(m, len);
                fRxDelivered++;
                batch++;
            }
            if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
            empty = batch > 0u ? 0u : empty < 1000u ? empty + 1u : empty;
            const uint32_t quietMs = (empty >= 250u) ? opd2515_quiet_delay_ms(2u) : 0u;
            // Nothing for two seconds: 16 ms. The console thread puts at most one frame a millisecond into the ring of 32.
            const uint32_t emptyMs = idle && empty >= 500u ? 16u : 4u;
            const uint32_t waitMs = batch > 0 ? 1u : opd2515_lpm_is_sleeping() ? 200u : quietMs != 0u ? quietMs : emptyMs;
            rxWait(waitMs);
        }
    }

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, fAddress, sizeof(fAddress));
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override {
        setEnabledAndRefresh(true);
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface *) override {
        setEnabledAndRefresh(false);
        return kIOReturnSuccess;
    }

    // Return Darwin errno_t directly (0, ENOBUFS, EINVAL), never kIOReturnOutputDropped (1 == EPERM).
    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (!packet) return EINVAL;
        __atomic_fetch_add(&fTxCalls, 1ULL, __ATOMIC_RELAXED);
        if (!admitCallback()) {
            freePacket(packet);
            return ENOBUFS;
        }
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) ||
            !fTxBuf || !fTxLock || !sm8845_usbnet_active()) {
            freePacket(packet);
            releaseCallback();
            return ENOBUFS;
        }
        size_t total = mbuf_pkthdr_len(packet);
        if (total < 14u || total > kUsbNetFrameCap) {
            freePacket(packet);
            releaseCallback();
            return EINVAL;
        }
        IOLockLock(fTxLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) ||
            !sm8845_usbnet_active()) {
            IOLockUnlock(fTxLock);
            freePacket(packet);
            releaseCallback();
            return ENOBUFS;
        }
        int sent = 0;
        if (mbuf_copydata(packet, 0, total, fTxBuf) == 0) {
            fLastTxEth = static_cast<uint16_t>((fTxBuf[12] << 8) | fTxBuf[13]);
            sent = sm8845_usbnet_tx(fTxBuf, static_cast<uint32_t>(total));
        }
        IOLockUnlock(fTxLock);
        freePacket(packet);
        releaseCallback();
        return sent ? 0u : static_cast<UInt32>(ENOBUFS);
    }

    void printStatus() {
        if (!admitCallback()) return;
        uint32_t act = 0, alt = 0, flt = 0;
        uint64_t txOk = 0, txDrp = 0, txB = 0, rxOk = 0, rxDrp = 0, rxB = 0;
        sm8845_usbnet_get_stats(&act, &alt, &flt, &txOk, &txDrp, &txB, &rxOk, &rxDrp, &rxB);
        ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
        uint32_t flags = ifp ? static_cast<uint32_t>(ifnet_flags(ifp)) : 0u;
        uint8_t ip4[4] = {};
        bool has4 = false;
        bool has6 = false;
        if (ifp) {
            ifaddr_t *addrs = nullptr;
            if (ifnet_get_address_list_family(ifp, &addrs, AF_INET) == 0 && addrs) {
                for (size_t i = 0; addrs[i] != nullptr; ++i) {
                    struct sockaddr sa;
                    memset(&sa, 0, sizeof(sa));
                    if (ifaddr_address(addrs[i], &sa, sizeof(sa)) == 0 && sa.sa_family == AF_INET) {
                        memcpy(ip4, sa.sa_data + 2, 4u);
                        has4 = true;
                        break;
                    }
                }
                ifnet_free_address_list(addrs);
            }
            addrs = nullptr;
            if (ifnet_get_address_list_family(ifp, &addrs, AF_INET6) == 0 && addrs) {
                has6 = (addrs[0] != nullptr);
                ifnet_free_address_list(addrs);
            }
        }
        sm8845_usbcon_printf(
            "[net] en1 (USB-C ECM): mac=%02x:%02x:%02x:%02x:%02x:%02x en=%u flg=0x%x ipv6=%u ip4=%u.%u.%u.%u(%u) usb(act=%u alt=%u flt=0x%x) tx=%llu(ok=%llu drp=%llu %lluB eth=0x%04x) rx=%llu(ok=%llu drp=%llu err=%llu %lluB eth=0x%04x len=%u)\r\n",
            fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5],
            __atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE), flags, has6 ? 1u : 0u,
            ip4[0], ip4[1], ip4[2], ip4[3], has4 ? 1u : 0u,
            act, alt, flt,
            (unsigned long long)__atomic_load_n(&fTxCalls, __ATOMIC_ACQUIRE),
            (unsigned long long)txOk, (unsigned long long)txDrp,
            (unsigned long long)txB, fLastTxEth,
            (unsigned long long)fRxDelivered, (unsigned long long)rxOk, (unsigned long long)rxDrp,
            (unsigned long long)fRxErrs, (unsigned long long)rxB, fLastRxEth, fLastRxLen);
        releaseCallback();
    }

    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(Opd2515UsbNet, IOEthernetController)

static Opd2515UsbNet *volatile gUsbNetController = nullptr;
static IOLock *gUsbNetLifecycleLock = nullptr;

static bool ensureUsbNetLifecycleLock() {
    if (__atomic_load_n(&gUsbNetLifecycleLock, __ATOMIC_ACQUIRE)) return true;
    IOLock *allocated = IOLockAlloc();
    if (!allocated) return false;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gUsbNetLifecycleLock, &expected, allocated, false,
                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) return true;
    IOLockFree(allocated);
    return expected != nullptr;
}

static void publishUsbNetController(Opd2515UsbNet *controller) {
    IOLock *lock = __atomic_load_n(&gUsbNetLifecycleLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    __atomic_store_n(&gUsbNetController, controller, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
}

static void clearUsbNetController(Opd2515UsbNet *controller) {
    IOLock *lock = __atomic_load_n(&gUsbNetLifecycleLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    if (__atomic_load_n(&gUsbNetController, __ATOMIC_ACQUIRE) == controller) {
        __atomic_store_n(&gUsbNetController, nullptr, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
}

static Opd2515UsbNet *retainUsbNetForStatus() {
    IOLock *lock = __atomic_load_n(&gUsbNetLifecycleLock, __ATOMIC_ACQUIRE);
    if (!lock) return nullptr;
    IOLockLock(lock);
    Opd2515UsbNet *controller = __atomic_load_n(&gUsbNetController, __ATOMIC_ACQUIRE);
    if (controller) controller->retain();
    IOLockUnlock(lock);
    return controller;
}

static int opd2515UsbNetCmd(const char *line) {
    if (strcmp(line, "usbnet") != 0 && strncmp(line, "usbnet ", 7) != 0) return 0;
    Opd2515UsbNet *c = retainUsbNetForStatus();
    sm8845_usbcon_printf("\r\n");
    if (c) {
        c->printStatus();
        c->release();
    }
    else sm8845_usbcon_printf("[net] en1 (USB-C ECM) not started (state=%d)\r\n", opd2515_usbnet_state);
    return 1;
}

bool Opd2515UsbNet::start(IOService *provider) {
    memcpy(fAddress, kUsbNetMac, sizeof(fAddress));
    if (!ensureUsbNetLifecycleLock()) return false;
    if (!IOEthernetController::start(provider)) return false;

    fTxLock = IOLockAlloc();
    fLinkLock = IOLockAlloc();
    fRxLock = IOLockAlloc();
    fTxBuf = static_cast<uint8_t *>(IOMallocData(kUsbNetFrameCap));
    fRxBuf = static_cast<uint8_t *>(IOMallocData(kUsbNetFrameCap));
    if (!fTxLock || !fLinkLock || !fRxLock || !fTxBuf || !fRxBuf) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *autoMed = IONetworkMedium::medium(
        static_cast<IOMediumType>(kIOMediumEthernetAuto) | static_cast<IOMediumType>(kIOMediumOptionFullDuplex),
        kUsbNetLinkSpeedBps);
    bool ok = media && autoMed && IONetworkMedium::addMedium(media, autoMed) && publishMediumDictionary(media);
    fMedium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), autoMed->getType()) : nullptr;
    OSSafeReleaseNULL(autoMed);
    OSSafeReleaseNULL(media);
    if (!ok || !fMedium || !setSelectedMedium(fMedium)) return false;

    // fEnabled remains 0 until enable(); publish down rather than a forced active state.
    updateLink(false);
    setProperty("IOBuiltin", false);

    // Bind explicitly to en1 so en0 remains strictly reserved for built-in Wi-Fi.
    const uint32_t unit = 1u;
    if (OSData *reserved = OSData::withBytes(&unit, sizeof(unit))) {
        setProperty("network-interface-unit-en", reserved);
        reserved->release();
    }

    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        return false;
    }
    fInterface->setProperty("IOBuiltin", false);
    fInterface->setProperty("IOInterfaceName", "en1");
    __atomic_store_n(&fStopping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fRxExited, 0u, __ATOMIC_RELEASE);
    thread_t rxTh = nullptr;
    if (kernel_thread_start(rxWorkerEntry, this, &rxTh) == KERN_SUCCESS) {
        __atomic_store_n(&fRxStarted, 1u, __ATOMIC_RELEASE);
        thread_deallocate(rxTh);
    } else {
        __atomic_store_n(&fRxExited, 1u, __ATOMIC_RELEASE);
    }

    // Publish the fully initialized controller only after all start rollback points.
    __atomic_store_n(&fAdmission, 0u, __ATOMIC_RELEASE);
    fInterface->registerService();
    publishUsbNetController(this);
    sm8845_usbcon_register_cmd(opd2515UsbNetCmd);

    IOLog("OPD2515-UsbNet: management en1 registered (MAC %02x:%02x:%02x:%02x:%02x:%02x, IOBuiltin=false)\n",
          fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    sm8845_usbcon_printf("[usbnet] en1 registered (MAC %02x:%02x:%02x:%02x:%02x:%02x, LL fe80::4f:50ff:fe44:2517)\r\n",
                         fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    return true;
}

void Opd2515UsbNet::stop(IOService *provider) {
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    clearUsbNetController(this);
    __atomic_fetch_or(&fAdmission, kAdmissionClosed, __ATOMIC_ACQ_REL);
    if (fRxLock) {
        IOLockLock(fRxLock);
        IOLockWakeup(fRxLock, const_cast<uint32_t *>(&fStopping), false);
        // Drain admitted callbacks even if they have yet to acquire an operational lock.
        while (__atomic_load_n(&fAdmission, __ATOMIC_ACQUIRE) != kAdmissionClosed) {
            IOLockSleep(fRxLock, &fAdmission, THREAD_UNINT);
        }
        // Shutdown barrier: rxLoop must leave before detachInterface() or free() can
        // release fInterface/fRxBuf. rxWorkerEntry signals fRxExited under fRxLock.
        while (__atomic_load_n(&fRxStarted, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&fRxExited, __ATOMIC_ACQUIRE)) {
            IOLockSleep(fRxLock, (void *)&fRxExited, THREAD_UNINT);
        }
        IOLockUnlock(fRxLock);
    }
    __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
    // RX is gone and fStopping keeps later refreshLink()/enable() calls from
    // publishing active again. Serialize and retry the final carrier-down before
    // detaching the interface.
    publishFinalLinkDown();
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

void Opd2515UsbNet::free() {
    // Failed start never opens admission. A started controller is retained,
    // and stop drains callbacks and the worker before detaching its interface.
    if (fTxBuf) { IOFreeData(fTxBuf, kUsbNetFrameCap); fTxBuf = nullptr; }
    if (fRxBuf) { IOFreeData(fRxBuf, kUsbNetFrameCap); fRxBuf = nullptr; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = nullptr; }
    if (fLinkLock) { IOLockFree(fLinkLock); fLinkLock = nullptr; }
    if (fRxLock) { IOLockFree(fRxLock); fRxLock = nullptr; }
    IOEthernetController::free();
}

extern "C" void opd2515_usbnet_dump_status(void) {
    Opd2515UsbNet *c = retainUsbNetForStatus();
    if (c) {
        c->printStatus();
        c->release();
    }
    else sm8845_usbcon_printf("[net] en1 (USB-C ECM) not started (state=%d)\r\n", opd2515_usbnet_state);
}

extern "C" void opd2515_usbnet_attach_after_ionet(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usbnet", &enabled, sizeof(enabled)) || enabled == 0) {
        opd2515_usbnet_state = 0;
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        opd2515_usbnet_state = -2;
        return;
    }
    opd2515_usbnet_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        opd2515_usbnet_state = -3;
        return;
    }
    Opd2515UsbNet *controller = OSTypeAlloc(Opd2515UsbNet);
    IOService *parent = IOService::getResourceService();
    bool attached = false;
    if (!controller || !controller->init(nullptr) || !parent) {
        opd2515_usbnet_state = -4;
    } else if (!(attached = controller->attach(parent))) {
        opd2515_usbnet_state = -5;
    } else if (!controller->start(parent)) {
        opd2515_usbnet_state = -6;
    } else {
        controller->registerService();
        controller->retain();
        opd2515_usbnet_state = 1;
    }
    if (opd2515_usbnet_state != 1) {
        if (attached) controller->detach(parent);
        IOLog("OPD2515-UsbNet: en1 not started (%d)\n", opd2515_usbnet_state);
        sm8845_usbcon_printf("[usbnet] en1 failed to start (%d)\r\n", opd2515_usbnet_state);
    }
    OSSafeReleaseNULL(controller);
}
