// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run Apple's local TextRecognition detector via the ordinary OPD NPU client.
// Only region_score determines the crop. VisionKit remains a separate caller.
#include "Detector.h"
#include "X1EAneCore.hpp"
#include "X1EAneCpuRef.hpp"
#include "X1EAneCompare.hpp"
#include <cerrno>

namespace {
using namespace x1e_ane;
constexpr int side = 480, mapSide = side / 2;

int fail(int rc, const char *why) {
    fprintf(stderr, "OPD_TEXT failed stage=%s rc=%d\n", why, rc);
    return rc;
}

struct SurfaceSet {
    std::vector<IOSurfaceRef> all;
    ~SurfaceSet() { for (auto s : all) CFRelease(s); }

    uint32_t add(size_t size) {
        NSDictionary *props = @{(id)kIOSurfaceAllocSize: @(size)};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surface) return 0;
        all.push_back(surface);
        return IOSurfaceGetID(surface);
    }
};

struct Model {
    std::shared_ptr<CompiledModelPlan> plan;
    std::shared_ptr<CpuMilProgram> cpu;
    std::mutex lock;
    size_t region = 0;

    bool prepare() {
        if (plan) return true;
        auto url = [NSURL fileURLWithPath:@"/System/Library/PrivateFrameworks/TextRecognition.framework/"
                                            "Versions/A/Resources/cr_td_model_v3_e5.mlmodelc.bundle/model.mil"];
        auto dsp = compile_mil_from_url_impl(url);
        if (!dsp || !dsp->supported || dsp->inputs.size() != 1 ||
            dsp->inputs[0].dtype != "pixel_buffer_bgra8" ||
            dsp->inputs[0].shape != std::vector<uint32_t>{side, side} ||
            dsp->inputs[0].byte_size != side * side * 4 || dsp->outputs.empty()) return false;
        cpu = compile_cpu_mil_from_url(url, nullptr, 0);
        if (!cpu || !cpu->valid || cpu->procs.size() != 1 ||
            cpu->procs[0].return_names.size() != dsp->outputs.size()) return false;
        region = dsp->outputs.size();
        for (size_t j = 0; j < dsp->outputs.size(); ++j) {
            const auto &d = dsp->outputs[j];
            if (d.name != cpu->procs[0].return_names[j] || d.dtype != "fp16" ||
                d.shape.empty() || !d.shape.back() || !d.elms || d.elms % d.shape.back()) return false;
            if (d.name == "region_score" && d.shape == std::vector<uint32_t>{1, 1, mapSide, mapSide})
                region = j;
        }
        if (region == dsp->outputs.size()) return false;
        dsp->label = "cr_td";
        plan = std::move(dsp);
        return true;
    }
};

// Preserve glyph proportions. The transform is inverted on the 2-pixel
// heatmap lattice before rounding outwards to original-image pixel boundaries.
struct Fit {
    int w, h, left, top;
    Fit(uint32_t width, uint32_t height) {
        double scale = double(side) / std::max(width, height);
        w = std::max(1, int(std::round(width * scale)));
        h = std::max(1, int(std::round(height * scale)));
        left = (side - w) / 2;
        top = (side - h) / 2;
    }
};

int crop(const std::vector<uint8_t> &map, size_t pitch, const Fit &fit,
         uint32_t width, uint32_t height, OpdTextBox &box) {
    auto score = [&](int x, int y) {
        uint16_t bits;
        memcpy(&bits, map.data() + y * pitch + 2 * x, 2);
        return f16_bits_to_f32(bits);
    };
    int minX = side, minY = side, maxX = 0, maxY = 0, hits = 0;
    float peak = 0;
    // A text region needs adjacent support, not just an isolated maximum.
    // Restrict the search to the image, excluding white letterbox bars.
    for (int y = fit.top / 2; y < (fit.top + fit.h + 1) / 2; ++y) {
        for (int x = fit.left / 2; x < (fit.left + fit.w + 1) / 2; ++x) {
            float value = score(x, y);
            peak = std::max(peak, value);
            if (value < 0.5f) continue;
            int neighbors = (x && score(x - 1, y) >= 0.5f) + (x + 1 < mapSide && score(x + 1, y) >= 0.5f)
                          + (y && score(x, y - 1) >= 0.5f) + (y + 1 < mapSide && score(x, y + 1) >= 0.5f);
            if (neighbors < 2) continue;
            ++hits;
            minX = std::min(minX, x * 2);
            minY = std::min(minY, y * 2);
            maxX = std::max(maxX, x * 2 + 2);
            maxY = std::max(maxY, y * 2 + 2);
        }
    }
    if (hits < 4) {
        fprintf(stderr, "OPD_TEXT no-text hits=%d peak=%.4f\n", hits, peak);
        return ENOENT;
    }
    // Detector heatmaps mark glyph interiors. Leave room for ascenders,
    // punctuation and detached accents outside of the high-response area.
    constexpr int margin = 12;
    auto low = [](int p, int offset, int size, uint32_t extent) {
        return uint32_t(uint64_t(std::max(0, p - offset - margin)) * extent / size);
    };
    auto high = [](int p, int offset, int size, uint32_t extent) {
        return uint32_t((uint64_t(std::min(size, p - offset + margin)) * extent + size - 1) / size);
    };
    auto left = low(minX, fit.left, fit.w, width), top = low(minY, fit.top, fit.h, height);
    auto right = high(maxX, fit.left, fit.w, width), bottom = high(maxY, fit.top, fit.h, height);
    if (left >= right || top >= bottom) return fail(ERANGE, "empty-region");
    if (!left && !top && right == width && bottom == height) return fail(ERANGE, "full-frame");
    box = {left, top, right - left, bottom - top};
    fprintf(stderr, "OPD_TEXT source=cr_td.region_score hits=%d peak=%.4f box=%u,%u,%u,%u\n",
            hits, peak, box.x, box.y, box.width, box.height);
    return 0;
}

