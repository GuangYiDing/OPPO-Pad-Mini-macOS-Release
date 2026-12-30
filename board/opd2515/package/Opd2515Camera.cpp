// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Front (SC820CS 8MP) & Rear (SC1320CS 13MP) Camera Driver.
//
// Phase 2 (E3 Hardware Verified):
//   - Front 8MP (SC820CS, 0x3107=0xd154): 7-bit I2C 0x10 (GPIO0/1 eGPIO), RESET=GPIO3 (eGPIO),
//       MCLK4=GPIO93 (cambistmclkcc 0x4070/4074/4088 + 0x40e0 + TITAN_TOP_GDSC), CSIPHY2@0x09527000.
//   - Rear 13MP (SC1320CS, 0x3107=0xc658): 7-bit I2C 0x36 (GPIO113/114), RESET=GPIO90,
//       MCLK2=GPIO91 (cambistmclkcc 0x4038/403c/4050 + 0x40e0 + TITAN_TOP_GDSC), CSIPHY0@0x09523000.
// Phase 3 (Zero-Firmware RAW10 Streaming):
//   - CSIPHY2/0 -> CSID0@0x09253000 -> TFE0@0x09151000 WM[23] (0x2c00) -> apps-smmu@0x15000000
//     (SID 0x1c00, ACTLR=0x01, dynamic CB in [10..77] & SMR in [16..127]) -> 4x4 MiB shared ring
//     (IOBufferMemoryDescriptor mapped zero-copy RO to Phase 4 CMIOExtension via clientMemoryForType(0)).
//   - The second camera, while the first one runs: CSID1 -> TFE1 -> the same SMMU context -> a ring of its own (Opd2515CameraPipes.h).
//   - 100% lazy OFF at boot: zero power draw until explicitly started; full reverse teardown on stop.

#include "Opd2515CameraCsid.h"
#include "Opd2515CameraPipes.h"
#include "Opd2515CameraProto.h"
#include "Opd2515CameraRing.h"
#include "Opd2515CameraSensorTables.h"
#include "Opd2515CameraStop.h"
#include "Opd2515CameraAf.h"
#include "Opd2515CameraOtp.h"
#include "Opd2515CameraExposure.h"
#include "Opd2515HwMon.h"
#include "Opd2515IrqSleep.h"
#include "Opd2515Rproc.h"
#include "Opd2515Rails.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "Opd2515Camera.h"
#include <sys/systm.h>
extern volatile uint32_t opd2515_touch_rotation;
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int armcpu_spi_mask(uint32_t intid, bool masked);
}

using namespace opd2515_cam;
using namespace opd2515_cam_csid;

namespace {

namespace ae = opd2515_cam_ae;
namespace af = opd2515_cam_af;
namespace otp = opd2515_cam_otp;
namespace pipes = opd2515_cam_pipes;
namespace irqs = opd2515_irq_sleep;
namespace slots = opd2515_cam_ring;
namespace stops = opd2515_cam_stop;

// ---- SPMI v8 & TLMM constants ----
constexpr uint64_t kSpmiCorePhys  = 0x0c400000ULL;
constexpr uint64_t kSpmiMapPhys   = 0x0c403000ULL;
constexpr uint64_t kSpmiOwnerPhys = 0x0c42a000ULL;
constexpr uint64_t kSpmiObsPhys   = 0x0c4c0000ULL;
constexpr uint64_t kSpmiChnPhys   = 0x0c900000ULL;
constexpr uint32_t kObsStrideV8   = 0x20u;
constexpr uint32_t kChnStrideV8   = 0x200u;
constexpr uint32_t kOpExtReadl    = 1u;
constexpr uint32_t kStatusDone    = 1u << 0;
constexpr uint32_t kStatusErrMask = 0x0eu;
constexpr uint32_t kTlmmOeBit     = 1u << 9;

// ---- CAMCC (camcc-alor.ko verified) ----
constexpr uint32_t kPllMode           = 0x00u;
constexpr uint32_t kPllOpmode         = 0x04u;
constexpr uint32_t kPllL              = 0x10u;
constexpr uint32_t kPllAlpha          = 0x14u;
constexpr uint32_t kPllUser           = 0x18u;
constexpr uint32_t kPllUserU          = 0x1cu;
constexpr uint32_t kPllConfig         = 0x20u;
constexpr uint32_t kPllOutctrl        = 1u << 0;
constexpr uint32_t kPllResetN         = 1u << 2;
constexpr uint32_t kPllVoteRun        = 1u << 25;
constexpr uint32_t kPllLock           = 1u << 31;

constexpr uint32_t kCamCcTitanGdscOff = 0x21334u;
constexpr uint32_t kAoCbcrs[4]        = { 0x21398u, 0x21390u, 0x21364u, 0x21368u };
constexpr uint32_t kGdscCollapseBit   = 1u << 0;
constexpr uint32_t kGdscRetainBit     = 1u << 11;
constexpr uint32_t kGdscWaitsMask     = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscWaitsVal      = (2u << 20) | (2u << 16) | (0xfu << 12);
constexpr uint32_t kGdscCfgUpBit      = 1u << 16;
constexpr uint32_t kGdscCfgDownBit    = 1u << 15;

// ---- CSID (csid1080) & TFE (mc_tfe1080) & CSIPHY (v2.4.1 / ivyfront) ----
constexpr uint32_t kCsidRstCfg        = 0x108u;
constexpr uint32_t kCsidRstCmd        = 0x10cu;
constexpr uint32_t kCsidRupCmd        = 0x114u;
constexpr uint32_t kCsidAupCmd        = 0x118u;
constexpr uint32_t kCsidRupAupCmd     = 0x11cu;
constexpr uint32_t kCsidRxCfg0        = 0x880u;
constexpr uint32_t kCsidRxCfg1        = 0x884u;
constexpr uint32_t kCsidRdiCfg0       = 0x5480u;
constexpr uint32_t kCsidRdiCtrl       = 0x5488u;
constexpr uint32_t kCsidRdiCfg1       = 0x5494u;
constexpr uint32_t kCsidRdiPixStore   = 0x5498u;
constexpr uint32_t kRdi0Bit           = 1u << 8;
constexpr uint32_t kRdiSof            = 1u << 12;
constexpr uint32_t kRdiEof            = 1u << 9;
constexpr uint32_t kRdiRupDone        = 1u << 23;

constexpr uint32_t kVfeCgc            = 0x1008u;
constexpr uint32_t kVfeTestBus        = 0x1128u;
constexpr uint32_t kVfeWm23           = 0x2c00u;

constexpr uint32_t kPhyCtrlBase       = 0x1000u;
constexpr uint32_t kPhyStatusBase     = 0x1138u;

constexpr uint64_t kAppsSmmuSize      = 0x100000ULL;
constexpr uint32_t kSmmuCbarOurs      = (1u << 16) | (3u << 8) | (0xfu << 12);

// Gunyah EL2 ISV=1 single-instruction 32-bit MMIO helpers.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(addr) : "memory");
}

__attribute__((noinline))
void cacheCleanInv(const void *va, size_t size) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + size;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t nowNs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static inline uint32_t currentDisplayRotDeg() {
    return (__atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u) * 90u;
}

struct MmioWin {
    IOMemoryMap      *map;
    volatile uint8_t *va;

    bool open(uint64_t phys, uint64_t size, bool ro = false) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
        if (ro) opts |= kIOMapReadOnly;
        map = mem->map(opts);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

struct TlmmPin {
    MmioWin  w;
    uint32_t gpio;
    uint32_t savedCfg;
    uint32_t savedIo;
    bool     saved;

    bool open(uint32_t g) {
        gpio = g;
        return w.open(kTlmmActivePa + static_cast<uint64_t>(g) * kTlmmStride, 0x1000ULL);
    }
    void saveOnce() {
        if (!w.va || saved) return;
        savedCfg = mmioRd32(w.va, 0x00u);
        savedIo  = mmioRd32(w.va, 0x04u);
        saved    = true;
    }
    void restore() {
        if (!w.va || !saved) return;
        mmioWr32(w.va, 0x04u, savedIo);
        mmioWr32(w.va, 0x00u, savedCfg);
        saved = false;
    }
    void setOutput(bool high, uint32_t pull = 0u) {
        if (!w.va) return;
        saveOnce();
        mmioWr32(w.va, 0x04u, high ? 2u : 0u);
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | (pull & 3u) | kTlmmOeBit;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void setFunc(uint32_t func, uint32_t pull = 0u) {
        if (!w.va) return;
        saveOnce();
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | (pull & 3u) | ((func & 0xfu) << 2);
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void odRelease() {
        if (!w.va) return;
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void odDriveLow() {
        if (!w.va) return;
        mmioWr32(w.va, 0x04u, 0u);
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u | kTlmmOeBit;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    uint32_t readIn() const {
        return w.va ? (mmioRd32(w.va, 0x04u) & 1u) : 1u;
    }
};

// Open-drain TLMM Bit-Bang I2C (~160 kHz, 3 us half-period) with 9-clock unwedge.
struct BitBangI2c {
    TlmmPin *sda;
    TlmmPin *scl;

    static inline void halfDelay() { IODelay(3); }

    void initBus() {
        sda->saveOnce();
        scl->saveOnce();
        sda->odRelease();
        scl->odRelease();
        halfDelay();
        if (sda->readIn() == 0u) {
            for (int i = 0; i < 9; ++i) {
                scl->odDriveLow(); halfDelay();
                scl->odRelease();  halfDelay();
                if (sda->readIn() != 0u) break;
            }
            stop();
        }
    }
    void start() {
        sda->odRelease(); scl->odRelease(); halfDelay();
        sda->odDriveLow(); halfDelay();
        scl->odDriveLow(); halfDelay();
    }
    void stop() {
        sda->odDriveLow(); halfDelay();
        scl->odRelease();  halfDelay();
        sda->odRelease();  halfDelay();
    }
    bool writeByte(uint8_t b) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((b >> bit) & 1u) sda->odRelease();
            else                 sda->odDriveLow();
            halfDelay();
            scl->odRelease();
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
            halfDelay();
            scl->odDriveLow();
        }
        sda->odRelease();
        halfDelay();
        scl->odRelease();
        for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
        halfDelay();
        const bool ack = (sda->readIn() == 0u);
        scl->odDriveLow();
        halfDelay();
        return ack;
    }
    uint8_t readByte(bool sendAck) {
        uint8_t b = 0u;
        sda->odRelease();
        for (int bit = 7; bit >= 0; --bit) {
            halfDelay();
            scl->odRelease();
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
            halfDelay();
            if (sda->readIn()) b |= static_cast<uint8_t>(1u << bit);
            scl->odDriveLow();
        }
        if (sendAck) sda->odDriveLow();
        else         sda->odRelease();
        halfDelay();
        scl->odRelease();
        halfDelay();
        scl->odDriveLow();
        sda->odRelease();
        return b;
    }

    bool readReg16(uint8_t addr7, uint16_t reg, uint8_t *buf, uint32_t len) {
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 0u))) { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg >> 8)))          { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg & 0xffu)))       { stop(); return false; }
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 1u))) { stop(); return false; }
        for (uint32_t i = 0u; i < len; ++i) buf[i] = readByte(i + 1u < len);
        stop();
        return true;
    }

    bool writeReg8(uint8_t addr7, uint16_t reg, uint8_t val) {
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 0u))) { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg >> 8)))          { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg & 0xffu)))       { stop(); return false; }
        if (!writeByte(val))                                     { stop(); return false; }
        stop();
        return true;
    }

    // The focus motor has 8-bit register addresses.
    bool writeRegA8(uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len) {
        start();
        bool ok = writeByte(static_cast<uint8_t>((addr7 << 1) | 0u)) && writeByte(reg);
        for (uint32_t i = 0u; ok && i < len; ++i) ok = writeByte(data[i]);
        stop();
        return ok;
    }

    bool ping(uint8_t addr7) {
        start();
        const bool ok = writeByte(static_cast<uint8_t>((addr7 << 1) | 0u));
        stop();
        return ok;
    }
};

// One camera that runs. Cleared at every start.
struct StreamState {
    uint32_t  no;              // counts the starts of both cameras, 0 = never started
    uint32_t  engine;          // receiver, write engine and ring: index of pipes::kEngines
    bool      active;
    bool      stopReq;
    bool      threadRunning;
    bool      patternMode;
    bool      fullRes;
    CamId     cam;
    uint32_t  clientRefCnt;
    uint32_t  width;
    uint32_t  height;
    uint32_t  stride;
    uint32_t  slotBytes;
    uint32_t  vts;
    uint32_t  baseVts;         // vts of the mode; vts itself is a little longer while lamps are looked at (Opd2515CameraExposure.h)
    uint32_t  blackLevel;
    uint32_t  expLines;
    uint32_t  gainQ10;
    uint32_t  lastGreenMean8;
    SmartSensExpRegs sent;     // exposure and gain the sensor has now, if sentAll
    bool      sentAll;

    // Teardown tracking flags. What both cameras share is in CamState.
    bool      smmuOn;          // its window
    bool      wmOn;
    bool      csidOn;
    bool      phyOn;
    bool      sensorStreaming;

    uint32_t  smmuLastFsr;     // of the context, which both cameras use

    // Ring & telemetry
    slots::Ring book;          // which slot has what
    bool      irq;             // the thread waits for the interrupt of the receiver
    uint32_t  latestSlot;
    uint64_t  frameSeq;
    uint64_t  lastFrameNs;
    uint32_t  sofCnt;
    uint32_t  eofCnt;
    uint32_t  rupCnt;
    uint32_t  rxBits;
    uint32_t  rdiBits;
    uint32_t  drops;
    uint32_t  rearmCnt;        // the write engine had no address left and got new ones
    uint32_t  waitCnt;         // no frames, but it said that it had addresses
    uint32_t  silentCnt;       // the sensor sent nothing
    uint32_t  catchupCnt;      // frames that were found together with a later one
    uint32_t  unreportedCnt;   // frames that were found without a report
    uint32_t  tornCnt;
    uint32_t  waitToken;
};

// Supplies, bus vote and the clocks in front of the camera block, for every stream. The old values are those from before the first one.
struct BaseState {
    pipes::Shared users;
    uint32_t      savedGccHfAxi;
    uint32_t      savedGccSfAxi;
    uint32_t      savedGccHfAxiClone;
    uint32_t      savedAoCbcr[4];
};

// Stock has one context with one stream ID for all receivers, so there is one page table with a window for each.
struct SmmuContext {
    pipes::Shared users;
    uint32_t      bank;
    uint32_t      smr;
    uint32_t      asid;
    uint32_t      page;
    uint32_t      npage;
    uint32_t      savedSmr;
    uint32_t      savedS2cr;
};

// The automatic exposure of a camera with the setting camera.auto. On the heap: the static data of the drivers is full.
struct AutoExposure {
    ae::Control control;
    ae::Stats   stats;         // of the last frame; only the thread of the stream writes it
    bool        begun;         // `control` belongs to the stream that runs
    uint32_t    errors;        // the sensor did not take an exposure
};

struct CamState {
    IOLock   *lock;
    IOLock   *frameLock[kCamCount];
    bool      inited;
    bool      spmiProbed;
    bool      vanaWrOk;
    int32_t   vanaApid;
    uint32_t  vanaOwner;
    MmioWin   vanaObs;
    MmioWin   vanaChn;
    MmioWin   mclkCc;
    MmioWin   gcc;
    MmioWin   camCc;
    MmioWin   csid[pipes::kEngineCount];
    MmioWin   tfe[pipes::kEngineCount];
    MmioWin   csiphy0;
    MmioWin   csiphy2;
    MmioWin   smmu;

    TlmmPin   fSda, fScl, fRst, fMclk;
    TlmmPin   rSda, rScl, rRst, rMclk;

    uint32_t  pwrMask; // bit 0 = front, bit 1 = rear
    BaseState base;
    pipes::ClockState clocks;
    bool      tfeGdscOn[pipes::kEngineCount];
    uint32_t  tfeGdscSaved[pipes::kEngineCount];
    pipes::Shared titan;        // power domain of the whole block: streams and sensors
    bool      titanGdscOn;
    bool      titanStuck;       // it did not go on or off in time
    uint32_t  titanGdscSaved;
    uint16_t  frontChipId;
    uint16_t  rearChipId;
    uint8_t   frontAddr7Found;
    uint8_t   rearAddr7Found;
    uint32_t  probeCount;
    int32_t   phyExitOverride; // -1 = default (vp.resetExitVal = 0x02), else override value
    int32_t   phySelOverride;  // -1 = default (phyIdx + 1), else override value
    int32_t   vtsOverride;     // -1 = default (kFrontBinVts30 / kRearBinVts30), else override value
    bool      pattern;         // "cam pattern on", for the next start
    volatile uint32_t both;    // the setting camera.both, for programs that start later
    uint32_t  irqWant;         // the setting camera.irq, for the next start
    volatile uint32_t autoWant; // the setting camera.auto, at once
    volatile uint32_t mains;   // the setting camera.hz: 50, 60, 0 = find out
    volatile uint32_t picture; // the setting camera.picture (CamPicture), for the camera extension
    uint32_t  shadingTries[kCamCount]; // to read the lens shading of each module, see shareShadingLocked()
    uint8_t   foundHz;         // lamps of the last stream
    AutoExposure *autoEx;      // one for each camera, there once camera.auto was on

