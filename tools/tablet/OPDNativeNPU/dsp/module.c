// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hexagon UserPD module. The shell supplies the QuRT and HAP entry points.
// FastRPC entry and HAP layouts based on sqlsec/Snapdragon-Hackintosh eaa3489,
// tools/cdsp-npu/npu_skel.c and npu_hmx.h (BSD-2-Clause-Patent).
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "opd_internal.h"
#include "graph_job.h"
#include "pool.h"
#include "fp_probe.h"
#include "thread_probe.h"
#ifdef __hexagon__
#include <hexagon_protos.h>
#endif

#ifdef __hexagon__
#define GRAPH_BUDGET_US 1500000u
#else
// The portable code needs seconds for what the DSP does in milliseconds. The
// simulator may raise the limit when a test compares results, not the limit.
__attribute__((visibility("default"))) uint64_t opdHostBudgetUs = 1500000;
#define GRAPH_BUDGET_US opdHostBudgetUs
#endif

#define PUBLIC __attribute__((visibility("default")))
#define OPTIONAL __attribute__((weak, visibility("default")))
static uint32_t active;
static OpdNpuStats stats;
static OpdNpuSysInfo info = {
#ifdef __hexagon__
    .target_isa = (__HEXAGON_ARCH__ / 10u) * 16u + __HEXAGON_ARCH__ % 10u,
#endif
    .hmx_lock_rc = OPD_NPU_HMX_UNAVAILABLE,
    .abi_version = OPD_NPU_ABI_VERSION,
    .tag = OPD_NPU_TAG,
};

#ifdef __hexagon__
_Static_assert(sizeof(Arg) == 8, "FastRPC DSP remote_arg ABI");
PUBLIC uint32_t opd_npu_skel_handle_invoke_qaic_version = 10047;
PUBLIC const char opd_npu_skel_handle_invoke_uri[] =
    "file:///libopd_npu_skel.so?opd_npu_skel_handle_invoke&_modver=1.0";

extern int qurt_hvx_lock(int mode) PUBLIC;
extern int qurt_hvx_unlock(void) PUBLIC;
extern int qurt_hvx_get_units(void) PUBLIC;
extern int qurt_hvx_reserve(unsigned count) OPTIONAL;
extern int qurt_hvx_cancel_reserve(void) OPTIONAL;
extern int HAP_power_set(void *ctx, void *request) PUBLIC;
extern int HAP_power_destroy_client(void *ctx) PUBLIC;

typedef struct {
    uint64_t words[16];
} ResourceAttr;
extern int compute_resource_attr_init(ResourceAttr *) OPTIONAL;
extern int compute_resource_attr_set_vtcm_param_v2(ResourceAttr *, uint32_t, uint32_t, uint32_t) OPTIONAL;
extern int compute_resource_attr_set_hmx_param(ResourceAttr *, uint8_t) OPTIONAL;
extern uint32_t compute_resource_acquire(ResourceAttr *, uint32_t) OPTIONAL;
extern int compute_resource_attr_get_vtcm_ptr_v2(ResourceAttr *, void **, uint32_t *) OPTIONAL;
extern int compute_resource_hmx_lock2(uint32_t, uint32_t) OPTIONAL;
extern int compute_resource_hmx_unlock2(uint32_t, uint32_t) OPTIONAL;
extern int compute_resource_hmx_lock(uint32_t) OPTIONAL;
extern int compute_resource_hmx_unlock(uint32_t) OPTIONAL;
extern int compute_resource_release(uint32_t) OPTIONAL;

static uint32_t powerClient;
uint64_t readCycles(void) {
    uint64_t cycles;
    __asm__ volatile("%0 = c15:14" : "=r"(cycles));
    return cycles;
}

void flushOutput(void *ptr, uint32_t bytes) {
    if (!bytes) return;
    const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)63u;
    const uintptr_t last = ((uintptr_t)ptr + bytes - 1) & ~(uintptr_t)63u;
    for (uintptr_t p = start;; p += 64) {
        Q6_dccleaninva_A((void *)p);
        if (p == last) break;
    }
    __asm__ volatile("syncht" ::: "memory");
}

