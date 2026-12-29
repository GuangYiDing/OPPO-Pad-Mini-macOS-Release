// SPDX-License-Identifier: BSD-2-Clause-Patent
// The census alone is not exclusion: another allocator may have selected a
// still-disabled bank or an invalid slot just before we publish our route.
#pragma once
#include <stdint.h>

bool opd_npu_boot_enabled();
namespace opd_npu {
constexpr uint32_t kRootBank = 11, kUserBank = 12, kRootSmr = 17, kUserSmr = 18;
// Both compute contexts use SMR.VALID. Reject ID0.EXIDS before
// interpreting an invalid-looking SMR or writing either context.
inline bool standardStreams(uint32_t id0, uint32_t id1) {
    return (id0 & 0x1ffu) == 128 && (id1 & 0xf00000ffu) == 0x60000050;
}
inline bool reservedBank(uint32_t bank) {
    return (bank == kRootBank || bank == kUserBank) && opd_npu_boot_enabled();
}
inline bool reservedSmr(uint32_t first, uint32_t count = 1) {
    return first <= kUserSmr && first + count > kRootSmr && opd_npu_boot_enabled();
}
} // namespace opd_npu
