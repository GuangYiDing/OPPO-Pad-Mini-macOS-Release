// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS: clang -Wall -Wextra -Werror tests/opd_sleepd_media_test.c -framework CoreFoundation -framework IOKit -o /tmp/sleepd_media_test
// CoreMedia assertion observed on OPD2515 during silent AVPlayer playback.
// Exercise the daemon implementation without invoking its power-management loop.
#define main sleepd_main
#include "../tools/tablet/opd-sleepd/opd-sleepd.c"
#undef main
#include <assert.h>
int main(void) {
    assert(mediaPlaying(CFSTR("PreventUserIdleDisplaySleep"), CFSTR("com.apple.coremedia.iq.ca.client-1")));
    assert(!mediaPlaying(CFSTR("PreventUserIdleDisplaySleep"), CFSTR("caffeinate command-line tool")));
    assert(!mediaPlaying(CFSTR("InternalPreventDisplaySleep"), CFSTR("com.apple.powermanagement.delayDisplayOff")));
    assert(!mediaPlaying(CFSTR("UserIsActive"), CFSTR("com.apple.coremedia.iq.ca.client-1")));
    assert(!mediaPlaying(CFSTR("PreventUserIdleDisplaySleep"),NULL));
    assert(!mediaPlaying(CFSTR("PreventUserIdleDisplaySleep"),CFSTR("unrelated.com.apple.coremedia.iq.ca.client-1")));
    assert(!mediaPlaying(NULL, CFSTR("com.apple.coremedia.iq.ca.client-1")));
    assert(mediaPlaying(CFSTR("NoDisplaySleepAssertion"), CFSTR("com.apple.coremedia.iq.ca.client-23")));
    return 0;
}
