// SPDX-License-Identifier: BSD-2-Clause-Patent
// @MainActor ObservableObject unifying iPhone Native (I-A), iPhone Shortcuts (I-B),
// Android BLE/Local-TCP (A-1/A-2), opd-linkd network orchestration, Liquid Glass HUD,
// 60s keyboard top-bar OTP suggestion, 30s clipboard auto-erase, and in-memory 50-item ring buffer.

import AppKit
import Combine
import CoreBluetooth
import CryptoKit
import Foundation

@available(macOS 26.0, *)
@MainActor
final class OPDPhoneLinkStore: ObservableObject {
    private static let pairedDevicesKey = "OPDLink.PairedDevices.v1"
    private static let activeDeviceKey = "OPDLink.ActiveDeviceID.v1"
    private static let padIdKey = "OPDLink.PadIdHex.v1"
    private static let autoCopyOtpKey = "OPDLink.AutoCopyOtp"
    private static let clipClearSecKey = "OPDLink.ClipClearSec"
    private static let showHudKey = "OPDLink.ShowNotificationHUD"
    private static let redactLockedKey = "OPDLink.RedactWhenLocked"
    private static let serverEnabledKey = "OPDLink.LocalServerEnabled"
    private static let bearerFallbackKey = "OPDLink.ShortcutBearerTokenFallback"

    let keychain = OPDLinkKeychainStore()
    let localServer: OPDLinkLocalServer
    let bleClient: OPDBleLinkClient
    let daemonClient = OPDLinkDaemonClient()
    let hudController = OPDNotificationHUDController()

    @Published var pairedDevices: [OPDPairedPhoneDevice] = []
    @Published var activeDeviceId: String? = nil {
        didSet {
            UserDefaults.standard.set(activeDeviceId, forKey: Self.activeDeviceKey)
            bleClient.updatePairedDevices(pairedDevices, activeDeviceId: activeDeviceId)
            onPhoneNetStateChanged?()
        }
    }
    @Published var telemetryByDevice: [String: OPDPhoneTelemetry] = [:]
    @Published var bleConnectedDeviceId: String? = nil
    @Published var sessionState: OPDLinkSessionState = .disconnected
    @Published var daemonStatus = OPDLinkDaemonStatus()
    @Published var iphoneReadiness = OPDiPhoneContinuityReadiness()
    @Published var notifications: [OPDPhoneNotification] = []
    @Published var activeOtp: OPDOtpSuggestion? = nil
    @Published var lastError: String? = nil
    @Published var serverListening: Bool = false
    @Published var serverPort: UInt16 = OPDLinkConstants.defaultLocalPort
    @Published var pairingURIString: String = ""
    @Published var pendingPairRequest: OPDPendingPairRequest? = nil
    @Published var bluetoothState: CBManagerState = .unknown
    @Published var isScreenLocked: Bool = false
    @Published var isInstallingDaemon: Bool = false

    @Published var autoCopyOtp: Bool {
        didSet { UserDefaults.standard.set(autoCopyOtp, forKey: Self.autoCopyOtpKey) }
    }
    @Published var clipboardClearSec: Int {
        didSet { UserDefaults.standard.set(clipboardClearSec, forKey: Self.clipClearSecKey) }
    }
    @Published var showNotificationHUD: Bool {
        didSet { UserDefaults.standard.set(showNotificationHUD, forKey: Self.showHudKey) }
    }
    @Published var redactWhenLocked: Bool {
        didSet { UserDefaults.standard.set(redactWhenLocked, forKey: Self.redactLockedKey) }
    }
    @Published var localServerEnabled: Bool {
        didSet {
            UserDefaults.standard.set(localServerEnabled, forKey: Self.serverEnabledKey)
            if localServerEnabled {
                localServer.start(preferredPort: OPDLinkConstants.defaultLocalPort)
            } else {
                localServer.stop()
            }
        }
    }

    let padIdHex: String
    @Published private(set) var shortcutBearerToken: String = ""

    private var stateMachine = OPDLinkStateMachine()
    private var otpDedup = OPDOtpDeduplicator(suggestionTTL: OPDLinkConstants.defaultOtpSuggestionTTL)
    private var notifBuffer = OPDNotificationRingBuffer(capacity: OPDLinkConstants.maxNotificationRingCount)
    private var otpExpireTimer: Timer?
    private var sleepObserver: NSObjectProtocol?
    private var activePairingPrivKey: Curve25519.KeyAgreement.PrivateKey?
    private var activePairingSalt: Data?
    private var lastReceivedClipboardHash: String?

