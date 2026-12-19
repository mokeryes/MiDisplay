import Foundation

private struct AudioMediaDspTestError: Error, CustomStringConvertible {
    let description: String
}

private func amdExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw AudioMediaDspTestError(description: message)
    }
}

private func amdExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AudioMediaDspTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runAudioMediaWireAndDspTests() {
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("AudioMediaWireAndDspTests:")

    check("MDA1 Golden Hex Vector 1 (48B 立体声 PCM16LE) 编解码与篡改拒收 (§8.3 #5)") {
        guard let sessionKey = Data(peerHexString: "00112233445566778899aabbccddeeff") else {
            throw AudioMediaDspTestError(description: "failed to parse golden key")
        }
        let header = AudioUdpFrameHeader(
            version: 1,
            isDtxHeartbeat: false,
            isEncrypted: false,
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: 4,
            sourceHostShortId: 0x1234_5678,
            seq: 42,
            captureMonotonicUs: 0x0000_018E_1A2B_3C4D
        )
        try amdExpectEqual(header.versionFlags, 0x48)

        let pcmSamples: [Int16] = [0, 32767, -32768, 12345, -12345, 1000, -1000, 42]
        let wire = try AudioMediaWireCodec.encodePcm16(header: header, samples: pcmSamples, sessionKey: sessionKey)
        try amdExpectEqual(wire.count, 48)
        try amdExpectEqual(
            wire.peerHexLowercased,
            "4d44413148010004123456780000002a0000018e1a2b3c4dfd074225df6fd9da0000ff7f00803930c7cfe80318fc2a00"
        )

        let decoded = try AudioMediaWireCodec.decode(wire, sessionKey: sessionKey)
        try amdExpectEqual(decoded.header.authTag64, 0xFD07_4225_DF6F_D9DA)
        try amdExpectEqual(decoded.header.sourceHostShortId, 0x1234_5678)
        try amdExpectEqual(decoded.header.seq, 42)
        try amdExpectEqual(decoded.header.captureMonotonicUs, 0x0000_018E_1A2B_3C4D)
        try amdExpectEqual(try AudioMediaWireCodec.decodePcm16Samples(from: decoded.payload), pcmSamples)

        // Tamper detection: header byte, tag byte, payload byte
        for idx in [4, 24, 35] {
            var tampered = wire
            tampered[idx] ^= 0x01
            var threwAuthFail = false
            do {
                _ = try AudioMediaWireCodec.decode(tampered, sessionKey: sessionKey)
            } catch AudioMediaWireError.authenticationFailed {
                threwAuthFail = true
            } catch {
                // If versionFlags byte 4 changes to invalid codec/channel, it may throw header error too;
                // for index 4 bit 0 flips codec 0 -> 1 which is valid opus48k so it MUST throw authenticationFailed.
                throw AudioMediaDspTestError(description: "unexpected error at tampered byte \(idx): \(error)")
            }
            try amdExpect(threwAuthFail, "tampered byte \(idx) must fail authTag64 verification")
        }
    }

    check("MDA1 Golden Hex Vector 2 (32B 单声道 DTX 心跳包) 编解码与篡改拒收 (§8.3 #5)") {
        guard let sessionKey = Data(peerHexString: "00112233445566778899aabbccddeeff") else {
            throw AudioMediaDspTestError(description: "failed to parse golden key")
        }
        let header = AudioUdpFrameHeader(
            version: 1,
            isDtxHeartbeat: true,
            isEncrypted: false,
            channels: 1,
            codec: .pcm16Le48k,
            streamKind: .globalActiveMic,
            frameSamples: 480,
            sourceHostShortId: 0x89AB_CDEF,
            seq: 1001,
            captureMonotonicUs: 0x0000_0000_05F5_E100
        )
        try amdExpectEqual(header.versionFlags, 0x64)

        let wire = try AudioMediaWireCodec.encode(header: header, payload: Data(), sessionKey: sessionKey)
        try amdExpectEqual(wire.count, 32)
        try amdExpectEqual(
            wire.peerHexLowercased,
            "4d444131640201e089abcdef000003e90000000005f5e1008cd3a202b275d38e"
        )

        let decoded = try AudioMediaWireCodec.decode(wire, sessionKey: sessionKey)
        try amdExpectEqual(decoded.header.authTag64, 0x8CD3_A202_B275_D38E)
        try amdExpectEqual(decoded.header.isDtxHeartbeat, true)
        try amdExpectEqual(decoded.header.channels, 1)
        try amdExpectEqual(decoded.payload.count, 0)
    }

    check("5ms 立体声包总长严格 992B < 1280B MTU 与 Float32<->Int16LE 往返") {
        guard let sessionKey = Data(peerHexString: "00112233445566778899aabbccddeeff") else {
            throw AudioMediaDspTestError(description: "invalid key")
        }
        let frameSamples: UInt16 = 240 // 5ms @ 48 kHz
        let floats: [Float] = (0..<(Int(frameSamples) * 2)).map { i in
            sinf(Float(i) * 0.05) * 0.8
        }
        let header = AudioUdpFrameHeader(
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: frameSamples,
            sourceHostShortId: 0xCAFE_BABE,
            seq: 1,
            captureMonotonicUs: 123_456
        )
        let packet = try AudioMediaWireCodec.encodeFloat32AsPcm16(
            header: header,
            samples: floats,
            sessionKey: sessionKey
        )
        try amdExpectEqual(packet.count, 992)
        try amdExpect(packet.count < AudioUdpFrameHeader.maxNoFragmentMtuPayloadBytes, "992B must be < 1280B MTU")

        let decoded = try AudioMediaWireCodec.decode(packet, sessionKey: sessionKey)
        let roundtrip = try AudioMediaWireCodec.decodeFloat32Samples(from: decoded.payload)
        try amdExpectEqual(roundtrip.count, floats.count)
        for i in 0..<floats.count {
            try amdExpect(abs(roundtrip[i] - floats[i]) < 0.0002, "PCM16 quantization error too large at \(i)")
        }
    }

    check("512 包防重放滑动窗口：乱序、重放、过旧与 32 位回绕") {
        var window = AudioReplayWindow()
        try amdExpectEqual(window.accept(seq: 100), true)
        try amdExpectEqual(window.accept(seq: 100), false, "duplicate must be rejected")
        try amdExpectEqual(window.accept(seq: 105), true)
        try amdExpectEqual(window.accept(seq: 102), true, "in-window out-of-order must be accepted")
        try amdExpectEqual(window.accept(seq: 102), false, "replay of out-of-order must be rejected")

        // Advance by 600 -> seq 105 is now > 512 packets old
        try amdExpectEqual(window.accept(seq: 705), true)
        try amdExpectEqual(window.accept(seq: 193), false, "age 512 must be rejected")
        try amdExpectEqual(window.accept(seq: 194), true, "age 511 must be accepted")

        // 32-bit wrap-around
        var wrapWindow = AudioReplayWindow()
        try amdExpectEqual(wrapWindow.accept(seq: UInt32.max - 1), true)
        try amdExpectEqual(wrapWindow.accept(seq: 2), true)
        try amdExpectEqual(wrapWindow.accept(seq: UInt32.max), true)
        try amdExpectEqual(wrapWindow.accept(seq: UInt32.max), false)
    }

    check("DTX 静音停发状态机：100 帧门限 -> 3 帧淡出 -> 200 帧心跳 -> 瞬时唤醒 (§6.3.2)") {
        var dtx = AudioDtxDetector()
        // 99 silent frames stay active (.sendAudio)
        for _ in 0..<99 {
            try amdExpectEqual(dtx.processFrame(rms: 0.0001), .sendAudio)
        }
        // Frame 100 triggers fade-out frame 0, then 1, then 2
        try amdExpectEqual(dtx.processFrame(rms: 0.0001), .sendFadeOut(frameIndex: 0, totalFadeFrames: 3))
        try amdExpectEqual(dtx.processFrame(rms: 0.0001), .sendFadeOut(frameIndex: 1, totalFadeFrames: 3))
        try amdExpectEqual(dtx.processFrame(rms: 0.0001), .sendFadeOut(frameIndex: 2, totalFadeFrames: 3))
        try amdExpectEqual(dtx.state, .silence)

        // Next 199 silent frames suppressed, 200th emits heartbeat
        for _ in 0..<199 {
            try amdExpectEqual(dtx.processFrame(rms: 0.0), .suppress)
        }
        try amdExpectEqual(dtx.processFrame(rms: 0.0), .sendHeartbeat)

        // Sudden loud audio immediately wakes up
        try amdExpectEqual(dtx.processFrame(rms: 0.1), .sendAudio)
        try amdExpectEqual(dtx.state, .active)
    }

    check("LockFreeAudioRingBuffer 回绕读写完整性与水位计算") {
        let rb = LockFreeAudioRingBuffer(requestedFrameCapacity: 500, channels: 2, sampleRate: 48_000.0)
        try amdExpectEqual(rb.frameCapacity, 512, "capacity must round up to power of two")

        // Write 300 frames, read 200, write 350 (wraps around 512), verify exact sequence
        let batch1: [Float] = (0..<(300 * 2)).map { Float($0) }
        try amdExpectEqual(rb.write(interleavedSamples: batch1), 300)

        var out1 = [Float](repeating: 0, count: 200 * 2)
        let r1 = out1.withUnsafeMutableBufferPointer { rb.read(into: $0.baseAddress!, frameCount: 200) }
        try amdExpectEqual(r1, 200)
        try amdExpectEqual(out1, Array(batch1[0..<(200 * 2)]))

        let batch2: [Float] = (0..<(350 * 2)).map { Float(10_000 + $0) }
        try amdExpectEqual(rb.write(interleavedSamples: batch2), 350)
        try amdExpectEqual(rb.availableToReadFrames, 450)
        try amdExpect(abs(rb.levelMs - (450.0 * 1000.0 / 48_000.0)) < 1e-6, "levelMs mismatch")

        var out2 = [Float](repeating: 0, count: 450 * 2)
        let r2 = out2.withUnsafeMutableBufferPointer { rb.read(into: $0.baseAddress!, frameCount: 450) }
        try amdExpectEqual(r2, 450)
        let expectedTail = Array(batch1[(200 * 2)...]) + batch2
        try amdExpectEqual(out2, expectedTail)
    }

    check("PI-ASRC ±100ppm 600 秒晶振漂移收敛 (<1.5ms 误差、0 欠载/溢出) 与 THD+N < -75dB (§8.3 #6)") {
        let sampleRate = 48_000.0
        let targetLevelMs = 10.0
        let frameCount = 240 // 5ms
        let totalBlocks = 600 * 200 // 600 seconds * 200 blocks/sec = 120,000 blocks

        for ppm in [100.0, -100.0] {
            let rb = LockFreeAudioRingBuffer(requestedFrameCapacity: 4096, channels: 2, sampleRate: sampleRate)
            let asrc = PiAsrcResampler(channels: 2, sampleRate: sampleRate, targetLevelMs: targetLevelMs)

            // Pre-fill ring buffer to exact target level (480 frames = 10ms)
            let prefillFrames = Int(targetLevelMs * sampleRate / 1000.0)
            let prefill = [Float](repeating: 0.0, count: prefillFrames * 2)
            _ = rb.write(interleavedSamples: prefill)

            var inputPhaseAcc = 0.0
            let inputRatePerBlock = Double(frameCount) * (1.0 + ppm * 1e-6)
            var inputBlock = [Float](repeating: 0.0, count: (frameCount + 4) * 2)
            var outputBlock = [Float](repeating: 0.0, count: frameCount * 2)
            var sinPhase = 0.0
            let omega = 2.0 * Double.pi * 1000.0 / (sampleRate * (1.0 + ppm * 1e-6))
            var overflowCount = 0

            // For THD+N measurement on the last 1 second (48000 samples)
            var tailMono: [Double] = []
            tailMono.reserveCapacity(48_000)

            for block in 0..<totalBlocks {
                inputPhaseAcc += inputRatePerBlock
                let framesToProduce = Int(floor(inputPhaseAcc))
                inputPhaseAcc -= Double(framesToProduce)

                for f in 0..<framesToProduce {
                    let s = Float(0.5 * sin(sinPhase))
                    sinPhase += omega
                    inputBlock[f * 2] = s
                    inputBlock[f * 2 + 1] = s
                }
                let written = inputBlock.withUnsafeBufferPointer {
                    rb.write(from: $0.baseAddress!, frameCount: framesToProduce)
                }
                if written < framesToProduce {
                    overflowCount += 1
                }

                outputBlock.withUnsafeMutableBufferPointer {
                    asrc.process(from: rb, into: $0.baseAddress!, outputFrameCount: frameCount)
                }

                if block >= totalBlocks - 20 {
                    for f in 0..<frameCount {
                        tailMono.append(Double(outputBlock[f * 2]))
                    }
                }
            }

            let levelErrorMs = abs(rb.levelMs - targetLevelMs)
            try amdExpectEqual(asrc.underrunCount, 0, "ppm=\(ppm): must have 0 underruns")
            try amdExpectEqual(overflowCount, 0, "ppm=\(ppm): must have 0 overflows")
            try amdExpect(levelErrorMs < 1.5, "ppm=\(ppm): steady-state level error \(levelErrorMs)ms >= 1.5ms")
            try amdExpect(abs(asrc.ratioPpm - ppm) < 15.0, "ppm=\(ppm): ratioPpm=\(asrc.ratioPpm) did not converge near \(ppm)")

            // Measure THD+N via single-tone least-squares fit at the converged output frequency over 4800 samples (100ms)
            let n = tailMono.count
            let fOut = (1000.0 * (asrc.currentRatio / (1.0 + ppm * 1e-6))) / sampleRate
            var sumCos = 0.0, sumSin = 0.0
            for i in 0..<n {
                let ang = 2.0 * Double.pi * fOut * Double(i)
                sumCos += tailMono[i] * cos(ang)
                sumSin += tailMono[i] * sin(ang)
            }
            let aCos = 2.0 * sumCos / Double(n)
            let aSin = 2.0 * sumSin / Double(n)
            var sigPower = 0.0
            var noisePower = 0.0
            for i in 0..<n {
                let ang = 2.0 * Double.pi * fOut * Double(i)
                let fitted = aCos * cos(ang) + aSin * sin(ang)
                let err = tailMono[i] - fitted
                sigPower += fitted * fitted
                noisePower += err * err
            }
            let thdnDb = 10.0 * log10(max(1e-18, noisePower) / max(1e-18, sigPower))
            try amdExpect(thdnDb < -75.0, "ppm=\(ppm): THD+N \(thdnDb) dB >= -75 dB")
        }
    }

    check("LinearGainRamp 5ms 平滑斜坡防拉链噪音") {
        var ramp = LinearGainRamp(initialGain: 0.0, defaultRampFrames: 240)
        ramp.setTarget(1.0)
        var samples = [Float](repeating: 1.0, count: 240 * 2)
        ramp.apply(to: &samples, channels: 2)

        try amdExpect(abs(samples[0] - (1.0 / 240.0)) < 1e-5, "first frame gain should ramp smoothly from 0")
        try amdExpect(abs(samples[239 * 2] - 1.0) < 1e-5, "final frame gain should reach 1.0")
        try amdExpectEqual(ramp.isRamping, false)
        // Monotonic non-decreasing
        for f in 1..<240 {
            try amdExpect(samples[f * 2] >= samples[(f - 1) * 2], "ramp must be monotonic")
        }
    }

    check("SoftKneeLimiter：<=0.891 恒等透传，2.0f 叠加钳位 <=0.989f 且无导数阶跃 (§8.3 #6)") {
        var limiter = SoftKneeLimiter(sampleRate: 48_000.0)

        // 1. Signal strictly <= 0.891 must pass through bit-for-bit identically
        let quietOrig: [Float] = (0..<480).map { i in
            0.85 * sinf(2.0 * Float.pi * 440.0 * Float(i) / 48_000.0)
        }
        var quietProc = quietOrig
        limiter.process(samples: &quietProc, channels: 1)
        try amdExpectEqual(quietProc, quietOrig, "samples <= 0.891 must have exact 1.0 identity passthrough")

        // 2. Two summed full-scale 1.0f in-phase sines (peak 2.0f) clamped <= 0.989f with smooth derivative
        limiter.reset()
        var hot: [Float] = (0..<4800).map { i in
            let s = sinf(2.0 * Float.pi * 440.0 * Float(i) / 48_000.0)
            return s + s // peak = 2.0f
        }
        limiter.process(samples: &hot, channels: 1)

        var maxAbs: Float = 0.0
        var maxSecondDiff: Float = 0.0
        for i in 0..<hot.count {
            let a = abs(hot[i])
            if a > maxAbs { maxAbs = a }
            if i >= 2 {
                let d2 = abs((hot[i] - hot[i - 1]) - (hot[i - 1] - hot[i - 2]))
                if d2 > maxSecondDiff { maxSecondDiff = d2 }
            }
        }
        try amdExpect(maxAbs <= SoftKneeLimiter.defaultCeiling, "max output \(maxAbs) exceeded 0.989f")
        try amdExpect(maxAbs > SoftKneeLimiter.defaultThreshold, "hot signal should reach into soft-knee compression region")
        try amdExpect(maxSecondDiff < 0.08, "second difference \(maxSecondDiff) indicates hard-clip discontinuity")

        // 3. Explicit C^1 derivative continuity check across threshold T = 0.891
        let eps: Float = 1e-4
        let t = SoftKneeLimiter.defaultThreshold
        var probe: [Float] = [t - eps, t, t + eps]
        var probeLimiter = SoftKneeLimiter(sampleRate: 48_000.0)
        probeLimiter.process(samples: &probe, channels: 1)
        let leftSlope = (probe[1] - probe[0]) / eps
        let rightSlope = (probe[2] - probe[1]) / eps
        try amdExpect(abs(leftSlope - 1.0) < 1e-3, "left derivative at T should be 1.0, got \(leftSlope)")
        try amdExpect(abs(rightSlope - leftSlope) < 1e-2, "derivative jump across knee T: left=\(leftSlope), right=\(rightSlope)")
    }

    if failed > 0 {
        fputs("❌ AudioMediaWireAndDspTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 AudioMediaWireAndDspTests 单元测试通过")
}
