// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../tools/tablet/OPDDesktop/Policy.h"
#include <cassert>
#include <cstdio>
#include <string>
using namespace opd_desktop;

int main() {
    using P = PowerPolicy;
    const std::string off = "mode=0 host=0 vbus=0 vbus_ma=500 idle_s=600 ";
    const std::string cable = "partner=CABLE+UFP con=0 vbus_mv=";
    const std::string wait = off + "partner=NONE con=0";
    const std::string source = "mode=1 partner=DFP con=1";
    for (const auto &invalid : {"", "-1", "0x0", "5v", "800", "5000", "4294967296", "35 vbus_mv=0"}) {
        assert(P{}.step(off + cable + invalid, true, false, false) == P::None);
    }
    for (const auto &bad :
         {"mode=0 host=0 vbus=0 vbus_ma=500 idle_s=0 ", "mode=0 host=0 vbus=0 vbus_ma=500 ",
          "mode=0 host=0 vbus=0 vbus_ma=900 idle_s=600 ", "mode=2 host=0 vbus=0 vbus_ma=500 idle_s=600 ",
          "mode=0 host=1 vbus=0 vbus_ma=500 idle_s=600 "}) {
        assert(P{}.step(bad + cable + "35", true, false, false) == P::None);
    }
    P p;
    assert(p.step(wait, false, false, false) == P::None);
    assert(p.step(wait, true, false, false) == P::Standby);
    assert(p.step(wait, true, false, false) == P::None);
    assert(p.step(off + cable + "35", true, true, false) == P::None);
    assert(p.step(off + cable + "35", true, false, false) == P::Late);
    assert(p.step(off + cable + "35", true, false, false) == P::None);
    assert(p.step(source, true, false, true) == P::None);
    assert(p.step(source, true, false, true) == P::Restore);
    // Simulate a failed sysctl write. The same connection is still owned.
    assert(p.step(source, true, false, true) == P::Restore);
    assert(p.step(source, true, false, false) == P::None);
    assert(p.step(wait, true, false, false) == P::Standby);
    assert(p.step(wait, true, false, true) == P::Forget);
    assert(p.step(wait, true, false, false) == P::None);
    assert(P{}.step(off + cable + "799", true, false, false) == P::Late);
    assert(canResume(true, true, true, 0, 1, true));
    assert(canResume(true, true, true, 0, 4, false));
    assert(!canResume(true, true, false, 0, 4, true));
    assert(!canResume(true, true, true, 1, 1, true));
    assert(!canResume(false, true, true, 0, 1, true));
    assert(!canResume(true, false, true, 0, 1, true));
    for (auto problem : {Pause::SwitchTimeout, Pause::HidFailure}) {
        assert(rollbackMode(problem, 4) == 4 && rollbackMode(problem, 1) == 1);
        assert(!acceptsGesture(problem));
    }
    assert(rollbackMode(Pause::Collapse, 4) == 1 && acceptsGesture(Pause::Collapse));
    int writes = 0;
    auto restorePointer = [&] {
        ++writes;
        return true;
    };
    assert(planRestore(false, false, true, restorePointer) == RestorePlan::PointerOnly && writes == 1);
    assert(planRestore(false, false, true, [] { return false; }) == RestorePlan::Failed);
    assert(planRestore(false, false, false, restorePointer) == RestorePlan::Missing && writes == 1);
    assert(planRestore(false, true, false, restorePointer) == RestorePlan::Failed);
    assert(planRestore(true, true, true, restorePointer) == RestorePlan::Preferences && writes == 2);
    Recovery r;
    r.begin();
    // A stale 90 degree display plus a matching sensor is not our portrait snapshot.
    assert(!Recovery::aligned(1, 0, 1, 90, 90, true));
    assert(!Recovery::aligned(1, 0, 1, 0, 90, true));
    assert(!Recovery::aligned(1, 0, 4, 0, 0, true));
    assert(!Recovery::aligned(1, 0, 1, 0, 0, false));
    assert(r.poll(true, true, true) == Recovery::Request);
    for (int i = 0; i < 32; i++) {
        assert(r.poll(false, true, true) != Recovery::Done);
        assert(!canResume(true, true, true, r.pending(), 4, false));
    }
    assert(r.poll(true, true, false) == Recovery::RestoreLock);
    assert(r.poll(true, true, true) == Recovery::Done);
    assert(!r.pending());
    // Loss of preference or rotation-lock acknowledgements must keep the journal.
    r.begin();
    assert(r.poll(true, true, true) == Recovery::Request);
    for (int i = 0; i < 18; i++)
        assert(r.poll(true, false, true) != Recovery::Done);
    r.begin();
    assert(r.poll(true, true, true) == Recovery::Request);
    assert(r.poll(true, true, true) == Recovery::Wait);
    assert(r.poll(true, true, true) == Recovery::RestoreLock);
    assert(r.poll(true, true, false) == Recovery::Wait);
    assert(r.poll(true, false, true) == Recovery::Wait);
    assert(r.poll(true, true, true) == Recovery::Done);
    char file[] = "/tmp/opd-desktop-lock.XXXXXX";
    int fd = mkstemp(file);
    assert(fd >= 0);
    close(fd);
    SessionLock next;
    {
        SessionLock agent;
        assert(agent.acquire(file));
        assert(!next.acquire(file));
    }
    assert(next.acquire(file));
    assert(!unlink(file));
    assert(supportedMode(1) && supportedMode(4) && !supportedMode(2) && !supportedMode(3));
    KeyReport keys;
    for (int i = 0; i < 6; i++)
        assert(keys.add(4 + i));
    assert(!keys.add(300) && keys.mods == 0);
    assert(!keys.add(20) && keys.count == 6);
    for (int i = 0; i < 6; i++)
        assert(keys.codes[i] == 4 + i);
    assert(keys.add(225) && keys.mods == 2);
    KeyReport toggle;
    for (int key : {kLanguageKey, kHideKey})
        assert(!toggle.add(key) && !toggle.count && !toggle.mods);
    assert(toggle.add(224) && toggle.add(44) && toggle.count == 1 && toggle.codes[0] == 44 &&
           toggle.mods == 1);
    assert(!toggle.add(44));
    KeyReport space;
    assert(space.add(44) && !space.add(300) && space.mods == 0);
    assert(sourceForID("com.apple.keylayout.ABC") == kABC);
    assert(sourceForID("com.apple.inputmethod.SCIM.ITABC") == kPinyin);
    assert(!sourceForID("com.apple.keylayout.US") && !sourceForID("") && !sourceForID("other.Pinyin"));
    SourceState imeState;
    imeState.observe(kABC, 1);
    assert(imeState.next() == kPinyin);
    imeState.request(imeState.next(), 2);
    assert(imeState.next() == kABC);
    imeState.observe(kABC, 2.1);
    assert(imeState.current == kABC && imeState.requested == kPinyin);
    imeState.observe(kPinyin, 2.2);
    assert(imeState.current == kPinyin && !imeState.requested && !imeState.warningUntil);
    assert(imeState.next() == kABC);
    imeState.request(imeState.next(), 3);
    imeState.request(imeState.next(), 3.1);
    imeState.observe(kPinyin, 3.11);
    // The obsolete ABC selection arrives only after the reverse tap.
    assert(imeState.observe(kABC, 3.2) == kPinyin);
    assert(!imeState.observe(kABC, 3.21));
    assert(imeState.current == kABC && imeState.requested == kPinyin);
    imeState.observe(kPinyin, 4);
    assert(!imeState.requested && !imeState.warningUntil);
    imeState.observe(0, 5);
    assert(!imeState.current && imeState.next() == kPinyin);
    imeState.request(kABC, 6);
    imeState.observe(0, 7);
    assert(!imeState.current && !imeState.requested && imeState.warningUntil > 7);
    imeState.observe(kABC, 7.1);
    assert(!imeState.warningUntil && imeState.current == kABC);
    assert(!imeState.observe(kPinyin, 8) && imeState.current == kPinyin);
    imeState.request(kABC, 9);
    imeState.request(kPinyin, 9.1);
    assert(!imeState.observe(kABC, 10) && !imeState.requested);
    KeyReport chord;
    assert(!chord.modifierOverlapsKey(227));
    assert(chord.add(4) && chord.add(227) && chord.modifierOverlapsKey(227));
    assert(!chord.modifierOverlapsKey(4));
    int misses = 0;
    assert(!disconnected(false, misses) && !disconnected(true, misses));
    assert(!disconnected(false, misses) && !disconnected(false, misses));
    assert(disconnected(false, misses) && disconnected(false, misses));
    assert(!disconnected(true, misses));
    int samples = 0;
    assert(!recoveredUnlock(true, true, samples) && !recoveredUnlock(true, false, samples));
    assert(!recoveredUnlock(true, true, samples) && recoveredUnlock(true, true, samples));
    assert(!recoveredUnlock(false, true, samples) && samples == 0);
    int pointer = -1;
    bool marked = false, writable = false, effective = false;
    auto reconcile = [&](bool tablet) {
        return reconcilePointer(
            tablet, marked, [&] { return pointer; },
            [&](int target) {
                if (writable && effective)
                    pointer = target;
                return writable;
            },
            [&] {
                marked = true;
                return true;
            },
            [&] {
                marked = false;
                return true;
            });
    };
    assert(!reconcile(true) && !marked);
    pointer = 0;
    assert(reconcile(true) && !marked && reconcile(false) && pointer == 0);
    pointer = 1;
    assert(!reconcile(true) && marked);
    writable = true;
    assert(!reconcile(true) && marked);
    effective = true;
    assert(reconcile(true) && marked && pointer == 0);
    writable = false;
    assert(!reconcile(false) && marked);
    Recovery detached;
    int losses = 0;
    assert(!disconnected(false, losses));
    assert(!disconnected(false, losses));
    assert(disconnected(false, losses) && onConfirmedDetach(true) == Detach::StopDeck);
    detached.begin();
    auto advance = [&](bool matched) {
        auto pointerStatus = recoverPointer(Pause::None, reconcile);
        return detached.poll(matched, matched, pointerStatus == PointerStatus::Ready);
    };
    assert(advance(false) == Recovery::Request);
    assert(advance(true) == Recovery::Wait);
    assert(advance(true) == Recovery::RestoreLock);
    assert(advance(true) == Recovery::Wait && marked && detached.pending());
    writable = true;
    assert(advance(true) == Recovery::Done && !detached.pending());
    assert(!marked && pointer == 1);
    assert(onConfirmedDetach(false) == Detach::RestorePointer);
    int calls = 0;
    Release clear{true};
    auto fail = [&] {
        ++calls;
        return false;
    };
    auto ok = [&] {
        ++calls;
        return true;
    };
    assert(!clear.flush(fail, ok) && clear.pending && calls == 2);
    assert(!clear.flush(ok, fail) && clear.pending && calls == 4);
    assert(clear.flush(ok, ok) && !clear.pending && calls == 6);
    assert(clear.flush(fail, fail) && calls == 6);
    // A stuck HID clear cannot hold the user's other preferences hostage.
    Recovery pending;
    pending.begin();
    clear.pending = true;
    auto poll = [&] { return pending.poll(true, true, true, clear.flush(ok, fail)); };
    assert(poll() == Recovery::Request);
    assert(poll() == Recovery::Wait);
    assert(poll() == Recovery::RestoreLock);
    for (int i = 0; i < 32; ++i)
        assert(poll() == Recovery::Wait && pending.pending());
    assert(pending.poll(true, true, true, clear.flush(ok, ok)) == Recovery::Done);
    puts("PASS: desktop recall, OTG limits, disconnect and idle shutdown");
}
