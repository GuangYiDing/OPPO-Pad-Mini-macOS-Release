// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side Gate C unit tests for OPDHotspotCore: wire protocol parsing (travel router + legacy fallback),
// bilingual state/ended/tunnelState/error sentences, ZXing Wi-Fi QR escaping, IEEE 802.11 channel mapping,
// and SSID/passphrase validation.

import Foundation
import Darwin

var passed = 0
var failed = 0

func check(_ cond: Bool, _ msg: String, line: Int = #line) {
    if cond {
        passed += 1
    } else {
        failed += 1
        fputs("FAIL (line \(line)): \(msg)\n", stderr)
    }
}

@main
struct HotspotSwiftTest {
    static func runAll() {
        let tmpDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-hotspot-swift-test-\(getpid())")
        try? FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        let sharedPath = tmpDir.appendingPathComponent("language").path
        _ = sharedPath.withCString { setenv("OPD_L10N_SHARED_PATH", $0, 1) }

        let defaults = UserDefaults.standard
        let oldPref = defaults.string(forKey: OPDL10n.defaultsKey)
        defer {
            if let oldPref {
                defaults.set(oldPref, forKey: OPDL10n.defaultsKey)
            } else {
                defaults.removeObject(forKey: OPDL10n.defaultsKey)
            }
            OPDL10n.resetCacheForTesting()
            unsetenv("OPD_L10N_SHARED_PATH")
            try? FileManager.default.removeItem(at: tmpDir)
        }

        testHex()
        testQR()
        testSecretSession()
        testChannels()
        testStatusParsing()
        testSentencesBilingual()
        testMenuBarHints()
        testValidation()
    }

    static func main() {
        runAll()
        print("hotspot_swift_test: passed=\(passed) failed=\(failed)")
        if failed != 0 { exit(1) }
    }

    static func testHex() {
        check(OPDHotspotHex.encode("Hello") == "48656c6c6f", "encode ASCII")
        check(OPDHotspotHex.decode("48656c6c6f") == "Hello", "decode lowercase hex")
        check(OPDHotspotHex.decode("48656C6C6F") == "Hello", "decode uppercase hex")
        let zh = "平板热点"
        check(OPDHotspotHex.decode(OPDHotspotHex.encode(zh)) == zh, "UTF-8 round-trip")
        check(OPDHotspotHex.encode("").isEmpty, "encode empty")
        check(OPDHotspotHex.decode("").isEmpty, "decode empty")
        check(OPDHotspotHex.decode("abc").isEmpty, "decode rejects odd length")
        check(OPDHotspotHex.decode("zz").isEmpty, "decode rejects non-hex")
    }

