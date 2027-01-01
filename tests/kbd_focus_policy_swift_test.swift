// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDFocusPolicy, compiled against the production file:
//   1. The phone/external-keyboard peer suppresses DISPLAY only when the
//      silence setting is on (design §12: suppression OR-ed into every
//      decision site through one seam).
//   2. The RESIDENT cross-process observation (AXObserver attach + proactive
//      front-app evaluation) runs while EITHER setting can benefit from it —
//      the auto-popup setting OR the phone listener (M20, maintainer review
//      P1: the M7 focus token lives off this observation; both off → unmount,
//      user-intent paths stay event-driven and ungated).
//   3. The focus tracker's observation bookkeeping (hash / context / notify
//      events → phone focus token + panel context reset) ALWAYS runs — the
//      M13 invariant: display suppression never freezes observation, and the
//      M17 invariant: the auto-popup setting never freezes it either (same-app
//      field switches must still bump the phone focus token).
//      Expected vectors come from the feature contract (design §7/§12:
//      "no virtual keyboard pops while the phone types" + M7 "token bumps on
//      every observed focus change"), not from the implementation.

import Foundation

private var failures = 0
private var assertions = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    assertions += 1
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func testSuppressionPolicy() {
    check(OPDFocusSuppressionPolicy.shouldSuppressAutoShow(silenceOnExternalKeyboard: true, hasKeyboardPeer: true),
          "silence ON + phone peer active → auto-show suppressed")
    check(!OPDFocusSuppressionPolicy.shouldSuppressAutoShow(silenceOnExternalKeyboard: true, hasKeyboardPeer: false),
          "silence ON + no peer → keyboard may auto-show")
    check(!OPDFocusSuppressionPolicy.shouldSuppressAutoShow(silenceOnExternalKeyboard: false, hasKeyboardPeer: true),
          "silence OFF → peer alone never suppresses (optional mode is user-controlled)")
    check(!OPDFocusSuppressionPolicy.shouldSuppressAutoShow(silenceOnExternalKeyboard: false, hasKeyboardPeer: false),
          "no peer, no silence → nothing suppressed")
}

private func testObservePolicy() {
    // M20 (maintainer review, P1): the RESIDENT cross-process observation (AXObserver
    // attach + proactive front-app evaluation) runs while EITHER setting can benefit
    // from it — the virtual keyboard's auto-popup setting OR the phone listener (the
    // M7 focus token lives off this observation). Both off → unmount (no per-app-switch
    // AX cost); every user-intent path stays event-driven and ungated.
    check(OPDFocusObservePolicy.shouldObserve(autoPopupEnabled: true, remoteKeyboardEnabled: false),
          "auto-popup ON → resident observation runs")
    check(OPDFocusObservePolicy.shouldObserve(autoPopupEnabled: false, remoteKeyboardEnabled: true),
          "phone listener ON → resident observation runs (M7 focus token)")
    check(OPDFocusObservePolicy.shouldObserve(autoPopupEnabled: true, remoteKeyboardEnabled: true),
          "both ON → resident observation runs")
    check(!OPDFocusObservePolicy.shouldObserve(autoPopupEnabled: false, remoteKeyboardEnabled: false),
          "both OFF → resident observation unmounted")
}

private func testTrackerEditable() {
    var t = OPDFocusTracker()
    // First observed field: notify fires, auto-show is offered, kind is tracked.
    let d1 = t.applyEditable(elemHash: 101, kind: .normal, suppressDisplay: false)
    check(d1.foundEditable && d1.notifyContextChanged && d1.autoShow && !d1.autoHide,
          "first field: notify + autoShow, no hide")
    check(t.focusedHash == 101 && t.contextKind == .normal, "tracker adopted the field")

    // Same field inspected again: no duplicate notification, auto-show still offered
    // (the caller's isVisible guard dedupes — same as the pre-refactor fall-through).
    let d2 = t.applyEditable(elemHash: 101, kind: .normal, suppressDisplay: false)
    check(!d2.notifyContextChanged && d2.autoShow, "same field: silent, autoShow still offered")

    // Manual dismiss of the same field: no notify, no auto re-show for that field.
    t.markManuallyDismissed()
    let d3 = t.applyEditable(elemHash: 101, kind: .normal, suppressDisplay: false)
    check(!d3.notifyContextChanged && !d3.autoShow, "manually dismissed field stays dismissed")

    // Switch to a DIFFERENT field after dismissal: notify fires, dismissal clears,
    // auto-show returns.
    let d4 = t.applyEditable(elemHash: 202, kind: .url, suppressDisplay: false)
    check(d4.notifyContextChanged && d4.autoShow && d4.contextKind == .url,
          "field switch after dismissal: notify + autoShow, dismissal cleared")
    check(t.focusedHash == 202 && t.suppressedHash == 0, "tracker follows the new field")
}

