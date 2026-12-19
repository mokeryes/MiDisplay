import CoreAudio
import Foundation
import MiDisplayCoreFFI

private struct RustAudioSyncTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func rustSyncExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw RustAudioSyncTestFailure(description: message)
    }
}

private func rustSyncExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw RustAudioSyncTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private final class DeterministicTestClock {
    private let lock = NSLock()
    private var _nowUs: Int64

    init(startUs: Int64 = 10_000_000) {
        self._nowUs = startUs
    }

    var nowUs: Int64 {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _nowUs
        }
        set {
            lock.lock()
            _nowUs = newValue
            lock.unlock()
        }
    }

    func advance(by deltaUs: Int64) {
        lock.lock()
        _nowUs &+= deltaUs
        lock.unlock()
    }
}

private func rustTestClockOverride(_ userData: UnsafeMutableRawPointer?) -> Int64 {
    guard let userData else { return 0 }
    return Unmanaged<DeterministicTestClock>.fromOpaque(userData).takeUnretainedValue().nowUs
}

private func makeStereoSine(
    freqHz: Double,
    sampleRate: Double = 48_000.0,
    amplitude: Float,
    frames: Int,
    startFrame: Int = 0
) -> [Float] {
    var out = [Float](repeating: 0.0, count: frames * 2)
    let twoPiOverSr = 2.0 * Double.pi * freqHz / sampleRate
    for f in 0..<frames {
        let s = amplitude * Float(sin(twoPiOverSr * Double(startFrame + f)))
        out[f * 2] = s
        out[f * 2 + 1] = s
    }
    return out
}

private func peakAbs(_ samples: [Float]) -> Float {
    var m: Float = 0.0
    for s in samples {
        let a = fabsf(s)
        if a > m { m = a }
    }
    return m
}

