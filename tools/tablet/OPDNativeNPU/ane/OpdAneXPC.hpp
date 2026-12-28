/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Live Text ANE service for the OPD2515, adapted from sqlsec/Snapdragon-Hackintosh
 * eaa3489 (tools/cdsp-npu/ane_system/x1e_aned.mm). See ../LICENSE.sqlsec.
 * Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
 *
 * The named listeners authenticate Apple analysis processes before accepting them.
 * No disk plan cache: plans, handles and numerical decisions expire with this
 * experiment. Only the request's own retained surfaces can be transferred.
 */
#pragma once
#include "OpdAneTunnel.hpp"

namespace {
static std::atomic<uint64_t> nextConnection{1};
static void forget(uint64_t connection) {
    std::lock_guard<std::mutex> lock(registry.mu);
    for (auto it = registry.handles.begin(); it != registry.handles.end();) {
        if (it->second.connection == connection) it = registry.handles.erase(it);
        else ++it;
    }
}

static NSError *unsupported(NSString *why) {
    return [NSError errorWithDomain:@"com.apple.appleneuralengine" code:25
                           userInfo:@{NSLocalizedDescriptionKey: why}];
}
static NSString *extract_existing_cache_id(id model) {
    if (!model) return nil;
    SEL s = sel_registerName("cacheURLIdentifier");
    if ([model respondsToSelector:s]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    SEL s2 = sel_registerName("getCacheURLIdentifier");
    if ([model respondsToSelector:s2]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s2);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    return nil;
}
static uint64_t extract_program_handle(id model) {
    if (!model) return 0u;
    SEL s = sel_registerName("programHandle");
    if ([model respondsToSelector:s]) {
        return ((uint64_t(*)(id, SEL))objc_msgSend)(model, s);
    }
    return 0u;
}
static NSDictionary *make_proc_dict(uint32_t pidx,
                                    const std::vector<std::string> &in_names,
                                    const std::vector<std::string> &out_names,
                                    NSMutableArray **out_in_syms = nullptr,
                                    NSMutableArray **out_out_syms = nullptr) {
    NSMutableArray *inIdx = [NSMutableArray arrayWithCapacity:in_names.size()];
    NSMutableArray *inSyms = [NSMutableArray arrayWithCapacity:in_names.size()];
    NSMutableArray *inAlign = [NSMutableArray arrayWithCapacity:in_names.size()];
    for (size_t i = 0; i < in_names.size(); ++i) {
        [inIdx addObject:@(i)];
        [inSyms addObject:[NSString stringWithUTF8String:in_names[i].c_str()]];
        [inAlign addObject:@NO];
    }
    NSMutableArray *outIdx = [NSMutableArray arrayWithCapacity:out_names.size()];
    NSMutableArray *outSyms = [NSMutableArray arrayWithCapacity:out_names.size()];
    NSMutableArray *outAlign = [NSMutableArray arrayWithCapacity:out_names.size()];
    for (size_t i = 0; i < out_names.size(); ++i) {
        [outIdx addObject:@(i)];
        [outSyms addObject:[NSString stringWithUTF8String:out_names[i].c_str()]];
        [outAlign addObject:@NO];
    }
    if (out_in_syms) *out_in_syms = inSyms;
    if (out_out_syms) *out_out_syms = outSyms;
    return @{
        @"ANEFModelProcedureID": @(pidx),
        @"ANEFModelInputSymbolIndexArray": inIdx,
        @"ANEFModelOutputSymbolIndexArray": outIdx,
        @"kANEFModelInputSymbolsArrayKey": inSyms,
        @"kANEFModelOutputSymbolsArrayKey": outSyms,
        @"ANEFModelInput16KAlignmentArray": inAlign,
        @"ANEFModelOutput16KAlignmentArray": outAlign
    };
}

static NSDictionary *build_model_attributes(const Program &prog) {
    // Build the complete symbol map from admitted model metadata; never reuse
    // stale client attributes from a different compiled program.
    NSMutableDictionary *attrs = [NSMutableDictionary dictionary];
    NSMutableArray *procsArr = [NSMutableArray array];
    NSMutableDictionary *nameToId = [NSMutableDictionary dictionary];
    NSMutableArray *topInSyms = [NSMutableArray array];
    NSMutableArray *topOutSyms = [NSMutableArray array];

    if (prog.esp_plan && prog.esp_plan->ready) {
        std::vector<std::string> inNames, outNames;
        for (const auto &b : prog.esp_plan->inputs) inNames.push_back(b.name);
        for (const auto &b : prog.esp_plan->outputs) outNames.push_back(b.name);
        NSMutableArray *inS = nil, *outS = nil;
        [procsArr addObject:make_proc_dict(0u, inNames, outNames, &inS, &outS)];
        if (inS) topInSyms = inS;
        if (outS) topOutSyms = outS;
        /* Espresso names an ANE procedure "<segment>@<configuration>". ANERuntimeEngine::
         * compiler::build_segment (实测, macOS 27 Espresso disassembly) builds its
         * name -> symbol-index map like this:
         *   names[id] = key  for every (key, id) in kANEFModelProcedureNameToIDMapKey
         *                    (array sized to the map's count, so ids must be 0..count-1);
         *   for i in 0 ..< NetworkStatusList.count:
         *       mapper[names[i]] = ANEFModelProcedures[i] input/output symbol indices.
         * So the map must be a bijection onto the procedures (aliases would overwrite
         * names[id]) and NetworkStatusList needs one entry per procedure. Otherwise only one
         * name gets registered, and a request for any other configuration comes out empty
         * ("No input or output buffers", Vision Code=11). Both runners select the
         * same width from the resulting procedure ID and the input layout. */
        const int sg = prog.esp_plan->segment;
        const auto &cfgs = prog.esp_plan->config_names;
        if (cfgs.empty()) {
            nameToId[[NSString stringWithFormat:@"%d@", sg]] = @0;
        }
        for (size_t ci = 0; ci < cfgs.size(); ++ci) {
            if (ci > 0) [procsArr addObject:make_proc_dict((uint32_t)ci, inNames, outNames)];
            nameToId[[NSString stringWithFormat:@"%d@%s", sg, cfgs[ci].c_str()]] = @(ci);
        }
        NSMutableArray *nsl = [NSMutableArray arrayWithCapacity:procsArr.count];
        for (NSUInteger pi = 0; pi < procsArr.count; ++pi) [nsl addObject:@{}];
        attrs[@"NetworkStatusList"] = nsl;
    } else if (prog.cpu_plan && prog.cpu_plan->valid) {
        for (size_t pi = 0; pi < prog.cpu_plan->procs.size(); ++pi) {
            const auto &cp = prog.cpu_plan->procs[pi];
            std::vector<std::string> inNames, outNames;
            for (const auto &ps : cp.inputs) inNames.push_back(ps.name);
            for (const auto &rn : cp.return_names) outNames.push_back(rn);
            NSMutableArray *inS = nil, *outS = nil;
            [procsArr addObject:make_proc_dict((uint32_t)pi, inNames, outNames, &inS, &outS)];
            if (pi == 0u || cp.name == "main" || cp.name == "main_ane" ||
                std::find(cp.aliases.begin(), cp.aliases.end(), "main") != cp.aliases.end() ||
                std::find(cp.aliases.begin(), cp.aliases.end(), "main_ane") != cp.aliases.end()) {
                topInSyms = inS;
                topOutSyms = outS;
            }
            if (!cp.name.empty()) nameToId[[NSString stringWithUTF8String:cp.name.c_str()]] = @(pi);
            for (const auto &al : cp.aliases) {
                if (!al.empty()) nameToId[[NSString stringWithUTF8String:al.c_str()]] = @(pi);
            }
            nameToId[[NSString stringWithFormat:@"%zu@", pi]] = @(pi);
        }
        if (!nameToId[@"main"]) nameToId[@"main"] = nameToId[@"main_ane"] ?: @0;
        if (!nameToId[@"main_ane"]) nameToId[@"main_ane"] = nameToId[@"main"];
    }

    if (!attrs[@"ANEFModelDescription"] && procsArr.count > 0) {
        attrs[@"ANEFModelDescription"] = @{
            @"ANEFModelProcedures": procsArr,
            @"kANEFModelProcedureNameToIDMapKey": nameToId,
            @"kANEFModelInputSymbolsArrayKey": topInSyms,
            @"kANEFModelOutputSymbolsArrayKey": topOutSyms
        };
    }
    attrs[@"kANEFModelIsEncryptedKey"] = @NO;
    if (!attrs[@"kANEFModelType"]) attrs[@"kANEFModelType"] = @"kANEFModelMIL";
    if (!attrs[@"ANEFModelType"]) attrs[@"ANEFModelType"] = @"MIL";
    attrs[@"ANEFModelNumInputs"] = @(topInSyms.count);
    attrs[@"ANEFModelNumOutputs"] = @(topOutSyms.count);
    return attrs;
}

// Espresso identifies each subnetwork by boundary symbols and shape metadata.
// Keep that identity stable when the JSON dictionary order changes.
static bool readSegment(id model, ane::EspressoSegmentSpec &seg, std::string &key) {
    SEL selector = sel_registerName("key");
    NSString *raw = [model respondsToSelector:selector] ? ((id(*)(id, SEL))objc_msgSend)(model, selector) : nil;
    if (!raw) return true;
    if (![raw isKindOfClass:NSString.class] || raw.length > 65536) return false;
    if (![raw hasPrefix:@"{"]) {
        key = raw.UTF8String;
        return true;
    }
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:[raw dataUsingEncoding:NSUTF8StringEncoding]
                                                           options:0 error:nil];
    if (![dict isKindOfClass:NSDictionary.class]) return false;
    NSNumber *index = dict[@"isegment"];
    if (index && (![index isKindOfClass:NSNumber.class] || index.intValue < 0 ||
                  index.doubleValue != index.intValue)) return false;
    seg.segment = index.intValue;
    auto names = [](NSDictionary *d, std::vector<std::string> &list) {
        if (![d isKindOfClass:NSDictionary.class] || d.count == 0 || d.count > 255) return false;
        for (NSString *name in [d.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            if (!name.length || ![d[name] isKindOfClass:NSDictionary.class]) return false;
            list.emplace_back(name.UTF8String);
        }
        return true;
    };
    if (!names(dict[@"inputs"], seg.inputs) || !names(dict[@"outputs"], seg.outputs)) return false;
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingSortedKeys error:nil];
    if (!data.length) return false;
    key.assign(static_cast<const char *>(data.bytes), data.length);
    return true;
}

// The on-disk resources in the read-only OS image are sufficient for the
// detector and the segmented Chinese/Japanese Espresso recognizer. Never hand
// an arbitrary caller-supplied URL or an unvalidated weight path to Espresso.
static NSString *const resources =
    @"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/Resources/";

static NSURL *resourceURL(NSURL *url, std::string &name) {
    if (![url isKindOfClass:NSURL.class] || !url.isFileURL || url.host.length) return nil;
    NSString *path = url.path.stringByStandardizingPath;
    if (![path hasPrefix:@"/System/Library/PrivateFrameworks/TextRecognition.framework/"]) return nil;
    path = path.stringByResolvingSymlinksInPath;
    if (![path hasPrefix:resources]) return nil;
    NSArray<NSString *> *parts = [path substringFromIndex:resources.length].pathComponents;
    NSString *item = parts.firstObject;
    if (![item hasSuffix:@".mlmodelc.bundle"] || parts.count > 2) return nil;
    if (parts.count == 2 && ![parts.lastObject isEqual:@"model.mil"] &&
        ![parts.lastObject isEqual:@"model.espresso.net"]) return nil;
    if (![[NSFileManager defaultManager] fileExistsAtPath:path]) return nil;
    if ([item hasPrefix:@"cr_td_model_"]) name = "cr_td";
    else if ([item hasPrefix:@"cr_tr_model_cj_"]) name = "cj_v3";
    else if ([item hasPrefix:@"cr_tr_model_"]) name = "cr_tr";
    else if ([item hasPrefix:@"cr_orientation_model_"]) name = "cr_orientation";
    else return nil;
    return [NSURL fileURLWithPath:[resources stringByAppendingPathComponent:item] isDirectory:YES];
}

struct ModelRequest {
    NSURL *url = nil;
    std::string name, key;
    ane::EspressoSegmentSpec segment;
    NSString *cid = nil;

