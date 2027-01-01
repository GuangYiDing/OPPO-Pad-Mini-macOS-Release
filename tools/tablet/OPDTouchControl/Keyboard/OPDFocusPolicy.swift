// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure focus-observation policy + state machine for the virtual keyboard's
// focus monitor. Built into OPDTouchControl and tests/kbd_focus_policy_swift_test.swift.
//
// M13 (audit item 5): the phone/external-keyboard peer must suppress the
// virtual keyboard's DISPLAY without freezing the focus OBSERVATION. The
// pre-refactor monitor early-returned from applyInspectionResult above the
// bookkeeping, so while a phone session was active the focused-element hash,
// input-context kind and the change notifications (the M7 phone focus token +
// the panel's context/candidate reset) all went stale. These seams separate
// the two: every decision site asks OPDFocusSuppressionPolicy for the DISPLAY
// answer, while OPDFocusTracker keeps the observation state authoritative.

import Foundation

/// Observation confirmation has a different lifetime from display debounces.
/// The scheduler is injectable so repeated inspection/cancellation is exercised
/// without AppKit or wall-clock sleeps by the same-source host test.
final class OPDFocusConfirmation {
    private var work: DispatchWorkItem?
    private var generation: UInt64 = 0
    private let enqueue: (DispatchWorkItem) -> Void

    init(enqueue: @escaping (DispatchWorkItem) -> Void = {
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.20, execute: $0)
    }) { self.enqueue = enqueue }

    func schedule(_ action: @escaping () -> Void) {
        cancel()
        let gen = generation
        let next = DispatchWorkItem { [weak self] in
            guard let self, self.generation == gen else { return }
            self.work = nil
            action()
        }
        work = next
        enqueue(next)
    }

    func cancel(displayOnly: Bool = false) {
        guard !displayOnly else { return }
        generation &+= 1
        work?.cancel()
        work = nil
    }
}

/// The focused element's input context (drives the return key label/symbol and
/// the candidate/prediction policy). Moved here from OPDFocusMonitor so the
//  pure policy file can reference it without AppKit.
enum OPDInputContextKind: Int, Equatable, Sendable {
    case normal = 0
    case url = 1
    case email = 2
    case search = 3
    case password = 4
    case terminal = 5
    case messaging = 6

    var returnKeyLabel: String {
        switch self {
        case .url:       return OPDL10n.s(en: "Go", zh: "前往")
        case .search:    return OPDL10n.s(en: "Search", zh: "搜索")
        case .messaging: return OPDL10n.s(en: "Send", zh: "发送")
        case .password, .email: return OPDL10n.s(en: "Done", zh: "完成")
        case .terminal, .normal: return OPDL10n.s(en: "Return", zh: "换行")
        }
    }

    var returnKeySymbol: String {
        switch self {
        case .url:       return "arrow.right"
        case .search:    return "magnifyingglass"
        case .messaging: return "paperplane.fill"
        case .password, .email: return "checkmark"
        case .terminal, .normal: return "return"
        }
    }
}

/// The single DISPLAY-suppression decision shared by every site that must keep
/// the virtual keyboard down while an external hardware keyboard or an active
/// phone session owns typing (design §12: OR-ed into all decision sites).
enum OPDFocusSuppressionPolicy {
    static func shouldSuppressAutoShow(silenceOnExternalKeyboard: Bool, hasKeyboardPeer: Bool) -> Bool {
        return silenceOnExternalKeyboard && hasKeyboardPeer
    }
}

/// M20 (maintainer review, P1): the RESIDENT cross-process observation (AXObserver
/// attach + proactive front-app evaluation) runs only while a setting can benefit
/// from it — the virtual keyboard's own auto-popup setting OR the phone-keyboard
/// listener (the M7 focus token lives off this observation). Both off → the
/// observer detaches and the app stops paying per-app-switch AX costs; every
/// user-intent path (tap / double-tap show, secure input) stays event-driven and
/// untouched by this gate.
enum OPDFocusObservePolicy {
    static func shouldObserve(autoPopupEnabled: Bool, remoteKeyboardEnabled: Bool) -> Bool {
        return autoPopupEnabled || remoteKeyboardEnabled
    }
}

