// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDRemoteInjector — phone-as-keyboard injection bridge.
//
// Plans → the already-proven virtual-HID path (docs/PHONE_KEYBOARD_DESIGN.md §1):
//   - .typeText: NSPasteboard + Cmd+V over Feature Report 7 (end-to-end proof:
//     scripts/pad_ui.py copy_text, pbcopy + Cmd+V).
//   - .keyPress / .clearAll: OPDTouchBridge.sendKeyStateMods / clearAllKeys,
//     press-hold-release mirroring OPDMultiTouchKeyView drainNextQuickTap
//     (6 ms hold + 4 ms gap) so remote taps behave exactly like on-screen taps.
// Runs on its own serial queue; OPDTouchBridge dispatches Feature-Report writes
// to _hidIoQueue after acquiring a retained device from a synchronized slot.

import Foundation
import AppKit

public final class OPDRemoteInjector {
    private let bridge: OPDTouchBridge
    private let queue = OPDRemotePlanQueue(limit: OPDRemoteInjector.maxQueuedPlans)

    /// M10: bounded backlog cap (see `execute`).
    public static let maxQueuedPlans = 64

    public init(bridge: OPDTouchBridge) {
        self.bridge = bridge
    }

    @discardableResult
    public func execute(_ plans: [OPDRemoteInjectionPlan]) -> Bool {
        let accepted = queue.submit(plans) { [weak self] plans, isCurrent in
            self?.run(plans, isCurrent: isCurrent)
        }
        if !accepted { opdKbdPerfLog("[remote-inject] capacity rejected incoming=\(plans.count)") }
        return accepted
    }

    /// M10: block until everything already queued has been injected — the store
    /// shutdown path drains the server's `.clear` release before the HID bridge
    /// goes down.
    public func drain() {
        queue.drain()
    }

    private func run(_ plans: [OPDRemoteInjectionPlan], isCurrent: () -> Bool) {
        // M14 (audit item 6): remote typing must not clobber the tablet's
        // clipboard. Snapshot it once per batch; after the last text write,
        // restore it only when nobody wrote the pasteboard in between
        // (changeCount guard — a newer user copy wins).
        let pb = NSPasteboard.general
        var snapshot = OPDClipboardPolicy.snapshot(
            types: (pb.types ?? []).map(\.rawValue),
            dataFor: { t in pb.data(forType: NSPasteboard.PasteboardType(t)) })
        var ourWriteCount = 0
        for plan in plans {
            guard isCurrent() else { break }
            switch plan {
            case .typeText(let text):
                // A copy during an earlier paste becomes the new restore point
                // before the next text plan temporarily borrows the clipboard.
                if ourWriteCount != 0 && pb.changeCount != ourWriteCount {
                    snapshot = OPDClipboardPolicy.snapshot(
                        types: (pb.types ?? []).map(\.rawValue),
                        dataFor: { pb.data(forType: NSPasteboard.PasteboardType($0)) })
                }
                ourWriteCount = typeText(text)
            case .keyPress(let mods, let usage):
                // M21 (Issue 1): a key/chord in the SAME batch as typed text
                // (the page's ⌘V rides behind pending text, M12) must see the
                // USER's clipboard, not the borrowed typed text — restore first
                // (the paste settle is already paid inside typeText). The
                // changeCount guard makes this idempotent: the end-of-batch
                // restore sees a newer count and skips.
                restoreIfBorrowed(snapshot, ourWriteCount: ourWriteCount, into: pb)
                tap(mods: mods, usage: usage)
            case .clearAll:
                restoreIfBorrowed(snapshot, ourWriteCount: ourWriteCount, into: pb)
                _ = bridge.clearAllKeys()
            }
        }
        if OPDClipboardPolicy.shouldRestore(ourWriteCount: ourWriteCount, afterCount: pb.changeCount) {
            // M16: the paste already settled inside typeText (see
            // OPDClipboardPolicy.pasteSettleDelay) — restore straight away.
            restore(snapshot, into: pb)
        }
    }

    /// M21 (Issue 1): put the user's clipboard back before a non-text plan runs.
    /// Guarded by the same changeCount contract as the end-of-batch restore —
    /// a no-op when nothing was written or a newer copy already won.
    private func restoreIfBorrowed(_ snapshot: OPDClipboardSnapshot, ourWriteCount: Int, into pb: NSPasteboard) {
        if OPDClipboardPolicy.shouldRestore(ourWriteCount: ourWriteCount, afterCount: pb.changeCount) {
            restore(snapshot, into: pb)
        }
    }

    /// M14: returns the pasteboard changeCount right after the typed-text write
    /// (0 = write failed); the batch-level restore guards on it. The Cmd+V tap is
    /// consumed asynchronously by the target app — settle here (inside typeText)
    /// so the next key tap, the next chunk's overwrite, and the end-of-batch
    /// restore all wait for the paste to land (M16 live acceptance).
    private func typeText(_ text: String) -> Int {
        let pb = NSPasteboard.general
        pb.clearContents()
        guard pb.setString(text, forType: .string) else { return 0 }
        let ourWriteCount = pb.changeCount
        tap(mods: 0x08, usage: 0x19) // Cmd+V
        Thread.sleep(forTimeInterval: OPDClipboardPolicy.pasteSettleDelay)
        return ourWriteCount
    }

    /// M14: put the captured clipboard back (empty snapshot = clear, restoring
    /// the original empty state after typing into an empty clipboard).
    private func restore(_ snapshot: OPDClipboardSnapshot, into pb: NSPasteboard) {
        pb.clearContents()
        for (typeName, data) in snapshot.entries {
            pb.setData(data, forType: NSPasteboard.PasteboardType(typeName))
        }
    }

    private func tap(mods: UInt8, usage: UInt8) {
        sendKeyState(mods: mods, keys: [usage])
        Thread.sleep(forTimeInterval: 0.006) // hold (drainNextQuickTap: 6 ms)
        _ = bridge.clearAllKeys()
        Thread.sleep(forTimeInterval: 0.004) // gap  (drainNextQuickTap: 4 ms)
    }

    private func sendKeyState(mods: UInt8, keys: [UInt8]) {
        keys.withUnsafeBufferPointer { ptr in
            _ = bridge.sendKeyStateMods(mods, keys: ptr.baseAddress, count: UInt32(ptr.count))
        }
    }
}
