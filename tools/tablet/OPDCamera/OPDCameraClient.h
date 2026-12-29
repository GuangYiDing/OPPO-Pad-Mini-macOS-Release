// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Userspace IOKit client for Opd2515CameraUserClient.
#ifndef OPD2515_CAMERA_CLIENT_H
#define OPD2515_CAMERA_CLIENT_H

#include "../../../board/opd2515/package/Opd2515CameraOtp.h"
#include "../../../board/opd2515/package/Opd2515CameraProto.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <cstdint>
#include <cstdio>

namespace opd2515_cam_client {

using namespace opd2515_cam;

struct CamStreamInfo {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t slotBytes;
};

struct CamFrameEvent {
    uint64_t seq;
    uint32_t slotIdx;
    uint64_t timestampNs;
    uint32_t displayRotDeg;
};

class OPDCameraClient {
public:
    OPDCameraClient() = default;
    ~OPDCameraClient() { close(); }

    bool open() {
        if (conn_ != IO_OBJECT_NULL) return true;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Opd2515Camera"));
        if (svc == IO_OBJECT_NULL) {
            return false;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn_);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || conn_ == IO_OBJECT_NULL) {
            conn_ = IO_OBJECT_NULL;
            return false;
        }
        // Trigger lazy allocation in kernel before mapping RO shared ring
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        (void)IOConnectCallScalarMethod(conn_, kCamUcGetCaps, nullptr, 0, out, &outCnt);

        if (!useRing(0u)) {
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
            return false;
        }
        return true;
    }

