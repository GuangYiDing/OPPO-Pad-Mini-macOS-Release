// SPDX-License-Identifier: BSD-2-Clause-Patent
// Root LaunchDaemon `opd-linkd` system backend, peer code-signature verifier,
// 1-second fail-safe Watchdog (client EOF + SCDynamicStore Wi-Fi change),
// and optional `utun` + `opd-tun2socks` transparent tunnel orchestration (docs/38 PL2.1 & PL3.1).

import CoreWLAN
import Darwin
import Foundation
import Security
import SystemConfiguration

public protocol OPDLinkNetworkBackend: AnyObject {
    func wifiDeviceName() -> String
    func currentWifiSSID() -> String?
    func currentWifiProfileID() -> String?
    func currentWifiIPv4() -> (address: String, mask: String)?
    func joinWifi(ssid: String, psk: String) throws
    func restoreWifi(savedSSID: String?, hotspotSSID: String?) throws
    func applyProxy(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) throws
    func clearProxy() throws
    func hasCrashSentinel() -> Bool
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

// MARK: - Proxy Snapshot & Crash Sentinel

private struct OPDProxyEndpointState: Codable {
    var enabled: Bool
    var server: String
    var port: Int
}

private struct OPDProxySnapshot: Codable {
    var serviceName: String
    var web: OPDProxyEndpointState
    var secureWeb: OPDProxyEndpointState
    var socks: OPDProxyEndpointState
    var bypassDomains: [String]
}

// MARK: - Production macOS Backend (networksetup + SCDynamicStore + CoreWLAN + opd-tun2socks)

public final class OPDMacOSNetworkBackend: OPDLinkNetworkBackend {
    private let sentinelPath = "/var/run/opd-linkd.active-state.json"
    private let lock = NSLock()
    private var cachedWifiDevice: String?
    private var tunProcess: Process?
    private var activeUtunIface: String?
    private var activeGwRoute: String?
    private var proxySnapshot: OPDProxySnapshot?

    public init() {}

