// SPDX-License-Identifier: BSD-2-Clause-Patent
// Use the local OS's real OCR networks and a private npud simulator. No XPC
// service or IOKit worker is installed, opened, or needed by this test.
#if !OPD_NPU_SIMULATOR
#error The procedure regression test is host-only.
#endif
#include <Accelerate/Accelerate.h>
// Force an inference error after the filter and reusable output exist.
static bool failApply, hitFailure;
#define BNNSFilterApply(...) (failApply ? (hitFailure = true, -1) : BNNSFilterApply(__VA_ARGS__))
#define BNNSFilterApplyBatch(...) (failApply ? (hitFailure = true, -1) : BNNSFilterApplyBatch(__VA_ARGS__))
#include "OpdAneXPC.hpp"
#undef BNNSFilterApply
#undef BNNSFilterApplyBatch
#include "OpdAneNative.hpp"
#include "DetectorFixture.hpp"

namespace {
NSURL *resource(NSString *name) {
    NSString *root = @"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/Resources";
    return [NSURL fileURLWithPath:[root stringByAppendingPathComponent:name] isDirectory:YES];
}

bool check(Program &program, NSURL *url, unsigned id, unsigned width, unsigned outputWidth,
           unsigned wrongId, unsigned frames, opd_ane::SymbolMap map = opd_ane::SymbolMap::Local) {
    const bool sequence = map == opd_ane::SymbolMap::Sequence;
    auto allocation = [map](size_t n) {
        return map == opd_ane::SymbolMap::CJ ? (n + 16383) & ~size_t(16383) : n;
    };
    Buffers buffers;
    Request r{};
    r.proc = id;
    const unsigned pitch = (width + 31) & ~31u;
    std::vector<uint16_t> input(4 * 32 * pitch);
    r.inputs[r.nin++] = buffers.make(allocation(input.size() * 2 + (sequence ? 64 : 0)));
    NSData *position = nil;
    if (program.cpu_plan) {
        position = [NSData dataWithContentsOfURL:[url URLByAppendingPathComponent:@"constant_input_pe_pe_to_fp16.bin"]];
        if (position.length != 5000 * 128 * 2) return false;
        r.inputs[r.nin++] = buffers.make(position.length + (sequence ? 64 : 0));
    }
    const unsigned rows = 4 * ((width + 3) / 4);
    const unsigned rowBytes = (2 * outputWidth + 63) & ~63u;
    r.outputs[r.nout++] = buffers.make(allocation(size_t(rows) * rowBytes));
    ane::AneSurfaceScope scope(buffers.all);
    if (position && !ane::dsp_write_iosurface_bytes(r.inputs[1],
            reinterpret_cast<const uint8_t *>(position.bytes), position.length)) return false;

    // Sending a genuine but different enumerated width with the current
    // buffers must not mutate any gate, even if the buffer is larger.
    Request wrong = r;
    wrong.proc = wrongId;
    bool used = true;
    const auto gateCount = program.gates.size();
    if (evaluate(program, wrong, 0, &used, map) || used || program.gates.size() != gateCount) return false;
    wrong.proc = UINT32_MAX;
    if (evaluate(program, wrong, 0, &used, map) || used || program.gates.size() != gateCount) return false;

    Snapshot reference;
    for (unsigned i = 1; i <= frames; ++i) {
        // Repeat frame three after promotion and compare to its actual
        // CPU answer, not just the route flag or nonempty output bytes.
        const unsigned seed = std::min(i, Gate::required);
        for (size_t row = 0; row < 4 * 32; ++row) {
            for (size_t x = 0; x < width; ++x) {
                float value = ((17 * row + 13 * x + x * row + seed) % 257) / 128.f - 1;
                input[row * pitch + x] = ane::f32_to_f16_bits(value);
            }
        }
        if (!ane::dsp_write_iosurface_bytes(r.inputs[0], reinterpret_cast<uint8_t *>(input.data()),
                                             input.size() * 2)) return false;
        std::vector<uint8_t> poison(size_t(rows) * rowBytes, 0xff);
        if (!ane::dsp_write_iosurface_bytes(r.outputs[0], poison.data(), poison.size())) return false;
        if (program.cpu_plan && i == 2 && !hitFailure) {
            failApply = true;
            bool served = evaluate(program, r, 0, &used, map);
            failApply = false;
            if (served || !hitFailure || used) return false;
        }
        if (!evaluate(program, r, i, &used, map) || used != (i > Gate::required)) return false;
        auto it = program.gates.find(id);
        if (it == program.gates.end() || it->second.demoted ||
            it->second.matches != std::min(i, Gate::required)) return false;
        if (i == Gate::required && !snapshot(r, reference)) return false;
        if (used) {
            Snapshot actual;
            if (!snapshot(r, actual) || !ane::compare_surface_bytes_strict(actual, reference,
                    {{outputWidth * rows, outputWidth, rows, false, rowBytes}}).ok) return false;
        }
    }
    if (map == opd_ane::SymbolMap::CJ && id == 0) {
        auto &plan = *program.npu_plan;
        std::string why;
        int index = ane::ensure_espresso_proc_for_width(program.esp_dyn, plan, width, why);
        if (index < 0) return false;
        plan.procs[index].execution.record(ENOTSUP);
        // Public 0@default and 2 both use W100. ID 2 must serve CPU without
        // starting a numerical promotion for the retired internal graph.
        r.proc = 2;
        if (!evaluate(program, r, 0, &used, map) || used || program.gates.at(2).matches) return false;
    }
    printf("OK %s id=%u width=%u frames=%u\n", program.name.c_str(), id, width, frames);
    return true;
}

bool mil(NSString *name, const char *label, unsigned channels) {
    Program program;
    program.name = label;
    auto url = resource(name);
    auto &cp = program.cpu_plan;
    auto &np = program.npu_plan;
    cp = ane::compile_cpu_mil_from_url(url, nullptr, 0);
    np = ane::compile_mil_from_url_impl(url);
    if (!cp->valid || !np->supported || cp->procs.size() != 22 || np->procs.size() != 22) return false;
    np->label = label;
    // Exercise independent compiler orders instead of relying on both
    // parsers happening to traverse the file in the same order.
    std::reverse(np->procs.begin(), np->procs.end());
    for (size_t i = 0; i < cp->procs.size(); ++i) {
        const auto &proc = cp->procs[i];
        if (proc.loaded != (i == 0) || proc.inputs.size() != 2 || proc.return_names.size() != 1 ||
            proc.inputs[0].name != "img_input" || proc.inputs[1].name != "pe_pe_to_fp16" ||
            proc.return_names[0] != "output_label_prob_map" ||
            milGraph(*np, proc) != int(np->procs.size() - 1 - i)) return false;
    }
    if (!sequenceInterface(program, channels == 34 ? opd_ane::TextProgram::Orientation : opd_ane::TextProgram::Latin))
        return false;
    // The default is W128, not the lexicographically first W1024.
    return check(program, url, 1, 128, channels, 5, Gate::required + 1) &&
           check(program, url, 5, 192, channels, 1, 1) &&
           check(program, url, 12, 384, channels, 13, 1, opd_ane::SymbolMap::Sequence);
}

bool espresso(bool native) {
    Program program;
    program.name = "cj_v3";
    auto url = resource(@"cr_tr_model_cj_v3.mlmodelc.bundle");
    ane::EspressoSegmentSpec seg;
    seg.inputs = {"img_input"};
    seg.outputs = {native ? "output.3" : "output0.1_batch_first_transpose"};
    program.esp_plan = ane::compile_espresso_cpu_from_url(url, &seg);
    std::string error;
    if (!program.esp_plan || !program.esp_plan->ready ||
        !ane::compile_espresso_npu_from_plan(program.esp_plan, program.npu_plan, program.esp_dyn, error))
        return false;
    program.npu_plan->label = program.name;
    if (native) return bindCJ(program) &&
        check(program, url, 47, 350, 192, 49, Gate::required + 1, opd_ane::SymbolMap::CJ) &&
        check(program, url, 0, 100, 192, 47, 1, opd_ane::SymbolMap::CJ);
    return check(program, url, 48, 450, 192, 0, Gate::required + 1) &&
           check(program, url, 0, 1000, 192, 48, 1);
}
} // namespace

int main() {
    @autoreleasepool {
        auto &st = ane::g_state();
        if (!st.ensure_dsp(ane::BridgeState::Clock::now() + std::chrono::seconds(5)) || !st.info.simulated) return 1;
        bool ok = mil(@"cr_orientation_model_v1_e5.mlmodelc.bundle", "cr_orientation", 34);
        ok = mil(@"cr_tr_model_latincyrillic_v3_e5.mlmodelc.bundle", "cr_tr", 439) && ok;
        ok = espresso(false) && ok;
        ok = espresso(true) && ok;
        st.close();
        printf("Procedure checks: %s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
