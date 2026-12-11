import CoreGraphics
import Foundation

private struct TopologyAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func trExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw TopologyAssertionFailure(description: message)
    }
}

private func trExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw TopologyAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

/// 线程安全的可变容器，供异步测试驱动闭包记录调用轨迹与虚拟时钟
private final class LockedBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: T

    init(_ value: T) {
        self.value = value
    }

    func withLock<R>(_ body: (inout T) -> R) -> R {
        lock.lock()
        defer { lock.unlock() }
        return body(&value)
    }

    func get() -> T {
        lock.lock()
        defer { lock.unlock() }
        return value
    }
}

/// 在同步单元测试函数中安全运行 async 闭环测试（使用 detached Task 避免主线程死锁）
private func runAsyncSync<T: Sendable>(
    timeout: TimeInterval = 5.0,
    _ operation: @escaping @Sendable () async -> T
) throws -> T {
    let sem = DispatchSemaphore(value: 0)
    let box = LockedBox<T?>(nil)
    Task.detached {
        let result = await operation()
        box.withLock { $0 = result }
        sem.signal()
    }
    guard sem.wait(timeout: .now() + timeout) == .success, let value = box.get() else {
        throw TopologyAssertionFailure(description: "async test timed out after \(timeout)s")
    }
    return value
}

