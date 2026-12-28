// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 NativeNPU. IOKit owns the User PD and its arena. GLINK remains
// single-threaded on opd2515-rproc, including while the listener is blocked.
#include "Opd2515NpuService.h"
#include "Opd2515AneService.h"
#include "Opd2515NpuPower.h"
#include "Opd2515NpuReserve.h"
#include "Opd2515NpuDma.h"
#include "Opd2515NpuProto.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
uint32_t opd2515_thermal_get_tsens_flat(int16_t out[49], uint32_t maxAgeMs);
void opd_npu_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515NpuService.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

using namespace opd_npu;
class Opd2515NpuUserClient;

bool opd_npu_boot_enabled() {
    unsigned npu = 0;
    return PE_parse_boot_argn("opd-npu", &npu, sizeof(npu)) && npu == 1;
}

namespace {
struct Call {
    RpcMessage msg;
    bool sent, done, waiting;
    uint32_t spinUs;
    int32_t dspRet;
    IOReturn error;
    uint64_t sendTime, irqTime, wakeTime, deadline;
};

// Only the transition to/from a pending call takes this lock. In particular,
// no allocation, DSP wait or SMMU maintenance holds up audio and Wi-Fi.
struct Bus {
    IOLock *lock;
    IOLock *transition;
    Opd2515NpuUserClient *owner;
    Power power;
    Spin spin;
    Call *lanes[LaneCount];
    OpdNpuInfo info;
    uint32_t nextClient;
    uint64_t sequence;
    uint32_t submitted, completed, early, stale, unexpected, timedOut;
    uint32_t badSize, badVersion, badFlags, cancelled;
    bool offline, published;
    OpdNpuDma quarantine;
};
Bus bus = {};
uint64_t lastIrq;

uint32_t micros(uint64_t start, uint64_t end) {
    if (!start || end < start) return 0;
    uint64_t ns;
    absolutetime_to_nanoseconds(end - start, &ns);
    return static_cast<uint32_t>(ns / 1000);
}

void finish(Call &call, IOReturn error) {
    call.error = error;
    __atomic_store_n(&call.done, true, __ATOMIC_RELEASE);
    if (call.waiting) IOLockWakeup(bus.lock, &call, true);
}

void cancel(Lane lane, IOReturn error) {
    Call *call = bus.lanes[lane];
    if (call && !call->done) {
        ++bus.cancelled;
        finish(*call, error);
    }
}

bool transportLive() {
    return bus.info.linked && !bus.offline && !bus.quarantine.state;
}

bool online() {
    return bus.power.accepts() && transportLive();
}

uint64_t nextSequence() {
    // A single, exclusive client serializes job submission under its own lock.
    return ++bus.sequence;
}

IOReturn enqueue(Lane lane, Call &call) {
    IOLockLock(bus.lock);
    IOReturn rc = kIOReturnSuccess;
    const bool release = lane == Lifecycle && call.msg.sc == kReleaseSc;
    if (!bus.power.permits(release) || !transportLive()) rc = kIOReturnOffline;
    else if (bus.lanes[lane]) rc = kIOReturnBusy;
    else {
        call.spinUs = bus.spin.budget(lane == Foreground);
        bus.lanes[lane] = &call;
    }
    IOLockUnlock(bus.lock);
    if (!rc) opd_npu_wake();
    return rc;
}

// The pointer installed by enqueue is valid only until this wait returns.
// A parked next2 waits for the DSP, or for release/close to cancel it.
IOReturn awaitReply(Lane lane, Call &call, uint32_t timeoutMs) {
    uint64_t deadline = call.deadline;
    if (!deadline && timeoutMs) clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    if (call.spinUs) {
        uint64_t stop;
        clock_interval_to_deadline(call.spinUs, kMicrosecondScale, &stop);
        while (!__atomic_load_n(&call.done, __ATOMIC_ACQUIRE) && mach_absolute_time() < stop)
            __asm__ volatile("yield");
    }
    IOLockLock(bus.lock);
    call.waiting = true;
    while (!call.done) {
        if (lane == Lifecycle && !bus.power.accepts()) {
            uint64_t limit;
            clock_interval_to_deadline(1000, kMillisecondScale, &limit);
            if (deadline > limit) deadline = limit; // also bound an already pending RELEASE
        }
        const int w = timeoutMs ? IOLockSleepDeadline(bus.lock, &call, deadline,
                                                    lane == Foreground ? THREAD_ABORTSAFE : THREAD_UNINT)
                                : IOLockSleep(bus.lock, &call, THREAD_ABORTSAFE);
        if (!call.done && (w == THREAD_TIMED_OUT || w == THREAD_INTERRUPTED)) {
            if (w == THREAD_TIMED_OUT && call.sent) ++bus.timedOut;
            else ++bus.cancelled;
            call.error = w == THREAD_INTERRUPTED ? kIOReturnAborted :
                         call.sent ? kIOReturnTimeout : kIOReturnBusy;
            break;
        }
    }
    call.wakeTime = mach_absolute_time();
    if (detachIfCurrent(bus.lanes[lane], &call) && lane == Foreground)
        bus.spin.sample(call.error ? 0 : micros(call.sendTime, call.wakeTime));
    IOLockUnlock(bus.lock);
    return call.error;
}

// Shared cacheable pages, no CPU VA is passed to the DSP. Match the existing
// Root PD control page's clean+invalidate protocol, including after DMA.
void syncRange(const uint8_t *p, uint32_t n) {
    if (!n) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = 4u << ((ctr >> 16) & 15u);
    const uintptr_t begin = reinterpret_cast<uintptr_t>(p);
    for (uintptr_t a = begin & ~(line - 1u); a < begin + n; a += line)
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void syncArgs(const OpdNpuDma &dma, const OpdNpuInvokeIn &in, const OpdNpuArg *tail, bool outputsOnly) {
    // Stock compute-cb@8 is dma-coherent. The leaf already uses WB/ISH;
    // leave explicit maintenance enabled until the tablet A/B test.
    if (bus.info.coherent) {
        __asm__ volatile("dsb sy" ::: "memory");
        return;
    }
    for (unsigned i = 0; i < argCount(in.sc); ++i) {
        const auto &arg = invokeArg(in, i, tail);
        if (arg.bytes && needsSync(in, i, outputsOnly)) syncRange(dma.arenaVA + arg.offset, arg.bytes);
    }
}
} // namespace

uint32_t opd_npu_epoch() { return bus.power.load(); }
bool opd_npu_command_current(uint32_t queued) { return bus.lock && bus.power.admitsCommand(queued); }

bool opd_npu_accepting() {
    return bus.lock && bus.power.accepts();
}

bool opd_npu_checking(uint32_t ticket) {
    return ticket && bus.power.load() == ticket;
}

void opd_npu_checked(uint32_t ticket, bool up) {
    // The telemetry sysctl can reuse a sample for 500 ms. Never admit a
    // post-wake job on a cached, pre-sleep die reading.
    if (up && bus.info.linked) {
        int16_t samples[49];
        (void)opd2515_thermal_get_tsens_flat(samples, 0);
    }
    IOLockLock(bus.lock);
    up = up && !bus.offline && !bus.quarantine.state;
    const bool current = bus.power.checked(ticket, up);
    if (current && !up) bus.offline = true;
    const bool available = online();
    IOLockUnlock(bus.lock);
    if (current) sm8845_usbcon_printf("[npu] wake check=%s online=%u\r\n", up ? "PASS" : "OFFLINE", available);
}

void opd_npu_irq(uint64_t when) {
    __atomic_store_n(&lastIrq, when, __ATOMIC_RELEASE);
}

void opd_npu_start_finished(bool failed) {
    IOLockLock(bus.lock);
    bus.info.starting = 0;
    if (failed && !bus.info.linked) bus.offline = true;
    IOLockUnlock(bus.lock);
}

void opd_npu_pump(QcomGlink &link, QcomGlinkChannel *channel, bool connected) {
    if (!bus.lock) return;
    IOLockLock(bus.lock);
    if (bus.info.linked && (!connected || !channel || !channel->up || link.broken)) {
        bus.offline = true;
        cancel(Foreground, kIOReturnOffline);
        cancel(Listener, kIOReturnOffline);
        cancel(Lifecycle, kIOReturnOffline);
    } else if (transportLive()) {
        for (auto *call : bus.lanes) {
            if (!call || call->sent || call->done) continue;
            if (!bus.power.permits(call == bus.lanes[Lifecycle] && call->msg.sc == kReleaseSc)) continue;
            const uint64_t now = mach_absolute_time();
            if (expiredBeforeSend(call->deadline, now)) {
                ++bus.cancelled;
                finish(*call, kIOReturnBusy);
                continue;
            }
            const int rc = qcom_glink_send(&link, channel, &call->msg, sizeof(call->msg));
            if (rc == QcomGlinkAgain) continue; // retry on the next intent / TX drain
            if (rc != QcomGlinkOk) {
                finish(*call, kIOReturnIOError);
                continue;
            }
            call->sendTime = now;
            call->sent = true;
            ++bus.submitted;
        }
    }
    IOLockUnlock(bus.lock);
}

bool opd_npu_receive(const uint8_t *data, uint32_t len) {
    if (!bus.lock || len < 8) return false;
    const uint64_t ctx = rdLe32(data) | (static_cast<uint64_t>(rdLe32(data + 4)) << 32);
    const unsigned slot = replyLane(ctx);
    if (slot == LaneCount) return false; // Root PD, not this transport
    IOLockLock(bus.lock);
    Call *c = bus.lanes[slot];
    if (!c || !c->sent || c->done) {
        ++bus.unexpected;
    } else if ((c->msg.ctx & ~15ULL) != (ctx & ~15ULL)) {
        // Kernel fastrpc strips the low PD selector nibble on the way back.
        ++bus.stale;
    } else {
        using opd2515_cdsp::Reply;
        switch (opd2515_cdsp::decode(data, len, ctx, c->dspRet)) {
        case Reply::Complete:
            c->irqTime = __atomic_load_n(&lastIrq, __ATOMIC_ACQUIRE);
            if (c->irqTime < c->sendTime) c->irqTime = 0; // no matching doorbell observed
            ++bus.completed;
            finish(*c, kIOReturnSuccess);
            break;
        case Reply::Early: ++bus.early; break;
        case Reply::Size: ++bus.badSize; break;
        case Reply::Context: ++bus.stale; break;
        case Reply::Version: ++bus.badVersion; break;
        case Reply::Flags: ++bus.badFlags; break;
        }
    }
    IOLockUnlock(bus.lock);
    return true;
}

void opd_npu_status() {
    opd_ane_status();
    if (!bus.lock) return;
    IOLockLock(bus.lock);
    sm8845_usbcon_printf("[npu] published=%u online=%u quarantine=%u fenced=%u sent=%u done=%u early=%u stale=%u unsolicited=%u size=%u version=%u flags=%u timeout=%u cancelled=%u\r\n",
                         bus.published, online(), !!bus.quarantine.state, opd_npu_dma_fenced(), bus.submitted,
                         bus.completed, bus.early, bus.stale, bus.unexpected, bus.badSize,
                         bus.badVersion, bus.badFlags, bus.timedOut, bus.cancelled);
    IOLockUnlock(bus.lock);
}

class Opd2515Npu : public IOService {
    OSDeclareDefaultStructors(Opd2515Npu)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName(OPD_NPU_SERVICE);
        setProperty("IOUserClientClass", "Opd2515NpuUserClient");
        setProperty("OpdNpuABI", static_cast<unsigned long long>(OPD_NPU_ABI), 32);
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(Opd2515Npu, IOService)

class Opd2515NpuUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515NpuUserClient)
    IOLock *lock_;
    OpdNpuDma dma_;
    IOBufferMemoryDescriptor *retired_;
    uint32_t cid_, busy_;
    bool created_, closing_, poisoned_, owns_;
    task_t task_;

