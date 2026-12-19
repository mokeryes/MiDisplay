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

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustCoreFFI 烟测通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustCoreFFI 烟测失败\n", stderr)
        exit(1)
    }
}
