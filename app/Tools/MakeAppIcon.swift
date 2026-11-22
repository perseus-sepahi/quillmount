// Draws the Quillmount app icon (1024 px) with CoreGraphics: a blue macOS-style
// squircle holding a white drive slab and a quill nib writing on it.
// usage: swift MakeAppIcon.swift <out.png>
import AppKit

let size: CGFloat = 1024
let img = NSImage(size: NSSize(width: size, height: size))
img.lockFocus()
let ctx = NSGraphicsContext.current!.cgContext

// macOS icons keep a margin and draw their own rounded shape.
let inset: CGFloat = 100
let rect = CGRect(x: inset, y: inset, width: size - 2 * inset, height: size - 2 * inset)
let shape = CGPath(roundedRect: rect, cornerWidth: 185, cornerHeight: 185, transform: nil)
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -12), blur: 30, color: NSColor.black.withAlphaComponent(0.35).cgColor)
ctx.addPath(shape); ctx.setFillColor(NSColor.black.cgColor); ctx.fillPath()
ctx.restoreGState()
ctx.saveGState()
ctx.addPath(shape); ctx.clip()
let grad = CGGradient(colorsSpace: CGColorSpaceCreateDeviceRGB(),
    colors: [NSColor(red: 0.16, green: 0.47, blue: 0.96, alpha: 1).cgColor,
             NSColor(red: 0.05, green: 0.20, blue: 0.55, alpha: 1).cgColor] as CFArray, locations: [0, 1])!
ctx.drawLinearGradient(grad, start: CGPoint(x: 0, y: rect.maxY), end: CGPoint(x: 0, y: rect.minY), options: [])
ctx.restoreGState()

// Drive slab.
let slab = CGRect(x: 240, y: 250, width: 544, height: 250)
ctx.addPath(CGPath(roundedRect: slab, cornerWidth: 48, cornerHeight: 48, transform: nil))
ctx.setFillColor(NSColor.white.cgColor); ctx.fillPath()
ctx.setFillColor(NSColor(red: 0.20, green: 0.80, blue: 0.45, alpha: 1).cgColor)
ctx.fillEllipse(in: CGRect(x: 690, y: 300, width: 44, height: 44))
ctx.setFillColor(NSColor(red: 0.05, green: 0.20, blue: 0.55, alpha: 0.25).cgColor)
ctx.fill(CGRect(x: 290, y: 312, width: 300, height: 20))

// Quill: a feather blade ending in a nib that touches the slab.
ctx.saveGState()
ctx.translateBy(x: 470, y: 470); ctx.rotate(by: -.pi / 5)
let feather = CGMutablePath()
feather.move(to: CGPoint(x: 0, y: 0))
feather.addCurve(to: CGPoint(x: 40, y: 400), control1: CGPoint(x: 150, y: 110), control2: CGPoint(x: 150, y: 300))
feather.addCurve(to: CGPoint(x: 0, y: 0), control1: CGPoint(x: -90, y: 300), control2: CGPoint(x: -80, y: 110))
ctx.addPath(feather); ctx.setFillColor(NSColor.white.cgColor); ctx.fillPath()
ctx.setStrokeColor(NSColor(red: 0.05, green: 0.20, blue: 0.55, alpha: 0.55).cgColor)
ctx.setLineWidth(10); ctx.setLineCap(.round)
ctx.move(to: CGPoint(x: 0, y: -40)); ctx.addLine(to: CGPoint(x: 36, y: 380)); ctx.strokePath()
ctx.setFillColor(NSColor(red: 1.0, green: 0.78, blue: 0.25, alpha: 1).cgColor)
ctx.move(to: CGPoint(x: -22, y: 10)); ctx.addLine(to: CGPoint(x: 22, y: 10)); ctx.addLine(to: CGPoint(x: 0, y: -70))
ctx.closePath(); ctx.fillPath()
ctx.restoreGState()
img.unlockFocus()

let rep = NSBitmapImageRep(data: img.tiffRepresentation!)!
rep.size = NSSize(width: size, height: size)
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: CommandLine.arguments[1]))