    var onTypeOtp: ((String) -> Void)?
    var onActiveOtpSuggestionChanged: ((OPDOtpSuggestion?) -> Void)?
    var onPhoneNetStateChanged: (() -> Void)?

    init() {
        let ud = UserDefaults.standard
        if let existingPadId = ud.string(forKey: Self.padIdKey), existingPadId.count == 12 {
            self.padIdHex = existingPadId
        } else {
            let fresh = OPDLinkCrypto.randomBytes(6).opdHexString()
            ud.set(fresh, forKey: Self.padIdKey)
            self.padIdHex = fresh
        }

        self.autoCopyOtp = (ud.object(forKey: Self.autoCopyOtpKey) as? Bool) ?? true
        let storedClear = ud.integer(forKey: Self.clipClearSecKey)
        self.clipboardClearSec = storedClear > 0 ? storedClear : Int(OPDLinkConstants.defaultClipboardClearSeconds)
        self.showNotificationHUD = (ud.object(forKey: Self.showHudKey) as? Bool) ?? true
        self.redactWhenLocked = (ud.object(forKey: Self.redactLockedKey) as? Bool) ?? true
        self.localServerEnabled = (ud.object(forKey: Self.serverEnabledKey) as? Bool) ?? true

        self.localServer = OPDLinkLocalServer(keychain: keychain)
        self.bleClient = OPDBleLinkClient(keychain: keychain)

        self.shortcutBearerToken = Self.loadOrCreateBearerToken(keychain: keychain)
        self.pairedDevices = Self.loadPairedDevices()
        self.activeDeviceId = ud.string(forKey: Self.activeDeviceKey) ?? self.pairedDevices.first?.id

        wireCallbacks()
    }

    // MARK: - Computed Status Helpers

    var activeDevice: OPDPairedPhoneDevice? {
        if let id = activeDeviceId, let found = pairedDevices.first(where: { $0.id == id }) {
            return found
        }
        return pairedDevices.first
    }

    var activeTelemetry: OPDPhoneTelemetry {
        guard let id = activeDevice?.id else { return OPDPhoneTelemetry() }
        return telemetryByDevice[id] ?? OPDPhoneTelemetry()
    }

    var isPhoneNetworkActive: Bool {
        sessionState == .netActive || sessionState == .netStarting || daemonStatus.proxyActive || daemonStatus.utunActive
    }

    var shouldShowPopoverStrip: Bool {
        !pairedDevices.isEmpty || isPhoneNetworkActive || activeOtp != nil
    }

    var shortStatusSummary: String {
        if sessionState == .netActive {
            let mode = daemonStatus.utunActive ? "透明隧道" : (daemonStatus.proxyActive ? "本地代理" : "原生热点")
            return "已连网 · \(mode)"
        }
        if sessionState == .netStarting { return "正在开启热点…" }
        if sessionState == .netStopping { return "正在断开…" }
        if let dev = activeDevice {
            let tel = activeTelemetry
            if bleConnectedDeviceId == dev.id || localServer.hasActiveTcpSession(for: dev.id) {
                let bat = tel.batteryPct >= 0 ? "\(tel.batteryPct)%" : "--"
                return "\(tel.netType.badgeText) · \(bat)"
            }
            return "已配对 · 待机"
        }
        if iphoneReadiness.nativeInstantHotspotReady {
            return "iPhone 原生就绪"
        }
        return "未配对"
    }

    // MARK: - Lifecycle

