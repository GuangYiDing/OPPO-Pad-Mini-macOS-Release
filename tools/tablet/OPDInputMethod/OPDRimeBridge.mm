// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C++ bridge wrapping librime C API (rime_api.h) for OPDInputMethod.app.

#import "OPDRimeBridge.h"
#include <rime_api.h>
#include <algorithm>
#include <string>

static NSString * const kOPDRimeIceSchemaID = @"rime_ice";
static NSString * const kOPDT9SchemaID = @"t9";
static const int kOPDRimeBackSpaceKeyCode = 0xff08;

static bool OPDIsAllASCIIDigits(const std::string &value) {
    for (unsigned char ch : value) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

static bool OPDIsASCIISyllable(const std::string &value) {
    if (value.empty()) return false;
    for (unsigned char ch : value) {
        if (ch < 'a' || ch > 'z') return false;
    }
    return true;
}

static char OPDT9DigitForLetter(char ch) {
    if (ch >= 'A' && ch <= 'Z') {
        ch = (char)(ch - 'A' + 'a');
    }
    if (ch < 'a' || ch > 'z') return 0;
    static const char kLetterToDigit[] = "22233344455566677778889999";
    return kLetterToDigit[ch - 'a'];
}

static std::string OPDT9CodeForSyllable(const std::string &syllable) {
    std::string code;
    code.reserve(syllable.size());
    for (char ch : syllable) {
        char digit = OPDT9DigitForLetter(ch);
        if (digit == 0) return std::string();
        code.push_back(digit);
    }
    return code;
}

@implementation OPDRimeState
- (instancetype)init {
    self = [super init];
    if (self) {
        _schemaID = @"";
        _preedit = @"";
        _rawInput = @"";
        _candidates = @[];
        _isLastPage = YES;
    }
    return self;
}
@end

@interface OPDRimeBridge ()
- (BOOL)t9AssetsPresent;
@end

@implementation OPDRimeBridge {
    NSString *_sharedDir;
    NSString *_userDir;
    NSString *_logDir;
    RimeApi *_api;
    RimeSessionId _session;
    BOOL _started;
    NSArray<NSString *> *_t9Syllables;
    NSString *_t9FilterSyllable;
    BOOL _t9ProbeAttempted;
    BOOL _t9ProbeSucceeded;
}

- (instancetype)initWithSharedDataDir:(NSString *)sharedDir
                          userDataDir:(NSString *)userDir
                               logDir:(NSString *)logDir {
    self = [super init];
    if (self) {
        _sharedDir = [sharedDir copy];
        _userDir = [userDir copy];
        _logDir = [logDir copy];
        _api = rime_get_api();
        _session = 0;
        _started = NO;
        _t9Syllables = @[];
        _t9FilterSyllable = nil;
        _t9ProbeAttempted = NO;
        _t9ProbeSucceeded = NO;
    }
    return self;
}

- (void)dealloc {
    [self shutdown];
}

- (void)loadT9Syllables {
    NSString *path = [_sharedDir stringByAppendingPathComponent:@"t9_syllables.txt"];
    NSString *contents = [NSString stringWithContentsOfFile:path
                                                  encoding:NSASCIIStringEncoding
                                                     error:nil];
    if (contents.length == 0) {
        _t9Syllables = @[];
        return;
    }
    NSMutableSet<NSString *> *unique = [NSMutableSet set];
    NSCharacterSet *newlines = [NSCharacterSet newlineCharacterSet];
    NSCharacterSet *whitespace = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    for (NSString *line in [contents componentsSeparatedByCharactersInSet:newlines]) {
        NSString *trimmed = [line stringByTrimmingCharactersInSet:whitespace];
        const char *utf8 = trimmed.UTF8String;
        if (!utf8 || !OPDIsASCIISyllable(std::string(utf8))) continue;
        [unique addObject:trimmed];
    }
    _t9Syllables = [[unique allObjects] sortedArrayUsingSelector:@selector(compare:)];
}

- (BOOL)start {
    if (_started) return YES;
    if (!_api) return NO;

    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:_userDir withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:_logDir withIntermediateDirectories:YES attributes:nil error:nil];

    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = _sharedDir.fileSystemRepresentation;
    traits.user_data_dir = _userDir.fileSystemRepresentation;
    traits.log_dir = _logDir.fileSystemRepresentation;
    traits.distribution_name = "OPDInputMethod";
    traits.distribution_code_name = "OPDRime";
    traits.distribution_version = "1.0";
    traits.app_name = "rime.opd";
    NSString *pluginDir = [[_sharedDir stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"Frameworks/rime-plugins"];
    if ([fm fileExistsAtPath:pluginDir]) {
        traits.modules = nullptr;
        traits.user_data_dir = _userDir.fileSystemRepresentation;
        // Rime searches shared_data_dir / prebuilt / plugins if configured via env or rime-plugins
        setenv("RIME_PLUGINS_DIR", pluginDir.fileSystemRepresentation, 1);
    }

    _api->setup(&traits);
    _api->initialize(&traits);
    _api->start_maintenance(false);
    _api->join_maintenance_thread();

    _session = _api->create_session();
    if (_session == 0) {
        _api->finalize();
        return NO;
    }
    _t9FilterSyllable = nil;
    _t9ProbeAttempted = NO;
    _t9ProbeSucceeded = NO;
    [self loadT9Syllables];
    _started = YES;
    return YES;
}

- (void)shutdown {
    if (!_started || !_api) return;
    if (_session != 0) {
        _api->destroy_session(_session);
        _session = 0;
    }
    _api->finalize();
    _started = NO;
    _t9FilterSyllable = nil;
    _t9ProbeAttempted = NO;
    _t9ProbeSucceeded = NO;
    _t9Syllables = @[];
}

- (NSString *)currentSchemaID {
    if (!_started || !_api || _session == 0) return @"";
    char schemaID[256] = {0};
    if (!_api->get_current_schema(_session, schemaID, sizeof(schemaID))) return @"";
    return [NSString stringWithUTF8String:schemaID] ?: @"";
}

- (NSString *)currentRawInput {
    if (!_started || !_api || _session == 0) return @"";
    const char *input = _api->get_input(_session);
    if (!input) return @"";
    return [NSString stringWithUTF8String:input] ?: @"";
}

- (NSString *)currentPreedit {
    if (!_started || !_api || _session == 0) return @"";
    RIME_STRUCT(RimeContext, ctx);
    NSString *preedit = @"";
    if (_api->get_context(_session, &ctx)) {
        if (ctx.composition.length > 0 && ctx.composition.preedit) {
            preedit = [NSString stringWithUTF8String:ctx.composition.preedit] ?: @"";
        }
    }
    _api->free_context(&ctx);
    return preedit;
}

- (BOOL)selectSchema:(NSString *)schemaID {
    if (!_started || !_api || _session == 0 || schemaID.length == 0) return NO;
    if ([schemaID isEqualToString:kOPDT9SchemaID]) {
        // Direct selection must obey the same asset and speller gate as the
        // capability probe. canUseT9 uses selectAndValidateSchema internally,
        // so this check does not recurse through selectSchema.
        if (![self t9AssetsPresent] || ![self canUseT9]) return NO;
    }
    if (_t9FilterSyllable.length > 0) {
        _t9FilterSyllable = nil;
        _api->clear_composition(_session);
    }
    Bool selected = _api->select_schema(_session, schemaID.UTF8String);
    if (!selected) return NO;
    // select_schema may report success for a missing schema; require the active ID.
    return [[self currentSchemaID] isEqualToString:schemaID];
}

- (BOOL)t9FilterIsPendingWithRawInput:(NSString *)raw preedit:(NSString *)preedit {
    if (_t9FilterSyllable.length == 0) return NO;
    if (![[self currentSchemaID] isEqualToString:kOPDT9SchemaID]) return NO;
    if (![raw hasPrefix:_t9FilterSyllable]) return NO;
    NSString *suffix = [raw substringFromIndex:_t9FilterSyllable.length];
    if (!OPDIsAllASCIIDigits(std::string(suffix.UTF8String ?: ""))) return NO;
    // A partial candidate commit replaces the leading spelling in preedit.
    if (preedit.length > 0 && ![preedit hasPrefix:_t9FilterSyllable]) return NO;
    return YES;
}

- (void)synchronizeT9FilterWithRawInput:(NSString *)raw preedit:(NSString *)preedit {
    if (_t9FilterSyllable.length == 0) return;
    if (![self t9FilterIsPendingWithRawInput:raw preedit:preedit]) {
        _t9FilterSyllable = nil;
    }
}

- (void)synchronizeT9FilterWithCurrentContext {
    if (_t9FilterSyllable.length == 0) return;
    [self synchronizeT9FilterWithRawInput:[self currentRawInput] preedit:[self currentPreedit]];
}

- (nullable NSArray<NSString *> *)t9AlternativesForRawInput:(NSString *)raw preedit:(NSString *)preedit {
    if (_t9Syllables.count == 0) return nil;
    if (![[self currentSchemaID] isEqualToString:kOPDT9SchemaID]) return nil;
    std::string rawString(raw.UTF8String ?: "");
    if (!rawString.empty() && OPDIsAllASCIIDigits(rawString)) {
        // Rime can keep numeric raw input after a partial candidate selection
        // while preedit already contains the committed text. Do not offer
        // prefix filters against that stale numeric input.
        NSString *normalizedPreedit =
            [[preedit componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
                componentsJoinedByString:@""];
        if (normalizedPreedit.length == 0 || ![normalizedPreedit isEqualToString:raw]) return nil;
        for (size_t length = rawString.size(); length > 0; --length) {
            std::string prefix = rawString.substr(0, length);
            NSMutableArray<NSString *> *matches = [NSMutableArray array];
            for (NSString *syllable in _t9Syllables) {
                std::string code = OPDT9CodeForSyllable(std::string(syllable.UTF8String ?: ""));
                if (code == prefix) [matches addObject:syllable];
            }
            if (matches.count > 0) return matches;
        }
        return nil;
    }
    if (_t9FilterSyllable.length > 0 && [self t9FilterIsPendingWithRawInput:raw preedit:preedit]) {
        std::string code = OPDT9CodeForSyllable(std::string(_t9FilterSyllable.UTF8String ?: ""));
        if (code.empty()) return nil;
        NSMutableArray<NSString *> *matches = [NSMutableArray array];
        for (NSString *syllable in _t9Syllables) {
            if (OPDT9CodeForSyllable(std::string(syllable.UTF8String ?: "")) == code) {
                [matches addObject:syllable];
            }
        }
        return matches.count > 0 ? matches : nil;
    }
    return nil;
}

- (BOOL)fileExistsNonEmptyAtPath:(NSString *)path {
    if (path.length == 0) return NO;
    BOOL isDirectory = NO;
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm fileExistsAtPath:path isDirectory:&isDirectory] || isDirectory) return NO;
    NSDictionary<NSFileAttributeKey, id> *attributes = [fm attributesOfItemAtPath:path error:nil];
    NSNumber *size = attributes[NSFileSize];
    return size.unsignedLongLongValue > 0;
}

