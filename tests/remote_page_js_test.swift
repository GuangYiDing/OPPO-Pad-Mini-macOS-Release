// SPDX-License-Identifier: BSD-2-Clause-Patent
// L1 Real-Source JavaScriptCore test for the phone-page core module — M12
// (audit item 4: input ordering / draft semantics).
//
// Same-source principle: the test EVALUATES the production file
// (tools/tablet/OPDTouchControl/Resources/OPDRemoteWeb/opd_remote_core.js,
// path via argv[1]) inside a JavaScriptCore context — zero copied-code tests.
// The host `node` is a broken container wrapper on this Mac, so JSC (shipped
// with the macOS SDK) is the runner; Safari runs the very same file in the
// browser, so the tested semantics are the shipped semantics.
//
// Expected-vector authorities:
//   - Wire caps: OPDRemoteProto.maxTextBytes = 4096, maxEventsPerRequest = 64
//     (OPDRemoteProto.swift:67-69).
//   - Grapheme clustering: Unicode UAX #29 (Intl.Segmenter implements it);
//     🙂 is TWO UTF-16 code units and must die together on backspace.
//   - Draft semantics: docs/PHONE_KEYBOARD_DESIGN.md §7 — append-only deltas
//     vs suffix correction for edited buffers; realtime keys ride in the SAME
//     request as pending text (one batch, ordered arrival).

import Foundation
import JavaScriptCore

private var failures = 0
private var assertions = 0

private func check(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    assertions += 1
    if !cond {
        fputs("FAIL [\(file):\(line)] \(msg)\n", stderr)
        failures += 1
    }
}

/// Evaluate a JS expression that must yield exactly `true`.
private func expectTrue(_ ctx: JSContext, _ script: String, _ msg: String) {
    let value = ctx.evaluateScript(script)
    check(value?.toBool() == true, msg + "  [script: \(script.prefix(80))]")
}

