// SPDX-License-Identifier: BSD-2-Clause-Patent
// L1 Real-Source Swift Unit Test for tools/tablet/OPDTouchControl/OPDRemoteProto.swift.
// Compiles the production protocol source directly (zero copied-code tests).
//
// Independent authority for expected vectors:
//   - USB HID Usage Tables v1.22 (usb.org), Keyboard/Keypad page (0x07):
//     a=0x04, d=0x07, z=0x1D, 1=0x1E, 0=0x27, enter=0x28, escape=0x29,
//     backspace=0x2A, tab=0x2B, space=0x2C, home=0x4A, pageUp=0x4B,
//     forwardDelete=0x4C, end=0x4D, pageDown=0x4E,
//     rightArrow=0x4F, leftArrow=0x50, downArrow=0x51, upArrow=0x52.
//   - board/opd2515/package/Opd2515KbdProto.h:67-70: kModLCtrl=1<<0, kModLShift=1<<1,
//     kModLOpt=1<<2, kModLCmd=1<<3.
//
// Note: OPDRemoteProto's usage table mirrors OPDHidKey (Keyboard/OPDKeyboardLayout.swift:154+);
// parity is enforced by the HID-spec vectors below plus review (OPDKeyboardLayout drags an
// AppKit/AX dependency chain too heavy for a host unit test).

import Foundation
import Network

private var failures = 0
private var assertions = 0

private func check(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    assertions += 1
    if !cond {
        fputs("FAIL [\(file):\(line)] \(msg)\n", stderr)
        failures += 1
    }
}

private func data(_ json: String) -> Data { Data(json.utf8) }

// MARK: - Usage mapping vs independent authorities

private func testUsageMappingAgainstHIDSpec() {
    // USB HID Usage Tables v1.22, Keyboard/Keypad page (0x07).
    let spec: [(String, UInt8)] = [
        ("a", 0x04), ("d", 0x07), ("z", 0x1D),
        ("1", 0x1E), ("2", 0x1F), ("0", 0x27),
        ("enter", 0x28), ("escape", 0x29), ("backspace", 0x2A), ("tab", 0x2B), ("space", 0x2C),
        ("home", 0x4A), ("pageUp", 0x4B), ("forwardDelete", 0x4C), ("end", 0x4D), ("pageDown", 0x4E),
        ("rightArrow", 0x4F), ("leftArrow", 0x50), ("downArrow", 0x51), ("upArrow", 0x52),
    ]
    for (name, expected) in spec {
        check(OPDRemoteProto.usageToHIDCode(name) == expected,
              "usage \(name) must equal HID spec 0x\(String(expected, radix: 16))")
    }
    check(OPDRemoteProto.usageToHIDCode("zzz") == nil, "unknown usage fails closed")
}

private func testModifierBits() {
    // Opd2515KbdProto.h:67-70 (left-side modifiers).
    check(OPDRemoteProto.modifierBits(["cmd"]) == 0x08, "cmd = kModLCmd 0x08")
    check(OPDRemoteProto.modifierBits(["shift"]) == 0x02, "shift = kModLShift 0x02")
    check(OPDRemoteProto.modifierBits(["opt"]) == 0x04, "opt = kModLOpt 0x04")
    check(OPDRemoteProto.modifierBits(["ctrl"]) == 0x01, "ctrl = kModLCtrl 0x01")
    check(OPDRemoteProto.modifierBits(["cmd", "shift"]) == 0x0A, "cmd+shift = 0x0A")
    check(OPDRemoteProto.modifierBits([]) == 0, "empty mods = 0")
    check(OPDRemoteProto.modifierBits(["fn"]) == nil, "unknown modifier fails closed")
}

