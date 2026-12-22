// SPDX-License-Identifier: BSD-2-Clause-Patent
// Root LaunchDaemon `opd-linkd` system backend, peer code-signature verifier,
// 1-second fail-safe Watchdog (client EOF + SCDynamicStore Wi-Fi change),
// and optional `utun` + `opd-tun2socks` transparent tunnel orchestration (docs/38 PL2.1 & PL3.1).

import Darwin
import Foundation
import Security
import SystemConfiguration

public protocol OPDLinkNetworkBackend: AnyObject {
    func currentWifiSSID() -> String?
    func joinWifi(ssid: String, psk: String) throws
    func applyProxy(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) throws
    func clearProxy() throws
    func startUtun(socksAddr: String, gw: String) throws -> String
    func stopUtun() throws
}

public enum OPDLinkDaemonError: Error, LocalizedError {
    case commandFailed(String, Int32, String)
    case invalidArgs(String)
    case unauthorized(String)
    case socketFailed(String)

    public var errorDescription: String? {
        switch self {
        case .commandFailed(let cmd, let rc, let out): return "\(cmd) exited \(rc): \(out)"
        case .invalidArgs(let m): return m
        case .unauthorized(let m): return m
        case .socketFailed(let m): return m
        }
    }
}

// MARK: - Subprocess Helper

