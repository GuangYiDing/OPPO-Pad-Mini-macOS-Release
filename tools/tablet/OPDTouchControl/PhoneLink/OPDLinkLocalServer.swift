// SPDX-License-Identifier: BSD-2-Clause-Patent
// Local Network NWListener + Bonjour (_opdlink._tcp) server for OPDLink v1:
//   1. HTTP/1.1 endpoints (/v1/ping, /v1/otp, /v1/notif, /v1/pair/hello) with
//      Bearer Token auth + 10 req/min rate limit (Mode I-B iPhone Shortcuts + QR Pairing)
//   2. Binary framed AES-256-GCM bidirectional TCP channel (Android same-LAN / hotspot sync:
//      OTP, Notification, Notification Dismiss, Clipboard Sync)

import CryptoKit
import Darwin
import Foundation
import Network

struct OPDPendingPairRequest: Equatable, Identifiable {
    let id: String // device_id
    let name: String
    let platform: OPDPhonePlatform
    let peerPublicKey: Data
    let masterKeyData: Data
    let sasCode: String
    let receivedAt: Date
}

final class OPDLinkLocalServer {
    private let queue = DispatchQueue(label: "org.unixnu.opdlink.server", qos: .utility)
    private var listener: NWListener?
    private var rateLimiter = OPDTokenBucketRateLimiter(
        maxRequests: OPDLinkConstants.shortcutRateLimitPerMinute,
        windowSeconds: 60.0
    )

    private let lock = NSLock()
    private var activeBearerToken: String = ""
    private var padIdHex: String = ""
    private var pairingPrivateKey: Curve25519.KeyAgreement.PrivateKey?
    private var pairingSalt: Data?
    private var peerSessions: [String: (conn: NWConnection, cipher: OPDLinkCipherSession)] = [:]

    private let keychain: OPDLinkKeychainStore

    private(set) var listeningPort: UInt16 = 0
    private(set) var isRunning: Bool = false

    var onListeningStateChanged: ((Bool, UInt16) -> Void)?
    var onOtpReceived: ((OPDOtpMessage, String?) -> Void)?
    var onNotificationReceived: ((OPDPhoneNotification, String?) -> Void)?
    var onNotificationDismissedFromPhone: ((String, String?) -> Void)?
    var onClipboardReceived: ((OPDClipboardSyncPayload, String?) -> Void)?
    var onPairingRequestReceived: ((OPDPendingPairRequest) -> Void)?

    init(keychain: OPDLinkKeychainStore) {
        self.keychain = keychain
    }

    func configure(padIdHex: String, bearerToken: String) {
        lock.lock()
        self.padIdHex = padIdHex
        self.activeBearerToken = bearerToken
        lock.unlock()
    }

    func setActivePairingSession(privateKey: Curve25519.KeyAgreement.PrivateKey?, salt: Data?) {
        lock.lock()
        self.pairingPrivateKey = privateKey
        self.pairingSalt = salt
        lock.unlock()
    }

    func start(preferredPort: UInt16 = OPDLinkConstants.defaultLocalPort) {
        queue.async { [weak self] in
            self?.startLocked(preferredPort: preferredPort)
        }
    }

    func stop() {
        queue.async { [weak self] in
            guard let self else { return }
            self.listener?.cancel()
            self.listener = nil
            self.isRunning = false
            self.listeningPort = 0
            self.lock.lock()
            let conns = self.peerSessions.values.map(\.conn)
            self.peerSessions.removeAll()
            self.lock.unlock()
            for c in conns { c.cancel() }
            DispatchQueue.main.async { [weak self] in
                self?.onListeningStateChanged?(false, 0)
            }
        }
    }

    /// Send an encrypted frame to a connected Android peer over local TCP if online.
    func sendEncryptedFrame(toDeviceId deviceId: String, msgType: OPDLinkMsgType, plaintext: Data) -> Bool {
        lock.lock()
        let entry = peerSessions[deviceId]
        lock.unlock()
        guard let (conn, cipher) = entry else { return false }
        guard let enc = try? cipher.encrypt(plaintext) else { return false }
        let frame = Self.encodeBinaryFrame(msgType: msgType, payload: enc)
        conn.send(content: frame, completion: .contentProcessed { _ in })
        return true
    }