// HAP MIPS/BW payload at offset 8. The daemon sends IDLE after a 100 ms
// quiet period. Direct callers relinquish the vote at the end of each RPC.
static bool voted, sessionActive;
static int vote(bool enable) {
    if (voted == enable) return 0;
    // HMX follows the clock vote on the same HAP client. IDLE follows
    // the last vector unlock and removes the latency constraint as well.
    struct ClockRequest {
        uint32_t type, unused, setMips, perThread, total, setBus;
        uint64_t bytesPerSec;
        uint16_t usage;
        uint8_t setLatency, pad;
        uint32_t latency, reserved[20];
    } req = {.type = 1,
             .setMips = 1,
             .perThread = 1500,
             .total = 3000,
             .setBus = 1,
             .bytesPerSec = 25000000000ull,
             .setLatency = 1,
             .latency = 10};
    _Static_assert(sizeof(req) == 120 && offsetof(struct ClockRequest, setLatency) == 0x22,
                   "HAP MIPS/BW request");
    int rc = enable ? HAP_power_set(&powerClient, &req) : HAP_power_destroy_client(&powerClient);
    if (!rc) voted = enable;
    return rc;
}
static int sessionVote(bool enable) {
    if (vote(enable)) return OPD_NPU_UNSUPPORTED;
    sessionActive = enable;
    return 0;
}
enum { POWER_HVX = 2, POWER_HMX = 13 };
static int power(uint32_t type, bool enable) {
    struct {
        uint32_t type, unused;
        uint64_t payload[14];
    } req = {type, 0, {enable}};
    _Static_assert(sizeof(req) == 120, "HAP_power_request size");
    return HAP_power_set(&powerClient, &req);
}

// This shell rejects lock2 mode 1 with rc=2 before entering QuRT.
// Mode 0 issues the same compute-resource request as the original lock.
static bool hasLock2(void) {
    return compute_resource_hmx_lock2 && compute_resource_hmx_unlock2;
}
void scratchRelease(Scratch *s) {
    if (s->locked) {
        if (hasLock2())
            compute_resource_hmx_unlock2(s->id, 0);
        else
            compute_resource_hmx_unlock(s->id);
        power(POWER_HMX, false);
    }
    if (s->id) compute_resource_release(s->id);
    *s = (Scratch){0};
}

int scratchAcquire(Scratch *s, uint32_t bytes, bool hmx) {
    if (hmx) {
        info.matrix_flags &= ~2u;
        info.hmx_lock_rc = OPD_NPU_HMX_UNAVAILABLE;
        info.resource_status &= 0x00ffffffu;
    }
    const int denied = hmx ? OPD_NPU_HMX_UNAVAILABLE : OPD_NPU_VTCM_UNAVAILABLE;
    if (!bytes || bytes > (8u << 20) || !compute_resource_attr_init ||
        !compute_resource_attr_set_vtcm_param_v2 || !compute_resource_acquire ||
        !compute_resource_attr_get_vtcm_ptr_v2 || !compute_resource_release)
        return denied;
    if (hmx && (!compute_resource_attr_set_hmx_param ||
                (!hasLock2() && !(compute_resource_hmx_lock && compute_resource_hmx_unlock))))
        return denied;
    ResourceAttr attr = {0};
    uint32_t request = (bytes + 65535u) & ~65535u;
    if (compute_resource_attr_init(&attr) != 0 ||
        compute_resource_attr_set_vtcm_param_v2(&attr, request, request, 0) != 0 ||
        (hmx && compute_resource_attr_set_hmx_param(&attr, 1) != 0))
        return denied;

    s->id = compute_resource_acquire(&attr, 100000);
    if (!s->id) return denied;
    if (compute_resource_attr_get_vtcm_ptr_v2(&attr, &s->base, &s->bytes) || !s->base || s->bytes < bytes ||
        ((uintptr_t)s->base & 127u)) {
        scratchRelease(s);
        return denied;
    }
    if (hmx) {
        int rc = power(POWER_HMX, true);
        info.resource_status = (info.resource_status & 0xffffffu) | ((uint32_t)rc << 24);
        if (rc) {
            scratchRelease(s);
            return denied;
        }
        info.hmx_lock_rc =
            hasLock2() ? compute_resource_hmx_lock2(s->id, 0) : compute_resource_hmx_lock(s->id);
        if (info.hmx_lock_rc) {
            power(POWER_HMX, false);
            scratchRelease(s);
            return denied;
        }
        s->locked = true;
        stats.hmx_ever = 1;
        info.matrix_flags |= 2;
    }
    return 0;
}

