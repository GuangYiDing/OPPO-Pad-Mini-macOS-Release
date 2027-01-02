// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C++ bridge wrapping librime (Rime 1.18+) for OPDInputMethod.app (Phase 1 A1).

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface OPDRimeState : NSObject
@property (nonatomic, assign) BOOL isComposing;
@property (nonatomic, assign) BOOL isAsciiMode;
@property (nonatomic, copy) NSString *schemaID;
@property (nonatomic, copy) NSString *preedit;
@property (nonatomic, copy) NSString *rawInput;
@property (nonatomic, assign) NSInteger caretIndex;
@property (nonatomic, copy) NSArray<NSString *> *candidates;
@property (nonatomic, assign) NSInteger highlightedIndex;
@property (nonatomic, assign) NSInteger pageNo;
@property (nonatomic, assign) BOOL isLastPage;
@property (nonatomic, copy, nullable) NSString *commitText;
// Present only for the active t9 schema when real pinyin syllables match the
// longest numeric prefix (or the current leading syllable filter).
@property (nonatomic, copy, nullable) NSArray<NSString *> *t9Alternatives;
// Leading syllable filter currently applied to the raw T9 composition, if any.
@property (nonatomic, copy, nullable) NSString *t9FilterSyllable;
@end

@interface OPDRimeBridge : NSObject
- (instancetype)initWithSharedDataDir:(NSString *)sharedDir
                          userDataDir:(NSString *)userDir
                               logDir:(NSString *)logDir;
- (BOOL)start;
- (void)shutdown;
- (BOOL)selectSchema:(NSString *)schemaID;
// Probes genuine T9 (validated active schema, compiled prism/assets, and real
// speller readiness) without committing text, then restores validated rime_ice.
// A completed probe is cached. If a probe is needed while composing, returns NO
// without probing or caching.
- (BOOL)canUseT9;
- (BOOL)processKeyCode:(int)keyCode modifiers:(int)modifiers state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)selectCandidateOnCurrentPage:(NSUInteger)index state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)changePage:(BOOL)backward state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)commitComposition:(OPDRimeState * _Nullable * _Nullable)outState;
- (void)clearComposition;
// Applies only a syllable in the current state's t9Alternatives, replacing the
// matched numeric prefix while preserving the live numeric suffix.
- (BOOL)applyT9SyllableFilter:(NSString *)syllable state:(OPDRimeState * _Nullable * _Nullable)outState;
// Undoes the active leading syllable filter to its T9 digits, preserving digits
// appended after the filter. processKeyCode handles Backspace before normal deletion.
- (BOOL)undoT9SyllableFilterWithState:(OPDRimeState * _Nullable * _Nullable)outState;
- (void)setAsciiMode:(BOOL)ascii;
- (OPDRimeState *)snapshotStateWithCommit:(nullable NSString *)commit;
@end

NS_ASSUME_NONNULL_END