    public func wifiDeviceName() -> String {
        lock.lock()
        if let cached = cachedWifiDevice {
            lock.unlock()
            return cached
        }
        lock.unlock()

        let (rc, out, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-listallhardwareports"])
        var resolved = "en0"
        if rc == 0 {
            var isWifi = false
            for line in out.components(separatedBy: .newlines) {
                let t = line.trimmingCharacters(in: .whitespaces)
                if t.hasPrefix("Hardware Port:") {
                    let port = t.replacingOccurrences(of: "Hardware Port:", with: "").trimmingCharacters(in: .whitespaces)
                    isWifi = (port == "Wi-Fi" || port == "AirPort")
                } else if isWifi && t.hasPrefix("Device:") {
                    let dev = t.replacingOccurrences(of: "Device:", with: "").trimmingCharacters(in: .whitespaces)
                    if !dev.isEmpty {
                        resolved = dev
                        break
                    }
                }
            }
        }
        lock.lock()
        cachedWifiDevice = resolved
        lock.unlock()
        return resolved
    }

    private func resolveWifiServiceName() -> String {
        let dev = wifiDeviceName()
        // Use -listnetworkserviceorder so renamed or localized Wi-Fi services resolve accurately.
        let (rc, out, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-listnetworkserviceorder"])
        if rc == 0 {
            var currentService: String? = nil
            for line in out.components(separatedBy: .newlines) {
                let t = line.trimmingCharacters(in: .whitespaces)
                if t.hasPrefix("(") && !t.hasPrefix("(Hardware Port:") {
                    if let closeIdx = t.firstIndex(of: ")") {
                        let name = t[t.index(after: closeIdx)...].trimmingCharacters(in: .whitespaces)
                        if !name.isEmpty {
                            currentService = name
                        }
                    }
                } else if t.contains("Device: \(dev))") || t.hasSuffix("Device: \(dev)") {
                    if let svc = currentService, !svc.isEmpty {
                        return svc
                    }
                }
            }
        }
        return "Wi-Fi"
    }

    private static func isRedactedOrInvalidSSID(_ ssid: String) -> Bool {
        let trimmed = ssid.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return true }
        let lower = trimmed.lowercased()
        return lower == "<redacted>"
            || lower == "redacted"
            || trimmed.hasPrefix("You are not associated")
            || lower.contains("not associated")
    }

    public func currentWifiSSID() -> String? {
        let dev = wifiDeviceName()
        if let store = SCDynamicStoreCreate(nil, "org.unixnu.opd-linkd.read" as CFString, nil, nil),
           let dict = SCDynamicStoreCopyValue(store, "State:/Network/Interface/\(dev)/AirPort" as CFString) as? [String: Any],
           let ssid = dict["SSID_STR"] as? String,
           !Self.isRedactedOrInvalidSSID(ssid) {
            return ssid
        }
        let (rc, out, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getairportnetwork", dev])
        if rc == 0, let range = out.range(of: "Current Wi-Fi Network: ") {
            let ssid = String(out[range.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
            if !Self.isRedactedOrInvalidSSID(ssid) {
                return ssid
            }
        }
        return nil
    }

    public func currentWifiProfileID() -> String? {
        let dev = wifiDeviceName()
        guard let store = SCDynamicStoreCreate(nil, "org.unixnu.opd-linkd.read" as CFString, nil, nil),
              let dict = SCDynamicStoreCopyValue(store, "State:/Network/Interface/\(dev)/AirPort" as CFString) as? [String: Any],
              let pid = dict["ProfileID"] as? String,
              !pid.isEmpty else {
            return nil
        }
        return pid
    }

    public func currentWifiIPv4() -> (address: String, mask: String)? {
        let dev = wifiDeviceName()
        guard let store = SCDynamicStoreCreate(nil, "org.unixnu.opd-linkd.read" as CFString, nil, nil),
              let dict = SCDynamicStoreCopyValue(store, "State:/Network/Interface/\(dev)/IPv4" as CFString) as? [String: Any],
              let addrs = dict["Addresses"] as? [String],
              let ip = addrs.first, !ip.isEmpty else {
            return nil
        }
        let masks = (dict["SubnetMasks"] as? [String]) ?? []
        return (ip, masks.first ?? "255.255.255.0")
    }

    public func joinWifi(ssid: String, psk: String) throws {
        guard !ssid.isEmpty, !Self.isRedactedOrInvalidSSID(ssid) else {
            throw OPDLinkDaemonError.invalidArgs("ssid is empty or redacted")
        }
        let dev = wifiDeviceName()
        var args = ["-setairportnetwork", dev, ssid]
        if !psk.isEmpty { args.append(psk) }
        _ = try OPDLinkProc.check("/usr/sbin/networksetup", args)
    }

    public func restoreWifi(savedSSID: String?, hotspotSSID: String?) throws {
        let dev = wifiDeviceName()
        // 1. Remove the temporary Android LocalOnlyHotspot SSID from preferred networks so
        //    airportd does not stick to it when restoring user's normal Wi-Fi.
        if let hs = hotspotSSID, !hs.isEmpty, !Self.isRedactedOrInvalidSSID(hs) {
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-removepreferredwirelessnetwork", dev, hs])
        }
        // 2. If we know the prior non-redacted SSID, try direct re-join first.
        if let saved = savedSSID, !saved.isEmpty, !Self.isRedactedOrInvalidSSID(saved) {
            let (rc, _, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-setairportnetwork", dev, saved])
            if rc == 0 { return }
        }
        // 3. On macOS 26/27.3 where SSID is redacted (or WPA2 PSK lives in uid 501 Keychain),
        //    disassociating from the hotspot lets airportd auto-join the user's known Wi-Fi.
        if let iface = CWWiFiClient.shared().interface(withName: dev) ?? CWWiFiClient.shared().interface() {
            iface.disassociate()
        }
    }

    private func parseProxyOutput(_ out: String) -> OPDProxyEndpointState {
        var enabled = false
        var server = ""
        var port = 0
        for line in out.components(separatedBy: .newlines) {
            let t = line.trimmingCharacters(in: .whitespaces)
            if t.hasPrefix("Enabled:") {
                enabled = t.replacingOccurrences(of: "Enabled:", with: "").trimmingCharacters(in: .whitespaces).lowercased() == "yes"
            } else if t.hasPrefix("Server:") {
                server = t.replacingOccurrences(of: "Server:", with: "").trimmingCharacters(in: .whitespaces)
            } else if t.hasPrefix("Port:") {
                port = Int(t.replacingOccurrences(of: "Port:", with: "").trimmingCharacters(in: .whitespaces)) ?? 0
            }
        }
        return OPDProxyEndpointState(enabled: enabled, server: server, port: port)
    }

    private func captureProxySnapshot(service: String) -> OPDProxySnapshot {
        let (_, webOut, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getwebproxy", service])
        let (_, secOut, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getsecurewebproxy", service])
        let (_, socksOut, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getsocksfirewallproxy", service])
        let (_, bypassOut, _) = OPDLinkProc.run("/usr/sbin/networksetup", ["-getproxybypassdomains", service])
        let bypass = bypassOut
            .components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty && !$0.hasPrefix("There aren't any") }
        return OPDProxySnapshot(
            serviceName: service,
            web: parseProxyOutput(webOut),
            secureWeb: parseProxyOutput(secOut),
            socks: parseProxyOutput(socksOut),
            bypassDomains: bypass
        )
    }

    private func persistSentinel(_ snap: OPDProxySnapshot) {
        if let data = try? JSONEncoder().encode(snap) {
            let url = URL(fileURLWithPath: sentinelPath)
            try? data.write(to: url, options: .atomic)
            _ = chmod(sentinelPath, 0o600)
        }
    }

    private func loadSentinel() -> OPDProxySnapshot? {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: sentinelPath)) else { return nil }
        return try? JSONDecoder().decode(OPDProxySnapshot.self, from: data)
    }

    private func removeSentinel() {
        unlink(sentinelPath)
    }

    public func hasCrashSentinel() -> Bool {
        FileManager.default.fileExists(atPath: sentinelPath)
    }

    public func applyProxy(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) throws {
        guard !httpHost.isEmpty, httpPort > 0, httpPort <= 65535,
              !socksHost.isEmpty, socksPort > 0, socksPort <= 65535 else {
            throw OPDLinkDaemonError.invalidArgs("invalid proxy host/port")
        }
        let svc = resolveWifiServiceName()

        lock.lock()
        if proxySnapshot == nil {
            let snap = loadSentinel() ?? captureProxySnapshot(service: svc)
            proxySnapshot = snap
            persistSentinel(snap)
        }
        lock.unlock()

        do {
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setwebproxy", svc, httpHost, "\(httpPort)"])
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsecurewebproxy", svc, httpHost, "\(httpPort)"])
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsocksfirewallproxy", svc, socksHost, "\(socksPort)"])
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setwebproxystate", svc, "on"])
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "on"])
            _ = try OPDLinkProc.check("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "on"])
            var bypass = ["localhost", "127.0.0.1", "*.local", "169.254/16"]
            if !bypass.contains(httpHost) { bypass.append(httpHost) }
            if !bypass.contains(socksHost) { bypass.append(socksHost) }
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setproxybypassdomains", svc] + bypass)
        } catch {
            // Roll back partial proxy configuration immediately.
            try? clearProxy()
            throw error
        }
    }

    public func clearProxy() throws {
        lock.lock()
        let snap = proxySnapshot ?? loadSentinel()
        proxySnapshot = nil
        lock.unlock()

        let svc = snap?.serviceName ?? resolveWifiServiceName()
        if let snap {
            if snap.web.enabled && !snap.web.server.isEmpty && snap.web.port > 0 {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setwebproxy", svc, snap.web.server, "\(snap.web.port)"])
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setwebproxystate", svc, "on"])
            } else {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setwebproxystate", svc, "off"])
            }
            if snap.secureWeb.enabled && !snap.secureWeb.server.isEmpty && snap.secureWeb.port > 0 {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsecurewebproxy", svc, snap.secureWeb.server, "\(snap.secureWeb.port)"])
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "on"])
            } else {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "off"])
            }
            if snap.socks.enabled && !snap.socks.server.isEmpty && snap.socks.port > 0 {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsocksfirewallproxy", svc, snap.socks.server, "\(snap.socks.port)"])
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "on"])
            } else {
                _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "off"])
            }
            let domains = snap.bypassDomains.isEmpty ? ["Empty"] : snap.bypassDomains
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setproxybypassdomains", svc] + domains)
        } else {
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setwebproxystate", svc, "off"])
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsecurewebproxystate", svc, "off"])
            _ = OPDLinkProc.run("/usr/sbin/networksetup", ["-setsocksfirewallproxystate", svc, "off"])
        }
        removeSentinel()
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

        // Persist a sentinel before modifying routes so abnormal death triggers cleanup on reboot.
        let svc = resolveWifiServiceName()
        lock.lock()
        if proxySnapshot == nil && !hasCrashSentinel() {
            let snap = captureProxySnapshot(service: svc)
            persistSentinel(snap)
        }
        lock.unlock()

        let dev = wifiDeviceName()
        let p = Process()
        p.executableURL = URL(fileURLWithPath: helperPath)
        p.arguments = ["--socks", socksAddr, "--gw", gw, "--bypass-if", dev]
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
        let keepSentinel = (proxySnapshot != nil)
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
        if !keepSentinel {
            removeSentinel()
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
    private var currentProfile: String? = "profile-home-5g"
    private var currentIPv4: (String, String)? = ("192.168.1.11", "255.255.255.0")
    private var proxyActive: Bool = false
    private var utunActive: Bool = false
    private var events: [String] = []
    private let simulateRedactedSSID: Bool

    public init(stateFile: String, simulateRedactedSSID: Bool = false) {
        self.stateFile = stateFile
        self.simulateRedactedSSID = simulateRedactedSSID
        flushLocked()
    }

    public func wifiDeviceName() -> String { "en0" }

    public func currentWifiSSID() -> String? {
        lock.lock(); defer { lock.unlock() }
        return simulateRedactedSSID ? nil : currentSSID
    }

    public func currentWifiProfileID() -> String? {
        lock.lock(); defer { lock.unlock() }
        return currentProfile
    }

    public func currentWifiIPv4() -> (address: String, mask: String)? {
        lock.lock(); defer { lock.unlock() }
        return currentIPv4
    }

    public func joinWifi(ssid: String, psk: String) throws {
        lock.lock(); defer { lock.unlock() }
        currentSSID = ssid
        currentProfile = "profile-\(ssid)"
        currentIPv4 = ("192.168.43.22", "255.255.255.0")
        events.append("wifi_join:\(ssid)")
        flushLocked()
    }

    public func restoreWifi(savedSSID: String?, hotspotSSID: String?) throws {
        lock.lock(); defer { lock.unlock() }
        if let saved = savedSSID, !saved.isEmpty {
            currentSSID = saved
            currentProfile = "profile-\(saved)"
        } else {
            currentSSID = "HomeWiFi-5G"
            currentProfile = "profile-home-5g"
        }
        currentIPv4 = ("192.168.1.11", "255.255.255.0")
        events.append("wifi_restore:\(savedSSID ?? "auto"):\(hotspotSSID ?? "")")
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

    public func hasCrashSentinel() -> Bool { false }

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
            "profileId": currentProfile ?? "",
            "proxyActive": proxyActive,
            "utunActive": utunActive,
            "events": events,
        ]
        if let d = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys]) {
            try? d.write(to: URL(fileURLWithPath: stateFile), options: .atomic)
        }
    }
}

