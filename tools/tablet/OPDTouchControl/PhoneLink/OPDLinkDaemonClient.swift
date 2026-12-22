// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unix Domain Socket IPC client for root LaunchDaemon `opd-linkd` (/var/run/opd-linkd.sock).
// Maintains a persistent keepalive socket while phone networking is active so that if
// OPDTouchControl exits or crashes, opd-linkd observes EOF and rolls back proxy/utun within 1s.

import Darwin
import Foundation

final class OPDLinkDaemonClient: @unchecked Sendable {
    let socketPath: String
    // Dedicated serial queue serializes ALL keepalive connect / heartbeat / close ops (no fd close race).
    private let keepaliveQueue = DispatchQueue(label: "org.unixnu.opdlink.daemon.keepalive", qos: .utility)
    private var keepaliveFd: Int32 = -1
    private var heartbeatTimer: DispatchSourceTimer?

    init(socketPath: String = OPDLinkConstants.daemonSocketPath) {
        self.socketPath = socketPath
    }

    deinit {
        let fd = keepaliveFd
        heartbeatTimer?.cancel()
        if fd >= 0 { Darwin.close(fd) }
    }

    var isSocketPresent: Bool {
        FileManager.default.fileExists(atPath: socketPath)
    }

    /// Sends a single atomic RPC to `opd-linkd` and decodes its JSON response.
    func send(_ request: OPDLinkDaemonRequest, timeoutSec: Int = 10) -> OPDLinkDaemonResponse {
        let fd = Self.connectUnixSocket(path: socketPath, timeoutSec: timeoutSec)
        guard fd >= 0 else {
            return OPDLinkDaemonResponse(
                ok: false,
                cmd: request.cmd,
                error: "daemon_unreachable",
                detail: "opd-linkd 未运行（\(socketPath) 不可达）"
            )
        }
        defer { Darwin.close(fd) }
        return Self.exchange(fd: fd, request: request)
    }

    /// Opens a persistent keepalive socket to `opd-linkd` so EOF immediately triggers the 1s watchdog.
    func startKeepaliveSession() {
        keepaliveQueue.async { [weak self] in
            guard let self, self.keepaliveFd < 0 else { return }
            let fd = Self.connectUnixSocket(path: self.socketPath, timeoutSec: 5)
            guard fd >= 0 else { return }
            self.keepaliveFd = fd
            let timer = DispatchSource.makeTimerSource(queue: self.keepaliveQueue)
            timer.schedule(deadline: .now() + 2.0, repeating: 5.0)
            timer.setEventHandler { [weak self] in
                self?.sendKeepaliveHeartbeatLocked()
            }
            self.heartbeatTimer = timer
            timer.resume()
        }
    }

    func stopKeepaliveSession() {
        keepaliveQueue.async { [weak self] in
            self?.stopKeepaliveLocked()
        }
    }

    private func stopKeepaliveLocked() {
        heartbeatTimer?.cancel()
        heartbeatTimer = nil
        if keepaliveFd >= 0 {
            Darwin.close(keepaliveFd)
            keepaliveFd = -1
        }
    }

    private func sendKeepaliveHeartbeatLocked() {
        guard keepaliveFd >= 0 else { return }
        let resp = Self.exchange(fd: keepaliveFd, request: OPDLinkDaemonRequest(cmd: "heartbeat"))
        if !resp.ok {
            stopKeepaliveLocked()
        }
    }

    // Convenience wrappers
    func fetchStatus() -> OPDLinkDaemonResponse {
        send(OPDLinkDaemonRequest(cmd: "status"), timeoutSec: 3)
    }

    func wifiJoin(ssid: String, psk: String) -> OPDLinkDaemonResponse {
        startKeepaliveSession()
        return send(OPDLinkDaemonRequest(cmd: "wifi_join", ssid: ssid, psk: psk), timeoutSec: 15)
    }

    func wifiRestore() -> OPDLinkDaemonResponse {
        send(OPDLinkDaemonRequest(cmd: "wifi_restore"), timeoutSec: 10)
    }

    func proxyApply(httpHost: String, httpPort: Int, socksHost: String, socksPort: Int) -> OPDLinkDaemonResponse {
        startKeepaliveSession()
        return send(OPDLinkDaemonRequest(
            cmd: "proxy_apply",
            http_host: httpHost,
            http_port: httpPort,
            socks_host: socksHost,
            socks_port: socksPort
        ), timeoutSec: 8)
    }

    func proxyClear() -> OPDLinkDaemonResponse {
        let r = send(OPDLinkDaemonRequest(cmd: "proxy_clear"), timeoutSec: 5)
        stopKeepaliveSession()
        return r
    }

    func utunStart(socksAddr: String, gw: String) -> OPDLinkDaemonResponse {
        startKeepaliveSession()
        return send(OPDLinkDaemonRequest(cmd: "utun_start", socks_addr: socksAddr, gw: gw), timeoutSec: 10)
    }

    func utunStop() -> OPDLinkDaemonResponse {
        send(OPDLinkDaemonRequest(cmd: "utun_stop"), timeoutSec: 5)
    }

    // MARK: - Low-level AF_UNIX Helpers

    private static func connectUnixSocket(path: String, timeoutSec: Int) -> Int32 {
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return -1 }

        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = path.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<min(bytes.count, maxLen - 1) {
                    dst[i] = bytes[i]
                }
            }
        }
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if rc != 0 {
            Darwin.close(fd)
            return -1
        }
        return fd
    }

    private static func exchange(fd: Int32, request: OPDLinkDaemonRequest) -> OPDLinkDaemonResponse {
        guard var payload = try? JSONEncoder().encode(request) else {
            return OPDLinkDaemonResponse(ok: false, cmd: request.cmd, error: "encode_failed")
        }
        payload.append(UInt8(ascii: "\n"))
        let wroteAll: Bool = payload.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return false }
            var off = 0
            while off < payload.count {
                let w = Darwin.write(fd, base.advanced(by: off), payload.count - off)
                if w <= 0 { return false }
                off += w
            }
            return true
        }
        guard wroteAll else {
            return OPDLinkDaemonResponse(ok: false, cmd: request.cmd, error: "write_failed")
        }

        var rx = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while rx.count < 65536 {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            rx.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) { break }
        }
        if let nl = rx.firstIndex(of: UInt8(ascii: "\n")) {
            rx = rx.subdata(in: 0..<nl)
        }
        if let decoded = try? JSONDecoder().decode(OPDLinkDaemonResponse.self, from: rx) {
            return decoded
        }
        return OPDLinkDaemonResponse(ok: false, cmd: request.cmd, error: "bad_response")
    }
}