typedef struct {
    bool powered, reserved, locked;
} VectorLease;
static VectorLease lockVector(void) {
    VectorLease lease = {0};
    int units = qurt_hvx_get_units();
    info.hvx_units = units > 0 ? ((uint32_t)units >> 8) & 255u : 0;
    int reserve = -1, lock = OPD_NPU_HVX_UNAVAILABLE;
    if (units > 0 && power(POWER_HVX, true) == 0) {
        lease.powered = true;
        if (qurt_hvx_reserve && qurt_hvx_cancel_reserve) {
            // This shell's compatibility wrapper rejects counts above four.
            // Actual admission is by qurt_hvx_lock on each worker.
            reserve = qurt_hvx_reserve(minimum(info.hvx_units, 4));
            lease.reserved = reserve > 0;
        }
        lock = qurt_hvx_lock(1); // HVX 128-byte mode
        lease.locked = lock == 0;
    }
    info.resource_status = (info.resource_status & 0xff000000u) | ((uint32_t)reserve & 255u) |
                           (((uint32_t)lock & 255u) << 8) | (lease.locked ? 1u << 16 : 0u);
    return lease;
}

static void unlockVector(VectorLease lease) {
    if (lease.locked) qurt_hvx_unlock();
    if (lease.reserved) qurt_hvx_cancel_reserve();
    if (lease.powered) power(POWER_HVX, false);
}

#else
// The host exposes the same dispatcher, never a fabricated HVX or HMX grant.
static int qurt_hvx_get_units(void) {
    return 0;
}
static int sessionVote(bool enable) {
    (void)enable;
    return 0;
}
typedef struct {
    bool locked;
} VectorLease;
static VectorLease lockVector(void) {
    return (VectorLease){true};
}
static void unlockVector(VectorLease lease) {
    (void)lease;
}
#endif

static int sysInfo(Buffer out) {
    if (out.bytes < 16) return SHORT_BUFFER;
    const uint64_t t0 = readCycles();
    VectorLease lease = lockVector();
    unlockVector(lease);
    Scratch probe = {0};
    info.matrix_flags &= ~1u;
    info.vtcm_kib = 0;
    if (!scratchAcquire(&probe, 65536, false)) {
        info.matrix_flags |= 1;
        info.vtcm_kib = probe.bytes / 1024;
        scratchRelease(&probe);
    }
    info.cycle_delta = (uint32_t)(readCycles() - t0);
    __builtin_memcpy(out.ptr, &info, minimum(out.bytes, sizeof(info)));
    return 0;
}

static int directConv(Arg *args, uint32_t nin, bool depthwise, uint32_t *backend) {
    if (nin != 3 || args[0].buf.bytes < (depthwise ? 32u : 48u)) return BAD_ARGS;
    const uint32_t *p = args[0].buf.ptr;
    uint32_t flags, relu;
    Conv c;
    if (depthwise) {
        flags = args[0].buf.bytes >= 36 ? p[8] : 0;
        relu = p[5];
        c = (Conv){args[0].buf.bytes >= 40 ? one(p[9]) : 1,
                   p[0],
                   p[1],
                   p[2],
                   p[0],
                   3,
                   3,
                   one(p[3]),
                   one(p[3]),
                   p[4],
                   p[4],
                   p[6],
                   p[7],
                   p[0],
                   0,
                   false, 0};
    } else {
        flags = args[0].buf.bytes >= 52 ? p[12] : 0;
        relu = p[11];
        c = (Conv){p[0],      p[1], p[2], p[3], p[4],  p[5], p[6], one(p[7]),
                   one(p[7]), p[8], p[8], p[9], p[10], 1,    0,    false, 0};
    }
    if (flags & ~(X1E_NPU_GEMM_FLAG_FORCE_HVX | X1E_NPU_FLAG_NHWC | X1E_NPU_FLAG_ACT_MASK))
        return OPD_NPU_UNSUPPORTED;
    c.nhwc = (flags & X1E_NPU_FLAG_NHWC) != 0;
    c.act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;
    if (!c.act && relu) c.act = X1E_NPU_ACT_RELU;
    if (!convShape(&c)) return BAD_SHAPE;
    uint32_t w = product(c.co, c.ci / c.groups, c.kh, c.kw);
    Buffer weights = args[2].buf, bias = {0};
    if (!fits(weights, w, 2)) return SHORT_BUFFER;
    if (weights.bytes > 2 * w) {
        if ((weights.bytes - 2 * w) / 2 < c.co) return SHORT_BUFFER;
        bias = (Buffer){(Half *)weights.ptr + w, weights.bytes - 2 * w};
    }
    return convolution(&c, flags, args[1].buf, weights, bias, args[nin].buf, backend);
}