// MARK: - IPv4 Subnet Helpers

private func parseIPv4UInt32(_ ip: String) -> UInt32? {
    let parts = ip.split(separator: ".")
    guard parts.count == 4 else { return nil }
    var v: UInt32 = 0
    for p in parts {
        guard let b = UInt32(p), b <= 255 else { return nil }
        v = (v << 8) | b
    }
    return v
}

private func isSameIPv4Subnet(_ a: String, _ b: String, mask: String) -> Bool {
    guard let va = parseIPv4UInt32(a), let vb = parseIPv4UInt32(b), let vm = parseIPv4UInt32(mask) else {
        return true
    }
    return (va & vm) == (vb & vm)
}

// MARK: - opd-linkd Core Controller + 1s Fail-Safe Watchdog

public final class OPDLinkDaemonServer {
    private let backend: OPDLinkNetworkBackend
    private let socketPath: String
    private let allowSameUidForTests: Bool
    private let connectionSlots = DispatchSemaphore(value: 16)
    private lazy var selfTeamID: String? = Self.readOwnTeamID()

    private let stateLock = NSLock()
    private var proxyActive: Bool = false
    private var utunActive: Bool = false
    private var utunIface: String? = nil
    private var activeHotspotSSID: String? = nil
    private var savedWifiSSID: String? = nil
    private var savedProfileID: String? = nil
    private var activeProfileID: String? = nil
    private var activeGatewayHost: String? = nil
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

