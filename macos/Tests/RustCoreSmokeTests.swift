import Foundation
import MiDisplayCoreFFI

private struct RustCoreSmokeFailure: Error, CustomStringConvertible {
    let description: String
}

private func rustCoreExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw RustCoreSmokeFailure(description: message)
    }
}

private func rustCoreExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw RustCoreSmokeFailure(description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))")
    }
}

private final class RustCoreNotifyTracker {
    private let lock = NSLock()
    private var _callCount: Int = 0
    private var _lastGeneration: UInt64 = 0

    func record(generation: UInt64) {
        lock.lock()
        _callCount += 1
        _lastGeneration = generation
        lock.unlock()
    }

    var callCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return _callCount
    }

    var lastGeneration: UInt64 {
        lock.lock()
        defer { lock.unlock() }
        return _lastGeneration
    }
}

private func rustCoreOnSnapshotChanged(_ userData: UnsafeMutableRawPointer?, _ newGeneration: UInt64) {
    guard let userData else { return }
    let tracker = Unmanaged<RustCoreNotifyTracker>.fromOpaque(userData).takeUnretainedValue()
    tracker.record(generation: newGeneration)
}

func runRustCoreSmokeTests() {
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

    print("RustCoreFFI Smoke:")

    check("ABI 版本与冻结结构体内存布局校验") {
        try rustCoreExpectEqual(md_core_abi_version(), UInt32(MD_CORE_ABI_VERSION), "md_core_abi_version")
        try rustCoreExpectEqual(md_core_abi_version(), 0x0001_0000, "ABI version literal")
        try rustCoreExpectEqual(MemoryLayout<MdLocalHidEvent>.size, 32, "MdLocalHidEvent size")
        try rustCoreExpectEqual(MemoryLayout<MdInjectEvent>.size, 32, "MdInjectEvent size")
        try rustCoreExpectEqual(MemoryLayout<MdRenderResult>.size, 12, "MdRenderResult size")
        try rustCoreExpectEqual(MemoryLayout<MdActiveAgentSessionSummary>.size, 152, "MdActiveAgentSessionSummary size")
        try rustCoreExpectEqual(MemoryLayout<MdCoreSnapshotHeader>.size, 32, "MdCoreSnapshotHeader size")
        try rustCoreExpectEqual(MemoryLayout<MdCoreSnapshotPod>.size, 240, "MdCoreSnapshotPod size")
    }

    check("错误 ABI 版本 md_core_create 返回 MD_ERR_INVALID_ARG") {
        let hostId = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58"
        let hostName = "macOS-Smoke"
        let osTag = "macos"
        var outHandle: OpaquePointer? = nil
        let status: Int32 = hostId.withCString { hostIdPtr in
            hostName.withCString { hostNamePtr in
                osTag.withCString { osTagPtr in
                    var cfg = MdCoreConfig(
                        abi_version: UInt32(MD_CORE_ABI_VERSION) + 1,
                        host_id_utf8: hostIdPtr,
                        host_name_utf8: hostNamePtr,
                        os_tag_utf8: osTagPtr,
                        data_dir_utf8: nil,
                        capability_flags: 0,
                        discovery_udp_port: 49527,
                        control_tcp_port: 49528,
                        bulk_tcp_port: 49529,
                        media_udp_port: 49530,
                        agent_auth_level: 0,
                        _reserved: (0, 0, 0, 0, 0)
                    )
                    let cbs = MdCoreCallbacks(
                        user_data: nil,
                        on_snapshot_changed: nil,
                        on_inject_ready: nil,
                        on_log: nil,
                        apply_socket_qos: nil,
                        now_mono_us_override: nil,
                        shell_vtable: nil
                    )
                    return md_core_create(&cfg, cbs, &outHandle)
                }
            }
        }
        try rustCoreExpectEqual(status, Int32(MD_ERR_INVALID_ARG.rawValue), "wrong ABI status")
        try rustCoreExpect(outHandle == nil, "out_handle must remain nil on create failure")
    }

    check("完整生命周期：create / POD / JSON Schema v1 / 增量空切片 / Intent 递增 / 零信任拒绝 / shutdown & destroy") {
        let hostId = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58"
        let hostName = "macOS-Smoke"
        let osTag = "macos"
        let dataDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("MiDisplayRustSmoke-\(UUID().uuidString)")
            .path

        let tracker = RustCoreNotifyTracker()
        try withExtendedLifetime(tracker) {
            var handle: OpaquePointer? = nil
            defer {
                if let live = handle {
                    md_core_destroy(live)
                }
            }

            let createStatus: Int32 = hostId.withCString { hostIdPtr in
                hostName.withCString { hostNamePtr in
                    osTag.withCString { osTagPtr in
                        dataDir.withCString { dataDirPtr in
                            var cfg = MdCoreConfig(
                                abi_version: UInt32(MD_CORE_ABI_VERSION),
                                host_id_utf8: hostIdPtr,
                                host_name_utf8: hostNamePtr,
                                os_tag_utf8: osTagPtr,
                                data_dir_utf8: dataDirPtr,
                                capability_flags: 0,
                                discovery_udp_port: 49527,
                                control_tcp_port: 49528,
                                bulk_tcp_port: 49529,
                                media_udp_port: 49530,
                                agent_auth_level: 0,
                                _reserved: (0, 0, 0, 0, 0)
                            )
                            let cbs = MdCoreCallbacks(
                                user_data: Unmanaged.passUnretained(tracker).toOpaque(),
                                on_snapshot_changed: rustCoreOnSnapshotChanged,
                                on_inject_ready: nil,
                                on_log: nil,
                                apply_socket_qos: nil,
                                now_mono_us_override: nil,
                                shell_vtable: nil
                            )
                            return md_core_create(&cfg, cbs, &handle)
                        }
                    }
                }
            }

            try rustCoreExpectEqual(createStatus, Int32(MD_OK.rawValue), "md_core_create")
            guard let liveHandle = handle else {
                throw RustCoreSmokeFailure(description: "md_core_create returned nil handle")
            }
            try rustCoreExpect(tracker.callCount >= 1, "on_snapshot_changed should fire on create")
            try rustCoreExpectEqual(tracker.lastGeneration, 1, "initial notify generation")

            // POD 快照断言
            var pod = MdCoreSnapshotPod()
            try rustCoreExpectEqual(md_core_read_snapshot_pod(liveHandle, &pod), Int32(MD_OK.rawValue), "read_snapshot_pod (gen 1)")
            try rustCoreExpectEqual(pod.header.generation, 1, "initial pod generation")
            try rustCoreExpectEqual(pod.active_agent_session.auth_level, 0, "initial agent auth_level")
            try rustCoreExpectEqual(pod.active_agent_session.state, 0, "initial agent state")

            // 全量 JSON 快照断言
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            try rustCoreExpectEqual(md_core_read_snapshot_json(liveHandle, 0, &slice), Int32(MD_OK.rawValue), "read_snapshot_json (since 0)")
            try rustCoreExpect(slice.ptr != nil && slice.len > 0, "JSON slice must be non-empty")
            let jsonData: Data
            if let ptr = slice.ptr {
                jsonData = Data(bytes: ptr, count: slice.len)
            } else {
                jsonData = Data()
            }
            md_core_free_slice(slice)

            guard let obj = try JSONSerialization.jsonObject(with: jsonData) as? [String: Any] else {
                throw RustCoreSmokeFailure(description: "snapshot JSON must decode as object")
            }
            try rustCoreExpectEqual((obj["schema_version"] as? NSNumber)?.intValue, 1, "schema_version")
            try rustCoreExpectEqual((obj["generation"] as? NSNumber)?.uint64Value, 1, "generation")
            try rustCoreExpectEqual((obj["abi_version"] as? NSNumber)?.uint32Value, 65536, "abi_version")
            try rustCoreExpectEqual(obj["host_id"] as? String, hostId, "host_id")
            try rustCoreExpectEqual(obj["os_tag"] as? String, "macos", "os_tag")
            for requiredKey in ["peers", "audio", "kvm", "active_agent_session"] {
                try rustCoreExpect(obj[requiredKey] != nil, "JSON missing required key: \(requiredKey)")
            }

            // 增量无变化查询断言
            var skipped = MdByteSlice(ptr: nil, len: 0, cap: 0)
            try rustCoreExpectEqual(md_core_read_snapshot_json(liveHandle, 1, &skipped), Int32(MD_OK.rawValue), "read_snapshot_json (since 1)")
            try rustCoreExpect(skipped.ptr == nil && skipped.len == 0, "unchanged JSON slice must be empty")
            md_core_free_slice(skipped)

            // MD_INTENT_NOOP_PING (LOCAL_UI) -> generation 2
            let countBeforePing = tracker.callCount
            var pingIntent = MdIntent(
                kind: UInt32(MD_INTENT_NOOP_PING.rawValue),
                flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
                int_arg0: 0,
                int_arg1: 0,
                payload_ptr: nil,
                payload_len: 0
            )
            try rustCoreExpectEqual(md_core_dispatch_intent(liveHandle, &pingIntent), Int32(MD_OK.rawValue), "dispatch NOOP_PING")
            try rustCoreExpectEqual(md_core_read_snapshot_pod(liveHandle, &pod), Int32(MD_OK.rawValue), "read_snapshot_pod (gen 2)")
            try rustCoreExpectEqual(pod.header.generation, 2, "generation after NOOP_PING")
            try rustCoreExpectEqual(tracker.callCount, countBeforePing + 1, "notify count after NOOP_PING")
            try rustCoreExpectEqual(tracker.lastGeneration, 2, "notify generation after NOOP_PING")

            // MD_INTENT_CLOCK_SAMPLE (LOCAL_UI) -> generation 3
            let countBeforeClock = tracker.callCount
            var clockIntent = MdIntent(
                kind: UInt32(MD_INTENT_CLOCK_SAMPLE.rawValue),
                flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
                int_arg0: 2_000,
                int_arg1: 1_000,
                payload_ptr: nil,
                payload_len: 0
            )
            try rustCoreExpectEqual(md_core_dispatch_intent(liveHandle, &clockIntent), Int32(MD_OK.rawValue), "dispatch CLOCK_SAMPLE")
            try rustCoreExpectEqual(md_core_read_snapshot_pod(liveHandle, &pod), Int32(MD_OK.rawValue), "read_snapshot_pod (gen 3)")
            try rustCoreExpectEqual(pod.header.generation, 3, "generation after CLOCK_SAMPLE")
            try rustCoreExpectEqual(tracker.callCount, countBeforeClock + 1, "notify count after CLOCK_SAMPLE")
            try rustCoreExpectEqual(tracker.lastGeneration, 3, "notify generation after CLOCK_SAMPLE")

            // AI_AGENT 意图在 auth_level == OFF 时必须被零信任闸门拒绝
            var agentIntent = MdIntent(
                kind: UInt32(MD_INTENT_NOOP_PING.rawValue),
                flags: UInt32(MD_INTENT_ORIGIN_AI_AGENT.rawValue),
                int_arg0: 0,
                int_arg1: 0,
                payload_ptr: nil,
                payload_len: 0
            )
            try rustCoreExpectEqual(md_core_dispatch_intent(liveHandle, &agentIntent), Int32(MD_ERR_PERMISSION_DENIED.rawValue), "AI agent intent must be denied when OFF")
            try rustCoreExpectEqual(md_core_read_snapshot_pod(liveHandle, &pod), Int32(MD_OK.rawValue), "read_snapshot_pod after denied intent")
            try rustCoreExpectEqual(pod.header.generation, 3, "generation unchanged after denied intent")

            // 关闭与销毁（含空指针安全 no-op）
            try rustCoreExpectEqual(md_core_shutdown(liveHandle), Int32(MD_OK.rawValue), "md_core_shutdown")
            md_core_destroy(liveHandle)
            handle = nil
            md_core_destroy(nil)
        }
    }

    check("macOS 单调时钟域统一（mach_continuous_time）") {
        let synergyUs = RustSynergyBridge.currentMonotonicUs()
        let audioUs1 = RustAudioSyncRuntime.currentMonoMicros()
        let clipboardUs = RustClipboardFileBridge.currentMonotonicUs()
        let audioUs2 = RustAudioSyncRuntime.currentMonoMicros()
        try rustCoreExpect(synergyUs > 0, "RustSynergyBridge.currentMonotonicUs() must be > 0")
        try rustCoreExpect(clipboardUs > 0, "RustClipboardFileBridge.currentMonotonicUs() must be > 0")
        try rustCoreExpect(audioUs1 > 0 && audioUs2 > 0, "RustAudioSyncRuntime.currentMonoMicros() must be > 0")
        try rustCoreExpect(
            abs(Int64(synergyUs) - Int64(audioUs1)) < 10_000,
            "RustSynergyBridge vs RustAudioSyncRuntime clock drift >= 10ms"
        )
        try rustCoreExpect(
            abs(Int64(clipboardUs) - Int64(audioUs2)) < 10_000,
            "RustClipboardFileBridge vs RustAudioSyncRuntime clock drift >= 10ms"
        )
    }

    check("AudioEngineBackend.resolve 支持 0/false/off 回退 legacy") {
        try rustCoreExpectEqual(AudioEngineBackend.resolve(environment: [:]), .rustSyncV3, "default")
        for value in ["0", "false", "off", " OFF ", "False"] {
            try rustCoreExpectEqual(
                AudioEngineBackend.resolve(environment: ["MIDISPLAY_AUDIO_BACKEND": value]),
                .legacy,
                "MIDISPLAY_AUDIO_BACKEND=\(value)"
            )
        }
        try rustCoreExpectEqual(
            AudioEngineBackend.resolve(environment: ["MIDISPLAY_AUDIO_BACKEND": "rust"]),
            .rustSyncV3,
            "MIDISPLAY_AUDIO_BACKEND=rust"
        )
    }

    check("AudioUdpMediaEngine 媒体建链失败 fail-closed 且保留 MDA1 麦克风与 MDA2 鉴权丢包计数") {
        let localKey = Data((0..<16).map { UInt8($0 + 1) })
        let peerKey = Data((0..<16).map { UInt8($0 + 17) })
        let sender = AudioUdpMediaEngine(localHostId: "host-failclosed-sender")
        let receiver = AudioUdpMediaEngine(localHostId: "host-failclosed-receiver")
        let receiverPort = try receiver.start(preferredPort: 59_730)
        _ = try sender.start(preferredPort: receiverPort)
        defer {
            sender.stop()
            receiver.stop()
        }

        // 无效 sessionKey 长度仍必须 throw invalidSessionKey
        var threwInvalidKeyLen = false
        do {
            try receiver.registerPeerSession(
                AudioUdpPeerSession(hostId: "bad-key", hostShortId: 0xDEAD_BEEF, sessionKey: Data(count: 8))
            )
        } catch AudioUdpMediaError.invalidSessionKey(8) {
            threwInvalidKeyLen = true
        }
        try rustCoreExpect(threwInvalidKeyLen, "invalid 8-byte sessionKey must throw invalidSessionKey(8)")

        // 先建立合法加密会话，再用无效 peerPublicHex 刷新，确保不 throw 且清除旧会话进入 fail-closed
        guard let cap = RustMediaSession.capability else {
            throw RustCoreSmokeFailure(description: "RustMediaSession.capability unavailable")
        }
        let validHex = String(cap.dropFirst(RustMediaSession.prefix.count))
        let senderSession = AudioUdpPeerSession(
            hostId: sender.localHostId,
            hostShortId: sender.localHostShortId,
            sessionKey: peerKey,
            isWiredLink: true
        )
        let receiverSession = AudioUdpPeerSession(
            hostId: receiver.localHostId,
            hostShortId: receiver.localHostShortId,
            sessionKey: localKey,
            isWiredLink: true
        )
        try receiver.registerPeerSession(senderSession, secureLocalKey: localKey, peerPublicHex: validHex)
        try receiver.registerPeerSession(senderSession, secureLocalKey: localKey, peerPublicHex: "invalid-public-key")

        try sender.registerPeerSession(receiverSession, secureLocalKey: peerKey, peerPublicHex: "invalid-public-key")
        try sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "127.0.0.1",
            port: receiverPort,
            sessionKey: peerKey,
            wantSystemAudio: true,
            wantActiveMic: true
        ))

        // 发送端 fail-closed：不得退化为明文 MDA1 系统音频，且不发送 MDA2，但 MDA1 麦克风仍可用
        try rustCoreExpect(!sender.needsLegacySystemAudio, "fail-closed peer must not require legacy system audio")
        let stereoFrame: [Float] = (0..<(240 * 2)).map { i in
            0.4 * sinf(2.0 * Float.pi * 1000.0 * Float(i / 2) / 48_000.0)
        }
        let monoFrame: [Float] = (0..<480).map { i in
            0.4 * sinf(2.0 * Float.pi * 440.0 * Float(i) / 48_000.0)
        }
        try rustCoreExpectEqual(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame), 0, "blocked system MDA1 TX")

        var mda2Datagram = Data(count: 40)
        mda2Datagram[0] = 0x4D
        mda2Datagram[1] = 0x44
        mda2Datagram[2] = 0x41
        mda2Datagram[3] = 0x32
        withUnsafeBytes(of: sender.localHostShortId.bigEndian) { mda2Datagram.replaceSubrange(8..<12, with: $0) }
        try rustCoreExpectEqual(sender.sendSystemMda2Datagrams([mda2Datagram]), 0, "blocked system MDA2 TX")
        try rustCoreExpectEqual(sender.sendActiveMicFrame(mono480: monoFrame), 1, "MDA1 mic TX must remain active")

        // 接收端：MDA1 麦克风正常接收
        var micDeadline = Date().addingTimeInterval(2.0)
        while Date() < micDeadline {
            if receiver.metricsSnapshot().rxMicPackets >= 1 { break }
            usleep(5_000)
        }
        try rustCoreExpect(receiver.metricsSnapshot().rxMicPackets >= 1, "MDA1 mic RX must remain active on fail-closed peer")

        // 接收端：明文 MDA1 系统音频必须拒收并递增 droppedAuthFailures
        let sysHeader = AudioUdpFrameHeader(
            version: AudioUdpFrameHeader.currentVersion,
            isDtxHeartbeat: false,
            isEncrypted: false,
            channels: 2,
            codec: .pcm16Le48k,
            streamKind: .hostSystemAudio,
            frameSamples: 240,
            sourceHostShortId: sender.localHostShortId,
            seq: 1,
            captureMonotonicUs: AudioMonotonicClock.nowMicros()
        )
        let plainSysDatagram = try AudioMediaWireCodec.encodeFloat32AsPcm16(
            header: sysHeader,
            samples: stereoFrame,
            sessionKey: peerKey
        )
        let dropsBeforePlainSys = receiver.metricsSnapshot().droppedAuthFailures
        try rustCoreExpect(sender.sendRawDatagram(plainSysDatagram, toIp: "127.0.0.1", port: receiverPort), "send plain MDA1 sys")
        var dropDeadline = Date().addingTimeInterval(2.0)
        while Date() < dropDeadline {
            if receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforePlainSys + 1 { break }
            usleep(5_000)
        }
        try rustCoreExpect(
            receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforePlainSys + 1,
            "plaintext MDA1 system audio must increment droppedAuthFailures on fail-closed peer"
        )

        // 接收端：fail-closed 对端发送 MDA2 必须递增 droppedAuthFailures
        let dropsBeforeMda2FailClosed = receiver.metricsSnapshot().droppedAuthFailures
        try rustCoreExpect(sender.sendRawDatagram(mda2Datagram, toIp: "127.0.0.1", port: receiverPort), "send MDA2 to fail-closed peer")
        dropDeadline = Date().addingTimeInterval(2.0)
        while Date() < dropDeadline {
            if receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforeMda2FailClosed + 1 { break }
            usleep(5_000)
        }
        try rustCoreExpect(
            receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforeMda2FailClosed + 1,
            "MDA2 from fail-closed peer must increment droppedAuthFailures"
        )

        // 接收端：注销后以未协商加密媒体的普通 peer 重登记，收到 MDA2 仍必须递增 droppedAuthFailures；且发送端注销后可恢复 legacy 标记
        sender.unregisterPeerSession(hostShortId: receiver.localHostShortId)
        try sender.registerPeerSession(receiverSession)
        try rustCoreExpect(sender.needsLegacySystemAudio, "unregisterPeerSession must clear fail-closed flag")

        receiver.unregisterPeerSession(hostShortId: sender.localHostShortId)
        try receiver.registerPeerSession(senderSession)
        let dropsBeforeMda2Unnegotiated = receiver.metricsSnapshot().droppedAuthFailures
        try rustCoreExpect(sender.sendRawDatagram(mda2Datagram, toIp: "127.0.0.1", port: receiverPort), "send MDA2 to unnegotiated peer")
        micDeadline = Date().addingTimeInterval(2.0)
        while Date() < micDeadline {
            if receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforeMda2Unnegotiated + 1 { break }
            usleep(5_000)
        }
        try rustCoreExpect(
            receiver.metricsSnapshot().droppedAuthFailures >= dropsBeforeMda2Unnegotiated + 1,
            "MDA2 from unnegotiated peer must increment droppedAuthFailures"
        )
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustCoreFFI 烟测通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustCoreFFI 烟测失败\n", stderr)
        exit(1)
    }
}
