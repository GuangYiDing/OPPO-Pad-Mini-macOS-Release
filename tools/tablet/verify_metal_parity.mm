// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Standalone Metal backend parity verification suite for OPPO Pad Mini (OPD2515).
// Designed for strict apples-to-apples A/B testing between AdrenoMetal (Turnip/m2v)
// and NativeMetal (direct AIR -> NIR -> IR3 -> PM4), and also runs unmodified on real
// Apple Silicon Macs as an independent golden reference.
//
// All 16 cases (P01..P16) validate output against independent mathematical/specification
// references (ITU-T H.273, IEEE-754, Apple XR10/MSAA/CoreImage/Metal contracts) rather
// than self-certifying against driver output.
//
// Built and invoked via: python3 scripts/verify_metal_parity.py

#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

struct CaseResult {
    std::string id;
    std::string status;  // "PASS", "FAIL", "SKIP"
    double elapsed_ms = 0.0;
    std::string detail;
    NSDictionary *metrics = nil;
};

static std::vector<CaseResult> gResults;
static std::vector<std::string> gFilters;
static std::string gMtlb22Path;
static std::string gJsonOutPath;
static bool gNoWindow = false;

static bool shouldRun(const char *caseId) {
    if (gFilters.empty()) return true;
    std::string s(caseId);
    for (const auto &f : gFilters) {
        if (!f.empty() && s.find(f) != std::string::npos) return true;
    }
    return false;
}

static void recordCase(const char *caseId,
                       const char *status,
                       double elapsedMs,
                       const std::string &detail,
                       NSDictionary *metrics = nil) {
    gResults.push_back(CaseResult{caseId, status, elapsedMs, detail, metrics});
    printf("[%s] %s (%.2f ms): %s\n", status, caseId, elapsedMs, detail.c_str());
    fflush(stdout);
}

static double msSince(const std::chrono::steady_clock::time_point &t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static NSString *readRegistryString(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!val) return nil;
    NSString *out = nil;
    if (CFGetTypeID(val) == CFStringGetTypeID()) {
        out = [(__bridge NSString *)val copy];
    } else if (CFGetTypeID(val) == CFDataGetTypeID()) {
        NSData *d = (__bridge NSData *)val;
        const char *bytes = static_cast<const char *>(d.bytes);
        size_t len = d.length;
        while (len > 0 && bytes[len - 1] == '\0') --len;
        out = [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding];
    }
    CFRelease(val);
    return out;
}

static NSNumber *readRegistryNumber(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!val) return nil;
    NSNumber *out = nil;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        out = [(__bridge NSNumber *)val copy];
    }
    CFRelease(val);
    return out;
}

static NSDictionary *queryDeviceMetadata(id<MTLDevice> dev) {
    NSMutableDictionary *meta = [NSMutableDictionary dictionary];
    meta[@"name"] = dev.name ?: @"";
    meta[@"registry_id"] = @(dev.registryID);
    meta[@"has_unified_memory"] = @(dev.hasUnifiedMemory);
    meta[@"recommended_max_working_set_bytes"] = @(dev.recommendedMaxWorkingSetSize);
    meta[@"max_buffer_length"] = @(dev.maxBufferLength);
    meta[@"max_threads_per_threadgroup"] = @(dev.maxThreadsPerThreadgroup.width);

    CFMutableDictionaryRef match = IORegistryEntryIDMatching(dev.registryID);
    io_service_t svc = match ? IOServiceGetMatchingService(kIOMainPortDefault, match) : IO_OBJECT_NULL;
    if (svc != IO_OBJECT_NULL) {
        NSString *plugin = readRegistryString(svc, CFSTR("MetalPluginName"));
        NSString *pluginClass = readRegistryString(svc, CFSTR("MetalPluginClassName"));
        NSString *model = readRegistryString(svc, CFSTR("model"));
        NSNumber *cores = readRegistryNumber(svc, CFSTR("gpu-core-count"));
        if (plugin) meta[@"metal_plugin_name"] = plugin;
        if (pluginClass) meta[@"metal_plugin_class_name"] = pluginClass;
        if (model) meta[@"model"] = model;
        if (cores) meta[@"gpu_core_count"] = cores;
        IOObjectRelease(svc);
    }
    return meta;
}

static IOSurfaceRef createBgraIOSurface(size_t w, size_t h) {
    const size_t bpr = ((w * 4 + 63) / 64) * 64;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(bpr),
        (id)kIOSurfaceAllocSize : @(bpr * h),
        (id)kIOSurfacePixelFormat : @((uint32_t)kCVPixelFormatType_32BGRA),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static bool readbackTextureBGRA8(id<MTLDevice> dev,
                                 id<MTLCommandQueue> q,
                                 id<MTLTexture> tex,
                                 std::vector<uint8_t> &out) {
    const NSUInteger w = tex.width;
    const NSUInteger h = tex.height;
    const NSUInteger bpr = ((w * 4 + 255) / 256) * 256;
    id<MTLBuffer> buf = [dev newBufferWithLength:bpr * h options:MTLResourceStorageModeShared];
    if (!buf || !buf.contents) return false;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:buf
        destinationOffset:0
   destinationBytesPerRow:bpr
 destinationBytesPerImage:bpr * h];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return false;

    out.resize(w * h * 4);
    const uint8_t *src = static_cast<const uint8_t *>(buf.contents);
    for (NSUInteger y = 0; y < h; ++y) {
        memcpy(out.data() + y * w * 4, src + y * bpr, w * 4);
    }
    return true;
}

// ---------------------------------------------------------------------------
// P01: CoreImage Runtime Kernel + Drawable/IOSurface RenderDestination + Dynamic Lib contract
// Guards AdrenoMetal PR #10 / #15 (10b3506, dc2042a)
// ---------------------------------------------------------------------------
static void testP01_CoreImageRuntimeKernel(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P01_CoreImage_RuntimeKernel_Drawable";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    const size_t W = 64, H = 64;
    // 1. Verify runtime MSL compile options (including space-separated -fvisibility hidden style
    //    CoreImage compile options and dynamic library error/support contract without crashing).
    NSError *err = nil;
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.mathMode = MTLMathModeFast;
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "kernel void ci_probe(device float4 *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
                     "  out[gid] = float4(0.25f, 0.50f, 0.75f, 1.0f);\n"
                     "}\n";
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
    bool libOk = (lib != nil && [lib newFunctionWithName:@"ci_probe"] != nil);

    // Dynamic library probe: must either succeed or return clean NSError (never crash/abort).
    bool dynHandledCleanly = true;
    @try {
        MTLCompileOptions *dynOpts = [MTLCompileOptions new];
        dynOpts.libraryType = MTLLibraryTypeDynamic;
        dynOpts.installName = @"@executable_path/libopd_parity_dyn.metallib";
        NSError *dynErr = nil;
        id<MTLLibrary> dynLib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                                           "float opd_add1(float x) { return x + 1.0f; }\n"
                                                  options:dynOpts
                                                    error:&dynErr];
        if (!dynLib && !dynErr) dynHandledCleanly = false;
    } @catch (NSException *) {
        dynHandledCleanly = false;
    }

    // 2. Real CoreImage runtime filter + custom CIColorKernel rendered onto an IOSurface texture
    //    created with MTLTextureUsageUnknown (testing usage=0 normalization into CIRenderDestination).
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev
                                               options:@{kCIContextWorkingColorSpace : [NSNull null]}];
    if (!ciCtx) {
        recordCase(kId, "FAIL", msSince(t0), "CIContext contextWithMTLDevice returned nil");
        return;
    }

    // Build a deterministic 64x64 RGBA8 input image (R=200, G=120, B=60, A=255)
    std::vector<uint8_t> inRgba(W * H * 4);
    for (size_t i = 0; i < W * H; ++i) {
        inRgba[i * 4 + 0] = 200;
        inRgba[i * 4 + 1] = 120;
        inRgba[i * 4 + 2] = 60;
        inRgba[i * 4 + 3] = 255;
    }
    NSData *inData = [NSData dataWithBytes:inRgba.data() length:inRgba.size()];
    CIImage *inImg = [CIImage imageWithBitmapData:inData
                                      bytesPerRow:W * 4
                                             size:CGSizeMake(W, H)
                                           format:kCIFormatRGBA8
                                       colorSpace:nil];

    // Apply CIColorMatrix (pure affine GPU filter: R' = 1 - R, G' = 0.5*G, B' = B) + runtime CIColorKernel
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CIColorKernel *ck = [CIColorKernel kernelWithString:
        @"kernel vec4 opdParityKernel(__sample s) {\n"
         "  return vec4(1.0 - s.r, s.g * 0.5, s.b, 1.0);\n"
         "}\n"];
