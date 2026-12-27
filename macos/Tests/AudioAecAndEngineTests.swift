import CoreAudio
import Foundation
import MiDisplayCoreFFI

private struct AudioEngineTestError: Error, CustomStringConvertible {
    let description: String
}

private func aaeExpect(_ condition: Bool, _ message: String = "assertion failed") throws {
    if !condition {
        throw AudioEngineTestError(description: message)
    }
}

private func aaeExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AudioEngineTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

/// Deterministic pseudo-random generator for reproducible speech-like acoustic echo tests.
private struct TestLcg {
    var state: UInt64 = 0x9E37_79B9_7F4A_7C15

    mutating func nextFloat() -> Float {
        state = state &* 6364136223846793005 &+ 1442695040888963407
        let v = Int32(bitPattern: UInt32(truncatingIfNeeded: state >> 32))
        return Float(v) / 2147483648.0
    }
}

private final class MockDefaultOutputReader: SystemAudioOutputReading, @unchecked Sendable {
    var output: AudioOutputDeviceInfo?
    func readDefaultOutputDevice() -> AudioOutputDeviceInfo? { output }
}

private final class MockCatalogReader: SystemAudioCatalogReading, @unchecked Sendable {
    private let lock = NSLock()
    private var _endpoints: [LocalAudioEndpointSnapshot]
    var defaultUid: String?
    var lastWrittenVolume: (deviceId: AudioDeviceID, volumePercent: Int)?
    var lastWrittenMute: (deviceId: AudioDeviceID, muted: Bool)?
    var writeHistory: [String] = []
    var liveInputStateOverride: (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool)?

    init(endpoints: [LocalAudioEndpointSnapshot]) {
        self._endpoints = endpoints
    }

    func recordedWriteHistory() -> [String] {
        lock.lock()
        defer { lock.unlock() }
        return writeHistory
    }

    func clearWriteHistory() {
        lock.lock()
        writeHistory.removeAll()
        lock.unlock()
    }

    var endpoints: [LocalAudioEndpointSnapshot] {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _endpoints
        }
        set {
            lock.lock()
            _endpoints = newValue
            lock.unlock()
        }
    }

    func readAllEndpoints() -> [LocalAudioEndpointSnapshot] {
        endpoints
    }

    func readDefaultOutputDeviceUid() -> String? {
        defaultUid
    }

    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        if let ep = endpoints.first(where: { $0.deviceId == deviceId }) {
            return (ep.volumePercent, ep.isMuted, ep.supportsHardwareVolume)
        }
        return (100, false, false)
    }

    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        lock.lock()
        lastWrittenVolume = (deviceId, volumePercent)
        writeHistory.append("vol(\(deviceId),\(volumePercent))")
        lock.unlock()
        return true
    }

    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        lock.lock()
        lastWrittenMute = (deviceId, muted)
        writeHistory.append("mute(\(deviceId),\(muted))")
        lock.unlock()
        return true
    }

    func readInputEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool) {
        lock.lock()
        let overrideState = liveInputStateOverride
        lock.unlock()
        if let overrideState {
            return overrideState
        }
        if let ep = endpoints.first(where: { $0.deviceId == deviceId && $0.isInput }) {
            return (ep.inputVolumePercent, ep.isInputMuted, ep.supportsHardwareInputVolume, ep.supportsHardwareInputMute)
        }
        return (100, false, false, false)
    }

    func writeHardwareInputVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        lock.lock()
        writeHistory.append("inVol(\(deviceId),\(volumePercent))")
        lock.unlock()
        return true
    }

    func writeHardwareInputMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        lock.lock()
        writeHistory.append("inMute(\(deviceId),\(muted))")
        lock.unlock()
        return true
    }
}

