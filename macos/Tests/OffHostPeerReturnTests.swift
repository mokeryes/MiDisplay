import CoreGraphics
import Foundation

private struct OffHostPeerReturnTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func prExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw OffHostPeerReturnTestFailure(description: message)
    }
}

private func prExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw OffHostPeerReturnTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func prExpectApprox(_ actual: TimeInterval?, _ expected: TimeInterval, tolerance: TimeInterval = 1e-6, _ message: String = "") throws {
    guard let actual else {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw OffHostPeerReturnTestFailure(description: "\(prefix)expected \(expected), got nil")
    }
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw OffHostPeerReturnTestFailure(description: "\(prefix)expected \(expected) (±\(tolerance)), got \(actual)")
    }
}

private func prMakeBuiltinDisplay(id: CGDirectDisplayID = 1, isActive: Bool = true) -> SystemDisplayInfo {
    SystemDisplayInfo(
        id: id,
        name: "内置显示器",
        isBuiltin: true,
        isActive: isActive,
        isOnline: isActive,
        isMain: isActive,
        width: isActive ? 3024 : 0,
        height: isActive ? 1964 : 0
    )
}

private func prMakeSmartDisplay(
    id: CGDirectDisplayID = 2,
    name: String = "Shared Smart Display",
    isActive: Bool = true,
    uuid: String = "UUID-2D24C628"
) -> SystemDisplayInfo {
    SystemDisplayInfo(
        id: id,
        name: name,
        isBuiltin: false,
        isActive: isActive,
        isOnline: true,
        isMain: false,
        width: isActive ? 3840 : 0,
        height: isActive ? 2160 : 0,
        refreshRateHz: 160,
        vendorId: 0x61A9,
        modelId: 0x27B3,
        displayUUID: uuid,
        transportFamily: .dp,
        isConfirmedDpDownstream: true
    )
}

