/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Live Text ANE service for the OPD2515, adapted from sqlsec/Snapdragon-Hackintosh
 * eaa3489 (tools/cdsp-npu/ane_system/x1e_aned.mm). See ../LICENSE.sqlsec.
 * Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
 *
 * Shared ANE numerical gate and IOKit worker. This code neither registers
 * a Mach service nor trusts IOSurface IDs not owned by the active request.
 */
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <atomic>
#include <chrono>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>

#include "OpdAneRequest.h"
#include "Opd2515AneCompiled.h"
#include "X1EAneCore.hpp"
#include "X1EAneCpuRef.hpp"
#include "X1EAneEspressoCpu.hpp"
#include "X1EAneEspressoCompiler.hpp"
#include "X1EAneCompare.hpp"

namespace {
using opd_ane::Gate;
using opd_ane::Request;
namespace ane = x1e_ane;

struct Program {
    std::string name, cacheID, segment, resource;
    std::shared_ptr<ane::EspressoCpuPlan> esp_plan;
    std::shared_ptr<ane::EspressoDynamicPlan> esp_dyn;
    std::shared_ptr<ane::CpuMilProgram> cpu_plan;
    std::shared_ptr<ane::CompiledModelPlan> npu_plan;
    std::unordered_map<unsigned, Gate> gates;
    uint64_t servedByNpu = 0;
    std::mutex mu;

