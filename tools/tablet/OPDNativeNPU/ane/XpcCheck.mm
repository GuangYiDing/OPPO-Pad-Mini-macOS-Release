// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated macOS 27.3 control-plane test. Neither process registers a service.
// The test child only receives its parent's anonymous endpoint. It sends the
// system _ANEModel through Apple's actual _ANEDaemonInterface, not a local mock.
#include "OpdAneXPC.hpp"
#define OPD_ANE_CHECK_FRAMES (OPD_NPU_SIMULATOR || OPD_ANE_HARDWARE_CHECK)
#if OPD_ANE_CHECK_FRAMES
#include "OfflineTicket.hpp"
#include "OpdAneNative.hpp"
#endif
#include <xpc/xpc.h>
#include <spawn.h>
#include <sys/wait.h>
#include <mach/mach.h>

extern char **environ;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "XPC FAIL line=%d %s\n", __LINE__, #expr); _exit(1); } } while (0)

#if OPD_ANE_CHECK_FRAMES
#include "CompiledTicket.hpp"
#endif

// macOS 27 test-only endpoint handoff. The inherited send right is created
// here and passed directly to posix_spawn, never installed in the host task.
@interface NSXPCListenerEndpoint (OpdEndpoint)
- (xpc_endpoint_t)_endpoint;
- (void)_setEndpoint:(xpc_endpoint_t)value;
@end
template <class T> static T symbol(const char *name) {
    auto fn = reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
    CHECK(fn);
    return fn;
}

using PipeCreate = xpc_object_t (*)(mach_port_t, uint64_t);
using PipeCall = int (*)(xpc_object_t, xpc_object_t, xpc_object_t *);
using PipeRead = int (*)(mach_port_t, xpc_object_t *);
using PipeReply = int (*)(xpc_object_t);
using SpawnPorts = int (*)(posix_spawnattr_t *, mach_port_t *, uint32_t);
enum Phase : uint64_t { Endpoint,
#if OPD_ANE_CHECK_FRAMES
    Compiled,
#endif
    Detector, LoadedAgain, Unloaded, Leaving };

static xpc_object_t exchange(xpc_object_t pipe, Phase phase, uint64_t handle = 0,
                             xpc_object_t body = nullptr) {
    xpc_object_t message = xpc_dictionary_create_empty(), reply = nullptr;
    if (body) xpc_dictionary_set_value(message, "body", body);
    xpc_dictionary_set_uint64(message, "phase", phase);
    xpc_dictionary_set_uint64(message, "handle", handle);
    CHECK(!symbol<PipeCall>("xpc_pipe_routine")(pipe, message, &reply));
    CHECK(reply);
    return reply;
}

// Test-only lifetime observation. Never replace the production invalidation
// handler: the exported session must actually be released and its entries gone.
@interface SessionLifetime : NSObject
@property(nonatomic, strong) dispatch_group_t group;
@end
@implementation SessionLifetime
- (void)dealloc { dispatch_group_leave(_group); }
@end

