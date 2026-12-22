// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLink v1 Zero-Account Local End-to-End Cryptography:
// X25519 ECDH + HKDF-SHA256 + 6-digit SAS verification + AES-256-GCM with
// 12-byte directional monotonic nonce (anti-replay) + Keychain persistence.

import CryptoKit
import Foundation
import Security

public enum OPDLinkCryptoError: Error, Equatable, LocalizedError {
    case invalidPairingURI
    case invalidPublicKey
    case invalidSalt
    case invalidSessionNonce
    case truncatedCiphertext
    case replayDetected(counter: UInt64, lastSeen: UInt64)
    case decryptionFailed
    case keychainError(OSStatus)

    public var errorDescription: String? {
        switch self {
        case .invalidPairingURI: return "配对二维码格式无效"
        case .invalidPublicKey: return "X25519 公钥长度无效"
        case .invalidSalt: return "配对盐值长度无效"
        case .invalidSessionNonce: return "会话 Nonce 长度无效"
        case .truncatedCiphertext: return "密文长度不足"
        case .replayDetected(let c, let last): return "检测到重放或乱序帧 (counter=\(c), last=\(last))"
        case .decryptionFailed: return "AES-256-GCM 认证解密失败"
        case .keychainError(let st): return "Keychain 操作失败 (OSStatus=\(st))"
        }
    }
}

// MARK: - Base64URL Helpers (RFC 4648 §5, no padding)

public extension Data {
    func opdBase64URLEncodedString() -> String {
        base64EncodedString()
            .replacingOccurrences(of: "+", with: "-")
            .replacingOccurrences(of: "/", with: "_")
            .replacingOccurrences(of: "=", with: "")
    }

    init?(opdBase64URLEncoded string: String) {
        var s = string
            .replacingOccurrences(of: "-", with: "+")
            .replacingOccurrences(of: "_", with: "/")
        let rem = s.count % 4
        if rem > 0 {
            s += String(repeating: "=", count: 4 - rem)
        }
        guard let d = Data(base64Encoded: s) else { return nil }
        self = d
    }

    func opdHexString() -> String {
        map { String(format: "%02x", $0) }.joined()
    }
}

// MARK: - Pairing QR URI (docs/38 §3.1)
// opdlink://pair?v=1&id=<6B_hex_pad_id>&pk=<base64url_32B_x25519_pub>&salt=<base64url_16B>&port=<tcp_port>

public struct OPDPairingURI: Equatable, Sendable {
    public let version: Int
    public let padIdHex: String      // 12 lowercase hex chars (6 bytes)
    public let padPublicKey: Data    // 32 bytes X25519 raw pubkey
    public let salt: Data            // 16 bytes random salt
    public let tcpPort: UInt16
    public let hostHint: String?

    public init(version: Int = Int(OPDLinkConstants.protocolVersion),
                padIdHex: String,
                padPublicKey: Data,
                salt: Data,
                tcpPort: UInt16,
                hostHint: String? = nil) {
        self.version = version
        self.padIdHex = padIdHex.lowercased()
        self.padPublicKey = padPublicKey
        self.salt = salt
        self.tcpPort = tcpPort
        self.hostHint = hostHint
    }

    public func encode() -> String {
        var s = "opdlink://pair?v=\(version)&id=\(padIdHex)&pk=\(padPublicKey.opdBase64URLEncodedString())&salt=\(salt.opdBase64URLEncodedString())&port=\(tcpPort)"
        if let h = hostHint, !h.isEmpty,
           let esc = h.addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed) {
            s += "&host=\(esc)"
        }
        return s
    }

    public static func parse(_ uriString: String) throws -> OPDPairingURI {
        guard let comp = URLComponents(string: uriString),
              comp.scheme == "opdlink",
              comp.host == "pair",
              let items = comp.queryItems else {
            throw OPDLinkCryptoError.invalidPairingURI
        }
        var map: [String: String] = [:]
        for it in items {
            if let v = it.value { map[it.name] = v }
        }
        guard let vStr = map["v"], let v = Int(vStr), v == Int(OPDLinkConstants.protocolVersion),
              let idHex = map["id"], idHex.count == 12,
              idHex.allSatisfy({ $0.isHexDigit }),
              let pkStr = map["pk"], let pk = Data(opdBase64URLEncoded: pkStr),
              let saltStr = map["salt"], let salt = Data(opdBase64URLEncoded: saltStr),
              let portStr = map["port"], let port = UInt16(portStr), port > 0 else {
            throw OPDLinkCryptoError.invalidPairingURI
        }
        guard pk.count == 32 else { throw OPDLinkCryptoError.invalidPublicKey }
        guard salt.count == 16 else { throw OPDLinkCryptoError.invalidSalt }
        return OPDPairingURI(
            version: v,
            padIdHex: idHex.lowercased(),
            padPublicKey: pk,
            salt: salt,
            tcpPort: port,
            hostHint: map["host"]
        )
    }
}