- (BOOL)hasBuildAssetNamed:(NSString *)name {
    for (NSString *base in @[_userDir, _sharedDir]) {
        NSString *path = [[base stringByAppendingPathComponent:@"build"] stringByAppendingPathComponent:name];
        if ([self fileExistsNonEmptyAtPath:path]) return YES;
    }
    return NO;
}

- (BOOL)t9AssetsPresent {
    if (_t9Syllables.count == 0) return NO;
    if (![self fileExistsNonEmptyAtPath:[_sharedDir stringByAppendingPathComponent:@"t9.schema.yaml"]]) return NO;
    if (![self fileExistsNonEmptyAtPath:[_sharedDir stringByAppendingPathComponent:@"t9_syllables.txt"]]) return NO;
    if (![self hasBuildAssetNamed:@"t9.schema.yaml"]) return NO;
    if (![self hasBuildAssetNamed:@"t9.prism.bin"]) return NO;
    if (![self hasBuildAssetNamed:@"rime_ice.table.bin"]) return NO;
    return YES;
}

- (BOOL)selectAndValidateSchema:(NSString *)schemaID {
    if (!_started || !_api || _session == 0 || schemaID.length == 0) return NO;
    _api->clear_composition(_session);
    if (!_api->select_schema(_session, schemaID.UTF8String)) return NO;
    return [[self currentSchemaID] isEqualToString:schemaID];
}