private enum OPDLinkProc {
    static func run(_ path: String, _ args: [String]) -> (Int32, String, String) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        p.arguments = args
        let out = Pipe()
        let err = Pipe()
        p.standardOutput = out
        p.standardError = err
        do {
            try p.run()
        } catch {
            return (-1, "", error.localizedDescription)
        }
        let o = String(data: out.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        let e = String(data: err.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        p.waitUntilExit()
        return (p.terminationStatus, o, e)
    }

    static func check(_ path: String, _ args: [String]) throws -> String {
        let (rc, o, e) = run(path, args)
        if rc != 0 {
            throw OPDLinkDaemonError.commandFailed(
                ([path] + args).joined(separator: " "),
                rc,
                (e + " " + o).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return o
    }
}

// MARK: - Production macOS Backend (networksetup + opd-tun2socks)

public final class OPDMacOSNetworkBackend: OPDLinkNetworkBackend {
    private let wifiDevice = "en0"
    private let lock = NSLock()
    private var tunProcess: Process?
    private var activeUtunIface: String?
    private var activeGwRoute: String?

    private func resolveWifiServiceName() -> String {
        let (rc, out, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-listallhardwareports"])
        if rc == 0 {
            var lastPort: String? = nil
            for line in out.components(separatedBy: .newlines) {
                let t = line.trimmingCharacters(in: .whitespaces)
                if t.hasPrefix("Hardware Port:") {
                    lastPort = t.replacingOccurrences(of: "Hardware Port:", with: "").trimmingCharacters(in: .whitespaces)
                } else if t == "Device: \(wifiDevice)", let port = lastPort, !port.isEmpty {
                    return port
                }
            }
        }
        return "Wi-Fi"
    }

    public func currentWifiSSID() -> String? {
        let (rc, out, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getairportnetwork", wifiDevice])
        if rc == 0, let range = out.range(of: "Current Wi-Fi Network: ") {
            let ssid = out[range.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines)
            if !ssid.isEmpty && !ssid.hasPrefix("You are not associated") {
                return ssid
            }
        }
        return nil
    }

    public func joinWifi(ssid: String, psk: String) throws {
        guard !ssid.isEmpty else { throw OPDLinkDaemonError.invalidArgs("ssid is empty") }
        var args = ["-setairportnetwork", wifiDevice, ssid]
        if !psk.isEmpty { args.append(psk) }
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", args)
    }

    public func applyProxy(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) throws {
        guard !httpHost.isEmpty, httpPort > 0, httpPort <= 65535,
              !socksHost.isEmpty, socksPort > 0, socksPort <= 65535 else {
            throw OPDLinkDaemonError.invalidArgs("invalid proxy host/port")
        }
        let svc = resolveWifiServiceName()
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setwebproxy", svc, httpHost, "\(httpPort)"])
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsecurewebproxy", svc, httpHost, "\(httpPort)"])
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsocksfirewallproxy", svc, socksHost, "\(socksPort)"])
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setwebproxystate", svc, "on"])
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "on"])
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "on"])
    }

    public func clearProxy() throws {
        let svc = resolveWifiServiceName()
        _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setwebproxystate", svc, "off"])
        _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "off"])
        _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "off"])
    }

    public func startUtun(socksAddr: String, gw: String) throws -> String {
        guard !socksAddr.isEmpty, !gw.isEmpty else {
            throw OPDLinkDaemonError.invalidArgs("socks_addr and gw are required for utun_start")
        }
        try stopUtun()

        let rawCandidates: [String?] = [
            ProcessInfo.processInfo.environment["OPD_TUN2SOCKS_BIN"],
            OPDLinkConstants.daemonSupportDir + "/opd-tun2socks",
            URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent().appendingPathComponent("opd-tun2socks").path,
        ]
        let helperCandidates = rawCandidates.compactMap { $0 }

        guard let helperPath = helperCandidates.first(where: { FileManager.default.isExecutableFile(atPath: $0) }) else {
            throw OPDLinkDaemonError.invalidArgs("opd-tun2socks helper binary not found")
        }

        let p = Process()
        p.executableURL = URL(fileURLWithPath: helperPath)
        p.arguments = ["--socks", socksAddr, "--gw", gw, "--bypass-if", wifiDevice]
        let outPipe = Pipe()
        p.standardOutput = outPipe
        p.standardError = FileHandle.standardError
        try p.run()

        // Wait up to 3s for opd-tun2socks to print "READY utunX"
        let readyIface = Self.waitForReadyLine(pipe: outPipe, timeoutSec: 3.0)
        guard let iface = readyIface, !iface.isEmpty else {
            p.terminate()
            throw OPDLinkDaemonError.commandFailed(helperPath, -1, "opd-tun2socks failed to initialize utun within 3s")
        }

        lock.lock()
        tunProcess = p
        activeUtunIface = iface
        activeGwRoute = gw
        lock.unlock()
        return iface
    }

    public func stopUtun() throws {
        lock.lock()
        let proc = tunProcess
        let gw = activeGwRoute
        tunProcess = nil
        activeUtunIface = nil
        activeGwRoute = nil
        lock.unlock()

        if let proc, proc.isRunning {
            proc.terminate()
            let deadline = Date().addingTimeInterval(1.5)
            while proc.isRunning && Date() < deadline {
                usleep(30_000)
            }
            if proc.isRunning {
                kill(proc.processIdentifier, SIGKILL)
            }
        }
        // Idempotent route cleanup in case helper exited abnormally
        _ = OPDLinkProc.run("/sbin/route", ["-n", "delete", "-net", "0.0.0.0/1"])
        _ = OPDLinkProc.run("/sbin/route", ["-n", "delete", "-net", "128.0.0.0/1"])
        if let gw, !gw.isEmpty {
            _ = OPDLinkProc.run("/sbin/route", ["-n", "delete", "-host", gw])
        }
    }

    private static func waitForReadyLine(pipe: Pipe, timeoutSec: TimeInterval) -> String? {
        let fd = pipe.fileHandleForReading.fileDescriptor
        let deadline = Date().addingTimeInterval(timeoutSec)
        var accum = Data()
        var buf = [UInt8](repeating: 0, count: 256)
        while Date() < deadline {
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let pr = poll(&pfd, 1, 100)
            if pr > 0 && (pfd.revents & Int16(POLLIN)) != 0 {
                let n = Darwin.read(fd, &buf, buf.count)
                if n <= 0 { break }
                accum.append(buf, count: n)
                if let s = String(data: accum, encoding: .utf8) {
                    for line in s.components(separatedBy: .newlines) {
                        if line.hasPrefix("READY ") {
                            return line.replacingOccurrences(of: "READY ", with: "").trimmingCharacters(in: .whitespaces)
                        }
                    }
                }
            }
        }
        return nil
    }
}

// MARK: - Mock Backend for Automated Gate C Watchdog & SIGKILL Rollback Tests

public final class OPDMockNetworkBackend: OPDLinkNetworkBackend {
    private let stateFile: String
    private let lock = NSLock()
    private var currentSSID: String? = "HomeWiFi-5G"
    private var proxyActive: Bool = false
    private var utunActive: Bool = false
    private var events: [String] = []

