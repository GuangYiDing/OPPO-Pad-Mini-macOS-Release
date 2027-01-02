// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 Hardware Duo Camera-Side Status Bar IOService & IOUserClient (S2/S3).
//
// Provides non-root userland (OPDTouchControl.app) with:
//   - Per-session BGRA staging and a separate kernel-owned DPU scanout buffer
//   - Locked scalar touch snapshots and a read-only compatibility mapping
//   - Non-blocking Mach port notification when a finger touches/moves/lifts on the Duo bar
//   - Atomic hardware overlay flip & automatic clean disable on clientClose()

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/ipc_mig.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/kmod.h>
#include <string.h>

#include "Opd2515DuoBarProto.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern uint32_t opd2515_dpu_duo_bar_px(void);
extern bool opd2515_dpu_duo_map_buffer(const uint64_t *pages, uint32_t count);
extern bool opd2515_dpu_duo_buffer_ready(void);
extern bool opd2515_dpu_duo_active(void);
extern uint32_t opd2515_dpu_duo_hide_gen(void);
extern bool opd2515_dpu_duo_present(uint32_t bufIdx, bool enable);
extern void opd2515_dpu_duo_get_stats(uint32_t outStats[6]);
extern void opd2515_duobar_service_start(void);
extern void opd2515_duobar_cancel_touch(void);
extern void opd2515_duobar_cancel_touch(void) {
    Opd2515DuoBarService *svc = __atomic_load_n(&gDuoSvc, __ATOMIC_ACQUIRE);
    if (!svc) return;
    svc->cancelTouch();
}

void opd2515_duobar_push_touch(uint32_t count, const int32_t *xs, const int32_t *ys,
                                      const int32_t *ids, uint64_t timestampUs);
extern void __GLOBAL__sub_I_Opd2515DuoBarService_cpp(void)
    __asm__("__GLOBAL__sub_I_Opd2515DuoBarService.cpp");
}

namespace {

constexpr IOOptionBits kSharedOpts =
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);

constexpr uint32_t kMaxPixelPages = opd2515_duo::kDuoPixelTotalBytes / 4096u; // 512

static inline void cleanDcache(void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~uintptr_t(63);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

} // namespace

class Opd2515DuoBarUserClient;

class Opd2515DuoBarService : public IOService {
    OSDeclareDefaultStructors(Opd2515DuoBarService)
    typedef IOService super;
public:
    IOLock *lock = nullptr;
    IOBufferMemoryDescriptor *pixelBuf = nullptr;
    opd2515_duo::TouchStream stream = {};
    uint32_t scanSlot = 0;
    bool prepared = false;
    uint64_t *pixelPages = nullptr;
    uint32_t pixelPageCount = 0u;
    bool smmuMapped = false;
    uint32_t barPx = 0u;
    Opd2515DuoBarUserClient *activeClient = nullptr;

    bool initDuo(uint32_t bar);
    bool start(IOService *provider) override;
    void free() override;
    bool ensureSmmuMappedLocked();
    IOReturn presentLocked(Opd2515DuoBarUserClient *client, uint32_t bufIdx, bool enable);
    void cancelTouch();
    void pushTouch(uint32_t count, const int32_t *xs, const int32_t *ys,
                   const int32_t *ids, uint64_t timestampUs);
};

class Opd2515DuoBarUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515DuoBarUserClient)
    typedef IOUserClient super;
    Opd2515DuoBarService *service = nullptr;
    mach_port_t notifyPort = MACH_PORT_NULL;
    void closeSession();
public:
    IOBufferMemoryDescriptor *staging = nullptr;
    IOBufferMemoryDescriptor *touchRingBuf = nullptr;
    opd2515_duo::DuoBarTouchRing *touchRing = nullptr;
    bool closed = false;
    bool initWithTask(task_t task, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    void sendTouchNotify(uint32_t seq, uint32_t count);
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
};

OSDefineMetaClassAndStructors(Opd2515DuoBarService, IOService)
OSDefineMetaClassAndStructors(Opd2515DuoBarUserClient, IOUserClient)

static Opd2515DuoBarService *gDuoSvc = nullptr;
static volatile uint32_t gDuoSvcStarted = 0u;
static bool gClassesRegistered = false; // only accessed by the single attach worker

