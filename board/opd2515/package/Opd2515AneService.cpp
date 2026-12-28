// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 Apple Neural Engine compatibility: the Apple-facing classes,
// event and callback layouts are adapted from sqlsec/Snapdragon-Hackintosh
// eaa3489, tools/stage1-kc/native-cdsp/X1ECdspService.cpp.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
// See tools/tablet/OPDNativeNPU/LICENSE.sqlsec.
//
// No DSP ownership or user DMA mapping here. One administrator processes
// requests on a separate connection while opd-npud owns Opd2515Npu.
#include "Opd2515AneService.h"
#include "Opd2515AneEnvelope.h"
#include "Opd2515AneIdentity.h"
#include "Opd2515NpuReserve.h"

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/proc_private.h>
#include <sys/systm.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void opd_ane_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515AneService.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

// Same task-scoped lookup and descriptor as AGX. The target addresses are
// from the IOSurface symbol table of the board's pinned 26C5035r collection.
OSObject *aneRoot() __asm("__ZN13IOSurfaceRoot4rootEv");
OSObject *aneLookup(OSObject *, unsigned, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
IOMemoryDescriptor *aneMemory(OSObject *, IOService *) __asm("__ZN9IOSurface19getMemoryDescriptorEP9IOService");
uint64_t aneSize(const OSObject *) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint64_t aneOffset(const OSObject *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
OSObject *aneEvent(task_t, uint32_t) __asm("__ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj");
uint64_t aneValue(const OSObject *) __asm("__ZNK20IOSurfaceSharedEvent17getCompletedValueEv");
void aneSignal(OSObject *, uint64_t) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");

using namespace opd_ane;
namespace {

enum Reason {
    Denied, NoWorker, Invalid, Busy, SurfaceDenied, EventError, Expired, Cancelled,
    Stale, BadReply, BadTransfer, CopyFailed, AsyncFailed, Unsupported, PublishFailed, RestoreFailed,
    BadEnvelope, BadRange, ReadFailed, InvalidOwner, BadTable, InvalidImage, MetadataFailed, WriteFailed, Reasons
};
struct LaunchResources {
    using State = ProviderSignals::State;
    IOService *registry = IOService::getResourceService();
    State read(unsigned i) const {
        if (!registry) return State::Other;
        auto *v = registry->copyProperty(ProviderSignals::key(i));
        State result = !v ? State::Absent : v == kOSBooleanTrue ? State::On :
                       v == kOSBooleanFalse ? State::Off : State::Other;
        OSSafeReleaseNULL(v);
        return result;
    }
    void write(unsigned i, State value) {
        auto key = ProviderSignals::key(i);
        if (value == State::Absent) registry->removeProperty(key);
        else IOService::publishResource(key, value == State::On ? kOSBooleanTrue : kOSBooleanFalse);
    }
};

struct Counts {
    uint32_t opens, sent, dequeued, done, reads, writes, waits, signals;
    uint32_t providerStarts, providerStops, calls[8], asynchronous, earlyOpens;
    uint32_t errors[Reasons];
};
Counts stats;
void add(uint32_t &v) { __atomic_add_fetch(&v, 1u, __ATOMIC_RELAXED); }
uint32_t count(const uint32_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
IOReturn reject(Reason reason, IOReturn kr) {
    auto n = __atomic_add_fetch(&stats.errors[reason], 1u, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1)))
        IOLog("opd-ane: pid=%d reject=%u kr=%#x n=%u\n", proc_selfpid(), unsigned(reason), kr, n);
    return kr;
}

// PID alone may be reused. Match the version of the live process at the
// point of each submission, including both stages of a program creation.
uint32_t pidVersion(uint32_t pid) {
    if (!pid || pid > INT32_MAX) return 0;
    proc_t process = pid == static_cast<uint32_t>(proc_selfpid()) ? proc_self() : proc_find(static_cast<int>(pid));
    if (!process) return 0;
    const auto version = static_cast<uint32_t>(proc_pidversion(process));
    proc_rele(process);
    return version;
}

struct Packet {
    X1ECdspAneReq req;
    X1ECdspAneResp resp;
    uint32_t scalarCap;
    uint64_t until;
    NativeEnvelope native;
    Surfaces surfaces;
    OSObject *retained[MaxSurfaces];
    OSObject *signals[MaxEvents];
    uint64_t targets[MaxEvents];
    uint32_t signalCount;

    IOReturn bindProgram() {
        NativeSource src{};
        const auto error = native.decode(req, scalarCap, src, [](uint64_t va, void *p, size_t len) {
            return !copyin(va, p, len);
        });
        switch (error) {
            case NativeEnvelope::Error::Shape: return reject(BadEnvelope, kIOReturnBadArgument);
            case NativeEnvelope::Error::Range: return reject(BadRange, kIOReturnBadArgument);
            case NativeEnvelope::Error::Read:  return reject(ReadFailed, kIOReturnVMError);
            case NativeEnvelope::Error::Owner: return reject(InvalidOwner, kIOReturnBadArgument);
            case NativeEnvelope::Error::Table: return reject(BadTable, kIOReturnBadArgument);
            case NativeEnvelope::Error::None: break;
        }
        NativeCreate create{};
        create.ownerPid = src.ownerPid;
        create.ownerVersion = pidVersion(src.ownerPid);
        if (!create.ownerVersion) return reject(InvalidOwner, kIOReturnNotFound);
        create.handle = native.handle;
        if (!nativeIdentity(src.bytes, create.identity, [&](uint64_t offset, void *dst, size_t len) {
                return src.contains(offset, len) && mach_absolute_time() < until &&
                       !copyin(src.program + offset, dst, len);
            })) return reject(InvalidImage, kIOReturnUnsupported);
        native.pack(req, create);
        return kIOReturnSuccess;
    }

    IOReturn prepare(task_t task, IOLock *lock, const Queue &queue, unsigned slot) {
        if (!surfaces.parse(req)) return reject(Invalid, kIOReturnBadArgument);
        if (!surfaces.count) return kIOReturnSuccess;
        auto *root = aneRoot();
        for (unsigned i = 0; i < surfaces.count; ++i) {
            retained[i] = root ? aneLookup(root, surfaces.ids[i], task) : nullptr;
            if (!retained[i]) return reject(SurfaceDenied, kIOReturnNotPrivileged);
        }
        if (req.structInSz < 0xc38) return kIOReturnSuccess;
        uint64_t address = u64(req.structIn + 0xc30);
        if (!address) return kIOReturnSuccess;
        // Resolve names in the submitting task before queueing. Never let the
        // agent dereference an event pointer or signal a recycled port name.
        bzero(req.structIn + 0xc30, sizeof(address));
        uint32_t counts[2];
        if (copyin(address, counts, sizeof(counts))) return reject(EventError, kIOReturnVMError);
        if (!eventsFit(address, counts[0], counts[1])) return reject(EventError, kIOReturnBadArgument);
        for (unsigned i = 0; i < counts[0] + counts[1]; ++i) {
            const bool wait = i < counts[0];
            const unsigned idx = wait ? i : MaxEvents + i - counts[0];
            struct { uint32_t port, reserved; uint64_t value; } entry;
            if (copyin(address + 8 + idx * EventStride, &entry, sizeof(entry)))
                return reject(EventError, kIOReturnVMError);
            auto *obj = aneEvent(task, entry.port);
            if (!obj) return reject(EventError, kIOReturnBadArgument);
            if (!wait) {
                targets[signalCount] = entry.value;
                signals[signalCount++] = obj;
                continue;
            }
            add(stats.waits);
            // IOSurface has its own lock. Sample it outside our queue
            // lock, then check cancellation and sleep on the same event
            // that cancel() wakes. A lost signal costs at most one tick.
            Queue::EventStep step;
            do {
                const uint64_t completed = aneValue(obj);
                IOLockLock(lock);
                step = queue.eventStep(slot, mach_absolute_time(), until, completed, entry.value);
                if (step == Queue::Poll) {
                    uint64_t tick;
                    clock_interval_to_deadline(1, kMillisecondScale, &tick);
                    if (IOLockSleepDeadline(lock, this, tick < until ? tick : until,
                                            THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED)
                        step = Queue::Interrupted;
                }
                IOLockUnlock(lock);
            } while (step == Queue::Poll);
            obj->release();
            if (step == Queue::Interrupted) return reject(Cancelled, kIOReturnAborted);
            if (step == Queue::Expired) return reject(Expired, kIOReturnTimeout);
        }
        return kIOReturnSuccess;
    }

    void retire() {
        if (native.metadata) IOFreeData(native.metadata, native.tableBytes);
        for (unsigned i = 0; i < surfaces.count; ++i) OSSafeReleaseNULL(retained[i]);
        for (unsigned i = 0; i < signalCount; ++i) OSSafeReleaseNULL(signals[i]);
        bzero(this, sizeof(*this));
    }
};

struct Bridge {
    IOLock *lock;
    IOUserClient *worker;
    // No queue lock during IOKit notifications. Keep the lease reserved
    // until the previous provider has restored both resource properties.
    bool retiring, provider;
    IOUserClient *callers[Slots];
    Queue queue;
    Packet *packets;
    bool sleeping;

    void cancel(IOUserClient *caller = nullptr) {
        for (unsigned i = 0; i < Slots; ++i) {
            if ((!caller || callers[i] == caller) && queue.abort(i))
                IOLockWakeup(lock, &packets[i], false);
        }
        IOLockWakeup(lock, &queue, false);
    }
};
Bridge *state;
Bridge *bridge() { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }

bool entitled(task_t task, const char *name) {
    auto *value = IOUserClient::copyClientEntitlement(task, name);
    const bool ok = value == kOSBooleanTrue;
    OSSafeReleaseNULL(value);
    return ok;
}

bool admin(task_t task) {
    return IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}

// The provider can only submit a complete metadata table for a currently
// dequeued stage-3 ticket. Never copy to another task from this thread.
// A concurrent timeout, completion or disconnect invalidates the ticket
// before the copy can be installed, including after a slot is recycled.
IOReturn installMetadata(IOUserClient *worker, const OpdAneTransferIn &in, OpdAneTransferOut &out) {
    if (!nativeMetadataTransfer(in)) return reject(BadTransfer, kIOReturnBadArgument);
    auto &b = *bridge();
    auto eligible = [&]() -> Packet * {
        const unsigned i = b.worker == worker && b.provider ? b.queue.find(in.reqId) : NoSlot;
        if (i == NoSlot) return nullptr;
        Packet &p = b.packets[i];
        return p.native.wantsMetadata() && p.native.tableBytes == in.len &&
               mach_absolute_time() < p.until ? &p : nullptr;
    };
    IOLockLock(b.lock);
    const bool live = eligible() != nullptr;
    IOLockUnlock(b.lock);
    if (!live) return reject(Stale, kIOReturnNotFound);
    auto *bytes = static_cast<uint8_t *>(IOMallocData(in.len));
    if (!bytes) return reject(MetadataFailed, kIOReturnNoMemory);
    IOReturn rc = kIOReturnSuccess;
    if (copyin(in.userVa, bytes, in.len)) rc = kIOReturnVMError;
    else if (!validNativeMetadata(bytes, in.len)) rc = kIOReturnBadArgument;
    else {
        IOLockLock(b.lock);
        if (Packet *p = eligible()) {
            p->native.metadata = bytes;
            out = {in.len, in.len};
        } else rc = kIOReturnAborted;
        IOLockUnlock(b.lock);
    }
    if (rc) {
        IOFreeData(bytes, in.len);
        return reject(MetadataFailed, rc);
    }
    return kIOReturnSuccess;
}

// Copy between wired pages and a bounded scratch buffer while the exact
// request is still in flight. User faults and IOSurface calls are never
// serviced with the queue lock held. Expired requests cannot write back.
IOReturn transfer(IOUserClient *worker, const OpdAneTransferIn &in, OpdAneTransferOut &out) {
    if (in.op == NativeInstallMetadata) return installMetadata(worker, in, out);
    if (!validTransfer(in)) return reject(BadTransfer, kIOReturnBadArgument);
    auto &b = *bridge();
    IOLockLock(b.lock);
    unsigned i = b.worker == worker ? b.queue.find(in.reqId) : NoSlot;
    OSObject *surface = nullptr;
    if (i != NoSlot) {
        Packet &p = b.packets[i];
        const unsigned j = p.surfaces.index(in.surfaceId, in.op);
        if (j != MaxSurfaces && mach_absolute_time() < p.until) {
            surface = p.retained[j];
            surface->retain();
        }
    }
    IOLockUnlock(b.lock);
    if (!surface) return reject(SurfaceDenied, kIOReturnNotPermitted);
    IOMemoryDescriptor *md = aneMemory(surface, nullptr);
    const uint64_t offset = aneOffset(surface);
    const uint64_t allocation = aneSize(surface);
    const uint64_t storage = md ? md->getLength() : 0;
    const uint64_t cap = capacity(offset, allocation, storage);
    if (!in.len && count(stats.asynchronous) == 1) {
        sm8845_usbcon_printf("[ane] view offset=%llu allocation=%llu storage=%llu cap=%llu\r\n",
                             offset, allocation, storage, cap);
    }
    if (!cap || in.len > cap) {
        surface->release();
        return reject(BadTransfer, kIOReturnBadArgument);
    }
    IOReturn rc = kIOReturnSuccess;
    if (in.len) {
        const bool write = in.op == OpdAneWrite;
        constexpr unsigned chunk = 65536;
        md->retain();
        rc = md->prepare();
        if (rc == kIOReturnSuccess) {
            IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
            auto *ptr = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
            auto *scratch = static_cast<uint8_t *>(IOMallocData(chunk));
            if (!scratch || !ptr || capacity(offset, cap, map->getLength()) < in.len) rc = kIOReturnVMError;
            for (uint64_t at = 0; rc == kIOReturnSuccess && at < in.len; at += chunk) {
                const uint64_t len = in.len - at < chunk ? in.len - at : chunk;
                if (write && copyin(in.userVa + at, scratch, len)) {
                    rc = kIOReturnVMError;
                    break;
                }
                IOLockLock(b.lock);
                if (b.worker != worker || !b.queue.live(i, in.reqId, mach_absolute_time(), b.packets[i].until))
                    rc = kIOReturnAborted;
                else if (write) memcpy(ptr + offset + at, scratch, len);
                else memcpy(scratch, ptr + offset + at, len);
                IOLockUnlock(b.lock);
                if (!write && !rc && copyout(scratch, in.userVa + at, len)) rc = kIOReturnVMError;
            }
            if (scratch) IOFreeData(scratch, chunk);
            OSSafeReleaseNULL(map);
            md->complete();
        }
        md->release();
        if (!rc) add(write ? stats.writes : stats.reads);
    }
    surface->release();
    if (rc) return reject(CopyFailed, rc);
    out = {in.len, cap};
    return kIOReturnSuccess;
}
} // namespace

class Opd2515AneBridge : public IOService {
    OSDeclareDefaultStructors(Opd2515AneBridge)
};
OSDefineMetaClassAndStructors(Opd2515AneBridge, IOService)

class Opd2515AneWorker : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515AneWorker)
    task_t task_ = nullptr;
    int pid_ = 0;
    bool provider_ = false;
    ProviderSignals signals_{};
    void disconnect() {
        auto &b = *bridge();
        IOLockLock(b.lock);
        if (b.worker != this) {
            IOLockUnlock(b.lock);
            return;
        }
        b.worker = nullptr;
        b.provider = false;
        b.retiring = provider_;
        b.cancel();
        IOLockUnlock(b.lock);
        if (provider_) {
            LaunchResources io;
            const bool started = signals_.owned == 2;
            if (!signals_.restore(io)) reject(RestoreFailed, kIOReturnError);
            if (started) add(stats.providerStops);
            IOLockLock(b.lock);
            b.retiring = false;
            IOLockUnlock(b.lock);
        }
    }

    IOReturn readTicket(const X1ECdspAneDequeueIn &in, X1ECdspAneReq &out) {
        if (!in.timeoutMs || in.timeoutMs > 5000 || in.reserved)
            return reject(Invalid, kIOReturnBadArgument);
        uint64_t until;
        clock_interval_to_deadline(in.timeoutMs, kMillisecondScale, &until);
        auto &b = *bridge();
        IOLockLock(b.lock);
        IOReturn rc = kIOReturnAborted;
        while (b.worker == this) {
            if (provider_ && b.queue.takeClose(out)) {
                rc = kIOReturnSuccess;
                break;
            }
            const unsigned i = b.queue.take();
            if (i != NoSlot) {
                out = b.packets[i].req;
                add(stats.dequeued);
                rc = kIOReturnSuccess;
                break;
            }
            if (mach_absolute_time() >= until) {
                rc = kIOReturnTimeout;
                break;
            }
            if (IOLockSleepDeadline(b.lock, &b.queue, until, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED)
                break;
        }
        IOLockUnlock(b.lock);
        return rc;
    }

    IOReturn complete(const X1ECdspAneResp &in) {
        auto &b = *bridge();
        IOLockLock(b.lock);
        const unsigned i = b.worker == this ? b.queue.find(in.reqId) : NoSlot;
        if (i == NoSlot) {
            IOLockUnlock(b.lock);
            return reject(Stale, kIOReturnNotFound);
        }
        Packet &p = b.packets[i];
        const bool valid = validResponse(in, p.req, p.scalarCap) && p.native.accepts(in) &&
                           mach_absolute_time() < p.until;
        Queue::Delivery ack{};
        const bool needsAck = valid && needsDelivery(in, p.native.output);
        const auto until = p.until;
        auto &entry = b.queue.entries[i];
        if (valid) {
            if (needsAck) entry.delivery = &ack;
            if (entry.registration) entry.registration->update(p.req, in.kr);
            p.resp = in;
            b.queue.finish(i);
            add(stats.done);
        } else {
            b.queue.abort(i);
        }
        IOLockWakeup(b.lock, &p, false);
        // A successful worker reply is not proof of client delivery.
        if (needsAck) {
            while (!ack.done && mach_absolute_time() < until) {
                if (IOLockSleepDeadline(b.lock, &ack, until, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED)
                    break;
            }
            if (!ack.done) b.queue.acknowledge(i, false);
            if (!ack.ok) {
                IOLockUnlock(b.lock);
                return kIOReturnAborted;
            }
        }
        IOLockUnlock(b.lock);
        return valid ? kIOReturnSuccess : reject(BadReply, kIOReturnBadArgument);
    }

public:
    bool initWithTask(task_t task, void *securityID, UInt32 type) override {
        if (!task || type > OpdAneWorkerProvider || task != current_task() || !admin(task)) {
            reject(Denied, kIOReturnNotPrivileged);
            return false;
        }
        if (!IOUserClient::initWithTask(task, securityID, type)) return false;
        task_ = task;
        pid_ = proc_selfpid();
        provider_ = type == OpdAneWorkerProvider;
        // The queue lock serializes dispatch, not the entire blocking dequeue.
        setProperty("IOUserClientDefaultLocking", kOSBooleanTrue);
        setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", kOSBooleanFalse);
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(Opd2515AneBridge, provider) || !IOUserClient::start(provider)) return false;
        auto &b = *bridge();
        IOLockLock(b.lock);
        const bool available = !b.worker && !b.retiring && (!provider_ || !b.sleeping);
        if (available) {
            b.worker = this;
            b.provider = provider_;
        }
        IOLockUnlock(b.lock);
        if (!available) {
            reject(Busy, kIOReturnExclusiveAccess);
            return false;
        }
        if (provider_) {
            LaunchResources io;
            if (!signals_.publish(io)) {
                reject(PublishFailed, kIOReturnNotReady);
                disconnect();
                return false;
            }
            add(stats.providerStarts);
        }
        return true;
    }
    IOReturn clientClose() override {
        disconnect();
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        disconnect();
        IOUserClient::stop(provider);
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (current_task() != task_ || proc_selfpid() != pid_ || !admin(task_))
            return reject(Denied, kIOReturnNotPrivileged);
        if (!a || a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount ||
            a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput)
            return reject(Invalid, kIOReturnBadArgument);
        const auto in = a->structureInputSize;
        const auto out = a->structureOutputSize;
        if (selector == X1ECdspMethodAneDequeue && in == sizeof(X1ECdspAneDequeueIn) &&
            out == sizeof(X1ECdspAneReq) && a->structureOutput)
            return readTicket(*static_cast<const X1ECdspAneDequeueIn *>(a->structureInput),
                           *static_cast<X1ECdspAneReq *>(a->structureOutput));
        if (selector == X1ECdspMethodAneComplete && in == sizeof(X1ECdspAneResp) && !out)
            return complete(*static_cast<const X1ECdspAneResp *>(a->structureInput));
        if (selector == OpdAneTransfer && in == sizeof(OpdAneTransferIn) &&
            out == sizeof(OpdAneTransferOut) && a->structureOutput)
            return transfer(this, *static_cast<const OpdAneTransferIn *>(a->structureInput),
                            *static_cast<OpdAneTransferOut *>(a->structureOutput));
        return reject(Invalid, kIOReturnBadArgument);
    }
};
OSDefineMetaClassAndStructors(Opd2515AneWorker, IOUserClient)

class H11ANEInUserClient : public IOUserClient {
    OSDeclareDefaultStructors(H11ANEInUserClient)
    task_t task_ = nullptr;
    int pid_ = 0;
    uint32_t type_ = 0, controller_ = 0;
    bool closed_ = false, trustedControl_ = false;
    FrameTarget frame_{};

    void cancelCalls() {
        Bridge &b = *bridge();
        IOLockLock(b.lock);
        if (!closed_ && controller_) b.queue.closeController(controller_);
        closed_ = true;
        b.cancel(this);
        IOLockUnlock(b.lock);
    }

    IOReturn deliver(IOExternalMethodArguments &a, Packet &p, FrameTarget target) {
        auto &r = p.resp;
        if (r.kr != kIOReturnSuccess) return r.kr;
        if (p.native.output) {
            a.scalarOutputCount = a.structureOutputSize = 0;
            if (!p.native.store(r, [](uint64_t va, const void *data, size_t bytes) {
                    return !copyout(data, va, bytes);
                })) return reject(WriteFailed, kIOReturnVMError);
            return kIOReturnSuccess;
        }
        if (r.scalarOutCnt) memcpy(a.scalarOutput, r.scalarOut, r.scalarOutCnt * sizeof(uint64_t));
        if (r.structOutSz) memcpy(a.structureOutput, r.structOut, r.structOutSz);
        a.scalarOutputCount = r.scalarOutCnt;
        a.structureOutputSize = r.structOutSz;
        for (unsigned i = 0; i < p.signalCount; ++i) {
            aneSignal(p.signals[i], p.targets[i]);
            add(stats.signals);
        }
        if (r.sendAsync) {
            OSAsyncReference64 ref{};
            memcpy(ref, a.asyncReference, a.asyncReferenceCount * sizeof(*ref));
            if (target.function) {
                ref[kIOAsyncCalloutFuncIndex] = target.function;
                ref[kIOAsyncCalloutRefconIndex] = target.context;
            }
            const auto rc = sendAsyncResult64WithOptions(ref, r.asyncStatus,
                reinterpret_cast<io_user_reference_t *>(r.asyncRefs), r.asyncRefCnt, kIOUserNotifyOptionCanDrop);
            if (rc) return reject(AsyncFailed, rc);
        }
        // Errors return the wake right to MIG. A successful method owns it.
        if (p.req.isAsync) releaseAsyncReference64(a.asyncReference);
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t task, void *securityID, UInt32 type) override {
        if (!task || task != current_task() ||
            !(entitled(task, "com.apple.aned.private.allow") ||
              entitled(task, "com.apple.ane.iokit-user-access") || admin(task))) {
            reject(Denied, kIOReturnNotPrivileged);
            return false;
        }
        if (!IOUserClient::initWithTask(task, securityID, type)) return false;
        task_ = task;
        pid_ = proc_selfpid();
        type_ = type;
        trustedControl_ = type == NativeControl && entitled(task, "com.apple.ane.iokit-user-access") &&
                          entitled(task, "com.apple.private.ANEStorageMaintainer.allow");
        setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
        add(stats.opens);
        return true;
    }
    IOReturn clientClose() override {
        cancelCalls();
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        cancelCalls();
        IOUserClient::stop(provider);
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (current_task() != task_ || proc_selfpid() != pid_) return reject(Denied, kIOReturnNotPrivileged);
        if (selector > 7) return reject(Unsupported, kIOReturnUnsupported);
        add(stats.calls[selector]);
        if (a && a->asyncWakePort) add(stats.asynchronous);
        if (!a || a->structureInputDescriptor || a->structureOutputDescriptor ||
            a->structureInputSize > X1E_ANE_MAX_STRUCT || a->structureOutputSize > X1E_ANE_MAX_STRUCT ||
            a->scalarInputCount > 16 || a->scalarOutputCount > 16 ||
            (a->scalarInputCount && !a->scalarInput) || (a->scalarOutputCount && !a->scalarOutput) ||
            (a->structureInputSize && !a->structureInput) || (a->structureOutputSize && !a->structureOutput) ||
            (a->asyncWakePort && (!a->asyncReference || !a->asyncReferenceCount ||
                                  a->asyncReferenceCount > kOSAsyncRef64Count)))
            return reject(Invalid, kIOReturnBadArgument);

        uint64_t until;
        clock_interval_to_deadline(RequestMs, kMillisecondScale, &until);
        auto &b = *bridge();
        IOLockLock(b.lock);
        if (!b.worker && !b.sleeping && !closed_ && !a->asyncWakePort &&
            !a->scalarInputCount && !a->scalarOutputCount &&
            earlyControl(trustedControl_, selector, a->structureInput, a->structureInputSize,
                         a->structureOutput, a->structureOutputSize)) {
            if (selector == 0) add(stats.earlyOpens);
            if (selector == 1) frame_ = {};
            IOLockUnlock(b.lock);
            return kIOReturnSuccess;
        }
        if (!b.worker || b.sleeping || closed_) {
            IOLockUnlock(b.lock);
            return reject(NoWorker, kIOReturnNotReady);
        }
        const bool provider = b.provider;
        const bool asynchronous = a->asyncWakePort != MACH_PORT_NULL;
        const bool control = provider && trustedControl_;
        if (!permittedCall(provider, type_, trustedControl_, selector, asynchronous)) {
            IOLockUnlock(b.lock);
            return reject(Denied, kIOReturnNotPrivileged);
        }
        if (selector == 7 && (a->scalarInputCount || a->scalarOutputCount || a->structureInputSize ||
                              a->structureOutputSize != 128)) {
            IOLockUnlock(b.lock);
            return reject(Invalid, kIOReturnBadArgument);
        }
        if (control && !controller_ && !(controller_ = b.queue.controller(pid_))) {
            IOLockUnlock(b.lock);
            return reject(Busy, kIOReturnNoResources);
        }
        const unsigned i = b.queue.reserve(frame_, &frame_);
        if (i == NoSlot) {
            IOLockUnlock(b.lock);
            return reject(Busy, kIOReturnNoResources);
        }
        b.callers[i] = this;
        IOLockUnlock(b.lock);

        auto &p = b.packets[i];
        auto &req = p.req;
        req.pid = static_cast<uint32_t>(pid_);
        req.ucType = type_;
        req.selector = selector;
        req.isAsync = asynchronous;
        if (provider) req.reserved = control ? controller_ : pidVersion(req.pid);
        req.scalarInCnt = a->scalarInputCount;
        req.structInSz = a->structureInputSize;
        req.structOutCap = a->structureOutputSize;
        p.scalarCap = a->scalarOutputCount;
        if (req.scalarInCnt) memcpy(req.scalarIn, a->scalarInput, sizeof(uint64_t) * req.scalarInCnt);
        if (req.structInSz) memcpy(req.structIn, a->structureInput, req.structInSz);

        p.until = until;
        IOReturn rc;
        if (provider && !req.reserved) rc = reject(InvalidOwner, kIOReturnNotFound);
        else if (control && (selector == 2 || selector == 3)) rc = p.bindProgram();
        else rc = p.prepare(task_, b.lock, b.queue, i);
        if (!rc) {
            IOLockLock(b.lock);
            if (mach_absolute_time() >= until) rc = kIOReturnTimeout;
            else if (!(req.reqId = b.queue.submit(i))) rc = kIOReturnAborted;
            if (!rc) {
                add(stats.sent);
                IOLockWakeup(b.lock, &b.queue, true);
                while (b.queue.active(i)) {
                    const auto w = IOLockSleepDeadline(b.lock, &p, until, THREAD_INTERRUPTIBLE);
                    if (b.queue.active(i) && (w == THREAD_INTERRUPTED || mach_absolute_time() >= until)) {
                        b.queue.abort(i);
                        rc = w == THREAD_INTERRUPTED ? kIOReturnAborted : kIOReturnTimeout;
                    }
                }
                if (!rc && b.queue.entries[i].stage != Queue::Done) rc = kIOReturnAborted;
            }
            const auto target = b.queue.entries[i].target;
            IOLockUnlock(b.lock);
            if (!rc) {
                rc = deliver(*a, p, target);
                if (needsDelivery(p.resp, p.native.output)) {
                    IOLockLock(b.lock);
                    auto *ack = b.queue.acknowledge(i, !rc);
                    if (ack) IOLockWakeup(b.lock, ack, false);
                    // Once the async wake right has been consumed a late ACK
                    // must not hand it back to MIG by returning an error.
                    else if (!rc && !p.resp.sendAsync) rc = kIOReturnAborted;
                    IOLockUnlock(b.lock);
                }
            } else reject(rc == kIOReturnAborted ? Cancelled : Expired, rc);
        }
        p.retire();
        IOLockLock(b.lock);
        b.callers[i] = nullptr;
        b.queue.release(i);
        IOLockUnlock(b.lock);
        return rc;
    }
};
OSDefineMetaClassAndStructors(H11ANEInUserClient, IOUserClient)

class H11ANEInDirectPathClient : public H11ANEInUserClient {
    OSDeclareDefaultStructors(H11ANEInDirectPathClient)
};
OSDefineMetaClassAndStructors(H11ANEInDirectPathClient, H11ANEInUserClient)

static IOReturn openAneClient(IOService *service, task_t task, void *securityID, UInt32 type,
                              OSDictionary *properties, IOUserClient **out) {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    IOUserClient *client = type == 1 ? OSTypeAlloc(H11ANEInDirectPathClient) : OSTypeAlloc(H11ANEInUserClient);
    if (!client) return kIOReturnNoMemory;
    bool attached = false;
    if (client->initWithTask(task, securityID, type, properties) &&
        (attached = client->attach(service)) && client->start(service)) {
        *out = client;
        return kIOReturnSuccess;
    }
    if (attached) client->detach(service);
    client->release();
    return kIOReturnNotPermitted;
}

class ANEDriver : public IOService {
    OSDeclareDefaultStructors(ANEDriver)
public:
    using IOService::newUserClient;
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
                          IOUserClient **out) override {
        return openAneClient(this, task, securityID, type, properties, out);
    }
};
OSDefineMetaClassAndStructors(ANEDriver, IOService)