private func testTrackerObservationSurvivesSuppression() {
    // M13 CORE invariant (audit item 5): while a phone session suppresses the
    // virtual keyboard, a field change must STILL notify (phone focus token +
    // panel context reset) — only the auto-show is withheld.
    var t = OPDFocusTracker()
    _ = t.applyEditable(elemHash: 301, kind: .normal, suppressDisplay: false)
    let d = t.applyEditable(elemHash: 302, kind: .password, suppressDisplay: true)
    check(d.notifyContextChanged && !d.autoShow && d.foundEditable,
          "suppressed display + field switch: observation notifies, show withheld")
    check(t.focusedHash == 302 && t.contextKind == .password,
          "tracker state stays fresh under suppression")

    // Kind-only change on the SAME element: no notify (hash unchanged), but the
    // tracked kind still follows (mirrors the pre-refactor unconditional update).
    let d2 = t.applyEditable(elemHash: 302, kind: .normal, suppressDisplay: true)
    check(!d2.notifyContextChanged && t.contextKind == .normal,
          "same element, kind change: silent but contextKind follows")
}

private func testTrackerNonEditable() {
    // allowHide == false: pure observation read — no notify, no hide, no reset,
    // but the context kind still collapses to .normal (as the pre-refactor branch did).
    var t = OPDFocusTracker()
    _ = t.applyEditable(elemHash: 401, kind: .terminal, suppressDisplay: false)
    let d1 = t.applyNonEditable(allowHide: false, secureEventInput: false, typingRecently: false, suppressDisplay: false)
    check(!d1.foundEditable && !d1.notifyContextChanged && !d1.autoHide && !d1.autoShow,
          "non-editable, allowHide off: no side effects")
    check(t.contextKind == .normal && t.focusedHash == 401,
          "non-editable collapses context kind, keeps focus hash until hide is allowed")

    // allowHide == true: hash reset, notify(.normal), auto-hide offered.
    let d2 = t.applyNonEditable(allowHide: true, secureEventInput: false, typingRecently: false, suppressDisplay: false)
    check(d2.notifyContextChanged && d2.contextKind == .normal && d2.autoHide,
          "non-editable, allowHide on: notify + auto-hide")
    check(t.focusedHash == 0 && t.suppressedHash == 0, "focus hash reset on hide")

    // Secure Event Input and recent typing both block the hide (anti-flicker).
    let d3 = t.applyNonEditable(allowHide: true, secureEventInput: true, typingRecently: false, suppressDisplay: false)
    check(!d3.notifyContextChanged && !d3.autoHide, "secure event input blocks auto-hide")
    let d4 = t.applyNonEditable(allowHide: true, secureEventInput: false, typingRecently: true, suppressDisplay: false)
    check(!d4.notifyContextChanged && !d4.autoHide, "recent typing blocks auto-hide")

    // M13 CORE invariant (audit item 5), non-editable side: suppressed display
    // still notifies (token bump) but never schedules the hide.
    let d5 = t.applyNonEditable(allowHide: true, secureEventInput: false, typingRecently: false, suppressDisplay: true)
    check(d5.notifyContextChanged && !d5.autoHide, "suppressed display: notify survives, hide withheld")

    // Repeated non-editable inspections with allowHide re-notify every time
    // (pre-refactor semantics: no hash-change gate on the non-editable branch).
    let d6 = t.applyNonEditable(allowHide: true, secureEventInput: false, typingRecently: false, suppressDisplay: false)
    check(d6.notifyContextChanged, "repeat non-editable re-notifies (pre-refactor semantics)")
}

