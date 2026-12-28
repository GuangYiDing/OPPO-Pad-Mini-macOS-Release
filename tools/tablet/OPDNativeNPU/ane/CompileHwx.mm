// SPDX-License-Identifier: BSD-2-Clause-Patent
// Use the OS's own in-process compiler and TextRecognition model.
// ANECCompile ABI: https://github.com/freedomtan/coreml_to_ane_hwx/blob/main/mil/mil_to_hwx.cc
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <sys/stat.h>

using Compile = int (*)(NSDictionary *, NSDictionary *, void (^)(unsigned, NSDictionary *));

static int compileDetector(NSString *directory, NSString *arch) {
    NSString *source = @"/System/Library/PrivateFrameworks/TextRecognition.framework/Versions/A/"
                        "Resources/cr_td_model_v3_e5.mlmodelc.bundle/";
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *mil = [source stringByAppendingString:@"model.mil"];
    if (![files isReadableFileAtPath:mil]) {
        fprintf(stderr, "Missing local TextRecognition model: %s\n", mil.fileSystemRepresentation);
        return 1;
    }
    void *library = dlopen("/System/Library/PrivateFrameworks/ANECompiler.framework/ANECompiler",
                           RTLD_NOW | RTLD_LOCAL);
    auto compile = library ? reinterpret_cast<Compile>(dlsym(library, "ANECCompile")) : nullptr;
    if (!compile) {
        fprintf(stderr, "ANECompiler unavailable: %s\n", dlerror());
        return 1;
    }
    // ANECCompile embeds the output pathname in the HWX. Use the final
    // directory, and never accept a program left by a previous invocation.
    if (mkdir(directory.fileSystemRepresentation, 0700)) {
        perror("Create fresh HWX directory");
        return 1;
    }
    NSDictionary *network = @{@"NetworkSourcePath": source, @"NetworkSourceFileName": @"model.mil"};
    NSDictionary *input = @{
        @"InputNetworks": @[network],
        @"OutputFilePath": [directory stringByAppendingString:@"/"],
        @"OutputFileName": @"model.hwx"
    };
    __block unsigned status = UINT_MAX;
    __block NSDictionary *report = nil;
    int rc = compile(input, @{@"TargetArchitecture": arch}, ^(unsigned result, NSDictionary *reply) {
        status = result;
        report = [reply copy];
    });
    NSString *path = [directory stringByAppendingPathComponent:@"model.hwx"];
    NSDictionary *attrs = [files attributesOfItemAtPath:path error:nil];
    NSArray *networks = report[@"NetworkStatusList"];
    if (rc || status || [report[@"ErrorList"] count] || ![report[@"CompiledInputSourceFileName"] isEqual:mil] ||
        networks.count != 1 || ![networks.firstObject[@"Name"] isEqual:@"main"] ||
        ![attrs.fileType isEqual:NSFileTypeRegular] || !attrs.fileSize) {
        fprintf(stderr, "cr_td: ANECCompile rc=%d status=%u errors=%s\n", rc, status,
                [(report[@"ErrorList"] ?: @"no compiler report") description].UTF8String);
        return 1;
    }
    NSError *error = nil;
    NSURL *url = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:@"compile-status.plist"]];
    if (![report writeToURL:url error:&error]) {
        fprintf(stderr, "Cannot save compiler report: %s\n", error.localizedDescription.UTF8String);
        return 1;
    }
    printf("cr_td target=%s bytes=%llu path=%s\n", arch.UTF8String, attrs.fileSize, path.fileSystemRepresentation);
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 3) return 64;
        NSString *arch = [NSString stringWithUTF8String:argv[2]];
        if (![@[@"h13s", @"h13", @"h14", @"h15"] containsObject:arch]) {
            fprintf(stderr, "Expected h13s, h13, h14 or h15\n");
            return 64;
        }
        NSURL *directory = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]] isDirectory:YES];
        return compileDetector(directory.path, arch);
    }
}