bool Opd2515DuoBarService::initDuo(uint32_t bar) {
    if (!super::init(nullptr)) return false;
    barPx = bar;
    lock = IOLockAlloc();
    pixelBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kSharedOpts, opd2515_duo::kDuoPixelTotalBytes, page_size);
    pixelPages = static_cast<uint64_t *>(IOMallocData(static_cast<size_t>(kMaxPixelPages) * sizeof(uint64_t)));
    if (!lock || !pixelBuf || !pixelPages) return false;
    if (pixelBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) return false;

    prepared = true;
    void *pixVa = pixelBuf->getBytesNoCopy();
    if (!pixVa) return false;
    bzero(pixVa, opd2515_duo::kDuoPixelTotalBytes);
    cleanDcache(pixVa, opd2515_duo::kDuoPixelTotalBytes);
    uint32_t n = 0u;
    for (IOByteCount off = 0u; off < opd2515_duo::kDuoPixelTotalBytes; ) {
        IOByteCount segLen = 0u;
        const addr64_t pa = pixelBuf->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffu) || !segLen) return false;
        for (IOByteCount at = 0u; at < segLen && off + at < opd2515_duo::kDuoPixelTotalBytes; at += 4096u) {
            if (n >= kMaxPixelPages) return false;
            pixelPages[n++] = pa + at;
        }
        off += segLen;
    }
    pixelPageCount = n;
    return n == kMaxPixelPages;
}

bool Opd2515DuoBarService::start(IOService *provider) {
    if (!super::start(provider)) return false;
    setName(opd2515_duo::kDuoBarServiceName);
    setProperty("IOUserClientClass", "Opd2515DuoBarUserClient");
    setProperty("DuoBarPx", barPx, 32);
    setProperty("PanelWidth", opd2515_duo::kPanelFullW, 32);
    setProperty("PanelHeight", opd2515_duo::kPanelFullH, 32);
    registerService();
    return true;
}

void Opd2515DuoBarService::free() {
    if (pixelPages) {
        IOFreeData(pixelPages, static_cast<size_t>(kMaxPixelPages) * sizeof(uint64_t));
        pixelPages = nullptr;
    }
    if (pixelBuf) {
        if (prepared) pixelBuf->complete(kIODirectionInOut);
        OSSafeReleaseNULL(pixelBuf);
    }
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    super::free();
}

bool Opd2515DuoBarService::ensureSmmuMappedLocked() {
    if (smmuMapped) return true;
    if (!pixelPages || pixelPageCount != kMaxPixelPages) return false;
    if (opd2515_dpu_duo_map_buffer(pixelPages, pixelPageCount)) {
        smmuMapped = true;
        return true;
    }
    return false;
}

// Caller holds lock. Never expose the physical scanout pages to a user client.
IOReturn Opd2515DuoBarService::presentLocked(Opd2515DuoBarUserClient *client, uint32_t bufIdx, bool enable) {
    if (!enable) {
        if (activeClient != client) return kIOReturnNotPermitted;
        if (stream.noteHidden(opd2515_dpu_duo_hide_gen())) {
            const uint32_t seq = opd2515_duo::writeTouchRingFrame(
                client->touchRing, opd2515_duo::kCancelTouch, nullptr, nullptr, nullptr, barPx, 0);
            client->sendTouchNotify(seq, opd2515_duo::kCancelTouch);
        }
        activeClient = nullptr;
        (void)opd2515_dpu_duo_present(0u, false);
        stream.seenHideGen = opd2515_dpu_duo_hide_gen();
        return kIOReturnSuccess;
    }
    if (!opd2515_dpu_duo_buffer_ready()) return kIOReturnBusy;
    if (!ensureSmmuMappedLocked()) return kIOReturnNotReady;
    const uint32_t slot = scanSlot ^ 1u;
    const auto *src = static_cast<const uint8_t *>(client->staging->getBytesNoCopy());
    auto *dst = static_cast<uint8_t *>(pixelBuf->getBytesNoCopy());
    if (!src || !dst) return kIOReturnNoMemory;
    const size_t bytes = static_cast<size_t>(opd2515_duo::kDuoPixelStride) * barPx;
    dst += slot * opd2515_duo::kDuoBufSlotBytes;
    memcpy(dst, src + bufIdx * opd2515_duo::kDuoBufSlotBytes, bytes);
    cleanDcache(dst, bytes);
    if (!opd2515_dpu_duo_present(slot, true)) return kIOReturnNotReady;
    scanSlot = slot;
    const uint32_t hideGen = opd2515_dpu_duo_hide_gen();
    if (activeClient != client) {
        opd2515_duo::resumeTouch(stream, *client->touchRing, barPx, hideGen);
        if (activeClient) activeClient->closed = true;
        activeClient = client;
    } else if (stream.syncHideGen(hideGen)) {
        const uint32_t seq = opd2515_duo::writeTouchRingFrame(
            client->touchRing, opd2515_duo::kCancelTouch, nullptr, nullptr, nullptr, barPx, 0);
        client->sendTouchNotify(seq, opd2515_duo::kCancelTouch);
    }
    return kIOReturnSuccess;
}

