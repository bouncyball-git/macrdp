#!/usr/bin/env swift
// Draws macrdp's app icon and writes packaging/macos/macrdp.icns.
//
//   swift scripts/make-icon.swift        (needs iconutil; run from anywhere)
//
// The glyph is a monitor, like the menu bar icon (SF Symbol "display"), but drawn
// here: the SF Symbols licence does not allow symbols in app icons. Each size is
// drawn from vectors, not scaled from one bitmap, so the small sizes stay sharp.
import AppKit
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
let out = root.appendingPathComponent("packaging/macos/macrdp.icns")
let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("macrdp-\(getpid()).iconset")

func rgb(_ hex: UInt32, _ a: CGFloat = 1) -> CGColor {
	CGColor(srgbRed: CGFloat((hex >> 16) & 0xFF) / 255, green: CGFloat((hex >> 8) & 0xFF) / 255,
	        blue: CGFloat(hex & 0xFF) / 255, alpha: a)
}

/// Draws the icon on a 1024-unit canvas scaled to `px` pixels.
func render(_ px: Int) -> CGImage {
	let cs = CGColorSpace(name: CGColorSpace.sRGB)!
	let ctx = CGContext(data: nil, width: px, height: px, bitsPerComponent: 8, bytesPerRow: 0, space: cs,
	                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
	ctx.scaleBy(x: CGFloat(px) / 1024, y: CGFloat(px) / 1024)
	ctx.setShouldAntialias(true)

	// Body: the macOS icon grid's 824-unit rounded square, with a soft shadow.
	let body = CGRect(x: 100, y: 100, width: 824, height: 824)
	let bodyPath = CGPath(roundedRect: body, cornerWidth: 185, cornerHeight: 185, transform: nil)
	ctx.saveGState()
	ctx.setShadow(offset: CGSize(width: 0, height: -10), blur: 28, color: rgb(0x000000, 0.30))
	ctx.addPath(bodyPath)
	ctx.setFillColor(rgb(0x1E6BE0))
	ctx.fillPath()
	ctx.restoreGState()
	ctx.saveGState()
	ctx.addPath(bodyPath)
	ctx.clip()
	let grad = CGGradient(colorsSpace: cs, colors: [rgb(0x4A9BFF), rgb(0x1857D2)] as CFArray,
	                      locations: [0, 1])!
	ctx.drawLinearGradient(grad, start: CGPoint(x: 512, y: 924), end: CGPoint(x: 512, y: 100), options: [])
	ctx.restoreGState()

	// Monitor: screen outline, a faint panel, neck and foot — all white.
	let white = rgb(0xFFFFFF)
	let line: CGFloat = 46
	let screen = CGRect(x: 232, y: 378, width: 560, height: 368)
	ctx.addPath(CGPath(roundedRect: screen.insetBy(dx: line / 2, dy: line / 2),
	                   cornerWidth: 34, cornerHeight: 34, transform: nil))
	ctx.setFillColor(rgb(0xFFFFFF, 0.16))
	ctx.fillPath()
	ctx.addPath(CGPath(roundedRect: screen.insetBy(dx: line / 2, dy: line / 2),
	                   cornerWidth: 34, cornerHeight: 34, transform: nil))
	ctx.setStrokeColor(white)
	ctx.setLineWidth(line)
	ctx.strokePath()
	ctx.setFillColor(white)
	ctx.fill(CGRect(x: 512 - 26, y: 294, width: 52, height: 90)) // neck
	ctx.addPath(CGPath(roundedRect: CGRect(x: 362, y: 258, width: 300, height: 46),
	                   cornerWidth: 23, cornerHeight: 23, transform: nil)) // foot
	ctx.fillPath()
	return ctx.makeImage()!
}

try? FileManager.default.removeItem(at: tmp)
try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
for pt in [16, 32, 128, 256, 512] {
	for scale in [1, 2] {
		let name = scale == 1 ? "icon_\(pt)x\(pt).png" : "icon_\(pt)x\(pt)@2x.png"
		let dest = CGImageDestinationCreateWithURL(tmp.appendingPathComponent(name) as CFURL,
		                                           UTType.png.identifier as CFString, 1, nil)!
		CGImageDestinationAddImage(dest, render(pt * scale), nil)
		guard CGImageDestinationFinalize(dest) else { fatalError("cannot write \(name)") }
	}
}
let p = Process()
p.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
p.arguments = ["-c", "icns", tmp.path, "-o", out.path]
try p.run()
p.waitUntilExit()
try? FileManager.default.removeItem(at: tmp)
guard p.terminationStatus == 0 else { fatalError("iconutil failed") }
print("wrote \(out.path)")
