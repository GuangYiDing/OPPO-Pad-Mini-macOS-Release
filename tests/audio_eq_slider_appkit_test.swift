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
        slider.isEnabled=false
        slider.mouseDown(with:event(.leftMouseDown,1))
        slider.mouseUp(with:event(.leftMouseUp,1))
        precondition(abs(slider.doubleValue)<0.51)
        print("PASS: AppKit vertical click/drag mapping, action dispatch, scrolling and disabled control")
    }
}