func runOffHostPeerReturnTests() {
    setbuf(stdout, nil)
    print("OffHostPeerReturnTests:")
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

    check("对端 0x11 切回本机立即生效并屏蔽陈旧远端源直到 TTL 截止点") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()

        // 切回前存在待决的异机软断开防抖计时，必须被 notePeerInitiatedReturnToLocal 清理
        let staleSnapshot = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            lockedLocalPort: 24
        )
        _ = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [staleSnapshot]),
            state: &state,
            now: 99.5
        )
        try prExpect(state.pendingOffHostByMonitorId[monId] != nil, "应先建立待决防抖窗口")

        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 100.0
        )
        try prExpectEqual(state.pendingOffHostByMonitorId[monId], nil, "记录切回宽限应立即清理旧 pendingOffHost")
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: staleSnapshot, in: state, now: 100.1),
            false,
            "宽限期内陈旧源 29 不应误报为异机"
        )

        let eval1 = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [staleSnapshot]),
            state: &state,
            now: 100.5
        )
        try prExpectEqual(eval1.actions, [])
        try prExpectEqual(state.pendingOffHostByMonitorId[monId], nil)
        try prExpectApprox(eval1.nextWakeupDelay, 3.5, "唤醒延迟应指向 104.0 TTL 截止点")

        let eval2 = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [staleSnapshot]),
            state: &state,
            now: 102.0
        )
        try prExpectEqual(eval2.actions, [])
        try prExpectEqual(state.pendingOffHostByMonitorId[monId], nil)
        try prExpectApprox(eval2.nextWakeupDelay, 2.0, "唤醒延迟应继续指向 104.0 TTL 截止点")
    }

    check("硬件确认切回本机源后立即清除宽限，随后物理 OSD 切走必须立刻恢复检测与软断开") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()
        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 100.0
        )

        let confirmedLocal = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 24,
            lockedLocalPort: 24
        )
        let evalLocal = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [confirmedLocal]),
            state: &state,
            now: 101.5
        )
        try prExpectEqual(evalLocal.actions, [])
        try prExpectEqual(evalLocal.nextWakeupDelay, nil)
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil, "硬件确认到本机源 24 后必须立即移除宽限记录")

        // 仍在原 4.0s 窗口内，用户按显示器物理 OSD 切回 29 -> 必须立刻生效
        let osdAway = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: osdAway, in: state, now: 102.0),
            true
        )

        let evalStartDebounce = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [osdAway]),
            state: &state,
            now: 102.0
        )
        try prExpectEqual(evalStartDebounce.actions, [])
        try prExpectApprox(evalStartDebounce.nextWakeupDelay, 0.9)

        let evalDisconnect = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [osdAway]),
            state: &state,
            now: 102.9
        )
        try prExpectEqual(
            evalDisconnect.actions,
            [.disconnect(monitorId: monId, displayId: 2, localPort: 24, remoteSource: 29)]
        )
    }

    check("宽限期未收到本机确认且 TTL 过期后自动恢复异机判定与 900ms 防抖软断开") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()
        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 100.0
        )

        let stillStale = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: stillStale, in: state, now: 104.1),
            true
        )

        let evalExpired = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [stillStale]),
            state: &state,
            now: 104.1
        )
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil, "TTL 过期后必须清理宽限记录")
        try prExpectEqual(evalExpired.actions, [])
        try prExpectApprox(evalExpired.nextWakeupDelay, 0.9)

        let evalDisconnected = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [stillStale]),
            state: &state,
            now: 105.0
        )
        try prExpectEqual(
            evalDisconnected.actions,
            [.disconnect(monitorId: monId, displayId: 2, localPort: 24, remoteSource: 29)]
        )
    }

    check("宽限期内硬件上报不同于 staleSourceAtReturn 的新远端源时宽限立即失效") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()
        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 100.0
        )

        let newRemoteSource = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 30,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: newRemoteSource, in: state, now: 100.8),
            true
        )

        let evalNewRemote = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [newRemoteSource]),
            state: &state,
            now: 100.8
        )
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil)
        try prExpectEqual(evalNewRemote.actions, [])
        try prExpectApprox(evalNewRemote.nextWakeupDelay, 0.9)

        let evalDisconnected = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [newRemoteSource]),
            state: &state,
            now: 101.7
        )
        try prExpectEqual(
            evalDisconnected.actions,
            [.disconnect(monitorId: monId, displayId: 2, localPort: 24, remoteSource: 30)]
        )
    }

    check("无宽限时的物理 OSD 手动切走回归保护（不受物理拓扑与活跃标志压制）") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()

        let osdSwitchSnapshot = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            lockedLocalPort: 24,
            isPhysicalTopologyActiveOnLocal: true,
            isLinkedDisplayPhysicallyActive: true
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: osdSwitchSnapshot, in: state, now: 100.0),
            true
        )
        // 验证两参数调用保持源码兼容
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: osdSwitchSnapshot, in: state),
            true
        )

        let evalStart = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [osdSwitchSnapshot]),
            state: &state,
            now: 100.0
        )
        try prExpectEqual(evalStart.actions, [])
        try prExpectApprox(evalStart.nextWakeupDelay, 0.9)

        let evalFire = OffHostDisconnectPolicy.evaluate(
            .init(currentDisplays: displays, monitors: [osdSwitchSnapshot]),
            state: &state,
            now: 100.9
        )
        try prExpectEqual(
            evalFire.actions,
            [.disconnect(monitorId: monId, displayId: 2, localPort: 24, remoteSource: 29)]
        )
    }

    check("边界情况：切换目标指向异机立即失效、staleSourceAtReturn 为 nil 时宽限生效、手动关闭与关闭总开关清理宽限、离线滞后压制") {
        let monId = UUID()
        let displays = [prMakeBuiltinDisplay(), prMakeSmartDisplay()]
        var state = OffHostDisconnectState()

        // 1. staleSourceAtReturn == nil 时任意待刷新状态均视为宽限生效；currentSource == nil 同样生效
        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: nil,
            now: 10.0
        )
        let pendingAny = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: pendingAny, in: state, now: 10.2),
            false
        )
        let pendingNil = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: nil,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: pendingNil, in: state, now: 10.3),
            false
        )

        // 2. 离线但 peerConfirmedActiveOnPeer 尚未清除时，宽限期内不误报异机
        let offlinePeerLag = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: false,
            currentSource: 29,
            lockedLocalPort: 24,
            peerConfirmedActiveOnPeer: true
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: offlinePeerLag, in: state, now: 10.4),
            false
        )

        // 3. switchingTargetSource 明确指向异机 23 时不压制，并清理宽限
        let explicitSwitchAway = OffHostMonitorSnapshot(
            monitorId: monId,
            linkedDisplayId: 2,
            isOnline: true,
            currentSource: 29,
            switchingTargetSource: 23,
            lockedLocalPort: 24
        )
        try prExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(for: explicitSwitchAway, in: state, now: 10.5),
            true
        )
        state.reconcilePeerReturnGrace(for: explicitSwitchAway, effectiveLocalPort: 24, now: 10.5)
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil)

        // 4. 手动关屏与关闭总开关均会清理宽限记录
        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 20.0
        )
        state.noteUserManualDisable(monitorId: monId)
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil)

        state.notePeerInitiatedReturnToLocal(
            monitorId: monId,
            expectedLocalPort: 24,
            staleSourceAtReturn: 29,
            now: 30.0
        )
        _ = OffHostDisconnectPolicy.evaluate(
            .init(featureEnabled: false, currentDisplays: displays, monitors: [pendingAny]),
            state: &state,
            now: 30.1
        )
        try prExpectEqual(state.peerReturnToLocalByMonitorId[monId], nil)
    }

    if failed > 0 {
        fputs("❌ OffHostPeerReturnTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 OffHostPeerReturn 单元测试通过")
    }
}
