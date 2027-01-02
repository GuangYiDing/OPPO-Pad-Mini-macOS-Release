// SPDX-License-Identifier: BSD-2-Clause-Patent
// L1 Real-Source Swift Automated Unit Test for OPDKeyboardEngine.swift (wired into Gate C).
// Compiles production tools/tablet/OPDTouchControl/Keyboard/OPDKeyboardEngine.swift directly!

import CoreGraphics
import Foundation

func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        exit(1)
    }
}

func buildIPadMiniKeyplane() -> [OPDEngineKeyRect] {
    var keys: [OPDEngineKeyRect] = []
    let row1: [(String, String)] = [
        ("q","1"),("w","2"),("e","3"),("r","4"),("t","5"),
        ("y","6"),("u","7"),("i","8"),("o","9"),("p","0")
    ]
    let row2: [(String, String)] = [
        ("a","@"),("s","#"),("d","$"),("f","&"),("g","*"),
        ("h","("),("j",")"),("k","'"),("l","\"")
    ]
    let row3: [(String, String)] = [
        ("z","%"),("x","-"),("c","+"),("v","="),("b","/"),
        ("n",";"),("m",":"),(",","!"),(".","?")
    ]
    for (i, (ch, fl)) in row1.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 3.0 + CGFloat(i) * 66.5, y: 7.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "backspace", primaryChar: "backspace", isBackspace: true,
        hitFrame: CGRect(x: 668.0, y: 7.0, width: 79.0, height: 64.5)
    ))
    for (i, (ch, fl)) in row2.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 29.5 + CGFloat(i) * 66.5, y: 71.5, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "return", primaryChar: "\n", isReturn: true,
        hitFrame: CGRect(x: 628.0, y: 71.5, width: 119.0, height: 64.5)
    ))
    keys.append(OPDEngineKeyRect(
        id: "shift", primaryChar: "shift", isShift: true,
        hitFrame: CGRect(x: 3.0, y: 136.0, width: 66.5, height: 64.5)
    ))
    for (i, (ch, fl)) in row3.enumerated() {
        let isL = ch.first?.isLetter == true
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: isL,
            hitFrame: CGRect(x: 69.5 + CGFloat(i) * 66.5, y: 136.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "space", primaryChar: " ", isSpace: true,
        hitFrame: CGRect(x: 210.0, y: 200.5, width: 330.0, height: 64.5)
    ))
    return keys
}

func centerOf(_ id: String, in keys: [OPDEngineKeyRect]) -> CGPoint {
    guard let k = keys.first(where: { $0.id == id }) else { fatalError("missing key \(id)") }
    return CGPoint(x: k.hitFrame.midX, y: k.hitFrame.midY)
}

func replayOverlapping(_ text: String, keys: [OPDEngineKeyRect], overlapSec: Double = 0.025, stepSec: Double = 0.055) -> String {
    let sm = OPDKeyStrokeStateMachine(config: OPDEngineConfig(enableDynamicHitBias: false))
    sm.config.enableDoubleSpacePeriod = false
    var emitted = ""
    func collect(_ acts: [OPDEngineAction]) {
        for a in acts {
            switch a {
            case let .emitChar(_, c, _, _): emitted.append(c)
            case .emitSpace: emitted.append(" ")
            default: break
            }
        }
    }
    var t = 1.0
    let chars = Array(text)
    for (idx, ch) in chars.enumerated() {
        let id = (ch == " ") ? "space" : String(ch)
        let pt = centerOf(id, in: keys)
        collect(sm.handleTouchDown(touchID: idx + 1, point: pt, timestamp: t, keys: keys))
        if idx > 0 {
            let prevId = (chars[idx - 1] == " ") ? "space" : String(chars[idx - 1])
            collect(sm.handleTouchUp(touchID: idx, point: centerOf(prevId, in: keys), timestamp: t + overlapSec, keys: keys))
        }
        t += stepSec
    }
    if let last = chars.last {
        let lastId = (last == " ") ? "space" : String(last)
        collect(sm.handleTouchUp(touchID: chars.count, point: centerOf(lastId, in: keys), timestamp: t + overlapSec, keys: keys))
    }
    return emitted
}

func testDynamicHitTestingAndDefaults(_ keys: [OPDEngineKeyRect]) {
    // Default config MUST have enableDynamicHitBias == false
    let defCfg = OPDEngineConfig()
    check(!defCfg.enableDynamicHitBias, "Default OPDEngineConfig.enableDynamicHitBias must be false")

    // With default OFF, tapping 1.5 pt inside 'r' hits 'r' (zero hijack!)
    let boundaryER = CGPoint(x: 204.0, y: 36.0)
    let hitOff = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: defCfg)
    check(hitOff?.id == "r", "With bias OFF, expected 'r', got \(hitOff?.id ?? "nil")")

    // With explicit bias ON, bigram expansion still works as designed
    let onCfg = OPDEngineConfig(enableDynamicHitBias: true)
    let hitAfterTH = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: onCfg)
    check(hitAfterTH?.id == "e", "With bias ON, expected 'e' after 'th', got \(hitAfterTH?.id ?? "nil")")

    let clearR = OPDDynamicHitTester.hitTest(point: centerOf("r", in: keys), keys: keys, recentContext: "th", config: onCfg)
    check(clearR?.id == "r", "Interior tap on 'r' must never be hijacked")

    let boundaryYU = CGPoint(x: 400.5, y: 36.0)
    let hitAfterQ = OPDDynamicHitTester.hitTest(point: boundaryYU, keys: keys, recentContext: "q", config: onCfg)
    check(hitAfterQ?.id == "u", "With bias ON, expected 'u' after 'q', got \(hitAfterQ?.id ?? "nil")")
}

func testRolloverFastTwoThumbTyping(_ keys: [OPDEngineKeyRect]) {
    // 10+ overlapping trajectories including the infamous "the cat" -> "thec at" spacebar swap!
    let phrases = [
        "hello",
        "the cat",
        "the quick brown fox",
        "hello world",
        "nihaoshijie",
        "zhongguo",
        "jintiantianqizhenhao",
        "a b c d e f",
        "apple ipad macos",
        "keyboard input test",
    ]
    for p in phrases {
        let got = replayOverlapping(p, keys: keys, overlapSec: 0.030, stepSec: 0.048)
        check(got == p, "Rollover expected '\(p)', got '\(got)'")
    }

    // 3-finger simultaneous rollover: 't' down, 'h' down (commits 't'), 'e' down (commits 'h'), lift all -> 'the'
    let sm = OPDKeyStrokeStateMachine()
    var out = ""
    func add(_ acts: [OPDEngineAction]) {
        for a in acts { if case let .emitChar(_, c, _, _) = a { out.append(c) } }
    }
    add(sm.handleTouchDown(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.00, keys: keys))
    add(sm.handleTouchDown(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.02, keys: keys))
    add(sm.handleTouchDown(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.04, keys: keys))
    add(sm.handleTouchUp(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.06, keys: keys))
    add(sm.handleTouchUp(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.07, keys: keys))
    add(sm.handleTouchUp(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.08, keys: keys))
    check(out == "the", "3-finger rollover expected 'the', got '\(out)'")
}

func testReturnNeedsItsOwnRelease(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    let ret = centerOf("return", in: keys)
    let letter = centerOf("l", in: keys)
    func overlap() {
        check(sm.handleTouchDown(touchID: 1, point: ret, timestamp: 1, keys: keys).isEmpty, "Return on down")
        check(sm.handleTouchDown(touchID: 2, point: letter, timestamp: 1.032, keys: keys).isEmpty,
              "Another finger committed Return before its own release")
    }
    overlap()
    sm.handleTouchCancel(touchID: 1)
    sm.handleTouchCancel(touchID: 2)
    check(sm.typedBuffer.isEmpty && !sm.shiftEngaged, "Cancelled Return changed context")

    // The second finger can lift first. Capitalization must wait for the
    // decision on Return, just like the actual character.
    overlap()
    check(sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys).isEmpty &&
          sm.typedBuffer.isEmpty, "Letter overtook Return")
    let confirmed = sm.handleTouchUp(touchID: 1, point: ret, timestamp: 1.08, keys: keys)
    check(confirmed == [.emitReturn, .requestAutoCapitalize(true),
                        .emitChar(keyID: "l", char: "L", isFlick: false, uppercase: true), .requestAutoCapitalize(false)] &&
          sm.typedBuffer == "\nL", "Return and letter out of order: \(confirmed)")

    sm.clearContext()
    overlap()
    _ = sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys)
    let away = CGPoint(x: ret.x - 100, y: ret.y)
    let slidOff = sm.handleTouchUp(touchID: 1, point: away, timestamp: 1.08, keys: keys)
    check(slidOff == [.emitChar(keyID: "l", char: "l", isFlick: false, uppercase: false)] &&
          sm.typedBuffer == "l", "Sliding off Return must keep only the confirmed letter")
    // The center of the adjacent row is closer than the generic 78 pt
    // slide-off threshold, especially on a compact keyboard.
    let above = CGPoint(x: ret.x, y: centerOf("backspace", in: keys).y)
    _ = sm.handleTouchDown(touchID: 1, point: ret, timestamp: 1.1, keys: keys)
    check(sm.handleTouchUp(touchID: 1, point: above, timestamp: 1.18, keys: keys).isEmpty,
          "Releasing over an adjacent row submitted Return")

    // Return, letter, Return. Resolving one must not confirm the other.
    overlap()
    check(sm.handleTouchDown(touchID: 3, point: ret, timestamp: 1.06, keys: keys).isEmpty,
          "Second Return bypassed the first")
    check(sm.handleTouchUp(touchID: 3, point: ret, timestamp: 1.08, keys: keys).isEmpty,
          "Later Return escaped out of order")
    check(sm.handleTouchCancel(touchID: 1) == [.emitChar(keyID: "l", char: "l", isFlick: false, uppercase: false),
                                               .emitReturn, .requestAutoCapitalize(true)], "Wrong Return cancelled")
    check(sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.1, keys: keys).isEmpty, "Letter committed twice")

    // Backspace normally fires on down. Do not send or accumulate repeats
    // while waiting, even if the word acceleration delay has elapsed.
    let bs = centerOf("backspace", in: keys)
    sm.setExternalContext("one two!")
    _ = sm.handleTouchDown(touchID: 3, point: ret, timestamp: 2, keys: keys)
    check(sm.handleTouchDown(touchID: 4, point: bs, timestamp: 2.03, keys: keys).isEmpty, "Early delete")
    check(sm.handleBackspaceRepeatTick(timestamp: 3.3) == nil && sm.typedBuffer == "one two!",
          "Auto-repeat overtook Return")
    check(sm.handleTouchCancel(touchID: 3) == [.emitBackspace(wordLevel: false)] &&
          sm.typedBuffer == "one two", "Cancelling Return lost or repeated Backspace")
    check(sm.handleBackspaceRepeatTick(timestamp: 3.36) == .emitBackspace(wordLevel: false),
          "Waiting for Return accelerated Backspace to word delete")
    sm.handleTouchCancel(touchID: 4)
    check(sm.handleBackspaceRepeatTick(timestamp: 3.42) == nil && sm.typedBuffer == "one tw",
          "Stale timer deleted after cancel")

    overlap()
    _ = sm.handleTouchUp(touchID: 2, point: letter, timestamp: 1.05, keys: keys)
    sm.reset()
    check(sm.handleTouchUp(touchID: 1, point: ret, timestamp: 1.08, keys: keys).isEmpty, "Late release after reset")
    _ = sm.handleTouchDown(touchID: 1, point: ret, timestamp: 4, keys: keys)
    check(sm.handleTouchUp(touchID: 1, point: ret, timestamp: 4.08, keys: keys) ==
          [.emitReturn, .requestAutoCapitalize(true)], "Reset leaked pending input into the next tap")
}

