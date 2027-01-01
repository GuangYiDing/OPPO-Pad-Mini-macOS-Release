// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDRemoteServer — phone-as-keyboard HTTP listener + mDNS publish + token/owner.
//
// Design: docs/PHONE_KEYBOARD_DESIGN.md §4/§5/§6.
// Transport: NWListener (always-on while enabled), minimal HTTP/1.1 (GET page,
// GET /status, POST /event). No WebSocket, no TLS — plain text on the trusted
// same-LAN, gated by a high-entropy pairing token and a single owner session:
// the exposure is comparable to typing an AirDrop pairing code, but the
// transport itself is NOT encrypted (do not reuse it off-LAN). The phone initiates every
// connection, so the tablet only *publishes* mDNS (no Local Network TCC for
// page loads).
// Threading: everything runs on one serial `queue`; MainActor callers hop in
// via Task { @MainActor in } (see TouchControlStore).

import Foundation
import Network
import Darwin

public struct OPDRemoteStatus {
    public var connected: Bool = false
    public var ownerName: String = ""
    public var pageVersion: Int?
    public var manualAccept: Bool = false
    public var accepted: Bool = false
    /// M10 (audit item 3): the listener is actually up (not merely toggled on).
    public var running: Bool = false
    /// M10: last start/listen failure reason, nil when healthy.
    public var failure: String?
}

/// M18 (long-poll /status — pure seam, host test compiles the same source):
/// One held-response closure per connection id. `/status?wait=1` arms a
/// waiter; `fire()` drains every armed waiter (the focus token moved — answer
/// all held requests NOW); `fireOne(id)` answers a single waiter only while it
/// is still armed (hold-timeout path); `dismiss(id)` drops one without firing
/// (the connection died); `clear()` drops all (server stop).
public struct OPDStatusWaiters {
    private var entries: [ObjectIdentifier: () -> Void] = [:]

    public var count: Int { entries.count }

    public mutating func arm(_ id: ObjectIdentifier, _ fire: @escaping () -> Void) {
        entries[id] = fire
    }

    public mutating func dismiss(_ id: ObjectIdentifier) {
        entries.removeValue(forKey: id)
    }

    public mutating func fireOne(_ id: ObjectIdentifier) {
        guard let fire = entries[id] else { return }
        entries.removeValue(forKey: id)
        fire()
    }

    public mutating func fire() {
        let fired = entries
        entries.removeAll()
        for fire in fired.values { fire() }
    }

    public mutating func clear() {
        entries.removeAll()
    }
}

public final class OPDRemoteServer {
    // MARK: Config (single serial owner — M10, audit item 3: MainActor writes hop
    // through the server queue; queue-side readers touch the locked mirrors
    // directly, so no config value is ever torn between writer and reader)

    private var enabledLocked = false
    // M20 (maintainer review, P0): the pairing credential is a high-entropy
    // random token — a 4-digit code (10^4) is brute-forceable in seconds over
    // the LAN. The store seeds this from prefs at launch; the default here only
    // covers a server constructed before the store wires it.
    private var tokenLocked = OPDRemoteProto.randomToken()
    private var portLocked: UInt16 = 8765
    private var manualAcceptLocked = false
    private var focusTokenLocked = ""

    public var enabled: Bool { get { queue.sync { self.enabledLocked } } set { queue.async { self.enabledLocked = newValue } } }
    public var token: String { get { queue.sync { self.tokenLocked } } set { queue.async { self.tokenLocked = newValue } } }
    public var port: UInt16 { get { queue.sync { self.portLocked } } set { queue.async { self.portLocked = newValue } } }
    public var manualAccept: Bool { get { queue.sync { self.manualAcceptLocked } } set { queue.async { self.manualAcceptLocked = newValue } } }

    /// Tablet focus token (M7, §7): "<frontmost-pid>:<seq>", bumped by the app
    /// on every observed focus change (NSWorkspace activation + OPDFocusMonitor
    /// side-channel). `/status` carries it as `focus`; the phone page clears its
    /// buffer when it changes (tablet switched input field). Same serialized
    /// write path as the rest of the config (M10). M18: every set also drains
    /// the long-poll `/status` waiters — a held request answers the instant the
    /// token moves, so the phone buffer clears at bump time instead of waiting
    /// for the next 3 s poll.
    public var focusToken: String {
        get { queue.sync { self.focusTokenLocked } }
        set { queue.async {
            guard self.focusTokenLocked != newValue else { return }
            self.focusTokenLocked = newValue
            _ = self.onEvents?([.clear])
            self.fireStatusWaitersLocked()
        } }
    }

    /// Per-tablet identity (persisted random 4-hex, stable across launches):
    /// disambiguates several tablets on one LAN segment — mDNS instance name
    /// + `/status` `tablet` bit (§7 of the design doc).
    public let tabletID: String = OPDRemoteServer.loadTabletID()

    private static func loadTabletID() -> String {
        let key = "OPDRemoteTabletID"
        if let existing = UserDefaults.standard.string(forKey: key), !existing.isEmpty {
            return existing
        }
        let id = String(format: "%04x", Int.random(in: 0...0xFFFF))
        UserDefaults.standard.set(id, forKey: key)
        return id
    }

    // MARK: Callbacks (fired on the internal serial queue)

    /// Authenticated event batch → injector (OPDRemoteProto.injectionPlans).
    public var onEvents: (([OPDRemoteEvent]) -> Bool)?
    /// Owner session flipped on/off → keyboard-suppression flag (store).
    public var onActiveChanged: ((Bool) -> Void)?
    /// Owner/status changed → store republishes connected/owner name.
    public var onStatusChanged: (() -> Void)?

    public static let ownerIdleTimeout: TimeInterval = 60

    /// M18: long-poll budget for `/status?wait=1` — the held request returns as
    /// soon as the focus token changes (fireStatusWaitersLocked) or after this
    /// many seconds idle; the page re-arms immediately either way.
    public static let statusHold: TimeInterval = 20