    bool read(id model) {
        if (![model isKindOfClass:NSClassFromString(@"_ANEModel")] || !readSegment(model, segment, key))
            return false;
        cid = extract_existing_cache_id(model);
        if (cid.length > 256 || (cid && [cid lengthOfBytesUsingEncoding:NSUTF8StringEncoding] != strlen(cid.UTF8String)))
            return false;
        NSURL *primary = ((id(*)(id, SEL))objc_msgSend)(model, sel_registerName("modelURL"));
        NSURL *source = ((id(*)(id, SEL))objc_msgSend)(model, sel_registerName("sourceURL"));
        NSURL *trustedPrimary = resourceURL(primary, name);
        NSURL *trustedSource = resourceURL(source, name);
        if (source && !trustedSource) return false;
        if (trustedPrimary && trustedSource && ![trustedPrimary isEqual:trustedSource]) return false;
        if (primary && !trustedPrimary) {
            // E5RT can supply a generated location alongside the original,
            // signed sourceURL. Ignore the generated files entirely.
            if (!trustedSource || ![primary isKindOfClass:NSURL.class] || !primary.isFileURL ||
                (![primary.path containsString:@"ane_mil_model"] && ![primary.path containsString:@".tmp."]))
                return false;
        }
        url = trustedSource ?: trustedPrimary;
        return url != nil || cid.length != 0;
    }
};

static std::shared_ptr<Program> compileProgram(const ModelRequest &request) {
    NSURL *url = request.url;
    auto p = std::make_shared<Program>();
    p->name = request.name;
    p->resource = url.path.UTF8String;
    p->segment = request.key;
    const auto &seg = request.segment;
    if (p->name == "cj_v3") {
        p->esp_plan = ane::compile_espresso_cpu_from_url(url, seg.empty() ? nullptr : &seg);
        if (!p->esp_plan || !p->esp_plan->ready) {
            fprintf(stderr, "[opd-aned] reject model=cj_v3 reason=espresso-cpu segment=%d\n", seg.segment);
            return nullptr;
        }
        std::string why;
        if (!ane::compile_espresso_npu_from_plan(p->esp_plan, p->npu_plan, p->esp_dyn, why)) {
            p->npu_plan.reset();
            p->esp_dyn.reset();
            fprintf(stderr, "[opd-aned] fallback model=cj_v3 segment=%d reason=espresso-unsupported\n", seg.segment);
        }
    } else {
        // Read a single CPU procedure first: Latin OCR has many alternative
        // input widths, each with a separate FP32 reference graph.
        p->cpu_plan = ane::compile_cpu_mil_from_url(url, nullptr, 0);
        if (!p->cpu_plan || !p->cpu_plan->valid) {
            fprintf(stderr, "[opd-aned] reject model=%s reason=mil-cpu\n", p->name.c_str());
            return nullptr;
        }
        p->npu_plan = ane::compile_mil_from_url_impl(url);
        if (!p->npu_plan || !p->npu_plan->supported) {
            p->npu_plan.reset();
            fprintf(stderr, "[opd-aned] fallback model=%s reason=mil-unsupported\n", p->name.c_str());
        }
    }

    if (p->npu_plan) p->npu_plan->label = p->name;
    // IDs identify resident plans only. The requested segment is part of
    // the identity, even if two segments point at the same .espresso.net.
    p->cacheID = NSUUID.UUID.UUIDString.UTF8String;
    fprintf(stderr, "[opd-aned] compile model=%s segment=%d backend=%s\n",
            p->name.c_str(), seg.segment, p->npu_plan ? "DualProbe" : "CPU");
    return p;
}

// A cache ID grants access only to the plan issued to this live connection.
// It is not a filename and never outlives its owner (including PID reuse).
struct Session {
    std::mutex mu;
    uint64_t connection = nextConnection.fetch_add(1);
    uint32_t pid = 0;
    bool closed = false;
    std::deque<std::shared_ptr<Program>> cache;

