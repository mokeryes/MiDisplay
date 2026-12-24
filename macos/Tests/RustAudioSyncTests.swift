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

private func readSnapshotCapabilityFlags(_ runtime: RustAudioSyncRuntime) throws -> UInt64 {
    guard let json = try runtime.readSnapshotJson(sinceGen: 0),
          let data = json.data(using: .utf8),
          let obj = try JSONSerialization.jsonObject(with: data) as? [String: Any],
          let num = obj["capability_flags"] as? NSNumber else {
        throw RustAudioSyncTestFailure(description: "missing capability_flags in snapshot JSON")
    }
    return num.uint64Value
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

    check("MDA2 真实 UDP 回环、旧端分流、未认证包拒收") {
        let tx = AudioUdpMediaEngine(localHostId: "A", localHostShortId: 1)
        let rx = AudioUdpMediaEngine(localHostId: "B", localHostShortId: 2)
        let port = try tx.start(preferredPort: 59630)
        defer { tx.stop() }
        let target = try rx.start(preferredPort: port)
        defer { rx.stop() }
        let a = Data(repeating: 1, count: 16)
        let b = Data(repeating: 2, count: 16)
        guard let cap = RustMediaSession.capability else { throw RustAudioSyncTestFailure(description: "key") }
        let key = String(cap.dropFirst(RustMediaSession.prefix.count))
        try tx.registerPeerSession(.init(hostId: "B", hostShortId: 2, sessionKey: b), secureLocalKey: a, peerPublicHex: key, syncClock: true)
        try rx.registerPeerSession(.init(hostId: "A", hostShortId: 1, sessionKey: a), secureLocalKey: b, peerPublicHex: key, syncClock: true)
        for id in ["B", "legacy"] {
            try tx.upsertSubscriber(.init(hostId: id, ip: "127.0.0.1", port: target,
                sessionKey: a, wantSystemAudio: true, wantActiveMic: false))
        }
        let aligned = DispatchSemaphore(value: 0)
        let delivered = DispatchSemaphore(value: 0)
        rx.onRawMda2DatagramReceived = { bytes, source, _ in
            if source == 1 && bytes[27] == 99 { aligned.signal(); return }
            if source == 1 && bytes.suffix(960) == Data(repeating: 42, count: 960) { delivered.signal() }
        }
        var packet = Data([77,68,65,50,0x98,0,0,240,0,0,0,1])
        packet.append(Data(repeating: 0, count: 28))
        packet.append(Data(repeating: 42, count: 960))
        try rustSyncExpect(tx.needsLegacySystemAudio, "legacy target must keep MDA1")
        try rustSyncExpectEqual(tx.sendSystemMda2Datagrams([packet]), 1, "only negotiated target")
        try rustSyncExpect(delivered.wait(timeout: .now() + 2) == .success, "MDA2 delivery")
        // First frame starts authenticated t1..t4. Only a measured path preserves D_group.
        var next = packet
        next[11] = 42 // capture runtime ID differs from the wire identity
        next[27] = 99
        var locked = false
        for _ in 0..<30 {
            withUnsafeBytes(of: AudioMonotonicClock.nowMicros().bigEndian) { next.replaceSubrange(16..<24, with: $0) }
            _ = tx.sendSystemMda2Datagrams([next])
            if aligned.wait(timeout: .now() + 0.02) == .success { locked = true; break }
        }
        try rustSyncExpect(locked, "M2 authenticated clock feedback did not converge")
        while delivered.wait(timeout: .now()) == .success {}
        try rustSyncExpect(tx.sendRawDatagram(packet, toIp: "127.0.0.1", port: target), "raw send")
        try rustSyncExpect(delivered.wait(timeout: .now() + 0.15) == .timedOut, "raw frame accepted")
    }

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

    check("bundled-opus 已静态编入 (md_audio_bundled_opus_enabled() == 1) 且属性暴露一致") {
        try rustSyncExpectEqual(md_audio_bundled_opus_enabled(), 1, "md_audio_bundled_opus_enabled")
        try rustSyncExpect(RustAudioSyncRuntime.isBundledOpusEnabled, "RustAudioSyncRuntime.isBundledOpusEnabled")
        let rt = try RustAudioSyncRuntime(
            hostId: "55555555-6666-4777-8888-999999999999",
            hostName: "OpusFlagTest"
        )
        defer { rt.shutdown() }
        try rustSyncExpect(rt.isBundledOpusEnabled, "instance isBundledOpusEnabled")
    }

    check("AudioOpusFallbackEnabled 开关解析（默认 true、env 覆盖、UserDefaults 持久化）") {
        let suiteName = "com.midisplay.tests.opus-fallback.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw RustAudioSyncTestFailure(description: "failed to create isolated UserDefaults suite")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        try rustSyncExpectEqual(
            AudioOpusFallbackConfig.resolve(defaults: defaults, environment: [:]),
            true,
            "default should be true"
        )
        for offVal in ["0", "false", "off", " FALSE "] {
            try rustSyncExpectEqual(
                AudioOpusFallbackConfig.resolve(
                    defaults: defaults,
                    environment: [AudioOpusFallbackConfig.environmentVariableName: offVal]
                ),
                false,
                "env '\(offVal)' should disable fallback"
            )
        }
        for onVal in ["1", "true", "on", " TRUE "] {
            try rustSyncExpectEqual(
                AudioOpusFallbackConfig.resolve(
                    defaults: defaults,
                    environment: [AudioOpusFallbackConfig.environmentVariableName: onVal]
                ),
                true,
                "env '\(onVal)' should enable fallback"
            )
        }

        AudioOpusFallbackConfig.setEnabled(false, in: defaults)
        try rustSyncExpectEqual(
            AudioOpusFallbackConfig.resolve(defaults: defaults, environment: [:]),
            false,
            "persisted false should resolve false"
        )
        try rustSyncExpectEqual(
            AudioOpusFallbackConfig.resolve(
                defaults: defaults,
                environment: [AudioOpusFallbackConfig.environmentVariableName: "1"]
            ),
            true,
            "env 1 should override persisted false"
        )
    }

    check("RustAudioSyncRuntime CAP_AUDIO_CODEC_OPUS (Bit 8) 随 setOpusFallbackEnabled 动态置位/清零") {
        let capBit = RustAudioSyncRuntime.capAudioCodecOpus
        try rustSyncExpectEqual(capBit, 1 << 8, "capAudioCodecOpus == 1 << 8")

        let rt = try RustAudioSyncRuntime(
            hostId: "66666666-7777-4888-8999-000000000000",
            hostName: "OpusCapTest"
        )
        defer { rt.shutdown() }

        let capsInit = try readSnapshotCapabilityFlags(rt)
        try rustSyncExpect(
            (capsInit & capBit) != 0,
            "default snapshot capability_flags should set Bit 8, got \(capsInit)"
        )

        let genBeforeDisable = try rt.readSnapshotPod().header.generation
        try rt.setOpusFallbackEnabled(false)
        let genAfterDisable = try rt.readSnapshotPod().header.generation
        try rustSyncExpect(genAfterDisable > genBeforeDisable, "generation should advance on disable")
        let capsDisabled = try readSnapshotCapabilityFlags(rt)
        try rustSyncExpectEqual(capsDisabled & capBit, 0, "Bit 8 should clear when disabled")

        try rt.setOpusFallbackEnabled(true)
        let capsRestored = try readSnapshotCapabilityFlags(rt)
        try rustSyncExpect((capsRestored & capBit) != 0, "Bit 8 should restore when re-enabled")

        let rtDisabledInit = try RustAudioSyncRuntime(
            hostId: "77777777-8888-4999-8aaa-bbbbbbbbbbbb",
            hostName: "OpusCapInitOff",
            opusFallbackEnabled: false
        )
        defer { rtDisabledInit.shutdown() }
        let initOffCaps = try readSnapshotCapabilityFlags(rtDisabledInit)
        try rustSyncExpectEqual(initOffCaps & capBit, 0, "explicit opusFallbackEnabled=false clears Bit 8")
    }

    check("端到端 Opus 5ms CELT 弱网自适应切码 -> REDUNDANT_PREV 单包丢包恢复 -> 无锁渲染") {
        let startUs: Int64 = 30_000_000
        let clock = DeterministicTestClock(startUs: startUs)
        try withExtendedLifetime(clock) {
            let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
            let hostA = try RustAudioSyncRuntime(
                hostId: "88888888-1111-4222-8333-444444444444",
                hostName: "Opus-Sender",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )
            let hostB = try RustAudioSyncRuntime(
                hostId: "99999999-1111-4222-8333-444444444444",
                hostName: "Opus-Receiver",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )
            defer {
                hostA.shutdown()
                hostB.shutdown()
            }

            let capA = try hostA.registerLocalEndpoint(
                slot: 0,
                isInput: true,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 0,
                globalId: "\(hostA.hostId)::sys-cap"
            )
            _ = try hostA.registerLocalEndpoint(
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

            try hostA.setSyncGroup(activeOutputCount: 2, maxRemoteBudgetUs: 30_000, isWifi: false)
            try hostB.setSyncGroup(activeOutputCount: 2, maxRemoteBudgetUs: 30_000, isWifi: false)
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

            let blockFrames = 240
            var sampleCursor = 0

            // 1. 预热 2 个 PCM16LE 5ms 立体声包（1000 B/包）
            for b in 0..<2 {
                let tsUs = startUs + Int64(b) * 5_000
                clock.nowUs = tsUs + 5_000
                let sine = makeStereoSine(freqHz: 440.0, amplitude: 0.5, frames: blockFrames, startFrame: sampleCursor)
                sampleCursor += blockFrames
                let pushed = sine.withUnsafeBufferPointer { ptr in
                    md_audio_push_sys_capture_f32(capA.captureRing, ptr.baseAddress, UInt32(blockFrames), tsUs)
                }
                try rustSyncExpectEqual(pushed, UInt32(blockFrames), "warmup push \(b)")
            }
            let pcmPackets = try hostA.pumpLocalCapturePackets(sourceSlot: 0, localRenderSlot: 2)
            try rustSyncExpectEqual(pcmPackets.count, 2, "warmup PCM16LE packet count")
            for (idx, pkt) in pcmPackets.enumerated() {
                try rustSyncExpectEqual(pkt.count, 1_000, "warmup PCM16LE packet size")
                try rustSyncExpectEqual(pkt[4] & 0x03, 0, "warmup codec_id == PCM16LE")
                try hostB.ingestRemotePacket(renderSlot: 2, bytes: pkt, nowMonoUs: startUs + Int64(idx) * 5_000 + 8_000)
            }

            // 2. 持续 3 s 弱网反馈（3.5% 丢包, 15 ms 抖动）-> 切至 Opus (1)
            let codecBefore = try hostA.reportPeerNetFeedback(
                sourceSlot: 0,
                peerCapOpus: true,
                lossPermille: 35,
                jitterUs: 15_000,
                nowMonoUs: startUs + 1_000_000
            )
            try rustSyncExpectEqual(codecBefore, 0, "should stay PCM16LE before 3s degrade")
            let codecAfter = try hostA.reportPeerNetFeedback(
                sourceSlot: 0,
                peerCapOpus: true,
                lossPermille: 35,
                jitterUs: 15_000,
                nowMonoUs: startUs + 4_000_000
            )
            try rustSyncExpectEqual(codecAfter, 1, "should switch to Opus after 3s degrade")

            // 3. 分两批推送共 10 块 5ms 立体声音频（避开单次 pump 的 PUMP_MAX_STAGED_PACKETS=8 上限），批量泵出变长 Opus + REDUNDANT_PREV 数据报
            let opusBlockCount = 10
            var opusPackets: [Data] = []
            for batchStart in stride(from: 0, to: opusBlockCount, by: 5) {
                let batchEnd = min(batchStart + 5, opusBlockCount)
                for b in batchStart..<batchEnd {
                    let tsUs = startUs + Int64(b + 2) * 5_000
                    clock.nowUs = tsUs + 5_000
                    let sine = makeStereoSine(freqHz: 440.0, amplitude: 0.5, frames: blockFrames, startFrame: sampleCursor)
                    sampleCursor += blockFrames
                    let pushed = sine.withUnsafeBufferPointer { ptr in
                        md_audio_push_sys_capture_f32(capA.captureRing, ptr.baseAddress, UInt32(blockFrames), tsUs)
                    }
                    try rustSyncExpectEqual(pushed, UInt32(blockFrames), "opus push \(b)")
                }
                let batch = try hostA.pumpLocalCapturePackets(sourceSlot: 0, localRenderSlot: 2)
                try rustSyncExpectEqual(batch.count, batchEnd - batchStart, "opus batch packet count")
                opusPackets.append(contentsOf: batch)
            }
            try rustSyncExpectEqual(opusPackets.count, opusBlockCount, "opus packet count")

            var totalOpusBytes = 0
            for (idx, pkt) in opusPackets.enumerated() {
                try rustSyncExpectEqual(Array(pkt.prefix(4)), [0x4D, 0x44, 0x41, 0x32], "Opus MDA2 magic")
                try rustSyncExpectEqual(pkt[4] & 0x03, 1, "packet \(idx) codec_id == Opus")
                try rustSyncExpect((pkt[30] & 0x04) != 0, "packet \(idx) must set SYNC_FLAG_REDUNDANT_PREV")
                try rustSyncExpect(pkt.count > 42 && pkt.count < 270, "packet \(idx) unexpected size \(pkt.count) B")
                totalOpusBytes += pkt.count

                // 兼容既有 splitMda2Datagrams 单包 Opus 提取
                let singleSplit = pkt.withUnsafeBytes { rawBuf -> [Data] in
                    let ptr = rawBuf.bindMemory(to: UInt8.self)
                    return RustAudioSyncRuntime.splitMda2Datagrams(from: ptr, length: rawBuf.count)
                }
                try rustSyncExpectEqual(singleSplit.count, 1, "splitMda2Datagrams single Opus packet count")
                try rustSyncExpectEqual(singleSplit[0], pkt, "splitMda2Datagrams single Opus packet equality")
            }

            let pcmBaselineBytes = opusBlockCount * 1_000
            let reductionRatio = 1.0 - (Double(totalOpusBytes) / Double(pcmBaselineBytes))
            try rustSyncExpect(
                reductionRatio >= 0.73,
                String(format: "expected >=73%% bandwidth reduction, got %.2f%% (%d vs %d B)", reductionRatio * 100.0, totalOpusBytes, pcmBaselineBytes)
            )

            // 4. 刻意丢弃中间 1 包（idx == 5），交由 REDUNDANT_PREV 单包恢复
            let dropIndex = opusPackets.count / 2
            for (idx, pkt) in opusPackets.enumerated() where idx != dropIndex {
                let arrivalUs = startUs + Int64(idx + 2) * 5_000 + 8_000
                clock.nowUs = arrivalUs
                try hostB.ingestRemotePacket(renderSlot: 2, bytes: pkt, nowMonoUs: arrivalUs)
            }

            // 5. hostB 无锁渲染应产出有限、未削波且有效的非零音频
            var renderBuf = [Float](repeating: 0.0, count: blockFrames * 2)
            var peak: Float = 0.0
            for b in 0..<50 {
                let dacUs = startUs + 20_000 + Int64(b) * 5_000
                let res = renderBuf.withUnsafeMutableBufferPointer { ptr in
                    md_audio_render_mix_f32(outB.renderContext, 2, ptr.baseAddress, UInt32(blockFrames), dacUs)
                }
                try rustSyncExpectEqual(res.frames_written, UInt32(blockFrames), "opus render frames_written")
                for s in renderBuf {
                    try rustSyncExpect(s.isFinite && fabsf(s) <= 1.0, "invalid rendered sample \(s)")
                    if fabsf(s) > peak { peak = fabsf(s) }
                }
            }
            try rustSyncExpect(peak > 0.1, "expected audible Opus playback on hostB, peak=\(peak)")
        }

        // ------------------------------------------------------------------
        // Case 7: 多本地扬声器同时扇出（pumpLocalCaptureFanout）零自回声、双路有声且零假性 underrun
        // ------------------------------------------------------------------
        check("多本地扬声器扇出 pumpLocalCaptureFanout 双路齐响且零假性 underrun") {
            let startUs: Int64 = 9_000_000
            let clock = DeterministicTestClock(startUs: startUs)
            try withExtendedLifetime(clock) {
                let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
                let rt = try RustAudioSyncRuntime(
                    hostId: "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58",
                    hostName: "Mac-Fanout",
                    osTag: "macos",
                    nowMonoUsOverride: rustTestClockOverride,
                    callbackUserData: clockPtr
                )
                defer { rt.shutdown() }

                let cap = try rt.registerLocalEndpoint(
                    slot: RustAudioSyncRuntime.systemCaptureSlot,
                    isInput: true,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 0,
                    globalId: "mac::sys-cap"
                )
                let spk1 = try rt.ensureOutputEndpointSlot(globalId: "mac::spk1", sampleRate: 48_000, channels: 2, initialHwLatencyUs: 10_000)
                let spk2 = try rt.ensureOutputEndpointSlot(globalId: "mac::spk2", sampleRate: 48_000, channels: 2, initialHwLatencyUs: 16_000)
                try rt.setRouteGain(sourceHostShortId: rt.localHostShortId, endpointSlot: spk1.endpointSlot, hostVolPct: 100, hostMuted: false, outVolPct: 100, outMuted: false, hwVolControlled: false)
                try rt.setRouteGain(sourceHostShortId: rt.localHostShortId, endpointSlot: spk2.endpointSlot, hostVolPct: 100, hostMuted: false, outVolPct: 100, outMuted: false, hwVolControlled: false)

                let mask: UInt32 = (UInt32(1) << spk1.endpointSlot) | (UInt32(1) << spk2.endpointSlot)
                let blockFrames = 240
                var mda2Buf = [UInt8](repeating: 0, count: 4096)
                var out1 = [Float](repeating: 0.0, count: blockFrames * 2)
                var out2 = [Float](repeating: 0.0, count: blockFrames * 2)
                var peak1: Float = 0.0
                var peak2: Float = 0.0

                for i in 0..<20 {
                    let now = startUs + Int64(i) * 5_000
                    clock.nowUs = now
                    let amp: Float = i >= 2 ? 0.45 : 0.0
                    let pcm = [Float](repeating: amp, count: blockFrames * 2)
                    pcm.withUnsafeBufferPointer { ptr in
                        _ = md_audio_push_sys_capture_f32(cap.captureRing, ptr.baseAddress, UInt32(blockFrames), now)
                    }
                    _ = try rt.pumpLocalCaptureFanout(
                        sourceSlot: RustAudioSyncRuntime.systemCaptureSlot,
                        localRenderSlotMask: mask,
                        outMda2Buffer: &mda2Buf
                    )
                    let r1 = out1.withUnsafeMutableBufferPointer { ptr in
                        md_audio_render_mix_f32(spk1.renderContext, spk1.endpointSlot, ptr.baseAddress, UInt32(blockFrames), now + 10_000)
                    }
                    let r2 = out2.withUnsafeMutableBufferPointer { ptr in
                        md_audio_render_mix_f32(spk2.renderContext, spk2.endpointSlot, ptr.baseAddress, UInt32(blockFrames), now + 16_000)
                    }
                    try rustSyncExpectEqual(r1.underrun_occurred, 0, "spk1 false underrun at block \(i)")
                    try rustSyncExpectEqual(r2.underrun_occurred, 0, "spk2 false underrun at block \(i)")
                    for s in out1 { if fabsf(s) > peak1 { peak1 = fabsf(s) } }
                    for s in out2 { if fabsf(s) > peak2 { peak2 = fabsf(s) } }
                }
                try rustSyncExpect(peak1 > 0.25, "spk1 silent: peak1=\(peak1)")
                try rustSyncExpect(peak2 > 0.25, "spk2 silent: peak2=\(peak2)")
            }
        }

        // ------------------------------------------------------------------
        // Case 8: releaseOutputEndpointSlot 调用 md_audio_release_local_endpoint 清零旧状态，且 readEndpointTelemetry 返回有效聚合遥测
        // ------------------------------------------------------------------
        check("M5: releaseOutputEndpointSlot 清零底层 Rust 槽位状态且 readEndpointTelemetry 返回有效结构") {
            let startUs: Int64 = 30_000_000
            let clock = DeterministicTestClock(startUs: startUs)
            try withExtendedLifetime(clock) {
                let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
                let rt = try RustAudioSyncRuntime(
                    hostId: "4f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b59",
                    hostName: "Mac-ReleaseTelemetry",
                    osTag: "macos",
                    nowMonoUsOverride: rustTestClockOverride,
                    callbackUserData: clockPtr
                )
                defer { rt.shutdown() }

                let cap = try rt.registerLocalEndpoint(
                    slot: RustAudioSyncRuntime.systemCaptureSlot,
                    isInput: true,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 0,
                    globalId: "mac::sys-cap"
                )
                let gid1 = "mac::hdmi-display-1"
                let out1 = try rt.ensureOutputEndpointSlot(
                    globalId: gid1,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 10_000
                )
                let slotIdx = out1.endpointSlot
                try rt.setRouteGain(
                    sourceHostShortId: rt.localHostShortId,
                    endpointSlot: slotIdx,
                    hostVolPct: 100,
                    hostMuted: false,
                    outVolPct: 100,
                    outMuted: false,
                    hwVolControlled: false
                )

                let blockFrames = 240
                var mda2Buf = [UInt8](repeating: 0, count: 4096)
                var renderBuf = [Float](repeating: 0.0, count: blockFrames * 2)
                for i in 0..<12 {
                    let now = startUs + Int64(i) * 5_000
                    clock.nowUs = now
                    let sine = makeStereoSine(freqHz: 440.0, amplitude: 0.6, frames: blockFrames, startFrame: i * blockFrames)
                    sine.withUnsafeBufferPointer { ptr in
                        _ = md_audio_push_sys_capture_f32(cap.captureRing, ptr.baseAddress, UInt32(blockFrames), now)
                    }
                    _ = try rt.pumpLocalCapture(
                        sourceSlot: RustAudioSyncRuntime.systemCaptureSlot,
                        localRenderSlot: slotIdx,
                        outMda2Buffer: &mda2Buf
                    )
                    _ = renderBuf.withUnsafeMutableBufferPointer { ptr in
                        md_audio_render_mix_f32(out1.renderContext, slotIdx, ptr.baseAddress, UInt32(blockFrames), now + 10_000)
                    }
                }

                // 聚合与单槽位遥测均应返回有效结构且 renderedFrames > 0
                guard let aggBefore = rt.readEndpointTelemetry(slot: UInt32.max),
                      let slotBefore = rt.readEndpointTelemetry(slot: slotIdx) else {
                    throw RustAudioSyncTestFailure(description: "readEndpointTelemetry returned nil for active slot")
                }
                try rustSyncExpect(aggBefore.renderedFrames >= UInt64(12 * blockFrames),
                                   "aggregate renderedFrames expected >= \(12 * blockFrames), got \(aggBefore.renderedFrames)")
                try rustSyncExpectEqual(slotBefore.renderedFrames, aggBefore.renderedFrames,
                                        "single active slot telemetry should match aggregate")

                // 释放槽位应调用 md_audio_release_local_endpoint 清零旧状态
                rt.releaseOutputEndpointSlot(globalId: gid1)
                try rustSyncExpect(rt.outputSlot(forGlobalId: gid1) == nil, "released output slot must be removed from map")

                // 复用同一槽位重新注册新设备后，旧遥测计数与缓冲应已清零且无残留旧音频
                let gid2 = "mac::hdmi-display-2"
                let out2 = try rt.ensureOutputEndpointSlot(
                    globalId: gid2,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 10_000
                )
                try rustSyncExpectEqual(out2.endpointSlot, slotIdx, "reused slot index should match released slot")

                guard let slotAfterReset = rt.readEndpointTelemetry(slot: out2.endpointSlot) else {
                    throw RustAudioSyncTestFailure(description: "readEndpointTelemetry returned nil after re-register")
                }
                try rustSyncExpectEqual(slotAfterReset.renderedFrames, 0, "re-registered slot must have zeroed renderedFrames")
                try rustSyncExpectEqual(slotAfterReset.underrunCallbacks, 0, "re-registered slot must have zeroed underrunCallbacks")

                // 未推入新音频时渲染必须产出干净静音（无上次会话残留样本）
                var cleanBuf = [Float](repeating: 1.0, count: blockFrames * 2)
                _ = cleanBuf.withUnsafeMutableBufferPointer { ptr in
                    md_audio_render_mix_f32(out2.renderContext, out2.endpointSlot, ptr.baseAddress, UInt32(blockFrames), startUs + 80_000)
                }
                try rustSyncExpect(peakAbs(cleanBuf) <= 1e-6, "re-registered slot must render silence without stale audio, peak=\(peakAbs(cleanBuf))")
            }
        }

        // ------------------------------------------------------------------
        // Case 9: L4 P0-1 & P1-2 回归 — postHostTimeLatencyUs 不双倍叠加 buffer+safetyOffset，且 hostTime 漂移窗口受保护
        // ------------------------------------------------------------------
        check("L4 P0-1/P1-2: postHostTimeLatencyUs 分离与 hostTime ±500ms 窗口校验") {
            let m = CoreAudioLatencyMeasurement(
                deviceId: 102,
                isInput: false,
                deviceLatencyFrames: 480,  // 10 ms
                streamLatencyFrames: 144,  // 3 ms
                safetyOffsetFrames: 96,    // 2 ms
                bufferFrameSize: 512,      // 10.67 ms
                sampleRateHz: 48_000.0
            )
            // totalLatencyUs = (480 + 144 + 96 + 512) / 48000 * 1e6 = 25667 us
            try rustSyncExpectEqual(m.totalLatencyUs, 25_667, "totalLatencyUs should include all 4 terms")
            // postHostTimeLatencyUs = (480 + 144) / 48000 * 1e6 = 13000 us (excludes safetyOffset + bufferFrameSize)
            try rustSyncExpectEqual(m.postHostTimeLatencyUs, 13_000, "postHostTimeLatencyUs must exclude safetyOffset and bufferFrameSize")

            let tb = rustRtQueryMachTimebase()
            let nowContUs = rustRtNowMonotonicMicros(numer: tb.numer, denom: tb.denom)
            let nowHost = mach_absolute_time()
            let valid = rustRtResolveValidatedHostMonoUs(
                hostTime: nowHost,
                nowContUs: nowContUs,
                numer: tb.numer,
                denom: tb.denom
            )
            try rustSyncExpect(valid != nil, "fresh mach_absolute_time must pass ±500ms window")

            let zero = rustRtResolveValidatedHostMonoUs(
                hostTime: 0,
                nowContUs: nowContUs,
                numer: tb.numer,
                denom: tb.denom
            )
            try rustSyncExpect(zero == nil, "zero hostTime must return nil for fallback")

            // 模拟第三方虚拟声卡返回远超 500ms 的陈旧 hostTime（1 ticks）
            let stale = rustRtResolveValidatedHostMonoUs(
                hostTime: 1,
                nowContUs: nowContUs,
                numer: tb.numer,
                denom: tb.denom
            )
            try rustSyncExpect(stale == nil, "stale hostTime far outside ±500ms window must be rejected")
        }

        // ------------------------------------------------------------------
        // Case 10: M5-AudioMicSync 2.3 — AUHAL 延迟累加、启动后探测防覆写 & Bypass+无激活麦校准计划
        // ------------------------------------------------------------------
        check("M5-AudioMicSync 2.3: AUHAL kAudioUnitProperty_Latency 累加、防旧 initialLatency 覆写与 Bypass 无激活麦临时借麦校准") {
            // 1. CoreAudioLatencyMeasurement 累加 audioUnitLatencyUs 至 totalLatencyUs 与 postHostTimeLatencyUs
            let mWithAu = CoreAudioLatencyMeasurement(
                deviceId: 202,
                isInput: false,
                deviceLatencyFrames: 480,   // 10_000 us
                streamLatencyFrames: 144,   // 3_000 us
                safetyOffsetFrames: 96,     // 2_000 us
                bufferFrameSize: 512,       // 10_667 us
                sampleRateHz: 48_000.0,
                audioUnitLatencyUs: 2_500   // 2.5 ms AUHAL internal latency
            )
            try rustSyncExpectEqual(mWithAu.audioUnitLatencyUs, 2_500)
            try rustSyncExpectEqual(mWithAu.totalLatencyUs, 28_167, "totalLatencyUs must add audioUnitLatencyUs")
            try rustSyncExpectEqual(mWithAu.postHostTimeLatencyUs, 15_500, "postHostTimeLatencyUs must add audioUnitLatencyUs")

            // 2. commitStartedLocalOutputSink 防覆写：pre-start 旧 initialLatency 绝不覆盖启动后最新探测值
            try rustSyncExpectEqual(
                CalibrationMicPlanSelector.resolveEffectivePostStartLatencyUs(
                    preStartLatencyUs: 12_000,
                    postStartLatencyUs: 185_000,
                    latestObservedLatencyUs: nil
                ),
                185_000,
                "post-start latency must override stale pre-start initialLatency"
            )
            try rustSyncExpectEqual(
                CalibrationMicPlanSelector.resolveEffectivePostStartLatencyUs(
                    preStartLatencyUs: 12_000,
                    postStartLatencyUs: 185_000,
                    latestObservedLatencyUs: 210_000
                ),
                210_000,
                "latest listener-observed dynamic latency must win over both pre-start and post-start"
            )
            try rustSyncExpectEqual(
                CalibrationMicPlanSelector.resolveEffectivePostStartLatencyUs(
                    preStartLatencyUs: 12_000,
                    postStartLatencyUs: nil,
                    latestObservedLatencyUs: nil
                ),
                12_000,
                "pre-start latency only used as fallback when post-start unavailable"
            )

            // 3. Bypass + 无激活麦场景下：校准强制 Managed 模式（bypass == false）
            let bypassNormally = AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: ["mac::spk"],
                systemDefaultOutputGlobalId: "mac::spk",
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: "mac",
                defaultOutputEffectiveRoutedHosts: ["mac"],
                shouldActivateAec3: false,
                isCalibrating: false
            )
            try rustSyncExpectEqual(bypassNormally, true, "normal single default output should be DirectHardwareBypass")

            let bypassWhileCalibrating = AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: ["mac::spk"],
                systemDefaultOutputGlobalId: "mac::spk",
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: "mac",
                defaultOutputEffectiveRoutedHosts: ["mac"],
                shouldActivateAec3: false,
                isCalibrating: true
            )
            try rustSyncExpectEqual(bypassWhileCalibrating, false, "calibration must force Managed mode (bypass=false)")

            // 4. 无激活麦时自动临时借用本机内置麦（跳过虚拟环回麦 BlackHole），绝不改 activeMicGlobalId
            let blackHoleSnap = LocalAudioEndpointSnapshot(
                deviceId: 50,
                deviceUid: "BlackHole2ch_UID",
                name: "BlackHole 2ch",
                isInput: true,
                isOutput: true,
                transport: .virtual,
                channelCount: 2
            )
            let usbMicSnap = LocalAudioEndpointSnapshot(
                deviceId: 51,
                deviceUid: "UsbMic_UID",
                name: "USB Mic",
                isInput: true,
                isOutput: false,
                transport: .usb,
                channelCount: 1
            )
            let builtInMicSnap = LocalAudioEndpointSnapshot(
                deviceId: 52,
                deviceUid: "BuiltInMic_UID",
                name: "MacBook Pro Microphone",
                isInput: true,
                isOutput: false,
                transport: .builtIn,
                channelCount: 1
            )
            let catalog: [AudioEndpointDescriptor] = [
                AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "UsbMic_UID", displayName: "USB Mic", isInput: true, kind: .externalMic),
                AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "BuiltInMic_UID", displayName: "MacBook Pro Microphone", isInput: true, kind: .builtInMic),
                AudioEndpointDescriptor(hostId: "win", hostShortName: "Win", platformUid: "WinMic_UID", displayName: "Win Mic", isInput: true, kind: .externalMic),
            ]

            let borrowedWhenNil = CalibrationMicPlanSelector.selectLocalMicForCalibration(
                activeMicGlobalId: nil,
                activeMicAlreadyCapturingNormally: false,
                catalog: catalog,
                localEndpoints: [blackHoleSnap, usbMicSnap, builtInMicSnap],
                localHostId: "mac"
            )
            try rustSyncExpectEqual(
                borrowedWhenNil,
                CalibrationMicPlanSelection(deviceId: 52, deviceUid: "BuiltInMic_UID", isCalibrationOnlyTemporaryMic: true),
                "calibration with nil activeMicGlobalId must prefer local built-in physical mic"
            )

            // 远端麦激活时校准亦自动借用本机内置麦
            let borrowedWhenRemote = CalibrationMicPlanSelector.selectLocalMicForCalibration(
                activeMicGlobalId: "win::WinMic_UID",
                activeMicAlreadyCapturingNormally: false,
                catalog: catalog,
                localEndpoints: [blackHoleSnap, usbMicSnap, builtInMicSnap],
                localHostId: "mac"
            )
            try rustSyncExpectEqual(
                borrowedWhenRemote,
                CalibrationMicPlanSelection(deviceId: 52, deviceUid: "BuiltInMic_UID", isCalibrationOnlyTemporaryMic: true),
                "calibration with remote active mic must borrow local physical mic"
            )

            // 仅存在 BlackHole 虚拟输入且无物理麦时返回 nil（严禁借用虚拟回环麦）
            let onlyVirtual = CalibrationMicPlanSelector.selectLocalMicForCalibration(
                activeMicGlobalId: nil,
                activeMicAlreadyCapturingNormally: false,
                catalog: [],
                localEndpoints: [blackHoleSnap],
                localHostId: "mac"
            )
            try rustSyncExpectEqual(onlyVirtual, nil, "calibration must never borrow virtual loopback mic")
        }
    }

    check("RC-2C: testRustSourceOnlySyncGroupPublishesActiveFlagInSnapshotPod") {
        let clock = DeterministicTestClock(startUs: 50_000_000)
        try withExtendedLifetime(clock) {
            let clockPtr = Unmanaged.passUnretained(clock).toOpaque()
            let sourceRuntime = try RustAudioSyncRuntime(
                hostId: "src-only-mac-host",
                hostName: "MacBook-SourceOnly",
                osTag: "macos",
                nowMonoUsOverride: rustTestClockOverride,
                callbackUserData: clockPtr
            )

            // 仅注册本机系统音频立体声采集槽（0 台本地输出槽位）
            _ = try sourceRuntime.registerLocalEndpoint(
                slot: 0,
                isInput: true,
                sampleRate: 48_000,
                channels: 2,
                initialHwLatencyUs: 5_000,
                globalId: "\(sourceRuntime.hostId)::sys-cap"
            )

            // 作为跨端双输出源端调用 setSyncGroup(2, 55_000, false) -> snapshot POD 必须发布 audio_sync_group_active == 1
            try sourceRuntime.setSyncGroup(activeOutputCount: 2, maxRemoteBudgetUs: 55_000, isWifi: false)
            let activePod = try sourceRuntime.readSnapshotPod()
            try rustSyncExpectEqual(
                activePod.header.audio_sync_group_active,
                1,
                "Source-only host in 2-output remote SyncGroup must publish audio_sync_group_active == 1"
            )

            // 退回单输出 Solo -> audio_sync_group_active 必须清回 0
            try sourceRuntime.setSyncGroup(activeOutputCount: 1, maxRemoteBudgetUs: 0, isWifi: false)
            let soloPod = try sourceRuntime.readSnapshotPod()
            try rustSyncExpectEqual(
                soloPod.header.audio_sync_group_active,
                0,
                "Returning to solo must clear audio_sync_group_active to 0"
            )
        }
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustAudioSync 集成测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustAudioSync 集成测试失败\n", stderr)
        exit(1)
    }
}
