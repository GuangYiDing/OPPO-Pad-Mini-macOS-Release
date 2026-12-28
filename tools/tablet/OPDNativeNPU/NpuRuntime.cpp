// SPDX-License-Identifier: BSD-2-Clause-Patent
// User PD listener/remotectl sequence adapted from sqlsec/Snapdragon-Hackintosh,
// eaa3489, tools/cdsp-npu/libcdsprpc.c. Copyright (c) 2026 sqlsec and the
// Snapdragon Hackintosh contributors. OPD2515 uses a per-client offset arena.
#include "NpuWire.h"
#include "daemon/Transport.h"
#include "dsp/graph_job.h"
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>

using namespace opd_npu;

namespace {
constexpr const char *kFiles[] = {
    kSkel, "libc++.so.1", "libc++abi.so.1", "libc++.so", "libc++abi.so", "libgcc.so",
    "libgcc_s.so.1", "libc.so", "libm.so"
};
constexpr unsigned kFileCount = sizeof(kFiles) / sizeof(kFiles[0]);
constexpr char kUri[] = "file:///libopd_npu_skel.so?opd_npu_skel_handle_invoke&_modver=1.0";

opd_npu_status ioStatus(kern_return_t kr) {
    return kr == KERN_SUCCESS ? opd_npu_status{} : opd_npu_status{OPD_NPU_IOKIT, kr};
}

struct LocalFd {
    int fd;
    ~LocalFd() { if (fd >= 0) close(fd); }
};

int loadElf(int dir, const char *name, bool shell, std::unique_ptr<uint8_t[]> &data, uint32_t &size) {
    LocalFd f{openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (f.fd < 0) return errno;
    struct stat st{};
    if (fstat(f.fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return EACCES;
    if (st.st_size < 52 || st.st_size > (shell ? OPD_NPU_MAX_SHELL : 16u << 20)) return EFBIG;
    size = static_cast<uint32_t>(st.st_size);
    data.reset(new(std::nothrow) uint8_t[size]);
    if (!data) return ENOMEM;
    for (size_t at = 0; at < size;) {
        ssize_t n = read(f.fd, data.get() + at, size - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n == 0 ? EIO : errno;
        at += static_cast<size_t>(n);
    }
    return isHexagonElf(data.get(), size, shell) ? 0 : ENOEXEC;
}

opd_npu_status connectDriver(io_connect_t &conn, OpdNpuInfo &info) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(OPD_NPU_SERVICE));
    if (!svc) return {OPD_NPU_SYSTEM, ENODEV};
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr) return ioStatus(kr);
    size_t bytes = sizeof(info);
    kr = IOConnectCallStructMethod(conn, OpdNpuGetInfo, nullptr, 0, &info, &bytes);
    if (kr) return ioStatus(kr);
    if (bytes != sizeof(info) || info.abi != OPD_NPU_ABI || info.arenaBytes != OPD_NPU_ARENA_BYTES)
        return {OPD_NPU_PROTOCOL, EPROTO};
    return {};
}
} // namespace

struct opd_npu_session {
    io_connect_t conn = IO_OBJECT_NULL;
    uint8_t *arena = nullptr;
    bool created = false;
    uint32_t module = 0;
    std::mutex foreground;
    opd_npu_status transportFault{};
    OpdNpuResult last{};
    std::unique_ptr<uint8_t[]> images[kFileCount];
    File files[kFileCount]{};
    uint8_t callCopy[kCallCapacity];

    pthread_t listener{};
    bool started = false;
    std::atomic<bool> closing{false};
    std::mutex listenerLock;
    std::condition_variable ready;
    bool initialized = false;
    opd_npu_status listenerState{};