    std::shared_ptr<Program> cached(NSString *cid) const {
        if (!cid.length) return nullptr;
        for (const auto &p : cache) if (p->cacheID == cid.UTF8String) return p;
        return nullptr;
    }

    std::shared_ptr<Program> lookup(id model, bool compile) {
        ModelRequest request;
        if (closed || !request.read(model)) return nullptr;
        if (request.cid) {
            auto p = cached(request.cid);
            if (!p || (request.url && p->resource != request.url.path.UTF8String)) return nullptr;
            if ((request.url || !request.key.empty()) && p->segment != request.key) return nullptr;
            return p;
        }
        for (const auto &p : cache) {
            if (p->resource == request.url.path.UTF8String && p->segment == request.key) return p;
        }
        if (!compile) return nullptr;
        auto p = compileProgram(request);
        if (p) {
            if (cache.size() == 12) cache.pop_front();
            cache.push_back(p);
        }
        return p;
    }

    void purge(const std::shared_ptr<Program> &p) {
        if (!p) return;
        cache.erase(std::remove(cache.begin(), cache.end(), p), cache.end());
    }
};
} // namespace

@interface OPDAneService : NSObject
@property(nonatomic, strong) NSXPCInterface *pubIface;
@property(nonatomic, strong) NSXPCInterface *privIface;
- (BOOL)acceptPeer:(NSXPCConnection *)peer interface:(NSXPCInterface *)iface;
@end

