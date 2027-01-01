// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDRemoteCore — phone-page core module (pure JS: zero DOM, zero fetch).
//
// Same-source principle: tests/remote_page_js_test.swift EVALUATES THIS FILE
// inside JavaScriptCore (the host `node` on the maintainer Mac is a broken
// container wrapper) — the Gate C test and the shipped page run the very same
// code; Safari executes this file in the browser too.
//
// M12 (audit item 4: input ordering / draft semantics):
//   - MAX_TEXT_BYTES / MAX_EVENTS_PER_REQUEST mirror OPDRemoteProto's wire caps
//     (OPDRemoteProto.swift:68-69); parity vectors pin them.
//   - utf8Size / chunkText: UTF-8 chunking at CHARACTER boundaries — a 1400-汉
//     paste (4200 B) becomes 4095+105 B chunks, never a lone surrogate, never
//     a server-side oversizeText 400.
//   - sliceLastGrapheme: UAX #29 grapheme-aware backspace — 🙂 is TWO UTF-16
//     code units and must die together (pre-M12 slice(0,-1) left a lone
//     surrogate); Intl.Segmenter with a code-unit fallback.
//   - buildTextBatch: append-only deltas vs suffix correction for edited buffers.
//   - buildRealtimeBatch: real-time keys (Enter/Backspace) ride in the SAME
//     batch as the pending text — ordered arrival, no debounce race.
//   - SerialQueue: one in-flight request at a time, FIFO arrival, strictly
//     increasing batch numbers; enqueueBatch defers the build to SEND TIME so a
//     job queued behind an in-flight one never ships a stale delta (the M12
//     Enter-before-debounce duplicate-text race).
//
// M15 (audit item, keep-alive): KEEPALIVE_INTERVAL_MS / pingDue — the page's
// ping cadence (25 s, well under the server's 60 s owner idle timeout) keeps the
// paired session alive while the phone is idle or backgrounded; the time-window
// decision is this pure seam, pinned by host vectors.
//
// M18 (audit: field-switch clear latency): POLL_BACKOFF_MS / pollDelayMs — the
// page long-polls /status (?wait=1); a held response re-arms immediately, an
// instant answer backs off 1 s (never hot-spins); pinned by host vectors.
(function (global) {
  "use strict";

  var MAX_TEXT_BYTES = 4096;         // OPDRemoteProto.maxTextBytes
  var MAX_EVENTS_PER_REQUEST = 64;   // OPDRemoteProto.maxEventsPerRequest
  // M15: keep-alive ping cadence — must stay well under the server's owner idle
  // timeout (OPDRemoteServer.ownerIdleTimeout = 60 s); a parity vector pins it.
  var KEEPALIVE_INTERVAL_MS = 25000;

  function utf8Size(s) {
    var n = 0;
    for (var i = 0; i < s.length; i++) {
      var cp = s.codePointAt(i);
      n += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
      i += (cp > 0xFFFF ? 2 : 1) - 1;
    }
    return n;
  }

  function sliceLastGrapheme(s) {
    if (!s) return "";
    if (typeof Intl !== "undefined" && Intl.Segmenter) {
      var segs = Array.from(new Intl.Segmenter("en", { granularity: "grapheme" }).segment(s));
      if (segs.length === 0) return "";
      return s.slice(0, segs[segs.length - 1].index);
    }
    // Fallback (no Intl.Segmenter): drop the last code point — never a lone surrogate.
    var last = s.charCodeAt(s.length - 1);
    var units = last >= 0xDC00 && last <= 0xDFFF && s.length > 1 &&
      s.charCodeAt(s.length - 2) >= 0xD800 && s.charCodeAt(s.length - 2) <= 0xDBFF ? 2 : 1;
    return s.slice(0, s.length - units);
  }

  function chunkText(text, maxBytes) {
    var cap = maxBytes || MAX_TEXT_BYTES;
    var chunks = [];
    var cur = "";
    var curBytes = 0;
    for (var i = 0; i < text.length;) {
      var cp = text.codePointAt(i);
      var size = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
      var units = cp > 0xFFFF ? 2 : 1;
      if (cur.length > 0 && curBytes + size > cap) {
        // A single character wider than the cap passes through as its own
        // chunk (never dropped, never split mid-code-point).
        chunks.push(cur); cur = ""; curBytes = 0;
      }
      cur += text.slice(i, i + units);
      curBytes += size;
      i += units;
    }
    if (cur.length > 0) chunks.push(cur);
    return chunks;
  }

  /// Draft semantics: append-only buffer → delta only; edited buffer →
  /// Backspace + changed suffix; fresh session → whole buffer; no change → nothing.
  function graphemes(s) {
    if (typeof Intl !== "undefined" && Intl.Segmenter) {
      return Array.from(new Intl.Segmenter("en", {granularity: "grapheme"}).segment(s), function (v) { return v.segment; });
    }
    return Array.from(s); // older engines: code points, never split a surrogate pair
  }

  function buildTextBatch(prev, next) {
    if (next === prev) return [];
    var before = graphemes(prev), after = graphemes(next), common = 0;
    while (common < before.length && common < after.length && before[common] === after[common]) common++;
    var events = [];
    // Only erase the suffix previously typed by this page. HID clear releases
    // keys and cannot replace text; selecting all would erase unrelated content.
    for (var i = common; i < before.length; i++) events.push({type: "key", usage: "backspace"});
    var suffix = after.slice(common).join("");
    if (suffix) events.push({type: "text", text: suffix});
    return events;
  }

  /// Real-time key batch: the pending text flush (buildTextBatch — delta or
  /// suffix correction) rides in the SAME batch with the key LAST, so the key always
  /// lands after the text it terminates/edits. `after` is the phone buffer the
  /// page converges to: unchanged for Enter, one UAX #29 grapheme shorter for
  /// Backspace (the tablet's own backspace deletes one composed character —
  /// the mirrors stay in step).
  function buildRealtimeBatch(prev, next, usage, isBackspace) {
    var after = isBackspace ? sliceLastGrapheme(next) : next;
    var events = buildTextBatch(prev, next);
    if (usage) events.push({ type: "key", usage: usage });
    return { after: after, events: events };
  }

  /// M15 (audit item, time-window seam): a keep-alive ping is due when the last
  /// one is at least `intervalMs` old. `lastPingAt = 0` (never pinged) is due
  /// immediately; a clock that moved backwards (resume from sleep / NTP step) is
  /// also due — resync instead of stalling until wall time catches up.
  function pingDue(lastPingAt, now, intervalMs) {
    if (!lastPingAt) return true;               // never pinged (sentinel 0) → due now
    var interval = intervalMs || KEEPALIVE_INTERVAL_MS;
    return now - lastPingAt >= interval || now < lastPingAt;
  }

  /// M18 (audit: field-switch clear latency): the page long-polls /status
  /// (?wait=1) — the server holds the request until the focus token changes or
  /// statusHold (20 s, OPDRemoteServer.statusHold) elapses and marks the
  /// response `held: true`. A held response re-arms the loop immediately; an
  /// instant answer (old server without hold support, or a failed fetch) backs
  /// off so the loop never hot-spins.
  var POLL_BACKOFF_MS = 1000;

  function pollDelayMs(held) {
    return held ? 0 : POLL_BACKOFF_MS;
  }

  /// One in-flight request at a time; FIFO arrival; `seq` strictly increases
  /// per send (batch numbering on the wire). A failed batch still drains the
  /// queue and reports its result.
  function SerialQueue(sender) {
    this.sender = sender;
    this.pending = [];
    this.inflight = false;
    this.seq = 0;
  }

  SerialQueue.prototype.enqueue = function (events, cb) {
    this.pending.push({ events: events, cb: cb });
    this.pump();
  };

  // M12: a LAZY batch — `build()` runs AT SEND TIME (against the freshest
  // mirror state), so a job queued behind an in-flight one never ships a stale
  // delta. `build()` returns one event-list or a list of event-lists (multi-
  // request); all requests ship serially under this job and `cb` fires ONCE
  // after the last, with the AND of the results. An empty build skips the wire.
  SerialQueue.prototype.enqueueBatch = function (build, cb, progress, valid) {
    this.pending.push({ build: build, cb: cb, progress: progress, valid: valid });
    this.pump();
  };

  function normalizeLists(built) {
    if (!Array.isArray(built) || !built.length) return [[]];
    return Array.isArray(built[0]) ? built : [built];
  }

  SerialQueue.prototype.pump = function () {
    if (this.inflight || this.pending.length === 0) return;
    var job = this.pending.shift();
    this.inflight = true;
    var self = this;
    if (job.build) {
      var lists = normalizeLists(job.build());
      var idx = 0;
      var okAll = true;
      var sendNext = function () {
        if (job.valid && !job.valid()) { okAll = false; idx = lists.length; }
        if (idx >= lists.length) {
          if (job.cb) job.cb(okAll);
          self.inflight = false;
          self.pump();
          return;
        }
        var list = lists[idx++];
        if (!list || !list.length) { sendNext(); return; }
        var seq = ++self.seq;
        self.sender(list, seq, function (ok) {
          okAll = okAll && ok;
          if (ok && job.progress) job.progress(list);
          if (!ok) idx = lists.length; // never continue a partially rejected job
          sendNext();
        });
      };
      sendNext();
      return;
    }
    var events = job.events;
    if (!events || !events.length) {
      if (job.cb) job.cb(true);
      self.inflight = false;
      self.pump();
      return;
    }
    var seq = ++self.seq;
    var done = function (ok) {
      if (job.cb) job.cb(ok);
      self.inflight = false;
      self.pump();
    };
    self.sender(events, seq, done);
  };

  // Track only acknowledged edits. clear releases HID state; navigation
  // ends a page draft separately and does not mutate this text mirror.
  function applyTextEvents(text, events) {
    events.forEach(function (event) {
      if (event.type === "text") text += event.text;
      else if (event.type === "key" && event.usage === "backspace") text = sliceLastGrapheme(text);
    });
    return text;
  }

  global.OPDRemoteCore = {
    MAX_TEXT_BYTES: MAX_TEXT_BYTES,
    MAX_EVENTS_PER_REQUEST: MAX_EVENTS_PER_REQUEST,
    utf8Size: utf8Size,
    sliceLastGrapheme: sliceLastGrapheme,
    chunkText: chunkText,
    buildTextBatch: buildTextBatch,
    buildRealtimeBatch: buildRealtimeBatch,
    KEEPALIVE_INTERVAL_MS: KEEPALIVE_INTERVAL_MS,
    pingDue: pingDue,
    POLL_BACKOFF_MS: POLL_BACKOFF_MS,
    pollDelayMs: pollDelayMs,
    SerialQueue: SerialQueue,
    applyTextEvents: applyTextEvents,
  };
})(typeof globalThis !== "undefined" ? globalThis : (typeof window !== "undefined" ? window : this));