    opd_npu_status command(uint32_t selector, const void *input, size_t bytes, OpdNpuResult *timing = nullptr) {
        OpdNpuResult result{};
        size_t size = sizeof(result);
        const auto kr = IOConnectCallStructMethod(conn, selector, input, bytes, &result, &size);
        if (kr) return ioStatus(kr);
        if (size != sizeof(result)) return {OPD_NPU_PROTOCOL, EPROTO};
        if (timing) *timing = result;
        if (result.dspRet) return {OPD_NPU_DSP, result.dspRet};
        return {};
    }

    opd_npu_status run(uint32_t handle, uint32_t method, const opd_npu_input *in, uint32_t nin,
                       const opd_npu_output *out, uint32_t nout) {
        std::lock_guard<std::mutex> transaction(foreground);
        if (transportFault.domain) return transportFault;
        {
            std::lock_guard<std::mutex> guard(listenerLock);
            if (listenerState.domain) return listenerState;
        }
        OpdNpuInvokeIn req{};
        if (!layout(req, in, nin, out, nout)) return {OPD_NPU_SYSTEM, EINVAL};
        req.handle = handle;
        req.sc = X1E_NPU_SCALARS_MAKE(method, nin, nout);
        req.timeoutMs = 15000;
        for (uint32_t i = 0; i < nin; ++i)
            if (in[i].bytes) memcpy(arena + req.args[i].offset, in[i].data, in[i].bytes);
        for (uint32_t i = 0; i < nout; ++i)
            if (out[i].bytes) memset(arena + req.args[nin + i].offset, 0, out[i].bytes);
        auto rc = command(OpdNpuInvoke, &req, sizeof(req), &last);
        // An unanswered request can still own this arena range. In that case
        // only RELEASE (a separate lifecycle page) may reach the driver.
        if (rc.domain) {
            if (rc.domain != OPD_NPU_DSP) transportFault = rc;
            return rc;
        }
        for (uint32_t i = 0; i < nout; ++i)
            if (out[i].bytes) memcpy(out[i].data, arena + req.args[nin + i].offset, out[i].bytes);
        return {};
    }

    void setListenerState(opd_npu_status rc) {
        std::lock_guard<std::mutex> guard(listenerLock);
        listenerState = rc;
        initialized = true;
        ready.notify_one();
    }

    void listen() {
        // Use listener1 when available. Only a DSP-level rejection can select
        // the older listener protocol, never an IPC failure or transport timeout.
        OpdNpuInvokeIn req{};
        req.listener = 1;
        req.handle = 7;
        req.sc = X1E_NPU_SCALARS_MAKE(5, 0, 0);
        auto rc = command(OpdNpuInvoke, &req, sizeof(req));
        if (rc.domain == OPD_NPU_DSP && !closing.load()) {
            fprintf(stderr, "listener1 init rejected by DSP (%d); trying listener 3\n", rc.detail);
            req.handle = 3;
            req.sc = X1E_NPU_SCALARS_MAKE(3, 0, 0);
            rc = command(OpdNpuInvoke, &req, sizeof(req));
        }
        setListenerState(rc);
        if (rc.domain) return;

        FileService service(files, kFileCount);
        uint32_t response[4] = {0, UINT32_MAX, 0, kCallCapacity};
        req.sc = X1E_NPU_SCALARS_MAKE(req.handle == 7 ? 6 : 4, 2, 2);
        req.args[0] = {kReturnHeader, sizeof(response)};
        req.args[2] = {kCallHeader, 16};
        req.args[3] = {kCallBody, kCallCapacity};
        unsigned errors[NotFound + 1]{};
        while (!closing.load()) {
            memcpy(arena + kReturnHeader, response, sizeof(response));
            req.args[1] = {response[2] ? kReturnBody : 0u, response[2]};
            rc = command(OpdNpuInvoke, &req, sizeof(req));
            if (closing.load()) break;
            if (rc.domain) {
                setListenerState(listenerFailure(rc));
                break;
            }
            // The producer can mutate shared memory; parse a bounded local snapshot.
            uint32_t call[4];
            memcpy(call, arena + kCallHeader, sizeof(call));
            response[0] = call[0];
            response[2] = 0;
            if (call[3] > kCallCapacity) {
                response[1] = NoSpace;
            } else {
                memcpy(callCopy, arena + kCallBody, call[3]);
                response[1] = service.dispatch(call[1], call[2], callCopy, call[3],
                                               arena + kReturnBody, kReturnCapacity, response[2]);
            }
            const uint32_t code = response[1];
            if (code && ++errors[code] <= 4) {
                uint32_t method = (call[2] >> 24) & 31, selector = method;
                if (method == 31 && call[3] >= 12 && call[3] <= kCallCapacity)
                    memcpy(&selector, callCopy + 8, sizeof(selector));
                fprintf(stderr, "listener: handle=%u method=%u selector=%u sc=0x%x bytes=%u AEE=%u count=%u%s\n",
                        call[1], method, selector, call[2], call[3], code, errors[code],
                        code == FdUnavailable ? " (request stream open)" : "");
            }
        }
    }