@interface OPDAneSession : NSObject {
    @public Session state;
}
- (void)close;
@end

@implementation OPDAneService
- (BOOL)acceptPeer:(NSXPCConnection *)peer interface:(NSXPCInterface *)iface {
    if (!iface || peer.processIdentifier <= 0) return NO;
    OPDAneSession *session = [OPDAneSession new];
    session->state.pid = peer.processIdentifier;
    peer.invalidationHandler = ^{ [session close]; };
    peer.interruptionHandler = ^{ [session close]; };
    peer.exportedInterface = iface;
    peer.exportedObject = session;
    fprintf(stderr, "[opd-aned] client pid=%u connection=%llu\n", session->state.pid, session->state.connection);
    [peer resume];
    return YES;
}
@end

@implementation OPDAneSession
- (void)close {
    std::lock_guard<std::mutex> lock(state.mu);
    if (state.closed) return;
    state.closed = true;
    forget(state.connection);
    state.cache.clear();
}

- (void)compileModel:(id)model
    sandboxExtension:(id)extension
             options:(id)options
                 qos:(unsigned int)qos
           withReply:(void (^)(BOOL, NSDictionary *, NSString *, NSError *))reply {
    std::lock_guard<std::mutex> guard(state.mu);
    auto p = state.lookup(model, true);
    if (!p) {
        reply(NO, nil, nil, unsupported(@"Not a supported Live Text model"));
        return;
    }
    std::lock_guard<std::mutex> lock(p->mu);
    reply(YES, build_model_attributes(*p), [NSString stringWithUTF8String:p->cacheID.c_str()], nil);
}