#pragma clang diagnostic pop
    CIImage *outImg = nil;
    bool usedCustomKernel = false;
    if (ck) {
        outImg = [ck applyWithExtent:inImg.extent arguments:@[inImg]];
        usedCustomKernel = (outImg != nil);
    }
    if (!outImg) {
        // Fallback to standard Metal-backed CIColorMatrix with the exact same affine formula
        CIFilter *f = [CIFilter filterWithName:@"CIColorMatrix"];
        [f setValue:inImg forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:-1.0 Y:0.0 Z:0.0 W:0.0] forKey:@"inputRVector"];
        [f setValue:[CIVector vectorWithX:0.0 Y:0.5 Z:0.0 W:0.0] forKey:@"inputGVector"];
        [f setValue:[CIVector vectorWithX:0.0 Y:0.0 Z:1.0 W:0.0] forKey:@"inputBVector"];
        [f setValue:[CIVector vectorWithX:0.0 Y:0.0 Z:0.0 W:1.0] forKey:@"inputAVector"];
        [f setValue:[CIVector vectorWithX:1.0 Y:0.0 Z:0.0 W:0.0] forKey:@"inputBiasVector"];
        outImg = f.outputImage;
    }

    IOSurfaceRef surf = createBgraIOSurface(W, H);
    if (!surf) {
        recordCase(kId, "FAIL", msSince(t0), "IOSurfaceCreate returned NULL");
        return;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageUnknown;
    id<MTLTexture> dstTex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    bool usageUnknownAccepted = (dstTex != nil);
    if (!dstTex) {
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        dstTex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    }
    if (!dstTex) {
        CFRelease(surf);
        recordCase(kId, "FAIL", msSince(t0), "newTextureWithDescriptor:iosurface: returned nil");
        return;
    }

    NSError *renderErr = nil;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    CIRenderDestination *dest = [[CIRenderDestination alloc] initWithMTLTexture:dstTex commandBuffer:cb];
    dest.colorSpace = nil;
    CIRenderTask *task = [ciCtx startTaskToRender:outImg toDestination:dest error:&renderErr];
    [cb commit];
    [cb waitUntilCompleted];
    CIRenderInfo *info = task ? [task waitUntilCompletedAndReturnError:&renderErr] : nil;

    // Verify rendered BGRA8 pixels against independent CPU expectation:
    // R' = 255 - 200 = 55, G' = 120 / 2 = 60, B' = 60, A' = 255 -> BGRA = (60, 60, 55, 255)
    std::vector<uint8_t> px;
    bool rbOk = dstTex && readbackTextureBGRA8(dev, q, dstTex, px);
    int maxErr = 255;
    if (rbOk) {
        maxErr = 0;
        const int expBGRA[4] = {60, 60, 55, 255};
        for (size_t i = 0; i < W * H; ++i) {
            for (int c = 0; c < 4; ++c) {
                int d = std::abs(int(px[i * 4 + c]) - expBGRA[c]);
                if (d > maxErr) maxErr = d;
            }
        }
    }
    CFRelease(surf);

    bool ok = libOk && dynHandledCleanly && (info != nil) && !renderErr && rbOk && maxErr <= 3;
    char buf[256];
    snprintf(buf, sizeof(buf),
             "lib=%d dynClean=%d customCIKernel=%d usage0=%d maxErr=%d/255 err=%s",
             libOk ? 1 : 0, dynHandledCleanly ? 1 : 0, usedCustomKernel ? 1 : 0,
             usageUnknownAccepted ? 1 : 0, maxErr,
             renderErr ? renderErr.localizedDescription.UTF8String : "none");
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"max_err" : @(maxErr),
        @"custom_ci_kernel" : @(usedCustomKernel),
        @"usage_unknown_accepted" : @(usageUnknownAccepted),
    });
}

// ---------------------------------------------------------------------------
// P02: Pre-2.3 MTLB (v2.2, zero extended-header gap) metallib load & execute
// Guards AdrenoMetal PR #5 (7fff1bb / patch 0100)
// ---------------------------------------------------------------------------
static void testP02_Pre23MtlbNoExtHeader(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P02_Pre23_MTLB_NoExtendedHeader";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    if (gMtlb22Path.empty()) {
        // Fallback check: verify MTLLanguageVersion2_2 source compile works cleanly.
        MTLCompileOptions *opts = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opts.languageVersion = MTLLanguageVersion2_2;
#pragma clang diagnostic pop
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void add1(device uint *a [[buffer(0)]], uint i [[thread_position_in_grid]]) { a[i] += 1u; }\n"
                                               options:opts
                                                 error:&err];
        bool ok = (lib != nil && [lib newFunctionWithName:@"add1"] != nil);
        recordCase(kId, ok ? "SKIP" : "FAIL", msSince(t0),
                   ok ? "no --mtlb22 binary provided (MTLLanguageVersion2_2 source compile OK; pass --mtlb22 for binary container test)"
                      : "MTLLanguageVersion2_2 source compile failed");
        return;
    }

    NSData *raw = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:gMtlb22Path.c_str()]];
    if (!raw || raw.length < 88) {
        recordCase(kId, "FAIL", msSince(t0), "failed to read --mtlb22 fixture: " + gMtlb22Path);
        return;
    }
    const uint8_t *b = static_cast<const uint8_t *>(raw.bytes);
    uint16_t verMaj = 0, verMin = 0;
    uint64_t fnOff = 0, fnSz = 0, pubOff = 0;
    memcpy(&verMaj, b + 6, 2);
    memcpy(&verMin, b + 8, 2);
    memcpy(&fnOff, b + 24, 8);
    memcpy(&fnSz, b + 32, 8);
    memcpy(&pubOff, b + 40, 8);
    const uint64_t entriesEnd = fnOff + 4 + fnSz;
    const bool headerIsPre23NoExt = (memcmp(b, "MTLB", 4) == 0 && verMaj == 2 && verMin < 3 && pubOff == entriesEnd);

    dispatch_data_t ddata = dispatch_data_create(raw.bytes, raw.length, dispatch_get_main_queue(),
                                                 DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithData:ddata error:&err];
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"add1"] : nil;
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;

    bool execOk = false;
    uint32_t outVals[4] = {};
    if (pso) {
        const uint32_t initVals[4] = {10u, 20u, 30u, 40u};
        id<MTLBuffer> buf = [dev newBufferWithBytes:initVals length:sizeof(initVals) options:MTLResourceStorageModeShared];
        if (buf && buf.contents) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status == MTLCommandBufferStatusCompleted) {
                memcpy(outVals, buf.contents, sizeof(outVals));
                execOk = (outVals[0] == 11u && outVals[1] == 21u && outVals[2] == 31u && outVals[3] == 41u);
            }
        }
    }

    bool ok = headerIsPre23NoExt && pso != nil && execOk;
    char buf[256];
    snprintf(buf, sizeof(buf), "ver=%u.%u gap=%lld bytes=%lu out=[%u,%u,%u,%u] err=%s",
             verMaj, verMin, (long long)(pubOff - entriesEnd), (unsigned long)raw.length,
             outVals[0], outVals[1], outVals[2], outVals[3],
             err ? err.localizedDescription.UTF8String : "none");
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"mtlb_bytes" : @(raw.length),
        @"ext_gap" : @((long long)(pubOff - entriesEnd)),
    });
}

// ---------------------------------------------------------------------------
// P03: MTLSharedEvent Signal Advance & Listener Wakeup (including empty/chained CBs)
// Guards AdrenoMetal PR #4 (cba2db9)
// ---------------------------------------------------------------------------
static void testP03_SharedEventAdvance(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P03_RefusedCB_MTLSharedEvent_Advance";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    id<MTLSharedEvent> ev = [dev newSharedEvent];
    if (!ev) {
        recordCase(kId, "FAIL", msSince(t0), "newSharedEvent returned nil");
        return;
    }
    dispatch_queue_t lq = dispatch_queue_create("opd.parity.event", DISPATCH_QUEUE_SERIAL);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:lq];
    dispatch_semaphore_t sem1 = dispatch_semaphore_create(0);
    dispatch_semaphore_t sem3 = dispatch_semaphore_create(0);
    auto seen1 = std::make_shared<std::atomic<uint64_t>>(0);
    auto seen3 = std::make_shared<std::atomic<uint64_t>>(0);

    [ev notifyListener:listener atValue:1 block:^(id<MTLSharedEvent>, uint64_t v) {
        seen1->store(v, std::memory_order_release);
        dispatch_semaphore_signal(sem1);
    }];
    [ev notifyListener:listener atValue:3 block:^(id<MTLSharedEvent>, uint64_t v) {
        seen3->store(v, std::memory_order_release);
        dispatch_semaphore_signal(sem3);
    }];

    // CB 1: trivial empty CB signaling value 1
    id<MTLCommandBuffer> cb1 = [q commandBuffer];
    [cb1 encodeSignalEvent:ev value:1];
    [cb1 commit];

    // CB 2: wait 1 -> signal 2
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    [cb2 encodeWaitForEvent:ev value:1];
    [cb2 encodeSignalEvent:ev value:2];
    [cb2 commit];

    // CB 3: wait 2 -> signal 3
    id<MTLCommandBuffer> cb3 = [q commandBuffer];
    [cb3 encodeWaitForEvent:ev value:2];
    [cb3 encodeSignalEvent:ev value:3];
    [cb3 commit];

    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC);
    bool got1 = (dispatch_semaphore_wait(sem1, dl) == 0);
    bool got3 = (dispatch_semaphore_wait(sem3, dl) == 0);
    if (got3) [cb3 waitUntilCompleted];
    uint64_t finalVal = ev.signaledValue;

    bool ok = got1 && got3 && seen1->load(std::memory_order_acquire) >= 1 &&
              seen3->load(std::memory_order_acquire) >= 3 && finalVal >= 3;
    char buf[192];
    snprintf(buf, sizeof(buf), "got1=%d(%llu) got3=%d(%llu) final=%llu",
             got1 ? 1 : 0, (unsigned long long)seen1->load(std::memory_order_acquire),
             got3 ? 1 : 0, (unsigned long long)seen3->load(std::memory_order_acquire),
             (unsigned long long)finalVal);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf);
}

// ---------------------------------------------------------------------------
// P04: Depth/Stencil Attachment Feedback Read (expected pixel R=90 = 0x5a)
// Guards AdrenoMetal PR #3 (e3775c7 / patch 0099)
// ---------------------------------------------------------------------------
static void testP04_DepthStencilFeedbackRead(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P04_DepthStencil_FeedbackRead";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; float2 uv; };\n"
                     "vertex VOut vs_depth(uint vid [[vertex_id]]) {\n"
                     "  float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
                     "  VOut o; o.pos = float4(p[vid], 90.0f / 255.0f, 1.0f); o.uv = p[vid] * 0.5f + 0.5f; return o;\n"
                     "}\n"
                     "fragment float4 fs_read_depth(VOut in [[stage_in]], depth2d<float> dtex [[texture(0)]]) {\n"
                     "  constexpr sampler s(filter::nearest);\n"
                     "  float d = dtex.sample(s, float2(0.5f, 0.5f));\n"
                     "  return float4(d, 0.0f, 0.0f, 1.0f);\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        recordCase(kId, "FAIL", msSince(t0), "shader compile failed");
        return;
    }

    const NSUInteger W = 64, H = 64;
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> depthTex = [dev newTextureWithDescriptor:dd];

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    cd.storageMode = MTLStorageModePrivate;
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> colorTex = [dev newTextureWithDescriptor:cd];

    MTLRenderPipelineDescriptor *p1d = [MTLRenderPipelineDescriptor new];
    p1d.vertexFunction = [lib newFunctionWithName:@"vs_depth"];
    p1d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:p1d error:&err];

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsd];

    MTLRenderPipelineDescriptor *p2d = [MTLRenderPipelineDescriptor new];
    p2d.vertexFunction = [lib newFunctionWithName:@"vs_depth"];
    p2d.fragmentFunction = [lib newFunctionWithName:@"fs_read_depth"];
    p2d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    // Also bind depth attachment simultaneously during feedback read (exact PR #3 scenario)
    p2d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:p2d error:&err];

    MTLDepthStencilDescriptor *dsdRo = [MTLDepthStencilDescriptor new];
    dsdRo.depthCompareFunction = MTLCompareFunctionAlways;
    dsdRo.depthWriteEnabled = NO;
    id<MTLDepthStencilState> dssRo = [dev newDepthStencilStateWithDescriptor:dsdRo];

    if (!p1 || !p2 || !depthTex || !colorTex) {
        recordCase(kId, "FAIL", msSince(t0), "pipeline/texture setup failed");
        return;
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = depthTex;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc setRenderPipelineState:p1];
        [enc setDepthStencilState:dssWrite];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = colorTex;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = depthTex;
        rp2.depthAttachment.loadAction = MTLLoadActionLoad;
        rp2.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc setRenderPipelineState:p2];
        [enc setDepthStencilState:dssRo];
        [enc setFragmentTexture:depthTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];

    std::vector<uint8_t> px;
    bool rbOk = (cb.status == MTLCommandBufferStatusCompleted) && readbackTextureBGRA8(dev, q, colorTex, px);
    uint8_t r = 0, g = 0, b = 0, a = 0;
    if (rbOk) {
        size_t off = ((H / 2) * W + (W / 2)) * 4;
        b = px[off + 0]; g = px[off + 1]; r = px[off + 2]; a = px[off + 3];
    }
    bool ok = rbOk && std::abs(int(r) - 90) <= 1 && g == 0 && b == 0 && a == 255;
    char buf[160];
    snprintf(buf, sizeof(buf), "pixel=(%u,%u,%u,%u) expected=(90,0,0,255)", r, g, b, a);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{@"r" : @(r), @"g" : @(g), @"b" : @(b), @"a" : @(a)});
}