func testHidStateComposerZeroOverwrite() {
    var comp = OPDHidStateComposer()
    // Hold Cmd (0x08) + key 'a' (0x04)
    comp.setHeld(mods: 0x08, keys: [0x04])
    check(comp.effectiveReport() == OPDHidReport(mods: 0x08, keys: [0x04]), "Held report mismatch")
    // Begin pulsing space (0x2C): must NOT drop held 'a' or Cmd!
    comp.beginPulse(mods: 0x00, usage: 0x2C)
    let during = comp.effectiveReport()
    check(during.mods == 0x08 && during.keys == [0x04, 0x2C], "Pulse overwrote held keys: \(during)")
    // End pulse: 'a' stays smoothly held without ever having been released & re-pressed!
    comp.endPulse()
    check(comp.effectiveReport() == OPDHidReport(mods: 0x08, keys: [0x04]), "Post-pulse mismatch")
    comp.clearAll()
    check(comp.effectiveReport() == .empty, "ClearAll mismatch")
}

func testChineseTerminalPasswordGuards(_ keys: [OPDEngineKeyRect]) {
    let aPt = centerOf("a", in: keys)
    let spPt = centerOf("space", in: keys)
    let retPt = centerOf("return", in: keys)
    let bsPt = centerOf("backspace", in: keys)

    for (label, setup) in [
        ("Chinese", { (sm: OPDKeyStrokeStateMachine) in sm.isChineseActive = true }),
        ("Terminal", { (sm: OPDKeyStrokeStateMachine) in sm.isTerminalOrCode = true }),
        ("Password", { (sm: OPDKeyStrokeStateMachine) in sm.isPasswordField = true }),
    ] {
        let sm = OPDKeyStrokeStateMachine()
        setup(sm)
        _ = sm.handleTouchDown(touchID: 1, point: aPt, timestamp: 1.0, keys: keys)
        _ = sm.handleTouchUp(touchID: 1, point: aPt, timestamp: 1.05, keys: keys)
        _ = sm.handleTouchDown(touchID: 2, point: spPt, timestamp: 1.12, keys: keys)
        _ = sm.handleTouchUp(touchID: 2, point: spPt, timestamp: 1.16, keys: keys)
        _ = sm.handleTouchDown(touchID: 3, point: spPt, timestamp: 1.24, keys: keys)
        let sp2 = sm.handleTouchUp(touchID: 3, point: spPt, timestamp: 1.28, keys: keys)
        check(!sp2.contains(.emitDoubleSpacePeriod), "\(label): double-space must NOT emit period!")
        check(sp2 == [.emitSpace], "\(label): second space must emit .emitSpace")

        _ = sm.handleTouchDown(touchID: 4, point: retPt, timestamp: 1.40, keys: keys)
        let rActs = sm.handleTouchUp(touchID: 4, point: retPt, timestamp: 1.44, keys: keys)
        check(!rActs.contains(.requestAutoCapitalize(true)), "\(label): return must NOT arm auto-cap!")
    }

    // Password field Backspace guard (Red -> Green):
    // macOS NSSecureTextField ignores Option+Backspace (deleteWordBackward:), so neither
    // long-press Backspace repeat (>1.05s) nor left-swipe on Backspace may escalate to wordLevel=true.
    do {
        let pwSm = OPDKeyStrokeStateMachine()
        pwSm.isPasswordField = true
        pwSm.setExternalContext("secret123")
        let d0 = pwSm.handleTouchDown(touchID: 20, point: bsPt, timestamp: 5.0, keys: keys)
        check(d0 == [.emitBackspace(wordLevel: false)], "Password initial Backspace must be char-level, got \(d0)")
        let repLong = pwSm.handleBackspaceRepeatTick(timestamp: 6.5)
        check(repLong == .emitBackspace(wordLevel: false), "Password long-press Backspace must stay char-level, got \(repLong)")
        let swPw = pwSm.handleTouchMove(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.55, keys: keys)
        check(swPw == [.emitBackspace(wordLevel: false)], "Password left-swipe Backspace must stay char-level, got \(swPw)")
        _ = pwSm.handleTouchUp(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.60, keys: keys)
    }

    // Backspace & clearContext sync typedBuffer accurately
    let sm = OPDKeyStrokeStateMachine()
    for (i, ch) in ["h", "e", "l", "x"].enumerated() {
        _ = sm.handleTouchDown(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1, keys: keys)
        _ = sm.handleTouchUp(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1 + 0.04, keys: keys)
    }
    check(sm.typedBuffer == "helx", "Expected buffer 'helx'")
    _ = sm.handleTouchDown(touchID: 9, point: bsPt, timestamp: 0.5, keys: keys)
    _ = sm.handleTouchUp(touchID: 9, point: bsPt, timestamp: 0.54, keys: keys)
    check(sm.typedBuffer == "hel", "Backspace must sync typedBuffer to 'hel', got '\(sm.typedBuffer)'")
    sm.replaceTrailingContext(deleteCount: 3, replacement: "hello ")
    check(sm.typedBuffer == "hello ", "replaceTrailingContext mismatch: '\(sm.typedBuffer)'")
    sm.clearContext()
    check(sm.typedBuffer.isEmpty, "clearContext must empty buffer")
}

func testKeyFlickSwipeDeleteAndModifiers(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    // 1. Downward flick on 'q' -> '1' (16 pt, ±35°, zero Backspace hack!)
    let qPt = centerOf("q", in: keys)
    let a0 = sm.handleTouchDown(touchID: 10, point: qPt, timestamp: 1.0, keys: keys)
    check(a0.isEmpty, "Touch down must wait before commit")
    let a1 = sm.handleTouchMove(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 18), timestamp: 1.08, keys: keys)
    check(a1 == [.emitChar(keyID: "q", char: "1", isFlick: true, uppercase: false)], "Expected flick '1', got \(a1)")
    let a2 = sm.handleTouchUp(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 20), timestamp: 1.11, keys: keys)
    check(a2.isEmpty, "Already committed flick must not double-emit on up")

    // 2. Slide-off cancel (> 78 pt away) emits nothing!
    _ = sm.handleTouchDown(touchID: 12, point: qPt, timestamp: 2.0, keys: keys)
    let cancelActs = sm.handleTouchUp(touchID: 12, point: CGPoint(x: qPt.x, y: qPt.y - 110), timestamp: 2.1, keys: keys)
    check(cancelActs.isEmpty, "Slide-off cancel must emit nothing, got \(cancelActs)")

    // 3. Backspace left-swipe batch word deletion
    let bsPt = centerOf("backspace", in: keys)
    sm.setExternalContext("hello world ")
    _ = sm.handleTouchDown(touchID: 15, point: bsPt, timestamp: 3.0, keys: keys)
    let sw1 = sm.handleTouchMove(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.08, keys: keys)
    check(sw1 == [.emitBackspace(wordLevel: true)], "Backspace left-swipe must emit word-level delete, got \(sw1)")
    _ = sm.handleTouchUp(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.12, keys: keys)

    // Four small round trips must not add up to a word. Only new leftward
    // distance counts, including after crossing the first 32 pt boundary.
    sm.setExternalContext("one two three!")
    let first = sm.handleTouchDown(touchID: 16, point: bsPt, timestamp: 3.2, keys: keys)
    check(first == [.emitBackspace(wordLevel: false)], "Backspace must still delete one character on down")
    var time = 3.2
    func moveLeft(_ distance: CGFloat, dy: CGFloat = 0) -> [OPDEngineAction] {
        time += 0.016
        let point = CGPoint(x: bsPt.x - distance, y: bsPt.y + dy)
        return sm.handleTouchMove(touchID: 16, point: point, timestamp: time, keys: keys)
    }
    for _ in 0..<4 {
        check(moveLeft(8).isEmpty && moveLeft(0).isEmpty, "Backspace jitter deleted a word")
    }
    check(moveLeft(31).isEmpty && sm.typedBuffer == "one two three", "No word below the threshold")
    check(moveLeft(32) == [.emitBackspace(wordLevel: true)] && sm.typedBuffer == "one two ", "First word")
    check(moveLeft(0).isEmpty && moveLeft(63).isEmpty, "Revisiting the first step deleted twice")
    check(moveLeft(64) == [.emitBackspace(wordLevel: true)] && sm.typedBuffer == "one ", "Second word")
    check(moveLeft(100, dy: 40).isEmpty && moveLeft(100).isEmpty, "Vertical travel counted as a swipe")
    sm.handleTouchCancel(touchID: 16)

    // 4. Modifier 3-state tracker
    var mt = OPDModifierTracker()
    check(mt.toggleTap(bit: 0x08, timestamp: 1.0) == .oneShot, "1st tap -> oneShot")
    check(mt.toggleTap(bit: 0x08, timestamp: 1.2) == .locked, "2nd tap within 360ms -> locked")
    check(mt.toggleTap(bit: 0x08, timestamp: 2.0) == .off, "3rd tap -> off")
    _ = mt.toggleTap(bit: 0x02, timestamp: 3.0)
    check(mt.consumeOneShots() && mt.state(for: 0x02) == .off, "consumeOneShots must clear oneShot")
}

