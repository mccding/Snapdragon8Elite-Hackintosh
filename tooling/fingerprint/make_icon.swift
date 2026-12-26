// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import CoreGraphics
import Foundation

guard CommandLine.arguments.count == 2 else {
    fputs("Usage: swift make_icon.swift <output.icns>\n", stderr)
    exit(2)
}
let outputPath = CommandLine.arguments[1]
let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("piano-fp-icon-\(ProcessInfo.processInfo.processIdentifier).iconset")
try? FileManager.default.removeItem(at: tmpDir)
try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
defer { try? FileManager.default.removeItem(at: tmpDir) }

func renderIcon(px: Int) -> Data {
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
                               bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true,
                               isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    let ctx = NSGraphicsContext(bitmapImageRep: rep)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = ctx
    let c = ctx.cgContext
    let s = CGFloat(px)
    let inset = s * 0.08
    let rect = CGRect(x: inset, y: inset, width: s - inset * 2, height: s - inset * 2)
    let corner = rect.width * 0.225

    // Apple-style squircle shadow & gradient body
    let bodyPath = CGPath(roundedRect: rect, cornerWidth: corner, cornerHeight: corner, transform: nil)
    c.saveGState()
    c.addPath(bodyPath)
    c.clip()

    let cs = CGColorSpaceCreateDeviceRGB()
    let bgColors = [
        CGColor(red: 0.11, green: 0.13, blue: 0.21, alpha: 1.0),
        CGColor(red: 0.07, green: 0.08, blue: 0.14, alpha: 1.0),
        CGColor(red: 0.16, green: 0.10, blue: 0.19, alpha: 1.0)
    ] as CFArray
    let grad = CGGradient(colorsSpace: cs, colors: bgColors, locations: [0.0, 0.55, 1.0])!
    c.drawLinearGradient(grad, start: CGPoint(x: rect.minX, y: rect.maxY),
                         end: CGPoint(x: rect.maxX, y: rect.minY), options: [])

    // Subtle radial rose-coral glow behind the fingerprint ridges
    let glowColors = [
        CGColor(red: 1.0, green: 0.24, blue: 0.42, alpha: 0.34),
        CGColor(red: 1.0, green: 0.24, blue: 0.42, alpha: 0.0)
    ] as CFArray
    let glow = CGGradient(colorsSpace: cs, colors: glowColors, locations: [0.0, 1.0])!
    let center = CGPoint(x: s * 0.5, y: s * 0.5)
    c.drawRadialGradient(glow, startCenter: center, startRadius: 0,
                         endCenter: center, endRadius: rect.width * 0.48, options: [])

    // Concentric Touch ID fingerprint ridges
    struct Arc { let rx: CGFloat; let ry: CGFloat; let a0: CGFloat; let a1: CGFloat }
    let arcs: [Arc] = [
        Arc(rx: 0.065, ry: 0.095, a0: -2.45, a1:  0.65),
        Arc(rx: 0.065, ry: 0.095, a0:  1.15, a1:  2.75),
        Arc(rx: 0.125, ry: 0.165, a0: -2.85, a1:  0.30),
        Arc(rx: 0.125, ry: 0.165, a0:  0.80, a1:  2.65),
        Arc(rx: 0.185, ry: 0.235, a0: -2.95, a1: -0.05),
        Arc(rx: 0.185, ry: 0.235, a0:  0.45, a1:  2.45),
        Arc(rx: 0.245, ry: 0.300, a0: -2.70, a1: -0.35),
        Arc(rx: 0.245, ry: 0.300, a0:  0.22, a1:  2.12),
        Arc(rx: 0.305, ry: 0.355, a0: -2.40, a1: -0.68),
        Arc(rx: 0.305, ry: 0.355, a0:  0.55, a1:  1.88),
    ]

    let ridgePath = CGMutablePath()
    ridgePath.move(to: CGPoint(x: center.x, y: center.y + rect.height * 0.045))
    ridgePath.addCurve(to: CGPoint(x: center.x, y: center.y - rect.height * 0.075),
                       control1: CGPoint(x: center.x + rect.width * 0.036, y: center.y + rect.height * 0.035),
                       control2: CGPoint(x: center.x + rect.width * 0.024, y: center.y - rect.height * 0.050))
    for arc in arcs {
        let steps = 36
        for i in 0...steps {
            let t = arc.a0 + (arc.a1 - arc.a0) * CGFloat(i) / CGFloat(steps)
            let x = center.x + cos(t) * rect.width * arc.rx
            let y = center.y + sin(t) * rect.height * arc.ry - rect.height * 0.015
            if i == 0 { ridgePath.move(to: CGPoint(x: x, y: y)) }
            else { ridgePath.addLine(to: CGPoint(x: x, y: y)) }
        }
    }

    let strokePath = ridgePath.copy(strokingWithWidth: max(1.2, rect.width * 0.034),
                                    lineCap: .round, lineJoin: .round, miterLimit: 4)
    c.saveGState()
    c.setShadow(offset: .zero, blur: rect.width * 0.04,
                color: CGColor(red: 1.0, green: 0.26, blue: 0.44, alpha: 0.65))
    c.addPath(strokePath)
    c.clip()
    let ridgeGrad = CGGradient(colorsSpace: cs, colors: [
        CGColor(red: 1.0, green: 0.42, blue: 0.54, alpha: 1.0),
        CGColor(red: 1.0, green: 0.22, blue: 0.38, alpha: 1.0),
        CGColor(red: 1.0, green: 0.48, blue: 0.24, alpha: 1.0)
    ] as CFArray, locations: [0.0, 0.55, 1.0])!
    c.drawLinearGradient(ridgeGrad, start: CGPoint(x: rect.minX, y: rect.maxY),
                         end: CGPoint(x: rect.maxX, y: rect.minY), options: [])
    c.restoreGState()
    c.restoreGState()

    // Crisp top specular rim
    c.saveGState()
    c.addPath(bodyPath)
    c.setStrokeColor(CGColor(red: 1, green: 1, blue: 1, alpha: 0.18))
    c.setLineWidth(max(1.0, s * 0.012))
    c.strokePath()
    c.restoreGState()

    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

let sizes: [(String, Int)] = [
    ("icon_16x16.png", 16), ("icon_16x16@2x.png", 32),
    ("icon_32x32.png", 32), ("icon_32x32@2x.png", 64),
    ("icon_128x128.png", 128), ("icon_128x128@2x.png", 256),
    ("icon_256x256.png", 256), ("icon_256x256@2x.png", 512),
    ("icon_512x512.png", 512), ("icon_512x512@2x.png", 1024),
]
for (name, px) in sizes {
    try renderIcon(px: px).write(to: tmpDir.appendingPathComponent(name))
}
let proc = Process()
proc.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
proc.arguments = ["-c", "icns", tmpDir.path, "-o", outputPath]
try proc.run()
proc.waitUntilExit()
guard proc.terminationStatus == 0 else {
    fputs("iconutil failed\n", stderr)
    exit(1)
}
