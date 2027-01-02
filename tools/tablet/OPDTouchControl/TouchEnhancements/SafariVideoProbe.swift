// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

/// AppKit-free probe and reply handling shared by the bridge and host tests.
enum SafariVideoProbe {
    /// Page-local random identity for one document, player instance and media source.
    struct Reading: Equatable, Sendable {
        let id: String
        let paused: Bool
        let canSeek: Bool
    }

    // MARK: - Payload protocol (unchanged wire format: id.state.seekable)

    /// Renders `Reading` into the payload text consumed by `TouchBarVideo(payload:)`.
    static func payload(for reading: Reading) -> String {
        reading.id + "." + (reading.paused ? "paused" : "playing") + "." + (reading.canSeek ? "seek" : "fixed")
    }

    /// Parses a probe reply of the form `ok.<payload>` / `ok.nil` / a probe error.
    /// Returns nil when no live video was found (front document has no player,
    /// Safari has no front document or is not running).
    static func parse(reply: String) -> Reading? {
        guard reply.hasPrefix("ok.") else { return nil }
        let body = String(reply.dropFirst(3))
        if body == "nil" { return nil }
        guard let video = TouchBarVideo(payload: Substring(body)) else { return nil }
        return Reading(id: video.id, paused: video.paused, canSeek: video.canSeek)
    }

    // MARK: - AppleScript error taxonomy

    enum ProbeError: Equatable, Sendable {
        /// Safari is not running or has no front document (AppleScript -1728 /
        /// -2700 or the `missing value` reply). No video, not a setup problem.
        case noDocument
        /// Safari rejected "do JavaScript".
        case scriptingDisabled
        /// The Apple Events permission was denied or not yet granted: the
        /// TCC gate answers -1743 until the user picks "Allow" (and -1744
        /// while the prompt is still up). Polling cannot help until then.
        case permissionDenied
        /// Any other AppleScript failure (Safari launching, timeout, ...).
        case failed
    }

    /// Classifies an NSAppleScript error into the probe taxonomy. `number` is
    /// the AppleScript error number from the error dictionary.
    static func classify(number: Int) -> ProbeError {
        switch number {
        case -1728, -2700, -1721: return .noDocument
        case 8, -8: return .scriptingDisabled
        case -1743, -1744: return .permissionDenied
        default: return .failed
        }
    }

    // Permission checks and playback controls share one serial AppleScript executor.
    static let scriptQueue = DispatchQueue(label: "org.unixnu.OPDTouchControl.safariVideo", qos: .userInitiated)

    #if os(macOS)
    /// Decode the Apple event on the script queue. Only send the value back to the main actor.
    static func execute(_ source: String) -> (reply: String?, error: ProbeError?) {
        dispatchPrecondition(condition: .onQueue(scriptQueue))
        guard let script = NSAppleScript(source: source) else { return (nil, .failed) }
        var info: NSDictionary?
        let result = script.executeAndReturnError(&info)
        if let number = info?[NSAppleScript.errorNumber] as? Int {
            return (nil, classify(number: number))
        }
        guard let reply = result.stringValue else { return (nil, .failed) }
        return (reply, nil)
    }
    #endif

    /// A trivial `1 + 0` probe: proves "do JavaScript" works in the front
    /// document without touching any page state.
    static func permissionJavaScript() -> String { "1 + 0" }

    // MARK: - JavaScript probe source

    static func javaScript() -> String { probe(command: "") }

