// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source host test against bundled librime + rime-ice (雾凇拼音).
#import <Foundation/Foundation.h>
#import "../tools/tablet/OPDInputMethod/OPDRimeBridge.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

static OPDRimeBridge *gActiveBridge = nil;
static NSMutableArray<NSString *> *gTempRoots = nil;

static void cleanupTempRoots(void) {
    NSFileManager *fm = [NSFileManager defaultManager];
    for (NSString *root in gTempRoots) {
        [fm removeItemAtPath:root error:nil];
    }
    [gTempRoots removeAllObjects];
}

static void check(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << std::endl;
        [gActiveBridge shutdown];
        cleanupTempRoots();
        exit(1);
    }
}

static bool contains(NSArray<NSString *> *array, NSString *value) {
    return array != nil && [array containsObject:value];
}

static bool nonEmptyFile(NSString *path) {
    BOOL isDirectory = NO;
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm fileExistsAtPath:path isDirectory:&isDirectory] || isDirectory) return false;
    NSDictionary<NSFileAttributeKey, id> *attributes = [fm attributesOfItemAtPath:path error:nil];
    return [attributes[NSFileSize] unsignedLongLongValue] > 0;
}

static bool hasPackagedT9Assets(NSString *sharedDir) {
    return nonEmptyFile([sharedDir stringByAppendingPathComponent:@"t9.schema.yaml"]) &&
           nonEmptyFile([sharedDir stringByAppendingPathComponent:@"t9_syllables.txt"]) &&
           nonEmptyFile([sharedDir stringByAppendingPathComponent:@"build/t9.schema.yaml"]) &&
           nonEmptyFile([sharedDir stringByAppendingPathComponent:@"build/t9.prism.bin"]) &&
           nonEmptyFile([sharedDir stringByAppendingPathComponent:@"build/rime_ice.table.bin"]);
}

static NSString *makeTempRoot(void) {
    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:
        [NSString stringWithFormat:@"opd-rime-host-%@", NSUUID.UUID.UUIDString]];
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:nil];
    if (!gTempRoots) gTempRoots = [NSMutableArray array];
    [gTempRoots addObject:root];
    return root;
}