    // Header page and slots of each receiver. The second one is there once both cameras have run at the same time.
    IOBufferMemoryDescriptor *shmDesc[pipes::kEngineCount];
    uint8_t                  *shmBase[pipes::kEngineCount];
    IOBufferMemoryDescriptor *smmuTblDesc;
    uint64_t                 *smmuTblBase;
    SmmuContext               smmuCtx;

    uint32_t    streamNo;      // of the last start
    CamId       last;          // its camera
    StreamState st[kCamCount];
    af::Focus   af;            // rear camera only; not in `st`, which is cleared at every start
};

static CamState      gC = {};
static CamBayerStats gBayStats = {};
static char          gThumbLine[52] = {};

// Tap-to-meter/focus. A tap goes to both cameras; a start forgets only that of its own.
struct Tap {
    volatile uint32_t roi;      // upright (xPct << 8) | yPct
    volatile uint32_t active;   // 1 after tap-to-meter/focus
    volatile uint32_t burst;    // fast-settle counter after tap; only the thread of the stream counts it down
};
constexpr uint32_t kTapCentre = (50u << 8) | 50u;
static Tap gTap[kCamCount] = { { kTapCentre, 0u, 0u }, { kTapCentre, 0u, 0u } };

// The interrupt line of a receiver. The handler touches no register of the camera, whose clocks may be off: it closes the
// line at the interrupt controller and wakes the thread, which reads and clears the receiver as it does without interrupts.
struct CamLine {
    bool         attached;   // once, for good
    uint32_t     closed, kick;
    uint64_t     taken;
    irqs::Watch  watch;
};
static CamLine gLine[pipes::kEngineCount] = {};

// gC.lock: power, clocks, memory windows and which camera runs. Every start, every stop and most console commands hold it from beginning
// to end. frameLock(): one stream, that is its sensor, its receiver, its ring and its numbers. Who needs both takes gC.lock first.
// The thread that receives frames and the programs that wait for them take only the lock of their own stream: the start of the other
// camera takes up to half a second, and the write engine has addresses for two frames.
static inline IOLock *frameLock(const StreamState &s) { return gC.frameLock[&s - gC.st]; }

// ---- SPMI helpers ----
__attribute__((noinline))
int spmiRead8(volatile uint8_t *obsVa, uint8_t reg, uint8_t *outVal) {
    if (!obsVa || !outVal) return -1;
    const uint32_t cmd = (kOpExtReadl << 27) | (static_cast<uint32_t>(reg) << 4) | 0u;
    mmioWr32(obsVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(obsVa, 0x08u);
        if (st & kStatusDone) {
            if (st & kStatusErrMask) return -3;
            *outVal = static_cast<uint8_t>(mmioRd32(obsVa, 0x18u) & 0xffu);
            return 0;
        }
    }
    return -4;
}

__attribute__((noinline))
int spmiWrite8(volatile uint8_t *chnVa, uint8_t reg, uint8_t val) {
    if (!chnVa) return -1;
    mmioWr32(chnVa, 0x10u, static_cast<uint32_t>(val));
    const uint32_t cmd = (static_cast<uint32_t>(reg) << 4) | 0u;
    mmioWr32(chnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(chnVa, 0x08u);
        if (st & kStatusDone) return (st & kStatusErrMask) ? -3 : 0;
    }
    return -4;
}

__attribute__((noinline))
bool ensureVanaSpmiLocked() {
    if (gC.spmiProbed) return gC.vanaWrOk;
    gC.spmiProbed = true;
    gC.vanaApid = -1;

    MmioWin mCore = {}, mMap = {}, mOwn = {};
    if (!mCore.open(kSpmiCorePhys, 0x1000u, true) ||
        !mMap.open(kSpmiMapPhys, 0x8000u, true) ||
        !mOwn.open(kSpmiOwnerPhys, 0x8000u, true)) {
        mCore.close(); mMap.close(); mOwn.close();
        return false;
    }
    const uint32_t ver  = mmioRd32(mCore.va, 0x0000u);
    const uint32_t feat = mmioRd32(mCore.va, 0x0004u);
    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t maxApids = v8 ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (maxApids == 0u || maxApids > 4096u) maxApids = 2048u;

    for (uint32_t apid = 0u; apid < maxApids; ++apid) {
        const uint32_t m = mmioRd32(mMap.va, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        if (ppid == kVanaGpioPpid) {
            const uint32_t o = mmioRd32(mOwn.va, apid * 4u);
            const uint32_t ee = o & 7u;
            if (gC.vanaApid < 0 || (ee == 0u && !gC.vanaWrOk)) {
                gC.vanaApid = static_cast<int32_t>(apid);
                gC.vanaOwner = o;
                gC.vanaWrOk = (ee == 0u);
            }
        }
    }
    mCore.close(); mMap.close(); mOwn.close();

    if (gC.vanaApid < 0) return false;
    (void)gC.vanaObs.open(kSpmiObsPhys + static_cast<uint64_t>(gC.vanaApid) * kObsStrideV8, 0x20u);
    if (gC.vanaWrOk) {
        if (!gC.vanaChn.open(kSpmiChnPhys + static_cast<uint64_t>(gC.vanaApid) * kChnStrideV8, 0x200u)) {
            gC.vanaWrOk = false;
        }
    }
    return gC.vanaWrOk;
}

__attribute__((noinline))
int setVanaGpioLocked(bool on) {
    if (!ensureVanaSpmiLocked()) return -1;
    int rc = 0;
    if (on) {
        rc |= spmiWrite8(gC.vanaChn.va, 0x41u, 0x01u); // DIG_VIN = VIN-1
        rc |= spmiWrite8(gC.vanaChn.va, 0x42u, 0x05u); // DIG_PULL = NO_PULL
        rc |= spmiWrite8(gC.vanaChn.va, 0x45u, 0x01u); // push-pull high
        rc |= spmiWrite8(gC.vanaChn.va, 0x40u, 0x01u); // MODE_CTL = OUTPUT
        rc |= spmiWrite8(gC.vanaChn.va, 0x44u, 0x80u); // OUT_INVERT = HIGH
        rc |= spmiWrite8(gC.vanaChn.va, 0x46u, 0x80u); // EN_CTL = ENABLE
    } else {
        rc |= spmiWrite8(gC.vanaChn.va, 0x44u, 0x00u); // OUT_INVERT = LOW
    }
    return rc;
}

// ---- GDSC / PLL / RCG / MCLK helpers ----
__attribute__((noinline))
bool waitMask(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want, uint32_t maxUs) {
    for (uint32_t t = 0u; t <= maxUs; t += 10u) {
        if ((mmioRd32(base, off) & mask) == want) return true;
        IODelay(10);
    }
    return (mmioRd32(base, off) & mask) == want;
}

__attribute__((noinline))
bool gdscSetLocked(uint32_t off, bool on, bool *flag, uint32_t *saved) {
    if (!gC.camCc.open(kCamCcPa, 0x30000u)) return false;
    if (on) {
        if (*flag) return true;
        *saved = mmioRd32(gC.camCc.va, off);
        uint32_t v = (*saved & ~(kGdscWaitsMask | 6u)) | kGdscWaitsVal;
        mmioWr32(gC.camCc.va, off, v);
        mmioWr32(gC.camCc.va, off, v & ~kGdscCollapseBit);
        if (!waitMask(gC.camCc.va, off + 4u, kGdscCfgUpBit, kGdscCfgUpBit, 4000u)) {
            sm8845_usbcon_printf("[cam] gdsc 0x%x ON timeout: cr=0x%x cfg=0x%x\r\n",
                                 off, mmioRd32(gC.camCc.va, off), mmioRd32(gC.camCc.va, off + 4u));
            return false;
        }
        IODelay(2);
        mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | kGdscRetainBit);
        *flag = true;
        return true;
    } else {
        if (!*flag) return true;
        mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | kGdscCollapseBit);
        if (!waitMask(gC.camCc.va, off + 4u, kGdscCfgDownBit, kGdscCfgDownBit, 4000u)) {
            sm8845_usbcon_printf("[cam] gdsc 0x%x OFF timeout: cr=0x%x cfg=0x%x\r\n",
                                 off, mmioRd32(gC.camCc.va, off), mmioRd32(gC.camCc.va, off + 4u));
        }
        const uint32_t restoreMask = kGdscWaitsMask | kGdscRetainBit | 6u;
        const uint32_t cur = mmioRd32(gC.camCc.va, off);
        mmioWr32(gC.camCc.va, off, (cur & ~restoreMask) | (*saved & restoreMask));
        *flag = false;
        return true;
    }
}

// The supply rails (Opd2515Rails.h): up before the camera block or a stream needs them, and given back when both are gone for sure
bool camUsesRailsLocked() { return gC.titanGdscOn || gC.titanStuck || gC.base.users.users != 0u; }
void camRailsLocked(bool up) {
    const uint32_t level = up ? opd2515_rails::kNomL1 : 0u;
    (void)opd2515_rail_need(opd2515_rails::kCamera, level, level, level);
}

__attribute__((noinline))
bool setTitanTopGdscLocked(bool on) {
    if (on && !gC.titanGdscOn) camRailsLocked(true);
    const bool was = gC.titanGdscOn, ok = gdscSetLocked(kCamCcTitanGdscOff, on, &gC.titanGdscOn, &gC.titanGdscSaved);
    if (on || was) {        // neither may have been carried out in time
        gC.titanStuck = on ? !ok : (mmioRd32(gC.camCc.va, kCamCcTitanGdscOff + 4u) & kGdscCfgDownBit) == 0u;
    }
    if (!camUsesRailsLocked()) camRailsLocked(false);
    return ok;
}

bool titanTakeLocked(uint32_t who) {
    (void)pipes::take(&gC.titan, who);
    return setTitanTopGdscLocked(true);   // does nothing if it is on
}

// True: it is off now.
bool titanGiveBackLocked(uint32_t who) {
    if (!pipes::giveBack(&gC.titan, who)) return false;
    (void)setTitanTopGdscLocked(false);
    return true;
}

// Verified against camcc-alor.ko (cam_cc_pll0_config & cam_cc_pll3_config: config_ctl_hi = 0x0a8060e0).
__attribute__((noinline))
bool camPllOnLocked(uint32_t base, uint32_t lVal, uint32_t alphaVal, uint32_t userVal, bool *oursFlag) {
    if (mmioRd32(gC.camCc.va, base + kPllUser) & kPllVoteRun) return false;
    if ((mmioRd32(gC.camCc.va, base + kPllOpmode) & 1u) && (mmioRd32(gC.camCc.va, base + kPllMode) & kPllOutctrl)) {
        return ((mmioRd32(gC.camCc.va, base + kPllL) & 0xffffu) == lVal);
    }
    *oursFlag = true;
    mmioWr32(gC.camCc.va, base + kPllL,          lVal | (0x48u << 16));
    mmioWr32(gC.camCc.va, base + kPllAlpha,      alphaVal);
    mmioWr32(gC.camCc.va, base + kPllConfig,     0x25c400e7u);
    mmioWr32(gC.camCc.va, base + kPllConfig + 4, 0x0a8060e0u); // camcc-alor.ko verified!
    mmioWr32(gC.camCc.va, base + kPllConfig + 8, 0xf51dea20u);
    mmioWr32(gC.camCc.va, base + kPllUser,       userVal);
    mmioWr32(gC.camCc.va, base + kPllUserU,      2u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) & ~kPllOutctrl);
    mmioWr32(gC.camCc.va, base + kPllOpmode,     0u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) | kPllResetN);
    mmioWr32(gC.camCc.va, base + kPllOpmode,     1u);
    if (!waitMask(gC.camCc.va, base + kPllMode, kPllLock, kPllLock, 1500u)) return false;
    mmioWr32(gC.camCc.va, base + kPllUser,       mmioRd32(gC.camCc.va, base + kPllUser) | 7u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) | kPllOutctrl);
    return true;
}

__attribute__((noinline))
void camPllOffLocked(uint32_t base, bool *oursFlag) {
    if (!*oursFlag || !gC.camCc.va) return;
    mmioWr32(gC.camCc.va, base + kPllMode,   mmioRd32(gC.camCc.va, base + kPllMode) & ~kPllOutctrl);
    mmioWr32(gC.camCc.va, base + kPllUser,   mmioRd32(gC.camCc.va, base + kPllUser) & ~7u);
    mmioWr32(gC.camCc.va, base + kPllOpmode, 0u);
    *oursFlag = false;
}

__attribute__((noinline))
bool camRcgSetLocked(uint32_t cmdOff, uint32_t cfgVal) {
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) | 2u);
    if (!waitMask(gC.camCc.va, cmdOff, 1u << 31, 0u, 500u)) {
        mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) & ~2u);
        return false;
    }
    mmioWr32(gC.camCc.va, cmdOff + 4u, cfgVal);
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) | 1u);
    const bool ok = waitMask(gC.camCc.va, cmdOff, 1u, 0u, 500u);
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) & ~2u);
    return ok;
}

// The registers for Opd2515CameraPipes.h.
struct CamCcIo {
    uint32_t rd(uint32_t off) { return mmioRd32(gC.camCc.va, off); }
    void wr(uint32_t off, uint32_t v) { mmioWr32(gC.camCc.va, off, v); }
    bool runs(uint32_t off) { return waitMask(gC.camCc.va, off, 1u << 31, 0u, 500u); }
    bool rate(uint32_t cmd, uint32_t cfg) { return camRcgSetLocked(cmd, cfg); }
    bool pll(const pipes::Pll &p, bool on, bool *ours) {
        if (on) return camPllOnLocked(p.base, p.l, p.alpha, p.user, ours);
        camPllOffLocked(p.base, ours);
        return true;
    }
    bool domain(uint32_t engine, bool on) {
        return gdscSetLocked(pipes::kEngines[engine].gdsc, on, &gC.tfeGdscOn[engine], &gC.tfeGdscSaved[engine]);
    }
};

__attribute__((noinline))
bool setMclkLocked(CamId cam, bool on) {
    if (!gC.gcc.open(kGccPa, kGccMapSize)) return false;
    if (!gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u)) return false;
    const uint32_t cmdOff  = (cam == kCamFront) ? kMclk4CmdOff  : kMclk2CmdOff;
    const uint32_t cfgOff  = (cam == kCamFront) ? kMclk4CfgOff  : kMclk2CfgOff;
    const uint32_t cbcrOff = (cam == kCamFront) ? kMclk4CbcrOff : kMclk2CbcrOff;

    if (on) {
        if (!titanTakeLocked(pipes::sensorUser(cam))) return false;
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
        mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
        mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
        (void)waitMask(gC.gcc.va, kGccCamBistMclkAhb, 1u << 31, 0u, 2000u);
        if (mmioRd32(gC.mclkCc.va, cbcrOff) == 0u) return false;

        mmioWr32(gC.mclkCc.va, 0x40e0u, mmioRd32(gC.mclkCc.va, 0x40e0u) | 1u);
        (void)waitMask(gC.mclkCc.va, 0x40e0u, 1u << 31, 0u, 1000u);
        mmioWr32(gC.mclkCc.va, cfgOff,  0x00100001u);
        mmioWr32(gC.mclkCc.va, cmdOff,  mmioRd32(gC.mclkCc.va, cmdOff) | 1u);
        (void)waitMask(gC.mclkCc.va, cmdOff, 1u, 0u, 1000u);
        mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) | 1u);
        return waitMask(gC.mclkCc.va, cbcrOff, (1u << 31) | 1u, 1u, 2000u);
    } else {
        if ((mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & (1u << 31)) == 0u) {
            mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) & ~1u);
            (void)waitMask(gC.mclkCc.va, cbcrOff, 1u << 31, 1u << 31, 2000u);
            mmioWr32(gC.mclkCc.va, cmdOff, mmioRd32(gC.mclkCc.va, cmdOff) & ~2u);
        }
        return true;
    }
}

__attribute__((noinline))
bool openSensorPinsLocked(CamId cam) {
    if (cam == kCamFront) {
        return gC.fSda.open(kFrontSdaGpio) && gC.fScl.open(kFrontSclGpio) &&
               gC.fRst.open(kFrontResetGpio) && gC.fMclk.open(kFrontMclkGpio);
    }
    return gC.rSda.open(kRearSdaGpio) && gC.rScl.open(kRearSclGpio) &&
           gC.rRst.open(kRearResetGpio) && gC.rMclk.open(kRearMclkGpio);
}

