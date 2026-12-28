// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OpdAneXPC.hpp"
#include "OpdAneNative.hpp"

@interface NSXPCConnection (OpdPeerAuthorization)
- (id)valueForEntitlement:(NSString *)name;
@end

@interface OPDAneListener : NSObject <NSXPCListenerDelegate>
@property(nonatomic, strong) OPDAneService *service;
@property(nonatomic, strong) NSXPCListener *privateListener;
@end

@implementation OPDAneListener
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)peer {
    SEL entitlement = @selector(valueForEntitlement:);
    if (![peer respondsToSelector:entitlement] ||
        [peer valueForEntitlement:@"com.apple.aned.private.allow"] != (__bridge id)kCFBooleanTrue)
        return NO;
    return [self.service acceptPeer:peer interface:listener == self.privateListener
                                              ? self.service.privIface : self.service.pubIface];
}
@end

int main(int argc, const char **argv) {
    bool provider = argc == 2 && !strcmp(argv[1], "--provider");
    if (!provider && argc != 1) return 64;
    @autoreleasepool {
        ane::EspressoCpuApi::ensure_daemon_no_ane_for_espresso();
        OPDAneService *service = makeService();
        if (!service) return 1;
        io_service_t node = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(OPD_ANE_SERVICE));
        if (!node) {
            fprintf(stderr, "[opd-aned] " OPD_ANE_SERVICE " unavailable\n");
            return 1;
        }
        if (provider) {
            // Do not announce IOKit availability while npud is starting, is
            // simulated, or reports a mismatched DSP module.
            auto &st = ane::g_state();
            std::lock_guard<std::mutex> lock(st.mu);
            if (!st.ensure_dsp(ane::BridgeState::Clock::now() + std::chrono::seconds(5)) || st.info.simulated) {
                IOObjectRelease(node);
                return 1;
            }
        }
        io_connect_t conn = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceOpen(node, mach_task_self(),
                                         provider ? OpdAneWorkerProvider : OpdAneWorkerLocal, &conn);
        IOObjectRelease(node);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "[opd-aned] open bridge error=%#x\n", kr);
            return 1;
        }
        std::thread([conn, provider] {
            const std::atomic_bool stop{false};
            tunnel(conn, stop, 0, provider ? providerControl : nullptr);
            _exit(1);
        }).detach();
        // Keep the delegate and all configured Mach listeners alive past ARC's
        // last local reference.
        static OPDAneListener *owner;
        static NSMutableArray<NSXPCListener *> *listeners;
        owner = [OPDAneListener new];
        owner.service = service;
        listeners = [NSMutableArray array];
        // The stock-OS profile checks in only under the project's own
        // launchd namespace. Apple continues to own all its client ports.
        NSArray *names = provider ? @[@"org.opd2515.ane-provider"] :
            @[@"com.apple.appleneuralengine", @"com.apple.appleneuralengine.private", @"com.apple.aneuserd"];
        for (NSString *name in names) {
            NSXPCListener *listener = [[NSXPCListener alloc] initWithMachServiceName:name];
            if ([name hasSuffix:@".private"]) owner.privateListener = listener;
            [listener setConnectionCodeSigningRequirement:
                @"anchor apple and (identifier \"com.apple.mediaanalysisd\" or identifier \"com.apple.photoanalysisd\")"
                @" and entitlement[\"com.apple.aned.private.allow\"] exists"];
            listener.delegate = owner;
            [listeners addObject:listener];
            [listener resume];
        }
        fprintf(stderr, "[opd-aned] XPC listeners active bridge=" OPD_ANE_SERVICE " private=%d profile=%s\n",
                !!service.privIface, provider ? "provider" : "isolated");
        dispatch_main();
    }
}
