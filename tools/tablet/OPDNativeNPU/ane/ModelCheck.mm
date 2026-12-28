// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual TextRecognition models and the public opd-npud client.
// This isolates model/transport faults from VisionKit's system service path.
#include "DetectorFixture.hpp"
#include "X1EAneCore.hpp"
#include "X1EAneCpuRef.hpp"
#include "X1EAneEspressoCpu.hpp"
#include "X1EAneEspressoCompiler.hpp"
#include "X1EAneCompare.hpp"
#include <unistd.h>

using namespace x1e_ane;

namespace {
static bool check(std::shared_ptr<CompiledModelPlan> plan, int proc,
                  const std::shared_ptr<CpuMilProgram> &cpu,
                  const std::shared_ptr<EspressoCpuPlan> &espresso,
                  const std::shared_ptr<EspressoDynamicPlan> &dynamic) {
    const auto &ins = plan->procs.empty() ? plan->inputs : plan->procs[proc].inputs;
    const auto &outs = plan->procs.empty() ? plan->outputs : plan->procs[proc].outputs;
    if (ins.size() != 1 || outs.empty()) return false;
    const uint32_t width = ins.front().shape.back();
    std::vector<uint8_t> input;
    if (cpu) {
        if (!draw(input)) return false;
    } else {
        const size_t pitch = (width + 31) & ~size_t(31);
        size_t rows = ins[0].elms / width;
        input.resize(rows * pitch * 2);
        for (size_t r = 0; r < rows; ++r)
            for (size_t x = 0; x < width; ++x) {
                float value = ((17 * r + 13 * x + x * r) % 257) / 128.0f - 1;
                reinterpret_cast<uint16_t *>(input.data())[r * pitch + x] = f32_to_f16_bits(value);
            }
    }
    Buffers buffers;
    auto in = buffers.make(input.size());
    std::vector<uint32_t> out;
    std::vector<CompareTensorSpec> specs;
    for (auto &d : outs) {
        unsigned w = d.shape.back(), rows = d.elms / w, pitch = (w * 2 + 63) & ~63u;
        out.push_back(buffers.make(size_t(rows) * pitch));
        specs.push_back({d.elms, w, rows, false, pitch});
    }
    // A numeric ID from a different scope must never be accepted.
    size_t denied = 0;
    if (!in || dsp_query_iosurface_size(in, denied)) return false;
    AneSurfaceScope scope(buffers.all);
    if (dsp_query_iosurface_size(0, denied)) return false;
    if (!dsp_write_iosurface_bytes(in, input.data(), input.size())) return false;
    if (dynamic) {
        bool ambiguous;
        if (detect_espresso_width_from_sid(in, out.front(), dynamic, 192, &ambiguous) != width || ambiguous)
            return false;
    }
    const char *err = nullptr;
    const size_t n = out.size();
    std::vector<std::vector<uint8_t>> npu(n), ref(n);
    std::vector<RawOutputLayout> dl(n), cl(n);
    if (!run_plan_with_surface_ids(plan, &in, 1, out.data(), n, nullptr, &err, proc, dl.data())) return false;
    for (size_t j = 0; j < n; ++j) if (!dsp_read_iosurface_bytes(out[j], npu[j])) return false;
    // Clear the destinations so a missing CPU write cannot validate its own NPU input.
    for (size_t j = 0; j < n; ++j) {
        std::vector<uint8_t> poison(npu[j].size(), 0xff);
        if (!dsp_write_iosurface_bytes(out[j], poison.data(), poison.size())) return false;
    }
    bool reference = cpu ? run_cpu_mil_surface_ids(cpu, 0, &in, 1, out.data(), n, nullptr, &err, cl.data())
                         : run_espresso_cpu_surface_ids(espresso, &in, 1, out.data(), n, &err, cl.data());
    if (!reference) {
        fprintf(stderr, "CPU reference failed: %s\n", err ?: "unknown");
        return false;
    }
    for (size_t j = 0; j < n; ++j) {
        for (auto layout : {dl[j], cl[j]}) {
            if (layout.width != specs[j].logical_w || layout.rows != specs[j].logical_rows ||
                layout.bytes != layout.rows * specs[j].row_stride_bytes) {
                fprintf(stderr, "Unexpected output layout for model=%s output=%zu\n", plan->label.c_str(), j);
                return false;
            }
        }
        if (!dsp_read_iosurface_bytes(out[j], ref[j])) return false;
    }
    auto cmp = compare_surface_bytes_strict(npu, ref, specs, bool(cpu));
    printf("model=%s width=%u outputs=%zu ok=%d min_cos=%.7f worst_l2=%.7f peak_error=%.6f %s\n",
           plan->label.c_str(), width, n, cmp.ok, cmp.min_cos, cmp.worst_rel_l2, cmp.worst_max_abs,
           cmp.note.c_str());
    // A direct client has no public procedure gate to suppress retries.
    auto &status = plan->procs.empty() ? plan->execution : plan->procs[proc].execution;
    status.record(EIO);
    if (run_plan_with_surface_ids(plan, &in, 1, out.data(), n, nullptr, &err, proc, dl.data()) ||
        !err || strcmp(err, "retired-graph")) return false;
    return cmp.ok;
}
} // namespace

int main() {
    @autoreleasepool {
        NSString *root = @"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/Resources";
        auto model = [&](NSString *rel) { return [NSURL fileURLWithPath:[root stringByAppendingPathComponent:rel]]; };
        auto detector = model(@"cr_td_model_v3_e5.mlmodelc.bundle/model.mil");
        auto plan = compile_mil_from_url_impl(detector);
        auto cpu = compile_cpu_mil_from_url(detector, nullptr, 0);
        if (!plan || !plan->supported || !cpu || !cpu->valid) {
            fprintf(stderr, "cr_td compile failed: %s\n", plan ? plan->fail_reason.c_str() : "missing");
            return 1;
        }
        plan->label = "cr_td";
        auto &st = g_state();
        for (unsigned retry = 0; retry < 50 && !st.ensure_dsp(); ++retry) usleep(100000);
        if (st.info.state != OPD_NPU_READY) return 1;
        bool ok = check(plan, 0, cpu, nullptr, nullptr);
        auto recognizer = model(@"cr_tr_model_cj_v3.mlmodelc.bundle/model.espresso.net");
        EspressoSegmentSpec seg;
        seg.inputs = {"img_input"};
        seg.outputs = {"output0.1_batch_first_transpose"};
        auto ep = compile_espresso_cpu_from_url(recognizer, &seg);
        std::shared_ptr<EspressoDynamicPlan> dynamic;
        std::shared_ptr<CompiledModelPlan> network;
        std::string error;
        if (!ep || !ep->ready || !compile_espresso_npu_from_plan(ep, network, dynamic, error)) {
            fprintf(stderr, "cj_v3 compile failed: %s\n", error.c_str());
            return 1;
        }
        network->label = "cj_v3";
        for (int width : {450, 1000}) {
            int proc = ensure_espresso_proc_for_width(dynamic, *network, width, error);
            if (proc < 0 || !check(network, proc, nullptr, ep, dynamic)) ok = false;
        }
        st.close();
        printf("RESULT %s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
