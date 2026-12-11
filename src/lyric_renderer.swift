import AppKit
import Foundation

struct Rect {
    let x: Int32, y: Int32, w: Int32, h: Int32
    let r: UInt8, g: UInt8, b: UInt8, a: UInt8
}

func appendI32(_ data: inout Data, _ value: Int32) {
    var v = value.littleEndian
    withUnsafeBytes(of: &v) { data.append(contentsOf: $0) }
}
func appendU32(_ data: inout Data, _ value: UInt32) {
    var v = value.littleEndian
    withUnsafeBytes(of: &v) { data.append(contentsOf: $0) }
}

func fittedText(_ source: String, font: NSFont, maxWidth: CGFloat) -> String {
    let attributes: [NSAttributedString.Key: Any] = [.font: font]
    if source.size(withAttributes: attributes).width <= maxWidth { return source }
    var value = source
    while !value.isEmpty {
        value.removeLast()
        if (value + "…").size(withAttributes: attributes).width <= maxWidth { return value + "…" }
    }
    return "…"
}

let args = CommandLine.arguments
guard args.count >= 4 else {
    fputs("usage: lyric_renderer TEXT OUTPUT.bin SEQ [PREVIEW.png]\n", stderr)
    exit(2)
}
let text = args[1].trimmingCharacters(in: .whitespacesAndNewlines)
let output = args[2]
let sequence = UInt32(args[3]) ?? 1
let preview = args.count > 4 ? args[4] : nil

let canvasW = 1120, canvasH = 780
let regionX = 142, regionY = 650, regionW = 886, regionH = 90
var rects = [Rect(x: Int32(regionX), y: Int32(regionY), w: Int32(regionW), h: Int32(regionH), r: 0, g: 0, b: 0, a: 255)]

if !text.isEmpty {
    let image = NSImage(size: NSSize(width: regionW, height: regionH))
    image.lockFocus()
    NSColor.clear.setFill()
    NSRect(x: 0, y: 0, width: regionW, height: regionH).fill()
    let font = NSFont(name: "PingFangSC-Regular", size: 44) ?? NSFont.systemFont(ofSize: 44, weight: .medium)
    let shown = fittedText(text, font: font, maxWidth: CGFloat(regionW - 24))
    let attributes: [NSAttributedString.Key: Any] = [
        .font: font, .foregroundColor: NSColor.white
    ]
    let size = shown.size(withAttributes: attributes)
    shown.draw(at: NSPoint(x: (CGFloat(regionW) - size.width) / 2,
                           y: (CGFloat(regionH) - size.height) / 2), withAttributes: attributes)
    image.unlockFocus()
    guard let tiff = image.tiffRepresentation,
          let bitmap = NSBitmapImageRep(data: tiff) else {
        fputs("cannot rasterize text\n", stderr)
        exit(3)
    }
    let stride = 2
    let scaleX = CGFloat(bitmap.pixelsWide) / CGFloat(regionW)
    let scaleY = CGFloat(bitmap.pixelsHigh) / CGFloat(regionH)
    func alphaAt(_ x: Int, _ y: Int) -> CGFloat {
        // Vertical mirror only; preserve horizontal direction.
        let mirroredY = regionH - 1 - y
        let px = min(bitmap.pixelsWide - 1, Int(CGFloat(x) * scaleX))
        let py = min(bitmap.pixelsHigh - 1, Int(CGFloat(mirroredY) * scaleY))
        return bitmap.colorAt(x: px, y: py)?.alphaComponent ?? 0
    }
    for y in Swift.stride(from: 0, to: regionH, by: stride) {
        var x = 0
        while x < regionW {
            let alpha = alphaAt(x, y)
            if alpha < 0.25 { x += stride; continue }
            let start = x
            x += stride
            while x < regionW {
                let next = alphaAt(x, y)
                if next < 0.25 { break }
                x += stride
            }
            rects.append(Rect(x: Int32(regionX + start), y: Int32(regionY + y),
                              w: Int32(x - start), h: Int32(stride),
                              r: 255, g: 255, b: 255, a: 255))
        }
    }
}

// Hard safety limit of the receiver. A blank frame is preferable to rejection.
if rects.count > 4096 {
    rects = [rects[0]]
    fputs("too many glyph runs; showing blank lyric area\n", stderr)
}

var data = Data()
data.append(contentsOf: [0x48, 0x55, 0x44, 0x52]) // HUDR
appendU32(&data, sequence)
appendU32(&data, UInt32(rects.count))
for rect in rects {
    appendI32(&data, rect.x); appendI32(&data, rect.y)
    appendI32(&data, rect.w); appendI32(&data, rect.h)
    data.append(contentsOf: [rect.r, rect.g, rect.b, rect.a])
}
try data.write(to: URL(fileURLWithPath: output), options: .atomic)

if let preview {
    let image = NSImage(size: NSSize(width: canvasW, height: canvasH))
    image.lockFocus()
    NSColor.black.setFill()
    NSRect(x: 0, y: 0, width: canvasW, height: canvasH).fill()
    for rect in rects {
        NSColor(red: CGFloat(rect.r)/255, green: CGFloat(rect.g)/255,
                blue: CGFloat(rect.b)/255, alpha: CGFloat(rect.a)/255).setFill()
        // AppKit is bottom-up; HUDR is top-down.
        NSRect(x: CGFloat(rect.x), y: CGFloat(canvasH) - CGFloat(rect.y + rect.h),
               width: CGFloat(rect.w), height: CGFloat(rect.h)).fill()
    }
    image.unlockFocus()
    if let tiff = image.tiffRepresentation,
       let rep = NSBitmapImageRep(data: tiff),
       let png = rep.representation(using: .png, properties: [:]) {
        try png.write(to: URL(fileURLWithPath: preview))
    }
}
print("text=\(text) seq=\(sequence) rects=\(rects.count) bytes=\(data.count)")