/// What the focus monitor must do after applying one AX inspection result.
/// `notifyContextChanged` fires the M7 side-channel (phone focus token) and the
/// panel's context/candidate reset; `autoShow`/`autoHide` are DISPLAY actions
/// already screened by OPDFocusSuppressionPolicy.
struct OPDFocusDecision {
    let foundEditable: Bool
    let notifyContextChanged: Bool
    let contextKind: OPDInputContextKind
    let autoShow: Bool
    let autoHide: Bool
}

/// Authoritative focus-observation state: the focused-element hash, the
/// manual-dismiss suppression hash and the tracked input-context kind.
/// Value type — the monitor owns one instance and mirrors `contextKind`.
struct OPDFocusTracker {
    private(set) var focusedHash: UInt = 0
    private(set) var suppressedHash: UInt = 0
    private(set) var contextKind: OPDInputContextKind = .normal

    /// User dismissed the keyboard for the current field: do not auto re-show
    /// that same field until focus moves elsewhere (monitor.noteManualDismiss).
    mutating func markManuallyDismissed() {
        suppressedHash = focusedHash
    }

    /// Any fresh tap / app switch re-arms auto-show (monitor mouseDown + front-app change).
    mutating func clearSuppression() {
        suppressedHash = 0
    }

    /// Double-tap show path adopts the confirmed field without notifying
    /// (the show itself already happened; no hash-change event is emitted).
    mutating func adoptFocusedHash(_ hash: UInt) {
        suppressedHash = 0
        focusedHash = hash
    }

    /// Direct context override for the local double-tap show path.
    mutating func adoptContext(_ kind: OPDInputContextKind) {
        contextKind = kind
    }

    /// Apply one editable-field inspection. The context kind always follows
    /// (pre-refactor: unconditional update); the notify event fires only when
    /// the focused element actually changed. `suppressDisplay` withholds the
    /// auto-show offer ONLY — the notify event still fires (M13 invariant).
    /// `autoPopupEnabled` (M17) likewise withholds the auto-show offer ONLY:
    /// with the setting off the notify event still fires, so the M7 focus token
    /// keeps moving on same-app field switches (the phone buffer clears).
    mutating func applyEditable(elemHash: UInt, kind: OPDInputContextKind, suppressDisplay: Bool, autoPopupEnabled: Bool = true) -> OPDFocusDecision {
        contextKind = kind
        var notify = false
        if elemHash != focusedHash {
            if elemHash != suppressedHash {
                suppressedHash = 0
            }
            focusedHash = elemHash
            notify = true
        }
        let dismissed = suppressedHash == elemHash
        return OPDFocusDecision(foundEditable: true,
                                notifyContextChanged: notify,
                                contextKind: contextKind,
                                autoShow: !dismissed && !suppressDisplay && autoPopupEnabled,
                                autoHide: false)
    }

    /// Apply one non-editable inspection. The context kind always collapses to
    /// .normal; when hiding is allowed (and not blocked by secure input / recent
    /// typing) the hash resets and the auto-hide is offered — `suppressDisplay`
    /// withholds the hide ONLY, the notify event still fires (M13 invariant).
    /// `autoPopupEnabled` (M17) likewise withholds the hide ONLY. Repeated
    /// non-editable inspections re-notify every time (pre-refactor semantics:
    /// no hash-change gate on this branch).
    mutating func applyNonEditable(allowHide: Bool, secureEventInput: Bool, typingRecently: Bool, suppressDisplay: Bool, autoPopupEnabled: Bool = true) -> OPDFocusDecision {
        contextKind = .normal
        guard allowHide, !secureEventInput, !typingRecently else {
            return OPDFocusDecision(foundEditable: false,
                                    notifyContextChanged: false,
                                    contextKind: contextKind,
                                    autoShow: false,
                                    autoHide: false)
        }
        focusedHash = 0
        suppressedHash = 0
        return OPDFocusDecision(foundEditable: false,
                                notifyContextChanged: true,
                                contextKind: contextKind,
                                autoShow: false,
                                autoHide: !suppressDisplay && autoPopupEnabled)
    }
}