    ~Program() {
        if (!npu_plan) return;
        auto &st = ane::g_state();
        std::lock_guard<std::mutex> lock(st.mu);
        st.release_plan_bufs(*npu_plan);
    }
};

struct Loaded {
    uint64_t connection;
    uint32_t pid;
    std::shared_ptr<Program> program;
    uint32_t nativeVersion = 0;
};

// Handles are valid only on the connection that loaded them. The kernel supplies
// the actual submitter pid independently. A request retains its program across
// an XPC disconnect; its I/O capability expires with the matching request.
struct Registry {
    std::mutex mu;
    uint64_t nextHandle = 1;
    std::unordered_map<uint64_t, Loaded> handles;
};
static Registry registry;
static std::shared_ptr<Program> findProgram(uint64_t handle, uint32_t pid,
                                            uint32_t version = 0, uint32_t type = 0, bool *native = nullptr) {
    std::lock_guard<std::mutex> lock(registry.mu);
    const auto it = registry.handles.find(handle);
    if (it == registry.handles.end() || it->second.pid != pid) return nullptr;
    if (it->second.nativeVersion &&
        (type != opd_ane::NativeDirect || version != it->second.nativeVersion)) return nullptr;
    if (native) *native = it->second.nativeVersion != 0;
    return it->second.program;
}

using Snapshot = std::vector<std::vector<uint8_t>>;
// Standalone tests own a separate allocation for each output.
[[maybe_unused]] static bool snapshot(const Request &r, Snapshot &bytes) {
    auto *scope = ane::AneSurfaceScope::current;
    if (!scope) return false;
    bytes.resize(r.nout);
    for (unsigned i = 0; i < r.nout; ++i) {
        if (!scope->local(r.outputs[i]) || !ane::dsp_read_iosurface_bytes(r.outputs[i], bytes[i]) ||
            bytes[i].empty()) return false;
    }
    return true;
}

// The system packs multiple tensor views into one allocation. The
// remaining descriptor span bounds a transfer, not the size of a tensor.
static bool snapshot(const Request &r, Snapshot &bytes, const std::vector<ane::RawOutputLayout> &layouts) {
    auto *scope = ane::AneSurfaceScope::current;
    if (!scope || layouts.size() != r.nout) return false;
    bytes.resize(r.nout);
    for (unsigned i = 0; i < r.nout; ++i) {
        const size_t length = layouts[i].bytes;
        size_t cap = 0;
        if (!length || length > OPD_ANE_MAX_BYTES) return false;
        bytes[i].resize(length);
        if (!scope->transfer(r.outputs[i], OpdAneRead, bytes[i].data(), length, cap)) return false;
    }
    return true;
}

static ane::CompareSummary compare(const Program &p, unsigned proc, const Snapshot &dsp,
                                   const Snapshot &cpu, const std::vector<ane::RawOutputLayout> &dl,
                                   const std::vector<ane::RawOutputLayout> &cl) {
    const auto &outputs = p.npu_plan->procs.empty() ? p.npu_plan->outputs : p.npu_plan->procs[proc].outputs;
    std::vector<ane::CompareTensorSpec> specs;
    for (size_t j = 0; j < outputs.size(); ++j) {
        const auto &d = outputs[j];
        uint32_t w = d.shape.size() >= 2 ? d.shape.back() : d.elms;
        uint32_t rows = w ? d.elms / w : 0;
        bool f32 = d.dtype == "fp32" || d.dtype == "float32";
        // Validate independently reported CPU and NPU row pitches. Never
        // infer pitch from a page-rounded IOSurface allocation.
        if (f32 || !rows || j >= dl.size() || j >= cl.size() || !dl[j].bytes ||
            dl[j].width != w || cl[j].width != w || dl[j].rows != rows || cl[j].rows != rows ||
            dl[j].bytes != cl[j].bytes || dl[j].bytes % rows || dl[j].bytes / rows > UINT32_MAX) {
            ane::CompareSummary invalid;
            invalid.worst_tensor = j;
            invalid.note = "inconsistent output layout";
            return invalid;
        }
        uint32_t stride = uint32_t(dl[j].bytes / rows);
        specs.push_back({d.elms, w, rows, f32, stride});
    }
    // sqlsec permits the HDR heatmap criterion only on the text detector.
    return ane::compare_surface_bytes_strict(dsp, cpu, specs, p.name == "cr_td");
}

// MIL procedure IDs are published from the CPU interface. A different
// lowering order must not select a graph for a different enumerated width.
static int milGraph(const ane::CompiledModelPlan &np, const ane::CpuProcAst &cp) {
    auto sameInterface = [&](const auto &candidate) {
        if (candidate.inputs.size() != cp.inputs.size() ||
            candidate.outputs.size() != cp.return_names.size()) return false;
        for (size_t i = 0; i < cp.inputs.size(); ++i) {
            const auto &a = cp.inputs[i];
            const auto &b = candidate.inputs[i];
            if (a.name != b.name || a.dtype != b.dtype || a.default_shape != b.shape) return false;
        }
        for (size_t i = 0; i < cp.return_names.size(); ++i)
            if (cp.return_names[i] != candidate.outputs[i].name) return false;
        return true;
    };
    if (np.procs.empty()) return np.proc_name == cp.name && sameInterface(np) ? 0 : -1;
    int match = -1;
    for (size_t i = 0; i < np.procs.size(); ++i) {
        const auto &sp = np.procs[i];
        auto named = [&](const std::string &name) {
            return !name.empty() && (sp.name == name ||
                std::find(sp.aliases.begin(), sp.aliases.end(), name) != sp.aliases.end());
        };
        if (!named(cp.name) && !std::any_of(cp.aliases.begin(), cp.aliases.end(), named)) continue;
        if (!sameInterface(sp)) continue;
        if (match != -1) return -1; // Conflicting aliases: use the CPU reference.
        match = int(i);
    }
    return match;
}

static bool evaluate(Program &p, const Request &r, uint64_t request, bool *usedNpu = nullptr, opd_ane::SymbolMap map = opd_ane::SymbolMap::Local) {
    if (usedNpu) *usedNpu = false;
    std::lock_guard<std::mutex> lock(p.mu);
    const bool esp = bool(p.esp_plan);
    int proc = -1;
    unsigned width = 0;
    auto reject = [&](const char *why) {
        fprintf(stderr, "[opd-aned] reject model=%s proc=%u width=%u reason=%s\n",
                p.name.c_str(), r.proc, width, why);
        return false;
    };
    auto fits = [&](uint32_t sid, size_t rows) {
        size_t bytes = 0;
        return ane::dsp_query_iosurface_size(sid, bytes) && ane::espresso_width_fits(width, rows, bytes);
    };
    if (esp) {
        const auto &ep = *p.esp_plan;
        if (r.proc >= std::max<size_t>(1, ep.config_names.size())) return reject("procedure");
        if (!r.nin || !r.nout || r.nin != ep.inputs.size() || r.nout != ep.outputs.size())
            return reject("interface");
        if (ep.config_names.size() > 1 && r.nin == 1 && ep.inputs[0].name == "img_input") {
            // W450 and W1000 are e.g. public IDs 48 and 0, but graph IDs
            // follow the order of first execution. Check the actual surface
            // before using the configuration for both independent runners.
            const auto &im = ep.inputs[0];
            if (r.proc >= ep.config_widths.size()) return reject("configuration");
            width = ep.config_widths[r.proc];
            if (map == opd_ane::SymbolMap::CJ) {
                size_t image = 0, out = 0;
                if (!ane::dsp_query_iosurface_size(r.inputs[0], image) ||
                    !ane::dsp_query_iosurface_size(r.outputs[0], out) || !opd_ane::cjViews(width, image, out)) {
                    fprintf(stderr, "[opd-aned] cj extents image=%zu output=%zu\n", image, out);
                    return reject("cj-views");
                }
            } else if (!fits(r.inputs[0], im.n * im.c * im.h)) return reject("width");
        }
        if (p.npu_plan && p.esp_dyn && p.esp_dyn->has_dynamic_width && width) {
            std::string why;
            proc = ane::ensure_espresso_proc_for_width(p.esp_dyn, *p.npu_plan, width, why);
        } else if (p.npu_plan && p.npu_plan->procs.empty() && !width) {
            proc = 0;
        }
    } else {
        if (!p.cpu_plan || r.proc >= p.cpu_plan->procs.size()) return reject("procedure");
        const auto &cp = p.cpu_plan->procs[r.proc];
        if (r.nin != cp.inputs.size() || r.nout != cp.return_names.size()) return reject("interface");
        for (size_t i = 0; i < cp.inputs.size(); ++i) {
            const auto &in = cp.inputs[i];
            if (in.name == "img_input" && in.dtype == "fp16" && in.default_shape.size() == 4 &&
                in.raw_shape.back() == 0) {
                width = in.default_shape.back();
                const auto &sh = in.default_shape;
                if (map == opd_ane::SymbolMap::Sequence) {
                    size_t image = 0, pos = 0, out = 0;
                    const auto classes = p.name == "cr_orientation" ? 34u : 439u;
                    if (!ane::dsp_query_iosurface_size(r.inputs[0], image) ||
                        !ane::dsp_query_iosurface_size(r.inputs[1], pos) ||
                        !ane::dsp_query_iosurface_size(r.outputs[0], out) ||
                        !opd_ane::sequenceViews(width, classes, image, pos, out)) {
                        fprintf(stderr, "[opd-aned] sequence extents image=%zu position=%zu output=%zu\n",
                                image, pos, out);
                        return reject("sequence-views");
                    }
                } else if (!fits(r.inputs[i], size_t(sh[0]) * sh[1] * sh[2])) return reject("width");
            }
        }
        if (p.npu_plan) proc = milGraph(*p.npu_plan, cp);
        if (!cp.loaded) {
            NSString *path = [NSString stringWithUTF8String:p.cpu_plan->base_path.c_str()];
            if (!ane::ensure_cpu_mil_proc_loaded([NSURL fileURLWithPath:path], p.cpu_plan, r.proc))
                return reject("cpu-proc");
        }
    }

    const char *cpuError = nullptr;
    auto runCPU = [&](ane::RawOutputLayout *layouts = nullptr) {
        return esp ? ane::run_espresso_cpu_surface_ids(p.esp_plan, r.inputs, r.nin, r.outputs, r.nout, &cpuError, layouts, width)
                   : ane::run_cpu_mil_surface_ids(p.cpu_plan, r.proc, r.inputs, r.nin, r.outputs, r.nout, nullptr, &cpuError, layouts);
    };
    Gate &gate = p.gates[r.proc];
    bool npuServed = false;
    bool ok;
    if (proc < 0 || gate.demoted) {
        if (proc < 0 && p.npu_plan)
            fprintf(stderr, "[opd-aned] fallback model=%s proc=%u width=%u reason=no-graph\n",
                    p.name.c_str(), r.proc, width);
        ok = runCPU();
    } else {
        std::vector<ane::RawOutputLayout> dl(r.nout), cl(r.nout);
        const char *error = nullptr;
        uint64_t copied = 0;
        bool ran = ane::run_plan_with_surface_ids(p.npu_plan, r.inputs, r.nin, r.outputs, r.nout,
                                                  &copied, &error, proc, dl.data());
        if (ran && gate.promoted()) {
            npuServed = true;
            ++p.servedByNpu;
            ok = true;
        } else {
            // CPU is the authoritative output during the probe. Snapshot the
            // NPU result first, then let the CPU overwrite all output surfaces.
            Snapshot dsp, cpu;
            bool haveDsp = ran && snapshot(r, dsp, dl);
            ok = runCPU(cl.data());
            if (haveDsp && ok && snapshot(r, cpu, cl)) {
                auto cmp = compare(p, proc, dsp, cpu, dl, cl);
                gate.compare(cmp.ok);
                if (!cmp.ok) fprintf(stderr, "[opd-aned] mismatch model=%s reason=%s\n", p.name.c_str(), cmp.note.c_str());
                fprintf(stderr, "[opd-aned] gate %s model=%s proc=%u width=%u pass=%u/%u cos=%.6f l2=%.6f max=%.5f tensor=%zu graph_proc=%d\n",
                        gate.demoted ? "DEMOTED_CPU" : gate.promoted() ? "PROMOTED_NPU" : "PROBE_PASS",
                        p.name.c_str(), r.proc, width, gate.matches, Gate::required,
                        cmp.min_cos, cmp.worst_rel_l2, cmp.worst_max_abs, cmp.worst_tensor, proc);
            } else {
                fprintf(stderr, "[opd-aned] fallback model=%s width=%u reason=%s\n",
                        p.name.c_str(), width, !ran ? (error ?: "dsp") : !ok ? "cpu" : "snapshot");
            }
        }
    }
    fprintf(stderr, "[opd-aned] eval request=%llu model=%s proc=%u width=%u served=%s ok=%d\n",
            (unsigned long long)request, p.name.c_str(), r.proc, width, npuServed ? "NPU" : ok ? "CPU" : "none", ok);
    if (!ok) fprintf(stderr, "[opd-aned] fail model=%s reason=%s\n", p.name.c_str(), cpuError ?: "cpu");
    if (usedNpu) *usedNpu = npuServed && ok;
    return ok;
}
} // namespace