private func testTokenValidation() {
    // M20 (maintainer review, P0): the pairing credential is a high-entropy token
    // from the 32-symbol alphabet (no 0/O/1/I), 6–12 symbols, case-insensitive.
    check(OPDRemoteProto.validateToken("K7QM2XRA"), "8-symbol token valid")
    check(OPDRemoteProto.validateToken("ABC234"), "6-symbol token (minimum) valid")
    check(OPDRemoteProto.validateToken(String(repeating: "A", count: 12)), "12-symbol token (maximum) valid")
    check(!OPDRemoteProto.validateToken("ABC123"), "6 symbols containing excluded digit (1) invalid")
    check(!OPDRemoteProto.validateToken("ABC23"), "5 symbols (below minimum) invalid — alphabet-pure floor vector")
    check(!OPDRemoteProto.validateToken("ﬀABCDE"), "non-ASCII ligature rejected (upper-casing can expand past the length guard)")
    check(OPDRemoteProto.normalizedToken("abc234") == "ABC234", "normalizedToken upper-cases a valid token")
    check(OPDRemoteProto.normalizedToken("K7QM2XRA") == "K7QM2XRA", "normalizedToken idempotent on upper case")
    check(OPDRemoteProto.normalizedToken("ABCD0F2E") == nil, "normalizedToken rejects an invalid token")
    check(!OPDRemoteProto.validateToken(String(repeating: "A", count: 13)), "13 symbols (above maximum) invalid")
    check(!OPDRemoteProto.validateToken("ABCD0F2E"), "0 excluded from the alphabet")
    check(!OPDRemoteProto.validateToken("ABCDIO23"), "O and I excluded from the alphabet")
    check(!OPDRemoteProto.validateToken("1234"), "legacy 4-digit PIN fails the token alphabet")
    check(!OPDRemoteProto.validateToken(""), "empty token invalid")
    check(OPDRemoteProto.validateToken("k7qm2xra"), "lower case validates (case-insensitive)")
    // randomToken: right length, alphabet-pure, and two draws differ.
    let a = OPDRemoteProto.randomToken()
    let b = OPDRemoteProto.randomToken()
    check(a.count == OPDRemoteProto.tokenLength, "randomToken length")
    check(Set(a).isSubset(of: Set(OPDRemoteProto.tokenAlphabet)), "randomToken alphabet-pure")
    check(a != b, "randomToken draws differ")
}

// MARK: - Decode (single-event envelope)

private func testDecodeSingleEvent() {
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"text","text":"hi"}"#))
            == .success([.text("hi")]), "text event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"key","usage":"enter"}"#))
            == .success([.key("enter")]), "key event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"combo","mods":["cmd"],"usage":"c"}"#))
            == .success([.combo(["cmd"], "c")]), "combo event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"combo","mods":[],"usage":"c"}"#))
            == .success([.combo([], "c")]), "combo with empty mods")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"clear"}"#))
            == .success([.clear]), "clear event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"hello","pageVersion":3}"#))
            == .success([.hello(pageVersion: 3)]), "hello event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"ping"}"#))
            == .success([.ping]), "ping event")
    // CJK round-trip: final text must survive byte-exact (no key-code round trip).
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"text","text":"你好，世界 🎉"}"#))
            == .success([.text("你好，世界 🎉")]), "CJK preserved")
}

private func testDecodeErrors() {
    check(OPDRemoteProto.decode(data("{")) == .failure(.badJSON), "bad json")
    check(OPDRemoteProto.decode(data(#"{"v":2,"token":"K7QM2XRA","type":"clear"}"#))
            == .failure(.unsupportedVersion(2)), "v=2 fail-closed")
    check(OPDRemoteProto.decode(data(#"{"token":"K7QM2XRA","type":"clear"}"#))
            == .failure(.badVersion), "missing version fail-closed")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7","type":"clear"}"#))
            == .failure(.badToken), "bad token")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA"}"#))
            == .failure(.badEnvelope), "missing type")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"text"}"#))
            == .failure(.badEnvelope), "text without payload")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"foo"}"#))
            == .failure(.unknownType("foo")), "unknown type")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"key","usage":"fn"}"#))
            == .failure(.unknownUsage("fn")), "unknown usage in key event")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"combo","mods":["fn"],"usage":"c"}"#))
            == .failure(.unknownModifier("fn")), "unknown modifier in combo")
    let over = String(repeating: "x", count: 4097)
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"text","text":"\#(over)"}"#))
            == .failure(.oversizeText(4097)), "4097-byte text rejected")
    let ok = String(repeating: "x", count: 4096)
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"text","text":"\#(ok)"}"#))
            == .success([.text(ok)]), "4096-byte text accepted")
}

// MARK: - Decode (batch envelope)

private func testDecodeBatch() {
    let json = #"{"v":1,"token":"K7QM2XRA","events":[{"type":"text","text":"a"},{"type":"key","usage":"enter"},{"type":"clear"}]}"#
    check(OPDRemoteProto.decode(data(json))
            == .success([.text("a"), .key("enter"), .clear]), "batch decodes in order")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","events":[]}"#))
            == .success([]), "empty batch ok")
    let pingEvent = #"{"type":"ping"}"#
    let many = #"{"v":1,"token":"K7QM2XRA","events":["# + Array(repeating: pingEvent, count: 65).joined(separator: ",") + #"]}"#
    check(OPDRemoteProto.decode(data(many)) == .failure(.tooManyEvents(65)), "65 events rejected")
    let manyOk = #"{"v":1,"token":"K7QM2XRA","events":["# + Array(repeating: pingEvent, count: 64).joined(separator: ",") + #"]}"#
    check(OPDRemoteProto.decode(data(manyOk)) == .success(Array(repeating: OPDRemoteEvent.ping, count: 64)), "64 events ok")
}

