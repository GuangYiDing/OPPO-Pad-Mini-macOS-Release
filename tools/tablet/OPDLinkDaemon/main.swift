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
      install-daemon --app <OPDTouchControl.app>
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
        case "install-daemon":
            guard geteuid() == 0 else {
                fputs("ERROR [opd-linkd]: install-daemon requires root privileges\n", stderr)
                exit(1)
            }
            guard let appPath = flag("--app"), !appPath.isEmpty else {
                fputs("ERROR [opd-linkd]: install-daemon requires --app <OPDTouchControl.app>\n", stderr)
                exit(2)
            }
            do {
                try installLaunchDaemon(fromApp: appPath)
                print(#"{"ok":true,"cmd":"install-daemon","label":"org.unixnu.opd-linkd"}"#)
            } catch {
                fputs("ERROR [opd-linkd]: \(error.localizedDescription)\n", stderr)
                exit(1)
            }

        case "daemon":
            let mockState = flag("--mock-state") ?? ProcessInfo.processInfo.environment["OPD_LINKD_MOCK_STATE"]
            let mockRedacted = rest.contains("--mock-redacted-ssid")
                || ProcessInfo.processInfo.environment["OPD_LINKD_MOCK_REDACTED_SSID"] == "1"
            let backend: OPDLinkNetworkBackend
            let allowSameUid: Bool
            if let mockState, !mockState.isEmpty {
                backend = OPDMockNetworkBackend(stateFile: mockState, simulateRedactedSSID: mockRedacted)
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

    private static func installLaunchDaemon(fromApp appPath: String) throws {
        let fm = FileManager.default
        let appURL = URL(fileURLWithPath: appPath)
        let helpersDir = appURL.appendingPathComponent("Contents/Helpers")
        let srcDaemon = helpersDir.appendingPathComponent("opd-linkd")
        let srcTun = helpersDir.appendingPathComponent("opd-tun2socks")
        let srcPlist = appURL.appendingPathComponent("Contents/Library/LaunchDaemons/org.unixnu.opd-linkd.plist")

        guard fm.isExecutableFile(atPath: srcDaemon.path) else {
            throw OPDLinkDaemonError.invalidArgs("missing helper \(srcDaemon.path)")
        }
        guard fm.fileExists(atPath: srcPlist.path) else {
            throw OPDLinkDaemonError.invalidArgs("missing plist \(srcPlist.path)")
        }

        let dstDir = URL(fileURLWithPath: OPDLinkConstants.daemonSupportDir)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        _ = chmod(dstDir.path, 0o755)
        _ = chown(dstDir.path, 0, 0)

        func installAtomic(src: URL, dst: URL, mode: mode_t) throws {
            let tmp = dst.deletingLastPathComponent().appendingPathComponent(".\(dst.lastPathComponent).stage.\(getpid())")
            try? fm.removeItem(at: tmp)
            try fm.copyItem(at: src, to: tmp)
            _ = chmod(tmp.path, mode)
            _ = chown(tmp.path, 0, 0)
            // POSIX rename(2) atomically replaces dst with zero missing-file window.
            if Darwin.rename(tmp.path, dst.path) != 0 {
                let err = errno
                try? fm.removeItem(at: tmp)
                throw OPDLinkDaemonError.commandFailed("rename(\(dst.path))", err, String(cString: strerror(err)))
            }
        }

        let installedDaemon = dstDir.appendingPathComponent("opd-linkd")
        try installAtomic(src: srcDaemon, dst: installedDaemon, mode: 0o755)
        if fm.isExecutableFile(atPath: srcTun.path) {
            try installAtomic(src: srcTun, dst: dstDir.appendingPathComponent("opd-tun2socks"), mode: 0o755)
        }
        let dstPlist = URL(fileURLWithPath: "/Library/LaunchDaemons/org.unixnu.opd-linkd.plist")
        try installAtomic(src: srcPlist, dst: dstPlist, mode: 0o644)

        // Expose CLI convenience symlink at /usr/local/bin/opd-linkd (matching opd-updater).
        let cliDir = URL(fileURLWithPath: "/usr/local/bin")
        try? fm.createDirectory(at: cliDir, withIntermediateDirectories: true)
        let cliLink = cliDir.appendingPathComponent("opd-linkd")
        try? fm.removeItem(at: cliLink)
        try? fm.createSymbolicLink(at: cliLink, withDestinationURL: installedDaemon)

        func runLaunchctl(_ args: [String]) -> (Int32, String) {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/bin/launchctl")
            p.arguments = args
            let outPipe = Pipe()
            let errPipe = Pipe()
            p.standardOutput = outPipe
            p.standardError = errPipe
            do {
                try p.run()
            } catch {
                return (-1, error.localizedDescription)
            }
            let o = String(data: outPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
            let e = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
            p.waitUntilExit()
            return (p.terminationStatus, (e + " " + o).trimmingCharacters(in: .whitespacesAndNewlines))
        }

        _ = runLaunchctl(["bootout", "system/org.unixnu.opd-linkd"])
        // Wait briefly for launchd to finish tearing down any prior instance before bootstrap.
        let bootoutDeadline = Date().addingTimeInterval(2.0)
        while Date() < bootoutDeadline {
            let (prc, _) = runLaunchctl(["print", "system/org.unixnu.opd-linkd"])
            if prc != 0 { break }
            usleep(100_000)
        }

        var bootRc: Int32 = -1
        var bootMsg = ""
        for attempt in 0..<3 {
            let (rc, msg) = runLaunchctl(["bootstrap", "system", dstPlist.path])
            bootRc = rc
            bootMsg = msg
            if rc == 0 { break }
            if attempt < 2 { usleep(250_000) }
        }
        if bootRc != 0 {
            let (lrc, lmsg) = runLaunchctl(["load", "-w", dstPlist.path])
            if lrc != 0 {
                throw OPDLinkDaemonError.commandFailed("launchctl bootstrap", bootRc, "\(bootMsg); fallback load: \(lmsg)")
            }
        }
        let (krc, kmsg) = runLaunchctl(["kickstart", "-k", "system/org.unixnu.opd-linkd"])
        if krc != 0 {
            throw OPDLinkDaemonError.commandFailed("launchctl kickstart", krc, kmsg)
        }

        // Wait up to 4s until /var/run/opd-linkd.sock responds to status so callers see immediate readiness.
        let readyDeadline = Date().addingTimeInterval(4.0)
        var ready = false
        while Date() < readyDeadline {
            if fm.fileExists(atPath: OPDLinkConstants.daemonSocketPath) {
                let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
                if fd >= 0 {
                    var addr = sockaddr_un()
                    addr.sun_family = sa_family_t(AF_UNIX)
                    let bytes = OPDLinkConstants.daemonSocketPath.utf8CString
                    let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
                    withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
                        ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                            for i in 0..<Swift.min(bytes.count, maxLen - 1) { dst[i] = bytes[i] }
                        }
                    }
                    let crc = withUnsafePointer(to: &addr) { ptr in
                        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                            Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
                        }
                    }
                    Darwin.close(fd)
                    if crc == 0 {
                        ready = true
                        break
                    }
                }
            }
            usleep(100_000)
        }
        if !ready {
            throw OPDLinkDaemonError.socketFailed("opd-linkd launched but \(OPDLinkConstants.daemonSocketPath) did not become ready within 4s")
        }
    }
}
