// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for OPDLink v1 (docs/38 PL1.1):
// Compiles directly against production OPDPhoneLinkCore.swift, OPDOtpExtractor.swift,
// and OPDPhoneLinkCrypto.swift (zero copied logic!).

import CryptoKit
import Foundation

private var gPassed = 0
private var gFailed = 0

private func expect(_ cond: Bool, _ msg: String) {
    if cond {
        gPassed += 1
    } else {
        gFailed += 1
        fputs("FAIL: \(msg)\n", stderr)
    }
}

private func expectEqual<T: Equatable>(_ a: T, _ b: T, _ msg: String) {
    if a == b {
        gPassed += 1
    } else {
        gFailed += 1
        fputs("FAIL: \(msg) (got=\(a), expected=\(b))\n", stderr)
    }
}

// MARK: - Suite 1: OTP Extractor (>= 36 CN/EN Positive & Negative Samples)

private func testOtpExtractor() {
    // 20 Positive samples (Chinese + English + hyphenated + alphanumeric + mixed noise)
    let positiveCases: [(text: String, title: String, code: String, sender: String?)] = [
        ("【中国移动】您的验证码是482910，5分钟内有效，请勿泄露给他人。", "", "482910", "中国移动"),
        ("【支付宝】校验码 839201，您正在进行登录操作，请勿向任何人提供。", "", "839201", "支付宝"),
        ("【微信支付】动态密码：192837，尾号6688银行卡正在验证身份。", "", "192837", "微信支付"),
        ("【招商银行】您尾号4829的信用卡消费1280.00元，本次交易验证码为654321。", "", "654321", "招商银行"),
        ("【顺丰速运】登录验证码：7391，10分钟内有效。", "", "7391", "顺丰速运"),
        ("【美团】您的短信验证码为 509283，请于3分钟内输入。", "", "509283", "美团"),
        ("【京东】验证码884210，切勿告知他人。如非本人操作请致电950618。", "", "884210", "京东"),
        ("【中国联通】尊敬的用户，您的随机码是901234，请勿转发。客服10010。", "", "901234", "中国联通"),
        ("【Steam】您的身份验证安全码是 39284712，请勿泄露。", "", "39284712", "Steam"),
        ("【OPPO账号】验证码：2026，3分钟内有效。", "", "2026", "OPPO账号"),
        ("482910 是您的登录验证码，请在300秒内完成验证。", "短信", "482910", nil),
        ("【阿里云】您的动态码为 A9K3B2，仅用于本次身份核验。", "", "A9K3B2", "阿里云"),
        ("[GitHub] Your verification code is 719402. Do not share it.", "", "719402", "GitHub"),
        ("Your Apple Account verification code is: 604-819. Do not share this code.", "Messages", "604819", nil),
        ("G-582913 is your Google verification code.", "", "582913", nil),
        ("Use 314159 as your one-time passcode to sign in to AWS.", "AWS", "314159", nil),
        ("Your login code: 9981. Valid for 10 minutes.", "Slack", "9981", nil),
        ("[OpenAI] Your ChatGPT OTP is 445566.", "", "445566", "OpenAI"),
        ("Security code 778899 for card ending 1234 purchase of $299.00.", "Bank", "778899", nil),
        ("Enter code 135790 to confirm your account. Order #88776655.", "Shop", "135790", nil),
        ("【工商银行】您正在向尾号3344账户转账5000元，验证码112233，请核实金额。", "", "112233", "工商银行"),
        ("2FA code for Cloudflare: 842190 (valid 5 min).", "", "842190", nil),
    ]

    for (idx, c) in positiveCases.enumerated() {
        let res = OPDOtpExtractor.extract(from: c.text, title: c.title)
        expect(res != nil, "pos[\(idx)] should extract OTP from: \(c.text)")
        if let res {
            expectEqual(res.code, c.code, "pos[\(idx)] code mismatch")
            if let expSender = c.sender {
                expectEqual(res.sender, expSender, "pos[\(idx)] sender mismatch")
            }
        }
    }

    // 16 Negative samples (amounts, phones, years, orders, cards, tracking, non-OTP messages)
    let negativeCases: [(text: String, title: String)] = [
        ("【招商银行】您尾号4829的银行卡于2026年12月21日消费人民币1280.00元，余额9500元。", ""),
        ("【顺丰速运】您的快递运单号 88392019 已派送，联系电话 13812345678。", ""),
        ("【淘宝】您的订单号 56789012 已发货，实付¥2999。", ""),
        ("明天下午14:30在2026会议室开会，请带上笔记本。", "微信"),
        ("Your invoice #482910 total $1299 has been paid.", "Stripe"),
        ("Package tracking 99283712 delivered at 12:45.", "UPS"),
        ("Call 10086 for customer support about your 5G plan.", "CMCC"),
        ("【中国移动】您本月流量剩余 2048 MB，话费余额 128 元。", ""),
        ("【京东】满1000减200优惠券已到账，有效期至20261231。", ""),
        ("【验证通知】您尾号8899的储蓄卡支出3500元，如有疑问致电95533。", ""),
        ("验证码已过期，请重新获取。", "系统"),
        ("验证码说明：请于2026年前完成实名认证，咨询电话10086。", ""),
        ("Your verification code failed to send. Support tel 95588.", ""),
        ("Order #123456 confirmed for $450.00 on 2026-12-21.", ""),
        ("Account ending in 4321 was charged USD 1200.", ""),
        ("Hi Bob, let's meet at room 3024 around 18:00.", ""),
    ]

    for (idx, c) in negativeCases.enumerated() {
        let res = OPDOtpExtractor.extract(from: c.text, title: c.title)
        expect(res == nil, "neg[\(idx)] should NOT extract OTP (got=\(String(describing: res?.code))) from: \(c.text)")
    }

    // Deduplicator + 60s suggestion TTL
    var dedup = OPDOtpDeduplicator(suggestionTTL: 60.0)
    let m1 = OPDOtpMessage(id: "o1", code: "482910", sender: "中国移动", ttl_s: 120)
    expect(dedup.accept(m1, now: 1000.0), "first OTP accepted")
    expect(!dedup.accept(m1, now: 1010.0), "duplicate OTP within TTL rejected")
    expectEqual(dedup.currentValidSuggestion(now: 1030.0)?.code, "482910", "active suggestion valid at +30s")
    expect(dedup.currentValidSuggestion(now: 1061.0) == nil, "active suggestion expired at +61s")
    expect(dedup.accept(m1, now: 1125.0), "same OTP accepted again after TTL")
    dedup.consumeActiveSuggestion()
    expect(dedup.currentValidSuggestion(now: 1126.0) == nil, "consumed suggestion cleared")
}