// MARK: - Phone ⇄ tablet mode toggle (local event)

private func testLocalToggle() {
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"local","active":false}"#))
            == .success([.local(active: false)]), "local:false hands the keyboard back to the tablet")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"local","active":true}"#))
            == .success([.local(active: true)]), "local:true re-arms phone typing")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"local"}"#))
            == .failure(.badEnvelope), "local without active fails closed")
    check(OPDRemoteProto.decode(data(#"{"v":1,"token":"K7QM2XRA","type":"local","active":"yes"}"#))
            == .failure(.badEnvelope), "local with non-bool active fails closed")
}

// MARK: - Host stub for the server perf log
// (OPDRemoteServer.swift calls opdKbdPerfLog, defined on-device in
// OPDKeyboardPanel.swift; the host test compiles the server source without it.)
func opdKbdPerfLog(_ msg: String) {}

// MARK: - Settings port field formatting (spec vector)

private func testPortFormatting() {
    // The settings Port field binds an Int through SwiftUI `.number`, which
    // applies locale thousands grouping (en_US: 8765 → "8,765" — the reported
    // bug). The field must opt out with `.grouping(.never)` so the port reads
    // exactly as typed.
    check(IntegerFormatStyle<Int>.number.grouping(.never).format(8765) == "8765",
          "grouping(.never) renders the port without thousands separators")
}

// MARK: - mDNS URL port rendering (no locale grouping)

private func testMdnsURL() {
    // The settings mDNS line embedded `\(store.remotePort)` inside a Text literal;
    // LocalizedStringKey/localized interpolation groups integers (host probe,
    // macOS 26 SDK: `String(localized: "…:\(8765)/")` → `…:8,765/`), rendering
    // the port with a thousands separator and corrupting the URL (user-reported
    // 2026-12-30, after the M4 TextField fix). The plain-interpolation seam must
    // keep the port exact.
    check(OPDRemoteServer.mdnsURL(port: 8765) == "http://OPPO-Pad-Mini.local:8765/",
          "mDNS URL carries the port ungrouped")
    check(!OPDRemoteServer.mdnsURL(port: 8765).contains(","),
          "mDNS URL has no thousands separator")
}

// MARK: - /status focus token (phone buffer clear on field switch)

private func testStatusFocus() {
    // The phone page clears its buffer when the tablet switches input field:
    // /status carries the focus token. Red→Green: pre-M7 JSON had no `focus`.
    let data = OPDRemoteServer.statusJSON(ownerID: nil, ownerName: "", pageVersion: nil,
                                          manualAccept: false, accepted: false,
                                          localMode: false, tabletID: "29c7",
                                          focusToken: "501:7")
    let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any]
    check(obj?["focus"] as? String == "501:7", "status JSON carries the focus token")
    check(obj?["tablet"] as? String == "29c7", "status JSON keeps the tablet bit")
    check(obj?["you"] is NSNull, "no owner → you stays null")
    let empty = OPDRemoteServer.statusJSON(ownerID: nil, ownerName: "", pageVersion: nil,
                                           manualAccept: false, accepted: false,
                                           localMode: false, tabletID: "29c7",
                                           focusToken: "")
    let obj2 = (try? JSONSerialization.jsonObject(with: empty)) as? [String: Any]
    check(obj2?["focus"] as? String == "", "empty token stays an empty string (page baseline)")
}

// MARK: - M18 long-poll /status (waiter table + held flag)