- (BOOL)probeSpellerWithKeys:(NSString *)keys {
    if (!_started || !_api || _session == 0 || keys.length == 0) return NO;
    _api->clear_composition(_session);
    BOOL handledAll = YES;
    for (NSUInteger i = 0; i < keys.length; i++) {
        unichar ch = [keys characterAtIndex:i];
        if (ch > 0x7f || !_api->process_key(_session, (int)ch, 0)) {
            handledAll = NO;
            break;
        }
    }
    NSString *actualInput = [self currentRawInput];
    RIME_STRUCT(RimeStatus, status);
    BOOL composing = NO;
    if (_api->get_status(_session, &status)) {
        composing = status.is_composing ? YES : NO;
    }
    _api->free_status(&status);
    BOOL hasCandidates = NO;
    RIME_STRUCT(RimeContext, ctx);
    if (_api->get_context(_session, &ctx)) {
        hasCandidates = ctx.menu.num_candidates > 0;
    }
    _api->free_context(&ctx);
    RIME_STRUCT(RimeCommit, commit);
    BOOL gotCommit = _api->get_commit(_session, &commit);
    if (gotCommit) _api->free_commit(&commit);
    _api->clear_composition(_session);
    return handledAll && composing && hasCandidates && [actualInput isEqualToString:keys] && !gotCommit;
}

