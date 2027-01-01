// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDRemoteProto — phone-as-keyboard wire protocol (pure Swift, zero AppKit).
//
// Shared directly between:
//   - OPDRemoteServer.swift  (HTTP listener decode + auth)
//   - OPDRemoteInjector.swift (event → injection plan)
//   - Gate C host test: tests/remote_proto_swift_test.swift (compiled & executed!)
//
// Expected-vector authorities:
//   - USB HID Usage Tables v1.22 (usb.org), Keyboard/Keypad page (0x07).
//   - board/opd2515/package/Opd2515KbdProto.h:67-70 modifier bits.
//   - Keyboard/OPDKeyboardLayout.swift OPDHidKey — cross-checked by the host test.
//
// Design: docs/PHONE_KEYBOARD_DESIGN.md §5.

import Foundation

// MARK: - Events

public enum OPDRemoteEvent: Equatable, Sendable {
    /// Final composed text (CJK/ASCII mixed). Injected as one pasteboard batch.
    case text(String)
    /// Single key by wire usage name (see usageTable).
    case key(String)
    /// Modifier chord: modifier names + usage name.
    case combo([String], String)
    /// Release everything (disconnect / focus change).
    case clear
    /// Page handshake (page protocol version).
    case hello(pageVersion: Int)
    /// Keep-alive.
    case ping
    /// Phone ⇄ tablet mode switch (page toggle): `active=false` hands the keyboard
    /// back to the tablet's own touch + virtual keyboard; `active=true` re-arms
    /// phone typing. Control event — no injection plan (server flips owner state).
    case local(active: Bool)
}

// MARK: - Errors (fail-closed)

public enum OPDRemoteDecodeError: Equatable, Sendable, Error {
    case badJSON
    case badVersion            // missing / non-integer "v"
    case unsupportedVersion(Int)
    case badToken
    case badEnvelope           // missing required fields
    case unknownType(String)
    case oversizeText(Int)
    case tooManyEvents(Int)
    case unknownUsage(String)
    case unknownModifier(String)
}

// MARK: - Injection plans (consumed by OPDRemoteInjector)

public enum OPDRemoteInjectionPlan: Equatable, Sendable {
    /// One pasteboard batch (already ≤ maxTextBytes by decode).
    case typeText(String)
    /// One key press: modifier bits + HID usage code.
    case keyPress(mods: UInt8, usage: UInt8)
    case clearAll
}

/// Bounded admission before dispatch, shared with the host tests. A release is
/// a cancellation barrier: pending old-owner work is discarded, the current
/// batch stops between plans, and exactly one release runs before new work.
final class OPDRemotePlanQueue {
    private let lock = NSLock()
    private let worker = DispatchQueue(label: "com.opd.remote.injector")
    private let limit: Int
    private var pending: [(UInt64, [OPDRemoteInjectionPlan], ([OPDRemoteInjectionPlan], () -> Bool) -> Void)] = []
    private var waiting = 0
    private var running = 0
    private var scheduled = false
    private var generation: UInt64 = 0

    init(limit: Int) { self.limit = limit }

    @discardableResult
    func submit(_ plans: [OPDRemoteInjectionPlan], run: @escaping ([OPDRemoteInjectionPlan], () -> Bool) -> Void) -> Bool {
        guard !plans.isEmpty else { return true }
        lock.lock()
        defer { lock.unlock() }
        if plans == [.clearAll] {
            generation &+= 1
            pending.removeAll()
            waiting = 0
        } else if plans.count > limit - waiting - running {
            return false
        }
        pending.append((generation, plans, run))
        waiting += plans.count
        if !scheduled {
            scheduled = true
            worker.async { self.pump() }
        }
        return true
    }

    private func pump() {
        while true {
            lock.lock()
            guard !pending.isEmpty else {
                scheduled = false
                lock.unlock()
                return
            }
            let (gen, plans, run) = pending.removeFirst()
            waiting -= plans.count
            running = plans.count
            lock.unlock()
            run(plans, {
                self.lock.lock()
                defer { self.lock.unlock() }
                return self.generation == gen
            })
            lock.lock()
            running = 0
            lock.unlock()
        }
    }

    func drain() { worker.sync {} }
}

// MARK: - Protocol