    func hasActiveTcpSession(for deviceId: String) -> Bool {
        lock.lock()
        let ok = peerSessions[deviceId] != nil
        lock.unlock()
        return ok
    }

    private func startLocked(preferredPort: UInt16) {
        if listener != nil { return }
        let params = NWParameters.tcp
        params.allowLocalEndpointReuse = true
        params.includePeerToPeer = false

        let l: NWListener
        if let port = NWEndpoint.Port(rawValue: preferredPort),
           let fixed = try? NWListener(using: params, on: port) {
            l = fixed
        } else if let any = try? NWListener(using: params) {
            l = any
        } else {
            return
        }

        l.service = NWListener.Service(name: "OPDPad-\(padIdHex.prefix(6))", type: OPDLinkConstants.bonjourServiceType)
        l.stateUpdateHandler = { [weak self] st in
            guard let self else { return }
            switch st {
            case .ready:
                let p = l.port?.rawValue ?? preferredPort
                self.isRunning = true
                self.listeningPort = p
                DispatchQueue.main.async { [weak self] in
                    self?.onListeningStateChanged?(true, p)
                }
            case .failed, .cancelled:
                self.isRunning = false
                self.listeningPort = 0
                DispatchQueue.main.async { [weak self] in
                    self?.onListeningStateChanged?(false, 0)
                }
            default:
                break
            }
        }
        l.newConnectionHandler = { [weak self] conn in
            self?.acceptConnection(conn)
        }
        listener = l
        l.start(queue: queue)
    }

    private func acceptConnection(_ conn: NWConnection) {
        conn.start(queue: queue)
        // Peek first 3 bytes so HTTP "OPTIONS" (0x4F 0x50 0x54) is never confused with
        // OPDLink binary protocol "OP\x01" (0x4F 0x50 0x01).
        conn.receive(minimumIncompleteLength: 3, maximumLength: 3) { [weak self] data, _, isComplete, err in
            guard let self, let prefix = data, prefix.count == 3, err == nil else {
                conn.cancel()
                return
            }
            if prefix[0] == 0x4F && prefix[1] == 0x50 && prefix[2] == OPDLinkConstants.protocolVersion {
                self.readBinaryLoop(conn: conn, buffer: Data(), deviceId: nil, cipher: nil, consumedPrefixBytes: 3)
            } else {
                self.readHttpRequest(conn: conn, accum: prefix)
            }
            if isComplete && prefix.isEmpty {
                conn.cancel()
            }
        }
    }

    // MARK: - HTTP/1.1 Handler (Mode I-B iPhone Shortcuts + QR Pairing)