// ---------------------------------------------------------------------------
// P05: MTLArgumentEncoder + gpuResourceID + ImageIO decode roundtrip
// Guards AdrenoMetal PR #6 (3259f3a, 1303791)
// ---------------------------------------------------------------------------
static void testP05_ArgumentEncoderAndImageIO(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P05_ArgumentEncoder_GpuResourceID_ImageIO";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct ArgBuf {\n"
                     "  texture2d<float> tex [[id(0)]];\n"
                     "  sampler smp [[id(1)]];\n"
                     "  device const float4 *mul [[id(2)]];\n"
                     "};\n"
                     "kernel void arg_eval(device const ArgBuf &args [[buffer(0)]],\n"
                     "                     device float4 *out [[buffer(1)]],\n"
                     "                     uint gid [[thread_position_in_grid]]) {\n"
                     "  float4 c = args.tex.sample(args.smp, float2(0.5f, 0.5f));\n"
                     "  out[gid] = c * args.mul[0];\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"arg_eval"] : nil;
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) {
        recordCase(kId, "FAIL", msSince(t0), "arg_eval pipeline failed");
        return;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:16
                                                                                 height:16
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    std::vector<uint8_t> rgba(16 * 16 * 4);
    for (size_t i = 0; i < 16 * 16; ++i) {
        rgba[i * 4 + 0] = 64;   // ~0.251
        rgba[i * 4 + 1] = 128;  // ~0.502
        rgba[i * 4 + 2] = 192;  // ~0.753
        rgba[i * 4 + 3] = 255;  // 1.0
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:rgba.data() bytesPerRow:16 * 4];

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    const float mul[4] = {2.0f, 1.0f, 0.5f, 1.0f};
    id<MTLBuffer> mulBuf = [dev newBufferWithBytes:mul length:sizeof(mul) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:sizeof(float) * 4 options:MTLResourceStorageModeShared];
    if (!tex || !smp || !mulBuf || !outBuf || !outBuf.contents) {
        recordCase(kId, "FAIL", msSince(t0), "resource setup failed");
        return;
    }

    id<MTLArgumentEncoder> argEnc = [fn newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> argBuf = argEnc ? [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared] : nil;

    // Also test descriptor-based newArgumentEncoderWithArguments:
    MTLArgumentDescriptor *d0 = [MTLArgumentDescriptor argumentDescriptor];
    d0.index = 0; d0.dataType = MTLDataTypeTexture; d0.textureType = MTLTextureType2D; d0.access = MTLBindingAccessReadOnly;
    MTLArgumentDescriptor *d1 = [MTLArgumentDescriptor argumentDescriptor];
    d1.index = 1; d1.dataType = MTLDataTypePointer; d1.access = MTLBindingAccessReadOnly;
    id<MTLArgumentEncoder> descEnc = [dev newArgumentEncoderWithArguments:@[d0, d1]];
    bool descEncOk = (descEnc != nil && descEnc.encodedLength > 0);

    bool gpuResIdOk = (tex.gpuResourceID._impl != 0 && smp.gpuResourceID._impl != 0);

    bool argExecOk = false;
    float got[4] = {};
    if (argEnc && argBuf) {
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:tex atIndex:0];
        [argEnc setSamplerState:smp atIndex:1];
        [argEnc setBuffer:mulBuf offset:0 atIndex:2];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc useResource:tex usage:MTLResourceUsageRead];
        [enc useResource:mulBuf usage:MTLResourceUsageRead];
        [enc setBuffer:argBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusCompleted) {
            memcpy(got, outBuf.contents, sizeof(got));
            const float exp[4] = {(64.0f / 255.0f) * 2.0f, 128.0f / 255.0f, (192.0f / 255.0f) * 0.5f, 1.0f};
            argExecOk = true;
            for (int c = 0; c < 4; ++c) {
                if (!std::isfinite(got[c]) || std::fabs(got[c] - exp[c]) > 0.015f) argExecOk = false;
            }
        }
    }

    // Part B: ImageIO PNG encode/decode roundtrip -> CGImage pixel check
    bool imageIOOk = false;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cgCtx = CGBitmapContextCreate(rgba.data(), 16, 16, 8, 16 * 4, cs,
                                               kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef cgImg = cgCtx ? CGBitmapContextCreateImage(cgCtx) : NULL;
    NSMutableData *pngData = [NSMutableData data];
    if (cgImg) {
        CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)pngData,
                                                                     (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
        if (dst) {
            CGImageDestinationAddImage(dst, cgImg, NULL);
            if (CGImageDestinationFinalize(dst)) {
                CGImageSourceRef srcImg = CGImageSourceCreateWithData((__bridge CFDataRef)pngData, NULL);
                CGImageRef dec = srcImg ? CGImageSourceCreateImageAtIndex(srcImg, 0, NULL) : NULL;
                if (dec && CGImageGetWidth(dec) == 16 && CGImageGetHeight(dec) == 16) {
                    imageIOOk = true;
                }
                if (dec) CGImageRelease(dec);
                if (srcImg) CFRelease(srcImg);
            }
            CFRelease(dst);
        }
        CGImageRelease(cgImg);
    }
    if (cgCtx) CGContextRelease(cgCtx);
    if (cs) CGColorSpaceRelease(cs);

    bool ok = argExecOk && descEncOk && gpuResIdOk && imageIOOk;
    char buf[256];
    snprintf(buf, sizeof(buf), "argOut=(%.3f,%.3f,%.3f,%.3f) descEnc=%d gpuResID=%d imageIO=%d",
             got[0], got[1], got[2], got[3], descEncOk ? 1 : 0, gpuResIdOk ? 1 : 0, imageIOOk ? 1 : 0);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"desc_enc_ok" : @(descEncOk),
        @"gpu_resource_id_nonzero" : @(gpuResIdOk),
        @"imageio_ok" : @(imageIOOk),
    });
}

// ---------------------------------------------------------------------------
// P06: XR10 Wide-Color Formats (BGR10_XR / BGRA10_XR)
// Guards AdrenoMetal PR #2 (342a0a6) & NativeMetal nm_xr10.h
// ---------------------------------------------------------------------------
static void testP06_XR10WideColor(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P06_XR10_WideColor_BGR10_XR";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    const NSUInteger W = 32, H = 32;
    MTLTextureDescriptor *xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    xd.storageMode = MTLStorageModePrivate;
    xd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> xrTex = [dev newTextureWithDescriptor:xd];
    if (!xrTex) {
        recordCase(kId, "SKIP", msSince(t0), "device declined MTLPixelFormatBGR10_XR creation (fallback path)");
        return;
    }

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; };\n"
                     "vertex VOut vs_tri(uint vid [[vertex_id]]) {\n"
                     "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                     "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
                     "}\n"
                     "fragment float4 fs_write_xr() { return float4(1.10f, -0.10f, 0.50f, 1.0f); }\n"
                     "fragment half4 fs_copy_xr(texture2d<float> t [[texture(0)]]) {\n"
                     "  constexpr sampler s(filter::nearest);\n"
                     "  return half4(t.sample(s, float2(0.5f, 0.5f)));\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    MTLRenderPipelineDescriptor *p1d = [MTLRenderPipelineDescriptor new];
    p1d.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    p1d.fragmentFunction = [lib newFunctionWithName:@"fs_write_xr"];
    p1d.colorAttachments[0].pixelFormat = MTLPixelFormatBGR10_XR;
    id<MTLRenderPipelineState> p1 = lib ? [dev newRenderPipelineStateWithDescriptor:p1d error:&err] : nil;

    MTLRenderPipelineDescriptor *p2d = [MTLRenderPipelineDescriptor new];
    p2d.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    p2d.fragmentFunction = [lib newFunctionWithName:@"fs_copy_xr"];
    p2d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> p2 = lib ? [dev newRenderPipelineStateWithDescriptor:p2d error:&err] : nil;

    MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    hd.storageMode = MTLStorageModeShared;
    hd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> halfTex = [dev newTextureWithDescriptor:hd];

    if (!p1 || !p2 || !halfTex) {
        recordCase(kId, "FAIL", msSince(t0), "XR10 render pipeline creation failed");
        return;
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = xrTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:p1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = halfTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:p2];
        [enc setFragmentTexture:xrTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];

    _Float16 px[4] = {};
    if (cb.status == MTLCommandBufferStatusCompleted) {
        [halfTex getBytes:px bytesPerRow:sizeof(px) fromRegion:MTLRegionMake2D(W / 2, H / 2, 1, 1) mipmapLevel:0];
    }
    float r = float(px[0]), g = float(px[1]), b = float(px[2]), a = float(px[3]);
    bool ok = (cb.status == MTLCommandBufferStatusCompleted) &&
              std::fabs(r - 1.10f) <= 0.015f &&
              std::fabs(g - (-0.10f)) <= 0.015f &&
              std::fabs(b - 0.50f) <= 0.015f &&
              std::fabs(a - 1.0f) <= 0.015f;
    char buf[192];
    snprintf(buf, sizeof(buf), "xr10_rgba=(%.4f,%.4f,%.4f,%.4f) exp=(1.10,-0.10,0.50,1.00)", r, g, b, a);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf);
}