    void close() {
        if (conn_ != IO_OBJECT_NULL) {
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (!rings_[r]) continue;
                (void)IOConnectUnmapMemory64(conn_, r, mach_task_self(),
                                             static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(rings_[r])));
                rings_[r] = nullptr;
                ringSize_[r] = 0u;
            }
            ring_ = 0u;
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
        }
    }

    bool isOpen() const { return conn_ != IO_OBJECT_NULL && rings_[0] != nullptr; }
    bool supportsFullRes() const { return isOpen() && ringSize_[0] >= kCamShmTotalBytes; }

    bool getCaps(uint64_t out[4]) {
        if (!open()) return false;
        uint32_t outCnt = 4;
        return IOConnectCallScalarMethod(conn_, kCamUcGetCaps, nullptr, 0, out, &outCnt) == KERN_SUCCESS;
    }

    // `beside`: the other camera, which another connection uses, goes on. Only for a driver that says kCamCapBoth.
    bool startStream(CamId cam, CamStreamInfo *info, uint32_t mode = kCamModeBinned, bool beside = false) {
        if (!open()) return false;
        const uint64_t in[2] = { static_cast<uint64_t>(cam), static_cast<uint64_t>(mode | (beside ? kCamStartBeside : 0u)) };
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        const kern_return_t kr = IOConnectCallScalarMethod(conn_, kCamUcStart, in, 2, out, &outCnt);
        if (kr != KERN_SUCCESS) return false;
        if (!useRing(static_cast<uint32_t>(out[3] >> 32))) {
            stopStream(cam);
            return false;
        }
        if (info) {
            info->width     = static_cast<uint32_t>(out[0]);
            info->height    = static_cast<uint32_t>(out[1]);
            info->stride    = static_cast<uint32_t>(out[2]);
            info->slotBytes = static_cast<uint32_t>(out[3]);
        }
        return true;
    }

    void stopStream(CamId cam) {
        if (conn_ == IO_OBJECT_NULL) return;
        const uint64_t in[1] = { static_cast<uint64_t>(cam) };
        (void)IOConnectCallScalarMethod(conn_, kCamUcStop, in, 1, nullptr, nullptr);
    }

    // Returns: 0 = new frame ready, 1 = timeout, < 0 = error/stopped
    int waitFrame(uint64_t lastSeq, uint32_t timeoutMs, CamFrameEvent *ev) {
        if (!isOpen()) return -1;
        const uint64_t in[2] = { lastSeq, timeoutMs };
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        const kern_return_t kr = IOConnectCallScalarMethod(conn_, kCamUcWaitFrame, in, 2, out, &outCnt);
        if (kr == kIOReturnTimeout) return 1;
        if (kr != KERN_SUCCESS) return -2;
        if (ev) {
            ev->seq           = out[0];
            ev->slotIdx       = static_cast<uint32_t>(out[1]);
            ev->timestampNs   = out[2];
            ev->displayRotDeg = static_cast<uint32_t>(out[3]);
        }
        return 0;
    }

    bool getStats(uint64_t out[4]) {
        if (!isOpen()) return false;
        uint32_t outCnt = 4;
        return IOConnectCallScalarMethod(conn_, kCamUcGetStats, nullptr, 0, out, &outCnt) == KERN_SUCCESS;
    }

    // Of the ring the last start was given.
    const Opd2515CamShmHeader *header() const {
        return reinterpret_cast<const Opd2515CamShmHeader *>(rings_[ring_]);
    }

    // The lens shading in a camera module, opd2515_cam_otp::kBlockBytes. Null until that camera was started once, when its EEPROM did not
    // give a right table, and in kernels that do not read it. Always in the first ring.
    const uint8_t *lensShading(CamId cam) const {
        namespace otp = opd2515_cam_otp;
        if (!rings_[0] || cam >= kCamCount) return nullptr;
        const otp::ShareBlock *b = reinterpret_cast<const otp::ShareBlock *>(rings_[0] + otp::kShareOffset + static_cast<size_t>(cam) * otp::kShareStride);
        return __atomic_load_n(&b->magic, __ATOMIC_ACQUIRE) == otp::kShareMagic ? b->block : nullptr;
    }

    const uint8_t *slotData(uint32_t slotIdx, uint32_t expectedSlotBytes = 0u) const {
        if (!rings_[ring_] || slotIdx >= kCamRingSlots) return nullptr;
        const Opd2515CamShmHeader *h = header();
        uint32_t hdrSlotBytes = 0u;
        if (h && __atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == kCamShmMagic) {
            hdrSlotBytes = __atomic_load_n(&h->slotBytes, __ATOMIC_ACQUIRE);
        }
        const uint32_t resolved = resolveClientSlotBytes(hdrSlotBytes, ringSize_[ring_]);
        if (expectedSlotBytes != 0u && resolved != expectedSlotBytes) {
            return nullptr;
        }
        const size_t slotBytes = static_cast<size_t>(resolved);
        const size_t off = kCamShmHeaderBytes + static_cast<size_t>(slotIdx) * slotBytes;
        if (off + slotBytes > ringSize_[ring_]) return nullptr;
        return rings_[ring_] + off;
    }

private:
    // Mapped when it is first needed, and until close().
    bool useRing(uint32_t ring) {
        if (ring >= 2u) return false;
        if (!rings_[ring]) {
            mach_vm_address_t addr = 0;
            mach_vm_size_t    size = 0;
            const kern_return_t kr = IOConnectMapMemory64(conn_, ring, mach_task_self(), &addr, &size, kIOMapAnywhere);
            if (kr != KERN_SUCCESS || addr == 0) return false;
            if (size < kCamShmMinTotalBytes) {
                (void)IOConnectUnmapMemory64(conn_, ring, mach_task_self(), addr);
                return false;
            }
            ringSize_[ring] = size;
            rings_[ring] = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr));
        }
        ring_ = ring;
        return true;
    }

    io_connect_t   conn_        = IO_OBJECT_NULL;
    const uint8_t *rings_[2]    = {};
    uint64_t       ringSize_[2] = {};
    uint32_t       ring_        = 0u;
};

} // namespace opd2515_cam_client

#endif // OPD2515_CAMERA_CLIENT_H
