// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decode the production reply as macOS 27.3 does. Expected tensor details
// come from ANECCompile's plist and the OS's independently authored model,
// never from the emitter's tensor table.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <array>
#include <cstdio>
#include "OpdAneMetadata.hpp"

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "metadata check failed at %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t u32(const uint8_t *p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

static NSString *name512(const uint8_t *p) {
    auto text = reinterpret_cast<const char *>(p);
    const auto size = strnlen(text, 512);
    REQUIRE(size && size < 512);
    for (size_t i = size; i < 512; ++i) REQUIRE(!p[i]);
    return [NSString stringWithUTF8String:text];
}

static NSArray *symbols(const uint8_t *base, bool output, NSArray *status, NSArray *schema) {
    REQUIRE(status.count == schema.count && schema.count == (output ? 7 : 1));
    // Literal offsets from ANEProgramCreateArgsOutput_SetupPointers for 1 + 7.
    const unsigned sizes = output ? 660 : 0;
    const unsigned strings = output ? 968 : 44;
    const unsigned descriptors = output ? 4552 : 556;
    NSMutableArray *result = [NSMutableArray array];
    for (unsigned i = 0; i < schema.count; ++i) {
        NSDictionary *live = status[i], *model = schema[i];
        NSString *name = name512(base + strings + 512 * i);
        REQUIRE([name isEqual:live[@"Name"]] && [name isEqual:live[@"Symbol"]]);
        NSString *original = model[@"name"];
        REQUIRE([name isEqual:(output ? [original stringByAppendingString:@"@output"] : original)]);
        unsigned h, w, channels;
        if (output) {
            REQUIRE([model[@"dataType"] isEqual:@"Float16"] && [live[@"Type"] isEqual:@"Float16"]);
            NSData *data = [model[@"shape"] dataUsingEncoding:NSUTF8StringEncoding];
            NSArray *shape = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            REQUIRE(shape.count == 4 && [shape[0] unsignedIntValue] == 1);
            channels = [shape[1] unsignedIntValue];
            h = [shape[2] unsignedIntValue];
            w = [shape[3] unsignedIntValue];
        } else {
            REQUIRE([model[@"colorspace"] isEqual:@"BGR"] && [live[@"Type"] isEqual:@"UInt8"]);
            channels = 4; // FMT_32BGRA
            h = [model[@"height"] intValue];
            w = [model[@"width"] intValue];
        }
        const unsigned planes = output ? channels : 1;
        REQUIRE([live[@"Batches"] unsignedIntValue] == 1 && [live[@"Depth"] unsignedIntValue] == 1);
        REQUIRE([live[@"Channels"] unsignedIntValue] == channels && [live[@"PlaneCount"] unsignedIntValue] == planes);
        REQUIRE([live[@"Width"] unsignedIntValue] == w && [live[@"Height"] unsignedIntValue] == h);
        REQUIRE([live[@"Interleave"] unsignedIntValue] == (output ? 1 : 4));
        uint64_t row = [live[@"RowStride"] unsignedLongLongValue];
        REQUIRE(row >= w * (output ? 2 : 4) && row % 64 == 0);
        REQUIRE([live[@"PlaneStride"] unsignedLongLongValue] == row * h);
        const uint64_t bytes = [live[@"BatchStride"] unsignedLongLongValue];
        REQUIRE(bytes == row * h * planes && bytes == [live[@"DepthStride"] unsignedLongLongValue]);
        REQUIRE(bytes == u32(base + sizes + 4 * i));
        REQUIRE(!u32(base + descriptors + i * 104 + (output ? 0x40 : 0x3c)));
        [result addObject:name];
    }
    return result;
}