    private func readHttpRequest(conn: NWConnection, accum: Data) {
        if accum.count > 65536 {
            sendHttp(conn: conn, status: 413, body: #"{"ok":false,"error":"payload_too_large"}"#)
            return
        }
        if let hdrEnd = accum.range(of: Data("\r\n\r\n".utf8)) {
            let hdrData = accum.subdata(in: 0..<hdrEnd.lowerBound)
            let bodySoFar = accum.subdata(in: hdrEnd.upperBound..<accum.count)
            let hdrStr = String(data: hdrData, encoding: .utf8) ?? ""
            let contentLen = Self.parseContentLength(hdrStr)
            if bodySoFar.count >= contentLen {
                let body = bodySoFar.prefix(contentLen)
                handleHttp(conn: conn, headerString: hdrStr, body: Data(body))
                return
            }
        }
        conn.receive(minimumIncompleteLength: 1, maximumLength: 8192) { [weak self] data, _, isComplete, err in
            guard let self else { return }
            if err != nil {
                conn.cancel()
                return
            }
            var next = accum
            if let data { next.append(data) }
            if isComplete && (data == nil || data!.isEmpty) {
                if let hdrEnd = next.range(of: Data("\r\n\r\n".utf8)) {
                    let hdrStr = String(data: next.subdata(in: 0..<hdrEnd.lowerBound), encoding: .utf8) ?? ""
                    let body = next.subdata(in: hdrEnd.upperBound..<next.count)
                    self.handleHttp(conn: conn, headerString: hdrStr, body: body)
                } else {
                    conn.cancel()
                }
                return
            }
            self.readHttpRequest(conn: conn, accum: next)
        }
    }

    private func handleHttp(conn: NWConnection, headerString: String, body: Data) {
        let lines = headerString.components(separatedBy: "\r\n")
        guard let reqLine = lines.first else {
            sendHttp(conn: conn, status: 400, body: #"{"ok":false,"error":"bad_request"}"#)
            return
        }
        let parts = reqLine.split(separator: " ")
        guard parts.count >= 2 else {
            sendHttp(conn: conn, status: 400, body: #"{"ok":false,"error":"bad_request"}"#)
            return
        }
        let method = String(parts[0]).uppercased()
        let path = String(parts[1]).split(separator: "?").first.map(String.init) ?? "/"

        var headers: [String: String] = [:]
        for line in lines.dropFirst() {
            if let colon = line.firstIndex(of: ":") {
                let k = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
                let v = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
                headers[k] = v
            }
        }

        // Rate limit check (10 req/min) applies to all endpoints including /v1/pair/hello
        if !rateLimiter.allow() {
            sendHttpJSON(conn: conn, status: 429, object: ["ok": false, "error": "rate_limited"])
            return
        }

        // Pairing handshake is gated by active QR pairing session + X25519 salt (no bearer token needed)
        if method == "POST" && path == "/v1/pair/hello" {
            handlePairHello(conn: conn, body: body)
            return
        }

        // Bearer token auth check
        lock.lock()
        let expectedTok = activeBearerToken
        let pid = padIdHex
        lock.unlock()

        let auth = headers["authorization"] ?? ""
        let providedTok = auth.hasPrefix("Bearer ") ? String(auth.dropFirst(7)).trimmingCharacters(in: .whitespaces) : ""
        guard !expectedTok.isEmpty, OPDLinkCrypto.constantTimeEqual(providedTok, expectedTok) else {
            sendHttpJSON(conn: conn, status: 401, object: ["ok": false, "error": "unauthorized"])
            return
        }

        if method == "GET" && path == "/v1/ping" {
            sendHttpJSON(conn: conn, status: 200, object: ["ok": true, "pad_id": pid, "version": 1])
            return
        }

        guard method == "POST" else {
            sendHttpJSON(conn: conn, status: 405, object: ["ok": false, "error": "method_not_allowed"])
            return
        }

        let jsonObj = (try? JSONSerialization.jsonObject(with: body)) as? [String: Any] ?? [:]

        if path == "/v1/otp" {
            let rawText = (jsonObj["text"] as? String) ?? (jsonObj["preview"] as? String) ?? (String(data: body, encoding: .utf8) ?? "")
            var code = (jsonObj["code"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            var sender = (jsonObj["sender"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let app = (jsonObj["app"] as? String) ?? "信息"
            if code.isEmpty {
                if let ext = OPDOtpExtractor.extract(from: rawText, title: sender) {
                    code = ext.code
                    if sender.isEmpty, let s = ext.sender { sender = s }
                }
            }
            guard !code.isEmpty else {
                sendHttpJSON(conn: conn, status: 200, object: ["ok": true, "matched": false])
                return
            }
            let msg = OPDOtpMessage(
                code: code,
                sender: sender.isEmpty ? "iPhone" : sender,
                app: app,
                pkg: "com.apple.MobileSMS",
                preview: String(rawText.prefix(160))
            )
            DispatchQueue.main.async { [weak self] in
                self?.onOtpReceived?(msg, nil)
            }
            sendHttpJSON(conn: conn, status: 200, object: ["ok": true, "matched": true, "code": code])
            return
        }

        if path == "/v1/notif" {
            let key = (jsonObj["key"] as? String) ?? UUID().uuidString
            let app = (jsonObj["app"] as? String) ?? "手机通知"
            let pkg = (jsonObj["pkg"] as? String) ?? ""
            let title = (jsonObj["title"] as? String) ?? ""
            let nbody = (jsonObj["body"] as? String) ?? ""
            let sensitive = (jsonObj["sensitive"] as? Bool) ?? false
            let ext = sensitive ? nil : OPDOtpExtractor.extract(from: nbody, title: title)
            let notif = OPDPhoneNotification(
                key: key,
                app: app,
                pkg: pkg,
                title: title,
                body: nbody,
                sensitive: sensitive,
                has_otp: ext != nil,
                extractedCode: ext?.code
            )
            DispatchQueue.main.async { [weak self] in
                self?.onNotificationReceived?(notif, nil)
            }
            sendHttpJSON(conn: conn, status: 200, object: ["ok": true, "key": key])
            return
        }

        sendHttpJSON(conn: conn, status: 404, object: ["ok": false, "error": "not_found"])
    }

    private func handlePairHello(conn: NWConnection, body: Data) {
        lock.lock()
        let priv = pairingPrivateKey
        let salt = pairingSalt
        let pid = padIdHex
        lock.unlock()

        guard let priv, let salt else {
            sendHttpJSON(conn: conn, status: 403, object: ["ok": false, "error": "pairing_not_open"])
            return
        }
        guard let obj = (try? JSONSerialization.jsonObject(with: body)) as? [String: Any],
              let devId = obj["device_id"] as? String, !devId.isEmpty,
              let name = obj["name"] as? String, !name.isEmpty,
              let pkStr = obj["pk"] as? String,
              let peerPk = Data(opdBase64URLEncoded: pkStr), peerPk.count == 32 else {
            sendHttpJSON(conn: conn, status: 400, object: ["ok": false, "error": "invalid_pair_hello"])
            return
        }
        let platStr = (obj["platform"] as? String) ?? "android"
        let platform = OPDPhonePlatform(rawValue: platStr) ?? .android

        do {
            let kMaster = try OPDLinkCrypto.deriveMasterKey(privateKey: priv, peerPublicKeyRaw: peerPk, salt: salt)
            let sas = OPDLinkCrypto.computeSASCode(
                masterKey: kMaster,
                padPublicKeyRaw: priv.publicKey.rawRepresentation,
                phonePublicKeyRaw: peerPk
            )
            var keyBytes = Data()
            kMaster.withUnsafeBytes { keyBytes.append(contentsOf: $0) }
            let req = OPDPendingPairRequest(
                id: devId,
                name: name,
                platform: platform,
                peerPublicKey: peerPk,
                masterKeyData: keyBytes,
                sasCode: sas,
                receivedAt: Date()
            )
            DispatchQueue.main.async { [weak self] in
                self?.onPairingRequestReceived?(req)
            }
            sendHttpJSON(conn: conn, status: 200, object: [
                "ok": true,
                "pad_id": pid,
                "sas": sas,
                "status": "pending_confirm",
            ])
        } catch {
            sendHttpJSON(conn: conn, status: 400, object: ["ok": false, "error": "key_agreement_failed"])
        }
    }

    private func sendHttpJSON(conn: NWConnection, status: Int, object: [String: Any]) {
        let data = (try? JSONSerialization.data(withJSONObject: object, options: [.sortedKeys])) ?? Data("{\"ok\":false}".utf8)
        let bodyStr = String(data: data, encoding: .utf8) ?? "{\"ok\":false}"
        sendHttp(conn: conn, status: status, body: bodyStr)
    }

    private func sendHttp(conn: NWConnection, status: Int, body: String) {
        let reason: String
        switch status {
        case 200: reason = "OK"
        case 400: reason = "Bad Request"
        case 401: reason = "Unauthorized"
        case 403: reason = "Forbidden"
        case 404: reason = "Not Found"
        case 405: reason = "Method Not Allowed"
        case 413: reason = "Payload Too Large"
        case 429: reason = "Too Many Requests"
        default: reason = "Error"
        }
        let bodyData = Data(body.utf8)
        let hdr = "HTTP/1.1 \(status) \(reason)\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: \(bodyData.count)\r\nConnection: close\r\n\r\n"
        var out = Data(hdr.utf8)
        out.append(bodyData)
        conn.send(content: out, completion: .contentProcessed { _ in
            conn.cancel()
        })
    }

    private static func parseContentLength(_ headerString: String) -> Int {
        for line in headerString.components(separatedBy: "\r\n") {
            let lower = line.lowercased()
            if lower.hasPrefix("content-length:") {
                let v = lower.dropFirst("content-length:".count).trimmingCharacters(in: .whitespaces)
                return max(0, min(Int(v) ?? 0, 65536))
            }
        }
        return 0
    }

    // MARK: - Binary Encrypted TCP Channel ("OP" + ver + type + u32_be len + payload)

    static func encodeBinaryFrame(msgType: OPDLinkMsgType, payload: Data) -> Data {
        var out = Data(capacity: 8 + payload.count)
        out.append(0x4F) // 'O'
        out.append(0x50) // 'P'
        out.append(OPDLinkConstants.protocolVersion)
        out.append(msgType.rawValue)
        var lenBE = UInt32(payload.count).bigEndian
        withUnsafeBytes(of: &lenBE) { out.append(contentsOf: $0) }
        out.append(payload)
        return out
    }

    private func readBinaryLoop(conn: NWConnection,
                                buffer: Data,
                                deviceId: String?,
                                cipher: OPDLinkCipherSession?,
                                consumedPrefixBytes: Int) {
        let headerNeeded = 8 - consumedPrefixBytes
        conn.receive(minimumIncompleteLength: headerNeeded, maximumLength: headerNeeded) { [weak self] hdrData, _, _, err in
            guard let self, let hdrData, hdrData.count == headerNeeded, err == nil else {
                self?.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                return
            }
            let msgTypeByte: UInt8
            let lenOff: Int
            if consumedPrefixBytes == 3 {
                // "OP" + ver(1) already validated in acceptConnection
                msgTypeByte = hdrData[0]
                lenOff = 1
            } else {
                guard hdrData[0] == 0x4F && hdrData[1] == 0x50,
                      hdrData[2] == OPDLinkConstants.protocolVersion else {
                    self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                    return
                }
                msgTypeByte = hdrData[3]
                lenOff = 4
            }
            guard let msgType = OPDLinkMsgType(rawValue: msgTypeByte) else {
                self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                return
            }
            let len = (UInt32(hdrData[lenOff]) << 24)
                | (UInt32(hdrData[lenOff + 1]) << 16)
                | (UInt32(hdrData[lenOff + 2]) << 8)
                | UInt32(hdrData[lenOff + 3])
            guard len <= 131072 else {
                self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                return
            }
            if len == 0 {
                self.readBinaryLoop(conn: conn, buffer: Data(), deviceId: deviceId, cipher: cipher, consumedPrefixBytes: 0)
                return
            }
            conn.receive(minimumIncompleteLength: Int(len), maximumLength: Int(len)) { [weak self] payload, _, _, perr in
                guard let self, let payload, payload.count == Int(len), perr == nil else {
                    self?.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                    return
                }
                if msgType == .hello {
                    guard let obj = (try? JSONSerialization.jsonObject(with: payload)) as? [String: Any],
                          let devId = obj["device_id"] as? String,
                          let nonceStr = obj["session_nonce"] as? String,
                          let nonce = Data(opdBase64URLEncoded: nonceStr),
                          let keyData = self.keychain.loadSecret(account: "master:\(devId)") else {
                        self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                        return
                    }
                    let masterKey = SymmetricKey(data: keyData)
                    guard let session = try? OPDLinkCipherSession(masterKey: masterKey, sessionNonce: nonce, isPadRole: true),
                          let ackEnc = try? session.encrypt(Data(#"{"ok":true,"role":"pad"}"#.utf8)) else {
                        self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                        return
                    }
                    self.lock.lock()
                    self.peerSessions[devId] = (conn, session)
                    self.lock.unlock()
                    conn.send(content: Self.encodeBinaryFrame(msgType: .hello, payload: ackEnc), completion: .contentProcessed { _ in })
                    self.readBinaryLoop(conn: conn, buffer: Data(), deviceId: devId, cipher: session, consumedPrefixBytes: 0)
                    return
                }

                guard let activeCipher = cipher, let devId = deviceId,
                      let plain = try? activeCipher.decrypt(payload) else {
                    self.cleanupTcpPeer(deviceId: deviceId, conn: conn)
                    return
                }
                self.dispatchEncryptedMessage(deviceId: devId, msgType: msgType, plaintext: plain)
                self.readBinaryLoop(conn: conn, buffer: Data(), deviceId: devId, cipher: activeCipher, consumedPrefixBytes: 0)
            }
        }
    }

    private func cleanupTcpPeer(deviceId: String?, conn: NWConnection) {
        if let devId = deviceId {
            lock.lock()
            if let existing = peerSessions[devId], existing.conn === conn {
                peerSessions.removeValue(forKey: devId)
            }
            lock.unlock()
        }
        conn.cancel()
    }

    private func dispatchEncryptedMessage(deviceId: String, msgType: OPDLinkMsgType, plaintext: Data) {
        let dec = JSONDecoder()
        switch msgType {
        case .otp:
            if let otp = try? dec.decode(OPDOtpMessage.self, from: plaintext) {
                DispatchQueue.main.async { [weak self] in
                    self?.onOtpReceived?(otp, deviceId)
                }
            }
        case .notif:
            if var notif = try? dec.decode(OPDPhoneNotification.self, from: plaintext) {
                notif.deviceId = deviceId
                if notif.extractedCode == nil && !notif.sensitive {
                    if let ext = OPDOtpExtractor.extract(from: notif.body, title: notif.title) {
                        notif.has_otp = true
                        notif.extractedCode = ext.code
                    }
                }
                DispatchQueue.main.async { [weak self] in
                    self?.onNotificationReceived?(notif, deviceId)
                }
            }
        case .notifDismiss:
            if let obj = (try? JSONSerialization.jsonObject(with: plaintext)) as? [String: Any],
               let k = obj["key"] as? String, !k.isEmpty {
                DispatchQueue.main.async { [weak self] in
                    self?.onNotificationDismissedFromPhone?(k, deviceId)
                }
            }
        case .clipboard:
            if let clip = try? dec.decode(OPDClipboardSyncPayload.self, from: plaintext) {
                DispatchQueue.main.async { [weak self] in
                    self?.onClipboardReceived?(clip, deviceId)
                }
            }
        default:
            break
        }
    }

    /// Best-effort local IPv4 address of en0 (for QR host hint and iPhone Shortcuts setup).
    static func currentLanIPv4() -> String? {
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifaddr) == 0, let first = ifaddr else { return nil }
        defer { freeifaddrs(ifaddr) }
        var fallback: String? = nil
        var ptr: UnsafeMutablePointer<ifaddrs>? = first
        while let cur = ptr {
            let flags = Int32(cur.pointee.ifa_flags)
            let up = (flags & IFF_UP) != 0 && (flags & IFF_RUNNING) != 0 && (flags & IFF_LOOPBACK) == 0
            if up, let sa = cur.pointee.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET) {
                var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                if getnameinfo(sa, socklen_t(sa.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                    let ip = String(cString: host)
                    let name = String(cString: cur.pointee.ifa_name)
                    if !ip.hasPrefix("169.254.") {
                        if name == "en0" { return ip }
                        if fallback == nil { fallback = ip }
                    }
                }
            }
            ptr = cur.pointee.ifa_next
        }
        return fallback
    }
}