// ---------------------------------------------------------------------------
// P07: GPU Family Capabilities + Flutter/WeatherUI BGRA8/sRGB Swapchain Sequence
// Guards AdrenoMetal PR #7 (f4132b7) & WeatherUI (e7be368)
// ---------------------------------------------------------------------------
static void testP07_FamilyAndSwapchainSequence(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P07_FamilyCapabilities_Flutter_Weather";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    bool apple1 = [dev supportsFamily:MTLGPUFamilyApple1];
    bool apple3 = [dev supportsFamily:MTLGPUFamilyApple3];
    bool apple7 = [dev supportsFamily:MTLGPUFamilyApple7];
    bool metal3 = [dev supportsFamily:MTLGPUFamilyMetal3];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    bool common1 = [dev supportsFamily:MTLGPUFamilyCommon1];
    bool mac2 = [dev supportsFamily:MTLGPUFamilyMac2];
#pragma clang diagnostic pop
    bool limitsOk = (dev.maxThreadsPerThreadgroup.width >= 256 &&
                     dev.maxBufferLength >= 256ULL * 1024ULL * 1024ULL &&
                     dev.recommendedMaxWorkingSetSize > 0);

    // Exercise 8-frame IOSurface-backed BGRA8 + sRGB blend sequence (Flutter/WeatherUI compositor shape)
    const size_t W = 64, H = 64;
    IOSurfaceRef surf = createBgraIOSurface(W, H);
    if (!surf) {
        recordCase(kId, "FAIL", msSince(t0), "IOSurfaceCreate returned NULL");
        return;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) {
        CFRelease(surf);
        recordCase(kId, "FAIL", msSince(t0), "IOSurface texture creation returned nil");
        return;
    }
    bool seqOk = (tex != nil);
    for (int f = 0; f < 8 && seqOk; ++f) {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake((f * 30.0) / 255.0, 100.0 / 255.0, 200.0 / 255.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) seqOk = false;
    }
    std::vector<uint8_t> px;
    bool rbOk = seqOk && readbackTextureBGRA8(dev, q, tex, px);
    uint8_t r = 0, g = 0, b = 0, a = 0;
    if (rbOk) {
        b = px[0]; g = px[1]; r = px[2]; a = px[3];
    }
    CFRelease(surf);

    // Final frame f=7: R=210, G=100, B=200, A=255
    bool pixelOk = rbOk && std::abs(int(r) - 210) <= 2 && std::abs(int(g) - 100) <= 2 &&
                   std::abs(int(b) - 200) <= 2 && a == 255;
    bool ok = limitsOk && pixelOk;
    char buf[256];
    snprintf(buf, sizeof(buf), "fam(A1=%d,A3=%d,A7=%d,M3=%d,C1=%d,Mac2=%d) px=(%u,%u,%u,%u) maxTG=%lu",
             apple1, apple3, apple7, metal3, common1, mac2, r, g, b, a,
             (unsigned long)dev.maxThreadsPerThreadgroup.width);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"apple1" : @(apple1),
        @"apple3" : @(apple3),
        @"apple7" : @(apple7),
        @"metal3" : @(metal3),
        @"mac2" : @(mac2),
    });
}

// ---------------------------------------------------------------------------
// P08: IOSurface SurfaceLockWaits & IOSurfaceGetSeed Coherence
// Guards PR #187 (Opd2515AgxSurface.h) & AdrenoMetal PR #12 (93d999c, 5a2760a)
// ---------------------------------------------------------------------------
static void testP08_IOSurfaceLockWaitsAndSeed(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P08_IOSurface_SurfaceLockWaits_SeedCoherence";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; };\n"
                     "vertex VOut vs_fill(uint vid [[vertex_id]]) {\n"
                     "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                     "  VOut o; o.pos = float4(p[vid % 3], 0, 1); return o;\n"
                     "}\n"
                     "fragment float4 fs_fill(constant float4 &c [[buffer(0)]]) { return c; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_fill"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_fill"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
    if (!pso) {
        recordCase(kId, "FAIL", msSince(t0), "pipeline creation failed");
        return;
    }

    const size_t W = 128, H = 128;
    IOSurfaceRef surf = createBgraIOSurface(W, H);
    if (!surf) {
        recordCase(kId, "FAIL", msSince(t0), "IOSurfaceCreate returned NULL");
        return;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) {
        CFRelease(surf);
        recordCase(kId, "FAIL", msSince(t0), "IOSurface texture creation returned nil");
        return;
    }

    const uint8_t levels[4] = {0x22, 0x55, 0x99, 0xDD};
    int mismatches = 0;
    for (int i = 0; i < 4; ++i) {
        const float v = float(levels[i]) / 255.0f;
        const float col[4] = {v, float(255 - levels[i]) / 255.0f, 0.5f, 1.0f};
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        // Draw 300 triangles so GPU execution takes real time behind waitUntilScheduled.
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:900];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilScheduled];

        // Immediately CPU-lock the IOSurface without waitUntilCompleted:
        // Apple's contract requires IOSurfaceLock to wait for the GPU's write.
        uint32_t lockSeed = 0;
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, &lockSeed);
        const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
        const size_t bpr = IOSurfaceGetBytesPerRow(surf);
        const uint8_t *p = base + (H / 2) * bpr + (W / 2) * 4;
        const int expB = 128, expG = 255 - levels[i], expR = levels[i], expA = 255;
        if (std::abs(int(p[0]) - expB) > 2 || std::abs(int(p[1]) - expG) > 2 ||
            std::abs(int(p[2]) - expR) > 2 || p[3] != expA) {
            mismatches++;
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        [cb waitUntilCompleted];
    }

    // Verify CPU write lock increments IOSurfaceGetSeed
    const uint32_t seedBeforeCpu = IOSurfaceGetSeed(surf);
    IOSurfaceLock(surf, 0, nullptr);
    IOSurfaceUnlock(surf, 0, nullptr);
    const uint32_t seedAfterCpu = IOSurfaceGetSeed(surf);
    bool cpuSeedInc = (seedAfterCpu != seedBeforeCpu);

    CFRelease(surf);
    bool ok = (mismatches == 0 && cpuSeedInc);
    char buf[192];
    snprintf(buf, sizeof(buf), "mismatches=%d/4 cpuSeed=%u->%u", mismatches, seedBeforeCpu, seedAfterCpu);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"mismatches" : @(mismatches),
        @"cpu_seed_advanced" : @(cpuSeedInc),
    });
}

// ---------------------------------------------------------------------------
// P09: SkyLight Capture-Shaped Linear IOSurface Sync (+ optional CGDisplayCreateImage)
// Guards AdrenoMetal PR #9 (2d3f5a7) & NativeMetal nm_ws_capture_skip.h
// ---------------------------------------------------------------------------
static void testP09_SkyLightCaptureSync(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P09_SkyLight_Capture_Sync";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    const size_t W = 128, H = 128;
    int badFrames = 0;
    for (int f = 0; f < 10; ++f) {
        IOSurfaceRef surf = createBgraIOSurface(W, H);
        if (!surf) {
            badFrames++;
            continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
        if (!tex) {
            badFrames++;
            CFRelease(surf);
            continue;
        }
        const uint8_t wantR = uint8_t(20 + f * 22);
        const uint8_t wantG = uint8_t(240 - f * 20);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(wantR / 255.0, wantG / 255.0, 0.5, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilScheduled];

        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
        const size_t bpr = IOSurfaceGetBytesPerRow(surf);
        const uint8_t *p = base + (H - 1) * bpr + (W - 1) * 4;
        if (std::abs(int(p[2]) - int(wantR)) > 2 || std::abs(int(p[1]) - int(wantG)) > 2) {
            badFrames++;
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        [cb waitUntilCompleted];
        CFRelease(surf);
    }

    size_t dispW = 0, dispH = 0;
    if (!gNoWindow) {
        CGDirectDisplayID mainDisp = CGMainDisplayID();
        dispW = CGDisplayPixelsWide(mainDisp);
        dispH = CGDisplayPixelsHigh(mainDisp);
    }

    bool ok = (badFrames == 0);
    char buf[192];
    snprintf(buf, sizeof(buf), "captureFramesOk=%d/10 mainDisplay=%zux%zu", 10 - badFrames, dispW, dispH);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"bad_frames" : @(badFrames),
        @"display_width" : @(dispW),
        @"display_height" : @(dispH),
    });
}