- (void)handleLoadModel:(id)model
       sandboxExtension:(id)extension
                options:(id)options
                    qos:(unsigned int)qos
              withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                                  uint32_t, uint32_t, NSString *, NSError *))reply {
    std::lock_guard<std::mutex> guard(state.mu);
    auto p = state.lookup(model, true);
    const auto connection = state.connection;
    const auto pid = state.pid;
    uint64_t seq = 0, handle = 0;
    if (p && connection && pid) {
        std::lock_guard<std::mutex> lock(registry.mu);
        if (registry.handles.size() < 64) {
            seq = registry.nextHandle++;
            handle = 0x4f50440000000000ULL | seq;
            registry.handles.emplace(handle, Loaded{connection, pid, p});
        }
    }
    if (!handle) {
        fprintf(stderr, "[opd-aned] reject reason=%s\n", p ? "no-handle" : "load-unsupported");
        reply(NO, nil, 0, 0, 0, 0, 0, nil, unsupported(@"Cannot load Live Text model"));
        return;
    }
    std::lock_guard<std::mutex> lock(p->mu);
    NSDictionary *attrs = build_model_attributes(*p);
    uint32_t nin = [attrs[@"ANEFModelNumInputs"] unsignedIntValue];
    uint32_t nout = [attrs[@"ANEFModelNumOutputs"] unsignedIntValue];
    fprintf(stderr, "[opd-aned] load model=%s pid=%u inputs=%u outputs=%u\n", p->name.c_str(), pid, nin, nout);
    reply(YES, attrs, handle, 0x4f50448000000000ULL | seq, 4, nin, nout,
          [NSString stringWithUTF8String:p->cacheID.c_str()], nil);
}
- (void)loadModel:(id)model
 sandboxExtension:(id)sandboxExtension
          options:(id)options
              qos:(unsigned int)qos
        withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                            uint32_t, uint32_t, NSString *, NSError *))reply {
    [self handleLoadModel:model sandboxExtension:sandboxExtension options:options qos:qos withReply:reply];
}

- (void)loadModelNewInstance:(id)model
                     options:(id)options
             modelInstParams:(id)modelInstParams
                         qos:(unsigned int)qos
                   withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                                       uint32_t, uint32_t, NSString *, NSError *))reply {
    (void)modelInstParams;
    [self handleLoadModel:model sandboxExtension:nil options:options qos:qos withReply:reply];
}