__attribute__((noinline))
bool powerUpSensorLocked(CamId cam, uint16_t *outChipId) {
    if (!openSensorPinsLocked(cam)) return false;
    const bool isFront = (cam == kCamFront);
    TlmmPin *sda  = isFront ? &gC.fSda  : &gC.rSda;
    TlmmPin *scl  = isFront ? &gC.fScl  : &gC.rScl;
    TlmmPin *rst  = isFront ? &gC.fRst  : &gC.rRst;
    TlmmPin *mclk = isFront ? &gC.fMclk : &gC.rMclk;

    rst->setOutput(false);
    if (gC.pwrMask == 0u) {   // both sensors have these; for the second one they are on
        (void)opd2515_rpmh_vrm_vote_client("L8B_E0",  OPD_VRM_CLIENT_CAMERA, 1800u, 7u, 1);
        (void)setVanaGpioLocked(true);
        IOSleep(1);
        (void)opd2515_rpmh_vrm_vote_client("L11B_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 1);
    }
    if (!isFront) {
        (void)opd2515_rpmh_vrm_vote_client("L14B_E0", OPD_VRM_CLIENT_CAMERA, 2800u, 7u, 1);
    }
    gC.pwrMask |= (1u << cam);
    IOSleep(2);

    mclk->setFunc(1u, 0u);
    if (!setMclkLocked(cam, true)) return false;
    IOSleep(2);

    rst->setOutput(true, isFront ? 0u : 3u);
    IOSleep(10);

    BitBangI2c i2c = { sda, scl };
    i2c.initBus();
    const uint8_t expectAddr = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const uint16_t expectId  = isFront ? kSc820csChipId : kSc1320csChipId;
    uint8_t idBuf[2] = {};
    bool ok = false;
    for (int t = 0; t < 3 && !ok; ++t) {
        ok = i2c.readReg16(expectAddr, kScRegChipId, idBuf, 2u);
        if (!ok) IOSleep(5);
    }
    const uint16_t chipId = static_cast<uint16_t>((static_cast<uint16_t>(idBuf[0]) << 8) | idBuf[1]);
    if (outChipId) *outChipId = chipId;
    if (ok && chipId == expectId) {
        if (isFront) { gC.frontChipId = chipId; gC.frontAddr7Found = expectAddr; }
        else         { gC.rearChipId  = chipId; gC.rearAddr7Found  = expectAddr; }
        return true;
    }
    return false;
}

// ---- Lens shading of the module, for the camera extension: read once, from the EEPROM on the bus of the sensor; always in the first ring ----
static otp::ShareBlock *shadingShare(CamId cam) {
    return reinterpret_cast<otp::ShareBlock *>(gC.shmBase[0] + otp::kShareOffset + static_cast<uint32_t>(cam) * otp::kShareStride);
}
static_assert(sizeof(Opd2515CamShmHeader) <= otp::kShareOffset, "the tables lie behind the header");
static_assert(otp::kRearAddr7 == af::kEepromAddr7, "the rear module has one EEPROM");

// 1.8 KB, about 0.13 s on this bus, at the first start of each camera. A module that has no right table is asked three times.
__attribute__((noinline))
void shareShadingLocked(CamId cam) {
    otp::ShareBlock *share = shadingShare(cam);
    if (share->magic == otp::kShareMagic || gC.shadingTries[cam] >= 3u) return;
    gC.shadingTries[cam]++;
    const bool rear = (cam == kCamRear);
    BitBangI2c i2c = { rear ? &gC.rSda : &gC.fSda, rear ? &gC.rScl : &gC.fScl };
    if (!i2c.readReg16(rear ? otp::kRearAddr7 : otp::kFrontAddr7, otp::kShadingReg, share->block, otp::kBlockBytes)) return;
    if (!otp::blockValid(share->block)) return;
    __asm__ volatile("dmb ishst" ::: "memory");
    share->magic = otp::kShareMagic;
}

// ---- Focus motor: same bus as the rear sensor; its supply L14B comes and goes with the sensor ----
struct MotorBus {
    BitBangI2c i2c = { &gC.rSda, &gC.rScl };
    bool write(uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len) { return i2c.writeRegA8(addr7, reg, data, len); }
    bool readEeprom(uint8_t addr7, uint16_t reg, uint8_t *data, uint32_t len) { return i2c.readReg16(addr7, reg, data, len); }
    void delayUs(uint32_t us) { IODelay(us); }
};

// The power domain of the camera block stays on as long as a stream or the other sensor needs it.
__attribute__((noinline))
void powerDownSensorLocked(CamId cam) {
    if (cam == kCamFront) {
        gC.fRst.setOutput(false);
        IOSleep(1);
        (void)setMclkLocked(kCamFront, false);
        gC.fMclk.restore();
        gC.fSda.restore();
        gC.fScl.restore();
        gC.fRst.restore();
        gC.pwrMask &= ~(1u << kCamFront);
    } else {
        // Every way to switch the rear camera off comes through here. Nothing is sent if the motor was not used.
        MotorBus bus;
        for (uint32_t i = 0u; af::motorPark(&gC.af.motor, bus, i); ++i) IOSleep(af::kParkStepMs);
        gC.rRst.setOutput(false);
        IOSleep(1);
        (void)setMclkLocked(kCamRear, false);
        gC.rMclk.restore();
        gC.rSda.restore();
        gC.rScl.restore();
        gC.rRst.restore();
        (void)opd2515_rpmh_vrm_vote_client("L14B_E0", OPD_VRM_CLIENT_CAMERA, 2800u, 7u, 0);
        gC.pwrMask &= ~(1u << kCamRear);
    }
    if (gC.pwrMask == 0u) {
        (void)setVanaGpioLocked(false);
        (void)opd2515_rpmh_vrm_vote_client("L11B_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 0);
        (void)opd2515_rpmh_vrm_vote_client("L8B_E0",  OPD_VRM_CLIENT_CAMERA, 1800u, 7u, 0);
    }
    if (titanGiveBackLocked(pipes::sensorUser(cam)) && gC.gcc.va) {
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & ~1u);
    }
}

// ---- Phase 3: Shared 64 MiB Rings + Dynamic SMMU CB[10..77] / SMR[16..127] ----
__attribute__((noinline))
bool ringAllocLocked(uint32_t engine) {
    if (gC.shmBase[engine]) return true;
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
        kCamShmTotalBytes,
        0x0000000fffffffffULL);
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        return false;
    }
    gC.shmDesc[engine] = d;
    gC.shmBase[engine] = reinterpret_cast<uint8_t *>(d->getBytesNoCopy());
    bzero(gC.shmBase[engine], kCamShmHeaderBytes);
    return true;
}

__attribute__((noinline))
bool ensureShmAllocatedLocked() {
    if (!ringAllocLocked(0u)) return false;
    if (!gC.smmuTblDesc) {
        gC.smmuTblDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut),
            pipes::kTablePages * 0x1000u,
            0x0000000fffffffffULL);
        if (!gC.smmuTblDesc || gC.smmuTblDesc->prepare() != kIOReturnSuccess) {
            if (gC.smmuTblDesc) { gC.smmuTblDesc->release(); gC.smmuTblDesc = nullptr; }
            return false;
        }
        gC.smmuTblBase = reinterpret_cast<uint64_t *>(gC.smmuTblDesc->getBytesNoCopy());
    }
    return true;
}

__attribute__((noinline))
void updateShmHeaderLocked(const StreamState &s) {
    if (!gC.shmBase[s.engine]) return;
    Opd2515CamShmHeader *h = reinterpret_cast<Opd2515CamShmHeader *>(gC.shmBase[s.engine]);
    h->version        = kCamShmVersion;
    h->activeCam      = s.active ? static_cast<uint32_t>(s.cam) : 0xffffffffu;
    h->streaming      = s.active ? 1u : 0u;
    h->width          = s.width;
    h->height         = s.height;
    h->stride         = s.stride;
    h->blackLevel     = s.blackLevel;
    h->slotCount      = kCamRingSlots;
    __atomic_store_n(&h->slotBytes, sanitizeSlotBytes(s.slotBytes), __ATOMIC_RELEASE);
    h->dataOffset     = kCamShmHeaderBytes;
    h->latestSlot     = s.latestSlot;
    h->frameSeq       = s.frameSeq;
    h->timestampNs    = s.lastFrameNs;
    h->displayRotDeg  = currentDisplayRotDeg();
    h->sensorMountDeg = (s.cam == kCamFront) ? 270u : 90u;
    h->patternMode    = s.patternMode ? 1u : 0u;
    h->smmuFsr        = s.smmuLastFsr;
    h->expLines       = s.expLines;
    h->gainQ10        = s.gainQ10;
    h->picture        = gC.picture;
    __atomic_store_n(&h->magic, kCamShmMagic, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ishst" ::: "memory");
}

__attribute__((noinline))
uint64_t descPagePa(IOBufferMemoryDescriptor *desc, uint64_t byteOff) {
    IOByteCount segLen = 0;
    return static_cast<uint64_t>(desc->getPhysicalSegment(byteOff, &segLen, kIOMemoryMapperNone));
}

// Takes a free context bank for the stream ID of the camera. 0 = none.
__attribute__((noinline))
uint32_t smmuPickBankLocked() {
    const uint32_t id0 = mmioRd32(gC.smmu.va, 0x20u);
    const uint32_t id1 = mmioRd32(gC.smmu.va, 0x24u);
    const uint32_t nsmr = id0 & 0xffu;
    const uint32_t ncb  = id1 & 0xffu;
    const uint32_t page = (id1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t npage = 1u << (((id1 >> 28) & 7u) + 1u);
    if (id0 == 0xffffffffu || nsmr == 0u || ncb == 0u) return 0u;
    gC.smmuCtx.page  = page;
    gC.smmuCtx.npage = npage;

    // Pick free CB in [10..77] strictly obeying isSmmuCbAllowedForCamera().
    uint32_t bank = 0u;
    for (uint32_t b = kCamMinSmmuCb; b < ncb && b <= kCamMaxSmmuCb; ++b) {
        if (!isSmmuCbAllowedForCamera(b)) continue;
        const uint64_t cbOff = static_cast<uint64_t>(npage + b) * page;
        if (cbOff + page > kAppsSmmuSize) break;
        bool busy = false;
        for (uint32_t i = 0u; i < nsmr && i < 128u; ++i) {
            const uint32_t smr  = mmioRd32(gC.smmu.va, 0x800u + 4u * i);
            const uint32_t s2cr = mmioRd32(gC.smmu.va, 0xc00u + 4u * i);
            if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == b)) {
                busy = true;
                break;
            }
        }
        if (busy) continue;
        const uint32_t sctlr = mmioRd32(gC.smmu.va, static_cast<uint32_t>(cbOff));
        const uint32_t cbar  = mmioRd32(gC.smmu.va, page + 4u * b);
        const uint32_t fsr   = mmioRd32(gC.smmu.va, static_cast<uint32_t>(cbOff + 0x58u));
        if ((sctlr & 1u) == 0u && (cbar == 0u || cbar == kSmmuCbarOurs) && (fsr & 0xc00001feu) == 0u) {
            bank = b;
            break;
        }
    }
    if (!bank) {
        sm8845_usbcon_printf("[cam] smmu: no free CB in [10..77]\r\n");
        return 0u;
    }

    // Refuse if SID 0x1c00 is already routed elsewhere
    for (uint32_t i = 0u; i < nsmr && i < 128u; ++i) {
        const uint32_t smr = mmioRd32(gC.smmu.va, 0x800u + 4u * i);
        if ((smr >> 31) && (((kCamSmmuIfeSid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            sm8845_usbcon_printf("[cam] smmu: SID 0x1c00 already mapped at SMR%u=0x%x\r\n", i, smr);
            return 0u;
        }
    }
    return bank;
}

// The page tables for Opd2515CameraPipes.h, and the ring of a receiver.
struct WindowIo {
    uint32_t engine;
    uint64_t tablePa(uint32_t page) { return descPagePa(gC.smmuTblDesc, static_cast<uint64_t>(page) * 0x1000ULL); }
    uint64_t ringPa(uint32_t page) { return descPagePa(gC.shmDesc[engine], kCamShmHeaderBytes + static_cast<uint64_t>(page) * 0x1000ULL); }
    void clean(const void *va, uint32_t bytes) { cacheCleanInv(va, bytes); }
};

// What this context has cached is thrown out. The other camera only looks its addresses up again.
__attribute__((noinline))
void smmuFlushLocked() {
    const uint32_t cbOff = (gC.smmuCtx.npage + gC.smmuCtx.bank) * gC.smmuCtx.page;
    mmioWr32(gC.smmu.va, cbOff + 0x610u, gC.smmuCtx.asid);              // TLBIASID
    mmioWr32(gC.smmu.va, cbOff + 0x7f0u, 0u);                           // TLBSYNC
    (void)waitMask(gC.smmu.va, cbOff + 0x7f4u, 1u, 0u, 10000u);
}

// The tables are ready.
__attribute__((noinline))
bool smmuContextOnLocked(uint32_t bank) {
    const uint32_t page  = gC.smmuCtx.page;
    const uint32_t nsmr  = mmioRd32(gC.smmu.va, 0x20u) & 0xffu;
    const uint64_t l1Pa  = descPagePa(gC.smmuTblDesc, 0u);
    const uint32_t cbOff = (gC.smmuCtx.npage + bank) * page;
    const uint32_t asid  = bank;
    gC.smmuCtx.bank = bank;
    gC.smmuCtx.asid = asid;
    mmioWr32(gC.smmu.va, page + 0x800u + 4u * bank, 1u);                // CBA2R = AArch64
    mmioWr32(gC.smmu.va, page + 4u * bank,          kSmmuCbarOurs);     // CBAR S1
    mmioWr32(gC.smmu.va, cbOff + 0x04u,             kCamSmmuIfeActlr);  // ACTLR = 0x01
    mmioWr32(gC.smmu.va, cbOff + 0x10u,             2u | (7u << 15));   // TCR2 (40-bit PA, SEP=7)
    mmioWr32(gC.smmu.va, cbOff + 0x20u,             static_cast<uint32_t>(l1Pa));
    mmioWr32(gC.smmu.va, cbOff + 0x24u,             static_cast<uint32_t>(l1Pa >> 32) | (asid << 16));
    mmioWr32(gC.smmu.va, cbOff + 0x30u,             (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(gC.smmu.va, cbOff + 0x38u,             0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    mmioWr32(gC.smmu.va, cbOff + 0x3cu,             0u);
    smmuFlushLocked();
    mmioWr32(gC.smmu.va, cbOff + 0x58u,             mmioRd32(gC.smmu.va, cbOff + 0x58u));
    mmioWr32(gC.smmu.va, cbOff + 0x00u,             (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);

    // Pick free SMR in [16..127] with readback verification (never S2CR BYPASS 0x10000!)
    const uint32_t lim = (nsmr < 128u) ? nsmr : 128u;
    const uint32_t wantSmr = (1u << 31) | kCamSmmuIfeSid;
    const uint32_t s2crVal = bank; // TYPE=0 (TRANSLATION)
    if (!isS2crSafe(s2crVal)) return false;

    uint32_t chosenSmr = 0xffffffffu;
    for (uint32_t at = kCamMinSmmuSmr; at < lim && at <= kCamMaxSmmuSmr; ++at) {
        if (!isSmmuSmrAllowedForCamera(at)) continue;
        const uint32_t fSmr  = mmioRd32(gC.smmu.va, 0x800u + 4u * at);
        if (fSmr >> 31) continue;
        const uint32_t fS2cr = mmioRd32(gC.smmu.va, 0xc00u + 4u * at);
        mmioWr32(gC.smmu.va, 0xc00u + 4u * at, s2crVal);
        mmioWr32(gC.smmu.va, 0x800u + 4u * at, wantSmr);
        if (mmioRd32(gC.smmu.va, 0x800u + 4u * at) == wantSmr) {
            chosenSmr = at;
            gC.smmuCtx.savedSmr  = fSmr;
            gC.smmuCtx.savedS2cr = fS2cr;
            break;
        }
        mmioWr32(gC.smmu.va, 0x800u + 4u * at, fSmr);
        mmioWr32(gC.smmu.va, 0xc00u + 4u * at, fS2cr);
    }
    if (chosenSmr == 0xffffffffu) {
        mmioWr32(gC.smmu.va, cbOff + 0x00u, 0u);
        sm8845_usbcon_printf("[cam] smmu: no SMR in [16..127] accepted SID 0x1c00\r\n");
        return false;
    }

    gC.smmuCtx.smr = chosenSmr;
    return true;
}

// IOVA of the receiver -> slots of its ring
__attribute__((noinline))
bool smmuWindowOnLocked(StreamState &s) {
    if (!gC.smmu.open(kAppsSmmuPa, kAppsSmmuSize)) return false;

    WindowIo io = { s.engine };
    const bool first = (gC.smmuCtx.users.users == 0u);
    const uint32_t bank = first ? smmuPickBankLocked() : gC.smmuCtx.bank;
    if (bank == 0u) return false;
    if (first) pipes::emptyTables(io, gC.smmuTblBase);
    pipes::mapWindow(io, gC.smmuTblBase, s.engine);
    if (first && !smmuContextOnLocked(bank)) return false;
    (void)pipes::take(&gC.smmuCtx.users, pipes::streamUser(s.cam));
    s.smmuLastFsr = 0u;
    s.smmuOn      = true;
    return true;
}

__attribute__((noinline))
uint32_t smmuReadFsrLocked(StreamState &s) {
    if (!s.smmuOn || !gC.smmu.va) return 0u;
    const uint32_t cbOff = (gC.smmuCtx.npage + gC.smmuCtx.bank) * gC.smmuCtx.page;
    const uint32_t fsr = mmioRd32(gC.smmu.va, cbOff + 0x58u);
    s.smmuLastFsr = fsr;
    if ((fsr & ~0x600u) != 0u) {
        sm8845_usbcon_printf("[cam] SMMU_FAULT cb=%u FSR=0x%x FAR=0x%x_%08x FSYNR0=0x%x\r\n",
                             gC.smmuCtx.bank, fsr,
                             mmioRd32(gC.smmu.va, cbOff + 0x64u),
                             mmioRd32(gC.smmu.va, cbOff + 0x60u),
                             mmioRd32(gC.smmu.va, cbOff + 0x68u));
    }
    return fsr;
}

__attribute__((noinline))
void smmuContextOffLocked() {
    const uint32_t cbOff = (gC.smmuCtx.npage + gC.smmuCtx.bank) * gC.smmuCtx.page;
    mmioWr32(gC.smmu.va, 0x800u + 4u * gC.smmuCtx.smr, gC.smmuCtx.savedSmr);
    mmioWr32(gC.smmu.va, 0xc00u + 4u * gC.smmuCtx.smr, gC.smmuCtx.savedS2cr);
    mmioWr32(gC.smmu.va, cbOff + 0x00u,  0u);
    smmuFlushLocked();
    mmioWr32(gC.smmu.va, cbOff + 0x58u,  mmioRd32(gC.smmu.va, cbOff + 0x58u));
    mmioWr32(gC.smmu.va, cbOff + 0x20u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x24u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x30u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x10u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x38u,  0u);
}

// Its receiver has stopped and what was under way has arrived. The context itself goes with its last user.
__attribute__((noinline))
void smmuWindowOffLocked(StreamState &s) {
    if (!s.smmuOn || !gC.smmu.va) return;
    (void)smmuReadFsrLocked(s);
    if (pipes::giveBack(&gC.smmuCtx.users, pipes::streamUser(s.cam))) {
        smmuContextOffLocked();
    } else {
        WindowIo io = { s.engine };
        pipes::unmapWindow(io, gC.smmuTblBase, s.engine);
        smmuFlushLocked();
    }
    s.smmuOn = false;
}

// ---- CSIPHY / CSID / TFE programming ----
static inline volatile uint8_t *csidVa(const StreamState &s) { return gC.csid[s.engine].va; }
static inline volatile uint8_t *tfeVa(const StreamState &s) { return gC.tfe[s.engine].va; }

__attribute__((noinline))
bool camPhyOnLocked(StreamState &s) {
    const CamId cam = s.cam;
    const bool isFront = (cam == kCamFront);
    MmioWin *phyW = isFront ? &gC.csiphy2 : &gC.csiphy0;
    if (!phyW->open(isFront ? kCsiphy2Pa : kCsiphy0Pa, 0x2000u)) return false;

    const CsiphyVariantParams vp = getCsiphyParams(cam);
    const uint32_t settle = isFront ? 40u : 30u; // E3 verified live Android settle counts @ 400 MHz timer
    const uint32_t exitVal = (gC.phyExitOverride >= 0)
        ? static_cast<uint32_t>(gC.phyExitOverride) : static_cast<uint32_t>(vp.resetExitVal);

    s.phyOn = true;
    // 1. Hardware reset + version read (csiphy_reset_enter_reg_2_4_1)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
    IOSleep(6);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 0u);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 2u);
    const uint32_t ver = mmioRd32(phyW->va, kPhyStatusBase + 4u * 12u) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 13u) << 8) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 14u) << 16) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 15u) << 24);
    // Re-enter reset while configuring common & lane regs (exact camera.ko cam_csiphy_core_cfg order)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
    IODelay(25);

    // 2. Common registers (csiphy_common_reg_2_4_1 / ivy_front, type 1 + type 0x10 2-phase D-PHY)
    mmioWr32(phyW->va, 0x1084u, 0x00u);
    mmioWr32(phyW->va, 0x108cu, 0x00u);
    IODelay(2);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 7u, vp.ctrl7Val); // 0x101c = 0x7a
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 0x01u);       // 0x1018 = 0x01

    // 3. Lane enable (cam_csiphy_update_lane_selection: 0x1014 = 0xd5)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 5u, vp.laneEnable);

    // 4. Data lanes 0..3 (0x000, 0x400, 0x800, 0xc00) then clock lane (0xe00)
    //    Verified verbatim from cam_csiphy_program_lane_settings + oplus_cam_csiphy_config_dev:
    //    - Data lanes SKIP 0x28 in non-combo 4-lane D-PHY mode!
    //    - Clock lane runs common lane regs, THEN overrides 0x28=0x04, 0x00=0x80, 0x0c=0xff, 0x38=0x1f!
    static constexpr uint16_t kLaneBases[5] = { 0x000u, 0x400u, 0x800u, 0xc00u, 0xe00u };
    for (uint32_t l = 0u; l < 5u; ++l) {
        const uint16_t lb = kLaneBases[l];
        const bool isClk = (lb == 0xe00u);
        mmioWr32(phyW->va, lb + 0x94u, 0x00u);
        mmioWr32(phyW->va, lb + 0xa0u, 0x00u);
        mmioWr32(phyW->va, lb + 0x90u, 0x0fu);
        mmioWr32(phyW->va, lb + 0x98u, 0x08u);
        mmioWr32(phyW->va, lb + 0x94u, 0x07u);
        IODelay(vp.reg94DelayUs);
        mmioWr32(phyW->va, lb + 0x30u, 0x00u);
        mmioWr32(phyW->va, lb + 0x00u, vp.reg00Val);
        mmioWr32(phyW->va, lb + 0x38u, 0xfeu);
        mmioWr32(phyW->va, lb + 0x2cu, 0x01u);
        mmioWr32(phyW->va, lb + 0x34u, 0x0fu);
        mmioWr32(phyW->va, lb + 0x1cu, 0x0au);
        mmioWr32(phyW->va, lb + 0x14u, vp.reg14Val);
        mmioWr32(phyW->va, lb + 0x3cu, 0xb8u);
        mmioWr32(phyW->va, lb + 0x04u, vp.reg04Val);
        mmioWr32(phyW->va, lb + 0x20u, 0x00u);
        mmioWr32(phyW->va, lb + 0x08u, settle);
        mmioWr32(phyW->va, lb + 0x10u, 0x52u);
        if (isClk) {
            mmioWr32(phyW->va, lb + 0x28u, vp.reg28Clk); // 0x04!
            mmioWr32(phyW->va, lb + 0x00u, 0x80u);
            mmioWr32(phyW->va, lb + 0x0cu, 0xffu);
            mmioWr32(phyW->va, lb + 0x38u, 0x1fu);
        }
    }
    for (uint32_t n = 11u; n <= 21u; ++n) {
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * n, 0u);
    }

    // 5. Release from reset (cam_csiphy_release_from_reset_state: 0x1000 = 0x02 for 2-phase D-PHY)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, exitVal);
    IODelay(15);

    sm8845_usbcon_printf("[cam] csiphy%u: ver=0x%x settle=%u exit=0x%x ctrl0=0x%x ctrl5=0x%x clk28=0x%x lane0(+0=0x%x +4=0x%x +8=0x%x +14=0x%x)\r\n",
                         isFront ? 2u : 0u, ver, settle, exitVal,
                         mmioRd32(phyW->va, kPhyCtrlBase + 4u * 0u),
                         mmioRd32(phyW->va, kPhyCtrlBase + 4u * 5u),
                         mmioRd32(phyW->va, 0xe28u),
                         mmioRd32(phyW->va, 0x00u), mmioRd32(phyW->va, 0x04u),
                         mmioRd32(phyW->va, 0x08u), mmioRd32(phyW->va, 0x14u));
    return true;
}

