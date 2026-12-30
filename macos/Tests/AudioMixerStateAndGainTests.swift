import Foundation

private struct AudioMixerStateTestError: Error, CustomStringConvertible {
    let description: String
}

private func amsExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw AudioMixerStateTestError(description: message)
    }
}

private func amsExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AudioMixerStateTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

private func amsExpectNear(_ actual: Double, _ expected: Double, tolerance: Double, _ message: String = "") throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AudioMixerStateTestError(description: "\(prefix)expected \(expected) ± \(tolerance), got \(actual)")
    }
}

func runAudioMixerStateAndGainTests() {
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

    print("AudioMixerStateAndGainTests:")

    check("乘法级联与硬件/数字增益防双重衰减 (§8.3 #1)") {
        // Win=80%, AirPods=20%, osEndpointHardware => acoustic 16%, hw=20%, digital=0.80f (NOT 0.16f!)
        let hw = AudioCascadeGainCalculator.compute(
            hostVolume: 80,
            hostMuted: false,
            outputVolume: 20,
            outputMuted: false,
            gainMode: .osEndpointHardware
        )
        try amsExpectNear(hw.effectiveAcousticPercent, 16.0, tolerance: 1e-6)
        try amsExpectNear(Double(hw.effectiveAcousticGain), 0.16, tolerance: 1e-5)
        try amsExpectEqual(hw.hardwareTargetPercent, 20)
        try amsExpectNear(Double(hw.digitalStreamMultiplier), 0.80, tolerance: 1e-5, "hardware mode must NOT square-attenuate")

        // smartMonitorBleAdb and ddcHardwareVcp62 follow the same anti-double-attenuation invariant
        for mode in [OutputGainControlMode.smartMonitorBleAdb, .ddcHardwareVcp62] {
            let r = AudioCascadeGainCalculator.compute(
                hostVolume: 60,
                hostMuted: false,
                outputVolume: 50,
                outputMuted: false,
                gainMode: mode
            )
            try amsExpectNear(r.effectiveAcousticPercent, 30.0, tolerance: 1e-6)
            try amsExpectEqual(r.hardwareTargetPercent, 50)
            try amsExpectNear(Double(r.digitalStreamMultiplier), 0.60, tolerance: 1e-5)
        }

        // pureSoftwareDigital => hardwareTargetPercent=nil, digitalStreamMultiplier=0.16f
        let sw = AudioCascadeGainCalculator.compute(
            hostVolume: 80,
            hostMuted: false,
            outputVolume: 20,
            outputMuted: false,
            gainMode: .pureSoftwareDigital
        )
        try amsExpectNear(sw.effectiveAcousticPercent, 16.0, tolerance: 1e-6)
        try amsExpectEqual(sw.hardwareTargetPercent, nil)
        try amsExpectNear(Double(sw.digitalStreamMultiplier), 0.16, tolerance: 1e-5)

        // Output muted => hardwareTargetPercent=0, digital=0, acoustic=0
        let outMuted = AudioCascadeGainCalculator.compute(
            hostVolume: 80,
            hostMuted: false,
            outputVolume: 50,
            outputMuted: true,
            gainMode: .osEndpointHardware
        )
        try amsExpectEqual(outMuted.hardwareTargetPercent, 0)
        try amsExpectNear(Double(outMuted.digitalStreamMultiplier), 0.0, tolerance: 1e-6)
        try amsExpectNear(outMuted.effectiveAcousticPercent, 0.0, tolerance: 1e-6)

        // Host muted => hardwareTargetPercent keeps outputVolume, digital=0, acoustic=0
        let hostMuted = AudioCascadeGainCalculator.compute(
            hostVolume: 80,
            hostMuted: true,
            outputVolume: 50,
            outputMuted: false,
            gainMode: .osEndpointHardware
        )
        try amsExpectEqual(hostMuted.hardwareTargetPercent, 50)
        try amsExpectNear(Double(hostMuted.digitalStreamMultiplier), 0.0, tolerance: 1e-6)
        try amsExpectNear(hostMuted.effectiveAcousticPercent, 0.0, tolerance: 1e-6)
    }

    check("零滑轨水位手势算法：<5pt 单击与 >=5pt 横拖映射 (§8.3 #2)") {
        try amsExpectEqual(LiquidScrubMath.dragThreshold, 5.0)
        try amsExpectEqual(LiquidScrubMath.isDragGesture(dx: 4.2), false)
        try amsExpectEqual(LiquidScrubMath.isDragGesture(dx: -4.99), false)
        try amsExpectEqual(LiquidScrubMath.isDragGesture(dx: 5.0), true)
        try amsExpectEqual(LiquidScrubMath.isDragGesture(dx: -5.0), true)

        // tileWidth = 180 => span = max(100, 0.85 * 180) = 153.0
        try amsExpectNear(LiquidScrubMath.effectiveSpan(tileWidth: 180.0), 153.0, tolerance: 1e-6)
        // small tileWidth = 80 => span = max(100, 68) = 100.0
        try amsExpectNear(LiquidScrubMath.effectiveSpan(tileWidth: 80.0), 100.0, tolerance: 1e-6)

        // startVolume=30, dx=42, tileWidth=180 => 30 + (42/153)*100 = 57.45 => 57
        try amsExpectEqual(LiquidScrubMath.computeTargetVolume(startVolume: 30, dx: 42.0, tileWidth: 180.0), 57)
        // clamping to [0, 100]
        try amsExpectEqual(LiquidScrubMath.computeTargetVolume(startVolume: 90, dx: 100.0, tileWidth: 180.0), 100)
        try amsExpectEqual(LiquidScrubMath.computeTargetVolume(startVolume: 10, dx: -100.0, tileWidth: 180.0), 0)
    }

    check("单选互斥麦克风、0% 回弹 70% 与三栏安全恢复默认音量 (§8.3 #2)") {
        var state = DistributedAudioMixerState()
        let micA = "mac::BuiltInMic"
        let micB = "win::UsbMic"
        state.micStates[micB] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true, stamp: .init(lamportSeq: 1, writerHostId: "win"))

        let res1 = AudioMixerStateReducer.selectActiveMic(
            state: &state,
            globalId: micA,
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(res1.applied, true)
        try amsExpectEqual(res1.micRevealed, true)
        try amsExpectEqual(state.activeMicGlobalId, micA)
        try amsExpectEqual(state.micStates[micA]?.volume, 70)
        try amsExpectEqual(state.micStates[micA]?.muted, false)

        // Switch to micB whose preset was muted=true, volume=0 => preserves preset muted=true without forced unmute!
        let res2 = AudioMixerStateReducer.selectActiveMic(
            state: &state,
            globalId: micB,
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(res2.applied, true)
        try amsExpectEqual(res2.previousMicGlobalId, micA)
        try amsExpectEqual(res2.micRevealed, true)
        try amsExpectEqual(res2.restoredDefaultVolume, false)
        try amsExpectEqual(state.activeMicGlobalId, micB)
        try amsExpectEqual(state.micStates[micB]?.volume, 0)
        try amsExpectEqual(state.micStates[micB]?.muted, true)

        // Unmuted mic with volume=0 still bounces back to default 70%
        let micC = "win::ZeroUnmutedMic"
        state.micStates[micC] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: false, stamp: .init(lamportSeq: 3, writerHostId: "win"))
        let res3 = AudioMixerStateReducer.selectActiveMic(
            state: &state,
            globalId: micC,
            nowStamp: .init(lamportSeq: 4, writerHostId: "mac")
        )
        try amsExpectEqual(res3.applied, true)
        try amsExpectEqual(res3.restoredDefaultVolume, true)
        try amsExpectEqual(state.micStates[micC]?.volume, 70)
        try amsExpectEqual(state.micStates[micC]?.muted, false)

        // Safe default recovery volumes when unmuting from volume=0, preMuteVolume=0
        state.micStates["m0"] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true)
        state.hostSources["h0"] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true)
        state.outputDevices["o0"] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true)

        let unmutedMic = AudioMixerStateReducer.toggleMute(state: &state, category: .mic, entityId: "m0", nowStamp: .init(lamportSeq: 4, writerHostId: "mac"))
        let unmutedHost = AudioMixerStateReducer.toggleMute(state: &state, category: .host, entityId: "h0", nowStamp: .init(lamportSeq: 5, writerHostId: "mac"))
        let unmutedOut = AudioMixerStateReducer.toggleMute(state: &state, category: .output, entityId: "o0", nowStamp: .init(lamportSeq: 6, writerHostId: "mac"))
        try amsExpectEqual(unmutedMic.volume, 70)
        try amsExpectEqual(unmutedHost.volume, 60)
        try amsExpectEqual(unmutedOut.volume, 40)

        // preMuteVolume takes priority over default when set
        state.outputDevices["o1"] = VolumeMuteState(volume: 0, preMuteVolume: 25, muted: true)
        let restored = AudioMixerStateReducer.toggleMute(state: &state, category: .output, entityId: "o1", nowStamp: .init(lamportSeq: 7, writerHostId: "mac"))
        try amsExpectEqual(restored.volume, 25)
        try amsExpectEqual(restored.muted, false)
    }

    check("Per-Entity LWW 并发乱序幂等合并 (§8.3 #3)") {
        let m1 = AudioTileMutationPacket(
            entityKind: "host",
            entityId: "mac-uuid",
            volume: 65,
            preMuteVolume: 65,
            muted: false,
            lamportSeq: 10,
            writerHostId: "mac-uuid"
        )
        let m2 = AudioTileMutationPacket(
            entityKind: "output",
            entityId: "win-uuid::dac",
            volume: 35,
            preMuteVolume: 35,
            muted: false,
            lamportSeq: 10,
            writerHostId: "win-uuid"
        )
        // Same entity conflict at identical lamportSeq=12: lexicographic tie-break ("win-uuid" > "mac-uuid")
        let m3a = AudioTileMutationPacket(
            entityKind: "output",
            entityId: "mac-uuid::airpods",
            volume: 40,
            preMuteVolume: 40,
            muted: false,
            lamportSeq: 12,
            writerHostId: "mac-uuid"
        )
        let m3b = AudioTileMutationPacket(
            entityKind: "output",
            entityId: "mac-uuid::airpods",
            volume: 55,
            preMuteVolume: 55,
            muted: false,
            lamportSeq: 12,
            writerHostId: "win-uuid"
        )
        let mStale = AudioTileMutationPacket(
            entityKind: "output",
            entityId: "mac-uuid::airpods",
            volume: 99,
            preMuteVolume: 99,
            muted: false,
            lamportSeq: 11,
            writerHostId: "zzz-uuid"
        )

        var nodeA = DistributedAudioMixerState()
        for m in [m1, m2, m3a, m3b, mStale] {
            _ = AudioMixerStateReducer.applyRemoteMutation(state: &nodeA, mutation: m)
        }

        var nodeB = DistributedAudioMixerState()
        for m in [mStale, m3b, m2, m3a, m1, m3b] {
            _ = AudioMixerStateReducer.applyRemoteMutation(state: &nodeB, mutation: m)
        }

        try amsExpectEqual(nodeA, nodeB, "out-of-order and duplicate mutations must converge identically")
        try amsExpectEqual(nodeA.hostSources["mac-uuid"]?.volume, 65)
        try amsExpectEqual(nodeA.outputDevices["win-uuid::dac"]?.volume, 35)
        try amsExpectEqual(nodeA.outputDevices["mac-uuid::airpods"]?.volume, 55, "win-uuid > mac-uuid tie-breaker must win")

        // Full state merge idempotence
        var merged = nodeA
        let changedAgain = AudioMixerStateReducer.mergeRemoteState(local: &merged, remote: nodeB)
        try amsExpectEqual(changedAgain, false, "merging identical state must be a no-op")
    }

    check("防社死耳机断连状态机：绝不自动点亮内置扬声器 (§8.3 #4)") {
        let localHost = "mac-host"
        let airpodsId = AudioEndpointDescriptor.makeGlobalId(hostId: localHost, platformUid: "AirPodsPro")
        let speakerId = AudioEndpointDescriptor.makeGlobalId(hostId: localHost, platformUid: "BuiltInSpeaker")
        let deskDacId = AudioEndpointDescriptor.makeGlobalId(hostId: localHost, platformUid: "UsbDac")

        var catalog = [
            AudioEndpointDescriptor(
                hostId: localHost,
                hostShortName: "MacBook",
                platformUid: "AirPodsPro",
                displayName: "AirPods Pro",
                isInput: false,
                kind: .headphones
            ),
            AudioEndpointDescriptor(
                hostId: localHost,
                hostShortName: "MacBook",
                platformUid: "BuiltInSpeaker",
                displayName: "MacBook Speakers",
                isInput: false,
                kind: .builtInSpeaker
            ),
            AudioEndpointDescriptor(
                hostId: localHost,
                hostShortName: "MacBook",
                platformUid: "UsbDac",
                displayName: "Desktop DAC",
                isInput: false,
                kind: .externalSpeaker
            )
        ]

        var state = DistributedAudioMixerState()
        state.outputDevices[airpodsId] = VolumeMuteState(volume: 45, preMuteVolume: 45, muted: false)
        state.outputDevices[speakerId] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: true)
        state.outputDevices[deskDacId] = VolumeMuteState(volume: 60, preMuteVolume: 60, muted: true)

        let guardRes = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &state,
            catalog: &catalog,
            globalId: airpodsId,
            localHostId: localHost,
            nowStamp: .init(lamportSeq: 20, writerHostId: localHost)
        )

        try amsExpectEqual(guardRes.wasPersonalHeadphone, true)
        try amsExpectEqual(guardRes.suspendedByDisconnect, true)
        try amsExpectEqual(guardRes.shouldEngageLocalMuteGuard, true, "0 active local outputs remaining must engage mute guard")
        try amsExpectEqual(guardRes.remainingActiveLocalOutputIds, [])
        try amsExpectEqual(state.outputDevices[airpodsId]?.muted, true)
        try amsExpectEqual(state.outputDevices[speakerId]?.muted, true, "builtInSpeaker MUST stay muted")
        try amsExpectEqual(catalog[0].isOnline, false)
        try amsExpectEqual(catalog[0].isSuspendedByDisconnect, true)

        // When another local output (UsbDac) is still active, shouldEngageLocalMuteGuard == false
        catalog[0].isOnline = true
        catalog[0].isSuspendedByDisconnect = false
        state.outputDevices[airpodsId]?.muted = false
        state.outputDevices[deskDacId]?.muted = false

        let guardRes2 = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &state,
            catalog: &catalog,
            globalId: airpodsId,
            localHostId: localHost,
            nowStamp: .init(lamportSeq: 21, writerHostId: localHost)
        )
        try amsExpectEqual(guardRes2.shouldEngageLocalMuteGuard, false)
        try amsExpectEqual(guardRes2.remainingActiveLocalOutputIds, [deskDacId])
        try amsExpectEqual(state.outputDevices[speakerId]?.muted, true)
    }

    check("AEC3 智能启停决策 24 组合完整真值表 (§8.3 #7)") {
        let airpods = AudioEndpointDescriptor(
            hostId: "mac",
            hostShortName: "Mac",
            platformUid: "airpods",
            displayName: "AirPods Pro",
            isInput: false,
            kind: .headphones
        )
        let redmi = AudioEndpointDescriptor(
            hostId: "win",
            hostShortName: "Win",
            platformUid: "redmi27u",
            displayName: "Redmi 27U",
            isInput: false,
            kind: .displaySpeaker,
            gainMode: .smartMonitorBleAdb
        )
        let macSpeaker = AudioEndpointDescriptor(
            hostId: "mac",
            hostShortName: "Mac",
            platformUid: "speaker",
            displayName: "MacBook Speakers",
            isInput: false,
            kind: .builtInSpeaker
        )

        let micCases: [(label: String, micId: String?, micMuted: Bool, isLive: Bool)] = [
            ("无麦", nil, false, false),
            ("闭麦", "mac::mic", true, false),
            ("开麦", "mac::mic", false, true)
        ]
        let outputCases: [(label: String, outputs: [AudioEndpointDescriptor], hasLoudspeaker: Bool)] = [
            ("无输出", [], false),
            ("仅 AirPods", [airpods], false),
            ("AirPods + Redmi 27U", [airpods, redmi], true),
            ("仅 Mac 扬声器", [macSpeaker], true)
        ]
        let settingCases: [Bool] = [true, false]

        var evaluated = 0
        var activeCount = 0
        for mic in micCases {
            for out in outputCases {
                for enabled in settingCases {
                    evaluated += 1
                    let expected = mic.isLive && out.hasLoudspeaker && enabled
                    let actual = AudioAecDecision.shouldActivateAec3(
                        activeMicId: mic.micId,
                        micMuted: mic.micMuted,
                        activeOutputs: out.outputs,
                        autoSpeakerAecEnabled: enabled
                    )
                    if actual { activeCount += 1 }
                    try amsExpectEqual(
                        actual,
                        expected,
                        "combo(\(mic.label), \(out.label), setting=\(enabled))"
                    )
                }
            }
        }
        try amsExpectEqual(evaluated, 24)
        try amsExpectEqual(activeCount, 2)
    }

    check("统一音量键步进与静音群组快照恢复 (§3.3)") {
        var state = DistributedAudioMixerState()
        state.hostSources["mac"] = VolumeMuteState(volume: 60, muted: false)
        state.hostSources["win"] = VolumeMuteState(volume: 80, muted: false)
        state.outputDevices["o1"] = VolumeMuteState(volume: 20, preMuteVolume: 20, muted: false)
        state.outputDevices["o2"] = VolumeMuteState(volume: 40, preMuteVolume: 40, muted: false)
        state.outputDevices["o3"] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: true)

        // Step up +10 on active outputs [o1, o2]; o3 stays untouched, hostSources unchanged
        let up = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .up,
            deltaPct: 10,
            activeOutputIds: ["o1", "o2"],
            lastActiveOutputSet: [],
            nowStamp: .init(lamportSeq: 1, writerHostId: "mac")
        )
        try amsExpectEqual(state.outputDevices["o1"]?.volume, 30)
        try amsExpectEqual(state.outputDevices["o2"]?.volume, 50)
        try amsExpectEqual(state.outputDevices["o3"]?.volume, 50)
        try amsExpectEqual(state.outputDevices["o3"]?.muted, true)
        try amsExpectEqual(state.hostSources["mac"]?.volume, 60)
        try amsExpectEqual(state.hostSources["win"]?.volume, 80)
        try amsExpectEqual(up.averagePercent, 40)

        // Mute group captures snapshot ["o1", "o2"]
        let muted = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            activeOutputIds: ["o1", "o2"],
            lastActiveOutputSet: [],
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(muted.allMuted, true)
        try amsExpectEqual(muted.lastActiveOutputSet, ["o1", "o2"])
        try amsExpectEqual(state.outputDevices["o1"]?.muted, true)
        try amsExpectEqual(state.outputDevices["o2"]?.muted, true)

        // Second mute press restores exact snapshot ["o1", "o2"] while o3 remains muted
        let unmuted = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            activeOutputIds: [],
            lastActiveOutputSet: muted.lastActiveOutputSet,
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(unmuted.allMuted, false)
        try amsExpectEqual(unmuted.updatedOutputIds, ["o1", "o2"])
        try amsExpectEqual(state.outputDevices["o1"]?.muted, false)
        try amsExpectEqual(state.outputDevices["o2"]?.muted, false)
        try amsExpectEqual(state.outputDevices["o3"]?.muted, true)
    }

    check("DirectHardwareBypass 策略与 FNV-1a 主机短 ID 派生") {
        // Pure local single default output at 100% => bypass ON
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: ["mac::default"],
                systemDefaultOutputGlobalId: "mac::default",
                localHostSourceVolume: 100,
                localHostSourceMuted: false
            ),
            true
        )
        // Lowering local host source volume < 100% => ManagedMixerGraph
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: ["mac::default"],
                systemDefaultOutputGlobalId: "mac::default",
                localHostSourceVolume: 85,
                localHostSourceMuted: false
            ),
            false
        )
        // Two active outputs => ManagedMixerGraph
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: ["mac::default", "mac::redmi"],
                systemDefaultOutputGlobalId: "mac::default",
                localHostSourceVolume: 100,
                localHostSourceMuted: false
            ),
            false
        )
        // Remote subscriber => ManagedMixerGraph
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: true,
                activeLocalOutputGlobalIds: ["mac::default"],
                systemDefaultOutputGlobalId: "mac::default",
                localHostSourceVolume: 100,
                localHostSourceMuted: false
            ),
            false
        )

        // FNV-1a 32-bit known test vector: "" -> 0x811c9dc5 (2166136261), "foobar" -> 0xbf9cf968
        try amsExpectEqual(AudioHostShortId.derive(from: ""), 0x811C_9DC5)
        try amsExpectEqual(AudioHostShortId.derive(from: "foobar"), 0xBF9C_F968)
        try amsExpect(AudioHostShortId.derive(from: "8f14e45f-ceea-467f-a817-1234567890ab") != 0, "shortId must be non-zero")
    }

    check("PeerProtocol 0x40..0x46 常量、枚举与控制面 JSON 编解码闭环") {
        try amsExpectEqual(PeerWireConstants.udpAudioMediaPort, 49530)
        try amsExpectEqual(PeerWireConstants.audioMediaMagic, Data([0x4D, 0x44, 0x41, 0x31]))
        try amsExpectEqual(PeerMessageType.audioSessionHello.rawValue, 0x40)
        try amsExpectEqual(PeerMessageType.audioCatalogSync.rawValue, 0x41)
        try amsExpectEqual(PeerMessageType.audioMixerStateSync.rawValue, 0x42)
        try amsExpectEqual(PeerMessageType.audioTileMutation.rawValue, 0x43)
        try amsExpectEqual(PeerMessageType.audioGlobalVolumeStep.rawValue, 0x44)
        try amsExpectEqual(PeerMessageType.audioStreamSubscription.rawValue, 0x45)
        try amsExpectEqual(PeerMessageType.audioDiagnosticStats.rawValue, 0x46)

        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        let hello = AudioSessionHelloPacket(
            v: 1,
            hostId: "mac-uuid",
            hostShortId: 0x12345678,
            udpMediaPort: 49530,
            sessionKeyHex: "00112233445566778899aabbccddeeff",
            capabilities: ["pcm16_5ms", "dtx", "aec3"],
            osVersion: "macOS 15.4"
        )
        try amsExpectEqual(try decoder.decode(AudioSessionHelloPacket.self, from: encoder.encode(hello)), hello)

        let catalog = AudioCatalogSyncPacket(
            hostId: "mac-uuid",
            catalogRev: 7,
            hasVirtualMicSink: true,
            virtualMicName: "BlackHole 2ch",
            mics: [
                AudioEndpointDescriptor(
                    hostId: "mac-uuid",
                    hostShortName: "MacBook",
                    platformUid: "BuiltInMic",
                    displayName: "MacBook Mic",
                    isInput: true,
                    kind: .builtInMic
                )
            ],
            outputs: [
                AudioEndpointDescriptor(
                    hostId: "mac-uuid",
                    hostShortName: "MacBook",
                    platformUid: "AirPods",
                    displayName: "AirPods Pro",
                    isInput: false,
                    kind: .headphones,
                    gainMode: .osEndpointHardware
                )
            ]
        )
        try amsExpectEqual(try decoder.decode(AudioCatalogSyncPacket.self, from: encoder.encode(catalog)), catalog)

        let sync = AudioMixerStateSyncPacket(
            stateEpoch: 3,
            writerHostId: "mac-uuid",
            activeMicId: "mac-uuid::BuiltInMic",
            activeMicSelectionStamp: .init(lamportSeq: 5, writerHostId: "mac-uuid"),
            micMuted: false,
            micVolume: 75,
            micStates: ["mac-uuid::BuiltInMic": VolumeMuteState(volume: 75, preMuteVolume: 75, muted: false, stamp: .init(lamportSeq: 5, writerHostId: "mac-uuid"))],
            micReceiverHostIds: ["win-uuid"],
            micReceivers: ["win-uuid": true],
            micReceiverStamps: ["win-uuid": .init(lamportSeq: 6, writerHostId: "mac-uuid")],
            hostStates: ["mac-uuid": VolumeMuteState(volume: 100, muted: false)],
            outputStates: ["mac-uuid::AirPods": VolumeMuteState(volume: 20, muted: false)]
        )
        try amsExpectEqual(try decoder.decode(AudioMixerStateSyncPacket.self, from: encoder.encode(sync)), sync)

        let mutation = AudioTileMutationPacket(
            entityKind: "micReceiver",
            entityId: "win-uuid",
            volume: 0,
            preMuteVolume: 0,
            muted: false,
            enabled: true,
            lamportSeq: 9,
            writerHostId: "mac-uuid"
        )
        try amsExpectEqual(try decoder.decode(AudioTileMutationPacket.self, from: encoder.encode(mutation)), mutation)

        let step = AudioGlobalVolumeStepPacket(senderHostId: "win-uuid", action: "up", deltaPct: 4, eventId: 42)
        try amsExpectEqual(try decoder.decode(AudioGlobalVolumeStepPacket.self, from: encoder.encode(step)), step)

        let sub = AudioStreamSubscriptionPacket(subscriberHostId: "mac-uuid", wantSystemAudio: true, wantActiveMic: false, targetUdpPort: 49530)
        try amsExpectEqual(try decoder.decode(AudioStreamSubscriptionPacket.self, from: encoder.encode(sub)), sub)

        let stats = AudioDiagnosticStatsPacket(
            hostId: "mac-uuid",
            jitterMs: 1.2,
            packetLossPermille: 0,
            asrcRatioPpm: 18.5,
            ringLevelMs: 10.1,
            aecDelayMs: 42,
            aecErleDb: 28.4
        )
        try amsExpectEqual(try decoder.decode(AudioDiagnosticStatsPacket.self, from: encoder.encode(stats)), stats)
    }

    check("Wave 10: micReceivers 默认值统一与 mergeRemoteState 无 stamp 兜底合并") {
        // 1. 缺失 hostId 一律默认返回 false（仅用户显式开启才为 true，防止单机空闲误启 AUHAL/虚拟麦）
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: [:], hostId: "mac-host"),
            false,
            "missing localHostId must default to false"
        )
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: ["mac-host": false], hostId: "mac-host"),
            false
        )
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: ["mac-host": true], hostId: "mac-host"),
            true,
            "explicitly enabled localHostId must return true"
        )
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: ["mac-host": true], hostId: "win-host"),
            false,
            "missing remoteHostId must also default to false"
        )

        // 2. mergeRemoteState 无 stamp 远端接收状态兜底合并（仅本地 nil 时接纳，不覆盖本地已有值）
        var local = DistributedAudioMixerState()
        local.micReceivers["mac-host"] = true
        local.micReceiverStamps["mac-host"] = EntityVersionStamp(lamportSeq: 1, writerHostId: "mac-host")

        var remote = DistributedAudioMixerState()
        remote.micReceivers["win-host"] = false // 无 stamp
        remote.micReceivers["mac-host"] = false // 无 stamp，本地已有值不应被覆盖

        let changed = AudioMixerStateReducer.mergeRemoteState(local: &local, remote: remote)
        try amsExpectEqual(changed, true, "missing local key must accept unstamped remote micReceiver")
        try amsExpectEqual(local.micReceivers["win-host"], false, "win-host unstamped value must be adopted")
        try amsExpectEqual(local.micReceivers["mac-host"], true, "existing local mac-host must NOT be overwritten by unstamped remote")

        // 3. 后续带 stamp 的远端更新应正常通过 LWW 覆盖无 stamp 的本地兜底值
        var remoteStamped = DistributedAudioMixerState()
        remoteStamped.micReceivers["win-host"] = true
        remoteStamped.micReceiverStamps["win-host"] = EntityVersionStamp(lamportSeq: 5, writerHostId: "win-host")
        let changedStamped = AudioMixerStateReducer.mergeRemoteState(local: &local, remote: remoteStamped)
        try amsExpectEqual(changedStamped, true)
        try amsExpectEqual(local.micReceivers["win-host"], true)
        try amsExpectEqual(local.micReceiverStamps["win-host"]?.lamportSeq, 5)
    }

    check("Wave 10: shouldSilenceLocalMicHardware 全场景 32 组合真值表") {
        var evaluated = 0
        for micMuted in [false, true] {
            for localReceives in [false, true] {
                for remoteWants in [false, true] {
                    for peerConnected in [false, true] {
                        for peerReceives in [false, true] {
                            evaluated += 1
                            let actual = AudioMixerStateReducer.shouldSilenceLocalMicHardware(
                                micMuted: micMuted,
                                localReceivesMic: localReceives,
                                anyRemoteWantsActiveMic: remoteWants,
                                peerConnected: peerConnected,
                                peerReceivesMic: peerReceives
                            )
                            let expected: Bool
                            if micMuted {
                                expected = true
                            } else if localReceives || remoteWants || (peerConnected && peerReceives) {
                                expected = false
                            } else {
                                expected = true
                            }
                            try amsExpectEqual(
                                actual,
                                expected,
                                "muted=\(micMuted), local=\(localReceives), remoteWants=\(remoteWants), conn=\(peerConnected), peerRecv=\(peerReceives)"
                            )
                        }
                    }
                }
            }
        }
        try amsExpectEqual(evaluated, 32)

        // 重点关键场景显式断言
        // 本机关闭但对端已连且开启收音（0x45 尚未到达瞬间）-> 绝不静音硬件麦
        try amsExpectEqual(
            AudioMixerStateReducer.shouldSilenceLocalMicHardware(
                micMuted: false,
                localReceivesMic: false,
                anyRemoteWantsActiveMic: false,
                peerConnected: true,
                peerReceivesMic: true
            ),
            false
        )
        // 闭麦必静音（即使双端都开收音且有 0x45）
        try amsExpectEqual(
            AudioMixerStateReducer.shouldSilenceLocalMicHardware(
                micMuted: true,
                localReceivesMic: true,
                anyRemoteWantsActiveMic: true,
                peerConnected: true,
                peerReceivesMic: true
            ),
            true
        )
        // 断连且本机不收音且无远端订阅 -> 静音
        try amsExpectEqual(
            AudioMixerStateReducer.shouldSilenceLocalMicHardware(
                micMuted: false,
                localReceivesMic: false,
                anyRemoteWantsActiveMic: false,
                peerConnected: false,
                peerReceivesMic: true
            ),
            true
        )
    }

    check("Wave 10: AudioEndpointStableOrdering 固定物理主机分组与排序不变性") {
        let localHost = "mac-host"
        let remoteHostA = "win-host-a"
        let remoteHostB = "win-host-b"

        let outputs: [AudioEndpointDescriptor] = [
            AudioEndpointDescriptor(hostId: remoteHostB, hostShortName: "Z-PC", platformUid: "z-spk", displayName: "Built-In", isInput: false, kind: .builtInSpeaker),
            AudioEndpointDescriptor(hostId: remoteHostA, hostShortName: "MPC", platformUid: "w-ext", displayName: "USB DAC", isInput: false, kind: .externalSpeaker),
            AudioEndpointDescriptor(hostId: remoteHostA, hostShortName: "MPC", platformUid: "w-disp", displayName: "Redmi 27U", isInput: false, kind: .displaySpeaker),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-ext", displayName: "Audio Interface", isInput: false, kind: .externalSpeaker),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-disp-b", displayName: "Studio Display", isInput: false, kind: .displaySpeaker),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-disp-a", displayName: "Redmi 27U", isInput: false, kind: .displaySpeaker),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-hp", displayName: "AirPods Pro", isInput: false, kind: .headphones),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-spk", displayName: "MacBook Pro Speakers", isInput: false, kind: .builtInSpeaker),
        ]

        let sortedOutputs = AudioEndpointStableOrdering.sortOutputs(outputs, localHostId: localHost)
        let expectedOutputIds = [
            "\(localHost)::m-spk",    // local builtInSpeaker (0)
            "\(localHost)::m-hp",     // local headphones (1)
            "\(localHost)::m-disp-a", // local displaySpeaker (2) - Redmi 27U
            "\(localHost)::m-disp-b", // local displaySpeaker (2) - Studio Display
            "\(localHost)::m-ext",    // local externalSpeaker (3)
            "\(remoteHostA)::w-disp", // MPC displaySpeaker (2)
            "\(remoteHostA)::w-ext",  // MPC externalSpeaker (3)
            "\(remoteHostB)::z-spk",  // Z-PC builtInSpeaker (0)
        ]
        try amsExpectEqual(sortedOutputs.map(\.globalId), expectedOutputIds, "local outputs must precede remote outputs and sort by kindSortRank -> displayName -> platformUid")

        // 模拟翻转任意设备的 muted / volume 状态后，输出数组索引顺序 100% 不变
        var state = DistributedAudioMixerState()
        for out in sortedOutputs {
            state.outputDevices[out.globalId] = VolumeMuteState(volume: 50, muted: true)
        }
        _ = AudioMixerStateReducer.toggleMute(state: &state, category: .output, entityId: "\(remoteHostB)::z-spk", nowStamp: .init(lamportSeq: 1, writerHostId: localHost))
        _ = AudioMixerStateReducer.setVolume(state: &state, category: .output, entityId: "\(localHost)::m-ext", volume: 95, nowStamp: .init(lamportSeq: 2, writerHostId: localHost))
        let resortedOutputs = AudioEndpointStableOrdering.sortOutputs(outputs.reversed(), localHostId: localHost)
        try amsExpectEqual(resortedOutputs.map(\.globalId), expectedOutputIds, "toggling mute/volume must NEVER change output order")

        // 麦克风固定分组与排序不变性（选中不同主麦后数组索引顺序 100% 不变）
        let mics: [AudioEndpointDescriptor] = [
            AudioEndpointDescriptor(hostId: remoteHostA, hostShortName: "MPC", platformUid: "w-mic-2", displayName: "Yeti Mic", isInput: true, kind: .externalMic),
            AudioEndpointDescriptor(hostId: remoteHostA, hostShortName: "MPC", platformUid: "w-mic-1", displayName: "AirPods Mic", isInput: true, kind: .headsetMic),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-mic-b", displayName: "MacBook Pro Mic", isInput: true, kind: .builtInMic),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "MacBook", platformUid: "m-mic-a", displayName: "AirPods Pro", isInput: true, kind: .headsetMic),
        ]
        let expectedMicIds = [
            "\(localHost)::m-mic-a",
            "\(localHost)::m-mic-b",
            "\(remoteHostA)::w-mic-1",
            "\(remoteHostA)::w-mic-2",
        ]
        let sortedMics1 = AudioEndpointStableOrdering.sortMics(mics, localHostId: localHost)
        try amsExpectEqual(sortedMics1.map(\.globalId), expectedMicIds)
        _ = AudioMixerStateReducer.selectActiveMic(state: &state, globalId: "\(remoteHostA)::w-mic-2", nowStamp: .init(lamportSeq: 3, writerHostId: localHost))
        let sortedMics2 = AudioEndpointStableOrdering.sortMics(mics.reversed(), localHostId: localHost)
        try amsExpectEqual(sortedMics2.map(\.globalId), expectedMicIds, "selecting active mic must NEVER change mic list order")
    }

    check("Wave 11: Per-Output Routing 纯状态机、规范化排序与 LWW 并发乱序收敛") {
        // 1. normalizeRoutedHostIds 去空白、去重、ASCII 升序
        try amsExpectEqual(
            AudioMixerStateReducer.normalizeRoutedHostIds([" win ", "mac", "", "  ", "win", "alpha", "mac"]),
            ["alpha", "mac", "win"]
        )

        // 2. toggle / set / disconnectAll / resolveEffectiveRoutedHosts（离线主机过滤不删持久路由）
        var state = DistributedAudioMixerState()
        let outA = "mac::airpods"
        let outB = "mac::speaker"

        let r1 = AudioMixerStateReducer.toggleOutputHostRoute(
            state: &state,
            outputGlobalId: outA,
            hostId: "win",
            nowStamp: .init(lamportSeq: 1, writerHostId: "mac")
        )
        try amsExpectEqual(r1, ["win"])

        let r2 = AudioMixerStateReducer.setOutputHostRoute(
            state: &state,
            outputGlobalId: outA,
            hostId: "mac",
            connected: true,
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(r2, ["mac", "win"])

        // 对端离线时，resolveEffectiveRoutedHosts 仅返回在线交集，但 state.outputRoutes 原值保留
        try amsExpectEqual(
            AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                state: state,
                outputGlobalId: outA,
                onlineHostIds: ["mac"]
            ),
            ["mac"]
        )
        try amsExpectEqual(state.outputRoutes[outA], ["mac", "win"], "offline peer must stay preserved in outputRoutes")

        // 对端重连后无感恢复
        try amsExpectEqual(
            AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                state: state,
                outputGlobalId: outA,
                onlineHostIds: ["mac", "win"]
            ),
            ["mac", "win"]
        )

        // toggle 断开单主机
        let r3 = AudioMixerStateReducer.toggleOutputHostRoute(
            state: &state,
            outputGlobalId: outA,
            hostId: "mac",
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(r3, ["win"])

        // disconnectAllOutputRoutes 置空并推进版本戳
        AudioMixerStateReducer.disconnectAllOutputRoutes(
            state: &state,
            outputGlobalId: outA,
            nowStamp: .init(lamportSeq: 4, writerHostId: "mac")
        )
        try amsExpectEqual(state.outputRoutes[outA], [])
        try amsExpectEqual(state.outputRouteStamps[outA], .init(lamportSeq: 4, writerHostId: "mac"))

        // 3. Per-Output LWW 并发乱序收敛（含同 lamportSeq 的 writerHostId 字典序仲裁）
        let mutA1 = AudioTileMutationPacket.outputRoute(
            outputGlobalId: outA,
            routedHostIds: ["mac"],
            lamportSeq: 10,
            writerHostId: "mac"
        )
        let mutA2 = AudioTileMutationPacket.outputRoute(
            outputGlobalId: outA,
            routedHostIds: ["win", "mac"],
            lamportSeq: 10,
            writerHostId: "win" // "win" > "mac" tie-break wins
        )
        let mutAStale = AudioTileMutationPacket.outputRoute(
            outputGlobalId: outA,
            routedHostIds: [],
            lamportSeq: 9,
            writerHostId: "zzz"
        )
        let mutB = AudioTileMutationPacket.outputRoute(
            outputGlobalId: outB,
            routedHostIds: ["win"],
            lamportSeq: 7,
            writerHostId: "win"
        )

        var node1 = DistributedAudioMixerState()
        for m in [mutA1, mutB, mutA2, mutAStale] {
            _ = AudioMixerStateReducer.applyMutation(state: &node1, mutation: m)
        }
        var node2 = DistributedAudioMixerState()
        for m in [mutAStale, mutA2, mutA1, mutB, mutA2] {
            _ = AudioMixerStateReducer.applyMutation(state: &node2, mutation: m)
        }
        try amsExpectEqual(node1, node2, "Per-Output LWW mutations must converge identically regardless of arrival order")
        try amsExpectEqual(node1.outputRoutes[outA], ["mac", "win"])
        try amsExpectEqual(node1.outputRoutes[outB], ["win"])
        try amsExpectEqual(node1.outputRouteStamps[outA], .init(lamportSeq: 10, writerHostId: "win"))
    }

    check("Wave 11: 0x42/0x43 往返、maxEntityLamportSeq 含 outputRouteStamps 与旧版向后兼容合成路由") {
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        // 1. 0x43 outputRoute 往返（非空规范化 + 空数组保留）
        let routeMut = AudioTileMutationPacket.outputRoute(
            outputGlobalId: "mac::airpods",
            routedHostIds: [" win ", "mac", "win"],
            lamportSeq: 33,
            writerHostId: "mac"
        )
        try amsExpectEqual(routeMut.entityKind, "outputRoute")
        try amsExpectEqual(routeMut.parsedEntityKind, .outputRoute)
        try amsExpectEqual(routeMut.routedHostIds, ["mac", "win"])
        try amsExpectEqual(routeMut.muted, false)
        try amsExpectEqual(routeMut.enabled, true)
        let decodedRouteMut = try decoder.decode(AudioTileMutationPacket.self, from: encoder.encode(routeMut))
        try amsExpectEqual(decodedRouteMut, routeMut)

        let emptyRouteMut = AudioTileMutationPacket.outputRoute(
            outputGlobalId: "mac::airpods",
            routedHostIds: [],
            lamportSeq: 34,
            writerHostId: "mac"
        )
        try amsExpectEqual(emptyRouteMut.muted, true)
        try amsExpectEqual(emptyRouteMut.enabled, false)
        let decodedEmptyRouteMut = try decoder.decode(AudioTileMutationPacket.self, from: encoder.encode(emptyRouteMut))
        try amsExpectEqual(decodedEmptyRouteMut.routedHostIds, [])

        // 2. 0x42 新格式往返 + maxEntityLamportSeq 扫描 outputRouteStamps
        let syncV2 = AudioMixerStateSyncPacket(
            stateEpoch: 4,
            writerHostId: "mac",
            activeMicId: "mac::mic",
            activeMicSelectionStamp: .init(lamportSeq: 12, writerHostId: "mac"),
            micMuted: false,
            micVolume: 70,
            micStates: ["mac::mic": VolumeMuteState(volume: 70, muted: false, stamp: .init(lamportSeq: 12, writerHostId: "mac"))],
            micReceiverHostIds: ["mac", "win"],
            micReceivers: ["mac": true, "win": true],
            micReceiverStamps: ["mac": .init(lamportSeq: 15, writerHostId: "mac")],
            hostStates: ["mac": VolumeMuteState(volume: 100, muted: false, stamp: .init(lamportSeq: 20, writerHostId: "mac"))],
            outputStates: ["mac::airpods": VolumeMuteState(volume: 50, muted: false, stamp: .init(lamportSeq: 25, writerHostId: "mac"))],
            outputRoutes: ["mac::airpods": ["win", "mac"], "mac::speaker": []],
            outputRouteStamps: [
                "mac::airpods": .init(lamportSeq: 188, writerHostId: "win"),
                "mac::speaker": .zero
            ]
        )
        try amsExpectEqual(syncV2.maxEntityLamportSeq, 188, "maxEntityLamportSeq must include outputRouteStamps")
        let syncV2Data = try encoder.encode(syncV2)
        let decodedV2 = try decoder.decode(AudioMixerStateSyncPacket.self, from: syncV2Data)
        try amsExpectEqual(decodedV2, syncV2)
        try amsExpectEqual(decodedV2.hasExplicitOutputRoutes, true)
        try amsExpectEqual(decodedV2.outputRoutes["mac::airpods"], ["mac", "win"])
        try amsExpectEqual(decodedV2.outputRoutes["mac::speaker"], [])

        // 3. 显式空 outputRoutes ({}) 仍应置 hasExplicitOutputRoutes == true（不合成旧版路由）
        let explicitEmptyJson = """
        {
          "stateEpoch": 2,
          "writerHostId": "win",
          "activeMicId": null,
          "activeMicSelectionStamp": {"lamportSeq": 1, "writerHostId": "win"},
          "micMuted": true,
          "micVolume": 70,
          "micStates": {},
          "micReceiverHostIds": [],
          "micReceivers": {},
          "micReceiverStamps": {},
          "hostStates": {"win": {"volume": 100, "preMuteVolume": 100, "muted": false, "stamp": {"lamportSeq": 2, "writerHostId": "win"}}},
          "outputStates": {"win::spk": {"volume": 60, "preMuteVolume": 60, "muted": false, "stamp": {"lamportSeq": 5, "writerHostId": "win"}}},
          "outputRoutes": {},
          "outputRouteStamps": {}
        }
        """.data(using: .utf8)!
        let decodedExplicitEmpty = try decoder.decode(AudioMixerStateSyncPacket.self, from: explicitEmptyJson)
        try amsExpectEqual(decodedExplicitEmpty.hasExplicitOutputRoutes, true)
        var stateForEmpty = DistributedAudioMixerState()
        _ = AudioMixerStateReducer.mergeFullState(local: &stateForEmpty, packet: decodedExplicitEmpty)
        try amsExpectEqual(stateForEmpty.outputRoutes["win::spk"], nil, "explicit empty outputRoutes must NOT synthesize legacy routes")

        // 4. 旧版 0x42 JSON（缺失 outputRoutes 与 outputRouteStamps）-> hasExplicitOutputRoutes == false 并合成兼容路由
        let legacyJson = """
        {
          "stateEpoch": 5,
          "writerHostId": "win",
          "activeMicId": "win::mic",
          "activeMicSelectionStamp": {"lamportSeq": 3, "writerHostId": "win"},
          "micMuted": false,
          "micVolume": 75,
          "micStates": {},
          "micReceiverHostIds": ["win"],
          "micReceivers": {"win": true},
          "micReceiverStamps": {},
          "hostStates": {
            "win": {"volume": 100, "preMuteVolume": 100, "muted": false, "stamp": {"lamportSeq": 4, "writerHostId": "win"}},
            "mac": {"volume": 80, "preMuteVolume": 80, "muted": false, "stamp": {"lamportSeq": 4, "writerHostId": "win"}},
            "mutedHost": {"volume": 50, "preMuteVolume": 50, "muted": true, "stamp": {"lamportSeq": 4, "writerHostId": "win"}}
          },
          "outputStates": {
            "win::spk": {"volume": 60, "preMuteVolume": 60, "muted": false, "stamp": {"lamportSeq": 10, "writerHostId": "win"}},
            "win::hp": {"volume": 40, "preMuteVolume": 40, "muted": true, "stamp": {"lamportSeq": 11, "writerHostId": "win"}}
          }
        }
        """.data(using: .utf8)!
        let legacyPacket = try decoder.decode(AudioMixerStateSyncPacket.self, from: legacyJson)
        try amsExpectEqual(legacyPacket.hasExplicitOutputRoutes, false)

        var localState = DistributedAudioMixerState()
        // 预先写入更新的本地路由戳（seq=20），验证旧版合成路由不会覆盖更新的本地戳
        localState.outputRoutes["win::hp"] = ["mac"]
        localState.outputRouteStamps["win::hp"] = .init(lamportSeq: 20, writerHostId: "mac")

        _ = AudioMixerStateReducer.mergeFullState(local: &localState, packet: legacyPacket)
        try amsExpectEqual(localState.outputRoutes["win::spk"], ["mac", "win"], "unmuted legacy output should synthesize unmutedHostIds")
        try amsExpectEqual(localState.outputRouteStamps["win::spk"], .init(lamportSeq: 10, writerHostId: "win"))
        try amsExpectEqual(localState.outputRoutes["win::hp"], ["mac"], "newer local route stamp (20) must NOT be overwritten by older legacy outSt.stamp (11)")
        try amsExpectEqual(localState.hostSources["mutedHost"]?.muted, false, "merged legacy muted host must be normalized to unmuted")
        try amsExpectEqual(localState.hostSources["mutedHost"]?.volume, 50)

        // 全主机静音时的旧版回退：[writerHostId]
        let legacyAllMutedHostsJson = """
        {
          "stateEpoch": 6,
          "writerHostId": "win",
          "activeMicId": null,
          "activeMicSelectionStamp": {"lamportSeq": 1, "writerHostId": "win"},
          "micMuted": true,
          "micVolume": 70,
          "micStates": {},
          "micReceiverHostIds": [],
          "micReceivers": {},
          "micReceiverStamps": {},
          "hostStates": {
            "win": {"volume": 0, "preMuteVolume": 80, "muted": true, "stamp": {"lamportSeq": 2, "writerHostId": "win"}}
          },
          "outputStates": {
            "win::spk": {"volume": 60, "preMuteVolume": 60, "muted": false, "stamp": {"lamportSeq": 12, "writerHostId": "win"}}
          }
        }
        """.data(using: .utf8)!
        let legacyFallbackPkt = try decoder.decode(AudioMixerStateSyncPacket.self, from: legacyAllMutedHostsJson)
        var fallbackState = DistributedAudioMixerState()
        _ = AudioMixerStateReducer.mergeFullState(local: &fallbackState, packet: legacyFallbackPkt)
        try amsExpectEqual(fallbackState.outputRoutes["win::spk"], ["win"], "when all hosts muted, legacy synthesis must fall back to [writerHostId]")
        try amsExpectEqual(fallbackState.hostSources["win"]?.muted, false, "merged legacy all-muted host must be normalized to unmuted")
        try amsExpectEqual(fallbackState.hostSources["win"]?.volume, 80, "normalized legacy host must restore preMuteVolume")
    }

    check("Wave 11: 默认输出 4 组合 DirectHardwareBypass 完整真值表") {
        let localId = "mac"
        let remoteId = "win"
        let defOut = "mac::default"
        let otherOut = "mac::airpods"

        // 1. {Local} 且 100% 未静音、无其他输出、无跨机订阅、无 AEC -> bypass = true
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId],
                shouldActivateAec3: false
            ),
            true
        )

        // 1b. {Local} 但开启 AEC3 -> bypass = false
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId],
                shouldActivateAec3: true
            ),
            false
        )

        // 2. {Remote} -> 即使远端暂时静音(hasIncomingRemoteStreams=false)也必须 bypass = false（强制 ProcessTap 阻断本机漏音）
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [remoteId],
                shouldActivateAec3: false
            ),
            false,
            "O_def={Remote} MUST disable bypass to suppress native Mac direct output"
        )

        // 3. {Local, Remote} -> bypass = false
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: true,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId, remoteId],
                shouldActivateAec3: false
            ),
            false
        )

        // 4a. {} 且无其他活跃输出，默认设备支持硬件静音 -> bypass = true（靠硬件静音守护静默）
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: true,
                hasTransientDegradedOutputs: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [],
                shouldActivateAec3: false
            ),
            true
        )

        // 4b. {} 且默认设备不支持硬件静音（如纯软件 HDMI）-> bypass = false（ProcessTap 静默直出）
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: false,
                hasTransientDegradedOutputs: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [],
                shouldActivateAec3: false
            ),
            false
        )

        // 4c. {} 但另一台输出 active -> bypass = false
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [otherOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [],
                shouldActivateAec3: false
            ),
            false
        )
    }

    check("Wave 11: AEC3 路由感知新触发条件（对齐 Mockup isAecRunning）") {
        let macMic = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "mic", displayName: "Mac Mic", isInput: true, kind: .builtInMic)
        let macSpk = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "spk", displayName: "Mac Speakers", isInput: false, kind: .builtInSpeaker)
        let macHp = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "hp", displayName: "AirPods", isInput: false, kind: .headphones)
        let catalog = [macMic, macSpk, macHp]

        func makeBaseState() -> DistributedAudioMixerState {
            var s = DistributedAudioMixerState()
            s.activeMicGlobalId = macMic.globalId
            s.micStates[macMic.globalId] = VolumeMuteState(volume: 70, muted: false)
            s.micReceivers["mac"] = true
            s.hostSources["mac"] = VolumeMuteState(volume: 80, muted: false)
            s.hostSources["win"] = VolumeMuteState(volume: 60, muted: false)
            s.outputDevices[macSpk.globalId] = VolumeMuteState(volume: 50, muted: false)
            s.outputDevices[macHp.globalId] = VolumeMuteState(volume: 50, muted: false)
            s.outputRoutes[macSpk.globalId] = ["mac"]
            s.outputRoutes[macHp.globalId] = []
            return s
        }

        // 基线：外放扬声器已连未静音主机 + 主麦在线可闻 + 有在线接收者 + autoAec=true -> true
        let base = makeBaseState()
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: base, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            true
        )

        // 1. autoSpeakerAecEnabled=false -> false
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: base, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: false),
            false
        )

        // 2. 外放扬声器无任何接入主机（即使 !muted && vol > 0）-> false
        var noRoute = makeBaseState()
        noRoute.outputRoutes[macSpk.globalId] = []
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: noRoute, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false,
            "unrouted loudspeaker must NOT trigger AEC3"
        )

        // 3. 外放扬声器仅接入已静音主机（或 hostVol=0）-> false
        var hostMuted = makeBaseState()
        hostMuted.hostSources["mac"] = VolumeMuteState(volume: 80, muted: true)
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: hostMuted, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false,
            "loudspeaker routed only to muted host must NOT trigger AEC3"
        )
        var hostZero = makeBaseState()
        hostZero.hostSources["mac"] = VolumeMuteState(volume: 0, muted: false)
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: hostZero, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false,
            "loudspeaker routed only to 0%-volume host must NOT trigger AEC3"
        )

        // 4. 外放扬声器仅接入离线主机（不在 onlineHostIds）-> false
        var offlineHostRoute = makeBaseState()
        offlineHostRoute.outputRoutes[macSpk.globalId] = ["win"]
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: offlineHostRoute, catalog: catalog, onlineHostIds: ["mac"], autoSpeakerAecEnabled: true),
            false,
            "loudspeaker routed only to offline host must NOT trigger AEC3"
        )

        // 5. 仅个人耳机有活输出 -> false
        var hpOnly = makeBaseState()
        hpOnly.outputRoutes[macSpk.globalId] = []
        hpOnly.outputRoutes[macHp.globalId] = ["mac", "win"]
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: hpOnly, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false
        )

        // 6. 无人接收主麦 -> false
        var noMicRecv = makeBaseState()
        noMicRecv.micReceivers["mac"] = false
        noMicRecv.micReceivers["win"] = false
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: noMicRecv, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false
        )

        // 7. 扬声器音量=0 或 muted -> false
        var spkZero = makeBaseState()
        spkZero.outputDevices[macSpk.globalId] = VolumeMuteState(volume: 0, muted: false)
        try amsExpectEqual(
            AudioAecDecision.shouldActivateAec3(state: spkZero, catalog: catalog, onlineHostIds: ["mac", "win"], autoSpeakerAecEnabled: true),
            false
        )
    }

    check("Wave 11: 未连接设备音量键免疫 & 耳机断连保留 outputRoutes 不切扬声器") {
        let localHost = "mac"
        let onlineHosts: Set<String> = ["mac", "win"]
        let airpodsId = AudioEndpointDescriptor.makeGlobalId(hostId: localHost, platformUid: "AirPods")
        let speakerId = AudioEndpointDescriptor.makeGlobalId(hostId: localHost, platformUid: "BuiltInSpeaker")

        var state = DistributedAudioMixerState()
        // 非默认内置扬声器不再强制静音（muted == false），但 outputRoutes == []（未连接）
        state.outputDevices[airpodsId] = VolumeMuteState(volume: 40, preMuteVolume: 40, muted: false)
        state.outputDevices[speakerId] = VolumeMuteState(volume: 55, preMuteVolume: 55, muted: false)
        state.outputRoutes[airpodsId] = ["mac", "win"]
        state.outputRoutes[speakerId] = []

        // 1. 即使调用方误把未连接 speakerId 传入 activeOutputIds，applyGlobalVolumeStep 必须严格免疫
        let up = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .up,
            deltaPct: 10,
            activeOutputIds: [airpodsId, speakerId],
            lastActiveOutputSet: [],
            nowStamp: .init(lamportSeq: 1, writerHostId: localHost),
            onlineHostIds: onlineHosts
        )
        try amsExpectEqual(up.updatedOutputIds, [airpodsId])
        try amsExpectEqual(state.outputDevices[airpodsId]?.volume, 50)
        try amsExpectEqual(state.outputDevices[speakerId]?.volume, 55, "unconnected output volume must stay untouched")
        try amsExpectEqual(state.outputDevices[speakerId]?.muted, false, "unconnected output mute state must stay untouched")

        // Mute 键同样免疫未连接设备
        let muteStep = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            activeOutputIds: [airpodsId, speakerId],
            lastActiveOutputSet: [],
            nowStamp: .init(lamportSeq: 2, writerHostId: localHost),
            onlineHostIds: onlineHosts
        )
        try amsExpectEqual(muteStep.updatedOutputIds, [airpodsId])
        try amsExpectEqual(state.outputDevices[airpodsId]?.muted, true)
        try amsExpectEqual(state.outputDevices[speakerId]?.muted, false)

        // 恢复耳机未静音以测试耳机断连防社死
        state.outputDevices[airpodsId]?.muted = false
        var catalog = [
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "Mac", platformUid: "AirPods", displayName: "AirPods Pro", isInput: false, kind: .headphones),
            AudioEndpointDescriptor(hostId: localHost, hostShortName: "Mac", platformUid: "BuiltInSpeaker", displayName: "MacBook Speakers", isInput: false, kind: .builtInSpeaker)
        ]

        let disconnectRes = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &state,
            catalog: &catalog,
            globalId: airpodsId,
            localHostId: localHost,
            nowStamp: .init(lamportSeq: 3, writerHostId: localHost),
            onlineHostIds: onlineHosts
        )
        try amsExpectEqual(disconnectRes.wasPersonalHeadphone, true)
        try amsExpectEqual(disconnectRes.suspendedByDisconnect, true)
        try amsExpectEqual(disconnectRes.shouldEngageLocalMuteGuard, true, "unrouted builtInSpeaker must NOT count as remaining active output")
        try amsExpectEqual(disconnectRes.remainingActiveLocalOutputIds, [])
        try amsExpectEqual(state.outputRoutes[airpodsId], ["mac", "win"], "disconnected headphone must preserve its outputRoutes")
        try amsExpectEqual(state.outputRoutes[speakerId], [], "builtInSpeaker must NOT receive headphone routes on disconnect")
    }

    check("Wave 11: Config 新键持久化读写与非法值回退") {
        let suiteName = "com.midisplay.test.audioRouterConfig.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw AudioMixerStateTestError(description: "failed to create isolated UserDefaults suite")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        // 默认值校验
        try amsExpectEqual(Config.audioRouterViewMode(in: defaults), .tape)
        try amsExpectEqual(Config.audioMicExpanded(in: defaults), true)
        try amsExpectEqual(Config.audioFocusedOutputId(in: defaults), "")

        // 合法值读写
        Config.setAudioRouterViewMode(.matrix, in: defaults)
        try amsExpectEqual(Config.audioRouterViewMode(in: defaults), .matrix)
        Config.setAudioRouterViewMode(.dial, in: defaults)
        try amsExpectEqual(Config.audioRouterViewMode(in: defaults), .dial)

        // 非法字符串回退 .tape
        defaults.set("invalid_legacy_accordion", forKey: Config.audioRouterViewModeKey)
        try amsExpectEqual(Config.audioRouterViewMode(in: defaults), .tape)

        // micExpanded & focusedOutputId 读写
        Config.setAudioMicExpanded(false, in: defaults)
        try amsExpectEqual(Config.audioMicExpanded(in: defaults), false)
        Config.setAudioMicExpanded(true, in: defaults)
        try amsExpectEqual(Config.audioMicExpanded(in: defaults), true)

        Config.setAudioFocusedOutputId("mac::airpods", in: defaults)
        try amsExpectEqual(Config.audioFocusedOutputId(in: defaults), "mac::airpods")
    }

    check("Wave 13: Config.audioRouterExpanded 默认折叠与持久化读写") {
        let suiteName = "com.midisplay.test.audioRouterExpanded.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw AudioMixerStateTestError(description: "failed to create isolated UserDefaults suite")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        try amsExpectEqual(Config.audioRouterExpandedKey, "MiDisplay.audioRouter.expanded")
        try amsExpectEqual(Config.audioRouterExpanded(in: defaults), false, "default must be collapsed (false)")

        Config.setAudioRouterExpanded(true, in: defaults)
        try amsExpectEqual(Config.audioRouterExpanded(in: defaults), true)

        Config.setAudioRouterExpanded(false, in: defaults)
        try amsExpectEqual(Config.audioRouterExpanded(in: defaults), false)
    }

    check("Wave 13: AudioRotaryKnobMath 极角、解缠绕、端点夹紧与中心半径保护") {
        try amsExpectEqual(AudioRotaryKnobMath.sweepDegrees, 280.0)
        try amsExpectEqual(AudioRotaryKnobMath.minCenterRadiusPt, 8.0)

        // 屏幕坐标 Y 向下：3点=0°, 6点=+90°, 12点=-90°, 9点=±180°
        let cx = 100.0
        let cy = 100.0
        try amsExpectNear(AudioRotaryKnobMath.polarAngleDegrees(x: 140, y: 100, centerX: cx, centerY: cy), 0.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.polarAngleDegrees(x: 100, y: 140, centerX: cx, centerY: cy), 90.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.polarAngleDegrees(x: 100, y: 60, centerX: cx, centerY: cy), -90.0, tolerance: 1e-9)
        try amsExpectNear(abs(AudioRotaryKnobMath.polarAngleDegrees(x: 60, y: 100, centerX: cx, centerY: cy)), 180.0, tolerance: 1e-9)

        // 顺时针 / 逆时针常规增量
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 10.0, to: 35.0), 25.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 35.0, to: 10.0), -25.0, tolerance: 1e-9)

        // 跨 ±180°（9 点钟）边界解缠绕绝不跳变
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 170.0, to: -170.0), 20.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: -170.0, to: 170.0), -20.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 179.5, to: -179.5), 1.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: -179.5, to: 179.5), -1.0, tolerance: 1e-9)

        // 规范化区间为 (-180, +180]
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 0.0, to: 180.0), 180.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 0.0, to: -180.0), 180.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: -350.0, to: 10.0), 0.0, tolerance: 1e-9)
        try amsExpectEqual(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 0.0, to: .nan), 0.0)
        try amsExpectEqual(AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: 0.0, to: .infinity), 0.0)

        // 280° -> 100% 映射（2.8° = 1%）
        try amsExpectNear(AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: 50.0, deltaDegrees: 2.8), 51.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: 50.0, deltaDegrees: -2.8), 49.0, tolerance: 1e-9)
        try amsExpectNear(AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: 0.0, deltaDegrees: 280.0), 100.0, tolerance: 1e-9)

        // 0/100 端点硬夹紧且反向转动零死区
        let clampedHigh = AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: 95.0, deltaDegrees: 140.0)
        try amsExpectNear(clampedHigh, 100.0, tolerance: 1e-9)
        let reverseFromHigh = AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: clampedHigh, deltaDegrees: -2.8)
        try amsExpectNear(reverseFromHigh, 99.0, tolerance: 1e-9, "reversing from 100 must respond immediately without dead zone")

        let clampedLow = AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: 5.0, deltaDegrees: -140.0)
        try amsExpectNear(clampedLow, 0.0, tolerance: 1e-9)
        let reverseFromLow = AudioRotaryKnobMath.applyAngularDelta(currentExactVolume: clampedLow, deltaDegrees: 2.8)
        try amsExpectNear(reverseFromLow, 1.0, tolerance: 1e-9, "reversing from 0 must respond immediately without dead zone")

        // 中心半径保护边界（< 8pt 忽略，>= 8pt 生效）
        try amsExpectEqual(hypot(3.0, 4.0) < AudioRotaryKnobMath.minCenterRadiusPt, true)
        try amsExpectEqual(hypot(8.0, 0.0) < AudioRotaryKnobMath.minCenterRadiusPt, false)
    }

    check("Wave 13: AudioCollapsedMasterVolumeMath 单/多输出汇总、静音恢复、回退与无漂移等比联动") {
        // 1. 单输出（未静音 / 已静音）
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [(volume: 63, muted: false)],
                fallbackOutput: (volume: 15, muted: true)
            ),
            .init(volume: 63, muted: false, activeOutputCount: 1, hasActiveOutputs: true)
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [(volume: 42, muted: true)],
                fallbackOutput: nil
            ),
            .init(volume: 42, muted: true, activeOutputCount: 1, hasActiveOutputs: true)
        )

        // 2. 多输出：部分静音时仅平均未静音项且 muted=false；全部静音时平均全部项且 muted=true
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [(volume: 20, muted: false), (volume: 51, muted: false), (volume: 100, muted: true)],
                fallbackOutput: nil
            ),
            .init(volume: 36, muted: false, activeOutputCount: 3, hasActiveOutputs: true)
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [(volume: 20, muted: true), (volume: 61, muted: true)],
                fallbackOutput: nil
            ),
            .init(volume: 41, muted: true, activeOutputCount: 2, hasActiveOutputs: true)
        )

        // 3. 无活跃路由输出时回退 fallbackOutput，无 fallback 时为 (0, true)
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [],
                fallbackOutput: (volume: 120, muted: false)
            ),
            .init(volume: 100, muted: false, activeOutputCount: 0, hasActiveOutputs: false)
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [],
                fallbackOutput: (volume: 35, muted: true)
            ),
            .init(volume: 35, muted: true, activeOutputCount: 0, hasActiveOutputs: false)
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.summarize(
                routedOnlineOutputs: [],
                fallbackOutput: nil
            ),
            .init(volume: 0, muted: true, activeOutputCount: 0, hasActiveOutputs: false)
        )

        // 4. proportionalTargets：空 / 单项 / 多项等比平移 / 越界夹紧后拖回原点零漂移
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: [:], targetAverage: 50),
            [:]
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: ["a": 30], targetAverage: 120),
            ["a": 100]
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: ["a": 30], targetAverage: -10),
            ["a": 0]
        )

        let starts = ["a": 20, "b": 60]
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: starts, targetAverage: 55),
            ["a": 35, "b": 75]
        )
        // 拖至高位触发 b 夹紧 100，再拖回起始均值 40 仍精确还原 ["a": 20, "b": 60]
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: starts, targetAverage: 90),
            ["a": 70, "b": 100]
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: starts, targetAverage: 40),
            starts,
            "returning to start average must restore exact per-output volumes without drift"
        )

        // 浮点起始均值 20.5：拖到 21 (delta +0.5) 与 20 (delta -0.5) 四舍五入一致
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: ["a": 20, "b": 21], targetAverage: 21),
            ["a": 21, "b": 22]
        )
        try amsExpectEqual(
            AudioCollapsedMasterVolumeMath.proportionalTargets(startVolumes: ["a": 20, "b": 21], targetAverage: 20),
            ["a": 20, "b": 21]
        )
    }

    check("0x40 AudioSessionHello 1-RTT 防丢失回握、零循环收敛与自愈冷却") {
        let keyA1 = Data(repeating: 0x11, count: 16)
        let keyA2 = Data(repeating: 0x22, count: 16)

        // 1. 首次收到对端 Hello -> 必须回发一次本端 0x40
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: nil,
                previousUdpPort: nil,
                previousShortId: nil,
                incomingKey: keyA1,
                incomingUdpPort: 49530,
                incomingShortId: 0x1111_2222,
                incomingRequestReply: nil
            ),
            true
        )

        // 2. 对端重复相同指纹且 requestReply != true -> 必须终止，绝不死循环
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: keyA1,
                previousUdpPort: 49530,
                previousShortId: 0x1111_2222,
                incomingKey: keyA1,
                incomingUdpPort: 49530,
                incomingShortId: 0x1111_2222,
                incomingRequestReply: false
            ),
            false
        )

        // 3. 对端重启换新密钥或换端口 -> 立即回发本端 0x40（解决静默换链后单边 peers=0）
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: keyA1,
                previousUdpPort: 49530,
                previousShortId: 0x1111_2222,
                incomingKey: keyA2,
                incomingUdpPort: 49530,
                incomingShortId: 0x1111_2222,
                incomingRequestReply: nil
            ),
            true
        )
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: keyA1,
                previousUdpPort: 49530,
                previousShortId: 0x1111_2222,
                incomingKey: keyA1,
                incomingUdpPort: 49531,
                incomingShortId: 0x1111_2222,
                incomingRequestReply: nil
            ),
            true
        )

        // 4. 显式 requestReply=true 即使指纹未变也应回发一次
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: keyA1,
                previousUdpPort: 49530,
                previousShortId: 0x1111_2222,
                incomingKey: keyA1,
                incomingUdpPort: 49530,
                incomingShortId: 0x1111_2222,
                incomingRequestReply: true
            ),
            true
        )

        // 5. 自愈限频 3s 冷却校验
        try amsExpectEqual(AudioSessionHandshakePolicy.shouldSendSelfHealHello(nowUptime: 10.0, lastAttemptUptime: 0), true)
        try amsExpectEqual(AudioSessionHandshakePolicy.shouldSendSelfHealHello(nowUptime: 12.5, lastAttemptUptime: 10.0), false)
        try amsExpectEqual(AudioSessionHandshakePolicy.shouldSendSelfHealHello(nowUptime: 13.0, lastAttemptUptime: 10.0), true)

        // 6. JSON 向后兼容：旧版不含 requestReply 的 0x40 仍可正常解码，新版 requestReply=true 完整往返
        let legacyJson = #"{"v":1,"hostId":"win-uuid","hostShortId":12345,"udpMediaPort":49530,"sessionKeyHex":"00112233445566778899aabbccddeeff","capabilities":["pcm16_5ms"],"osVersion":"Windows"}"#
        let decodedLegacy = try JSONDecoder().decode(AudioSessionHelloPacket.self, from: Data(legacyJson.utf8))
        try amsExpectEqual(decodedLegacy.requestReply, nil)

        let reqHello = AudioSessionHelloPacket(
            v: 1,
            hostId: "mac-uuid",
            hostShortId: 0x8C4C_77CD,
            udpMediaPort: 49530,
            sessionKeyHex: "00112233445566778899aabbccddeeff",
            capabilities: ["pcm16_5ms", "mda2"],
            osVersion: "macOS",
            requestReply: true
        )
        let encodedReq = try JSONEncoder().encode(reqHello)
        let decodedReq = try JSONDecoder().decode(AudioSessionHelloPacket.self, from: encodedReq)
        try amsExpectEqual(decodedReq, reqHello)
        try amsExpectEqual(decodedReq.requestReply, true)
    }

    check("Fix 4: AudioStreamSubscriptionPolicy 对称空载防误触与跨机路由/开麦外放真值表") {
        // 1. 纯布尔策略真值表
        // 空载（装有虚拟麦导致 captureLocalMic=true、AEC3 开启、对端有外放，但无跨机输出路由且对端未订阅本机麦）-> false
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                peerSourceUnmuted: true,
                anyActiveLocalOutputRoutesPeer: false,
                aecEnabled: true,
                captureLocalMic: true,
                anyPeerWantsMic: false,
                anyActiveRemoteLoudspeakerRoutesPeer: true
            ),
            false,
            "idle host with virtual mic and no cross-host audio must NOT subscribe to peer system audio"
        )
        // 正常跨机播音 -> true
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                peerSourceUnmuted: true,
                anyActiveLocalOutputRoutesPeer: true,
                aecEnabled: false,
                captureLocalMic: false,
                anyPeerWantsMic: false,
                anyActiveRemoteLoudspeakerRoutesPeer: false
            ),
            true
        )
        // 对端音源静音 -> 恒 false
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                peerSourceUnmuted: false,
                anyActiveLocalOutputRoutesPeer: true,
                aecEnabled: true,
                captureLocalMic: true,
                anyPeerWantsMic: true,
                anyActiveRemoteLoudspeakerRoutesPeer: true
            ),
            false
        )
        // 跨机开麦外放（对端订阅本机麦 + 采麦 + AEC3 开启 + 对端活跃外放路由对端）-> true
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                peerSourceUnmuted: true,
                anyActiveLocalOutputRoutesPeer: false,
                aecEnabled: true,
                captureLocalMic: true,
                anyPeerWantsMic: true,
                anyActiveRemoteLoudspeakerRoutesPeer: true
            ),
            true
        )

        // 2. 完整状态与目录评估
        let macMic = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "mic", displayName: "Mac Mic", isInput: true, kind: .builtInMic)
        let macSpk = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "spk", displayName: "Mac Speakers", isInput: false, kind: .builtInSpeaker)
        let winSpk = AudioEndpointDescriptor(hostId: "win", hostShortName: "Win", platformUid: "spk", displayName: "Win Speakers", isInput: false, kind: .builtInSpeaker)
        let winHp = AudioEndpointDescriptor(hostId: "win", hostShortName: "Win", platformUid: "hp", displayName: "Win Headphones", isInput: false, kind: .headphones)
        let catalog = [macMic, macSpk, winSpk, winHp]

        var base = DistributedAudioMixerState()
        base.activeMicGlobalId = macMic.globalId
        base.micStates[macMic.globalId] = VolumeMuteState(volume: 80, muted: false)
        base.micReceivers["mac"] = true
        base.micReceivers["win"] = true
        base.hostSources["mac"] = VolumeMuteState(volume: 100, muted: false)
        base.hostSources["win"] = VolumeMuteState(volume: 100, muted: false)
        base.outputDevices[macSpk.globalId] = VolumeMuteState(volume: 50, muted: false)
        base.outputDevices[winSpk.globalId] = VolumeMuteState(volume: 50, muted: false)
        base.outputDevices[winHp.globalId] = VolumeMuteState(volume: 50, muted: false)
        base.outputRoutes[macSpk.globalId] = ["mac"]
        base.outputRoutes[winSpk.globalId] = ["win"]
        base.outputRoutes[winHp.globalId] = []

        // 空载（无论是否安装虚拟麦）-> false
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: base,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: false,
                localHasVirtualMicSink: true,
                autoSpeakerAecEnabled: true
            ),
            false
        )
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: base,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: false,
                localHasVirtualMicSink: false,
                autoSpeakerAecEnabled: true
            ),
            false
        )

        // 跨机播音（Mac 扬声器路由 Win）-> true；若该输出处于瞬态降级则 false
        var crossPlay = base
        crossPlay.outputRoutes[macSpk.globalId] = ["mac", "win"]
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: crossPlay,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: false,
                localHasVirtualMicSink: false,
                autoSpeakerAecEnabled: false
            ),
            true
        )
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: crossPlay,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: false,
                localHasVirtualMicSink: false,
                autoSpeakerAecEnabled: false,
                degradedOutputGlobalIds: [macSpk.globalId]
            ),
            false
        )

        // 跨机开麦外放（Win 订阅 Mac 麦 + Win 外放路由 Win + AEC3 开启）-> true
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: base,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: true,
                localHasVirtualMicSink: false,
                autoSpeakerAecEnabled: true
            ),
            true
        )

        // 对端扬声器静音 / 0% 音量 / 离线 / 仅耳机发声 -> false
        var winMuted = base
        winMuted.outputDevices[winSpk.globalId]?.muted = true
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: winMuted,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: true,
                localHasVirtualMicSink: true,
                autoSpeakerAecEnabled: true
            ),
            false
        )
        var winZero = base
        winZero.outputDevices[winSpk.globalId]?.volume = 0
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: winZero,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: true,
                localHasVirtualMicSink: true,
                autoSpeakerAecEnabled: true
            ),
            false
        )
        var winOfflineCat = catalog
        winOfflineCat[2].isOnline = false
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: base,
                catalog: winOfflineCat,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: true,
                localHasVirtualMicSink: true,
                autoSpeakerAecEnabled: true
            ),
            false
        )
        var winHpOnly = base
        winHpOnly.outputRoutes[winSpk.globalId] = []
        winHpOnly.outputRoutes[winHp.globalId] = ["win"]
        try amsExpectEqual(
            AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
                state: winHpOnly,
                catalog: catalog,
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                peerHostId: "win",
                anyPeerWantsMic: true,
                localHasVirtualMicSink: true,
                autoSpeakerAecEnabled: true
            ),
            false
        )
    }

    check("Fix 4: AudioProcessTapPolicy.shouldSuppressNativeDirectOutput 4 组合静音保护真值表") {
        // healthyActiveLocalOutputs 不包含默认输出（含为空）且无需静音抑制 -> 绝不可静音 Mac 本机直出
        try amsExpectEqual(
            AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: false,
                needSilenceSuppressionTap: false
            ),
            false
        )
        // 本机默认输出由健康本地 AUHAL sink 接管渲染 -> 阻断直出防双重回放
        try amsExpectEqual(
            AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: true,
                needSilenceSuppressionTap: false
            ),
            true
        )
        // needSilenceSuppressionTap=true（如无硬件静音的未激活默认输出或瞬态降级）-> 阻断直出
        try amsExpectEqual(
            AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: false,
                needSilenceSuppressionTap: true
            ),
            true
        )
        // 默认输出仅路由远端且由本地 sink 渲染 -> 阻断直出
        try amsExpectEqual(
            AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: true,
                needSilenceSuppressionTap: true
            ),
            true
        )
        // [P1-3] wantProcessTap=true 且默认输出未路由本机音频（即使无本地 sink 且支持硬件静音）-> 直接在 tap 层 suppress=true
        try amsExpectEqual(
            AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: false,
                needSilenceSuppressionTap: false,
                defaultOutputRoutesLocalHost: false
            ),
            true,
            "default output not routing local host must enable ProcessTap mute suppression directly"
        )
    }

    check("M5-P1-2: 非本机活跃麦（如 Windows 麦）时不拦截 Mac DirectHardwareBypass") {
        let macSpk = AudioEndpointDescriptor(
            hostId: "mac", hostShortName: "Mac", platformUid: "spk",
            displayName: "Mac Speakers", isInput: false, kind: .builtInSpeaker
        )
        let winSpk = AudioEndpointDescriptor(
            hostId: "win", hostShortName: "Win", platformUid: "spk",
            displayName: "Win Speakers", isInput: false, kind: .builtInSpeaker
        )
        let macMic = AudioEndpointDescriptor(
            hostId: "mac", hostShortName: "Mac", platformUid: "mic",
            displayName: "Mac Mic", isInput: true, kind: .builtInMic
        )
        let winMic = AudioEndpointDescriptor(
            hostId: "win", hostShortName: "Win", platformUid: "mic",
            displayName: "Win Mic", isInput: true, kind: .builtInMic
        )
        let catalog = [macSpk, winSpk, macMic, winMic]

        var state = DistributedAudioMixerState()
        state.activeMicGlobalId = winMic.globalId
        state.micStates[winMic.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.micStates[macMic.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.micReceivers["win"] = true
        state.hostSources["mac"] = VolumeMuteState(volume: 100, muted: false)
        state.hostSources["win"] = VolumeMuteState(volume: 100, muted: false)
        state.outputDevices[macSpk.globalId] = VolumeMuteState(volume: 60, muted: false)
        state.outputDevices[winSpk.globalId] = VolumeMuteState(volume: 60, muted: false)
        state.outputRoutes[macSpk.globalId] = ["mac"]
        state.outputRoutes[winSpk.globalId] = ["win"]

        // 全局 AEC 需要开启，但活跃麦在 Windows -> Mac 本地不应启用 AEC，Mac DirectHardwareBypass 必须保持 true
        let globalAec = AudioAecDecision.shouldActivateAec3(
            state: state,
            catalog: catalog,
            onlineHostIds: ["mac", "win"],
            autoSpeakerAecEnabled: true
        )
        try amsExpectEqual(globalAec, true, "global AEC should be true when win mic + loudspeakers are active")

        let macLocalAec = AudioAecDecision.shouldEngageLocalAec3(
            state: state,
            catalog: catalog,
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            autoSpeakerAecEnabled: true
        )
        try amsExpectEqual(macLocalAec, false, "Mac must NOT engage local AEC when active mic belongs to Windows")

        let macBypassWithWinMic = AudioBypassPolicy.shouldUseDirectHardwareBypass(
            hasIncomingRemoteStreams: false,
            hasRemoteSubscribersToLocalSystemAudio: false,
            activeLocalOutputGlobalIds: [macSpk.globalId],
            systemDefaultOutputGlobalId: macSpk.globalId,
            localHostSourceVolume: 100,
            localHostSourceMuted: false,
            localHostId: "mac",
            defaultOutputEffectiveRoutedHosts: ["mac"],
            shouldActivateAec3: macLocalAec
        )
        try amsExpectEqual(macBypassWithWinMic, true, "Mac pure local playback must stay in DirectHardwareBypass when Windows mic is active")

        // 切回 Mac 本机麦 -> Mac 本地 AEC 开启，退出 DirectHardwareBypass
        state.activeMicGlobalId = macMic.globalId
        let macLocalAecOn = AudioAecDecision.shouldEngageLocalAec3(
            state: state,
            catalog: catalog,
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            autoSpeakerAecEnabled: true
        )
        try amsExpectEqual(macLocalAecOn, true, "Mac must engage local AEC when Mac mic is active")
        let macBypassWithMacMic = AudioBypassPolicy.shouldUseDirectHardwareBypass(
            hasIncomingRemoteStreams: false,
            hasRemoteSubscribersToLocalSystemAudio: false,
            activeLocalOutputGlobalIds: [macSpk.globalId],
            systemDefaultOutputGlobalId: macSpk.globalId,
            localHostSourceVolume: 100,
            localHostSourceMuted: false,
            localHostId: "mac",
            defaultOutputEffectiveRoutedHosts: ["mac"],
            shouldActivateAec3: macLocalAecOn
        )
        try amsExpectEqual(macBypassWithMacMic, false, "Mac active mic + loudspeaker AEC must exit DirectHardwareBypass")
    }

    check("M5-P1-4: 0x40 握手完成前收到 0x45 禁止早发 MDA1 系统音频策略真值表") {
        // 本机支持 MDA2，尚未收到对端 0x40 -> 严禁发系统音频，严禁回退 MDA1
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: true,
                hasReceivedPeerHello: false,
                peerSupportsMda2: false,
                hasActiveSecureMedia: false
            ),
            false
        )
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowLegacyMda1SystemAudioFallback(
                localSupportsMda2: true,
                hasReceivedPeerHello: false,
                peerSupportsMda2: false
            ),
            false
        )

        // 本机支持 MDA2，已收到对端 0x40 且对端支持 MDA2，但 secureMedia 尚未就绪 -> 禁发，禁回退 MDA1
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: true,
                hasReceivedPeerHello: true,
                peerSupportsMda2: true,
                hasActiveSecureMedia: false
            ),
            false
        )
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowLegacyMda1SystemAudioFallback(
                localSupportsMda2: true,
                hasReceivedPeerHello: true,
                peerSupportsMda2: true
            ),
            false
        )

        // 本机支持 MDA2，已收到对端 0x40 且 secureMedia 已就绪 -> 允许 MDA2 发送，禁 MDA1 回退
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: true,
                hasReceivedPeerHello: true,
                peerSupportsMda2: true,
                hasActiveSecureMedia: true
            ),
            true
        )

        // 本机支持 MDA2，已收到对端 0x40 且确认对端为纯旧端（不支持 MDA2）-> 允许旧版 MDA1
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: true,
                hasReceivedPeerHello: true,
                peerSupportsMda2: false,
                hasActiveSecureMedia: false
            ),
            true
        )
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowLegacyMda1SystemAudioFallback(
                localSupportsMda2: true,
                hasReceivedPeerHello: true,
                peerSupportsMda2: false
            ),
            true
        )

        // 本机 legacy 后端（不支持 MDA2）-> 允许传统发送
        try amsExpectEqual(
            AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: false,
                hasReceivedPeerHello: false,
                peerSupportsMda2: false,
                hasActiveSecureMedia: false
            ),
            true
        )
    }

    check("M5: AudioBypassPolicy.shouldUseDirectHardwareBypass 保护 pureSoftwareDigital 音量滑块") {
        let localId = "mac-host"
        let defOut = "\(localId)::hdmi-mi-monitor"

        // pureSoftwareDigital 在 defaultOutputVolume == 60 (< 100) 时必须退出直通旁路，确保软件数字衰减生效
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId],
                shouldActivateAec3: false,
                defaultOutputGainMode: .pureSoftwareDigital,
                defaultOutputVolume: 60
            ),
            false,
            "pureSoftwareDigital at volume 60 must disable hardware bypass"
        )

        // pureSoftwareDigital 在 defaultOutputVolume == 100 时可继续零延迟直通
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [defOut],
                systemDefaultOutputGlobalId: defOut,
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId],
                shouldActivateAec3: false,
                defaultOutputGainMode: .pureSoftwareDigital,
                defaultOutputVolume: 100
            ),
            true,
            "pureSoftwareDigital at volume 100 may use direct hardware bypass"
        )
    }

    check("M5: 同名外接显示器（两台 Mi Monitor: DP 竖屏 + HDMI 横屏）单色无 Emoji 唯一区分") {
        let hostId = "mac-host"
        let miDp = AudioEndpointDescriptor(
            hostId: hostId,
            hostShortName: "MacBook",
            platformUid: "XMI-DP-001",
            displayName: "Mi Monitor",
            isInput: false,
            kind: .displaySpeaker,
            gainMode: .pureSoftwareDigital
        )
        let miHdmi = AudioEndpointDescriptor(
            hostId: hostId,
            hostShortName: "MacBook",
            platformUid: "XMI-HDMI-002",
            displayName: "Mi Monitor",
            isInput: false,
            kind: .displaySpeaker,
            gainMode: .pureSoftwareDigital
        )
        let builtIn = AudioEndpointDescriptor(
            hostId: hostId,
            hostShortName: "MacBook",
            platformUid: "BuiltInSpeaker",
            displayName: "MacBook Pro Speakers",
            isInput: false,
            kind: .builtInSpeaker,
            gainMode: .osEndpointHardware
        )

        let meta: [String: DisplayAudioDisambiguationMeta] = [
            miDp.globalId: DisplayAudioDisambiguationMeta(interfaceLabel: "DP", orientation: .portrait),
            miHdmi.globalId: DisplayAudioDisambiguationMeta(interfaceLabel: "HDMI", orientation: .landscape),
        ]

        let resolved = disambiguateDuplicateDisplayAudioNames([miDp, miHdmi, builtIn], metadataByGlobalId: meta)
        try amsExpectEqual(resolved.count, 3)
        let nameDp = resolved[0].displayName
        let nameHdmi = resolved[1].displayName
        let nameBuiltIn = resolved[2].displayName

        try amsExpect(nameDp != nameHdmi, "Two Mi Monitors must get distinct display names: '\(nameDp)' vs '\(nameHdmi)'")
        try amsExpect(nameDp.contains("DP") && nameDp.contains("竖屏"), "DP portrait name must contain DP and 竖屏: \(nameDp)")
        try amsExpect(nameHdmi.contains("HDMI") && nameHdmi.contains("横屏"), "HDMI landscape name must contain HDMI and 横屏: \(nameHdmi)")
        try amsExpectEqual(nameBuiltIn, "MacBook Pro Speakers", "Non-duplicate / non-display speaker must remain untouched")

        // 严禁任何 Emoji（Unicode Emoji / Presentation 标量）
        for name in [nameDp, nameHdmi] {
            let containsEmoji = name.unicodeScalars.contains { scalar in
                scalar.properties.isEmojiPresentation || (scalar.properties.isEmoji && !scalar.isASCII)
            }
            try amsExpect(!containsEmoji, "Disambiguated name must NOT contain Emoji: \(name)")
        }

        // 若两台同名外接屏接口和方向完全相同，仍须附加稳定序号 #1 / #2 区分
        let sameMeta: [String: DisplayAudioDisambiguationMeta] = [
            miDp.globalId: DisplayAudioDisambiguationMeta(interfaceLabel: "HDMI", orientation: .landscape),
            miHdmi.globalId: DisplayAudioDisambiguationMeta(interfaceLabel: "HDMI", orientation: .landscape),
        ]
        let resolvedSame = disambiguateDuplicateDisplayAudioNames([miDp, miHdmi], metadataByGlobalId: sameMeta)
        try amsExpect(resolvedSame[0].displayName != resolvedSame[1].displayName, "Identical iface+orientation monitors must still disambiguate")
        try amsExpect(resolvedSame[0].displayName.contains("#1") && resolvedSame[1].displayName.contains("#2"),
                      "Expected stable #1/#2 ordinals, got '\(resolvedSame[0].displayName)' & '\(resolvedSame[1].displayName)'")
    }

    check("M5: AudioSyncGroupPolicy 按单音源扇出 |G(S_m)| 计算，独立主机不误触发 SyncGroup") {
        let macOut = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "spk", displayName: "Mac Spk", isInput: false, kind: .builtInSpeaker)
        let winOut = AudioEndpointDescriptor(hostId: "win", hostShortName: "Win", platformUid: "spk", displayName: "Win Spk", isInput: false, kind: .builtInSpeaker)
        var state = DistributedAudioMixerState()
        state.hostSources["mac"] = VolumeMuteState(volume: 100, muted: false)
        state.hostSources["win"] = VolumeMuteState(volume: 100, muted: false)
        state.outputDevices[macOut.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.outputDevices[winOut.globalId] = VolumeMuteState(volume: 80, muted: false)
        // Mac 只出 Mac，Win 只出 Win -> 各自 |G(S_m)| == 1，绝不误触发 SyncGroup
        state.outputRoutes[macOut.globalId] = ["mac"]
        state.outputRoutes[winOut.globalId] = ["win"]

        let soloEval = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: false,
            isWifi: false
        )
        try amsExpectEqual(soloEval.maxOutputsPerSource, 1, "Independent local routes must keep maxOutputsPerSource=1")
        try amsExpectEqual(soloEval.maxRemoteBudgetUs, 0, "No cross-host route -> remoteBudgetUs=0")

        // Mac 同时出 Mac + Win -> |G(mac)| == 2 且含远端预算（有线默认 55ms / Wi-Fi 默认 75ms）
        try amsExpectEqual(AudioSyncGroupPolicy.wiredRemoteBudgetUs, 55_000, "wiredRemoteBudgetUs constant must be 55_000 us")
        try amsExpectEqual(AudioSyncGroupPolicy.wifiRemoteBudgetUs, 75_000, "wifiRemoteBudgetUs constant must be 75_000 us")
        state.outputRoutes[winOut.globalId] = ["mac", "win"]
        let wiredSync = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: true,
            isWifi: false
        )
        try amsExpectEqual(wiredSync.maxOutputsPerSource, 2, "Mac fanned out to 2 outputs must yield maxOutputsPerSource=2")
        try amsExpectEqual(wiredSync.maxRemoteBudgetUs, 55_000, "Wired remote budget default must be 55_000 us")

        let wifiSync = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: true,
            isWifi: true
        )
        try amsExpectEqual(wifiSync.maxRemoteBudgetUs, 75_000, "Wi-Fi remote budget default must be 75_000 us")
    }

    check("M5: 0x41 AudioCatalogSync physicalDisplayKey 往返编解码与旧版 JSON 缺省兼容") {
        let outWithKey = AudioEndpointDescriptor(
            hostId: "mac-1",
            hostShortName: "Mac",
            platformUid: "XMI-HDMI-01",
            displayName: "Mi Monitor",
            isInput: false,
            kind: .displaySpeaker,
            gainMode: .smartMonitorBleAdb,
            linkedDisplayKey: "smart-uuid-1",
            physicalDisplayKey: "37D8832A-2D66-02CA-B9F7-8F30A301B230"
        )
        let packet = AudioCatalogSyncPacket(
            hostId: "mac-1",
            catalogRev: 7,
            hasVirtualMicSink: true,
            virtualMicName: "BlackHole 2ch",
            mics: [],
            outputs: [outWithKey]
        )
        let encoded = try JSONEncoder().encode(packet)
        let jsonText = String(data: encoded, encoding: .utf8) ?? ""
        try amsExpect(
            jsonText.contains("\"physicalDisplayKey\":\"37D8832A-2D66-02CA-B9F7-8F30A301B230\""),
            "Encoded 0x41 JSON must contain exact key physicalDisplayKey: \(jsonText)"
        )
        let decoded = try JSONDecoder().decode(AudioCatalogSyncPacket.self, from: encoded)
        try amsExpectEqual(decoded.outputs.count, 1)
        try amsExpectEqual(decoded.outputs[0].physicalDisplayKey, "37D8832A-2D66-02CA-B9F7-8F30A301B230")
        try amsExpectEqual(decoded.outputs[0].linkedDisplayKey, "smart-uuid-1")

        // 旧版对端未携带 physicalDisplayKey 字段 -> 必须兼容解码为 nil
        let legacyJson = """
        {
          "hostId": "win-1",
          "catalogRev": 3,
          "hasVirtualMicSink": false,
          "virtualMicName": "",
          "mics": [],
          "outputs": [
            {
              "globalId": "win-1::{0.0.0.00000000}.{legacy-id}",
              "hostId": "win-1",
              "hostShortName": "mpc",
              "platformUid": "{0.0.0.00000000}.{legacy-id}",
              "displayName": "Mi Monitor",
              "isInput": false,
              "kind": "displaySpeaker",
              "gainMode": "pureSoftwareDigital",
              "linkedDisplayKey": "WIN-DISP-1",
              "isOnline": true,
              "isSuspendedByDisconnect": false
            }
          ]
        }
        """.data(using: .utf8)!
        let decodedLegacy = try JSONDecoder().decode(AudioCatalogSyncPacket.self, from: legacyJson)
        try amsExpectEqual(decodedLegacy.outputs.count, 1)
        try amsExpectEqual(decodedLegacy.outputs[0].physicalDisplayKey, nil)
        try amsExpectEqual(decodedLegacy.outputs[0].linkedDisplayKey, "WIN-DISP-1")
    }

    check("M5: DisplayAudioControllerMatcher 软断开未配对外接屏 EDID + 生产周 + 接口精确匹配与手动软断连智能屏匹配") {
        let softPortrait = SystemDisplayInfo(
            id: 11,
            name: "Mi Monitor",
            isBuiltin: false,
            isActive: false,
            isOnline: false,
            isMain: false,
            width: 1440,
            height: 2560,
            rotationDegrees: 90,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            serialNumber: 0,
            manufactureWeek: 19,
            manufactureYear: 2025,
            displayUUID: "UUID-SOFT-DP-W19",
            transportFamily: .dp
        )
        let activeLandscape = SystemDisplayInfo(
            id: 12,
            name: "Mi Monitor",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: true,
            width: 2560,
            height: 1440,
            rotationDegrees: 0,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            serialNumber: 0,
            manufactureWeek: 45,
            manufactureYear: 2025,
            displayUUID: "UUID-ACTIVE-HDMI-W45",
            transportFamily: .hdmi
        )
        let builtin = SystemDisplayInfo(
            id: 1,
            name: "Built-in Retina Display",
            isBuiltin: true,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 3024,
            height: 1964
        )

        // 19 = 0x13, 2025-1990 = 35 = 0x23 -> 1323; 45 = 0x2D -> 2D23
        let dpSoftEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 101,
            deviceUid: "61A9B327-0000-0000-1323-0103803C2278",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .displayPort
        )
        let hdmiActiveEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 102,
            deviceUid: "61A9B327-0000-0000-2D23-0103803C2278",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .hdmi
        )

        let matchedSoft = DisplayAudioControllerMatcher.matchSystemDisplay(
            for: dpSoftEndpoint,
            systemDisplays: [builtin, softPortrait, activeLandscape]
        )
        try amsExpectEqual(matchedSoft?.stableSettingsKey, "UUID-SOFT-DP-W19")

        let matchedActive = DisplayAudioControllerMatcher.matchSystemDisplay(
            for: hdmiActiveEndpoint,
            systemDisplays: [builtin, softPortrait, activeLandscape]
        )
        try amsExpectEqual(matchedActive?.stableSettingsKey, "UUID-ACTIVE-HDMI-W45")

        // 手动软断开智能屏（isAutoSoftDisconnected == false, isSoftDisconnected == true）也必须被 matchSoftDisconnectedSmartDisplay 命中
        let manualSoftId = UUID()
        let activeSmartId = UUID()
        let smartCandidates = [
            SmartDisplayAudioCandidate(
                id: manualSoftId,
                displayName: "竖屏",
                linkedDisplayId: 11,
                linkedDisplayName: "Mi Monitor",
                linkedVendorId: 0x61A9,
                linkedModelId: 0x27B3,
                linkedManufactureWeek: 19,
                linkedManufactureYear: 2025,
                linkedTransportIsHdmi: false,
                isAutoSoftDisconnected: false,
                isSoftDisconnected: true,
                online: true
            ),
            SmartDisplayAudioCandidate(
                id: activeSmartId,
                displayName: "横屏",
                linkedDisplayId: 12,
                linkedDisplayName: "Mi Monitor",
                linkedVendorId: 0x61A9,
                linkedModelId: 0x27B3,
                linkedManufactureWeek: 45,
                linkedManufactureYear: 2025,
                linkedTransportIsHdmi: true,
                isAutoSoftDisconnected: false,
                isSoftDisconnected: false,
                online: true
            ),
        ]
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(for: dpSoftEndpoint, candidates: smartCandidates)?.id,
            manualSoftId,
            "Manually soft-disconnected smart display must match matchSoftDisconnectedSmartDisplay"
        )
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSmartDisplay(for: dpSoftEndpoint, candidates: smartCandidates),
            nil,
            "Manually soft-disconnected endpoint must NOT misbind to active smart monitor"
        )
    }

    check("M5: PhysicalTopologyAudioResolver 双机 2 共享屏 + 2 本机设备 6→4 零重复、统一命名 M.name 与共享功放不静音铁律") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-HOST"

        let macM1 = PeerDisplayDescriptor(
            displayKey: "MAC-UUID-1", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 1001,
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560, pixelWidth: 1440, pixelHeight: 2560,
            scaleFactor: 2.0, rotationDegrees: 90, orientedWidthMm: 336, orientedHeightMm: 597,
            isActive: false, isBuiltin: false, isPrimary: false, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "AAAA1111",
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let macM2 = PeerDisplayDescriptor(
            displayKey: "MAC-UUID-2", name: "Mi Monitor (2)", pnpId: "XMI27B3", serialNumber: 1002,
            boundsX: 1440, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
            scaleFactor: 2.0, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "BBBB2222",
            manufactureWeek: 45, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let winM1 = PeerDisplayDescriptor(
            displayKey: "WIN-DISP-1", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 1001,
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560, pixelWidth: 1440, pixelHeight: 2560,
            scaleFactor: 1.5, rotationDegrees: 90, orientedWidthMm: 336, orientedHeightMm: 597,
            isActive: true, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "AAAA1111",
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let winM2 = PeerDisplayDescriptor(
            displayKey: "WIN-DISP-2", name: "Mi Monitor (2)", pnpId: "XMI27B3", serialNumber: 1002,
            boundsX: 1440, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
            scaleFactor: 1.5, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: false, isBuiltin: false, isPrimary: false, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "BBBB2222",
            manufactureWeek: 45, manufactureYear: 2025, transportFamily: "dp"
        )

        let topoConfig = PhysicalTopologyConfig(
            revision: 3,
            updatedAtMs: 5000,
            originHostId: macHost,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-m1",
                    endpointKeys: ["\(macHost)|MAC-UUID-1", "\(winHost)|WIN-DISP-1"],
                    activePortId: "p-win-1",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac-1", kind: "dp", label: "DP", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-1", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win-1", kind: "hdmi", label: "HDMI 1", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-1", confirmed: true, detected: true),
                    ]
                ),
                PhysicalMergedGroup(
                    groupId: "grp-m2",
                    endpointKeys: ["\(macHost)|MAC-UUID-2", "\(winHost)|WIN-DISP-2"],
                    activePortId: "p-mac-2",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac-2", kind: "hdmi", label: "HDMI 1", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-2", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win-2", kind: "dp", label: "DP", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-2", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let resolvedTopo = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macM1, macM2]),
            peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winM1, winM2]),
            localHostId: macHost,
            localHostName: "Mac",
            peerHostId: winHost,
            peerHostName: "mpc",
            peerOnline: true,
            config: topoConfig,
            activeLocalPhysicalCount: 1
        )

        // 6 raw endpoints: MacBook Speaker + Mac M1 (inactive) + Mac M2 (active) + Win AirPods + Win M1 (active) + Win M2 (inactive)
        let macSpk = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "BuiltInSpk", displayName: "MacBook Pro 扬声器", isInput: false, kind: .builtInSpeaker)
        let macOut1 = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-DP-M1", displayName: "Mi Monitor (DP 竖屏)", isInput: false, kind: .displaySpeaker, gainMode: .smartMonitorBleAdb, linkedDisplayKey: "smart-1", physicalDisplayKey: "MAC-UUID-1")
        let macOut2 = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-HDMI-M2", displayName: "Mi Monitor (HDMI 横屏)", isInput: false, kind: .displaySpeaker, gainMode: .smartMonitorBleAdb, linkedDisplayKey: "smart-2", physicalDisplayKey: "MAC-UUID-2")
        let winHp = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-Headphones", displayName: "AirPods", isInput: false, kind: .headphones)
        let winOut1 = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-HDMI-M1", displayName: "Mi Monitor (NVIDIA High Definition Audio)", isInput: false, kind: .displaySpeaker, gainMode: .pureSoftwareDigital, physicalDisplayKey: "WIN-DISP-1")
        let winOut2 = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-DP-M2", displayName: "Mi Monitor (2) (NVIDIA)", isInput: false, kind: .displaySpeaker, gainMode: .pureSoftwareDigital, physicalDisplayKey: "WIN-DISP-2")

        let allSix = [macSpk, macOut1, macOut2, winHp, winOut1, winOut2]
        let visible = PhysicalTopologyAudioResolver.resolveOutputs(allSix, topology: resolvedTopo, localHostId: macHost)

        try amsExpectEqual(visible.count, 4, "6 endpoints across 2 shared monitors + 2 local devices must collapse to exact 4 visible outputs")
        let visibleIds = Set(visible.map(\.globalId))
        try amsExpect(visibleIds.contains(macSpk.globalId), "MacBook speaker must stay visible")
        try amsExpect(visibleIds.contains(winHp.globalId), "Win headphones must stay visible")
        try amsExpect(visibleIds.contains(macOut2.globalId), "Active Mac M2 display speaker must stay visible")
        try amsExpect(visibleIds.contains(winOut1.globalId), "Active Win M1 display speaker must stay visible")
        try amsExpect(!visibleIds.contains(macOut1.globalId), "Inactive Mac M1 port must be hidden")
        try amsExpect(!visibleIds.contains(winOut2.globalId), "Inactive Win M2 port must be hidden")

        // 展示名称必须统一投影为跨端规范化的 M.name（无冗余 NVIDIA / 旧后缀，编号 (1)/(2) 确定稳定）
        let projectedMacM2 = visible.first(where: { $0.globalId == macOut2.globalId })
        let projectedWinM1 = visible.first(where: { $0.globalId == winOut1.globalId })
        try amsExpectEqual(projectedMacM2?.displayName, "Mi Monitor (2)")
        try amsExpectEqual(projectedMacM2?.hostShortName, "Mac")
        try amsExpectEqual(projectedWinM1?.displayName, "Mi Monitor (1)")
        try amsExpectEqual(projectedWinM1?.hostShortName, "mpc")

        // 铁律：共享物理显示器非活跃端口绝对禁止硬件静音；活跃端口与本机设备正常放行
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(for: macOut1, resolvedTopology: resolvedTopo),
            true,
            "Inactive port of shared physical monitor MUST skip BLE/ADB/DDC hardware mute"
        )
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(for: winOut2, resolvedTopology: resolvedTopo),
            true,
            "Inactive peer port of shared physical monitor MUST skip hardware mute"
        )
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(for: macOut2, resolvedTopology: resolvedTopo),
            false,
            "Active port of shared physical monitor is allowed to control hardware mute"
        )
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(for: macSpk, resolvedTopology: resolvedTopo),
            false,
            "Non-display speaker is allowed to control hardware mute"
        )
    }

    check("M5: PhysicalTopologyAudioTransferTracker 单写者去活、立即承接、10s 热插拔窗口（含空路由不误开）与超时过期") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-HOST"

        func makeTopology(activeOnMac: Bool, hardUnmaterialized: Bool = false) -> ResolvedPhysicalTopology {
            let macDisp = PeerDisplayDescriptor(
                displayKey: "MAC-UUID-1", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 9001,
                boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
                scaleFactor: 2.0, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                isActive: activeOnMac, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "CAFE1234",
                manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
            )
            let winDisp = PeerDisplayDescriptor(
                displayKey: "WIN-DISP-1", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 9001,
                boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
                scaleFactor: 1.5, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                isActive: !activeOnMac, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "CAFE1234",
                manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
            )
            let cfg: PhysicalTopologyConfig
            if hardUnmaterialized {
                cfg = .empty
            } else {
                cfg = PhysicalTopologyConfig(
                    revision: activeOnMac ? 2 : 1,
                    updatedAtMs: activeOnMac ? 2000 : 1000,
                    originHostId: macHost,
                    mergedGroups: [
                        PhysicalMergedGroup(
                            groupId: "grp-shared",
                            endpointKeys: ["\(macHost)|MAC-UUID-1", "\(winHost)|WIN-DISP-1"],
                            activePortId: activeOnMac ? "p-mac" : "p-win",
                            ports: [
                                PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-1", confirmed: true, detected: true),
                                PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI 1", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-1", confirmed: true, detected: true),
                            ]
                        )
                    ]
                )
            }
            return PhysicalTopologyEngine.resolve(
                localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: activeOnMac ? 1 : 0, displays: [macDisp]),
                peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: activeOnMac ? 0 : 1, displays: [winDisp]),
                localHostId: macHost, localHostName: "Mac",
                peerHostId: winHost, peerHostName: "mpc",
                peerOnline: true, config: cfg, activeLocalPhysicalCount: activeOnMac ? 1 : 0
            )
        }

        let macOut = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-DP", displayName: "Mi Monitor", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "MAC-UUID-1")
        let winOut = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-HDMI", displayName: "Mi Monitor", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "WIN-DISP-1")

        // 1. 双端单写者验证：从 Win(hard:) -> Mac(grp:)，且 Mac 端点已在线 -> Mac 立即承接，Win 只去活不写新端点
        let t0 = Date(timeIntervalSince1970: 1_000_000)
        var macTracker = PhysicalTopologyAudioTransferTracker()
        var winTracker = PhysicalTopologyAudioTransferTracker()
        let routesBefore: [String: [String]] = [winOut.globalId: [macHost, winHost], macOut.globalId: []]

        let topoWinActive = makeTopology(activeOnMac: false, hardUnmaterialized: true)
        _ = macTracker.reconcile(
            resolved: topoWinActive,
            catalog: [macOut, winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0
        )
        _ = winTracker.reconcile(
            resolved: topoWinActive,
            catalog: [macOut, winOut],
            localHostId: winHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0
        )

        let topoMacActive = makeTopology(activeOnMac: true, hardUnmaterialized: false)
        let macPlan = macTracker.reconcile(
            resolved: topoMacActive,
            catalog: [macOut, winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0.addingTimeInterval(1.0)
        )
        let winPlan = winTracker.reconcile(
            resolved: topoMacActive,
            catalog: [macOut, winOut],
            localHostId: winHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0.addingTimeInterval(1.0)
        )

        // Mac (new host): immediate transfer only, zero deactivations
        try amsExpectEqual(macPlan.localDeactivations, [])
        try amsExpectEqual(macPlan.immediateTransfers.count, 1)
        try amsExpectEqual(macPlan.immediateTransfers[0].outputGlobalId, macOut.globalId)
        try amsExpectEqual(macPlan.immediateTransfers[0].routedHostIds, [macHost, winHost])
        try amsExpectEqual(macPlan.immediateTransfers[0].wasFocused, true)

        // Win (old host): deactivation of winOut only, zero transfers to macOut (single-writer!)
        try amsExpectEqual(winPlan.localDeactivations.count, 1)
        try amsExpectEqual(winPlan.localDeactivations[0].outputGlobalId, winOut.globalId)
        try amsExpectEqual(winPlan.localDeactivations[0].savedRoutedHostIds, [macHost, winHost])
        try amsExpectEqual(winPlan.immediateTransfers, [])
        try amsExpectEqual(winPlan.queuedPendingTransfers, [])

        // 2. 延迟热插拔在 10s 内承接（含空路由 [] 显式承接，覆盖默认播种不误开！）
        var hotplugTracker = PhysicalTopologyAudioTransferTracker()
        let emptyRoutes: [String: [String]] = [winOut.globalId: []]
        _ = hotplugTracker.reconcile(
            resolved: topoWinActive,
            catalog: [winOut], // macOut 尚未热插拔上线
            localHostId: macHost,
            effectiveRoutedHosts: { emptyRoutes[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0
        )
        let queuedPlan = hotplugTracker.reconcile(
            resolved: topoMacActive,
            catalog: [winOut], // 切源瞬间 macOut 仍未上线
            localHostId: macHost,
            effectiveRoutedHosts: { emptyRoutes[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0.addingTimeInterval(1.0)
        )
        try amsExpectEqual(queuedPlan.immediateTransfers, [])
        try amsExpectEqual(queuedPlan.queuedPendingTransfers.count, 1)
        try amsExpectEqual(queuedPlan.queuedPendingTransfers[0].routedHostIds, [])
        try amsExpectEqual(queuedPlan.queuedPendingTransfers[0].wasFocused, true)

        // 4s 后在 10s 窗口内热插拔上线 -> 必须命中并显式返回空路由 [] 与 wasFocused=true
        let consumed = hotplugTracker.consumePendingTransfer(for: macOut, now: t0.addingTimeInterval(5.0))
        try amsExpect(consumed != nil, "Hotplug within 10s window must consume pending transfer")
        try amsExpectEqual(consumed?.routedHostIds, [])
        try amsExpectEqual(consumed?.wasFocused, true)

        // 3. 超过 10s 热插拔窗口 -> 必须过期放弃返回 nil
        var expiredTracker = PhysicalTopologyAudioTransferTracker()
        _ = expiredTracker.reconcile(
            resolved: topoWinActive,
            catalog: [winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: "",
            now: t0
        )
        _ = expiredTracker.reconcile(
            resolved: topoMacActive,
            catalog: [winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: "",
            now: t0.addingTimeInterval(1.0)
        )
        let expired = expiredTracker.consumePendingTransfer(for: macOut, now: t0.addingTimeInterval(11.5))
        try amsExpectEqual(expired, nil, "Pending transfer must expire after 10s window")
    }

    check("M5: needsActiveChoice 双端同时在线确定性单端口归一、共享功放防误静音与首次择主承接路由") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-HOST"

        let macDisp = PeerDisplayDescriptor(
            displayKey: "MAC-UUID-DUAL", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 7777,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
            scaleFactor: 2.0, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "DEAD7777",
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDisp = PeerDisplayDescriptor(
            displayKey: "WIN-DISP-DUAL", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 7777,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 2560, pixelHeight: 1440,
            scaleFactor: 1.5, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isBuiltin: false, isPrimary: true, isSmartMonitor: true,
            supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: "DEAD7777",
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )

        let topoNeedsChoice = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp]),
            peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winDisp]),
            localHostId: macHost, localHostName: "Mac",
            peerHostId: winHost, peerHostName: "mpc",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        try amsExpectEqual(topoNeedsChoice.monitors.count, 1)
        try amsExpectEqual(topoNeedsChoice.monitors[0].merged, true)
        try amsExpectEqual(topoNeedsChoice.monitors[0].needsActiveChoice, true)

        let macOut = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-DP-Dual", displayName: "Redmi G Pro 27U (DP)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "MAC-UUID-DUAL")
        let winOut = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-HDMI-Dual", displayName: "Redmi G Pro 27U (NVIDIA)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "WIN-DISP-DUAL")
        let catalog = [macOut, winOut]
        let onlineEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(from: catalog)

        // 1. 仅唯一确定性端口可见（绝不出现两条同名 "Redmi G Pro 27U"）
        let visible = PhysicalTopologyAudioResolver.resolveOutputs(catalog, topology: topoNeedsChoice, localHostId: macHost)
        try amsExpectEqual(visible.count, 1, "needsActiveChoice must collapse merged monitor to a single deterministic speaker")
        try amsExpectEqual(visible[0].displayName, "Redmi G Pro 27U")

        // 2. 落选端口必须受共享功放禁静音铁律保护
        let winner = visible[0]
        let loser = (winner.globalId == macOut.globalId) ? winOut : macOut
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(
                for: winner,
                resolvedTopology: topoNeedsChoice,
                onlineCatalogCanonicalEndpoints: onlineEps
            ),
            false
        )
        try amsExpectEqual(
            PhysicalTopologyAudioResolver.shouldSkipHardwareMute(
                for: loser,
                resolvedTopology: topoNeedsChoice,
                onlineCatalogCanonicalEndpoints: onlineEps
            ),
            true,
            "Losing port under needsActiveChoice MUST skip BLE/ADB/DDC hardware mute"
        )

        // 3. 首次显式择主切向另一端口（例如选 Mac 端口，当先前胜出的是 Win 或反向）：路由承接必须触发
        let t0 = Date(timeIntervalSince1970: 2_000_000)
        // 仅 winOut 在目录中 -> needsActiveChoice 胜出者必然是 winOut；随后显式择主切向 Mac -> Mac 必须承接 winOut 的路由！
        var tracker = PhysicalTopologyAudioTransferTracker()
        let routesBefore: [String: [String]] = [winOut.globalId: [macHost, winHost]]
        _ = tracker.reconcile(
            resolved: topoNeedsChoice,
            catalog: [winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0
        )

        let explicitMacCfg = PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: macHost,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-dual",
                    endpointKeys: ["\(macHost)|MAC-UUID-DUAL", "\(winHost)|WIN-DISP-DUAL"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-DUAL", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI 1", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-DUAL", confirmed: true, detected: true),
                    ]
                )
            ]
        )
        let topoMacChosen = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp]),
            peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winDisp]),
            localHostId: macHost, localHostName: "Mac",
            peerHostId: winHost, peerHostName: "mpc",
            peerOnline: true, config: explicitMacCfg, activeLocalPhysicalCount: 1
        )
        let transferPlan = tracker.reconcile(
            resolved: topoMacChosen,
            catalog: [macOut, winOut],
            localHostId: macHost,
            effectiveRoutedHosts: { routesBefore[$0] ?? [] },
            focusedOutputId: winOut.globalId,
            now: t0.addingTimeInterval(1.0)
        )
        try amsExpectEqual(transferPlan.immediateTransfers.count, 1, "First explicit choice from needsActiveChoice MUST transfer routes to newly active host")
        try amsExpectEqual(transferPlan.immediateTransfers[0].outputGlobalId, macOut.globalId)
        try amsExpectEqual(transferPlan.immediateTransfers[0].routedHostIds, [macHost, winHost])
        try amsExpectEqual(transferPlan.immediateTransfers[0].wasFocused, true)
    }

    check("M5: 实机双同型号拓扑 (grp-193027ed + grp-38886189) 切源前后音频投影名零漂移且归属精确翻转") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-MPC"

        func resolveScene(landscapeOnMac: Bool, portraitOnMac: Bool) -> ResolvedPhysicalTopology {
            let macLand = PeerDisplayDescriptor(
                displayKey: "MAC-LAND-UUID", name: "Mi Monitor (2)", pnpId: "XMI27B3", serialNumber: 0,
                boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 3840, pixelHeight: 2160,
                scaleFactor: 2.0, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                isActive: landscapeOnMac, isBuiltin: false, isPrimary: landscapeOnMac, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
                manufactureWeek: 45, manufactureYear: 2025, transportFamily: "hdmi"
            )
            let macPort = PeerDisplayDescriptor(
                displayKey: "MAC-PORT-UUID", name: "Mi Monitor (1)", pnpId: "XMI27B3", serialNumber: 0,
                boundsX: 2560, boundsY: 0, boundsW: 1440, boundsH: 2560, pixelWidth: 2160, pixelHeight: 3840,
                scaleFactor: 2.0, rotationDegrees: 90, orientedWidthMm: 336, orientedHeightMm: 597,
                isActive: portraitOnMac, isBuiltin: false, isPrimary: false, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
                manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
            )
            let winLand = PeerDisplayDescriptor(
                displayKey: "WIN-LAND-KEY", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 0,
                boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, pixelWidth: 3840, pixelHeight: 2160,
                scaleFactor: 1.5, rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                isActive: !landscapeOnMac, isBuiltin: false, isPrimary: !landscapeOnMac, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
                manufactureWeek: 45, manufactureYear: 2025, transportFamily: "dp"
            )
            let winPort = PeerDisplayDescriptor(
                displayKey: "WIN-PORT-KEY", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 0,
                boundsX: 2560, boundsY: 0, boundsW: 1440, boundsH: 2560, pixelWidth: 2160, pixelHeight: 3840,
                scaleFactor: 1.5, rotationDegrees: 90, orientedWidthMm: 336, orientedHeightMm: 597,
                isActive: !portraitOnMac, isBuiltin: false, isPrimary: false, isSmartMonitor: true,
                supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
                manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
            )
            let cfg = PhysicalTopologyConfig(
                revision: 2,
                updatedAtMs: 8000,
                originHostId: macHost,
                mergedGroups: [
                    PhysicalMergedGroup(
                        groupId: "grp-193027ed",
                        endpointKeys: ["\(macHost)|MAC-LAND-UUID", "\(winHost)|WIN-LAND-KEY"],
                        activePortId: landscapeOnMac ? "p-mac-land" : "p-win-land",
                        ports: [
                            PhysicalPortEntry(portId: "p-mac-land", kind: "hdmi", label: "HDMI 1", hostId: macHost, endpointKey: "\(macHost)|MAC-LAND-UUID", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-win-land", kind: "dp", label: "DP", hostId: winHost, endpointKey: "\(winHost)|WIN-LAND-KEY", confirmed: true, detected: true),
                        ]
                    ),
                    PhysicalMergedGroup(
                        groupId: "grp-38886189",
                        endpointKeys: ["\(macHost)|MAC-PORT-UUID", "\(winHost)|WIN-PORT-KEY"],
                        activePortId: portraitOnMac ? "p-mac-port" : "p-win-port",
                        ports: [
                            PhysicalPortEntry(portId: "p-mac-port", kind: "dp", label: "DP", hostId: macHost, endpointKey: "\(macHost)|MAC-PORT-UUID", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-win-port", kind: "hdmi", label: "HDMI 1", hostId: winHost, endpointKey: "\(winHost)|WIN-PORT-KEY", confirmed: true, detected: true),
                        ]
                    ),
                ]
            )
            return PhysicalTopologyEngine.resolve(
                localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macLand, macPort]),
                peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winLand, winPort]),
                localHostId: macHost, localHostName: "Mac",
                peerHostId: winHost, peerHostName: "mpc",
                peerOnline: true, config: cfg, activeLocalPhysicalCount: 1
            )
        }

        let macLandOut = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-HDMI-Land", displayName: "Mi Monitor (HDMI 横屏)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "MAC-LAND-UUID")
        let macPortOut = AudioEndpointDescriptor(hostId: macHost, hostShortName: "Mac", platformUid: "Mac-DP-Port", displayName: "Mi Monitor (DP 竖屏)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "MAC-PORT-UUID")
        let winLandOut = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-DP-Land", displayName: "Mi Monitor (NVIDIA)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "WIN-LAND-KEY")
        let winPortOut = AudioEndpointDescriptor(hostId: winHost, hostShortName: "mpc", platformUid: "Win-HDMI-Port", displayName: "Mi Monitor (NVIDIA 2)", isInput: false, kind: .displaySpeaker, physicalDisplayKey: "WIN-PORT-KEY")
        let catalog = [macLandOut, macPortOut, winLandOut, winPortOut]

        // 切源前：横屏 grp-193027ed 归 Mac，竖屏 grp-38886189 归 mpc
        let beforeTopo = resolveScene(landscapeOnMac: true, portraitOnMac: false)
        let visibleBefore = PhysicalTopologyAudioResolver.resolveOutputs(catalog, topology: beforeTopo, localHostId: macHost)
        try amsExpectEqual(visibleBefore.count, 2)
        let beforeLand = visibleBefore.first(where: { $0.globalId == macLandOut.globalId })
        let beforePort = visibleBefore.first(where: { $0.globalId == winPortOut.globalId })
        try amsExpectEqual(beforeLand?.displayName, "Mi Monitor (1)")
        try amsExpectEqual(beforeLand?.hostShortName, "Mac")
        try amsExpectEqual(beforePort?.displayName, "Mi Monitor (2)")
        try amsExpectEqual(beforePort?.hostShortName, "mpc")

        // 切源后：横屏 grp-193027ed 切给 mpc，竖屏 grp-38886189 切给 Mac -> 编号严格锁死在物理屏上，仅归属主机翻转
        let afterTopo = resolveScene(landscapeOnMac: false, portraitOnMac: true)
        let visibleAfter = PhysicalTopologyAudioResolver.resolveOutputs(catalog, topology: afterTopo, localHostId: macHost)
        try amsExpectEqual(visibleAfter.count, 2)
        let afterLand = visibleAfter.first(where: { $0.globalId == winLandOut.globalId })
        let afterPort = visibleAfter.first(where: { $0.globalId == macPortOut.globalId })
        try amsExpectEqual(afterLand?.displayName, "Mi Monitor (1)")
        try amsExpectEqual(afterLand?.hostShortName, "mpc")
        try amsExpectEqual(afterPort?.displayName, "Mi Monitor (2)")
        try amsExpectEqual(afterPort?.hostShortName, "Mac")
    }

    check("M5: DisplayAudioControllerMatcher 活跃优先、传输冲突安全回退与软断连智能屏防抢占") {
        // 1. 活跃外接屏缺失 transportIsHdmi/week，软断开屏元数据齐全且无冲突 -> matchSystemDisplay 必须优先绑定活跃外接屏
        let activeSparse = SystemDisplayAudioCandidate(
            stableSettingsKey: "UUID-ACTIVE-SPARSE",
            displayId: 21,
            name: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: nil,
            manufactureYear: nil,
            transportIsHdmi: nil,
            isActive: true,
            isOnline: true,
            isPhysicalExternal: true
        )
        let softRich = SystemDisplayAudioCandidate(
            stableSettingsKey: "UUID-SOFT-RICH",
            displayId: 22,
            name: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: 19,
            manufactureYear: 2025,
            transportIsHdmi: false,
            isActive: false,
            isOnline: false,
            isPhysicalExternal: true
        )
        let dpEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 201,
            deviceUid: "61A9B327-0000-0000-1323-0103803C2278",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .displayPort
        )
        let matchedActiveFirst = DisplayAudioControllerMatcher.matchSystemDisplay(
            for: dpEndpoint,
            candidates: [softRich, activeSparse]
        )
        try amsExpectEqual(
            matchedActiveFirst?.stableSettingsKey,
            "UUID-ACTIVE-SPARSE",
            "Active external display without explicit conflict must beat metadata-rich soft-disconnected display"
        )

        // 2. 唯一活跃外接屏 (HDMI) 经扩展坞/转接头被 CoreAudio 报成 .displayPort -> 必须安全降级回退到活跃外接屏
        let activeHdmiSys = SystemDisplayAudioCandidate(
            stableSettingsKey: "UUID-ACTIVE-HDMI-DOCK",
            displayId: 31,
            name: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: nil,
            manufactureYear: nil,
            transportIsHdmi: true,
            isActive: true,
            isOnline: true,
            isPhysicalExternal: true
        )
        let softDpNoDateSys = SystemDisplayAudioCandidate(
            stableSettingsKey: "UUID-SOFT-DP-NODATE",
            displayId: 32,
            name: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: nil,
            manufactureYear: nil,
            transportIsHdmi: false,
            isActive: false,
            isOnline: false,
            isPhysicalExternal: true
        )
        let dockDpEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 202,
            deviceUid: "61A9B327-0000-0000-2D23-0103803C2278",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .displayPort
        )
        // 2a) 有同型号无日期软断开 DP 屏时，仍必须安全降级回退到唯一活跃外接屏而非误绑软断开屏
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSystemDisplay(
                for: dockDpEndpoint,
                candidates: [softDpNoDateSys, activeHdmiSys]
            )?.stableSettingsKey,
            "UUID-ACTIVE-HDMI-DOCK",
            "SystemDisplay matcher must safely fall back to active HDMI display over dateless soft DP display"
        )
        // 2b) 仅有唯一活跃外接屏时，也不得因传输冲突过滤为空返回 nil
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSystemDisplay(
                for: dockDpEndpoint,
                candidates: [activeHdmiSys]
            )?.stableSettingsKey,
            "UUID-ACTIVE-HDMI-DOCK",
            "SystemDisplay matcher must not return nil for sole active external display on adapter transport mismatch"
        )

        // 2c) matchExternalDisplay 对称验证（含无日期软断开 DP 屏与单活跃 HDMI 屏两种场景）
        let activeHdmiExt = ExternalDisplayAudioCandidate(
            displayKey: "EXT-ACTIVE-HDMI",
            displayName: "Mi Monitor",
            systemDisplayName: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: nil,
            manufactureYear: nil,
            transportIsHdmi: true,
            isPhysicallyPresent: true,
            isActive: true,
            online: true
        )
        let softDpNoDateExt = ExternalDisplayAudioCandidate(
            displayKey: "EXT-SOFT-DP-NODATE",
            displayName: "Mi Monitor",
            systemDisplayName: "Mi Monitor",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            manufactureWeek: nil,
            manufactureYear: nil,
            transportIsHdmi: false,
            isPhysicallyPresent: true,
            isActive: false,
            online: false
        )
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchExternalDisplay(
                for: dockDpEndpoint,
                candidates: [softDpNoDateExt, activeHdmiExt]
            )?.displayKey,
            "EXT-ACTIVE-HDMI",
            "ExternalDisplay matcher must prefer active display via safe transport fallback over dateless soft display"
        )
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchExternalDisplay(
                for: dockDpEndpoint,
                candidates: [activeHdmiExt]
            )?.displayKey,
            "EXT-ACTIVE-HDMI",
            "ExternalDisplay matcher must not return nil for sole active display on adapter transport mismatch"
        )

        // 3. matchSoftDisconnectedSmartDisplay 在 hasOtherUnboundActiveExternalDisplays == true 时不得由 Step 2 抢占非智能活跃外接屏端点
        let softOnlySmartId = UUID()
        let softOnlySmart = SmartDisplayAudioCandidate(
            id: softOnlySmartId,
            displayName: "软断开智能屏",
            linkedDisplayId: 41,
            linkedDisplayName: "Mi Monitor",
            linkedVendorId: 0x61A9,
            linkedModelId: 0x27B3,
            linkedManufactureWeek: nil,
            linkedManufactureYear: nil,
            linkedTransportIsHdmi: nil,
            isAutoSoftDisconnected: true,
            isSoftDisconnected: true,
            online: true
        )
        // 默认 hasOtherUnboundActiveExternalDisplays == false 时 Step 2 仍命中
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(
                for: dockDpEndpoint,
                candidates: [softOnlySmart]
            )?.id,
            softOnlySmartId
        )
        // 当存在其他未绑定非智能活跃外接屏时，Step 2 必须让路返回 nil
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(
                for: dockDpEndpoint,
                candidates: [softOnlySmart],
                hasOtherUnboundActiveExternalDisplays: true
            ),
            nil,
            "matchSoftDisconnectedSmartDisplay Step 2 must NOT hijack endpoint when other unbound active external displays exist"
        )

        // 4. 双同接口（双 USB-C/DP）同型号智能屏（1 软断连 + 1 活跃，同批次或无日期 UID）：活跃智能屏严格优先，绝不退化丢失 BLE/ADB 绑定
        let dualDpSoftId = UUID()
        let dualDpActiveId = UUID()
        let dualDpDatelessCandidates = [
            SmartDisplayAudioCandidate(
                id: dualDpSoftId,
                displayName: "竖屏",
                linkedDisplayId: 51,
                linkedDisplayName: "Mi Monitor",
                linkedVendorId: 0x61A9,
                linkedModelId: 0x27B3,
                linkedManufactureWeek: 19,
                linkedManufactureYear: 2025,
                linkedTransportIsHdmi: false,
                isAutoSoftDisconnected: false,
                isSoftDisconnected: true,
                online: true,
                hasKnownVolume: true
            ),
            SmartDisplayAudioCandidate(
                id: dualDpActiveId,
                displayName: "横屏",
                linkedDisplayId: 52,
                linkedDisplayName: "Mi Monitor",
                linkedVendorId: 0x61A9,
                linkedModelId: 0x27B3,
                linkedManufactureWeek: 19,
                linkedManufactureYear: 2025,
                linkedTransportIsHdmi: false,
                isAutoSoftDisconnected: false,
                isSoftDisconnected: false,
                online: true,
                hasKnownVolume: true
            ),
        ]
        // 无日期 UID（不含第 4 段 WWYY）与同批次 W19 UID 均应优先命中活跃智能屏
        let datelessDpEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 302,
            deviceUid: "61A9B327-DP-ENDPOINT",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .displayPort
        )
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSmartDisplay(
                for: datelessDpEndpoint,
                candidates: dualDpDatelessCandidates
            )?.id,
            dualDpActiveId,
            "Dual DP same-model smart monitors with dateless UID must bind active smart monitor"
        )
        let sameBatchW19DpEndpoint = LocalAudioEndpointSnapshot(
            deviceId: 303,
            deviceUid: "61A9B327-0000-0000-1323-0104B53C2278",
            name: "Mi Monitor",
            isInput: false,
            isOutput: true,
            transport: .displayPort
        )
        try amsExpectEqual(
            DisplayAudioControllerMatcher.matchSmartDisplay(
                for: sameBatchW19DpEndpoint,
                candidates: dualDpDatelessCandidates
            )?.id,
            dualDpActiveId,
            "Dual DP same-batch (both W19) smart monitors must bind active smart monitor instead of yielding to soft-disconnected one"
        )
    }

    check("M5: BleProvisioner.isPackageInstalled 解析 pm path 输出") {
        try amsExpectEqual(BleProvisioner.isPackageInstalled(pmPathOutput: "package:/data/app/com.monitorswitch.ble-1/base.apk\n"), true)
        try amsExpectEqual(BleProvisioner.isPackageInstalled(pmPathOutput: ""), false)
        try amsExpectEqual(BleProvisioner.isPackageInstalled(pmPathOutput: "package:"), false)
    }

    check("M5-AudioFix: BluetoothHardwareMuteDebouncePolicy 全 5 分支覆盖") {
        // 1. 状态无变更去重
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: false,
                observedVolume: 65,
                observedMuted: false,
                isBluetooth: true,
                isActivelyPlaying: true
            ),
            .ignoreNoChange
        )
        // 2. 蓝牙活跃播放突发 muted=true && vol>0 (此前非静音) -> 进入 100ms 防抖
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: false,
                observedVolume: 65,
                observedMuted: true,
                isBluetooth: true,
                isActivelyPlaying: true
            ),
            .debounceBluetoothTransientMute(delayMs: 100)
        )
        // 3. 蓝牙 vol==0 静音 -> 立即生效并取消待执行防抖
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: false,
                observedVolume: 0,
                observedMuted: true,
                isBluetooth: true,
                isActivelyPlaying: true
            ),
            .applyImmediately(cancelPendingDebounce: true)
        )
        // 4. 蓝牙解静音（muted=false）-> 立即生效并取消待执行防抖
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: true,
                observedVolume: 65,
                observedMuted: false,
                isBluetooth: true,
                isActivelyPlaying: true
            ),
            .applyImmediately(cancelPendingDebounce: true)
        )
        // 5. 非蓝牙（有线）设备 muted=true, vol>0 -> 立即生效
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: false,
                observedVolume: 65,
                observedMuted: true,
                isBluetooth: false,
                isActivelyPlaying: true
            ),
            .applyImmediately(cancelPendingDebounce: true)
        )
        // 6. 蓝牙未活跃播放时 muted=true, vol>0 -> 立即生效
        try amsExpectEqual(
            BluetoothHardwareMuteDebouncePolicy.evaluate(
                existingVolume: 65,
                existingMuted: false,
                observedVolume: 65,
                observedMuted: true,
                isBluetooth: true,
                isActivelyPlaying: false
            ),
            .applyImmediately(cancelPendingDebounce: true)
        )
    }

    check("M5-AudioFix: 0x45 AudioStreamSubscriptionPacket 旧端兼容解码与 maxActiveHwLatencyUs 往返") {
        let legacyJson = #"{"subscriberHostId":"win-legacy","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530}"#
        let decodedLegacy = try JSONDecoder().decode(
            AudioStreamSubscriptionPacket.self,
            from: Data(legacyJson.utf8)
        )
        try amsExpectEqual(decodedLegacy.subscriberHostId, "win-legacy")
        try amsExpectEqual(decodedLegacy.wantSystemAudio, true)
        try amsExpectEqual(decodedLegacy.wantActiveMic, false)
        try amsExpectEqual(decodedLegacy.targetUdpPort, 49530)
        try amsExpectEqual(decodedLegacy.maxActiveHwLatencyUs, nil, "Legacy 0x45 JSON without maxActiveHwLatencyUs must decode to nil")

        let modern = AudioStreamSubscriptionPacket(
            subscriberHostId: "mac-new",
            wantSystemAudio: true,
            wantActiveMic: true,
            targetUdpPort: 49530,
            maxActiveHwLatencyUs: 215_000
        )
        let encoded = try JSONEncoder().encode(modern)
        let text = String(data: encoded, encoding: .utf8) ?? ""
        try amsExpect(text.contains("\"maxActiveHwLatencyUs\":215000"), "Encoded JSON must include maxActiveHwLatencyUs: \(text)")
        let roundTripped = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: encoded)
        try amsExpectEqual(roundTripped, modern)

        // 防御性解码：null / 负值 / 超 UInt32.max / 浮点 / 非法类型绝不导致整包 0x45 抛错丢弃
        let nullJson = #"{"subscriberHostId":"win-null","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":null}"#
        let decodedNull = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: Data(nullJson.utf8))
        try amsExpectEqual(decodedNull.maxActiveHwLatencyUs, nil)

        let negJson = #"{"subscriberHostId":"win-neg","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":-12345}"#
        let decodedNeg = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: Data(negJson.utf8))
        try amsExpectEqual(decodedNeg.wantSystemAudio, true)
        try amsExpectEqual(decodedNeg.maxActiveHwLatencyUs, 0)

        let overflowJson = #"{"subscriberHostId":"win-big","wantSystemAudio":true,"wantActiveMic":true,"targetUdpPort":49530,"maxActiveHwLatencyUs":999999999999}"#
        let decodedOverflow = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: Data(overflowJson.utf8))
        try amsExpectEqual(decodedOverflow.wantActiveMic, true)
        try amsExpectEqual(decodedOverflow.maxActiveHwLatencyUs, 350_000)

        let floatJson = #"{"subscriberHostId":"win-flt","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":215000.6}"#
        let decodedFloat = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: Data(floatJson.utf8))
        try amsExpectEqual(decodedFloat.maxActiveHwLatencyUs, 215_001)

        let badTypeJson = #"{"subscriberHostId":"win-str","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":"corrupt"}"#
        let decodedBadType = try JSONDecoder().decode(AudioStreamSubscriptionPacket.self, from: Data(badTypeJson.utf8))
        try amsExpectEqual(decodedBadType.wantSystemAudio, true)
        try amsExpectEqual(decodedBadType.maxActiveHwLatencyUs, nil)
    }

    check("M5-AudioFix: AudioSyncGroupPolicy.quantizeHwLatencyUs 与动态远端延迟预算（蓝牙/Wi-Fi/350ms 上限）") {
        // 5ms 向上量化与 350ms 上限
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(0), 0)
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(1), 5_000)
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(5_000), 5_000)
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(19_200), 20_000)
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(214_800), 215_000)
        try amsExpectEqual(AudioSyncGroupPolicy.quantizeHwLatencyUs(999_999), 350_000)

        let macOut = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "spk", displayName: "Mac Spk", isInput: false, kind: .builtInSpeaker)
        let winOut = AudioEndpointDescriptor(hostId: "win", hostShortName: "Win", platformUid: "bt", displayName: "Win AirPods", isInput: false, kind: .headphones)
        var state = DistributedAudioMixerState()
        state.hostSources["mac"] = VolumeMuteState(volume: 100, muted: false)
        state.hostSources["win"] = VolumeMuteState(volume: 100, muted: false)
        state.outputDevices[macOut.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.outputDevices[winOut.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.outputRoutes[macOut.globalId] = ["mac"]
        state.outputRoutes[winOut.globalId] = ["win"]

        // 1. Solo 无远端 -> 0（即使传 peerMaxActiveHwLatencyUs 也为 0）
        let soloEval = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: false,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 215_000
        )
        try amsExpectEqual(soloEval.maxRemoteBudgetUs, 0)

        // 开启跨机双发
        state.outputRoutes[winOut.globalId] = ["mac", "win"]

        // 2. 有线默认（peer=0）-> 55_000；Wi-Fi 默认（peer=0）-> 75_000
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: false,
                peerMaxActiveHwLatencyUs: 0
            ).maxRemoteBudgetUs,
            55_000
        )
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: true,
                peerMaxActiveHwLatencyUs: 0
            ).maxRemoteBudgetUs,
            75_000
        )

        // 3. 蓝牙 peer 215_000 µs：有线 -> 250_000 µs（+35ms），Wi-Fi -> 265_000 µs（+50ms）
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: false,
                peerMaxActiveHwLatencyUs: 215_000
            ).maxRemoteBudgetUs,
            250_000
        )
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: true,
                peerMaxActiveHwLatencyUs: 215_000
            ).maxRemoteBudgetUs,
            265_000
        )

        // 4. 超高延迟 peer 340_000 µs -> clamp 350_000 µs
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: false,
                peerMaxActiveHwLatencyUs: 340_000
            ).maxRemoteBudgetUs,
            350_000
        )
        try amsExpectEqual(
            AudioSyncGroupPolicy.evaluate(
                state: state,
                activeOutputs: [macOut, winOut],
                onlineHostIds: ["mac", "win"],
                localHostId: "mac",
                hasRemoteSubscription: true,
                isWifi: true,
                peerMaxActiveHwLatencyUs: 340_000
            ).maxRemoteBudgetUs,
            350_000
        )
    }

    check("M5-NoHostMute: normalizeHostState 归一化矩阵与持久化解码兜底") {
        let stamp = EntityVersionStamp(lamportSeq: 42, writerHostId: "mac")

        // muted=true, volume=0, preMuteVolume=75 -> 75 / false
        let restoredFromPre = AudioMixerStateReducer.normalizeHostState(
            VolumeMuteState(volume: 0, preMuteVolume: 75, muted: true, stamp: stamp)
        )
        try amsExpectEqual(restoredFromPre.volume, 75)
        try amsExpectEqual(restoredFromPre.preMuteVolume, 75)
        try amsExpectEqual(restoredFromPre.muted, false)
        try amsExpectEqual(restoredFromPre.stamp, stamp)

        // muted=true, volume=0, preMuteVolume=0 -> default 60 / false
        let restoredDefault = AudioMixerStateReducer.normalizeHostState(
            VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true, stamp: stamp)
        )
        try amsExpectEqual(restoredDefault.volume, AudioMixerStateReducer.hostDefaultVolume)
        try amsExpectEqual(restoredDefault.preMuteVolume, AudioMixerStateReducer.hostDefaultVolume)
        try amsExpectEqual(restoredDefault.muted, false)
        try amsExpectEqual(restoredDefault.stamp, stamp)

        // muted=true, volume=85, preMuteVolume=50 -> 85 / false
        let keepVolume = AudioMixerStateReducer.normalizeHostState(
            VolumeMuteState(volume: 85, preMuteVolume: 50, muted: true, stamp: stamp)
        )
        try amsExpectEqual(keepVolume.volume, 85)
        try amsExpectEqual(keepVolume.preMuteVolume, 85)
        try amsExpectEqual(keepVolume.muted, false)

        // JSON 解码历史持久化的 DistributedAudioMixerState 时自动归一化 hostSources
        let persistedJson = """
        {
          "activeMicGlobalId": null,
          "activeMicSelectionStamp": {"lamportSeq": 0, "writerHostId": ""},
          "micStates": {},
          "micReceivers": {},
          "micReceiverStamps": {},
          "hostSources": {
            "mac": {"volume": 0, "preMuteVolume": 75, "muted": true, "stamp": {"lamportSeq": 3, "writerHostId": "mac"}},
            "win": {"volume": 0, "preMuteVolume": 0, "muted": true, "stamp": {"lamportSeq": 4, "writerHostId": "win"}}
          },
          "outputDevices": {},
          "outputRoutes": {},
          "outputRouteStamps": {}
        }
        """.data(using: .utf8)!
        let decoded = try JSONDecoder().decode(DistributedAudioMixerState.self, from: persistedJson)
        try amsExpectEqual(decoded.hostSources["mac"]?.volume, 75)
        try amsExpectEqual(decoded.hostSources["mac"]?.muted, false)
        try amsExpectEqual(decoded.hostSources["win"]?.volume, 60)
        try amsExpectEqual(decoded.hostSources["win"]?.muted, false)
    }

    check("M5-NoHostMute: setVolume(.host) 1..100 钳位、toggleMute(.host) 永不静音与 mic/output 行为完好") {
        var state = DistributedAudioMixerState()

        // setVolume(.host, 0) -> 1, muted=false
        let v0 = AudioMixerStateReducer.setVolume(
            state: &state,
            category: .host,
            entityId: "mac",
            volume: 0,
            nowStamp: .init(lamportSeq: 1, writerHostId: "mac")
        )
        try amsExpectEqual(v0.volume, 1)
        try amsExpectEqual(v0.preMuteVolume, 1)
        try amsExpectEqual(v0.muted, false)

        // setVolume(.host, -15) -> 1, muted=false; setVolume(.host, 130) -> 100, muted=false
        let vNeg = AudioMixerStateReducer.setVolume(
            state: &state,
            category: .host,
            entityId: "mac",
            volume: -15,
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(vNeg.volume, 1)
        try amsExpectEqual(vNeg.muted, false)

        let vHigh = AudioMixerStateReducer.setVolume(
            state: &state,
            category: .host,
            entityId: "mac",
            volume: 130,
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(vHigh.volume, 100)
        try amsExpectEqual(vHigh.muted, false)

        // toggleMute(.host) 连续调用永不静音主机
        let t1 = AudioMixerStateReducer.toggleMute(
            state: &state,
            category: .host,
            entityId: "mac",
            nowStamp: .init(lamportSeq: 4, writerHostId: "mac")
        )
        try amsExpectEqual(t1.muted, false)
        try amsExpectEqual(t1.volume, 100)

        let t2 = AudioMixerStateReducer.toggleMute(
            state: &state,
            category: .host,
            entityId: "mac",
            nowStamp: .init(lamportSeq: 5, writerHostId: "mac")
        )
        try amsExpectEqual(t2.muted, false)
        try amsExpectEqual(t2.volume, 100)

        // 缺失主机调用 toggleMute(.host) 初始化为 hostDefaultVolume 且未静音
        let tMissing = AudioMixerStateReducer.toggleMute(
            state: &state,
            category: .host,
            entityId: "win",
            nowStamp: .init(lamportSeq: 6, writerHostId: "mac")
        )
        try amsExpectEqual(tMissing.muted, false)
        try amsExpectEqual(tMissing.volume, AudioMixerStateReducer.hostDefaultVolume)

        // mic 与 output 的静音与 0% 逻辑 100% 完好
        state.micStates["mac::mic"] = VolumeMuteState(volume: 70, preMuteVolume: 70, muted: false)
        let micMuted = AudioMixerStateReducer.toggleMute(
            state: &state,
            category: .mic,
            entityId: "mac::mic",
            nowStamp: .init(lamportSeq: 7, writerHostId: "mac")
        )
        try amsExpectEqual(micMuted.muted, true)
        let micUnmuted = AudioMixerStateReducer.toggleMute(
            state: &state,
            category: .mic,
            entityId: "mac::mic",
            nowStamp: .init(lamportSeq: 8, writerHostId: "mac")
        )
        try amsExpectEqual(micUnmuted.muted, false)
        try amsExpectEqual(micUnmuted.volume, 70)

        let outZero = AudioMixerStateReducer.setVolume(
            state: &state,
            category: .output,
            entityId: "mac::spk",
            volume: 0,
            nowStamp: .init(lamportSeq: 9, writerHostId: "mac")
        )
        try amsExpectEqual(outZero.volume, 0)
        try amsExpectEqual(outZero.muted, true)
    }

    check("M5-NoHostMute: 0x43 applyRemoteMutation 与 0x42 mergeRemoteStatePacket 主机归一化及旧版路由兼容") {
        var state = DistributedAudioMixerState()
        // 本地异常遗留 muted=true 的旧值
        state.hostSources["mac"] = VolumeMuteState(
            volume: 0,
            preMuteVolume: 70,
            muted: true,
            stamp: .init(lamportSeq: 10, writerHostId: "mac")
        )

        // 1. 收到较旧时间戳的 0x43 host 包：拒绝旧包但顺带把本地异常值归一化
        let staleHostMut = AudioTileMutationPacket(
            entityKind: "host",
            entityId: "mac",
            volume: 0,
            preMuteVolume: 0,
            muted: true,
            lamportSeq: 5,
            writerHostId: "win"
        )
        let staleApplied = AudioMixerStateReducer.applyRemoteMutation(state: &state, mutation: staleHostMut)
        try amsExpectEqual(staleApplied, false)
        try amsExpectEqual(state.hostSources["mac"]?.muted, false)
        try amsExpectEqual(state.hostSources["mac"]?.volume, 70)

        // 2. 收到更新时间戳的 0x43 host 包（含 muted=true, volume=0, preMuteVolume=75）：归一化为 75 / false
        let mutedHostMut = AudioTileMutationPacket(
            entityKind: "host",
            entityId: "win",
            volume: 0,
            preMuteVolume: 75,
            muted: true,
            lamportSeq: 12,
            writerHostId: "win"
        )
        let applied = AudioMixerStateReducer.applyRemoteMutation(state: &state, mutation: mutedHostMut)
        try amsExpectEqual(applied, true)
        try amsExpectEqual(state.hostSources["win"]?.muted, false)
        try amsExpectEqual(state.hostSources["win"]?.volume, 75)
        try amsExpectEqual(state.hostSources["win"]?.preMuteVolume, 75)

        // 3. 收到 0x43 host 包（volume=0, preMuteVolume=0, muted=true）：回退到 hostDefaultVolume (60) / false
        let zeroHostMut = AudioTileMutationPacket(
            entityKind: "host",
            entityId: "win",
            volume: 0,
            preMuteVolume: 0,
            muted: true,
            lamportSeq: 13,
            writerHostId: "win"
        )
        let appliedZero = AudioMixerStateReducer.applyRemoteMutation(state: &state, mutation: zeroHostMut)
        try amsExpectEqual(appliedZero, true)
        try amsExpectEqual(state.hostSources["win"]?.muted, false)
        try amsExpectEqual(state.hostSources["win"]?.volume, AudioMixerStateReducer.hostDefaultVolume)

        // 4. 0x42 旧版无显式 outputRoutes：先用原始 !host.muted 推导路由，再归一化 hostSources
        let legacyJson = """
        {
          "stateEpoch": 9,
          "writerHostId": "win",
          "activeMicId": null,
          "activeMicSelectionStamp": {"lamportSeq": 1, "writerHostId": "win"},
          "micMuted": true,
          "micVolume": 70,
          "micStates": {},
          "micReceiverHostIds": [],
          "micReceivers": {},
          "micReceiverStamps": {},
          "hostStates": {
            "win": {"volume": 90, "preMuteVolume": 90, "muted": false, "stamp": {"lamportSeq": 20, "writerHostId": "win"}},
            "mac": {"volume": 0, "preMuteVolume": 75, "muted": true, "stamp": {"lamportSeq": 20, "writerHostId": "win"}}
          },
          "outputStates": {
            "win::spk": {"volume": 55, "preMuteVolume": 55, "muted": false, "stamp": {"lamportSeq": 21, "writerHostId": "win"}}
          }
        }
        """.data(using: .utf8)!
        let legacyPkt = try JSONDecoder().decode(AudioMixerStateSyncPacket.self, from: legacyJson)
        var merged = DistributedAudioMixerState()
        _ = AudioMixerStateReducer.mergeRemoteStatePacket(local: &merged, packet: legacyPkt)
        try amsExpectEqual(merged.outputRoutes["win::spk"], ["win"], "legacy route synthesis must use pre-normalization muted flags")
        try amsExpectEqual(merged.hostSources["mac"]?.muted, false, "hostSources must be normalized after legacy route synthesis")
        try amsExpectEqual(merged.hostSources["mac"]?.volume, 75)
        try amsExpectEqual(merged.hostSources["win"]?.muted, false)
        try amsExpectEqual(merged.hostSources["win"]?.volume, 90)
    }

    check("M5-NoHostMute: unmuteOutputOnRouteConnectIfNeeded 自动解除键盘静音并守护断连耳机") {
        let spkId = "mac::spk"
        let hpId = "mac::airpods"
        let catalog = [
            AudioEndpointDescriptor(
                hostId: "mac",
                hostShortName: "MacBook",
                platformUid: "spk",
                displayName: "MacBook Speakers",
                isInput: false,
                kind: .builtInSpeaker,
                isOnline: true,
                isSuspendedByDisconnect: false
            ),
            AudioEndpointDescriptor(
                hostId: "mac",
                hostShortName: "MacBook",
                platformUid: "airpods",
                displayName: "AirPods Pro",
                isInput: false,
                kind: .headphones,
                isOnline: false,
                isSuspendedByDisconnect: true
            )
        ]

        var state = DistributedAudioMixerState()
        state.outputDevices[spkId] = VolumeMuteState(volume: 45, preMuteVolume: 45, muted: false)
        state.outputRoutes[spkId] = ["mac"]

        // 1. 物理键盘静音键（applyGlobalVolumeStep .mute）依然正常工作
        let muteStep = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            activeOutputIds: [spkId],
            lastActiveOutputSet: [],
            nowStamp: .init(lamportSeq: 1, writerHostId: "mac"),
            onlineHostIds: ["mac", "win"]
        )
        try amsExpectEqual(muteStep.allMuted, true)
        try amsExpectEqual(state.outputDevices[spkId]?.muted, true)

        // 2. 输出连接新路由时自动解除键盘静音态，并保留原音量 45
        let unmuted1 = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
            state: &state,
            catalog: catalog,
            outputGlobalId: spkId,
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(unmuted1?.muted, false)
        try amsExpectEqual(unmuted1?.volume, 45)
        try amsExpectEqual(unmuted1?.preMuteVolume, 45)
        try amsExpectEqual(state.outputDevices[spkId]?.muted, false)

        // 3. 已处于未静音态时返回 nil（无冗余写入）
        let noOp = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
            state: &state,
            catalog: catalog,
            outputGlobalId: spkId,
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(noOp, nil)

        // 4. volume == 0, preMuteVolume == 32 时恢复为 32；volume == 0, preMuteVolume == 0 时恢复为 outputDefaultVolume (40)
        state.outputDevices[spkId] = VolumeMuteState(volume: 0, preMuteVolume: 32, muted: true)
        let unmuted2 = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
            state: &state,
            catalog: catalog,
            outputGlobalId: spkId,
            nowStamp: .init(lamportSeq: 4, writerHostId: "mac")
        )
        try amsExpectEqual(unmuted2?.muted, false)
        try amsExpectEqual(unmuted2?.volume, 32)

        state.outputDevices[spkId] = VolumeMuteState(volume: 0, preMuteVolume: 0, muted: true)
        let unmuted3 = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
            state: &state,
            catalog: catalog,
            outputGlobalId: spkId,
            nowStamp: .init(lamportSeq: 5, writerHostId: "mac")
        )
        try amsExpectEqual(unmuted3?.muted, false)
        try amsExpectEqual(unmuted3?.volume, AudioMixerStateReducer.outputDefaultVolume)

        // 5. 处于 isSuspendedByDisconnect == true 的断连耳机绝不误解静音
        state.outputDevices[hpId] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: true)
        let blocked = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
            state: &state,
            catalog: catalog,
            outputGlobalId: hpId,
            nowStamp: .init(lamportSeq: 6, writerHostId: "mac")
        )
        try amsExpectEqual(blocked, nil)
        try amsExpectEqual(state.outputDevices[hpId]?.muted, true, "disconnected headphone suspended guard must remain muted")
    }

    check("M5-AudioMicSync: 冷启动无激活麦、非激活麦首次静音必得 true、activateMicRoute 排他转移不继承旧主机且保留预设静音、全灭清空") {
        // 1. 冷启动默认无激活麦且无接收主机
        var state = DistributedAudioMixerState()
        try amsExpectEqual(state.activeMicGlobalId, nil)
        try amsExpectEqual(state.micReceivers, [:])

        let micMac = "mac::BuiltInMic"
        let micWin = "win::UsbMic"

        // 2. 首次点击未登记非激活麦静音必得 muted == true（修复原 muted: true 导致首次翻转成 false 的 Bug），且绝不改 activeMicGlobalId
        let mutedFirst = AudioMixerStateReducer.toggleMicPresetMute(
            state: &state,
            micGlobalId: micWin,
            nowStamp: .init(lamportSeq: 1, writerHostId: "mac")
        )
        try amsExpectEqual(mutedFirst.muted, true)
        try amsExpectEqual(mutedFirst.volume, 70)
        try amsExpectEqual(mutedFirst.preMuteVolume, 70)
        try amsExpectEqual(state.activeMicGlobalId, nil)
        try amsExpectEqual(state.micReceivers, [:])

        // 3. 修改非激活麦预设音量绝不改 activeMicGlobalId 或 micReceivers
        let presetVol = AudioMixerStateReducer.setMicPresetVolume(
            state: &state,
            micGlobalId: micMac,
            volume: 85,
            nowStamp: .init(lamportSeq: 2, writerHostId: "mac")
        )
        try amsExpectEqual(presetVol.volume, 85)
        try amsExpectEqual(presetVol.muted, false)
        try amsExpectEqual(state.activeMicGlobalId, nil)
        try amsExpectEqual(state.micReceivers, [:])

        // 4. 对预设静音的 micWin 点 + 激活：保留 muted == true 不反弹，仅点亮目标主机
        let actWin = AudioMixerStateReducer.activateMicRoute(
            state: &state,
            micGlobalId: micWin,
            hostId: "mac",
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(actWin.activeMicGlobalId, micWin)
        try amsExpectEqual(actWin.switchedMic, true)
        try amsExpectEqual(state.micReceivers, ["mac": true])
        try amsExpectEqual(state.micStates[micWin]?.muted, true, "activating pre-muted mic must preserve muted=true")

        // 5. 同时给 micWin 点亮第二台主机 win，再切到新麦 micMac 点 + -> 清空旧主机不继承！
        _ = AudioMixerStateReducer.activateMicRoute(
            state: &state,
            micGlobalId: micWin,
            hostId: "win",
            nowStamp: .init(lamportSeq: 4, writerHostId: "mac")
        )
        try amsExpectEqual(state.micReceivers["mac"], true)
        try amsExpectEqual(state.micReceivers["win"], true)

        let switchToMac = AudioMixerStateReducer.activateMicRoute(
            state: &state,
            micGlobalId: micMac,
            hostId: "win",
            nowStamp: .init(lamportSeq: 5, writerHostId: "mac")
        )
        try amsExpectEqual(switchToMac.activeMicGlobalId, micMac)
        try amsExpectEqual(switchToMac.switchedMic, true)
        try amsExpectEqual(state.micReceivers, ["win": true], "switching to new mic must clear old hosts and never inherit mac")
        try amsExpectEqual(state.micReceiverStamps["mac"], EntityVersionStamp(lamportSeq: 5, writerHostId: "mac"))
        try amsExpectEqual(state.micStates[micMac]?.volume, 85)

        // 6. 再次点击唯一亮着的 win -> 全灭后清空 activeMicGlobalId 与 micReceivers
        let turnOffAll = AudioMixerStateReducer.activateMicRoute(
            state: &state,
            micGlobalId: micMac,
            hostId: "win",
            nowStamp: .init(lamportSeq: 6, writerHostId: "mac")
        )
        try amsExpectEqual(turnOffAll.activeMicGlobalId, nil)
        try amsExpectEqual(turnOffAll.clearedActiveMic, true)
        try amsExpectEqual(state.activeMicGlobalId, nil)
        try amsExpectEqual(state.micReceivers, [:])

        // 7. 未静音但 volume == 0 的麦在 activateMicRoute 时恢复 preMuteVolume > 0 ? preMuteVolume : 70
        state.micStates["mac::ZeroMic"] = VolumeMuteState(volume: 0, preMuteVolume: 55, muted: false)
        _ = AudioMixerStateReducer.activateMicRoute(
            state: &state,
            micGlobalId: "mac::ZeroMic",
            hostId: "mac",
            nowStamp: .init(lamportSeq: 7, writerHostId: "mac")
        )
        try amsExpectEqual(state.micStates["mac::ZeroMic"]?.volume, 55)
        try amsExpectEqual(state.micStates["mac::ZeroMic"]?.muted, false)

        // 8. 0x43 (entityKind == "mic") 远端同步仅更新 micStates[targetId]，绝不改变 activeMicGlobalId
        let remoteMicMut = AudioTileMutationPacket(
            entityKind: "mic",
            entityId: micWin,
            volume: 62,
            preMuteVolume: 62,
            muted: false,
            lamportSeq: 10,
            writerHostId: "win"
        )
        let appliedRemote = AudioMixerStateReducer.applyRemoteMutation(state: &state, mutation: remoteMicMut)
        try amsExpectEqual(appliedRemote, true)
        try amsExpectEqual(state.activeMicGlobalId, "mac::ZeroMic", "0x43 mic mutation must never steal activeMicGlobalId")
        try amsExpectEqual(state.micStates[micWin]?.volume, 62)
        try amsExpectEqual(state.micStates[micWin]?.muted, false)
    }

    check("M5-AudioMicSync: 实时 micLevel 攻击/回落包络、0x46 扩展编解码与零空闲节流判定") {
        // 1. 噪声门限 r < 0.002 -> 0；RMS 0.1 (-20dBFS) -> (-20 + 48) / 45 = 0.6222
        try amsExpectEqual(MicLevelEnvelope.targetGain(fromRms: 0.0019), 0.0)
        let gRef = MicLevelEnvelope.targetGain(fromRms: 0.1)
        try amsExpect(abs(gRef - Float(28.0 / 45.0)) < 1e-4, "expected targetGain ~0.6222, got \(gRef)")

        // 2. 攻击时间常数 ~0.2835（比回落 ~0.0540 更快上升）
        var env = MicLevelEnvelope()
        let after1Atk = env.update(rms: 0.5)
        let expectedAtk = Float(1.0 - exp(-10.0 / 30.0)) * MicLevelEnvelope.targetGain(fromRms: 0.5)
        try amsExpect(abs(after1Atk - expectedAtk) < 1e-4, "attack step mismatch: \(after1Atk) vs \(expectedAtk)")
        for _ in 0..<25 {
            _ = env.update(rms: 0.5)
        }
        let peakLvl = env.level
        try amsExpect(peakLvl > 0.8, "envelope should converge near target, got \(peakLvl)")
        let after1Rel = env.update(rms: 0.0)
        let expectedRel = peakLvl * (1.0 - Float(1.0 - exp(-10.0 / 180.0)))
        try amsExpect(abs(after1Rel - expectedRel) < 1e-4, "release step mismatch: \(after1Rel) vs \(expectedRel)")
        try amsExpect(after1Rel < peakLvl && after1Rel > peakLvl * 0.9, "release should decay smoothly")
        env.reset()
        try amsExpectEqual(env.level, 0.0)
        try amsExpectEqual(env.permille, 0)

        // 3. 0x46 AudioDiagnosticStatsWithMicLevelPacket 双向兼容编解码
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()
        let base = AudioDiagnosticStatsPacket(
            hostId: "mac-uuid",
            jitterMs: 1.5,
            packetLossPermille: 2,
            asrcRatioPpm: 12.0,
            ringLevelMs: 10.0,
            aecDelayMs: 42,
            aecErleDb: 18.5
        )
        let ext = AudioDiagnosticStatsWithMicLevelPacket(base: base, activeMicLevelPermille: 642)
        let extJson = try encoder.encode(ext)
        let decodedExt = try decoder.decode(AudioDiagnosticStatsWithMicLevelPacket.self, from: extJson)
        try amsExpectEqual(decodedExt, ext)
        try amsExpectEqual(decodedExt.activeMicLevelPermille, 642)
        // 旧版接收端用原 AudioDiagnosticStatsPacket 解码扩展包依然 100% 成功
        let decodedBase = try decoder.decode(AudioDiagnosticStatsPacket.self, from: extJson)
        try amsExpectEqual(decodedBase, base)
        // 扩展端解码不含 activeMicLevelPermille 的旧版 JSON 得到 nil
        let legacyJson = try encoder.encode(base)
        let decodedFromLegacy = try decoder.decode(AudioDiagnosticStatsWithMicLevelPacket.self, from: legacyJson)
        try amsExpectEqual(decodedFromLegacy.activeMicLevelPermille, nil)
        try amsExpectEqual(decodedFromLegacy.hostId, "mac-uuid")

        // 4. 0x46 发送门控：<= 15Hz (65ms), delta >= 15‰, 静音/停采补发 1 帧 0 后空闲 0 Hz
        var txGate = AudioMicLevelTxGate()
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: false, currentPermille: 0, nowUptime: 10.0), nil, "idle must send 0 Hz")
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: true, currentPermille: 10, nowUptime: 10.0), nil, "delta < 15 must be suppressed")
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: true, currentPermille: 120, nowUptime: 10.0), 120)
        // 30ms 后即使变化 > 15 也应受 65ms 最小间隔节流
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: true, currentPermille: 450, nowUptime: 10.030), nil, "must respect 65ms min interval")
        // 70ms 后允许放行
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: true, currentPermille: 450, nowUptime: 10.070), 450)
        // 静音/停采后补发恰好 1 帧 0，之后彻底停发（空闲 0 Hz）
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: false, currentPermille: 450, nowUptime: 10.080), 0)
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: false, currentPermille: 0, nowUptime: 10.200), nil)
        try amsExpectEqual(txGate.evaluate(isCapturingAndUnmuted: false, currentPermille: 0, nowUptime: 11.000), nil)

        // 5. GPUI 25Hz 节流判定器（abs >= 8‰ 或归零边沿）
        var uiThrottle = AudioMicLevelUiThrottle()
        try amsExpectEqual(uiThrottle.shouldNotify(currentPermille: 5), false)
        try amsExpectEqual(uiThrottle.shouldNotify(currentPermille: 8), true)
        try amsExpectEqual(uiThrottle.shouldNotify(currentPermille: 14), false)
        try amsExpectEqual(uiThrottle.shouldNotify(currentPermille: 0), true, "zero-crossing edge must notify")
        try amsExpectEqual(uiThrottle.shouldNotify(currentPermille: 0), false, "repeated zero must not notify")
    }

    check("M5-VolumeCursorHud: 0x44 AudioGlobalVolumeStepPacket targetHostId 双向编解码与向后兼容") {
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        // 1. 携带 targetHostId（含首尾空白自动 trim），JSON 键名严格为驼峰 "targetHostId"
        let withTarget = AudioGlobalVolumeStepPacket(
            senderHostId: "mac-uuid",
            action: "up",
            deltaPct: 6,
            eventId: 1042,
            targetHostId: "  win-uuid  "
        )
        try amsExpectEqual(withTarget.targetHostId, "win-uuid")
        let withTargetData = try encoder.encode(withTarget)
        let withTargetObj = try JSONSerialization.jsonObject(with: withTargetData) as? [String: Any]
        try amsExpectEqual(withTargetObj?["targetHostId"] as? String, "win-uuid")
        try amsExpectEqual(try decoder.decode(AudioGlobalVolumeStepPacket.self, from: withTargetData), withTarget)

        // 2. targetHostId == nil 时编码省略 "targetHostId" 键（向后兼容旧版 Peer）
        let legacyNil = AudioGlobalVolumeStepPacket(
            senderHostId: "mac-uuid",
            action: "down",
            deltaPct: 4,
            eventId: 1043
        )
        try amsExpectEqual(legacyNil.targetHostId, nil)
        let legacyNilData = try encoder.encode(legacyNil)
        let legacyNilObj = try JSONSerialization.jsonObject(with: legacyNilData) as? [String: Any]
        try amsExpectEqual(legacyNilObj?.keys.contains("targetHostId"), false, "nil targetHostId must omit JSON key")
        try amsExpectEqual(try decoder.decode(AudioGlobalVolumeStepPacket.self, from: legacyNilData), legacyNil)

        // 3. 解码旧版无 targetHostId 字段的 JSON 得到 nil
        let oldPeerJson = """
        {"senderHostId":"win-uuid","action":"mute","deltaPct":0,"eventId":77}
        """.data(using: .utf8)!
        let decodedOld = try decoder.decode(AudioGlobalVolumeStepPacket.self, from: oldPeerJson)
        try amsExpectEqual(decodedOld.senderHostId, "win-uuid")
        try amsExpectEqual(decodedOld.action, "mute")
        try amsExpectEqual(decodedOld.deltaPct, 0)
        try amsExpectEqual(decodedOld.eventId, 77)
        try amsExpectEqual(decodedOld.targetHostId, nil)

        // 4. targetHostId 为空串或全空白串时，解码与构造均归一化为 nil 且编码省略键
        let emptyTargetJson = """
        {"senderHostId":"win-uuid","action":"up","deltaPct":2,"eventId":78,"targetHostId":""}
        """.data(using: .utf8)!
        let decodedEmpty = try decoder.decode(AudioGlobalVolumeStepPacket.self, from: emptyTargetJson)
        try amsExpectEqual(decodedEmpty.targetHostId, nil)

        let whitespaceTargetJson = """
        {"senderHostId":"win-uuid","action":"up","deltaPct":2,"eventId":79,"targetHostId":"   \\t\\n  "}
        """.data(using: .utf8)!
        let decodedWhitespace = try decoder.decode(AudioGlobalVolumeStepPacket.self, from: whitespaceTargetJson)
        try amsExpectEqual(decodedWhitespace.targetHostId, nil)

        let constructedBlank = AudioGlobalVolumeStepPacket(
            senderHostId: "mac-uuid",
            action: "up",
            deltaPct: 2,
            eventId: 80,
            targetHostId: "   "
        )
        try amsExpectEqual(constructedBlank.targetHostId, nil)
        let blankObj = try JSONSerialization.jsonObject(with: try encoder.encode(constructedBlank)) as? [String: Any]
        try amsExpectEqual(blankObj?.keys.contains("targetHostId"), false)
    }

    check("M5-VolumeCursorHud: routedOutputs 定向筛选、PhysicalTopology 非活跃扬声器剔除与跨机单次步进") {
        let macId = "mac-host"
        let winId = "win-host"
        let onlineHosts: Set<String> = [macId, winId]

        let macAirpods = AudioEndpointDescriptor(
            hostId: macId,
            hostShortName: "MacBook",
            platformUid: "airpods",
            displayName: "AirPods Pro",
            isInput: false,
            kind: .headphones
        )
        let macSharedMonitor = AudioEndpointDescriptor(
            hostId: macId,
            hostShortName: "MacBook",
            platformUid: "dp-audio",
            displayName: "DisplayPort Audio",
            isInput: false,
            kind: .displaySpeaker,
            physicalDisplayKey: "mac-redmi"
        )
        let winSharedMonitor = AudioEndpointDescriptor(
            hostId: winId,
            hostShortName: "Windows",
            platformUid: "hdmi-audio",
            displayName: "HDMI Audio",
            isInput: false,
            kind: .displaySpeaker,
            physicalDisplayKey: "win-redmi"
        )
        let winSpeaker = AudioEndpointDescriptor(
            hostId: winId,
            hostShortName: "Windows",
            platformUid: "win-spk",
            displayName: "Realtek Speakers",
            isInput: false,
            kind: .builtInSpeaker
        )
        let suspendedHeadphone = AudioEndpointDescriptor(
            hostId: macId,
            hostShortName: "MacBook",
            platformUid: "bt-suspended",
            displayName: "Sony XM5",
            isInput: false,
            kind: .headphones,
            isOnline: true,
            isSuspendedByDisconnect: true
        )
        let catalog = [macAirpods, macSharedMonitor, winSharedMonitor, winSpeaker, suspendedHeadphone]

        // 共享显示器当前切到 Windows（mac 端口非活跃，win 端口活跃），物理名为 "Redmi G Pro 27U"
        let macEpKey = PhysicalTopologyConfig.endpointKey(hostId: macId, displayKey: "mac-redmi")
        let winEpKey = PhysicalTopologyConfig.endpointKey(hostId: winId, displayKey: "win-redmi")
        let sharedMonitor = ResolvedPhysicalMonitor(
            stableKey: "grp:redmi",
            groupId: "redmi",
            endpointKeys: [macEpKey, winEpKey],
            name: "Redmi G Pro 27U",
            pnp: "XMI",
            week: 1,
            year: 2025,
            mmW: 600,
            mmH: 340,
            pxW: 3840,
            pxH: 2160,
            portrait: false,
            builtin: false,
            merged: true,
            needsActiveChoice: false,
            suspectGroup: 0,
            suspectHint: "",
            ports: [
                ResolvedPhysicalPort(
                    portId: "p-mac",
                    monitorKey: "grp:redmi",
                    label: "DP 1",
                    kind: "dp",
                    host: 1,
                    hostId: macId,
                    endpointKey: macEpKey,
                    confirmed: true,
                    active: false,
                    detected: true,
                    canActivate: true
                ),
                ResolvedPhysicalPort(
                    portId: "p-win",
                    monitorKey: "grp:redmi",
                    label: "HDMI 1",
                    kind: "hdmi",
                    host: 0,
                    hostId: winId,
                    endpointKey: winEpKey,
                    confirmed: true,
                    active: true,
                    detected: true,
                    canActivate: true
                )
            ]
        )
        let topology = ResolvedPhysicalTopology(monitors: [sharedMonitor], hosts: [], suspectCount: 0)

        var state = DistributedAudioMixerState()
        state.hostSources[macId] = VolumeMuteState(volume: 100, muted: false)
        state.hostSources[winId] = VolumeMuteState(volume: 80, muted: false)
        state.outputDevices[macAirpods.globalId] = VolumeMuteState(volume: 40, preMuteVolume: 40, muted: false)
        state.outputDevices[macSharedMonitor.globalId] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: false)
        state.outputDevices[winSharedMonitor.globalId] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: false)
        state.outputDevices[winSpeaker.globalId] = VolumeMuteState(volume: 30, preMuteVolume: 30, muted: true)
        state.outputDevices[suspendedHeadphone.globalId] = VolumeMuteState(volume: 60, preMuteVolume: 60, muted: true)

        // Mac 路由到非活跃显示器 + 断连挂起耳机（均应被剔除）
        state.outputRoutes[macSharedMonitor.globalId] = [macId]
        state.outputRoutes[suspendedHeadphone.globalId] = [macId]
        // Windows 跨机路由到 Mac 的 AirPods + 活跃共享显示器 + 本机静音扬声器
        state.outputRoutes[macAirpods.globalId] = [winId]
        state.outputRoutes[winSharedMonitor.globalId] = [winId]
        state.outputRoutes[winSpeaker.globalId] = [winId]

        let macRouted = AudioMixerStateReducer.routedOutputs(
            forTargetHostId: macId,
            state: state,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            resolvedTopology: topology
        )
        try amsExpectEqual(macRouted.map(\.globalId), [], "inactive shared display & suspended headphone must be excluded")

        let winRouted = AudioMixerStateReducer.routedOutputs(
            forTargetHostId: winId,
            state: state,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            resolvedTopology: topology
        )
        // 按 referenceHostId = winId 排序：win builtInSpeaker(0) -> win displaySpeaker(2) -> mac headphones(1)
        try amsExpectEqual(
            winRouted.map(\.globalId),
            [winSpeaker.globalId, winSharedMonitor.globalId, macAirpods.globalId],
            "win routed outputs must include muted+unmuted active outputs in deterministic order"
        )
        try amsExpectEqual(winRouted[1].displayName, "Redmi G Pro 27U", "active shared display speaker must project M.name")

        // 给 Mac 也连一个独立外接音箱验证互不串扰
        let macDesk = AudioEndpointDescriptor(
            hostId: macId,
            hostShortName: "MacBook",
            platformUid: "desk-dac",
            displayName: "Studio DAC",
            isInput: false,
            kind: .externalSpeaker
        )
        let fullCatalog = catalog + [macDesk]
        state.outputDevices[macDesk.globalId] = VolumeMuteState(volume: 70, preMuteVolume: 70, muted: false)
        state.outputRoutes[macDesk.globalId] = [macId]

        // 发起端（Mac）与接收端（Win）各持有独立 state 副本，按 targetHostId = winId 步进 +6：
        // 仅步进 Windows 的未静音路由输出（winSharedMonitor + 跨机 macAirpods），Mac 独享 macDesk 与单独静音 winSpeaker 不变，且精准步进 1 次（绝不翻倍）
        var peerState = state
        var macSavedByHost: [String: [String]] = [:]
        var macLegacySaved: [String] = []
        var winSavedByHost: [String: [String]] = [:]
        var winLegacySaved: [String] = []

        let senderRes = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .up,
            deltaPct: 6,
            targetHostId: winId,
            catalog: fullCatalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            resolvedTopology: topology,
            lastActiveOutputSetByHost: &macSavedByHost,
            legacyLastActiveOutputSet: &macLegacySaved,
            nowStamp: .init(lamportSeq: 1, writerHostId: macId)
        )
        let receiverRes = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &peerState,
            action: .up,
            deltaPct: 6,
            targetHostId: winId,
            catalog: fullCatalog,
            onlineHostIds: onlineHosts,
            localHostId: winId,
            resolvedTopology: topology,
            lastActiveOutputSetByHost: &winSavedByHost,
            legacyLastActiveOutputSet: &winLegacySaved,
            nowStamp: .init(lamportSeq: 1, writerHostId: winId)
        )

        try amsExpectEqual(senderRes.updatedOutputIds, [winSharedMonitor.globalId, macAirpods.globalId])
        try amsExpectEqual(receiverRes.updatedOutputIds, senderRes.updatedOutputIds)
        try amsExpectEqual(state.outputDevices[macAirpods.globalId]?.volume, 46, "cross-host AirPods must step exactly once (+6)")
        try amsExpectEqual(peerState.outputDevices[macAirpods.globalId]?.volume, 46)
        try amsExpectEqual(state.outputDevices[winSharedMonitor.globalId]?.volume, 56)
        try amsExpectEqual(peerState.outputDevices[winSharedMonitor.globalId]?.volume, 56)
        try amsExpectEqual(state.outputDevices[macDesk.globalId]?.volume, 70, "other host exclusive output must remain untouched")
        try amsExpectEqual(state.outputDevices[winSpeaker.globalId]?.muted, true, "individually muted branch must NOT be woken")
        try amsExpectEqual(state.outputDevices[macSharedMonitor.globalId]?.volume, 50, "inactive shared display must remain untouched")
        try amsExpectEqual(state.outputDevices[suspendedHeadphone.globalId]?.muted, true, "suspended headphone must remain muted")
    }

    check("M5-VolumeCursorHud: 全静音按音量+自动解静音、音量-/静音语义与按主机隔离快照") {
        let macId = "mac-host"
        let winId = "win-host"
        let onlineHosts: Set<String> = [macId, winId]

        let macOut1 = AudioEndpointDescriptor(hostId: macId, hostShortName: "MacBook", platformUid: "o1", displayName: "AirPods Pro", isInput: false, kind: .headphones)
        let macOut2 = AudioEndpointDescriptor(hostId: macId, hostShortName: "MacBook", platformUid: "o2", displayName: "Desk DAC", isInput: false, kind: .externalSpeaker)
        let winOut = AudioEndpointDescriptor(hostId: winId, hostShortName: "Windows", platformUid: "w1", displayName: "Win Speaker", isInput: false, kind: .builtInSpeaker)
        let catalog = [macOut1, macOut2, winOut]

        var state = DistributedAudioMixerState()
        state.outputDevices[macOut1.globalId] = VolumeMuteState(volume: 50, preMuteVolume: 50, muted: true)
        state.outputDevices[macOut2.globalId] = VolumeMuteState(volume: 0, preMuteVolume: 30, muted: true)
        state.outputDevices[winOut.globalId] = VolumeMuteState(volume: 40, preMuteVolume: 40, muted: false)
        state.outputRoutes[macOut1.globalId] = [macId]
        state.outputRoutes[macOut2.globalId] = [macId]
        state.outputRoutes[winOut.globalId] = [winId]

        var savedByHost: [String: [String]] = [:]
        var legacySaved: [String] = []

        // 1. 全静音状态下按 down：保持全静音不变
        let downMuted = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .down,
            deltaPct: 6,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 1, writerHostId: macId)
        )
        try amsExpectEqual(downMuted.updatedOutputIds, [])
        try amsExpectEqual(downMuted.allMuted, true)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.volume, 50)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.muted, true)

        // 2. 全静音状态下按 up (+6)：
        //    50% 静音 -> 解静音并步进至 56%；0% 静音 -> 解静音并步进至 6%（>= 1% 必有声且不炸音）
        let wakeUp = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .up,
            deltaPct: 6,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 2, writerHostId: macId)
        )
        try amsExpectEqual(wakeUp.allMuted, false)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.muted, false)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.volume, 56)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.preMuteVolume, 56)
        try amsExpectEqual(state.outputDevices[macOut2.globalId]?.muted, false)
        try amsExpectEqual(state.outputDevices[macOut2.globalId]?.volume, 6)
        try amsExpectEqual(state.outputDevices[macOut2.globalId]?.preMuteVolume, 6)
        try amsExpectEqual(state.outputDevices[winOut.globalId]?.volume, 40, "win output must stay untouched")

        // 3. 单独静音 macOut2，仅留 macOut1 未静音；对 Mac 按 mute 仅记录 [macOut1]，再对 Win 按 mute 互不污染
        state.outputDevices[macOut2.globalId]?.muted = true
        let macMute = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 3, writerHostId: macId)
        )
        try amsExpectEqual(macMute.lastActiveOutputSet, [macOut1.globalId])
        try amsExpectEqual(savedByHost[macId], [macOut1.globalId])

        let winMute = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            targetHostId: winId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 4, writerHostId: macId)
        )
        try amsExpectEqual(winMute.lastActiveOutputSet, [winOut.globalId])
        try amsExpectEqual(savedByHost[macId], [macOut1.globalId], "muting win must NOT overwrite mac lastActiveOutputSet")
        try amsExpectEqual(savedByHost[winId], [winOut.globalId])

        // 4. 全静音 Mac 按 up (+4) 仅恢复 savedSet [macOut1]（56 -> 60），不误唤醒 macOut2
        let macWakeSaved = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .up,
            deltaPct: 4,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 5, writerHostId: macId)
        )
        try amsExpectEqual(macWakeSaved.updatedOutputIds, [macOut1.globalId])
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.volume, 60)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.muted, false)
        try amsExpectEqual(state.outputDevices[macOut2.globalId]?.muted, true)

        // 5. down 降到 0% 自动保存 preMuteVolume 与更新 savedSet，随后按 mute 恢复 preMuteVolume
        state.outputDevices[macOut1.globalId] = VolumeMuteState(volume: 4, preMuteVolume: 4, muted: false)
        let downZero = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .down,
            deltaPct: 6,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 6, writerHostId: macId)
        )
        try amsExpectEqual(downZero.allMuted, true)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.volume, 0)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.preMuteVolume, 4)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.muted, true)
        try amsExpectEqual(savedByHost[macId], [macOut1.globalId])

        let unmuteRestore = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &state,
            action: .mute,
            deltaPct: 0,
            targetHostId: macId,
            catalog: catalog,
            onlineHostIds: onlineHosts,
            localHostId: macId,
            lastActiveOutputSetByHost: &savedByHost,
            legacyLastActiveOutputSet: &legacySaved,
            nowStamp: .init(lamportSeq: 7, writerHostId: macId)
        )
        try amsExpectEqual(unmuteRestore.allMuted, false)
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.volume, 4, "mute toggle must restore preMuteVolume")
        try amsExpectEqual(state.outputDevices[macOut1.globalId]?.muted, false)
    }

    check("M5-VolumeCursorHud: AudioVolumeHudFormatter 全矩阵、短名归一化、滑块目标选择与 33ms 节流器") {
        // 1. 电脑短名派生与零 Emoji 校验
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "  Moker's MacBook Pro.local  ", isMac: true), "MacBook")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Office Mac Studio.LOCAL", isMac: true), "Mac Studio")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Office-Mac-Studio.local", isMac: true), "Mac Studio")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Dev Mac mini.lan", isMac: true), "Mac mini")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Mokers-Mac-mini.local", isMac: true), "Mac mini")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Studio iMac Pro.local", isMac: true), "iMac")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Render Mac Pro", isMac: true), "Mac Pro")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "Rack-Mac-Pro.lan", isMac: true), "Mac Pro")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "WORKSTATION-01.lan", isMac: false), "WORKSTATION")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "DESKTOP-123456.LOCAL", isMac: false), "DESKTOP-1234")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "   .local ", isMac: true), "Mac")
        try amsExpectEqual(AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "   ", isMac: false), "Windows")
        let cleanedEmoji = AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "\u{1F525}GamingPC\u{1F34E}.local", isMac: false)
        try amsExpectEqual(cleanedEmoji, "GamingPC")
        try amsExpect(!cleanedEmoji.unicodeScalars.contains(where: { $0.properties.isEmojiPresentation }), "HUD host short name must contain zero Emoji")
        // 1b. 输出设备名 Emoji 剥离与空串兜底，以及极低非静音级联音量（20% * 2% = 0.4% -> 0% 且 muted == false）双端对称校验
        var lowState = DistributedAudioMixerState()
        lowState.hostSources["mac"] = VolumeMuteState(volume: 20, muted: false)
        let emojiOut = AudioEndpointDescriptor(hostId: "mac", hostShortName: "Mac", platformUid: "e1", displayName: "\u{1F3A7}   ", isInput: false, kind: .headphones)
        lowState.outputDevices[emojiOut.globalId] = VolumeMuteState(volume: 2, muted: false)
        let lowHud = AudioVolumeHudFormatter.format(
            targetHostId: "mac",
            hostShortName: "Mac mini",
            routedOutputs: [emojiOut],
            state: lowState
        )
        try amsExpectEqual(lowHud.label, "Mac mini · 音频输出")
        try amsExpectEqual(lowHud.value, 0)
        try amsExpect(!lowHud.muted, "Unmuted ultra-low cascade gain must report muted=false (parity with Windows)")

        // 2. 级联有效百分比整数四舍五入公式
        let macId = "mac"
        let winId = "win"
        let o1 = AudioEndpointDescriptor(hostId: macId, hostShortName: "MacBook", platformUid: "airpods", displayName: "AirPods Pro", isInput: false, kind: .headphones)
        let o2 = AudioEndpointDescriptor(hostId: macId, hostShortName: "MacBook", platformUid: "monitor", displayName: "Redmi G Pro 27U", isInput: false, kind: .displaySpeaker)
        let o3 = AudioEndpointDescriptor(hostId: winId, hostShortName: "Windows", platformUid: "spk", displayName: "Win Speaker", isInput: false, kind: .builtInSpeaker)

        var state = DistributedAudioMixerState()
        state.hostSources[macId] = VolumeMuteState(volume: 80, muted: false)
        state.hostSources[winId] = VolumeMuteState(volume: 75, muted: false)
        state.outputDevices[o1.globalId] = VolumeMuteState(volume: 60, muted: false)
        state.outputDevices[o2.globalId] = VolumeMuteState(volume: 50, muted: false)
        state.outputDevices[o3.globalId] = VolumeMuteState(volume: 50, muted: false)

        // 80% * 60% = 48%; 75% * 50% = 37.5% -> 38%
        try amsExpectEqual(AudioVolumeHudFormatter.effectivePercent(state: state, hostId: macId, outputGlobalId: o1.globalId), 48)
        try amsExpectEqual(AudioVolumeHudFormatter.effectivePercent(state: state, hostId: winId, outputGlobalId: o3.globalId), 38)

        // 3. 三态格式化：0 路未连接 / 1 路正常与静音 / 多路主输出优先级与可闻均值与全静音
        let emptyHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [],
            state: state
        )
        try amsExpectEqual(emptyHud, AudioVolumeHudPresentation(label: "MacBook · 未连接输出", value: 0, muted: true))

        let singleHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [o1],
            state: state
        )
        try amsExpectEqual(singleHud, AudioVolumeHudPresentation(label: "MacBook · AirPods Pro", value: 48, muted: false))

        var mutedSingleState = state
        mutedSingleState.outputDevices[o1.globalId]?.muted = true
        let singleMutedHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [o1],
            state: mutedSingleState
        )
        try amsExpectEqual(singleMutedHud, AudioVolumeHudPresentation(label: "MacBook · AirPods Pro", value: 0, muted: true))

        // 多路（o1=48%, o2=80%*50%=40%）-> avg = (48+40+1)/2 = 44%; focused=o2 优先为主标题
        let multiFocusedHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [o1, o2],
            state: state,
            focusedOutputId: o2.globalId
        )
        try amsExpectEqual(multiFocusedHud, AudioVolumeHudPresentation(label: "MacBook · Redmi G Pro 27U +1", value: 44, muted: false))

        // 多路中仅 o2 静音、focused 仍指向 o2 -> 跳过静音支路选 liveOutputs[0] (o1)，均值不被静音支路稀释 (48%)
        var partialMutedState = state
        partialMutedState.outputDevices[o2.globalId]?.muted = true
        let multiPartialHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [o1, o2],
            state: partialMutedState,
            focusedOutputId: o2.globalId
        )
        try amsExpectEqual(multiPartialHud, AudioVolumeHudPresentation(label: "MacBook · AirPods Pro +1", value: 48, muted: false))

        // 多路全静音 -> focused 在 routed 中优先为主标题，value = 0, muted = true
        var allMutedState = state
        allMutedState.outputDevices[o1.globalId]?.muted = true
        allMutedState.outputDevices[o2.globalId]?.muted = true
        let multiAllMutedHud = AudioVolumeHudFormatter.format(
            targetHostId: macId,
            hostShortName: "MacBook",
            routedOutputs: [o1, o2],
            state: allMutedState,
            focusedOutputId: o2.globalId
        )
        try amsExpectEqual(multiAllMutedHud, AudioVolumeHudPresentation(label: "MacBook · Redmi G Pro 27U +1", value: 0, muted: true))

        // 4. 滑块目标主机选择纯函数与未连线输出直显
        state.outputRoutes[o1.globalId] = [winId]              // 仅路由对端
        state.outputRoutes[o2.globalId] = [macId, winId]       // 多路由含本机
        state.outputRoutes[o3.globalId] = []                   // 未连线输出
        let online: Set<String> = [macId, winId]

        try amsExpectEqual(
            AudioVolumeHudFormatter.resolveSliderHudTarget(control: .host(hostId: winId), state: state, onlineHostIds: online, localHostId: macId),
            .routedHost(hostId: winId, focusedOutputId: nil)
        )
        try amsExpectEqual(
            AudioVolumeHudFormatter.resolveSliderHudTarget(control: .collapsedMaster, state: state, onlineHostIds: online, localHostId: macId),
            .routedHost(hostId: macId, focusedOutputId: nil)
        )
        try amsExpectEqual(
            AudioVolumeHudFormatter.resolveSliderHudTarget(control: .output(outputGlobalId: o1.globalId), state: state, onlineHostIds: online, localHostId: macId),
            .routedHost(hostId: winId, focusedOutputId: o1.globalId)
        )
        try amsExpectEqual(
            AudioVolumeHudFormatter.resolveSliderHudTarget(control: .output(outputGlobalId: o2.globalId), state: state, onlineHostIds: online, localHostId: macId),
            .routedHost(hostId: macId, focusedOutputId: o2.globalId),
            "multi-routed output must prefer localHostId"
        )
        try amsExpectEqual(
            AudioVolumeHudFormatter.resolveSliderHudTarget(control: .output(outputGlobalId: o3.globalId), state: state, onlineHostIds: online, localHostId: macId),
            .directUnroutedOutput(outputGlobalId: o3.globalId)
        )
        let directHud = AudioVolumeHudFormatter.formatDirectUnroutedOutput(output: o3, state: state)
        try amsExpectEqual(directHud, AudioVolumeHudPresentation(label: "Windows · Win Speaker", value: 50, muted: false))
        try amsExpect(!directHud.label.contains("未连接输出"), "unrouted output slider must display device state directly")

        // 5. AudioHudPresentThrottle 33ms 节流、尾沿补刷、0.8s 语义去重与边沿穿透
        var throttle = AudioHudPresentThrottle()
        let p50 = AudioHudPresentPayload(label: "MacBook · AirPods Pro", value: 50, muted: false, targetDisplayId: 1)
        let p52 = AudioHudPresentPayload(label: "MacBook · AirPods Pro", value: 52, muted: false, targetDisplayId: 1)
        let p55 = AudioHudPresentPayload(label: "MacBook · AirPods Pro", value: 55, muted: false, targetDisplayId: 1)
        let p100 = AudioHudPresentPayload(label: "MacBook · AirPods Pro", value: 100, muted: false, targetDisplayId: 1)
        let pMuted = AudioHudPresentPayload(label: "MacBook · AirPods Pro", value: 0, muted: true, targetDisplayId: 1)

        // 首帧立即展示
        try amsExpectEqual(throttle.evaluate(p50, nowUptime: 10.000), .presentNow(p50))
        // 0.8s 内相同载荷非强制跳过
        try amsExpectEqual(throttle.evaluate(p50, nowUptime: 10.100, force: false), .skip)
        // 相同载荷强制穿透（如快捷键）
        try amsExpectEqual(throttle.evaluate(p50, nowUptime: 10.120, force: true), .presentNow(p50))
        // 33ms 窗内连续拖动合并为尾沿补刷
        let d1 = throttle.evaluate(p52, nowUptime: 10.130, force: false)
        if case .deferTrailing(let delay) = d1 {
            try amsExpect(delay > 0 && delay <= 0.033, "defer delay should be within 33ms window")
        } else {
            try amsExpect(false, "expected deferTrailing for rapid slider tick, got \(d1)")
        }
        let d2 = throttle.evaluate(p55, nowUptime: 10.140, force: false)
        if case .deferTrailing = d2 {} else {
            try amsExpect(false, "expected deferTrailing for second rapid tick, got \(d2)")
        }
        // 尾沿补刷返回最新载荷 p55
        try amsExpectEqual(throttle.flushTrailing(nowUptime: 10.155), p55)
        try amsExpectEqual(throttle.flushTrailing(nowUptime: 10.160), nil)
        // 33ms 窗内触达 100% 极值边沿 0ms 立即穿透
        try amsExpectEqual(throttle.evaluate(p100, nowUptime: 10.165, force: false), .presentNow(p100))
        // 33ms 窗内 muted 变化边沿 0ms 立即穿透
        try amsExpectEqual(throttle.evaluate(pMuted, nowUptime: 10.170, force: false), .presentNow(pMuted))
        // 超过 0.8s 后相同载荷允许再次展示
        try amsExpectEqual(throttle.evaluate(pMuted, nowUptime: 11.000, force: false), .presentNow(pMuted))
    }

    check("M5-VolumeCursorHud: 跨机落屏门控与光标归属主机解析纯函数单测") {
        let localId = "mac-uuid"
        let peerId = "win-uuid"

        // 1. 光标归属目标主机解析
        try amsExpectEqual(
            AudioVolumeHudDisplayGate.resolveVolumeKeyTargetHostId(
                isPooledRemoteFocus: true,
                peerConnected: true,
                connectedPeerHostId: peerId,
                localHostId: localId
            ),
            peerId
        )
        try amsExpectEqual(
            AudioVolumeHudDisplayGate.resolveVolumeKeyTargetHostId(
                isPooledRemoteFocus: false,
                peerConnected: true,
                connectedPeerHostId: peerId,
                localHostId: localId
            ),
            localId
        )
        try amsExpectEqual(
            AudioVolumeHudDisplayGate.resolveVolumeKeyTargetHostId(
                isPooledRemoteFocus: true,
                peerConnected: false,
                connectedPeerHostId: peerId,
                localHostId: localId
            ),
            localId,
            "disconnected peer must safely degrade to localHostId"
        )
        try amsExpectEqual(
            AudioVolumeHudDisplayGate.resolveVolumeKeyTargetHostId(
                isPooledRemoteFocus: true,
                peerConnected: true,
                connectedPeerHostId: "   ",
                localHostId: "",
                fallbackLocalHostId: localId
            ),
            localId
        )

        // 2. 发起端落屏门控：仅 targetHostId == localHostId 弹本机 HUD，指向对端绝不弹本机 HUD
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnSender(targetHostId: localId, localHostId: localId), true)
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnSender(targetHostId: peerId, localHostId: localId), false)
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnSender(targetHostId: nil, localHostId: localId), true)

        // 3. 接收端落屏门控：仅收到 targetHostId == localHostId 弹接收端 HUD；对端自身目标或旧版 nil/空串绝不弹跨屏 HUD
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnReceiver(packetTargetHostId: localId, localHostId: localId), true)
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnReceiver(packetTargetHostId: peerId, localHostId: localId), false)
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnReceiver(packetTargetHostId: nil, localHostId: localId), false)
        try amsExpectEqual(AudioVolumeHudDisplayGate.shouldPresentHudOnReceiver(packetTargetHostId: "  ", localHostId: localId), false)
    }

    check("RC-1C: testPureAecSubscriptionAndSoloCrossHostNeverActivateFakeSyncGroup") {
        let macOut = AudioEndpointDescriptor(
            hostId: "mac",
            hostShortName: "Mac",
            platformUid: "spk",
            displayName: "Mac Speakers",
            isInput: false,
            kind: .builtInSpeaker
        )
        let winOut = AudioEndpointDescriptor(
            hostId: "win",
            hostShortName: "Win",
            platformUid: "realtek",
            displayName: "Realtek Speakers",
            isInput: false,
            kind: .externalSpeaker
        )
        var state = DistributedAudioMixerState()
        state.hostSources["mac"] = VolumeMuteState(volume: 100, muted: false)
        state.hostSources["win"] = VolumeMuteState(volume: 100, muted: false)
        state.outputDevices[macOut.globalId] = VolumeMuteState(volume: 80, muted: false)
        state.outputDevices[winOut.globalId] = VolumeMuteState(volume: 60, muted: false)

        // 1. 纯 AEC3 参考订阅（Mac 仅播本机、Win 仅播本机，hasRemoteSubscription == false）绝不激活伪 SyncGroup
        state.outputRoutes[macOut.globalId] = ["mac"]
        state.outputRoutes[winOut.globalId] = ["win"]
        let pureAecEval = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: false,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 25_000
        )
        try amsExpectEqual(pureAecEval.maxOutputsPerSource, 1)
        try amsExpectEqual(pureAecEval.hasRemoteInSyncGroup, false)
        try amsExpectEqual(pureAecEval.maxRemoteBudgetUs, 0)

        // 2. 单路跨机 Solo（Mac 本地无输出，仅 Windows 一台扬声器播放 Mac 音源 -> maxOutputsPerSource == 1）绝不激活伪 SyncGroup
        state.outputRoutes[macOut.globalId] = []
        state.outputRoutes[winOut.globalId] = ["mac"]
        let soloCrossHostEval = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: false,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 25_000
        )
        try amsExpectEqual(soloCrossHostEval.maxOutputsPerSource, 1)
        try amsExpectEqual(soloCrossHostEval.hasRemoteInSyncGroup, false)
        try amsExpectEqual(soloCrossHostEval.maxRemoteBudgetUs, 0)

        // 3. 冷握手尚未同步对端目录、对端带真实非零硬件延迟订阅但 Mac 本地 0 输出 -> 仍为单输出 Solo（budget == 0）
        let uncatalogedSoloRemote = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: true,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 25_000
        )
        try amsExpectEqual(uncatalogedSoloRemote.maxOutputsPerSource, 1)
        try amsExpectEqual(uncatalogedSoloRemote.hasRemoteInSyncGroup, false)
        try amsExpectEqual(uncatalogedSoloRemote.maxRemoteBudgetUs, 0)

        // 4. 冷握手尚未同步对端目录、对端带真实非零硬件延迟订阅且 Mac 本地已有 1 输出播 Mac -> 凑齐 2 输出，给 >= 55ms 预算
        state.outputRoutes[macOut.globalId] = ["mac"]
        let uncatalogedMultiRemote = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: true,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 25_000
        )
        try amsExpectEqual(uncatalogedMultiRemote.maxOutputsPerSource, 2)
        try amsExpectEqual(uncatalogedMultiRemote.hasRemoteInSyncGroup, true)
        try amsExpect(uncatalogedMultiRemote.maxRemoteBudgetUs >= 55_000, "expected >= 55_000 us, got \(uncatalogedMultiRemote.maxRemoteBudgetUs)")

        // 5. 完整目录双端同步（Mac + Win 同播 Mac）-> maxOutputsPerSource == 2 && budget >= 55_000
        state.outputRoutes[winOut.globalId] = ["mac"]
        let realMultiSync = AudioSyncGroupPolicy.evaluate(
            state: state,
            activeOutputs: [macOut, winOut],
            onlineHostIds: ["mac", "win"],
            localHostId: "mac",
            hasRemoteSubscription: false,
            isWifi: false,
            peerMaxActiveHwLatencyUs: 25_000
        )
        try amsExpectEqual(realMultiSync.maxOutputsPerSource, 2)
        try amsExpectEqual(realMultiSync.hasRemoteInSyncGroup, true)
        try amsExpect(realMultiSync.maxRemoteBudgetUs >= 55_000, "expected >= 55_000 us, got \(realMultiSync.maxRemoteBudgetUs)")
    }

    check("RC-2A: testPersonalHeadphoneReconnectAndEmptyActiveOutputsDirectBypass") {
        let localId = "mac"
        let speaker = AudioEndpointDescriptor(
            hostId: localId,
            hostShortName: "Mac",
            platformUid: "BuiltInSpeaker",
            displayName: "MacBook Pro Speakers",
            isInput: false,
            kind: .builtInSpeaker
        )
        let airpods = AudioEndpointDescriptor(
            hostId: localId,
            hostShortName: "Mac",
            platformUid: "AirPods-Pro-2",
            displayName: "AirPods Pro",
            isInput: false,
            kind: .headphones
        )
        var catalog = [speaker, airpods]
        var state = DistributedAudioMixerState()
        state.outputDevices[speaker.globalId] = VolumeMuteState(volume: 45, preMuteVolume: 45, muted: true, stamp: EntityVersionStamp(lamportSeq: 1, writerHostId: localId))
        state.outputDevices[airpods.globalId] = VolumeMuteState(volume: 64, preMuteVolume: 64, muted: false, stamp: EntityVersionStamp(lamportSeq: 2, writerHostId: localId))
        state.outputRoutes[speaker.globalId] = [localId, "mpc"]
        state.outputRoutes[airpods.globalId] = [localId, "mpc"]

        // 1. AirPods 断连：防社死强制置 muted=true & isSuspendedByDisconnect=true，内置扬声器保持静音
        let discStamp = EntityVersionStamp(lamportSeq: 10, writerHostId: localId)
        let discRes = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &state,
            catalog: &catalog,
            globalId: airpods.globalId,
            localHostId: localId,
            nowStamp: discStamp,
            onlineHostIds: [localId, "mpc"]
        )
        try amsExpectEqual(discRes.wasPersonalHeadphone, true)
        try amsExpectEqual(discRes.suspendedByDisconnect, true)
        try amsExpectEqual(state.outputDevices[airpods.globalId]?.muted, true)
        try amsExpectEqual(state.outputDevices[airpods.globalId]?.preMuteVolume, 64)
        try amsExpectEqual(state.outputDevices[speaker.globalId]?.muted, true)

        // 2. 断连期间无活跃本地输出，即使已静音默认扬声器保留历史双机路由 ["mac", "mpc"] 且本机源音量非 100%，仍须允许回退 DirectHardwareBypass
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: speaker.globalId,
                localHostSourceVolume: 80,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: true,
                hasTransientDegradedOutputs: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId, "mpc"],
                shouldActivateAec3: false,
                defaultOutputGainMode: .pureSoftwareDigital,
                defaultOutputVolume: 50
            ),
            true,
            "Empty active local outputs with HW-mutable default must fall back to DirectHardwareBypass even with stale multi-host routes"
        )
        // 若存在瞬态降级或默认设备不支持硬件静音，仍必须拒绝 DirectHardwareBypass 防漏音
        try amsExpectEqual(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: speaker.globalId,
                localHostSourceVolume: 80,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: false,
                hasTransientDegradedOutputs: false,
                localHostId: localId,
                defaultOutputEffectiveRoutedHosts: [localId, "mpc"],
                shouldActivateAec3: false
            ),
            false
        )

        // 3. AirPods 物理重连上线（OS 底层非静音 58%）：恢复 AirPods 非静音状态、Lamport 戳严格递增，且绝不自动解静音内置扬声器
        let reconnectStamp = EntityVersionStamp(lamportSeq: 11, writerHostId: localId)
        let restored = AudioMixerStateReducer.handlePersonalHeadphoneReconnected(
            state: &state,
            globalId: airpods.globalId,
            hardwareVolumePercent: 58,
            hardwareIsMuted: false,
            supportsHardwareVolume: true,
            nowStamp: reconnectStamp
        )
        try amsExpectEqual(restored.muted, false)
        try amsExpectEqual(restored.volume, 58)
        try amsExpectEqual(restored.preMuteVolume, 58)
        try amsExpect(restored.stamp.lamportSeq > discStamp.lamportSeq, "Reconnect stamp must advance strictly past disconnect stamp")
        try amsExpectEqual(state.outputDevices[airpods.globalId], restored)
        try amsExpectEqual(state.outputDevices[speaker.globalId]?.muted, true, "Built-in speaker MUST remain muted after headphone reconnect")

        // 4. 若重连设备不支持硬件音量（或硬件读回 0），回退至断连前 preMuteVolume
        let fallbackStamp = EntityVersionStamp(lamportSeq: 12, writerHostId: localId)
        let restoredFallback = AudioMixerStateReducer.handlePersonalHeadphoneReconnected(
            state: &state,
            globalId: airpods.globalId,
            hardwareVolumePercent: 0,
            hardwareIsMuted: false,
            supportsHardwareVolume: false,
            nowStamp: fallbackStamp
        )
        try amsExpectEqual(restoredFallback.volume, 58)
        try amsExpectEqual(restoredFallback.muted, false)
    }

    check("RC-2B: testCollapsedMasterSummaryPrioritizesUnmutedRoutedOutputs") {
        let macSpkMuted = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "mac::spk",
            displayName: "MacBook Pro Speakers",
            volume: 50,
            muted: true,
            isOnline: true,
            hasEffectiveRoutes: true,
            isDefaultSystemOutput: true,
            isLocal: true
        )
        let winRealtekLive = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "win::realtek",
            displayName: "扬声器 (Realtek)",
            volume: 33,
            muted: false,
            isOnline: true,
            hasEffectiveRoutes: true,
            isLocal: false
        )
        let winHdmiLive = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "win::hdmi",
            displayName: "Mi Monitor HDMI",
            volume: 67,
            muted: false,
            isOnline: true,
            hasEffectiveRoutes: true,
            isLocal: false
        )
        let suspendedAirPods = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "mac::airpods",
            displayName: "AirPods Pro",
            volume: 80,
            muted: false,
            isOnline: true,
            isSuspendedByDisconnect: true,
            hasEffectiveRoutes: true,
            isLocal: true
        )

        // 1. 1 台未静音（33%）+ 1 台已静音（50%）已路由在线输出 + 1 台断连挂起耳机 -> 必显单台未静音设备名，绝不显 "2 台输出联动"
        let singleLive = AudioCollapsedMasterVolumeMath.summarizeTarget(
            outputs: [macSpkMuted, winRealtekLive, suspendedAirPods]
        )
        try amsExpectEqual(singleLive.title, "扬声器 (Realtek)")
        try amsExpectEqual(singleLive.volume, 33)
        try amsExpectEqual(singleLive.muted, false)
        try amsExpectEqual(singleLive.targetIds, ["win::realtek"])
        try amsExpectEqual(singleLive.hasActiveOutputs, true)

        // 2. 2 台未静音（33%, 67%）+ 1 台已静音（50%）-> 仅聚合 2 台未静音输出，标题 "2 台输出联动"，均值 50
        let dualLive = AudioCollapsedMasterVolumeMath.summarizeTarget(
            outputs: [macSpkMuted, winRealtekLive, winHdmiLive]
        )
        try amsExpectEqual(dualLive.title, "2 台输出联动")
        try amsExpectEqual(dualLive.volume, 50)
        try amsExpectEqual(dualLive.muted, false)
        try amsExpectEqual(dualLive.targetIds, ["win::realtek", "win::hdmi"])
        try amsExpectEqual(dualLive.hasActiveOutputs, true)

        // 3. 全部已路由在线输出均静音（2 台）-> 退化展示全部已路由静音集合
        let winRealtekMuted = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "win::realtek",
            displayName: "扬声器 (Realtek)",
            volume: 30,
            muted: true,
            isOnline: true,
            hasEffectiveRoutes: true
        )
        let allMutedTwo = AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: [macSpkMuted, winRealtekMuted])
        try amsExpectEqual(allMutedTwo.title, "2 台输出联动")
        try amsExpectEqual(allMutedTwo.volume, 40)
        try amsExpectEqual(allMutedTwo.muted, true)
        try amsExpectEqual(allMutedTwo.targetIds, ["mac::spk", "win::realtek"])

        // 4. 全部已路由在线输出均静音（仅 1 台）-> 显示单设备名 + muted=true
        let allMutedOne = AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: [macSpkMuted])
        try amsExpectEqual(allMutedOne.title, "MacBook Pro Speakers")
        try amsExpectEqual(allMutedOne.volume, 50)
        try amsExpectEqual(allMutedOne.muted, true)
        try amsExpectEqual(allMutedOne.targetIds, ["mac::spk"])

        // 5. 无任何已路由在线输出 -> 严格按 focused -> default -> local -> firstOnline -> "音频输出" 回退
        let unroutedFocused = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "win::focused",
            displayName: "Focused Monitor",
            volume: 72,
            muted: false,
            isOnline: true,
            hasEffectiveRoutes: false,
            isFocused: true
        )
        let unroutedDefault = AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
            globalId: "mac::def",
            displayName: "Default Speaker",
            volume: 45,
            muted: true,
            isOnline: true,
            hasEffectiveRoutes: false,
            isDefaultSystemOutput: true,
            isLocal: true
        )
        let fbFocused = AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: [unroutedDefault, unroutedFocused])
        try amsExpectEqual(fbFocused.title, "Focused Monitor")
        try amsExpectEqual(fbFocused.volume, 72)
        try amsExpectEqual(fbFocused.muted, false)
        try amsExpectEqual(fbFocused.hasActiveOutputs, false)

        let fbDefault = AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: [unroutedDefault])
        try amsExpectEqual(fbDefault.title, "Default Speaker")
        try amsExpectEqual(fbDefault.volume, 45)
        try amsExpectEqual(fbDefault.muted, true)

        let fbEmpty = AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: [suspendedAirPods])
        try amsExpectEqual(fbEmpty.title, "音频输出")
        try amsExpectEqual(fbEmpty.volume, 0)
        try amsExpectEqual(fbEmpty.muted, true)
        try amsExpectEqual(fbEmpty.targetIds, [])
    }

    check("P1b-3: testMicLevelUiThrottleVisibilityGating") {
        var throttle = AudioMicLevelUiThrottle()

        // 1. UI 不可见时无论电平剧烈波动还是归零，一律返回 false 且不推进 lastUiPermille
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 0, isUiVisible: false), false)
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 500, isUiVisible: false), false)
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 800, isUiVisible: false), false)
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 0, isUiVisible: false), false)
        try amsExpectEqual(throttle.lastUiPermille, 0)

        // 2. 切回可见且与上次已通知值 (0) 不同 -> 立即通知并记录基线 500
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 500, isUiVisible: true), true)
        try amsExpectEqual(throttle.lastUiPermille, 500)

        // 3. 可见态沿用 >= 8‰ 与归零边沿节流
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 507, isUiVisible: true), false)
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 508, isUiVisible: true), true)
        try amsExpectEqual(throttle.lastUiPermille, 508)

        // 4. 再次隐藏时即使掉回 0 也不发通知，且保留 lastUiPermille=508；恢复可见时立即补发归零边沿
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 0, isUiVisible: false), false)
        try amsExpectEqual(throttle.lastUiPermille, 508)
        try amsExpectEqual(throttle.shouldNotifyUi(currentPermille: 0, isUiVisible: true), true)
        try amsExpectEqual(throttle.lastUiPermille, 0)
    }

    if failed > 0 {
        fputs("❌ AudioMixerStateAndGainTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 AudioMixerStateAndGainTests 单元测试通过")
}