    private static func readOwnTeamID() -> String? {
        var selfCode: SecCode?
        guard SecCodeCopySelf([], &selfCode) == errSecSuccess, let code = selfCode else { return nil }
        var staticCode: SecStaticCode?
        guard SecCodeCopyStaticCode(code, [], &staticCode) == errSecSuccess, let sc = staticCode else { return nil }
        var infoCF: CFDictionary?
        guard SecCodeCopySigningInformation(sc, SecCSFlags(rawValue: kSecCSSigningInformation), &infoCF) == errSecSuccess,
              let info = infoCF as? [String: Any],
              let team = info[kSecCodeInfoTeamIdentifier as String] as? String,
              !team.isEmpty else {
            return nil
        }
        return team
    }

    private static func readInstalledAppCDHash() -> Data? {
        let appURL = URL(fileURLWithPath: "/Applications/OPDTouchControl.app")
        var staticCode: SecStaticCode?
        guard SecStaticCodeCreateWithPath(appURL as CFURL, [], &staticCode) == errSecSuccess,
              let sc = staticCode else {
            return nil
        }
        var infoCF: CFDictionary?
        guard SecCodeCopySigningInformation(sc, SecCSFlags(rawValue: kSecCSSigningInformation), &infoCF) == errSecSuccess,
              let info = infoCF as? [String: Any],
              let ident = info[kSecCodeInfoIdentifier as String] as? String,
              ident == OPDLinkConstants.trustedClientBundleID,
              let cdhash = info[kSecCodeInfoUnique as String] as? Data,
              !cdhash.isEmpty else {
            return nil
        }
        return cdhash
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

        // 1. Strict Apple-anchored Developer ID match (closes local self-signed cert LPE).
        var allowedTeams: [String] = [OPDLinkConstants.expectedTeamID]
        if let own = selfTeamID, !allowedTeams.contains(own) {
            allowedTeams.append(own)
        }
        for team in allowedTeams {
            let reqStr = "anchor apple generic and identifier \"\(OPDLinkConstants.trustedClientBundleID)\" and certificate leaf[subject.OU] = \"\(team)\""
            var req: SecRequirement?
            if SecRequirementCreateWithString(reqStr as CFString, [], &req) == errSecSuccess,
               let requirement = req,
               SecCodeCheckValidity(guest, [], requirement) == errSecSuccess {
                return true
            }
        }

        // 2. Fallback for self-builders running an ad-hoc signed /Applications/OPDTouchControl.app:
        //    require exact CDHash match against the installed /Applications/OPDTouchControl.app bundle.
        if let installedHash = Self.readInstalledAppCDHash() {
            var guestStatic: SecStaticCode?
            if SecCodeCopyStaticCode(guest, [], &guestStatic) == errSecSuccess, let gsc = guestStatic {
                var infoCF: CFDictionary?
                if SecCodeCopySigningInformation(gsc, SecCSFlags(rawValue: kSecCSSigningInformation), &infoCF) == errSecSuccess,
                   let info = infoCF as? [String: Any],
                   let ident = info[kSecCodeInfoIdentifier as String] as? String,
                   ident == OPDLinkConstants.trustedClientBundleID,
                   let guestHash = info[kSecCodeInfoUnique as String] as? Data,
                   guestHash == installedHash,
                   SecCodeCheckValidity(guest, [], nil) == errSecSuccess {
                    return true
                }
            }
        }
        return false
    }

