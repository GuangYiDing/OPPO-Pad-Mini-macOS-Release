// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile with OPDAudioSettingsCore.swift and OPDAudioSettingsView.swift on macOS.
// Tests the actual control with synthetic NSEvents, without any daemon or audio IO.
import AppKit
import SwiftUI

@available(macOS 26.0, *)
@MainActor
final class SliderRecorder: NSObject {
    var values: [Double] = []
    @objc func change(_ sender: NSSlider) { values.append(sender.doubleValue) }
}
@main
struct AudioEQSliderAppKitTest {
    @MainActor static func main() {
        _ = NSApplication.shared
        let window = NSWindow(contentRect: NSRect(x:0,y:0,width:300,height:200),
                              styleMask:[.titled],backing:.buffered,defer:false)
        let scroll = NSScrollView(frame: NSRect(x:0,y:0,width:300,height:200))
        scroll.hasVerticalScroller = true
        let doc = NSView(frame:NSRect(x:0,y:0,width:300,height:500))
        scroll.documentView = doc
        window.contentView = scroll
        let recorder=SliderRecorder()
        let slider=OPDVerticalEQControl(value:0,minValue:-12,maxValue:12,target:recorder,
                                        action:#selector(SliderRecorder.change(_:)))
        slider.frame=NSRect(x:30,y:30,width:24,height:132)
        slider.isVertical=true
        slider.isContinuous=true
        doc.addSubview(slider)
        let initial=scroll.contentView.bounds.origin
        func event(_ type:NSEvent.EventType,_ fraction:Double)->NSEvent {
            let y=slider.isFlipped ? slider.bounds.maxY-slider.bounds.height*fraction :
                slider.bounds.minY+slider.bounds.height*fraction
            let point=slider.convert(NSPoint(x:slider.bounds.midX,y:y),to:nil)
            return NSEvent.mouseEvent(with:type,location:point,modifierFlags:[],
                timestamp:ProcessInfo.processInfo.systemUptime,windowNumber:window.windowNumber,
                context:nil,eventNumber:1,clickCount:1,pressure:1)!
        }
        slider.mouseDown(with:event(.leftMouseDown,0.25))
        slider.mouseUp(with:event(.leftMouseUp,0.25))
        precondition(slider.doubleValue < -2 && slider.doubleValue > -12)
        slider.mouseDown(with:event(.leftMouseDown,0.75))
        precondition(slider.doubleValue > 2 && slider.doubleValue < 12)
        slider.mouseDragged(with:event(.leftMouseDragged,0.5))
        slider.mouseUp(with:event(.leftMouseUp,0.5))
        precondition(abs(slider.doubleValue)<0.51)
        precondition(scroll.contentView.bounds.origin == initial)
        precondition(recorder.values.count >= 3 && recorder.values.last == slider.doubleValue)
        precondition(slider.allowedTouchTypes.contains(.direct), "slider must receive direct touch")
        precondition(slider.gestureRecognizers.contains { $0.allowedTouchTypes == [.direct] }, "dedicated touch recognizer missing")
        let finger = NSString(string: "one")
        let other = NSString(string: "two")
        func point(_ fraction: Double) -> NSPoint {
            NSPoint(x: slider.bounds.midX, y: slider.bounds.height * (slider.isFlipped ? 1-fraction : fraction))
        }
        precondition(!slider.beginFinger(finger, at: NSPoint(x: -8, y: 30)))
        precondition(slider.beginFinger(finger, at: point(0.5)))
        precondition(!slider.beginFinger(other, at: point(0.8)))
        slider.moveFinger(other, to: point(1))
        slider.endFinger(other)
        precondition(slider.doubleValue == 0 && slider.owns(finger))
        slider.moveFinger(finger, to: point(0.75))
        precondition(slider.doubleValue > 2 && slider.doubleValue < 12)
        precondition((slider.doubleValue * 2).rounded() == slider.doubleValue * 2)
        slider.moveFinger(finger, to: point(1.4))
        precondition(slider.doubleValue == 12)
        slider.moveFinger(finger, to: point(-0.4))
        precondition(slider.doubleValue == -12)
        slider.endFinger(finger)
        slider.mouseDown(with: event(.leftMouseDown,1))
        slider.mouseUp(with: event(.leftMouseUp,1))
        precondition(slider.doubleValue == -12 && !slider.owns(finger))
        precondition(slider.beginFinger(finger, at: point(0.5)))
        slider.endFinger(finger)
        precondition(slider.doubleValue == 0 && recorder.values.last == 0)
        precondition(slider.beginFinger(finger, at: point(0.95)))
        slider.cancelFinger()
        slider.endFinger(finger)
        precondition(slider.doubleValue == 0 && scroll.contentView.bounds.origin == initial)
        precondition(slider.beginFinger(finger, at: point(0.5)))
        slider.isEnabled=false
        precondition(!slider.owns(finger) && !slider.beginFinger(other, at: point(0.5)))
        slider.mouseDown(with:event(.leftMouseDown,1))
        slider.mouseUp(with:event(.leftMouseUp,1))
        precondition(abs(slider.doubleValue)<0.51)
        print("PASS: AppKit simulated direct contacts, cancellation, duplicate suppression, vertical click/drag mapping, action dispatch, scrolling and disabled control")
    }
}