- (BOOL)spellerIsReadyForT9 {
    NSUInteger limit = std::min<NSUInteger>(_t9Syllables.count, 12);
    for (NSUInteger i = 0; i < limit; i++) {
        std::string code = OPDT9CodeForSyllable(std::string(_t9Syllables[i].UTF8String ?: ""));
        if (code.empty()) continue;
        NSString *keys = [NSString stringWithUTF8String:code.c_str()];
        if (keys.length > 0 && [self probeSpellerWithKeys:keys]) return YES;
    }
    return NO;
}

- (BOOL)spellerIsReadyForRimeIce {
    NSUInteger limit = std::min<NSUInteger>(_t9Syllables.count, 12);
    for (NSUInteger i = 0; i < limit; i++) {
        if ([self probeSpellerWithKeys:_t9Syllables[i]]) return YES;
    }
    return NO;
}

- (BOOL)canUseT9 {
    if (!_started || !_api || _session == 0) return NO;
    if (_t9ProbeAttempted) return _t9ProbeSucceeded;
    if (![self t9AssetsPresent]) {
        _t9ProbeAttempted = YES;
        _t9ProbeSucceeded = NO;
        return NO;
    }

    RIME_STRUCT(RimeStatus, status);
    BOOL composing = NO;
    if (_api->get_status(_session, &status)) {
        composing = status.is_composing ? YES : NO;
    }
    _api->free_status(&status);
    if (composing) return NO;

    BOOL t9Ready = NO;
    if ([self selectAndValidateSchema:kOPDT9SchemaID]) {
        t9Ready = [self spellerIsReadyForT9];
    }
    BOOL rimeReady = [self selectAndValidateSchema:kOPDRimeIceSchemaID];
    if (rimeReady) {
        rimeReady = [self spellerIsReadyForRimeIce];
    }
    _api->clear_composition(_session);
    _t9FilterSyllable = nil;
    _t9ProbeAttempted = YES;
    _t9ProbeSucceeded = (t9Ready && rimeReady);
    return _t9ProbeSucceeded;
}

- (BOOL)replayInput:(NSString *)input {
    if (!_started || !_api || _session == 0) return NO;
    _api->clear_composition(_session);
    for (NSUInteger i = 0; i < input.length; i++) {
        unichar ch = [input characterAtIndex:i];
        if (ch > 0x7f || !_api->process_key(_session, (int)ch, 0)) return NO;
    }
    RIME_STRUCT(RimeCommit, commit);
    if (_api->get_commit(_session, &commit)) {
        _api->free_commit(&commit);
        return NO;
    }
    return YES;
}

