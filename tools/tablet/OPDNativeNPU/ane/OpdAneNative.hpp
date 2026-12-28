// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included after OpdAneXPC.hpp. The control client creates a program on
// behalf of a different process. The evaluator receives only a handle.
#pragma once
#include "DetectorCatalog.h"
#include "OpdAneMetadata.hpp"

namespace {
static bool nativeDetectorInterface(const Program &p) {
    using namespace opd_ane::detector_metadata;
    if (!p.cpu_plan || !p.npu_plan || !p.npu_plan->supported ||
        p.cpu_plan->procs.size() != 1 || !p.npu_plan->procs.empty()) return false;
    const auto &graph = *p.npu_plan;
    if (milGraph(graph, p.cpu_plan->procs.front()) != 0 || graph.inputs.size() != 1 ||
        graph.outputs.size() != 7 || graph.inputs.front().name != input[0].symbol ||
        graph.inputs.front().dtype != "pixel_buffer_bgra8" ||
        graph.inputs.front().byte_size != input[0].bytes()) return false;
    for (unsigned i = 0; i < 7; ++i) {
        const auto &desc = graph.outputs[i];
        const auto &tensor = outputs[i];
        if (desc.name + "@output" != tensor.symbol || desc.dtype != "fp16" ||
            desc.shape != std::vector<uint32_t>{1, tensor.planes, tensor.side, tensor.side}) return false;
    }
    return true;
}

static bool sequenceInterface(const Program &p, opd_ane::TextProgram kind) {
    using namespace opd_ane;
    if (!p.cpu_plan || !p.npu_plan || !p.npu_plan->supported ||
        p.cpu_plan->procs.size() != SequenceProcedures || p.npu_plan->procs.size() != SequenceProcedures)
        return false;
    for (unsigned i = 0; i < SequenceProcedures; ++i) {
        const auto &cp = p.cpu_plan->procs[i];
        const auto w = sequenceWidths[i];
        const int graph = milGraph(*p.npu_plan, cp);
        if (graph < 0 || cp.name != "main_ane_" + std::to_string(w)) return false;
        const auto &compiled = p.npu_plan->procs[graph];
        const auto &inputs = compiled.inputs;
        const auto &outputs = compiled.outputs;
        if (inputs.size() != 2 || outputs.size() != 1 ||
            inputs[0].name != "img_input" || inputs[0].dtype != "fp16" ||
            inputs[0].shape != std::vector<uint32_t>{4, 1, 32, w} ||
            inputs[1].name != "pe_pe_to_fp16" || inputs[1].dtype != "fp16" ||
            inputs[1].shape != std::vector<uint32_t>{5000, 1, 128} ||
            outputs[0].name != "output_label_prob_map" || outputs[0].dtype != "fp16" ||
            outputs[0].shape != std::vector<uint32_t>{4, w / 4, sequenceClasses(kind)}) return false;
    }
    return true;
}

// Only the native Espresso contract has a leading default. Never shift
// the private XPC profile's existing 60 configuration IDs.
static bool bindCJ(Program &p) {
    using namespace opd_ane;
    if (!p.esp_plan || !p.esp_plan->ready || !p.esp_dyn || !p.esp_dyn->has_dynamic_width || !p.npu_plan)
        return false;
    auto &ep = *p.esp_plan;
    if (ep.config_names.size() != CJProcedures - 1 || ep.config_widths.size() != CJProcedures - 1 ||
        ep.inputs.size() != 1 || ep.outputs.size() != 1 || ep.inputs[0].name != "img_input" ||
        ep.inputs[0].n != 4 || ep.inputs[0].h != 32 || ep.inputs[0].c != 1 || ep.inputs[0].w != cjWidths[0] ||
        ep.outputs[0].name != "output.3" || ep.outputs[0].n != 4 || ep.outputs[0].h != 25 ||
        ep.outputs[0].c != 1 || ep.outputs[0].w != 192) return false;
    for (unsigned i = 1; i < CJProcedures; ++i) {
        if (ep.config_widths[i - 1] != cjWidths[i] ||
            ep.config_names[i - 1] != "img_input_1_4_1_32_" + std::to_string(cjWidths[i]) + "_") return false;
    }
    ep.config_names.insert(ep.config_names.begin(), "default");
    ep.config_widths.insert(ep.config_widths.begin(), cjWidths[0]);
    return true;
}

class NativePrograms {
    using Clock = std::chrono::steady_clock;
    enum State { Sizing, LoadedPlan, Prepared };
    struct Binding {
        uint32_t controlPid, connection;
        opd_ane::NativeCreate create;
        State state;
        Clock::time_point since;
        std::shared_ptr<Program> plan;