static int compute(uint32_t method, Arg *args, uint32_t nin, uint32_t nout, uint32_t *backend) {
    if (nout != 1 || !nin) return BAD_ARGS;
    Buffer out = args[nin].buf;
    const uint32_t *p = args[0].buf.ptr;
    switch (method) {
    case X1E_NPU_SKEL_METHOD_HVX_ADD:
        if (nin != 2 || args[0].buf.bytes != out.bytes || args[1].buf.bytes != out.bytes || !out.bytes ||
            out.bytes % 128)
            return BAD_ARGS;
        if (overlaps(args[0].buf, out) || overlaps(args[1].buf, out)) return BAD_ARGS;
        hvxAdd(args[0].buf.ptr, args[1].buf.ptr, out.ptr, out.bytes);
        *backend = OPD_NPU_BACKEND_HVX;
        return 0;
    case X1E_NPU_SKEL_METHOD_VECMAT_FP16:
    case X1E_NPU_SKEL_METHOD_GEMM_FP16:
        if (args[0].buf.bytes < 16 || nin != (p[3] & X1E_NPU_GEMM_FLAG_HAS_BIAS ? 4u : 3u)) return BAD_ARGS;
        return matmul(p[0], p[1], p[2], p[3], args[1].buf, args[2].buf,
                      nin == 4 ? args[3].buf : (Buffer){0}, out, backend);
    case X1E_NPU_SKEL_METHOD_CONV2D_FP16:
    case X1E_NPU_SKEL_METHOD_DWCONV3_FP16:
        *backend = OPD_NPU_BACKEND_HVX;
        return directConv(args, nin, method == X1E_NPU_SKEL_METHOD_DWCONV3_FP16, backend);
    case X1E_NPU_SKEL_METHOD_GEMM_Q4_0:
    case X1E_NPU_SKEL_METHOD_PACK_Q4_F16:
    case X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8:
        *backend = OPD_NPU_BACKEND_SCALAR;
        return quantized(method, args, nin);
    case X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16:
        if (nin != 2 || args[0].buf.bytes < 16) return BAD_ARGS;
        *backend = OPD_NPU_BACKEND_SCALAR;
        return prepack(p[0], p[1], p[2], args[1].buf, out);
    default:
        return OPD_NPU_UNSUPPORTED;
    }
}