- (BOOL)replaceCompositionWithString:(NSString *)newInput {
    NSString *oldInput = [self currentRawInput];
    if (![self replayInput:newInput]) {
        (void)[self replayInput:oldInput];
        return NO;
    }
    if (![[self currentRawInput] isEqualToString:newInput]) {
        (void)[self replayInput:oldInput];
        return NO;
    }
    return YES;
}

- (BOOL)applyT9SyllableFilter:(NSString *)syllable state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0 || syllable.length == 0) {
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }
    if (![[self currentSchemaID] isEqualToString:kOPDT9SchemaID]) {
        _t9FilterSyllable = nil;
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }

    NSString *raw = [self currentRawInput];
    NSString *preedit = [self currentPreedit];
    [self synchronizeT9FilterWithRawInput:raw preedit:preedit];
    NSArray<NSString *> *alternatives = [self t9AlternativesForRawInput:raw preedit:preedit];
    if (!alternatives || ![alternatives containsObject:syllable]) {
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }

    NSString *suffix = nil;
    if (_t9FilterSyllable.length > 0) {
        if (![raw hasPrefix:_t9FilterSyllable]) {
            _t9FilterSyllable = nil;
            if (outState) *outState = [self snapshotStateWithCommit:nil];
            return NO;
        }
        suffix = [raw substringFromIndex:_t9FilterSyllable.length];
    } else {
        if (raw.length == 0 || !OPDIsAllASCIIDigits(std::string(raw.UTF8String ?: ""))) {
            if (outState) *outState = [self snapshotStateWithCommit:nil];
            return NO;
        }
        std::string code = OPDT9CodeForSyllable(std::string(syllable.UTF8String ?: ""));
        NSString *codeString = code.empty() ? @"" : [NSString stringWithUTF8String:code.c_str()];
        if (codeString.length == 0 || raw.length < codeString.length ||
            ![[raw substringToIndex:codeString.length] isEqualToString:codeString]) {
            if (outState) *outState = [self snapshotStateWithCommit:nil];
            return NO;
        }
        suffix = [raw substringFromIndex:codeString.length];
    }
    if (!OPDIsAllASCIIDigits(std::string(suffix.UTF8String ?: ""))) {
        _t9FilterSyllable = nil;
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }

    NSString *newInput = [syllable stringByAppendingString:suffix];
    if (![newInput isEqualToString:raw]) {
        if (![self replaceCompositionWithString:newInput]) {
            [self synchronizeT9FilterWithCurrentContext];
            if (outState) *outState = [self snapshotStateWithCommit:nil];
            return NO;
        }
    }
    _t9FilterSyllable = [syllable copy];
    if (outState) *outState = [self snapshotStateWithCommit:nil];
    return YES;
}

- (BOOL)undoT9SyllableFilterWithState:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0 ||
        ![[self currentSchemaID] isEqualToString:kOPDT9SchemaID]) {
        _t9FilterSyllable = nil;
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }

    NSString *raw = [self currentRawInput];
    NSString *preedit = [self currentPreedit];
    [self synchronizeT9FilterWithRawInput:raw preedit:preedit];
    if (_t9FilterSyllable.length == 0) {
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }

    std::string code = OPDT9CodeForSyllable(std::string(_t9FilterSyllable.UTF8String ?: ""));
    if (code.empty()) {
        _t9FilterSyllable = nil;
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }
    NSString *suffix = [raw substringFromIndex:_t9FilterSyllable.length];
    if (!OPDIsAllASCIIDigits(std::string(suffix.UTF8String ?: ""))) {
        _t9FilterSyllable = nil;
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }
    NSString *digits = [[NSString stringWithUTF8String:code.c_str()] stringByAppendingString:suffix];
    if (![self replaceCompositionWithString:digits]) {
        [self synchronizeT9FilterWithCurrentContext];
        if (outState) *outState = [self snapshotStateWithCommit:nil];
        return NO;
    }
    _t9FilterSyllable = nil;
    if (outState) *outState = [self snapshotStateWithCommit:nil];
    return YES;
}

- (nullable NSString *)consumeCommitText {
    if (!_api || _session == 0) return nil;
    RIME_STRUCT(RimeCommit, commit);
    NSString *result = nil;
    if (_api->get_commit(_session, &commit) && commit.text) {
        result = [NSString stringWithUTF8String:commit.text];
    }
    _api->free_commit(&commit);
    return result;
}