func testErgonomicsDoubleSpaceAutoCapAndWordBackspace(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    let aPt = centerOf("a", in: keys)
    let spPt = centerOf("space", in: keys)
    let bsPt = centerOf("backspace", in: keys)

    _ = sm.handleTouchDown(touchID: 1, point: aPt, timestamp: 1.0, keys: keys)
    _ = sm.handleTouchUp(touchID: 1, point: aPt, timestamp: 1.05, keys: keys)
    _ = sm.handleTouchDown(touchID: 2, point: spPt, timestamp: 1.12, keys: keys)
    check(sm.handleTouchUp(touchID: 2, point: spPt, timestamp: 1.16, keys: keys) == [.emitSpace], "First space")
    _ = sm.handleTouchDown(touchID: 3, point: spPt, timestamp: 1.28, keys: keys)
    let sp2 = sm.handleTouchUp(touchID: 3, point: spPt, timestamp: 1.32, keys: keys)
    check(sp2.contains(.emitDoubleSpacePeriod) && sp2.contains(.requestAutoCapitalize(true)), "Double-space period")

    _ = sm.handleTouchDown(touchID: 4, point: aPt, timestamp: 1.50, keys: keys)
    let capA = sm.handleTouchUp(touchID: 4, point: aPt, timestamp: 1.55, keys: keys)
    check(capA.contains(.emitChar(keyID: "a", char: "A", isFlick: false, uppercase: true)), "Auto-cap A")
    check(capA.contains(.requestAutoCapitalize(false)), "Auto-cap disarm")

    sm.setLayerIsNonLetters(true)
    _ = sm.handleTouchDown(touchID: 5, point: spPt, timestamp: 2.0, keys: keys)
    check(sm.handleTouchUp(touchID: 5, point: spPt, timestamp: 2.05, keys: keys).contains(.requestReturnToLettersLayer), "123->ABC")

    sm.setExternalContext("one two three!!")
    _ = sm.handleTouchDown(touchID: 6, point: bsPt, timestamp: 3.0, keys: keys)
    check(sm.handleBackspaceRepeatTick(timestamp: 3.5) == .emitBackspace(wordLevel: false), "0.5s char BS")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.3) == .emitBackspace(wordLevel: true), "1.3s word BS")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.355) == nil && sm.typedBuffer == "one two ",
          "Throttled word repeat changed context without sending a key")
    check(sm.handleBackspaceRepeatTick(timestamp: 4.41) == .emitBackspace(wordLevel: true) &&
          sm.typedBuffer == "one ", "Word repeat didn't resume on the next tick")
}