// MARK: - X25519 + HKDF-SHA256 + 6-digit SAS

public enum OPDLinkCrypto {
    public static let masterInfo = Data("OPDLink-v1-master".utf8)
    public static let padToPhoneInfo = Data("OPDLink-v1-pad-to-phone".utf8)
    public static let phoneToPadInfo = Data("OPDLink-v1-phone-to-pad".utf8)
    public static let dirPadToPhone = Data("PAD>".utf8) // 4 bytes
    public static let dirPhoneToPad = Data("PHN>".utf8) // 4 bytes

    public static func randomBytes(_ count: Int) -> Data {
        var buf = [UInt8](repeating: 0, count: count)
        _ = SecRandomCopyBytes(kSecRandomDefault, count, &buf)
        return Data(buf)
    }

    public static func generateBearerToken() -> String {
        randomBytes(32).opdBase64URLEncodedString()
    }

    /// Constant-time string comparison for Bearer Token verification.
    public static func constantTimeEqual(_ a: String, _ b: String) -> Bool {
        let da = Array(a.utf8)
        let db = Array(b.utf8)
        guard da.count == db.count else { return false }
        var diff: UInt8 = 0
        for i in 0..<da.count {
            diff |= da[i] ^ db[i]
        }
        return diff == 0
    }

    public static func sha256HexPrefix(_ text: String, bytes: Int = 8) -> String {
        let digest = SHA256.hash(data: Data(text.utf8))
        return Data(digest.prefix(bytes)).opdHexString()
    }

    public static func deriveMasterKey(privateKey: Curve25519.KeyAgreement.PrivateKey,
                                       peerPublicKeyRaw: Data,
                                       salt: Data) throws -> SymmetricKey {
        guard peerPublicKeyRaw.count == 32 else { throw OPDLinkCryptoError.invalidPublicKey }
        guard salt.count == 16 else { throw OPDLinkCryptoError.invalidSalt }
        let peerPub = try Curve25519.KeyAgreement.PublicKey(rawRepresentation: peerPublicKeyRaw)
        let shared = try privateKey.sharedSecretFromKeyAgreement(with: peerPub)
        return shared.hkdfDerivedSymmetricKey(
            using: SHA256.self,
            salt: salt,
            sharedInfo: masterInfo,
            outputByteCount: 32
        )
    }

    /// 6-digit decimal SAS from first 20 bits of SHA256(K_master || pk_pad || pk_phone) mod 1_000_000 (docs/38 §3.1).
    public static func computeSASCode(masterKey: SymmetricKey,
                                      padPublicKeyRaw: Data,
                                      phonePublicKeyRaw: Data) -> String {
        var material = Data()
        masterKey.withUnsafeBytes { material.append(contentsOf: $0) }
        material.append(padPublicKeyRaw)
        material.append(phonePublicKeyRaw)
        let digest = Array(SHA256.hash(data: material))
        let top20: UInt32 = (UInt32(digest[0]) << 12) | (UInt32(digest[1]) << 4) | (UInt32(digest[2]) >> 4)
        let code = top20 % 1_000_000
        return String(format: "%06u", code)
    }

    public static func deriveSessionKeys(masterKey: SymmetricKey,
                                         sessionNonce: Data,
                                         isPadRole: Bool) throws -> (tx: SymmetricKey, rx: SymmetricKey) {
        guard sessionNonce.count == 16 else { throw OPDLinkCryptoError.invalidSessionNonce }
        let p2ph = HKDF<SHA256>.deriveKey(
            inputKeyMaterial: masterKey,
            salt: sessionNonce,
            info: padToPhoneInfo,
            outputByteCount: 32
        )
        let ph2p = HKDF<SHA256>.deriveKey(
            inputKeyMaterial: masterKey,
            salt: sessionNonce,
            info: phoneToPadInfo,
            outputByteCount: 32
        )
        return isPadRole ? (p2ph, ph2p) : (ph2p, p2ph)
    }
}

// MARK: - AES-256-GCM Directional Anti-Replay Cipher Session
// Wire payload format: [8B counter BE][ciphertext][16B GCM tag]
// 12B Nonce = [4B direction ("PAD>" or "PHN>")][8B counter BE]

public final class OPDLinkCipherSession {
    public let isPadRole: Bool
    private let txKey: SymmetricKey
    private let rxKey: SymmetricKey
    private var txCounter: UInt64 = 0
    private var lastRxCounter: UInt64 = 0
    private let lock = NSLock()