static OPDRimeState *typeAscii(OPDRimeBridge *bridge, const std::string &s, std::vector<double> &latMs) {
    OPDRimeState *st = nil;
    for (char ch : s) {
        auto t0 = std::chrono::steady_clock::now();
        [bridge processKeyCode:(int)(unsigned char)ch modifiers:0 state:&st];
        auto t1 = std::chrono::steady_clock::now();
        latMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    return st;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::cerr << "Usage: kbd_rime_host_test <SharedSupportDir>" << std::endl;
            return 2;
        }
        NSString *sharedDir = [NSString stringWithUTF8String:argv[1]];
        NSString *tmpRoot = makeTempRoot();
        NSString *userDir = [tmpRoot stringByAppendingPathComponent:@"user"];
        NSString *logDir = [tmpRoot stringByAppendingPathComponent:@"logs"];
        NSFileManager *fm = [NSFileManager defaultManager];
        [fm createDirectoryAtPath:userDir withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:logDir withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *customSrc = [sharedDir stringByAppendingPathComponent:@"default.custom.yaml"];
        if ([fm fileExistsAtPath:customSrc]) {
            [fm copyItemAtPath:customSrc toPath:[userDir stringByAppendingPathComponent:@"default.custom.yaml"] error:nil];
        }
        NSString *buildSrc = [sharedDir stringByAppendingPathComponent:@"build"];
        if ([fm fileExistsAtPath:buildSrc]) {
            [fm copyItemAtPath:buildSrc toPath:[userDir stringByAppendingPathComponent:@"build"] error:nil];
        }

        // Missing compiled T9 assets must reject direct schema selection even
        // when t9.schema.yaml itself is present. Keep the source SharedSupport
        // untouched by running the bridge against a fresh copy.
        NSString *brokenRoot = makeTempRoot();
        NSString *brokenSharedDir = [brokenRoot stringByAppendingPathComponent:@"SharedSupport"];
        check([fm copyItemAtPath:sharedDir toPath:brokenSharedDir error:nil],
              "Failed to copy SharedSupport for missing-T9-asset regression");
        NSString *brokenUserDir = [brokenRoot stringByAppendingPathComponent:@"user"];
        NSString *brokenLogDir = [brokenRoot stringByAppendingPathComponent:@"logs"];
        [fm createDirectoryAtPath:brokenUserDir withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:brokenLogDir withIntermediateDirectories:YES attributes:nil error:nil];

        OPDRimeBridge *brokenBridge = [[OPDRimeBridge alloc] initWithSharedDataDir:brokenSharedDir
                                                                      userDataDir:brokenUserDir
                                                                           logDir:brokenLogDir];
        gActiveBridge = brokenBridge;
        check([brokenBridge start], "Missing-T9-asset bridge failed to start");
        // Rime may rebuild compiled assets during start. Remove the prism after
        // initialization so the capability and direct-selection gates see the
        // intended incomplete package.
        NSString *brokenPrism = [brokenSharedDir stringByAppendingPathComponent:@"build/t9.prism.bin"];
        if ([fm fileExistsAtPath:brokenPrism]) {
            check([fm removeItemAtPath:brokenPrism error:nil],
                  "Failed to remove temporary T9 prism");
        }
        check([brokenBridge selectSchema:@"rime_ice"],
              "Missing-T9-asset bridge failed to select rime_ice");
        check(![brokenBridge canUseT9],
              "Missing-T9-asset bridge reported T9 as usable");
        check(![brokenBridge selectSchema:@"t9"],
              "Missing-T9-asset bridge activated an unusable t9 schema");
        OPDRimeState *stBroken = [brokenBridge snapshotStateWithCommit:nil];
        check([stBroken.schemaID isEqualToString:@"rime_ice"],
              "Rejected t9 selection changed the active rime_ice schema");
        [brokenBridge clearComposition];
        std::vector<double> brokenLatMs;
        stBroken = typeAscii(brokenBridge, "nihao", brokenLatMs);
        check(stBroken != nil && stBroken.isComposing && contains(stBroken.candidates, @"你好"),
              "rime_ice stopped working after rejecting unusable t9 selection");
        [brokenBridge shutdown];
        gActiveBridge = nil;

        OPDRimeBridge *bridge = [[OPDRimeBridge alloc] initWithSharedDataDir:sharedDir
                                                                 userDataDir:userDir
                                                                      logDir:logDir];
        gActiveBridge = bridge;
        auto tStart = std::chrono::steady_clock::now();
        check([bridge start], "Rime bridge failed to start");
        check([bridge selectSchema:@"rime_ice"], "Failed to select rime_ice schema");
        double bootMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();

        std::vector<double> latMs;
        auto checkWord = [&](const std::string &pinyin, NSString *expected) {
            [bridge clearComposition];
            OPDRimeState *st = typeAscii(bridge, pinyin, latMs);
            check(st != nil && st.isComposing, "rime_ice input did not compose");
            check(st.candidates.count > 0, "rime_ice input produced no candidates");
            if (!contains(st.candidates, expected)) {
                std::cerr << "FAIL: expected candidate missing (count="
                          << st.candidates.count << ")" << std::endl;
                check(false, "expected candidate missing");
            }
        };

        checkWord("nihao", @"你好");
        checkWord("zhongguo", @"中国");
        checkWord("jintiantianqizhenhao", @"今天天气真好");
        checkWord("shijie", @"世界");
        checkWord("ceshi", @"测试");
        checkWord("pingguo", @"苹果");

        // Backspace editing: nihaox + BS -> 你好
        [bridge clearComposition];
        OPDRimeState *st = typeAscii(bridge, "nihaox", latMs);
        [bridge processKeyCode:0xff08 modifiers:0 state:&st]; // BackSpace
        check(st.candidates.count > 0 && [st.candidates[0] isEqualToString:@"你好"], "Backspace editing failed");

        // Page change
        OPDRimeState *stPage = nil;
        BOOL paged = [bridge changePage:NO state:&stPage];
        check(paged && stPage.pageNo == 1 && stPage.candidates.count > 0, "Page change failed");
        [bridge changePage:YES state:&stPage];
        check(stPage.pageNo == 0, "Page back failed");

        // Select candidate 0 -> atomic commit
        OPDRimeState *stCommit = nil;
        BOOL sel = [bridge selectCandidateOnCurrentPage:0 state:&stCommit];
        check(sel && [stCommit.commitText isEqualToString:@"你好"] && !stCommit.isComposing, "Candidate commit failed");

        // ASCII mode toggle
        [bridge setAsciiMode:YES];
        OPDRimeState *stAsc = nil;
        BOOL handled = [bridge processKeyCode:'a' modifiers:0 state:&stAsc];
        check(!handled || (stAsc && stAsc.isAsciiMode && !stAsc.isComposing), "ASCII mode failed");
        [bridge setAsciiMode:NO];
        [bridge clearComposition];

        BOOL assetsPresent = hasPackagedT9Assets(sharedDir);
        const char *requireEnv = std::getenv("OPD_REQUIRE_T9");
        BOOL requireT9 = requireEnv != nullptr && requireEnv[0] != '\0' && std::string(requireEnv) != "0";

        if (!assetsPresent && requireT9) {
            std::cerr << "FAIL: OPD_REQUIRE_T9=1 but packaged T9 assets are missing" << std::endl;
            [bridge shutdown];
            cleanupTempRoots();
            return 1;
        }

        BOOL t9Available = [bridge canUseT9];
        if (assetsPresent && !t9Available) {
            std::cerr << "FAIL: Packaged T9 assets are present but the genuine T9 probe failed" << std::endl;
            [bridge shutdown];
            cleanupTempRoots();
            return 1;
        }
        if (!assetsPresent && t9Available) {
            std::cerr << "FAIL: T9 capability reported available without packaged T9 assets" << std::endl;
            [bridge shutdown];
            cleanupTempRoots();
            return 1;
        }

        // Baseline fallback must work after capability probing, with or without T9.
        [bridge clearComposition];
        OPDRimeState *stFallback = typeAscii(bridge, "nihao", latMs);
        check(stFallback != nil && stFallback.isComposing && contains(stFallback.candidates, @"你好"),
              "rime_ice baseline fallback failed after T9 capability probe");

        if (assetsPresent) {
            OPDRimeState *stProbe = [bridge snapshotStateWithCommit:nil];
            check([stProbe.schemaID isEqualToString:@"rime_ice"],
                  "T9 capability probe did not return to rime_ice");

            check([bridge selectSchema:@"t9"], "Failed to select genuine t9 schema after probe");
            std::vector<double> t9LatMs;
            auto typeT9 = [&](const char *keys) {
                [bridge clearComposition];
                return typeAscii(bridge, std::string(keys), t9LatMs);
            };

            OPDRimeState *stT9 = typeT9("64426");
            check(stT9 != nil && stT9.isComposing && stT9.candidates.count > 0, "T9 64426 is not composing");
            check([stT9.schemaID isEqualToString:@"t9"], "Active schema is not t9");
            check([stT9.rawInput isEqualToString:@"64426"], "T9 raw input via get_input mismatch");
            check(contains(stT9.t9Alternatives, @"ni") && contains(stT9.t9Alternatives, @"mi"),
                  "T9 64426 alternatives must include ni and mi");
            check(stT9.t9FilterSyllable == nil, "T9 filter must be unset before selection");

            OPDRimeState *stNi = nil;
            check([bridge applyT9SyllableFilter:@"ni" state:&stNi], "Applying available ni filter failed");
            check(stNi != nil && [stNi.rawInput isEqualToString:@"ni426"], "ni filter did not preserve suffix 426");
            check([stNi.t9FilterSyllable isEqualToString:@"ni"], "ni filter selection was not recorded");
            check(contains(stNi.t9Alternatives, @"ni") && contains(stNi.t9Alternatives, @"mi"),
                  "T9 alternatives disappeared while filter was active");
            check(stNi.candidates.count > 0, "ni426 produced no candidates");

            OPDRimeState *stBad = nil;
            check(![bridge applyT9SyllableFilter:@"hao" state:&stBad],
                  "An unavailable syllable filter was accepted");
            check(stBad != nil && [stBad.rawInput isEqualToString:@"ni426"],
                  "Rejected syllable filter altered the composition");

            check([bridge applyT9SyllableFilter:@"mi" state:&stNi], "Switching to available mi filter failed");
            check([stNi.rawInput isEqualToString:@"mi426"], "mi filter did not preserve suffix 426");
            check([stNi.t9FilterSyllable isEqualToString:@"mi"], "mi filter selection was not recorded");
            check(stNi.candidates.count > 0, "mi426 produced no candidates");

            OPDRimeState *stUndo = nil;
            check([bridge processKeyCode:0xff08 modifiers:0 state:&stUndo],
                  "Backspace did not undo T9 syllable filter");
            check([stUndo.rawInput isEqualToString:@"64426"], "Filter undo did not restore 64426");
            check(stUndo.t9FilterSyllable == nil, "Filter remained active after undo");
            check(contains(stUndo.t9Alternatives, @"ni") && contains(stUndo.t9Alternatives, @"mi"),
                  "T9 alternatives were not restored after undo");

            check([bridge processKeyCode:0xff08 modifiers:0 state:&stUndo],
                  "Normal backspace after undo failed");
            check([stUndo.rawInput isEqualToString:@"6442"], "Second backspace did not delete a digit normally");

            // Appended digits must survive filter undo without replaying stale input.
            stT9 = typeT9("64426");
            check([bridge applyT9SyllableFilter:@"ni" state:&stT9], "ni filter failed before appending digits");
            check([bridge processKeyCode:'3' modifiers:0 state:&stT9], "Appending digit after filter failed");
            check([stT9.rawInput isEqualToString:@"ni4263"], "Appended digit did not extend filtered input");
            check([stT9.t9FilterSyllable isEqualToString:@"ni"], "Filter was lost after appending a digit");
            check([bridge processKeyCode:0xff08 modifiers:0 state:&stT9], "Filter undo with appended digit failed");
            check([stT9.rawInput isEqualToString:@"644263"], "Filter undo did not preserve appended digit");
            check(stT9.t9FilterSyllable == nil, "Filter remained active after appended-digit undo");

            // Full candidate commit must clear filter state and not resurrect digits.
            stT9 = typeT9("64426");
            check([bridge applyT9SyllableFilter:@"ni" state:&stT9], "ni filter failed before full commit");
            OPDRimeState *stFull = nil;
            check([bridge selectCandidateOnCurrentPage:0 state:&stFull], "T9 full candidate commit failed");
            check([stFull.commitText isEqualToString:@"你好"], "T9 full commit text mismatch");
            check(!stFull.isComposing, "T9 full commit left composing state");
            check([stFull.rawInput isEqualToString:@""], "T9 full commit left raw input");
            check(stFull.t9FilterSyllable == nil, "T9 filter survived full candidate commit");
            OPDRimeState *stAfterCommit = nil;
            [bridge processKeyCode:0xff08 modifiers:0 state:&stAfterCommit];
            check(![stAfterCommit.rawInput isEqualToString:@"64426"],
                  "Backspace after full commit replayed stale T9 digits");

            // Direct partial selection must not expose syllable alternatives for
            // the already-consumed numeric prefix.
            stT9 = typeT9("64426");
            check(stT9.t9FilterSyllable == nil, "Unfiltered T9 input unexpectedly has a filter");
            NSUInteger unfilteredPartialIndex = NSNotFound;
            for (NSUInteger i = 0; i < stT9.candidates.count; i++) {
                if (stT9.candidates[i].length == 1) {
                    unfilteredPartialIndex = i;
                    break;
                }
            }
            check(unfilteredPartialIndex != NSNotFound,
                  "No unfiltered single-character partial-commit candidate found");
            OPDRimeState *stUnfilteredPartial = nil;
            check([bridge selectCandidateOnCurrentPage:unfilteredPartialIndex state:&stUnfilteredPartial],
                  "Unfiltered T9 partial candidate commit failed");
            check(stUnfilteredPartial.isComposing, "Unfiltered T9 partial candidate ended composition");
            check(stUnfilteredPartial.commitText == nil,
                  "Unfiltered T9 partial candidate unexpectedly committed text");
            check([stUnfilteredPartial.rawInput isEqualToString:@"64426"],
                  "Unfiltered T9 partial commit changed raw input unexpectedly");
            check(stUnfilteredPartial.t9FilterSyllable == nil,
                  "Unfiltered T9 partial commit created a filter");
            check(stUnfilteredPartial.t9Alternatives == nil,
                  "Unfiltered T9 partial commit exposed stale syllable alternatives");
            OPDRimeState *stUnfilteredFilterAttempt = nil;
            check(![bridge applyT9SyllableFilter:@"ni" state:&stUnfilteredFilterAttempt],
                  "Unfiltered T9 partial commit accepted a stale syllable filter");
            check([stUnfilteredFilterAttempt.rawInput isEqualToString:@"64426"] &&
                  [stUnfilteredFilterAttempt.preedit isEqualToString:stUnfilteredPartial.preedit],
                  "Rejected stale syllable filter changed the partial composition");

            // Partial candidate commit: Rime keeps raw input but commits a leading
            // character into preedit. Filter undo must not replay old digits.
            stT9 = typeT9("64426");
            check([bridge applyT9SyllableFilter:@"ni" state:&stT9], "ni filter failed before partial commit");
            NSUInteger partialIndex = NSNotFound;
            for (NSUInteger i = 0; i < stT9.candidates.count; i++) {
                if (stT9.candidates[i].length == 1) {
                    partialIndex = i;
                    break;
                }
            }
            check(partialIndex != NSNotFound, "No single-character partial-commit candidate found");
            OPDRimeState *stPartial = nil;
            check([bridge selectCandidateOnCurrentPage:partialIndex state:&stPartial],
                  "T9 partial candidate commit failed");
            check(stPartial.isComposing, "T9 partial candidate ended composition");
            check(stPartial.commitText == nil, "T9 partial candidate unexpectedly committed text");
            check([stPartial.rawInput isEqualToString:@"ni426"], "T9 partial commit raw input mismatch");
            check(stPartial.t9FilterSyllable == nil, "T9 filter survived partial candidate commit");
            check(stPartial.t9Alternatives == nil, "T9 alternatives survived partial candidate commit");
            OPDRimeState *stPartialBack = nil;
            check([bridge processKeyCode:0xff08 modifiers:0 state:&stPartialBack],
                  "Backspace after partial commit failed");
            check([stPartialBack.rawInput isEqualToString:@"ni426"],
                  "Backspace after partial commit did not use normal Rime revert");
            check(![stPartialBack.rawInput isEqualToString:@"64426"],
                  "Backspace after partial commit replayed stale digits");
            check(stPartialBack.t9FilterSyllable == nil, "Filter reappeared after partial-commit backspace");

            // Schema change, clear, and re-entry must not retain stale T9 state.
            stT9 = typeT9("64426");
            check([bridge applyT9SyllableFilter:@"ni" state:&stT9], "ni filter failed before schema change");
            check([bridge selectSchema:@"rime_ice"], "Failed to switch back to rime_ice");
            OPDRimeState *stSchema = [bridge snapshotStateWithCommit:nil];
            check([stSchema.schemaID isEqualToString:@"rime_ice"], "Schema change did not activate rime_ice");
            check(stSchema.t9FilterSyllable == nil && stSchema.t9Alternatives == nil,
                  "T9 state survived schema change");
            check([stSchema.rawInput isEqualToString:@""], "Schema change retained raw composition");
            check([bridge selectSchema:@"t9"], "Failed to re-enter t9 after schema change");
            stSchema = [bridge snapshotStateWithCommit:nil];
            check(stSchema.t9FilterSyllable == nil && stSchema.rawInput.length == 0,
                  "Stale T9 filter or raw input reappeared after re-entry");

            stT9 = typeT9("64426");
            check([bridge applyT9SyllableFilter:@"ni" state:&stT9], "ni filter failed before clear");
            [bridge clearComposition];
            stT9 = [bridge snapshotStateWithCommit:nil];
            check(stT9.rawInput.length == 0 && stT9.t9FilterSyllable == nil && stT9.t9Alternatives == nil,
                  "clearComposition did not reset T9 filter state");

            check([bridge selectSchema:@"rime_ice"], "Failed to restore rime_ice after T9 tests");
            checkWord("nihao", @"你好");
            checkWord("zhongguo", @"中国");
        }

        std::sort(latMs.begin(), latMs.end());
        double p50 = latMs[latMs.size() / 2];
        double p95 = latMs[(size_t)(latMs.size() * 0.95)];
        check(p95 < 25.0, "P95 latency too high");

        [bridge shutdown];
        gActiveBridge = nil;
        if (assetsPresent) {
            std::cout << "PASS: kbd_rime_host_test (baseline + T9 filters/undo/commits/schema/clear, boot="
                      << (int)bootMs << "ms, p50=" << p50 << "ms, p95=" << p95 << "ms)" << std::endl;
        } else {
            std::cout << "PASS: kbd_rime_host_test (baseline rime_ice; T9 skipped: assets absent, boot="
                      << (int)bootMs << "ms, p50=" << p50 << "ms, p95=" << p95 << "ms)" << std::endl;
        }
        cleanupTempRoots();
    }
    return 0;
}