        bool controlledBy(const X1ECdspAneReq &q) const {
            return q.pid == controlPid && q.reserved == connection;
        }
    };
    // Only the serial dequeue thread changes this table. The compute queue
    // looks up prepared programs in registry under its existing mutex.
    std::unordered_map<uint64_t, Binding> bindings;
    // A single plan per model, scoped to this controller and process
    // generation. Cache neither a program handle nor any surface rights.
    // A numerical demotion persists across reloads just like a promotion.
    struct Resident {
        uint32_t controller = 0, owner = 0, version = 0;
        opd_ane::NativeIdentity identity{};
        std::shared_ptr<Program> plan;
    };
    Resident detector, orientation, latin, cj;

    std::shared_ptr<Program> load(const X1ECdspAneReq &q, const opd_ane::NativeCreate &c,
                                  opd_ane::TextProgram kind) {
        using namespace opd_ane;
        Resident *slot = nullptr;
        NSString *file = nil;
        const char *expected = nullptr;
        ModelRequest source;
        source.key = "main";
        switch (kind) {
        case TextProgram::Detector:
            slot = &detector; file = @"cr_td_model_v3_e5.mlmodelc.bundle"; expected = "cr_td"; break;
        case TextProgram::Orientation:
            slot = &orientation; file = @"cr_orientation_model_v1_e5.mlmodelc.bundle"; expected = "cr_orientation"; break;
        case TextProgram::Latin:
            slot = &latin; file = @"cr_tr_model_latincyrillic_v3_e5.mlmodelc.bundle"; expected = "cr_tr"; break;
        case TextProgram::CJ:
            slot = &cj; file = @"cr_tr_model_cj_v3.mlmodelc.bundle"; expected = "cj_v3";
            source.segment.inputs = {"img_input"};
            source.segment.outputs = {"output.3"};
            source.key = "0:img_input:output.3";
            break;
        default: return nullptr;
        }
        if (slot->plan && slot->controller == q.reserved && slot->owner == c.ownerPid &&
            slot->version == c.ownerVersion && !memcmp(&slot->identity, &c.identity, sizeof(c.identity)))
            return slot->plan;
        auto url = [NSURL fileURLWithPath:[resources stringByAppendingString:file]];
        source.url = resourceURL(url, source.name);
        if (!source.url || source.name != expected) return nullptr;
        auto p = compileProgram(source);
        if (!p) return nullptr;
        if (kind == TextProgram::CJ) {
            if (!bindCJ(*p)) return nullptr;
        } else if (kind == TextProgram::Detector) {
            if (!nativeDetectorInterface(*p)) return nullptr;
        } else if (!sequenceInterface(*p, kind)) return nullptr;
        *slot = {q.reserved, c.ownerPid, c.ownerVersion, c.identity, p};
        return p;
    }

    void unprepare(uint64_t handle, Binding &b) {
        if (b.state != Prepared) return;
        std::lock_guard<std::mutex> lock(registry.mu);
        registry.handles.erase(handle);
        b.state = LoadedPlan;
    }

    void remove(uint64_t handle) {
        auto it = bindings.find(handle);
        if (it == bindings.end()) return;
        unprepare(handle, it->second);
        bindings.erase(it);
    }

    static int reject(const X1ECdspAneReq &q, const char *why, int error = kIOReturnBadArgument) {
        fprintf(stderr, "[opd-aned] reject request=%llu reason=%s\n", q.reqId, why);
        return error;
    }

