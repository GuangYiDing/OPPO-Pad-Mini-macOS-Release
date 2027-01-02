// SPDX-License-Identifier: BSD-2-Clause-Patent

import Foundation
#if canImport(JavaScriptCore)
import JavaScriptCore
#endif

@main
struct SafariVideoAppleEventsTest {
    static func main() {
        #if os(macOS)
        // Mix permission and player result shapes on the same queue used by the app.
        DispatchQueue.concurrentPerform(iterations: 8) { index in
            SafariVideoProbe.scriptQueue.sync {
                let expected = index.isMultiple(of: 2) ? "1" : "ok.nil"
                precondition(SafariVideoProbe.execute("return \"\(expected)\"").reply == expected)
            }
        }
        SafariVideoProbe.scriptQueue.sync {
            // Exercise the actual AppleScript result type, without opening Safari or asking for Automation.
            for (state, middle) in [("playing", TouchBarAction.pause), ("paused", .play)] {
                let payload = "0123456789abcdef0123456789abcdef.\(state).seek"
                let result = SafariVideoProbe.execute("return \"ok.\(payload)\"")
                precondition(result.error == nil)
                guard let reply = result.reply, let media = SafariVideoProbe.parse(reply: reply) else {
                    preconditionFailure("AppleScript did not deliver the video state")
                }
                let video = TouchBarVideo(payload: Substring(SafariVideoProbe.payload(for: media)))
                precondition(TouchBarScene.safari.actions(video: video) == [.back10, middle, .forward10])
            }
            precondition(SafariVideoProbe.execute("return \"ok.nil\"").reply == "ok.nil")
            precondition(SafariVideoProbe.execute("return \"none\"").reply == "none")
            precondition(SafariVideoProbe.execute("return 1").reply == "1")
            precondition(SafariVideoProbe.execute("error number -1728").error == .noDocument)
        }
        #endif

        // Fail-before-Fix lock: the payload protocol consumed by TouchBarVideo
        // must not change with the Apple Events channel rewrite.
        let playing = TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.seek")!
        precondition(playing.id == "0123456789abcdef0123456789abcdef" && !playing.paused && playing.canSeek)
        let pausedLive = TouchBarVideo(payload: "ffffffffffffffffffffffffffffffff.paused.fixed")!
        precondition(pausedLive.paused && !pausedLive.canSeek)
        precondition(TouchBarVideo(payload: "short.playing.seek") == nil)
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdeg.playing.seek") == nil)
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.stalled.seek") == nil)
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.streaming") == nil)
        precondition(TouchBarVideo(payload: "") == nil)
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing") == nil)

        // Payload round trip: Reading -> payload text -> TouchBarVideo.
        let payloadReading = SafariVideoProbe.Reading(id: "0123456789abcdef0123456789abcdef", paused: true, canSeek: true)
        let text = SafariVideoProbe.payload(for: payloadReading)
        precondition(text == "0123456789abcdef0123456789abcdef.paused.seek")
        precondition(TouchBarVideo(payload: Substring(text))?.paused == true)

        // Reply parsing: probe replies never carry page content.
        precondition(SafariVideoProbe.parse(reply: "ok.0123456789abcdef0123456789abcdef.playing.seek")?.canSeek == true)
        precondition(SafariVideoProbe.parse(reply: "ok.0123456789abcdef0123456789abcdef.paused.fixed")?.paused == true)
        precondition(SafariVideoProbe.parse(reply: "ok.nil") == nil)
        precondition(SafariVideoProbe.parse(reply: "ok.malformed.payload") == nil)
        precondition(SafariVideoProbe.parse(reply: "") == nil)
        precondition(SafariVideoProbe.parse(reply: "ok.") == nil)

        // Safari has returned both signs of error 8 for its scripting gate.
        precondition(SafariVideoProbe.classify(number: 8) == .scriptingDisabled)
        precondition(SafariVideoProbe.classify(number: -8) == .scriptingDisabled)
        precondition(SafariVideoProbe.classify(number: -1728) == .noDocument)
        precondition(SafariVideoProbe.classify(number: -2700) == .noDocument)
        precondition(SafariVideoProbe.classify(number: -1721) == .noDocument)
        // TCC denial / not-yet-granted of the Apple Events permission.
        precondition(SafariVideoProbe.classify(number: -1743) == .permissionDenied)
        precondition(SafariVideoProbe.classify(number: -1744) == .permissionDenied)
        precondition(SafariVideoProbe.classify(number: -1708) == .failed)
        precondition(SafariVideoProbe.classify(number: 0) == .failed)

        // The query script: probes only the media element, returns ok.<payload>.
        let js = SafariVideoProbe.javaScript()
        precondition(js.hasPrefix("(function() {"))
        precondition(js.contains("document.querySelectorAll('video')"))
        precondition(js.contains("v.paused ? 'paused' : 'playing'"))
        var commands = SafariVideoActions()
        commands.append(.pause, id: "video", now: 1)
        precondition(commands.next(id: "video", now: 3) == nil, "discard a tap delayed by AX focus checks")
        for action in [TouchBarAction.forward10, .forward10, .pause] { commands.append(action, id: "a", now: 1) }
        for action in [TouchBarAction.forward10, .forward10, .pause] { precondition(commands.next(id: "a", now: 2)?.action == action) }
        commands.append(.pause, id: "a", now: 1)
        precondition(commands.next(id: "b", now: 1) == nil && commands.next(id: "a", now: 1) == nil)
        commands.append(.pause, id: "a", now: 1)
        let delayed = commands.next(id: "a", now: 2.4)
        precondition(delayed?.deadline == 2.5, "dequeue must not renew a tap")
        commands.append(.back10, id: "a", now: 1)
        precondition(commands.next(id: "a", now: 3) == nil)
        commands.append(.pause, id: "a")
        commands.clear()
        precondition(commands.next(id: "a") == nil)
        #if canImport(JavaScriptCore)
        let context = JSContext()!
        context.evaluateScript("""
            var n=0, crypto={getRandomValues: a => a.fill(++n)};
            var window={innerWidth:640,innerHeight:360,getComputedStyle:()=>({visibility:'visible',opacity:'1'})};
            var ranges=[[0,5],[60,120]];
            function player(y) { return {videoWidth:640,videoHeight:360,paused:false,currentTime:80,duration:120,
              seekable:{get length(){return ranges.length},start:i=>ranges[i][0],end:i=>ranges[i][1]},
              getBoundingClientRect:()=>({left:0,right:640,top:y,bottom:y+360}),addEventListener:()=>{},
              pause:function(){this.paused=true}} }
            var v=player(0), hidden=player(500);
            function tab(){return {hasFocus:()=>true,querySelectorAll:()=>[hidden,v]}}
            var document=tab();
            """)
        let reading = SafariVideoProbe.parse(reply: context.evaluateScript(js).toString())!
        precondition(reading.canSeek)
        context.evaluateScript(SafariVideoProbe.javaScript(action: .forward10, id: reading.id, expiresAt: 1))
        precondition(context.evaluateScript("v.currentTime===80").toBool())
        context.evaluateScript(SafariVideoProbe.javaScript(action: .forward10, id: reading.id))
        precondition(context.evaluateScript("v.currentTime===90").toBool())
        context.evaluateScript("ranges=[[30,120]];v.currentTime=35")
        context.evaluateScript(SafariVideoProbe.javaScript(action: .back10, id: reading.id))
        precondition(context.evaluateScript("v.currentTime===30").toBool())
        context.evaluateScript("document=tab(); v=player(0)")
        context.evaluateScript(SafariVideoProbe.javaScript(action: .pause, id: reading.id))
        precondition(context.evaluateScript("!v.paused && !hidden.paused").toBool())
        #endif
        precondition(js.contains("'ok.'"))
        // Privacy: the probe must not touch title, URL, location or storage.
        precondition(!js.contains("document.title") && !js.contains("location") && !js.contains("URL"))
        precondition(!js.contains("localStorage") && !js.contains("sessionStorage") && !js.contains("cookie"))
        precondition(!js.contains("textContent") && !js.contains("innerHTML"))
        let request = SafariVideoRequest(now: 0)
        precondition(request.isCurrent(now: 1) && !request.isCurrent(now: 1.5))
        request.cancel()
        precondition(!request.isCurrent(now: 1))
        precondition(js.contains("new WeakMap()") && js.contains("crypto.getRandomValues"))
        precondition(js.contains("window.innerWidth") && js.contains("window.innerHeight"))
        precondition(js.contains("document.hidden"))

        // The action script: targets the probed element by id, seeks/pauses,
        // and replies with fresh state in the same round trip.
        let pause = SafariVideoProbe.javaScript(action: .pause, id: "0123456789abcdef0123456789abcdef")
        precondition(pause.contains("v.pause()"))
        precondition(pause.contains("id !== '0123456789abcdef0123456789abcdef'"))
        precondition(pause.contains("'ok.'"))
        let play = SafariVideoProbe.javaScript(action: .play, id: "0123456789abcdef0123456789abcdef")
        precondition(play.contains("v.play()"))
        let back = SafariVideoProbe.javaScript(action: .back10, id: "0123456789abcdef0123456789abcdef")
        precondition(back.contains("v.currentTime - 10"))
        precondition(back.contains("Math.max(0"))
        let forward = SafariVideoProbe.javaScript(action: .forward10, id: "0123456789abcdef0123456789abcdef")
        precondition(forward.contains("v.currentTime + 10"))
        precondition(forward.contains("Math.min("))
        precondition(forward.contains("if (!seekable) return"))
        precondition(SafariVideoProbe.javaScript(action: .pause, id: "invalid") == js)
        // Non-media actions fall back to the pure query probe.
        precondition(SafariVideoProbe.javaScript(action: .copy, id: "0123456789abcdef0123456789abcdef") == js)

        // AppleScript wrapping: never launches Safari (running + document
        // guards answer "none" first), do JavaScript only inside the tell block.
        let source = SafariVideoProbe.appleScriptSource(query: js)
        precondition(source.hasPrefix("if application \"Safari\" is not running then return \"none\""))
        precondition(source.contains("if (count of documents) is 0 then return \"none\""))
        precondition(source.contains("do JavaScript "))
        precondition(source.contains(" in front document"))
        precondition(source.hasSuffix("end tell"))
        precondition(SafariVideoProbe.appleScriptString("a\"b\\c") == "\"a\\\"b\\\\c\"")
        // The permission probe is a bare arithmetic expression.
        precondition(SafariVideoProbe.permissionJavaScript() == "1 + 0")

        print("safari_video_apple_events_swift_test PASS")
    }
}