__attribute__((noinline))
void camPhyOffLocked(StreamState &s) {
    if (!s.phyOn) return;
    MmioWin *phyW = (s.cam == kCamFront) ? &gC.csiphy2 : &gC.csiphy0;
    if (phyW->va) {
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 5u, 0u);
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 0u);
        // Leave PHY cleanly in soft reset so Front <-> Rear switching is always glitch-free
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
        IODelay(30);
    }
    s.phyOn = false;
}

static inline void wmSetSlotAddrLocked(const StreamState &s, uint32_t slot) {
    const uint32_t iova = pipes::slotIova(s.engine, slot, s.slotBytes);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x04u, iova >> 8);
}

struct Regs {
    volatile uint8_t *va;
    uint32_t rd(uint32_t off) const { return mmioRd32(va, off); }
    void wr(uint32_t off, uint32_t v) const { mmioWr32(va, off, v); }
};

// The first addresses for the write engine. The slots are filled with the mark already, and the receiver gets its command
// together with the rest.
struct FirstSlots {
    const StreamState &s;
    void give(uint32_t slot) const { wmSetSlotAddrLocked(s, slot); }
};

void lineKick(uint32_t e) {
    __atomic_store_n(&gLine[e].kick, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gLine[e].kick));
}

void lineClose(uint32_t e) {
    (void)armcpu_spi_mask(pipes::kEngines[e].intid, true);
    __atomic_store_n(&gLine[e].closed, 1u, __ATOMIC_RELEASE);
}

void onCamIrq(void *receiver) {
    const uint32_t e = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(receiver));
    lineClose(e);
    __atomic_fetch_add(&gLine[e].taken, 1u, __ATOMIC_ACQ_REL);
    lineKick(e);
}

// Before the receiver is set up. False: the thread looks every millisecond, as without the setting.
__attribute__((noinline))
bool lineReadyLocked(uint32_t e) {
    CamLine &l = gLine[e];
    if (gC.irqWant == 0u) return false;
    if (!l.attached) {
        const uint32_t intid = pipes::kEngines[e].intid;
        const int rc = armcpu_spi_attach(intid, true, onCamIrq, reinterpret_cast<void *>(static_cast<uintptr_t>(e)), nullptr, nullptr);
        l.attached = (rc == 0);
        if (!l.attached) {
            sm8845_usbcon_printf("[cam] interrupt %u: no line (rc=0x%x), the thread goes on looking\r\n", intid,
                                 static_cast<uint32_t>(rc));
            return false;
        }
    }
    lineClose(e);   // the thread opens it
    l.watch = {};
    l.watch.taken = __atomic_load_n(&l.taken, __ATOMIC_ACQUIRE);
    return true;
}

__attribute__((noinline))
bool camCsidAndWmOnLocked(StreamState &s) {
    const pipes::Engine &e = pipes::kEngines[s.engine];
    if (!gC.csid[s.engine].open(e.csidPa, 0x6000u) || !gC.tfe[s.engine].open(e.tfePa, 0x4000u)) return false;
    s.irq = lineReadyLocked(s.engine);

    // 1. Reset the CSID
    s.csidOn = true;
    mmioWr32(csidVa(s), kCsidTopClear, 0x9u);
    mmioWr32(csidVa(s), kCsidTopMask,  0x9u);
    mmioWr32(csidVa(s), kCsidBufClear, kBufDoneRdi0);
    mmioWr32(csidVa(s), kCsidBufMask,  kBufDoneRdi0);
    mmioWr32(csidVa(s), kCsidIrqCmd,   1u);
    mmioWr32(csidVa(s), kCsidRstCfg,   0x11u);
    mmioWr32(csidVa(s), kCsidRstCmd,   0x5u);
    bool rstDone = false;
    for (int t = 0; t < 200 && !rstDone; ++t) {
        rstDone = (mmioRd32(csidVa(s), kCsidTopStatus) & 1u) != 0u;
        if (!rstDone) IOSleep(1);
    }
    mmioWr32(csidVa(s), kCsidTopClear, 0x1u);
    mmioWr32(csidVa(s), kCsidIrqCmd,   1u);

    // 2. Program WM[23] (RDI0) in frame mode and queue slots 0 & 1
    s.wmOn = true;
    mmioWr32(tfeVa(s), kVfeCgc, 0x7ffffffu);
    mmioWr32(tfeVa(s), kVfeTestBus, 0u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x08u, (s.stride * s.height) >> 8);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x0cu, 0xffffu);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x14u, 0xffffu);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x18u, 0u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x38u, 0u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x3cu, 1u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x30u, 0u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x34u, 1u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x60u, 1u);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x64u, 0xffffffffu);
    mmioWr32(tfeVa(s), kVfeWm23 + 0x00u, 1u | (1u << 16));
    FirstSlots first = { s };
    slots::begin(&s.book, nowNs(), 0u);
    slots::fill(&s.book, first);

    // 3. Configure CSID RX (phyIdx=2 front -> (2+1)<<20, phyIdx=0 rear -> (0+1)<<20) & RDI0 (RAW10 DT=0x2b)
    const uint32_t phyIdx = (s.cam == kCamFront) ? 2u : 0u;
    const uint32_t phySel = (gC.phySelOverride >= 0) ? static_cast<uint32_t>(gC.phySelOverride) : (phyIdx + 1u);
    mmioWr32(csidVa(s), kCsidRxCfg0, 3u | (0x3210u << 4) | (phySel << 20));
    mmioWr32(csidVa(s), kCsidRxCfg1, 1u);
    mmioWr32(csidVa(s), kCsidRdiCfg0, (1u << 6) | (1u << 8) | (1u << 5) | (0xfu << 12) | (0x2bu << 16));
    mmioWr32(csidVa(s), kCsidRdiCfg1, 1u << 15);
    mmioWr32(csidVa(s), kCsidRdiPixStore, (4u << 1) | 1u);
    mmioWr32(csidVa(s), kCsidRdiCtrl, 0u);
    mmioWr32(csidVa(s), kCsidRdiCfg0, mmioRd32(csidVa(s), kCsidRdiCfg0) | (1u << 31));
    mmioWr32(csidVa(s), kCsidRxClear,  0xffffffffu);
    mmioWr32(csidVa(s), kCsidRxMask,   0xffffffffu);
    mmioWr32(csidVa(s), kCsidRdiClear, 0xffffffffu);
    mmioWr32(csidVa(s), kCsidRdiMask,  0xffffffffu);
    mmioWr32(csidVa(s), kCsidBufClear, kBufDoneRdi0);
    mmioWr32(csidVa(s), kCsidBufMask,  kBufDoneRdi0);
    mmioWr32(csidVa(s), kCsidTopMask,  s.irq ? kTopBufDone : 0xdu);   // an interrupt only for a finished frame
    mmioWr32(csidVa(s), kCsidIrqCmd,   1u);
    for (int k = 0; k < 2; ++k) {
        mmioWr32(csidVa(s), kCsidAupCmd, kRdi0Bit);
        mmioWr32(csidVa(s), kCsidRupAupCmd, 1u);
    }
    mmioWr32(csidVa(s), kCsidRupCmd, kRdi0Bit);
    mmioWr32(csidVa(s), kCsidRupAupCmd, 1u);
    mmioWr32(csidVa(s), kCsidRdiCtrl, 1u);

    sm8845_usbcon_printf("[cam] csid%u+tfe%u: rst=%u rxCfg0=0x%x rdiCfg0=0x%x wmCfg=0x%x wmIncr=0x%x\r\n",
                         s.engine, s.engine, rstDone ? 1u : 0u,
                         mmioRd32(csidVa(s), kCsidRxCfg0),
                         mmioRd32(csidVa(s), kCsidRdiCfg0),
                         mmioRd32(tfeVa(s), kVfeWm23),
                         mmioRd32(tfeVa(s), kVfeWm23 + 0x08u));
    return true;
}

__attribute__((noinline))
void camCsidAndWmOffLocked(StreamState &s) {
    if (s.wmOn && tfeVa(s)) {
        mmioWr32(tfeVa(s), kVfeWm23 + 0x00u, 0u);
        s.wmOn = false;
    }
    if (s.csidOn && csidVa(s)) {
        mmioWr32(csidVa(s), kCsidRdiCtrl, 0u);
        mmioWr32(csidVa(s), kCsidRdiCfg0, mmioRd32(csidVa(s), kCsidRdiCfg0) & ~(1u << 31));
        mmioWr32(csidVa(s), kCsidRupCmd, kRdi0Bit);
        mmioWr32(csidVa(s), kCsidRupAupCmd, 1u);
        mmioWr32(csidVa(s), kCsidRxMask,  0u);
        mmioWr32(csidVa(s), kCsidRdiMask, 0u);
        mmioWr32(csidVa(s), kCsidBufMask, 0u);
        mmioWr32(csidVa(s), kCsidTopMask, 0u);
        if (s.irq) lineClose(s.engine);
        s.csidOn = false;
    }
}

__attribute__((noinline))
bool applySensorExpGainLocked(StreamState &s, uint32_t lines, uint32_t gainQ10, bool writeVts = true) {
    const CamId cam = s.cam;
    const bool isFront = (cam == kCamFront);
    BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
    const uint8_t addr7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const SmartSensExpRegs r = encodeSmartSensExposure(cam, lines, s.vts, gainQ10);
    // A quarter of a millisecond each. camera.auto may write with every frame, so what the sensor has already is left out.
    const SmartSensExpRegs had = s.sent;
    const bool all = !s.sentAll;
    bool ok = true;
    const auto put = [&](uint16_t reg, uint8_t val) { ok = i2c.writeReg8(addr7, reg, val) && ok; };
    const bool vts  = writeVts || all;
    const bool time = all || r.expHi != had.expHi || r.expMid != had.expMid || r.expLo != had.expLo;
    const bool gain = all || r.coarseGain != had.coarseGain || r.fineGain != had.fineGain;
    if (!vts && !time && !gain) return true;
    // SmartSens atomic Group Hold (0x3812=0x00 begin, 0x3812=0x30 commit at next frame VSYNC):
    // prevents split exposure/gain register updates from tearing across the narrow 1.25 ms 13MP blanking window.
    put(0x3812u, 0x00u);
    if (vts) {
        put(0x320eu, r.vtsHi);
        put(0x320fu, r.vtsLo);
    }
    if (time) {
        put(0x3e00u, r.expHi);
        put(0x3e01u, r.expMid);
        put(0x3e02u, r.expLo);
    }
    if (all) put(0x3e06u, 0x00u);
    if (gain) {
        put(r.coarseGainAddr, r.coarseGain);
        put(r.fineGainAddr,   r.fineGain);
    }
    put(0x3812u, 0x30u);
    s.sent    = r;
    s.sentAll = ok;
    return ok;
}

