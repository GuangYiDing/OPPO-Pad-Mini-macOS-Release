// SPDX-License-Identifier: BSD-2-Clause-Patent
// Client side of opd-npud: lets an ordinary process run verified graphs on the Hexagon of the OPD2515.
// The daemon owns the only DSP process. No call here ever computes on the CPU instead.
//
// Return values: 0, or
//   EAGAIN     not submitted (queue deadline, PD starting/recycling, too hot):
//              use the GPU for this call; keep the graph and retry later
//   EINVAL     wrong arguments       ENOMEM  no room in the arena
//   ENOTSUP    the plan was rejected: do not load it again
//   EIO        the graph failed on the DSP: do not run it again
//   ETIMEDOUT  submitted to the DSP but no DSP reply by its deadline; discard the session
//   EPIPE      no daemon, no DSP, or the connection is lost: every handle is invalid
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_NPU_CLIENT_ABI 1u
#define OPD_NPU_CLIENT_SERVICE "org.opd2515.npud"

typedef struct opd_npu_client opd_npu_client;

enum { OPD_NPU_STARTING = 0, OPD_NPU_READY = 1, OPD_NPU_PAUSED = 2, OPD_NPU_FAILED = 3 };

typedef struct {
    uint32_t abi;         // OPD_NPU_CLIENT_ABI of the daemon
    uint32_t module_abi;  // OPD_NPU_ABI_VERSION reported by the DSP module
    uint32_t state;       // OPD_NPU_STARTING ...
    uint32_t simulated;   // 1: host simulator. Results are real, times mean nothing
    uint32_t hmx;         // 1: the module has held the matrix unit in this session
    uint32_t hvx_units, vtcm_bytes, reserved;
    uint64_t arena_free;  // what this client can still allocate
} opd_npu_client_info;

// Page aligned, zeroed, shared with the DSP. Valid until freed or until EPIPE.
typedef struct { void *ptr; uint64_t bytes; uint32_t id, reserved; } opd_npu_region;

enum {
    OPD_NPU_SPAN_IN      = 1u, // written by the client before each run
    OPD_NPU_SPAN_OUT     = 2u, // written by the DSP, read by the client after a run
    OPD_NPU_SPAN_CONST   = 4u, // weights: complete before load, never changed afterwards
    OPD_NPU_SPAN_SCRATCH = 8u, // only the DSP reads and writes it
};
typedef struct { uint32_t region, offset, bytes, use; } opd_npu_span; // offset: multiple of 128

typedef struct { uint32_t queue_us, dsp_us, total_us, backend, submit_us, wake_us; } opd_npu_run_stats;

// Never blocks for more than 50 ms. The daemon may still be starting the DSP: see info.state.
int opd_npu_client_open(opd_npu_client **out);
int opd_npu_client_get_info(opd_npu_client *c, opd_npu_client_info *info);
int opd_npu_client_alloc(opd_npu_client *c, uint64_t bytes, opd_npu_region *out);
void opd_npu_client_free(opd_npu_client *c, opd_npu_region *region);

// plan: header, tensors and operators as in opd_npu_ops.h (EXEC_GRAPH). The daemon copies and checks it, so
// later changes by the client have no effect. spans[i] is external buffer i + 1 of the plan; inputs, constants
// and scratch come first (nin of them), then the outputs (nout). nin + nout <= 15.
int opd_npu_client_load(opd_npu_client *c, const void *plan, size_t plan_bytes,
                        const opd_npu_span *spans, uint32_t nin, uint32_t nout, uint32_t *graph);
// timeout_ms includes queue time. Allow up to 50 ms more for delivery of
// the daemon's verdict; loss of the IPC reply is EPIPE, not a DSP timeout.
int opd_npu_client_run(opd_npu_client *c, uint32_t graph, uint32_t timeout_ms, opd_npu_run_stats *stats);
void opd_npu_client_unload(opd_npu_client *c, uint32_t graph);

// Thread safe like every call above. Runs of one client are serialized.
void opd_npu_client_close(opd_npu_client *c);

#ifdef __cplusplus
}
#endif