    private let queue = DispatchQueue(label: "com.opd.remote.server")
    private var listener: NWListener?
    private var mdns: NetService?
    private var ownerID: String?
    private var ownerName: String = ""
    private var ownerAccepted: Bool = false
    private var ownerLocalMode: Bool = false
    private var pageVersion: Int?
    private var lastActivity: Date = .distantPast
    private var running = false

    // M10 (audit item 3): lifecycle generation + connection bookkeeping (server
    // queue). Every listener callback / watchdog closure captures the generation
    // it was armed under; stop() bumps it, so a superseded generation's late
    // callback can never clobber the restarted listener (pre-M10: an old
    // .cancelled/.failed handler nil'd the NEW listener and cleared `running`).
    private var generation = 0
    private var liveConnections: [NWConnection] = []
    private var pendingReads: [ObjectIdentifier: Date] = [:]
    /// M15 (audit item, production logging): per-connection "METHOD path" label
    /// stored at route() and consumed ONCE by respond() — a whole request logs
    /// exactly one line instead of conn-accepted/route/respond/send-done.
    private var routeInfo: [ObjectIdentifier: String] = [:]
    /// M18: held `/status?wait=1` responses, one per connection (server queue).
    private var statusWaiters = OPDStatusWaiters()
    private var lastFailure: String?

    public static let maxConnections = 4
    public static let connReadTimeout: TimeInterval = 30

    // M20 (maintainer review, P0): the failed-credential budget is keyed by the
    // request's source IP — one noisy client cannot exhaust the whole listener's
    // budget, and every bucket stays bounded. A trip (a bucket reaching the
    // limit) arms a global exponential backoff (window · 2^(trips−1), capped),
    // so an unattended brute-force run slows down instead of recovering after
    // one idle window; the CORRECT token is also refused while backoff is live.
    public static let badTokenLimit = 5
    public static let badTokenWindow: TimeInterval = 60
    public static let maxBucketedIPs = 64
    public static let backoffCap: TimeInterval = 15 * 60
    private var failuresByIP: [String: [Date]] = [:]
    private var backoffUntil: Date = .distantPast
    private var backoffTrips = 0

    // M9 (audit item 2): framing caps + sanitized failure counters (server queue).
    public static let headCap = 16 * 1024
    public static let bodyCap = 256 * 1024
    private var failureCounters: [String: Int] = [:]

    public var status: OPDRemoteStatus {
        queue.sync {
            OPDRemoteStatus(connected: ownerID != nil,
                            ownerName: ownerName,
                            pageVersion: pageVersion,
                            manualAccept: manualAcceptLocked,
                            accepted: ownerAccepted,
                            running: running,
                            failure: lastFailure)
        }
    }

    /// Clear the owner so the next authenticated device claims the keyboard ("接管").
    public func takeOver() {
        queue.async {
            guard self.ownerID != nil else { return }
            self.ownerID = nil
            self.ownerName = ""
            self.ownerAccepted = false
            self.pageVersion = nil
            _ = self.onEvents?([.clear])
            self.onActiveChanged?(false)
            self.onStatusChanged?()
        }
    }

    /// Manual-accept authority (M11, audit item 1): the TABLET decides — the
    /// phone's envelope no longer carries an `accept` field. Approve enables
    /// typing (keyboard suppression flips on); revoke pauses it. Both are no-ops
    /// without a live owner or in the wrong state (idempotent).
    public func approveOwner() {
        queue.async { [weak self] in
            guard let self, self.ownerID != nil, !self.ownerAccepted else { return }
            self.ownerAccepted = true
            self.lastActivity = Date()
            self.onActiveChanged?(true)
            self.onStatusChanged?()
        }
    }

    public func revokeOwner() {
        queue.async { [weak self] in
            guard let self, self.ownerID != nil, self.ownerAccepted else { return }
            self.ownerAccepted = false
            _ = self.onEvents?([.clear])
            self.onActiveChanged?(false)
            self.onStatusChanged?()
        }
    }

    // MARK: Lifecycle

    public func start() {
        queue.async { self.startLocked() }
    }

    /// Synchronous stop (M10, audit item 3): the store's shutdown path needs the
    /// server fully torn down — generation invalidated, connections cancelled,
    /// owner released with its `.clear` injection — BEFORE the HID bridge goes
    /// down, so released keys still land. Idempotent.
    public func stop() {
        queue.sync { self.stopLocked() }
    }

    internal func stopLocked() {
        running = false
        generation += 1 // invalidate every in-flight callback armed under an older generation
        listener?.cancel()
        listener = nil
        mdns?.stop()
        mdns = nil
        for conn in liveConnections { conn.cancel() }
        liveConnections.removeAll()
        pendingReads.removeAll()
        routeInfo.removeAll()
        failuresByIP.removeAll()
        backoffUntil = .distantPast
        backoffTrips = 0
        statusWaiters.clear() // M18: held /status requests die with the connections (page re-polls)
        releaseOwnerLocked()
        onStatusChanged?()
    }