    public init(stateFile: String) {
        self.stateFile = stateFile
        flushLocked()
    }

    public func currentWifiSSID() -> String? {
        lock.lock(); defer { lock.unlock() }
        return currentSSID
    }

    public func joinWifi(ssid: String, psk: String) throws {
        lock.lock(); defer { lock.unlock() }
        currentSSID = ssid
        events.append("wifi_join:\(ssid)")
        flushLocked()
    }

    public func applyProxy(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) throws {
        lock.lock(); defer { lock.unlock() }
        proxyActive = true
        events.append("proxy_apply:\(httpHost):\(httpPort)/\(socksHost):\(socksPort)")
        flushLocked()
    }

    public func clearProxy() throws {
        lock.lock(); defer { lock.unlock() }
        proxyActive = false
        events.append("proxy_clear")
        flushLocked()
    }

    public func startUtun(socksAddr: String, gw: String) throws -> String {
        lock.lock(); defer { lock.unlock() }
        utunActive = true
        events.append("utun_start:\(socksAddr):\(gw)")
        flushLocked()
        return "utun99"
    }

    public func stopUtun() throws {
        lock.lock(); defer { lock.unlock() }
        utunActive = false
        events.append("utun_stop")
        flushLocked()
    }

    private func flushLocked() {
        let obj: [String: Any] = [
            "ssid": currentSSID ?? "",
            "proxyActive": proxyActive,
            "utunActive": utunActive,
            "events": events,
        ]
        if let d = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys]) {
            try? d.write(to: URL(fileURLWithPath: stateFile), options: .atomic)
        }
    }
}

// MARK: - opd-linkd Core Controller + 1s Fail-Safe Watchdog

public final class OPDLinkDaemonServer {
    private let backend: OPDLinkNetworkBackend
    private let socketPath: String
    private let allowSameUidForTests: Bool

    private let stateLock = NSLock()
    private var proxyActive: Bool = false
    private var utunActive: Bool = false
    private var utunIface: String? = nil
    private var activeHotspotSSID: String? = nil
    private var savedWifiSSID: String? = nil
    private var proxyHost: String? = nil
    private var httpPort: Int? = nil
    private var socksPort: Int? = nil
    private var activeClients: Int = 0
    private var watchdogRecoveries: Int = 0
    private var running: Bool = true
    private var scStore: SCDynamicStore?
    private var scQueue = DispatchQueue(label: "org.unixnu.opdlinkd.scwatch", qos: .utility)

    public init(backend: OPDLinkNetworkBackend,
                socketPath: String = OPDLinkConstants.daemonSocketPath,
                allowSameUidForTests: Bool = false) {
        self.backend = backend
        self.socketPath = socketPath
        self.allowSameUidForTests = allowSameUidForTests
    }

    private func currentStatusLocked() -> OPDLinkDaemonStatus {
        OPDLinkDaemonStatus(
            daemonRunning: true,
            proxyActive: proxyActive,
            utunActive: utunActive,
            utunInterface: utunIface,
            activeHotspotSSID: activeHotspotSSID,
            savedWifiSSID: savedWifiSSID,
            proxyHost: proxyHost,
            httpPort: httpPort,
            socksPort: socksPort,
            activeClients: activeClients,
            watchdogRecoveries: watchdogRecoveries
        )
    }