private func testStatusWaiters() {
    // Persistent keys: ObjectIdentifier does not retain its object, so the
    // test holds the key instances for the function's lifetime.
    final class Key {}
    let kA = Key(), kB = Key(), kC = Key(), kD = Key(), kE = Key()
    let kF = Key(), kG = Key(), kX = Key()
    // arm ×2 → fire: both handlers fire exactly once, table empties.
    var w = OPDStatusWaiters()
    var firedA = 0, firedB = 0
    w.arm(ObjectIdentifier(kA)) { firedA += 1 }
    w.arm(ObjectIdentifier(kB)) { firedB += 1 }
    check(w.count == 2, "two armed waiters")
    w.fire()
    check(firedA == 1 && firedB == 1, "fire drains every armed waiter exactly once")
    check(w.count == 0, "fire empties the table")

    // dismiss before fire: never called.
    var w2 = OPDStatusWaiters()
    var firedC = 0
    w2.arm(ObjectIdentifier(kC)) { firedC += 1 }
    w2.dismiss(ObjectIdentifier(kC))
    w2.fire()
    check(firedC == 0 && w2.count == 0, "dismissed waiter never fires")

    // fireOne: only the targeted waiter, only while armed.
    var w3 = OPDStatusWaiters()
    var firedD = 0, firedE = 0
    w3.arm(ObjectIdentifier(kD)) { firedD += 1 }
    w3.arm(ObjectIdentifier(kE)) { firedE += 1 }
    w3.fireOne(ObjectIdentifier(kD))
    check(firedD == 1 && firedE == 0 && w3.count == 1, "fireOne answers only the targeted waiter")
    w3.fireOne(ObjectIdentifier(kD))
    check(firedD == 1, "fireOne on an already-fired id is a no-op")
    w3.fireOne(ObjectIdentifier(kX))
    check(firedD == 1 && w3.count == 1, "fireOne on an unknown id is a no-op")

    // clear: everything drops without firing.
    var w4 = OPDStatusWaiters()
    var firedF = 0
    w4.arm(ObjectIdentifier(kF)) { firedF += 1 }
    w4.clear()
    w4.fire()
    check(firedF == 0 && w4.count == 0, "clear drops waiters without firing")

    // re-arm the same id: replaces the previous handler.
    var w5 = OPDStatusWaiters()
    var firedG = 0, firedH = 0
    w5.arm(ObjectIdentifier(kG)) { firedG += 1 }
    w5.arm(ObjectIdentifier(kG)) { firedH += 1 }
    check(w5.count == 1, "re-arm replaces the entry")
    w5.fire()
    check(firedG == 0 && firedH == 1, "re-armed id fires the new handler only")
}

private func testStatusHeldFlag() {
    // M18: `held` rides /status so the page knows the response was a held
    // long-poll answer (re-arm now) vs an instant one (1 s backoff).
    let held = OPDRemoteServer.statusJSON(ownerID: nil, ownerName: "", pageVersion: nil,
                                          manualAccept: false, accepted: false,
                                          localMode: false, tabletID: "29c7",
                                          focusToken: "501:7", held: true)
    let plain = OPDRemoteServer.statusJSON(ownerID: nil, ownerName: "", pageVersion: nil,
                                           manualAccept: false, accepted: false,
                                           localMode: false, tabletID: "29c7",
                                           focusToken: "501:7")
    let heldObj = (try? JSONSerialization.jsonObject(with: held)) as? [String: Any]
    let plainObj = (try? JSONSerialization.jsonObject(with: plain)) as? [String: Any]
    check(heldObj?["held"] as? Bool == true, "held=true rides the JSON (long-poll answer)")
    check(plainObj?["held"] as? Bool == false, "default held=false rides the JSON (instant answer)")
    check(heldObj?["focus"] as? String == "501:7", "held response keeps the focus token")
}

// MARK: - Phone URL reachability (link-local exclusion, RFC 3927)

private func testPhoneURLReachability() {
    // The settings "open on the phone" list showed the USB-C link-local address
    // (169.254.51.10) as a phone URL — a phone on the Wi-Fi segment cannot route
    // to 169.254/16 (RFC 3927 link-local). It must be excluded; LAN and hotspot
    // addresses render verbatim.
    check(OPDRemoteServer.phoneURL(ip: "169.254.51.10", port: 8765) == nil,
          "link-local (USB-C Mac link) is not phone-reachable")
    check(OPDRemoteServer.phoneURL(ip: "192.168.1.242", port: 8765) == "http://192.168.1.242:8765/",
          "LAN IPv4 renders as the phone URL verbatim")
    check(OPDRemoteServer.phoneURL(ip: "172.20.10.2", port: 8765) == "http://172.20.10.2:8765/",
          "hotspot private range stays listed")
}

// MARK: - Injection plans

private func testInjectionPlans() {
    let plans = OPDRemoteProto.injectionPlans(for: [
        .text("hi"), .key("enter"), .combo(["cmd"], "c"), .clear,
    ])
    check(plans == [
        .typeText("hi"),
        .keyPress(mods: 0, usage: 0x28),
        .keyPress(mods: 0x08, usage: 0x06),
        .clearAll,
    ], "plans preserve order and codes")
    check(OPDRemoteProto.injectionPlans(for: [.hello(pageVersion: 3), .ping]) == [], "hello/ping produce no plans")
    check(OPDRemoteProto.injectionPlans(for: [.local(active: false), .local(active: true)]) == [],
          "local toggle is a control event — no injection plans")
}

// MARK: - HTTP framing (M9, audit item 2 — same-source compile of OPDRemoteServer.swift)