__attribute__((noinline))
bool configureSensorTableLocked(StreamState &s) {
    const CamId cam = s.cam;
    const bool fullRes = s.fullRes;
    const bool isFront = (cam == kCamFront);
    BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
    const uint8_t addr7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const CamRegWrite *baseTbl = isFront ? kFrontBaseInit : kRearBaseInit;
    const size_t baseN = isFront ? (sizeof(kFrontBaseInit) / sizeof(kFrontBaseInit[0]))
                                 : (sizeof(kRearBaseInit)  / sizeof(kRearBaseInit[0]));
    const CamRegWrite *modeTbl = isFront
        ? (fullRes ? kFrontMode3264x2448 : kFrontMode1632x1224)
        : (fullRes ? kRearMode4160x3120  : kRearMode2104x1560);
    const size_t modeN = isFront
        ? (fullRes ? (sizeof(kFrontMode3264x2448) / sizeof(kFrontMode3264x2448[0]))
                   : (sizeof(kFrontMode1632x1224) / sizeof(kFrontMode1632x1224[0])))
        : (fullRes ? (sizeof(kRearMode4160x3120)  / sizeof(kRearMode4160x3120[0]))
                   : (sizeof(kRearMode2104x1560)  / sizeof(kRearMode2104x1560[0])));

    uint32_t bad = 0u;
    for (size_t i = 0u; i < baseN; ++i) {
        if (!i2c.writeReg8(addr7, baseTbl[i].reg, baseTbl[i].val)) bad++;
        if (baseTbl[i].delayMs) IOSleep(baseTbl[i].delayMs);
    }
    for (size_t i = 0u; i < modeN; ++i) {
        if (!i2c.writeReg8(addr7, modeTbl[i].reg, modeTbl[i].val)) bad++;
        if (modeTbl[i].delayMs) IOSleep(modeTbl[i].delayMs);
    }
    if (!applySensorExpGainLocked(s, s.expLines, s.gainQ10)) bad++;
    sm8845_usbcon_printf("[cam] sensor %s cfg(%s): %u+%u regs bad=%u exp=%u vts=%u gainQ10=0x%x\r\n",
                         isFront ? "front" : "rear", fullRes ? "full" : "bin",
                         static_cast<uint32_t>(baseN), static_cast<uint32_t>(modeN),
                         bad, s.expLines, s.vts, s.gainQ10);
    return bad < 8u;
}

// The last stream is gone: camcc AO CBCRs, then GCC AXI branches, then BCM MM1 + CSIPHY LDOs.
__attribute__((noinline))
void camBaseOffLocked(uint32_t who) {
    if (!pipes::giveBack(&gC.base.users, who)) return;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (mmioRd32(gC.camCc.va, kAoCbcrs[i]) != gC.base.savedAoCbcr[i]) {
            mmioWr32(gC.camCc.va, kAoCbcrs[i], gC.base.savedAoCbcr[i]);
        }
    }
    mmioWr32(gC.gcc.va, kGccCamHfAxiCloneCbcr, gC.base.savedGccHfAxiClone);
    mmioWr32(gC.gcc.va, kGccCamSfAxiCbcr,      gC.base.savedGccSfAxi);
    mmioWr32(gC.gcc.va, kGccCamHfAxiCbcr,      gC.base.savedGccHfAxi);
    mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & ~1u);
    (void)opd2515_mm1_need(opd2515_rails::kCamera, 0);
    if (!camUsesRailsLocked()) camRailsLocked(false);
    (void)opd2515_rpmh_vrm_vote_client("L2I_E0", OPD_VRM_CLIENT_CAMERA, 880u, 7u, 0);
    (void)opd2515_rpmh_vrm_vote_client("L2F_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 0);
}

static inline uint8_t *slotVa(const StreamState &s, uint32_t slot) {
    return gC.shmBase[s.engine] + static_cast<size_t>(slotByteOffset(slot, s.slotBytes));
}

// Needs both locks, and the thread of the stream has ended.
__attribute__((noinline))
void streamTeardownLocked(StreamState &s) {
    const CamId cam = s.cam;
    const uint32_t who = pipes::streamUser(cam);
    const bool isFront = (cam == kCamFront);

    // 1. Stop WM[23] + CSID, then CSIPHY, then sensor stream off (exact iceland cam_down order)
    camCsidAndWmOffLocked(s);
    camPhyOffLocked(s);
    if (s.sensorStreaming) {
        BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
        (void)i2c.writeReg8(isFront ? kFrontI2cAddr7 : kRearI2cAddr7, 0x0100u, 0x00u);
        IOSleep(35);
        s.sensorStreaming = false;
    }

    // 2. SMMU window off while camera NoC clocks & MM1 still run
    smmuWindowOffLocked(s);

    // 3. Sensor power down. The stream itself keeps TITAN_TOP_GDSC on until its clocks are off: branches, power domain of the TFE,
    //    the rates back to XO, and only then the PLLs. What the other camera needs too stays on.
    if (gC.pwrMask & (1u << cam)) {
        powerDownSensorLocked(cam);
    }
    CamCcIo cc;
    pipes::clocksOff(cc, &gC.clocks, who, s.engine);
    (void)titanGiveBackLocked(who);
    camBaseOffLocked(who);

    s.active = false;
    updateShmHeaderLocked(s);
    IOLockWakeup(frameLock(s), &s.waitToken, false);
}

__attribute__((noinline))
void generatePatternFrame(uint8_t *slotBuf, uint32_t w, uint32_t h, uint32_t stride, uint64_t seq) {
    // Fast synthetic BGGR10 moving 8-bar test pattern (for Phase 4 pipeline testing without hardware light)
    static constexpr uint16_t kBarsR[8] = { 900, 900, 120, 120, 900, 900, 120, 120 };
    static constexpr uint16_t kBarsG[8] = { 900, 900, 900, 900, 120, 120, 120, 120 };
    static constexpr uint16_t kBarsB[8] = { 900, 120, 900, 120, 900, 120, 900, 120 };
    const uint32_t shift = static_cast<uint32_t>((seq * 16u) % w);
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = slotBuf + static_cast<uint64_t>(y) * stride;
        const bool oddRow = (y & 1u) != 0u;
        for (uint32_t x = 0u; x + 3u < w; x += 4u) {
            const uint32_t bar = (((x + shift) % w) * 8u) / w;
            const uint16_t p0 = oddRow ? kBarsG[bar] : kBarsB[bar];
            const uint16_t p1 = oddRow ? kBarsR[bar] : kBarsG[bar];
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = static_cast<uint8_t>(p0 >> 2);
            g[1] = static_cast<uint8_t>(p1 >> 2);
            g[2] = static_cast<uint8_t>(p0 >> 2);
            g[3] = static_cast<uint8_t>(p1 >> 2);
            g[4] = static_cast<uint8_t>((p0 & 3u) | ((p1 & 3u) << 2) | ((p0 & 3u) << 4) | ((p1 & 3u) << 6));
        }
    }
}

__attribute__((noinline))
bool pollCsidOnceLocked(StreamState &s) {
    if (!csidVa(s)) return false;
    Regs io = { csidVa(s) };
    const Events e = acknowledge(io);
    if ((e.top | e.buf | e.rdi | e.rx) == 0u) return false;
    if (e.rdi & kRdiSof)     s.sofCnt++;
    if (e.rdi & kRdiEof)     s.eofCnt++;
    if (e.rdi & kRdiRupDone) s.rupCnt++;
    s.rxBits  |= e.rx;
    s.rdiBits |= e.rdi;
    return (e.buf & kBufDoneRdi0) != 0u;
}

__attribute__((noinline))
void markSlotSentinelLocked(const StreamState &s, uint32_t slot, uint32_t frameBytes) {
    if (slot >= kCamRingSlots || frameBytes < 128u) return;
    uint8_t *p = slotVa(s, slot);
    memset(p, kCamBufFillByte, 64u);
    memset(p + (frameBytes - 64u), kCamBufFillByte, 64u);
    cacheCleanInv(p, 64u);
    cacheCleanInv(p + (frameBytes - 64u), 64u);
}

__attribute__((noinline))
bool isSlotWholeLocked(const StreamState &s, uint32_t slot, uint32_t frameBytes) {
    if (slot >= kCamRingSlots || frameBytes < 128u) return false;
    uint8_t *p = slotVa(s, slot);
    cacheCleanInv(p, 64u);
    cacheCleanInv(p + (frameBytes - 64u), 64u);
    return isRingBufferFrameWhole(p, frameBytes, kCamBufFillByte);
}

// The write engine as Opd2515CameraRing.h sees it.
struct SlotPort {
    const StreamState &s;
    uint32_t    frameBytes;
    EngineState seen;   // at look()

    bool whole(uint32_t slot) const { return isSlotWholeLocked(s, slot, frameBytes); }
    void give(uint32_t slot) const {
        markSlotSentinelLocked(s, slot, frameBytes);
        wmSetSlotAddrLocked(s, slot);
        mmioWr32(csidVa(s), kCsidAupCmd, kRdi0Bit);
        mmioWr32(csidVa(s), kCsidRupAupCmd, 1u);
    }
    void look() {
        Regs io = { tfeVa(s) };
        seen = readEngine(io);
    }
};

static inline uint64_t frameNsOf(const StreamState &s) {
    return static_cast<uint64_t>(s.vts) * (s.cam == kCamFront ? kFrontLinePs : kRearLinePs) / 1000ULL;
}

// No frame for a while. The registers were read before anything was done about it.
__attribute__((noinline))
void noFramesLocked(StreamState &s, slots::Found what, const EngineState &e) {
    const uint32_t n = (what == slots::kRestarted) ? ++s.rearmCnt : (what == slots::kSilent) ? ++s.silentCnt : ++s.waitCnt;
    if (n > 8u && (n % 20u) != 0u) return;
    sm8845_usbcon_printf(
        "[cam] %s: %s #%u after seq=%llu: %s (sof=%u eof=%u catchup=%u unreported=%u torn=%u rx=0x%x rdi=0x%x)\r\n",
        s.cam == kCamFront ? "front" : "rear", what == slots::kRestarted ? "rearm" : what == slots::kSilent ? "sensor silent" : "no frames", n,
        static_cast<unsigned long long>(s.frameSeq), whyStopped(e), s.sofCnt, s.eofCnt, s.catchupCnt,
        s.unreportedCnt, s.tornCnt, s.rxBits, s.rdiBits);
    sm8845_usbcon_printf("[cam] engine: used=0x%x last=0x%x fifo=0x%x now=0x%x irq=0x%x/0x%x ccif=0x%x overflow=0x%x size=0x%x\r\n",
                         e.used, e.last, e.fifo, e.now, e.irq0, e.irq1, e.ccif, e.overflow, e.size);
}

// Autofocus: gC.af belongs to the stream of the rear camera and is under its lock.
bool rearStreamsLocked() {
    const StreamState &s = gC.st[kCamRear];
    return s.active && !s.stopReq && s.sensorStreaming;
}

// A motor that does not answer costs this stream its autofocus, not its pictures.
__attribute__((noinline))
void afBeginLocked(af::AfMode mode) {
    MotorBus bus;
    if (af::beginFocus(&gC.af, bus, mode)) return;
    sm8845_usbcon_printf("[cam] af: the focus motor does not answer, no autofocus in this stream\r\n");
}

// Autofocus for one published frame. The measurement runs without the lock; what follows is at most one write to the motor.
__attribute__((noinline))
void afOnFrame(const uint8_t *frame, uint32_t w, uint32_t h, uint32_t stride, uint32_t black, bool exposureRests) {
    const uint32_t packed = __atomic_load_n(&gTap[kCamRear].roi, __ATOMIC_RELAXED);
    const uint32_t ux = (packed >> 8) & 0xffu;
    const uint32_t uy = packed & 0xffu;
    uint32_t sx = 50u, sy = 50u;
    mapUprightPctToSensorPct(kCamRear, currentDisplayRotDeg(), ux, uy, false, &sx, &sy);
    const af::AfMeasure m = af::measureSharpnessRoi(frame, w, h, stride, black, sx, sy);
    IOLock *lock = frameLock(gC.st[kCamRear]);
    IOLockLock(lock);
    if (rearStreamsLocked() && af::focusRuns(gC.af)) {
        MotorBus bus;
        if (!af::focusFrame(&gC.af, bus, m, exposureRests)) {
            sm8845_usbcon_printf("[cam] af: the focus motor stopped answering at %u, no autofocus in this stream\r\n",
                                 gC.af.motor.pos);
        }
    }
    IOLockUnlock(lock);
}

// The setting camera.auto, for every frame. The measurement runs without the lock; it takes about 0.1 ms. `hold`: the focus is
// being searched.
__attribute__((noinline))
void autoOnFrame(StreamState &s, const uint8_t *frame, uint32_t w, uint32_t h, uint32_t stride, uint32_t black, uint64_t seq, bool hold) {
    const CamId cam = s.cam;
    AutoExposure &a = gC.autoEx[cam];
    ae::measure(frame, w, h, stride, black, &a.stats);

    IOLockLock(frameLock(s));
    if (s.active && !s.stopReq) {
        const ae::Sensor sensor = { cam == kCamFront ? kFrontLinePs : kRearLinePs, s.baseVts };
        ae::Control &c = a.control;
        ae::Spot spot = {};
        if (__atomic_load_n(&gTap[cam].active, __ATOMIC_RELAXED) != 0u) {
            const uint32_t packed = __atomic_load_n(&gTap[cam].roi, __ATOMIC_RELAXED);
            spot.on = true;
            mapUprightPctToSensorPct(cam, currentDisplayRotDeg(), (packed >> 8) & 0xffu, packed & 0xffu, false, &spot.xPct, &spot.yPct);
        }
        if (!a.begun) ae::begin(&c, sensor, s.expLines, s.gainQ10, gC.foundHz);
        a.begun = true;
        const uint8_t hz = c.hz;
        const ae::Step step = ae::onFrame(&c, static_cast<uint8_t>(gC.mains), sensor, a.stats, seq, hold, spot);
        gC.foundHz = c.hz;
        if (c.hz != hz) {
            sm8845_usbcon_printf("[cam] lamps on %u Hz mains (bands %u of 1000)\r\n", c.hz, c.lamps.permille[c.hz == 50u ? 0 : 1]);
        }
        if (step.write || step.writeVts) {
            s.vts = step.vts;
            if (applySensorExpGainLocked(s, step.ask.lines, step.ask.gain, step.writeVts)) {
                s.expLines = step.ask.lines;
                s.gainQ10  = step.ask.gain;
            } else {        // nobody knows what the sensor has now: all of it again, and a fresh beginning with the next frame
                a.errors++;
                s.vts = s.baseVts;
                (void)applySensorExpGainLocked(s, s.expLines, s.gainQ10);
                a.begun = false;
            }
        }
    }
    IOLockUnlock(frameLock(s));
}

// Back to the frame length of the mode when the setting is switched off while frames were longer.
__attribute__((noinline))
void autoEndLocked(StreamState &s) {
    gC.autoEx[s.cam].begun = false;
    if (s.vts == s.baseVts) return;
    s.vts = s.baseVts;
    (void)applySensorExpGainLocked(s, s.expLines, s.gainQ10);
}

// What irqs::sleepForWork() asks. Only the thread of the stream uses it, and every stop waits for that thread, so the clocks are on.
struct LinePort {
    uint32_t engine;

    CamLine &line() const { return gLine[engine]; }
    bool kicked() const { return __atomic_load_n(&line().kick, __ATOMIC_ACQUIRE) != 0u; }
    bool entries() const { return (mmioRd32(gC.csid[engine].va, kCsidBufStatus) & kBufDoneRdi0) != 0u; }
    void arm() const {
        if (__atomic_exchange_n(&line().closed, 0u, __ATOMIC_ACQ_REL) != 0u) (void)armcpu_spi_mask(pipes::kEngines[engine].intid, false);
    }
    void pause() const { IOSleep(1); }
    uint64_t interrupts() const { return __atomic_load_n(&line().taken, __ATOMIC_ACQUIRE); }
    bool wait(uint32_t ms) const {
        assert_wait_timeout(reinterpret_cast<event_t>(&line().kick), THREAD_UNINT, ms, NSEC_PER_MSEC);
        if (kicked()) (void)clear_wait(current_thread(), THREAD_AWAKENED);
        (void)thread_block(THREAD_CONTINUE_NULL);
        return kicked();
    }
};

// Until the next look at the receiver, without the lock.
__attribute__((noinline))
void workerRest(uint32_t engine, bool irq, uint32_t ms) {
    if (!irq) {
        IOSleep(1);
        return;
    }
    LinePort port = { engine };
    irqs::Watch &watch = port.line().watch;
    const uint32_t before = watch.inARow;
    if (irqs::sleepForWork(watch, port, ms) == irqs::Slept::lost && before == 0u) {
        sm8845_usbcon_printf("[cam] an interrupt of receiver %u was lost (%u so far)\r\n", engine, watch.lost);
    }
}