    func start() {
        localServer.configure(padIdHex: padIdHex, bearerToken: shortcutBearerToken)
        if localServerEnabled {
            localServer.start(preferredPort: OPDLinkConstants.defaultLocalPort)
        }
        if !pairedDevices.isEmpty {
            bleClient.updatePairedDevices(pairedDevices, activeDeviceId: activeDeviceId)
        }
        sleepObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.willSleepNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleSystemWillSleep()
            }
        }
        refreshDaemonStatusAsync()
    }

    func stop() {
        if let obs = sleepObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            sleepObserver = nil
        }
        otpExpireTimer?.invalidate()
        otpExpireTimer = nil
        if isPhoneNetworkActive {
            _ = daemonClient.utunStop()
            _ = daemonClient.proxyClear()
            _ = daemonClient.wifiRestore()
        }
        daemonClient.stopKeepaliveSession()
        bleClient.disconnect()
        localServer.stop()
        hudController.hide()
    }

    func refreshAllOnDemand() {
        refreshDaemonStatusAsync()
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let r = OPDiPhoneNativeObserver.probeReadiness()
            DispatchQueue.main.async { [weak self] in
                self?.iphoneReadiness = r
                self?.onPhoneNetStateChanged?()
            }
        }
    }

    func refreshDaemonStatusAsync() {
        let client = daemonClient
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let resp = client.fetchStatus()
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if let st = resp.status {
                    self.daemonStatus = st
                } else {
                    self.daemonStatus = OPDLinkDaemonStatus(daemonRunning: false)
                }
                self.onPhoneNetStateChanged?()
            }
        }
    }

    /// One-click privileged installation of bundled `opd-linkd` + `opd-tun2socks` LaunchDaemon
    /// (mirrors `OPDUpdateStore.upgradeDaemon()`).
    func installLinkDaemon() {
        guard !isInstallingDaemon else { return }
        let appPath = Bundle.main.bundlePath
        let binPath = (appPath as NSString).appendingPathComponent("Contents/Helpers/opd-linkd")
        guard FileManager.default.isExecutableFile(atPath: binPath) else {
            lastError = "未找到内置 opd-linkd 可执行文件"
            return
        }
        isInstallingDaemon = true
        lastError = nil
        let escapedBin = binPath.replacingOccurrences(of: "'", with: "'\\''")
        let escapedApp = appPath.replacingOccurrences(of: "'", with: "'\\''")
        let shellCmd = "'\(escapedBin)' install-daemon --app '\(escapedApp)'"
        let appleScript = "do shell script \"\(shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        Task.detached(priority: .userInitiated) {
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", appleScript]
            let errPipe = Pipe()
            proc.standardOutput = Pipe()
            proc.standardError = errPipe
            do {
                try proc.run()
                proc.waitUntilExit()
                if proc.terminationStatus == 0 {
                    try? await Task.sleep(nanoseconds: 450_000_000)
                    await MainActor.run {
                        self.isInstallingDaemon = false
                        self.refreshDaemonStatusAsync()
                        self.hudController.showStatus(
                            icon: "shield.checkered",
                            title: "opd-linkd 已就绪",
                            subtitle: "断网 1 秒自动清理代理 Watchdog 已启动",
                            accent: "green"
                        )
                    }
                } else {
                    let errStr = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                    await MainActor.run {
                        self.isInstallingDaemon = false
                        self.lastError = "安装 opd-linkd 失败：\(errStr.trimmingCharacters(in: .whitespacesAndNewlines))"
                    }
                }
            } catch {
                await MainActor.run {
                    self.isInstallingDaemon = false
                    self.lastError = "无法启动提权安装：\(error.localizedDescription)"
                }
            }
        }
    }

    // MARK: - Pairing QR & SAS Verification (docs/38 §3.1)

    func regeneratePairingQR() {
        let priv = Curve25519.KeyAgreement.PrivateKey()
        let salt = OPDLinkCrypto.randomBytes(16)
        activePairingPrivKey = priv
        activePairingSalt = salt
        localServer.setActivePairingSession(privateKey: priv, salt: salt)
        if !serverListening && localServerEnabled {
            localServer.start(preferredPort: OPDLinkConstants.defaultLocalPort)
        }
        let port = serverPort > 0 ? serverPort : OPDLinkConstants.defaultLocalPort
        let ip = OPDLinkLocalServer.currentLanIPv4()
        let uri = OPDPairingURI(
            padIdHex: padIdHex,
            padPublicKey: priv.publicKey.rawRepresentation,
            salt: salt,
            tcpPort: port,
            hostHint: ip
        )
        pairingURIString = uri.encode()
        pendingPairRequest = nil
    }

    func confirmPendingPairing() {
        guard let req = pendingPairRequest else { return }
        try? keychain.saveSecret(req.masterKeyData, account: "master:\(req.id)")
        let dev = OPDPairedPhoneDevice(
            id: req.id,
            name: req.name,
            platform: req.platform,
            peerPublicKeyB64: req.peerPublicKey.opdBase64URLEncodedString(),
            sasCode: req.sasCode
        )
        pairedDevices.removeAll { $0.id == dev.id }
        pairedDevices.insert(dev, at: 0)
        persistPairedDevices()
        activeDeviceId = dev.id
        pendingPairRequest = nil
        localServer.setActivePairingSession(privateKey: nil, salt: nil)
        hudController.showStatus(
            icon: "checkmark.shield.fill",
            title: "已配对 \(dev.name)",
            subtitle: "本地 X25519 端到端加密已建立（SAS \(req.sasCode)）",
            accent: "green"
        )
    }

    func rejectPendingPairing() {
        pendingPairRequest = nil
    }

    func removePairedDevice(id: String) {
        if activeDeviceId == id && isPhoneNetworkActive {
            togglePhoneNetwork(enable: false, reason: .user)
        }
        keychain.deleteSecret(account: "master:\(id)")
        pairedDevices.removeAll { $0.id == id }
        telemetryByDevice.removeValue(forKey: id)
        persistPairedDevices()
        if activeDeviceId == id {
            activeDeviceId = pairedDevices.first?.id
        } else {
            bleClient.updatePairedDevices(pairedDevices, activeDeviceId: activeDeviceId)
        }
        onPhoneNetStateChanged?()
    }

    func rotateShortcutBearerToken() {
        let fresh = OPDLinkCrypto.generateBearerToken()
        shortcutBearerToken = fresh
        Self.saveBearerToken(fresh, keychain: keychain)
        localServer.configure(padIdHex: padIdHex, bearerToken: fresh)
    }

    // MARK: - Network Sharing Control (BLE Control + opd-linkd Orchestration)

    func togglePhoneNetwork(enable: Bool, reason: OPDStopNetReason = .user) {
        if enable {
            guard let dev = activeDevice else {
                lastError = "请先配对 Android 手机，或使用 iPhone 原生 Instant Hotspot"
                return
            }
            if stateMachine.state == .disconnected {
                // Allow direct trigger if connected over LAN/BLE or retry BLE first
                if bleConnectedDeviceId == dev.id {
                    _ = stateMachine.handle(.bleConnected)
                } else {
                    bleClient.triggerReconnectNow()
                    lastError = "正在唤醒与 \(dev.name) 的 BLE 通道，请稍候重试"
                    return
                }
            }
            let prefer = dev.preferNativeL3 ? "auto" : "local_proxy"
            let actions = stateMachine.handle(.requestStartNet(prefer: prefer))
            sessionState = stateMachine.state
            execute(actions: actions, for: dev)
        } else {
            let actions = stateMachine.handle(.requestStopNet(reason))
            sessionState = stateMachine.state
            if actions.isEmpty {
                // Even if state machine was idle, ensure daemon cleans up any stale proxy/utun
                execute(actions: [.clearDaemonNetworkAndRestoreWifi], for: activeDevice)
                sessionState = .bleIdle
            } else {
                execute(actions: actions, for: activeDevice)
            }
        }
        onPhoneNetStateChanged?()
    }

    func handleSystemWillSleep() {
        let actions = stateMachine.handle(.systemWillSleep)
        sessionState = stateMachine.state
        if !actions.isEmpty {
            execute(actions: actions, for: activeDevice)
        } else if daemonStatus.proxyActive || daemonStatus.utunActive {
            execute(actions: [.clearDaemonNetworkAndRestoreWifi], for: activeDevice)
        }
    }

    func handleKnownWifiRestored() {
        guard stateMachine.state == .netActive else { return }
        let actions = stateMachine.handle(.knownWifiRestored)
        sessionState = stateMachine.state
        execute(actions: actions, for: activeDevice)
    }

    private func execute(actions: [OPDLinkStateAction], for device: OPDPairedPhoneDevice?) {
        for act in actions {
            switch act {
            case .sendBleStartNet(let prefer, let idleSec):
                bleClient.sendControlCommand(.startNet(prefer: prefer, idleTimeoutSec: idleSec))
            case .applyDaemonNetwork(let cfg):
                let wantUtun = device?.allowUtunTunnel ?? false
                let client = daemonClient
                DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                    let joinResp = client.wifiJoin(ssid: cfg.ssid, psk: cfg.psk)
                    var finalResp = joinResp
                    if joinResp.ok && cfg.mode == .localProxy {
                        if wantUtun {
                            finalResp = client.utunStart(socksAddr: "\(cfg.gw):\(cfg.socksPort)", gw: cfg.gw)
                        } else {
                            finalResp = client.proxyApply(
                                httpHost: cfg.gw,
                                httpPort: cfg.httpPort,
                                socksHost: cfg.gw,
                                socksPort: cfg.socksPort
                            )
                        }
                    }
                    DispatchQueue.main.async { [weak self] in
                        guard let self else { return }
                        if let st = finalResp.status { self.daemonStatus = st }
                        if finalResp.ok {
                            self.lastError = nil
                            let modeLabel = cfg.mode == .nativeL3 ? "原生 L3 热点" : (wantUtun ? "透明隧道" : "本地安全代理")
                            self.hudController.showStatus(
                                icon: "antenna.radiowaves.left.and.right",
                                title: "已接入手机网络",
                                subtitle: "\(device?.name ?? cfg.ssid) · \(modeLabel)",
                                accent: "green"
                            )
                        } else {
                            self.lastError = finalResp.detail ?? finalResp.error ?? "opd-linkd 网络切换失败"
                        }
                        self.onPhoneNetStateChanged?()
                    }
                }
            case .upgradeLocalTls:
                break
            case .clearDaemonNetworkAndRestoreWifi:
                let client = daemonClient
                DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                    _ = client.utunStop()
                    _ = client.proxyClear()
                    let resp = client.wifiRestore()
                    DispatchQueue.main.async { [weak self] in
                        if let st = resp.status { self?.daemonStatus = st }
                        self?.onPhoneNetStateChanged?()
                    }
                }
            case .sendBleStopNet(let reason):
                bleClient.sendControlCommand(.stopNet(reason: reason))
                _ = stateMachine.handle(.netStopped)
                sessionState = stateMachine.state
            case .closeLocalTls:
                break
            }
        }
    }

    // MARK: - OTP, Notifications & Bidirectional Sync (PL1.2 & PL3.3)

    func ingestOtp(_ msg: OPDOtpMessage, deviceId: String? = nil) {
        guard otpDedup.accept(msg) else { return }
        activeOtp = otpDedup.activeSuggestion
        onActiveOtpSuggestionChanged?(activeOtp)
        scheduleOtpExpiryTimer()

        if autoCopyOtp && !(redactWhenLocked && isScreenLocked) {
            OPDClipboardSafetyGuard.shared.copyTemporarily(
                msg.code,
                clearAfter: TimeInterval(clipboardClearSec)
            )
        }
        if showNotificationHUD {
            hudController.showOtp(msg, autoCopied: autoCopyOtp, clearSec: clipboardClearSec)
        }

        // Also record in the in-memory ring buffer (never persisted to disk)
        let n = OPDPhoneNotification(
            key: "otp:\(msg.id)",
            app: msg.app.isEmpty ? "验证码" : msg.app,
            pkg: msg.pkg,
            title: msg.sender.isEmpty ? "手机验证码" : msg.sender,
            body: msg.preview.isEmpty ? "验证码：\(msg.code)" : msg.preview,
            ts: msg.ts,
            sensitive: false,
            has_otp: true,
            extractedCode: msg.code,
            deviceId: deviceId
        )
        notifBuffer.push(n)
        notifications = notifBuffer.items
    }

    func ingestNotification(_ notif: OPDPhoneNotification, deviceId: String? = nil) {
        if let devId = deviceId,
           let dev = pairedDevices.first(where: { $0.id == devId }),
           !notif.pkg.isEmpty,
           dev.packageDenylist.contains(notif.pkg) {
            return
        }
        notifBuffer.push(notif)
        notifications = notifBuffer.items

        if let code = notif.extractedCode, !code.isEmpty, !notif.sensitive {
            let otp = OPDOtpMessage(
                id: notif.key,
                code: code,
                sender: notif.title.isEmpty ? notif.app : notif.title,
                app: notif.app,
                pkg: notif.pkg,
                preview: notif.body,
                ts: notif.ts
            )
            ingestOtp(otp, deviceId: deviceId)
            return
        }
        if showNotificationHUD {
            hudController.showNotification(notif, redacted: redactWhenLocked && isScreenLocked)
        }
    }

    func dismissNotification(key: String, syncToPhone: Bool = true) {
        let removed = notifBuffer.dismiss(key: key)
        notifications = notifBuffer.items
        guard syncToPhone, !key.hasPrefix("otp:") else { return }
        let env = OPDCtrlEnvelope.dismissNotif(key: key)
        let targetId = removed?.deviceId ?? activeDeviceId
        if let devId = targetId, let data = try? JSONEncoder().encode(env) {
            if !localServer.sendEncryptedFrame(toDeviceId: devId, msgType: .notifDismiss, plaintext: data) {
                bleClient.sendControlCommand(env)
            }
        }
    }

    func clearAllNotifications() {
        notifBuffer.clearAll()
        notifications = []
    }

    func consumeActiveOtpSuggestion() {
        otpDedup.consumeActiveSuggestion()
        activeOtp = nil
        onActiveOtpSuggestionChanged?(nil)
        otpExpireTimer?.invalidate()
        otpExpireTimer = nil
    }

    func pushCurrentClipboardToActivePhone() {
        guard let dev = activeDevice, dev.allowClipboardSync,
              let text = NSPasteboard.general.string(forType: .string), !text.isEmpty else {
            return
        }
        let hash = OPDLinkCrypto.sha256HexPrefix(text)
        if hash == lastReceivedClipboardHash { return }
        let clip = OPDClipboardSyncPayload(
            text: String(text.prefix(4096)),
            originDeviceId: padIdHex,
            sha256Prefix: hash
        )
        if let data = try? JSONEncoder().encode(clip) {
            if !localServer.sendEncryptedFrame(toDeviceId: dev.id, msgType: .clipboard, plaintext: data) {
                bleClient.sendClipboard(clip)
            }
        }
    }

    func simulateSampleOtp(code: String = "482910", sender: String = "中国移动") {
        let msg = OPDOtpMessage(
            code: code,
            sender: sender,
            app: "信息",
            pkg: "com.android.mms",
            preview: "【\(sender)】您的验证码是 \(code)，5分钟内有效，请勿泄露给他人。"
        )
        ingestOtp(msg)
    }

    // MARK: - Private Wiring & Persistence

    private func scheduleOtpExpiryTimer() {
        otpExpireTimer?.invalidate()
        otpExpireTimer = Timer.scheduledTimer(withTimeInterval: OPDLinkConstants.defaultOtpSuggestionTTL + 1.0, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let valid = self.otpDedup.currentValidSuggestion()
                self.activeOtp = valid
                self.onActiveOtpSuggestionChanged?(valid)
            }
        }
    }

    private func wireCallbacks() {
        hudController.onTypeOtp = { [weak self] code in
            self?.onTypeOtp?(code)
            self?.consumeActiveOtpSuggestion()
        }
        hudController.onCopyOtp = { [weak self] code in
            let sec = self?.clipboardClearSec ?? Int(OPDLinkConstants.defaultClipboardClearSeconds)
            OPDClipboardSafetyGuard.shared.copyTemporarily(code, clearAfter: TimeInterval(sec))
        }
        hudController.onDismissNotif = { [weak self] key in
            if let k = key {
                self?.dismissNotification(key: k, syncToPhone: true)
            }
        }

        localServer.onListeningStateChanged = { [weak self] running, port in
            self?.serverListening = running
            if port > 0 { self?.serverPort = port }
        }
        localServer.onOtpReceived = { [weak self] otp, devId in
            self?.ingestOtp(otp, deviceId: devId)
        }
        localServer.onNotificationReceived = { [weak self] notif, devId in
            self?.ingestNotification(notif, deviceId: devId)
        }
        localServer.onNotificationDismissedFromPhone = { [weak self] key, _ in
            self?.dismissNotification(key: key, syncToPhone: false)
        }
        localServer.onClipboardReceived = { [weak self] clip, devId in
            self?.handleIncomingClipboard(clip, deviceId: devId)
        }
        localServer.onPairingRequestReceived = { [weak self] req in
            self?.pendingPairRequest = req
        }

        bleClient.onBluetoothStateChanged = { [weak self] st in
            self?.bluetoothState = st
        }
        bleClient.onConnectionChanged = { [weak self] devId, connected, peripheralUUID in
            guard let self else { return }
            self.bleConnectedDeviceId = connected ? devId : nil
            if connected, let devId, let uuid = peripheralUUID,
               let idx = self.pairedDevices.firstIndex(where: { $0.id == devId }),
               self.pairedDevices[idx].blePeripheralUUID != uuid {
                self.pairedDevices[idx].blePeripheralUUID = uuid
                self.persistPairedDevices()
            }
            let acts = self.stateMachine.handle(connected ? .bleConnected : .bleDisconnected)
            self.sessionState = self.stateMachine.state
            self.execute(actions: acts, for: self.activeDevice)
            self.onPhoneNetStateChanged?()
        }
        bleClient.onTelemetryUpdated = { [weak self] devId, tel in
            self?.telemetryByDevice[devId] = tel
            self?.onPhoneNetStateChanged?()
        }
        bleClient.onControlResponse = { [weak self] _, env in
            guard let self else { return }
            if let cfg = OPDNetReadyConfig.from(envelope: env) {
                let acts = self.stateMachine.handle(.netReady(cfg))
                self.sessionState = self.stateMachine.state
                self.execute(actions: acts, for: self.activeDevice)
            } else if env.cmd == "RSP_OK" {
                _ = self.stateMachine.handle(.netStopped)
                self.sessionState = self.stateMachine.state
            } else if let err = env.error {
                let acts = self.stateMachine.handle(.netStartFailed(err))
                self.sessionState = self.stateMachine.state
                self.lastError = err
                self.execute(actions: acts, for: self.activeDevice)
            }
            self.onPhoneNetStateChanged?()
        }
        bleClient.onOtpReceived = { [weak self] devId, otp in
            self?.ingestOtp(otp, deviceId: devId)
        }
        bleClient.onNotificationReceived = { [weak self] devId, notif in
            self?.ingestNotification(notif, deviceId: devId)
        }
        bleClient.onNotificationDismissed = { [weak self] _, key in
            self?.dismissNotification(key: key, syncToPhone: false)
        }
        bleClient.onClipboardReceived = { [weak self] devId, clip in
            self?.handleIncomingClipboard(clip, deviceId: devId)
        }
    }

    private func handleIncomingClipboard(_ clip: OPDClipboardSyncPayload, deviceId: String?) {
        if let devId = deviceId,
           let dev = pairedDevices.first(where: { $0.id == devId }),
           !dev.allowClipboardSync {
            return
        }
        if clip.originDeviceId == padIdHex { return }
        lastReceivedClipboardHash = clip.sha256Prefix
        OPDClipboardSafetyGuard.shared.copyTemporarily(clip.text, clearAfter: TimeInterval(max(clipboardClearSec, 60)))
        if showNotificationHUD {
            hudController.showStatus(
                icon: "doc.on.clipboard.fill",
                title: "已同步手机剪贴板",
                subtitle: String(clip.text.prefix(40)),
                accent: "blue",
                duration: 2.8
            )
        }
    }

    private func persistPairedDevices() {
        if let data = try? JSONEncoder().encode(pairedDevices) {
            UserDefaults.standard.set(data, forKey: Self.pairedDevicesKey)
        }
    }

    private static func loadPairedDevices() -> [OPDPairedPhoneDevice] {
        guard let data = UserDefaults.standard.data(forKey: pairedDevicesKey),
              let arr = try? JSONDecoder().decode([OPDPairedPhoneDevice].self, from: data) else {
            return []
        }
        return arr
    }

    private static func loadOrCreateBearerToken(keychain: OPDLinkKeychainStore) -> String {
        if let data = keychain.loadSecret(account: "shortcut-bearer"),
           let tok = String(data: data, encoding: .utf8), !tok.isEmpty {
            return tok
        }
        if let fb = UserDefaults.standard.string(forKey: bearerFallbackKey), !fb.isEmpty {
            return fb
        }
        let fresh = OPDLinkCrypto.generateBearerToken()
        saveBearerToken(fresh, keychain: keychain)
        return fresh
    }

    private static func saveBearerToken(_ token: String, keychain: OPDLinkKeychainStore) {
        try? keychain.saveSecret(Data(token.utf8), account: "shortcut-bearer")
        UserDefaults.standard.set(token, forKey: bearerFallbackKey)
    }
}