// MARK: - Suite 2: BLE 8-Byte Fragment Codec & Reassembler

private func testBleFragmentation() {
    // 1. Single-fragment round trip
    let small = Data("{\"code\":\"123456\"}".utf8)
    let pkts1 = try! OPDBleFragmentCodec.encode(msgType: .otp, msgId: 7, payload: small, maxPacketSize: 244)
    expectEqual(pkts1.count, 1, "small payload fits in 1 BLE packet")
    let re = OPDBleFragmentReassembler()
    let out1 = re.ingest(pkts1[0], now: 100.0)
    expectEqual(out1, OPDBleAssembledMessage(msgType: .otp, msgId: 7, payload: small), "single frag reassembly")

    // 2. Multi-fragment out-of-order + duplicate tolerance
    var big = Data(count: 1024)
    for i in 0..<big.count { big[i] = UInt8((i * 37 + 13) & 0xFF) }
    let pkts2 = try! OPDBleFragmentCodec.encode(msgType: .notif, msgId: 42, payload: big, maxPacketSize: 100)
    expectEqual(pkts2.count, 12, "1024B / 92B slice = 12 frags")

    // Deliver reversed + duplicate frag 3
    var assembled: OPDBleAssembledMessage? = nil
    for idx in (0..<pkts2.count).reversed() {
        let r = re.ingest(pkts2[idx], now: 200.0)
        if idx > 0 {
            expect(r == nil, "incomplete before last fragment")
        } else {
            assembled = r
        }
        if idx == 3 {
            expect(re.ingest(pkts2[3], now: 200.1) == nil, "duplicate fragment tolerated")
        }
    }
    expectEqual(assembled, OPDBleAssembledMessage(msgType: .notif, msgId: 42, payload: big), "out-of-order reassembly exact")
    expectEqual(re.activeSlotCount, 0, "slot cleaned up after completion")

    // 3. Invalid packets & stale expiry
    expect(re.ingest(Data([1, 2, 3]), now: 201.0) == nil, "truncated header rejected")
    var badVer = pkts1[0]; badVer[0] = 99
    expect(re.ingest(badVer, now: 201.0) == nil, "invalid version rejected")
    expect(re.droppedInvalidCount >= 2, "invalid drop counter incremented")

    _ = re.ingest(pkts2[0], now: 300.0)
    expectEqual(re.activeSlotCount, 1, "partial message buffered")
    re.pruneStale(now: 315.0)
    expectEqual(re.activeSlotCount, 0, "stale slot expired")
    expect(re.expiredSlotCount >= 1, "expired slot counter incremented")

    // 4. Payload > 32 fragments rejected
    let huge = Data(count: 4000)
    do {
        _ = try OPDBleFragmentCodec.encode(msgType: .notif, msgId: 9, payload: huge, maxPacketSize: 64)
        expect(false, "oversized payload should throw")
    } catch let e as OPDBleFragmentError {
        expectEqual(e, .payloadTooLarge, "oversized payload throws payloadTooLarge")
    } catch {
        expect(false, "unexpected error \(error)")
    }
}