static void verify(NSString *path) {
    NSDictionary *compile = [NSDictionary dictionaryWithContentsOfFile:path];
    REQUIRE(compile && [compile[@"ErrorList"] count] == 0 && [compile[@"NetworkStatusList"] count] == 1);
    NSString *bundle = @"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/Resources/cr_td_model_v3_e5.mlmodelc.bundle";
    REQUIRE([compile[@"CompiledInputSourceFileName"] isEqual:[bundle stringByAppendingPathComponent:@"model.mil"]]);
    NSData *json = [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:@"metadata.json"]];
    REQUIRE(json);
    NSDictionary *model = [[NSJSONSerialization JSONObjectWithData:json options:0 error:nil] firstObject];
    NSDictionary *network = [compile[@"NetworkStatusList"] firstObject];
    constexpr uint64_t handle = 0x4f50440012345678ULL;
    // Offset by one to catch assumptions about caller alignment. Poison both
    // spans; byte comparison also checks that no pointers escape the provider.
    std::array<uint8_t, 234> header, phase2;
    std::array<uint8_t, 8162> extra;
    header.fill(0xa5);
    phase2.fill(0xa5);
    extra.fill(0xa5);
    opd_ane::detectorMetadata(handle, header.data() + 1, nullptr, opd_ane::DetectorLayout::Standalone);
    opd_ane::detectorMetadata(handle, phase2.data() + 1, extra.data() + 1, opd_ane::DetectorLayout::Standalone);
    REQUIRE(header == phase2 && header.front() == 0xa5 && header.back() == 0xa5);
    REQUIRE(extra.front() == 0xa5 && extra.back() == 0xa5);
    const auto *h = header.data() + 1;
    uint64_t got;
    std::memcpy(&got, h, 8);
    REQUIRE(got == handle && h[192] == 1);
    REQUIRE(u32(h + 72) == 1 && u32(h + 144) == 7 && u32(h + 148) == 1);
    for (unsigned i = 8; i < 232; ++i) {
        if (i != 72 && i != 144 && i != 148 && i != 192) REQUIRE(!h[i]);
    }
    const auto *base = extra.data() + 1;
    NSArray *inputNames = symbols(base, false, network[@"LiveInputList"], model[@"inputSchema"]);
    NSArray *outputNames = symbols(base, true, network[@"LiveOutputList"], model[@"outputSchema"]);
    const auto *proc = base + 5280;
    NSString *entry = name512(proc);
    REQUIRE([entry isEqual:network[@"Name"]] && [entry isEqual:@"main"] && !u32(proc + 512));
    REQUIRE(u32(proc + 1536) == 1 && u32(proc + 2560) == 7);
    REQUIRE(!u32(proc + 516) && !u32(proc + 2848) && !u32(proc + 2864) && !u32(proc + 2868));
    NSMutableArray *indices = [NSMutableArray array];
    for (unsigned i = 0; i < 7; ++i) {
        REQUIRE(u32(proc + 1540 + i * 4) == i);
        [indices addObject:@(i)];
    }

    // Project the decoded values into the same keys aned builds in
    // createSymbolMappingForProgram:, then have the actual local _ANEModel
    // consume them. This does not request a load or open an ANE device.
    REQUIRE(dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW));
    Class cls = NSClassFromString(@"_ANEModel");
    REQUIRE(cls);
    NSDictionary *procedure = @{
        @"ANEFModelProcedureID": @(u32(proc + 512)),
        @"ANEFModelInputSymbolIndexArray": @[@(u32(proc + 516))],
        @"ANEFModelOutputSymbolIndexArray": indices
    };
    NSDictionary *attrs = @{@"ANEFModelDescription": @{
        @"ANEFModelProcedures": @[procedure],
        @"kANEFModelProcedureNameToIDMapKey": @{entry: @0},
        @"kANEFModelInputSymbolsArrayKey": inputNames,
        @"kANEFModelOutputSymbolsArrayKey": outputNames
    }};
    SEL factory = sel_registerName("modelAtURL:key:modelAttributes:");
    REQUIRE([cls respondsToSelector:factory]);
    id object = ((id(*)(id, SEL, id, id, id))objc_msgSend)(cls, factory, [NSURL fileURLWithPath:bundle], entry, attrs);
    auto readIndex = [&](const char *method) {
        SEL sel = sel_registerName(method);
        REQUIRE([object respondsToSelector:sel]);
        return ((id(*)(id, SEL, uint32_t))objc_msgSend)(object, sel, 0);
    };
    REQUIRE([readIndex("procedureInfoForProcedureIndex:") isEqual:procedure]);
    REQUIRE([readIndex("inputSymbolIndicesForProcedureIndex:") isEqual:[NSIndexSet indexSetWithIndex:0]]);
    REQUIRE([readIndex("outputSymbolIndicesForProcedureIndex:") isEqual:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, 7)]]);
    puts("ProgramCreate metadata PASS: 232 + 8160 bytes; main, 1 BGRA input, 7 Float16 outputs; _ANEModel indices 0 / 0..6");
}

int main(int argc, char **argv) {
    if (argc != 2) return 64;
    @autoreleasepool { verify([NSString stringWithUTF8String:argv[1]]); }
}
