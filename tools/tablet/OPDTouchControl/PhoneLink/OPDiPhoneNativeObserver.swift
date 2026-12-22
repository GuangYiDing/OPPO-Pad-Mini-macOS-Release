// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mode I-A (Apple Native Continuity / Instant Hotspot readiness observer) &
// Mode I-B (Cross-Account iPhone Shortcuts template & curl generator) for OPDLink (docs/38 PL1.3).
// Strictly demand-driven (0 Hz background polling).

import Darwin
import Foundation
import SystemConfiguration

struct OPDiPhoneContinuityReadiness: Equatable {
    var appleIdSignedIn: Bool = false
    var sharingdActive: Bool = false
    var bluetoothActive: Bool = false
    var awdlPresent: Bool = false
    var wifiAssociated: Bool = false
    var usbNcmDetected: Bool = false
    var currentLanIP: String = "OPPO-Pad-Mini.local"
    var localHostname: String = "OPPO-Pad-Mini.local"
    var checkedAt: Date = Date()

    var nativeInstantHotspotReady: Bool {
        appleIdSignedIn && sharingdActive && bluetoothActive && awdlPresent
    }

    var preferredShortcutHost: String {
        if !localHostname.isEmpty && localHostname != "localhost.local" {
            return localHostname
        }
        return currentLanIP
    }

    var summaryText: String {
        if nativeInstantHotspotReady {
            return "原生 Continuity 就绪：同 Apple ID iPhone 可在菜单栏 Wi-Fi 中直接使用 Instant Hotspot 与短信转发"
        }
        var missing: [String] = []
        if !appleIdSignedIn { missing.append("未登录 Apple ID") }
        if !bluetoothActive { missing.append("蓝牙未就绪") }
        if !sharingdActive { missing.append("sharingd 未运行") }
        if !awdlPresent { missing.append("awdl0 未就绪") }
        return "原生互通待补齐：" + missing.joined(separator: "、") + "（可使用下方异账号快捷指令模式）"
    }
}

enum OPDiPhoneNativeObserver {
    static func probeReadiness() -> OPDiPhoneContinuityReadiness {
        var r = OPDiPhoneContinuityReadiness()

        // 1. Check Apple ID signed-in via sharingd AltDSID / MobileMeAccounts (zero private API)
        if let sd = UserDefaults(suiteName: "com.apple.sharingd"),
           let dsid = sd.string(forKey: "SDAirDropIDMSServiceAccountAltDSID"),
           !dsid.isEmpty {
            r.appleIdSignedIn = true
        } else {
            let mmPath = NSHomeDirectory() + "/Library/Preferences/MobileMeAccounts.plist"
            if let dict = NSDictionary(contentsOfFile: mmPath) as? [String: Any],
               let accounts = dict["Accounts"] as? [[String: Any]],
               accounts.contains(where: { ($0["LoggedIn"] as? Bool) == true }) {
                r.appleIdSignedIn = true
            }
        }

        // 2. Check interfaces (awdl0, en0, iPhone USB NCM) via getifaddrs
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        if getifaddrs(&ifaddr) == 0, let first = ifaddr {
            defer { freeifaddrs(ifaddr) }
            var ptr: UnsafeMutablePointer<ifaddrs>? = first
            while let cur = ptr {
                let name = String(cString: cur.pointee.ifa_name)
                let flags = Int32(cur.pointee.ifa_flags)
                let up = (flags & IFF_UP) != 0
                if name == "awdl0" && up {
                    r.awdlPresent = true
                }
                if name == "en0" && up && (flags & IFF_RUNNING) != 0,
                   let sa = cur.pointee.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET) {
                    r.wifiAssociated = true
                }
                ptr = cur.pointee.ifa_next
            }
        }
        r.usbNcmDetected = detectIphoneUsbInterface()

        // 3. Check bluetoothd & sharingd + Bluetooth power state
        let btDaemon = processExists("bluetoothd")
        let btPrefs = NSDictionary(contentsOfFile: "/Library/Preferences/com.apple.Bluetooth.plist") as? [String: Any]
        let btPowerOn = (btPrefs?["ControllerPowerState"] as? Int ?? 1) != 0
        r.bluetoothActive = btDaemon && btPowerOn
        r.sharingdActive = processExists("sharingd")

        if let ip = OPDLinkLocalServer.currentLanIPv4() {
            r.currentLanIP = ip
        }
        if let localName = SCDynamicStoreCopyLocalHostName(nil) as String?, !localName.isEmpty {
            r.localHostname = localName.hasSuffix(".local") ? localName : "\(localName).local"
        } else {
            let host = ProcessInfo.processInfo.hostName
            if !host.isEmpty {
                r.localHostname = host.hasSuffix(".local") ? host : "\(host).local"
            }
        }
        r.checkedAt = Date()
        return r
    }

    private static func detectIphoneUsbInterface() -> Bool {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/sbin/networksetup")
        p.arguments = ["-listallhardwareports"]
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = FileHandle.nullDevice
        do {
            try p.run()
            let out = String(data: pipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
            p.waitUntilExit()
            return out.contains("iPhone USB") || out.contains("USB 10/100/1000") || out.contains("CDC NCM")
        } catch {
            return false
        }
    }

    private static func processExists(_ name: String) -> Bool {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
        p.arguments = ["-x", name]
        p.standardOutput = FileHandle.nullDevice
        p.standardError = FileHandle.nullDevice
        do {
            try p.run()
            p.waitUntilExit()
            return p.terminationStatus == 0
        } catch {
            return false
        }
    }

    // MARK: - Mode I-B iOS Shortcuts Templates (Zero iPhone App Required)

    static func otpShortcutEndpointURL(host: String, port: UInt16) -> String {
        "http://\(host):\(port)/v1/otp"
    }

    static func otpShortcutGuideText(host: String, port: UInt16, token: String) -> String {
        let url = otpShortcutEndpointURL(host: host, port: port)
        return """
        【iPhone 快捷指令 1：自动转发验证码（免装 App）】
        1. 打开 iPhone「快捷指令」→「自动化」→「+」→「信息」→ 选择「信息包含：验证码」，勾选「立即运行」。
        2. 添加操作「获取 URL 内容」：
           - URL: \(url)
           - 方法: POST
           - 标头 1: Authorization = Bearer \(token)
           - 标头 2: Content-Type = application/json
           - 请求体选择「JSON」，新增 2 个文本字段：
             • text = [快捷指令输入]（点选“信息内容”）
             • sender = iPhone

        【iPhone 热点共享（异账号兜底）】
        • 推荐在 iPhone 控制中心/锁屏快捷指令一键开启「个人热点」（或直接用 USB-C 线连接平板），平板连接热点后即可自动经 Bonjour (\(host)) 接收验证码。
        """
    }

    static func testCurlCommand(host: String, port: UInt16, token: String) -> String {
        let url = otpShortcutEndpointURL(host: host, port: port)
        return "curl -sS -X POST '\(url)' -H 'Authorization: Bearer \(token)' -H 'Content-Type: application/json' -d '{\"text\":\"【测试短信】您的验证码是 482910，5分钟内有效。\",\"sender\":\"iPhone\"}'"
    }
}