// Evaluation and completion are distinct: a successful DSP computation can
// still lose its ticket if the caller closes or the machine goes to sleep.
struct Answer {
    std::shared_ptr<Program> program;
    bool ok = false;
    bool usedNpu = false;
    bool native = false;
};

static Answer submit(const X1ECdspAneReq &req, X1ECdspAneResp &out) {
    out.reqId = req.reqId;
    // Symbol numbering is part of the *bound* program, not a guess from
    // request counts. The handle field lives in the fixed kernel snapshot.
    Answer answer;
    if (req.structInSz >= sizeof(uint64_t))
        answer.program = findProgram(Request::read<uint64_t>(req, 0), req.pid, req.reserved, req.ucType, &answer.native);
    Request r{};
    auto map = opd_ane::SymbolMap::Local;
    if (answer.native) {
        if (answer.program->esp_plan) map = opd_ane::SymbolMap::CJ;
        else if (answer.program->cpu_plan->procs.size() == opd_ane::SequenceProcedures)
            map = opd_ane::SymbolMap::Sequence;
    }
    const char *why = r.decode(req, map);
    if (why) {
        fprintf(stderr, "[opd-aned] reject request=%llu reason=%s\n", (unsigned long long)req.reqId, why);
        out.kr = kIOReturnBadArgument;
        return {};
    }

    if (!answer.program) {
        fprintf(stderr, "[opd-aned] reject request=%llu pid=%u reason=unowned-program\n",
                (unsigned long long)req.reqId, req.pid);
        out.kr = kIOReturnNotPermitted;
        return {};
    }
    answer.ok = evaluate(*answer.program, r, req.reqId, &answer.usedNpu, map);
    r.reply(req, out, answer.ok, kIOReturnError);
    return answer;
}