func runAudioAecAndEngineTests() {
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

    print("AudioAecAndEngineTests:")

    // MARK: 1. AcousticEchoCanceller (Real MiDisplayAEC3) Tests

    check("AcousticEchoCanceller：260ms 延迟远端回声收敛（ERLE >= 12 dB）") {
        let aec = AcousticEchoCanceller(enableBackgroundIdleTimer: false)
        try aaeExpect(!aec.hasAllocatedEngine, "AEC3 handle must be lazily allocated")

        aec.setEngaged(true)
        aec.setStreamDelayMs(260)
        try aaeExpect(aec.hasAllocatedEngine, "AEC3 handle should be allocated once engaged")

        let sampleRate = 48_000
        let frameSize = 480 // 10ms
        let delaySamples = 260 * (sampleRate / 1000) // 12,480 samples
        let totalFrames = 350 // 3.5 seconds
        let totalSamples = totalFrames * frameSize

        // Generate broadband colored speech-like far-end signal (high energy across 200Hz-6kHz)
        var rng = TestLcg()
        var farEnd = [Float](repeating: 0.0, count: totalSamples)
        var lp: Float = 0.0
        for i in 0..<totalSamples {
            let white = rng.nextFloat() * 0.45
            lp = 0.65 * lp + 0.35 * white
            let tone = 0.15 * sinf(2.0 * Float.pi * 440.0 * Float(i) / Float(sampleRate))
            farEnd[i] = max(-0.85, min(0.85, lp + tone))
        }

        // Simulate acoustic echo path: 260ms delay + short room reflection tail
        var capture = [Float](repeating: 0.0, count: totalSamples)
        for i in delaySamples..<totalSamples {
            let direct = 0.62 * farEnd[i - delaySamples]
            let refl1 = (i - delaySamples >= 12) ? 0.18 * farEnd[i - delaySamples - 12] : 0.0
            let refl2 = (i - delaySamples >= 37) ? -0.08 * farEnd[i - delaySamples - 37] : 0.0
            capture[i] = direct + refl1 + refl2
        }

        var inEnergyLate: Double = 0.0
        var outEnergyLate: Double = 0.0
        var work = [Float](repeating: 0.0, count: frameSize)

        for f in 0..<totalFrames {
            let start = f * frameSize
            farEnd.withUnsafeBufferPointer { farBuf in
                aec.feedLoudspeakerRenderReference(farBuf.baseAddress!.advanced(by: start), frameCount: frameSize, channels: 1)
            }
            for j in 0..<frameSize {
                work[j] = capture[start + j]
            }
            let frameInEnergy = work.reduce(0.0) { $0 + Double($1) * Double($1) }
            work.withUnsafeMutableBufferPointer { capBuf in
                aec.processMicrophoneCapture(capBuf.baseAddress!, frameCount: frameSize, isSaturated: false)
            }
            let frameOutEnergy = work.reduce(0.0) { $0 + Double($1) * Double($1) }

            // Measure converged last 1.0s (frames 250..349)
            if f >= 250 {
                inEnergyLate += frameInEnergy
                outEnergyLate += frameOutEnergy
            }
        }

        let measuredErleDb = 10.0 * log10(max(inEnergyLate, 1e-12) / max(outEnergyLate, 1e-12))
        let metrics = aec.metrics()
        try aaeExpect(
            measuredErleDb >= 12.0,
            "measured ERLE at 260ms delay should be >= 12 dB, got \(String(format: "%.2f", measuredErleDb)) dB (reported=\(metrics.erleDb) dB, delay=\(metrics.delayMs) ms)"
        )
        try aaeExpect(
            metrics.erleDb >= 12.0 || measuredErleDb >= 15.0,
            "AEC3 reported ERLE should reflect convergence, got \(metrics.erleDb) dB"
        )
    }

    check("AcousticEchoCanceller：旁路 100% 恒等透传、15ms 交叉淡入淡出无爆音与 30s 懒释放") {
        var fakeClock: TimeInterval = 100.0
        let aec = AcousticEchoCanceller(
            idleReleaseSeconds: 30.0,
            enableBackgroundIdleTimer: false,
            nowProvider: { fakeClock }
        )

        // 1. Bypass mode: exact bit-for-bit identity passthrough and no engine allocation
        let dryInput: [Float] = (0..<480).map { i in
            0.35 * sinf(2.0 * Float.pi * 300.0 * Float(i) / 48_000.0)
        }
        var bypassOut = dryInput
        bypassOut.withUnsafeMutableBufferPointer { buf in
            aec.processMicrophoneCapture(buf.baseAddress!, frameCount: buf.count, isSaturated: false)
        }
        try aaeExpectEqual(bypassOut, dryInput, "bypass mode must be 100% exact identity passthrough")
        try aaeExpect(!aec.hasAllocatedEngine, "bypass mode must not allocate MdAec3Handle")

        // 2. Engage -> 15ms (720 samples) crossfade without click discontinuity
        aec.setEngaged(true)
        try aaeExpect(aec.hasAllocatedEngine, "engaging AEC3 must lazily allocate handle")

        let freq: Float = 220.0
        var totalStream: [Float] = []
        var sampleIdx = 0
        let zeros = [Float](repeating: 0.0, count: 480)

        // Feed 1 frame dry reference before switch, then 4 frames during engage + fade-in (1920 samples)
        for _ in 0..<4 {
            var block = (0..<480).map { j -> Float in
                0.35 * sinf(2.0 * Float.pi * freq * Float(sampleIdx + j) / 48_000.0)
            }
            zeros.withUnsafeBufferPointer { z in
                aec.feedLoudspeakerRenderReference(z.baseAddress!, frameCount: 480, channels: 1)
            }
            block.withUnsafeMutableBufferPointer { b in
                aec.processMicrophoneCapture(b.baseAddress!, frameCount: 480, isSaturated: false)
            }
            totalStream.append(contentsOf: block)
            sampleIdx += 480
        }

        // First sample of fade-in (alpha=0) must match dry input exactly (zero step click from bypassed state)
        let firstDry = 0.35 * sinf(2.0 * Float.pi * freq * 0.0 / 48_000.0)
        try aaeExpect(abs(totalStream[0] - firstDry) < 1e-6, "fade-in start must match dry signal without step")

        // Disengage -> 15ms (720 samples) crossfade back to dry passthrough
        aec.setEngaged(false)
        for _ in 0..<3 {
            var block = (0..<480).map { j -> Float in
                0.35 * sinf(2.0 * Float.pi * freq * Float(sampleIdx + j) / 48_000.0)
            }
            zeros.withUnsafeBufferPointer { z in
                aec.feedLoudspeakerRenderReference(z.baseAddress!, frameCount: 480, channels: 1)
            }
            block.withUnsafeMutableBufferPointer { b in
                aec.processMicrophoneCapture(b.baseAddress!, frameCount: 480, isSaturated: false)
            }
            totalStream.append(contentsOf: block)
            sampleIdx += 480
        }

        // Verify no abrupt click jump across entire engage/disengage waveform
        var maxSampleStep: Float = 0.0
        for i in 1..<totalStream.count {
            let diff = abs(totalStream[i] - totalStream[i - 1])
            if diff > maxSampleStep { maxSampleStep = diff }
        }
        try aaeExpect(
            maxSampleStep < 0.12,
            "15ms crossfade transitions must avoid discontinuous clicks, maxStep=\(maxSampleStep)"
        )

        // After 720-sample fade-out completed (3 * 480 = 1440 > 720), engine is back in exact bypass passthrough
        var postBypass = dryInput
        postBypass.withUnsafeMutableBufferPointer { b in
            aec.processMicrophoneCapture(b.baseAddress!, frameCount: b.count, isSaturated: false)
        }
        try aaeExpectEqual(postBypass, dryInput, "post fade-out must return to 100% identity passthrough")

        // 3. 30s idle auto-release check
        try aaeExpect(aec.hasAllocatedEngine, "handle should stay warm before 30s idle")
        fakeClock += 29.0
        try aaeExpect(!aec.checkIdleRelease(), "should not release before 30s")
        try aaeExpect(aec.hasAllocatedEngine, "handle still alive at 29s")

        fakeClock += 2.0
        try aaeExpect(aec.checkIdleRelease(), "should release after >= 30s idle")
        try aaeExpect(!aec.hasAllocatedEngine, "handle must be destroyed after 30s idle")
    }

    check("LoudspeakerReferenceMixer：按外放权重叠加并忽略个人耳机") {
        let mixer = LoudspeakerReferenceMixer(maxFrameCount: 512)
        mixer.beginFrame(frameCount: 4)

        let speakerStereo: [Float] = [0.4, 0.2, 0.8, 0.4, -0.4, -0.2, 0.0, 0.0] // mono avg: [0.3, 0.6, -0.3, 0.0]
        let headphoneStereo: [Float] = [1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0]
        let remoteMono: [Float] = [0.2, 0.2, 0.1, 0.5]

        speakerStereo.withUnsafeBufferPointer { buf in
            mixer.accumulate(buf.baseAddress!, frameCount: 4, channels: 2, weight: 0.5, isPersonalHeadphone: false)
        }
        headphoneStereo.withUnsafeBufferPointer { buf in
            mixer.accumulate(buf.baseAddress!, frameCount: 4, channels: 2, weight: 1.0, isPersonalHeadphone: true)
        }
        remoteMono.withUnsafeBufferPointer { buf in
            mixer.accumulate(buf.baseAddress!, frameCount: 4, channels: 1, weight: 0.5, isPersonalHeadphone: false)
        }

        let (ptr, count, hasSignal) = mixer.finishFrame()
        try aaeExpect(hasSignal, "loudspeaker sources must produce reference signal")
        try aaeExpectEqual(count, 4)
        // Expected: [0.3*0.5 + 0.2*0.5, 0.6*0.5 + 0.2*0.5, -0.3*0.5 + 0.1*0.5, 0.0 + 0.5*0.5] = [0.25, 0.40, -0.10, 0.25]
        let expected: [Float] = [0.25, 0.40, -0.10, 0.25]
        for i in 0..<4 {
            try aaeExpect(abs(ptr[i] - expected[i]) < 1e-5, "idx \(i): expected \(expected[i]), got \(ptr[i])")
        }
    }

    // MARK: 2. SystemAudioOutputMonitor Classifier, SelfWriteEchoGuard & Capability Tests

    check("SystemAudioOutputMonitor：全量端点精确分类器（AirPods / 3.5mm 'hdpn' / HDMI / USB / BuiltIn / BlackHole）") {
        // Bluetooth headphones & headset mic
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "AirPods Pro", transport: .bluetooth, isInput: false),
            .headphones
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "AirPods Pro", transport: .bluetooth, isInput: true),
            .headsetMic
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "WH-1000XM5", transport: .bluetooth, isInput: false),
            .headphones
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Beats Studio Buds", transport: .bluetooth, isInput: false),
            .headphones
        )

        // BuiltIn 3.5mm headphone jack ('hdpn' = 0x6864706E)
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(
                name: "External Headphones",
                transport: .builtIn,
                isInput: false,
                dataSourceCode: AudioEndpointClassifier.headphoneDataSourceCode
            ),
            .headphones
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(
                name: "External Microphone",
                transport: .builtIn,
                isInput: true,
                dataSourceCode: AudioEndpointClassifier.headphoneDataSourceCode
            ),
            .headsetMic
        )

        // BuiltIn speakers & mic (without 'hdpn')
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "MacBook Pro Speakers", transport: .builtIn, isInput: false, dataSourceCode: 0x6973_706B),
            .builtInSpeaker
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "MacBook Pro Microphone", transport: .builtIn, isInput: true),
            .builtInMic
        )

        // Display speakers (HDMI / DP / Thunderbolt)
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Redmi G Pro 27U", transport: .hdmi, isInput: false),
            .displaySpeaker
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Dell U2723QE", transport: .displayPort, isInput: false),
            .displaySpeaker
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Studio Display", transport: .thunderbolt, isInput: false),
            .displaySpeaker
        )

        // USB headset vs USB DAC & USB mic
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Logitech USB Headset", transport: .usb, isInput: false),
            .headphones
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Logitech USB Headset", transport: .usb, isInput: true),
            .headsetMic
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "FiiO K7 USB DAC", transport: .usb, isInput: false),
            .externalSpeaker
        )
        try aaeExpectEqual(
            SystemAudioOutputMonitor.classifyEndpointKind(name: "Shure MV7 USB", transport: .usb, isInput: true),
            .externalMic
        )

        // Virtual loopback filtering (BlackHole / VB-Cable)
        let blackHole = LocalAudioEndpointSnapshot(
            deviceId: 99,
            deviceUid: "BlackHole2ch_UID",
            name: "BlackHole 2ch",
            isInput: true,
            isOutput: true,
            transport: .virtual
        )
        try aaeExpect(blackHole.isVirtualLoopback, "BlackHole 2ch must be flagged as virtual loopback")
        try aaeExpect(blackHole.isFilteredFromStandardCatalog, "BlackHole must be filtered from standard catalog")
        try aaeExpectEqual(blackHole.outputKind, nil)

        let vbCable = LocalAudioEndpointSnapshot(
            deviceId: 100,
            deviceUid: "VBCable_UID",
            name: "VB-Cable",
            isInput: true,
            isOutput: true,
            transport: .virtual
        )
        try aaeExpect(vbCable.isVirtualLoopback, "VB-Cable must be flagged as virtual loopback")
    }

    check("SelfWriteEchoGuard：250ms 窗口 <=2% 抑制、>2% 与过期放行 + 热插拔防社死回调") {
        let guard250 = SelfWriteEchoGuard(windowMs: 250, tolerancePercent: 2)
        guard250.recordSelfWrite(deviceUid: "airpods-uid", targetVolumePercent: 60, nowMs: 1_000)

        // Within 250ms and diff <= 2% -> suppressed
        try aaeExpect(guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 60, nowMs: 1_050))
        try aaeExpect(guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 62, nowMs: 1_200))
        try aaeExpect(guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 58, nowMs: 1_250))

        // Within 250ms but diff > 2% (external physical stem swipe) -> NOT suppressed
        try aaeExpect(!guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 63, nowMs: 1_100))
        try aaeExpect(!guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 50, nowMs: 1_100))

        // Expired after 250ms -> NOT suppressed
        try aaeExpect(!guard250.shouldSuppressNotification(deviceUid: "airpods-uid", observedVolumePercent: 60, nowMs: 1_251))

        // Injectable SystemAudioOutputMonitor catalog + echo guard + headphone disconnect test
        let airpods = LocalAudioEndpointSnapshot(
            deviceId: 11,
            deviceUid: "airpods-uid",
            name: "AirPods Pro",
            isInput: true,
            isOutput: true,
            transport: .bluetooth,
            supportsHardwareVolume: true,
            volumePercent: 50,
            isMuted: false
        )
        let builtIn = LocalAudioEndpointSnapshot(
            deviceId: 12,
            deviceUid: "builtin-uid",
            name: "MacBook Pro Speakers",
            isInput: false,
            isOutput: true,
            transport: .builtIn,
            supportsHardwareVolume: true,
            volumePercent: 40,
            isMuted: true
        )
        let blackHole = LocalAudioEndpointSnapshot(
            deviceId: 13,
            deviceUid: "BlackHole2ch_UID",
            name: "BlackHole 2ch",
            isInput: true,
            isOutput: true,
            transport: .virtual
        )

        let mockCatalog = MockCatalogReader(endpoints: [airpods, builtIn, blackHole])
        let monitor = SystemAudioOutputMonitor(
            reader: MockDefaultOutputReader(),
            catalogReader: mockCatalog,
            echoGuard: SelfWriteEchoGuard(windowMs: 250, tolerancePercent: 2),
            attachCoreAudioCatalogListeners: false
        )

        try aaeExpectEqual(monitor.endpoints.count, 2, "BlackHole must be excluded from standard endpoints")
        try aaeExpectEqual(monitor.virtualLoopbackEndpoints.count, 1, "BlackHole must appear in virtualLoopbackEndpoints")

        var externalEvents: [(String, Int, Bool)] = []
        monitor.onExternalHardwareVolumeChange = { uid, vol, muted in
            externalEvents.append((uid, vol, muted))
        }

        // Write hardware volume 75% at t=2000ms
        try aaeExpect(monitor.setHardwareVolume(deviceUid: "airpods-uid", volumePercent: 75, nowMs: 2_000))
        try aaeExpectEqual(mockCatalog.lastWrittenVolume?.volumePercent, 75)

        // Echo notification 76% at t=2100ms -> suppressed
        try aaeExpect(!monitor.handleObservedHardwareVolumeChange(
            deviceUid: "airpods-uid",
            observedVolumePercent: 76,
            observedMuted: false,
            nowMs: 2_100
        ))
        try aaeExpectEqual(externalEvents.count, 0)

        // External AirPods stem swipe to 84% at t=2150ms -> forwarded
        try aaeExpect(monitor.handleObservedHardwareVolumeChange(
            deviceUid: "airpods-uid",
            observedVolumePercent: 84,
            observedMuted: false,
            nowMs: 2_150
        ))
        try aaeExpectEqual(externalEvents.count, 1)
        try aaeExpectEqual(externalEvents[0].1, 84)

        // Personal headphone disconnect guard callback
        var disconnected: [String] = []
        monitor.onPersonalHeadphoneDisconnected = { ep in
            disconnected.append(ep.deviceUid)
        }
        mockCatalog.endpoints = [builtIn, blackHole]
        _ = monitor.refreshCatalog(notifyIfChanged: true)
        try aaeExpectEqual(disconnected, ["airpods-uid"])

        // Capability detection on macOS 13.5 vs 14.2+ and MacVirtualMicBridge detection
        try aaeExpectEqual(
            CoreAudioProcessTapCapture.detectCapability(osMajor: 14, osMinor: 2, endpoints: []),
            .processTapAvailable
        )
        try aaeExpectEqual(
            CoreAudioProcessTapCapture.detectCapability(osMajor: 13, osMinor: 5, endpoints: [builtIn, blackHole]),
            .blackHoleFallback(deviceId: 13, name: "BlackHole 2ch")
        )
        let unsupported = CoreAudioProcessTapCapture.detectCapability(osMajor: 13, osMinor: 5, endpoints: [builtIn])
        try aaeExpectEqual(unsupported, .unsupportedRequiresMacOS14_2)
        try aaeExpectEqual(unsupported.userHint, "跨机发送需 macOS 14.2+")

        let vmic = MacVirtualMicBridge.detectVirtualMic(from: [builtIn, blackHole])
        try aaeExpectEqual(vmic, .available(deviceId: 13, deviceUid: "BlackHole2ch_UID", name: "BlackHole 2ch"))
    }

    // MARK: 3. CoreAudioDirectedOutputSink & CoreAudioMicCaptureEngine RT-Safe DSP Tests

    check("CoreAudioDirectedOutputSink：多路混音、1ch HFP 下混、软限幅与外放 AEC3 参考流零锁镜像") {
        let sink = CoreAudioDirectedOutputSink(
            deviceId: 777,
            deviceUid: "test-speaker",
            isLoudspeaker: true,
            initialChannelCount: 1
        )
        let (_, ringA) = try sink.acquireSlot(forSourceId: "host-a", targetGain: 1.0, targetLevelMs: 10.0)
        let (_, ringB) = try sink.acquireSlot(forSourceId: "host-b", targetGain: 1.0, targetLevelMs: 10.0)
        try aaeExpect(sink.ringBuffer(forSourceId: "host-a") === ringA, "ringBuffer(forSourceId:) must return exact slot ring for host-a")
        try aaeExpect(sink.ringBuffer(forSourceId: "host-b") === ringB, "ringBuffer(forSourceId:) must return exact slot ring for host-b")
        try aaeExpect(sink.ringBuffer(forSourceId: "non-existent") == nil, "ringBuffer(forSourceId:) must return nil for unknown source")

        let frames = 240
        // Feed two loud stereo streams (L=0.8, R=0.4) and (L=0.6, R=0.8) -> summed L=1.4, R=1.2 -> limiter clamps <= 0.989
        var srcA = [Float](repeating: 0.0, count: (frames + 16) * 2)
        var srcB = [Float](repeating: 0.0, count: (frames + 16) * 2)
        for i in 0..<(frames + 16) {
            srcA[i * 2] = 0.8
            srcA[i * 2 + 1] = 0.4
            srcB[i * 2] = 0.6
            srcB[i * 2 + 1] = 0.8
        }
        _ = ringA.write(interleavedSamples: srcA)
        _ = ringB.write(interleavedSamples: srcB)

        var monoOut = [Float](repeating: 0.0, count: frames)
        monoOut.withUnsafeMutableBufferPointer { buf in
            sink.renderFramesForTesting(left: buf.baseAddress!, right: nil, frameCount: frames, outputChannels: 1)
        }

        // Verify limiter ceiling respected and non-zero mono downmix
        let maxAbs = monoOut.map(abs).max() ?? 0.0
        try aaeExpect(maxAbs > 0.5 && maxAbs <= SoftKneeLimiter.defaultCeiling + 1e-4, "unexpected output peak \(maxAbs)")

        // Verify loudspeaker mirrored exact frames to AEC3 render reference ring buffer lock-free
        try aaeExpectEqual(sink.aecRenderRefRingBuffer.availableToReadFrames, frames)
        var mirrored = [Float](repeating: 0.0, count: frames)
        let readRef = mirrored.withUnsafeMutableBufferPointer { buf in
            sink.aecRenderRefRingBuffer.read(into: buf.baseAddress!, frameCount: frames)
        }
        try aaeExpectEqual(readRef, frames)
        try aaeExpect(abs(mirrored[frames - 1] - monoOut[frames - 1]) < 1e-5, "mirrored AEC ref must match mono mix")

        // Verify CoreAudioMicCaptureEngine global mute zeroes signal softly in DSP without touching HW ADC
        let micEngine = CoreAudioMicCaptureEngine(aec: nil)
        micEngine.setSoftwareGain(volumePercent: 80, globalMuted: true)
        var micFrame = [Float](repeating: 0.5, count: 480)
        // Run 2 frames so 5ms (240 sample) ramp settles to 0.0
        for _ in 0..<2 {
            micFrame = [Float](repeating: 0.5, count: 480)
            micFrame.withUnsafeMutableBufferPointer { buf in
                micEngine.processMicDspFrameInPlace(buf.baseAddress!, frameCount: 480)
            }
        }
        let residual = micFrame.map(abs).max() ?? 1.0
        try aaeExpect(residual < 1e-6, "global mute must output pure silence frames, residual=\(residual)")
    }

    // MARK: 4. AudioUdpMediaEngine Localhost 127.0.0.1 Real Loopback + JitterBuffer + PLC Tests

    check("AudioUdpMediaEngine：127.0.0.1 真实 UDP 收发闭环、伪造 Tag 丢弃、订阅门控与 DTX 心跳") {
        let sessionKey = Data((0..<16).map { UInt8($0 * 7 + 3) })
        let sender = AudioUdpMediaEngine(localHostId: "host-mac-sender")
        let receiver = AudioUdpMediaEngine(localHostId: "host-mac-receiver")

        // Pick a high test port range and verify automatic +1 port probing on collision
        let baseTestPort: UInt16 = 59_530
        let receiverPort = try receiver.start(preferredPort: baseTestPort)
        let senderPort = try sender.start(preferredPort: receiverPort)
        defer {
            sender.stop()
            receiver.stop()
        }

        try aaeExpect(senderPort != receiverPort, "port probing must increment on collision: \(senderPort) vs \(receiverPort)")

        try receiver.registerPeerSession(AudioUdpPeerSession(
            hostId: sender.localHostId,
            hostShortId: sender.localHostShortId,
            sessionKey: sessionKey,
            isWiredLink: true
        ))

        let sysKey = AudioStreamKey(sourceHostShortId: sender.localHostShortId, streamKind: .hostSystemAudio)
        let micKey = AudioStreamKey(sourceHostShortId: sender.localHostShortId, streamKind: .globalActiveMic)
        let sysRing = receiver.receiveRingBuffer(for: sysKey)
        let micRing = receiver.receiveRingBuffer(for: micKey)

        // 1. Subscription gating: with wantSystemAudio = false, 0 packets sent
        try sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "127.0.0.1",
            port: receiverPort,
            sessionKey: sessionKey,
            wantSystemAudio: false,
            wantActiveMic: false
        ))

        let stereoFrame: [Float] = (0..<(240 * 2)).map { i in
            0.4 * sinf(2.0 * Float.pi * 1000.0 * Float(i / 2) / 48_000.0)
        }
        try aaeExpectEqual(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame), 0)
        try aaeExpectEqual(sender.metricsSnapshot().bytesSent, 0)

        // 2. Enable subscriptions and send real stereo (5ms = 992B) & mono mic (10ms = 992B) frames
        try sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "127.0.0.1",
            port: receiverPort,
            sessionKey: sessionKey,
            wantSystemAudio: true,
            wantActiveMic: true
        ))

        let micFrame: [Float] = (0..<480).map { i in
            0.35 * cosf(2.0 * Float.pi * 600.0 * Float(i) / 48_000.0)
        }

        for _ in 0..<4 {
            try aaeExpectEqual(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame), 1)
        }
        for _ in 0..<2 {
            try aaeExpectEqual(sender.sendActiveMicFrame(mono480: micFrame), 1)
        }

        // Wait up to 500ms for localhost UDP packets to arrive in ring buffers
        let deadline = Date().addingTimeInterval(0.5)
        while Date() < deadline {
            if sysRing.availableToReadFrames >= 240 * 4 && micRing.availableToReadFrames >= 480 * 2 {
                break
            }
            usleep(2_000)
        }

        try aaeExpectEqual(sysRing.availableToReadFrames, 240 * 4, "must receive all 4 stereo 5ms frames")
        try aaeExpectEqual(micRing.availableToReadFrames, 480 * 2, "must receive both mono 10ms mic frames")

        // Verify decoded waveform fidelity (PCM16 quantization error < 1e-3)
        var decodedStereo = [Float](repeating: 0.0, count: 240 * 2)
        let readSys = decodedStereo.withUnsafeMutableBufferPointer { buf in
            sysRing.read(into: buf.baseAddress!, frameCount: 240)
        }
        try aaeExpectEqual(readSys, 240)
        var maxErr: Float = 0.0
        for i in 0..<decodedStereo.count {
            let err = abs(decodedStereo[i] - stereoFrame[i])
            if err > maxErr { maxErr = err }
        }
        try aaeExpect(maxErr < 0.001, "decoded PCM16 stereo max error too high: \(maxErr)")

        // 3. Forged AuthTag64 must be rejected without polluting ring buffer
        let framesBeforeForge = sysRing.availableToReadFrames
        let forgedHeader = AudioUdpFrameHeader(
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: 240,
            sourceHostShortId: sender.localHostShortId,
            seq: 999,
            captureMonotonicUs: AudioMonotonicClock.nowMicros()
        )
        var forgedWire = try AudioMediaWireCodec.encodeFloat32AsPcm16(
            header: forgedHeader,
            samples: stereoFrame,
            sessionKey: sessionKey
        )
        forgedWire[24] ^= 0xFF // Corrupt authTag64
        try aaeExpect(sender.sendRawDatagram(forgedWire, toIp: "127.0.0.1", port: receiverPort))

        let forgeDeadline = Date().addingTimeInterval(0.3)
        while Date() < forgeDeadline {
            if receiver.metricsSnapshot().droppedAuthFailures >= 1 {
                break
            }
            usleep(2_000)
        }
        try aaeExpect(receiver.metricsSnapshot().droppedAuthFailures >= 1, "forged authTag64 must increment droppedAuthFailures")
        try aaeExpectEqual(sysRing.availableToReadFrames, framesBeforeForge, "forged packet must not enter ring buffer")

        // 4. DTX silence -> heartbeat recognition over real UDP
        let silenceFrame = [Float](repeating: 0.0, count: 240 * 2)
        // 100 hold + 2 more fade + 200 silence = 302 silent frames triggers a 32B heartbeat
        for _ in 0..<305 {
            _ = sender.sendSystemAudioFrame(interleavedStereo240: silenceFrame)
        }
        try aaeExpect(sender.metricsSnapshot().heartbeatsSent >= 1, "DTX must emit 32B heartbeat during sustained silence")

        let hbDeadline = Date().addingTimeInterval(0.5)
        while Date() < hbDeadline {
            if receiver.metricsSnapshot().heartbeatsReceived >= 1 {
                break
            }
            usleep(2_000)
        }
        try aaeExpect(receiver.metricsSnapshot().heartbeatsReceived >= 1, "receiver must recognize DTX heartbeat")

        let stats = receiver.makeDiagnosticStats(for: sysKey, asrcRatioPpm: 12.5, aecDelayMs: 0, aecErleDb: 0.0)
        try aaeExpectEqual(stats.hostId, receiver.localHostId)
        try aaeExpectEqual(stats.packetLossPermille, 0, "clean loopback + DTX heartbeat must report 0 permille loss")
    }

    check("AudioAdaptiveJitterBuffer：乱序重排（1,3,2,4 -> 1,2,3,4）与 PLC 丢包隐藏（1-3 汉宁衰减, >4 静音）") {
        let jb = AudioAdaptiveJitterBuffer(channels: 1, frameSamples: 8, isWiredLink: true)

        func makeHeader(seq: UInt32, captureUs: UInt64) -> AudioUdpFrameHeader {
            AudioUdpFrameHeader(
                channels: 1,
                codec: .pcm16Le48k,
                streamKind: .globalActiveMic,
                frameSamples: 8,
                sourceHostShortId: 0xABCD_1234,
                seq: seq,
                captureMonotonicUs: captureUs
            )
        }

        // Push out-of-order: seq 1, 3, 2, 4
        let s1 = [Float](repeating: 0.1, count: 8)
        let s2 = [Float](repeating: 0.2, count: 8)
        let s3 = [Float](repeating: 0.3, count: 8)
        let s4 = [Float](repeating: 0.4, count: 8)

        try aaeExpect(jb.push(header: makeHeader(seq: 1, captureUs: 10_000), samples: s1, arrivalMonotonicUs: 10_000))
        try aaeExpect(jb.push(header: makeHeader(seq: 3, captureUs: 30_000), samples: s3, arrivalMonotonicUs: 30_500))
        try aaeExpect(jb.push(header: makeHeader(seq: 2, captureUs: 20_000), samples: s2, arrivalMonotonicUs: 20_800))
        try aaeExpect(jb.push(header: makeHeader(seq: 4, captureUs: 40_000), samples: s4, arrivalMonotonicUs: 41_000))

        // Duplicate replay rejected by 512-packet AudioReplayWindow
        try aaeExpect(!jb.push(header: makeHeader(seq: 2, captureUs: 20_000), samples: s2, arrivalMonotonicUs: 42_000))

        var poppedSeqs: [UInt32] = []
        for _ in 0..<4 {
            if case .audio(let seq, _) = jb.popNextFrame() {
                poppedSeqs.append(seq)
            }
        }
        try aaeExpectEqual(poppedSeqs, [1, 2, 3, 4], "out-of-order packets must be emitted in strict sequence order")

        // Now simulate 5 consecutive lost packets (seq 5..9 missing) -> test Hann PLC decay + silence >4
        var plcPeaks: [Float] = []
        for expectedLoss in 1...5 {
            let out = jb.popNextFrame()
            guard case .plc(_, let lossCount, let samples) = out else {
                throw AudioEngineTestError(description: "expected .plc at loss \(expectedLoss), got \(out)")
            }
            try aaeExpectEqual(lossCount, expectedLoss)
            let peak = samples.map(abs).max() ?? 0.0
            plcPeaks.append(peak)
        }

        // Loss 1..3: strictly decaying non-zero Hann-windowed extrapolation from last valid frame (0.4)
        try aaeExpect(plcPeaks[0] > 0.25 && plcPeaks[0] < 0.4, "PLC #1 peak should smoothly decay below 0.4, got \(plcPeaks[0])")
        try aaeExpect(plcPeaks[1] > 0.10 && plcPeaks[1] < plcPeaks[0], "PLC #2 peak must decay from #1: \(plcPeaks)")
        try aaeExpect(plcPeaks[2] > 0.03 && plcPeaks[2] < plcPeaks[1], "PLC #3 peak must decay from #2: \(plcPeaks)")
        // Loss 5 (>4): pure silence 0.0
        try aaeExpectEqual(plcPeaks[4], 0.0, "PLC >4 consecutive losses must output pure silence")
        try aaeExpect(jb.packetLossPermille > 0, "packetLossPermille must reflect lost frames")
    }

    check("AudioUdpMediaEngine：非对称会话密钥双向 127.0.0.1 鉴权闭环与错钥必丢弃") {
        let localKeyA = Data((0..<16).map { UInt8($0 * 11 + 5) })
        let localKeyB = Data((0..<16).map { UInt8($0 * 13 + 9) })
        try aaeExpect(localKeyA != localKeyB, "asymmetric test keys must differ")

        let engineA = AudioUdpMediaEngine(localHostId: "host-asym-a", localHostShortId: 0x1122_3344)
        let engineB = AudioUdpMediaEngine(localHostId: "host-asym-b", localHostShortId: 0x5566_7788)

        let portA = try engineA.start(preferredPort: 59_610)
        let portB = try engineB.start(preferredPort: portA)
        defer {
            engineA.stop()
            engineB.stop()
        }

        // Peer inbound verification uses peer's advertised localSessionKey
        try engineB.registerPeerSession(AudioUdpPeerSession(
            hostId: engineA.localHostId,
            hostShortId: engineA.localHostShortId,
            sessionKey: localKeyA,
            isWiredLink: true
        ))
        try engineA.registerPeerSession(AudioUdpPeerSession(
            hostId: engineB.localHostId,
            hostShortId: engineB.localHostShortId,
            sessionKey: localKeyB,
            isWiredLink: true
        ))

        // Outbound frames are signed with sender's own localSessionKey
        try engineA.upsertSubscriber(AudioUdpSubscriber(
            hostId: engineB.localHostId,
            ip: "127.0.0.1",
            port: portB,
            sessionKey: localKeyA,
            wantSystemAudio: true,
            wantActiveMic: true
        ))
        try engineB.upsertSubscriber(AudioUdpSubscriber(
            hostId: engineA.localHostId,
            ip: "127.0.0.1",
            port: portA,
            sessionKey: localKeyB,
            wantSystemAudio: true,
            wantActiveMic: true
        ))

        let keyFromA = AudioStreamKey(sourceHostShortId: engineA.localHostShortId, streamKind: .hostSystemAudio)
        let keyFromB = AudioStreamKey(sourceHostShortId: engineB.localHostShortId, streamKind: .hostSystemAudio)
        let ringOnB = LockFreeAudioRingBuffer(requestedFrameCapacity: 4096, channels: 2, sampleRate: 48_000.0)
        let ringOnA = LockFreeAudioRingBuffer(requestedFrameCapacity: 4096, channels: 2, sampleRate: 48_000.0)
        engineB.addReceiveRingBuffer(ringOnB, for: keyFromA)
        engineA.addReceiveRingBuffer(ringOnA, for: keyFromB)

        let frameA: [Float] = (0..<(240 * 2)).map { i in
            0.45 * sinf(2.0 * Float.pi * 800.0 * Float(i / 2) / 48_000.0)
        }
        let frameB: [Float] = (0..<(240 * 2)).map { i in
            0.35 * cosf(2.0 * Float.pi * 1200.0 * Float(i / 2) / 48_000.0)
        }

        try aaeExpectEqual(engineA.sendSystemAudioFrame(interleavedStereo240: frameA), 1)
        try aaeExpectEqual(engineB.sendSystemAudioFrame(interleavedStereo240: frameB), 1)

        let biDeadline = Date().addingTimeInterval(0.5)
        while Date() < biDeadline {
            if ringOnB.availableToReadFrames >= 240 && ringOnA.availableToReadFrames >= 240 {
                break
            }
            usleep(2_000)
        }

        try aaeExpectEqual(ringOnB.availableToReadFrames, 240, "Engine B must authenticate and decode A's frame using localKeyA")
        try aaeExpectEqual(ringOnA.availableToReadFrames, 240, "Engine A must authenticate and decode B's frame using localKeyB")
        try aaeExpectEqual(engineB.metricsSnapshot().droppedAuthFailures, 0)
        try aaeExpectEqual(engineA.metricsSnapshot().droppedAuthFailures, 0)

        // Drain valid frames
        var drain = [Float](repeating: 0.0, count: 240 * 2)
        drain.withUnsafeMutableBufferPointer { buf in
            _ = ringOnB.read(into: buf.baseAddress!, frameCount: 240)
            _ = ringOnA.read(into: buf.baseAddress!, frameCount: 240)
        }

        // Negative check: mis-signing with peer's key instead of sender's own localSessionKey MUST be rejected
        try engineA.upsertSubscriber(AudioUdpSubscriber(
            hostId: engineB.localHostId,
            ip: "127.0.0.1",
            port: portB,
            sessionKey: localKeyB, // Wrong key!
            wantSystemAudio: true,
            wantActiveMic: false
        ))
        try engineB.upsertSubscriber(AudioUdpSubscriber(
            hostId: engineA.localHostId,
            ip: "127.0.0.1",
            port: portA,
            sessionKey: localKeyA, // Wrong key!
            wantSystemAudio: true,
            wantActiveMic: false
        ))

        try aaeExpectEqual(engineA.sendSystemAudioFrame(interleavedStereo240: frameA), 1)
        try aaeExpectEqual(engineB.sendSystemAudioFrame(interleavedStereo240: frameB), 1)

        let rejectDeadline = Date().addingTimeInterval(0.4)
        while Date() < rejectDeadline {
            if engineB.metricsSnapshot().droppedAuthFailures >= 1 && engineA.metricsSnapshot().droppedAuthFailures >= 1 {
                break
            }
            usleep(2_000)
        }

        try aaeExpect(engineB.metricsSnapshot().droppedAuthFailures >= 1, "B must drop frame signed with wrong key")
        try aaeExpect(engineA.metricsSnapshot().droppedAuthFailures >= 1, "A must drop frame signed with wrong key")
        try aaeExpectEqual(ringOnB.availableToReadFrames, 0, "wrong-key frame must not enter B's ring buffer")
        try aaeExpectEqual(ringOnA.availableToReadFrames, 0, "wrong-key frame must not enter A's ring buffer")
    }

    check("AudioUdpMediaEngine：多 Sink 并发扇出（相同 PCM 副本）与单 Sink 摘除隔离") {
        let senderKey = Data((0..<16).map { UInt8($0 * 5 + 17) })
        let sender = AudioUdpMediaEngine(localHostId: "host-fanout-tx", localHostShortId: 0xAA00_BB01)
        let receiver = AudioUdpMediaEngine(localHostId: "host-fanout-rx", localHostShortId: 0xCC00_DD02)

        let rxPort = try receiver.start(preferredPort: 59_640)
        _ = try sender.start(preferredPort: rxPort)
        defer {
            sender.stop()
            receiver.stop()
        }

        try receiver.registerPeerSession(AudioUdpPeerSession(
            hostId: sender.localHostId,
            hostShortId: sender.localHostShortId,
            sessionKey: senderKey,
            isWiredLink: true
        ))
        try sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "127.0.0.1",
            port: rxPort,
            sessionKey: senderKey,
            wantSystemAudio: true,
            wantActiveMic: false
        ))

        let streamKey = AudioStreamKey(sourceHostShortId: sender.localHostShortId, streamKind: .hostSystemAudio)
        let ring1 = LockFreeAudioRingBuffer(requestedFrameCapacity: 4096, channels: 2, sampleRate: 48_000.0)
        let ring2 = LockFreeAudioRingBuffer(requestedFrameCapacity: 4096, channels: 2, sampleRate: 48_000.0)
        receiver.addReceiveRingBuffer(ring1, for: streamKey)
        receiver.addReceiveRingBuffer(ring2, for: streamKey)

        let frame1: [Float] = (0..<(240 * 2)).map { i in
            0.5 * sinf(2.0 * Float.pi * 750.0 * Float(i / 2) / 48_000.0)
        }
        try aaeExpectEqual(sender.sendSystemAudioFrame(interleavedStereo240: frame1), 1)

        let fanoutDeadline = Date().addingTimeInterval(0.5)
        while Date() < fanoutDeadline {
            if ring1.availableToReadFrames >= 240 && ring2.availableToReadFrames >= 240 {
                break
            }
            usleep(2_000)
        }

        try aaeExpectEqual(ring1.availableToReadFrames, 240, "ring1 must receive fanned-out stereo frame")
        try aaeExpectEqual(ring2.availableToReadFrames, 240, "ring2 must receive fanned-out stereo frame")

        var out1 = [Float](repeating: 0.0, count: 240 * 2)
        var out2 = [Float](repeating: 0.0, count: 240 * 2)
        let r1 = out1.withUnsafeMutableBufferPointer { ring1.read(into: $0.baseAddress!, frameCount: 240) }
        let r2 = out2.withUnsafeMutableBufferPointer { ring2.read(into: $0.baseAddress!, frameCount: 240) }
        try aaeExpectEqual(r1, 240)
        try aaeExpectEqual(r2, 240)
        try aaeExpectEqual(out1, out2, "both fanned-out rings must receive identical decoded PCM samples")

        var maxErr: Float = 0.0
        for i in 0..<out1.count {
            let err = abs(out1[i] - frame1[i])
            if err > maxErr { maxErr = err }
        }
        try aaeExpect(maxErr < 0.001, "decoded fan-out PCM error too high: \(maxErr)")

        // Remove ring1 -> only ring2 should continue receiving subsequent frames
        receiver.removeReceiveRingBuffer(ring1, for: streamKey)

        let frame2: [Float] = (0..<(240 * 2)).map { i in
            0.4 * cosf(2.0 * Float.pi * 1100.0 * Float(i / 2) / 48_000.0)
        }
        try aaeExpectEqual(sender.sendSystemAudioFrame(interleavedStereo240: frame2), 1)

        let secondDeadline = Date().addingTimeInterval(0.5)
        while Date() < secondDeadline {
            if ring2.availableToReadFrames >= 240 {
                break
            }
            usleep(2_000)
        }
        usleep(20_000)

        try aaeExpectEqual(ring1.availableToReadFrames, 0, "removed ring1 must stop receiving frames")
        try aaeExpectEqual(ring2.availableToReadFrames, 240, "remaining ring2 must continue receiving frames")
    }

    check("Wave 11: 多 Sink 离线点对点独立混音 DSP（sinkA=440Hz / sinkB=1000Hz / sinkC=双机混音 零串音与级联增益准确）") {
        let sampleRate: Double = 48_000.0
        let chunkFrames = 240 // 5ms
        let prefillFrames = 480 // 10ms target level so PI-ASRC stays locked at ~1.0x
        let warmupChunks = 3 // 15ms (settles 5ms LinearGainRamp cleanly)
        let measureChunks = 10 // 50ms = 2400 frames (440Hz=22 cycles, 1000Hz=50 exact integer cycles)
        let totalChunks = warmupChunks + measureChunks
        let totalInputFrames = prefillFrames + (totalChunks + 2) * chunkFrames

        let ampMac: Float = 0.40
        let ampWin: Float = 0.35

        // Generate 440Hz (hostMac) & 1000Hz (hostWin) stereo interleaved PCM streams
        var macStream = [Float](repeating: 0.0, count: totalInputFrames * 2)
        var winStream = [Float](repeating: 0.0, count: totalInputFrames * 2)
        for i in 0..<totalInputFrames {
            let t = Double(i) / sampleRate
            let sMac = ampMac * Float(sin(2.0 * Double.pi * 440.0 * t))
            let sWin = ampWin * Float(sin(2.0 * Double.pi * 1000.0 * t))
            macStream[i * 2] = sMac
            macStream[i * 2 + 1] = sMac
            winStream[i * 2] = sWin
            winStream[i * 2 + 1] = sWin
        }

        // Cascade gains using AudioCascadeGainCalculator (pureSoftwareDigital so digital multiplier carries full product)
        // sinkA: only hostMac (host=50%, out=100% -> 0.50)
        // sinkB: only hostWin (host=80%, out=100% -> 0.80)
        // sinkC: hostMac (host=50%, out=80% -> 0.40) + hostWin (host=75%, out=80% -> 0.60)
        let gainA_Mac = AudioCascadeGainCalculator.compute(
            hostVolume: 50, hostMuted: false, outputVolume: 100, outputMuted: false, gainMode: .pureSoftwareDigital
        ).digitalStreamMultiplier // 0.50
        let gainB_Win = AudioCascadeGainCalculator.compute(
            hostVolume: 80, hostMuted: false, outputVolume: 100, outputMuted: false, gainMode: .pureSoftwareDigital
        ).digitalStreamMultiplier // 0.80
        let gainC_Mac = AudioCascadeGainCalculator.compute(
            hostVolume: 50, hostMuted: false, outputVolume: 80, outputMuted: false, gainMode: .pureSoftwareDigital
        ).digitalStreamMultiplier // 0.40
        let gainC_Win = AudioCascadeGainCalculator.compute(
            hostVolume: 75, hostMuted: false, outputVolume: 80, outputMuted: false, gainMode: .pureSoftwareDigital
        ).digitalStreamMultiplier // 0.60

        let sinkA = CoreAudioDirectedOutputSink(deviceId: 901, deviceUid: "sink-a", isLoudspeaker: false, initialChannelCount: 2)
        let sinkB = CoreAudioDirectedOutputSink(deviceId: 902, deviceUid: "sink-b", isLoudspeaker: false, initialChannelCount: 2)
        let sinkC = CoreAudioDirectedOutputSink(deviceId: 903, deviceUid: "sink-c", isLoudspeaker: false, initialChannelCount: 2)

        let (_, ringA_Mac) = try sinkA.acquireSlot(forSourceId: "host-mac", targetGain: gainA_Mac, targetLevelMs: 10.0)
        let (_, ringB_Win) = try sinkB.acquireSlot(forSourceId: "host-win", targetGain: gainB_Win, targetLevelMs: 10.0)
        let (_, ringC_Mac) = try sinkC.acquireSlot(forSourceId: "host-mac", targetGain: gainC_Mac, targetLevelMs: 10.0)
        let (_, ringC_Win) = try sinkC.acquireSlot(forSourceId: "host-win", targetGain: gainC_Win, targetLevelMs: 10.0)

        // Verify strict per-sink slot isolation
        try aaeExpect(sinkA.ringBuffer(forSourceId: "host-win") == nil, "sinkA must NOT mount host-win")
        try aaeExpect(sinkB.ringBuffer(forSourceId: "host-mac") == nil, "sinkB must NOT mount host-mac")

        func writeSlice(_ src: [Float], startFrame: Int, frameCount: Int, into ring: LockFreeAudioRingBuffer) {
            let startIdx = startFrame * 2
            let endIdx = (startFrame + frameCount) * 2
            _ = ring.write(interleavedSamples: Array(src[startIdx..<endIdx]))
        }

        // Prefill 10ms into each active ring
        writeSlice(macStream, startFrame: 0, frameCount: prefillFrames, into: ringA_Mac)
        writeSlice(winStream, startFrame: 0, frameCount: prefillFrames, into: ringB_Win)
        writeSlice(macStream, startFrame: 0, frameCount: prefillFrames, into: ringC_Mac)
        writeSlice(winStream, startFrame: 0, frameCount: prefillFrames, into: ringC_Win)

        var outA: [Float] = []
        var outB: [Float] = []
        var outC: [Float] = []
        outA.reserveCapacity(measureChunks * chunkFrames)
        outB.reserveCapacity(measureChunks * chunkFrames)
        outC.reserveCapacity(measureChunks * chunkFrames)

        var leftBuf = [Float](repeating: 0.0, count: chunkFrames)
        var rightBuf = [Float](repeating: 0.0, count: chunkFrames)

        var cursor = prefillFrames
        for chunkIdx in 0..<totalChunks {
            writeSlice(macStream, startFrame: cursor, frameCount: chunkFrames, into: ringA_Mac)
            writeSlice(winStream, startFrame: cursor, frameCount: chunkFrames, into: ringB_Win)
            writeSlice(macStream, startFrame: cursor, frameCount: chunkFrames, into: ringC_Mac)
            writeSlice(winStream, startFrame: cursor, frameCount: chunkFrames, into: ringC_Win)
            cursor += chunkFrames

            func renderOne(_ sink: CoreAudioDirectedOutputSink) -> [Float] {
                leftBuf.withUnsafeMutableBufferPointer { lPtr in
                    rightBuf.withUnsafeMutableBufferPointer { rPtr in
                        sink.renderFramesForTesting(
                            left: lPtr.baseAddress!,
                            right: rPtr.baseAddress!,
                            frameCount: chunkFrames,
                            outputChannels: 2
                        )
                    }
                }
                return leftBuf
            }

            let blockA = renderOne(sinkA)
            let blockB = renderOne(sinkB)
            let blockC = renderOne(sinkC)

            if chunkIdx >= warmupChunks {
                outA.append(contentsOf: blockA)
                outB.append(contentsOf: blockB)
                outC.append(contentsOf: blockC)
            }
        }

        // Single-frequency DFT amplitude estimator: A(f) = (2/N) * |sum x[n] * e^{-j 2 pi f n / Fs}|
        func toneAmplitude(_ signal: [Float], freqHz: Double) -> Double {
            let n = signal.count
            var re = 0.0
            var im = 0.0
            let omega = 2.0 * Double.pi * freqHz / sampleRate
            for i in 0..<n {
                let x = Double(signal[i])
                let phase = omega * Double(i)
                re += x * cos(phase)
                im -= x * sin(phase)
            }
            return (2.0 / Double(n)) * hypot(re, im)
        }

        let a440 = toneAmplitude(outA, freqHz: 440.0)
        let a1000 = toneAmplitude(outA, freqHz: 1000.0)
        let b440 = toneAmplitude(outB, freqHz: 440.0)
        let b1000 = toneAmplitude(outB, freqHz: 1000.0)
        let c440 = toneAmplitude(outC, freqHz: 440.0)
        let c1000 = toneAmplitude(outC, freqHz: 1000.0)

        let expectedA440 = Double(gainA_Mac * ampMac) // 0.20
        let expectedB1000 = Double(gainB_Win * ampWin) // 0.28
        let expectedC440 = Double(gainC_Mac * ampMac) // 0.16
        let expectedC1000 = Double(gainC_Win * ampWin) // 0.21

        try aaeExpect(abs(a440 - expectedA440) < 0.015, "sinkA 440Hz amplitude expected \(expectedA440), got \(a440)")
        try aaeExpect(a1000 < 0.002, "sinkA must have ZERO 1000Hz crosstalk, got \(a1000)")

        try aaeExpect(abs(b1000 - expectedB1000) < 0.015, "sinkB 1000Hz amplitude expected \(expectedB1000), got \(b1000)")
        try aaeExpect(b440 < 0.002, "sinkB must have ZERO 440Hz crosstalk, got \(b440)")

        try aaeExpect(abs(c440 - expectedC440) < 0.015, "sinkC 440Hz amplitude expected \(expectedC440), got \(c440)")
        try aaeExpect(abs(c1000 - expectedC1000) < 0.015, "sinkC 1000Hz amplitude expected \(expectedC1000), got \(c1000)")

        // Dynamic route disconnect: release host-mac from sinkC -> 440Hz vanishes while 1000Hz continues cleanly
        sinkC.releaseSlot(forSourceId: "host-mac")
        try aaeExpect(sinkC.ringBuffer(forSourceId: "host-mac") == nil, "released host-mac slot must return nil")

        var outCAfterRelease: [Float] = []
        outCAfterRelease.reserveCapacity(measureChunks * chunkFrames)
        let releaseTotalFrames = (measureChunks + 2) * chunkFrames
        var extraWin = [Float](repeating: 0.0, count: releaseTotalFrames * 2)
        for i in 0..<releaseTotalFrames {
            let t = Double(cursor + i) / sampleRate
            let sWin = ampWin * Float(sin(2.0 * Double.pi * 1000.0 * t))
            extraWin[i * 2] = sWin
            extraWin[i * 2 + 1] = sWin
        }
        for k in 0..<measureChunks {
            writeSlice(extraWin, startFrame: k * chunkFrames, frameCount: chunkFrames, into: ringC_Win)
            leftBuf.withUnsafeMutableBufferPointer { lPtr in
                rightBuf.withUnsafeMutableBufferPointer { rPtr in
                    sinkC.renderFramesForTesting(
                        left: lPtr.baseAddress!,
                        right: rPtr.baseAddress!,
                        frameCount: chunkFrames,
                        outputChannels: 2
                    )
                }
            }
            outCAfterRelease.append(contentsOf: leftBuf)
        }
        let cPost440 = toneAmplitude(outCAfterRelease, freqHz: 440.0)
        let cPost1000 = toneAmplitude(outCAfterRelease, freqHz: 1000.0)
        try aaeExpect(cPost440 < 0.002, "sinkC after releasing host-mac must have ZERO 440Hz energy, got \(cPost440)")
        try aaeExpect(abs(cPost1000 - expectedC1000) < 0.015, "sinkC after releasing host-mac must keep 1000Hz at \(expectedC1000), got \(cPost1000)")
    }

    check("M3-Mac: AudioUdpMediaEngine 阻塞式唤醒管道启停与 hasActiveSecureMedia 遥测属性") {
        let engine = AudioUdpMediaEngine(localHostId: "11111111-1111-1111-1111-111111111111")
        try aaeExpectEqual(engine.hasActiveSecureMedia, false, "initial hasActiveSecureMedia must be false")

        let port = try engine.start(preferredPort: 59_670)
        try aaeExpect(port >= 59_670, "udpEngine must bind a valid port")
        try aaeExpectEqual(engine.isRunning, true)

        let localKey = Data((0..<16).map { UInt8($0 + 1) })
        let peerKey = Data((0..<16).map { UInt8($0 + 65) })
        guard let cap = RustMediaSession.capability, cap.hasPrefix(RustMediaSession.prefix) else {
            throw NSError(domain: "AudioAecAndEngineTests", code: 1, userInfo: [NSLocalizedDescriptionKey: "RustMediaSession.capability unavailable"])
        }
        let peerPubHex = String(cap.dropFirst(RustMediaSession.prefix.count))
        try aaeExpectEqual(peerPubHex.count, 64, "peerPubHex must be 64 hex chars")

        let session = AudioUdpPeerSession(
            hostId: "22222222-2222-2222-2222-222222222222",
            hostShortId: AudioHostShortId.derive(from: "22222222-2222-2222-2222-222222222222"),
            sessionKey: peerKey,
            isWiredLink: true
        )
        try engine.registerPeerSession(session, secureLocalKey: localKey, peerPublicHex: peerPubHex, syncClock: true)
        try aaeExpectEqual(engine.hasActiveSecureMedia, true, "hasActiveSecureMedia must become true after secure peer registration")

        // Clearing secure params must turn hasActiveSecureMedia back to false
        try engine.registerPeerSession(session, secureLocalKey: nil, peerPublicHex: nil, syncClock: false)
        try aaeExpectEqual(engine.hasActiveSecureMedia, false, "hasActiveSecureMedia must return to false after clearing secure media")

        let stopStart = DispatchTime.now().uptimeNanoseconds
        engine.stop()
        let stopElapsedMs = Double(DispatchTime.now().uptimeNanoseconds - stopStart) / 1_000_000.0
        try aaeExpectEqual(engine.isRunning, false)
        try aaeExpect(stopElapsedMs < 250.0, "wake-pipe stop must exit promptly without blocking, took \(stopElapsedMs)ms")

        // CoreAudioMicCaptureEngine init/stop lifecycle (verifies wake-pipe creation & cleanup without hardware)
        let micEngine = CoreAudioMicCaptureEngine()
        try aaeExpectEqual(micEngine.isRunning, false)
        micEngine.stop()
        try aaeExpectEqual(micEngine.isRunning, false)
    }

    check("M5-P0-1: KAME IPv6 Link-Local Scope 规范化、md_media_receive 返回码精确分类与禁发 MDA1 回退") {
        // 1. KAME embedded IPv6 link-local scope ID normalization (fe80:000e::1, scope_id=0 -> fe80::1, scope_id=14)
        var storage = sockaddr_storage()
        var sin6 = sockaddr_in6()
        sin6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        sin6.sin6_family = sa_family_t(AF_INET6)
        sin6.sin6_port = UInt16(49530).bigEndian
        sin6.sin6_scope_id = 0
        withUnsafeMutableBytes(of: &sin6.sin6_addr) { raw in
            for i in 0..<16 { raw[i] = 0 }
            raw[0] = 0xFE
            raw[1] = 0x80
            raw[2] = 0x00
            raw[3] = 0x0E // embedded scope ID = 14
            raw[15] = 0x01
        }
        withUnsafeMutablePointer(to: &storage) { stPtr in
            stPtr.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { p6 in
                p6.pointee = sin6
            }
        }
        AudioUdpMediaEngine.normalizeKameIPv6Scope(in: &storage)
        let normalized6 = withUnsafePointer(to: &storage) { stPtr in
            stPtr.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { $0.pointee }
        }
        try aaeExpectEqual(normalized6.sin6_scope_id, 14, "embedded KAME scope ID 0x000e must move to sin6_scope_id=14")
        var addrBytes = [UInt8](repeating: 0, count: 16)
        withUnsafeBytes(of: normalized6.sin6_addr) { raw in
            for i in 0..<16 { addrBytes[i] = raw[i] }
        }
        try aaeExpectEqual(addrBytes[0], 0xFE)
        try aaeExpectEqual(addrBytes[1], 0x80)
        try aaeExpectEqual(addrBytes[2], 0x00, "embedded KAME scope high byte must be cleared")
        try aaeExpectEqual(addrBytes[3], 0x00, "embedded KAME scope low byte must be cleared")
        try aaeExpectEqual(addrBytes[15], 0x01)

        // Already-clean fe80::1 with scope_id=9 stays intact
        var clean6 = normalized6
        clean6.sin6_scope_id = 9
        AudioUdpMediaEngine.normalizeKameIPv6Scope(in: &clean6)
        try aaeExpectEqual(clean6.sin6_scope_id, 9, "existing non-zero sin6_scope_id must be preserved")

        // Global IPv6 address (2001:db8:000e::1) must NOT be modified
        var global6 = sockaddr_in6()
        global6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        global6.sin6_family = sa_family_t(AF_INET6)
        withUnsafeMutableBytes(of: &global6.sin6_addr) { raw in
            raw[0] = 0x20
            raw[1] = 0x01
            raw[2] = 0x0D
            raw[3] = 0xB8
            raw[15] = 0x01
        }
        AudioUdpMediaEngine.normalizeKameIPv6Scope(in: &global6)
        try aaeExpectEqual(global6.sin6_scope_id, 0, "global IPv6 must keep scope_id=0")
        try withUnsafeBytes(of: global6.sin6_addr) { raw in
            try aaeExpectEqual(raw[2], 0x0D, "global IPv6 byte 2 must remain untouched")
            try aaeExpectEqual(raw[3], 0xB8, "global IPv6 byte 3 must remain untouched")
        }

        // 2. md_media_receive return code classification (-7 auth vs -2/-1/-3 protocol vs 0/1/2/3 accepted)
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: 0), .accepted(deliverAudio: false))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: 1), .accepted(deliverAudio: true))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: 2), .accepted(deliverAudio: false))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: 3), .accepted(deliverAudio: true))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: -7), .authFailure)
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: -2), .protocolError(status: -2))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: -1), .protocolError(status: -1))
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: -3), .protocolError(status: -3))

        // 3. allowLegacySystemAudioFallback == false blocks MDA1 system audio TX while awaiting MDA2 handshake
        let key = Data(repeating: 0xAB, count: 16)
        let tx = AudioUdpMediaEngine(localHostId: "mac-mda2-gate")
        _ = try tx.start(preferredPort: 59_710)
        defer { tx.stop() }
        try tx.upsertSubscriber(AudioUdpSubscriber(
            hostId: "win-mda2-peer",
            ip: "127.0.0.1",
            port: 59_711,
            sessionKey: key,
            wantSystemAudio: true,
            wantActiveMic: false,
            allowLegacySystemAudioFallback: false
        ))
        try aaeExpectEqual(tx.needsLegacySystemAudio, false, "allowLegacySystemAudioFallback=false must keep needsLegacySystemAudio=false")
        let stereoFrame = [Float](repeating: 0.25, count: 240 * 2)
        try aaeExpectEqual(tx.sendSystemAudioFrame(interleavedStereo240: stereoFrame), 0, "MDA1 system audio must NOT be sent when legacy fallback is disabled")
        try aaeExpectEqual(tx.metricsSnapshot().bytesSent, 0)
    }

    check("M5-AudioFix: SelfWriteEchoGuard 蓝牙 650ms/8% 宽容度、解静音过渡期旧音量容错与有线默认行为") {
        let guardObj = SelfWriteEchoGuard()
        try aaeExpectEqual(SelfWriteEchoGuard.bluetoothWindowMs, 650)
        try aaeExpectEqual(SelfWriteEchoGuard.bluetoothTolerancePercent, 8)
        try aaeExpectEqual(SelfWriteEchoGuard.unmuteTransitionWindowMs, 250)

        // 1. 蓝牙参数（650ms / 8%）
        guardObj.recordSelfWrite(
            deviceUid: "bt-1",
            targetVolumePercent: 60,
            targetMuted: false,
            windowMs: SelfWriteEchoGuard.bluetoothWindowMs,
            tolerancePercent: SelfWriteEchoGuard.bluetoothTolerancePercent,
            nowMs: 1_000
        )
        // 400ms 时 6% 差值（66 与 54）必须被抑制
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-1", observedVolumePercent: 66, observedMuted: false, nowMs: 1_400))
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-1", observedVolumePercent: 54, observedMuted: false, nowMs: 1_400))
        // 650ms 边界仍在窗口内，651ms 超时放行
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-1", observedVolumePercent: 60, observedMuted: false, nowMs: 1_650))
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "bt-1", observedVolumePercent: 60, observedMuted: false, nowMs: 1_651))
        // 12% 差值（72）超过 8% 容差，必须放行
        guardObj.recordSelfWrite(
            deviceUid: "bt-1",
            targetVolumePercent: 60,
            targetMuted: false,
            windowMs: 650,
            tolerancePercent: 8,
            nowMs: 2_000
        )
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "bt-1", observedVolumePercent: 72, observedMuted: false, nowMs: 2_400))

        // 2. 解静音过渡期 priorVolumePercent 容错（250ms 内且 muted=false 抑制；超时或 muted=true 放行）
        guardObj.recordSelfWrite(
            deviceUid: "bt-2",
            targetVolumePercent: 75,
            targetMuted: false,
            windowMs: 650,
            tolerancePercent: 8,
            priorVolumePercent: 30,
            nowMs: 3_000
        )
        // 200ms 内旧音量 30（及误差内 35）+ muted=false 被抑制
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-2", observedVolumePercent: 30, observedMuted: false, nowMs: 3_200))
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-2", observedVolumePercent: 35, observedMuted: false, nowMs: 3_200))
        // muted=true 与预期不符，绝不抑制
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "bt-2", observedVolumePercent: 30, observedMuted: true, nowMs: 3_200))
        // 超过 250ms 过渡期（3251ms）旧音量不再抑制，但目标音量 75 在 650ms 内仍抑制
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "bt-2", observedVolumePercent: 30, observedMuted: false, nowMs: 3_251))
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "bt-2", observedVolumePercent: 78, observedMuted: false, nowMs: 3_400))

        // 3. 默认有线参数（250ms / 2%）保持不变
        guardObj.recordSelfWrite(deviceUid: "wired-1", targetVolumePercent: 50, targetMuted: false, nowMs: 5_000)
        try aaeExpect(guardObj.shouldSuppressNotification(deviceUid: "wired-1", observedVolumePercent: 52, observedMuted: false, nowMs: 5_200))
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "wired-1", observedVolumePercent: 53, observedMuted: false, nowMs: 5_200))
        try aaeExpect(!guardObj.shouldSuppressNotification(deviceUid: "wired-1", observedVolumePercent: 50, observedMuted: false, nowMs: 5_251))
    }

    check("M5-AudioFix: SystemAudioOutputMonitor.setHardwareVolumeAndMute 严格先解静音再写音量与蓝牙回声抑制") {
        let btHeadset = LocalAudioEndpointSnapshot(
            deviceId: 42,
            deviceUid: "bt-airpods-uid",
            name: "AirPods Pro 2",
            isInput: true,
            isOutput: true,
            transport: .bluetooth,
            supportsHardwareVolume: true,
            volumePercent: 30,
            isMuted: true
        )
        let mockCatalog = MockCatalogReader(endpoints: [btHeadset])
        let monitor = SystemAudioOutputMonitor(
            reader: MockDefaultOutputReader(),
            catalogReader: mockCatalog,
            echoGuard: SelfWriteEchoGuard(),
            attachCoreAudioCatalogListeners: false
        )

        var externalEvents: [(String, Int, Bool)] = []
        monitor.onExternalHardwareVolumeChange = { uid, vol, muted in
            externalEvents.append((uid, vol, muted))
        }

        // 1. 解静音写入 72% -> 严格先 writeHardwareMute(false)，再 writeHardwareVolume(72)
        try aaeExpect(monitor.setHardwareVolumeAndMute(
            deviceUid: "bt-airpods-uid",
            volumePercent: 72,
            muted: false,
            nowMs: 10_000
        ))
        try aaeExpectEqual(
            mockCatalog.recordedWriteHistory(),
            ["mute(42,false)", "vol(42,72)"],
            "Unmute path MUST write mute=false strictly BEFORE volume"
        )

        // 2. 解静音过渡期（150ms 后 HAL 回告旧音量 30, muted=false）-> 抑制
        try aaeExpect(!monitor.handleObservedHardwareVolumeChange(
            deviceUid: "bt-airpods-uid",
            observedVolumePercent: 30,
            observedMuted: false,
            nowMs: 10_150
        ))
        // 3. 蓝牙 500ms 后 AVRCP 量化 6% 偏移（78%, muted=false）-> 抑制
        try aaeExpect(!monitor.handleObservedHardwareVolumeChange(
            deviceUid: "bt-airpods-uid",
            observedVolumePercent: 78,
            observedMuted: false,
            nowMs: 10_500
        ))
        try aaeExpectEqual(externalEvents.count, 0)

        // 4. 超过 650ms 窗口（10_651ms）-> 外部物理变更正常放行
        try aaeExpect(monitor.handleObservedHardwareVolumeChange(
            deviceUid: "bt-airpods-uid",
            observedVolumePercent: 78,
            observedMuted: false,
            nowMs: 10_651
        ))
        try aaeExpectEqual(externalEvents.count, 1)
        try aaeExpectEqual(externalEvents[0].1, 78)

        // 5. 静音写入 -> 仅调 writeHardwareMute(true)，不覆盖音量
        mockCatalog.clearWriteHistory()
        try aaeExpect(monitor.setHardwareVolumeAndMute(
            deviceUid: "bt-airpods-uid",
            volumePercent: 0,
            muted: true,
            nowMs: 12_000
        ))
        try aaeExpectEqual(
            mockCatalog.recordedWriteHistory(),
            ["mute(42,true)"],
            "Mute path must only call writeHardwareMute(true)"
        )

        // 6. readCurrentHardwareOutputVolumeAndMute 实时读取底层 HAL 状态并同步刷新快照缓存（防瞬态静音后缓存陈旧）
        try aaeExpectEqual(monitor.endpointSnapshot(forUid: "bt-airpods-uid")?.isMuted, true)
        mockCatalog.endpoints = [
            LocalAudioEndpointSnapshot(
                deviceId: 42,
                deviceUid: "bt-airpods-uid",
                name: "AirPods Pro 2",
                isInput: true,
                isOutput: true,
                transport: .bluetooth,
                supportsHardwareVolume: true,
                volumePercent: 64,
                isMuted: false
            ),
        ]
        let liveRead = monitor.readCurrentHardwareOutputVolumeAndMute(deviceUid: "bt-airpods-uid")
        try aaeExpectEqual(liveRead?.volumePercent, 64)
        try aaeExpectEqual(liveRead?.isMuted, false)
        try aaeExpectEqual(monitor.endpointSnapshot(forUid: "bt-airpods-uid")?.volumePercent, 64)
        try aaeExpectEqual(monitor.endpointSnapshot(forUid: "bt-airpods-uid")?.isMuted, false)
    }

    check("M5-AudioFix: AudioUdpMediaEngine 0xfe 主动探针构包、M2/非M2 吸收与无订阅者打洞") {
        guard let cap = RustMediaSession.capability, cap.hasPrefix(RustMediaSession.prefix) else {
            throw AudioEngineTestError(description: "RustMediaSession.capability unavailable")
        }
        let pubHex = String(cap.dropFirst(RustMediaSession.prefix.count))
        let saltA = Data(repeating: 0x41, count: 16)
        let saltB = Data(repeating: 0x42, count: 16)
        guard let sessA = RustMediaSession(local: saltA, remote: saltB, publicHex: pubHex),
              let sessB = RustMediaSession(local: saltB, remote: saltA, publicHex: pubHex) else {
            throw AudioEngineTestError(description: "failed to construct RustMediaSession pair")
        }

        let hostIdA = "11111111-2222-3333-4444-555555555551"
        let hostIdB = "11111111-2222-3333-4444-555555555552"
        let shortIdA: UInt32 = 0x1000_0001
        let shortIdB: UInt32 = 0x2000_0002

        // 1. makeSignedMediaProbe 生成 100B MDA2 0xfe 密文
        guard var probe = AudioUdpMediaEngine.makeSignedMediaProbe(
            session: sessA,
            localHostId: hostIdA,
            localHostShortId: shortIdA,
            osTier: 0
        ) else {
            throw AudioEngineTestError(description: "makeSignedMediaProbe returned nil")
        }
        try aaeExpectEqual(probe.count, 100, "signed probe must be exactly 100 bytes")
        try aaeExpectEqual(Array(probe.prefix(4)), [0x4D, 0x44, 0x41, 0x32], "probe magic must be MDA2")
        try aaeExpectEqual(probe[5], 0xFE, "probe stream kind byte must be 0xFE")

        // 2. 对端 M2 md_media_receive 返回 2（产出 100B reply，不交付音频），回包回到本端返回 0
        let clockA = Array(hostIdA.utf8).withUnsafeBufferPointer {
            md_media_clock_create($0.baseAddress, shortIdA, 0)
        }
        let clockB = Array(hostIdB.utf8).withUnsafeBufferPointer {
            md_media_clock_create($0.baseAddress, shortIdB, 1)
        }
        defer {
            md_media_clock_destroy(clockA)
            md_media_clock_destroy(clockB)
        }
        try aaeExpect(clockA != nil && clockB != nil, "media clocks must be created")

        var reply = Data(count: 100)
        let rcOnB: Int32 = probe.withUnsafeMutableBytes { pRaw in
            reply.withUnsafeMutableBytes { rRaw in
                md_media_receive(
                    clockB,
                    sessB.handle,
                    pRaw.bindMemory(to: UInt8.self).baseAddress,
                    pRaw.count,
                    2_000_000_000_000,
                    rRaw.bindMemory(to: UInt8.self).baseAddress
                )
            }
        }
        try aaeExpectEqual(rcOnB, 2, "M2 peer receiving active 0xfe probe must return 2 (reply ready, no audio)")
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: rcOnB), .accepted(deliverAudio: false))

        var scratch = Data(count: 100)
        let rcReplyOnA: Int32 = reply.withUnsafeMutableBytes { rRaw in
            scratch.withUnsafeMutableBytes { sRaw in
                md_media_receive(
                    clockA,
                    sessA.handle,
                    rRaw.bindMemory(to: UInt8.self).baseAddress,
                    rRaw.count,
                    2_000_000_001_000,
                    sRaw.bindMemory(to: UInt8.self).baseAddress
                )
            }
        }
        try aaeExpectEqual(rcReplyOnA, 0, "reply returned to sender without path clock pending t1 must return 0")
        try aaeExpectEqual(AudioMda2ReceiveDisposition.classify(status: rcReplyOnA), .accepted(deliverAudio: false))

        // 3. 非 M2 路径 openNonM2MediaPacket 打开 0xfe 探针后返回 status == 0（deliverAudio == false）
        guard var probeForNonM2 = AudioUdpMediaEngine.makeSignedMediaProbe(
            session: sessA,
            localHostId: hostIdA,
            localHostShortId: shortIdA,
            osTier: 0
        ) else {
            throw AudioEngineTestError(description: "second makeSignedMediaProbe returned nil")
        }
        let nonM2Status = AudioUdpMediaEngine.openNonM2MediaPacket(media: sessB, datagram: &probeForNonM2)
        try aaeExpectEqual(probeForNonM2[5], 0xFE)
        try aaeExpectEqual(nonM2Status, 0, "non-M2 path must return 0 for authenticated 0xfe probe")
        try aaeExpectEqual(
            AudioMda2ReceiveDisposition.classify(status: nonM2Status),
            .accepted(deliverAudio: false),
            "non-M2 0xfe probe must never be delivered as audio"
        )

        // 4. 端到端 UDP 环回验证：无 subscribers 时依赖 peerUdpEndpoints 发送探针，且非 M2 接收端零误报零丢弃
        let engineA = AudioUdpMediaEngine(localHostId: hostIdA, localHostShortId: shortIdA)
        let engineB = AudioUdpMediaEngine(localHostId: hostIdB, localHostShortId: shortIdB)
        let portA = try engineA.start(preferredPort: 59_740)
        let portB = try engineB.start(preferredPort: portA)
        defer {
            engineA.stop()
            engineB.stop()
        }

        try engineA.registerPeerSession(
            AudioUdpPeerSession(hostId: hostIdB, hostShortId: shortIdB, sessionKey: saltB, isWiredLink: true),
            secureLocalKey: saltA,
            peerPublicHex: pubHex,
            syncClock: false,
            peerIp: "127.0.0.1",
            peerPort: portB
        )
        try engineB.registerPeerSession(
            AudioUdpPeerSession(hostId: hostIdA, hostShortId: shortIdA, sessionKey: saltA, isWiredLink: true),
            secureLocalKey: saltB,
            peerPublicHex: pubHex,
            syncClock: false,
            peerIp: "127.0.0.1",
            peerPort: portA
        )

        var deliveredAudioCount = 0
        engineB.onRawMda2DatagramReceived = { _, _, _ in
            deliveredAudioCount += 1
        }

        try aaeExpect(engineA.sendMediaProbe(toHostId: hostIdB), "sendMediaProbe must succeed via peerUdpEndpoints even without subscribers")
        try aaeExpectEqual(engineA.sendMediaProbesToAllSecurePeers(), 1, "sendMediaProbesToAllSecurePeers must send 1 probe")

        usleep(40_000)
        let bMetrics = engineB.metricsSnapshot()
        try aaeExpectEqual(deliveredAudioCount, 0, "0xfe probe must not invoke onRawMda2DatagramReceived")
        try aaeExpectEqual(bMetrics.packetsReceived, 0, "0xfe probe must not count as audio packetsReceived")
        try aaeExpectEqual(bMetrics.droppedUnknownPeer, 0)
        try aaeExpectEqual(bMetrics.droppedAuthFailures, 0)
        try aaeExpectEqual(bMetrics.droppedProtocolErrors, 0)
    }

    check("M5-AudioMicSync: BlackHole 64ch 虚拟麦优先级匹配与多声道 ChannelMap [0, 1, -1, ...] 构造") {
        let builtIn = LocalAudioEndpointSnapshot(
            deviceId: 10,
            deviceUid: "BuiltInSpeakerDevice",
            name: "MacBook Pro Speakers",
            isInput: false,
            isOutput: true,
            transport: .builtIn,
            channelCount: 2
        )
        let bh64 = LocalAudioEndpointSnapshot(
            deviceId: 64,
            deviceUid: "BlackHole64ch_UID",
            name: "BlackHole 64ch",
            isInput: true,
            isOutput: true,
            transport: .virtual,
            inputChannelCount: 64,
            outputChannelCount: 64,
            channelCount: 64
        )
        let bh2 = LocalAudioEndpointSnapshot(
            deviceId: 2,
            deviceUid: "BlackHole2ch_UID",
            name: "BlackHole 2ch",
            isInput: true,
            isOutput: true,
            transport: .virtual,
            channelCount: 2
        )
        let miVirt = LocalAudioEndpointSnapshot(
            deviceId: 1,
            deviceUid: "MiDisplayVirtual_UID",
            name: "MiDisplay Virtual",
            isInput: true,
            isOutput: true,
            transport: .virtual,
            channelCount: 2
        )
        let sf2 = LocalAudioEndpointSnapshot(
            deviceId: 99,
            deviceUid: "Soundflower2ch_UID",
            name: "Soundflower (2ch)",
            isInput: true,
            isOutput: true,
            transport: .virtual,
            channelCount: 2
        )

        // 1. 仅安装 BlackHole 64ch 时成功匹配并暴露 targetDeviceUid
        let onlyBh64 = MacVirtualMicBridge.detectVirtualMic(from: [builtIn, bh64])
        try aaeExpectEqual(onlyBh64, .available(deviceId: 64, deviceUid: "BlackHole64ch_UID", name: "BlackHole 64ch"))
        try aaeExpectEqual(onlyBh64.targetDeviceUid, "BlackHole64ch_UID")

        // 2. 优先级顺序：MiDisplay Virtual > BlackHole 2ch > BlackHole 64ch > Soundflower (2ch)
        try aaeExpectEqual(
            MacVirtualMicBridge.detectVirtualMic(from: [sf2, bh64, bh2, miVirt]).targetDeviceUid,
            "MiDisplayVirtual_UID"
        )
        try aaeExpectEqual(
            MacVirtualMicBridge.detectVirtualMic(from: [sf2, bh64, bh2]).targetDeviceUid,
            "BlackHole2ch_UID"
        )
        try aaeExpectEqual(
            MacVirtualMicBridge.detectVirtualMic(from: [sf2, bh64]).targetDeviceUid,
            "BlackHole64ch_UID"
        )
        try aaeExpectEqual(
            MacVirtualMicBridge.detectVirtualMic(from: [builtIn, sf2]).targetDeviceUid,
            "Soundflower2ch_UID"
        )
        try aaeExpectEqual(MacVirtualMicBridge.detectVirtualMic(from: [builtIn]), .notInstalled)

        // 3. ChannelMap 构造：<=2ch 返回 nil；16ch/64ch 返回 [0, 1, -1, -1, ...] 精确清零多余通道
        try aaeExpect(CoreAudioDirectedOutputSink.buildStereoChannelMap(deviceChannelCount: 1) == nil, "1ch should not require channelMap")
        try aaeExpect(CoreAudioDirectedOutputSink.buildStereoChannelMap(deviceChannelCount: 2) == nil, "2ch should not require channelMap")

        guard let map16 = CoreAudioDirectedOutputSink.buildStereoChannelMap(deviceChannelCount: 16) else {
            throw AudioEngineTestError(description: "16ch channelMap must not be nil")
        }
        try aaeExpectEqual(map16.count, 16)
        try aaeExpectEqual(map16[0], 0)
        try aaeExpectEqual(map16[1], 1)
        try aaeExpect(map16.dropFirst(2).allSatisfy { $0 == -1 }, "16ch ch2..ch15 must all be -1")

        guard let map64 = CoreAudioDirectedOutputSink.buildStereoChannelMap(deviceChannelCount: 64) else {
            throw AudioEngineTestError(description: "64ch channelMap must not be nil")
        }
        try aaeExpectEqual(map64.count, 64)
        try aaeExpectEqual(map64[0], 0)
        try aaeExpectEqual(map64[1], 1)
        try aaeExpect(map64.dropFirst(2).allSatisfy { $0 == -1 }, "64ch ch2..ch63 must all be -1")
    }

    check("RC-3A: testOneWayHardwareInputUnmuteAndEchoGuardNeverSwallowsObservedMute") {
        // 1. SelfWriteEchoGuard：写音量令牌 (targetMuted == nil) 绝不吞掉真实的 observedMuted == true 硬件静音告警
        let guardObj = SelfWriteEchoGuard(windowMs: 250, tolerancePercent: 2)
        guardObj.recordSelfWrite(deviceUid: "bt-mic", targetVolumePercent: 50, targetMuted: nil, nowMs: 1_000)
        try aaeExpect(
            guardObj.shouldSuppressNotification(deviceUid: "bt-mic", observedVolumePercent: 50, observedMuted: false, nowMs: 1_050),
            "Matching volume with observedMuted=false must still be suppressed"
        )
        try aaeExpect(
            guardObj.shouldSuppressNotification(deviceUid: "bt-mic", observedVolumePercent: 50, observedMuted: nil, nowMs: 1_050),
            "Matching volume with observedMuted=nil must still be suppressed"
        )
        try aaeExpect(
            !guardObj.shouldSuppressNotification(deviceUid: "bt-mic", observedVolumePercent: 50, observedMuted: true, nowMs: 1_050),
            "Volume-only token (targetMuted==nil) MUST NEVER swallow observedMuted==true!"
        )

        // 2. AirPods 模型（supportsHardwareInputVolume == false, supportsHardwareInputMute == true, isInputMuted == true）
        let airpodsMic = LocalAudioEndpointSnapshot(
            deviceId: 77,
            deviceUid: "AA-BB-CC-DD-EE-FF:input",
            name: "AirPods Pro",
            isInput: true,
            isOutput: false,
            transport: .bluetooth,
            inputChannelCount: 1,
            outputChannelCount: 0,
            channelCount: 1,
            supportsHardwareInputVolume: false,
            supportsHardwareInputMute: true,
            inputVolumePercent: 100,
            isInputMuted: true
        )
        let mockCatalog = MockCatalogReader(endpoints: [airpodsMic])
        let monitor = SystemAudioOutputMonitor(
            reader: MockDefaultOutputReader(),
            catalogReader: mockCatalog,
            echoGuard: SelfWriteEchoGuard(),
            attachCoreAudioCatalogListeners: false
        )

        // 单向解静音必须写入 inMute(77,false)，且绝不误写 inVol，同步清除缓存 isInputMuted=false
        try aaeExpect(
            monitor.setHardwareInputMute(deviceUid: airpodsMic.deviceUid, muted: false, restoreVolumePercent: 80, nowMs: 5_000),
            "AirPods one-way hardware input unmute must succeed"
        )
        try aaeExpectEqual(mockCatalog.recordedWriteHistory(), ["inMute(77,false)"], "AirPods without input volume must only write hardware input mute=false")
        try aaeExpectEqual(monitor.cachedAllEndpoints.first(where: { $0.deviceUid == airpodsMic.deviceUid })?.isInputMuted, false)

        // 蓝牙 650ms 窗内自身解静音回声 (muted=false) 被抑制，但若 coreaudiod 立即把静音翻回 true 必须放行自愈
        try aaeExpect(
            !monitor.handleObservedHardwareInputVolumeChange(deviceUid: airpodsMic.deviceUid, observedVolumePercent: 100, observedMuted: false, nowMs: 5_400),
            "Self unmute echo within 650ms BT window must be suppressed"
        )
        try aaeExpect(
            monitor.handleObservedHardwareInputVolumeChange(deviceUid: airpodsMic.deviceUid, observedVolumePercent: 100, observedMuted: true, nowMs: 5_400),
            "Observed hardware muted=true must NEVER be swallowed by unmute echo token"
        )

        // 3. 缓存未命中 + 缓存 supportsHardwareInputMute=false 实时重读回退：仍能单向清除硬件静音位
        let hotReconnectCatalog = MockCatalogReader(endpoints: [])
        let hotMonitor = SystemAudioOutputMonitor(
            reader: MockDefaultOutputReader(),
            catalogReader: hotReconnectCatalog,
            echoGuard: SelfWriteEchoGuard(),
            attachCoreAudioCatalogListeners: false
        )
        // 热重连后底层目录已有 AirPods，即使其快照 supportsHardwareInputMute=false，实时探测发现 isMuted=true 亦会触发单向解静音
        let staleFlagAirPods = LocalAudioEndpointSnapshot(
            deviceId: 88,
            deviceUid: "11-22-33-44-55-66:input",
            name: "AirPods 4",
            isInput: true,
            isOutput: false,
            transport: .bluetooth,
            inputChannelCount: 1,
            outputChannelCount: 0,
            channelCount: 1,
            supportsHardwareInputVolume: false,
            supportsHardwareInputMute: false,
            inputVolumePercent: 100,
            isInputMuted: true
        )
        hotReconnectCatalog.endpoints = [staleFlagAirPods]
        hotReconnectCatalog.liveInputStateOverride = (100, true, false, true)
        try aaeExpect(
            hotMonitor.setHardwareInputMute(deviceUid: staleFlagAirPods.deviceUid, muted: false, restoreVolumePercent: 75, nowMs: 8_000),
            "Cache-miss + live probe fallback must clear AirPods hardware input mute"
        )
        try aaeExpectEqual(hotReconnectCatalog.recordedWriteHistory(), ["inMute(88,false)"])
    }

    if failed > 0 {
        fputs("❌ AudioAecAndEngineTests: \(passed) passed, \(failed) failed\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 AudioAecAndEngineTests 单元测试通过")
}