- (OPDRimeState *)snapshotStateWithCommit:(nullable NSString *)commit {
    OPDRimeState *st = [[OPDRimeState alloc] init];
    st.commitText = commit;
    if (!_started || !_api || _session == 0) return st;

    NSString *schemaID = [self currentSchemaID];
    st.schemaID = schemaID;

    RIME_STRUCT(RimeStatus, status);
    if (_api->get_status(_session, &status)) {
        st.isComposing = status.is_composing ? YES : NO;
        st.isAsciiMode = status.is_ascii_mode ? YES : NO;
    }
    _api->free_status(&status);

    const char *raw = _api->get_input(_session);
    if (raw) st.rawInput = [NSString stringWithUTF8String:raw] ?: @"";

    RIME_STRUCT(RimeContext, ctx);
    if (_api->get_context(_session, &ctx)) {
        if (ctx.composition.length > 0 && ctx.composition.preedit) {
            st.preedit = [NSString stringWithUTF8String:ctx.composition.preedit] ?: @"";
            st.caretIndex = ctx.composition.cursor_pos;
        }
        st.pageNo = ctx.menu.page_no;
        st.isLastPage = ctx.menu.is_last_page ? YES : NO;
        st.highlightedIndex = ctx.menu.highlighted_candidate_index;
        NSMutableArray<NSString *> *arr = [NSMutableArray arrayWithCapacity:(NSUInteger)ctx.menu.num_candidates];
        for (int i = 0; i < ctx.menu.num_candidates; i++) {
            const char *txt = ctx.menu.candidates[i].text;
            if (txt) {
                NSString *s = [NSString stringWithUTF8String:txt];
                if (s) [arr addObject:s];
            }
        }
        st.candidates = arr;
    }
    _api->free_context(&ctx);

    if ([schemaID isEqualToString:kOPDT9SchemaID]) {
        [self synchronizeT9FilterWithRawInput:st.rawInput preedit:st.preedit];
        st.t9FilterSyllable = _t9FilterSyllable;
        st.t9Alternatives = [self t9AlternativesForRawInput:st.rawInput preedit:st.preedit];
    } else {
        _t9FilterSyllable = nil;
    }
    return st;
}

- (BOOL)processKeyCode:(int)keyCode modifiers:(int)modifiers state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    if (keyCode == kOPDRimeBackSpaceKeyCode && modifiers == 0 && _t9FilterSyllable.length > 0) {
        [self synchronizeT9FilterWithCurrentContext];
        if (_t9FilterSyllable.length > 0) {
            OPDRimeState *undoState = nil;
            if ([self undoT9SyllableFilterWithState:&undoState]) {
                if (outState) *outState = undoState;
                return YES;
            }
            _t9FilterSyllable = nil;
        }
    }

    Bool handled = _api->process_key(_session, keyCode, modifiers);
    NSString *commit = [self consumeCommitText];
    [self synchronizeT9FilterWithCurrentContext];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return handled ? YES : NO;
}

- (BOOL)selectCandidateOnCurrentPage:(NSUInteger)index state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->select_candidate_on_current_page(_session, (size_t)index);
    NSString *commit = [self consumeCommitText];
    [self synchronizeT9FilterWithCurrentContext];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (BOOL)changePage:(BOOL)backward state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->change_page(_session, backward ? True : False);
    NSString *commit = [self consumeCommitText];
    [self synchronizeT9FilterWithCurrentContext];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (BOOL)commitComposition:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->commit_composition(_session);
    NSString *commit = [self consumeCommitText];
    [self synchronizeT9FilterWithCurrentContext];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (void)clearComposition {
    if (!_started || !_api || _session == 0) return;
    _t9FilterSyllable = nil;
    _api->clear_composition(_session);
}

- (void)setAsciiMode:(BOOL)ascii {
    if (!_started || !_api || _session == 0) return;
    _api->set_option(_session, "ascii_mode", ascii ? True : False);
    [self synchronizeT9FilterWithCurrentContext];
}

@end