// MARK: - Suite 3: X25519 + HKDF-SHA256 + SAS + AES-256-GCM Anti-Replay + Pairing URI

private func testCryptoAndPairing() {
    let padPriv = Curve25519.KeyAgreement.PrivateKey()
    let phonePriv = Curve25519.KeyAgreement.PrivateKey()
    let salt = OPDLinkCrypto.randomBytes(16)
    let padId = OPDLinkCrypto.randomBytes(6).opdHexString()

    // Pairing URI round-trip
    let uri = OPDPairingURI(
        padIdHex: padId,
        padPublicKey: padPriv.publicKey.rawRepresentation,
        salt: salt,
        tcpPort: 18615,
        hostHint: "192.168.1.11"
    )
    let encoded = uri.encode()
    expect(encoded.hasPrefix("opdlink://pair?v=1&id="), "pairing URI prefix matches spec")
    let parsed = try! OPDPairingURI.parse(encoded)
    expectEqual(parsed, uri, "pairing URI round-trip exact")

    // Reject malformed URI
    do {
        _ = try OPDPairingURI.parse("https://evil.example/pair?v=1")
        expect(false, "non-opdlink scheme rejected")
    } catch {
        expect(true, "non-opdlink scheme rejected")
    }

    // X25519 + HKDF-SHA256 master key symmetry
    let kPad = try! OPDLinkCrypto.deriveMasterKey(
        privateKey: padPriv,
        peerPublicKeyRaw: phonePriv.publicKey.rawRepresentation,
        salt: salt
    )
    let kPhone = try! OPDLinkCrypto.deriveMasterKey(
        privateKey: phonePriv,
        peerPublicKeyRaw: padPriv.publicKey.rawRepresentation,
        salt: salt
    )
    let sasPad = OPDLinkCrypto.computeSASCode(
        masterKey: kPad,
        padPublicKeyRaw: padPriv.publicKey.rawRepresentation,
        phonePublicKeyRaw: phonePriv.publicKey.rawRepresentation
    )
    let sasPhone = OPDLinkCrypto.computeSASCode(
        masterKey: kPhone,
        padPublicKeyRaw: padPriv.publicKey.rawRepresentation,
        phonePublicKeyRaw: phonePriv.publicKey.rawRepresentation
    )
    expectEqual(sasPad, sasPhone, "6-digit SAS matches on both ends")
    expectEqual(sasPad.count, 6, "SAS is 6 digits")
    expect(sasPad.allSatisfy(\.isNumber), "SAS is numeric")

    // AES-256-GCM directional session + anti-replay + tamper rejection
    let nonce = OPDLinkCrypto.randomBytes(16)
    let padSession = try! OPDLinkCipherSession(masterKey: kPad, sessionNonce: nonce, isPadRole: true)
    let phoneSession = try! OPDLinkCipherSession(masterKey: kPhone, sessionNonce: nonce, isPadRole: false)

    let msgA = Data("{\"cmd\":\"CMD_START_NET\",\"prefer\":\"auto\"}".utf8)
    let wireA = try! padSession.encrypt(msgA)
    let decA = try! phoneSession.decrypt(wireA)
    expectEqual(decA, msgA, "pad -> phone AES-256-GCM decrypt")

    let msgB = Data("{\"cmd\":\"RSP_NET_READY\",\"mode\":\"local_proxy\"}".utf8)
    let wireB = try! phoneSession.encrypt(msgB)
    let decB = try! padSession.decrypt(wireB)
    expectEqual(decB, msgB, "phone -> pad AES-256-GCM decrypt")

    // Replay attack must fail
    do {
        _ = try phoneSession.decrypt(wireA)
        expect(false, "replay of wireA must be rejected")
    } catch let e as OPDLinkCryptoError {
        if case .replayDetected = e {
            expect(true, "replay detected")
        } else {
            expect(false, "expected replayDetected, got \(e)")
        }
    } catch {
        expect(false, "unexpected replay error \(error)")
    }

    // Tampered ciphertext must fail GCM authentication
    var wireC = try! padSession.encrypt(Data("hello".utf8))
    wireC[wireC.count - 1] ^= 0xFF
    do {
        _ = try phoneSession.decrypt(wireC)
        expect(false, "tampered tag must fail decryption")
    } catch let e as OPDLinkCryptoError {
        expectEqual(e, .decryptionFailed, "tampered frame fails GCM auth")
    } catch {
        expect(false, "unexpected tamper error \(error)")
    }

    // Direction isolation: pad cannot decrypt its own wire frame
    let wireSelf = try! padSession.encrypt(Data("self".utf8))
    do {
        _ = try padSession.decrypt(wireSelf)
        expect(false, "directional key/nonce separation must block reflection")
    } catch {
        expect(true, "reflection attack blocked")
    }

    // Bearer token constant-time compare
    let tok = OPDLinkCrypto.generateBearerToken()
    expect(tok.count >= 40, "32B base64url token length >= 40")
    expect(OPDLinkCrypto.constantTimeEqual(tok, tok), "equal tokens match")
    expect(!OPDLinkCrypto.constantTimeEqual(tok, tok + "x"), "different length tokens rejected")
    var mutated = Array(tok)
    mutated[0] = (mutated[0] == "A") ? "B" : "A"
    expect(!OPDLinkCrypto.constantTimeEqual(tok, String(mutated)), "mutated token rejected")

    // In-memory keychain store round-trip
    let kc = OPDLinkKeychainStore(inMemoryOnly: true)
    try! kc.saveSecret(Data([1, 2, 3, 4]), account: "peer-1")
    expectEqual(kc.loadSecret(account: "peer-1"), Data([1, 2, 3, 4]), "keychain save/load")
    kc.deleteSecret(account: "peer-1")
    expect(kc.loadSecret(account: "peer-1") == nil, "keychain delete")
}