    template<class Install>
    int create(const X1ECdspAneReq &q, X1ECdspAneResp &out, Install install, uint64_t &changed) {
        using namespace opd_ane;
        if (q.structInSz != sizeof(NativeCreate) || q.structOutCap != NativeOutputBytes)
            return reject(q, "native-envelope");
        NativeCreate c{};
        memcpy(&c, q.structIn, sizeof(c));
        const auto kind = textProgram(c.identity);
        const bool sequence = kind == TextProgram::Orientation || kind == TextProgram::Latin;
        if (!c.ownerPid || !c.ownerVersion || kind == TextProgram::Unknown)
            return reject(q, "native-identity", kIOReturnUnsupported);
        auto describe = [&](uint8_t *extra) {
            if (sequence) sequenceMetadata(changed, out.structOut, extra, kind);
            else if (kind == TextProgram::CJ) cjMetadata(changed, out.structOut, extra);
            else detectorMetadata(changed, out.structOut, extra, detectorLayout(c.identity));
        };
        if (q.selector == 2) {
            if (c.handle) return reject(q, "native-first-handle");
            if (bindings.size() >= 64 || !q.reqId || q.reqId > UINT32_MAX)
                return reject(q, "native-full", kIOReturnNoResources);
            auto p = load(q, c, kind);
            if (!p) return reject(q, "native-interface", kIOReturnUnsupported);
            // Kernel ticket numbers remain unique across worker restarts
            // within a boot. A late handle cannot alias the next session.
            changed = 0x4f50444e00000000ULL | q.reqId;
            if (!bindings.emplace(changed, Binding{q.pid, q.reserved, c, Sizing, Clock::now(), p}).second) {
                changed = 0;
                return reject(q, "native-duplicate");
            }
            describe(nullptr);
        } else {
            auto it = bindings.find(c.handle);
            if (it == bindings.end() || !it->second.controlledBy(q) || it->second.state != Sizing)
                return reject(q, "native-phase", kIOReturnNotPermitted);
            auto &b = it->second;
            if (b.create.ownerPid != c.ownerPid || b.create.ownerVersion != c.ownerVersion ||
                memcmp(&b.create.identity, &c.identity, sizeof(c.identity)))
                return reject(q, "native-changed", kIOReturnNotPermitted);
            changed = c.handle;
            const size_t bytes = sequence ? SequenceExtraBytes : kind == TextProgram::CJ ? CJExtraBytes : NativeExtraBytes;
            std::vector<uint8_t> table(bytes);
            describe(table.data());
            if (!install(table.data(), table.size())) return reject(q, "native-table", kIOReturnIOError);
            b.state = LoadedPlan;
            b.since = Clock::now();
        }
        out.structOutSz = NativeOutputBytes;
        return 0;
    }