func runRustAudioSyncTests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        total += 1
        do {
            try body()
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("RustAudioSync Integration:")

    check("AudioEngineBackend 默认 rustSyncV3 且支持环境变量 legacy/rust 覆盖") {
        try rustSyncExpectEqual(AudioEngineBackend.resolve(environment: [:]), .rustSyncV3, "default backend")
        try rustSyncExpectEqual(
            AudioEngineBackend.resolve(environment: ["MIDISPLAY_AUDIO_BACKEND": "legacy"]),
            .legacy,
            "legacy override"
        )
        try rustSyncExpectEqual(
            AudioEngineBackend.resolve(environment: ["MIDISPLAY_AUDIO_BACKEND": "rust"]),
            .rustSyncV3,
            "rust override"
        )
    }

    check("bundled-aec3 已静态编入 (md_audio_bundled_aec3_enabled() == 1) 且 AcousticEchoCanceller 唯一符号工作正常") {
        try rustSyncExpectEqual(md_audio_bundled_aec3_enabled(), 1, "md_audio_bundled_aec3_enabled")
        try rustSyncExpect(RustAudioSyncRuntime.isBundledAec3Enabled, "RustAudioSyncRuntime.isBundledAec3Enabled")

        let aec = AcousticEchoCanceller(enableBackgroundIdleTimer: false)
        try rustSyncExpect(!aec.hasAllocatedEngine, "lazy init before engage")
        aec.setEngaged(true)
        try rustSyncExpect(aec.hasAllocatedEngine, "allocated after engage")

        var refFrame = [Float](repeating: 0.0, count: 480)
        var micFrame = [Float](repeating: 0.0, count: 480)
        for i in 0..<480 {
            let v = 0.35 * Float(sin(2.0 * Double.pi * 440.0 * Double(i) / 48_000.0))
            refFrame[i] = v
            micFrame[i] = v * 0.5
        }
        refFrame.withUnsafeBufferPointer { ptr in
            aec.feedLoudspeakerRenderReference(ptr.baseAddress!, frameCount: 480, channels: 1)
        }
        micFrame.withUnsafeMutableBufferPointer { ptr in
            aec.processMicrophoneCapture(ptr.baseAddress!, frameCount: 480, isSaturated: false)
        }
        let metrics = aec.metrics()
        try rustSyncExpect(metrics.delayMs >= 0 && metrics.erleDb.isFinite, "valid AEC3 metrics")
        aec.setEngaged(false)
    }

    check("RustAudioSyncRuntime 全链路：采集 440Hz -> pumpLocalCapture(MDA2+本地延迟环) -> ingestRemotePacket -> 无锁渲染") {
        let clock = DeterministicTestClock(startUs: 10_000_000)
        try withExtendedLifetime(clock) {
            let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
            let hostA = try RustAudioSyncRuntime(
                hostId: "11111111-2222-4333-8444-555555555555",
                hostName: "MacBook-Sender",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )
            let hostB = try RustAudioSyncRuntime(
                hostId: "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee",
                hostName: "Mac-Receiver",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )

            let capA = try hostA.registerLocalEndpoint(
                slot: 0,
                isInput: true,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 5_000,
                globalId: "\(hostA.hostId)::sys-cap"
            )
            let outA = try hostA.registerLocalEndpoint(
                slot: 2,
                isInput: false,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 10_000,
                globalId: "\(hostA.hostId)::speaker"
            )
            let outB = try hostB.registerLocalEndpoint(
                slot: 2,
                isInput: false,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 10_000,
                globalId: "\(hostB.hostId)::speaker"
            )

            // Sync group with 2 active outputs so D_group aligns local speaker and remote endpoint
            try hostA.setSyncGroup(activeOutputCount: 2, maxRemoteBudgetUs: 25_000, isWifi: false)
            try hostB.setSyncGroup(activeOutputCount: 2, maxRemoteBudgetUs: 25_000, isWifi: false)
            try hostA.setRouteGain(
                sourceHostShortId: hostA.localHostShortId,
                endpointSlot: 2,
                hostVolPct: 100,
                hostMuted: false,
                outVolPct: 100,
                outMuted: false,
                hwVolControlled: false
            )
            try hostB.setRouteGain(
                sourceHostShortId: hostA.localHostShortId,
                endpointSlot: 2,
                hostVolPct: 100,
                hostMuted: false,
                outVolPct: 100,
                outMuted: false,
                hwVolControlled: false
            )

            var mda2Buf = [UInt8](repeating: 0, count: 32_768)
            var collectedPackets: [Data] = []
            let blockFrames = 240 // 5 ms @ 48 kHz
            let baseUs = clock.nowUs

            // Push 30 blocks (150 ms) of 440 Hz stereo audio
            for b in 0..<30 {
                let tsUs = baseUs + Int64(b) * 5_000
                clock.nowUs = tsUs
                let sine = makeStereoSine(freqHz: 440.0, amplitude: 0.5, frames: blockFrames, startFrame: b * blockFrames)
                let pushed: UInt32 = sine.withUnsafeBufferPointer { ptr in
                    md_audio_push_sys_capture_f32(capA.captureRing, ptr.baseAddress, UInt32(blockFrames), tsUs)
                }
                try rustSyncExpectEqual(pushed, UInt32(blockFrames), "push_sys_capture_f32 block \(b)")

                let written = try hostA.pumpLocalCapture(sourceSlot: 0, localRenderSlot: 2, outMda2Buffer: &mda2Buf)
                if written > 0 {
                    let pkts = mda2Buf.withUnsafeBufferPointer { ptr in
                        RustAudioSyncRuntime.splitMda2Datagrams(from: ptr, length: written)
                    }
                    collectedPackets.append(contentsOf: pkts)
                }
            }

            try rustSyncExpect(collectedPackets.count >= 25, "expected >=25 MDA2 packets, got \(collectedPackets.count)")
            let firstPkt = collectedPackets[0]
            try rustSyncExpectEqual(firstPkt.count, 40 + blockFrames * 2 * 2, "MDA2 packet size")
            try rustSyncExpectEqual(Array(firstPkt.prefix(4)), [0x4D, 0x44, 0x41, 0x32], "MDA2 magic")

            // Ingest all MDA2 packets into hostB
            for (idx, pkt) in collectedPackets.enumerated() {
                let arrivalUs = baseUs + Int64(idx) * 5_000 + 2_000
                try hostB.ingestRemotePacket(renderSlot: 2, bytes: pkt, nowMonoUs: arrivalUs)
            }

            // Render hostA local synchronous output across playout timeline
            var localMaxPeak: Float = 0.0
            var localWorstSyncErrUs: Int32 = 0
            var renderBuf = [Float](repeating: 0.0, count: blockFrames * 2)
            for b in 0..<45 {
                let dacUs = baseUs + Int64(b) * 5_000 + 10_000
                let res: MdRenderResult = renderBuf.withUnsafeMutableBufferPointer { ptr in
                    md_audio_render_mix_f32(outA.renderContext, 2, ptr.baseAddress, UInt32(blockFrames), dacUs)
                }
                try rustSyncExpectEqual(res.frames_written, UInt32(blockFrames), "local frames_written")
                let p = peakAbs(renderBuf)
                if p > localMaxPeak { localMaxPeak = p }
                if p > 0.05 && abs(res.sync_error_us) > abs(localWorstSyncErrUs) {
                    localWorstSyncErrUs = res.sync_error_us
                }
            }
            try rustSyncExpect(localMaxPeak > 0.25, "local sync render peak should be non-zero, got \(localMaxPeak)")
            try rustSyncExpect(abs(localWorstSyncErrUs) < 10_000, "local sync error out of bounds: \(localWorstSyncErrUs) us")

            // Render hostB remote output across playout timeline
            var remoteMaxPeak: Float = 0.0
            var remoteWorstSyncErrUs: Int32 = 0
            for b in 0..<45 {
                let dacUs = baseUs + Int64(b) * 5_000 + 10_000
                let res: MdRenderResult = renderBuf.withUnsafeMutableBufferPointer { ptr in
                    md_audio_render_mix_f32(outB.renderContext, 2, ptr.baseAddress, UInt32(blockFrames), dacUs)
                }
                try rustSyncExpectEqual(res.frames_written, UInt32(blockFrames), "remote frames_written")
                let p = peakAbs(renderBuf)
                if p > remoteMaxPeak { remoteMaxPeak = p }
                if p > 0.05 && abs(res.sync_error_us) > abs(remoteWorstSyncErrUs) {
                    remoteWorstSyncErrUs = res.sync_error_us
                }
            }
            try rustSyncExpect(remoteMaxPeak > 0.25, "remote render peak should be non-zero, got \(remoteMaxPeak)")
            try rustSyncExpect(abs(remoteWorstSyncErrUs) < 10_000, "remote sync error out of bounds: \(remoteWorstSyncErrUs) us")

            // Verify CoreAudioDirectedOutputSink Rust RT render hook works cleanly offline
            let sink = CoreAudioDirectedOutputSink(
                deviceId: AudioDeviceID(kAudioObjectUnknown),
                deviceUid: "test-rust-sink",
                isLoudspeaker: false
            )
            sink.attachRustRenderContext(outA.renderContext, endpointSlot: 2, hwLatencyUs: 10_000)
            try rustSyncExpect(sink.isRustRenderAttached, "sink should report rust render attached")
            var leftOut = [Float](repeating: 1.0, count: blockFrames)
            var rightOut = [Float](repeating: 1.0, count: blockFrames)
            leftOut.withUnsafeMutableBufferPointer { lPtr in
                rightOut.withUnsafeMutableBufferPointer { rPtr in
                    sink.renderFramesForTesting(left: lPtr.baseAddress!, right: rPtr.baseAddress!, frameCount: blockFrames)
                }
            }
            // No fresh audio queued at live wall clock -> clean silence, zero crash
            try rustSyncExpect(peakAbs(leftOut) <= 1e-6 && peakAbs(rightOut) <= 1e-6, "idle Rust sink should render clean silence")
            sink.detachRustRenderContext()
            try rustSyncExpect(!sink.isRustRenderAttached, "sink should report detached")
        }
    }

    check("级联增益 win:80 * mac:20 = 16% 与 hw_vol_controlled 防双重衰减校验") {
        func measureSteadyPeak(hwVolControlled: Bool) throws -> Float {
            let clock = DeterministicTestClock(startUs: 20_000_000)
            return try withExtendedLifetime(clock) {
                let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
                let rt = try RustAudioSyncRuntime(
                    hostId: "22222222-3333-4444-8555-666666666666",
                    hostName: "Gain-Test",
                    osTag: "macos",
                    nowMonoUsOverride: rustTestClockOverride,
                    callbackUserData: clockPtr
                )
                let cap = try rt.registerLocalEndpoint(
                    slot: 0,
                    isInput: true,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 5_000,
                    globalId: "\(rt.hostId)::cap"
                )
                let out = try rt.registerLocalEndpoint(
                    slot: 2,
                    isInput: false,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 10_000,
                    globalId: "\(rt.hostId)::out"
                )
                try rt.setRouteGain(
                    sourceHostShortId: rt.localHostShortId,
                    endpointSlot: 2,
                    hostVolPct: 80,
                    hostMuted: false,
                    outVolPct: 20,
                    outMuted: false,
                    hwVolControlled: hwVolControlled
                )

                var mda2Buf = [UInt8](repeating: 0, count: 8_192)
                let blockFrames = 240
                let baseUs = clock.nowUs
                for b in 0..<25 {
                    let ts = baseUs + Int64(b) * 5_000
                    clock.nowUs = ts
                    let sine = makeStereoSine(freqHz: 440.0, amplitude: 0.8, frames: blockFrames, startFrame: b * blockFrames)
                    _ = sine.withUnsafeBufferPointer { ptr in
                        md_audio_push_sys_capture_f32(cap.captureRing, ptr.baseAddress, UInt32(blockFrames), ts)
                    }
                    _ = try rt.pumpLocalCapture(sourceSlot: 0, localRenderSlot: 2, outMda2Buffer: &mda2Buf)
                }

                var renderBuf = [Float](repeating: 0.0, count: blockFrames * 2)
                var steadyPeak: Float = 0.0
                for b in 0..<30 {
                    let dacUs = baseUs + Int64(b) * 5_000 + 12_000
                    _ = renderBuf.withUnsafeMutableBufferPointer { ptr in
                        md_audio_render_mix_f32(out.renderContext, 2, ptr.baseAddress, UInt32(blockFrames), dacUs)
                    }
                    // Skip initial ramp-in blocks, measure steady state
                    if b >= 8 && b <= 20 {
                        let p = peakAbs(renderBuf)
                        if p > steadyPeak { steadyPeak = p }
                    }
                }
                return steadyPeak
            }
        }

        let swPeak = try measureSteadyPeak(hwVolControlled: false) // expected 0.8 * 0.80 * 0.20 = 0.128
        let hwPeak = try measureSteadyPeak(hwVolControlled: true)  // expected 0.8 * 0.80 = 0.640

        try rustSyncExpect(abs(swPeak - 0.128) < 0.025, "pure software cascaded gain 80%*20%=16% peak expected ~0.128, got \(swPeak)")
        try rustSyncExpect(abs(hwPeak - 0.640) < 0.050, "hw_vol_controlled gain 80% peak expected ~0.640, got \(hwPeak)")
        let ratio = hwPeak / max(swPeak, 1e-6)
        try rustSyncExpect(abs(ratio - 5.0) < 0.6, "expected hw/sw gain ratio ~5.0, got \(ratio)")
    }

    check("M2 统一时钟探针收敛 + MDC1 37 字节 PING/PONG 编码") {
        let clock = DeterministicTestClock(startUs: 1_000_000)
        try withExtendedLifetime(clock) {
            let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
            let rt = try RustAudioSyncRuntime(
                hostId: "33333333-4444-4555-8666-777777777777",
                hostName: "Clock-Test",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )

            // Simulate leader clock ahead by +50_000 us with 1_000 us RTT
            let trueOffset: Int64 = 50_000
            for i in 0..<8 {
                let t1 = 1_000_000 + Int64(i) * 50_000
                let t2 = t1 + trueOffset + 500
                let t3 = t2 + 100
                let t4 = t1 + 1_100
                clock.nowUs = t4
                try rt.feedClockProbe(t1: t1, t2: t2, t3: t3, t4: t4, nowMonoUs: t4)
            }

            let (unifiedUs, uncertaintyUs) = try rt.nowUnifiedUs()
            let localNow = clock.nowUs
            try rustSyncExpect(unifiedUs >= localNow, "unifiedUs \(unifiedUs) should be >= localNow \(localNow)")
            try rustSyncExpect(uncertaintyUs <= 5_000, "uncertainty should converge tightly, got \(uncertaintyUs) us")

            // Encode MDC1 PING and PONG probes
            let hmacKey = Data((0..<16).map { UInt8($0 + 1) })
            let ping = try rt.encodeMdc1Probe(dstShortId: 0x1234_5678, t1: 123_456, t2: 0, t3: 0, hmacKey: hmacKey)
            try rustSyncExpectEqual(ping.count, 37, "MDC1 PING length")
            try rustSyncExpectEqual(Array(ping.prefix(4)), [0x4D, 0x44, 0x43, 0x31], "MDC1 PING magic")

            let pong = try rt.encodeMdc1Probe(dstShortId: 0x1234_5678, t1: 123_456, t2: 200_000, t3: 200_100, hmacKey: hmacKey)
            try rustSyncExpectEqual(pong.count, 37, "MDC1 PONG length")
            try rustSyncExpectEqual(Array(pong.prefix(4)), [0x4D, 0x44, 0x43, 0x31], "MDC1 PONG magic")
            try rustSyncExpect(ping[4] != pong[4], "PING and PONG kind bytes must differ")
            try rustSyncExpect(ping.suffix(8) != pong.suffix(8), "PING and PONG HMAC tags must differ")
        }
    }

    check("Rust computeLegacyMda1Tag64 与 Swift AudioMediaWireCodec.computeAuthTag64 逐字节 100% 一致") {
        let sessionKey = Data([
            0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
            0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
        ])
        let header = AudioUdpFrameHeader(
            version: 1,
            isDtxHeartbeat: false,
            isEncrypted: false,
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: 240,
            sourceHostShortId: 0xDEADBEEF,
            seq: 42,
            captureMonotonicUs: 987_654_321
        )
        let prefix24 = try header.encodePrefix24()
        let payload = Data((0..<960).map { UInt8($0 & 0xFF) })

        let swiftTag = try AudioMediaWireCodec.computeAuthTag64(
            headerPrefix24: prefix24,
            payload: payload,
            sessionKey: sessionKey
        )
        let rustTag = try RustAudioSyncRuntime.computeLegacyMda1Tag64(
            key: sessionKey,
            headerPrefix24: prefix24,
            payload: payload
        )
        try rustSyncExpectEqual(rustTag, swiftTag, "non-empty payload MDA1 tag64")

        // Also check empty DTX heartbeat payload
        let dtxHeader = AudioUdpFrameHeader(
            version: 1,
            isDtxHeartbeat: true,
            isEncrypted: false,
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: 240,
            sourceHostShortId: 0xDEADBEEF,
            seq: 43,
            captureMonotonicUs: 987_659_321
        )
        let dtxPrefix24 = try dtxHeader.encodePrefix24()
        let swiftDtxTag = try AudioMediaWireCodec.computeAuthTag64(
            headerPrefix24: dtxPrefix24,
            payload: Data(),
            sessionKey: sessionKey
        )
        let rustDtxTag = try RustAudioSyncRuntime.computeLegacyMda1Tag64(
            key: sessionKey,
            headerPrefix24: dtxPrefix24,
            payload: Data()
        )
        try rustSyncExpectEqual(rustDtxTag, swiftDtxTag, "empty DTX payload MDA1 tag64")
    }

    check("20 ms Log-Chirp 声学标定端到端跑通（模拟 35 ms 环回延迟 -> GCC-PHAT 收敛成功）") {
        let clock = DeterministicTestClock(startUs: 30_000_000)
        try withExtendedLifetime(clock) {
            let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
            let rt = try RustAudioSyncRuntime(
                hostId: "44444444-5555-4666-8777-888888888888",
                hostName: "Chirp-Test",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )
            let out = try rt.registerLocalEndpoint(
                slot: 2,
                isInput: false,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 10_000,
                globalId: "\(rt.hostId)::calib-out"
            )

            try rt.startChirpCalibration(renderSlot: 2)
            try rustSyncExpectEqual(rt.pollCalibrationResult(), .inProgress, "in progress before chirp rendered")

            // Render 60 ms (12 blocks x 240 frames) so the 20 ms (960-sample) chirp plays completely
            let blockFrames = 240
            let txDacStartUs: Int64 = 30_010_000
            var renderedMono: [Float] = []
            renderedMono.reserveCapacity(12 * blockFrames)
            var stereoBlock = [Float](repeating: 0.0, count: blockFrames * 2)
            for b in 0..<12 {
                let dacUs = txDacStartUs + Int64(b) * 5_000
                _ = stereoBlock.withUnsafeMutableBufferPointer { ptr in
                    md_audio_render_mix_f32(out.renderContext, 2, ptr.baseAddress, UInt32(blockFrames), dacUs)
                }
                for f in 0..<blockFrames {
                    renderedMono.append(stereoBlock[f * 2])
                }
            }
            try rustSyncExpect(peakAbs(renderedMono) > 0.05, "chirp render output must be non-zero")

            // Build 500 ms mono mic capture with simulated 35 ms (1680 samples) acoustic propagation delay
            let simulatedDelaySamples = 1_680 // 35.0 ms @ 48 kHz
            let totalRecSamples = 24_000      // 500 ms (> 400 ms post-chirp window)
            var micCapture = [Float](repeating: 0.0, count: totalRecSamples)
            for i in 0..<renderedMono.count {
                let dst = simulatedDelaySamples + i
                if dst < totalRecSamples {
                    micCapture[dst] = renderedMono[i] * 0.5
                }
            }

            try rt.feedCalibrationCapture(samples: micCapture, captureMonoUs: txDacStartUs)

            let poll = rt.pollCalibrationResult()
            switch poll {
            case .completed(let delayUs, let snrDb):
                try rustSyncExpect(
                    abs(delayUs - 35_000) <= 2_500,
                    "expected calibrated delay ~35000 us, got \(delayUs) us (snr=\(snrDb) dB)"
                )
                try rustSyncExpect(snrDb > 10.0, "expected strong chirp SNR > 10 dB, got \(snrDb)")
            case .inProgress:
                throw RustAudioSyncTestFailure(description: "chirp calibration unexpectedly still inProgress")
            case .failed:
                throw RustAudioSyncTestFailure(description: "chirp calibration unexpectedly failed")
            }

            // Also verify user acoustic offset clamping (+/- 250 ms)
            try rt.setUserAcousticOffsetMs(endpointSlot: 2, offsetMs: 12.5)
            try rt.setUserAcousticOffsetMs(endpointSlot: 2, offsetMs: -300.0)
        }
    }

    check("CoreAudioLatencyProbe 在本机默认音频与无效设备上安全运行且帧率换算正确") {
        let invalid = CoreAudioLatencyProbe.probe(deviceId: AudioDeviceID(kAudioObjectUnknown), isInput: false)
        try rustSyncExpectEqual(invalid.totalFrames, 0, "unknown device frames")
        try rustSyncExpectEqual(invalid.totalLatencyUs, 0, "unknown device latency us")

        let synthetic = CoreAudioLatencyMeasurement(
            deviceId: 1,
            isInput: false,
            deviceLatencyFrames: 120,
            streamLatencyFrames: 48,
            safetyOffsetFrames: 72,
            bufferFrameSize: 240,
            sampleRateHz: 48_000.0
        )
        try rustSyncExpectEqual(synthetic.totalFrames, 480, "totalFrames = 120+48+72+240")
        try rustSyncExpectEqual(synthetic.totalLatencyUs, 10_000, "480 frames @ 48kHz = 10000 us")

        // Live host default output / input probe must never crash (headless hosts may return nil)
        if let defaultOut = CoreAudioLatencyProbe.probeDefaultOutput() {
            try rustSyncExpect(defaultOut.sampleRateHz >= 8_000.0, "default output sampleRate valid")
            try rustSyncExpect(defaultOut.totalLatencyUs < 5_000_000, "default output latency plausible")
        }
        if let defaultIn = CoreAudioLatencyProbe.probeDefaultInput() {
            try rustSyncExpect(defaultIn.sampleRateHz >= 8_000.0, "default input sampleRate valid")
            try rustSyncExpect(defaultIn.totalLatencyUs < 5_000_000, "default input latency plausible")
        }
    }

    check("Rust 输出槽位回收支持超过 14 个不同设备轮换且硬件时间戳换算稳定") {
        let rt = try RustAudioSyncRuntime(
            hostId: "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58",
            hostName: "SlotRecycleTest"
        )
        defer { rt.shutdown() }

        for i in 0..<24 {
            let gid = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58::ep-\(i)"
            let handles = try rt.ensureOutputEndpointSlot(globalId: gid, initialHwLatencyUs: 8_000)
            try rustSyncExpect(handles.endpointSlot >= RustAudioSyncRuntime.firstOutputRenderSlot, "slot >= 2")
            try rustSyncExpect(handles.endpointSlot < RustAudioSyncRuntime.maxAudioEndpoints, "slot < 16")
            rt.releaseOutputEndpointSlot(globalId: gid)
            try rustSyncExpect(rt.outputSlot(forGlobalId: gid) == nil, "released slot removed")
        }

        let tb = rustRtQueryMachTimebase()
        let nowCont = rustRtNowMonotonicMicros(numer: tb.numer, denom: tb.denom)
        let convNow = rustRtHostTimeToMonotonicMicros(
            hostTime: mach_absolute_time(),
            numer: tb.numer,
            denom: tb.denom
        )
        try rustSyncExpect(abs(convNow - nowCont) < 5_000, "hostTime->monotonic delta < 5ms")
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustAudioSync 集成测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustAudioSync 集成测试失败\n", stderr)
        exit(1)
    }
}