    internal func startLocked() {
        guard !running else { return }
        running = true
        generation += 1
        let gen = generation
        guard let endpointPort = NWEndpoint.Port(rawValue: portLocked) else {
            running = false
            lastFailure = "port_unavailable"
            onStatusChanged?()
            return
        }
        do {
            listener = try NWListener(using: NWParameters.tcp, on: endpointPort)
        } catch {
            running = false
            lastFailure = "listener_init_failed"
            onStatusChanged?()
            return
        }
        lastFailure = nil
        listener?.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            self.applyListenerState(gen, state)
        }
        listener?.newConnectionHandler = { [weak self] conn in
            self?.queue.async { self?.acceptConnection(gen, conn) }
        }
        listener?.start(queue: queue)
        scheduleIdleWatchdog(gen)
    }

    /// Listener state transition, generation-guarded (M10): a callback armed
    /// under a superseded generation is dropped, never applied to the new
    /// listener. Internal seam — the host test drives stale/current generations
    /// directly (Red→Green).
    internal func applyListenerState(_ gen: Int, _ state: NWListener.State) {
        guard self.generation == gen else { return }
        switch state {
        case .ready:
            self.publishMDNSLocked()
            self.onStatusChanged?()
        case .failed, .cancelled:
            if case .failed = state { self.lastFailure = "listener_failed" } else { self.lastFailure = nil }
            self.stopLocked()
        default:
            break
        }
    }

    /// New connection under generation `gen` (M10): stale generations are
    /// rejected, live connections are capped, and every accepted connection
    /// gets a read deadline so a silent phone cannot pin a slot forever.
    internal func acceptConnection(_ gen: Int, _ conn: NWConnection) {
        guard self.generation == gen, running else { conn.cancel(); return }
        guard self.liveConnections.count < Self.maxConnections else {
            self.noteCounter("conn_limit")
            conn.cancel()
            return
        }
        liveConnections.append(conn)
        pendingReads[ObjectIdentifier(conn)] = Date()
        handle(conn)
        scheduleConnDeadline(gen, conn)
    }

    private func scheduleConnDeadline(_ gen: Int, _ conn: NWConnection) {
        queue.asyncAfter(deadline: .now() + Self.connReadTimeout) { [weak self] in
            guard let self, self.generation == gen else { return }
            guard let start = self.pendingReads[ObjectIdentifier(conn)] else { return }
            guard Date().timeIntervalSince(start) >= Self.connReadTimeout else { return }
            self.pendingReads.removeValue(forKey: ObjectIdentifier(conn))
            self.noteCounter("conn_stalled")
            conn.cancel()
        }
    }

    // MARK: Test seams (internal — the host test compiles this same source)

    /// Seed an owner session without HTTP (M10 lifecycle stop test).
    internal func seedOwnerLocked(owner: String, name: String) {
        ownerID = owner
        ownerName = name
        ownerAccepted = !manualAcceptLocked
        lastActivity = Date()
    }

    internal var currentGeneration: Int { queue.sync { generation } }
    internal var isRunning: Bool { queue.sync { running } }

    private func publishMDNSLocked() {
        guard mdns == nil else { return }
        // Unique instance name: several tablets on one segment must not publish
        // an identical mDNS name (§7).
        let svc = NetService(domain: "local.",
                             type: "_opdremote._tcp",
                             name: "OPPO-Pad-Mini Keyboard (\(tabletID))",
                             port: Int32(portLocked))
        mdns = svc
        svc.publish()
    }

    // MARK: Owner routing (M11, audit item 1 — pure seams; the host test compiles
    // the same source)

    public enum OwnerDecision: Equatable {
        case claim      // nobody owns the keyboard — the first authenticated device claims
        case takeover   // a different session re-pairs with an explicit hello
        case sameOwner  // the holder keeps typing (hello or not)
        case ownerTaken // different session without hello — stale page, re-pair prompt
    }

    /// Owner changes happen ONLY through an explicit `.hello` (pairing / re-pair)
    /// or the tablet-side take-over button: a different session arriving without
    /// hello is a stale page state → 409 owner_taken, never a silent takeover by
    /// whoever happens to POST last (pre-M11: any authenticated request claimed /
    /// took over, so a stale tab could steal the keyboard mid-typing).
    public static func ownerDecision(currentOwner: String?, requester: String, hasHello: Bool) -> OwnerDecision {
        guard let current = currentOwner else { return .claim }
        if requester == current { return .sameOwner }
        return hasHello ? .takeover : .ownerTaken
    }

    /// Bad-PIN sliding-window guard: `limit` failures inside `window` seconds
    /// throttle the owner key; attempts at or older than the window edge do not
    /// count. Pure seam (host test: boundary + window-slide vectors).
    public static func isThrottled(_ attempts: [Date], now: Date, limit: Int, window: TimeInterval) -> Bool {
        attempts.filter { now.timeIntervalSince($0) < window }.count >= limit
    }

    // MARK: M20 (maintainer review, P0) security seams — pure statics; the host
    // test compiles the same source and drives literal vectors

    /// Host part of an `http://host[:port]/…` URL, lowercased — nil for anything
    /// else. Ports are ignored (the page and curl both address the tablet's port).
    internal static func urlHost(_ url: String) -> String? {
        guard url.hasPrefix("http://") else { return nil }
        var rest = url.dropFirst("http://".count)
        if let slash = rest.firstIndex(of: "/") { rest = rest[..<slash] }
        guard let host = rest.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: true).first,
              !host.isEmpty else { return nil }
        return String(host).lowercased()
    }

    /// Host names the tablet legitimately serves — its own mDNS name, its
    /// LAN-IP hosts (hotspot / manual-IP fallback) and loopback (the file://
    /// harness and `curl localhost`).
    internal static func allowedHosts(port: UInt16) -> Set<String> {
        var hosts: Set<String> = ["localhost", "127.0.0.1"]
        if let mdnsHost = urlHost(mdnsURL(port: port)) { hosts.insert(mdnsHost) }
        for url in localURLs(port: port) {
            if let host = urlHost(url) { hosts.insert(host) }
        }
        return hosts
    }

    /// Cross-site simple-request guard for POST /event. Any website can fire a
    /// `fetch(url, {mode:'no-cors'})` POST at the tablet from a phone on the
    /// same LAN; these checks make a foreign origin's request fail closed while
    /// the phone page (same-origin) and raw curl (no Origin) keep working. GETs
    /// are exempt — the page itself is a plain document navigation
    /// (Sec-Fetch-Site: none). Returns a sanitized code (also used as the
    /// /status counter key), or nil when admitted.
    internal static func headerRejection(headers: [String: String],
                                          method: String,
                                          allowedHosts: Set<String>) -> String? {
        guard method == "POST" else { return nil }
        let host = (headers["host"] ?? "").trimmingCharacters(in: .whitespaces)
        guard !host.isEmpty else { return "header_bad_host" }
        // Port ignored; a space inside the host part can never match an allowed
        // name (single-token rule).
        let hostName = host.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: true).first
            .map { String($0).lowercased() } ?? ""
        guard allowedHosts.contains(hostName) else { return "header_bad_host" }
        let contentType = (headers["content-type"] ?? "").trimmingCharacters(in: .whitespaces).lowercased()
        guard contentType.hasPrefix("application/json") else { return "header_bad_content_type" }
        let origin = (headers["origin"] ?? "").trimmingCharacters(in: .whitespaces)
        if !origin.isEmpty && origin != "null" {
            guard origin.lowercased() == "http://\(host.lowercased())" else { return "header_bad_origin" }
            // Sec-Fetch-Site is consulted ONLY for a real web origin: a file://
            // harness sends Origin "null" (sandboxed) and must stay usable; curl
            // sends neither header.
            let site = (headers["sec-fetch-site"] ?? "").trimmingCharacters(in: .whitespaces).lowercased()
            if !site.isEmpty && site != "same-origin" && site != "none" { return "header_bad_site" }
        }
        return nil
    }

    /// Brute-force bucket key — the peer's host. `.hostPort(host: .name(_:_), _)`
    /// is the shape a LAN client resolves to; resolved IPv4/IPv6 hosts and
    /// anything else fall back to the endpoint's debug description so no
    /// connection is ever unkeyed.
    internal static func sourceID(from endpoint: NWEndpoint?) -> String {
        guard let endpoint else { return "unknown" }
        if case .hostPort(let host, _) = endpoint {
            switch host {
            case .name(let name, _): return name
            case .ipv4, .ipv6: return String(describing: host)
            default: return String(describing: host)
            }
        }
        return String(describing: endpoint)
    }

    /// Claim the keyboard for a freshly authenticated session (M11): with manual
    /// accept ON the owner starts UNACCEPTED — the tablet confirms via
    /// approveOwner(); pre-M11 the phone's envelope carried an `accept` field the
    /// server honoured, i.e. the phone decided its own admission.
    private func claimLocked(owner: String, name: String) {
        ownerID = owner.isEmpty ? "anon" : owner
        ownerName = name.isEmpty ? "Phone" : name
        ownerAccepted = !manualAcceptLocked
        ownerLocalMode = false
        // The keyboard goes active only once the session is actually accepted —
        // pre-M11: onActiveChanged?(true) fired at claim, suppressing the
        // tablet's virtual keyboard before any human approved the phone.
        onActiveChanged?(ownerAccepted)
    }

    private func releaseOwnerLocked() {
        guard ownerID != nil else { return }
        ownerID = nil
        ownerName = ""
        ownerAccepted = false
        ownerLocalMode = false
        pageVersion = nil
        _ = onEvents?([.clear])
        onActiveChanged?(false)
    }

    /// Takeover (§6): displace the current owner and claim for a different
    /// session. Releases the old owner's held keys; the active flag stays 1
    /// across the swap (a phone still owns the keyboard — no hide/show blip).
    private func takeoverLocked(owner: String, name: String) {
        ownerID = nil
        ownerName = ""
        ownerAccepted = false
        pageVersion = nil
        ownerLocalMode = false
        _ = onEvents?([.clear])
        ownerID = owner.isEmpty ? "anon" : owner
        ownerName = name.isEmpty ? "Phone" : name
        ownerAccepted = !manualAcceptLocked
        // M11 (audit item 1): active only once the session is accepted (manual
        // accept ON → the tablet approves first; pre-M11: always true at takeover).
        onActiveChanged?(ownerAccepted)
    }

    /// Generation-guarded (M10): a watchdog armed under a superseded generation
    /// dies on its next tick instead of re-arming against a restarted server.
    private func scheduleIdleWatchdog(_ gen: Int) {
        queue.asyncAfter(deadline: .now() + 10) { [weak self] in
            guard let self, self.generation == gen else { return }
            self.expireOwnerIfNeeded()
            self.scheduleIdleWatchdog(gen)
        }
    }

    private func expireOwnerIfNeeded() {
        guard ownerID != nil,
              Date().timeIntervalSince(lastActivity) > Self.ownerIdleTimeout else { return }
        releaseOwnerLocked()
        onStatusChanged?()
    }

    // MARK: HTTP framing (M9, audit item 2 — pure seam, host test compiles the same source)

    public enum FramingError: String {
        case headTooLarge, badUtf8, badMethod, badContentLength, conflictingContentLength, bodyTooLarge, truncated
    }

    public struct ParsedRequest {
        public let method: String
        public let path: String
        public let contentLength: Int
        public let body: Data
        /// M20 (maintainer review, P0): lowercased header keys → first value
        /// (duplicate headers keep the first, matching the Host single-token
        /// rule); collected inside the same headCap-bounded head parse.
        public let headers: [String: String]
    }

    public enum ParseOutcome {
        case incomplete
        case complete(ParsedRequest)
        case failure(FramingError)
    }

    /// One HTTP/1.1 framing parse (replaces the duplicated head parse in the old
    /// requestComplete + route). Fail-closed: caps head/body before any arithmetic
    /// and compares completeness by bytes remaining — never `offset + declaredLength`
    /// — so a Content-Length near Int64.max cannot overflow-trap the process
    /// (pre-M9: `headerEnd.upperBound + contentLength` trapped SIGTRAP before the
    /// PIN check, killing the whole control app). Rejects negative, non-numeric and
    /// duplicate Content-Length; returns `.incomplete` only while more bytes are
    /// legitimately expected.
    public static func parseRequest(_ buf: Data,
                                    headCap: Int = OPDRemoteServer.headCap,
                                    bodyCap: Int = OPDRemoteServer.bodyCap) -> ParseOutcome {
        let marker = Data("\r\n\r\n".utf8)
        guard let headerEnd = buf.range(of: marker) else {
            return buf.count > headCap ? .failure(.headTooLarge) : .incomplete
        }
        guard headerEnd.lowerBound <= headCap else { return .failure(.headTooLarge) }
        let headData = buf[buf.startIndex..<headerEnd.lowerBound]
        guard let head = String(data: headData, encoding: .utf8) else { return .failure(.badUtf8) }
        let lines = head.components(separatedBy: "\r\n")
        let parts = (lines.first ?? "").split(separator: " ", maxSplits: 2, omittingEmptySubsequences: true)
        guard parts.count >= 2 else { return .failure(.badMethod) }
        var contentLength = 0
        var sawLength = false
        var headers: [String: String] = [:]
        for line in lines.dropFirst() {
            if line.lowercased().hasPrefix("content-length:") {
                if sawLength { return .failure(.conflictingContentLength) }
                sawLength = true
                let raw = line.dropFirst("content-length:".count).trimmingCharacters(in: .whitespaces)
                guard let n = Int(raw), n >= 0 else { return .failure(.badContentLength) }
                contentLength = n
            }
            // M20 (maintainer review, P0): collect headers (lowercased keys,
            // FIRST value wins on duplicates — the Host single-token rule),
            // bounded by the same headCap the request-line parse applies.
            if let colon = line.firstIndex(of: ":") {
                let name = String(line[..<colon]).trimmingCharacters(in: .whitespaces).lowercased()
                if !name.isEmpty && headers[name] == nil {
                    headers[name] = String(line[line.index(after: colon)...]).trimmingCharacters(in: .whitespaces)
                }
            }
        }
        guard contentLength <= bodyCap else { return .failure(.bodyTooLarge) }
        let bodyStart = headerEnd.upperBound
        guard buf.count - bodyStart >= contentLength else { return .incomplete }
        let body = buf[bodyStart..<bodyStart + contentLength]
        return .complete(ParsedRequest(method: String(parts[0]), path: String(parts[1]),
                                       contentLength: contentLength, body: body, headers: headers))
    }

    private func noteFailure(_ err: FramingError) {
        noteCounter("framing_\(err.rawValue)")
    }

    private func noteCounter(_ key: String) {
        failureCounters[key, default: 0] += 1
        opdKbdPerfLog("[remote] counter \(key) total=\(failureCounters[key] ?? 0)")
    }

    // MARK: HTTP

    private func handle(_ conn: NWConnection) {
        conn.stateUpdateHandler = { [weak self] state in
            if case .failed = state { conn.cancel() }
            switch state {
            case .failed, .cancelled:
                // M10: the connection is gone (answered, timed out or reset) —
                // free its slot and read-deadline entry (state handler runs on
                // the connection's queue).
                self?.dropConnection(conn)
            default:
                break
            }
        }
        // Inbound connections are delivered in .setup; start() drives the state
        // machine (.setup → .preparing → .ready). Without it the connection never
        // becomes usable and armed receives never fire (verified on-device + probe).
        conn.start(queue: queue)
        receive(conn, acc: Data(), generation: generation)
    }

    private func dropConnection(_ conn: NWConnection) {
        liveConnections.removeAll { $0 === conn }
        pendingReads.removeValue(forKey: ObjectIdentifier(conn))
        routeInfo.removeValue(forKey: ObjectIdentifier(conn)) // M15: no leak on unanswered conns
        statusWaiters.dismiss(ObjectIdentifier(conn)) // M18: no leak on dead held conns
    }

    /// Accumulate bytes until a complete HTTP request is present. The phone's
    /// fetch() keeps the connection open, so `isComplete` only fires when the
    /// client times out — routing triggers on request completeness instead. M9:
    /// a single framing parse decides complete / failure / keep-reading; an EOF or
    /// error before a complete request is a truncated reject (not a partial-body
    /// route), and every failure category gets a sanitized counter.
    private func receive(_ conn: NWConnection, acc: Data, generation gen: Int) {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 64 * 1024) { data, _, isComplete, error in
            guard self.generation == gen, self.running else { conn.cancel(); return }
            var next = acc
            if let data { next.append(data) }
            switch Self.parseRequest(next) {
            case .incomplete:
                if isComplete || error != nil {
                    self.noteFailure(.truncated)
                    self.respond(conn, 400, "text/plain", Data("bad request".utf8))
                } else {
                    self.receive(conn, acc: next, generation: gen)
                }
            case .complete(let req):
                self.route(conn, req)
            case .failure(let err):
                self.noteFailure(err)
                self.respond(conn, 400, "text/plain", Data("bad request".utf8))
            }
        }
    }

    /// M9: routes an already-parsed request (no second head parse). The body is
    /// exactly the declared Content-Length bytes — a short body never reaches here
    /// (framing returns `.incomplete` / `.truncated` first).
    private func route(_ conn: NWConnection, _ req: ParsedRequest) {
        pendingReads.removeValue(forKey: ObjectIdentifier(conn)) // M10: routed — no read deadline applies
        routeInfo[ObjectIdentifier(conn)] = "\(req.method) \(req.path)" // M15: logged once, at respond()

        if req.method == "GET" && (req.path == "/" || req.path.hasPrefix("/index.html")) {
            servePage(conn)
            return
        }
        // M12: the page's core module — served byte-for-byte from the bundle
        // (the Gate C JSC test evaluates the very same file).
        if req.method == "GET" && (req.path == "/opd_remote_core.js" || req.path.hasPrefix("/opd_remote_core.js?")) {
            serveCoreJS(conn)
            return
        }
        if req.method == "GET" && (req.path == "/status" || req.path.hasPrefix("/status?")) {
            let requestedOwner = Self.ownerParam(in: req.path)
            let knownFocus = Self.queryParam(in: req.path, "focus")
            if Self.queryParam(in: req.path, "wait") == "1",
               knownFocus == nil || knownFocus == focusTokenLocked {
                armStatusWaiter(conn, requestedOwner: requestedOwner) // M18: hold until the token moves
            } else {
                respond(conn, 200, "application/json", statusJSON(requestedOwner: requestedOwner))
            }
            return
        }
        if req.method == "POST" && req.path == "/event" {
            // M20 (maintainer review, P0): cross-site simple-request guard —
            // runs before the auth budget so a foreign origin's POST never even
            // consumes a credential attempt. Per-category counters (L-06: every
            // reject branch is counted, never throttled by the success path).
            let rejection = Self.headerRejection(headers: req.headers, method: req.method,
                                                 allowedHosts: Self.allowedHosts(port: portLocked))
            if let rejection {
                noteCounter(rejection)
                respond(conn, 403, "application/json", errorJSON(rejection))
                return
            }
            handleEvent(conn, req.body, sourceIP: Self.sourceID(from: conn.currentPath?.remoteEndpoint))
            return
        }
        respond(conn, 404, "text/plain", Data("not found".utf8))
    }

    private func servePage(_ conn: NWConnection) {
        guard let url = Bundle.main.url(forResource: "index", withExtension: "html", subdirectory: "OPDRemoteWeb"),
              let data = try? Data(contentsOf: url) else {
            opdKbdPerfLog("[remote] servePage: bundle page MISSING")
            respond(conn, 500, "text/plain", Data("page missing".utf8))
            return
        }
        opdKbdPerfLog("[remote] servePage url=\(url.path) bytes=\(data.count)")
        respond(conn, 200, "text/html; charset=utf-8", data)
    }

    /// M12: serve the phone page's core module (bundle copy; respond() adds
    /// `Cache-Control: no-store` so a re-pair always picks up the new code).
    private func serveCoreJS(_ conn: NWConnection) {
        guard let url = Bundle.main.url(forResource: "opd_remote_core", withExtension: "js", subdirectory: "OPDRemoteWeb"),
              let data = try? Data(contentsOf: url) else {
            opdKbdPerfLog("[remote] serveCoreJS: bundle module MISSING")
            respond(conn, 500, "text/plain", Data("module missing".utf8))
            return
        }
        respond(conn, 200, "text/javascript; charset=utf-8", data)
    }

    /// `?owner=<id>` — the page identifies itself (sessionStorage per tab) so
    /// /status can answer `you`: "owner" | "other" | "none" (§6). Owner ids are
    /// `p` + base36, so no percent-decoding is needed.
    private static func ownerParam(in path: String) -> String? {
        return Self.queryParam(in: path, "owner")
    }

    /// Query-string pair lookup (`?owner=<id>&wait=1`) — both values are
    /// alphanumeric (owner ids are `p` + base36; `wait` is `1`), so no
    /// percent-decoding is needed.
    private static func queryParam(in path: String, _ key: String) -> String? {
        let q = path.dropFirst("/status".count)
        guard q.hasPrefix("?") else { return nil }
        for pair in q.dropFirst().split(separator: "&") {
            let kv = pair.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            if kv.count == 2 && kv[0] == key { return String(kv[1]).removingPercentEncoding }
        }
        return nil
    }

    /// M18: hold one `/status?wait=1` response until the focus token changes
    /// (fireStatusWaitersLocked) or `statusHold` seconds elapse. The connection
    /// has no read deadline after routing (:519), so the hold is safe; a dead
    /// connection drops its waiter via dropConnection, and a superseded
    /// generation's timer is dropped by the generation guard.
    private func armStatusWaiter(_ conn: NWConnection, requestedOwner: String?) {
        let id = ObjectIdentifier(conn)
        statusWaiters.arm(id) { [weak self] in
            guard let self else { return }
            self.respond(conn, 200, "application/json",
                         self.statusJSON(requestedOwner: requestedOwner, held: true))
        }
        let gen = generation
        queue.asyncAfter(deadline: .now() + Self.statusHold) { [weak self] in
            guard let self, self.generation == gen else { return }
            self.statusWaiters.fireOne(id) // idle timeout — answer with current state
        }
    }

    /// M18: the focus token moved — answer every held /status request now.
    private func fireStatusWaitersLocked() {
        statusWaiters.fire()
    }

    private func statusJSON(requestedOwner: String? = nil, held: Bool = false) -> Data {
        Self.statusJSON(ownerID: ownerID, ownerName: ownerName, pageVersion: pageVersion,
                        manualAccept: manualAcceptLocked, accepted: ownerAccepted,
                        localMode: ownerLocalMode, tabletID: tabletID,
                        focusToken: focusTokenLocked, requestedOwner: requestedOwner,
                        held: held, counters: failureCounters)
    }

    /// Pure `/status` JSON seam (host test compiles the same source, Red→Green):
    /// `focus` carries the tablet's focus token so the phone page can clear its
    /// buffer when the tablet switches input field (§7). `held` (M18) marks a
    /// long-poll answer — the page re-arms the poll loop immediately on a held
    /// response and backs off 1 s on an instant one.
    public static func statusJSON(ownerID: String?, ownerName: String, pageVersion: Int?,
                                  manualAccept: Bool, accepted: Bool, localMode: Bool,
                                  tabletID: String, focusToken: String,
                                  requestedOwner: String? = nil, held: Bool = false,
                                  counters: [String: Int] = [:]) -> Data {
        var you: Any = NSNull()
        if ownerID != nil {
            you = (requestedOwner ?? "") == ownerID ? "owner" : "other"
        }
        let obj: [String: Any] = [
            "protocol": OPDRemoteProto.protocolVersion,
            "connected": ownerID != nil,
            "owner": ownerName,
            "pageVersion": pageVersion ?? NSNull(),
            "manualAccept": manualAccept,
            "accepted": accepted,
            "local": localMode,
            "you": you,
            "tablet": tabletID,
            "focus": focusToken,
            "held": held, // M18: true when this response was a held long-poll answer
            "counters": counters, // M20: sanitized failure counters (framing/auth/header categories)
        ]
        return (try? JSONSerialization.data(withJSONObject: obj)) ?? Data()
    }

    // Internal seams: the host test exercises the live authentication budget
    // with an injected clock (no wall time).
    internal var badTokenBucketCount: Int { failuresByIP.values.reduce(0) { $0 + $1.count } }
    internal var bucketedIPCount: Int { failuresByIP.count }
    internal var globalBackoffRemaining: TimeInterval { max(0, backoffUntil.timeIntervalSinceNow) }

    /// M20 (maintainer review, P0): credential-validation outcome.
    internal enum CredentialOutcome: Equatable {
        case ok
        case badToken
        case rateLimited(retryAfter: TimeInterval)
    }

    /// M20 (maintainer review, P0): failed-credential budget — per-source-IP
    /// sliding-window buckets (bounded to `maxBucketedIPs`, oldest last failure
    /// evicted first) + global exponential backoff:
    /// - one noisy client cannot exhaust everyone's budget (per-IP keying);
    /// - a bucket trip arms `window · 2^(trips−1)` (capped) — the CORRECT token
    ///   is refused while backoff is live (403 rate_limited + retry_after), so a
    ///   background brute-force run cannot recover by guessing right;
    /// - success resets trips/backoff and clears only that IP's bucket.
    internal func validateCredentialLocked(attempted: String, ip: String, now: Date) -> CredentialOutcome {
        for (key, times) in failuresByIP {
            let fresh = times.filter { now.timeIntervalSince($0) < Self.badTokenWindow }
            if fresh.isEmpty { failuresByIP.removeValue(forKey: key) } else { failuresByIP[key] = fresh }
        }
        if now < backoffUntil {
            noteCounter("auth_rate_limited")
            return .rateLimited(retryAfter: backoffUntil.timeIntervalSince(now))
        }
        guard attempted == tokenLocked else {
            var bucket = failuresByIP[ip] ?? []
            bucket.append(now)
            failuresByIP[ip] = bucket
            // Enforce the map cap after every mutation (post-append, so the
            // invariant holds on return): oldest last failure evicted first.
            while failuresByIP.count > Self.maxBucketedIPs {
                guard let victim = failuresByIP.min(by: { ($0.value.last ?? .distantPast) < ($1.value.last ?? .distantPast) })?.key else { break }
                failuresByIP.removeValue(forKey: victim)
            }
            if bucket.count >= Self.badTokenLimit {
                backoffTrips += 1
                let window = Self.badTokenWindow * pow(2.0, Double(backoffTrips - 1))
                backoffUntil = now + min(window, Self.backoffCap)
                failuresByIP[ip] = []
                noteCounter("auth_backoff")
                return .rateLimited(retryAfter: backoffUntil.timeIntervalSince(now))
            }
            return .badToken
        }
        failuresByIP.removeValue(forKey: ip)
        backoffTrips = 0
        backoffUntil = .distantPast
        return .ok
    }

    /// New pages attach their last observed focus. Explicit pairing and mode
    /// controls are handled separately; stale text/keys never claim the owner.
    internal static func inputRejection(localMode: Bool, requestedFocus: String?, currentFocus: String) -> String? {
        if localMode { return "local_mode" }
        if let requestedFocus, requestedFocus != currentFocus { return "focus_changed" }
        return nil
    }

    private func handleEvent(_ conn: NWConnection, _ body: Data, sourceIP: String) {
        guard let envelope = (try? JSONSerialization.jsonObject(with: body)) as? [String: Any],
              let token = envelope["token"] as? String else {
            noteCounter("auth_bad_request")
            respond(conn, 400, "application/json", errorJSON("bad_request"))
            return
        }
        let owner = ((envelope["owner"] as? String) ?? "").trimmingCharacters(in: .whitespaces)
        let name = ((envelope["name"] as? String) ?? "").trimmingCharacters(in: .whitespaces)

        // M20 (maintainer review, P0): high-entropy token + per-IP bounded
        // budget + global exponential backoff. 401 bad_token / 403 rate_limited
        // (with retry_after seconds so the page can show a real wait time).
        switch validateCredentialLocked(attempted: token, ip: sourceIP, now: Date()) {
        case .ok:
            break
        case .badToken:
            noteCounter("auth_bad_token")
            respond(conn, 401, "application/json", errorJSON("bad_token"))
            return
        case .rateLimited(let retryAfter):
            respond(conn, 403, "application/json", errorJSON("rate_limited", retryAfter: retryAfter))
            return
        }

        switch OPDRemoteProto.decode(body) {
        case .failure:
            noteCounter("bad_request")
            respond(conn, 400, "application/json", errorJSON("bad_request"))
        case .success(let events):
            // Phone ⇄ tablet mode toggle (page switch, §6): control event — releases or
            // re-arms the owner session without dropping the connection, bypassing the
            // manual-accept gate so switching back to the tablet's own keyboard is one tap.
            let hasHello = events.contains { event in
                if case .hello = event { return true }
                return false
            }
            let eventsOnlyPing = !events.isEmpty && events.allSatisfy { event in
                if case .ping = event { return true }
                return false
            }
            if let toggle = events.compactMap({ event -> Bool? in
                if case .local(let active) = event { return active }
                return nil
            }).first {
                switch Self.ownerDecision(currentOwner: ownerID, requester: owner, hasHello: hasHello) {
                case .claim:
                    if toggle { claimLocked(owner: owner, name: name) } // free keyboard re-armed
                case .sameOwner:
                    if !toggle { releaseOwnerLocked() } // hand back: peer released → tablet keyboard restored
                case .takeover:
                    guard toggle else {
                        noteCounter("owner_taken")
                        respond(conn, 409, "application/json", errorJSON("owner_taken"))
                        return
                    }
                    takeoverLocked(owner: owner, name: name)
                case .ownerTaken:
                    noteCounter("owner_taken")
                    respond(conn, 409, "application/json", errorJSON("owner_taken"))
                    return
                }
                ownerLocalMode = !toggle   // sticky: tablet mode survives the owner release
                lastActivity = Date()
                onStatusChanged?()
                respond(conn, 200, "application/json", statusJSON(requestedOwner: owner))
                return
            }
            if !events.allSatisfy({ isHandshake($0) }),
               let rejection = Self.inputRejection(localMode: ownerLocalMode,
                   requestedFocus: envelope["focus"] as? String, currentFocus: focusTokenLocked) {
                noteCounter(rejection)
                respond(conn, rejection == "focus_changed" ? 409 : 403, "application/json", errorJSON(rejection))
                return
            }
            // Owner routing (M11, audit item 1): the keyboard changes hands ONLY
            // through an explicit `.hello` (pairing / re-pair) or the tablet-side
            // take-over button — a different session without hello is a stale page
            // state → 409 owner_taken (the page shows the re-pair card), never a
            // silent takeover by whoever happens to POST last.
            switch Self.ownerDecision(currentOwner: ownerID, requester: owner, hasHello: hasHello) {
            case .claim:
                // M15: a ping-only batch is pure keep-alive — in tablet mode the
                // release is sticky (an in-flight ping across the mode switch must
                // not re-arm the phone keyboard); in phone mode it re-claims an
                // idle-expired session so the paired phone keeps typing.
                if eventsOnlyPing && ownerLocalMode {
                    lastActivity = Date()
                    respond(conn, 200, "application/json", okJSON(events.count))
                    return
                }
                claimLocked(owner: owner, name: name)
            case .takeover:
                takeoverLocked(owner: owner, name: name)
            case .sameOwner:
                break
            case .ownerTaken:
                noteCounter("owner_taken")
                respond(conn, 409, "application/json", errorJSON("owner_taken"))
                return
            }
            lastActivity = Date()
            // M10 crash fix: handleEvent runs ON the server queue (every accepted
            // connection is started with `conn.start(queue: queue)`), so this read
            // must use the locked mirror — the public `manualAccept` getter is a
            // `queue.sync`, and sync-from-own-queue traps SIGTRAP (crash loop on
            // device: __DISPATCH_WAIT_FOR_QUEUE__ ← handleEvent).
            if manualAcceptLocked && !ownerAccepted && !events.allSatisfy({ isHandshake($0) }) {
                noteCounter("accept_required")
                respond(conn, 403, "application/json", errorJSON("accept_required"))
                return
            }
            for event in events {
                if case .hello(let version) = event { pageVersion = version }
            }
            guard onEvents?(events) ?? true else {
                noteCounter("injection_capacity")
                respond(conn, 503, "application/json", errorJSON("busy"))
                return
            }
            onStatusChanged?()
            respond(conn, 200, "application/json", okJSON(events.count))
        }
    }

    private func isHandshake(_ event: OPDRemoteEvent) -> Bool {
        switch event {
        case .hello, .ping: return true
        default: return false
        }
    }

    private func errorJSON(_ code: String, retryAfter: TimeInterval? = nil) -> Data {
        var obj: [String: Any] = ["ok": false, "error": code]
        if let retryAfter {
            obj["retry_after"] = Int(retryAfter.rounded(.up)) // whole seconds, page-visible
        }
        return (try? JSONSerialization.data(withJSONObject: obj)) ?? Data()
    }

    private func okJSON(_ count: Int) -> Data {
        return (try? JSONSerialization.data(withJSONObject: ["ok": true, "events": count])) ?? Data()
    }

    private func respond(_ conn: NWConnection, _ status: Int, _ contentType: String, _ body: Data) {
        let reason: String
        switch status {
        case 200: reason = "OK"
        case 400: reason = "Bad Request"
        case 401: reason = "Unauthorized"
        case 403: reason = "Forbidden"
        case 404: reason = "Not Found"
        case 409: reason = "Conflict"
        case 503: reason = "Service Unavailable"
        default: reason = "Error"
        }
        var out = Data("HTTP/1.1 \(status) \(reason)\r\nContent-Type: \(contentType)\r\nContent-Length: \(body.count)\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n".utf8)
        out.append(body)
        // M15 (audit item, production logging): ONE line per whole request —
        // "METHOD path -> status bytes". Exceptions keep their own lines (branch
        // counters above, send error below) and are never throttled by the
        // success path (L-06).
        let route = routeInfo.removeValue(forKey: ObjectIdentifier(conn)) ?? "?"
        opdKbdPerfLog("[remote] \(route) -> \(status) bytes=\(out.count)")
        conn.send(content: out, completion: .contentProcessed { err in
            if let err {
                opdKbdPerfLog("[remote] send error after \(route): \(String(describing: err))")
            }
            conn.cancel()
        })
    }

    // MARK: LAN URL helper (settings UI fallback display)

    /// mDNS URL for the phone — built with plain Swift interpolation. Callers must
    /// NOT embed the port inside a `Text` literal: LocalizedStringKey interpolation
    /// groups integers with locale separators (host probe, macOS 26 SDK:
    /// `String(localized: "…:\(8765)/")` → `…:8,765/`), corrupting the URL (§7).
    public static func mdnsURL(port: UInt16) -> String {
        "http://OPPO-Pad-Mini.local:\(port)/"
    }

    /// Phone-reachable URL for one interface address — `nil` when the address is
    /// not reachable from a phone on the LAN: link-local 169.254/16 (RFC 3927) is
    /// the USB-C Mac-direct link, not routable from the Wi-Fi segment (§7). Pure
    /// seam: the host test compiles this same production source (Red→Green vector).
    public static func phoneURL(ip: String, port: UInt16) -> String? {
        guard !ip.hasPrefix("169.254.") else { return nil }
        return "http://\(ip):\(port)/"
    }

    /// Local IPv4 URLs for the phone (mDNS name is shown separately; this is the
    /// hotspot/manual-IP fallback channel, §7). Link-local addresses are filtered
    /// out via `phoneURL` — the phone cannot reach the USB-C Mac link.
    public static func localURLs(port: UInt16) -> [String] {
        var urls: [String] = []
        var ifaddrPtr: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifaddrPtr) == 0, let first = ifaddrPtr else { return urls }
        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let entry = cursor {
            let ifa = entry.pointee
            if let addr = ifa.ifa_addr, Int32(addr.pointee.sa_family) == AF_INET {
                let name = String(cString: ifa.ifa_name)
                if name.hasPrefix("en") || name.hasPrefix("bridge") {
                    addr.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { sin in
                        var buf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
                        if inet_ntop(AF_INET, &sin.pointee.sin_addr, &buf, socklen_t(INET_ADDRSTRLEN)) != nil {
                            if let url = Self.phoneURL(ip: String(cString: buf), port: port) {
                                urls.append(url)
                            }
                        }
                    }
                }
            }
            cursor = ifa.ifa_next
        }
        freeifaddrs(first)
        return urls
    }
}
