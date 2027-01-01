// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDRemoteClipboard, compiled against the production file:
//   1. shouldRestore: the typed-text write is restored only while the
//      pasteboard still holds OUR last write — a newer user / Universal-Clipboard
//      copy wins (changeCount guard).
//   2. snapshot: type order is preserved (multi-type round-trip), unreadable
//      types are skipped, and an empty pasteboard yields an empty snapshot
//      (restoring it clears typed text back to the original empty state).

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func testShouldRestore() {
    check(OPDClipboardPolicy.shouldRestore(ourWriteCount: 11, afterCount: 11),
          "pasteboard still holds our write → restore the user's clipboard")
    check(!OPDClipboardPolicy.shouldRestore(ourWriteCount: 11, afterCount: 12),
          "a newer copy landed in between → the user's copy wins, we touch nothing")
    check(!OPDClipboardPolicy.shouldRestore(ourWriteCount: 0, afterCount: 0),
          "write failed → nothing to restore")
    check(!OPDClipboardPolicy.shouldRestore(ourWriteCount: 0, afterCount: 11),
          "key-only batch (no text write at all) → clipboard untouched")
    check(OPDClipboardPolicy.shouldRestore(ourWriteCount: 13, afterCount: 13),
          "chunked text chain (two writes 11→13): restore after the LAST write")
}

private func testPasteSettleDelay() {
    // M16 (live acceptance): the Cmd+V tap is consumed asynchronously by the
    // target app (TextEdit ~5-20 ms; Terminal shell jittered past 80 ms), so the
    // settle must cover the window — bounds lock the contract.
    check(OPDClipboardPolicy.pasteSettleDelay > 0,
          "text batches pay a settle delay before the next write/key/restore (Cmd+V consumed async)")
    check(OPDClipboardPolicy.pasteSettleDelay <= 0.5,
          "settle stays well under the typing-response budget (serial queue stays fluid)")
}

private func testSnapshotCapture() {
    let store: [String: Data] = [
        "public.utf8-plain-text": Data("hello".utf8),
        "com.apple.webarchive": Data("W".utf8),
    ]
    let snap = OPDClipboardPolicy.snapshot(
        types: ["public.utf8-plain-text", "com.apple.webarchive"],
        dataFor: { store[$0] })
    check(snap.entries.map { $0.0 } == ["public.utf8-plain-text", "com.apple.webarchive"],
          "type order preserved (multi-type round-trip)")
    check(snap.entries.map { $0.1 } == [Data("hello".utf8), Data("W".utf8)],
          "data round-trips byte-identically")
    check(!snap.isEmpty, "non-empty pasteboard yields a non-empty snapshot")

    let partial = OPDClipboardPolicy.snapshot(
        types: ["a", "b"],
        dataFor: { $0 == "a" ? Data("A".utf8) : nil })
    check(partial.entries.map { $0.0 } == ["a"],
          "unreadable type skipped, the rest kept in order")

    let empty = OPDClipboardPolicy.snapshot(types: [], dataFor: { _ in nil })
    check(empty.isEmpty, "empty pasteboard → empty snapshot (restore clears back to empty)")
}

@main
struct RemoteClipboardSwiftTest {
    static func main() {
        testShouldRestore()
        testPasteSettleDelay()
        testSnapshotCapture()
        if failures > 0 {
            fputs("remote_clipboard_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: remote_clipboard_swift_test (clipboard save/restore policy — changeCount guard + ordered snapshot + paste settle delay, M14/M16 GREEN)")
    }
}