    public init(masterKey: SymmetricKey, sessionNonce: Data, isPadRole: Bool) throws {
        self.isPadRole = isPadRole
        let keys = try OPDLinkCrypto.deriveSessionKeys(masterKey: masterKey, sessionNonce: sessionNonce, isPadRole: isPadRole)
        self.txKey = keys.tx
        self.rxKey = keys.rx
    }

    private static func makeNonce(direction4B: Data, counter: UInt64) throws -> AES.GCM.Nonce {
        var raw = Data(capacity: 12)
        raw.append(direction4B)
        var be = counter.bigEndian
        withUnsafeBytes(of: &be) { raw.append(contentsOf: $0) }
        return try AES.GCM.Nonce(data: raw)
    }

    public func encrypt(_ plaintext: Data, aad: Data = Data()) throws -> Data {
        lock.lock()
        txCounter &+= 1
        let ctr = txCounter
        lock.unlock()

        let dir = isPadRole ? OPDLinkCrypto.dirPadToPhone : OPDLinkCrypto.dirPhoneToPad
        let nonce = try Self.makeNonce(direction4B: dir, counter: ctr)
        let sealed = try AES.GCM.seal(plaintext, using: txKey, nonce: nonce, authenticating: aad)

        var wire = Data(capacity: 8 + sealed.ciphertext.count + 16)
        var be = ctr.bigEndian
        withUnsafeBytes(of: &be) { wire.append(contentsOf: $0) }
        wire.append(sealed.ciphertext)
        wire.append(sealed.tag)
        return wire
    }

    public func decrypt(_ wire: Data, aad: Data = Data()) throws -> Data {
        guard wire.count >= 8 + 16 else {
            throw OPDLinkCryptoError.truncatedCiphertext
        }
        var ctrBE: UInt64 = 0
        _ = withUnsafeMutableBytes(of: &ctrBE) { dst in
            wire.copyBytes(to: dst, from: wire.startIndex..<(wire.startIndex + 8))
        }
        let ctr = UInt64(bigEndian: ctrBE)

        lock.lock()
        let prev = lastRxCounter
        if ctr <= prev {
            lock.unlock()
            throw OPDLinkCryptoError.replayDetected(counter: ctr, lastSeen: prev)
        }
        lock.unlock()

        let ctStart = wire.startIndex + 8
        let tagStart = wire.endIndex - 16
        let ct = wire.subdata(in: ctStart..<tagStart)
        let tag = wire.subdata(in: tagStart..<wire.endIndex)
        let dir = isPadRole ? OPDLinkCrypto.dirPhoneToPad : OPDLinkCrypto.dirPadToPhone
        let nonce = try Self.makeNonce(direction4B: dir, counter: ctr)
        let box = try AES.GCM.SealedBox(nonce: nonce, ciphertext: ct, tag: tag)
        let plain: Data
        do {
            plain = try AES.GCM.open(box, using: rxKey, authenticating: aad)
        } catch {
            throw OPDLinkCryptoError.decryptionFailed
        }

        lock.lock()
        if ctr > lastRxCounter {
            lastRxCounter = ctr
        }
        lock.unlock()
        return plain
    }
}

// MARK: - Keychain Persistence (with in-memory test mode)

public final class OPDLinkKeychainStore {
    public static let serviceName = "org.unixnu.OPDLink"
    private let inMemoryOnly: Bool
    private var mem: [String: Data] = [:]
    private let lock = NSLock()

    public init(inMemoryOnly: Bool = false) {
        self.inMemoryOnly = inMemoryOnly
    }

    public func saveSecret(_ data: Data, account: String) throws {
        if inMemoryOnly {
            lock.lock(); mem[account] = data; lock.unlock()
            return
        }
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: Self.serviceName,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(query as CFDictionary)
        var add = query
        add[kSecValueData as String] = data
        add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        let st = SecItemAdd(add as CFDictionary, nil)
        if st != errSecSuccess {
            // Fallback to memory cache if headless/CI session has locked keychain
            lock.lock(); mem[account] = data; lock.unlock()
            throw OPDLinkCryptoError.keychainError(st)
        }
        lock.lock(); mem[account] = data; lock.unlock()
    }

    public func loadSecret(account: String) -> Data? {
        lock.lock()
        if let cached = mem[account] {
            lock.unlock()
            return cached
        }
        lock.unlock()
        if inMemoryOnly { return nil }

        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: Self.serviceName,
            kSecAttrAccount as String: account,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var out: AnyObject?
        let st = SecItemCopyMatching(query as CFDictionary, &out)
        if st == errSecSuccess, let d = out as? Data {
            lock.lock(); mem[account] = d; lock.unlock()
            return d
        }
        return nil
    }

    public func deleteSecret(account: String) {
        lock.lock(); mem.removeValue(forKey: account); lock.unlock()
        if inMemoryOnly { return }
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: Self.serviceName,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(query as CFDictionary)
    }
}