int detect(Model &model, const uint8_t *bgra, uint32_t width, uint32_t height,
           uint32_t bytesPerRow, OpdTextBox &box) {
    std::lock_guard<std::mutex> guard(model.lock);
    if (!model.prepare()) return fail(ENOTSUP, "model");
    auto &st = g_state();
    {
        std::lock_guard<std::mutex> client(st.mu);
        if (!st.ensure_dsp(BridgeState::Clock::now() + std::chrono::seconds(10)))
            return fail(EAGAIN, "npud");
    }
    Fit fit(width, height);
    std::vector<uint8_t> pixels(side * side * 4, 255);
    vImage_Buffer src{const_cast<uint8_t *>(bgra), height, width, bytesPerRow};
    vImage_Buffer dst{pixels.data() + 4 * (fit.top * side + fit.left),
                      size_t(fit.h), size_t(fit.w), side * 4};
    if (vImageScale_ARGB8888(&src, &dst, nullptr, kvImageHighQualityResampling))
        return fail(EINVAL, "scale");
    SurfaceSet buffers;
    uint32_t input = buffers.add(pixels.size());
    const size_t n = model.plan->outputs.size();
    std::vector<uint32_t> outputs(n), reference(n);
    for (size_t j = 0; j < n; ++j) {
        const auto &d = model.plan->outputs[j];
        size_t w = d.shape.back();
        size_t size = ((2 * w + 63) & ~size_t(63)) * (d.elms / w);
        outputs[j] = buffers.add(size);
        reference[j] = buffers.add(size);
        if (!outputs[j] || !reference[j]) return fail(ENOMEM, "outputs");
    }
    AneSurfaceScope scope(buffers.all);
    if (!input || !dsp_write_iosurface_bytes(input, pixels.data(), pixels.size()))
        return fail(EIO, "input");
    std::vector<RawOutputLayout> dl(n), cl(n);
    const char *err = nullptr;
    if (!run_plan_with_surface_ids(model.plan, &input, 1, outputs.data(), n, nullptr, &err, 0, dl.data()))
        return fail(EIO, err ?: "npu");
    if (!run_cpu_mil_surface_ids(model.cpu, 0, &input, 1, reference.data(), n, nullptr, &err, cl.data()))
        return fail(EIO, err ?: "reference");

    // Compare only what this detector consumes, using the same strict
    // per-tensor criterion as the system service. Never substitute CPU data.
    size_t j = model.region;
    if (dl[j].width != mapSide || dl[j].rows != mapSide || dl[j].bytes % mapSide ||
        cl[j].width != dl[j].width || cl[j].rows != dl[j].rows || cl[j].bytes != dl[j].bytes)
        return fail(ERANGE, "layout");
    uint32_t pitch = uint32_t(dl[j].bytes / mapSide);
    std::vector<std::vector<uint8_t>> actual(1), expected(1);
    if (!dsp_read_iosurface_bytes(outputs[j], actual[0]) ||
        !dsp_read_iosurface_bytes(reference[j], expected[0])) return fail(EIO, "readback");
    auto cmp = compare_surface_bytes_strict(actual, expected,
        {{mapSide * mapSide, mapSide, mapSide, false, pitch}}, true);
    fprintf(stderr, "OPD_TEXT check=%s cos=%.7f l2=%.7f max=%.5f\n",
            cmp.note.c_str(), cmp.min_cos, cmp.worst_rel_l2, cmp.worst_max_abs);
    if (!cmp.ok) return fail(EDOM, "region-score-mismatch");
    return crop(actual[0], pitch, fit, width, height, box);
}
} // namespace

extern "C" int opd_detect_text(const uint8_t *bgra, uint32_t width, uint32_t height,
                               uint32_t bytesPerRow, OpdTextBox *box) {
    if (box) *box = {};
    if (!box || !bgra || !width || !height || width > bytesPerRow / 4)
        return fail(EINVAL, "arguments");
    @autoreleasepool {
        static Model model;
        return detect(model, bgra, width, height, bytesPerRow, *box);
    }
}
