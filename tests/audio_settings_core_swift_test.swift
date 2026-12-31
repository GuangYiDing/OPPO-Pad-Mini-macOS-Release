// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test for tools/tablet/OPDTouchControl/OPDAudioSettingsCore.swift.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)] \(msg)\n", stderr)
        failures += 1
    }
}

private func testSceneMapping() {
    check(OPDAudioXScene.allCases.count == 6, "expected 6 stock OplusAudioX scenes")
    check(OPDAudioXScene(wireValue: "music") == .music, "music wireValue")
    check(OPDAudioXScene(wireValue: " MOVIE \n") == .movie, "case-insensitive trimmed movie")
    check(OPDAudioXScene(wireValue: "common") == .common, "common wireValue")
    check(OPDAudioXScene(wireValue: "game1") == .game1, "game1 wireValue")
    check(OPDAudioXScene(wireValue: "game2") == .game2, "game2 wireValue")
    check(OPDAudioXScene(wireValue: "voice") == .voice, "voice wireValue")
    check(OPDAudioXScene(wireValue: "unknown") == nil, "unknown scene must fail closed")
    check(OPDAudioXScene(wireValue: "") == nil, "empty scene must fail closed")
}

private func testStatusParsing() {
    let sample = """
    alive=1
    version=0x25122401
    hw_device=OPPO Pad Mini Speakers
    io_running=1
    scene=game2
    bypass=0
    vol_lvl=4
    """
    guard let st = OPDAudioXStatus.parse(sample) else {
        check(false, "valid status sample must parse")
        return
    }
    check(st.alive == true, "alive=1")
    check(st.version == "0x25122401", "version")
    check(st.hwDevice == "OPPO Pad Mini Speakers", "hw_device")
    check(st.ioRunning == true, "io_running=1")
    check(st.scene == .game2, "scene=game2")
    check(st.bypass == false, "bypass=0")
    check(st.volLevel == 4, "vol_lvl=4")

    // Bypass ON + out-of-range vol_lvl must clamp to nil safely
    let bypassed = "alive=1\nscene=movie\nbypass=1\nvol_lvl=99\nio_running=0\n"
    let st2 = OPDAudioXStatus.parse(bypassed)
    check(st2?.bypass == true, "bypass=1")
    check(st2?.scene == .movie, "scene=movie")
    check(st2?.volLevel == nil, "invalid vol_lvl must not pass")
    check(st2?.ioRunning == false, "io_running=0")

    // Error text from opd-audiox-ctl when status file missing must return nil
    let errText = "opd-audioxd status unavailable (/tmp/opd-audiox.status not found)\n"
    check(OPDAudioXStatus.parse(errText) == nil, "error output must parse as nil")
    check(OPDAudioXStatus.parse("") == nil, "empty text must parse as nil")
}

private func testControlFileRoundTrip() {
    let serialized = OPDAudioXControlFile.serialize(scene: .movie, bypass: true)
    check(serialized == "scene=movie\nbypass=1\n", "exact opd_audiox_ctl wire format")
    let parsed = OPDAudioXControlFile.parse(serialized)
    check(parsed.scene == .movie && parsed.bypass == true, "round-trip movie/bypass=1")

    let serialized2 = OPDAudioXControlFile.serialize(scene: .voice, bypass: false)
    check(serialized2 == "scene=voice\nbypass=0\n", "exact voice/bypass=0 wire format")
    let parsed2 = OPDAudioXControlFile.parse(serialized2)
    check(parsed2.scene == .voice && parsed2.bypass == false, "round-trip voice/bypass=0")
}

private func testOutputRouteClassification() {
    check(
        OPDAudioXOutputRoute.classify(uid: OPDAudioXConstants.audioxPluginUID, name: "Any") == .audiox,
        "AudioX UID classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: nil, name: OPDAudioXConstants.audioxPluginName) == .audiox,
        "AudioX Name classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: "Speaker", name: "OPPO Pad Mini Speakers") == .rawSpeaker,
        "Raw speaker classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: "bt-1234", name: "AirPods Pro") == .other("AirPods Pro"),
        "External audio device classification"
    )
    check(
        OPDAudioXOutputRoute.classify(uid: nil, name: nil) == .unknown,
        "Unknown route when both nil"
    )
}