@interface ChildOnly : NSObject <NSXPCListenerDelegate>
@property(nonatomic, strong) OPDAneService *service;
@property(nonatomic) pid_t child;
@property(nonatomic, strong) dispatch_group_t sessions;
@end
@implementation ChildOnly
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)peer {
    if (peer.processIdentifier != self.child || peer.effectiveUserIdentifier != geteuid()) return NO;
    if (![self.service acceptPeer:peer interface:self.service.pubIface]) return NO;
    static char key;
    SessionLifetime *lifetime = [SessionLifetime new];
    lifetime.group = self.sessions;
    dispatch_group_enter(self.sessions);
    CHECK(peer.exportedObject);
    objc_setAssociatedObject(peer.exportedObject, &key, lifetime, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return YES;
}
@end

static id model(NSURL *url, NSString *key = @"main", NSURL *source = nil, NSString *cid = nil) {
    Class cls = NSClassFromString(@"_ANEModel");
    CHECK(cls);
    if (!url && !source) {
        return ((id(*)(id, SEL, id))objc_msgSend)(cls, sel_registerName("modelWithCacheURLIdentifier:"), cid);
    }
    return ((id(*)(id, SEL, id, id, id, id))objc_msgSend)(cls,
        sel_registerName("modelAtURLWithSourceURL:sourceURL:key:cacheURLIdentifier:"), url, source, key, cid);
}

static id proxyFor(NSXPCConnection *connection) {
    return [connection synchronousRemoteObjectProxyWithErrorHandler:^(NSError *error) {
        fprintf(stderr, "XPC transport error domain=%s code=%ld\n", error.domain.UTF8String, (long)error.code);
        _exit(2);
    }];
}

static NSString *compile(id proxy, id m, unsigned outputs, unsigned inputs = 1) {
    __block NSString *result = nil;
    [proxy compileModel:m sandboxExtension:nil options:@{} qos:0
        withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *err) {
            CHECK(ok && !err && cid.length);
            CHECK([attrs[@"ANEFModelNumInputs"] unsignedIntValue] == inputs);
            CHECK([attrs[@"ANEFModelNumOutputs"] unsignedIntValue] == outputs);
            NSDictionary *desc = attrs[@"ANEFModelDescription"];
            NSArray *procs = desc[@"ANEFModelProcedures"];
            CHECK(procs.count);
            for (NSDictionary *proc in procs) {
                CHECK([proc[@"kANEFModelInputSymbolsArrayKey"] count] == inputs);
                CHECK([proc[@"kANEFModelOutputSymbolsArrayKey"] count] == outputs);
            }
            if (inputs == 2) {
                NSDictionary *names = desc[@"kANEFModelProcedureNameToIDMapKey"];
                CHECK(procs.count == 22 && [names[@"main"] isEqual:names[@"main_ane_128"]]);
                CHECK([names[@"main_ane"] isEqual:names[@"main_ane_128"]]);
                CHECK(![names[@"main"] isEqual:names[@"main_ane_1024"]]);
            } else if (outputs == 1) {
                CHECK(procs.count == 60 && [attrs[@"NetworkStatusList"] count] == procs.count);
            }
            result = cid;
        }];
    CHECK(result);
    return result;
}

static uint64_t load(id proxy, id m, NSString *cid, unsigned outputs) {
    __block uint64_t result = 0;
    [proxy loadModel:m sandboxExtension:nil options:@{} qos:0
        withReply:^(BOOL ok, NSDictionary *attrs, uint64_t handle, uint64_t buffer,
                    int8_t depth, uint32_t nin, uint32_t nout, NSString *cacheID, NSError *err) {
            if (!outputs) {
                CHECK(!ok && err && !handle && !buffer && !cacheID && !attrs);
                result = UINT64_MAX;
                return;
            }
            CHECK(ok && !err && [cacheID isEqual:cid] && handle && buffer && handle != buffer);
            CHECK(nin == 1 && nout == outputs && depth > 0);
            CHECK([attrs[@"ANEFModelNumOutputs"] unsignedIntValue] == outputs);
            result = handle;
        }];
    CHECK(result);
    return result;
}

static bool exists(id proxy, id m) {
    __block BOOL found = NO;
    [proxy compiledModelExistsFor:m withReply:^(BOOL ok, NSString *cid, NSError *err) {
        CHECK(!err && (ok == bool(cid.length)));
        found = ok;
    }];
    return found;
}

static void unload(id proxy, id m, uint64_t handle, bool expected) {
    ((void(*)(id, SEL, uint64_t))objc_msgSend)(m, sel_registerName("setProgramHandle:"), handle);
    __block BOOL returned = NO;
    [proxy unloadModel:m options:@{} qos:0 withReply:^(BOOL ok, NSError *error) {
        CHECK(ok == expected && bool(error) != expected);
        returned = YES;
    }];
    CHECK(returned);
}

static void client() {
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    CHECK(!mach_ports_lookup(mach_task_self(), &ports, &count) && count && ports[0]);
    auto pipe = symbol<PipeCreate>("xpc_pipe_create_from_port")(ports[0], 0);
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(ports), count * sizeof(mach_port_t));
    CHECK(pipe);
    auto reply = exchange(pipe, Endpoint);
#if OPD_ANE_CHECK_FRAMES
    uint64_t hwx = xpc_dictionary_get_uint64(reply, "compiled");
    CHECK(hwx && checkClientFrames(hwx, [&](xpc_object_t body) { return exchange(pipe, Compiled, hwx, body); }));