// MARK: - Suite 4: Telemetry Binary Codec, State Machine, Ring Buffer & Rate Limiter

private func testStateMachineAndUtilities() {
    // Telemetry 8-byte binary round-trip
    let tel = OPDPhoneTelemetry(
        batteryPct: 84,
        charging: true,
        netType: .cellular5G,
        signalBars: 4,
        hotspotMode: .localProxy,
        capabilities: (OPDPhoneCapabilities([.bleTelemetry, .localOnlyHotspot, .notifSync, .notifDismiss, .clipboardSync])).rawValue
    )
    let bin = tel.encodeBinary()
    expectEqual(bin.count, 8, "telemetry binary is 8 bytes")
    let decTel = OPDPhoneTelemetry.decodeBinaryOrJSON(bin)
    expectEqual(decTel, tel, "telemetry binary round-trip exact")

    // Dual-channel power-saving state machine
    var sm = OPDLinkStateMachine()
    expectEqual(sm.state, .disconnected, "starts disconnected")
    expectEqual(sm.handle(.bleConnected), [], "BLE connect -> BLE_IDLE")
    expectEqual(sm.state, .bleIdle, "state is BLE_IDLE")

    let startActs = sm.handle(.requestStartNet(prefer: "auto"))
    expectEqual(sm.state, .netStarting, "state is NET_STARTING")
    expectEqual(startActs, [.sendBleStartNet(prefer: "auto", idleTimeoutSec: 600)], "sends CMD_START_NET")

    let cfg = OPDNetReadyConfig(mode: .localProxy, ssid: "AndroidShare_1234", psk: "secretpass", gw: "192.168.43.1", socksPort: 10808, httpPort: 10809, tlsPort: 10810)
    let readyActs = sm.handle(.netReady(cfg))
    expectEqual(sm.state, .netActive, "state is NET_ACTIVE")
    expectEqual(readyActs, [.applyDaemonNetwork(cfg), .upgradeLocalTls(host: "192.168.43.1", port: 10810)], "applies daemon net + upgrades TLS")

    // Sleep auto-teardown
    let sleepActs = sm.handle(.systemWillSleep)
    expectEqual(sm.state, .netStopping, "sleep transitions to NET_STOPPING")
    expectEqual(sleepActs, [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.sleep)], "sleep clears proxy/wifi and stops phone hotspot")
    _ = sm.handle(.netStopped)
    expectEqual(sm.state, .bleIdle, "returns to BLE_IDLE after stop")

    // Unexpected BLE drop during active net triggers immediate fail-safe cleanup
    _ = sm.handle(.requestStartNet(prefer: "native_l3"))
    _ = sm.handle(.netReady(cfg))
    let dropActs = sm.handle(.bleDisconnected)
    expectEqual(sm.state, .disconnected, "BLE drop -> DISCONNECTED")
    expectEqual(dropActs, [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi], "BLE drop clears daemon proxy/wifi")

    // Known Wi-Fi restore triggers auto-stop
    _ = sm.handle(.bleConnected)
    _ = sm.handle(.requestStartNet(prefer: "auto"))
    _ = sm.handle(.netReady(cfg))
    let wifiActs = sm.handle(.knownWifiRestored)
    expectEqual(wifiActs, [.closeLocalTls, .clearDaemonNetworkAndRestoreWifi, .sendBleStopNet(.wifiRestored)], "known Wi-Fi restored stops phone hotspot")

    // Notification ring buffer (50-item cap, dedup by key, dismiss)
    var ring = OPDNotificationRingBuffer(capacity: 3)
    ring.push(OPDPhoneNotification(key: "k1", app: "微信", title: "A", body: "1"))
    ring.push(OPDPhoneNotification(key: "k2", app: "微信", title: "B", body: "2"))
    ring.push(OPDPhoneNotification(key: "k3", app: "微信", title: "C", body: "3"))
    ring.push(OPDPhoneNotification(key: "k4", app: "微信", title: "D", body: "4"))
    expectEqual(ring.items.count, 3, "ring buffer capped at capacity")
    expectEqual(ring.items.map(\.key), ["k4", "k3", "k2"], "newest first, oldest evicted")
    _ = ring.dismiss(key: "k3")
    expectEqual(ring.items.map(\.key), ["k4", "k2"], "dismiss removes key")

    // Rate limiter (10 req / 60s)
    var rl = OPDTokenBucketRateLimiter(maxRequests: 10, windowSeconds: 60.0)
    for i in 0..<10 {
        expect(rl.allow(at: 1000.0 + Double(i)), "req \(i) allowed")
    }
    expect(!rl.allow(at: 1020.0), "11th req within 60s rejected")
    expect(rl.allow(at: 1061.0), "req allowed after window slides")
}

@main
struct PhoneLinkSwiftTestMain {
    static func main() {
        testOtpExtractor()
        testBleFragmentation()
        testCryptoAndPairing()
        testStateMachineAndUtilities()
        if gFailed > 0 {
            fputs("FAIL: phone_link_swift_test (passed=\(gPassed) failed=\(gFailed))\n", stderr)
            exit(1)
        }
        print("PASS: phone_link_swift_test (4/4 suites: 38 OTP pos/neg + BLE 8B frag/OOO/TTL + X25519/HKDF/SAS/AES-GCM anti-replay + state-machine/ring/rate-limit, \(gPassed) checks 100% GREEN)")
    }
}
