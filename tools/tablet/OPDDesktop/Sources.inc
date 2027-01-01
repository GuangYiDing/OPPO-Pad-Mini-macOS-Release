// SPDX-License-Identifier: BSD-2-Clause
// TIS is used only on the Aqua main thread. Keep owned CF objects alive
// throughout enumeration and copy the display name before releasing them.
static int sourceCode(TISInputSourceRef src) {
    NSString *sid = (__bridge NSString *)TISGetInputSourceProperty(src, kTISPropertyInputSourceID);
    return sourceForID(sid.UTF8String ?: "");
}
static int currentSource(NSString **name) {
    TISInputSourceRef src = TISCopyCurrentKeyboardInputSource();
    if (!src) {
        *name = @"输入法未知";
        return 0;
    }
    int key = sourceCode(src);
    NSString *title = (__bridge NSString *)TISGetInputSourceProperty(src, kTISPropertyLocalizedName);
    *name = key == kPinyin ? @"简体拼音" : key == kABC ? @"ABC" : title.length ? [title copy] : @"其他输入法";
    CFRelease(src);
    return key;
}

struct SourceList {
    bool pinyin = false, abc = false;
    int count = 0;
};
static SourceList inspectOrSelectSource(int target = 0) {
    SourceList result;
    NSDictionary *filter = @{
        (__bridge NSString *)kTISPropertyInputSourceCategory : (__bridge NSString *)kTISCategoryKeyboardInputSource,
        (__bridge NSString *)kTISPropertyInputSourceIsEnabled : @YES,
        (__bridge NSString *)kTISPropertyInputSourceIsSelectCapable : @YES
    };
    CFArrayRef list = TISCreateInputSourceList((__bridge CFDictionaryRef)filter, false);
    if (list) {
        for (id item in (__bridge NSArray *)list) {
            auto src = (__bridge TISInputSourceRef)item;
            int key = sourceCode(src);
            result.pinyin |= key == kPinyin;
            result.abc |= key == kABC;
            ++result.count;
            if (target && target == key) {
                // noErr is not evidence of a successful change. The UI reads
                // back the active keyboard source independently.
                TISSelectInputSource(src);
                break;
            }
        }
        CFRelease(list);
    }
    return result;
}
static int reportSources() {
    NSString *unused;
    int key = currentSource(&unused);
    auto list = inspectOrSelectSource();
    printf("pinyin=%d abc=%d selectable=%d current=%s\n", list.pinyin, list.abc, list.count,
           key == kABC ? "ABC" : key == kPinyin ? "Pinyin" : "other");
    return list.pinyin && list.abc ? 0 : 4;
}