    IOReturn createPd(uint32_t len, OpdNpuResult &out);
    IOReturn invoke(const OpdNpuInvokeIn &in, OpdNpuResult &out, const OpdNpuArg *tail = nullptr);
    IOReturn releasePd(OpdNpuResult &out);
    void withdrawDma(bool keepDescriptor);
    void closeOwner(bool sleeping = false);
    friend void opd_npu_platform_sleep(bool);
    IOReturn perform(uint32_t selector, IOExternalMethodArguments *args);
    static IOReturn action(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *client = OSDynamicCast(Opd2515NpuUserClient, target);
        if (!client) return kIOReturnBadArgument;
        return client->perform(args->selector, args);
    }
public:
    bool initWithTask(task_t task, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *opts, IOMemoryDescriptor **mem) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(Opd2515NpuUserClient, IOUserClient)

bool Opd2515NpuUserClient::initWithTask(task_t task, void *securityID, UInt32 type) {
    lock_ = nullptr;
    dma_ = {};
    retired_ = nullptr;
    cid_ = busy_ = 0;
    created_ = closing_ = poisoned_ = owns_ = false;
    task_ = task;
    if (!task || type || clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess ||
        !IOUserClient::initWithTask(task, securityID, type)) return false;
    lock_ = IOLockAlloc();
    if (!lock_) return false;
    setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", kOSBooleanFalse);
    return true;
}

bool Opd2515NpuUserClient::start(IOService *provider) {
    if (!OSDynamicCast(Opd2515Npu, provider) || !IOUserClient::start(provider)) return false;
    if (!provider->open(this)) return false;
    IOLockLock(bus.lock);
    // An INFO-only connection is useful while a wake probe is pending.
    // All work, including arena creation, checks the gate independently.
    owns_ = true;
    retain(); // the power manager can take a temporary reference under bus.lock
    bus.owner = this;
    IOLockUnlock(bus.lock);
    return true;
}

IOReturn Opd2515NpuUserClient::clientMemoryForType(UInt32 type, IOOptionBits *opts,
                                                   IOMemoryDescriptor **mem) {
    if (!mem || !opts || type != OPD_NPU_MEMORY) return kIOReturnBadArgument;
    if (current_task() != task_) return kIOReturnNotPrivileged;
    *mem = nullptr;
    IOLockLock(lock_);
    IOLockLock(bus.lock);
    const bool ready = online();
    IOLockUnlock(bus.lock);
    IOReturn rc = kIOReturnNotOpen;
    // IOConnectUnmapMemory64 asks for the descriptor again after RELEASE
    // has cancelled the listener. Only the original task may look it up; never
    // allocate a replacement on teardown or after an allocation failure.
    if (owns_ && ready && !dma_.state && !closing_ && !poisoned_) {
        if (!opd_npu_dma_open(dma_)) {
            poisoned_ = true;
            rc = kIOReturnNoResources;
        }
    }
    auto *descriptor = retired_ ? retired_ : (owns_ ? dma_.arena : nullptr);
    if (descriptor) {
        descriptor->retain();
        *mem = descriptor;
        *opts = kIOMapAnywhere;
        rc = kIOReturnSuccess;
    }
    IOLockUnlock(lock_);
    return rc;
}

// Called with lock_ held. CREATE and RELEASE use distinct control pages so
// recovery never overwrites an unanswered request.
IOReturn Opd2515NpuUserClient::createPd(uint32_t len, OpdNpuResult &out) {
    if (!opd_npu_accepting()) return kIOReturnOffline;
    if (created_ || busy_) return kIOReturnBusy;
    if (poisoned_ || !opd_npu_dma_live(dma_)) return kIOReturnNotReady;
    if (!shellHeader(dma_.arenaVA, len)) return kIOReturnBadArgument;
    bus.spin.us = 16; // first synchronous probe after CREATE; adapt to its measured turnaround
    cid_ = ++bus.nextClient;
    const uint32_t off = Lifecycle * kControlPage;
    Call call = {};
    call.msg = packCreate(dma_.controlVA + off, dma_.controlDsp + off,
                          dma_.arenaDsp, len, dma_.heapDsp, kOpdNpuHeapBytes, cid_, nextSequence());
    syncRange(dma_.arenaVA, len);
    syncRange(dma_.controlVA + off, kControlPage);
    IOReturn rc = enqueue(Lifecycle, call);
    if (!rc) rc = awaitReply(Lifecycle, call, 10000);
    out = {call.dspRet, cid_, 0, 0};
    if (!rc && !call.dspRet) created_ = true;
    if (rc && call.sent) {
        // The remote may have received the heap even if its reply was lost.
        created_ = true;
        poisoned_ = true;
    }
    sm8845_usbcon_printf("[npu] create id=%u bytes=%u sent=%u rc=0x%x dsp=%d\r\n",
                         cid_, len, call.sent, rc, call.dspRet);
    return rc;
}

IOReturn Opd2515NpuUserClient::invoke(const OpdNpuInvokeIn &in, OpdNpuResult &out, const OpdNpuArg *tail) {
    const uint64_t entered = mach_absolute_time();
    if (!created_ || poisoned_ || !opd_npu_accepting()) return kIOReturnNotReady;
    if (!validInvoke(in, tail)) return kIOReturnBadArgument;
    const Lane lane = in.listener ? Listener : Foreground;
    const uint32_t bit = 1u << lane;
    if (busy_ & bit) return kIOReturnBusy;
    const uint32_t off = lane * kControlPage;
    Call call = {};
    if (lane == Foreground) clock_interval_to_deadline(in.timeoutMs, kMillisecondScale, &call.deadline);
    call.msg = packInvoke(dma_.controlVA + off, dma_.controlDsp + off,
                          dma_.arenaDsp, cid_, nextSequence(), in, tail);
    syncArgs(dma_, in, tail, false);
    syncRange(dma_.controlVA + off, kControlPage);
    IOReturn rc = enqueue(lane, call);
    if (rc) return rc;
    busy_ |= bit;
    IOLockUnlock(lock_);
    // Listener init is bounded. Only the next2 request is a permanent wait.
    const unsigned method = in.sc >> 24;
    const bool parked = (in.handle == 3 && method == 4) || (in.handle == 7 && method == 6);
    rc = awaitReply(lane, call, in.listener ? (parked ? 0 : 5000) : in.timeoutMs);
    IOLockLock(lock_);
    // Power management must not depend on a cancelled caller being
    // rescheduled. A late waiter on a retired UC never touches its old DMA.
    if (closing_) rc = kIOReturnAborted;
    if (rc && call.sent && !closing_) poisoned_ = true;
    if (!rc && !opd_npu_dma_completed(dma_)) {
        poisoned_ = true;
        rc = kIOReturnIOError;
    }
    if (!rc && !call.dspRet) syncArgs(dma_, in, tail, true);
    if (rc || call.dspRet)
        sm8845_usbcon_printf("[npu] invoke id=%u h=0x%x sc=0x%x sent=%u rc=0x%x dsp=%d\r\n",
                             cid_, in.handle, in.sc, call.sent, rc, call.dspRet);
    out = {call.dspRet, cid_, micros(entered, call.sendTime), micros(call.irqTime, call.wakeTime)};
    busy_ &= ~bit;
    return rc;
}

IOReturn Opd2515NpuUserClient::releasePd(OpdNpuResult &out) {
    out = {0, cid_, 0, 0};
    if (closing_) return kIOReturnNotOpen;
    closing_ = true;
    IOLockLock(bus.lock);
    cancel(Foreground, kIOReturnAborted);
    cancel(Listener, kIOReturnAborted);
    // No data lane can start after closing_. Unlink both stack records
    // before sending RELEASE; an old waiter may return after the next open.
    bus.lanes[Foreground] = bus.lanes[Listener] = nullptr;
    IOLockUnlock(bus.lock);
    IOReturn rc = kIOReturnSuccess;
    if (created_ && !opd_npu_dma_live(dma_)) {
        rc = kIOReturnIOError; // no DMA on an unverified translation
    } else if (created_) {
        constexpr uint32_t off = 3u * kControlPage;
        Call call = {};
        call.msg = packRelease(dma_.controlVA + off, dma_.controlDsp + off, cid_, nextSequence());
        syncRange(dma_.controlVA + off, kControlPage);
        rc = enqueue(Lifecycle, call);
        if (!rc) rc = awaitReply(Lifecycle, call, bus.power.accepts() ? 5000 : 1000);
        out.dspRet = call.dspRet;
        if (!rc && !call.dspRet) created_ = false;
        sm8845_usbcon_printf("[npu] release id=%u rc=0x%x dsp=%d\r\n", cid_, rc, call.dspRet);
    }
    return rc;
}

// Called under lock_ after stopping both data lanes. A timed-out CREATE
// counts as a live producer until a matching successful RELEASE.
void Opd2515NpuUserClient::withdrawDma(bool keepDescriptor) {
    if (!dma_.state) return;
    if (keepDescriptor && dma_.arena) {
        retired_ = dma_.arena;
        retired_->retain(); // IOConnectUnmapMemory64 can follow the withdrawal
    }
    const bool detached = opd_npu_dma_close(dma_, !created_);
    if (detached && !created_) return;
    IOLockLock(bus.lock);
    bus.offline = true; // sticky across wake probes and further caps publications
    if (!detached) {
        bus.quarantine = dma_;
        dma_ = {};
    }
    IOLockUnlock(bus.lock);
    sm8845_usbcon_printf("[npu] %s; offline until reboot\r\n",
                         detached ? "RELEASE unconfirmed, stream fenced" : "DMA quarantined");
}

void Opd2515NpuUserClient::closeOwner(bool sleeping) {
    if (!lock_) return;
    IOLockLock(lock_);
    const bool drop = owns_;
    IOService *provider = nullptr;
    if (owns_) {
        closeInOrder([&] {
            OpdNpuResult out = {};
            if (!closing_) releasePd(out);
        }, [&] {
            withdrawDma(sleeping);
        });
        owns_ = false;
        provider = getProvider();
        IOLockLock(bus.lock);
        bus.owner = nullptr;
        bus.spin = {};
        IOLockUnlock(bus.lock);
    }
    IOLockUnlock(lock_);
    if (provider) provider->close(this);
    if (drop) release();
}

void opd_npu_platform_sleep(bool sleeping) {
    IOLock *transition = __atomic_load_n(&bus.transition, __ATOMIC_ACQUIRE);
    if (!transition) return; // boot switch off, or no service yet
    IOLockLock(transition);
    opd_ane_sleep(sleeping);
    IOLockLock(bus.lock);
    if (!sleeping) {
        const uint32_t ticket = bus.power.resume();
        IOLockUnlock(bus.lock);
        if (ticket) opd_npu_check_link(ticket);
    } else if (bus.power.begin()) {
        bus.info.starting = 0; // a queued demand belongs to the old wake epoch
        Opd2515NpuUserClient *owner = bus.owner;
        if (owner) owner->retain();
        const uint32_t votes = bus.power.drain([&] {
            cancel(Foreground, kIOReturnAborted);
            cancel(Listener, kIOReturnAborted);
            if (Call *life = bus.lanes[Lifecycle]) {
                if (life->msg.sc != kReleaseSc) cancel(Lifecycle, kIOReturnAborted);
                else if (life->waiting) IOLockWakeup(bus.lock, life, true); // shorten deadline
            }
            IOLockUnlock(bus.lock);
        }, [&] {
            // Never wait for a client, GLINK or the RPMh owner under bus.lock.
            if (owner) {
                owner->closeOwner(true);
                owner->release();
            }
        }, opd_npu_wait_proxy);
        IOLockLock(bus.lock);
        const bool quarantined = bus.quarantine.state != nullptr;
        const bool fenced = opd_npu_dma_fenced();
        IOLockUnlock(bus.lock);
        if (votes || quarantined || fenced)
            sm8845_usbcon_printf("[npu] sleep drain incomplete: votes=0x%x quarantine=%u fenced=%u\r\n",
                                 votes, quarantined, fenced);
        else sm8845_usbcon_printf("[npu] sleep drained\r\n");
    } else {
        IOLockUnlock(bus.lock);
    }
    IOLockUnlock(transition);
}

IOReturn Opd2515NpuUserClient::clientClose() {
    closeOwner();
    if (getProvider()) terminate();
    return kIOReturnSuccess;
}
void Opd2515NpuUserClient::stop(IOService *provider) {
    closeOwner();
    IOUserClient::stop(provider);
}
void Opd2515NpuUserClient::free() {
    closeOwner();
    OSSafeReleaseNULL(retired_);
    if (lock_) IOLockFree(lock_);
    IOUserClient::free();
}

IOReturn Opd2515NpuUserClient::perform(uint32_t selector, IOExternalMethodArguments *args) {
    if (!args->structureOutput || (args->structureInputSize && !args->structureInput) ||
        args->asyncWakePort || current_task() != task_) return kIOReturnBadArgument;
    IOLockLock(lock_);
    IOReturn rc = kIOReturnNotOpen;
    if (owns_ && !closing_) {
        if (selector == OpdNpuGetInfo || selector == OpdNpuStart) {
            IOLockLock(bus.lock);
            OpdNpuInfo &info = *static_cast<OpdNpuInfo *>(args->structureOutput);
            if (selector == OpdNpuStart && bus.power.accepts() && !bus.info.starting && !bus.info.linked &&
                !bus.offline && !bus.quarantine.state) {
                bus.info.starting = opd_npu_request_start();
            }
            info = bus.info;
            info.submitted = bus.submitted;
            info.completed = bus.completed;
            info.timedOut = bus.timedOut;
            info.cancelled = bus.cancelled;
            info.linked = online();
            info.created = created_;
            info.poisoned = poisoned_ || bus.offline || bus.quarantine.state;
            info.clientId = cid_;
            IOLockUnlock(bus.lock);
            rc = kIOReturnSuccess;
        } else {
            auto &out = *static_cast<OpdNpuResult *>(args->structureOutput);
            if (selector == OpdNpuCreate) {
                const auto &in = *static_cast<const OpdNpuCreateIn *>(args->structureInput);
                rc = in.abi == OPD_NPU_ABI ? createPd(in.shellBytes, out) : kIOReturnBadArgument;
            } else if (selector == OpdNpuInvoke) {
                rc = invoke(*static_cast<const OpdNpuInvokeIn *>(args->structureInput), out);
            } else if (selector == OpdNpuInvokeTail) {
                const auto &in = *static_cast<const OpdNpuInvokeTailIn *>(args->structureInput);
                rc = invoke(in.invoke, out, &in.tail);
            } else if (selector == OpdNpuRelease) {
                rc = releasePd(out);
                // A failed explicit RELEASE need not be followed by clientClose.
                if (created_) withdrawDma(true);
            }
        }
    }
    IOLockUnlock(lock_);
    return rc;
}

IOReturn Opd2515NpuUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *, OSObject *, void *) {
    static const IOExternalMethodDispatch methods[] = {
        {&action, 0, 0, 0, sizeof(OpdNpuInfo)},
        {&action, 0, sizeof(OpdNpuCreateIn), 0, sizeof(OpdNpuResult)},
        {&action, 0, sizeof(OpdNpuInvokeIn), 0, sizeof(OpdNpuResult)},
        {&action, 0, 0, 0, sizeof(OpdNpuInfo)},
        {&action, 0, 0, 0, sizeof(OpdNpuResult)},
        {&action, 0, sizeof(OpdNpuInvokeTailIn), 0, sizeof(OpdNpuResult)},
    };
    const unsigned index = selector - OpdNpuGetInfo;
    if (index >= sizeof(methods) / sizeof(methods[0])) return kIOReturnUnsupported;
    return IOUserClient::externalMethod(selector, args,
        const_cast<IOExternalMethodDispatch *>(&methods[index]), this, nullptr);
}