__attribute__((noinline))
void streamWorkerThread(void *stream, wait_result_t) {
    StreamState &s = *static_cast<StreamState *>(stream);
    uint32_t aeCounter = 0u;
    bool     aeRests   = false;
    for (;;) {
        __atomic_store_n(&gLine[s.engine].kick, 0u, __ATOMIC_RELEASE);   // who asks for a stop does so before the kick
        IOLockLock(frameLock(s));
        if (!s.active || s.stopReq) {
            s.threadRunning = false;
            IOLockWakeup(frameLock(s), &s.waitToken, false);
            IOLockUnlock(frameLock(s));
            thread_terminate(current_thread());
            return;
        }
        if (s.patternMode) {
            const uint32_t slot = slots::nextSlot(s.book);
            if (slot == slots::kNoSlot) {   // cannot be: the engine has no slot in a stream that began with the pattern
                IOLockUnlock(frameLock(s));
                IOSleep(33);
                continue;
            }
            generatePatternFrame(slotVa(s, slot), s.width, s.height, s.stride, s.frameSeq + 1u);
            s.latestSlot  = slot;
            s.lastFrameNs = nowNs();
            s.frameSeq    = slots::publish(&s.book, slot, s.lastFrameNs);
            updateShmHeaderLocked(s);
            IOLockWakeup(frameLock(s), &s.waitToken, false);
            IOLockUnlock(frameLock(s));
            IOSleep(33);
            continue;
        }

        const uint32_t frameBytes = s.stride * s.height;
        const uint64_t frameNs = frameNsOf(s);
        SlotPort port = { s, frameBytes, {} };
        const bool reported = pollCsidOnceLocked(s);
        const uint64_t now = nowNs();
        const slots::Turn t = slots::turn(&s.book, port, reported, s.sofCnt, now, frameNs);
        s.tornCnt += t.torn;
        if (t.found != slots::kFrames) {
            if (t.found != slots::kNothing && t.found != slots::kTorn) noFramesLocked(s, t.found, port.seen);
            const bool     irq = s.irq;
            const uint32_t ms  = slots::restMs(s.book, now, frameNs);
            IOLockUnlock(frameLock(s));
            if (!reported) workerRest(s.engine, irq, ms);
            continue;
        }
        s.catchupCnt += t.frames - 1u;
        if (t.unreported) s.unreportedCnt++;

        const uint32_t w    = s.width;
        const uint32_t h    = s.height;
        const uint32_t strd = s.stride;
        const uint32_t bl   = s.blackLevel;
        const uint32_t vts  = s.vts;
        const CamId    cam  = s.cam;
        const uint32_t burst = __atomic_load_n(&gTap[cam].burst, __ATOMIC_RELAXED);
        const uint32_t aeDiv = (burst > 0u) ? 2u : (s.fullRes ? 4u : 6u);
        const bool     doAe = ((++aeCounter % aeDiv) == 0u);
        uint32_t newExp     = s.expLines;
        uint32_t newGain    = s.gainQ10;

        // Every frame goes to the readers at once, before the exposure is looked at and set. The cache is cleaned without the
        // lock (2.5 to 15.5 MiB), so that wait_frame, cam status and a stop do not wait for it.
        const uint8_t *slotPtr = nullptr;
        for (uint32_t k = 0u; k < t.frames && s.active && !s.stopReq; ++k) {
            slotPtr = slotVa(s, t.slot[k]);
            IOLockUnlock(frameLock(s));
            cacheCleanInv(slotPtr, frameBytes);
            IOLockLock(frameLock(s));
            if (!s.active || s.stopReq) break;
            s.latestSlot  = t.slot[k];
            s.lastFrameNs = nowNs() - (t.frames - 1u - k) * frameNs;
            s.frameSeq    = slots::publish(&s.book, s.latestSlot, s.lastFrameNs);
            slots::fill(&s.book, port);
            (void)smmuReadFsrLocked(s);
            updateShmHeaderLocked(s);
            IOLockWakeup(frameLock(s), &s.waitToken, false);
        }
        if (!s.active || s.stopReq) {   // the turn above ends the thread
            IOLockUnlock(frameLock(s));
            continue;
        }
        const bool     aeHeld = cam == kCamRear && af::focusRuns(gC.af) && af::holdsExposure(gC.af.search);
        const af::FrameWork work = af::frameWork(&gC.af, cam == kCamRear, doAe, &aeRests);
        const uint64_t seq = s.frameSeq;
        const bool automatic = gC.autoWant != 0u && gC.autoEx != nullptr;
        if (!automatic && gC.autoEx && gC.autoEx[cam].begun) {
            autoEndLocked(s);
            aeRests = false;
        }
        IOLockUnlock(frameLock(s));

        // Run ultra-fast subsampled flicker-free damped AE (<0.05 ms) AFTER userspace is already debayering!
        // Uses 75% tap ROI + 25% full-frame weighted metering when user tapped screen (both Front & Rear).
        bool aeMoved = false;
        if (automatic) {
            if (doAe && burst > 0u) __atomic_sub_fetch(&gTap[cam].burst, 1u, __ATOMIC_RELAXED);   // else only the focus looks at it
            autoOnFrame(s, slotPtr, w, h, strd, bl, seq, aeHeld);
            aeRests = ae::steadyEnough(gC.autoEx[cam].control);
        } else if (work.exposure) {
            uint32_t gMean8 = 0u;
            if (__atomic_load_n(&gTap[cam].active, __ATOMIC_RELAXED) != 0u) {
                const uint32_t packed = __atomic_load_n(&gTap[cam].roi, __ATOMIC_RELAXED);
                uint32_t sx = 50u, sy = 50u;
                mapUprightPctToSensorPct(cam, currentDisplayRotDeg(),
                                         (packed >> 8) & 0xffu, packed & 0xffu,
                                         false, &sx, &sy);
                gMean8 = measureRaw10GreenMean8Roi(slotPtr, w, h, strd, bl, sx, sy);
            } else {
                gMean8 = measureRaw10GreenMean8(slotPtr, w, h, strd, bl);
            }
            const uint32_t bandLines = (cam == kCamFront) ? 500u : 640u;
            const bool tight = (burst > 0u);
            if (burst > 0u) __atomic_sub_fetch(&gTap[cam].burst, 1u, __ATOMIC_RELAXED);
            aeMoved = stepAutoExposureSmooth(&newExp, &newGain, vts, gMean8, bandLines, tight);
            aeRests = !aeMoved;
            IOLockLock(frameLock(s));
            if (s.active && !s.stopReq) {
                s.lastGreenMean8 = gMean8;
                if (aeMoved && applySensorExpGainLocked(s, newExp, newGain, false)) {
                    s.expLines = newExp;
                    s.gainQ10  = newGain;
                }
            }
            IOLockUnlock(frameLock(s));
        }
        // The exposure moves in larger steps without the setting: the lens is not looked after in the same turn.
        if (work.lens && !aeMoved) afOnFrame(slotPtr, w, h, strd, bl, aeRests);
    }
}

// Steps 1 to 3 of a start: supplies, bus vote, the clocks in front of the camera block. Only for the first stream.
__attribute__((noinline))
void camBaseSwitchOnLocked() {
    // 1. Power + BCM MM1 + CSIPHY LDOs
    camRailsLocked(true);
    (void)opd2515_mm1_need(opd2515_rails::kCamera, 1);
    (void)opd2515_rpmh_vrm_vote_client("L2F_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote_client("L2I_E0", OPD_VRM_CLIENT_CAMERA,  880u, 7u, 1);

    // 2. GCC camera branches (save AXI values so teardown restores cleanly)
    mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
    mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
    mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
    (void)waitMask(gC.gcc.va, kGccCamAhbCbcr, 1u << 31, 0u, 2000u);
    gC.base.savedGccHfAxi      = mmioRd32(gC.gcc.va, kGccCamHfAxiCbcr);
    gC.base.savedGccSfAxi      = mmioRd32(gC.gcc.va, kGccCamSfAxiCbcr);
    gC.base.savedGccHfAxiClone = mmioRd32(gC.gcc.va, kGccCamHfAxiCloneCbcr);
    mmioWr32(gC.gcc.va, kGccCamHfAxiCbcr,      gC.base.savedGccHfAxi      | 1u);
    mmioWr32(gC.gcc.va, kGccCamSfAxiCbcr,      gC.base.savedGccSfAxi      | 1u);
    mmioWr32(gC.gcc.va, kGccCamHfAxiCloneCbcr, gC.base.savedGccHfAxiClone | 1u);
    (void)waitMask(gC.gcc.va, kGccCamHfAxiCbcr, 1u << 31, 0u, 2000u);

    // 3. camcc always-on CBCRs (saved!)
    for (uint32_t i = 0u; i < 4u; ++i) {
        gC.base.savedAoCbcr[i] = mmioRd32(gC.camCc.va, kAoCbcrs[i]);
        mmioWr32(gC.camCc.va, kAoCbcrs[i], gC.base.savedAoCbcr[i] | 1u);
    }
}

// Everything from the supplies to the first frame. After a failure the caller tears down what is on.
__attribute__((noinline))
bool pipelineOnLocked(StreamState &s) {
    const CamId cam = s.cam;
    const bool isFront = (cam == kCamFront);
    const uint32_t who = pipes::streamUser(cam);
    if (!gC.gcc.open(kGccPa, kGccMapSize) || !gC.camCc.open(kCamCcPa, 0x30000u)) return false;
    if (pipes::take(&gC.base.users, who)) camBaseSwitchOnLocked();
    if (!titanTakeLocked(who)) {
        sm8845_usbcon_printf("[cam] stream: TITAN_TOP_GDSC failed\r\n");
        return false;
    }

    // 4. PLLs, rates, power domain and branches of this camera and its receiver (saved before, so teardown restores cleanly)
    CamCcIo cc;
    uint32_t at = 0u;
    const pipes::ClockResult r = pipes::clocksOn(cc, &gC.clocks, who, pipes::needsOf(cam, s.engine), s.engine, &at);
    if (r != pipes::kClocksOn) {
        static constexpr const char *kWhat[] = { "", "PLL", "clock rate", "power domain", "clock branch" };
        sm8845_usbcon_printf("[cam] stream: %s 0x%x failed (0x%x)\r\n", kWhat[r], at, mmioRd32(gC.camCc.va, at));
        return false;
    }

    // 5. Dynamic SMMU window (CB in [10..77], SMR in [16..127], SID 0x1c00)
    if (!smmuWindowOnLocked(s)) return false;

    // 6. Sensor power up + register table programming
    uint16_t cid = 0u;
    if (!powerUpSensorLocked(cam, &cid) || !configureSensorTableLocked(s)) {
        sm8845_usbcon_printf("[cam] stream: sensor %s init failed (cid=0x%04x)\r\n",
                             isFront ? "front" : "rear", cid);
        return false;
    }
    if (!isFront) afBeginLocked(gC.af.off ? af::kAfOff : af::kAfOn);
    shareShadingLocked(cam);

    // 7. Arm WM[23] + CSID + CSIPHY2/0, then trigger sensor STREAM ON (0x0100 = 1)
    if (!camCsidAndWmOnLocked(s) || !camPhyOnLocked(s)) return false;
    BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
    if (!i2c.writeReg8(isFront ? kFrontI2cAddr7 : kRearI2cAddr7, 0x0100u, 0x01u)) {
        sm8845_usbcon_printf("[cam] stream: 0x0100=1 NACK\r\n");
        return false;
    }
    s.sensorStreaming = true;
    return true;
}

__attribute__((noinline))
bool startWorkerLocked(StreamState &s) {
    s.active        = true;
    s.stopReq       = false;
    s.threadRunning = true;
    s.book.lastNs   = nowNs();
    updateShmHeaderLocked(s);

    thread_t th = nullptr;
    if (kernel_thread_start(streamWorkerThread, &s, &th) != KERN_SUCCESS) {
        s.threadRunning = false;
        return false;
    }
    thread_deallocate(th);
    return true;
}

// Needs both locks.
__attribute__((noinline))
bool startOneLocked(StreamState &s, CamId cam, uint32_t engine, bool fullRes) {
    if (engine >= pipes::kEngineCount) return false;
    if (!ensureShmAllocatedLocked() || !ringAllocLocked(engine)) {
        sm8845_usbcon_printf("[cam] stream: 64 MiB ring alloc failed\r\n");
        return false;
    }

    const bool isFront = (cam == kCamFront);
    bzero(&s, sizeof(s));
    if (++gC.streamNo == 0u) gC.streamNo = 1u;   // 0 means none
    gC.last       = cam;
    s.no          = gC.streamNo;
    s.engine      = engine;
    s.cam         = cam;
    s.fullRes     = fullRes;
    s.patternMode = gC.pattern;
    s.width       = isFront ? (fullRes ? kFrontFullW : kFrontBinW)
                            : (fullRes ? kRearFullW  : kRearBinW);
    s.height      = isFront ? (fullRes ? kFrontFullH : kFrontBinH)
                            : (fullRes ? kRearFullH  : kRearBinH);
    s.stride      = raw10Stride16(s.width);
    s.slotBytes   = activeSlotBytesForMode(fullRes);
    const uint32_t defaultVts = isFront
        ? (fullRes ? kFrontDefaultVts : kFrontBinVts30)
        : (fullRes ? kRearDefaultVts  : kRearBinVts30);
    s.vts         = (gC.vtsOverride > 0) ? static_cast<uint32_t>(gC.vtsOverride) : defaultVts;
    s.baseVts     = s.vts;
    s.blackLevel  = isFront ? 65u : 64u;
    __atomic_store_n(&gTap[cam].roi, kTapCentre, __ATOMIC_RELAXED);
    __atomic_store_n(&gTap[cam].active, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gTap[cam].burst, 0u, __ATOMIC_RELAXED);
    // Start on exact 50 Hz (10 ms) multiples: Rear 1920/1280 lines (30/20 ms), Front 1500/1000 lines (30/20 ms)
    s.expLines    = isFront ? (fullRes ? 1500u : 1000u) : (fullRes ? 1920u : 1280u);
    s.gainQ10     = 0x1000u; // 4x initial analog gain
    if (gC.autoEx) gC.autoEx[cam].begun = false;

    // Fill active frame extent (+64 KiB guard) with 0xa5 sentinel
    const uint32_t frameBytes = s.stride * s.height;
    const uint32_t stampBytes = (frameBytes + 0x10000u <= s.slotBytes) ? (frameBytes + 0x10000u) : s.slotBytes;
    for (uint32_t i = 0u; i < kCamRingSlots; ++i) {
        memset(slotVa(s, i), kCamBufFillByte, stampBytes);
        cacheCleanInv(slotVa(s, i), stampBytes);
    }

    if ((!s.patternMode && !pipelineOnLocked(s)) || !startWorkerLocked(s)) {
        streamTeardownLocked(s);
        return false;
    }
    sm8845_usbcon_printf("[cam] stream ON %s %ux%u stride=%u receiver=%u smmu(cb=%u smr=%u) pat=%u irq=%u\r\n",
                         isFront ? "front" : "rear", s.width, s.height, s.stride, s.engine,
                         gC.smmuCtx.bank, gC.smmuCtx.smr, s.patternMode ? 1u : 0u, s.irq ? 1u : 0u);
    return true;
}

// What stops::stopStream() and stops::goesOn() ask, with both locks held. Only that of the stream is given away: the thread never waits
// for gC.lock, and nobody else can start or stop a camera meanwhile.
struct StopPort {
    StreamState &s;
    bool fullRes, beside;   // the wanted stream, for goesOn()
    bool     running() const { return s.active; }
    uint32_t number() const { return s.no; }
    bool     threadRuns() const { return s.threadRunning; }
    bool     stopping() const { return s.stopReq; }
    bool     wanted() const { return s.fullRes == fullRes && (beside || s.engine == 0u); }
    void ask() const {
        s.stopReq = true;
        lineKick(s.engine);
    }
    void rest(uint32_t n) const {
        IOLockUnlock(frameLock(s));
        if (stops::tellsWait(n)) {
            sm8845_usbcon_printf("[cam] the thread of the %s camera has not ended for %u ms, still waiting\r\n",
                                 s.cam == kCamFront ? "front" : "rear", n * stops::kRestMs);
        }
        IOSleep(stops::kRestMs);
        IOLockLock(frameLock(s));
    }
    void tearDown() const { streamTeardownLocked(s); }
};

// Needs gC.lock only, and keeps it.
__attribute__((noinline))
void stopStreamLocked(StreamState &s) {
    IOLockLock(frameLock(s));
    StopPort port = { s, false, false };
    stops::stopStream(port);
    IOLockUnlock(frameLock(s));
}

// Needs gC.lock only. `beside`: who asks can deal with two cameras, so the other one goes on. Who cannot knows only the first ring.
// A camera that runs in the other mode starts again. The setting camera.both is not looked at here: a program has asked kCamUcGetCaps
// once and keeps to the answer. If it changed while the program runs, the program would not notice that a camera was taken from it.
__attribute__((noinline))
bool startStreamLocked(CamId cam, bool beside, bool fullRes) {
    StreamState &s = gC.st[cam];
    StreamState &other = gC.st[cam == kCamFront ? kCamRear : kCamFront];
    if (!beside) stopStreamLocked(other);
    IOLockLock(frameLock(s));
    StopPort port = { s, fullRes, beside };
    const bool ok = stops::goesOn(port) || startOneLocked(s, cam, pipes::pickEngine(other.active ? 1u << other.engine : 0u), fullRes);
    IOLockUnlock(frameLock(s));
    return ok;
}

// Both cameras, whoever uses them.
__attribute__((noinline))
void allOffLocked() {
    for (StreamState &s : gC.st) {
        stopStreamLocked(s);
        IOLockLock(frameLock(s));
        if (gC.pwrMask & (1u << s.cam)) powerDownSensorLocked(s.cam);
        IOLockUnlock(frameLock(s));
    }
}

__attribute__((noinline))
void grabFramesUnlocked(CamId cam, uint32_t wantFrames, bool fullRes = false) {
    if (wantFrames < 2u) wantFrames = 2u;
    if (wantFrames > 30u) wantFrames = 30u;
    const char *name = (cam == kCamFront) ? "front" : "rear";
    StreamState &s = gC.st[cam];

    IOLockLock(gC.lock);
    const bool ok = startStreamLocked(cam, gC.both != 0u, fullRes);
    IOLockUnlock(gC.lock);
    if (!ok) {
        sm8845_usbcon_printf("[cam] grab %s(%s): startStream FAILED\r\n", name, fullRes ? "full" : "bin");
        return;
    }

    const uint64_t t0 = nowNs();
    uint64_t seq = 0u;
    for (uint32_t waitMs = 0u; waitMs < 3500u; waitMs += 20u) {
        IOLockLock(frameLock(s));
        seq = s.frameSeq;
        IOLockUnlock(frameLock(s));
        if (seq >= wantFrames) break;
        IOSleep(20);
    }
    const uint64_t elapsedMs = (nowNs() - t0) / 1000000ULL;

    IOLockLock(gC.lock);
    IOLockLock(frameLock(s));
    const uint32_t slot   = s.latestSlot;
    const uint32_t w      = s.width;
    const uint32_t h      = s.height;
    const uint32_t stride = s.stride;
    const uint32_t bl     = s.blackLevel;
    const uint32_t sof    = s.sofCnt;
    const uint32_t eof    = s.eofCnt;
    const uint32_t rup    = s.rupCnt;
    const uint32_t rxB    = s.rxBits;
    const uint32_t rdiB   = s.rdiBits;
    const uint32_t fsr    = smmuReadFsrLocked(s);
    const uint32_t bank   = gC.smmuCtx.bank;
    const uint32_t smr    = gC.smmuCtx.smr;
    const uint32_t slotBytes = sanitizeSlotBytes(s.slotBytes);
    const uint8_t *frame  = slotVa(s, slot);

    const uint32_t expectedBytes = stride * h;
    uint32_t extent = (expectedBytes + 0x10000u <= slotBytes) ? (expectedBytes + 0x10000u) : slotBytes;
    while (extent > 0u && frame[extent - 1u] == kCamBufFillByte) extent--;
    measureRaw10Frame(frame, w, h, stride, bl, 4u, &gBayStats);

    const uint32_t fps10 = (elapsedMs > 0ULL && seq > 0ULL)
        ? static_cast<uint32_t>((seq * 10000ULL) / elapsedMs) : 0u;

    sm8845_usbcon_printf(
        "[cam] grab %s: frames=%llu/%u in %llums (%u.%u fps) sof=%u eof=%u rup=%u rx=0x%x rdi=0x%x "
        "smmu(cb=%u smr=%u fsr=0x%x) slot=%u extent=%u/%u first=%02x%02x%02x%02x%02x\r\n",
        name, static_cast<unsigned long long>(seq), wantFrames, static_cast<unsigned long long>(elapsedMs),
        fps10 / 10u, fps10 % 10u, sof, eof, rup, rxB, rdiB, bank, smr, fsr,
        slot, extent, expectedBytes, frame[0], frame[1], frame[2], frame[3], frame[4]);
    sm8845_usbcon_printf(
        "[cam] grab %s stats: B=%u/%u.%u/%u Gb=%u/%u.%u/%u Gr=%u/%u.%u/%u R=%u/%u.%u/%u gMean8=%u\r\n",
        name,
        gBayStats.min[0], gBayStats.mean10[0] / 10u, gBayStats.mean10[0] % 10u, gBayStats.max[0],
        gBayStats.min[1], gBayStats.mean10[1] / 10u, gBayStats.mean10[1] % 10u, gBayStats.max[1],
        gBayStats.min[2], gBayStats.mean10[2] / 10u, gBayStats.mean10[2] % 10u, gBayStats.max[2],
        gBayStats.min[3], gBayStats.mean10[3] / 10u, gBayStats.mean10[3] % 10u, gBayStats.max[3],
        gBayStats.greenMean8);

    // Rich live diagnostic if 0 frames arrived (single-boot observability)
    if (seq == 0ULL && !s.patternMode) {
        const bool isFront = (cam == kCamFront);
        BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
        const uint8_t a7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
        uint8_t r0100 = 0xffu, r36e9 = 0xffu, r37f9 = 0xffu;
        (void)i2c.readReg16(a7, 0x0100u, &r0100, 1u);
        (void)i2c.readReg16(a7, 0x36e9u, &r36e9, 1u);
        (void)i2c.readReg16(a7, 0x37f9u, &r37f9, 1u);
        MmioWin *phyW = isFront ? &gC.csiphy2 : &gC.csiphy0;
        sm8845_usbcon_printf(
            "[cam] diag %s: sens(0100=%02x 36e9=%02x 37f9=%02x) phy(c0=%x s0=%x s1=%x s2=%x s3=%x 1184=%x) "
            "csid(top=%x rx=%x hdr=%x rdi=%x) wm(cfg=%x addr=%x)\r\n",
            name, r0100, r36e9, r37f9,
            phyW->va ? mmioRd32(phyW->va, kPhyCtrlBase) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 0u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 4u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 8u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 12u) : 0u,
            phyW->va ? mmioRd32(phyW->va, 0x1184u) : 0u,
            csidVa(s) ? mmioRd32(csidVa(s), kCsidTopStatus) : 0u,
            csidVa(s) ? mmioRd32(csidVa(s), kCsidRxStatus) : 0u,
            csidVa(s) ? mmioRd32(csidVa(s), 0x8a0u) : 0u,
            csidVa(s) ? mmioRd32(csidVa(s), kCsidRdiStatus) : 0u,
            tfeVa(s) ? mmioRd32(tfeVa(s), kVfeWm23) : 0u,
            tfeVa(s) ? mmioRd32(tfeVa(s), kVfeWm23 + 4u) : 0u);
    }

    // 48x12 ASCII thumbnail of green channel
    if (seq > 0ULL && extent > 0u) {
        static constexpr char kShade[] = " .:-=+*#%@";
        uint32_t white = (gBayStats.max[1] > bl) ? (gBayStats.max[1] - bl) : 1u;
        if (white < 32u) white = 32u;
        for (uint32_t ty = 0u; ty < 12u; ++ty) {
            const uint32_t y0 = ty * (h / 12u);
            for (uint32_t tx = 0u; tx < 48u; ++tx) {
                const uint32_t x0 = tx * (w / 48u);
                const uint8_t *row = frame + static_cast<uint64_t>(y0 & ~1u) * stride;
                const uint32_t v = raw10UnpackPixel(row, x0 | 1u);
                const uint32_t lv = (v > bl) ? (v - bl) : 0u;
                uint32_t idx = (lv * 9u) / white;
                if (idx > 9u) idx = 9u;
                gThumbLine[tx] = kShade[idx];
            }
            gThumbLine[48] = '\0';
            sm8845_usbcon_printf("[cam] thumb |%s|\r\n", gThumbLine);
        }
    }
    IOLockUnlock(frameLock(s));

    stopStreamLocked(s);
    const bool pass = (seq >= 2ULL) && (extent >= (w * 10u / 8u) * h / 2u) && ((fsr & ~0x600u) == 0u) && ((gC.pwrMask & (1u << cam)) == 0u);
    sm8845_usbcon_printf("[cam] grab %s done: pwrAfter=%u titanGdsc=%u %s\r\n",
                         name, gC.pwrMask, gC.titanGdscOn ? 1u : 0u, pass ? "OK" : "FAIL");
    IOLockUnlock(gC.lock);
}