public enum OPDRemoteProto {
    public static let protocolVersion: Int = 1
    public static let maxTextBytes: Int = 4096
    public static let maxEventsPerRequest: Int = 64
    // M20 (maintainer review, P0): the pairing credential is a high-entropy
    // random token — a 4-digit code (10^4) is brute-forceable in seconds over
    // the LAN. 32-symbol alphabet (no 0/O/1/I: unambiguous when read off the
    // tablet screen), 8 symbols = 32^8 = 2^40 entropy; custom tokens may be
    // 6–12 symbols from the same alphabet.
    public static let tokenAlphabet: String = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
    public static let tokenLength: Int = 8
    public static let tokenMinLength: Int = 6
    public static let tokenMaxLength: Int = 12

    /// Wire usage name → USB HID keyboard usage (Keyboard/Keypad page 0x07).
    /// Mirrors OPDHidKey (Keyboard/OPDKeyboardLayout.swift:154+); parity is enforced
    /// by the HID-spec vectors in tests/remote_proto_swift_test.swift plus review.
    private static let usageTable: [String: UInt8] = [
        "a": 0x04, "b": 0x05, "c": 0x06, "d": 0x07, "e": 0x08, "f": 0x09, "g": 0x0A, "h": 0x0B,
        "i": 0x0C, "j": 0x0D, "k": 0x0E, "l": 0x0F, "m": 0x10, "n": 0x11, "o": 0x12, "p": 0x13,
        "q": 0x14, "r": 0x15, "s": 0x16, "t": 0x17, "u": 0x18, "v": 0x19, "w": 0x1A, "x": 0x1B,
        "y": 0x1C, "z": 0x1D,
        "1": 0x1E, "2": 0x1F, "3": 0x20, "4": 0x21, "5": 0x22, "6": 0x23, "7": 0x24, "8": 0x25,
        "9": 0x26, "0": 0x27,
        "enter": 0x28, "escape": 0x29, "backspace": 0x2A, "tab": 0x2B, "space": 0x2C,
        "minus": 0x2D, "equal": 0x2E, "lBracket": 0x2F, "rBracket": 0x30, "backslash": 0x31,
        "semicolon": 0x33, "quote": 0x34, "grave": 0x35, "comma": 0x36, "period": 0x37,
        "slash": 0x38, "capsLock": 0x39, "f1": 0x3A,
        "home": 0x4A, "pageUp": 0x4B, "forwardDelete": 0x4C, "end": 0x4D, "pageDown": 0x4E,
        "rightArrow": 0x4F, "leftArrow": 0x50, "downArrow": 0x51, "upArrow": 0x52,
    ]

    /// Opd2515KbdProto.h:67-70 (left-side modifiers; right-side variants not on the wire yet).
    private static let modifierTable: [String: UInt8] = [
        "ctrl": 0x01, "shift": 0x02, "opt": 0x04, "cmd": 0x08,
    ]

    public static func usageToHIDCode(_ name: String) -> UInt8? { usageTable[name] }

    public static func modifierBits(_ names: [String]) -> UInt8? {
        var bits: UInt8 = 0
        for name in names {
            guard let bit = modifierTable[name] else { return nil }
            bits |= bit
        }
        return bits
    }

    /// M20: case-insensitive membership check — validation accepts either case;
    /// the BOUNDARIES normalize (the page upper-cases before sending, the store
    /// normalizes on commit), because the server compares exactly. ASCII-only:
    /// Unicode upper-casing can expand a token past the length guard.
    public static func validateToken(_ token: String) -> Bool {
        guard token.utf8.allSatisfy({ $0 < 0x80 }), token.utf8.count >= tokenMinLength, token.utf8.count <= tokenMaxLength else { return false }
        let alphabet = Set(tokenAlphabet.utf8)
        return token.uppercased().utf8.allSatisfy { alphabet.contains($0) }
    }

    /// M20 (cold-review follow-up, D6): the single normalization boundary — a
    /// valid token upper-cased for storage/comparison. Legacy lower-case values
    /// self-heal through here at launch; the Settings field commits through it.
    public static func normalizedToken(_ token: String) -> String? {
        guard validateToken(token) else { return nil }
        return token.uppercased()
    }

