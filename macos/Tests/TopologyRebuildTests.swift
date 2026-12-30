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

private func trEqualConvergence(_ message: String) throws {
    try trExpectEqual(message, TopologyRebuildCoordinator.convergenceFailedMessage, "应为通用收敛失败文案")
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

    // MARK: - 6. P0-1 RolePlanner lockedLocalPort 与 Coordinator 持锁屏预切源

    check("RolePlanner lockedLocalPort：HDMI 在线屏当前源缺失 -> 优先采用 locked=24；对端停留异机 HDMI(24) 时采用 locked=30 而非盲回退 29") {
        let idA = UUID()
        let idB = UUID()
        let candidates = [
            TopologyMonitorCandidate(
                id: idA, name: "横屏", currentSource: nil, linkedDisplayId: 10, isReachable: true,
                lockedLocalPort: 24
            ),
            TopologyMonitorCandidate(
                id: idB, name: "竖屏", currentSource: 24, linkedDisplayId: nil, isReachable: true,
                lockedLocalPort: 30
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [10], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: idA, hdmiSource: 24, dpMonitorId: idB, dpTargetSource: 30)
        )
    }

    check("RolePlanner lockedLocalPort：DP 在线屏当前源缺失 -> 持锁 DP 采用 locked；locked 不在目标族或缺省时回退 29；当前源已在族内则忽略 locked") {
        let idHdmi = UUID()
        let idDp = UUID()
        let snapshot = MacTopologySnapshot(externalDisplayIds: [10], activeHdmiCount: 0, activeDpCount: 1)

        func plan(dpCurrent: Int?, dpLocked: Int?) -> TopologyRebuildPlan {
            TopologyRolePlanner.plan(
                candidates: [
                    TopologyMonitorCandidate(id: idHdmi, name: "横屏", currentSource: 23, linkedDisplayId: nil, isReachable: true),
                    TopologyMonitorCandidate(
                        id: idDp, name: "竖屏", currentSource: dpCurrent, linkedDisplayId: 10, isReachable: true,
                        lockedLocalPort: dpLocked
                    ),
                ],
                snapshot: snapshot
            )
        }

        try trExpectEqual(
            plan(dpCurrent: nil, dpLocked: 30),
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 30, hdmiMonitorId: idHdmi, hdmiTargetSource: 23),
            "当前源缺失应采用 locked=30"
        )
        try trExpectEqual(
            plan(dpCurrent: nil, dpLocked: 24),
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 29, hdmiMonitorId: idHdmi, hdmiTargetSource: 23),
            "locked=24 不属 DP 族应回退 29"
        )
        try trExpectEqual(
            plan(dpCurrent: nil, dpLocked: nil),
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 29, hdmiMonitorId: idHdmi, hdmiTargetSource: 23),
            "无 locked 应回退 29（向后兼容）"
        )
        try trExpectEqual(
            plan(dpCurrent: 29, dpLocked: 30),
            .dpAndHdmi(dpMonitorId: idDp, dpSource: 29, hdmiMonitorId: idHdmi, hdmiTargetSource: 23),
            "当前源已在 DP 族应保持不变"
        )
    }

    check("RolePlanner lockedLocalPort：双 DP 错峰兜底路径中，缺失源的持锁屏采用 locked 端口") {
        let id0 = UUID()
        let id1 = UUID()
        let candidates = [
            TopologyMonitorCandidate(id: id0, name: "屏 0", currentSource: nil, linkedDisplayId: nil, isReachable: true),
            TopologyMonitorCandidate(
                id: id1, name: "屏 1", currentSource: nil, linkedDisplayId: nil, isReachable: true,
                lockedLocalPort: 30
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [], activeHdmiCount: 0, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .dualDpStagger(firstMonitorId: id0, firstSource: 29, secondMonitorId: id1, secondSource: 30)
        )
    }

    /// 记录调用轨迹的简易驱动：双屏恒在线，`sleepMs` 仅记录
    func makeTraceDriver(_ trace: LockedBox<[String]>) -> TopologyRebuildDriver {
        TopologyRebuildDriver(
            captureTopology: {
                MacTopologySnapshot(externalDisplayIds: [1, 2], activeHdmiCount: 1, activeDpCount: 1)
            },
            holdHpd: { id, src, _ in
                trace.withLock { $0.append("hold:\(id.uuidString.prefix(4)):\(src)") }
                return true
            },
            releaseHpd: { id, src in
                trace.withLock { $0.append("release:\(id.uuidString.prefix(4)):\(src)") }
            },
            switchSource: { id, src in
                trace.withLock { $0.append("switch:\(id.uuidString.prefix(4)):\(src)") }
                return true
            },
            pulseHpd: { _, _, _ in true },
            sleepMs: { ms in
                trace.withLock { $0.append("sleep:\(ms)") }
            }
        )
    }

    check("Coordinator 预切源：持锁屏当前源 != 本机源 -> 先 switchSource(held) + 等待 preSwitchHoldSettleMs，再 holdHpd") {
        let heldId = UUID()
        let wakingId = UUID()
        let trace = LockedBox<[String]>([])
        let driver = makeTraceDriver(trace)
        let plan = TopologyRebuildPlan.dpAndHdmi(
            dpMonitorId: heldId, dpSource: 29, hdmiMonitorId: wakingId, hdmiTargetSource: 23
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(
                plan: plan,
                driver: driver,
                timing: TopologyRebuildTiming(),
                currentSourceByMonitorId: [heldId: 23, wakingId: 23]
            ) { _ in }
        }
        try trExpectEqual(result, .succeeded)
        let calls = trace.get()
        let heldPrefix = String(heldId.uuidString.prefix(4))
        guard let switchIdx = calls.firstIndex(of: "switch:\(heldPrefix):29"),
              let holdIdx = calls.firstIndex(of: "hold:\(heldPrefix):29") else {
            throw TopologyAssertionFailure(description: "应同时出现预切源与 hold 调用，实际: \(calls)")
        }
        try trExpect(switchIdx < holdIdx, "预切源必须发生在 holdHpd 之前: \(calls)")
        try trExpectEqual(calls[switchIdx + 1], "sleep:\(TopologyRebuildTiming().preSwitchHoldSettleMs)", "切源后应等待握手稳定")
        try trExpectEqual(calls.filter { $0.hasPrefix("switch:\(heldPrefix)") }.count, 1, "持锁屏仅预切一次")
    }

    check("Coordinator 预切源：当前源 == 本机源 或 映射缺省/为空 -> 不预切，调用轨迹保持原样（首个调用即 hold）") {
        let heldId = UUID()
        let wakingId = UUID()
        let plan = TopologyRebuildPlan.dpAndHdmi(
            dpMonitorId: heldId, dpSource: 29, hdmiMonitorId: wakingId, hdmiTargetSource: 23
        )
        let heldPrefix = String(heldId.uuidString.prefix(4))
        for map in [[heldId: 29], [wakingId: 23], [UUID: Int]()] {
            let trace = LockedBox<[String]>([])
            let driver = makeTraceDriver(trace)
            let result = try runAsyncSync {
                await TopologyRebuildCoordinator.run(
                    plan: plan, driver: driver, timing: TopologyRebuildTiming(), currentSourceByMonitorId: map
                ) { _ in }
            }
            try trExpectEqual(result, .succeeded)
            let calls = trace.get()
            try trExpectEqual(calls.first, "hold:\(heldPrefix):29", "不应预切源: \(calls)")
            try trExpect(!calls.contains("switch:\(heldPrefix):29"), "持锁屏不应被切源: \(calls)")
        }
    }

    check("Coordinator 预切源：preSwitchHoldSettleMs = 0 时仅切源不等待") {
        let heldId = UUID()
        let wakingId = UUID()
        let trace = LockedBox<[String]>([])
        let driver = makeTraceDriver(trace)
        let plan = TopologyRebuildPlan.dpAndHdmi(
            dpMonitorId: heldId, dpSource: 29, hdmiMonitorId: wakingId, hdmiTargetSource: 23
        )
        _ = try runAsyncSync {
            await TopologyRebuildCoordinator.run(
                plan: plan,
                driver: driver,
                timing: TopologyRebuildTiming(preSwitchHoldSettleMs: 0),
                currentSourceByMonitorId: [heldId: 23]
            ) { _ in }
        }
        let calls = trace.get()
        let heldPrefix = String(heldId.uuidString.prefix(4))
        try trExpectEqual(calls.first, "switch:\(heldPrefix):29")
        try trExpectEqual(calls[1], "hold:\(heldPrefix):29", "settle=0 时切源后直接 hold")
    }

    // MARK: - 7. P0-2 waitForRestoredDisplaysOnline

    check("waitForRestoredDisplaysOnline：首轮已全部在线 -> 立即返回且零 sleep；空列表直接 true") {
        let sleeps = LockedBox(0)
        let ok = try runAsyncSync {
            await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                displayIds: [3, 4],
                isDisplayOnline: { _ in true },
                sleepMs: { _ in sleeps.withLock { $0 += 1 } }
            )
        }
        try trExpectEqual(ok, true)
        try trExpectEqual(sleeps.get(), 0, "快路径零开销")

        let empty = try runAsyncSync {
            await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                displayIds: [],
                isDisplayOnline: { _ in false },
                sleepMs: { _ in sleeps.withLock { $0 += 1 } }
            )
        }
        try trExpectEqual(empty, true)
        try trExpectEqual(sleeps.get(), 0)
    }

    check("waitForRestoredDisplaysOnline：延迟若干轮后全部上线 -> 返回 true 且等待时长精准") {
        let clock = LockedBox(0)
        let ok = try runAsyncSync {
            await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                displayIds: [3, 4],
                timeoutMs: 2_500,
                pollIntervalMs: 50,
                // 3 号屏 100ms 上线，4 号屏 250ms 上线
                isDisplayOnline: { id in clock.get() >= (id == 3 ? 100 : 250) },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(ok, true)
        try trExpectEqual(clock.get(), 250, "应在最慢屏上线的首个轮询点立刻退出")
    }

    check("waitForRestoredDisplaysOnline：屏幕始终离线 -> 到达 timeoutMs 返回 false；任务取消时提前返回 false") {
        let clock = LockedBox(0)
        let ok = try runAsyncSync {
            await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                displayIds: [3],
                timeoutMs: 500,
                pollIntervalMs: 50,
                isDisplayOnline: { _ in false },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(ok, false)
        try trExpectEqual(clock.get(), 500, "应恰好耗尽 timeoutMs")

        let cancelClock = LockedBox(0)
        let started = DispatchSemaphore(value: 0)
        let done = DispatchSemaphore(value: 0)
        let cancelResult = LockedBox<Bool?>(nil)
        let task = Task.detached {
            let r = await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                displayIds: [3],
                timeoutMs: 60_000,
                pollIntervalMs: 50,
                isDisplayOnline: { _ in false },
                sleepMs: { ms in
                    cancelClock.withLock { $0 += ms }
                    started.signal()
                    try? await Task.sleep(nanoseconds: 20_000_000)
                }
            )
            cancelResult.withLock { $0 = r }
            done.signal()
        }
        try trExpect(started.wait(timeout: .now() + 2.0) == .success, "应进入轮询")
        task.cancel()
        try trExpect(done.wait(timeout: .now() + 2.0) == .success, "取消后应迅速退出")
        try trExpectEqual(cancelResult.get(), false)
        try trExpect(cancelClock.get() < 60_000, "取消后不应继续耗尽超时")
    }

    // MARK: - 8. P2 postReleaseSettleMs

    /// 模拟：持锁期间仅 1 台外接在线；释放后按 `dip` 区间（相对释放时刻）临时掉到 1 台，其余时间 2 台
    func runPostReleaseScenario(
        dip: Range<Int>?,
        timing: TopologyRebuildTiming
    ) throws -> (result: TopologyRebuildPhase, releaseAtMs: Int, endMs: Int) {
        struct SimState {
            var elapsedMs = 0
            var held = false
            var releaseAtMs: Int?
        }
        let hdmiId = UUID()
        let dpId = UUID()
        let state = LockedBox(SimState())
        let driver = TopologyRebuildDriver(
            captureTopology: {
                state.withLock { s in
                    if s.held {
                        return MacTopologySnapshot(externalDisplayIds: [20], activeHdmiCount: 0, activeDpCount: 1)
                    }
                    if let releaseAt = s.releaseAtMs, let dip, dip.contains(s.elapsedMs - releaseAt) {
                        return MacTopologySnapshot(externalDisplayIds: [20], activeHdmiCount: 0, activeDpCount: 1)
                    }
                    return MacTopologySnapshot(externalDisplayIds: [10, 20], activeHdmiCount: 1, activeDpCount: 1)
                }
            },
            holdHpd: { _, _, _ in
                state.withLock { $0.held = true }
                return true
            },
            releaseHpd: { _, _ in
                state.withLock { s in
                    s.held = false
                    s.releaseAtMs = s.elapsedMs
                }
            },
            switchSource: { _, _ in true },
            pulseHpd: { _, _, _ in true },
            sleepMs: { ms in state.withLock { $0.elapsedMs += ms } }
        )
        let plan = TopologyRebuildPlan.hdmiAndDp(
            hdmiMonitorId: hdmiId, hdmiSource: 23, dpMonitorId: dpId, dpTargetSource: 29
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: timing)
        }
        let final = state.get()
        return (result, final.releaseAtMs ?? -1, final.elapsedMs)
    }

    check("postReleaseSettleMs：释放后 +600ms 掉到 1 屏、+1400ms 恢复 2 屏 -> 不会在掉线前提前成功，恢复并稳定 3 拍后才成功") {
        let outcome = try runPostReleaseScenario(dip: 600..<1_400, timing: TopologyRebuildTiming())
        try trExpectEqual(outcome.result, .succeeded)
        let sinceRelease = outcome.endMs - outcome.releaseAtMs
        // 恢复点 +1400，需连续 3 拍（+1400 / +1600 / +1800）才成功
        try trExpectEqual(sinceRelease, 1_800, "应等到双屏恢复并稳定后才成功，实际释放后 \(sinceRelease)ms")

        // 对照：关闭 settle 时旧逻辑会在掉线前（+400ms）误判成功
        let legacy = try runPostReleaseScenario(dip: 600..<1_400, timing: TopologyRebuildTiming(postReleaseSettleMs: 0))
        try trExpectEqual(legacy.result, .succeeded)
        try trExpect(legacy.endMs - legacy.releaseAtMs < 600, "settle=0 复现旧的过早成功: \(legacy.endMs - legacy.releaseAtMs)")
    }

    check("postReleaseSettleMs：整个窗口始终 2 屏 -> 观察满窗口后直接成功；掉线后不恢复则收敛超时失败") {
        let steady = try runPostReleaseScenario(dip: nil, timing: TopologyRebuildTiming())
        try trExpectEqual(steady.result, .succeeded)
        try trExpectEqual(steady.endMs - steady.releaseAtMs, 1_500, "应观察满 postReleaseSettleMs 后成功")

        let neverRecover = try runPostReleaseScenario(dip: 600..<1_000_000, timing: TopologyRebuildTiming())
        guard case .failed(let message) = neverRecover.result else {
            throw TopologyAssertionFailure(description: "掉线不恢复应失败，实际: \(neverRecover.result)")
        }
        try trEqualConvergence(message)
    }

    // MARK: - 9. P1 TopologyRebuildDiagnostics

    check("TopologyRebuildDiagnostics.failureReason：目标端口在可检测集合内却未插入 -> 精准提示显示器与端口") {
        let hdmiId = UUID()
        let dpId = UUID()
        let generic = "generic"

        func candidates(dpPlugged: Set<Int>?, hdmiPlugged: Set<Int>? = nil) -> [TopologyMonitorCandidate] {
            [
                TopologyMonitorCandidate(
                    id: hdmiId, name: "横屏", currentSource: 23, linkedDisplayId: 10, isReachable: true,
                    pluggedPorts: hdmiPlugged
                ),
                TopologyMonitorCandidate(
                    id: dpId, name: "竖屏", currentSource: 29, linkedDisplayId: nil, isReachable: true,
                    pluggedPorts: dpPlugged
                ),
            ]
        }

        let dpPlan = TopologyRebuildPlan.hdmiAndDp(hdmiMonitorId: hdmiId, hdmiSource: 23, dpMonitorId: dpId, dpTargetSource: 29)
        let dpMsg = TopologyRebuildDiagnostics.failureReason(
            plan: dpPlan, candidates: candidates(dpPlugged: [23]), defaultReason: generic
        )
        try trExpect(dpMsg.contains("竖屏") && dpMsg.contains("DP") && dpMsg.contains("视频线"), "DP 未插应精准提示: \(dpMsg)")

        let hdmi1Plan = TopologyRebuildPlan.dpAndHdmi(dpMonitorId: dpId, dpSource: 29, hdmiMonitorId: hdmiId, hdmiTargetSource: 23)
        let hdmi1Msg = TopologyRebuildDiagnostics.failureReason(
            plan: hdmi1Plan, candidates: candidates(dpPlugged: nil, hdmiPlugged: [29]), defaultReason: generic
        )
        try trExpect(hdmi1Msg.contains("横屏") && hdmi1Msg.contains("HDMI 1"), "HDMI 1 未插应精准提示: \(hdmi1Msg)")

        let hdmi2Plan = TopologyRebuildPlan.dpAndHdmi(dpMonitorId: dpId, dpSource: 29, hdmiMonitorId: hdmiId, hdmiTargetSource: 24)
        let hdmi2Msg = TopologyRebuildDiagnostics.failureReason(
            plan: hdmi2Plan, candidates: candidates(dpPlugged: nil, hdmiPlugged: [23, 29]), defaultReason: generic
        )
        try trExpect(hdmi2Msg.contains("横屏") && hdmi2Msg.contains("HDMI 2"), "HDMI 2 未插应精准提示: \(hdmi2Msg)")

        let staggerPlan = TopologyRebuildPlan.dualDpStagger(firstMonitorId: dpId, firstSource: 29, secondMonitorId: hdmiId, secondSource: 29)
        let staggerMsg = TopologyRebuildDiagnostics.failureReason(
            plan: staggerPlan, candidates: candidates(dpPlugged: []), defaultReason: generic
        )
        try trExpect(staggerMsg.contains("竖屏") && staggerMsg.contains("DP"), "双 DP 错峰以 first 为待唤醒屏: \(staggerMsg)")
    }

    check("TopologyRebuildDiagnostics.failureReason：pluggedPorts 未知 / 目标 30 不可检测 / 端口已插入 / 无待唤醒屏 -> 保持通用文案") {
        let hdmiId = UUID()
        let dpId = UUID()
        let generic = "generic"
        func make(dpPlugged: Set<Int>?) -> [TopologyMonitorCandidate] {
            [
                TopologyMonitorCandidate(id: hdmiId, name: "横屏", currentSource: 23, linkedDisplayId: 10, isReachable: true),
                TopologyMonitorCandidate(
                    id: dpId, name: "竖屏", currentSource: 29, linkedDisplayId: nil, isReachable: true,
                    pluggedPorts: dpPlugged
                ),
            ]
        }
        let plan29 = TopologyRebuildPlan.hdmiAndDp(hdmiMonitorId: hdmiId, hdmiSource: 23, dpMonitorId: dpId, dpTargetSource: 29)
        try trExpectEqual(
            TopologyRebuildDiagnostics.failureReason(plan: plan29, candidates: make(dpPlugged: nil), defaultReason: generic),
            generic, "pluggedPorts == nil 应回退通用文案"
        )
        try trExpectEqual(
            TopologyRebuildDiagnostics.failureReason(plan: plan29, candidates: make(dpPlugged: [23, 29]), defaultReason: generic),
            generic, "目标端口已在 pluggedPorts 内应回退通用文案"
        )
        let plan30 = TopologyRebuildPlan.hdmiAndDp(hdmiMonitorId: hdmiId, hdmiSource: 23, dpMonitorId: dpId, dpTargetSource: 30)
        try trExpectEqual(
            TopologyRebuildDiagnostics.failureReason(plan: plan30, candidates: make(dpPlugged: [23]), defaultReason: generic),
            generic, "目标 30 (USB-C) 不可检测应回退通用文案"
        )
        try trExpectEqual(
            TopologyRebuildDiagnostics.failureReason(
                plan: .insufficientMonitors(reason: "x"), candidates: make(dpPlugged: []), defaultReason: generic
            ),
            generic
        )
        try trExpectEqual(
            TopologyRebuildDiagnostics.failureReason(plan: plan29, candidates: [], defaultReason: generic),
            generic, "候选缺失应回退通用文案"
        )
    }

    check("TopologyRebuildDiagnostics.describe：规划日志含 src / locked / plugged，未知值以 - 表示") {
        let text = TopologyRebuildDiagnostics.describe(candidates: [
            TopologyMonitorCandidate(
                id: UUID(), name: "竖屏", currentSource: 29, linkedDisplayId: 1, isReachable: true,
                lockedLocalPort: 29, pluggedPorts: [29, 23]
            ),
            TopologyMonitorCandidate(id: UUID(), name: "横屏", currentSource: nil, linkedDisplayId: nil, isReachable: true),
            TopologyMonitorCandidate(
                id: UUID(), name: "空", currentSource: 23, linkedDisplayId: nil, isReachable: true,
                lockedLocalPort: 23, pluggedPorts: []
            ),
        ])
        try trExpectEqual(text, "[竖屏(src=29,locked=29,plugged=23/29), 横屏(src=-,locked=-,plugged=-), 空(src=23,locked=23,plugged=none)]")
    }

    // MARK: - 10. Loop 2A：alreadyConverged 短路、directWakeSingle 无损唤醒与 borrowedPeerRestoreTarget

    check("alreadyConverged：双本机屏均在线 (ext=[2, 3], hdmi=1, dp=1) -> 短路成功且零 hold/release/switch/pulse") {
        let idA = UUID()
        let idB = UUID()
        let candidates = [
            TopologyMonitorCandidate(
                id: idA, name: "横屏", currentSource: 23, linkedDisplayId: 2, isReachable: true,
                expectedOwnership: .local, isDisplayOnlineAndActive: true
            ),
            TopologyMonitorCandidate(
                id: idB, name: "竖屏", currentSource: 29, linkedDisplayId: 3, isReachable: true,
                expectedOwnership: .local, isDisplayOnlineAndActive: true
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [2, 3], activeHdmiCount: 1, activeDpCount: 1)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(plan, .alreadyConverged(onlineLocalMonitorIds: [idA, idB]))
        try trExpect(TopologyRebuildDiagnostics.wakingTarget(of: plan) == nil, "alreadyConverged 无待唤醒屏")
        try trExpect(TopologyRolePlanner.borrowedPeerRestoreTarget(for: plan, candidates: candidates) == nil, "alreadyConverged 无借用屏")

        // 未显式标注 expectedOwnership 时，extCount >= 2 亦须短路
        let unspecifiedCandidates = [
            TopologyMonitorCandidate(id: idA, name: "横屏", currentSource: 23, linkedDisplayId: nil, isReachable: true),
            TopologyMonitorCandidate(id: idB, name: "竖屏", currentSource: 29, linkedDisplayId: nil, isReachable: true),
        ]
        try trExpectEqual(
            TopologyRolePlanner.plan(candidates: unspecifiedCandidates, snapshot: snapshot),
            .alreadyConverged(onlineLocalMonitorIds: [idA, idB])
        )

        let counts = LockedBox((hold: 0, release: 0, sw: 0, pulse: 0, sleep: 0))
        let phaseBox = LockedBox<[TopologyRebuildPhase]>([])
        let driver = TopologyRebuildDriver(
            captureTopology: { snapshot },
            holdHpd: { _, _, _ in counts.withLock { $0.hold += 1 }; return true },
            releaseHpd: { _, _ in counts.withLock { $0.release += 1 } },
            switchSource: { _, _ in counts.withLock { $0.sw += 1 }; return true },
            pulseHpd: { _, _, _ in counts.withLock { $0.pulse += 1 }; return true },
            sleepMs: { _ in counts.withLock { $0.sleep += 1 } }
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default) { phase in
                phaseBox.withLock { $0.append(phase) }
            }
        }
        let phases = phaseBox.get()
        let c = counts.get()
        try trExpectEqual(result, .succeeded)
        try trExpectEqual(phases, [.succeeded])
        try trExpectEqual(c.hold, 0, "alreadyConverged 禁止 holdHpd")
        try trExpectEqual(c.release, 0, "alreadyConverged 禁止 releaseHpd")
        try trExpectEqual(c.sw, 0, "alreadyConverged 禁止 switchSource")
        try trExpectEqual(c.pulse, 0, "alreadyConverged 禁止 pulseHpd")
        try trExpectEqual(c.sleep, 0, "alreadyConverged 零等待")
    }

    check("alreadyConverged：1 台 .local 在线 + 1 台 .peer 在 Windows -> 短路且绝不触碰 Windows 屏") {
        let peerId = UUID()
        let localId = UUID()
        let candidates = [
            TopologyMonitorCandidate(
                id: peerId, name: "Windows 横屏", currentSource: 23, linkedDisplayId: 2, isReachable: true,
                expectedOwnership: .peer(returnSourceId: 23), isDisplayOnlineAndActive: false
            ),
            TopologyMonitorCandidate(
                id: localId, name: "Mac 竖屏", currentSource: 29, linkedDisplayId: 3, isReachable: true,
                expectedOwnership: .local, isDisplayOnlineAndActive: nil
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [3], activeHdmiCount: 0, activeDpCount: 1)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(plan, .alreadyConverged(onlineLocalMonitorIds: [localId]))

        let touched = LockedBox<[UUID]>([])
        let driver = TopologyRebuildDriver(
            captureTopology: { snapshot },
            holdHpd: { id, _, _ in touched.withLock { $0.append(id) }; return true },
            releaseHpd: { id, _ in touched.withLock { $0.append(id) } },
            switchSource: { id, _ in touched.withLock { $0.append(id) }; return true },
            pulseHpd: { id, _, _ in touched.withLock { $0.append(id) }; return true },
            sleepMs: { _ in }
        )
        let result = try runAsyncSync {
            await TopologyRebuildCoordinator.run(plan: plan, driver: driver, timing: .default)
        }
        try trExpectEqual(result, .succeeded)
        try trExpectEqual(touched.get(), [], "绝不能触碰 Windows 屏或在线本机屏")
    }

    check("directWakeSingle：1 台 .local 离线 + 1 台 .peer 在 Windows (ext=[]) -> 无损直醒且零 hold/release") {
        let peerId = UUID()
        let localId = UUID()
        let candidates = [
            TopologyMonitorCandidate(
                id: peerId, name: "Windows 横屏", currentSource: 23, linkedDisplayId: nil, isReachable: true,
                expectedOwnership: .peer(returnSourceId: 23), isDisplayOnlineAndActive: false
            ),
            TopologyMonitorCandidate(
                id: localId, name: "Mac 竖屏", currentSource: 23, linkedDisplayId: 3, isReachable: true,
                lockedLocalPort: 29, expectedOwnership: .local, isDisplayOnlineAndActive: false
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [], activeHdmiCount: 0, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(plan, .directWakeSingle(monitorId: localId, targetSource: 29))
        let wakeTarget = TopologyRebuildDiagnostics.wakingTarget(of: plan)
        try trExpect(wakeTarget?.monitorId == localId && wakeTarget?.source == 29, "wakingTarget 应指向单屏直醒目标")
        try trExpect(TopologyRolePlanner.borrowedPeerRestoreTarget(for: plan, candidates: candidates) == nil, "directWakeSingle 无借用屏")

        struct DirectState {
            var elapsedMs = 0
            var pulsed = false
            var holdCount = 0
            var releaseCount = 0
            var switchCalls: [(UUID, Int)] = []
            var pulseCalls: [(UUID, Int, Int)] = []
            var phases: [TopologyRebuildPhase] = []
        }

        // 场景 A：当前源 == 目标源（深睡 DP 屏）-> 首拍即发 pulseHpd 唤醒
        let stateA = LockedBox(DirectState())
        let driverA = TopologyRebuildDriver(
            captureTopology: {
                let up = stateA.get().pulsed
                return MacTopologySnapshot(externalDisplayIds: up ? [3] : [], activeHdmiCount: 0, activeDpCount: up ? 1 : 0)
            },
            holdHpd: { _, _, _ in stateA.withLock { $0.holdCount += 1 }; return true },
            releaseHpd: { _, _ in stateA.withLock { $0.releaseCount += 1 } },
            switchSource: { id, src in stateA.withLock { $0.switchCalls.append((id, src)) }; return true },
            pulseHpd: { id, src, ms in
                stateA.withLock { s in
                    s.pulseCalls.append((id, src, ms))
                    s.pulsed = true
                }
                return true
            },
            sleepMs: { ms in stateA.withLock { $0.elapsedMs += ms } }
        )
        let resultA = try runAsyncSync {
            await TopologyRebuildCoordinator.run(
                plan: plan,
                driver: driverA,
                timing: .default,
                currentSourceByMonitorId: [localId: 29]
            ) { phase in
                stateA.withLock { $0.phases.append(phase) }
            }
        }
        let finalA = stateA.get()
        try trExpectEqual(resultA, .succeeded)
        try trExpectEqual(finalA.holdCount, 0, "directWakeSingle 禁止 holdHpd")
        try trExpectEqual(finalA.releaseCount, 0, "directWakeSingle 禁止 releaseHpd")
        try trExpectEqual(finalA.switchCalls.count, 1)
        try trExpectEqual(finalA.switchCalls[0].0, localId)
        try trExpectEqual(finalA.switchCalls[0].1, 29)
        try trExpectEqual(finalA.pulseCalls.count, 1)
        try trExpectEqual(finalA.pulseCalls[0].0, localId)
        try trExpectEqual(finalA.pulseCalls[0].1, 29)
        try trExpectEqual(finalA.pulseCalls[0].2, 800)
        try trExpectEqual(finalA.phases, [.wakingDpDisplay, .waitingDpEnumeration, .succeeded])

        // 场景 B：当前源 != 目标源且持续离线 -> 等到 dpRepulseAfterMs 补发 1 次脉冲后上线
        let stateB = LockedBox(DirectState())
        let driverB = TopologyRebuildDriver(
            captureTopology: {
                let up = stateB.get().pulsed
                return MacTopologySnapshot(externalDisplayIds: up ? [3] : [], activeHdmiCount: 0, activeDpCount: up ? 1 : 0)
            },
            holdHpd: { _, _, _ in stateB.withLock { $0.holdCount += 1 }; return true },
            releaseHpd: { _, _ in stateB.withLock { $0.releaseCount += 1 } },
            switchSource: { id, src in stateB.withLock { $0.switchCalls.append((id, src)) }; return true },
            pulseHpd: { id, src, ms in
                stateB.withLock { s in
                    s.pulseCalls.append((id, src, ms))
                    s.pulsed = true
                }
                return true
            },
            sleepMs: { ms in stateB.withLock { $0.elapsedMs += ms } }
        )
        let resultB = try runAsyncSync {
            await TopologyRebuildCoordinator.run(
                plan: plan,
                driver: driverB,
                timing: .default,
                currentSourceByMonitorId: [localId: 23]
            )
        }
        let finalB = stateB.get()
        try trExpectEqual(resultB, .succeeded)
        try trExpectEqual(finalB.holdCount, 0)
        try trExpectEqual(finalB.releaseCount, 0)
        try trExpectEqual(finalB.pulseCalls.count, 1)
        try trExpect(finalB.elapsedMs >= TopologyRebuildTiming.default.dpRepulseAfterMs, "非同源应在 dpRepulseAfterMs 后补脉冲")
    }

    check("borrowedPeerRestoreTarget：借用在线 .peer(returnSourceId: 23) 屏幕拉起离线 .local 屏 -> 精准识别归还目标") {
        let peerId = UUID()
        let localId = UUID()
        let candidates = [
            TopologyMonitorCandidate(
                id: peerId, name: "横屏（异机屏在 Mac 在线）", currentSource: 23, linkedDisplayId: 2, isReachable: true,
                expectedOwnership: .peer(returnSourceId: 23)
            ),
            TopologyMonitorCandidate(
                id: localId, name: "竖屏（本机屏离线）", currentSource: 29, linkedDisplayId: 3, isReachable: true,
                expectedOwnership: .local
            ),
        ]
        let snapshot = MacTopologySnapshot(externalDisplayIds: [2], activeHdmiCount: 1, activeDpCount: 0)
        let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: snapshot)
        try trExpectEqual(
            plan,
            .hdmiAndDp(hdmiMonitorId: peerId, hdmiSource: 23, dpMonitorId: localId, dpTargetSource: 29)
        )
        try trExpectEqual(
            TopologyRolePlanner.borrowedPeerRestoreTarget(for: plan, candidates: candidates),
            TopologyRolePlanner.BorrowedPeerRestoreTarget(monitorId: peerId, returnPeerSourceId: 23)
        )

        // 若 .local 离线（linkedDisplayId 仍指旧 ID 99），而 .peer 占用唯一在线 displayId 2 -> 绝不误判 alreadyConverged
        let staleLocalCandidates = [
            TopologyMonitorCandidate(
                id: peerId, name: "横屏", currentSource: 23, linkedDisplayId: 2, isReachable: true,
                expectedOwnership: .peer(returnSourceId: 23)
            ),
            TopologyMonitorCandidate(
                id: localId, name: "竖屏", currentSource: 29, linkedDisplayId: 99, isReachable: true,
                expectedOwnership: .local
            ),
        ]
        let stalePlan = TopologyRolePlanner.plan(candidates: staleLocalCandidates, snapshot: snapshot)
        try trExpectEqual(
            stalePlan,
            .hdmiAndDp(hdmiMonitorId: peerId, hdmiSource: 23, dpMonitorId: localId, dpTargetSource: 29)
        )
        try trExpectEqual(
            TopologyRolePlanner.borrowedPeerRestoreTarget(for: stalePlan, candidates: staleLocalCandidates),
            TopologyRolePlanner.BorrowedPeerRestoreTarget(monitorId: peerId, returnPeerSourceId: 23)
        )
    }

    // MARK: - 11. Loop 1：LocalSwitchWakeMonitor

    check("LocalSwitchWakeMonitor 场景 A：超时仍离线 -> 精准补发 1 次 800ms HPD pulse") {
        let clock = LockedBox(0)
        let pulses = LockedBox<[Int]>([])
        let outcome = try runAsyncSync {
            await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                isDisplayOnlineAndActive: { false },
                isSoftDisconnected: { false },
                isTopologyRebuildActive: { false },
                sendHpdPulse: { holdMs in
                    pulses.withLock { $0.append(holdMs) }
                    return true
                },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(outcome, .pulsedHpd(succeeded: true, waitedMs: LocalSwitchWakeMonitor.defaultTimeoutMs))
        try trExpectEqual(pulses.get(), [LocalSwitchWakeMonitor.defaultPulseHoldMs])
        try trExpectEqual(clock.get(), LocalSwitchWakeMonitor.defaultTimeoutMs)
    }

    check("LocalSwitchWakeMonitor 场景 B：窗口中途上线 -> 返回 cameOnline 且零 HPD pulse") {
        let clock = LockedBox(0)
        let pulses = LockedBox(0)
        let outcome = try runAsyncSync {
            await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                isDisplayOnlineAndActive: { clock.get() >= 450 },
                isSoftDisconnected: { false },
                isTopologyRebuildActive: { false },
                sendHpdPulse: { _ in
                    pulses.withLock { $0 += 1 }
                    return true
                },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(outcome, .cameOnline(waitedMs: 450))
        try trExpectEqual(pulses.get(), 0)
    }

    check("LocalSwitchWakeMonitor 场景 C：窗口中途软断开 -> 返回 skippedSoftDisconnected 且零 HPD pulse") {
        let clock = LockedBox(0)
        let pulses = LockedBox(0)
        let outcome = try runAsyncSync {
            await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                isDisplayOnlineAndActive: { false },
                isSoftDisconnected: { clock.get() >= 300 },
                isTopologyRebuildActive: { false },
                sendHpdPulse: { _ in
                    pulses.withLock { $0 += 1 }
                    return true
                },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(outcome, .skippedSoftDisconnected)
        try trExpectEqual(pulses.get(), 0)
    }

    check("LocalSwitchWakeMonitor 场景 D：拓扑重建启动或 Task 取消 -> 返回 cancelled 且零 HPD pulse") {
        let clock = LockedBox(0)
        let pulses = LockedBox(0)
        let rebuildOutcome = try runAsyncSync {
            await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                isDisplayOnlineAndActive: { false },
                isSoftDisconnected: { false },
                isTopologyRebuildActive: { clock.get() >= 300 },
                sendHpdPulse: { _ in
                    pulses.withLock { $0 += 1 }
                    return true
                },
                sleepMs: { ms in clock.withLock { $0 += ms } }
            )
        }
        try trExpectEqual(rebuildOutcome, .cancelled)
        try trExpectEqual(pulses.get(), 0)

        let started = DispatchSemaphore(value: 0)
        let done = DispatchSemaphore(value: 0)
        let taskOutcome = LockedBox<LocalSwitchWakeOutcome?>(nil)
        let task = Task.detached {
            let r = await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                timeoutMs: 60_000,
                pollIntervalMs: 50,
                isDisplayOnlineAndActive: { false },
                isSoftDisconnected: { false },
                isTopologyRebuildActive: { false },
                sendHpdPulse: { _ in
                    pulses.withLock { $0 += 1 }
                    return true
                },
                sleepMs: { _ in
                    started.signal()
                    try? await Task.sleep(nanoseconds: 20_000_000)
                }
            )
            taskOutcome.withLock { $0 = r }
            done.signal()
        }
        try trExpect(started.wait(timeout: .now() + 2.0) == .success, "应进入监护轮询")
        task.cancel()
        try trExpect(done.wait(timeout: .now() + 2.0) == .success, "取消后应迅速退出")
        try trExpectEqual(taskOutcome.get(), .cancelled)
        try trExpectEqual(pulses.get(), 0)
    }

    if failed > 0 {
        fputs("❌ TopologyRebuildTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 TopologyRebuild 单元测试通过")
    }
}