func testFloatingKeyboardQuadrantAvoidance() {
    let screen = CGRect(x: 0, y: 0, width: 672, height: 980) // below 28pt menu bar
    let floatSize = CGSize(width: 340, height: 258)

    // 1. Floating quadrant selection avoids focused rect in bottom-right
    let brFocus = CGRect(x: 450, y: 40, width: 200, height: 100)
    let flOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: brFocus, floatingSize: floatSize, visibleScreenFrame: screen)
    let flRect = CGRect(origin: flOrigin, size: floatSize)
    check(!flRect.intersects(brFocus), "Floating keyboard must avoid bottom-right focus, got \(flRect)")

    // 2. Empty focused rect defaults to bottom-right quadrant
    let emptyOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: .zero, floatingSize: floatSize, visibleScreenFrame: screen)
    check(emptyOrigin.x > screen.midX - 50 && emptyOrigin.y <= 20, "Empty focus should prefer bottom-right, got \(emptyOrigin)")

    // 3. Docked window occlusion planner (Top-Left AX coords):
    //    screen visible = y 28..672 (landscape 1008x672), keyboard = y 390..672
    let visTL = CGRect(x: 0, y: 28, width: 1008, height: 644)
    let kbdTL = CGRect(x: 0, y: 390, width: 1008, height: 282)

    // 3a. Caret already above keyboard -> nil (no window movement)
    let topWin = CGRect(x: 50, y: 40, width: 700, height: 600)
    let topCaret = CGRect(x: 100, y: 120, width: 10, height: 20)
    check(OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: topWin, targetRect: topCaret, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    ) == nil, "Unoccluded caret must not move window")

    // 3b. Floating/mid window with headroom -> pure shift up, preserves original height
    let midWin = CGRect(x: 100, y: 240, width: 700, height: 320)
    let midCaret = CGRect(x: 140, y: 430, width: 10, height: 20) // maxY=450, safeBottom=378, need=72
    let shifted = OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: midWin, targetRect: midCaret, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    )
    check(shifted != nil, "Occluded mid window should shift up")
    if let s = shifted {
        check(abs(s.height - midWin.height) < 1.0, "Pure shift must preserve height, got \(s)")
        check(s.minY <= midWin.minY - 70.0, "Window should shift up by ~72pt, got \(s)")
    }

    // 3c. Maximized Terminal window (caret at bottom) -> shrinks height so bottom sits flush above keyboard
    let maxWin = CGRect(x: 0, y: 28, width: 1008, height: 644)
    let termCaret = CGRect(x: 20, y: 630, width: 10, height: 20)
    let shrunk = OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: maxWin, targetRect: termCaret, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    )
    check(shrunk != nil, "Maximized terminal with bottom caret must shrink")
    if let s = shrunk {
        check(s.minY == 28, "Maximized window stays at menu bar, got \(s)")
        check(s.maxY <= kbdTL.minY - 12.0 + 1.0, "Shrunk window bottom must sit above keyboard, got \(s)")
        check(s.height >= 220.0, "Shrunk height respects minWindowHeight, got \(s)")
    }

    // 3d. Restore guard: unchanged -> true; manually dragged or resized -> false; empty -> false
    if let s = shrunk {
        check(OPDWindowOcclusionPlanner.shouldRestoreWindow(currentFrame: s, appliedFrame: s),
              "Unchanged window should restore")
        let dragged = CGRect(x: s.minX + 60, y: s.minY, width: s.width, height: s.height)
        check(!OPDWindowOcclusionPlanner.shouldRestoreWindow(currentFrame: dragged, appliedFrame: s),
              "Manually dragged window must NOT be overwritten on restore")
        let resized = CGRect(x: s.minX, y: s.minY, width: s.width, height: s.height + 30)
        check(!OPDWindowOcclusionPlanner.shouldRestoreWindow(currentFrame: resized, appliedFrame: s),
              "Manually resized window must NOT be overwritten on restore")
        check(!OPDWindowOcclusionPlanner.shouldRestoreWindow(currentFrame: .zero, appliedFrame: s),
              "Empty frame must not restore")
    }

    // 3e. Production targetRect == .zero path (full window-bottom clearance for Electron/xterm.js)
    let zeroTargetShrunk = OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: maxWin, targetRect: .zero, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    )
    check(zeroTargetShrunk != nil && zeroTargetShrunk!.maxY <= kbdTL.minY - 12.0 + 1.0,
          "targetRect=.zero must shrink maximized window above keyboard, got \(String(describing: zeroTargetShrunk))")

    // 3f. Multi-monitor isolation: non-overlapping horizontal or vertically stacked monitor below -> nil
    let rightMonitorWin = CGRect(x: 1020, y: 100, width: 700, height: 500)
    check(OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: rightMonitorWin, targetRect: .zero, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    ) == nil, "Window on adjacent horizontal monitor must not be moved")
    let lowerMonitorWin = CGRect(x: 50, y: 700, width: 700, height: 500)
    check(OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: lowerMonitorWin, targetRect: .zero, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    ) == nil, "Window on vertically stacked lower monitor must not be dragged across displays")

    // 3g. minWindowHeight floor when no upward shift is possible -> nil; when shiftUp >= 2 -> best-effort shift
    let tightKbd = CGRect(x: 0, y: 200, width: 1008, height: 472) // safeBottom=188, maxAllowed=160 < 220
    check(OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: maxWin, targetRect: .zero, keyboardFrame: tightKbd, visibleScreenFrame: visTL
    ) == nil, "Must return nil rather than crushing window below minWindowHeight")
    let lowerWin = CGRect(x: 100, y: 120, width: 600, height: 400) // headroom=92 >= 2, maxAllowed=160 < 220
    let bestEffort = OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: lowerWin, targetRect: .zero, keyboardFrame: tightKbd, visibleScreenFrame: visTL
    )
    check(bestEffort != nil && bestEffort!.minY == 28 && bestEffort!.height == 400,
          "When shiftUp >= 2 and cannot shrink below minWindowHeight, should still shift up preserving height")

    // 3h. Activation-filter policy: self-PID, adjusted-PID, and 0-PID must NOT restore; other app DOES restore
    check(!OPDWindowOcclusionPlanner.shouldRestoreOnAppActivation(activatedPID: 100, selfPID: 100, adjustedPID: 200),
          "Activating self (Compose Bar) must not restore adjusted window")
    check(!OPDWindowOcclusionPlanner.shouldRestoreOnAppActivation(activatedPID: 200, selfPID: 100, adjustedPID: 200),
          "Returning to adjusted app must not restore window behind visible keyboard")
    check(!OPDWindowOcclusionPlanner.shouldRestoreOnAppActivation(activatedPID: 0, selfPID: 100, adjustedPID: 200),
          "Zero activatedPID must not trigger restore")
    check(!OPDWindowOcclusionPlanner.shouldRestoreOnAppActivation(activatedPID: 300, selfPID: 100, adjustedPID: 0),
          "Zero adjustedPID must not trigger restore")
    check(OPDWindowOcclusionPlanner.shouldRestoreOnAppActivation(activatedPID: 300, selfPID: 100, adjustedPID: 200),
          "Switching to a different external app must restore adjusted window")

    // 4. Compose Bar layout: sits above docked keyboard; flips cleanly below top-quadrant floating keyboard; portrait & narrow
    let sfCocoa = CGRect(x: 0, y: 0, width: 1008, height: 672)
    let vfCocoa = CGRect(x: 0, y: 71, width: 1008, height: 569) // maxY = 640
    let dockedKbd = CGRect(x: 0, y: 0, width: 1008, height: 336)
    let aboveFrame = OPDComposeBarLayout.windowFrame(
        keyboardFrame: dockedKbd, cardHeight: 52, bleed: 8, screenFrame: sfCocoa, visibleFrame: vfCocoa
    )
    check(aboveFrame.minY + 8 >= dockedKbd.maxY,
          "Docked Compose Bar must sit cleanly above keyboard, got \(aboveFrame)")

    let topFloatKbd = CGRect(x: 640, y: 360, width: 334, height: 260) // maxY=620, headroom=20 < 52
    let flippedFrame = OPDComposeBarLayout.windowFrame(
        keyboardFrame: topFloatKbd, cardHeight: 52, bleed: 8, screenFrame: sfCocoa, visibleFrame: vfCocoa
    )
    check(flippedFrame.maxY - 8 <= topFloatKbd.minY,
          "Top-quadrant floating Compose Bar must flip below keyboard without overlap, got \(flippedFrame)")

    let portraitSF = CGRect(x: 0, y: 0, width: 672, height: 1008)
    let portraitVF = CGRect(x: 0, y: 71, width: 672, height: 905)
    let portraitKbd = CGRect(x: 0, y: 0, width: 672, height: 344)
    let portraitBar = OPDComposeBarLayout.windowFrame(
        keyboardFrame: portraitKbd, cardHeight: 104, bleed: 8, screenFrame: portraitSF, visibleFrame: portraitVF
    )
    check(portraitBar.minY + 8 >= portraitKbd.maxY && portraitBar.maxY <= portraitVF.maxY,
          "Portrait 3-line Compose Bar must fit above keyboard within visibleFrame, got \(portraitBar)")

    // Degenerate narrow screen & non-finite rect safety
    let narrowBar = OPDComposeBarLayout.windowFrame(
        keyboardFrame: CGRect(x: 0, y: 0, width: 100, height: 100),
        cardHeight: 52, bleed: 8,
        screenFrame: CGRect(x: 0, y: 0, width: 20, height: 200),
        visibleFrame: CGRect(x: 0, y: 0, width: 20, height: 200)
    )
    check(narrowBar.width > 0 && narrowBar.height > 0, "Narrow screen must never yield negative Compose Bar width")
    check(OPDWindowOcclusionPlanner.planWindowFrame(
        windowFrame: CGRect(x: CGFloat.nan, y: 40, width: 500, height: 500),
        targetRect: .zero, keyboardFrame: kbdTL, visibleScreenFrame: visTL
    ) == nil, "Non-finite windowFrame must return nil")

    // Exact-mirror direct-touch rect helper
    let dtDocked = OPDComposeBarLayout.directTouchRects(
        basePrimary: dockedKbd, baseSecondary: .zero, composeFrame: aboveFrame, isSplit: false
    )
    check(dtDocked.primary.contains(CGPoint(x: aboveFrame.midX, y: aboveFrame.midY)) &&
          dtDocked.primary.contains(CGPoint(x: dockedKbd.midX, y: dockedKbd.midY)) &&
          dtDocked.secondary == .zero,
          "Docked direct-touch helper must union compose bar cleanly")

    // 4b. Portrait Split Workspace policy & geometry
    check(OPDPortraitSplitPolicy.isActive(enabled: true, isLoginWindow: false, isLockScreen: false, screenSize: CGSize(width: 672, height: 1008), isDockedMode: true),
          "Portrait docked desktop must activate split workspace")
    check(!OPDPortraitSplitPolicy.isActive(enabled: true, isLoginWindow: true, isLockScreen: false, screenSize: CGSize(width: 672, height: 1008), isDockedMode: true),
          "Login-window session must never activate portrait split")
    check(!OPDPortraitSplitPolicy.isActive(enabled: true, isLoginWindow: false, isLockScreen: true, screenSize: CGSize(width: 672, height: 1008), isDockedMode: true),
          "Lock screen must never activate portrait split")
    check(!OPDPortraitSplitPolicy.isActive(enabled: true, isLoginWindow: false, isLockScreen: false, screenSize: CGSize(width: 1008, height: 672), isDockedMode: true),
          "Landscape must not activate portrait split")
    check(!OPDPortraitSplitPolicy.isActive(enabled: true, isLoginWindow: false, isLockScreen: false, screenSize: CGSize(width: 672, height: 1008), isDockedMode: false),
          "Non-docked mode must not activate portrait split")
    let pSplitH = OPDPortraitSplitPolicy.dockedHeight(in: portraitSF)
    check(pSplitH == 316.0, "OPD2515 portrait split docked height should be 316 pt, got \(pSplitH)")
    let drawerF = OPDPortraitSplitPolicy.drawerWindowFrame(above: CGRect(x: 0, y: 0, width: 672, height: 316), screenFrame: portraitSF)
    check(drawerF.minY + 6 >= 316 && drawerF.maxY <= portraitSF.maxY, "Drawer must sit cleanly above portrait keyboard, got \(drawerF)")
    check(OPDPortraitSplitPolicy.shouldSuppressHide(manual: false, force: false, composeVisible: false, composePendingCommit: false, portraitSplitActive: true),
          "Auto-hide must be suppressed in portrait split")
    check(!OPDPortraitSplitPolicy.shouldSuppressHide(manual: true, force: false, composeVisible: false, composePendingCommit: false, portraitSplitActive: true),
          "Manual dismiss must hide temporarily in portrait split")
    check(!OPDPortraitSplitPolicy.shouldSuppressHide(manual: false, force: true, composeVisible: true, composePendingCommit: true, portraitSplitActive: true),
          "Force hide (stop / lock screen) must NEVER be suppressed")

    // 5. Compose commit safety & cancellation gate
    var gate = OPDComposeCommitGate()
    let zeroTok = gate.beginCommit(targetPID: 0)
    check(!gate.canEmitPaste(
        token: zeroTok, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "targetPID == 0 must NEVER permit blind paste into arbitrary app")

    let tok1 = gate.beginCommit(targetPID: 2352)
    check(gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Valid commit with matching resigned target must pass")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: false, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Active self app must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 9999, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Wrong frontmost PID must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: true,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Terminated target app must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: true, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Lock screen must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: true, isPasswordField: false, isComposeBarOpen: false
    ), "SecureEventInput must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: true, isComposeBarOpen: false
    ), "Password field must block paste")
    check(!gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: true
    ), "Reopened Compose Bar must block stale paste")
    let tok2 = gate.beginCommit(targetPID: 2352)
    check(tok2 != tok1 && !gate.canEmitPaste(
        token: tok1, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Superseded token after second beginCommit must block stale paste")
    gate.cancel()
    check(!gate.canEmitPaste(
        token: tok2, appResigned: true, frontmostPID: 2352, targetTerminated: false,
        isLockScreen: false, isSecureInput: false, isPasswordField: false, isComposeBarOpen: false
    ), "Cancelled token must block paste")
}

func testWCAGContrastAndThreeTiers() {
    let extremeBackdrops: [(String, OPDRGBA)] = [
        ("white", OPDRGBA(1, 1, 1)),
        ("black", OPDRGBA(0, 0, 0)),
        ("green", OPDRGBA(0, 0.72, 0.25)),
        ("pink",  OPDRGBA(1, 0.15, 0.45)),
        ("blue",  OPDRGBA(0.05, 0.35, 1.0)),
    ]
    for isDark in [true, false] {
        for isFloating in [true, false] {
            let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
            for (bName, wall) in extremeBackdrops {
                let plate = pal.backdropTint.over(wall)
                let stdBg = pal.standardKeyBg.over(plate)
                let fnBg  = pal.functionKeyBg.over(plate)
                let accBg = pal.accentKeyBg.over(plate)
                let cStd = OPDRGBA.contrastRatio(pal.primaryFg, stdBg)
                let cFn  = OPDRGBA.contrastRatio(pal.primaryFg, fnBg)
                let cAcc = OPDRGBA.contrastRatio(pal.accentFg, accBg)
                let tag = "dark=\(isDark) float=\(isFloating) over \(bName)"
                check(cStd >= 4.5, "\(tag) standard key contrast \(cStd) < 4.5")
                check(cFn  >= 4.5, "\(tag) function key contrast \(cFn) < 4.5")
                check(cAcc >= 4.5, "\(tag) accent key contrast \(cAcc) < 4.5")
                // Verify visual separation between standard and function tiers
                let tierDiff = abs(stdBg.relativeLuminance - fnBg.relativeLuminance)
                check(tierDiff >= 0.04, "\(tag) std/fn luminance separation too small: \(tierDiff)")
            }
        }
    }
}

func testVariantsAndQuickPath(_ keys: [OPDEngineKeyRect]) {
    let eVars = OPDIPadOSVariants.variants(for: "e")
    check(eVars.contains("é") && eVars.contains("è") && eVars.contains("ê"), "Missing 'e' accents")
    let dotVars = OPDIPadOSVariants.variants(for: ".")
    check(dotVars.contains("…") && dotVars.contains(".com"), "Missing '.' variants")
}

func testPresentationModeAndCLISemantics() {
    // 1. CLI explicit mode while hidden with saved default=.docked MUST survive fresh show()
    var st = OPDKeyboardModeState(defaultMode: .docked, presentationMode: .docked)
    st.selectTransient(.floating, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .floating,
          "CLI floating while hidden must not be overwritten by defaultMode=.docked")
    check(st.defaultMode == .docked, "CLI transient selection must not overwrite saved defaultMode")

    st.selectTransient(.split, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .split,
          "CLI split while hidden must not be overwritten by defaultMode=.docked")

    st.selectTransient(.bar, isLockScreen: false)
    check(st.modeForFreshShow(isLockScreen: false) == .bar,
          "CLI bar while hidden must not be overwritten by defaultMode=.docked")

    // 2. Shortcut bar temporary expand -> hide -> fresh show() returns to .bar
    var barState = OPDKeyboardModeState(defaultMode: .bar, presentationMode: .bar, lastFullKeyboardMode: .floating)
    let expanded = barState.expandFromBar(isLockScreen: false)
    check(expanded == .floating && barState.temporarilyExpandedFromBar,
          "Expanding from bar should restore lastFullKeyboardMode and mark temporary")
    // Pinch morph while temporarily expanded preserves pending bar-return and remembers new full mode
    barState.applyPinchMorph(.docked, isLockScreen: false)
    check(barState.lastFullKeyboardMode == .docked && barState.temporarilyExpandedFromBar,
          "Pinch morph while expanded from bar should keep pending bar-return")
    check(barState.modeForFreshShow(isLockScreen: false) == .bar,
          "Fresh desktop show() after temporary bar expansion should return to .bar")
    check(!barState.temporarilyExpandedFromBar, "Pending bar-return should clear after returning to .bar")

    // 3. CLI explicit override after temporary bar expansion cancels bar-return (even for same mode)
    _ = barState.expandFromBar(isLockScreen: false)
    check(barState.presentationMode == .docked && barState.temporarilyExpandedFromBar,
          "Second bar expand should restore updated lastFullKeyboardMode=.docked")
    barState.selectTransient(.docked, isLockScreen: false)
    check(barState.modeForFreshShow(isLockScreen: false) == .docked,
          "Explicit CLI docked after bar expand must cancel pending bar-return")

    _ = barState.expandFromBar(isLockScreen: false)
    barState.selectTransient(.split, isLockScreen: false)
    check(barState.modeForFreshShow(isLockScreen: false) == .split,
          "Explicit CLI split while hidden with defaultMode=.bar must survive fresh show()")

    // 4. Dismiss behavior: collapses to .bar only for desktop defaultMode=.bar with collapseToBar=true
    var dockedUser = OPDKeyboardModeState(defaultMode: .docked, presentationMode: .docked)
    check(!dockedUser.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: false),
          "Existing .docked users must hide directly on dismiss even when collapseToBar is true")

    barState.selectDefault(.bar, isLockScreen: false)
    _ = barState.expandFromBar(isLockScreen: false)
    check(!barState.shouldCollapseToBarOnDismiss(collapseToBar: false, isLockScreen: false),
          "Dismiss must hide when collapseToBar=false")
    check(barState.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: false)
          && barState.presentationMode == .bar,
          "Dismiss must return to .bar when defaultMode=.bar and collapseToBar=true")

    // 5. Lock-screen safety (#246): never enters .bar or .docked, never overwrites desktop defaultMode
    var lockState = OPDKeyboardModeState(defaultMode: .bar, presentationMode: .bar)
    check(lockState.modeForFreshShow(isLockScreen: true) == .floating,
          "Opening the PIN popover over a shortcut bar must keep the compact floating layout")
    check(lockState.modeForFreshShow(isLockScreen: false) == .bar,
          "Unlock must restore the desktop shortcut bar")
    _ = lockState.expandFromBar()
    check(lockState.modeForFreshShow(isLockScreen: true) == .floating && lockState.temporarilyExpandedFromBar,
          "A lock popover must not consume the desktop's pending return to the bar")
    check(lockState.modeForFreshShow(isLockScreen: false) == .bar,
          "The next desktop popup must still return to the bar after locking mid-expansion")
    lockState.selectTransient(.bar, isLockScreen: true)
    check(lockState.presentationMode == .split, "Lock screen must sanitize .bar to .split")
    lockState.selectDefault(.floating, isLockScreen: true)
    check(lockState.presentationMode == .floating && lockState.defaultMode == .bar,
          "Lock-screen mode switch must remain temporary and preserve desktop defaultMode")
    check(!lockState.shouldCollapseToBarOnDismiss(collapseToBar: true, isLockScreen: true),
          "Lock-screen dismiss must never collapse to .bar")
}