    /// M20: high-entropy pairing token. `arc4random_uniform(n)` is uniform over
    /// 0..<n (no modulo bias); consecutive tokens differ with overwhelming
    /// probability (2^40 space).
    public static func randomToken() -> String {
        let symbols = Array(tokenAlphabet.utf8)
        var out = String()
        out.reserveCapacity(tokenLength)
        for _ in 0..<tokenLength {
            let idx = Int(arc4random_uniform(UInt32(symbols.count)))
            out.unicodeScalars.append(UnicodeScalar(symbols[idx]))
        }
        return out
    }

    // MARK: Decode

    public static func decode(_ data: Data) -> Result<[OPDRemoteEvent], OPDRemoteDecodeError> {
        guard let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            return .failure(.badJSON)
        }
        guard let version = obj["v"] as? Int else { return .failure(.badVersion) }
        guard version == protocolVersion else { return .failure(.unsupportedVersion(version)) }
        guard let token = obj["token"] as? String, validateToken(token) else { return .failure(.badToken) }

        if let rawEvents = obj["events"] as? [Any] {
            guard rawEvents.count <= maxEventsPerRequest else { return .failure(.tooManyEvents(rawEvents.count)) }
            var events: [OPDRemoteEvent] = []
            events.reserveCapacity(rawEvents.count)
            for raw in rawEvents {
                guard let e = raw as? [String: Any] else { return .failure(.badEnvelope) }
                switch decodeEvent(e) {
                case .success(let event): events.append(event)
                case .failure(let error): return .failure(error)
                }
            }
            return .success(events)
        }

        guard obj["type"] is String else { return .failure(.badEnvelope) }
        switch decodeEvent(obj) {
        case .success(let event): return .success([event])
        case .failure(let error): return .failure(error)
        }
    }

    private static func decodeEvent(_ obj: [String: Any]) -> Result<OPDRemoteEvent, OPDRemoteDecodeError> {
        guard let type = obj["type"] as? String else { return .failure(.badEnvelope) }
        switch type {
        case "text":
            guard let text = obj["text"] as? String else { return .failure(.badEnvelope) }
            guard text.utf8.count <= maxTextBytes else { return .failure(.oversizeText(text.utf8.count)) }
            return .success(.text(text))
        case "key":
            guard let usage = obj["usage"] as? String else { return .failure(.badEnvelope) }
            guard usageToHIDCode(usage) != nil else { return .failure(.unknownUsage(usage)) }
            return .success(.key(usage))
        case "combo":
            guard let mods = obj["mods"] as? [String] else { return .failure(.badEnvelope) }
            guard let usage = obj["usage"] as? String else { return .failure(.badEnvelope) }
            guard modifierBits(mods) != nil else { return .failure(.unknownModifier(mods.first ?? "")) }
            guard usageToHIDCode(usage) != nil else { return .failure(.unknownUsage(usage)) }
            return .success(.combo(mods, usage))
        case "clear":
            return .success(.clear)
        case "hello":
            guard let pageVersion = obj["pageVersion"] as? Int else { return .failure(.badEnvelope) }
            return .success(.hello(pageVersion: pageVersion))
        case "ping":
            return .success(.ping)
        case "local":
            guard let active = obj["active"] as? Bool else { return .failure(.badEnvelope) }
            return .success(.local(active: active))
        default:
            return .failure(.unknownType(type))
        }
    }

    // MARK: Injection plans

    /// 1:1 mapping — every `.text` event is already ≤ maxTextBytes by decode, so no
    /// re-splitting here (the web page batches long input client-side, §5).
    public static func injectionPlans(for events: [OPDRemoteEvent]) -> [OPDRemoteInjectionPlan] {
        var plans: [OPDRemoteInjectionPlan] = []
        for event in events {
            switch event {
            case .text(let text):
                plans.append(.typeText(text))
            case .key(let usage):
                plans.append(.keyPress(mods: 0, usage: usageToHIDCode(usage) ?? 0))
            case .combo(let mods, let usage):
                plans.append(.keyPress(mods: modifierBits(mods) ?? 0, usage: usageToHIDCode(usage) ?? 0))
            case .clear:
                plans.append(.clearAll)
            case .hello, .ping, .local:
                break
            }
        }
        return plans
    }
}