private func testFraming() {
    func head(_ method: String, _ path: String, cl: String?) -> Data {
        var s = "\(method) \(path) HTTP/1.1\r\nHost: x\r\n"
        if let cl { s += "Content-Length: \(cl)\r\n" }
        return Data((s + "\r\n").utf8)
    }
    // Complete GET (no body): the head marker alone completes it.
    if case .complete(let r) = OPDRemoteServer.parseRequest(head("GET", "/status", cl: nil)) {
        check(r.method == "GET" && r.path == "/status" && r.body.isEmpty, "complete GET parses")
    } else { check(false, "complete GET parses") }

    // Complete POST with an exact body.
    let body = Data("{\"v\":1}".utf8)
    var post = head("POST", "/event", cl: "\(body.count)")
    post.append(body)
    if case .complete(let r) = OPDRemoteServer.parseRequest(post) {
        check(r.body == body, "complete POST body matches Content-Length")
    } else { check(false, "complete POST body matches Content-Length") }

    // Partial POST: incomplete (keep reading), never a partial-body route.
    var short = head("POST", "/event", cl: "10")
    short.append(Data("abc".utf8))
    if case .incomplete = OPDRemoteServer.parseRequest(short) {
        check(true, "partial POST is incomplete")
    } else { check(false, "partial POST is incomplete") }

    // RED→Green: Content-Length near Int64.max must NOT overflow-trap (pre-M9
    // `headerEnd.upperBound + contentLength` trapped SIGTRAP before the PIN check).
    if case .failure(let e) = OPDRemoteServer.parseRequest(head("POST", "/event", cl: "9223372036854775807")) {
        check(e == .bodyTooLarge, "Int64.max Content-Length rejects, no trap")
    } else { check(false, "Int64.max Content-Length rejects, no trap") }

    // Negative / non-numeric / duplicate Content-Length all fail closed.
    if case .failure(let e) = OPDRemoteServer.parseRequest(head("POST", "/event", cl: "-5")) {
        check(e == .badContentLength, "negative Content-Length rejects")
    } else { check(false, "negative Content-Length rejects") }
    if case .failure(let e) = OPDRemoteServer.parseRequest(head("POST", "/event", cl: "abc")) {
        check(e == .badContentLength, "non-numeric Content-Length rejects")
    } else { check(false, "non-numeric Content-Length rejects") }
    let dup = Data("POST /event HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello".utf8)
    if case .failure(let e) = OPDRemoteServer.parseRequest(dup) {
        check(e == .conflictingContentLength, "duplicate Content-Length rejects")
    } else { check(false, "duplicate Content-Length rejects") }

    // Body over cap rejects before any arithmetic; head over cap (no marker) too.
    if case .failure(let e) = OPDRemoteServer.parseRequest(head("POST", "/event", cl: "\(OPDRemoteServer.bodyCap + 1)")) {
        check(e == .bodyTooLarge, "over-cap Content-Length rejects")
    } else { check(false, "over-cap Content-Length rejects") }
    if case .failure(let e) = OPDRemoteServer.parseRequest(Data(repeating: 0x41, count: OPDRemoteServer.headCap + 1)) {
        check(e == .headTooLarge, "over-cap head rejects")
    } else { check(false, "over-cap head rejects") }

    // Malformed request line (fewer than 2 parts) rejects.
    if case .failure(let e) = OPDRemoteServer.parseRequest(Data("HTTP/1.1\r\n\r\n".utf8)) {
        check(e == .badMethod, "malformed request line rejects")
    } else { check(false, "malformed request line rejects") }
}

// MARK: - Lifecycle (M10, audit item 3 — same-source compile, internal seams)

private func testLifecycleStop() {
    let s = OPDRemoteServer()
    var clears = 0
    var activeOn = false
    s.onEvents = { events in for e in events { if case .clear = e { clears += 1 } }; return true }
    s.onActiveChanged = { activeOn = $0 }

    s.seedOwnerLocked(owner: "abc", name: "Phone")
    check(s.status.connected, "owner connected after seed")
    s.stop()
    check(clears == 1, "stop releases the owner with exactly one .clear")
    check(!s.status.connected, "owner released after stop")
    check(!activeOn, "active flag released after stop")
    s.stop()
    check(clears == 1, "second stop is idempotent — no duplicate .clear")
    check(!s.isRunning, "server not running after stop")
}

private func testLifecycleGeneration() {
    let s = OPDRemoteServer()
    s.port = 38765
    s.start()
    // isRunning/currentGeneration hop through the server queue (queue.sync), so
    // they observe the queued startLocked after the port write — FIFO, no polling.
    check(s.isRunning, "listener running after start")
    let g1 = s.currentGeneration
    s.stop()
    check(!s.isRunning, "listener stopped")
    check(s.currentGeneration > g1, "stop bumps the generation")
    s.port = 38766 // fresh port: the cancelled listener's bind may still be draining
    s.start()
    check(s.isRunning, "hot restart after stop")
    let g2 = s.currentGeneration
    check(g2 > g1, "restart arms a newer generation")

    // RED→GREEN: a stale-generation teardown callback (pre-M10 this nil'd the
    // NEW listener and cleared `running`, killing the restarted server) must be
    // dropped…
    s.applyListenerState(g1, .cancelled)
    check(s.isRunning, "stale-generation teardown does not clobber the restarted listener")
    // …while the current generation's teardown tears it down.
    s.applyListenerState(g2, .cancelled)
    check(!s.isRunning, "current-generation teardown stops the listener")
}