class H11ANEIn : public IOService {
    OSDeclareDefaultStructors(H11ANEIn)
public:
    using IOService::newUserClient;
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type, OSDictionary *properties,
                          IOUserClient **out) override {
        return openAneClient(this, task, securityID, type, properties, out);
    }
};
OSDefineMetaClassAndStructors(H11ANEIn, IOService)

void opd_ane_publish(IOService *parent) {
    unsigned enabled = 0;
    if (!opd_npu_boot_enabled() || !PE_parse_boot_argn("opd-ane", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    auto *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        sm8845_usbcon_printf("[ane] preModLoad failed\r\n");
        return;
    }
    opd_ane_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        sm8845_usbcon_printf("[ane] postModLoad failed\r\n");
        return;
    }
    auto *b = IONewZero(Bridge, 1);
    if (b) {
        b->lock = IOLockAlloc();
        b->packets = IONewZero(Packet, Slots);
    }
    auto *props = OSDictionary::withCapacity(2);
    OSNumber *devices = OSNumber::withNumber(1ULL, 32);
    OSNumber *cores = OSNumber::withNumber(16ULL, 32);
    IOService *nodes[] = {OSTypeAlloc(Opd2515AneBridge), OSTypeAlloc(ANEDriver), OSTypeAlloc(H11ANEIn)};
    const char *names[] = {OPD_ANE_SERVICE, "ANEDriver", "H11ANEIn"};
    bool ok = b && b->lock && b->packets && props && devices && cores &&
              props->setObject("ANEDevicePropertyNumANEs", devices) &&
              props->setObject("ANEDevicePropertyNumANECores", cores);
    unsigned started = 0;
    for (unsigned i = 0; ok && i < 3; ++i) {
        auto *node = nodes[i];
        ok = node && node->init() && node->attach(parent);
        if (!ok) break;
        ok = node->start(parent);
        if (!ok) {
            node->detach(parent);
            break;
        }
        ++started;
        node->setName(names[i]);
        ok = node->setProperty("IOClass", names[i]) &&
             node->setProperty("IOUserClientClass", i ? "H11ANEInUserClient" : "Opd2515AneWorker");
        if (ok && i) ok = node->setProperty("ANEDeviceID", 0ULL, 32) && node->setProperty("DeviceProperties", props);
    }
    // MobileGestalt searches the device-tree plane recursively for the
    // four-byte ane-type, independently of IOService matching. Advertise
    // the h13 compiler target supported by DetectorCatalog, not an MMIO device.
    if (ok) {
        auto *arm = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        auto *device = nodes[2];
        uint32_t boardType = 0x20;
        device->setName("ane", gIODTPlane);
        // SiriTTS queries HardwarePlatform when HasAppleNeuralEngine
        // becomes true and uses it as a non-null CFString. The generic ADT
        // lacks platform-name; supply the actual SoC before exposing ANE.
        auto *platform = arm ? arm->getParentEntry(gIODTPlane) : nullptr;
        char soc[32] = "sm8845p";
        char kind[] = "ane";
        ok = platform && (platform->getProperty("platform-name") ||
                          platform->setProperty("platform-name", soc, sizeof(soc))) &&
             device->setProperty("device_type", kind, sizeof(kind)) &&
             device->setProperty("ane-type", &boardType, sizeof(boardType)) &&
             device->attachToParent(arm, gIODTPlane);
        OSSafeReleaseNULL(arm);
    }
    if (ok) {
        __atomic_store_n(&state, b, __ATOMIC_RELEASE);
        for (auto *node : nodes) node->registerService();
        sm8845_usbcon_printf("[ane] published " OPD_ANE_SERVICE " ANEDriver H11ANEIn\r\n");
    } else {
        while (started) {
            auto *node = nodes[--started];
            node->stop(parent);
            node->detach(parent);
        }
        if (b) {
            if (b->lock) IOLockFree(b->lock);
            if (b->packets) IODelete(b->packets, Packet, Slots);
            IODelete(b, Bridge, 1);
        }
        sm8845_usbcon_printf("[ane] service publish failed\r\n");
    }
    for (auto *node : nodes) OSSafeReleaseNULL(node);
    OSSafeReleaseNULL(props);
    OSSafeReleaseNULL(devices);
    OSSafeReleaseNULL(cores);
}