private func testTrackerStateHelpers() {
    // clearSuppression restores auto-show after a manual dismiss.
    var t = OPDFocusTracker()
    _ = t.applyEditable(elemHash: 501, kind: .normal, suppressDisplay: false)
    t.markManuallyDismissed()
    check(!t.applyEditable(elemHash: 501, kind: .normal, suppressDisplay: false).autoShow, "dismissed field: no auto-show")
    t.clearSuppression()
    check(t.applyEditable(elemHash: 501, kind: .normal, suppressDisplay: false).autoShow,
          "clearSuppression re-arms auto-show for the same field")

    // adoptFocusedHash (remote double-tap show path): adopts the hash and clears
    // any dismissal, so a later same-hash inspection does not re-notify.
    var t2 = OPDFocusTracker()
    _ = t2.applyEditable(elemHash: 601, kind: .normal, suppressDisplay: false)
    t2.markManuallyDismissed()
    t2.adoptFocusedHash(602)
    check(t2.focusedHash == 602 && t2.suppressedHash == 0, "adoptFocusedHash adopts and un-suppresses")
    check(!t2.applyEditable(elemHash: 602, kind: .normal, suppressDisplay: false).notifyContextChanged,
          "adopted hash does not re-notify")

    // adoptContext mirrors a direct context override (local double-tap path).
    var t3 = OPDFocusTracker()
    t3.adoptContext(.password)
    check(t3.contextKind == .password, "adoptContext overrides the tracked kind")
}

private func testTrackerAutoPopupOffObservation() {
    // M17 (same-app field-switch clear): with the auto-popup setting OFF the
    // observation path must still notify (phone focus token + panel context
    // reset) — only the auto-show/hide offers are withheld. Pre-fix the monitor
    // early-returned above the tracker on this setting, freezing the token on
    // same-app field switches (the phone buffer never cleared).
    var t = OPDFocusTracker()
    _ = t.applyEditable(elemHash: 701, kind: .normal, suppressDisplay: false, autoPopupEnabled: false)
    let d = t.applyEditable(elemHash: 702, kind: .url, suppressDisplay: false, autoPopupEnabled: false)
    check(d.notifyContextChanged && !d.autoShow && d.foundEditable,
          "auto-popup OFF + field switch: observation notifies, show withheld")
    check(t.focusedHash == 702 && t.contextKind == .url,
          "tracker state stays fresh with auto-popup OFF")

    let dn = t.applyNonEditable(allowHide: true, secureEventInput: false, typingRecently: false,
                                suppressDisplay: false, autoPopupEnabled: false)
    check(dn.notifyContextChanged && !dn.autoHide,
          "auto-popup OFF non-editable: notify survives, hide withheld")
}

@main
struct KbdFocusPolicySwiftTest {
    static func main() {
        testSuppressionPolicy()
        testObservePolicy()
        testTrackerEditable()
        testTrackerObservationSurvivesSuppression()
        testTrackerAutoPopupOffObservation()
        testTrackerNonEditable()
        testTrackerStateHelpers()
        var scheduled: [DispatchWorkItem] = []
        let confirmation = OPDFocusConfirmation(enqueue: { scheduled.append($0) })
        var notifications = 0
        confirmation.schedule { notifications += 1 }
        confirmation.cancel(displayOnly: true)
        scheduled[0].perform()
        check(notifications == 1, "same-field suppressed inspection must retain focus confirmation")
        confirmation.schedule { notifications += 1 }
        confirmation.cancel()
        scheduled[1].perform()
        check(notifications == 1, "stop cancels observation confirmation")
        if failures > 0 {
            fputs("kbd_focus_policy_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: kbd_focus_policy_swift_test (\(assertions) assertions: suppression seam + observe gate (M20) + focus-tracker observation/state machine, M13 decoupling + M17 auto-popup observation GREEN)")
    }
}