    static func testQR() {
        // ZXing Wi-Fi QR escaping rules: \, ;, ,, :, " must be backslash-escaped.
        let special = #"a\b;c,d:e"f g"#
        let escaped = OPDHotspotQR.escape(special)
        check(escaped == #"a\\b\;c\,d\:e\"f g"#, "escapes all 5 ZXing special characters and preserves space")

        let qr = OPDHotspotQR.payload(ssid: #"OPPO;Pad:Mini"#, password: #"p\a,s"s;123"#)
        check(qr == #"WIFI:T:WPA;S:OPPO\;Pad\:Mini;P:p\\a\,s\"s\;123;;"#, "ZXing payload format")

        let utf8QR = OPDHotspotQR.payload(ssid: "我的热点 5G", password: "password123")
        check(utf8QR == "WIFI:T:WPA;S:我的热点 5G;P:password123;;", "UTF-8 SSID and spaces preserved")

        // Combining mark after a ZXing delimiter must NOT hide the delimiter inside a grapheme cluster.
        check(OPDHotspotQR.escape("A;\u{301}B") == "A\\;\u{301}B",
              "scalar-level escape catches delimiter followed by combining mark")
        check(OPDHotspotQR.payload(ssid: "A;\u{301}B", password: "pw:1") == "WIFI:T:WPA;S:A\\;\u{301}B;P:pw\\:1;;",
              "payload escapes delimiter+combining mark in SSID and colon in password")

        // Prefer daemon's `qr` hex when present.
        let daemonQR = "WIFI:T:WPA;S:FromDaemon;P:Secret123;;"
        let withDaemonQR: [String: String] = [
            "name": OPDHotspotHex.encode("Ignored"),
            "pass": OPDHotspotHex.encode("IgnoredPass"),
            "qr": OPDHotspotHex.encode(daemonQR),
        ]
        check(OPDHotspotQR.resolvedPayload(from: withDaemonQR, fallbackSSID: "Fallback") == daemonQR,
              "prefers daemon qr hex over local fallback")

        // Fallback when daemon omits `qr` (only returns `pass` + `name`).
        let passOnly: [String: String] = [
            "name": OPDHotspotHex.encode("Pad:Test"),
            "pass": OPDHotspotHex.encode("pass;word"),
        ]
        check(OPDHotspotQR.resolvedPayload(from: passOnly, fallbackSSID: "Fallback") == #"WIFI:T:WPA;S:Pad\:Test;P:pass\;word;;"#,
              "falls back to pass+name when qr is absent")

        // Fallback to status SSID when `name` is absent.
        let passWithoutName: [String: String] = ["pass": OPDHotspotHex.encode("12345678")]
        check(OPDHotspotQR.resolvedPayload(from: passWithoutName, fallbackSSID: "MyPad") == "WIFI:T:WPA;S:MyPad;P:12345678;;",
              "uses fallbackSSID when name omitted")

        // Missing or invalid pass without qr returns nil.
        check(OPDHotspotQR.resolvedPayload(from: [:], fallbackSSID: "MyPad") == nil, "nil when neither qr nor pass")
        check(OPDHotspotQR.resolvedPayload(from: ["pass": "zz"], fallbackSSID: "MyPad") == nil, "nil on invalid pass hex")
    }

    static func testSecretSession() {
        let t0: TimeInterval = 1_000.0

        // 1. In-flight QR `show` response rejected when user edits SSID/password before response arrives.
        do {
            var session = OPDHotspotSecretSession(name: "TravelPad", apStarts: 1, credGen: 2)
            check(session.beginQrFetch(hasUnsavedCredentialEdits: true) == nil, "cannot begin QR fetch with unsaved edits")
            guard let gen = session.beginQrFetch(hasUnsavedCredentialEdits: false) else {
                check(false, "beginQrFetch should succeed without unsaved edits")
                return
            }
            session.noteCredentialDraftEdited()
            let accepted = session.completeQrFetch(
                gen: gen,
                payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;",
                hasUnsavedCredentialEdits: false,
                nowUptime: t0
            )
            check(!accepted && !session.qrOpen && session.qrPayload == nil && session.nextExpiryUptime == nil,
                  "in-flight QR response rejected after noteCredentialDraftEdited")

            // Even if noteCredentialDraftEdited was not yet called, hasUnsavedCredentialEdits=true rejects completion.
            let gen2 = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            let accepted2 = session.completeQrFetch(
                gen: gen2,
                payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;",
                hasUnsavedCredentialEdits: true,
                nowUptime: t0
            )
            check(!accepted2 && !session.qrOpen && session.qrPayload == nil,
                  "in-flight QR response rejected when hasUnsavedCredentialEdits is true")
        }

        // 2. clearSensitiveDisplay() clears BOTH QR AND revealed fetched password AND rejects late in-flight callbacks,
        //    while passwordFieldAfterClear preserves edited drafts and scrubs unedited server passwords.
        do {
            var session = OPDHotspotSecretSession(name: "TravelPad", apStarts: 1, credGen: 2)
            let qrGen = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(session.completeQrFetch(gen: qrGen, payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "QR fetch completes")
            let pwGen = session.beginPasswordFetch()
            check(session.completePasswordFetch(gen: pwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == "Secret123",
                  "password fetch completes")
            check(session.qrOpen && session.qrPayload != nil && session.passwordVisible && session.fetchedPassword == "Secret123",
                  "both QR and password active before clear")

            // Start new in-flight requests, then clearSensitiveDisplay (resignActive / disappear / sheet dismiss).
            let lateQrGen = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            let latePwGen = session.beginPasswordFetch()
            session.clearSensitiveDisplay()

            check(!session.qrOpen && session.qrPayload == nil && session.qrExpiresUptime == nil, "clearSensitiveDisplay clears QR")
            check(!session.passwordVisible && session.fetchedPassword == nil && session.passwordExpiresUptime == nil,
                  "clearSensitiveDisplay clears fetched password")
            check(session.nextExpiryUptime == nil, "clearSensitiveDisplay clears nextExpiryUptime")
            check(OPDHotspotSecretSession.passwordFieldAfterClear(currentDraft: "UserTypedDraft99", isEdited: true) == "UserTypedDraft99",
                  "passwordFieldAfterClear preserves edited user draft")
            check(OPDHotspotSecretSession.passwordFieldAfterClear(currentDraft: "Secret123", isEdited: false).isEmpty,
                  "passwordFieldAfterClear scrubs unedited server password")
            check(!session.completeQrFetch(gen: lateQrGen, payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "late in-flight QR callback rejected after clearSensitiveDisplay")
            check(session.completePasswordFetch(gen: latePwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == nil,
                  "late in-flight password callback rejected after clearSensitiveDisplay")

            // In-flight password fetch also rejected if user started typing an unsaved password draft.
            let draftRaceGen = session.beginPasswordFetch()
            check(session.completePasswordFetch(gen: draftRaceGen, password: "Secret123", hasUnsavedPasswordDraft: true, nowUptime: t0) == nil,
                  "in-flight password fetch does not overwrite unsaved password draft")
        }

        // 3. Monotonic uptime independent expiry: password at t=0 -> expires t=60; QR at t=10 -> expires t=70 (never extends password!).
        do {
            var session = OPDHotspotSecretSession(name: "TravelPad", apStarts: 1)
            let pwGen = session.beginPasswordFetch()
            check(session.completePasswordFetch(gen: pwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == "Secret123",
                  "password revealed at t0")
            check(session.passwordExpiresUptime == t0 + 60.0 && session.nextExpiryUptime == t0 + 60.0,
                  "password expires at t0+60")

            let qrGen = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(session.completeQrFetch(gen: qrGen, payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0 + 10.0),
                  "QR opened at t0+10")
            check(session.passwordExpiresUptime == t0 + 60.0, "QR fetch must NOT extend passwordExpiresUptime")
            check(session.qrExpiresUptime == t0 + 70.0, "QR expires independently at t0+70")
            check(session.nextExpiryUptime == t0 + 60.0, "nextExpiryUptime picks earlier expiry (t0+60)")

            check(!session.expireIfNeeded(nowUptime: t0 + 59.9), "neither expires at t0+59.9")
            check(session.expireIfNeeded(nowUptime: t0 + 60.0), "password expires at t0+60")
            check(!session.passwordVisible && session.fetchedPassword == nil && session.passwordExpiresUptime == nil,
                  "password cleared at t0+60")
            check(session.qrOpen && session.qrPayload != nil && session.qrExpiresUptime == t0 + 70.0 && session.nextExpiryUptime == t0 + 70.0,
                  "QR remains open until t0+70 with nextExpiryUptime updated")

            check(!session.expireIfNeeded(nowUptime: t0 + 69.9), "QR still open at t0+69.9")
            check(session.expireIfNeeded(nowUptime: t0 + 70.0), "QR expires at t0+70")
            check(!session.qrOpen && session.qrPayload == nil && session.nextExpiryUptime == nil,
                  "QR cleared at t0+70")
            check(!session.expireIfNeeded(nowUptime: t0 + 120.0), "subsequent expireIfNeeded is a no-op")
        }

        // 4. QR render failure / closeQr() after password revealed at t=0 and QR requested at t=10 preserves password TTL at t=60.
        do {
            var session = OPDHotspotSecretSession(name: "TravelPad", apStarts: 1)
            let pwGen = session.beginPasswordFetch()
            check(session.completePasswordFetch(gen: pwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == "Secret123",
                  "password revealed at t0")
            let qrGen = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(session.completeQrFetch(gen: qrGen, payload: "WIFI:T:WPA;S:TravelPad;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0 + 10.0),
                  "QR opened at t0+10")
            // Simulate CIImage failure -> closeQr()
            session.closeQr()
            check(!session.qrOpen && session.qrPayload == nil && session.qrExpiresUptime == nil, "closeQr clears QR only")
            check(session.passwordVisible && session.passwordExpiresUptime == t0 + 60.0 && session.nextExpiryUptime == t0 + 60.0,
                  "closeQr preserves password expiry at t0+60")
            check(session.expireIfNeeded(nowUptime: t0 + 60.0), "password still expires cleanly at t0+60 after closeQr")
            check(!session.passwordVisible && session.fetchedPassword == nil && session.nextExpiryUptime == nil,
                  "password cleared at t0+60")
        }

        // 5. External status change (SSID change, AP restart, or credGen bump with same SSID/apStarts) invalidates BOTH QR & password.
        do {
            var session = OPDHotspotSecretSession(name: "PadA", apStarts: 3, credGen: 10)
            let qrGen1 = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(session.completeQrFetch(gen: qrGen1, payload: "WIFI:T:WPA;S:PadA;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "QR open for PadA|3|10")
            let pwGen1 = session.beginPasswordFetch()
            check(session.completePasswordFetch(gen: pwGen1, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == "Secret123",
                  "password visible for PadA|3|10")

            // Unchanged fingerprint keeps both active.
            check(!session.noteExternalStatusChange(name: "PadA", apStarts: 3, credGen: 10) && session.qrOpen && session.passwordVisible,
                  "same name, apStarts, and credGen keeps QR and password open")

            // External password change while AP is OFF: same name & same apStarts, but credGen bumped 10 -> 11!
            let lateQrGen = session.beginQrFetch(hasUnsavedCredentialEdits: false)!
            let latePwGen = session.beginPasswordFetch()
            check(session.noteExternalStatusChange(name: "PadA", apStarts: 3, credGen: 11),
                  "credGen bump invalidates active QR, password, and pending show callbacks")
            check(!session.qrOpen && session.qrPayload == nil && !session.passwordVisible && session.fetchedPassword == nil && session.nextExpiryUptime == nil,
                  "credGen bump clears both QR and revealed password")
            check(!session.completeQrFetch(gen: lateQrGen, payload: "WIFI:T:WPA;S:PadA;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "pending QR callback rejected after credGen bump")
            check(session.completePasswordFetch(gen: latePwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == nil,
                  "pending password callback rejected after credGen bump")
            check(session.lastCredentialFingerprint == "PadA|3|11", "fingerprint updated to PadA|3|11")

            // External AP restart invalidates open QR (even without credGen on older daemons).
            var legacySession = OPDHotspotSecretSession(name: "PadA", apStarts: 3)
            let genLegacy = legacySession.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(legacySession.completeQrFetch(gen: genLegacy, payload: "WIFI:T:WPA;S:PadA;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "legacy QR open")
            check(legacySession.noteExternalStatusChange(name: "PadA", apStarts: 4) && !legacySession.qrOpen,
                  "AP restart invalidates open QR on legacy daemon")

            // External SSID change while QR fetch is pending cancels in-flight fetch.
            let genSsid = legacySession.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(legacySession.noteExternalStatusChange(name: "PadB", apStarts: 4),
                  "SSID change invalidates pending QR fetch")
            check(!legacySession.completeQrFetch(gen: genSsid, payload: "WIFI:T:WPA;S:PadA;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "pending QR fetch rejected after external SSID change")
            check(legacySession.lastCredentialFingerprint == "PadB|4", "fingerprint updated to PadB|4")
        }

        // 6. Cold start (empty lastCredentialFingerprint): first noteExternalStatusChange initializes fingerprint
        //    WITHOUT cancelling an already-pending `show` request for QR or password.
        do {
            var coldQr = OPDHotspotSecretSession()
            check(coldQr.lastCredentialFingerprint.isEmpty, "cold session starts with empty fingerprint")
            let qrGen = coldQr.beginQrFetch(hasUnsavedCredentialEdits: false)!
            check(!coldQr.noteExternalStatusChange(name: "FirstPad", apStarts: 1, credGen: 1),
                  "first status initializes fingerprint without cancelling pending QR show")
            check(coldQr.lastCredentialFingerprint == "FirstPad|1|1", "cold QR fingerprint initialized")
            check(coldQr.completeQrFetch(gen: qrGen, payload: "WIFI:T:WPA;S:FirstPad;P:Secret123;;", hasUnsavedCredentialEdits: false, nowUptime: t0),
                  "pending QR show completes after initial fingerprint seed")

            var coldPw = OPDHotspotSecretSession()
            let pwGen = coldPw.beginPasswordFetch()
            check(!coldPw.noteExternalStatusChange(name: "FirstPad", apStarts: 1, credGen: 1),
                  "first status initializes fingerprint without cancelling pending password show")
            check(coldPw.completePasswordFetch(gen: pwGen, password: "Secret123", hasUnsavedPasswordDraft: false, nowUptime: t0) == "Secret123",
                  "pending password show completes after initial fingerprint seed")
            check(coldPw.noteExternalStatusChange(name: "FirstPad", apStarts: 1, credGen: 2) && !coldPw.passwordVisible,
                  "subsequent credGen change after seed invalidates revealed password")
        }
    }

    static func testChannels() {
        // 2.4 GHz
        check(OPDHotspotChannel.channelNumber(forMhz: 2412) == 1, "2412 -> ch 1")
        check(OPDHotspotChannel.channelNumber(forMhz: 2437) == 6, "2437 -> ch 6")
        check(OPDHotspotChannel.channelNumber(forMhz: 2462) == 11, "2462 -> ch 11")
        check(OPDHotspotChannel.channelNumber(forMhz: 2472) == 13, "2472 -> ch 13")
        check(OPDHotspotChannel.channelNumber(forMhz: 2484) == 14, "2484 -> ch 14")
        check(OPDHotspotChannel.channelNumber(forMhz: 2413) == nil, "2413 invalid")

        // 5 GHz UNII-1 & UNII-3
        check(OPDHotspotChannel.channelNumber(forMhz: 5180) == 36, "5180 -> ch 36")
        check(OPDHotspotChannel.channelNumber(forMhz: 5200) == 40, "5200 -> ch 40")
        check(OPDHotspotChannel.channelNumber(forMhz: 5220) == 44, "5220 -> ch 44")
        check(OPDHotspotChannel.channelNumber(forMhz: 5240) == 48, "5240 -> ch 48")
        check(OPDHotspotChannel.channelNumber(forMhz: 5745) == 149, "5745 -> ch 149")
        check(OPDHotspotChannel.channelNumber(forMhz: 5765) == 153, "5765 -> ch 153")
        check(OPDHotspotChannel.channelNumber(forMhz: 5785) == 157, "5785 -> ch 157")
        check(OPDHotspotChannel.channelNumber(forMhz: 5805) == 161, "5805 -> ch 161")
        check(OPDHotspotChannel.channelNumber(forMhz: 5825) == 165, "5825 -> ch 165")
        check(OPDHotspotChannel.channelNumber(forMhz: 0) == nil, "0 -> nil")
        check(OPDHotspotChannel.channelNumber(forMhz: 3000) == nil, "3000 -> nil")
        check(OPDHotspotChannel.channelNumber(forMhz: 5181) == nil, "5181 -> nil")

        // Ch 165 marked 20 MHz only in both languages
        check(OPDHotspotChannel.ch165.is20MHzOnly, "ch 165 is 20 MHz only")
        check(!OPDHotspotChannel.ch149.is20MHzOnly, "ch 149 is not 20 MHz only")

        OPDL10n.setLanguage(.english)
        check(OPDHotspotChannel.ch165.label.contains("20 MHz"), "EN ch 165 notes 20 MHz")
        check(OPDHotspotChannel.ch149.label.contains("Ch 149") && OPDHotspotChannel.ch149.label.contains("5745"), "EN ch 149 label")
        check(OPDHotspotChannel.auto.label.contains("Auto"), "EN auto label")

        OPDL10n.setLanguage(.chinese)
        check(OPDHotspotChannel.ch165.label.contains("20 MHz"), "ZH ch 165 notes 20 MHz")
        check(OPDHotspotChannel.ch149.label.contains("信道 149") && OPDHotspotChannel.ch149.label.contains("5745"), "ZH ch 149 label")
        check(OPDHotspotChannel.auto.label.contains("自动"), "ZH auto label")

        // Unlisted frequency still included in picker choices and formatted cleanly
        let choices = OPDHotspotChannel.choices(including: 2422)
        check(choices.contains(0) && choices.contains(5745) && choices.contains(2422), "choices includes unlisted channel")
        check(OPDHotspotChannel.label(forMhz: 2422).contains("3") && OPDHotspotChannel.label(forMhz: 2422).contains("2422"),
              "unlisted frequency formatted with channel number")
    }

    static func testStatusParsing() {
        // Full travel-router daemon response
        let full = OPDHotspotStatus([
            "ok": "1",
            "on": "1",
            "state": "up",
            "ended": "none",
            "name": OPDHotspotHex.encode("TravelPad"),
            "keep": "1",
            "idle": "30",
            "left": "-1",
            "clients": "2",
            "most": "10",
            "joined": "0",
            "mhz": "5745",
            "chan": "5745",
            "chanbad": "0",
            "uplink": "en3",
            "uplinks": "en0,en3,en4",
            "ipv6": "1",
            "ipv6pfx": "fd12:3456:789a::/64",
            "tunnel": "1",
            "tunstate": "active",
            "tunif": "utun4",
            "starts": "7",
            "cred": "12",
            "awake": "1",
        ])
        check(full.on && full.keep && !full.joined, "flags parsed")
        check(full.state == "up" && full.ended == "none" && full.name == "TravelPad", "basic fields parsed")
        check(full.idle == 30 && full.clients == 2 && full.most == 10 && full.mhz == 5745 && full.apStarts == 7 && full.credGen == 12,
              "numeric fields and credGen parsed")
        check(full.supportsTravelRouter, "supportsTravelRouter true when chan key present")
        check(full.chan == 5745 && !full.chanBad, "chan and chanbad parsed")
        check(full.uplink == "en3" && full.uplinks == ["en0", "en3", "en4"], "uplink and uplinks CSV parsed")
        check(full.ipv6 && full.ipv6Prefix == "fd12:3456:789a::/64", "ipv6 and prefix parsed")
        check(full.tunnel && full.tunnelState == "active" && full.tunnelIf == "utun4", "tunnel fields parsed")

        // "none" sentinels and chanbad=1 / ipv6=0
        let noneSentinels = OPDHotspotStatus([
            "ok": "1",
            "on": "1",
            "state": "no-uplink",
            "ended": "none",
            "name": OPDHotspotHex.encode("Pad"),
            "keep": "0",
            "idle": "10",
            "clients": "0",
            "most": "10",
            "joined": "0",
            "mhz": "0",
            "chan": "5825",
            "chanbad": "1",
            "uplink": "en5",
            "uplinks": "none",
            "ipv6": "0",
            "ipv6pfx": "none",
            "tunnel": "0",
            "tunstate": "off",
            "tunif": "none",
        ])
        check(noneSentinels.supportsTravelRouter, "supportsTravelRouter true with chan key")
        check(noneSentinels.chan == 5825 && noneSentinels.chanBad, "chanbad=1 parsed")
        check(noneSentinels.uplinks.isEmpty, "uplinks=none -> []")
        check(!noneSentinels.ipv6 && noneSentinels.ipv6Prefix == nil, "ipv6=0 and ipv6pfx=none -> nil")
        check(!noneSentinels.tunnel && noneSentinels.tunnelState == "off" && noneSentinels.tunnelIf == nil, "tunif=none -> nil")

        // Legacy daemon response (omits chan / uplink / ipv6 / tunnel keys)
        let legacy = OPDHotspotStatus([
            "ok": "1",
            "on": "1",
            "state": "up",
            "ended": "none",
            "name": OPDHotspotHex.encode("OldPad"),
            "keep": "0",
            "idle": "10",
            "clients": "1",
            "most": "8",
            "joined": "1",
            "mhz": "5180",
        ])
        check(!legacy.supportsTravelRouter, "legacy daemon sets supportsTravelRouter=false")
        check(legacy.apStarts == 0 && legacy.credGen == nil, "legacy apStarts defaults to 0 and credGen to nil")
        check(legacy.chan == 0 && !legacy.chanBad, "legacy chan defaults")
        check(legacy.uplink == "auto" && legacy.uplinks.isEmpty, "legacy uplink defaults")
        check(legacy.ipv6 && legacy.ipv6Prefix == nil, "legacy ipv6 defaults")
        check(!legacy.tunnel && legacy.tunnelState == "off" && legacy.tunnelIf == nil, "legacy tunnel defaults")
    }

    static func testSentencesBilingual() {
        let states = ["off", "starting", "stopping", "no-wifi", "not-ready", "bad-channel", "no-uplink", "up"]
        for st in states {
            var s = OPDHotspotStatus()
            s.state = st
            s.mhz = 5745
            s.clients = 1
            s.most = 10
            s.joined = true
            OPDL10n.setLanguage(.english)
            let en = s.sentence
            OPDL10n.setLanguage(.chinese)
            let zh = s.sentence
            check(!en.isEmpty && !zh.isEmpty && en != zh, "state '\(st)' has distinct EN/ZH sentences")
        }

        // Up without Wi-Fi vs with wired uplink
        var noNet = OPDHotspotStatus()
        noNet.state = "up"
        noNet.mhz = 2437
        noNet.joined = false
        OPDL10n.setLanguage(.english)
        check(noNet.sentence.contains("not connected to Wi-Fi"), "up without Wi-Fi or uplink warns user")
        noNet.supportsTravelRouter = true
        noNet.uplinks = ["en3"]
        check(!noNet.sentence.contains("not connected to Wi-Fi"), "up with wired uplink suppresses Wi-Fi warning")

        let ends = ["none", "idle", "kernel", "share", "bridge", "refused", "restarts", "stuck", "interface", "outside"]
        for e in ends {
            var s = OPDHotspotStatus()
            s.state = "off"
            s.ended = e
            OPDL10n.setLanguage(.english)
            let en = s.sentence
            OPDL10n.setLanguage(.chinese)
            let zh = s.sentence
            check(!en.isEmpty && !zh.isEmpty && en != zh, "ended '\(e)' has distinct EN/ZH sentences")
        }

        let tunnelStates = ["off", "active", "waiting", "error", "unavailable"]
        for ts in tunnelStates {
            var s = OPDHotspotStatus()
            s.tunnel = (ts != "off")
            s.tunnelState = ts
            s.tunnelIf = (ts == "active") ? "utun3" : nil
            OPDL10n.setLanguage(.english)
            let en = s.tunnelSentence
            OPDL10n.setLanguage(.chinese)
            let zh = s.tunnelSentence
            check(!en.isEmpty && !zh.isEmpty && en != zh, "tunnelState '\(ts)' has distinct EN/ZH sentences")
            if ts == "active" {
                check(en.contains("utun3") && zh.contains("utun3"), "active tunnelSentence names active interface")
                check(en.contains("Active") && zh.contains("已走隧道"), "active tunnelSentence reports active")
            }
            if ts == "waiting" {
                check(en.contains("Waiting") && zh.contains("等待"), "waiting tunnelSentence reports waiting")
            }
            if ts == "error" {
                check(en.contains("failed") && en.contains("paused"), "EN error tunnelSentence explains failure and paused forwarding")
                check(zh.contains("未生效") && zh.contains("暂停"), "ZH error tunnelSentence explains failure and paused forwarding")
                check(!en.contains("Active") && !en.contains("Waiting") && !zh.contains("已走隧道") && !zh.contains("等待"),
                      "error tunnelSentence never claims active or waiting")
            }
        }

        // PF cleanup failure while tunnel is disabled explains cleanup failure cleanly in EN & ZH
        var cleanupErr = OPDHotspotStatus()
        cleanupErr.tunnel = false
        cleanupErr.tunnelState = "error"
        OPDL10n.setLanguage(.english)
        check(cleanupErr.tunnelSentence.lowercased().contains("cleanup"), "EN disabled-tunnel error mentions cleanup")
        OPDL10n.setLanguage(.chinese)
        check(cleanupErr.tunnelSentence.contains("清理失败"), "ZH disabled-tunnel error mentions cleanup failure")

        // Active tunnel without interface name omits raw interface jargon.
        var activeNoIf = OPDHotspotStatus()
        activeNoIf.tunnel = true
        activeNoIf.tunnelState = "active"
        activeNoIf.tunnelIf = nil
        OPDL10n.setLanguage(.english)
        check(!activeNoIf.tunnelSentence.lowercased().contains("utun"), "active tunnelSentence without tunnelIf has no utun jargon")
        OPDL10n.setLanguage(.chinese)
        check(!activeNoIf.tunnelSentence.lowercased().contains("utun"), "ZH active tunnelSentence without tunnelIf has no utun jargon")

        OPDL10n.setLanguage(.english)
        let fallbackEn = OPDHotspotStatus.errorSentence("unknown_xyz")
        OPDL10n.setLanguage(.chinese)
        let fallbackZh = OPDHotspotStatus.errorSentence("unknown_xyz")
        let explicitErrors = ["missing", "silent", "rights", "name", "pass", "keep", "idle", "chan", "uplink", "ipv6", "tunnel", "leaving"]
        for err in explicitErrors {
            OPDL10n.setLanguage(.english)
            let en = OPDHotspotStatus.errorSentence(err)
            OPDL10n.setLanguage(.chinese)
            let zh = OPDHotspotStatus.errorSentence(err)
            check(!en.isEmpty && !zh.isEmpty && en != zh, "error '\(err)' has distinct EN/ZH sentences")
            check(en != fallbackEn && zh != fallbackZh, "error '\(err)' has dedicated message, not generic fallback")
        }
        for err: String? in ["request", nil] {
            OPDL10n.setLanguage(.english)
            let en = OPDHotspotStatus.errorSentence(err)
            OPDL10n.setLanguage(.chinese)
            let zh = OPDHotspotStatus.errorSentence(err)
            check(!en.isEmpty && !zh.isEmpty && en != zh, "error '\(err ?? "nil")' has distinct EN/ZH sentences")
        }
    }

    static func testMenuBarHints() {
        var s = OPDHotspotStatus()
        s.state = "up"
        s.clients = 2
        OPDL10n.setLanguage(.english)
        check(s.menuBarHint(trouble: nil) == "2 device(s)", "EN up hint")
        s.tunnel = true
        s.tunnelState = "active"
        check(s.menuBarHint(trouble: nil) == "2 device(s) · Tunnel", "EN up + Tunnel hint")
        OPDL10n.setLanguage(.chinese)
        check(s.menuBarHint(trouble: nil) == "2 台 · 隧道", "ZH up + Tunnel hint")

        s.tunnelState = "error"
        OPDL10n.setLanguage(.english)
        check(s.menuBarHint(trouble: nil)?.contains("Error") == true && s.menuBarHint(trouble: nil)?.contains("· Tunnel") != true,
              "EN tunnel error hint reports error instead of active tunnel")
        OPDL10n.setLanguage(.chinese)
        check(s.menuBarHint(trouble: nil)?.contains("出错") == true && s.menuBarHint(trouble: nil)?.contains("· 隧道") != true,
              "ZH tunnel error hint reports error instead of active tunnel")

        var waitUplink = OPDHotspotStatus()
        waitUplink.state = "no-uplink"
        OPDL10n.setLanguage(.english)
        check(waitUplink.menuBarHint(trouble: nil) == "Waiting for network", "EN no-uplink hint")
        OPDL10n.setLanguage(.chinese)
        check(waitUplink.menuBarHint(trouble: nil) == "等待网络来源", "ZH no-uplink hint")

        var waitWifi = OPDHotspotStatus()
        waitWifi.state = "bad-channel"
        OPDL10n.setLanguage(.english)
        check(waitWifi.menuBarHint(trouble: nil) == "Waiting for Wi-Fi", "EN waiting Wi-Fi hint")

        // Collapsed Advanced Network summary & alert visibility
        var adv = OPDHotspotStatus()
        check(adv.advancedSummary == nil && !adv.hasCollapsedAdvancedAlert, "default advancedSummary is nil with no alert")
        adv.chan = 5745
        adv.uplink = "en3"
        adv.ipv6 = false
        OPDL10n.setLanguage(.english)
        check(adv.advancedSummary == "5 GHz · Ch 149 · en3 · IPv4 only", "EN advancedSummary combines channel, uplink, IPv4-only")
        OPDL10n.setLanguage(.chinese)
        check(adv.advancedSummary == "5 GHz · 信道 149 · en3 · 仅 IPv4", "ZH advancedSummary combines channel, uplink, IPv4-only")
        adv.tunnel = true
        adv.tunnelState = "waiting"
        OPDL10n.setLanguage(.english)
        check(adv.advancedSummary == "5 GHz · Ch 149 · IPv4 only · Tunnel", "tunnel suppresses pinned uplink in advancedSummary")
        check(adv.hasCollapsedAdvancedAlert, "waiting tunnel triggers collapsed advanced alert")
        adv.tunnelState = "active"
        check(!adv.hasCollapsedAdvancedAlert, "active tunnel clears collapsed advanced alert")
        adv.chanBad = true
        check(adv.hasCollapsedAdvancedAlert, "chanBad triggers collapsed advanced alert")

        // PF cleanup failure after disabling tunnel (tunnel == false, tunnelState == "error") MUST surface in both collapsed UI and menu bar!
        var cleanupFail = OPDHotspotStatus()
        cleanupFail.state = "starting"
        cleanupFail.tunnel = false
        cleanupFail.tunnelState = "error"
        check(cleanupFail.hasCollapsedAdvancedAlert, "cleanup error with tunnel=false triggers collapsed advanced alert")
        OPDL10n.setLanguage(.english)
        check(cleanupFail.menuBarHint(trouble: nil)?.contains("Error") == true, "EN cleanup error surfaces in menu bar when starting")
        cleanupFail.state = "up"
        check(cleanupFail.menuBarHint(trouble: nil)?.contains("Error") == true, "EN cleanup error surfaces in menu bar when up")
        OPDL10n.setLanguage(.chinese)
        check(cleanupFail.menuBarHint(trouble: nil)?.contains("出错") == true, "ZH cleanup error surfaces in menu bar when up")
    }

    static func testValidation() {
        // Name boundaries (IEEE 802.11 SSID: 1..32 UTF-8 bytes, no control chars, not blank)
        check(OPDHotspotValidation.wrong(name: "") != nil, "empty name rejected")
        check(OPDHotspotValidation.wrong(name: "   ") != nil, "spaces-only name rejected")
        check(OPDHotspotValidation.wrong(name: "a\nb") != nil, "newline in name rejected")
        check(OPDHotspotValidation.wrong(name: "a\u{7f}b") != nil, "DEL in name rejected")
        check(OPDHotspotValidation.wrong(name: "a\u{85}b") != nil, "C1 control char in name rejected")
        check(OPDHotspotValidation.wrong(name: String(repeating: "a", count: 32)) == nil, "32 ASCII bytes accepted")
        check(OPDHotspotValidation.wrong(name: String(repeating: "a", count: 33)) != nil, "33 ASCII bytes rejected")
        check(OPDHotspotValidation.wrong(name: String(repeating: "热", count: 10)) == nil, "10 Chinese chars (30B) accepted")
        check(OPDHotspotValidation.wrong(name: String(repeating: "热", count: 11)) != nil, "11 Chinese chars (33B) rejected")

        // Passphrase boundaries (WPA2: 8..63 printable ASCII bytes 0x20..0x7E)
        check(OPDHotspotValidation.wrong(password: "1234567") != nil, "7 chars rejected")
        check(OPDHotspotValidation.wrong(password: "12345678") == nil, "8 chars accepted")
        check(OPDHotspotValidation.wrong(password: String(repeating: "~", count: 63)) == nil, "63 printable ASCII accepted")
        check(OPDHotspotValidation.wrong(password: String(repeating: "~", count: 64)) != nil, "64 chars rejected")
        check(OPDHotspotValidation.wrong(password: "12345678é") != nil, "non-ASCII rejected")
        check(OPDHotspotValidation.wrong(password: "1234567\t") != nil, "control char in pass rejected")
        check(OPDHotspotValidation.wrong(password: "p a!s#s~") == nil, "printable ASCII with space/symbols accepted")
    }
}