void Opd2515DuoBarService::cancelTouch() {
    IOLockLock(lock);
    if (stream.noteHidden(opd2515_dpu_duo_hide_gen()) && activeClient) {
        const uint32_t seq = opd2515_duo::writeTouchRingFrame(
            activeClient->touchRing, opd2515_duo::kCancelTouch, nullptr, nullptr, nullptr, barPx, 0);
        activeClient->sendTouchNotify(seq, opd2515_duo::kCancelTouch);
    }
    IOLockUnlock(lock);
}

void Opd2515DuoBarService::pushTouch(uint32_t count, const int32_t *xs, const int32_t *ys,
                                     const int32_t *ids, uint64_t timestampUs) {
    IOLockLock(lock);
    const bool visible = opd2515_dpu_duo_active();
    const uint32_t hideGen = opd2515_dpu_duo_hide_gen();
    opd2515_duo::pushStreamFrame(stream, count, visible, hideGen, [&](uint32_t emitted) {
        if (!activeClient) return;
        const bool isCancel = (emitted == opd2515_duo::kCancelTouch);
        const uint32_t seq = opd2515_duo::writeTouchRingFrame(
            activeClient->touchRing, emitted, isCancel ? nullptr : xs, isCancel ? nullptr : ys,
            isCancel ? nullptr : ids, barPx, isCancel ? 0u : timestampUs);
        // Zero-timeout send. Port replacement and close use the same lock, so
        // this send right remains live through the Mach copy-send operation.
        activeClient->sendTouchNotify(seq, emitted);
    });
    IOLockUnlock(lock);
}

bool Opd2515DuoBarUserClient::initWithTask(task_t task, void *securityID, UInt32 type) {
    if (type != 0u || !task) return false;
    OSObject *right = IOUserClient::copyClientEntitlement(task, "org.unixnu.opd.duo-bar");
    const bool allowed = right == kOSBooleanTrue;
    OSSafeReleaseNULL(right);
    return allowed && super::initWithTask(task, securityID, type);
}

bool Opd2515DuoBarUserClient::start(IOService *provider) {
    auto *owner = OSDynamicCast(Opd2515DuoBarService, provider);
    if (!owner) return false;
    staging = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kSharedOpts, opd2515_duo::kDuoPixelTotalBytes, page_size);
    touchRingBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kSharedOpts, page_size, page_size);
    if (!staging || !touchRingBuf || !staging->getBytesNoCopy() || !touchRingBuf->getBytesNoCopy()) return false;
    bzero(staging->getBytesNoCopy(), opd2515_duo::kDuoPixelTotalBytes);
    bzero(touchRingBuf->getBytesNoCopy(), page_size);
    touchRing = static_cast<opd2515_duo::DuoBarTouchRing *>(touchRingBuf->getBytesNoCopy());
    opd2515_duo::initTouchRing(touchRing);
    if (!super::start(provider)) return false;
    service = owner;
    service->retain();
    setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
    setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
    setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
    return true;
}

void Opd2515DuoBarUserClient::free() {
    if (notifyPort != MACH_PORT_NULL) {
        releaseNotificationPort(notifyPort);
        notifyPort = MACH_PORT_NULL;
    }
    OSSafeReleaseNULL(staging);
    OSSafeReleaseNULL(touchRingBuf);
    OSSafeReleaseNULL(service);
    super::free();
}

void Opd2515DuoBarUserClient::closeSession() {
    if (!service) return;
    IOLockLock(service->lock);
    closed = true;
    if (service->activeClient == this) (void)service->presentLocked(this, 0u, false);
    IOLockUnlock(service->lock);
}