    private func triggerFailSafeCleanup(reason: String, restoreWifiAfter: Bool) {
        stateLock.lock()
        let needClean = proxyActive || utunActive || (restoreWifiAfter && activeHotspotSSID != nil)
        if !needClean {
            stateLock.unlock()
            return
        }
        let saved = savedWifiSSID
        let hotspot = activeHotspotSSID
        proxyActive = false
        utunActive = false
        utunIface = nil
        proxyHost = nil
        httpPort = nil
        socksPort = nil
        activeHotspotSSID = nil
        activeProfileID = nil
        activeGatewayHost = nil
        savedWifiSSID = nil
        savedProfileID = nil
        watchdogRecoveries += 1
        stateLock.unlock()

        fputs("[opd-linkd] watchdog fail-safe cleanup triggered (\(reason))\n", stderr)
        try? backend.stopUtun()
        try? backend.clearProxy()
        if restoreWifiAfter && hotspot != nil {
            try? backend.restoreWifi(savedSSID: saved, hotspotSSID: hotspot)
        }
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
        let dev = backend.wifiDeviceName()
        let keys = [
            "State:/Network/Interface/\(dev)/AirPort" as CFString,
            "State:/Network/Interface/\(dev)/IPv4" as CFString,
        ] as CFArray
        SCDynamicStoreSetNotificationKeys(store, keys, nil)
        SCDynamicStoreSetDispatchQueue(store, scQueue)
        scStore = store
    }