void opd_npu_publish(const opd2515_cdsp::Caps &caps) {
    // Only rproc publishes. A boot-time placeholder cannot map any RAM;
    // a successful serial or on-demand capability query unlocks the same node.
    const bool first = !bus.lock;
    if (first) {
        bus.lock = IOLockAlloc();
        if (!bus.lock) {
            sm8845_usbcon_printf("[npu] no transport lock\r\n");
            return;
        }
        IOLock *transition = IOLockAlloc();
        if (!transition) {
            IOLockFree(bus.lock);
            bus.lock = nullptr;
            sm8845_usbcon_printf("[npu] no power lock\r\n");
            return;
        }
        __atomic_store_n(&bus.transition, transition, __ATOMIC_RELEASE);
        bus.nextClient = 99;
        bus.info.abi = OPD_NPU_ABI;
        bus.info.arenaBytes = OPD_NPU_ARENA_BYTES;
        unsigned coherent = 0;
        bus.info.coherent = PE_parse_boot_argn("opd-npu-coherent", &coherent, sizeof(coherent)) &&
                            coherent == 1;
    }
    if (caps.supportsV81()) {
        IOLockLock(bus.lock);
        bus.info.linked = 1;
        bus.info.arch = caps.arch;
        bus.info.hvx128 = caps.hvx128;
        bus.info.vtcmPage = caps.page;
        bus.info.vtcmCount = caps.count;
        bus.info.hmxDepth = caps.depth;
        bus.info.hmxSpatial = caps.spatial;
        IOLockUnlock(bus.lock);
    }
    if (!first) return;
    IOService *parent = IOService::getResourceService();
    if (!parent) parent = IOService::getPlatform();
    void *handle = parent ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!handle) {
        sm8845_usbcon_printf("[npu] preModLoad unavailable\r\n");
        return;
    }
    opd_npu_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) {
        sm8845_usbcon_printf("[npu] postModLoad failed\r\n");
        return;
    }
    Opd2515Npu *svc = OSTypeAlloc(Opd2515Npu);
    bool attached = false;
    if (svc && svc->init() && (attached = svc->attach(parent)) && svc->start(parent)) {
        bus.published = true;
        opd_ane_publish(parent);
        sm8845_usbcon_printf("[npu] published " OPD_NPU_SERVICE " abi=%u\r\n", OPD_NPU_ABI);
    } else {
        if (attached) svc->detach(parent);
        sm8845_usbcon_printf("[npu] service publish failed\r\n");
    }
    OSSafeReleaseNULL(svc);
}