- (void)unloadModel:(id)model options:(id)options qos:(unsigned int)qos
          withReply:(void (^)(BOOL, NSError *))reply {
    const uint64_t handle = extract_program_handle(model);
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(registry.mu);
        auto it = registry.handles.find(handle);
        if (it != registry.handles.end() && it->second.connection == state.connection) {
            registry.handles.erase(it);
            removed = true;
        }
    }
    reply(removed, removed ? nil : unsupported(@"Unknown program handle"));
}

- (void)compiledModelExistsFor:(id)model withReply:(void (^)(BOOL, NSString *, NSError *))reply {
    std::lock_guard<std::mutex> lock(state.mu);
    auto p = state.lookup(model, false);
    reply(bool(p), p ? [NSString stringWithUTF8String:p->cacheID.c_str()] : nil, nil);
}

- (void)compiledModelExistsMatchingHash:(NSString *)cid withReply:(void (^)(BOOL, NSError *))reply {
    std::lock_guard<std::mutex> lock(state.mu);
    reply(bool(state.cached(cid)), nil);
}

- (void)compiledModelExistsInCacheFor:(NSString *)cid limitToCurrentProcess:(BOOL)limit
                            withReply:(void (^)(BOOL, NSError *))reply {
    [self compiledModelExistsMatchingHash:cid withReply:reply];
}

- (void)purgeCompiledModel:(id)model withReply:(void (^)(BOOL, NSError *))reply {
    std::lock_guard<std::mutex> lock(state.mu);
    auto p = state.lookup(model, false);
    state.purge(p);
    reply(bool(p), p ? nil : unsupported(@"Unknown model"));
}

- (void)purgeCompiledModelMatchingHash:(NSString *)cid withReply:(void (^)(BOOL, NSError *))reply {
    std::lock_guard<std::mutex> lock(state.mu);
    auto p = state.cached(cid);
    state.purge(p);
    reply(bool(p), p ? nil : unsupported(@"Unknown cache ID"));
}

// This service has no persistent user cache. Never accept a request to move
// a compiled model or change its source to a caller-supplied location.
- (void)updateSourcePathForModelTrackedByHash:(NSString *)cid to:(NSString *)path
                                    withReply:(void (^)(BOOL, NSError *))reply {
    reply(NO, unsupported(@"Only system OCR resources are permitted"));
}

- (void)updateCachedModelLocationForModelTrackedByHash:(NSString *)cid toAppGroup:(NSString *)group
                                             withReply:(void (^)(BOOL, NSError *))reply {
    reply(NO, unsupported(@"No disk cache"));
}

- (void)updatePurgeabilityLevelForModelTrackedByHash:(NSString *)cid to:(NSNumber *)level
                                          withReply:(void (^)(BOOL, NSError *))reply {
    reply(NO, unsupported(@"No disk cache"));
}

- (void)prepareChainingWithModel:(id)model options:(id)options chainingReq:(id)req
                             qos:(unsigned int)qos withReply:(void (^)(BOOL, NSError *))reply {
    reply(NO, unsupported(@"Chained execution is not supported"));
}

- (void)echo:(NSString *)msg withReply:(void (^)(BOOL, NSError *))reply {
    auto &st = ane::g_state();
    std::lock_guard<std::mutex> lock(st.mu);
    bool ready = st.ensure_dsp();
    reply(ready, ready ? nil : unsupported(@"CDSP unavailable"));
}
- (void)reportTelemetryToPPS:(NSString *)tag playload:(id)payload {
    (void)tag;
    (void)payload;
}

- (void)beginRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply {
    if (reply) reply(YES, nil);
}

- (void)endRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply {
    if (reply) reply(YES, nil);
}

@end

static OPDAneService *makeService() {
    void *framework = dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
    if (!framework) {
        fprintf(stderr, "[opd-aned] AppleNeuralEngine framework unavailable\n");
        return nil;
    }
    using Interface = NSXPCInterface *(*)();
    auto pub = reinterpret_cast<Interface>(dlsym(framework, "_ANEDaemonInterface"));
    auto priv = reinterpret_cast<Interface>(dlsym(framework, "_ANEDaemonInterfacePrivate"));
    OPDAneService *service = [OPDAneService new];
    service.pubIface = pub ? pub() : nil;
    service.privIface = priv ? priv() : nil;
    if (!service.pubIface) {
        fprintf(stderr, "[opd-aned] _ANEDaemonInterface unavailable\n");
        return nil;
    }
    return service;
}