    private func checkNetworkDrift() {
        stateLock.lock()
        let expectedHotspot = activeHotspotSSID
        let expectedProfile = activeProfileID
        let priorProfile = savedProfileID
        let gwHost = activeGatewayHost
        let needWatch = (proxyActive || utunActive)
        stateLock.unlock()
        guard needWatch else { return }

        // 1. Check non-redacted SSID only when macOS actually reports a real SSID.
        if let expectedHotspot, let curSSID = backend.currentWifiSSID(), curSSID != expectedHotspot {
            triggerFailSafeCleanup(reason: "wifi_ssid_changed:\(curSSID)!=expected:\(expectedHotspot)", restoreWifiAfter: false)
            return
        }

        // 2. Check non-redacted macOS 26/27.3 AirPort ProfileID (immune to <redacted> SSID privacy masking).
        let curProfile = backend.currentWifiProfileID()
        if let expectedProfile, let curProfile, curProfile != expectedProfile {
            triggerFailSafeCleanup(reason: "wifi_profile_changed:\(curProfile.prefix(8))!=expected:\(expectedProfile.prefix(8))", restoreWifiAfter: false)
            return
        } else if expectedProfile == nil, let curProfile, curProfile != priorProfile {
            stateLock.lock()
            if activeProfileID == nil { activeProfileID = curProfile }
            stateLock.unlock()
        }

        // 3. Check IPv4 subnet drift when an active hotspot gateway is configured.
        if let expectedHotspot, !expectedHotspot.isEmpty, let gwHost, gwHost != "127.0.0.1" {
            if let ipv4 = backend.currentWifiIPv4() {
                if !isSameIPv4Subnet(ipv4.address, gwHost, mask: ipv4.mask) {
                    triggerFailSafeCleanup(reason: "wifi_subnet_changed:\(ipv4.address)!=gw:\(gwHost)", restoreWifiAfter: false)
                    return
                }
            } else {
                // Re-check after 0.6s to distinguish transient DHCP renewal from real disconnect (<1s total).
                scQueue.asyncAfter(deadline: .now() + 0.6) { [weak self] in
                    guard let self else { return }
                    self.stateLock.lock()
                    let stillActive = (self.proxyActive || self.utunActive) && self.activeHotspotSSID == expectedHotspot
                    self.stateLock.unlock()
                    if stillActive && self.backend.currentWifiIPv4() == nil {
                        self.triggerFailSafeCleanup(reason: "wifi_ipv4_lost", restoreWifiAfter: false)
                    }
                }
            }
        }
    }