// MARK: - M11 (audit item 1): owner routing + bad-PIN rate limit

private func testOwnerDecision() {
    // No owner: the first authenticated device claims the keyboard (hello or not
    // — nobody gets displaced, so no re-pair ritual is needed).
    check(OPDRemoteServer.ownerDecision(currentOwner: nil, requester: "p1", hasHello: true) == .claim,
          "no owner + hello → claim")
    check(OPDRemoteServer.ownerDecision(currentOwner: nil, requester: "p1", hasHello: false) == .claim,
          "no owner without hello → claim (nothing to displace)")
    // Same session: keeps typing (hello or not — no self-takeover).
    check(OPDRemoteServer.ownerDecision(currentOwner: "p1", requester: "p1", hasHello: false) == .sameOwner,
          "same session, no hello → sameOwner")
    check(OPDRemoteServer.ownerDecision(currentOwner: "p1", requester: "p1", hasHello: true) == .sameOwner,
          "same session re-hello → sameOwner")
    // Different session + explicit hello (re-pair) → takeover.
    check(OPDRemoteServer.ownerDecision(currentOwner: "p1", requester: "p2", hasHello: true) == .takeover,
          "different session + hello → takeover")
    // Different session without hello (stale page state) → 409 owner_taken.
    check(OPDRemoteServer.ownerDecision(currentOwner: "p1", requester: "p2", hasHello: false) == .ownerTaken,
          "different session without hello → ownerTaken (re-pair prompt)")
}

private func testRateLimit() {
    let now = Date()
    let limit = 5
    let window: TimeInterval = 60
    // 4 attempts inside the window → allowed.
    let four = [now, now.addingTimeInterval(-10), now.addingTimeInterval(-20), now.addingTimeInterval(-30)]
    check(!OPDRemoteServer.isThrottled(four, now: now, limit: limit, window: window),
          "4 attempts < limit 5 → allowed")
    // 5 attempts inside the window → throttled.
    let five = four + [now.addingTimeInterval(-40)]
    check(OPDRemoteServer.isThrottled(five, now: now, limit: limit, window: window),
          "5 attempts inside the window → throttled")
    // Attempts older than the window do not count.
    let mixed = [now.addingTimeInterval(-61), now.addingTimeInterval(-70)] + four
    check(!OPDRemoteServer.isThrottled(mixed, now: now, limit: limit, window: window),
          "6 attempts, 2 outside the 60 s window → allowed")
    // Boundary: exactly `window` seconds old is outside the window.
    let boundary = four + [now.addingTimeInterval(-window)]
    check(!OPDRemoteServer.isThrottled(boundary, now: now, limit: limit, window: window),
          "attempt exactly 60 s old is outside the window → allowed")
}

// MARK: - M20 (maintainer review, P0): cross-site header guard + source bucketing