// ---- Phase 2 Read-Only Probe & Survey ----
__attribute__((noinline))
void probeSensorLocked(CamId cam) {
    const bool isFront = (cam == kCamFront);
    const char *name = isFront ? "front" : "rear";
    const uint16_t expectId = isFront ? kSc820csChipId : kSc1320csChipId;
    if (gC.st[cam].active) {
        sm8845_usbcon_printf("[cam] probe %s: it is streaming, stop it first\r\n", name);
        return;
    }

    uint16_t chipId = 0u;
    const bool ok = powerUpSensorLocked(cam, &chipId);
    TlmmPin *mclk = isFront ? &gC.fMclk : &gC.rMclk;
    uint8_t vanaOn44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOn44);
    const uint32_t mclkCbcrOn = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, isFront ? kMclk4CbcrOff : kMclk2CbcrOff) : 0u;
    uint32_t mclkOnes = 0u;
    for (int i = 0; i < 200; ++i) mclkOnes += mclk->readIn();

    powerDownSensorLocked(cam);
    gC.probeCount++;

    uint8_t vanaOff44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOff44);
    sm8845_usbcon_printf(
        "[cam] probe %s: mclk(cbcr=0x%x pin=%u/200) vana44(on=0x%02x off=0x%02x) "
        "addr7=0x%02x chipId=0x%04x(exp=0x%04x) pwrAfter=%u %s\r\n",
        name, mclkCbcrOn, mclkOnes, vanaOn44, vanaOff44,
        isFront ? gC.frontAddr7Found : gC.rearAddr7Found, chipId, expectId,
        gC.pwrMask, (ok && chipId == expectId) ? "OK" : "FAIL");
}

__attribute__((noinline))
void surveyCamCcLocked() {
    if (!gC.gcc.open(kGccPa, kGccMapSize) || !gC.camCc.open(kCamCcPa, 0x30000u)) return;
    const bool idle = !camUsesRailsLocked();    // else the rails are up already, and higher
    const int rails = idle ? opd2515_rail_need(opd2515_rails::kCamera, opd2515_rails::kNom, opd2515_rails::kNom, 0u) : 0;
    sm8845_usbcon_printf(
        "[cam] camcc: rails=%d pll0(m=0x%x L=0x%x) pll3(m=0x%x L=0x%x) pll4(m=0x%x L=0x%x) tfe0G=0x%x tfe1G=0x%x titanG=0x%x\r\n",
        rails,
        mmioRd32(gC.camCc.va, 0x0000u), mmioRd32(gC.camCc.va, 0x0010u),
        mmioRd32(gC.camCc.va, 0x3000u), mmioRd32(gC.camCc.va, 0x3010u),
        mmioRd32(gC.camCc.va, 0x4000u), mmioRd32(gC.camCc.va, 0x4010u),
        mmioRd32(gC.camCc.va, pipes::kEngines[0].gdsc), mmioRd32(gC.camCc.va, pipes::kEngines[1].gdsc),
        mmioRd32(gC.camCc.va, kCamCcTitanGdscOff));
    if (idle) camRailsLocked(false);
}

// The setting camera.af. A running stream follows at once. Off lets the lens down in steps and gives the lock away in between,
// so that the pictures go on.
__attribute__((noinline))
void afSetUnlocked(bool on) {
    IOLockLock(frameLock(gC.st[kCamRear]));
    gC.af.off = !on;
    if (!on) af::endSearch(&gC.af.search);
    else if (rearStreamsLocked()) afBeginLocked(af::kAfOn);
    IOLockUnlock(frameLock(gC.st[kCamRear]));
    for (uint32_t i = 0u; !on; ++i) {
        IOLockLock(frameLock(gC.st[kCamRear]));
        MotorBus bus;
        const bool more = !af::focusRuns(gC.af) && af::motorPark(&gC.af.motor, bus, i);
        IOLockUnlock(frameLock(gC.st[kCamRear]));
        if (!more) break;
        IOSleep(af::kParkStepMs);
    }
}

// "cam af": the numbers. "once" and "pos" are for tests by hand: they count for this stream, the setting stays as it is.
__attribute__((noinline))
void cmdCamAf(const char *arg) {
    if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
        afSetUnlocked(arg[1] == 'n');
        arg += strlen(arg);
    }
    uint32_t dac = 0u;
    const bool once = strcmp(arg, "once") == 0;
    const bool pos  = strncmp(arg, "pos ", 4) == 0 && af::parseDac(arg + 4, af::kMotorDacMax, &dac);

    IOLockLock(frameLock(gC.st[kCamRear]));
    const af::Motor &m = gC.af.motor;
    const af::AfSearch &s = gC.af.search;
    bool steps = false;
    if ((once || pos) && !rearStreamsLocked()) {
        sm8845_usbcon_printf("[cam] af: the rear camera is not streaming\r\n");
    } else if (once) {
        afBeginLocked(af::kAfOnce);
    } else if (pos) {
        MotorBus bus;
        af::endSearch(&gC.af.search);
        const bool ok = af::motorOn(&gC.af.motor, bus) && af::motorMove(&gC.af.motor, bus, dac);
        sm8845_usbcon_printf("[cam] af pos %u: %s\r\n", dac, ok ? "OK" : "FAIL (outside the range, or no answer)");
    } else if (*arg != '\0') {
        sm8845_usbcon_printf("[cam] usage: cam af [on|off|once|pos <0..%u>]\r\n", af::kMotorDacMax);
    } else {
        steps = true;
        sm8845_usbcon_printf(
            "[cam] af=%u motor=%u pos=%u range=%u..%u (%s %02x%02x %02x%02x) moves=%u refused=%u errors: cal=%u init=%u move=%u park=%u\r\n",
            gC.af.off ? 0u : 1u, m.on ? 1u : 0u, m.pos, m.range.lo, m.range.hi,
            m.range.calibrated ? "calibrated" : "stock default", m.cal[0], m.cal[1], m.cal[2], m.cal[3],
            m.moves, m.refused, m.calErr, m.initErr, m.moveErr, m.parkErr);
        sm8845_usbcon_printf(
            "[cam] af mode=%u phase=%u focused=%u sharp=%u ref=%u sweeps=%u found=%u already=%u turns=%u flat=%u disturbed=%u dark=%u\r\n",
            s.mode, s.phase, s.focused ? 1u : 0u, s.last, s.ref, s.sweeps, s.found, s.already, s.turns, s.flat,
            s.disturbed, s.gaveUp);
    }
    IOLockUnlock(frameLock(gC.st[kCamRear]));

    // The latest search, look by look: 2 trim, 3 climb, 7 last look. Up to 48 lines, so they are printed without the lock.
    for (uint32_t i = 0u; steps; ++i) {
        IOLockLock(frameLock(gC.st[kCamRear]));
        steps = i < s.trailN;
        const af::AfSample look = steps ? s.trail[i] : af::AfSample{};
        IOLockUnlock(frameLock(gC.st[kCamRear]));
        if (steps) sm8845_usbcon_printf("[cam] af step %u: %u -> %u\r\n", look.phase, look.pos, look.sharp);
    }
}

// What the setting camera.auto does now. Numbers of the exposure only, nothing of the picture.
__attribute__((noinline))
void printAutoLocked(const StreamState &s, const AutoExposure &a) {
    const ae::Control &c = a.control;
    const uint64_t us = static_cast<uint64_t>(s.expLines) * (s.cam == kCamFront ? kFrontLinePs : kRearLinePs) / 1000000ULL;
    sm8845_usbcon_printf("[cam] %s: lines=%u (%llu us, %u flashes) gain=%u/1024 mean=%u off by %d/256 EV %s\r\n",
                         s.cam == kCamFront ? "front" : "rear", s.expLines, static_cast<unsigned long long>(us), c.flashes,
                         s.gainQ10, a.stats.mean / 16u, c.error, c.steady ? "steady" : "moving");
    sm8845_usbcon_printf("[cam] lamps: %u Hz, bands 100/s=%u 120/s=%u of 1000, looks=%u changes=%u; vts=%u/%u errors=%u\r\n",
                         c.hz, c.lamps.permille[0], c.lamps.permille[1], c.looks, c.changes, s.vts, s.baseVts, a.errors);
}

// Who runs on what, and who needs the things that both share: bits 0/1 the streams, 2/3 the sensors of front/rear.
__attribute__((noinline))
void printStreamsLocked() {
    for (const StreamState &s : gC.st) {
        const char *name = s.cam == kCamFront ? "front" : "rear";
        const CamLine &l = gLine[s.engine];
        IOLockLock(frameLock(s));
        const bool runs = s.active && s.csidOn && gC.tfe[s.engine].va != nullptr;   // else its clocks are off
        const uint32_t fifo = runs ? mmioRd32(gC.tfe[s.engine].va, kWm + kWmFifo) : 0u;
        const uint32_t given = s.book.queued;
        IOLockUnlock(frameLock(s));
        sm8845_usbcon_printf("[cam] %s: active=%u receiver=%u seq=%llu rearm=%u catchup=%u torn=%u fsr=0x%x\r\n", name, s.active ? 1u : 0u,
                             s.engine, static_cast<unsigned long long>(s.frameSeq), s.rearmCnt, s.catchupCnt, s.tornCnt, s.smmuLastFsr);
        sm8845_usbcon_printf("[cam] %s ring: unreported=%u waits=%u silent=%u; interrupt %u: use=%u taken=%llu lost=%u in a row=%u; "
                             "addresses given=%u left=%u\r\n", name,
                             s.unreportedCnt, s.waitCnt, s.silentCnt, pipes::kEngines[s.engine].intid, s.irq ? 1u : 0u,
                             static_cast<unsigned long long>(__atomic_load_n(&l.taken, __ATOMIC_ACQUIRE)), l.watch.lost, l.watch.inARow, given, fifo);
    }
    sm8845_usbcon_printf("[cam] both=%u users: supplies=0x%x clocks=0x%x domain=0x%x smmu=0x%x (cb=%u smr=%u) second ring=%u\r\n",
                         gC.both, gC.base.users.users, gC.clocks.pll[0].users, gC.titan.users, gC.smmuCtx.users.users,
                         gC.smmuCtx.bank, gC.smmuCtx.smr, gC.shmBase[1] ? 1u : 0u);
}