    opd_npu_status openModule() {
        const uint32_t hdr[] = {sizeof(kUri), 256};
        uint32_t result[2]{};
        char error[256]{};
        const opd_npu_input args[] = {{hdr, sizeof(hdr)}, {kUri, sizeof(kUri)}};
        const opd_npu_output reply[] = {{result, sizeof(result)}, {error, sizeof(error)}};
        auto rc = run(0, 0, args, 2, reply, 2);
        if (rc.domain) return rc;
        if (result[1]) {
            fprintf(stderr, "DSP module open: %.*s\n", static_cast<int>(sizeof(error)), error);
            return {OPD_NPU_LOADER, static_cast<int32_t>(result[1])};
        }
        if (!result[0] || result[0] == 1 || result[0] == 2 || result[0] == 3 || result[0] == 7)
            return {OPD_NPU_PROTOCOL, EPROTO};
        module = result[0];
        return {};
    }

    opd_npu_status start(const char *dir, uint32_t required) {
        LocalFd root{open(dir, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)};
        if (root.fd < 0) return {OPD_NPU_SYSTEM, errno};
        std::unique_ptr<uint8_t[]> shell;
        uint32_t shellBytes = 0;
        int err = loadElf(root.fd, kShell, true, shell, shellBytes);
        if (err) {
            fprintf(stderr, "%s: %s\n", kShell, strerror(err));
            return {OPD_NPU_SYSTEM, err};
        }
        for (unsigned i = 0; i < kFileCount; ++i) {
            uint32_t bytes = 0;
            err = loadElf(root.fd, kFiles[i], false, images[i], bytes);
            if (i && err == ENOENT) continue;
            if (err) {
                fprintf(stderr, "%s: %s\n", kFiles[i], strerror(err));
                return {OPD_NPU_SYSTEM, err};
            }
            files[i] = {kFiles[i], images[i].get(), bytes};
        }

        OpdNpuInfo info{};
        auto rc = connectDriver(conn, info);
        if (rc.domain) return rc;
        if (linkPaused(info)) return {OPD_NPU_IOKIT, int(kIOReturnNotReady)};
        if (info.poisoned || info.created) return {OPD_NPU_PROTOCOL, EBUSY};

        mach_vm_address_t base = 0;
        mach_vm_size_t mapped = 0;
        auto kr = IOConnectMapMemory64(conn, OPD_NPU_MEMORY, mach_task_self(), &base, &mapped, kIOMapAnywhere);
        if (kr) {
            fprintf(stderr, "IOConnectMapMemory64 arena bytes=%u page=%u rc=0x%x\n",
                    info.arenaBytes, static_cast<unsigned>(vm_page_size), kr);
            return ioStatus(kr);
        }
        arena = reinterpret_cast<uint8_t *>(base);
        if (!arena || (base & vm_page_mask) || mapped != info.arenaBytes) {
            fprintf(stderr, "arena mapping bytes=%llu expected=%u page=%u aligned=%u\n",
                    mapped, info.arenaBytes, static_cast<unsigned>(vm_page_size), !(base & vm_page_mask));
            return {OPD_NPU_PROTOCOL, EPROTO};
        }
        memcpy(arena, shell.get(), shellBytes);
        OpdNpuCreateIn create{OPD_NPU_ABI, shellBytes};
        rc = command(OpdNpuCreate, &create, sizeof(create));
        if (rc.domain) return rc;
        created = true;
        shell.reset();

        err = pthread_create(&listener, nullptr, [](void *p) -> void * {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
            static_cast<opd_npu_session *>(p)->listen();
            return nullptr;
        }, this);
        if (err) return {OPD_NPU_SYSTEM, err};
        started = true;
        {
            std::unique_lock<std::mutex> guard(listenerLock);
            // Both listener init RPCs can consume nearly 5 s each. Leave
            // scheduling headroom before deciding the thread did not start.
            if (!ready.wait_for(guard, std::chrono::seconds(15), [this] { return initialized; }))
                return {OPD_NPU_SYSTEM, ETIMEDOUT};
            if (listenerState.domain) return listenerState;
        }
        rc = openModule();
        if (rc.domain) return rc;
        OpdNpuSysInfo sys{};
        const opd_npu_output output{&sys, sizeof(sys)};
        rc = run(module, X1E_NPU_SKEL_METHOD_SYS_INFO, nullptr, 0, &output, 1);
        if (rc.domain) return rc;
        if (!checkModule(sys, required)) return {OPD_NPU_PROTOCOL, EPROTO};
        return {};
    }