private func testHeaderRejection() {
    let allowed: Set<String> = ["oppo-pad-mini.local", "10.0.0.5", "localhost", "127.0.0.1"]
    let post = ["host": "10.0.0.5:8765", "content-type": "application/json"]
    check(OPDRemoteServer.headerRejection(headers: post, method: "POST", allowedHosts: allowed) == nil,
          "same-origin JSON POST (LAN IP host) admitted")
    check(OPDRemoteServer.headerRejection(headers: ["host": "OPPO-Pad-Mini.local:8765", "content-type": "application/json"], method: "POST", allowedHosts: allowed) == nil,
          "mDNS host admitted (case-insensitive)")
    check(OPDRemoteServer.headerRejection(headers: ["host": "localhost:8765", "content-type": "application/json"], method: "POST", allowedHosts: allowed) == nil,
          "loopback host admitted")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765"], method: "POST", allowedHosts: allowed) == "header_bad_content_type",
          "missing Content-Type rejected (curl must declare JSON)")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "application/x-www-form-urlencoded"], method: "POST", allowedHosts: allowed) == "header_bad_content_type",
          "form-POST content type rejected")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "APPLICATION/JSON; charset=utf-8"], method: "POST", allowedHosts: allowed) == nil,
          "Content-Type match is case-insensitive with charset")
    check(OPDRemoteServer.headerRejection(headers: ["host": "evil.example:8765", "content-type": "application/json"], method: "POST", allowedHosts: allowed) == "header_bad_host",
          "foreign Host rejected")
    check(OPDRemoteServer.headerRejection(headers: ["content-type": "application/json"], method: "POST", allowedHosts: allowed) == "header_bad_host",
          "missing Host rejected")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "application/json", "origin": "http://evil.example"], method: "POST", allowedHosts: allowed) == "header_bad_origin",
          "cross-site Origin rejected")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "application/json", "origin": "http://10.0.0.5:8765", "sec-fetch-site": "same-origin"], method: "POST", allowedHosts: allowed) == nil,
          "same-origin Origin + Sec-Fetch-Site admitted")
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "application/json", "origin": "http://10.0.0.5:8765", "sec-fetch-site": "cross-site"], method: "POST", allowedHosts: allowed) == "header_bad_site",
          "contradicting Sec-Fetch-Site rejected")
    // file:// harness shape: Origin "null" stays usable (Sec-Fetch-Site not consulted).
    check(OPDRemoteServer.headerRejection(headers: ["host": "10.0.0.5:8765", "content-type": "application/json", "origin": "null"], method: "POST", allowedHosts: allowed) == nil,
          "file:// harness (Origin null) admitted")
    // GETs are exempt: the page itself is a document navigation.
    check(OPDRemoteServer.headerRejection(headers: [:], method: "GET", allowedHosts: allowed) == nil,
          "GET requests exempt (no header checks)")
    // urlHost / allowedHosts pure seams.
    check(OPDRemoteServer.urlHost("http://OPPO-Pad-Mini.local:8765/") == "oppo-pad-mini.local", "urlHost strips port + lowercases")
    check(OPDRemoteServer.urlHost("http://10.0.0.5:8765/") == "10.0.0.5", "urlHost LAN IP")
    check(OPDRemoteServer.urlHost("https://10.0.0.5/") == nil, "urlHost rejects non-http schemes")
    check(OPDRemoteServer.urlHost("10.0.0.5") == nil, "urlHost rejects bare hosts")
    let hosts = OPDRemoteServer.allowedHosts(port: 8765)
    check(hosts.contains("oppo-pad-mini.local") && hosts.contains("localhost") && hosts.contains("127.0.0.1"),
          "allowedHosts includes mDNS + loopback")
    // sourceID: .name host case + nil fallback.
    let named: NWEndpoint = .hostPort(host: .name("10.0.0.5", nil), port: 8765)
    check(OPDRemoteServer.sourceID(from: named) == "10.0.0.5", "sourceID keyed by .name host")
    check(OPDRemoteServer.sourceID(from: nil) == "unknown", "sourceID nil endpoint → unknown bucket")
}