func runTopologyRebuildTests() {
    setbuf(stdout, nil)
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

    print("TopologyRebuild (BleProtocol HPD / RolePlanner / Coordinator):")

    // MARK: - 1. BleProtocol HPD 编解码

    check("BleProtocol：HPD_HOLD / HPD_RELEASE / HPD_PULSE 合法参数编码与响应解码") {
        let encoded: [(BleProtocol.Command, String)] = [
            (.hpdHold(source: 0, leaseMs: 500), "HPD_HOLD 0 500\n"),
            (.hpdHold(source: 23, leaseMs: 10_000), "HPD_HOLD 23 10000\n"),
            (.hpdHold(source: 24, leaseMs: 15_000), "HPD_HOLD 24 15000\n"),
            (.hpdHold(source: 29, leaseMs: 5_000), "HPD_HOLD 29 5000\n"),
            (.hpdHold(source: 30, leaseMs: 1_200), "HPD_HOLD 30 1200\n"),
            (.hpdRelease, "HPD_RELEASE 0\n"),
            (.hpdRelease(), "HPD_RELEASE 0\n"),
            (.hpdRelease(source: 23), "HPD_RELEASE 23\n"),
            (.hpdRelease(source: 29), "HPD_RELEASE 29\n"),
            (.hpdPulse(source: 0, holdMs: 300), "HPD_PULSE 0 300\n"),
            (.hpdPulse(source: 29, holdMs: 800), "HPD_PULSE 29 800\n"),
            (.hpdPulse(source: 30, holdMs: 5_000), "HPD_PULSE 30 5000\n"),
        ]
        for (cmd, wire) in encoded {
            try trExpectEqual(try cmd.encode(), Data(wire.utf8), "encode \(wire.trimmingCharacters(in: .newlines))")
        }

        let holdResp = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"HPD_HOLD"}"#.utf8))
        try trExpectEqual(holdResp.ok, true)
        try trExpectEqual(holdResp.cmd, .hpdHold)

        let releaseResp = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"HPD_RELEASE","source":0}"#.utf8))
        try trExpectEqual(releaseResp.ok, true)
        try trExpectEqual(releaseResp.cmd, .hpdRelease)
        try trExpectEqual(releaseResp.source, 0)

        let pulseResp = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"HPD_PULSE"}"#.utf8))
        try trExpectEqual(pulseResp.ok, true)
        try trExpectEqual(pulseResp.cmd, .hpdPulse)

        let legacyErr = try BleProtocol.Response.decode(Data(#"{"ok":false,"cmd":"HPD_HOLD","err":"unknown_command"}"#.utf8))
        try trExpectEqual(legacyErr.ok, false)
        try trExpect(BleProtocol.isUnknownCommandError(legacyErr.err), "旧版 APK 返回 unknown_command 应可被识别")
    }

    check("BleProtocol：拒绝非法 HPD source（如 99）与越界 leaseMs / holdMs") {
        let invalidCommands: [BleProtocol.Command] = [
            .hpdHold(source: 99, leaseMs: 10_000),
            .hpdHold(source: -1, leaseMs: 10_000),
            .hpdHold(source: 25, leaseMs: 10_000),
            .hpdHold(source: 23, leaseMs: 100),
            .hpdHold(source: 23, leaseMs: 499),
            .hpdHold(source: 23, leaseMs: 15_001),
            .hpdHold(source: 23, leaseMs: 20_000),
            .hpdRelease(source: 99),
            .hpdRelease(source: 22),
            .hpdPulse(source: 99, holdMs: 800),
            .hpdPulse(source: 29, holdMs: 100),
            .hpdPulse(source: 29, holdMs: 299),
            .hpdPulse(source: 29, holdMs: 5_001),
            .hpdPulse(source: 29, holdMs: 20_000),
        ]
        for cmd in invalidCommands {
            do {
                _ = try cmd.encode()
                throw TopologyAssertionFailure(description: "非法命令应抛 invalidCommand: \(cmd)")
            } catch let error as BleProtocol.ProtocolError {
                try trExpectEqual(error, .invalidCommand)
            }
        }
    }

    // MARK: - 2. MacTopologySnapshot & DisplayTransportInspector

    check("MacTopologySnapshot 与 IOKit 链路统计安全可用") {
        let counts = DisplayTransportInspector.countTransports(downstreams: ["HDMI", "DP", " dp ", "hdmi", "eDP", ""])
        try trExpectEqual(counts.hdmi, 2)
        try trExpectEqual(counts.dp, 2)

        let snap = MacTopologySnapshot(externalDisplayIds: [101, 102], activeHdmiCount: 1, activeDpCount: 1)
        try trExpectEqual(snap.externalCount, 2)
        try trExpectEqual(snap.hasHdmiExternal, true)
        try trExpectEqual(snap.hasDpExternal, true)

        // 真实调用一次本机 IOKit + CoreGraphics 只读快照，确认不崩溃、不泄漏
        let live = DisplayTransportInspector.captureSnapshot()
        try trExpect(live.activeHdmiCount >= 0 && live.activeDpCount >= 0, "live snapshot counts should be non-negative")
    }

    // MARK: - 3. TopologyRolePlanner

    check("RolePlanner 场景 1：HDMI 1 (23) + 电视主页刚唤醒 (nil) -> 精准规划 HDMI 与 DP(默认 29)") {
        let idHdmi = UUID()
        let idDp = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idHdmi, name: "横屏主屏", currentSource: 23, linkedDisplayId: 10, isReachable: true),
            TopologyMonitorCandidate(id: idDp, name: "竖屏副屏", currentSource: nil, linkedDisplayId: nil, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [10], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: idHdmi, hdmiSource: 23, dpMonitorId: idDp, dpTargetSource: 29)
        )
    }

    check("RolePlanner 场景 2：两台 currentSource 均为 nil，仅 1 台 HDMI 在线且关联显示器 A -> A=HDMI，B=DP") {
        let idA = UUID()
        let idB = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idA, name: "显示器 A", currentSource: nil, linkedDisplayId: 42, isReachable: true),
            TopologyMonitorCandidate(id: idB, name: "显示器 B", currentSource: nil, linkedDisplayId: 99, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [42], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: idA, hdmiSource: 23, dpMonitorId: idB, dpTargetSource: 29)
        )
    }

    check("RolePlanner 规则 2：一台已知 USB-C (30)，另一台 nil 但已作为唯一 HDMI 屏在 Mac 亮起 -> 亮屏=HDMI(23)，另台=DP(30)") {
        let idLit = UUID()
        let idUsbC = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idLit, name: "亮屏 A", currentSource: nil, linkedDisplayId: 11, isReachable: true),
            TopologyMonitorCandidate(id: idUsbC, name: "暗屏 B", currentSource: 30, linkedDisplayId: 22, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [11], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: idLit, hdmiSource: 23, dpMonitorId: idUsbC, dpTargetSource: 30)
        )
    }

    check("RolePlanner 场景 3：某台显示器休眠不可达 -> 返回 insufficientMonitors 并提示遥控器点亮") {
        let idA = UUID()
        let idB = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idA, name: "主屏", currentSource: 23, linkedDisplayId: 10, isReachable: true),
            TopologyMonitorCandidate(id: idB, name: "休眠副屏", currentSource: 29, linkedDisplayId: nil, isReachable: false),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [10], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        guard case .insufficientMonitors(let reason) = plan else {
            throw TopologyAssertionFailure(description: "expected insufficientMonitors, got \(plan)")
        }
        try trExpect(reason.contains("休眠") && reason.contains("遥控器"), "应提示用户先按遥控器唤醒休眠显示器，实际: \(reason)")
    }

    check("RolePlanner 场景 4：双 DP (29 + 29) -> 生成 dualDpStagger 且优先拉起未枚举的那台") {
        let idOnline = UUID()
        let idMissing = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idOnline, name: "已亮 DP 屏", currentSource: 29, linkedDisplayId: 10, isReachable: true),
            TopologyMonitorCandidate(id: idMissing, name: "未亮 DP 屏", currentSource: 29, linkedDisplayId: 20, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [10], activeHdmiCount: 0, activeDpCount: 1)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .dualDpStagger(firstMonitorId: idMissing, firstSource: 29, secondMonitorId: idOnline, secondSource: 29)
        )
    }

    check("RolePlanner 场景 5：双屏均上报 HDMI(23) 且顺序倒置（[0] 离线副屏、[1] 在线主屏）-> 精准识别在线主屏为 HDMI、离线副屏为 DP(29)") {
        let monitor0 = UUID()
        let monitor1 = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: monitor0, name: "副屏（残留历史 HDMI）", currentSource: 23, linkedDisplayId: 2, isReachable: true),
            TopologyMonitorCandidate(id: monitor1, name: "主屏（在线 HDMI）", currentSource: 23, linkedDisplayId: 3, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [3], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: monitor1, hdmiSource: 23, dpMonitorId: monitor0, dpTargetSource: 29)
        )
    }

    check("RolePlanner 场景 6：双屏均未绑定 linkedDisplayId 且均上报 HDMI(23)，Mac 仅识别到 HDMI -> 仍规划为 hdmiAndDp(..., dpTargetSource: 29)") {
        let monitor0 = UUID()
        let monitor1 = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: monitor0, name: "显示器 1", currentSource: 23, linkedDisplayId: nil, isReachable: true),
            TopologyMonitorCandidate(id: monitor1, name: "显示器 2", currentSource: 23, linkedDisplayId: nil, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [3], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: monitor0, hdmiSource: 23, dpMonitorId: monitor1, dpTargetSource: 29)
        )
    }

    check("RolePlanner 反向场景 A：DP (29) 在线 + HDMI (23) 离线，仅 DP 活跃 -> 精准规划 dpAndHdmi") {
        let idDp = UUID()
        let idHdmi = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idDp, name: "竖屏 DP 屏", currentSource: 29, linkedDisplayId: 3, isReachable: true),
            TopologyMonitorCandidate(id: idHdmi, name: "横屏 HDMI 屏", currentSource: 23, linkedDisplayId: 2, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [3], activeHdmiCount: 0, activeDpCount: 1)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 29, hdmiMonitorId: idHdmi, hdmiTargetSource: 23)
        )
    }

    check("RolePlanner 反向场景 B（macOS 复用 DisplayID 陷阱）：HDMI 残留旧 linkedDisplayId=3、重插后唯一在线 DP 被分配 displayId=3 -> 不被欺骗，仍精准输出 dpAndHdmi") {
        let idHdmi = UUID()
        let idDp = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: idHdmi, name: "横屏 HDMI 屏（残留旧 displayId=3）", currentSource: 23, linkedDisplayId: 3, isReachable: true),
            TopologyMonitorCandidate(id: idDp, name: "竖屏 DP 屏（旧 displayId=2）", currentSource: 29, linkedDisplayId: 2, isReachable: true),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [3], activeHdmiCount: 0, activeDpCount: 1)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 29, hdmiMonitorId: idHdmi, hdmiTargetSource: 23)
        )
    }

    // MARK: - 4. TopologyRebuildCoordinator 闭环自适应时序验证（虚拟时钟 0ms 真睡）

    check("Coordinator 快线场景：DP 1200ms 即上线 -> 稳态满 4 拍后立即 releaseHpd，绝不死等 7500ms") {
        struct SimState {
            var elapsedMs = 0
            var hdmiHeld = false
            var holdCalls: [(UUID, Int, Int)] = []
            var releaseCalls: [(UUID, Int, Int)] = [] // (monitorId, source, atElapsedMs)
            var switchCalls: [(UUID, Int)] = []
            var pulseCalls: [(UUID, Int, Int, Int)] = [] // (monitorId, source, holdMs, atElapsedMs)
            var phases: [TopologyRebuildPhase] = []
        }

        let hdmiId = UUID()
        let dpId = UUID()
        let state = LockedBox(SimState())
        let dpOnlineAtMs = 1_200

        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    let dpUp = s.elapsedMs >= dpOnlineAtMs
                    let hdmiUp = !s.hdmiHeld
                    var ids: [CGDirectDisplayID] = []
                    if hdmiUp { ids.append(10) }
                    if dpUp { ids.append(20) }
                    return MacTopologySnapshot(
                        externalDisplayIds: ids,
                        activeHdmiCount: hdmiUp ? 1 : 0,
                        activeDpCount: dpUp ? 1 : 0
                    )
                }
            },
            holdHpd: { id, src, leaseMs in
                state.withLock { s in
                    s.holdCalls.append((id, src, leaseMs))
                    s.hdmiHeld = true
                }
                return true
            },
            releaseHpd: { id, src in
                state.withLock { s in
                    s.hdmiHeld = false
                    s.releaseCalls.append((id, src, s.elapsedMs))
                }
            },
            switchSource: { id, src in
                state.withLock { $0.switchCalls.append((id, src)) }
                return true
            },
            pulseHpd: { id, src, holdMs in
                state.withLock { s in
                    s.pulseCalls.append((id, src, holdMs, s.elapsedMs))
                }
                return true
            },
            sleepMs: { ms in
                state.withLock { $0.elapsedMs += ms }
            }
        )

        let plan = TopologyRebuildPlan.hdmiAndDp(
            hdmiMonitorId: hdmiId,
            hdmiSource: 23,
            dpMonitorId: dpId,
            dpTargetSource: 29
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default) { phase in
                state.withLock { $0.phases.append(phase) }
            }
        }

        let finalState = state.get()
        try trExpectEqual(result, .succeeded, "快线场景最终应成功")
        try trExpectEqual(finalState.holdCalls.count, 1)
        try trExpectEqual(finalState.holdCalls[0].0, hdmiId)
        try trExpectEqual(finalState.holdCalls[0].1, 23)
        try trExpectEqual(finalState.holdCalls[0].2, TopologyRebuildTiming.default.hdmiLeaseMs)
        try trExpectEqual(finalState.switchCalls.count, 1)
        try trExpectEqual(finalState.switchCalls[0].0, dpId)
        try trExpectEqual(finalState.switchCalls[0].1, 29)
        try trExpectEqual(finalState.pulseCalls.count, 0, "快线自动握手场景应为零多余脉冲（不打断 Crossbar 自动分配）")
        try trExpectEqual(finalState.releaseCalls.count, 1)
        let releaseAtMs = finalState.releaseCalls[0].2
        try trExpect(
            releaseAtMs >= 1_800 && releaseAtMs <= 2_200,
            "应在 DP 1200ms 上线并稳住 4 拍后立即提前 releaseHpd（绝不死等 8000ms），实际 releaseAtMs=\(releaseAtMs)"
        )
        try trExpectEqual(finalState.phases, [
            .releasingHdmiLock,
            .wakingDpDisplay,
            .waitingDpEnumeration,
            .restoringHdmi,
            .verifyingTopology,
            .succeeded,
        ])
    }

    check("Coordinator 长线/慢握手场景：DP 4200ms 才上线 -> 等待满 2200ms 时精准补发 1 次脉冲，稳住后才 releaseHpd 并成功") {
        struct SimState {
            var elapsedMs = 0
            var hdmiHeld = false
            var releaseAtMs: Int?
            var releaseCount = 0
            var pulseAtMs: [Int] = []
        }

        let hdmiId = UUID()
        let dpId = UUID()
        let state = LockedBox(SimState())
        let dpOnlineAtMs = 4_200

        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    let dpUp = s.elapsedMs >= dpOnlineAtMs
                    let hdmiUp = !s.hdmiHeld
                    var ids: [CGDirectDisplayID] = []
                    if hdmiUp { ids.append(10) }
                    if dpUp { ids.append(20) }
                    return MacTopologySnapshot(
                        externalDisplayIds: ids,
                        activeHdmiCount: hdmiUp ? 1 : 0,
                        activeDpCount: dpUp ? 1 : 0
                    )
                }
            },
            holdHpd: { _, _, _ in
                state.withLock { $0.hdmiHeld = true }
                return true
            },
            releaseHpd: { _, _ in
                state.withLock { s in
                    s.hdmiHeld = false
                    s.releaseCount += 1
                    s.releaseAtMs = s.elapsedMs
                }
            },
            switchSource: { _, _ in true },
            pulseHpd: { _, _, _ in
                state.withLock { $0.pulseAtMs.append($0.elapsedMs) }
                return true
            },
            sleepMs: { ms in
                state.withLock { $0.elapsedMs += ms }
            }
        )

        let plan = TopologyRebuildPlan.hdmiAndDp(
            hdmiMonitorId: hdmiId,
            hdmiSource: 23,
            dpMonitorId: dpId,
            dpTargetSource: 29
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default)
        }

        let finalState = state.get()
        try trExpectEqual(result, .succeeded, "慢握手场景最终应成功")
        try trExpectEqual(finalState.pulseAtMs.count, 1, "仅在等待满 dpRepulseAfterMs (2200ms) 时精准补发 1 次脉冲")
        // 前置缓冲 afterHdmiDropLeadMs (600ms) + dpRepulseAfterMs (2200ms) = 2800ms
        try trExpectEqual(finalState.pulseAtMs[0], 2_800, "应在等待满 2200ms 时精准补发 1 次脉冲")
        try trExpectEqual(finalState.releaseCount, 1)
        let releaseAt = finalState.releaseAtMs ?? -1
        try trExpect(
            releaseAt >= 4_800 && releaseAt <= 5_200,
            "应等到 DP 4200ms 上线并稳住 4 拍后才 releaseHpd，实际 releaseAt=\(releaseAt)"
        )
    }

    check("Coordinator 反向闭环场景（dpAndHdmi）：先释放 DP 带宽锁 -> 自动唤醒 HDMI 稳定后释放 DP 租约并收敛成功") {
        struct SimState {
            var elapsedMs = 0
            var dpHeld = false
            var holdCalls: [(UUID, Int, Int)] = []
            var releaseCalls: [(UUID, Int, Int)] = []
            var switchCalls: [(UUID, Int)] = []
            var pulseCalls: [(UUID, Int, Int, Int)] = []
            var phases: [TopologyRebuildPhase] = []
        }

        let dpId = UUID()
        let hdmiId = UUID()
        let state = LockedBox(SimState())
        let hdmiOnlineAtMs = 1_200

        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    let hdmiUp = s.elapsedMs >= hdmiOnlineAtMs
                    let dpUp = !s.dpHeld
                    var ids: [CGDirectDisplayID] = []
                    if dpUp { ids.append(3) }
                    if hdmiUp { ids.append(2) }
                    return MacTopologySnapshot(
                        externalDisplayIds: ids,
                        activeHdmiCount: hdmiUp ? 1 : 0,
                        activeDpCount: dpUp ? 1 : 0
                    )
                }
            },
            holdHpd: { id, src, leaseMs in
                state.withLock { s in
                    s.holdCalls.append((id, src, leaseMs))
                    s.dpHeld = true
                }
                return true
            },
            releaseHpd: { id, src in
                state.withLock { s in
                    s.dpHeld = false
                    s.releaseCalls.append((id, src, s.elapsedMs))
                }
            },
            switchSource: { id, src in
                state.withLock { $0.switchCalls.append((id, src)) }
                return true
            },
            pulseHpd: { id, src, holdMs in
                state.withLock { $0.pulseCalls.append((id, src, holdMs, $0.elapsedMs)) }
                return true
            },
            sleepMs: { ms in
                state.withLock { $0.elapsedMs += ms }
            }
        )

        let plan = TopologyRebuildPlan.dpAndHdmi(
            dpMonitorId: dpId,
            dpSource: 29,
            hdmiMonitorId: hdmiId,
            hdmiTargetSource: 23
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default) { phase in
                state.withLock { $0.phases.append(phase) }
            }
        }

        let finalState = state.get()
        try trExpectEqual(result, .succeeded, "DP 优先反向闭环场景最终应成功")
        try trExpectEqual(finalState.holdCalls.count, 1)
        try trExpectEqual(finalState.holdCalls[0].0, dpId)
        try trExpectEqual(finalState.holdCalls[0].1, 29)
        try trExpectEqual(finalState.holdCalls[0].2, TopologyRebuildTiming.default.hdmiLeaseMs)
        try trExpectEqual(finalState.switchCalls.count, 1)
        try trExpectEqual(finalState.switchCalls[0].0, hdmiId)
        try trExpectEqual(finalState.switchCalls[0].1, 23)
        try trExpectEqual(finalState.pulseCalls.count, 0, "HDMI 1200ms 自动上线不应触发多余脉冲")
        try trExpectEqual(finalState.releaseCalls.count, 1)
        try trExpectEqual(finalState.releaseCalls[0].0, dpId)
        try trExpectEqual(finalState.releaseCalls[0].1, 29)
        let releaseAtMs = finalState.releaseCalls[0].2
        try trExpect(
            releaseAtMs >= 1_800 && releaseAtMs <= 2_200,
            "应在 HDMI 1200ms 上线并稳住 4 拍后立即 releaseHpd(dp)，实际 releaseAtMs=\(releaseAtMs)"
        )
        try trExpectEqual(finalState.phases, [
            .releasingDpLock,
            .wakingHdmiDisplay,
            .waitingHdmiEnumeration,
            .restoringDp,
            .verifyingTopology,
            .succeeded,
        ])
    }

    check("Coordinator 物理线未插超时场景：DP 永不上线 -> 超时后 100% 调用 releaseHpd 归还租约并返回 failed") {
        struct SimState {
            var elapsedMs = 0
            var hdmiHeld = false
            var releaseCalls: [(UUID, Int)] = []
            var pulseCount = 0
        }

        let hdmiId = UUID()
        let dpId = UUID()
        let state = LockedBox(SimState())

        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    // DP 始终未连接；HDMI 在 release 后恢复
                    let hdmiUp = !s.hdmiHeld
                    return MacTopologySnapshot(
                        externalDisplayIds: hdmiUp ? [10] : [],
                        activeHdmiCount: hdmiUp ? 1 : 0,
                        activeDpCount: 0
                    )
                }
            },
            holdHpd: { _, _, _ in
                state.withLock { $0.hdmiHeld = true }
                return true
            },
            releaseHpd: { id, src in
                state.withLock { s in
                    s.hdmiHeld = false
                    s.releaseCalls.append((id, src))
                }
            },
            switchSource: { _, _ in true },
            pulseHpd: { _, _, _ in
                state.withLock { $0.pulseCount += 1 }
                return true
            },
            sleepMs: { ms in
                state.withLock { $0.elapsedMs += ms }
            }
        )

        let plan = TopologyRebuildPlan.hdmiAndDp(
            hdmiMonitorId: hdmiId,
            hdmiSource: 24,
            dpMonitorId: dpId,
            dpTargetSource: 29
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default)
        }

        let finalState = state.get()
        guard case .failed(let message) = result else {
            throw TopologyAssertionFailure(description: "DP 未插应返回 failed，实际: \(result)")
        }
        try trExpect(message.contains("2 台外接显示器"), "失败提示应包含双屏未识别说明: \(message)")
        try trExpectEqual(finalState.releaseCalls.count, 1, "超时后必须 100% 调用一次 releaseHpd")
        try trExpectEqual(finalState.releaseCalls[0].0, hdmiId)
        try trExpectEqual(finalState.releaseCalls[0].1, 24)
        try trExpectEqual(finalState.hdmiHeld, false, "退出后 HDMI 租约必须已归还")
        try trExpectEqual(finalState.pulseCount, 1, "超时前应在达到 dpRepulseAfterMs 时补发 1 次脉冲")
    }

    check("Coordinator 取消保护：执行中途 Task 取消仍 100% 释放 HDMI 租约") {
        let hdmiId = UUID()
        let dpId = UUID()
        let enteredWait = DispatchSemaphore(value: 0)
        let releaseCount = LockedBox(0)

        let driver = TopologyRebuildDriver(
            captureTopology: {
                MacTopologySnapshot(externalDisplayIds: [], activeHdmiCount: 0, activeDpCount: 0)
            },
            holdHpd: { _, _, _ in true },
            releaseHpd: { _, _ in
                releaseCount.withLock { $0 += 1 }
            },
            switchSource: { _, _ in true },
            pulseHpd: { _, _, _ in true },
            sleepMs: { ms in
                if ms == 200 {
                    enteredWait.signal()
                    try? await Task.sleep(nanoseconds: 2_000_000_000)
                }
            }
        )

        let plan = TopologyRebuildPlan.hdmiAndDp(
            hdmiMonitorId: hdmiId,
            hdmiSource: 23,
            dpMonitorId: dpId,
            dpTargetSource: 29
        )

        let done = DispatchSemaphore(value: 0)
        let finalPhase = LockedBox<TopologyRebuildPhase?>(nil)
        let task = Task.detached {
            let phase = await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default)
            finalPhase.withLock { $0 = phase }
            done.signal()
        }

        try trExpect(enteredWait.wait(timeout: .now() + 2.0) == .success, "应进入等待阶段")
        task.cancel()
        try trExpect(done.wait(timeout: .now() + 2.0) == .success, "取消后应迅速退出")
        try trExpectEqual(releaseCount.get(), 1, "Task 取消时必须 100% 释放 HDMI 租约")
        if case .failed = finalPhase.get() {
            // ok
        } else {
            throw TopologyAssertionFailure(description: "取消后应返回 failed，实际: \(String(describing: finalPhase.get()))")
        }
    }

    check("Coordinator 双 DP 错峰场景与 Phase 状态文案校验") {
        struct SimState {
            var elapsedMs = 0
            var secondHeld = false
            var heldId: UUID?
            var switchedId: UUID?
            var releasedId: UUID?
        }

        let firstId = UUID()
        let secondId = UUID()
        let state = LockedBox(SimState())

        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    let firstUp = s.elapsedMs >= 1_000
                    let secondUp = !s.secondHeld
                    var ids: [CGDirectDisplayID] = []
                    if firstUp { ids.append(20) }
                    if secondUp { ids.append(10) }
                    return MacTopologySnapshot(
                        externalDisplayIds: ids,
                        activeHdmiCount: 0,
                        activeDpCount: ids.count
                    )
                }
            },
            holdHpd: { id, _, _ in
                state.withLock { s in
                    s.heldId = id
                    s.secondHeld = true
                }
                return true
            },
            releaseHpd: { id, _ in
                state.withLock { s in
                    s.releasedId = id
                    s.secondHeld = false
                }
            },
            switchSource: { id, _ in
                state.withLock { $0.switchedId = id }
                return true
            },
            pulseHpd: { _, _, _ in true },
            sleepMs: { ms in
                state.withLock { $0.elapsedMs += ms }
            }
        )

        let plan = TopologyRebuildPlan.dualDpStagger(
            firstMonitorId: firstId,
            firstSource: 29,
            secondMonitorId: secondId,
            secondSource: 29
        )
        let coordinator = TopologyRebuildCoordinator()
        let result = try runAsyncSync {
            await coordinator.run(plan: plan, driver: driver, timing: .default)
        }

        let finalState = state.get()
        try trExpectEqual(result, .succeeded)
        try trExpectEqual(finalState.heldId, secondId, "应先 hold 第 2 台")
        try trExpectEqual(finalState.switchedId, firstId, "应先唤醒第 1 台")
        try trExpectEqual(finalState.releasedId, secondId, "应释放第 2 台")

        // Phase 状态属性与 HpdAdbRunner 模式映射校验
        try trExpectEqual(TopologyRebuildPhase.idle.isRunning, false)
        try trExpectEqual(TopologyRebuildPhase.releasingHdmiLock.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.waitingDpEnumeration.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.releasingDpLock.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.wakingHdmiDisplay.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.waitingHdmiEnumeration.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.restoringDp.isRunning, true)
        try trExpectEqual(TopologyRebuildPhase.releasingDpLock.statusText, "正在释放 DP 带宽锁…")
        try trExpectEqual(TopologyRebuildPhase.wakingHdmiDisplay.statusText, "正在唤醒 HDMI 屏幕握手…")
        try trExpectEqual(TopologyRebuildPhase.waitingHdmiEnumeration.statusText, "等待 Mac 锁定 HDMI 管线…")
        try trExpectEqual(TopologyRebuildPhase.restoringDp.statusText, "正在恢复 DP 满血输出…")
        try trExpectEqual(TopologyRebuildPhase.succeeded.isRunning, false)
        try trExpectEqual(TopologyRebuildPhase.failed("err").isRunning, false)
        try trExpectEqual(TopologyRebuildPhase.succeeded.statusText, "✓ 双屏显示拓扑已重建")
        try trExpectEqual(HpdAdbRunner.mode(for: 23), "hdmi")
        try trExpectEqual(HpdAdbRunner.mode(for: 24), "hdmi")
        try trExpectEqual(HpdAdbRunner.mode(for: 29), "dp")
        try trExpectEqual(HpdAdbRunner.mode(for: 30), "dp")
        try trExpectEqual(HpdAdbRunner.mode(for: 0), "auto")
    }

    if failed > 0 {
        fputs("❌ TopologyRebuildTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 TopologyRebuild 单元测试通过")
    }
}