IOReturn Opd2515DuoBarUserClient::clientClose() {
    closeSession();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void Opd2515DuoBarUserClient::stop(IOService *provider) {
    closeSession();
    super::stop(provider);
}

void Opd2515DuoBarUserClient::sendTouchNotify(uint32_t seq, uint32_t count) {
    mach_port_t p = notifyPort;
    if (p == MACH_PORT_NULL) return;
    struct {
        mach_msg_header_t header;
        uint32_t seq;
        uint32_t count;
    } msg;
    bzero(&msg, sizeof(msg));
    msg.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.header.msgh_size = sizeof(msg);
    msg.header.msgh_remote_port = p;
    msg.header.msgh_id = opd2515_duo::kDuoNotifyMsgId;
    msg.seq = seq;
    msg.count = count;
    (void)mach_msg_send_from_kernel_with_options(&msg.header, sizeof(msg), MACH64_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
}

IOReturn Opd2515DuoBarUserClient::registerNotificationPort(mach_port_t port, UInt32, io_user_reference_t) {
    if (!service) return kIOReturnNotAttached;
    IOLockLock(service->lock);
    mach_port_t old = notifyPort;
    notifyPort = port;
    IOLockUnlock(service->lock);
    if (old != MACH_PORT_NULL) releaseNotificationPort(old);
    return kIOReturnSuccess;
}

IOReturn Opd2515DuoBarUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!service || !memory) return kIOReturnNotAttached;
    if (options) *options = 0;
    if (type == opd2515_duo::kDuoMemPixels && staging) {
        staging->retain();
        *memory = staging;
        return kIOReturnSuccess;
    }
    if (type == opd2515_duo::kDuoMemTouchRing && touchRingBuf) {
        if (!options) return kIOReturnBadArgument;
        *options = kIOMapReadOnly;
        touchRingBuf->retain();
        *memory = touchRingBuf;
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

IOReturn Opd2515DuoBarUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                 IOExternalMethodDispatch *, OSObject *, void *) {
    if (!service || !a) return kIOReturnNotAttached;
    switch (selector) {
    case opd2515_duo::kDuoSelGetInfo:
        if (a->scalarOutputCount < 6) return kIOReturnBadArgument;
        a->scalarOutput[0] = service->barPx;
        a->scalarOutput[1] = opd2515_duo::kPanelFullW;
        a->scalarOutput[2] = opd2515_duo::kPanelFullH;
        a->scalarOutput[3] = opd2515_duo::kDuoPixelStride;
        a->scalarOutput[4] = 0u;
        a->scalarOutput[5] = opd2515_duo::kDuoBufSlotBytes;
        a->scalarOutputCount = 6;
        return kIOReturnSuccess;

    case opd2515_duo::kDuoSelPresent: {
        if (a->scalarInputCount < 2) return kIOReturnBadArgument;
        IOLockLock(service->lock);
        IOReturn rc = kIOReturnNotPermitted;
        if (!closed && opd2515_duo::canPresent(a->scalarInput[0], a->scalarInput[1], service->activeClient == this)) {
            rc = service->presentLocked(this, static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1] != 0);
        }
        IOLockUnlock(service->lock);
        if (a->scalarOutputCount >= 3) {
            uint32_t st[6] = {};
            opd2515_dpu_duo_get_stats(st);
            a->scalarOutput[0] = st[0];
            a->scalarOutput[1] = st[1];
            a->scalarOutput[2] = st[2];
            a->scalarOutputCount = 3;
        }
        return rc;
    }

    case opd2515_duo::kDuoSelLayoutReady: {
        IOLockLock(service->lock);
        IOReturn rc = kIOReturnNotAttached;
        if (!closed && service->activeClient == this && opd2515_dpu_duo_active()) {
            rc = opd2515_dpu_duo_buffer_ready() ? kIOReturnSuccess : kIOReturnBusy;
        }
        IOLockUnlock(service->lock);
        return rc;
    }

    case opd2515_duo::kDuoSelReadTouch: {
        if (a->scalarInputCount != 1 || a->scalarOutputCount < 6) return kIOReturnBadArgument;
        const uint64_t previous = a->scalarInput[0];
        opd2515_duo::DuoBarTouchFrame frame = {};
        IOLockLock(service->lock);
        const bool valid = !closed && (service->activeClient != this || opd2515_dpu_duo_active());
        const bool available = valid && opd2515_duo::nextTouch(*touchRing, previous, frame);
        IOLockUnlock(service->lock);
        if (!valid) return kIOReturnNotAttached;
        const auto &contact = frame.contacts[0];
        a->scalarOutput[0] = available ? frame.seq : previous;
        a->scalarOutput[1] = frame.count;
        a->scalarOutput[2] = static_cast<uint32_t>(contact.id);
        a->scalarOutput[3] = static_cast<uint32_t>(contact.px);
        a->scalarOutput[4] = static_cast<uint32_t>(contact.py);
        a->scalarOutput[5] = contact.reserved;
        if (a->scalarOutputCount >= 7) {
            a->scalarOutput[6] = frame.timestampUs;
            a->scalarOutputCount = 7;
        } else {
            a->scalarOutputCount = 6;
        }
        return kIOReturnSuccess;
    }
    case opd2515_duo::kDuoSelGetStats: {
        if (a->scalarOutputCount < 6) return kIOReturnBadArgument;
        uint32_t st[6] = {};
        opd2515_dpu_duo_get_stats(st);
        const uint32_t tseq = touchRing
            ? __atomic_load_n(&touchRing->writeSeq, __ATOMIC_ACQUIRE) : 0u;
        a->scalarOutput[0] = st[0]; // hwActive
        a->scalarOutput[1] = st[1]; // flips
        a->scalarOutput[2] = st[2]; // faults
        a->scalarOutput[3] = tseq;  // touchSeq
        a->scalarOutput[4] = st[4]; // lm0PipeSel
        a->scalarOutput[5] = st[5]; // ctl0FetchAct
        a->scalarOutputCount = 6;
        return kIOReturnSuccess;
    }

    default:
        return kIOReturnUnsupported;
    }
}

