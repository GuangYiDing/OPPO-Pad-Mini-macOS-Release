// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone verification of the OPD2515 H11ANEIn request and completion path.
// No Apple daemon, XPC service, private entitlement or simulator is involved.
#include "OpdAneTunnel.hpp"
#include "DetectorWire.hpp"
#include <IOKit/OSMessageNotification.h>

#if OPD_NPU_SIMULATOR
#error The IOKit acceptance test requires the tablet's real NPU.
#endif

namespace {
struct Connection {
    io_connect_t port = IO_OBJECT_NULL;
    ~Connection() { if (port) IOServiceClose(port); }

    bool open(const char *name, unsigned type) {
        auto node = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
        if (!node) {
            fprintf(stderr, "IO_CHECK missing %s\n", name);
            return false;
        }
        auto kr = IOServiceOpen(node, mach_task_self(), type, &port);
        IOObjectRelease(node);
        fprintf(stderr, "IO_CHECK open service=%s type=%u kr=%#x\n", name, type, kr);
        return kr == KERN_SUCCESS;
    }
};

struct Frame {
    uint64_t program, transaction;
    bool valid = false;

    static void done(void *context, IOReturn result, void **args, uint32_t count) {
        auto &frame = *static_cast<Frame *>(context);
        frame.valid = !result && count == 13 && !args[0] &&
            uintptr_t(args[1]) == uint32_t(frame.transaction) && uintptr_t(args[2]) == (frame.transaction >> 32) &&
            uintptr_t(args[3]) == (frame.program >> 32) && uintptr_t(args[4]) == uint32_t(frame.program) &&
            uintptr_t(args[7]) == 4;
        fprintf(stderr, "IO_CHECK FrameDone status=%#x args=%u match=%d\n", result, count, frame.valid);
    }
};

struct Notification {
    IONotificationPortRef obj = IONotificationPortCreate(kIOMainPortDefault);
    ~Notification() { if (obj) IONotificationPortDestroy(obj); }

    bool send(io_connect_t client, const Request &r, uint64_t transaction) {
        if (!obj) return false;
        Frame frame{r.program, transaction};
        uint64_t refs[kIOAsyncCalloutCount]{};
        refs[kIOAsyncCalloutFuncIndex] = reinterpret_cast<uintptr_t>(&Frame::done);
        refs[kIOAsyncCalloutRefconIndex] = reinterpret_cast<uintptr_t>(&frame);
        const auto data = detectorPacket(r, transaction);
        uint64_t reply[8]{};
        size_t bytes = sizeof(reply);
        auto wake = IONotificationPortGetMachPort(obj);
        auto kr = IOConnectCallAsyncStructMethod(client, 2, wake, refs, kIOAsyncCalloutCount,
                                                 data.data(), data.size(), reply, &bytes);
        if (kr || bytes != sizeof(reply) || reply[0] != r.program || reply[1] != transaction ||
            reply[4] || reply[5] != 4) {
            fprintf(stderr, "IO_CHECK submit kr=%#x size=%zu error=%#llx status=%llu\n",
                    kr, bytes, reply[4], reply[5]);
            return false;
        }
        struct { mach_msg_header_t head; uint8_t payload[4096]; } message{};
        auto result = mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message),
                               wake, 2500, MACH_PORT_NULL);
        if (result != MACH_MSG_SUCCESS) {
            fprintf(stderr, "IO_CHECK receive kr=%#x\n", result);
            return false;
        }
        IODispatchCalloutFromMessage(nullptr, &message.head, obj);
        return frame.valid;
    }
};

static bool frames(io_connect_t client, const DetectorFrame &frame, Program &p) {
    const Request &r = frame.r;
    Notification notify;
    Snapshot reference;
    for (unsigned i = 1; i <= 4; ++i) {
        if (!frame.poison()) return false;
        if (!notify.send(client, r, 0x414e450000000000ULL | i)) return false;
        std::lock_guard<std::mutex> lock(p.mu);
        const auto &gate = p.gates.at(0);
        if (gate.demoted || gate.matches != std::min(i, 3u) || p.servedByNpu != (i == 4 ? 1u : 0u)) {
            fprintf(stderr, "IO_CHECK route mismatch frame=%u matches=%u served=%llu\n",
                    i, gate.matches, p.servedByNpu);
            return false;
        }
        if (i == 1 && !snapshot(r, reference)) return false;
    }
    Snapshot actual;
    if (!snapshot(r, actual)) return false;
    auto cmp = ane::compare_surface_bytes_strict(actual, reference, frame.specs, true);
    fprintf(stderr, "IO_CHECK model=cr_td callbacks=4 served=NPU outputs=%zu cos=%.7f l2=%.7f check=%s\n",
            actual.size(), cmp.min_cos, cmp.worst_rel_l2, cmp.note.c_str());
    return cmp.ok;
}

static bool checkIO() {
    if (geteuid() != 0) {
        fprintf(stderr, "Run as administrator on a tablet with --npu --ane.\n");
        return false;
    }
    Connection worker, client;
    if (!worker.open(OPD_ANE_SERVICE, 0) || !client.open("H11ANEIn", 1)) return false;
    auto p = std::make_shared<Program>();
    NSURL *model = [NSURL fileURLWithPath:@"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/Resources/cr_td_model_v3_e5.mlmodelc.bundle/model.mil"];
    p->name = "cr_td";
    p->cpu_plan = ane::compile_cpu_mil_from_url(model, nullptr, 0);
    p->npu_plan = ane::compile_mil_from_url_impl(model);
    if (!p->cpu_plan || !p->cpu_plan->valid || !p->npu_plan || !p->npu_plan->supported ||
        p->npu_plan->inputs.size() != 1 || p->npu_plan->outputs.size() != 7) return false;
    p->npu_plan->label = p->name;
    auto &st = ane::g_state();
    bool ready = false;
    for (unsigned i = 0; i < 50; ++i) {
        if (st.ensure_dsp()) { ready = true; break; }
        usleep(100000);
    }
    if (!ready || st.info.simulated) return false;
    DetectorFrame frame;
    if (!frame.prepare(*p, 0x4f50440000000001ULL)) return false;
    // Local authority stays on this thread. The worker queue must use the
    // kernel's live ticket, not our local IOSurface references.
    ane::AneSurfaceScope own(frame.buffers.all);
    const auto pid = static_cast<uint32_t>(getpid());
    registry.handles.emplace(frame.r.program, Loaded{1, pid, p});
    std::atomic_bool stop{false};
    std::thread server([&] { tunnel(worker.port, stop, pid); });
    const bool pass = frames(client.port, frame, *p);
    stop.store(true);
    server.join();
    worker.port = IO_OBJECT_NULL; // tunnel closed its connection after draining
    registry.handles.clear();
    st.close();
    return pass;
}
} // namespace

int main() {
    @autoreleasepool {
        alarm(90);
        const bool pass = checkIO();
        printf("IO_CHECK RESULT %s\n", pass ? "PASS" : "FAIL");
        return pass ? 0 : 1;
    }
}