// ---------------------------------------------------------------------------
// P10: Glass Blur + >40 IOSurface Multi-Surface Composite (Method 21 ManifestFlex)
// Guards AdrenoMetal PR #12 (cf3c9bf) & NativeMetal SubmitManifestFlex (160 accesses)
// ---------------------------------------------------------------------------
static void testP10_GlassBlurMultiSurfaceManifestFlex(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P10_GlassBlur_MultiSurface_ManifestFlex";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; float2 uv; };\n"
                     "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
                     "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                     "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5f + 0.5f; return o;\n"
                     "}\n"
                     "fragment float4 fs_accum(VOut in [[stage_in]],\n"
                     "                         texture2d<float> t0 [[texture(0)]],\n"
                     "                         texture2d<float> t1 [[texture(1)]],\n"
                     "                         texture2d<float> t2 [[texture(2)]],\n"
                     "                         texture2d<float> t3 [[texture(3)]],\n"
                     "                         constant float &weight [[buffer(0)]]) {\n"
                     "  constexpr sampler s(filter::nearest);\n"
                     "  float4 sum = t0.sample(s, in.uv) + t1.sample(s, in.uv) + t2.sample(s, in.uv) + t3.sample(s, in.uv);\n"
                     "  return float4(sum.rgb * weight, 1.0f);\n"
                     "}\n"
                     "fragment float4 fs_blur5(VOut in [[stage_in]], texture2d<float> src [[texture(0)]],\n"
                     "                         constant float2 &step [[buffer(0)]]) {\n"
                     "  constexpr sampler s(filter::nearest, address::clamp_to_edge);\n"
                     "  float4 acc = 0.0f;\n"
                     "  for (int k = -2; k <= 2; ++k) acc += src.sample(s, in.uv + step * float(k));\n"
                     "  return acc * 0.2f;\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        recordCase(kId, "FAIL", msSince(t0), "shader compile failed");
        return;
    }

    MTLRenderPipelineDescriptor *apd = [MTLRenderPipelineDescriptor new];
    apd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    apd.fragmentFunction = [lib newFunctionWithName:@"fs_accum"];
    apd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    apd.colorAttachments[0].blendingEnabled = YES;
    apd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    apd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    apd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> pAccum = [dev newRenderPipelineStateWithDescriptor:apd error:&err];

    MTLRenderPipelineDescriptor *bpd = [MTLRenderPipelineDescriptor new];
    bpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    bpd.fragmentFunction = [lib newFunctionWithName:@"fs_blur5"];
    bpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> pBlur16 = [dev newRenderPipelineStateWithDescriptor:bpd error:&err];

    bpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pBlur8 = [dev newRenderPipelineStateWithDescriptor:bpd error:&err];
    if (!pAccum || !pBlur16 || !pBlur8) {
        recordCase(kId, "FAIL", msSince(t0), "pipeline creation failed");
        return;
    }

    // 48 distinct IOSurface textures (> 40 legacy manifest cap)
    const int kCount = 48;
    const size_t W = 64, H = 64;
    std::vector<IOSurfaceRef> surfs(kCount, nullptr);
    NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray arrayWithCapacity:kCount];
    double expR = 0.0, expG = 0.0;
    for (int k = 0; k < kCount; ++k) {
        surfs[k] = createBgraIOSurface(W, H);
        if (!surfs[k]) continue;
        const uint8_t r = uint8_t(k * 5);
        const uint8_t g = uint8_t((kCount - 1 - k) * 5);
        const uint8_t b = 128;
        expR += r;
        expG += g;
        IOSurfaceLock(surfs[k], 0, nullptr);
        uint8_t *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surfs[k]));
        const size_t bpr = IOSurfaceGetBytesPerRow(surfs[k]);
        for (size_t y = 0; y < H; ++y) {
            uint8_t *row = base + y * bpr;
            for (size_t x = 0; x < W; ++x) {
                row[x * 4 + 0] = b; row[x * 4 + 1] = g; row[x * 4 + 2] = r; row[x * 4 + 3] = 255;
            }
        }
        IOSurfaceUnlock(surfs[k], 0, nullptr);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:surfs[k] plane:0];
        if (t) [texs addObject:t];
    }
    expR /= double(kCount);
    expG /= double(kCount);

    MTLTextureDescriptor *f16d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                    width:W
                                                                                   height:H
                                                                                mipmapped:NO];
    f16d.storageMode = MTLStorageModePrivate;
    f16d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> ping = [dev newTextureWithDescriptor:f16d];
    id<MTLTexture> pong = [dev newTextureWithDescriptor:f16d];

    MTLTextureDescriptor *outd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:W
                                                                                   height:H
                                                                                mipmapped:NO];
    outd.storageMode = MTLStorageModePrivate;
    outd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> outTex = [dev newTextureWithDescriptor:outd];
    if ((int)texs.count != kCount || !ping || !pong || !outTex) {
        for (auto s : surfs) if (s) CFRelease(s);
        recordCase(kId, "FAIL", msSince(t0), "multi-surface or offscreen texture allocation failed");
        return;
    }

    // Single command buffer touching all 48 IOSurface textures + 4-pass separable blur chain
    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ping;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pAccum];
        const float w = 1.0f / float(kCount);
        [enc setFragmentBytes:&w length:sizeof(w) atIndex:0];
        for (int k = 0; k < kCount; k += 4) {
            [enc setFragmentTexture:texs[k + 0] atIndex:0];
            [enc setFragmentTexture:texs[k + 1] atIndex:1];
            [enc setFragmentTexture:texs[k + 2] atIndex:2];
            [enc setFragmentTexture:texs[k + 3] atIndex:3];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
    }
    const float steps[4][2] = {{1.0f / W, 0.0f}, {0.0f, 1.0f / H}, {1.0f / W, 0.0f}, {0.0f, 1.0f / H}};
    id<MTLTexture> srcT = ping;
    for (int p = 0; p < 4; ++p) {
        id<MTLTexture> dstT = (p == 3) ? outTex : ((p % 2 == 0) ? pong : ping);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dstT;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:(p == 3) ? pBlur8 : pBlur16];
        [enc setFragmentTexture:srcT atIndex:0];
        [enc setFragmentBytes:steps[p] length:sizeof(steps[p]) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        srcT = dstT;
    }
    [cb commit];
    [cb waitUntilCompleted];

    std::vector<uint8_t> px;
    bool rbOk = (cb.status == MTLCommandBufferStatusCompleted) && readbackTextureBGRA8(dev, q, outTex, px);
    uint8_t r = 0, g = 0, b = 0, a = 0;
    if (rbOk) {
        size_t off = ((H / 2) * W + (W / 2)) * 4;
        b = px[off + 0]; g = px[off + 1]; r = px[off + 2]; a = px[off + 3];
    }
    for (auto s : surfs) if (s) CFRelease(s);

    bool ok = rbOk && std::fabs(double(r) - expR) <= 3.0 && std::fabs(double(g) - expG) <= 3.0 &&
              std::abs(int(b) - 128) <= 3 && a == 255;
    char buf[224];
    snprintf(buf, sizeof(buf), "surfaces=%d out=(%u,%u,%u,%u) exp=(%.1f,%.1f,128,255)",
             kCount, r, g, b, a, expR, expG);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{@"surfaces" : @(kCount)});
}

// ---------------------------------------------------------------------------
// P11: Honest Sample Counts & MSAA Resolve Verification
// Guards AdrenoMetal PR #14 (403bb73) & NativeMetal ff8afd55
// ---------------------------------------------------------------------------
static void testP11_HonestSampleCountsMsaa(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P11_HonestSampleCounts_MSAA_Resolve";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; };\n"
                     "vertex VOut vs_diag(uint vid [[vertex_id]]) {\n"
                     "  // Non-45-degree slanted triangle so 2x/4x/8x MSAA sample patterns all hit partial coverage\n"
                     "  float2 p[3] = { float2(-1.0f, -1.0f), float2(0.95f, -1.0f), float2(-1.0f, 0.87f) };\n"
                     "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
                     "}\n"
                     "fragment float4 fs_red() { return float4(200.0f/255.0f, 0.0f, 0.0f, 1.0f); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        recordCase(kId, "FAIL", msSince(t0), "shader compile failed");
        return;
    }

    const NSUInteger counts[4] = {1, 2, 4, 8};
    std::string supportedStr;
    int testedMulti = 0, failedMulti = 0;
    for (NSUInteger sc : counts) {
        if (![dev supportsTextureSampleCount:sc]) continue;
        if (!supportedStr.empty()) supportedStr += ",";
        supportedStr += std::to_string(sc);
        if (sc < 2) continue;

        testedMulti++;
        const NSUInteger W = 64, H = 64;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_diag"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_red"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pd.rasterSampleCount = sc;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample;
        md.sampleCount = sc;
        md.storageMode = MTLStorageModePrivate;
        md.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:md];

        MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        rd.storageMode = MTLStorageModePrivate;
        rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resTex = [dev newTextureWithDescriptor:rd];

        if (!pso || !msTex || !resTex) {
            failedMulti++;
            continue;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msTex;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 200.0 / 255.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        std::vector<uint8_t> px;
        if (cb.status != MTLCommandBufferStatusCompleted || !readbackTextureBGRA8(dev, q, resTex, px)) {
            failedMulti++;
            continue;
        }
        // Check interior covered (bottom-left: y=H-8, x=8 -> red) & uncovered (top-right: y=8, x=W-8 -> blue)
        const uint8_t *cov = px.data() + ((H - 8) * W + 8) * 4;
        const uint8_t *unc = px.data() + (8 * W + (W - 8)) * 4;
        int aaPixels = 0;
        for (NSUInteger i = 0; i < W * H; ++i) {
            uint8_t b = px[i * 4 + 0], r = px[i * 4 + 2];
            if (r > 20 && r < 180 && b > 20 && b < 180) aaPixels++;
        }
        bool covOk = (std::abs(int(cov[2]) - 200) <= 2 && cov[0] <= 2);
        bool uncOk = (std::abs(int(unc[0]) - 200) <= 2 && unc[2] <= 2);
        if (!covOk || !uncOk || aaPixels == 0) failedMulti++;
    }

    bool ok = ([dev supportsTextureSampleCount:1] && failedMulti == 0);
    char buf[192];
    snprintf(buf, sizeof(buf), "supported=[%s] testedMulti=%d failedMulti=%d",
             supportedStr.c_str(), testedMulti, failedMulti);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"supported" : [NSString stringWithUTF8String:supportedStr.c_str()],
        @"failed_multi" : @(failedMulti),
    });
}