private func testAvailabilityAndCommandPlans() {
    let aliveStatus = OPDAudioXStatus(alive: true, scene: .music, bypass: false)
    let deadStatus = OPDAudioXStatus(alive: false, scene: .music, bypass: false)

    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: aliveStatus) == .ready, "ready when alive")
    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: deadStatus) == .daemonStopped, "stopped when dead")
    check(OPDAudioXAvailability.resolve(ctlInstalled: true, status: nil) == .daemonStopped, "stopped when ctl only")
    check(OPDAudioXAvailability.resolve(ctlInstalled: false, status: nil) == .notInstalled, "notInstalled when absent")

    // Scene switch clears bypass first (matching OplusAudioX音效切换.command)
    check(
        OPDAudioXCommandBuilder.forSceneSelection(.movie, currentBypass: true) == [["bypass", "off"], ["scene", "movie"]],
        "scene select while bypassed must unbypass first"
    )
    check(
        OPDAudioXCommandBuilder.forSceneSelection(.game1, currentBypass: false) == [["scene", "game1"]],
        "scene select while active only sends scene"
    )
    check(OPDAudioXCommandBuilder.forBypass(true) == [["bypass", "on"]], "bypass on")
    check(OPDAudioXCommandBuilder.forBypass(false) == [["bypass", "off"]], "bypass off")
    check(OPDAudioXCommandBuilder.forOutputRoute(useAudioX: true) == [["select-audiox"]], "select-audiox")
    check(OPDAudioXCommandBuilder.forOutputRoute(useAudioX: false) == [["select-raw"]], "select-raw")
}

private func testSmartPAKernelStatus() {
    let absent = OPDSmartPAKernelStatus.fromSysctl(enableValue: nil, statusText: nil)
    check(!absent.available && !absent.enabled, "absent sysctl")

    let openLoop = OPDSmartPAKernelStatus.fromSysctl(enableValue: 0, statusText: "mode=open")
    check(openLoop.available && !openLoop.enabled && openLoop.rawSummary == "mode=open", "open-loop sysctl")

    let closedLoop = OPDSmartPAKernelStatus.fromSysctl(enableValue: 1, statusText: " active=1 st=9 \n")
    check(closedLoop.available && closedLoop.enabled && closedLoop.rawSummary == "active=1 st=9", "closed-loop sysctl")
}