static bool complete(io_connect_t conn, const X1ECdspAneResp &resp) {
    kern_return_t kr = IOConnectCallStructMethod(conn, X1ECdspMethodAneComplete, &resp, sizeof(resp), nullptr, nullptr);
    if (kr != KERN_SUCCESS) fprintf(stderr, "[opd-aned] complete request=%llu error=%#x\n",
                                   (unsigned long long)resp.reqId, kr);
    return kr == KERN_SUCCESS;
}

// Isolated XPC profile: the handle in evaluation comes from loadModel.
// Native callers use the separate two-stage ProgramCreate protocol.
static void controlReply(const X1ECdspAneReq &req, X1ECdspAneResp &out,
                         uint64_t &nextCreate) {
    out.reqId = req.reqId;
    out.structOutSz = std::min<uint32_t>(req.structOutCap, X1E_ANE_MAX_STRUCT);
    switch (req.selector) {
        case 0: // DeviceOpen
        case 4: // ProgramPrepare
        case 5: // ProgramMemoryMapRequest
            memcpy(out.structOut, req.structIn, std::min(req.structInSz, out.structOutSz));
            break;
        case 2: // ProgramCreate
        case 3:
            if (out.structOutSz >= sizeof(nextCreate)) {
                memcpy(out.structOut, &nextCreate, sizeof(nextCreate));
                ++nextCreate;
            }
            break;
        case 1: // DeviceClose
        case 6: // ProgramDestroy
            out.structOutSz = 0;
            break;
        default:
            fprintf(stderr, "[opd-aned] reject selector=%u reason=unsupported\n", req.selector);
            out.kr = kIOReturnUnsupported;
            out.structOutSz = 0;
    }
}