    private func executeRequest(_ req: OPDLinkDaemonRequest, authorized: Bool) -> OPDLinkDaemonResponse {
        let mutating = ["wifi_join", "wifi_restore", "proxy_apply", "proxy_clear", "utun_start", "utun_stop"].contains(req.cmd)
        if mutating && !authorized {
            return OPDLinkDaemonResponse(
                ok: false,
                cmd: req.cmd,
                error: "unauthorized",
                detail: "Peer failed OPDTouchControl code-signature verification"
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
                if savedProfileID == nil {
                    savedProfileID = backend.currentWifiProfileID()
                }
                try backend.joinWifi(ssid: ssid, psk: req.psk ?? "")
                activeHotspotSSID = ssid
                // Latch ProfileID if already transitioned; otherwise checkNetworkDrift latches after DHCP.
                if let newProfile = backend.currentWifiProfileID(), newProfile != savedProfileID {
                    activeProfileID = newProfile
                } else {
                    activeProfileID = nil
                }
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "wifi_restore":
                let saved = savedWifiSSID
                let hotspot = activeHotspotSSID
                try? backend.restoreWifi(savedSSID: saved, hotspotSSID: hotspot)
                activeHotspotSSID = nil
                activeProfileID = nil
                activeGatewayHost = nil
                savedWifiSSID = nil
                savedProfileID = nil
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
                activeGatewayHost = sh
                if activeProfileID == nil {
                    activeProfileID = backend.currentWifiProfileID()
                }
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "proxy_clear":
                try backend.clearProxy()
                proxyActive = false
                proxyHost = nil
                httpPort = nil
                socksPort = nil
                if !utunActive { activeGatewayHost = nil }
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "utun_start":
                guard let socksAddr = req.socks_addr, !socksAddr.isEmpty,
                      let gw = req.gw, !gw.isEmpty else {
                    throw OPDLinkDaemonError.invalidArgs("missing socks_addr/gw")
                }
                let iface = try backend.startUtun(socksAddr: socksAddr, gw: gw)
                utunActive = true
                utunIface = iface
                activeGatewayHost = gw
                if activeProfileID == nil {
                    activeProfileID = backend.currentWifiProfileID()
                }
                return OPDLinkDaemonResponse(ok: true, cmd: req.cmd, status: currentStatusLocked())

            case "utun_stop":
                try backend.stopUtun()
                utunActive = false
                utunIface = nil
                if !proxyActive { activeGatewayHost = nil }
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
        if !authorized {
            // Bound unauthenticated connections to 5s read timeout to prevent socket exhaustion.
            var tv = timeval(tv_sec: 5, tv_usec: 0)
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        }

        var countedKeepalive = false
        defer {
            Darwin.close(fd)
            connectionSlots.signal()
            if countedKeepalive {
                stateLock.lock()
                activeClients = max(0, activeClients - 1)
                let rem = activeClients
                let dirty = proxyActive || utunActive || activeHotspotSSID != nil
                stateLock.unlock()
                if rem == 0 && dirty {
                    // Instantaneous (<100ms) watchdog cleanup on client exit / SIGKILL!
                    triggerFailSafeCleanup(reason: "client_eof_disconnect", restoreWifiAfter: true)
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
        // Startup fail-safe cleanup ONLY if a crash sentinel exists from an abnormal opd-linkd exit;
        // never wipe a user's legitimate pre-existing Clash/corporate proxy on normal boot!
        if backend.hasCrashSentinel() {
            fputs("[opd-linkd] crash sentinel detected at boot; restoring prior proxy/routes\n", stderr)
            try? backend.stopUtun()
            try? backend.clearProxy()
        }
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
                for i in 0..<min(bytes: pathBytes.count, maxLen - 1) {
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
            if connectionSlots.wait(timeout: .now() + 0.1) == .timedOut {
                Darwin.close(cfd)
                continue
            }
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                self?.handleClientConnection(cfd)
            }
        }
        Darwin.close(srv)
        exit(0)
    }
}

private func min(bytes a: Int, _ b: Int) -> Int { Swift.min(a, b) }
