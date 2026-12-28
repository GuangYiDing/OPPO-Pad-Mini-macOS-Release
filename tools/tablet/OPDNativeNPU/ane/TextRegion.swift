// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import ImageIO
import VisionKit

enum TextRegionError: LocalizedError {
    case unreadable, noText, incompatible, detector(Int32)

    var errorDescription: String? {
        switch self {
        case .unreadable: return "无法读取图片，请换一张图片。"
        case .noText: return "没有找到可选取的文字。"
        case .incompatible: return "此系统不支持实况文本。"
        case .detector(let code): return "NPU 文字定位失败（\(code)）。请检查平板的 NPU 服务。"
        }
    }
}

// Limit decode memory and apply the image's orientation before asking the DSP
// to locate text. The crop, not the original image, is passed to VisionKit.
private func locate(_ url: URL) throws -> CGImage {
    guard let source = CGImageSourceCreateWithURL(url as CFURL, nil) else { throw TextRegionError.unreadable }
    let options: [CFString: Any] = [
        kCGImageSourceCreateThumbnailFromImageAlways: true,
        kCGImageSourceCreateThumbnailWithTransform: true,
        kCGImageSourceThumbnailMaxPixelSize: 4096
    ]
    guard let image = CGImageSourceCreateThumbnailAtIndex(source, 0, options as CFDictionary),
          let rgb = CGColorSpace(name: CGColorSpace.sRGB),
          let ctx = CGContext(data: nil, width: image.width, height: image.height, bitsPerComponent: 8,
                              bytesPerRow: 0, space: rgb,
                              bitmapInfo: CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue),
          let pixels = ctx.data else { throw TextRegionError.unreadable }
    let frame = CGRect(x: 0, y: 0, width: image.width, height: image.height)
    ctx.setFillColor(gray: 1, alpha: 1)
    ctx.fill(frame)
    ctx.draw(image, in: frame)
    var box = OpdTextBox()
    let rc = withExtendedLifetime(ctx) {
        opd_detect_text(pixels.assumingMemoryBound(to: UInt8.self), UInt32(image.width), UInt32(image.height),
                        UInt32(ctx.bytesPerRow), &box)
    }
    if rc == ENOENT { throw TextRegionError.noText }
    guard rc == 0 else { throw TextRegionError.detector(rc) }
    let area = CGRect(x: Int(box.x), y: Int(box.y), width: Int(box.width), height: Int(box.height))
    guard !area.isEmpty, frame.contains(area), let region = image.cropping(to: area) else {
        throw TextRegionError.unreadable
    }
    return region
}

@MainActor
func analyzeRegion(_ url: URL) async throws -> (CGImage, ImageAnalysis) {
    guard ImageAnalyzer.isSupported else { throw TextRegionError.incompatible }
    let crop = try await Task.detached(priority: .userInitiated) { try locate(url) }.value
    let analyzer = ImageAnalyzer()
    let analysis = try await analyzer.analyze(crop, orientation: .up, configuration: .init([.text]))
    guard analysis.hasResults(for: .text), !analysis.transcript.isEmpty else { throw TextRegionError.noText }
    return (crop, analysis)
}