    template<class Install>
    int process(const X1ECdspAneReq &q, X1ECdspAneResp &out, Install install, uint64_t &changed) {
        using namespace opd_ane;
        const bool control = q.ucType == NativeControl;
        if (!q.pid || !q.reserved || (!control && q.ucType != NativeDirect) || q.isAsync)
            return reject(q, "native-role", kIOReturnNotPermitted);
        if (q.selector == 0) {
            if (q.structInSz != 136 || q.structOutCap != 136) return reject(q, "native-open-size");
            uint64_t h = Request::read<uint64_t>(q, 0);
            if (control ? h != 0 : !findProgram(h, q.pid, q.reserved, q.ucType))
                return reject(q, "native-open-owner", kIOReturnNotPermitted);
            memcpy(out.structOut, q.structIn, 136);
            out.structOut[0x1c] = control ? 1 : 0;
            out.structOutSz = 136;
            return 0;
        }
        if (q.selector == 1) {
            if (control) {
                for (auto *slot : {&detector, &orientation, &latin, &cj})
                    if (slot->controller == q.reserved) *slot = {};
                for (auto it = bindings.begin(); it != bindings.end();) {
                    if (!it->second.controlledBy(q)) { ++it; continue; }
                    unprepare(it->first, it->second);
                    it = bindings.erase(it);
                }
            }
            return 0;
        }
        if (!control) {
            // ANEServices type 1: surfaces are retained on each request;
            // there is no persistent DMA mapping or caller-visible IOVA.
            if ((q.selector != 5 && q.selector != 6) || q.structInSz != 3112 ||
                (q.selector == 5 && (q.structOutCap != 3112 || q.scalarInCnt != 1)) ||
                Request::read<uint32_t>(q, 0xc10) > 128)
                return reject(q, "native-map");
            uint64_t h = Request::read<uint64_t>(q, 0xc08);
            if (!findProgram(h, q.pid, q.reserved, q.ucType))
                return reject(q, "native-map-owner", kIOReturnNotPermitted);
            if (q.selector == 5) {
                out.structOutSz = 3112;
                out.scalarOutCnt = 1;
                memcpy(out.structOut, q.structIn, 3112);
            }
            return 0;
        }
        if (q.selector == 7 && !q.structInSz && q.structOutCap == 128) {
            out.structOutSz = 128;
            return 0;
        }
        if (q.selector == 2 || q.selector == 3) return create(q, out, install, changed);
        if (!((q.selector == 4 && q.structInSz == 56 && q.structOutCap == 56) ||
              (q.selector == 5 && q.structInSz == 56 && !q.structOutCap) ||
              (q.selector == 6 && q.structInSz == 16 && !q.structOutCap)))
            return reject(q, "native-operation", kIOReturnUnsupported);
        const uint64_t h = Request::read<uint64_t>(q, 0);
        auto it = bindings.find(h);
        if (it == bindings.end() || !it->second.controlledBy(q))
            return reject(q, "native-controller", kIOReturnNotPermitted);
        auto &b = it->second;
        if (q.selector == 6) { remove(h); return 0; }
        if (q.selector == 5) {
            if (b.state != Prepared) return reject(q, "native-unprepared");
            unprepare(h, b);
            return 0;
        }
        if (b.state != LoadedPlan || Request::read<uint32_t>(q, 0x30) != b.create.ownerPid)
            return reject(q, "native-prepare", kIOReturnNotPermitted);
        {
            std::lock_guard<std::mutex> lock(registry.mu);
            if (registry.handles.size() >= 64 ||
                !registry.handles.emplace(h, Loaded{0, b.create.ownerPid, b.plan, b.create.ownerVersion}).second)
                return reject(q, "native-prepare-full", kIOReturnNoResources);
        }
        changed = h;
        b.state = Prepared;
        out.structOutSz = 56;
        memcpy(out.structOut, q.structIn, 56);
        // Opaque reference to the binding's OPD-owned staging workspace.
        const uint64_t buffer = h | 0x8000000000ULL;
        memcpy(out.structOut + 0x18, &buffer, 8);
        return 0;
    }

public:
    ~NativePrograms() {
        for (auto &item : bindings) unprepare(item.first, item.second);
    }

    template<class Install, class Finish>
    bool handle(const X1ECdspAneReq &q, Install install, Finish finish) {
        const auto now = Clock::now();
        for (auto it = bindings.begin(); it != bindings.end();) {
            if (it->second.state == Sizing && now - it->second.since > std::chrono::seconds(15))
                it = bindings.erase(it);
            else ++it;
        }
        X1ECdspAneResp out{};
        out.reqId = q.reqId;
        uint64_t changed = 0;
        out.kr = process(q, out, install, changed);
        // A physical controller disconnect is a one-way close, not an RPC.
        const bool delivered = (!q.reqId && q.ucType == opd_ane::NativeControl && q.selector == 1) || finish(out);
        if (changed && (out.kr || !delivered)) remove(changed);
        if (changed && !out.kr && delivered)
            fprintf(stderr, "[opd-aned] bound request=%llu selector=%u model=%s loader=%u owner=%u\n",
                    q.reqId, q.selector, bindings.at(changed).plan->name.c_str(), q.pid,
                    bindings.at(changed).create.ownerPid);
        return delivered && !out.kr;
    }
};

[[maybe_unused]] static void providerControl(io_connect_t conn, const X1ECdspAneReq &q) {
    static NativePrograms programs;
    programs.handle(q, [&](uint8_t *data, size_t bytes) {
        OpdAneTransferIn in{q.reqId, 0, opd_ane::NativeInstallMetadata, bytes, reinterpret_cast<uintptr_t>(data)};
        OpdAneTransferOut out{};
        size_t size = sizeof(out);
        auto kr = IOConnectCallStructMethod(conn, OpdAneTransfer, &in, sizeof(in), &out, &size);
        return !kr && size == sizeof(out) && out.bytesDone == bytes && out.surfaceCap == bytes;
    }, [&](const X1ECdspAneResp &reply) { return complete(conn, reply); });
}
} // namespace
