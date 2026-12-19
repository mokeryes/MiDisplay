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

        // Switch to micB whose volume was 0 => auto bounce-back to 70% and unmuted
        let res2 = AudioMixerStateReducer.selectActiveMic(
            state: &state,
            globalId: micB,
            nowStamp: .init(lamportSeq: 3, writerHostId: "mac")
        )
        try amsExpectEqual(res2.applied, true)
        try amsExpectEqual(res2.previousMicGlobalId, micA)
        try amsExpectEqual(res2.micRevealed, true)
        try amsExpectEqual(res2.restoredDefaultVolume, true)
        try amsExpectEqual(state.activeMicGlobalId, micB)
        try amsExpectEqual(state.micStates[micB]?.volume, 70)
        try amsExpectEqual(state.micStates[micB]?.muted, false)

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
        // 1. 缺失 hostId 一律默认返回 true
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: [:], hostId: "mac-host"),
            true,
            "missing localHostId must default to true"
        )
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: ["mac-host": false], hostId: "mac-host"),
            false
        )
        try amsExpectEqual(
            AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: ["mac-host": false], hostId: "win-host"),
            true,
            "missing remoteHostId must also default to true"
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

    if failed > 0 {
        fputs("❌ AudioMixerStateAndGainTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 AudioMixerStateAndGainTests 单元测试通过")
}