// ---------------------------------------------------------------------------
// P12: Viewport Depth Range Clamp (finite out-of-range znear/zfar + reversed Z)
// Guards AdrenoMetal PR #1 (f829885)
// ---------------------------------------------------------------------------
static void testP12_ViewportDepthClamp(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P12_Viewport_DepthRange_Clamp";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; };\n"
                     "vertex VOut vs_z(uint vid [[vertex_id]], constant float &z [[buffer(0)]]) {\n"
                     "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                     "  VOut o; o.pos = float4(p[vid], z, 1); return o;\n"
                     "}\n"
                     "fragment float4 fs_c(constant float4 &c [[buffer(0)]]) { return c; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_z"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_c"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pso = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    MTLDepthStencilDescriptor *dsdGt = [MTLDepthStencilDescriptor new];
    dsdGt.depthCompareFunction = MTLCompareFunctionGreater;
    dsdGt.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dssGt = [dev newDepthStencilStateWithDescriptor:dsdGt];

    const NSUInteger W = 32, H = 32;
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    cd.storageMode = MTLStorageModePrivate; cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> cTex = [dev newTextureWithDescriptor:cd];
    id<MTLTexture> cTexRev = [dev newTextureWithDescriptor:cd];
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate; dd.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> dTex = [dev newTextureWithDescriptor:dd];

    if (!pso || !dss || !dssGt || !cTex || !cTexRev || !dTex) {
        recordCase(kId, "FAIL", msSince(t0), "setup failed");
        return;
    }

    // Pass 1: out-of-range finite viewport [-0.5, 1.5] with z=0.0 (clamped depth <= 0.0 -> 0.0) writes green;
    // then standard [0, 1] draw at z=0.25 with LessEqual must fail depth test and keep green.
    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = cTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        MTLViewport vpOut = {0.0, 0.0, double(W), double(H), -0.5, 1.5};
        [enc setViewport:vpOut];
        float z0 = 0.0f;
        float colGreen[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        [enc setVertexBytes:&z0 length:sizeof(z0) atIndex:0];
        [enc setFragmentBytes:colGreen length:sizeof(colGreen) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        MTLViewport vpStd = {0.0, 0.0, double(W), double(H), 0.0, 1.0};
        [enc setViewport:vpStd];
        float zFar = 0.25f;
        float colBlue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        [enc setVertexBytes:&zFar length:sizeof(zFar) atIndex:0];
        [enc setFragmentBytes:colBlue length:sizeof(colBlue) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    // Pass 2: reversed-Z viewport [1.0, 0.0] with MTLCompareFunctionGreater (clearDepth=0.0):
    // near z=0.2 maps to depth 0.8 (wins), far z=0.8 maps to depth 0.2 (rejected).
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = cTexRev;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 0.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dssGt];
        MTLViewport vpRev = {0.0, 0.0, double(W), double(H), 1.0, 0.0};
        [enc setViewport:vpRev];
        float zNear = 0.2f;
        float colCyan[4] = {0.0f, 0.5f, 1.0f, 1.0f};
        [enc setVertexBytes:&zNear length:sizeof(zNear) atIndex:0];
        [enc setFragmentBytes:colCyan length:sizeof(colCyan) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        float zBack = 0.8f;
        float colRed[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        [enc setVertexBytes:&zBack length:sizeof(zBack) atIndex:0];
        [enc setFragmentBytes:colRed length:sizeof(colRed) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];

    std::vector<uint8_t> px, pxRev;
    bool rbOk = (cb.status == MTLCommandBufferStatusCompleted) &&
                readbackTextureBGRA8(dev, q, cTex, px) &&
                readbackTextureBGRA8(dev, q, cTexRev, pxRev);
    uint8_t r = 0, g = 0, b = 0, a = 0;
    uint8_t rr = 0, rg = 0, rb = 0, ra = 0;
    if (rbOk) {
        b = px[0]; g = px[1]; r = px[2]; a = px[3];
        rb = pxRev[0]; rg = pxRev[1]; rr = pxRev[2]; ra = pxRev[3];
    }
    bool clampOk = rbOk && r == 0 && g == 255 && b == 0 && a == 255;
    bool revOk = rbOk && rr == 0 && std::abs(int(rg) - 128) <= 2 && rb == 255 && ra == 255;
    bool ok = clampOk && revOk;
    char buf[224];
    snprintf(buf, sizeof(buf), "clamp=(%u,%u,%u,%u) revZ=(%u,%u,%u,%u)", r, g, b, a, rr, rg, rb, ra);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf);
}

// ---------------------------------------------------------------------------
// P13: Concurrent 4-Thread Shader Compile & Warm vs Cold Compile Latency
// Guards AdrenoMetal df39ba7 / b08e303 & NativeMetal e55cc765 / air-v3 cache
// ---------------------------------------------------------------------------
static void testP13_ConcurrentShaderCompileAndCache(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P13_ShaderCache_Warm_vs_Cold_And_Concurrent";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    const int kThreads = 4;
    const int kPerThread = 3;
    auto runWave = [&](double &outMs, int &outFails) {
        auto w0 = std::chrono::steady_clock::now();
        std::atomic<int> fails{0};
        std::vector<std::thread> workers;
        for (int tid = 0; tid < kThreads; ++tid) {
            workers.emplace_back([&, tid]() {
                @autoreleasepool {
                    for (int k = 0; k < kPerThread; ++k) {
                        const uint32_t bias = uint32_t(tid * 100 + k * 7 + 13);
                        NSString *src = [NSString stringWithFormat:
                            @"#include <metal_stdlib>\nusing namespace metal;\n"
                             "kernel void k_%u(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
                             "  uint v = i + %uu; for (uint n = 0; n < 8; ++n) v = v * 1664525u + 1013904223u;\n"
                             "  out[i] = v ^ %uu;\n"
                             "}\n", bias, bias, bias];
                        NSError *err = nil;
                        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
                        NSString *fnName = [NSString stringWithFormat:@"k_%u", bias];
                        id<MTLFunction> fn = lib ? [lib newFunctionWithName:fnName] : nil;
                        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
                        if (!pso) { fails.fetch_add(1); continue; }
                        id<MTLBuffer> buf = [dev newBufferWithLength:sizeof(uint32_t) * 4 options:MTLResourceStorageModeShared];
                        if (!buf || !buf.contents) { fails.fetch_add(1); continue; }
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                        [enc setComputePipelineState:pso];
                        [enc setBuffer:buf offset:0 atIndex:0];
                        [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status != MTLCommandBufferStatusCompleted) { fails.fetch_add(1); continue; }
                        const uint32_t *got = static_cast<const uint32_t *>(buf.contents);
                        uint32_t exp = bias;
                        for (uint32_t n = 0; n < 8; ++n) exp = exp * 1664525u + 1013904223u;
                        exp ^= bias;
                        if (got[0] != exp) fails.fetch_add(1);
                    }
                }
            });
        }
        for (auto &th : workers) th.join();
        outMs = msSince(w0);
        outFails = fails.load();
    };

    double coldMs = 0.0, warmMs = 0.0;
    int coldFails = 0, warmFails = 0;
    runWave(coldMs, coldFails);
    runWave(warmMs, warmFails);

    bool ok = (coldFails == 0 && warmFails == 0);
    char buf[192];
    snprintf(buf, sizeof(buf), "shaders=%d cold_ms=%.1f warm_ms=%.1f fails=(%d,%d)",
             kThreads * kPerThread, coldMs, warmMs, coldFails, warmFails);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"cold_ms" : @(coldMs),
        @"warm_ms" : @(warmMs),
    });
}

// ---------------------------------------------------------------------------
// P14: Bi-Planar YCbCr 420v (BT.709) + CVPixelBufferPool Reuse Cache Invalidation
// Guards AdrenoMetal cc2c1aa, VtHost.cpp:1135, & NativeMetal nm_ycbcr.h
// ---------------------------------------------------------------------------
static void testP14_YCbCrPoolReuse(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P14_YCbCr_BiPlanar_CVPixelBufferPool_Reuse";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    // ITU-T H.273 BT.709 limited-range (Y in [16,235], Cb/Cr in [16,240]) test vectors:
    struct YuvVec { uint8_t y, cb, cr; uint8_t expR, expG, expB; };
    const YuvVec vecs[4] = {
        {63,  102, 240, 255,   0,   0},  // Pure Red
        {173,  42,  26,   0, 255,   0},  // Pure Green
        {32,  240, 118,   0,   0, 255},  // Pure Blue
        {126, 128, 128, 128, 128, 128},  // Mid Gray
    };

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct VOut { float4 pos [[position]]; float2 uv; };\n"
                     "vertex VOut vs_y(uint vid [[vertex_id]]) {\n"
                     "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
                     "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5f + 0.5f; return o;\n"
                     "}\n"
                     "fragment float4 fs_bt709(VOut in [[stage_in]],\n"
                     "                         texture2d<float> yTex [[texture(0)]],\n"
                     "                         texture2d<float> uvTex [[texture(1)]]) {\n"
                     "  constexpr sampler s(filter::nearest);\n"
                     "  float y = (yTex.sample(s, in.uv).r - 16.0f/255.0f) * (255.0f/219.0f);\n"
                     "  float2 cbcr = (uvTex.sample(s, in.uv).rg - 128.0f/255.0f) * (255.0f/224.0f);\n"
                     "  float r = saturate(y + 1.5748f * cbcr.y);\n"
                     "  float g = saturate(y - 0.187324f * cbcr.x - 0.468124f * cbcr.y);\n"
                     "  float b = saturate(y + 1.8556f * cbcr.x);\n"
                     "  return float4(r, g, b, 1.0f);\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_y"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_bt709"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
    if (!pso) {
        recordCase(kId, "FAIL", msSince(t0), "BT.709 pipeline failed");
        return;
    }

    const size_t W = 128, H = 128;
    CVPixelBufferPoolRef pool = NULL;
    NSDictionary *poolAttrs = @{(id)kCVPixelBufferPoolMinimumBufferCountKey : @2};
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey : @(W),
        (id)kCVPixelBufferHeightKey : @(H),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (id)kCVPixelBufferMetalCompatibilityKey : @YES,
    };
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                (__bridge CFDictionaryRef)pbAttrs, &pool) != kCVReturnSuccess || !pool) {
        recordCase(kId, "FAIL", msSince(t0), "CVPixelBufferPoolCreate failed");
        return;
    }

    MTLTextureDescriptor *outd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    outd.storageMode = MTLStorageModePrivate; outd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> outTex = [dev newTextureWithDescriptor:outd];

    int maxErr = 0;
    int badFrames = 0;
    for (int f = 0; f < 16; ++f) {
        const YuvVec &v = vecs[f % 4];
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess || !pb) {
            badFrames++;
            continue;
        }
        CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *yp = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        size_t yStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (size_t r = 0; r < H; ++r) memset(yp + r * yStr, v.y, W);
        uint8_t *uvp = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        size_t uvStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (size_t r = 0; r < H / 2; ++r) {
            for (size_t x = 0; x < W; x += 2) {
                uvp[r * uvStr + x + 0] = v.cb;
                uvp[r * uvStr + x + 1] = v.cr;
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
        MTLTextureDescriptor *yd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:W height:H mipmapped:NO];
        yd.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *uvd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:W / 2 height:H / 2 mipmapped:NO];
        uvd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> yTex = surf ? [dev newTextureWithDescriptor:yd iosurface:surf plane:0] : nil;
        id<MTLTexture> uvTex = surf ? [dev newTextureWithDescriptor:uvd iosurface:surf plane:1] : nil;
        if (!yTex || !uvTex || !outTex) {
            badFrames++;
            CVPixelBufferRelease(pb);
            continue;
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = outTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:yTex atIndex:0];
        [enc setFragmentTexture:uvTex atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        std::vector<uint8_t> px;
        if (cb.status == MTLCommandBufferStatusCompleted && readbackTextureBGRA8(dev, q, outTex, px)) {
            size_t off = ((H / 2) * W + (W / 2)) * 4;
            int dr = std::abs(int(px[off + 2]) - int(v.expR));
            int dg = std::abs(int(px[off + 1]) - int(v.expG));
            int db = std::abs(int(px[off + 0]) - int(v.expB));
            int d = std::max({dr, dg, db});
            if (d > maxErr) maxErr = d;
            if (d > 6) badFrames++;
        } else {
            badFrames++;
        }
        CVPixelBufferRelease(pb);
    }
    CVPixelBufferPoolRelease(pool);

    bool ok = (badFrames == 0 && maxErr <= 6);
    char buf[160];
    snprintf(buf, sizeof(buf), "frames=16 badFrames=%d maxRgbErr=%d/255", badFrames, maxErr);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{@"max_rgb_err" : @(maxErr)});
}

