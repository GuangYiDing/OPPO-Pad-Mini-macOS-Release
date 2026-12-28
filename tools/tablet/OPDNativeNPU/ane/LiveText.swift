// SPDX-License-Identifier: BSD-2-Clause-Patent
// The expected text comes from the drawing instructions, never from OCR.
// The baseline target does not link the Hexagon client. The separate crop
// check explicitly uses the app's production locator before calling VisionKit.
import AppKit
import CoreML
import VisionKit

struct Fixture {
    let name: String
    let lines: [String]

    @MainActor func image() -> NSImage {
        let size = NSSize(width: 1300, height: 630)
        return NSImage(size: size, flipped: true) { rect in
            NSColor.white.setFill()
            rect.fill()
            for (i, line) in lines.enumerated() {
                (line as NSString).draw(at: NSPoint(x: 76, y: 54 + 106 * i), withAttributes: [
                    .font: NSFont.systemFont(ofSize: 54, weight: i == 0 ? .semibold : .regular),
                    .foregroundColor: NSColor.black
                ])
            }
            return true
        }
    }

    // Allow differences in line wrapping and spaces between Chinese and Latin text only.
    func matches(_ text: String) -> Bool {
        text.filter { !$0.isWhitespace } == lines.joined().filter { !$0.isWhitespace }
    }
}

let fixtures = [
    Fixture(name: "meeting", lines: ["工作会议", "Meeting Room", "星期三 上午十点", "广州图书馆", "Please bring your computer"]),
    Fixture(name: "travel", lines: ["旅行计划", "Travel Guide", "北京 上海 广州", "高铁站见", "Have a nice day"])
]

func fail(_ reason: String) -> Never {
    FileHandle.standardError.write(Data((reason + "\n").utf8))
    exit(1)
}

@MainActor func run() async throws {
    let args = CommandLine.arguments
    guard args.count == 3 else { fail("usage: opd-live-text DIRECTORY generate|ITERATIONS") }
    let dir = URL(fileURLWithPath: args[1], isDirectory: true)
    if args[2] == "generate" {
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        for fixture in fixtures {
            guard let tiff = fixture.image().tiffRepresentation,
                  let png = NSBitmapImageRep(data: tiff)?.representation(using: .png, properties: [:])
            else { fail("Fixture encoding failed") }
            try png.write(to: dir.appendingPathComponent(fixture.name + ".png"), options: .withoutOverwriting)
        }
        return
    }
    guard let count = Int(args[2]), (1...100).contains(count) else { fail("Expected 1–100 iterations") }
    _ = NSApplication.shared
    print("VisionKit supported=\(ImageAnalyzer.isSupported) CoreML devices=\(MLModel.availableComputeDevices) pid=\(getpid())")
    fflush(stdout)
    guard ImageAnalyzer.isSupported else { fail("ImageAnalyzer unavailable") }
    #if !OPD_REGION_CHECK
    let analyzer = ImageAnalyzer()
    let config = ImageAnalyzer.Configuration([.text])
    #endif
    var mismatches = 0
    for i in 1...count {
        for fixture in fixtures {
            let url = dir.appendingPathComponent(fixture.name + ".png")
            let start = DispatchTime.now().uptimeNanoseconds
            alarm(45)
            #if OPD_REGION_CHECK
            let (image, analysis) = try await analyzeRegion(url)
            print("REGION \(fixture.name) pixels=\(image.width)x\(image.height)")
            #else
            guard let image = NSImage(contentsOf: url) else { fail("Missing \(fixture.name).png") }
            let analysis = try await analyzer.analyze(image, orientation: .up, configuration: config)
            #endif
            alarm(0)
            let ms = Double(DispatchTime.now().uptimeNanoseconds - start) / 1e6
            let text = analysis.transcript
            guard analysis.hasResults(for: .text), fixture.matches(text) else {
                mismatches += 1
                print("OCR mismatch \(fixture.name) trial=\(i): \(String(reflecting: text))")
                fflush(stdout)
                continue
            }
            print("MATCH \(fixture.name) trial=\(i) ms=\(String(format: "%.2f", ms)) transcript=\(String(reflecting: text))")
            fflush(stdout)
        }
    }
    if mismatches != 0 { fail("OCR failed: \(mismatches)/\(count * fixtures.count)") }
}

@main struct LiveTextCheck {
    @MainActor static func main() {
        Task { @MainActor in
            do {
                try await run()
                exit(0)
            } catch {
                fail("VisionKit: \(error as NSError)")
            }
        }
        RunLoop.main.run()
    }
}