static int rawDispatch(Arg *args, unsigned nin, unsigned nout) {
    if (nin == 2 && args[0].buf.bytes == 4 && *(const uint32_t *)args[0].buf.ptr == OPD_FP_PROBE) {
        if (nout != 1 || args[1].buf.bytes != 128 || args[2].buf.bytes != FP_PROBE_ROWS * 128 ||
            ((uintptr_t)args[2].buf.ptr & 127) || overlaps(args[1].buf, args[2].buf) ||
            overlaps(args[0].buf, args[2].buf))
            return BAD_ARGS;
#ifdef __hexagon__
        VectorLease lease = lockVector();
        if (lease.locked) fpProbe(args[1].buf.ptr, args[2].buf.ptr);
        unlockVector(lease);
        return lease.locked ? 0 : OPD_NPU_HVX_UNAVAILABLE;
#else
        return OPD_NPU_UNSUPPORTED;
#endif
    }
    if (nin != 1 || args[0].buf.bytes < 4) return BAD_ARGS;
    const uint32_t *req = args[0].buf.ptr;
    if (req[0] == OPD_LOCK_PROBE) {
        if (args[0].buf.bytes != 4 || nout != 1 || args[1].buf.bytes != sizeof(MatrixProbe) ||
            overlaps(args[0].buf, args[1].buf))
            return BAD_ARGS;
#ifdef __hexagon__
        Scratch s = {0};
        int rc = scratchAcquire(&s, 196608, true);
        MatrixProbe t = {rc, info.hmx_lock_rc, s.bytes, s.locked, info.resource_status >> 24};
        scratchRelease(&s);
        __builtin_memcpy(args[1].buf.ptr, &t, sizeof(t));
        return 0;
#else
        return OPD_NPU_UNSUPPORTED;
#endif
    }
    if (req[0] == OPD_THREAD_PROBE) {
        if (args[0].buf.bytes != 4 || nout != 1 || args[1].buf.bytes != sizeof(ThreadProbe) ||
            overlaps(args[0].buf, args[1].buf))
            return BAD_ARGS;
#ifdef __hexagon__
        VectorLease lease = lockVector();
        if (lease.locked) {
            poolStart(info.hvx_units);
            ThreadProbe t = {0};
            probeThreads(&t);
            __builtin_memcpy(args[1].buf.ptr, &t, sizeof(t));
        }
        unlockVector(lease);
        return lease.locked ? 0 : OPD_NPU_HVX_UNAVAILABLE;
#else
        return OPD_NPU_UNSUPPORTED;
#endif
    }
    if (req[0] == OPD_NPU_RAW_EMPTY) return !nout && args[0].buf.bytes == 4 ? 0 : BAD_ARGS;
    if (args[0].buf.bytes != 8 || req[0] > OPD_NPU_RAW_HMX || (req[1] != 1 && req[1] != MAX_WORKERS) ||
        (req[0] == OPD_NPU_RAW_HMX && req[1] != 1))
        return BAD_ARGS;
    bool ddr = req[0] == OPD_NPU_RAW_DDR_READ || req[0] == OPD_NPU_RAW_DDR_WRITE;
    if (nout != (ddr ? 2u : 1u) || args[1].buf.bytes != sizeof(OpdNpuRate) ||
        overlaps(args[0].buf, args[1].buf))
        return BAD_ARGS;
    if (ddr && (args[2].buf.bytes != OPD_NPU_RAW_DDR_BYTES || ((uintptr_t)args[2].buf.ptr & 127) ||
                overlaps(args[2].buf, args[0].buf) || overlaps(args[2].buf, args[1].buf)))
        return BAD_ARGS;
#ifdef __hexagon__
    VectorLease lease = lockVector();
    if (!lease.locked) {
        unlockVector(lease);
        return OPD_NPU_HVX_UNAVAILABLE;
    }
    poolStart(info.hvx_units);
    OpdNpuRate rate = {0};
    // Do not inject an automatic vote: compare the ACTIVE and IDLE states.
    int rc = rawRate(req[0], req[1], ddr ? args[2].buf : (Buffer){0}, &rate);
    unlockVector(lease);
    if (!rc) __builtin_memcpy(args[1].buf.ptr, &rate, sizeof(rate));
    return rc;
#else
    return OPD_NPU_UNSUPPORTED;
#endif
}