void opd_ane_sleep(bool sleeping) {
    auto *b = bridge();
    if (!b) return;
    IOLockLock(b->lock);
    b->sleeping = sleeping;
    if (sleeping) b->cancel();
    IOLockUnlock(b->lock);
}

void opd_ane_status() {
    auto *b = bridge();
    if (!b) return;
    IOLockLock(b->lock);
    const bool online = b->worker != nullptr;
    const bool sleeping = b->sleeping;
    IOLockUnlock(b->lock);
    sm8845_usbcon_printf("[ane] worker=%u sleep=%u open=%u sent=%u taken=%u done=%u read=%u write=%u wait=%u signal=%u\r\n",
                         online, sleeping, count(stats.opens), count(stats.sent), count(stats.dequeued),
                         count(stats.done), count(stats.reads), count(stats.writes), count(stats.waits), count(stats.signals));
    auto &e = stats.errors;
    sm8845_usbcon_printf("[ane] provider=%u stops=%u publisherr=%u restoreerr=%u calls=%u,%u,%u,%u,%u,%u,%u async_calls=%u early_open=%u\r\n",
                         count(stats.providerStarts), count(stats.providerStops), count(e[PublishFailed]), count(e[RestoreFailed]),
                         count(stats.calls[0]), count(stats.calls[1]), count(stats.calls[2]), count(stats.calls[3]),
                         count(stats.calls[4]), count(stats.calls[5]), count(stats.calls[6]), count(stats.asynchronous), count(stats.earlyOpens));
    sm8845_usbcon_printf("[ane] status=%u envelope=%u range=%u src=%u owner=%u table=%u image=%u metadata=%u writeerr=%u\r\n",
                         count(stats.calls[7]), count(e[BadEnvelope]), count(e[BadRange]), count(e[ReadFailed]),
                         count(e[InvalidOwner]), count(e[BadTable]), count(e[InvalidImage]), count(e[MetadataFailed]),
                         count(e[WriteFailed]));
    sm8845_usbcon_printf("[ane] denied=%u offline=%u bad=%u full=%u surface=%u event=%u timeout=%u cancel=%u stale=%u reply=%u transfer=%u copy=%u async=%u unsupported=%u\r\n",
                         count(e[Denied]), count(e[NoWorker]), count(e[Invalid]), count(e[Busy]), count(e[SurfaceDenied]),
                         count(e[EventError]), count(e[Expired]), count(e[Cancelled]), count(e[Stale]), count(e[BadReply]),
                         count(e[BadTransfer]), count(e[CopyFailed]), count(e[AsyncFailed]), count(e[Unsupported]));
}