    private static func probe(command: String) -> String {
        """
        (function() {
          if (document.hidden) return 'ok.nil';
          var videos = document.querySelectorAll('video');
          var v = null, bestArea = 0;
          for (var i = 0; i < videos.length; i++) {
            var candidate = videos[i];
            if (!candidate || candidate.error || candidate.ended ||
                !(candidate.videoWidth > 0 && candidate.videoHeight > 0)) continue;
            var style = window.getComputedStyle(candidate);
            if (style.visibility !== 'visible' || style.display === 'none' || Number(style.opacity) === 0) continue;
            if (candidate.checkVisibility && !candidate.checkVisibility({opacityProperty:true, visibilityProperty:true})) continue;
            var r = candidate.getBoundingClientRect();
            var width = Math.max(0, Math.min(r.right, window.innerWidth) - Math.max(0, r.left));
            var height = Math.max(0, Math.min(r.bottom, window.innerHeight) - Math.max(0, r.top));
            if (width * height > bestArea) { bestArea = width * height; v = candidate; }
          }
          if (!v) return 'ok.nil';
          var key = Symbol.for('org.unixnu.OPDTouchControl.players');
          if (!document[key]) Object.defineProperty(document, key, {value: new WeakMap()});
          var players = document[key], item = players.get(v);
          var src = v.currentSrc || v.src || '';
          if (!item || item.src !== src || item.stream !== v.srcObject) {
            var bytes = crypto.getRandomValues(new Uint8Array(16));
            var token = Array.from(bytes, function(b) { return b.toString(16).padStart(2, '0'); }).join('');
            if (!item) v.addEventListener('emptied', function() { players.delete(v); }, {once:true});
            item = {id:token, src:src, stream:v.srcObject};
            players.set(v, item);
          }
          var id = item.id;
          var ranges = [];
          try {
            for (var j = 0; j < v.seekable.length; j++) {
              var a = v.seekable.start(j), b = v.seekable.end(j);
              if (isFinite(a) && isFinite(b) && b > a) ranges.push([a,b]);
            }
          } catch (e) { ranges = []; }
          var seekable = ranges.length > 0 && isFinite(v.duration) && v.duration > 0 &&
                         v.duration - ranges[ranges.length-1][1] < 30;
          function seek(to) {
            if (!seekable) return;
            var closest = ranges[0][0];
            for (var i = 0; i < ranges.length; i++) {
              var point = Math.max(ranges[i][0], Math.min(to, ranges[i][1]));
              if (Math.abs(point - to) < Math.abs(closest - to)) closest = point;
            }
            v.currentTime = closest;
          }
          \(command)
          return 'ok.' + id + '.' + (v.paused ? 'paused' : 'playing') + '.' + (seekable ? 'seek' : 'fixed');
        })()
        """
    }

    /// Wraps `js` into the AppleScript source sent to Safari. Query form.
    /// A short-circuit guard answers "none" without launching Safari or firing
    /// the Apple Events permission prompt when Safari is not even running.
    static func appleScriptSource(query js: String, requireForeground: Bool = false) -> String {
        let foreground = requireForeground ? "if not frontmost then return \"none\"\n" : ""
        return "if application \"Safari\" is not running then return \"none\"\n" +
        "tell application \"Safari\"\n" +
        foreground + "if (count of documents) is 0 then return \"none\"\n" +
        "do JavaScript " + appleScriptString(js) + " in front document\n" +
        "end tell"
    }

    /// Escapes a JS source string into an AppleScript string literal.
    static func appleScriptString(_ text: String) -> String {
        "\"" + text.replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
            + "\""
    }

    /// Action script: pause / play / seek ±10 s on the same main video.
    /// `id` must equal the probe id of the element the action targets; the
    /// script re-derives the element and returns `ok.<payload>` again so the
    /// caller gets fresh state in the same round trip.
    static func javaScript(action: TouchBarAction, id: String,
                           expiresAt: TimeInterval = Date().timeIntervalSince1970 + 1.5) -> String {
        guard id.utf8.count == 32, id.allSatisfy({ $0.isASCII && $0.isHexDigit }) else { return javaScript() }
        let command: String
        switch action {
        case .play: command = "if (v.paused) v.play().catch(function() {})"
        case .pause: command = "if (!v.paused) v.pause()"
        case .back10: command = "seek(Math.max(0, v.currentTime - 10))"
        case .forward10: command = "seek(Math.min(v.duration, v.currentTime + 10))"
        default: return javaScript()
        }
        let expiry = Int64(expiresAt * 1000)
        return probe(command: "if (Date.now() >= \(expiry) || id !== '\(id)' || !document.hasFocus()) return 'ok.nil'; \(command);")
    }
}

/// A timed-out Apple event still owns the only worker slot until it returns.
final class SafariVideoRequest: @unchecked Sendable {
    private let lock = NSLock()
    private var cancelled = false
    private let deadline: TimeInterval

    init(now: TimeInterval = ProcessInfo.processInfo.systemUptime, lifetime: TimeInterval = 1.5) {
        deadline = now + lifetime
    }

    func cancel() {
        lock.lock()
        cancelled = true
        lock.unlock()
    }

    func isCurrent(now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return !cancelled && now < deadline
    }
}

struct SafariVideoActions {
    private var queue: [(action: TouchBarAction, id: String, at: TimeInterval)] = []

    mutating func append(_ action: TouchBarAction, id: String, now: TimeInterval = ProcessInfo.processInfo.systemUptime) {
        guard queue.count < 16 else { return }
        queue.append((action, id, now))
    }

    mutating func next(id: String?, now: TimeInterval = ProcessInfo.processInfo.systemUptime) -> (action: TouchBarAction, deadline: TimeInterval)? {
        guard let first = queue.first else { return nil }
        guard first.id == id else { clear(); return nil }
        queue.removeAll { now - $0.at >= 1.5 }
        guard !queue.isEmpty else { return nil }
        let pending = queue.removeFirst()
        return (pending.action, pending.at + 1.5)
    }

    mutating func clear() { queue.removeAll() }
}
