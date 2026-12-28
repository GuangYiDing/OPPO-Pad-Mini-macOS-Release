// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 (26C5035r) ANEProgramCreateArgsOutput for the pinned TextRecognition programs.
// Wire offsets: ANEServices 10.203, SetupPointers at 0x1b257ff10 and
// ANEServicesProgramCreate at 0x1b258d438; aned createSymbolMappingForProgram:
// at 0x10000748c. Do not use for a different program, even with matching sizes.
#pragma once

#include "DetectorCatalog.h"
#include <cstring>
#include <cstdio>

namespace opd_ane {
namespace detector_metadata {

struct Tensor {
    const char *symbol;
    uint32_t side;
    uint32_t planes;
    uint32_t pixelBytes; // packed four-channel UInt8 or one planar Float16

    constexpr uint32_t bytes() const {
        const uint32_t row = (side * pixelBytes + 63u) & ~63u;
        return row * side * planes;
    }
};

// The live symbols are the compiler's NetworkStatusList names, not the
// internal HWX tensor names or the unadorned Core ML model output names.
constexpr Tensor input[] = {{"img_input", 480, 1, 4}};
constexpr Tensor outputs[] = {
    {"link_score_horizontal@output", 240, 1, 2},
    {"link_score_vertical@output",   240, 1, 2},
    {"orientation_score@output",     120, 9, 2},
    {"region_score@output",          240, 1, 2},
    {"script_feature@output",        120, 9, 2},
    {"table_score@output",           240, 1, 2},
    {"text_type_score@output",       120, 3, 2},
};

inline void put32(uint8_t *p, uint32_t value) {
    std::memcpy(p, &value, sizeof(value));
}

template <size_t Count>
inline uint8_t *group(uint8_t *base, const Tensor (&symbols)[Count], bool segmented = false) {
    // Seven parallel arrays, not one record per tensor. Of these the
    // client copies sizes, 512-byte names and 104-byte descriptors.
    // No extra 16 KiB alignment is needed by our IOSurface transfer path:
    // descriptor input +0x3c and output +0x40 stay false.
    uint8_t *names = base + (4 + 16 + 16 + 4 + 4) * Count;
    for (size_t i = 0; i < Count; ++i) {
        put32(base + 4 * i, symbols[i].bytes());
        const char *name = symbols[i].symbol;
        auto *dest = names + i * 512;
        if (segmented) {
            // Core ML's compiled segment exports <name>_ane@output.
            const size_t prefix = std::strlen(name) - (sizeof("@output") - 1);
            std::memcpy(dest, name, prefix);
            std::memcpy(dest + prefix, "_ane@output", sizeof("_ane@output"));
        } else {
            std::memcpy(dest, name, std::strlen(name) + 1);
        }
    }
    return names + (512 + 104) * Count;
}

} // namespace detector_metadata

// 26C5035r E5RT exposes one global symbol table, with separate entries
// per procedure. The order is lexical (W1024 precedes W128), not by size.
constexpr uint32_t sequenceWidths[] = {
    1024, 128, 1280, 1536, 1792, 192, 2048, 2304, 256, 2560, 2816,
    320, 384, 448, 512, 576, 640, 704, 768, 832, 896, 960
};
static_assert(sizeof(sequenceWidths) / sizeof(*sequenceWidths) == SequenceProcedures);
inline unsigned sequenceClasses(TextProgram kind) {
    return kind == TextProgram::Orientation ? 34 : kind == TextProgram::Latin ? 439 : 0;
}

inline void putSymbol(uint8_t *base, unsigned count, unsigned index, const char *name, unsigned bytes) {
    detector_metadata::put32(base + 4 * index, bytes);
    std::memcpy(base + 44 * count + 512 * index, name, std::strlen(name) + 1);
}

// Espresso includes a separate default even though W100 also appears
// in the resource's lexically sorted configuration list.
constexpr unsigned cjWidths[] = {
    100, 1000, 100, 1050, 1100, 1150, 1200, 1250, 1300, 1350, 1400, 1450,
    1500, 150, 1550, 1600, 1650, 1700, 1750, 1800, 1850, 1900, 1950, 2000,
    200, 2050, 2100, 2150, 2200, 2250, 2300, 2350, 2400, 2450, 2500, 250,
    2550, 2600, 2650, 2700, 2750, 2800, 2850, 2900, 2950, 3000, 300, 350,
    400, 450, 500, 550, 600, 650, 700, 750, 800, 850, 900, 950, 9
};
static_assert(sizeof(cjWidths) / sizeof(*cjWidths) == CJProcedures);

inline void cjMetadata(uint64_t handle, uint8_t *header, uint8_t *extra) {
    using detector_metadata::put32;
    std::memset(header, 0, NativeOutputBytes);
    std::memcpy(header, &handle, sizeof(handle));
    put32(header + 0x48, CJProcedures);
    put32(header + 0x90, CJProcedures);
    put32(header + 0x94, CJProcedures);
    header[0xc0] = 1;
    if (!extra) return;
    std::memset(extra, 0, CJExtraBytes);
    auto *outputs = extra + CJProcedures * 660;
    auto *proc = outputs + CJProcedures * 660;
    for (unsigned i = 0; i < CJProcedures; ++i, proc += 2880) {
        const auto w = cjWidths[i];
        putSymbol(extra, CJProcedures, i, "img_input", 128 * ((2 * w + 63) & ~63u));
        putSymbol(outputs, CJProcedures, i, "output.3@output", 4 * ((w + 3) / 4) * 384);
        if (!i) std::memcpy(proc, "0@default", sizeof("0@default"));
        else std::snprintf(reinterpret_cast<char *>(proc), 512, "0@img_input_1_4_1_32_%u_", w);
        put32(proc + 0x200, i);
        put32(proc + 0x204, i);
        put32(proc + 0x600, 1);
        put32(proc + 0x604, i);
        put32(proc + 0xa00, 1);
    }
}

inline void sequenceMetadata(uint64_t handle, uint8_t *header, uint8_t *extra, TextProgram kind) {
    using detector_metadata::put32;
    constexpr unsigned ni = SequenceProcedures * 2, no = SequenceProcedures;
    std::memset(header, 0, NativeOutputBytes);
    const unsigned classes = sequenceClasses(kind);
    if (!classes) return;
    std::memcpy(header, &handle, sizeof(handle));
    put32(header + 0x48, ni);
    put32(header + 0x90, no);
    put32(header + 0x94, SequenceProcedures);
    header[0xc0] = 1;
    if (!extra) return;
    std::memset(extra, 0, SequenceExtraBytes);
    auto *outputs = extra + ni * 660;
    auto *proc = outputs + no * 660;
    for (unsigned i = 0; i < SequenceProcedures; ++i, proc += 2880) {
        const unsigned w = sequenceWidths[i], pitch = (classes * 2 + 63) & ~63u;
        putSymbol(extra, ni, 2 * i, "img_input", 4 * 32 * w * 2);
        putSymbol(extra, ni, 2 * i + 1, "pe_pe_to_fp16", 5000 * 128 * 2);
        putSymbol(outputs, no, i, "output_label_prob_map_ane@output", 4 * (w / 4) * pitch);
        std::snprintf(reinterpret_cast<char *>(proc), 512, "main_ane_%u", w);
        put32(proc + 0x200, i);
        put32(proc + 0x204, 2 * i);
        put32(proc + 0x208, 2 * i + 1);
        put32(proc + 0x600, 2);
        put32(proc + 0x604, i);
        put32(proc + 0xa00, 1);
    }
}

inline void detectorMetadata(uint64_t handle, uint8_t *header, uint8_t *extra, DetectorLayout layout) {
    using namespace detector_metadata;
    constexpr uint32_t nin = sizeof(input) / sizeof(input[0]);
    constexpr uint32_t nout = sizeof(outputs) / sizeof(outputs[0]);
    static_assert(NativeOutputBytes == 232 && NativeExtraBytes == (nin + nout) * 660 + 0xb40);
    // The DSP runtime owns all scratch space. No client pointers, mutable
    // kernels or analytics buffers. The kernel owns the +0xd8/+0xe0 pair.
    std::memset(header, 0, NativeOutputBytes);
    std::memcpy(header, &handle, sizeof(handle));
    put32(header + 0x48, nin);
    put32(header + 0x90, nout);
    put32(header + 0x94, 1);
    header[0xc0] = 1; // serial worker
    if (!extra) return;

    std::memset(extra, 0, NativeExtraBytes);
    const bool segmented = layout == DetectorLayout::CoreML;
    uint8_t *proc = group(group(extra, input), outputs, segmented);
    if (segmented) std::memcpy(proc, "main_ane", sizeof("main_ane"));
    else std::memcpy(proc, "main", sizeof("main"));
    // The sole procedure and input both have index zero. The seven output
    // indices are local to the output table, not offsets past the input.
    put32(proc + 0x600, nin);
    for (uint32_t i = 0; i < nout; ++i) put32(proc + 0x604 + 4 * i, i);
    put32(proc + 0xa00, nout);
}

} // namespace opd_ane
