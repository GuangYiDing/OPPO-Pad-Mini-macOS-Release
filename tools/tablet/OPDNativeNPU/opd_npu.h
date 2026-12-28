// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeNPU public C API. Method IDs and graph records live in the shared DSP header.
#pragma once
#include <stddef.h>
#include "Opd2515NpuAbi.h"
#include "dsp/opd_npu_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct opd_npu_session opd_npu_session;
typedef struct { const void *data; size_t bytes; } opd_npu_input;
typedef struct { void *data; size_t bytes; } opd_npu_output;

enum opd_npu_domain {
    OPD_NPU_OK, OPD_NPU_SYSTEM, OPD_NPU_IOKIT, OPD_NPU_DSP, OPD_NPU_LOADER, OPD_NPU_PROTOCOL
};

// detail retains the original errno, IOReturn, DSP return value or module loader error.
// Library protocol errors use errno. No successful call is emulated on the CPU.
typedef struct { enum opd_npu_domain domain; int32_t detail; } opd_npu_status;

// Inspect the kernel transport without creating a DSP process. Requires a free connection.
opd_npu_status opd_npu_info(OpdNpuInfo *info);

// Queue CDSP startup if allowed. Poll info until linked; the call never waits for boot.
opd_npu_status opd_npu_start(OpdNpuInfo *info);

// Open one dedicated DSP directory and start a single User PD. The caller owns *session
// on success, and must call opd_npu_close before unloading the library.
opd_npu_status opd_npu_open(const char *dsp_directory, opd_npu_session **session);

// Calls on one session are serialized. A 62 MiB staging space includes 128-byte
// alignment between arguments. Graph buffer indices count the plan as argument 0.
// Output bytes are copied to the caller only after a successful DSP completion.
opd_npu_status opd_npu_invoke(opd_npu_session *session, uint32_t method,
                              const opd_npu_input *inputs, uint32_t input_count,
                              const opd_npu_output *outputs, uint32_t output_count);

// Timing of the last foreground ioctl (not the reverse listener).
opd_npu_status opd_npu_last_call(opd_npu_session *session, OpdNpuResult *result);

// Call only after all foreground invocations have returned. This consumes the session.
opd_npu_status opd_npu_close(opd_npu_session *session);

#ifdef __cplusplus
}
#endif