__attribute__((noinline))
int cmdCam(const char *line) {
    if (!line || strncmp(line, "cam", 3) != 0) return 0;
    if (line[3] != '\0' && line[3] != ' ') return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (strncmp(arg, "grab front", 10) == 0) {
        uint32_t n = 6u;
        bool fullRes = false;
        const char *p = arg + 10;
        while (*p == ' ') ++p;
        if (strncmp(p, "full", 4) == 0 && (p[4] == '\0' || p[4] == ' ')) {
            fullRes = true;
            p += 4;
            while (*p == ' ') ++p;
        }
        if (*p >= '0' && *p <= '9') {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            if (v > 0u) n = v;
        }
        grabFramesUnlocked(kCamFront, n, fullRes);
        return 1;
    }
    if (strncmp(arg, "grab rear", 9) == 0) {
        uint32_t n = 6u;
        bool fullRes = false;
        const char *p = arg + 9;
        while (*p == ' ') ++p;
        if (strncmp(p, "full", 4) == 0 && (p[4] == '\0' || p[4] == ' ')) {
            fullRes = true;
            p += 4;
            while (*p == ' ') ++p;
        }
        if (*p >= '0' && *p <= '9') {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            if (v > 0u) n = v;
        }
        grabFramesUnlocked(kCamRear, n, fullRes);
        return 1;
    }
    if (strcmp(arg, "stream stop") == 0 || strcmp(arg, "off") == 0) {
        IOLockLock(gC.lock);
        allOffLocked();
        sm8845_usbcon_printf("[cam] off pwr=%u active=%u\r\n", gC.pwrMask, (gC.st[kCamFront].active || gC.st[kCamRear].active) ? 1u : 0u);
        IOLockUnlock(gC.lock);
        return 1;
    }
    if (strcmp(arg, "af") == 0 || strncmp(arg, "af ", 3) == 0) {
        arg += 2;
        while (*arg == ' ') ++arg;
        cmdCamAf(arg);
        return 1;
    }

    IOLockLock(gC.lock);
    const StreamState &s = gC.st[gC.last];
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        sm8845_usbcon_printf(
            "[cam] ready pwr=%u active=%u(cam=%u %ux%u seq=%llu sof=%u eof=%u rearm=%u catchup=%u torn=%u exp=%u/%u gain=0x%x g8=%u pat=%u) probes=%u front=0x%04x(@0x%02x) rear=0x%04x(@0x%02x) vanaApid=%d(wr=%u)\r\n",
            gC.pwrMask, s.active ? 1u : 0u, static_cast<uint32_t>(s.cam),
            s.width, s.height,
            static_cast<unsigned long long>(s.frameSeq),
            s.sofCnt, s.eofCnt, s.rearmCnt, s.catchupCnt, s.tornCnt,
            s.expLines, s.vts, s.gainQ10, s.lastGreenMean8,
            gC.pattern ? 1u : 0u,
            gC.probeCount, gC.frontChipId, gC.frontAddr7Found, gC.rearChipId, gC.rearAddr7Found,
            gC.vanaApid, gC.vanaWrOk ? 1u : 0u);
        printStreamsLocked();
        const bool there = gC.shmBase[0] != nullptr;
        sm8845_usbcon_printf("[cam] picture=%u lens shading: front=%u (tries %u) rear=%u (tries %u)\r\n", gC.picture,
                             there && shadingShare(kCamFront)->magic == otp::kShareMagic ? 1u : 0u, gC.shadingTries[kCamFront],
                             there && shadingShare(kCamRear)->magic == otp::kShareMagic ? 1u : 0u, gC.shadingTries[kCamRear]);
    } else if (strcmp(arg, "auto") == 0) {
        sm8845_usbcon_printf("[cam] auto=%u hz=%u\r\n", gC.autoWant, gC.mains);
        for (const StreamState &x : gC.st) {
            IOLockLock(frameLock(x));
            if (x.active && gC.autoEx && gC.autoEx[x.cam].begun) printAutoLocked(x, gC.autoEx[x.cam]);
            IOLockUnlock(frameLock(x));
        }
    } else if (strcmp(arg, "cc") == 0) {
        surveyCamCcLocked();
    } else if (strcmp(arg, "probe front") == 0 || strcmp(arg, "probe rear") == 0) {
        const CamId cam = (arg[6] == 'f') ? kCamFront : kCamRear;
        IOLockLock(frameLock(gC.st[cam]));
        probeSensorLocked(cam);
        IOLockUnlock(frameLock(gC.st[cam]));
    } else if (strcmp(arg, "stream start front") == 0) {
        (void)startStreamLocked(kCamFront, gC.both != 0u, false);
    } else if (strcmp(arg, "stream start front full") == 0) {
        (void)startStreamLocked(kCamFront, gC.both != 0u, true);
    } else if (strcmp(arg, "stream start rear") == 0) {
        (void)startStreamLocked(kCamRear, gC.both != 0u, false);
    } else if (strcmp(arg, "stream start rear full") == 0) {
        (void)startStreamLocked(kCamRear, gC.both != 0u, true);
    } else if (strcmp(arg, "pattern on") == 0) {
        gC.pattern = true;
        sm8845_usbcon_printf("[cam] pattern=1 from the next start on\r\n");
    } else if (strcmp(arg, "pattern off") == 0) {
        gC.pattern = false;
        sm8845_usbcon_printf("[cam] pattern=0 from the next start on\r\n");
    } else if (strncmp(arg, "phyexit ", 8) == 0) {
        const char *p = arg + 8;
        if (strcmp(p, "auto") == 0) {
            gC.phyExitOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.phyExitOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] phyExitOverride=%d\r\n", gC.phyExitOverride);
    } else if (strncmp(arg, "physel ", 7) == 0) {
        const char *p = arg + 7;
        if (strcmp(p, "auto") == 0) {
            gC.phySelOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.phySelOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] phySelOverride=%d\r\n", gC.phySelOverride);
    } else if (strncmp(arg, "vts ", 4) == 0) {
        const char *p = arg + 4;
        if (strcmp(p, "auto") == 0) {
            gC.vtsOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.vtsOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] vtsOverride=%d\r\n", gC.vtsOverride);
    } else {
        sm8845_usbcon_printf("[cam] usage: cam status|auto|cc|probe front|probe rear|grab front [n]|grab rear [n]|stream start|stop|af [on|off|once|pos <n>]|pattern on|off|phyexit <n>|physel <n>|vts <n>|off\r\n");
    }
    IOLockUnlock(gC.lock);
    return 1;
}

void sampleCamHwMon(void *, Opd2515SubsysEntryV1 *out) {
    if (!out) return;
    IOLockLock(gC.lock);
    const StreamState &s = gC.st[gC.last];
    out->health = s.active ? OPD_SUBSYS_HEALTH_OK :
                  ((gC.frontChipId == kSc820csChipId || gC.rearChipId == kSc1320csChipId)
                       ? OPD_SUBSYS_HEALTH_OK : OPD_SUBSYS_HEALTH_OFF);
    char vbuf[24];
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.frontChipId);
    opd_subsys_add_kv(out, "front_id", vbuf, "");
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.rearChipId);
    opd_subsys_add_kv(out, "rear_id", vbuf, "");
    snprintf(vbuf, sizeof(vbuf), "%llu", static_cast<unsigned long long>(s.frameSeq));
    opd_subsys_add_kv(out, "frames", vbuf, "");
    snprintf(out->summary, sizeof(out->summary),
             "SC820CS=0x%04x SC1320CS=0x%04x %s seq=%llu",
             gC.frontChipId, gC.rearChipId,
             (gC.st[kCamFront].active && gC.st[kCamRear].active) ? "STREAM(front+rear)" :
             s.active ? (s.cam == kCamFront ? "STREAM(front)" : "STREAM(rear)") : "IDLE",
             static_cast<unsigned long long>(s.frameSeq));
    IOLockUnlock(gC.lock);
}

} // namespace

// ---- C Bridge for Opd2515CameraService (IOUserClient) ----
namespace {

// The stream with this number, 0 = any that runs, with its lock held. Looks at the number without the lock first, for the other camera may
// hold its lock through a whole start.
StreamState *lockStream(uint32_t no) {
    for (StreamState &s : gC.st) {
        if (no != 0u && __atomic_load_n(&s.no, __ATOMIC_ACQUIRE) != no) continue;
        IOLockLock(frameLock(s));
        if (no != 0u ? s.no == no : s.active) return &s;
        IOLockUnlock(frameLock(s));
    }
    return nullptr;
}

// The first ring, for programs that look at it before they start a camera.
void refreshFirstRingLocked() {
    (void)ensureShmAllocatedLocked();
    const StreamState *shown = nullptr;
    for (const StreamState &s : gC.st) {
        if (s.engine == 0u && (!shown || s.active)) shown = &s;
    }
    if (!shown) return;
    IOLockLock(frameLock(*shown));
    updateShmHeaderLocked(*shown);
    IOLockUnlock(frameLock(*shown));
}

} // namespace

extern "C" int opd2515_camera_uc_get_caps(uint64_t out[4]) {
    if (!out || !gC.lock) return -1;
    IOLockLock(gC.lock);
    refreshFirstRingLocked();
    const bool active = gC.st[kCamFront].active || gC.st[kCamRear].active;
    out[0] = (active ? 1ULL : 0ULL) | (gC.pattern ? 2ULL : 0ULL) | (gC.both != 0u ? kCamCapBoth : 0ULL);
    out[1] = static_cast<uint64_t>(gC.frontChipId) | (static_cast<uint64_t>(gC.rearChipId) << 16);
    out[2] = currentDisplayRotDeg();
    out[3] = kCamShmTotalBytes;
    IOLockUnlock(gC.lock);
    return 0;
}

extern "C" int opd2515_camera_uc_start(uint32_t cam_id, uint32_t mode, uint64_t out[4], uint32_t *stream) {
    if (!gC.lock || !out || !stream || cam_id >= kCamCount) return -1;
    const CamId cam = static_cast<CamId>(cam_id);
    IOLockLock(gC.lock);
    const bool ok = startStreamLocked(cam, (mode & kCamStartBeside) != 0u, (mode & ~kCamStartBeside) == kCamModeFull);
    if (ok) {
        StreamState &s = gC.st[cam];
        s.clientRefCnt++;
        *stream = s.no;
        out[0] = s.width;
        out[1] = s.height;
        out[2] = s.stride;
        out[3] = s.slotBytes | (static_cast<uint64_t>(s.engine) << 32);
    }
    IOLockUnlock(gC.lock);
    return ok ? 0 : -2;
}

extern "C" void opd2515_camera_uc_stop(uint32_t stream) {
    if (!gC.lock || stream == 0u) return;
    IOLockLock(gC.lock);
    for (StreamState &s : gC.st) {
        if (s.no != stream) continue;   // or it has ended meanwhile, and a later one is not ours
        if (s.clientRefCnt > 0u) s.clientRefCnt--;
        if (s.clientRefCnt == 0u) stopStreamLocked(s);
    }
    IOLockUnlock(gC.lock);
}

extern "C" int opd2515_camera_uc_wait_frame(uint32_t stream, uint64_t last_seq, uint32_t timeout_ms, uint64_t out[4]) {
    if (!gC.lock || !out) return -1;
    if (timeout_ms > 2000u) timeout_ms = 2000u;
    uint64_t absDeadline = 0ULL;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &absDeadline);
    StreamState *s = lockStream(stream);
    if (!s) return -2;
    int rc = -2;
    while (s->active && (stream == 0u || s->no == stream)) {
        const slots::Frame f = slots::frameAfter(s->book, last_seq, nowNs(), frameNsOf(*s));
        if (f.seq != 0u) {
            out[0] = f.seq;
            out[1] = f.slot;
            out[2] = f.at;
            out[3] = currentDisplayRotDeg();
            rc = 0;
            break;
        }
        const int w = IOLockSleepDeadline(frameLock(*s), &s->waitToken, absDeadline, THREAD_ABORTSAFE);
        if (w == THREAD_TIMED_OUT) { rc = 1; break; }
        if (w == THREAD_INTERRUPTED) { rc = -3; break; }
    }
    IOLockUnlock(frameLock(*s));
    return rc;
}

extern "C" int opd2515_camera_uc_get_stats(uint32_t stream, uint64_t out[4]) {
    if (!gC.lock || !out) return -1;
    const StreamState *s = lockStream(stream);
    if (!s) {   // the numbers of the last run
        s = &gC.st[gC.last];
        IOLockLock(frameLock(*s));
    }
    out[0] = s->frameSeq;
    out[1] = s->drops;
    out[2] = gC.smmuCtx.bank;
    out[3] = s->smmuLastFsr;
    IOLockUnlock(frameLock(*s));
    return 0;
}

extern "C" void *opd2515_camera_uc_get_shm_desc(uint32_t ring) {
    if (!gC.lock || ring >= pipes::kEngineCount) return nullptr;
    IOLockLock(gC.lock);
    refreshFirstRingLocked();
    void *d = gC.shmDesc[ring];
    IOLockUnlock(gC.lock);
    return d;
}

extern "C" void opd2515_camera_set_auto(uint32_t on) {
    if (on != 0u && !gC.autoEx) {
        AutoExposure *a = IONewZero(AutoExposure, kCamCount);
        if (!a) return;       // the exposure goes on as without the setting
        __atomic_store_n(&gC.autoEx, a, __ATOMIC_RELEASE);
    }
    gC.autoWant = on;
}

extern "C" void opd2515_camera_init(void) {
    if (gC.inited) return;
    gC.inited = true;
    gC.phyExitOverride = -1;
    gC.phySelOverride  = -1;
    gC.vtsOverride     = -1;
    gC.both            = 1u;
    gC.irqWant         = 1u;
    gC.picture         = 39u;   // all but the even corners (64)
    gC.af.motor.range  = af::kDefaultRange;
    for (uint32_t c = 0u; c < kCamCount; ++c) {
        gC.st[c].cam    = static_cast<CamId>(c);
        gC.frameLock[c] = IOLockAlloc();
        if (!gC.frameLock[c]) return;
    }
    gC.lock = IOLockAlloc();
    if (!gC.lock) return;

    sm8845_usbcon_register_cmd(cmdCam);
    sm8845_usbcon_register_reset_hook(opd2515_camera_emergency_off);

    static const Opd2515HwMonProvider kProv = {
        "camera", "前后双摄 (SC820CS/SC1320CS)", OPD_SUBSYS_CAT_MEDIA, -1, nullptr, sampleCamHwMon
    };
    (void)opd2515_hwmon_register(&kProv);

    opd2515_camera_publish_service();
    sm8845_usbcon_printf("[cam] init: registered `cam` cmd, hwmon & Opd2515Camera IOService (lazy OFF)\r\n");
}

extern "C" void opd2515_camera_set_af(uint32_t on) {
    if (gC.lock) afSetUnlocked(on != 0u);
}

extern "C" int opd2515_camera_tap_focus(uint32_t packed) {
    if (!gC.lock) return -1;
    uint32_t cx = 50u, cy = 50u;
    const bool active = (packed != 0u);
    if (active) {
        cx = (packed >> 8) & 0xffu;
        cy = packed & 0xffu;
        if (cx > 100u || cy > 100u) return -2;
    }
    const uint32_t clean = (cx << 8) | cy;
    for (Tap &t : gTap) {
        __atomic_store_n(&t.roi, clean, __ATOMIC_RELAXED);
        __atomic_store_n(&t.active, active ? 1u : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&t.burst, 4u, __ATOMIC_RELAXED);
    }
    IOLock *lock = frameLock(gC.st[kCamRear]);
    IOLockLock(lock);
    if (rearStreamsLocked() && !gC.af.off) {
        afBeginLocked(af::kAfOn);
    }
    IOLockUnlock(lock);
    return 0;
}

extern "C" uint32_t opd2515_camera_get_af_roi(void) {
    return __atomic_load_n(&gTap[kCamRear].roi, __ATOMIC_RELAXED);
}

extern "C" void opd2515_camera_set_both(uint32_t on) { gC.both = on; }
extern "C" void opd2515_camera_set_irq(uint32_t on) { gC.irqWant = on; }
extern "C" void opd2515_camera_set_hz(uint32_t hz) { gC.mains = (hz == 50u || hz == 60u) ? hz : 0u; }
extern "C" void opd2515_camera_set_picture(uint32_t parts) { gC.picture = parts & kCamPictureAll; }

extern "C" void opd2515_camera_set_screen_off(int off) {
    if (!gC.lock || off == 0) return;
    IOLockLock(gC.lock);
    allOffLocked();
    IOLockUnlock(gC.lock);
}

extern "C" void opd2515_camera_emergency_off(void) {
    for (const StreamState &s : gC.st) {
        if (s.wmOn && tfeVa(s)) mmioWr32(tfeVa(s), kVfeWm23, 0u);
    }
    if (gC.fRst.w.va) gC.fRst.setOutput(false);
    if (gC.rRst.w.va) gC.rRst.setOutput(false);
    if (gC.vanaWrOk && gC.vanaChn.va) {
        (void)spmiWrite8(gC.vanaChn.va, 0x44u, 0x00u);
    }
    gC.pwrMask = 0u;
    gC.st[kCamFront].active = gC.st[kCamRear].active = false;
    gC.af.motor.on = false;   // no ramp here: the supply goes with the restart
}
