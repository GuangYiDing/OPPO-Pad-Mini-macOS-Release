// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inspect only the capabilities exposed to this process. No model loading.
#import <Foundation/Foundation.h>
#import <CoreML/CoreML.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <initializer_list>
int main() {
    @autoreleasepool {
        io_registry_entry_t chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
        if (!chosen) return 1;
        id chip = CFBridgingRelease(IORegistryEntryCreateCFProperty(chosen, CFSTR("chip-id"), nullptr, 0));
        IOObjectRelease(chosen);
        if ([chip isKindOfClass:NSData.class] && [chip length] == 4) {
            uint32_t value;
            [chip getBytes:&value length:sizeof(value)];
            printf("chosen chip-id=%#x\n", value);
        }
        auto platform = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
        if (!platform) return 1;
        id board = CFBridgingRelease(IORegistryEntrySearchCFProperty(platform, kIODeviceTreePlane,
            CFSTR("ane-type"), nullptr, kIORegistryIterateRecursively));
        IOObjectRelease(platform);
        uint32_t raw = 0;
        if ([board isKindOfClass:NSData.class] && [board length] == sizeof(raw))
            [board getBytes:&raw length:sizeof(raw)];
        printf("DT ane-type=%#x\n", raw);
        // 26C5035r merges the properties on both classes. On a physical
        // Mac the load balancer supplies the device count and H11ANEIn the cores.
        for (auto name : {"ANEDriver", "H11ANEIn"}) {
            auto driver = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
            if (!driver) continue;
            NSDictionary *properties = CFBridgingRelease(IORegistryEntryCreateCFProperty(
                driver, CFSTR("DeviceProperties"), nullptr, 0));
            IOObjectRelease(driver);
            printf("%s devices=%s cores=%s\n", name,
                   [properties[@"ANEDevicePropertyNumANEs"] stringValue].UTF8String ?: "-",
                   [properties[@"ANEDevicePropertyNumANECores"] stringValue].UTF8String ?: "-");
        }
        if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW)) return 1;
        Class c = NSClassFromString(@"_ANEDeviceInfo");
        if (!c) return 1;
        for (NSString *name in @[@"isVirtualMachine", @"hasANE", @"aneBoardType", @"aneArchitectureType",
                                @"aneSubType", @"aneSubTypeVariant", @"numANEs", @"numANECores"]) {
            SEL sel = NSSelectorFromString(name);
            Method method = class_getClassMethod(c, sel);
            if (!method) continue;
            char kind[32] = {};
            method_getReturnType(method,kind,sizeof(kind));
            printf("%s=", name.UTF8String);
            if (*kind == '@') {
                id result = ((id(*)(id,SEL))objc_msgSend)(c,sel);
                printf("%s\n", result ? [[result description] UTF8String] : "nil");
            } else if (*kind == 'B') printf("%d\n", ((BOOL(*)(id,SEL))objc_msgSend)(c,sel));
            else if (*kind == 'I') printf("%u\n", ((unsigned(*)(id,SEL))objc_msgSend)(c,sel));
            else if (*kind == 'q') printf("%lld\n", ((int64_t(*)(id,SEL))objc_msgSend)(c,sel));
            else if (*kind == 'Q') printf("%llu\n", ((uint64_t(*)(id,SEL))objc_msgSend)(c,sel));
            else printf("type:%s\n",kind);
            fflush(stdout);
        }
        for (id device in MLModel.availableComputeDevices) printf("CoreML: %s\n", class_getName([device class]));
    }
}
