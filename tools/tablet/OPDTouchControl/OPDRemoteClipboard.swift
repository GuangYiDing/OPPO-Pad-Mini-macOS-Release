// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDRemoteClipboard — pure clipboard save/restore policy for phone typing
// (M14, audit item 6). Remote text injection rides NSPasteboard + Cmd+V, which
// used to clobber the tablet's clipboard on every batch: copy something on the
// tablet, type from the phone, and Cmd+V would paste the phone's text — and a
// typed password lingered in the pasteboard afterwards. The injector snapshots
// the clipboard once per batch and restores it after the last text write, but
// only when nobody wrote the pasteboard in between (changeCount guard).
// Built into OPDTouchControl and tests/remote_clipboard_swift_test.swift.

import Foundation

/// Ordered (typeName, data) pairs captured from the general pasteboard. The
/// order is preserved so a multi-type clipboard round-trips intact.
struct OPDClipboardSnapshot {
    let entries: [(String, Data)]

    var isEmpty: Bool { entries.isEmpty }
}

enum OPDClipboardPolicy {
    /// Capture a snapshot: `types` lists the pasteboard's type names in order,
    /// `dataFor` returns each type's data (nil = unreadable, skipped). An empty
    /// pasteboard yields an empty snapshot — restoring it clears typed text
    /// back to the original empty state.
    static func snapshot(types: [String], dataFor: (String) -> Data?) -> OPDClipboardSnapshot {
        var entries: [(String, Data)] = []
        for t in types {
            if let d = dataFor(t) { entries.append((t, d)) }
        }
        return OPDClipboardSnapshot(entries: entries)
    }

    /// Restore only when the pasteboard still holds OUR last write.
    /// `ourWriteCount` is the changeCount right after the final typed-text
    /// write (0 = the write failed, or the batch injected no text at all).
    /// Any other count means the user (or Universal Clipboard) copied something
    /// newer in the meantime — their copy wins and we touch nothing.
    static func shouldRestore(ourWriteCount: Int, afterCount: Int) -> Bool {
        return ourWriteCount > 0 && afterCount == ourWriteCount
    }

    /// M16 (live acceptance, M14 known-limitation): the Cmd+V tap is consumed
    /// ASYNCHRONOUSLY by the target app. TextEdit consumed in ~5-20 ms; the
    /// Terminal shell jittered across the old 80 ms boundary (one batch pasted
    /// before the restore, the next after it — the shell ended up pasting the
    /// restored snapshot instead of the typed text, live: `secret-typedecho:
    /// command not found` + a 0-byte redirect file). 250 ms covers the observed
    /// window with margin; it is paid inside `typeText` right after the Cmd+V
    /// tap, so the next key tap, the next chunk's overwrite, and the end-of-batch
    /// restore all wait for the paste to land. Key-only batches skip it.
    static let pasteSettleDelay: TimeInterval = 0.25
}