static int dispatch(uint32_t sc, Arg *args) {
    const uint32_t method = (sc >> 24) & 31u, nin = (sc >> 16) & 255u, nout = (sc >> 8) & 255u;
    const bool job = method == OPD_NPU_METHOD_GRAPH_JOB;
    if (!args || (sc & 0xffu) || nin + nout > MAX_ARGS + (job ? 1u : 0u)) return BAD_ARGS;
    for (unsigned i = 0; i < nin + nout; ++i) {
        Buffer b = args[i].buf;
        if (!b.ptr || !b.bytes || (uintptr_t)b.ptr > UINTPTR_MAX - (b.bytes - 1)) return BAD_ARGS;
    }
    if (!nin && method == X1E_NPU_SKEL_METHOD_SYS_INFO && nout == 1) return sysInfo(args[0].buf);
    if (!nin || (method != X1E_NPU_SKEL_METHOD_HVX_ADD && ((uintptr_t)args[0].buf.ptr & 3)))
        return BAD_ARGS;
    if (method == X1E_NPU_SKEL_METHOD_ECHO) {
        if (nin != 1 || nout != 1 || args[0].buf.bytes < 4 || args[1].buf.bytes < 4) return BAD_ARGS;
        const uint64_t cycles = readCycles();
        uint32_t echo[] = {*(const uint32_t *)args[0].buf.ptr ^ 0x5a5a1234u, (uint32_t)qurt_hvx_get_units(),
                           (uint32_t)cycles, (uint32_t)(cycles >> 32)};
        __builtin_memcpy(args[1].buf.ptr, echo, minimum(args[1].buf.bytes, sizeof(echo)));
        return 0;
    }
    if (method == OPD_NPU_METHOD_RAW) return rawDispatch(args, nin, nout);
    if (method == OPD_NPU_METHOD_SESSION) {
        if (nin != 1 || args[0].buf.bytes != 4) return BAD_ARGS;
        uint32_t cmd = *(const uint32_t *)args[0].buf.ptr;
        if (cmd <= OPD_NPU_SESSION_ACTIVE && !nout) return sessionVote(cmd != 0);
        if (cmd != OPD_NPU_SESSION_STATS || nout != 1 || args[1].buf.bytes < sizeof(stats)) return BAD_ARGS;
        __builtin_memcpy(args[1].buf.ptr, &stats, sizeof(stats));
        return 0;
    }
    if (method == X1E_NPU_SKEL_METHOD_PROF_CTRL) return nin == 1 ? profileControl(args, nout) : BAD_ARGS;

    Buffer reply = {0};
    if (job) {
        if (nout < 2) return BAD_ARGS;
        reply = args[nin + nout - 1].buf;
        if (reply.bytes != sizeof(stats)) return BAD_ARGS;
        for (unsigned i = 0; i < nin + nout - 1; ++i)
            if (overlaps(reply, args[i].buf)) return BAD_ARGS;
        int rc = sessionVote(true);
        if (rc) return rc;
    }
    uint64_t start = HAP_perf_get_time_us();
    VectorLease lease = lockVector();
    uint32_t backend = OPD_NPU_BACKEND_NONE;
#ifdef __hexagon__
    if (lease.locked) {
        poolStart(info.hvx_units);
        if (!sessionActive) vote(true);
    }
#endif
    int rc = OPD_NPU_HVX_UNAVAILABLE;
    if (lease.locked) {
        if (job || method == X1E_NPU_SKEL_METHOD_EXEC_GRAPH) {
            // Leave half a second for resource release and the RPC reply.
            uint64_t deadline = start + GRAPH_BUDGET_US;
#ifndef __hexagon__
            if (!job) deadline = 0; // untimed CPU reference generator
#endif
            rc = executeGraph(args, nin, nout - job, job, deadline, &backend);
        } else
            rc = compute(method, args, nin, nout, &backend);
    }
    unlockVector(lease);
#ifdef __hexagon__
    if (!sessionActive) vote(false);
#endif
    if (rc == 0) {
#ifndef __hexagon__
        backend = OPD_NPU_BACKEND_SCALAR;
#endif
        info.last_backend = stats.backend = backend;
        stats.completed = ++info.completed;
        stats.dsp_us = (uint32_t)(HAP_perf_get_time_us() - start);
        if (job) __builtin_memcpy(reply.ptr, &stats, sizeof(stats));
    }
    return rc;
}

PUBLIC int opd_npu_skel_handle_invoke(uint64_t handle, uint32_t sc, Arg *args) {
    (void)handle;
    // QAIC handle open / close, not computational methods.
    if (sc == 0x00020001u) {
        if (!args) return BAD_ARGS;
        args[2].handle = OPD_NPU_TAG;
        return 0;
    }

    if (__atomic_exchange_n(&active, 1, __ATOMIC_ACQUIRE)) return BUSY;
    if (sc == 0x01000010u) {
#ifdef __hexagon__
        poolStop();
        sessionVote(false);
#endif
        __atomic_store_n(&active, 0, __ATOMIC_RELEASE);
        return 0;
    }
    int rc = dispatch(sc, args);
    if (!rc) {
        const uint32_t nin = (sc >> 16) & 255u, nout = (sc >> 8) & 255u;
        for (unsigned i = nin; i < nin + nout; ++i) flushOutput(args[i].buf.ptr, args[i].buf.bytes);
    }
    __atomic_store_n(&active, 0, __ATOMIC_RELEASE);
    return rc;
}