// MARK: - Test 12: Post-Dismiss Focus Suppression, Viewport Hit-Rect & Caret Re-Tap Policy
func testFocusSuppressionAndRetapPolicy() {
    let screen = CGRect(x: 0, y: 0, width: 1260, height: 840)

    // A. Viewport hit-rect: Antigravity 40pt textarea inside a padded visual chat box (pt=(384,97) vs rect=(278,133,523,40))
    let antigravityRect = CGRect(x: 278, y: 133, width: 523, height: 40)
    let agHitRect = opdVisibleInputHitRect(focusedFrame: antigravityRect, screenFrame: screen)
    check(agHitRect.contains(CGPoint(x: 384, y: 97)),
          "Compact composer hit-rect must cover lower rounded wrapper padding (384,97)")
    check(!agHitRect.contains(CGPoint(x: 1151, y: 454)),
          "Compact composer hit-rect must NOT cover distant blank space (1151,454)")

    // B. Tall scrollable editor (7240pt TextEdit/Notes document) must clip to visible screen viewport, not return .zero!
    let scrollableEditorRect = CGRect(x: 360, y: -6606, width: 862, height: 7240)
    let editorHitRect = opdVisibleInputHitRect(focusedFrame: scrollableEditorRect, screenFrame: screen)
    check(!editorHitRect.isEmpty, "Tall scrollable AXTextArea must clip to screen viewport")
    check(editorHitRect.contains(CGPoint(x: 600, y: 300)),
          "Clipped scrollable AXTextArea must match taps inside visible editor viewport")

    // C. Whole-window Electron/Chrome AXGroup guard (1260x728 / 1260x639)
    check(opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: 1260, height: 728), screenFrame: screen),
          "Antigravity full-window 1260x728 AXGroup must be rejected as oversized container")
    check(opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 127, width: 1260, height: 639), screenFrame: screen),
          "Chrome full-content 1260x639 AXGroup must be rejected as oversized container")
    check(opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 714, width: 1260, height: 46), screenFrame: screen),
          "Chrome full-width 1260x46 toolbar AXGroup must be rejected as oversized container")
    check(!opdIsOversizedContainerGroup(frame: antigravityRect, screenFrame: screen),
          "Real 523x40 input box must never be rejected as oversized")

    var sup = OPDFocusSuppressionState()
    let h1: UInt = 0x1111
    let h2: UInt = 0x2222
    let hDrift: UInt = 0x9999
    let pidAG: Int32 = 517
    let pidChrome: Int32 = 4270
    let pidWeChat: Int32 = 19389
    let blankPt = CGPoint(x: 1151, y: 454)

    // 1. Manual dismiss suppresses redundant non-tap auto-show on same element (caret stays alive).
    sup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 10.0)
    check(sup.isSuppressed, "Dismissing focused field must arm suppression")
    check(sup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h1, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: false, timestamp: 10.1, lastTapPoint: nil, lastTapTime: 9.0, screenFrame: screen
    ), "Same focused field must remain suppressed")

    // 2. Chrome CFHash drift 422ms after dismiss with NO new user tap must stay suppressed!
    var chromeSup = OPDFocusSuppressionState()
    let chromeBar = CGRect(x: 0, y: 714, width: 1260, height: 46)
    chromeSup.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXGroup", focusedFrame: chromeBar, timestamp: 20.0)
    check(chromeSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXGroup", elemFrame: chromeBar,
        isNewFocusedElement: true, timestamp: 20.422, lastTapPoint: nil, lastTapTime: 18.0, screenFrame: screen
    ), "Chrome spontaneous ax_focus bounce with CFHash drift 422ms after dismiss must stay suppressed")
    check(chromeSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXGroup", elemFrame: chromeBar,
        isNewFocusedElement: true, timestamp: 22.0, lastTapPoint: nil, lastTapTime: 18.0, screenFrame: screen
    ), "Same pid+role+overlapping frame must remain suppressed even after quiet window")

    // 3. Tapping BLANK SPACE keeps suppression active AND blocks Electron blur->refocus bounce!
    check(!sup.evaluateUserTap(tapHitEditable: false, pid: pidAG, hitElementHash: 0, timestamp: 11.0, autoPopupEnabled: true),
          "Tap on blank space must NEVER pop keyboard")
    sup.noteNonEditableFocus(timestamp: 11.03)
    check(sup.isSuppressed, "Transient blur during blank-tap bounce window must keep suppression")
    check(sup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h1, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: false, timestamp: 11.12, lastTapPoint: blankPt, lastTapTime: 11.0, screenFrame: screen
    ), "Electron React refocus bounce right after blank-space tap must stay suppressed")

    // 4. Unsuppressed genuine new ax_focus after tapping Antigravity wrapper padding MUST NOT be blocked!
    var unsup = OPDFocusSuppressionState()
    check(!unsup.evaluateUserTap(tapHitEditable: false, pid: pidAG, hitElementHash: 0, timestamp: 5.0, autoPopupEnabled: true),
          "Initial wrapper tap without AX hit does not pop immediately")
    check(!unsup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h2, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: true, timestamp: 5.02, lastTapPoint: CGPoint(x: 384, y: 97), lastTapTime: 5.0, screenFrame: screen
    ), "Genuine new ax_focus on composer after tapping wrapper padding MUST pop up")
    check(unsup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h1, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: false, timestamp: 5.10, lastTapPoint: blankPt, lastTapTime: 5.0, screenFrame: screen
    ), "Refocus bounce to already-focused field after distant blank tap must stay suppressed")

    // 5. Re-tapping directly on dismissed input box BEFORE 350 ms cooldown must NOT bounce keyboard back.
    check(!sup.evaluateUserTap(tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect, timestamp: 10.20, autoPopupEnabled: true),
          "Re-tap within 350 ms dismiss cooldown must be ignored")
    check(sup.isSuppressed, "Cooldown tap must preserve suppression")

    // 6. Re-tapping dismissed input box when autoPopupEnabled == false respects Settings toggle.
    check(!sup.evaluateUserTap(tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect, timestamp: 12.0, autoPopupEnabled: false),
          "Re-tap must not re-arm when autoPopupEnabled is OFF")
    check(sup.isSuppressed, "Suppression must remain when autoPopupEnabled is OFF")

    // 7. Re-tapping dismissed input box AFTER 350 ms re-pops immediately!
    check(sup.evaluateUserTap(tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect, timestamp: 12.0, autoPopupEnabled: true),
          "Re-tap on dismissed input box after cooldown must immediately re-pop")
    check(!sup.isSuppressed, "Re-tap on input box must clear suppression")

    // 8. Tapping a DIFFERENT editable field clears suppression immediately even within cooldown!
    let otherRect = CGRect(x: 100, y: 600, width: 300, height: 32)
    sup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 30.0)
    check(sup.evaluateUserTap(tapHitEditable: true, pid: pidAG, hitElementHash: h2, hitRole: "AXTextField", hitFrame: otherRect, timestamp: 30.15, autoPopupEnabled: true),
          "Tapping a different editable field must immediately clear suppression and pop up")
    check(!sup.isSuppressed, "Different field tap must leave suppression cleared")

    // 9. AX-opaque app (WeChat, hash==0, pid!=0): dismiss suppresses, blank tap stays hidden, I-beam re-tap re-pops!
    var wxSup = OPDFocusSuppressionState()
    wxSup.noteManualDismiss(pid: pidWeChat, focusedHash: 0, role: "IBeamFallback", focusedFrame: .zero, timestamp: 40.0)
    check(wxSup.isSuppressed, "Dismiss in AX-opaque app must arm suppression on pid")
    check(!wxSup.evaluateUserTap(tapHitEditable: false, pid: pidWeChat, hitElementHash: 0, timestamp: 41.0, autoPopupEnabled: true),
          "Non-IBeam tap in AX-opaque app must stay hidden")
    check(wxSup.evaluateUserTap(tapHitEditable: true, pid: pidWeChat, hitElementHash: 0, hitRole: "IBeamFallback", hitFrame: .zero, timestamp: 41.5, autoPopupEnabled: true),
          "IBeam re-tap in AX-opaque app after cooldown must re-pop")
    check(!wxSup.isSuppressed, "IBeam re-tap must clear suppression")

    // 10. Passive app-switch arming (timestamp = now - 1.0): suppresses stale ax_focus,
    //     yet allows an immediate real tap on the input box with ZERO cooldown!
    var switchSup = OPDFocusSuppressionState()
    let switchTime = 50.0
    switchSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: switchTime - 1.0)
    check(switchSup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h1, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: false, timestamp: switchTime, lastTapPoint: nil, lastTapTime: 48.0, screenFrame: screen
    ), "Stale ax_focus after passive app switch must stay suppressed")
    check(!switchSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: 0, timestamp: switchTime + 0.05, autoPopupEnabled: true
    ), "Blank-space tap after switching back must stay hidden")
    check(switchSup.evaluateUserTap(
        tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect,
        timestamp: switchTime + 0.05, autoPopupEnabled: true
    ), "Immediate real tap on input box after passive app switch must pop with zero cooldown")
    check(!switchSup.isSuppressed, "Immediate input tap must clear passive suppression")

    // 11. Adjacent distinct form fields (12 pt gap, different hash) MUST NOT suppress each other!
    var formSup = OPDFocusSuppressionState()
    let fieldA = CGRect(x: 200, y: 500, width: 320, height: 28)
    let fieldB = CGRect(x: 200, y: 460, width: 320, height: 28)
    formSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 60.0)
    check(!formSup.matchesSuppressed(pid: pidAG, elemHash: h2, role: "AXTextField", elemFrame: fieldB),
          "Adjacent distinct form field 12pt away must NOT match suppressed field")
    check(formSup.evaluateUserTap(
        tapHitEditable: true, pid: pidAG, hitElementHash: h2, hitRole: "AXTextField", hitFrame: fieldB,
        timestamp: 60.10, autoPopupEnabled: true
    ), "Tapping adjacent distinct field within cooldown must clear suppression and pop")
    check(!formSup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h2, role: "AXTextField", elemFrame: fieldB,
        isNewFocusedElement: true, timestamp: 61.5, lastTapPoint: nil, lastTapTime: 59.0, screenFrame: screen
    ), "Tabbing to adjacent distinct field must auto-pop")

    // 12. Time-advance invariance: exact cooldown boundary & post-silence expiry with zero new events.
    var cdSup = OPDFocusSuppressionState()
    cdSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 70.0)
    check(!cdSup.evaluateUserTap(
        tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect,
        timestamp: 70.349, autoPopupEnabled: true
    ), "Re-tap at 349ms (<350ms cooldown) must stay suppressed")
    check(cdSup.evaluateUserTap(
        tapHitEditable: true, pid: pidAG, hitElementHash: h1, hitRole: "AXTextArea", hitFrame: antigravityRect,
        timestamp: 70.350, autoPopupEnabled: true
    ), "Re-tap at exact 350ms cooldown boundary must re-pop")
    var expSup = OPDFocusSuppressionState()
    expSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 80.0)
    _ = expSup.evaluateUserTap(tapHitEditable: false, pid: pidAG, hitElementHash: 0, timestamp: 80.1, autoPopupEnabled: true)
    expSup.noteNonEditableFocus(timestamp: 80.4)
    check(expSup.isSuppressed, "Non-editable bounce within 600ms/850ms windows must keep suppression")
    expSup.noteNonEditableFocus(timestamp: 80.86)
    check(!expSup.isSuppressed, "Non-editable focus after both bounce (600ms) and quiet (850ms) windows must clear suppression")

    // 13. opdVisibleInputHitRect & opdIsOversizedContainerGroup boundary checks.
    check(opdVisibleInputHitRect(focusedFrame: CGRect(x: CGFloat.nan, y: 100, width: 200, height: 40), screenFrame: screen).isEmpty,
          "Non-finite origin must return .zero hit rect")
    check(opdVisibleInputHitRect(focusedFrame: CGRect(x: 2000, y: 100, width: 200, height: 40), screenFrame: screen).isEmpty,
          "Completely off-screen frame must return .zero hit rect")
    let unclipped = opdVisibleInputHitRect(focusedFrame: CGRect(x: 100, y: 100, width: 200, height: 40), screenFrame: .zero)
    check(unclipped == CGRect(x: 76, y: 56, width: 248, height: 128),
          "screenFrame==.zero with height<=80 must apply ±24/±44 padding")
    let h80 = opdVisibleInputHitRect(focusedFrame: CGRect(x: 100, y: 100, width: 200, height: 80), screenFrame: screen)
    let h81 = opdVisibleInputHitRect(focusedFrame: CGRect(x: 100, y: 100, width: 200, height: 81), screenFrame: screen)
    check(h80.height == 168 && h81.height == 113,
          "height==80 must use ±44 padding while height==81 uses ±16 padding")
    check(!opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: 1260, height: 728), screenFrame: .zero),
          "opdIsOversizedContainerGroup with screenFrame==.zero must return false")
    let portrait = CGRect(x: 0, y: 0, width: 672, height: 1008)
    check(!opdIsOversizedContainerGroup(frame: CGRect(x: 26, y: 100, width: 620, height: 44), screenFrame: portrait),
          "Portrait single-line full-width composer must NOT be rejected as oversized")
    check(opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: 672, height: 800), screenFrame: portrait),
          "Portrait full-window wrapper AXGroup must be rejected as oversized")
    let nanScreen = opdVisibleInputHitRect(
        focusedFrame: CGRect(x: 100, y: 100, width: 200, height: 40),
        screenFrame: CGRect(x: 0, y: 0, width: CGFloat.nan, height: 840)
    )
    check(nanScreen == CGRect(x: 76, y: 56, width: 248, height: 128),
          "Non-finite screenFrame must safely fall back to unclipped padded rect")

    // 14. Blank tap inside quietWindowSec + CFHash/minor-shift drift on the same/overlapping bar
    //     must stay suppressed, then expire after 850ms.
    var qSup = OPDFocusSuppressionState()
    qSup.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 90.0)
    _ = qSup.evaluateUserTap(tapHitEditable: false, pid: pidChrome, hitElementHash: 0, timestamp: 90.2, autoPopupEnabled: true)
    let driftedBar = CGRect(x: 204, y: 502, width: 316, height: 28)
    check(qSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXTextArea", elemFrame: driftedBar,
        isNewFocusedElement: true, timestamp: 90.4, lastTapPoint: blankPt, lastTapTime: 90.2, screenFrame: screen
    ), "Blank tap inside quietWindowSec must NOT let CFHash+frame drift on overlapping bar bypass quiet window")
    check(!qSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXTextArea", elemFrame: driftedBar,
        isNewFocusedElement: true, timestamp: 90.9, lastTapPoint: blankPt, lastTapTime: 90.2, screenFrame: screen
    ), "Quiet window must expire cleanly after 850ms with zero new events")

    // 15. resetAll() must clear stale lastBlankTapTime & manualDismissTime across app switch / stop()->start().
    var rSup = OPDFocusSuppressionState()
    rSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 100.0)
    _ = rSup.evaluateUserTap(tapHitEditable: false, pid: pidAG, hitElementHash: 0, timestamp: 100.1, autoPopupEnabled: true)
    rSup.resetAll()
    check(!rSup.isSuppressed && rSup.lastBlankTapTime < 0 && rSup.manualDismissTime < 0,
          "resetAll() must wipe suppression and timestamps completely")
    check(!rSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: h1, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: false, timestamp: 100.2, lastTapPoint: blankPt, lastTapTime: 100.1, screenFrame: screen
    ), "Blank tap in App A must NOT suppress App B after resetAll()")

    // 16. OPDDoubleTapProbeGate: per-gesture, post-lift probe-then-evaluate state machine.
    var gate = OPDDoubleTapProbeGate()
    let g1 = gate.beginNewGesture()
    check(gate.nextOpaqueAction(gestureID: g1, isFollowup: false, isPostLift: false) == .ignoreInitialDown,
          "Double-tap initial mouseDown must ignore stale cursor")
    check(gate.nextOpaqueAction(gestureID: g1, isFollowup: true, isPostLift: false) == .ignoreInitialDown,
          "Pre-lift +55ms burst MUST NOT consume probeNow while finger is still down")
    check(gate.nextOpaqueAction(gestureID: g1, isFollowup: true, isPostLift: true) == .probeNow,
          "First post-lift followup on gesture must emit probe once")
    check(gate.nextOpaqueAction(gestureID: g1, isFollowup: true, isPostLift: true) == .evaluateFreshCursor,
          "Subsequent followup on same gesture must evaluate fresh cursor (not re-probe)")
    let g2 = gate.beginNewGesture()
    check(gate.nextOpaqueAction(gestureID: g1, isFollowup: true, isPostLift: true) == .ignoreInitialDown,
          "Stale gestureID after new gesture begins must be ignored")
    check(gate.nextOpaqueAction(gestureID: g2, isFollowup: true, isPostLift: true) == .probeNow,
          "New double-tap gesture must probe once again")
    gate.reset()
    check(gate.nextOpaqueAction(gestureID: g2, isFollowup: true, isPostLift: true) == .probeNow,
          "reset() must clear probedGestureID so next post-lift probe can run")

    // 17. opdResolveTapHitEditable: use shared production role sets so AXButton overrides padded rect.
    let nonEdRoles = opdNonEditableInteractiveRoles
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXButton", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Tapping AXButton near compact composer MUST NOT re-pop keyboard via padded rect")
    check(opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXGroup", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Tapping AXGroup wrapper padding of composer MUST still count as editable hit")
    check(opdResolveTapHitEditable(axHitEditable: true, axHitRole: "AXButton", pointInValidRect: false, nonEditableControlRoles: nonEdRoles),
          "Explicit axHitEditable==true always wins")
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXStaticText", axStopRole: "AXButton", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Nested child (AXStaticText) inside AXButton must stop and NOT re-pop keyboard via padded rect")

    // 18. opdAutoHideDelay: defers hide past 0.80s post-auto-show grace instead of dropping it.
    let deferred = opdAutoHideDelay(now: 10.50, lastAutoShowTime: 10.00, skipAxRecheck: false)
    check(abs(deferred - 0.30) < 1e-6, "Hide at +500ms after auto-show must defer to +800ms (0.30s), got \(deferred)")
    let early = opdAutoHideDelay(now: 10.10, lastAutoShowTime: 10.00, skipAxRecheck: false)
    check(abs(early - 0.70) < 1e-6, "Hide at +100ms after auto-show must defer to +800ms (0.70s), got \(early)")
    let afterGrace = opdAutoHideDelay(now: 12.00, lastAutoShowTime: 10.00, skipAxRecheck: false)
    check(abs(afterGrace - 0.28) < 1e-6, "Hide after grace must use base 0.28s debounce")
    check(abs(opdAutoHideDelay(now: 10.10, lastAutoShowTime: 10.00, skipAxRecheck: true) - 0.28) < 1e-6,
          "skipAxRecheck hide uses base 0.28s delay immediately")

    // 18b. opdShouldAllowAutoHideForActiveApp: protect manual & non-tap iBeam opens from spontaneous hide.
    check(!opdShouldAllowAutoHideForActiveApp(openedManuallyInPID: 0, openedByIBeamInPID: pidWeChat, activePID: pidWeChat, hasTapLocation: false, skipAxRecheck: false),
          "Non-tap AX-recheck auto-hide must NOT fire in active app opened via I-beam fallback")
    check(opdShouldAllowAutoHideForActiveApp(openedManuallyInPID: 0, openedByIBeamInPID: pidWeChat, activePID: pidWeChat, hasTapLocation: false, skipAxRecheck: true),
          "skipAxRecheck auto-hide (confirmed non-iBeam tap) must be allowed for I-beam-opened app")
    check(opdShouldAllowAutoHideForActiveApp(openedManuallyInPID: 0, openedByIBeamInPID: pidWeChat, activePID: pidWeChat, hasTapLocation: true, skipAxRecheck: false),
          "Explicit tap-based auto-hide (e.g. AXButton tap) must be allowed for I-beam-opened app")
    check(!opdShouldAllowAutoHideForActiveApp(openedManuallyInPID: pidWeChat, openedByIBeamInPID: 0, activePID: pidWeChat, hasTapLocation: true, skipAxRecheck: true),
          "Manual open must ALWAYS block auto-hide for active app")

    // 18c. opdIsAxOpaqueFallbackCandidate: allow WeChat/Soda Music, reject AXWebArea/read-only web text.
    check(opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "", hitRole: ""),
          "Qt 6 WeChat (empty focused + empty hit) must qualify for AX-opaque I-beam fallback")
    check(opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "AXWindow", hitRole: "AXWindow"),
          "AXWindow-only opaque app must qualify for AX-opaque I-beam fallback")
    check(opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "", hitRole: "AXScrollArea"),
          "Soda Music custom search input (empty focused + depth-0 AXScrollArea) must qualify")
    check(!opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "", hitRole: "AXWebArea"),
          "Safari/Chrome/Electron read-only AXWebArea hit MUST NOT trigger I-beam fallback")
    check(!opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "AXWindow", hitRole: "AXStaticText"),
          "Read-only AXStaticText hit MUST NOT trigger I-beam fallback")
    check(!opdIsAxOpaqueFallbackCandidate(effectiveEditable: false, focusedRole: "AXWebArea", hitRole: "AXScrollArea"),
          "Non-opaque focusedRole (AXWebArea) MUST NOT enter AX-opaque fallback")
    check(!opdIsAxOpaqueFallbackCandidate(effectiveEditable: true, focusedRole: "", hitRole: ""),
          "Already editable element MUST NOT enter AX-opaque fallback")
    check(opdVisibleInputHitRect(focusedFrame: CGRect(x: 100, y: 100, width: -20, height: 30), screenFrame: .zero) == .zero,
          "Negative-width focusedFrame must be rejected even when screenFrame is .zero")

    // 19. Distinct non-overlapping field opened via Cmd+L/Tab/button inside quietWindowSec MUST auto-pop.
    var navSup = OPDFocusSuppressionState()
    navSup.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 110.0)
    let farNewField = CGRect(x: 100, y: 120, width: 400, height: 32)
    check(!navSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: h2, role: "AXTextField", elemFrame: farNewField,
        isNewFocusedElement: true, timestamp: 110.3, lastTapPoint: nil, lastTapTime: 109.0, screenFrame: screen
    ), "Genuine focus move to non-overlapping field via Cmd+L/Tab within quietWindowSec must pop")
    navSup.noteManualDismiss(pid: 0, focusedHash: 0, role: "", focusedFrame: .zero, timestamp: 120.0)
    check(!navSup.isSuppressed, "noteManualDismiss(pid:0, hash:0) must clear suppression")

    // 20. opdIsOversizedContainerGroup non-finite & exact 0.85 boundary.
    check(!opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: CGFloat.infinity, height: 40), screenFrame: screen),
          "Non-finite frame must return false")
    check(!opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: 1260 * 0.85 - 1, height: 46), screenFrame: screen),
          "Landscape AXGroup just below 85% width must not be rejected")
    check(opdIsOversizedContainerGroup(frame: CGRect(x: 0, y: 40, width: 1260 * 0.85, height: 46), screenFrame: screen),
          "Landscape AXGroup at exact 85% width must be rejected")

    // 21. opdShouldStopHitTestAncestorWalk: stop on AXButton / non-editable interactive controls.
    let stopRoles = opdAncestorWalkStopRoles
    check(opdShouldStopHitTestAncestorWalk(role: "AXButton", stopRoles: stopRoles, nonEditableControlRoles: nonEdRoles),
          "Hit-test ancestor walk must stop on AXButton so editable parents do not override button taps")
    check(opdShouldStopHitTestAncestorWalk(role: "AXWebArea", stopRoles: stopRoles, nonEditableControlRoles: nonEdRoles),
          "Hit-test ancestor walk must stop on AXWebArea")
    check(!opdShouldStopHitTestAncestorWalk(role: "AXGroup", stopRoles: stopRoles, nonEditableControlRoles: nonEdRoles),
          "Hit-test ancestor walk must continue through plain AXGroup wrappers")

    // 22. Cooldown-rejected re-tap must NOT disable quietWindowSec against CFHash + frame shift.
    var crSup = OPDFocusSuppressionState()
    crSup.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 130.0)
    check(!crSup.evaluateUserTap(
        tapHitEditable: true, pid: pidChrome, hitElementHash: h1, hitRole: "AXTextField", hitFrame: fieldA,
        timestamp: 130.10, autoPopupEnabled: true
    ), "Re-tap at +100ms (<350ms cooldown) must be rejected")
    let shiftedBar = CGRect(x: 204, y: 510, width: 320, height: 28)
    check(crSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXTextField", elemFrame: shiftedBar,
        isNewFocusedElement: true, timestamp: 130.12, lastTapPoint: CGPoint(x: 250, y: 514), lastTapTime: 130.10, screenFrame: screen
    ), "CFHash+frame shift right after cooldown-rejected re-tap must stay suppressed inside quietWindowSec")

    // 23. AX-readable -> resetAll() -> AX-opaque dismiss -> re-tap inside/after 350ms cooldown.
    var opSup = OPDFocusSuppressionState()
    opSup.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: antigravityRect, timestamp: 140.0)
    opSup.resetAll()
    opSup.noteManualDismiss(pid: pidWeChat, focusedHash: 0, role: "IBeamFallback", focusedFrame: .zero, timestamp: 141.0)
    check(!opSup.evaluateUserTap(
        tapHitEditable: true, pid: pidWeChat, hitElementHash: 0, hitRole: "IBeamFallback", hitFrame: .zero,
        timestamp: 141.15, autoPopupEnabled: true
    ), "AX-opaque re-tap inside 350ms cooldown must stay suppressed after switching from AX-readable app")
    check(opSup.evaluateUserTap(
        tapHitEditable: true, pid: pidWeChat, hitElementHash: 0, hitRole: "IBeamFallback", hitFrame: .zero,
        timestamp: 141.40, autoPopupEnabled: true
    ), "AX-opaque re-tap after 350ms cooldown must re-pop")

    // 24. Pending blank-space tap (before async evaluateUserTap sets lastBlankTapTime) must NOT bypass quiet window.
    var pendSup = OPDFocusSuppressionState()
    pendSup.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 150.0)
    let minorShiftBar = CGRect(x: 204, y: 522, width: 320, height: 28)
    check(pendSup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: hDrift, role: "AXTextField", elemFrame: minorShiftBar,
        isNewFocusedElement: true, timestamp: 150.11, lastTapPoint: CGPoint(x: 1151, y: 454),
        lastTapTime: 150.10, screenFrame: screen
    ), "ax_focus drift after blank-space tap (before async evaluateUserTap completes) must stay suppressed")

    // 25. Manual dismiss on non-editable screen (hash==0, frame==.zero) must NOT block shortcut-opened real fields.
    var emptySup = OPDFocusSuppressionState()
    emptySup.noteManualDismiss(pid: pidChrome, focusedHash: 0, role: "", focusedFrame: .zero, timestamp: 160.0)
    check(!emptySup.shouldSuppressNonTapAutoShow(
        pid: pidChrome, elemHash: h2, role: "AXTextField", elemFrame: farNewField,
        isNewFocusedElement: true, timestamp: 160.20, lastTapPoint: nil,
        lastTapTime: 159.0, screenFrame: screen
    ), "Shortcut-opened AXTextField after non-editable manual dismiss must NOT be blocked by quiet window")

    // 26. opdDecideFrontAppSwitch: preserve in-flight probes on direct tap into unfocused app & committed state.
    let dInFlight = opdDecideFrontAppSwitch(
        newPID: pidWeChat, lastFocusedPID: pidChrome, lastShownPID: pidChrome, openedByIBeamInPID: 0,
        now: 170.05, lastTapDownTime: 170.00, hasInFlightDoubleTap: true, hasInFlightTapProbe: false
    )
    check(dInFlight.preserveCommittedState == false && dInFlight.preserveInFlightTapProbes,
          "Delayed didActivate right after double-tap into unfocused app must preserve in-flight probes")
    let dInFlightAx = opdDecideFrontAppSwitch(
        newPID: pidWeChat, lastFocusedPID: pidChrome, lastShownPID: pidChrome, openedByIBeamInPID: 0,
        now: 170.05, lastTapDownTime: 170.00, hasInFlightDoubleTap: false, hasInFlightTapProbe: true
    )
    check(!dInFlightAx.preserveCommittedState && dInFlightAx.preserveInFlightTapProbes,
          "Delayed didActivate while an axQueue tap probe is in flight must preserve it")
    let dNormalSwitch = opdDecideFrontAppSwitch(
        newPID: pidWeChat, lastFocusedPID: pidChrome, lastShownPID: pidChrome, openedByIBeamInPID: 0,
        now: 170.40, lastTapDownTime: 170.00, hasInFlightDoubleTap: true, hasInFlightTapProbe: true
    )
    check(!dNormalSwitch.preserveCommittedState && !dNormalSwitch.preserveInFlightTapProbes,
          "Normal Dock/Cmd+Tab switch 400ms after last tap must reset state and cancel stale probes")
    let dCommitted = opdDecideFrontAppSwitch(
        newPID: pidWeChat, lastFocusedPID: 0, lastShownPID: 0, openedByIBeamInPID: pidWeChat,
        now: 170.10, lastTapDownTime: 170.00, hasInFlightDoubleTap: false, hasInFlightTapProbe: false
    )
    check(dCommitted.preserveCommittedState,
          "Late didActivate for already-committed I-beam app must preserve committed state")

    // 27. Double-tap parity via opdResolveTapHitEditable (empty frame, AXButton/nested child, AXImage icon).
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "", axStopRole: "", pointInValidRect: false, nonEditableControlRoles: nonEdRoles),
          "Double-tap with empty focusedAppKit (pointInValidRect==false) must NOT pop keyboard")
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXButton", axStopRole: "AXButton", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Double-tap on AXButton inside compact composer padding must NOT pop keyboard")
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXStaticText", axStopRole: "AXButton", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Double-tap on nested AXStaticText inside AXButton must NOT pop keyboard")
    check(opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXImage", axStopRole: "", pointInValidRect: true, nonEditableControlRoles: nonEdRoles),
          "Tap/double-tap on AXImage icon inside editable composer rect passes through (documented tradeoff)")

    // 28. Delayed async completion / followup must NOT bypass 350ms dismiss cooldown.
    var delaySup = OPDFocusSuppressionState()
    delaySup.noteManualDismiss(pid: pidWeChat, focusedHash: 0, role: "IBeamFallback", focusedFrame: .zero, timestamp: 10.00)
    check(!delaySup.evaluateUserTap(
        tapHitEditable: true, pid: pidWeChat, hitElementHash: 0, hitRole: "IBeamFallback", hitFrame: .zero,
        timestamp: 10.38, tapTimestamp: 10.20, autoPopupEnabled: true
    ), "Re-tap started at +200ms (<350ms cooldown) must stay suppressed even when followup completes at +380ms")
    check(delaySup.evaluateUserTap(
        tapHitEditable: true, pid: pidWeChat, hitElementHash: 0, hitRole: "IBeamFallback", hitFrame: .zero,
        timestamp: 10.42, tapTimestamp: 10.36, autoPopupEnabled: true
    ), "Re-tap started at +360ms (>=350ms cooldown) must re-pop")

    // 29. Sub-pixel focusedFrame must NOT match far-away clicks via opdVisibleInputHitRect.
    let subPixelRect = opdVisibleInputHitRect(focusedFrame: CGRect(x: 100, y: 100, width: 0.5, height: 40), screenFrame: screen)
    check(!subPixelRect.contains(CGPoint(x: 900, y: 500)),
          "Sub-pixel focusedFrame hit rect must NOT match far-away click (900, 500)")

    // 30. R12 [OPEN/#1]: root window roles must NOT defeat padded hit rect, while interactive controls MUST.
    for rootRole in ["AXWindow", "AXSheet", "AXApplication", "AXDrawer"] {
        check(opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXGroup", axStopRole: rootRole, pointInValidRect: true, nonEditableControlRoles: opdNonEditableInteractiveRoles),
              "Padded hit stopping at \(rootRole) with pointInValidRect==true MUST still count as editable")
        check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXGroup", axStopRole: rootRole, pointInValidRect: false, nonEditableControlRoles: opdNonEditableInteractiveRoles),
              "Blank tap stopping at \(rootRole) with pointInValidRect==false MUST return false")
    }
    check(!opdResolveTapHitEditable(axHitEditable: false, axHitRole: "AXPopUpButton", axStopRole: "AXPopUpButton", pointInValidRect: true, nonEditableControlRoles: opdNonEditableInteractiveRoles),
          "Interactive AXPopUpButton inside padded rect MUST remain blocked")

    // 31. Live Bug #1 (Clash Verge MUI dropdown): read-only AXComboBox with AXHasPopup=true MUST NOT pop.
    check(!opdIsComboBoxEditable(axEditable: nil, hasPopup: true, insertionPointLineNumber: nil),
          "WebKit/MUI dropdown AXComboBox (hasPopup=true, no AXEditable, no insertion line) must NOT be editable")
    check(!opdIsComboBoxEditable(axEditable: nil, hasPopup: true, insertionPointLineNumber: 0),
          "Focused WebKit/MUI dropdown AXComboBox (hasPopup=true, nil AXEditable, line=0) must NOT be editable")
    check(opdIsComboBoxEditable(axEditable: nil, hasPopup: false, insertionPointLineNumber: nil),
          "Unfocused native AppKit NSComboBox (hasPopup=false, nil AXEditable/line) must remain editable")
    check(opdIsComboBoxEditable(axEditable: nil, hasPopup: false, insertionPointLineNumber: 0),
          "AppKit editable NSComboBox (valid insertion line 0) must remain editable")
    check(opdIsComboBoxEditable(axEditable: true, hasPopup: true, insertionPointLineNumber: nil),
          "Editable <input role=combobox> (AXEditable=true) must remain editable")
    check(!opdIsComboBoxEditable(axEditable: false, hasPopup: false, insertionPointLineNumber: 0),
          "Explicit AXEditable=false AXComboBox must NOT be editable")
    check(!opdIsComboBoxEditable(axEditable: nil, hasPopup: false, insertionPointLineNumber: Int.max),
          "AXComboBox with AXInsertionPointLineNumber=Int.max must NOT be editable")

    // 32. Live Bug #2 (Antigravity middle non-input pane): blank non-button tap suppresses programmatic refocus.
    var agBlankSup = OPDFocusSuppressionState()
    _ = agBlankSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: 0, hitRole: "AXGroup", hitFrame: .zero,
        timestamp: 200.00, hitWasInteractiveControl: false, autoPopupEnabled: true
    )
    check(agBlankSup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h2, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: true, timestamp: 200.08, lastTapPoint: CGPoint(x: 618, y: 407),
        lastTapTime: 200.00, screenFrame: screen
    ), "Programmatic ax_focus after tapping Antigravity middle non-input pane must stay suppressed")
    _ = agBlankSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: 0, hitRole: "AXButton", hitFrame: .zero,
        timestamp: 201.00, hitWasInteractiveControl: true, autoPopupEnabled: true
    )
    check(!agBlankSup.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h2, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: true, timestamp: 201.08, lastTapPoint: CGPoint(x: 618, y: 407),
        lastTapTime: 201.00, screenFrame: screen
    ), "Interactive button tap (e.g. Search/Reply) triggering new ax_focus MUST still pop keyboard")

    // 33. R13b [OPEN/#1]: interactive button tap observing newly focused field before ax_focus MUST pop immediately.
    var btnNewSup = OPDFocusSuppressionState()
    check(btnNewSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: h2, hitRole: "AXTextField", hitFrame: farNewField,
        timestamp: 202.00, hitWasInteractiveControl: true, isNewFocusedElement: true, autoPopupEnabled: true
    ), "Unsuppressed interactive button tap moving focus to a brand-new field must allow immediate popup")
    check(!btnNewSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: h2, hitRole: "AXTextField", hitFrame: farNewField,
        timestamp: 202.50, hitWasInteractiveControl: true, isNewFocusedElement: false, autoPopupEnabled: true
    ), "Interactive button tap staying on the already-focused field must NOT pop")
    check(!btnNewSup.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: h2, hitRole: "AXTextField", hitFrame: farNewField,
        timestamp: 203.00, hitWasInteractiveControl: false, isNewFocusedElement: true, autoPopupEnabled: true
    ), "Non-interactive blank tap observing a programmatic new focus must stay suppressed")

    // 34. R14 [OPEN/#1]: prevHash == 0 baseline & CFHash drift must NOT trigger interactive-button shortcut.
    check(!opdIsGenuineNewFocusOnButton(
        prevHash: 0, prevPID: 0, prevRole: "", prevFrame: .zero,
        newHash: h1, newPID: pidChrome, newRole: "AXTextField", newFrame: fieldA
    ), "Missing baseline (prevHash == 0) must NOT treat button tap as focusing a brand-new field")
    check(!opdIsGenuineNewFocusOnButton(
        prevHash: h1, prevPID: pidChrome, prevRole: "AXTextField", prevFrame: fieldA,
        newHash: hDrift, newPID: pidChrome, newRole: "AXTextField", newFrame: shiftedBar
    ), "CFHash drift with overlapping geometry must NOT treat button tap as focusing a brand-new field")
    check(opdIsGenuineNewFocusOnButton(
        prevHash: h1, prevPID: pidChrome, prevRole: "AXTextField", prevFrame: fieldA,
        newHash: h2, newPID: pidChrome, newRole: "AXTextField", newFrame: farNewField
    ), "Distinct non-overlapping field after interactive button tap MUST count as genuine new focus")

    // 35. R16b [OPEN/#1]: interactive button tap moving to a distinct field while suppressed on Field A MUST pop.
    var btnSupA = OPDFocusSuppressionState()
    btnSupA.noteManualDismiss(pid: pidChrome, focusedHash: h1, role: "AXTextField", focusedFrame: fieldA, timestamp: 210.0)
    check(btnSupA.evaluateUserTap(
        tapHitEditable: false, pid: pidChrome, hitElementHash: h2, hitRole: "AXTextField", hitFrame: farNewField,
        timestamp: 212.0, hitWasInteractiveControl: true, isNewFocusedElement: true, autoPopupEnabled: true
    ), "Interactive button tap focusing distinct Field B while suppressed on Field A must clear suppression and pop")
    check(!btnSupA.isSuppressed, "Suppression must be cleared after interactive button opens Field B")

    // 36. R16b [OPEN/#2]: blank-pane tap while suppressed on Field A (>0.85s) must NOT let Step 2 bypass Step 3.
    var blankSupA = OPDFocusSuppressionState()
    blankSupA.noteManualDismiss(pid: pidAG, focusedHash: h1, role: "AXTextArea", focusedFrame: fieldA, timestamp: 220.0)
    _ = blankSupA.evaluateUserTap(
        tapHitEditable: false, pid: pidAG, hitElementHash: 0, hitRole: "AXGroup", hitFrame: .zero,
        timestamp: 222.00, hitWasInteractiveControl: false, autoPopupEnabled: true
    )
    check(blankSupA.shouldSuppressNonTapAutoShow(
        pid: pidAG, elemHash: h2, role: "AXTextArea", elemFrame: antigravityRect,
        isNewFocusedElement: true, timestamp: 222.08, lastTapPoint: CGPoint(x: 618, y: 407),
        lastTapTime: 222.00, screenFrame: screen
    ), "Blank-pane tap while suppressed on Field A (>0.85s) must still fall through to Step 3 and suppress distant refocus")
}

@main
struct KbdEngineSwiftTestMain {
    static func main() {
        let keys = buildIPadMiniKeyplane()
        testDynamicHitTestingAndDefaults(keys)
        testRolloverFastTwoThumbTyping(keys)
        testReturnNeedsItsOwnRelease(keys)
        testHidStateComposerZeroOverwrite()
        testChineseTerminalPasswordGuards(keys)
        testKeyFlickSwipeDeleteAndModifiers(keys)
        testErgonomicsDoubleSpaceAutoCapAndWordBackspace(keys)
        testFloatingKeyboardQuadrantAvoidance()
        testWCAGContrastAndThreeTiers()
        testVariantsAndQuickPath(keys)
        testPresentationModeAndCLISemantics()
        testFocusSuppressionAndRetapPolicy()
        print("PASS: kbd_engine_swift_test (12/12 suites: defaults + rollover/spacebar + Return release + HID composer + ZH/term/pw guards + flick/swipe-del/mods + ergonomics + floating quadrant avoidance + WCAG>=4.5:1 + variants + presentation/CLI mode semantics + focus dismiss/re-tap/iBeam policy 100% GREEN)")
    }
}