    private func verifyPeerAuthorized(_ fd: Int32) -> Bool {
        var cred = xucred()
        var clen = socklen_t(MemoryLayout<xucred>.size)
        if getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 && cred.cr_version == XUCRED_VERSION {
            if cred.cr_uid == 0 { return true }
            if allowSameUidForTests && cred.cr_uid == geteuid() { return true }
        }
        var token = audit_token_t()
        var tlen = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tlen) == 0 else {
            return false
        }
        let tokenData = withUnsafeBytes(of: token) { Data($0) }
        let attrs: NSDictionary = [kSecGuestAttributeAudit: tokenData]
        var code: SecCode?
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &code) == errSecSuccess, let guest = code else {
            return false
        }
        let reqStr = "identifier \"\(OPDLinkConstants.trustedClientBundleID)\" and certificate leaf[subject.OU] = \"\(OPDLinkConstants.expectedTeamID)\""
        var req: SecRequirement?
        guard SecRequirementCreateWithString(reqStr as CFString, [], &req) == errSecSuccess, let requirement = req else {
            return false
        }
        return SecCodeCheckValidity(guest, [], requirement) == errSecSuccess
    }

    private func triggerFailSafeCleanup(reason: String) {
        stateLock.lock()
        let needClean = proxyActive || utunActive
        if !needClean {
            stateLock.unlock()
            return
        }
        proxyActive = false
        utunActive = false
        utunIface = nil
        proxyHost = nil
        httpPort = nil
        socksPort = nil
        activeHotspotSSID = nil
        watchdogRecoveries += 1
        stateLock.unlock()

        fputs("[opd-linkd] watchdog fail-safe cleanup triggered (\(reason))\n", stderr)
        try? backend.stopUtun()
        try? backend.clearProxy()
    }

    private func startNetworkWatcher() {
        var ctx = SCDynamicStoreContext(
            version: 0,
            info: Unmanaged.passUnretained(self).toOpaque(),
            retain: nil,
            release: nil,
            copyDescription: nil
        )
        let cb: SCDynamicStoreCallBack = { _, _, info in
            guard let info else { return }
            let srv = Unmanaged<OPDLinkDaemonServer>.fromOpaque(info).takeUnretainedValue()
            srv.checkNetworkDrift()
        }
        guard let store = SCDynamicStoreCreate(nil, "org.unixnu.opd-linkd" as CFString, cb, &ctx) else { return }
        let keys = [
            "State:/Network/Interface/en0/AirPort" as CFString,
            "State:/Network/Interface/en0/IPv4" as CFString,
        ] as CFArray
        SCDynamicStoreSetNotificationKeys(store, keys, nil)
        SCDynamicStoreSetDispatchQueue(store, scQueue)
        scStore = store
    }

    private func checkNetworkDrift() {
        stateLock.lock()
        let expectedHotspot = activeHotspotSSID
        let needWatch = (proxyActive || utunActive) && expectedHotspot != nil
        stateLock.unlock()
        guard needWatch, let expectedHotspot else { return }
        let cur = backend.currentWifiSSID()
        if cur != expectedHotspot {
            triggerFailSafeCleanup(reason: "wifi_ssid_changed:\(cur ?? "none")!=expected:\(expectedHotspot)")
        }
    }

    private func executeRequest(_ req: OPDLinkDaemonRequest, authorized: Bool) -> OPDLinkDaemonResponse {
        let mutating = ["wifi_join", "wifi_restore", "proxy_apply", "proxy_clear", "utun_start", "utun_stop"].contains(req.cmd)
        if mutating && !authorized {
            return OPDLinkDaemonResponse(
                ok: false,
                cmd: req.cmd,
                error: "unauthorized",
                detail: "Peer failed NCZGHKR266 OPDTouchControl verification"
            )
        }

        stateLock.lock()
        defer { stateLock.unlock() }

        do {
            switch req.cmd {
            case "status", "heartbeat":
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "wifi_join":
                guard let ssid = req.ssid, !ssid.isEmpty else {
                    throw OPDLinkDaemonError.invalidArgs("missing ssid")
                }
                if savedWifiSSID == nil {
                    if let cur = backend.currentWifiSSID(), cur != ssid {
                        savedWifiSSID = cur
                    }
                }
                try backend.joinWifi(ssid: ssid, psk: req.psk ?? "")
                activeHotspotSSID = ssid
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "wifi_restore":
                if let saved = savedWifiSSID, !saved.isEmpty {
                    try? backend.joinWifi(ssid: saved, psk: "")
                }
                activeHotspotSSID = nil
                savedWifiSSID = nil
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "proxy_apply":
                guard let hh = req.http_host, let hp = req.http_port,
                      let sh = req.socks_host, let sp = req.socks_port else {
                    throw OPDLinkDaemonError.invalidArgs("missing http_host/http_port/socks_host/socks_port")
                }
                try backend.applyProxy(httpHost: hh, httpPort: hp, socksHost: sh, socksPort: sp)
                proxyActive = true
                proxyHost = hh
                httpPort = hp
                socksPort = sp
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "proxy_clear":
                try backend.clearProxy()
                proxyActive = false
                proxyHost = nil
                httpPort = nil
                socksPort = nil
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "utun_start":
                guard let socksAddr = req.socks_addr, !socksAddr.isEmpty,
                      let gw = req.gw, !gw.isEmpty else {
                    throw OPDLinkDaemonError.invalidArgs("missing socks_addr/gw")
                }
                let iface = try backend.startUtun(socksAddr: socksAddr, gw: gw)
                utunActive = true
                utunIface = iface
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "utun_stop":
                try backend.stopUtun()
                utunActive = false
                utunIface = nil
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            default:
                return OPDLinkDaemonResponse(ok: false, cmd: req.cmd, error: "unknown_command")
            }
        } catch {
            return OPDLinkDaemonResponse(ok: false, cmd: req.cmd, error: "operation_failed", detail: error.localizedDescription, status: currentStatusLocked())
        }
    }

    private func handleClientConnection(_ fd: Int32) {
        let authorized = verifyPeerAuthorized(fd)
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        var countedKeepalive = false
        defer {
            Darwin.close(fd)
            if countedKeepalive {
                stateLock.lock()
                activeClients = max(0, activeClients - 1)
                let rem = activeClients
                let dirty = proxyActive || utunActive
                stateLock.unlock()
                if rem == 0 && dirty {
                    // Instantaneous (<100ms) watchdog cleanup on client exit / SIGKILL!
                    triggerFailSafeCleanup(reason: "client_eof_disconnect")
                }
            }
        }

        if authorized {
            stateLock.lock()
            activeClients += 1
            countedKeepalive = true
            stateLock.unlock()
        }

        // Loop reading newline-delimited JSON requests until client closes or crashes (EOF)
        var accum = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        let dec = JSONDecoder()
        let enc = JSONEncoder()

        while running {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            accum.append(buf, count: n)
            while let nl = accum.firstIndex(of: UInt8(ascii: "\n")) {
                let line = accum.subdata(in: 0..<nl)
                accum.removeSubrange(0...nl)
                guard !line.isEmpty else { continue }
                let resp: OPDLinkDaemonResponse
                if let req = try? dec.decode(OPDLinkDaemonRequest.self, from: line) {
                    resp = executeRequest(req, authorized: authorized)
                } else {
                    resp = OPDLinkDaemonResponse(ok: false, cmd: "unknown", error: "bad_json")
                }
                if var out = try? enc.encode(resp) {
                    out.append(UInt8(ascii: "\n"))
                    out.withUnsafeBytes { raw in
                        guard let base = raw.baseAddress else { return }
                        var off = 0
                        while off < out.count {
                            let w = Darwin.write(fd, base.advanced(by: off), out.count - off)
                            if w <= 0 { break }
                            off += w
                        }
                    }
                }
            }
            if accum.count > 65536 { break }
        }
    }

    public func runForever() throws -> Never {
        signal(SIGPIPE, SIG_IGN)
        // Startup fail-safe cleanup in case previous boot/session died with stale proxy/routes
        try? backend.stopUtun()
        try? backend.clearProxy()
        startNetworkWatcher()

        unlink(socketPath)
        let srv = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard srv >= 0 else {
            throw OPDLinkDaemonError.socketFailed("socket(AF_UNIX) failed errno=\(errno)")
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = socketPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<min(pathBytes.count, maxLen - 1) {
                    dst[i] = pathBytes[i]
                }
            }
        }
        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(srv, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRc == 0 else {
            Darwin.close(srv)
            throw OPDLinkDaemonError.socketFailed("bind(\(socketPath)) failed errno=\(errno)")
        }
        chmod(socketPath, 0o666)
        guard Darwin.listen(srv, 16) == 0 else {
            Darwin.close(srv)
            throw OPDLinkDaemonError.socketFailed("listen failed errno=\(errno)")
        }

        fputs("[opd-linkd] listening on \(socketPath) (1s fail-safe watchdog active)\n", stderr)
        fflush(stderr)

        while running {
            let cfd = Darwin.accept(srv, nil, nil)
            if cfd < 0 { continue }
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                self?.handleClientConnection(cfd)
            }
        }
        Darwin.close(srv)
        exit(0)
    }
}