private func testEqualizer() {
    let config = OPDAudioEQConfig(profile: .warm, curve: .stock, gains: OPDAudioEQConfig.warmGains)
    check(OPDAudioEQConfig().command == ["tuning","native","responsive","0","0","0","0","0","0","0","-10","-6","-3"], "measured startup")
    check(config.command == ["tuning","native","responsive","0.5","2","0","-0.5","1","-3","-5.5","-8.5","-9","-8"], "legacy warm migration")
    guard let custom = config.adjusting(band: 4, gain: 2.5) else { check(false,"custom slider"); return }
    check(custom.profile == .native && custom.gains[4] == 2.5 && custom.gains[9] == -8, "adjust warm -> native preserves other bands")
    check(custom.command?.count == 13, "custom emits exactly ten bands plus command/profile/curve")
    check(custom.adjusting(band: 10,gain: 1) == nil && custom.adjusting(band: 1,gain: .nan) == nil, "invalid slider rejected")
    check(!OPDAudioEQConfig.validGains([0,1]) && !OPDAudioEQConfig.validGains(Array(repeating: 12.01,count:10)), "invalid gains rejected")
    let fields = "alive=1\neq_config_version=1\neq_profile=warm\neq_volume_curve=stock\neq_gains=0.5,2,0,-0.5,1,-3,-5.5,-8.5,-9,-8"
    check(OPDAudioXStatus.parse(fields)?.equalizer == config, "new status parses exact config")
    check(OPDAudioXStatus.parse("alive=1")?.equalizer == nil, "old daemon gracefully unsupported")
    check(OPDAudioXStatus.parse(fields.replacingOccurrences(of:"-8.5",with:"NaN"))?.equalizer == nil, "invalid status refused")
    let native = config.selecting(.native)
    check(native.profile.usesVendorDSP && native.profile.hasUserGains && native.gains == config.gains, "scene EQ preserves gains")
    check(native.adjusting(band: 5, gain: -4)?.profile == .native, "native slider retains scene mode")
    check(native.command?.count == 13 && native.command?[1] == "native", "native command")
    let nativeFields = fields.replacingOccurrences(of: "eq_profile=warm", with: "eq_profile=native").replacingOccurrences(of: "curve=stock", with: "curve=responsive") + "\neq_native_supported=1"
    check(OPDAudioXStatus.parse(nativeFields)?.equalizer == native && OPDAudioXStatus.parse(nativeFields)?.nativeEQSupported == true, "native status and capability")
    check(OPDAudioXStatus.parse(fields)?.nativeEQSupported == false, "older daemon hides unsupported mode")
    check(OPDAudioBuiltInPreset(rawValue: "ColorOS 调音校准（实测）")?.title == "ColorOS 调音校准", "old identifier resolves to new title")
    check(OPDAudioBuiltInPreset.measured.configuration == OPDAudioEQConfig(), "built-in matches startup")
    check(OPDAudioBuiltInPreset.warm.configuration == native, "warm uses vendor scene")
    for profile in OPDAudioEQProfile.allCases {
        let old = OPDAudioEQConfig(profile: profile, curve: .stock, gains: custom.gains)
        let legacy = try? JSONEncoder().encode(OPDAudioEQExport(name: "旧配置", configuration: old))
        let restored = legacy.flatMap(OPDAudioEQExport.decode)?.configuration.migrated
        check(restored?.curve == .responsive && restored?.gains == old.displayGains, "migrate legacy curve and retain edits")
        check(restored?.profile == (profile == .warm ? .native : profile), "preserve explicit mode")
    }
    let document=OPDAudioEQExport(name:"测试",configuration:custom)
    check(document.encode().flatMap(OPDAudioEQExport.decode) == document, "JSON roundtrip")
    var invalid=document;invalid.version=99
    check(invalid.encode()==nil, "unknown schema refused")
    check(OPDAudioEQExport.decode(Data(repeating:0,count:OPDAudioEQExport.maxSize+1))==nil,"oversized import rejected")
    let preset=OPDAudioEQPreset(name:"测试",gains:custom.gains)
    let edited = OPDAudioEQPreset(name: document.name, gains: OPDAudioEQConfig.flatGains)
    check(!OPDAudioEQPresetLibrary.canAppend(document, to: [edited]), "import preserves same-name edits")
    check(OPDAudioEQPresetLibrary.canAppend(document, to: []), "new imports can be saved")
    var failed = OPDAudioXStatus(alive: true, scene: .movie)
    failed.eqConfigError = true
    check(!OPDAudioXControlExpectation(scene: .movie).matches(status: failed, route: .audiox), "failed scene must not be acknowledged")
    let fallback = OPDAudioXStatus.parse("alive=1\nscene=music\neq_config_error=1\neq_scene_error=0")
    check(OPDAudioXControlExpectation(scene: .music).matches(status: fallback, route: .audiox), "stock scene despite unsupported GEQ")
    failed.sceneConfigError = true
    check(!OPDAudioXControlExpectation(scene: .movie).matches(status: failed, route: .audiox), "explicit scene failure")
    check(!OPDAudioEQPreset(name: "a" + String(repeating: "\u{301}", count: 8192), gains: custom.gains).isValid, "bound grapheme bytes")
    let data=try? JSONEncoder().encode([preset,preset,OPDAudioEQPreset(name:"",gains:custom.gains)])
    check(OPDAudioEQPresetLibrary.decode(data)==[preset],"deduplicate and discard invalid presets")
}

@main
enum AudioSettingsCoreTests {
    static func main() {
        testEqualizer()
        testSceneMapping()
        testStatusParsing()
        testControlFileRoundTrip()
        testOutputRouteClassification()
        testAvailabilityAndCommandPlans()
        testSmartPAKernelStatus()

        if failures != 0 {
            fputs("audio_settings_core_swift_test: \(failures) failure(s)\n", stderr)
            exit(1)
        }
        print("PASS: audio_settings_core_swift_test (7/7 suites: scenes + status + ctrl + routes + commands + smartpa + equalizer 100% GREEN)")
    }
}
