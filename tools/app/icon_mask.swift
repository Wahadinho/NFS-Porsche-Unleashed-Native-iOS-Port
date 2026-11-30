// Turns a square picture with a dark background around a rounded tile into a macOS app icon:
// finds the tile (bright pixels), scales it to the 824 px content area of a 1024 canvas
// (Apple's grid) and clips it to a rounded rectangle with transparent corners.
// usage: swift icon_mask.swift in.png out.png
import Foundation
import CoreGraphics
import ImageIO
import UniformTypeIdentifiers

let a = CommandLine.arguments
guard let src = CGImageSourceCreateWithURL(URL(fileURLWithPath: a[1]) as CFURL, nil),
      let img = CGImageSourceCreateImageAtIndex(src, 0, nil) else { fatalError("cannot read \(a[1])") }
let w = img.width, h = img.height
let cs = CGColorSpaceCreateDeviceRGB()
var px = [UInt8](repeating: 0, count: w * h * 4)
let rd = CGContext(data: &px, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: cs,
                   bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
rd.draw(img, in: CGRect(x: 0, y: 0, width: w, height: h))
func bright(_ x: Int, _ y: Int) -> Bool { let i = (y * w + x) * 4; return Int(px[i]) + Int(px[i + 1]) + Int(px[i + 2]) > 90 }
// tile edges along the middle row/column
var x0 = 0, x1 = w - 1, y0 = 0, y1 = h - 1
while x0 < w / 2 && !bright(x0, h / 2) { x0 += 1 }
while x1 > w / 2 && !bright(x1, h / 2) { x1 -= 1 }
while y0 < h / 2 && !bright(w / 2, y0) { y0 += 1 }
while y1 > h / 2 && !bright(w / 2, y1) { y1 -= 1 }
print("tile \(x0)..\(x1) x \(y0)..\(y1)")
let tile = img.cropping(to: CGRect(x: x0, y: y0, width: x1 - x0 + 1, height: y1 - y0 + 1))!
let N = 1024, inset = 100.0, size = 824.0, radius = 185.0
let out = CGContext(data: nil, width: N, height: N, bitsPerComponent: 8, bytesPerRow: 0, space: cs,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
out.interpolationQuality = .high
let r = CGRect(x: inset, y: inset, width: size, height: size)
out.addPath(CGPath(roundedRect: r, cornerWidth: radius, cornerHeight: radius, transform: nil))
out.clip()
out.draw(tile, in: r)
let dst = CGImageDestinationCreateWithURL(URL(fileURLWithPath: a[2]) as CFURL, UTType.png.identifier as CFString, 1, nil)!
CGImageDestinationAddImage(dst, out.makeImage()!, nil)
CGImageDestinationFinalize(dst)
