// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private provider link. The public Apple calls still carry a pair of
// task-local pointers. Only the owning task may snapshot or fill those spans.
#pragma once
#include <stdint.h>

namespace opd_ane {
constexpr uint32_t NativeOutputBytes = 0xe8;
constexpr uint32_t NativeExtraBytes = (1 + 7) * 660 + 2880;
constexpr uint32_t SequenceProcedures = 22;
constexpr uint32_t SequenceExtraBytes = SequenceProcedures * (3 * 660 + 2880);
constexpr uint32_t CJProcedures = 61;
constexpr uint32_t CJExtraBytes = CJProcedures * (2 * 660 + 2880);
constexpr uint32_t NativeMaxProgram = 64u << 20;
constexpr uint32_t NativeInstallMetadata = 2; // OpdAneTransferIn.op, surfaceId=0
constexpr uint32_t NativeControl = 2;
constexpr uint32_t NativeDirect = 1;

struct NativeIdentity {
    uint32_t subtype;
    uint32_t reserved;
    uint8_t digest[32];
};

// Only for provider selector 2/3, synchronous, type 2. The driver replaces
// the entire external envelope, never forwards a client-supplied identity.
struct NativeCreate {
    NativeIdentity identity;
    uint64_t handle;          // Zero on 2. The first-stage result on 3.
    uint32_t ownerPid;
    uint32_t ownerVersion;
};
static_assert(sizeof(NativeCreate) == 56);
} // namespace opd_ane