namespace {

static bool publishDuoService(IOService *resources, uint32_t barPx) {
    auto *svc = new Opd2515DuoBarService;
    if (!svc) return false;
    if (!svc->initDuo(barPx) || !svc->attach(resources)) {
        svc->release();
        return false;
    }
    if (!svc->start(resources)) {
        svc->detach(resources);
        svc->release();
        return false;
    }
    __atomic_store_n(&gDuoSvc, svc, __ATOMIC_RELEASE);
    return true;
}

void duoServiceAttachWorker(void *, wait_result_t) {
    struct AttachGuard {
        ~AttachGuard() {
            if (!__atomic_load_n(&gDuoSvc, __ATOMIC_ACQUIRE) && __atomic_load_n(&gDuoSvcStarted, __ATOMIC_RELAXED) == 1u) {
                __atomic_store_n(&gDuoSvcStarted, 0u, __ATOMIC_RELEASE);
                sm8845_usbcon_printf("[duobar] service publication failed\r\n");
            }
        }
    } guard;
    thread_set_thread_name(current_thread(), "opd2515-duobar");
    const uint32_t barPx = opd2515_dpu_duo_bar_px();
    if (barPx == 0u) return;

    IOService *resources = nullptr;
    for (uint32_t i = 0u; i < 40u; ++i) {
        resources = IOService::getResourceService();
        if (resources) break;
        IOSleep(100);
    }
    if (!resources) return;

    if (!gClassesRegistered) {
        void *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!mod) return;
        __GLOBAL__sub_I_Opd2515DuoBarService_cpp();
        if (OSMetaClass::postModLoad(mod)) {
            // Class constructors must never run twice, even on registration failure.
            sm8845_usbcon_printf("[duobar] metaclass registration failed\r\n");
            __atomic_store_n(&gDuoSvcStarted, 2u, __ATOMIC_RELEASE);
            return;
        }
        gClassesRegistered = true;
    }
    for (unsigned attempt = 0; !publishDuoService(resources, barPx); ++attempt) {
        if (attempt == 3u) return;
        IOSleep(250u << attempt);
    }
    sm8845_usbcon_printf("[duobar] Opd2515DuoBarService PUBLISHED (bar=%upx, 2x1MiB pixels + 4KiB touch ring)\r\n", barPx);
}

} // namespace

extern "C" {

void opd2515_duobar_service_start(void) {
    if (opd2515_dpu_duo_bar_px() == 0u) return;
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&gDuoSvcStarted, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(duoServiceAttachWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gDuoSvcStarted, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[duobar] cannot start worker\r\n");
    }
}

void opd2515_duobar_cancel_touch(void) {
    Opd2515DuoBarService *svc = __atomic_load_n(&gDuoSvc, __ATOMIC_ACQUIRE);
    if (!svc) return;
    svc->cancelTouch();
}

void opd2515_duobar_push_touch(uint32_t count, const int32_t *xs, const int32_t *ys,
                               const int32_t *ids, uint64_t timestampUs) {
    Opd2515DuoBarService *svc = __atomic_load_n(&gDuoSvc, __ATOMIC_ACQUIRE);
    if (!svc) return;
    svc->pushTouch(count, xs, ys, ids, timestampUs);
}

} // extern "C"