@main
struct RemotePageJsTestMain {
    static func main() {
        guard CommandLine.arguments.count >= 2 else {
            fputs("usage: remote_page_js_test <path-to-opd_remote_core.js>\n", stderr)
            exit(2)
        }
        let jsURL = URL(fileURLWithPath: CommandLine.arguments[1])
        guard let js = try? String(contentsOf: jsURL, encoding: .utf8) else {
            fputs("cannot read \(jsURL.path)\n", stderr)
            exit(2)
        }
        guard let ctx = JSContext() else {
            fputs("JSContext init failed\n", stderr)
            exit(2)
        }
        ctx.exceptionHandler = { _, exception in
            failures += 1
            fputs("FAIL [js exception] \(exception?.toString() ?? "?")\n", stderr)
        }
        ctx.evaluateScript(js)

        // The production module must expose its API surface.
        expectTrue(ctx, "typeof OPDRemoteCore !== \"undefined\"",
                   "OPDRemoteCore global is exposed by the production module")

        // --- wire-cap parity (authorities: OPDRemoteProto.maxTextBytes / maxEventsPerRequest) ---
        expectTrue(ctx, "OPDRemoteCore.MAX_TEXT_BYTES === 4096",
                   "MAX_TEXT_BYTES mirrors OPDRemoteProto.maxTextBytes (4096)")
        expectTrue(ctx, "OPDRemoteCore.MAX_EVENTS_PER_REQUEST === 64",
                   "MAX_EVENTS_PER_REQUEST mirrors OPDRemoteProto.maxEventsPerRequest (64)")
        expectTrue(ctx, "OPDRemoteCore.utf8Size('汉🙂ab') === 9",
                   "utf8Size counts UTF-8 bytes (3+4+1+1 = 9)")

        // --- grapheme backspace (UAX #29): 🙂 is two UTF-16 units, dies together ---
        expectTrue(ctx, "OPDRemoteCore.sliceLastGrapheme('a🙂') === 'a'",
                   "backspace over 🙂 leaves 'a' (no lone surrogate)")
        expectTrue(ctx, "OPDRemoteCore.sliceLastGrapheme('ab') === 'a'",
                   "backspace over ASCII")
        expectTrue(ctx, "OPDRemoteCore.sliceLastGrapheme('') === ''",
                   "empty buffer stays empty")
        expectTrue(ctx, "OPDRemoteCore.sliceLastGrapheme('x👍🏻') === 'x'",
                   "skin-tone modifier is ONE grapheme")
        expectTrue(ctx, "OPDRemoteCore.sliceLastGrapheme('👩‍💻') === ''",
                   "ZWJ family is ONE grapheme")

        // --- UTF-8 chunking at character boundaries (1400 汉 = 4200 B > 4096 cap) ---
        expectTrue(ctx, """
        (function () {
          function bytes(s) {
            var n = 0;
            for (var i = 0; i < s.length; i++) {
              var cp = s.codePointAt(i);
              var u = cp > 0xFFFF ? 2 : 1;
              n += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
              i += u - 1;
            }
            return n;
          }
          var text = "汉".repeat(1400);                 // 4200 UTF-8 bytes
          var chunks = OPDRemoteCore.chunkText(text, 4096);
          if (chunks.length !== 2) return false;
          if (bytes(chunks[0]) !== 4095) return false;  // 1365 chars × 3 B
          if (bytes(chunks[1]) !== 105) return false;   // 35 chars × 3 B
          if (bytes(chunks[0]) > 4096 || bytes(chunks[1]) > 4096) return false;
          return chunks.join("") === text;              // lossless reassembly
        })()
        """, "1400-汉 paste chunks into 4095+105 B at character boundaries, lossless")

        expectTrue(ctx, """
        (function () {
          var text = "a".repeat(5000);
          var chunks = OPDRemoteCore.chunkText(text, 4096);
          return chunks.length === 2 && chunks[0].length === 4096 && chunks[1].length === 904
                 && chunks.join("") === text;
        })()
        """, "ASCII 5000 chunks into 4096+904, lossless")

        expectTrue(ctx, """
        (function () {
          var chunks = OPDRemoteCore.chunkText("a🙂b汉", 4);   // 1+4+1+3 B, cap 4 B
          return JSON.stringify(chunks) === '["a","🙂","b汉"]';
        })()
        """, "mixed-width chunking never splits a code point")

        expectTrue(ctx, "JSON.stringify(OPDRemoteCore.chunkText('', 4096)) === '[]'",
                   "empty text chunks to nothing")

        expectTrue(ctx, "JSON.stringify(OPDRemoteCore.chunkText('汉', 2)) === '[\"汉\"]'",
                   "a single oversized char passes through as its own chunk (never dropped)")

        // --- draft semantics: append-only delta vs suffix correction (M12 vectors) ---
        expectTrue(ctx, """
        (function () {
          var b = OPDRemoteCore.buildTextBatch("ab", "aab");   // insert-at-front edit
          return b.length === 2 && b[0].usage === "backspace" && b[1].type === "text" && b[1].text === "ab";
        })()
        """, "a/b → aab edit replaces only the changed suffix")
        expectTrue(ctx, """
        (function () {
          var b = OPDRemoteCore.buildTextBatch("cat", "cot");  // middle-char edit
          return b.length === 3 && b[0].usage === "backspace" && b[1].usage === "backspace" && b[2].text === "ot";
        })()
        """, "cat → cot edit uses Backspace then suffix text")
        expectTrue(ctx, """
        (function () {
          var b = OPDRemoteCore.buildTextBatch("ab", "abc");
          return b.length === 1 && b[0].type === "text" && b[0].text === "c";
        })()
        """, "append-only buffer sends only the delta")
        expectTrue(ctx, """
        (function () {
          var b = OPDRemoteCore.buildTextBatch("", "x");
          return b.length === 1 && b[0].type === "text" && b[0].text === "x";
        })()
        """, "fresh session sends the whole buffer as text (no spurious clear)")
        expectTrue(ctx, "OPDRemoteCore.buildTextBatch('ab', 'ab').length === 0",
                   "unchanged buffer sends nothing")
        expectTrue(ctx, "OPDRemoteCore.buildTextBatch('ab', '').every(function(e) {return e.usage === 'backspace';}) && OPDRemoteCore.buildTextBatch('ab', '').length === 2",
                   "empty edited buffer erases the previous draft")

        // --- realtime keys ride in the SAME request as pending text ---
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("", "abc", "enter", false);
          return r.after === "abc" && r.events.length === 2
                 && r.events[0].type === "text" && r.events[0].text === "abc"
                 && r.events[1].type === "key" && r.events[1].usage === "enter";
        })()
        """, "Enter-before-debounce: pending text flushes in the same batch, key last")
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("ab", "abc", "enter", false);
          return r.events.length === 2 && r.events[0].text === "c" && r.events[1].usage === "enter";
        })()
        """, "Enter flushes only the unsent delta")
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("cat", "cot", "enter", false);
          return r.events.length === 4 && r.events[0].usage === "backspace"
                 && r.events[1].usage === "backspace" && r.events[2].text === "ot" && r.events[3].usage === "enter";
        })()
        """, "edited buffer + Enter sends suffix correction then key")
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("a🙂", "a🙂", "backspace", true);
          return r.after === "a" && r.events.length === 1
                 && r.events[0].type === "key" && r.events[0].usage === "backspace";
        })()
        """, "Backspace in sync: tablet already holds the buffer — key-only, phone drops the whole grapheme")
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("", "a🙂", "backspace", true);
          return r.after === "a" && r.events.length === 2
                 && r.events[0].text === "a🙂" && r.events[1].usage === "backspace";
        })()
        """, "Backspace before debounce: pending text flushes in the SAME batch, key last (ordered arrival)")
        expectTrue(ctx, """
        (function () {
          var r = OPDRemoteCore.buildRealtimeBatch("ab", "ab", "enter", false);
          return r.events.length === 1 && r.events[0].type === "key" && r.events[0].usage === "enter";
        })()
        """, "nothing pending: key-only batch")

        // --- serial queue: one in-flight at a time, ordered arrival, numbered batches ---
        expectTrue(ctx, """
        (function () {
          var sentLog = [];
          var pendingCbs = [];
          var fakeSender = function (events, seq, done) {
            sentLog.push({ seq: seq, text: events[0] && events[0].text });
            pendingCbs.push(done);
          };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          queue.enqueue([{ type: "text", text: "a" }], null);
          queue.enqueue([{ type: "text", text: "b" }], null);
          queue.enqueue([{ type: "text", text: "c" }], null);
          if (sentLog.length !== 1) return false;         // only the FIRST batch is in flight
          if (queue.pending.length !== 2) return false;   // the rest wait
          pendingCbs[0](true);
          if (sentLog.length !== 2) return false;         // next starts only after the cb
          if (sentLog[0].seq >= sentLog[1].seq) return false;  // numbering strictly increases
          pendingCbs[1](true);
          if (sentLog.length !== 3) return false;         // third batch is now in flight
          pendingCbs[2](true);                            // its cb resolves the queue
          if (queue.pending.length !== 0 || queue.inflight !== false) return false;
          return sentLog[0].text === "a" && sentLog[1].text === "b" && sentLog[2].text === "c";
        })()
        """, "serial queue: FIFO order, one in-flight, cb-then-pump, increasing batch numbers")

        expectTrue(ctx, """
        (function () {
          var sentLog = [];
          var pendingCbs = [];
          var fakeSender = function (events, seq, done) {
            sentLog.push(seq);
            pendingCbs.push(done);
          };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          var results = [];
          queue.enqueue([{ type: "text", text: "x" }], function (ok) { results.push(ok); });
          pendingCbs[0](false);                           // failure still drains the queue
          if (queue.inflight !== false || queue.pending.length !== 0) return false;
          return results.length === 1 && results[0] === false;
        })()
        """, "failed batch still pumps the queue and reports its result")

        // --- lazy batch (M12): build runs AT SEND TIME, multi-request AND, empty skip ---
        expectTrue(ctx, """
        (function () {
          var sentMirror = "";
          var sentLog = []; var pendingCbs = [];
          var fakeSender = function (events, seq, done) {
            sentLog.push(events); pendingCbs.push(done);
          };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          var builtAt = [];
          queue.enqueue([{ type: "text", text: "first" }], null);   // in flight
          queue.enqueueBatch(function () {
            builtAt.push(sentMirror);
            return [{ type: "text", text: "second" }];
          }, null);
          if (builtAt.length !== 0) return false;      // build waits for the queue
          sentMirror = "first";                        // in-flight ack updates the mirror
          pendingCbs[0](true);                         // pump → build runs NOW
          if (builtAt.length !== 1 || builtAt[0] !== "first") return false;
          if (sentLog.length !== 2) return false;
          return sentLog[1][0].text === "second";
        })()
        """, "lazy batch builds at send time against the freshest mirror (no stale delta)")

        expectTrue(ctx, """
        (function () {
          var sentLog = []; var seqLog = []; var pendingCbs = []; var results = [];
          var fakeSender = function (events, seq, done) {
            sentLog.push(events); seqLog.push(seq); pendingCbs.push(done);
          };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          queue.enqueueBatch(function () {
            return [[{ type: "text", text: "x" }], [{ type: "text", text: "y" }]];
          }, function (ok) { results.push(ok); });
          if (sentLog.length !== 1) return false;               // first request in flight
          pendingCbs[0](true);
          if (sentLog.length !== 2) return false;               // second ships under the SAME job
          if (seqLog[0] >= seqLog[1]) return false;             // per-request numbering increases
          pendingCbs[1](true);
          if (results.length !== 1 || results[0] !== true) return false;   // cb fires ONCE
          if (queue.inflight !== false || queue.pending.length !== 0) return false;
          return sentLog[0][0].text === "x" && sentLog[1][0].text === "y";
        })()
        """, "multi-request lazy batch: serial order, increasing numbering, single AND-ed cb")

        expectTrue(ctx, """
        (function () {
          var pendingCbs = []; var results = [];
          var fakeSender = function (events, seq, done) { pendingCbs.push(done); };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          queue.enqueueBatch(function () {
            return [[{ type: "text", text: "x" }], [{ type: "text", text: "y" }]];
          }, function (ok) { results.push(ok); });
          pendingCbs[0](false);                                 // first request fails
          return pendingCbs.length === 1 && results.length === 1 && results[0] === false;  // AND semantics
        })()
        """, "failed request stops remaining chunks and reports false once")

        expectTrue(ctx, """
        (function () {
          var sentLog = []; var results = [];
          var fakeSender = function (events, seq, done) { sentLog.push(events); };
          var queue = new OPDRemoteCore.SerialQueue(fakeSender);
          queue.enqueueBatch(function () { return []; }, function (ok) { results.push(ok); });
          return sentLog.length === 0 && results.length === 1 && results[0] === true
                 && queue.inflight === false && queue.pending.length === 0;
        })()
        """, "empty build skips the wire, reports ok, and drains the queue")

        // --- M15 keep-alive ping (time-window seam + server-timeout parity) ---
        expectTrue(ctx, "OPDRemoteCore.pingDue(0, 1) === true",
                   "never pinged (lastPingAt=0 sentinel) → first ping due immediately")
        expectTrue(ctx, "OPDRemoteCore.pingDue(1000, 25000) === false",
                   "24 s after the last ping → not yet due (interval 25 s)")
        expectTrue(ctx, "OPDRemoteCore.pingDue(1000, 26000) === true",
                   "exactly 25 s after the last ping → due (boundary inclusive)")
        expectTrue(ctx, "OPDRemoteCore.pingDue(1000, 31000) === true",
                   "30 s after the last ping → overdue")
        expectTrue(ctx, "OPDRemoteCore.pingDue(5000, 3000) === true",
                   "clock moved backwards (sleep resume / NTP step) → due, resync instead of stall")
        expectTrue(ctx, "OPDRemoteCore.KEEPALIVE_INTERVAL_MS <= 30000 && OPDRemoteCore.KEEPALIVE_INTERVAL_MS < 60000",
                   "keep-alive cadence stays well under the server ownerIdleTimeout (60 s, OPDRemoteServer.swift)")

        // --- M18 long-poll /status (poll-delay seam + backoff parity) ---
        expectTrue(ctx, "OPDRemoteCore.pollDelayMs(true) === 0",
                   "held response (token moved or idle timeout) → re-arm immediately")
        expectTrue(ctx, "OPDRemoteCore.pollDelayMs(false) === 1000",
                   "instant answer (old server / failed fetch) → 1 s backoff")
        expectTrue(ctx, "OPDRemoteCore.POLL_BACKOFF_MS < 3000",
                   "backoff stays strictly under the pre-M18 3 s poll (index.html)")


        // Regression oracle: HID clear RELEASES keys; it does not edit text.
        // Apply wire events to a target buffer using USB HID Backspace semantics.
        ctx.evaluateScript("""
        function applyToTarget(text, events) {
          events.forEach(function (e) {
            if (e.type === 'text') text += e.text;
            if (e.type === 'key' && e.usage === 'backspace')
              text = OPDRemoteCore.sliceLastGrapheme(text);
          });
          return text;
        }
        """)
        expectTrue(ctx, "applyToTarget('cat', OPDRemoteCore.buildTextBatch('cat', 'cot')) === 'cot'",
                   "editing a draft changes the target text, not only the event shape")
        expectTrue(ctx, "applyToTarget('cat', OPDRemoteCore.buildTextBatch('cat', '')) === ''",
                   "deleting the entire draft deletes its target text")
        expectTrue(ctx, """
        (function () { var segmenter = Intl.Segmenter; Intl.Segmenter = undefined;
          try { return OPDRemoteCore.sliceLastGrapheme('a🙂') === 'a'; }
          finally { Intl.Segmenter = segmenter; }
        })()
        """, "UTF-16 fallback never leaves a lone surrogate")

        // Execute the actual inline page with fake DOM/transport boundaries.
        // Promises settle between evaluateScript calls; requests remain under test control.
        let html = try! String(contentsOf: jsURL.deletingLastPathComponent().appendingPathComponent("index.html"), encoding: .utf8)
        let inline = html.components(separatedBy: "<script>")[1].components(separatedBy: "</script>")[0]
        let root = jsURL.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let fixture = try! String(contentsOf: root.appendingPathComponent("tests/fixtures/remote_page_dom.js"), encoding: .utf8)
        func page() -> JSContext {
            let c = JSContext()!
            c.exceptionHandler = ctx.exceptionHandler
            c.evaluateScript(js); c.evaluateScript(fixture); c.evaluateScript(inline)
            c.evaluateScript("reply('/status', {focus:'A', connected:true, you:'owner', accepted:true, held:false})")
            return c
        }
        let toolbar = page()
        toolbar.evaluateScript("input('command'); buttons[0].fire('click')")
        expectTrue(toolbar, "JSON.stringify(wireEvents()[0]) === JSON.stringify([{type:'text',text:'command'},{type:'key',usage:'enter'}])",
                   "toolbar Enter flushes pending text before the key")
        let focus = page()
        focus.evaluateScript("input('a'); runTimer(200); input('ab'); runTimer(200); runTimer(1000)")
        focus.evaluateScript("reply('/status', {focus:'B', connected:true, you:'owner', accepted:true, held:true})")
        focus.evaluateScript("reply('/event', {ok:true,events:1})")
        expectTrue(focus, "wireEvents().length === 1 && elements.pad.value === ''",
                   "focus change invalidates queued draft before it reaches the wire")

        let partial = page()
        partial.evaluateScript("input('x'.repeat(100)); runTimer(200)")
        partial.evaluateScript("reply('/event', {ok:true,events:1})")
        partial.evaluateScript("input(''); runTimer(200)")
        partial.evaluateScript("reply('/event', {ok:true,events:64})")
        partial.evaluateScript("reply('/event', {error:'busy'}, 503)")
        partial.evaluateScript("input('z'); runTimer(200)")
        expectTrue(partial, "wireEvents()[3].filter(function(e) {return e.usage === 'backspace';}).length === 36",
                   "partial success commits 64 deletions before a rejected suffix; next edit cannot repeat them")
        let splitFocus = page()
        splitFocus.evaluateScript("input('x'.repeat(100)); runTimer(200)")
        splitFocus.evaluateScript("reply('/event', {ok:true,events:1})")
        splitFocus.evaluateScript("input(''); runTimer(200); runTimer(1000)")
        splitFocus.evaluateScript("reply('/status', {focus:'B',connected:true,you:'owner',accepted:true,held:true})")
        splitFocus.evaluateScript("reply('/event', {ok:true,events:64})")
        expectTrue(splitFocus, "wireEvents().length === 2",
                   "field change stops even materialized later requests of the active split job")
        let mode = page()
        mode.evaluateScript("input('pending'); elements.modeLocal.fire('click')")
        mode.evaluateScript("reply('/event', {local:true,connected:false})")
        mode.evaluateScript("timers.filter(function(t) {return t.fn && t.delay===200;}).forEach(function(t) {var f=t.fn;t.fn=null;f();})")
        expectTrue(mode, "wireEvents().length === 1 && wireEvents()[0][0].type === 'local'",
                   "Tablet mode cancels a pending text debounce")

        // M21 (Issue 2): takeover/re-pair must drop the stale acked mirror —
        // a stale `sent` made later deletions erase the OTHER phone's freshly
        // typed text. Live repro: A "aa" → B takes over "bb" → A re-pairs →
        // A's backspace ate B's "b"; an edited buffer erases 2 chars (B's
        // "bb"). After the reset, typing appends (fresh-session semantics).
        let displaced = page()
        displaced.evaluateScript("input('aa'); runTimer(200)")
        displaced.evaluateScript("reply('/event', {ok:true,events:1})")          // sent="aa"
        displaced.evaluateScript("input('ab'); runTimer(200)")                   // A keeps typing → 409
        displaced.evaluateScript("reply('/event', {error:'owner_taken'}, 409)")
        displaced.evaluateScript("elements.token.value = 'ABCD23'; elements.tokenBtn.fire('click')")
        displaced.evaluateScript("reply('/event', {ok:true,events:1})")          // re-pair hello 200
        displaced.evaluateScript("input('cc'); runTimer(200)")
        displaced.evaluateScript("reply('/event', {ok:true,events:1})")
        expectTrue(displaced, "JSON.stringify(wireEvents()[3]) === JSON.stringify([{type:'text',text:'cc'}])",
                   "M21: 409 owner_taken + re-pair resets the mirror — later typing appends, never erases the other phone's text")

        let rep = page()
        rep.evaluateScript("input('aa'); runTimer(200)")
        rep.evaluateScript("reply('/event', {ok:true,events:1})")                // sent="aa"
        rep.evaluateScript("elements.token.value = 'ABCD23'; elements.tokenBtn.fire('click')")
        rep.evaluateScript("reply('/event', {ok:true,events:1})")                // hello 200 (idle takeover — no 409 seen)
        rep.evaluateScript("input('cc'); runTimer(200)")
        rep.evaluateScript("reply('/event', {ok:true,events:1})")
        expectTrue(rep, "JSON.stringify(wireEvents()[2]) === JSON.stringify([{type:'text',text:'cc'}])",
                   "M21: re-pair after an idle takeover resets the mirror (fresh-session append)")

        // M21 (Issue 2, third route — both phones backgrounded): A's page is
        // displaced silently (no 409/hello seen while backgrounded); it resumes
        // and re-claims via ping (server `.claim` → 200), the poll flips
        // displaced back to false — the acked mirror is still stale (B typed in
        // between) and must be dropped before the next deletion.
        let bg = page()
        bg.evaluateScript("input('aa'); runTimer(200)")
        bg.evaluateScript("reply('/event', {ok:true,events:1})")           // sent="aa"
        bg.evaluateScript("runTimer(1000)")                                // re-arm poll
        bg.evaluateScript("reply('/status', {focus:'A', connected:true, you:'other', accepted:true, held:false})")
        bg.evaluateScript("runTimer(1000)")                               // re-arm poll
        bg.evaluateScript("reply('/status', {focus:'A', connected:true, you:'owner', accepted:true, held:false})")
        bg.evaluateScript("input('cc'); runTimer(200)")
        bg.evaluateScript("reply('/event', {ok:true,events:1})")
        expectTrue(bg, "JSON.stringify(wireEvents()[1]) === JSON.stringify([{type:'text',text:'cc'}])",
                   "M21: backgrounded-takeover re-claim flip drops the stale mirror")

        // M21 (Issue 2, coverage): re-pair after a rejected token starts a
        // fresh buffer — an un-acked pad buffer is dropped with the mirror
        // (the document may have been edited while unpaired).
        let unacked = page()
        unacked.evaluateScript("input('xx'); runTimer(200)")
        unacked.evaluateScript("reply('/event', {error:'bad_token'}, 401)")
        unacked.evaluateScript("elements.token.value = 'ABCD23'; elements.tokenBtn.fire('click')")
        unacked.evaluateScript("reply('/event', {ok:true,events:1})")
        expectTrue(unacked, "elements.pad.value === ''",
                   "M21: re-pair after a rejected token starts a fresh buffer")
        if failures > 0 {
            fputs("\(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: remote_page_js_test (\(assertions) assertions: wire-cap parity (4096 B / 64 events) + utf8Size + grapheme backspace (UAX #29) + UTF-8 char-boundary chunking (1400 汉 / ASCII / mixed / empty / oversized) + draft-semantics batches (a/b→aab, cat→cot, delta, fresh, noop) + realtime-key batches (Enter-before-debounce, 🙂 backspace in-sync + pre-debounce) + serial queue (FIFO, one-in-flight, cb-then-pump, numbering, failure drain) + lazy batch (send-time build, multi-request AND, empty skip) + keep-alive ping (first-immediate, 24 s quiet, 25 s boundary, overdue, clock-back resync, cadence < server 60 s idle) + long-poll poll-delay (held→0, instant→1 s backoff < 3 s) + inline-page DOM harness (toolbar Enter flush, focus-change clear, partial-success commits, split-job stop, tablet-mode debounce cancel, M21 takeover/re-pair mirror reset) GREEN)")
    }
}