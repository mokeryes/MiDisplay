#!/usr/bin/env swift
// Run the shared GPUI lens on Metal over a synthetic track, without launching
// MiDisplay, opening a window, capturing the screen or connecting to a monitor.
import Foundation
import Metal

func check(_ ok: Bool, _ message: String) {
    if !ok {
        FileHandle.standardError.write(Data("FAIL \(message)\n".utf8))
        exit(1)
    }
}

let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
let optics = try String(contentsOf: root.appendingPathComponent("third_party/glass/optics.inc"), encoding: .utf8)
let source = "#include <metal_stdlib>\nusing namespace metal;\n" + optics + """
    struct Probe { float4 bounds, point, hsla; };
    kernel void probe(texture2d<float, access::sample> src [[texture(0)]],
                      const device Probe *probes [[buffer(0)]],
                      device float4 *result [[buffer(1)]], uint i [[thread_position_in_grid]]) {
        Probe p = probes[i];
        float2 viewport = float2(src.get_width(), src.get_height());
        result[i] = md_glass(p.point.xy, p.bounds.xy, p.bounds.zw,
                             p.hsla, p.point.z, viewport, src);
    }
    """

guard let device = MTLCreateSystemDefaultDevice() else {
    print("A Metal device is required")
    exit(1)
}
let library = try device.makeLibrary(source: source, options: nil)
let pipeline = try device.makeComputePipelineState(function: library.makeFunction(name: "probe")!)
let width = 384, height = 256
let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width,
                                                     height: height, mipmapped: false)
desc.storageMode = .shared
let src = device.makeTexture(descriptor: desc)!
var pixels = [SIMD4<UInt8>](repeating: [255, 255, 255, 255], count: width * height)
for y in 0..<height {
    for x in 0..<width {
        if x < 166 && (123..<133).contains(y) {
            pixels[y * width + x] = [17, 134, 95, 255]
        } else if x >= 256 {
            pixels[y * width + x] = x >= 320 ? [0, 0, 0, 0] : [22, 26, 29, 255]
        }
    }
}
pixels.withUnsafeBytes {
    src.replace(region: MTLRegionMake2D(0, 0, width, height), mipmapLevel: 0,
                withBytes: $0.baseAddress!, bytesPerRow: width * 4)
}

typealias Vector = SIMD4<Float>
var probes = [Vector]()
var indices = [String: Int]()
func add(_ name: String, _ kind: Int, dark: Bool, lift: Float = 1, x: Float = 128,
         dx: Float = 0, dy: Float = 0, w: Float = 88, h: Float = 56, r: Float = 28,
         alpha: Float = 0.999) {
    indices[name] = probes.count / 3
    let lightness: Float = kind == 3 ? (dark ? 0.125 : 0.625) + 0.25 * lift : (dark ? 0.16 : 0.94)
    probes.append([x - w / 2, 128 - h / 2, w, h])
    probes.append([x + dx, 128 + dy, r, 0])
    probes.append([(432 + Float(kind)) / 1024, 137 / 1024, lightness, alpha])
}
for dark in [false, true] {
    for role in 0...10 {
        for x in [128, 210, 290, 350] {
            add("\(dark)-\(role)-\(x)", role, dark: dark, x: Float(x))
        }
    }
    // Transparent part of the texture represents a standalone notification
    // window. Check the tinted face and top edge independently of system blur.
    let opacity: Float = dark ? 0.84 : 0.80
    add("\(dark)-notice", 10, dark: dark, x: 350, r: 21, alpha: opacity)
    add("\(dark)-notice-rim", 10, dark: dark, x: 350, dy: -27.5, r: 21, alpha: opacity)
    for step in 0...8 {
        add("\(dark)-lift-\(step)", 3, dark: dark, lift: Float(step) / 8)
    }
    for i in 0..<112 {
        add("\(dark)-panel-\(i)", 4, dark: dark, dx: Float(i), w: 224, h: 224, r: 20)
        add("\(dark)-segment-\(i)", 3, dark: dark, dx: Float(i), w: 224)
    }
}
add("corner", 3, dark: false, dx: -43, dy: -27)
add("fade", 3, dark: false, alpha: 0.375)
add("refract", 3, dark: false, dx: 42)
add("above", 3, dark: false, dy: -12)
let count = indices.count
let stride = MemoryLayout<Vector>.stride
let input = probes.withUnsafeBytes {
    device.makeBuffer(bytes: $0.baseAddress!, length: $0.count, options: .storageModeShared)!
}
let output = device.makeBuffer(length: stride * count, options: .storageModeShared)!
let queue = device.makeCommandQueue()!
let cmd = queue.makeCommandBuffer()!
let encoder = cmd.makeComputeCommandEncoder()!
encoder.setComputePipelineState(pipeline)
encoder.setTexture(src, index: 0)
encoder.setBuffer(input, offset: 0, index: 0)
encoder.setBuffer(output, offset: 0, index: 1)
encoder.dispatchThreads(MTLSize(width: count, height: 1, depth: 1),
                        threadsPerThreadgroup: MTLSize(width: pipeline.threadExecutionWidth,
                                                       height: 1, depth: 1))
encoder.endEncoding()
cmd.commit()
cmd.waitUntilCompleted()
check(cmd.status == .completed, "GPU error \(String(describing: cmd.error))")
func result(_ name: String) -> Vector {
    output.contents().bindMemory(to: Vector.self, capacity: count)[indices[name]!]
}
for name in indices.keys {
    let color = result(name)
    for i in 0..<4 {
        check((0...1).contains(color[i]), "invalid color \(name) \(color)")
    }
}
for dark in [false, true] {
    let face = result("\(dark)-notice")
    let rim = result("\(dark)-notice-rim")
    check(abs(face.w - (dark ? 0.84 : 0.80)) < 0.001, "notification backdrop obscured")
    check(rim.x > face.x, "notification highlight missing")
    var previous = result("\(dark)-2-128")
    check(previous == result("\(dark)-lift-0"), "jump at zero lift")
    for step in 1...8 {
        let frame = result("\(dark)-lift-\(step)")
        check(frame.x < previous.x, "non-monotonic lift \(dark)-\(step)")
        previous = frame
    }
    for x in [128, 210, 290, 350] {
        let rgb = result("\(dark)-7-\(x)")
        let linear = [rgb.x, rgb.y, rgb.z].map { v -> Float in
            v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4)
        }
        let y = 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2]
        check(1.05 / (0.05 + y) >= 4.5, "caption contrast \(dark)-\(x)")
    }
}
let lifted = result("false-lift-8") * 255
// Swift gallery held-slider swatch (sRGB 32,148,109) over the brand track.
check(abs(lifted.x - 32) < 8 && abs(lifted.y - 148) < 8 && abs(lifted.z - 109) < 8,
      "desaturated or tinted track \(lifted)")
check(result("false-lift-0").x == 1, "track leaks through resting thumb")
check(result("refract").y - result("refract").x > 0.25, "track did not bend at rim")
check(result("above").x > 0.85, "green bleed above track")
check(result("corner").w == 0 && result("fade").w == 0.375, "clipping or opacity")
print("PASS \(count) \(device.name) samples, lifted RGB " +
      "\(Int(lifted.x.rounded())) \(Int(lifted.y.rounded())) \(Int(lifted.z.rounded()))")