// One queue owns numerical execution. Open/close and completion do not wait
// behind comparison of a large detector graph.
[[maybe_unused]] static void tunnel(io_connect_t conn, const std::atomic_bool &stop, uint32_t onlyPid,
                                    void (*provider)(io_connect_t, const X1ECdspAneReq &) = nullptr) {
    auto queue = dispatch_queue_create("org.opd2515.aned.compute", DISPATCH_QUEUE_SERIAL);
    uint64_t nextCreate = 0x4f50444000000001ULL;
    while (!stop.load()) {
        X1ECdspAneDequeueIn dq{500, 0};
        X1ECdspAneReq req{};
        size_t size = sizeof(req);
        kern_return_t kr = IOConnectCallStructMethod(conn, X1ECdspMethodAneDequeue, &dq, sizeof(dq), &req, &size);
        if (kr == kIOReturnTimeout) continue;
        if (kr != KERN_SUCCESS || size != sizeof(req)) {
            fprintf(stderr, "[opd-aned] dequeue error=%#x size=%zu\n", kr, size);
            break;
        }
        // During a standalone test other clients still see the no-worker
        // result. Never claim their requests or inspect their surface data.
        if (onlyPid && req.pid != onlyPid) {
            X1ECdspAneResp denied{};
            denied.reqId = req.reqId;
            denied.kr = kIOReturnNotReady;
            complete(conn, denied);
            continue;
        }
        if (provider) {
            // Record only the shape of the native contract, not model blobs,
            // pointers, paths, shared memory IDs or the contents of a photo.
            fprintf(stderr, "[opd-aned] iokit request=%llu pid=%u type=%u selector=%u async=%u in=%u out=%u\n",
                    (unsigned long long)req.reqId, req.pid, req.ucType, req.selector, req.isAsync,
                    req.structInSz, req.structOutCap);
        }
        if (req.selector == 2 && req.isAsync) {
            dispatch_async(queue, ^{
                @autoreleasepool {
                    X1ECdspAneResp out{};
                    ane::AneSurfaceScope scope(conn, req.reqId);
                    auto answer = submit(req, out);
                    if (complete(conn, out) && answer.ok) {
                        fprintf(stderr, "[opd-aned] accepted request=%llu pid=%u model=%s served=%s source=%s binding=%s\n",
                                (unsigned long long)req.reqId, req.pid, answer.program->name.c_str(),
                                answer.usedNpu ? "NPU" : "CPU", onlyPid ? "selftest" : "system",
                                answer.native ? "hwx" : onlyPid ? "local" : "xpc");
                    }
                }
            });
            continue;
        }
        if (provider) {
            @autoreleasepool { provider(conn, req); }
            continue;
        }
        X1ECdspAneResp out{};
        controlReply(req, out, nextCreate);
        complete(conn, out);
    }
    dispatch_sync(queue, ^{});
    IOServiceClose(conn);
}