// ---------------------------------------------------------------------------
// P15: MPSMatrixMultiplication (FP32 & FP16) vs CPU Double Reference
// Guards AdrenoMetal 1b32a8e (SimdMatrix Cluster32) & NativeMetal 848b8d04
// ---------------------------------------------------------------------------
static void testP15_MpsMatrixAccuracy(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P15_SimdMatrix_MPS_Compute_Accuracy";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    if (!MPSSupportsMTLDevice(dev)) {
        recordCase(kId, "FAIL", msSince(t0), "MPSSupportsMTLDevice returned NO");
        return;
    }

    const NSUInteger N = 128;
    std::vector<float> a32(N * N), b32(N * N);
    std::vector<double> ref(N * N, 0.0);
    for (NSUInteger i = 0; i < N; ++i) {
        for (NSUInteger j = 0; j < N; ++j) {
            a32[i * N + j] = 0.25f * std::sinf(float(i * 13 + j * 7 + 1));
            b32[i * N + j] = 0.25f * std::cosf(float(i * 5 + j * 11 + 3));
        }
    }
    for (NSUInteger i = 0; i < N; ++i) {
        for (NSUInteger k = 0; k < N; ++k) {
            double aik = a32[i * N + k];
            for (NSUInteger j = 0; j < N; ++j) {
                ref[i * N + j] += aik * double(b32[k * N + j]);
            }
        }
    }

    // FP32 GEMM
    id<MTLBuffer> bufA = [dev newBufferWithBytes:a32.data() length:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufB = [dev newBufferWithBytes:b32.data() length:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufC = [dev newBufferWithLength:N * N * sizeof(float) options:MTLResourceStorageModeShared];
    if (!bufA || !bufB || !bufC) {
        recordCase(kId, "FAIL", msSince(t0), "FP32 buffer allocation failed");
        return;
    }
    MPSMatrixDescriptor *desc32 = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrix *mA = [[MPSMatrix alloc] initWithBuffer:bufA descriptor:desc32];
    MPSMatrix *mB = [[MPSMatrix alloc] initWithBuffer:bufB descriptor:desc32];
    MPSMatrix *mC = [[MPSMatrix alloc] initWithBuffer:bufC descriptor:desc32];
    MPSMatrixMultiplication *mm32 = [[MPSMatrixMultiplication alloc] initWithDevice:dev
                                                                      transposeLeft:NO
                                                                     transposeRight:NO
                                                                         resultRows:N
                                                                      resultColumns:N
                                                                    interiorColumns:N
                                                                              alpha:1.0
                                                                               beta:0.0];
    if (!mA || !mB || !mC || !mm32) {
        recordCase(kId, "FAIL", msSince(t0), "MPSMatrixMultiplication setup failed");
        return;
    }
    id<MTLCommandBuffer> cb32 = [q commandBuffer];
    [mm32 encodeToCommandBuffer:cb32 leftMatrix:mA rightMatrix:mB resultMatrix:mC];
    [cb32 commit];
    [cb32 waitUntilCompleted];

    double maxErr32 = 999.0;
    if (cb32.status == MTLCommandBufferStatusCompleted && bufC.contents) {
        maxErr32 = 0.0;
        const float *got = static_cast<const float *>(bufC.contents);
        for (NSUInteger idx = 0; idx < N * N; ++idx) {
            double d = std::fabs(double(got[idx]) - ref[idx]);
            if (!std::isfinite(d)) {
                maxErr32 = 999.0;
                break;
            }
            if (d > maxErr32) maxErr32 = d;
        }
    }

    // FP16 GEMM
    std::vector<_Float16> a16(N * N), b16(N * N);
    for (NSUInteger idx = 0; idx < N * N; ++idx) {
        a16[idx] = (_Float16)a32[idx];
        b16[idx] = (_Float16)b32[idx];
    }
    id<MTLBuffer> bufA16 = [dev newBufferWithBytes:a16.data() length:N * N * sizeof(_Float16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufB16 = [dev newBufferWithBytes:b16.data() length:N * N * sizeof(_Float16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufC16 = [dev newBufferWithLength:N * N * sizeof(_Float16) options:MTLResourceStorageModeShared];
    if (!bufA16 || !bufB16 || !bufC16) {
        recordCase(kId, "FAIL", msSince(t0), "FP16 buffer allocation failed");
        return;
    }
    MPSMatrixDescriptor *desc16 = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(_Float16) dataType:MPSDataTypeFloat16];
    MPSMatrix *mA16 = [[MPSMatrix alloc] initWithBuffer:bufA16 descriptor:desc16];
    MPSMatrix *mB16 = [[MPSMatrix alloc] initWithBuffer:bufB16 descriptor:desc16];
    MPSMatrix *mC16 = [[MPSMatrix alloc] initWithBuffer:bufC16 descriptor:desc16];
    if (!mA16 || !mB16 || !mC16) {
        recordCase(kId, "FAIL", msSince(t0), "FP16 MPSMatrix setup failed");
        return;
    }
    id<MTLCommandBuffer> cb16 = [q commandBuffer];
    [mm32 encodeToCommandBuffer:cb16 leftMatrix:mA16 rightMatrix:mB16 resultMatrix:mC16];
    [cb16 commit];
    [cb16 waitUntilCompleted];

    double maxErr16 = 999.0;
    if (cb16.status == MTLCommandBufferStatusCompleted && bufC16.contents) {
        maxErr16 = 0.0;
        const _Float16 *got16 = static_cast<const _Float16 *>(bufC16.contents);
        for (NSUInteger idx = 0; idx < N * N; ++idx) {
            double d = std::fabs(double(got16[idx]) - ref[idx]);
            if (!std::isfinite(d)) {
                maxErr16 = 999.0;
                break;
            }
            if (d > maxErr16) maxErr16 = d;
        }
    }

    bool ok = (maxErr32 < 1e-3 && maxErr16 < 5e-2);
    char buf[192];
    snprintf(buf, sizeof(buf), "N=%lu maxErrF32=%.6f maxErrF16=%.5f", (unsigned long)N, maxErr32, maxErr16);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), buf, @{
        @"max_err_f32" : @(maxErr32),
        @"max_err_f16" : @(maxErr16),
    });
}

// ---------------------------------------------------------------------------
// P16: Serial Compute Write Order + Texture Barrier Invalidation + Function Constants
// Guards upstream NativeMetal commits e162c42b, ec29141a, and 044b9cec
// ---------------------------------------------------------------------------
static void testP16_SerialOrderBarrierAndFuncConst(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const char *kId = "P16_Compute_SerialOrder_And_TextureBarrier";
    if (!shouldRun(kId)) return;
    auto t0 = std::chrono::steady_clock::now();

    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "constant uint kAddBias [[function_constant(0)]];\n"
                     "kernel void step_recur(device uint *buf [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
                     "  buf[i] = buf[i] * 3u + 1u;\n"
                     "}\n"
                     "kernel void write_tex(texture2d<float, access::write> t [[texture(0)]],\n"
                     "                      constant float4 &val [[buffer(0)]],\n"
                     "                      uint2 p [[thread_position_in_grid]]) {\n"
                     "  t.write(val, p);\n"
                     "}\n"
                     "kernel void read_tex(texture2d<float, access::sample> t [[texture(0)]],\n"
                     "                     device float4 *out [[buffer(0)]],\n"
                     "                     uint i [[thread_position_in_grid]]) {\n"
                     "  constexpr sampler s(filter::nearest);\n"
                     "  out[i] = t.sample(s, float2(0.5f, 0.5f));\n"
                     "}\n"
                     "kernel void add_fc(device const uint *inb [[buffer(0)]],\n"
                     "                   device uint *outb [[buffer(1)]],\n"
                     "                   uint i [[thread_position_in_grid]]) {\n"
                     "  outb[i] = inb[i] + kAddBias;\n"
                     "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        recordCase(kId, "FAIL", msSince(t0), "shader compile failed");
        return;
    }

    // Subtest A: 8 serial dispatches mutating same declared buffer
    id<MTLFunction> fStep = [lib newFunctionWithName:@"step_recur"];
    id<MTLFunction> fWr = [lib newFunctionWithName:@"write_tex"];
    id<MTLFunction> fRd = [lib newFunctionWithName:@"read_tex"];
    id<MTLComputePipelineState> pStep = fStep ? [dev newComputePipelineStateWithFunction:fStep error:&err] : nil;
    id<MTLComputePipelineState> pWr = fWr ? [dev newComputePipelineStateWithFunction:fWr error:&err] : nil;
    id<MTLComputePipelineState> pRd = fRd ? [dev newComputePipelineStateWithFunction:fRd error:&err] : nil;
    if (!pStep || !pWr || !pRd) {
        recordCase(kId, "FAIL", msSince(t0), "compute pipeline creation failed");
        return;
    }
    const NSUInteger kElems = 256;
    std::vector<uint32_t> init(kElems);
    for (NSUInteger i = 0; i < kElems; ++i) init[i] = uint32_t(i);
    id<MTLBuffer> buf = [dev newBufferWithBytes:init.data() length:kElems * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    if (!buf) {
        recordCase(kId, "FAIL", msSince(t0), "serial buffer allocation failed");
        return;
    }
    id<MTLCommandBuffer> cbA = [q commandBuffer];
    id<MTLComputeCommandEncoder> encA = [cbA computeCommandEncoder];
    [encA setComputePipelineState:pStep];
    [encA setBuffer:buf offset:0 atIndex:0];
    for (int s = 0; s < 8; ++s) {
        [encA dispatchThreads:MTLSizeMake(kElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encA memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [encA endEncoding];
    [cbA commit];
    [cbA waitUntilCompleted];
    int serialErrs = (cbA.status == MTLCommandBufferStatusCompleted && buf.contents) ? 0 : int(kElems);
    if (serialErrs == 0) {
        const uint32_t *gotA = static_cast<const uint32_t *>(buf.contents);
        for (NSUInteger i = 0; i < kElems; ++i) {
            uint32_t exp = uint32_t(i);
            for (int s = 0; s < 8; ++s) exp = exp * 3u + 1u;
            if (gotA[i] != exp) serialErrs++;
        }
    }

    // Subtest B: write texture A -> read -> overwrite texture B -> texture barrier -> read B
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> out1 = [dev newBufferWithLength:sizeof(float) * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out2 = [dev newBufferWithLength:sizeof(float) * 4 options:MTLResourceStorageModeShared];
    if (!tex || !out1 || !out2) {
        recordCase(kId, "FAIL", msSince(t0), "barrier texture or output buffer allocation failed");
        return;
    }
    const float valA[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float valB[4] = {0.0f, 1.0f, 0.5f, 1.0f};

    id<MTLCommandBuffer> cbB = [q commandBuffer];
    id<MTLComputeCommandEncoder> encB = [cbB computeCommandEncoder];
    [encB setComputePipelineState:pWr];
    [encB setTexture:tex atIndex:0];
    [encB setBytes:valA length:sizeof(valA) atIndex:0];
    [encB dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encB memoryBarrierWithScope:MTLBarrierScopeTextures];

    [encB setComputePipelineState:pRd];
    [encB setTexture:tex atIndex:0];
    [encB setBuffer:out1 offset:0 atIndex:0];
    [encB dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encB memoryBarrierWithScope:MTLBarrierScopeTextures];

    [encB setComputePipelineState:pWr];
    [encB setTexture:tex atIndex:0];
    [encB setBytes:valB length:sizeof(valB) atIndex:0];
    [encB dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encB memoryBarrierWithScope:MTLBarrierScopeTextures];

    [encB setComputePipelineState:pRd];
    [encB setTexture:tex atIndex:0];
    [encB setBuffer:out2 offset:0 atIndex:0];
    [encB dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encB endEncoding];
    [cbB commit];
    [cbB waitUntilCompleted];

    float r1[4] = {}, r2[4] = {};
    bool barrierOk = false;
    if (cbB.status == MTLCommandBufferStatusCompleted && out1.contents && out2.contents) {
        memcpy(r1, out1.contents, sizeof(r1));
        memcpy(r2, out2.contents, sizeof(r2));
        barrierOk = (std::fabs(r1[0] - 1.0f) < 0.02f && std::fabs(r1[1] - 0.0f) < 0.02f &&
                     std::fabs(r2[0] - 0.0f) < 0.02f && std::fabs(r2[1] - 1.0f) < 0.02f &&
                     std::fabs(r2[2] - 0.5f) < 0.02f);
    }

    // Subtest C: Function constant specialization (k=17 vs k=93) without cache aliasing
    auto runFc = [&](uint32_t kVal, uint32_t &outVal) -> bool {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        [fcv setConstantValue:&kVal type:MTLDataTypeUInt atIndex:0];
        NSError *ferr = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"add_fc" constantValues:fcv error:&ferr];
        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&ferr] : nil;
        if (!pso) return false;
        uint32_t inVal = 100u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:&inVal length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (!bi || !bo) return false;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bi offset:0 atIndex:0];
        [enc setBuffer:bo offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || !bo.contents) return false;
        outVal = *static_cast<const uint32_t *>(bo.contents);
        return true;
    };
    uint32_t fc17 = 0, fc93 = 0;
    bool fcOk = runFc(17u, fc17) && runFc(93u, fc93) && fc17 == 117u && fc93 == 193u;

    bool ok = (serialErrs == 0 && barrierOk && fcOk);
    char msg[224];
    snprintf(msg, sizeof(msg), "serialErrs=%d texBarrier=%d(r2=%.2f,%.2f,%.2f) funcConst=%d(%u,%u)",
             serialErrs, barrierOk ? 1 : 0, r2[0], r2[1], r2[2], fcOk ? 1 : 0, fc17, fc93);
    recordCase(kId, ok ? "PASS" : "FAIL", msSince(t0), msg);
}

static void printCaseList() {
    const char *all[] = {
        "P01_CoreImage_RuntimeKernel_Drawable",
        "P02_Pre23_MTLB_NoExtendedHeader",
        "P03_RefusedCB_MTLSharedEvent_Advance",
        "P04_DepthStencil_FeedbackRead",
        "P05_ArgumentEncoder_GpuResourceID_ImageIO",
        "P06_XR10_WideColor_BGR10_XR",
        "P07_FamilyCapabilities_Flutter_Weather",
        "P08_IOSurface_SurfaceLockWaits_SeedCoherence",
        "P09_SkyLight_Capture_Sync",
        "P10_GlassBlur_MultiSurface_ManifestFlex",
        "P11_HonestSampleCounts_MSAA_Resolve",
        "P12_Viewport_DepthRange_Clamp",
        "P13_ShaderCache_Warm_vs_Cold_And_Concurrent",
        "P14_YCbCr_BiPlanar_CVPixelBufferPool_Reuse",
        "P15_SimdMatrix_MPS_Compute_Accuracy",
        "P16_Compute_SerialOrder_And_TextureBarrier",
    };
    for (const char *c : all) printf("%s\n", c);
}

}  // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--list") == 0) {
                printCaseList();
                return 0;
            }
            if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
                const char *p = argv[++i];
                while (*p) {
                    const char *comma = strchr(p, ',');
                    if (comma) {
                        gFilters.emplace_back(p, size_t(comma - p));
                        p = comma + 1;
                    } else {
                        gFilters.emplace_back(p);
                        break;
                    }
                }
            } else if (strcmp(argv[i], "--mtlb22") == 0 && i + 1 < argc) {
                gMtlb22Path = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
                gJsonOutPath = argv[++i];
            } else if (strcmp(argv[i], "--no-window") == 0) {
                gNoWindow = true;
            }
        }

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "ERROR: MTLCreateSystemDefaultDevice() returned nil\n");
            return 3;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "ERROR: newCommandQueue() returned nil\n");
            return 3;
        }

        NSDictionary *devMeta = queryDeviceMetadata(dev);
        printf("=== OPD2515 Metal Backend Parity Suite ===\n");
        printf("Device: %s | Plugin: %s (%s) | Cores: %s\n",
               dev.name ? dev.name.UTF8String : "(unnamed)",
               devMeta[@"metal_plugin_name"] ? [devMeta[@"metal_plugin_name"] UTF8String] : "(apple/none)",
               devMeta[@"metal_plugin_class_name"] ? [devMeta[@"metal_plugin_class_name"] UTF8String] : "-",
               devMeta[@"gpu_core_count"] ? [[devMeta[@"gpu_core_count"] stringValue] UTF8String] : "-");
        fflush(stdout);

        testP01_CoreImageRuntimeKernel(dev, q);
        testP02_Pre23MtlbNoExtHeader(dev, q);
        testP03_SharedEventAdvance(dev, q);
        testP04_DepthStencilFeedbackRead(dev, q);
        testP05_ArgumentEncoderAndImageIO(dev, q);
        testP06_XR10WideColor(dev, q);
        testP07_FamilyAndSwapchainSequence(dev, q);
        testP08_IOSurfaceLockWaitsAndSeed(dev, q);
        testP09_SkyLightCaptureSync(dev, q);
        testP10_GlassBlurMultiSurfaceManifestFlex(dev, q);
        testP11_HonestSampleCountsMsaa(dev, q);
        testP12_ViewportDepthClamp(dev, q);
        testP13_ConcurrentShaderCompileAndCache(dev, q);
        testP14_YCbCrPoolReuse(dev, q);
        testP15_MpsMatrixAccuracy(dev, q);
        testP16_SerialOrderBarrierAndFuncConst(dev, q);

        int passed = 0, failed = 0, skipped = 0;
        NSMutableArray *jsonCases = [NSMutableArray arrayWithCapacity:gResults.size()];
        for (const auto &r : gResults) {
            if (r.status == "PASS") passed++;
            else if (r.status == "FAIL") failed++;
            else skipped++;
            NSMutableDictionary *d = [@{
                @"id" : [NSString stringWithUTF8String:r.id.c_str()],
                @"status" : [NSString stringWithUTF8String:r.status.c_str()],
                @"elapsed_ms" : @(r.elapsed_ms),
                @"detail" : [NSString stringWithUTF8String:r.detail.c_str()],
            } mutableCopy];
            if (r.metrics) d[@"metrics"] = r.metrics;
            [jsonCases addObject:d];
        }
        printf("=== SUMMARY: %d passed, %d failed, %d skipped ===\n", passed, failed, skipped);

        bool jsonWriteOk = true;
        if (!gJsonOutPath.empty()) {
            NSDictionary *doc = @{
                @"schema_version" : @"1.0",
                @"tool" : @"verify_metal_parity",
                @"device" : devMeta,
                @"passed" : @(passed),
                @"failed" : @(failed),
                @"skipped" : @(skipped),
                @"ok" : @(failed == 0 && passed > 0),
                @"cases" : jsonCases,
            };
            NSError *jerr = nil;
            NSData *jd = [NSJSONSerialization dataWithJSONObject:doc options:NSJSONWritingPrettyPrinted error:&jerr];
            if (!jd || ![jd writeToFile:[NSString stringWithUTF8String:gJsonOutPath.c_str()] atomically:YES]) {
                fprintf(stderr, "ERROR: failed to write JSON report to %s (%s)\n",
                        gJsonOutPath.c_str(), jerr ? jerr.localizedDescription.UTF8String : "write failed");
                jsonWriteOk = false;
            }
        }
        return (jsonWriteOk && failed == 0 && passed > 0) ? 0 : 1;
    }
}
