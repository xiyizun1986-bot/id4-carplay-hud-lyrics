import AppKit
import Foundation

// Build a compact bitmap glyph atlas consumed by the on-car C renderer.
// Layout: HLAT header + per-glyph advance table + packed 1bpp glyph cells,
// rows are stored top-down, bit x is (1 << (x % 8)) in byte (x / 8).
let ranges: [(UInt32, UInt32)] = [
    (0x20, 0x7e), (0xa0, 0xff), (0x2000, 0x206f),
    (0x3000, 0x303f), (0xff00, 0xffef), (0x4e00, 0x9fff)
]
let cellW = 48, cellH = 64, columns = 256
let rowBytes = cellW / 8

var scalars = [UInt32]()
for range in ranges {
    for value in range.0...range.1 { scalars.append(value) }
}

func appendU32(_ data: inout Data, _ value: UInt32) {
    var v = value.littleEndian
    withUnsafeBytes(of: &v) { data.append(contentsOf: $0) }
}

guard CommandLine.arguments.count == 2 else {
    fputs("usage: lyric_atlas OUTPUT.hlat\n", stderr)
    exit(2)
}
let output = CommandLine.arguments[1]
let font = NSFont(name: "PingFangSC-Regular", size: 44) ?? NSFont.systemFont(ofSize: 44)
let attributes: [NSAttributedString.Key: Any] = [
    .font: font, .foregroundColor: NSColor.white
]
let lineHeight = ceil(font.ascender - font.descender + font.leading)
let drawY = (CGFloat(cellH) - lineHeight) / 2

var advances = [UInt8](repeating: 0, count: scalars.count)
for (index, scalar) in scalars.enumerated() {
    guard let value = UnicodeScalar(scalar) else { continue }
    let width = String(Character(value)).size(withAttributes: attributes).width
    advances[index] = UInt8(max(1, min(cellW, Int(ceil(width)))))
}

var header = Data()
header.append(contentsOf: [0x48, 0x4c, 0x41, 0x54]) // HLAT
appendU32(&header, 1)
appendU32(&header, UInt32(cellW))
appendU32(&header, UInt32(cellH))
appendU32(&header, UInt32(scalars.count))
appendU32(&header, 0) // reserved, keeps the header at 24 bytes
header.append(contentsOf: advances)
try header.write(to: URL(fileURLWithPath: output))

let handle = try FileHandle(forWritingTo: URL(fileURLWithPath: output))
try handle.seekToEnd()
let rows = (scalars.count + columns - 1) / columns
var packed = Data(count: columns * cellH * rowBytes)

for row in 0..<rows {
    autoreleasepool {
        let first = row * columns
        let count = min(columns, scalars.count - first)
        let width = columns * cellW
        var alpha = [UInt8](repeating: 0, count: width * cellH)
        alpha.withUnsafeMutableBytes { buffer in
            guard let context = CGContext(
                data: buffer.baseAddress, width: width, height: cellH,
                bitsPerComponent: 8, bytesPerRow: width,
                space: CGColorSpaceCreateDeviceGray(),
                bitmapInfo: CGImageAlphaInfo.alphaOnly.rawValue) else { return }
            let graphics = NSGraphicsContext(cgContext: context, flipped: true)
            NSGraphicsContext.saveGraphicsState()
            NSGraphicsContext.current = graphics
            for col in 0..<count {
                guard let value = UnicodeScalar(scalars[first + col]) else { continue }
                String(Character(value)).draw(at: NSPoint(x: CGFloat(col * cellW), y: drawY),
                                              withAttributes: attributes)
            }
            NSGraphicsContext.restoreGraphicsState()
        }
        packed.resetBytes(in: 0..<packed.count)
        packed.withUnsafeMutableBytes { destination in
            guard let out = destination.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            for col in 0..<count {
                for y in 0..<cellH {
                    // flipped graphics context writes rows bottom-up; store top-down
                    let sy = cellH - 1 - y
                    let rowBase = sy * width + col * cellW
                    for x in 0..<cellW {
                        if alpha[rowBase + x] >= 64 {
                            out[(col * cellH + y) * rowBytes + x / 8] |= UInt8(1 << (x % 8))
                        }
                    }
                }
            }
        }
        try! handle.write(contentsOf: packed)
    }
    if row % 10 == 0 || row + 1 == rows {
        print("atlas row \(row + 1)/\(rows)")
    }
}
try handle.close()
print("atlas=\(output) glyphs=\(scalars.count) cell=\(cellW)x\(cellH)")