#endif
    auto endpoint = [NSXPCListenerEndpoint new];
    [endpoint _setEndpoint:xpc_dictionary_get_value(reply, "endpoint")];
    auto service = makeService();
    CHECK(service);
    auto connect = [&] {
        auto connection = [[NSXPCConnection alloc] initWithListenerEndpoint:endpoint];
        connection.remoteObjectInterface = service.pubIface;
        [connection resume];
        return connection;
    };
    auto connection = connect();
    id proxy = proxyFor(connection);
    auto detector = [NSURL fileURLWithPath:[resources stringByAppendingString:@"cr_td_model_v3_e5.mlmodelc.bundle"]];
    auto recognizer = [NSURL fileURLWithPath:[resources stringByAppendingString:@"cr_tr_model_cj_v3.mlmodelc.bundle/model.espresso.net"]];
    auto bad = [NSURL fileURLWithPath:@"/private/tmp/not-an-ocr-model.mlmodelc.bundle"];
    NSString *cid = compile(proxy, model(detector), 7);
    id cached = model(nil, nil, nil, cid);
    CHECK(exists(proxy, cached));
    uint64_t first = load(proxy, cached, cid, 7);
#if OPD_ANE_CHECK_FRAMES
    CHECK(checkClientFrames(first, [&](xpc_object_t body) { return exchange(pipe, Detector, first, body); }));
#else
    exchange(pipe, Detector, first);
#endif
    uint64_t second = load(proxy, model(detector), cid, 7);
    CHECK(first != second);
    exchange(pipe, LoadedAgain, second);
    CHECK(!exists(proxy, model(bad, @"main", nil, cid)));
    load(proxy, model(bad, @"main", nil, cid), nil, 0);
    load(proxy, model(recognizer, @"main", nil, cid), nil, 0);
    load(proxy, model(detector, @"main", recognizer), nil, 0);
    load(proxy, model(nil, nil, nil, @"unissued"), nil, 0);
    auto other = connect();
    id unrelated = proxyFor(other);
    CHECK(!exists(unrelated, cached));
    load(unrelated, cached, nil, 0);
    unload(unrelated, cached, first, false);
    [other invalidate];
    unload(proxy, cached, first, true);
    exchange(pipe, Unloaded, first);
    unload(proxy, cached, first, false);
    NSString *key = @"{\"isegment\":0,\"inputs\":{\"img_input\":{}},\"outputs\":{\"output0.1_batch_first_transpose\":{}}}";
    NSString *cj = compile(proxy, model(recognizer, key), 1);
    CHECK(![cj isEqual:cid]);
    CHECK(load(proxy, model(nil, nil, nil, cj), cj, 1));
    auto different = [key stringByReplacingOccurrencesOfString:@"isegment\":0" withString:@"isegment\":1"];
    load(proxy, model(recognizer, different, nil, cj), nil, 0);
    NSString *reordered = @"{\"inputs\":{\"img_input\":{}},\"outputs\":{\"output0.1_batch_first_transpose\":{}},\"isegment\":0}";
    CHECK(load(proxy, model(recognizer, reordered, nil, cj), cj, 1));
    load(proxy, model(recognizer, @"{bad-json", nil, cj), nil, 0);
    CHECK(load(proxy, model(detector, @"main", detector), cid, 7));
    auto generated = [NSURL fileURLWithPath:@"/private/tmp/ane_mil_model.tmp.unread"];
    CHECK(load(proxy, model(generated, @"main", detector), cid, 7));
    load(proxy, model(generated, @"main", nil, cid), nil, 0);
    auto latin = [NSURL fileURLWithPath:[resources stringByAppendingString:@"cr_tr_model_latincyrillic_v3_e5.mlmodelc.bundle"]];
    CHECK(compile(proxy, model(latin), 1, 2).length);
    [proxy purgeCompiledModelMatchingHash:cj withReply:^(BOOL ok, NSError *err) {
        CHECK(ok && !err);
    }];
    CHECK(!exists(proxy, model(nil, nil, nil, cj)));
    load(proxy, model(nil, nil, nil, cj), nil, 0);
    exchange(pipe, Leaving, second);
    [connection invalidate];
}

