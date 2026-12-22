// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-linkd — Root LaunchDaemon & CLI for OPDLink network sharing, proxy management,
// optional utun transparent tunnel, and 1-second fail-safe rollback watchdog (docs/38 PL2.1 & PL3.1).

import Darwin
import Foundation

private func usage() {
    let txt = """
    opd-linkd — OPPO Pad Mini (OPD2515) OPDLink Privileged Network Helper

    Commands:
      daemon [--socket <path>] [--mock-state <file>]
      status [--socket <path>]
      proxy-clear [--socket <path>]
      utun-stop [--socket <path>]
    """
    fputs(txt + "\n", stderr)
}

@main
struct OPDLinkDaemonCLI {
    static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        guard let cmd = args.first, cmd != "-h", cmd != "--help" else {
            usage()
            exit(args.isEmpty ? 2 : 0)
        }
        let rest = Array(args.dropFirst())
        func flag(_ name: String) -> String? {
            guard let idx = rest.firstIndex(of: name), idx + 1 < rest.count else { return nil }
            return rest[idx + 1]
        }

        let sock = flag("--socket") ?? OPDLinkConstants.daemonSocketPath

        switch cmd {
        case "daemon":
            let mockState = flag("--mock-state") ?? ProcessInfo.processInfo.environment["OPD_LINKD_MOCK_STATE"]
            let backend: OPDLinkNetworkBackend
            let allowSameUid: Bool
            if let mockState, !mockState.isEmpty {
                backend = OPDMockNetworkBackend(stateFile: mockState)
                allowSameUid = true
            } else {
                backend = OPDMacOSNetworkBackend()
                allowSameUid = ProcessInfo.processInfo.environment["OPD_LINKD_ALLOW_SAME_UID"] == "1"
            }
            let srv = OPDLinkDaemonServer(backend: backend, socketPath: sock, allowSameUidForTests: allowSameUid)
            do {
                try srv.runForever()
            } catch {
                fputs("ERROR [opd-linkd]: \(error.localizedDescription)\n", stderr)
                exit(1)
            }

        case "status", "proxy-clear", "utun-stop":
            let reqCmd = (cmd == "proxy-clear") ? "proxy_clear" : ((cmd == "utun-stop") ? "utun_stop" : "status")
            let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
            guard fd >= 0 else { exit(1) }
            defer { Darwin.close(fd) }
            var addr = sockaddr_un()
            addr.sun_family = sa_family_t(AF_UNIX)
            let bytes = sock.utf8CString
            let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
            withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
                ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                    for i in 0..<min(bytes.count, maxLen - 1) { dst[i] = bytes[i] }
                }
            }
            let rc = withUnsafePointer(to: &addr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
                }
            }
            guard rc == 0 else {
                fputs("ERROR: cannot connect to \(sock)\n", stderr)
                exit(1)
            }
            var payload = (try? JSONEncoder().encode(OPDLinkDaemonRequest(cmd: reqCmd))) ?? Data()
            payload.append(UInt8(ascii: "\n"))
            payload.withUnsafeBytes { raw in
                if let b = raw.baseAddress { _ = Darwin.write(fd, b, payload.count) }
            }
            var rx = Data()
            var buf = [UInt8](repeating: 0, count: 4096)
            let n = Darwin.read(fd, &buf, buf.count)
            if n > 0 { rx.append(buf, count: n) }
            if let s = String(data: rx, encoding: .utf8) {
                print(s.trimmingCharacters(in: .whitespacesAndNewlines))
            }

        default:
            usage()
            exit(2)
        }
    }
}
