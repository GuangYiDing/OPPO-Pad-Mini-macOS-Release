// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Opd2515TelemetryProto.h"
#include "Opd2515PowerProto.h"

namespace npud {
inline bool permitted(const Opd2515CoreTelemetryV1 &t, bool lowPower, uint32_t mode) {
    constexpr uint32_t required = OPD_TELEM_FLAG_TSENS | OPD_TELEM_FLAG_BATTERY;
    // As in the platform thermal governor, a bank that reads entirely as
    // 0.0 or -0.1 degrees is unpowered, not a cool die.
    opd2515_power::TsensSummary die{};
    for (auto sample : t.tsensDeciC) {
        if (!opd_tsens_is_valid(sample)) continue;
        ++die.validCount;
        if (sample == 0 || sample == -1) ++die.emptyCount;
    }
    return !lowPower && mode != opd2515_power::kPowerSaver && mode <= opd2515_power::kPowerNone &&
           !opd2515_power::dieUnseen(die) && opd_tsens_is_valid(t.tsensMaxDeciC) &&
           t.abiVersion == OPD_TELEMETRY_ABI_VERSION && t.structSize == sizeof(t) &&
           (t.flags & required) == required && t.tsensValidCount && t.tsensMaxDeciC < 900 &&
           t.batValid && t.socPct >= 15 && t.socPct <= 100;
}
} // namespace npud