    opd_npu_status stop() {
        opd_npu_status first{};
        if (module && !transportFault.domain) {
            const uint32_t hdr[] = {module, 128};
            uint32_t result = 0;
            char error[128]{};
            const opd_npu_input args[] = {{hdr, sizeof(hdr)}};
            const opd_npu_output reply[] = {{&result, sizeof(result)}, {error, sizeof(error)}};
            first = run(0, 1, args, 1, reply, 2);
            if (!first.domain && result) first = {OPD_NPU_LOADER, static_cast<int32_t>(result)};
        }
        closing.store(true);
        if (created) {
            // RELEASE interrupts the outstanding next2. Do not join first.
            const auto rc = command(OpdNpuRelease, nullptr, 0);
            if (!first.domain) first = rc;
        }
        if (started) pthread_join(listener, nullptr);
        if (arena) {
            auto kr = IOConnectUnmapMemory64(conn, OPD_NPU_MEMORY, mach_task_self(),
                                             reinterpret_cast<mach_vm_address_t>(arena));
            if (!first.domain) first = ioStatus(kr);
        }
        if (conn) {
            const auto kr = IOServiceClose(conn);
            if (!first.domain) first = ioStatus(kr);
        }
        return first;
    }
};

extern "C" opd_npu_status opd_npu_info(OpdNpuInfo *out) {
    if (!out) return {OPD_NPU_SYSTEM, EINVAL};
    io_connect_t conn = IO_OBJECT_NULL;
    const auto rc = connectDriver(conn, *out);
    const auto kr = conn ? IOServiceClose(conn) : KERN_SUCCESS;
    return rc.domain ? rc : ioStatus(kr);
}

extern "C" opd_npu_status opd_npu_start(OpdNpuInfo *out) {
    if (!out) return {OPD_NPU_SYSTEM, EINVAL};
    io_connect_t conn = IO_OBJECT_NULL;
    auto rc = connectDriver(conn, *out);
    if (!rc.domain && !out->linked && !out->poisoned && !out->starting) {
        size_t bytes = sizeof(*out);
        rc = ioStatus(IOConnectCallStructMethod(conn, OpdNpuStart, nullptr, 0, out, &bytes));
        if (!rc.domain && (bytes != sizeof(*out) || out->abi != OPD_NPU_ABI))
            rc = {OPD_NPU_PROTOCOL, EPROTO};
    }
    const auto kr = conn ? IOServiceClose(conn) : KERN_SUCCESS;
    return rc.domain ? rc : ioStatus(kr);
}

extern "C" opd_npu_status opd_npu_listener_status(opd_npu_session *s) {
    std::lock_guard<std::mutex> guard(s->listenerLock);
    return s->listenerState;
}

extern "C" uint8_t *opd_npu_arena(opd_npu_session *s) {
    return s->arena;
}

extern "C" opd_npu_status opd_npu_last_call(opd_npu_session *s, OpdNpuResult *out) {
    if (!s || !out) return {OPD_NPU_SYSTEM, EINVAL};
    std::lock_guard<std::mutex> guard(s->foreground);
    *out = s->last;
    return {};
}

extern "C" opd_npu_status opd_npu_mapped_graph(opd_npu_session *s, OpdNpuInvokeIn *req,
                                                OpdNpuResult *out) {
    std::lock_guard<std::mutex> guard(s->foreground);
    if (s->transportFault.domain) return s->transportFault;
    {
        std::lock_guard<std::mutex> lock(s->listenerLock);
        if (s->listenerState.domain) return s->listenerState;
    }
    req->handle = s->module;
    const bool job = (req->sc >> 24) == OPD_NPU_METHOD_GRAPH_JOB;
    const unsigned count = ((req->sc >> 16) & 255u) + ((req->sc >> 8) & 255u);
    opd_npu_status rc{};
    if (job && count == OPD_NPU_MAX_ARGS + 1) {
        OpdNpuInvokeTailIn extended{*req, opdJobStats};
        rc = s->command(OpdNpuInvokeTail, &extended, sizeof(extended), out);
    } else {
        if (job) {
            if (!count || count > OPD_NPU_MAX_ARGS) return {OPD_NPU_PROTOCOL, EINVAL};
            req->args[count - 1] = opdJobStats;
        }
        rc = s->command(OpdNpuInvoke, req, sizeof(*req), out);
    }
    if (rc.domain == OPD_NPU_IOKIT && rc.detail == int(kIOReturnBusy)) return rc;
    if (rc.domain && rc.domain != OPD_NPU_DSP) s->transportFault = rc;
    return rc;
}

extern "C" opd_npu_status opd_npu_open(const char *dir, opd_npu_session **out) {
    return opd_npu_open_checked(dir, OPD_NPU_ABI_VERSION, out);
}

extern "C" opd_npu_status opd_npu_open_checked(const char *dir, uint32_t required, opd_npu_session **out) {
    if (!out || !dir) return {OPD_NPU_SYSTEM, EINVAL};
    *out = nullptr;
    auto s = std::unique_ptr<opd_npu_session>(new(std::nothrow) opd_npu_session);
    if (!s) return {OPD_NPU_SYSTEM, ENOMEM};
    const auto rc = s->start(dir, required);
    if (rc.domain) {
        const auto cleanup = s->stop();
        if (cleanup.domain) fprintf(stderr, "NPU cleanup: domain=%d detail=%d\n", cleanup.domain, cleanup.detail);
        return rc;
    }
    *out = s.release();
    return {};
}

extern "C" opd_npu_status opd_npu_invoke(opd_npu_session *s, uint32_t method,
                                          const opd_npu_input *inputs, uint32_t nin,
                                          const opd_npu_output *outputs, uint32_t nout) {
    if (!s || method > OPD_NPU_METHOD_RAW) return {OPD_NPU_SYSTEM, EINVAL};
    return s->run(s->module, method, inputs, nin, outputs, nout);
}

extern "C" opd_npu_status opd_npu_close(opd_npu_session *s) {
    if (!s) return {OPD_NPU_SYSTEM, EINVAL};
    const auto rc = s->stop();
    delete s;
    return rc;
}