@main
struct RemoteProtoSwiftTestMain {
    static func main() {
        testUsageMappingAgainstHIDSpec()
        testModifierBits()
        testTokenValidation()
        testDecodeSingleEvent()
        testDecodeErrors()
        testDecodeBatch()
        testLocalToggle()
        testPortFormatting()
        testMdnsURL()
        testStatusFocus()
        testStatusWaiters()
        testStatusHeldFlag()
        testPhoneURLReachability()
        testInjectionPlans()
        testFraming()
        testLifecycleStop()
        testLifecycleGeneration()
        testOwnerDecision()
        testRateLimit()
        testHeaderRejection()

        let focusFence = OPDRemoteServer()
        var focusClears = 0
        focusFence.onEvents = { events in
            if events == [.clear] { focusClears += 1 }
            return true
        }
        focusFence.focusToken = "A"
        _ = focusFence.focusToken
        focusFence.focusToken = "B"
        _ = focusFence.focusToken
        check(focusClears == 2, "each changed focus cancels admitted old-field plans")
        focusFence.focusToken = "B"
        _ = focusFence.focusToken
        check(focusClears == 2, "repeating one token does not cancel valid current-field input")
        check(OPDRemoteServer.inputRejection(localMode: false, requestedFocus: "A", currentFocus: "B") == "focus_changed",
              "stale-focus POST cannot inject after the field boundary")
        check(OPDRemoteServer.inputRejection(localMode: true, requestedFocus: "B", currentFocus: "B") == "local_mode",
              "late phone input cannot reclaim sticky tablet mode")
        check(OPDRemoteServer.inputRejection(localMode: false, requestedFocus: "B", currentFocus: "B") == nil,
              "current-field phone input remains admissible")
        // M20 (maintainer review, P0): per-source-IP bounded buckets + global
        // exponential backoff, driven with an injected clock.
        let budget = OPDRemoteServer()
        let epoch = Date(timeIntervalSince1970: 100)
        for _ in 0..<1000 { _ = budget.validateCredentialLocked(attempted: "wrong", ip: "10.0.0.5", now: epoch) }
        check(budget.badTokenBucketCount <= OPDRemoteServer.badTokenLimit,
              "one source's churn cannot grow its bucket beyond the attempt budget")
        let churn = OPDRemoteServer()
        for n in 0..<200 { _ = churn.validateCredentialLocked(attempted: "wrong", ip: "10.0.\(n / 250).\(n % 250)", now: epoch) }
        check(churn.bucketedIPCount <= OPDRemoteServer.maxBucketedIPs,
              "multi-source churn stays bounded to the bucket-map cap")
        let expiry = OPDRemoteServer()
        expiry.token = "K7QM2XRA"
        check(expiry.token == "K7QM2XRA", "token setter lands before the expiry vector reads it")
        for n in 0..<6 { _ = expiry.validateCredentialLocked(attempted: "wrong", ip: "10.0.3.\(n)", now: epoch) }
        check(expiry.badTokenBucketCount == 6, "failures are recorded per source")
        _ = expiry.validateCredentialLocked(attempted: "K7QM2XRA", ip: "10.0.3.0", now: epoch.addingTimeInterval(61))
        check(expiry.badTokenBucketCount == 0, "expired failures are reclaimed on the next attempt")

        // Backoff timeline (trip at t0+4 → window until t0+64):
        let backoff = OPDRemoteServer()
        backoff.token = "K7QM2XRA"
        check(backoff.token == "K7QM2XRA", "token setter lands before the budget vectors read it")
        let t0 = Date(timeIntervalSince1970: 1000)
        for i in 0..<4 {
            check(backoff.validateCredentialLocked(attempted: "wrong", ip: "10.0.0.9", now: t0.addingTimeInterval(Double(i))) == .badToken,
                  "failures 1–4 inside the window are plain bad tokens")
        }
        if case .rateLimited(let r) = backoff.validateCredentialLocked(attempted: "wrong", ip: "10.0.0.9", now: t0.addingTimeInterval(4)) {
            check(r >= 59.9 && r <= 60.1, "the 5th failure trips the bucket → 60 s global backoff")
        } else {
            check(false, "the 5th failure trips the bucket → 60 s global backoff")
        }
        if case .rateLimited(let r) = backoff.validateCredentialLocked(attempted: "K7QM2XRA", ip: "10.0.0.9", now: t0.addingTimeInterval(34)) {
            check(r >= 29.9 && r <= 30.1, "the CORRECT token during backoff is still refused (retry_after counts down)")
        } else {
            check(false, "the CORRECT token during backoff is still refused (retry_after counts down)")
        }
        // After the window expires, failures resume; the NEXT 5 trip again with
        // trips=2 → doubled backoff (no success reset in between).
        for i in 0..<4 {
            _ = backoff.validateCredentialLocked(attempted: "wrong", ip: "10.0.0.9", now: t0.addingTimeInterval(64 + Double(i)))
        }
        if case .rateLimited(let r) = backoff.validateCredentialLocked(attempted: "wrong", ip: "10.0.0.9", now: t0.addingTimeInterval(68)) {
            check(r >= 119.9 && r <= 120.1, "the second trip doubles the backoff (60 s → 120 s)")
        } else {
            check(false, "the second trip doubles the backoff (60 s → 120 s)")
        }
        check(backoff.validateCredentialLocked(attempted: "K7QM2XRA", ip: "10.0.0.9", now: t0.addingTimeInterval(189)) == .ok,
              "after the doubled window the correct token is accepted (trips reset)")
        check(backoff.badTokenBucketCount == 0, "success clears the source's bucket")

        // /status carries the sanitized failure counters.
        let countersJSON = OPDRemoteServer.statusJSON(ownerID: nil, ownerName: "", pageVersion: nil,
                                                      manualAccept: false, accepted: false, localMode: false,
                                                      tabletID: "ab12", focusToken: "1:1",
                                                      counters: ["header_bad_host": 2])
        let countersObj = (try? JSONSerialization.jsonObject(with: countersJSON)) as? [String: Any]
        check((countersObj?["counters"] as? [String: Any])?["header_bad_host"] as? Int == 2,
              "status JSON carries the sanitized failure counters")
        if failures > 0 {
            fputs("\(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: remote_proto_swift_test (\(assertions) assertions, 20 suites + auth churn/backoff: HID-spec usage map + mods + token + single-event decode + fail-closed errors + batch + local toggle + port formatting + mDNS URL rendering + status focus token + long-poll waiter table + held flag + phone URL reachability + injection plans + HTTP framing + lifecycle stop + lifecycle generation + owner decision + bad-credential rate limit + cross-site header guard + per-IP bounded buckets + exponential backoff GREEN)")
    }
}
