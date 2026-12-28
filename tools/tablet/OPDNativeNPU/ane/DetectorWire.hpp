// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 request layout: sqlsec/Snapdragon-Hackintosh eaa3489,
// tools/cdsp-npu/ane_system/x1e_aned.mm. See ../LICENSE.sqlsec.
#pragma once
#include "DetectorFixture.hpp"
#include <array>

namespace {
// The sender writes in deliberately reversed symbol order. It does not use
// the receiving decoder to compute offsets or the expected reply.
using DetectorPacket = std::array<uint8_t, 3152>;
static DetectorPacket detectorPacket(const Request &r, uint64_t transaction) {
    DetectorPacket data{};
    auto put = [&](size_t at, auto value) { memcpy(data.data() + at, &value, sizeof(value)); };
    put(0, r.program);
    put(8, transaction);
    put(0x20, r.nin);
    put(0x24, r.inputs[0]);
    put(0x81c, r.nout);
    for (unsigned i = 0; i < r.nout; ++i) {
        uint32_t j = r.nout - 1 - i;
        put(0x28 + 4 * i, r.outputs[j]);
        put(0x424 + 4 * i, j);
    }
    return data;
}

struct DetectorFrame {
    Buffers buffers;
    Request r{};
    std::vector<ane::CompareTensorSpec> specs;

    bool prepare(const Program &p, uint64_t handle) {
        if (!p.npu_plan || p.npu_plan->inputs.size() != 1 || p.npu_plan->outputs.size() != 7)
            return false;
        std::vector<uint8_t> input;
        if (!draw(input)) return false;
        r.program = handle;
        r.nin = 1;
        r.inputs[0] = buffers.make(input.size());
        if (!r.inputs[0]) return false;
        for (const auto &d : p.npu_plan->outputs) {
            auto width = d.shape.back();
            auto pitch = (width * 2 + 63) & ~63u;
            uint32_t sid = buffers.make(size_t(d.elms / width) * pitch);
            if (!sid) return false;
            r.outputs[r.nout++] = sid;
            specs.push_back({d.elms, width, d.elms / width, false, pitch});
        }
        ane::AneSurfaceScope local(buffers.all);
        return ane::dsp_write_iosurface_bytes(r.inputs[0], input.data(), input.size());
    }

    bool poison() const {
        // A stale comparison result must not pass as the next frame.
        for (unsigned j = 0; j < r.nout; ++j) {
            std::vector<uint8_t> bytes(IOSurfaceGetAllocSize(buffers.all.at(j + 1)), 0xff);
            if (!ane::dsp_write_iosurface_bytes(r.outputs[j], bytes.data(), bytes.size())) return false;
        }
        return true;
    }
};
} // namespace