static void server(char *image) {
    OPDAneService *service = makeService();
    CHECK(service);
    auto listener = [NSXPCListener anonymousListener];
    auto delegate = [ChildOnly new];
    delegate.service = service;
    delegate.sessions = dispatch_group_create();
    listener.delegate = delegate;
    mach_port_t port;
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND));
    posix_spawnattr_t attr;
    CHECK(!posix_spawnattr_init(&attr));
    CHECK(!symbol<SpawnPorts>("posix_spawnattr_set_registered_ports_np")(&attr, &port, 1));
    char *args[] = {image, const_cast<char *>("client"), nullptr};
    pid_t pid;
    CHECK(!posix_spawn(&pid, image, nullptr, &attr, args, environ));
    posix_spawnattr_destroy(&attr);
    delegate.child = pid;
    [listener resume];
    auto receive = symbol<PipeRead>("xpc_pipe_receive");
    auto send = symbol<PipeReply>("xpc_pipe_routine_reply");
    auto queue = dispatch_queue_create("org.opd2515.test.control", DISPATCH_QUEUE_SERIAL);
    auto channel = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue);
    __block unsigned i = Endpoint;
#if OPD_ANE_CHECK_FRAMES
    __block unsigned frames = 0;
    __block uint64_t hwx = 0;
#endif
    __block std::weak_ptr<Program> detector;
    dispatch_source_set_event_handler(channel, ^{
        @autoreleasepool {
            if (i <= Leaving) {
                xpc_object_t request = nullptr;
                int rc = receive(port, &request);
                CHECK(!rc);
                CHECK(xpc_dictionary_get_uint64(request, "phase") == i);
                auto result = xpc_dictionary_create_reply(request);
                CHECK(result);
                if (i == Endpoint) {
                    xpc_dictionary_set_value(result, "endpoint", listener.endpoint._endpoint);
#if OPD_ANE_CHECK_FRAMES
                    hwx = startCompiled(pid);
                    xpc_dictionary_set_uint64(result, "compiled", hwx);
                } else if (i == Compiled) {
                    CHECK(xpc_dictionary_get_uint64(request, "handle") == hwx);
                    CHECK(serveDetectorFrame(xpc_dictionary_get_value(request, "body"), result,
                                             hwx, pid, ++frames, TestVersion));
                    if (frames < 4) {
                        CHECK(!send(result));
                        return;
                    }
                    finishCompiled(hwx, pid);
                    frames = 0;
#endif
                } else {
                    const uint64_t handle = xpc_dictionary_get_uint64(request, "handle");
                    auto p = findProgram(handle, pid);
                    CHECK(!findProgram(handle, getpid()));
                    if (i == Unloaded) CHECK(!p);
                    else {
                        CHECK(p && p->name == "cr_td" && p->npu_plan && p->npu_plan->supported);
                        CHECK(p->npu_plan->outputs.size() == 7 && !p->npu_plan->exec_plan.empty());
                        if (i == Detector) {
                            detector = p;
                            fprintf(stderr, "XPC loaded pid=%d handle=%llu model=cr_td bytes=%zu outputs=7\n",
                                    pid, handle, p->npu_plan->exec_plan.size());
#if OPD_ANE_CHECK_FRAMES
                            CHECK(serveDetectorFrame(xpc_dictionary_get_value(request, "body"), result,
                                                     handle, pid, ++frames));
                            if (frames < 4) {
                                CHECK(!send(result));
                                return;
                            }
#endif
                        } else CHECK(p == detector.lock());
                    }
                }
                ++i;
                CHECK(!send(result));
            }
        }
    });
    dispatch_activate(channel);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    dispatch_source_cancel(channel);
    dispatch_sync(queue, ^{});
    mach_port_destroy(mach_task_self(), port);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(i == Leaving + 1);
    [listener invalidate];
    CHECK(!dispatch_group_wait(delegate.sessions, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
    CHECK(detector.expired());
    std::lock_guard<std::mutex> lock(registry.mu);
    CHECK(registry.handles.empty());
    puts("XPC PASS: anonymous cross-process modelURL, sourceURL, detector, 60 Espresso configurations, 22 MIL procedures, cache isolation, unload and disconnect");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        alarm(200);
        if (argc == 2 && !strcmp(argv[1], "client")) client();
        else if (argc == 1) server(argv[0]);
        else return 64;
    }
}
