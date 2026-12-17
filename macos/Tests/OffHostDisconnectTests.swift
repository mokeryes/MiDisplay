import CoreGraphics
import Foundation

private struct OffHostTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func ohExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw OffHostTestFailure(description: message)
    }
}

private func ohExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw OffHostTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func ohMakeSmartDisplay(
    id: CGDirectDisplayID,
    name: String = "Redmi G Pro 27U",
    isActive: Bool,
    isOnline: Bool = true,
    isMain: Bool = false,
    uuid: String,
    transport: DisplayTransportFamily? = .dp
) -> SystemDisplayInfo {
    SystemDisplayInfo(
        id: id,
        name: name,
        isBuiltin: false,
        isActive: isActive,
        isOnline: isOnline,
        isMain: isMain,
        width: isActive ? 3840 : 0,
        height: isActive ? 2160 : 0,
        refreshRateHz: 160,
        vendorId: 0x61A9,
        modelId: 0x27B3,
        displayUUID: uuid,
        transportFamily: transport,
        isConfirmedDpDownstream: transport == .dp
    )
}

private func ohMakeBuiltinDisplay(id: CGDirectDisplayID = 1, isActive: Bool) -> SystemDisplayInfo {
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

func runOffHostDisconnectTests() {
    setbuf(stdout, nil)
    print("OffHostDisconnectPolicy & EDID Caching:")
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

    // 1. EDID 缓存在软断开期间保持智能屏身份，防止退化为虚拟屏丢失绑定与租约
    check("软断开期间 EDID 缓存恢复：CoreGraphics 返回 0 / 0xFFFFFFFF / unkn 时保持 isSmartMonitor 与 UUID 绑定") {
        // 活跃时缓存真实 Redmi G Pro 27U EDID (0x61A9:0x27B3)
        let live = DisplayPowerPolicy.resolveVendorAndModel(
            sanitizedVendorId: 0x61A9,
            sanitizedModelId: 0x27B3,
            isBuiltin: false,
            isActive: true,
            isTrackedDisabled: false,
            cachedVendorId: nil,
            cachedModelId: nil
        )
        try ohExpectEqual(live.vendorId, 0x61A9)
        try ohExpectEqual(live.modelId, 0x27B3)
        try ohExpectEqual(live.updatedCachedVendorId, 0x61A9)
        try ohExpectEqual(live.updatedCachedModelId, 0x27B3)

        // 软关闭后 WindowServer 摘除管线（rawActive < 0 -> sanitize 为 0,0，infoDict = nil）
        let detachedClean = DisplayPowerPolicy.sanitizeVendorAndModel(
            rawCGBuiltin: 0,
            rawCGActive: -1,
            vendorId: 0xFFFF_FFFF,
            modelId: 0xFFFF_FFFF
        )
        try ohExpectEqual(detachedClean.vendorId, 0)
        try ohExpectEqual(detachedClean.modelId, 0)

        let restoredFromZero = DisplayPowerPolicy.resolveVendorAndModel(
            sanitizedVendorId: detachedClean.vendorId,
            sanitizedModelId: detachedClean.modelId,
            isBuiltin: false,
            isActive: false,
            isTrackedDisabled: true,
            cachedVendorId: live.updatedCachedVendorId,
            cachedModelId: live.updatedCachedModelId
        )
        try ohExpectEqual(restoredFromZero.vendorId, 0x61A9)
        try ohExpectEqual(restoredFromZero.modelId, 0x27B3)

        // 软关闭期间即使 CoreGraphics 返回 'unkn' (0x756e6b6e)，仍保持缓存的真实 EDID，不污染缓存
        let restoredFromUnkn = DisplayPowerPolicy.resolveVendorAndModel(
            sanitizedVendorId: 0x756e_6b6e,
            sanitizedModelId: 0,
            isBuiltin: false,
            isActive: false,
            isTrackedDisabled: true,
            cachedVendorId: restoredFromZero.updatedCachedVendorId,
            cachedModelId: restoredFromZero.updatedCachedModelId
        )
        try ohExpectEqual(restoredFromUnkn.vendorId, 0x61A9)
        try ohExpectEqual(restoredFromUnkn.modelId, 0x27B3)

        // infoDict 为 nil（hasIODisplayLocation == false）时，凭恢复的第三方 EDID 仍识别为真实物理智能屏
        let flags = DisplayPowerPolicy.classifyDisplayFlags(
            isBuiltin: false,
            isVirtualDeviceFlag: false,
            isAirPlayFlag: false,
            isDfrFlag: false,
            hasIODisplayLocation: false,
            vendorId: restoredFromZero.vendorId,
            modelId: restoredFromZero.modelId
        )
        try ohExpectEqual(flags.isVirtual, false)
        try ohExpectEqual(flags.isAirPlay, false)

        let softDisabledInfo = SystemDisplayInfo(
            id: 2,
            name: "Redmi G Pro 27U",
            isBuiltin: false,
            isActive: false,
            isOnline: false,
            isMain: false,
            width: 0,
            height: 0,
            isVirtual: flags.isVirtual,
            isAirPlay: flags.isAirPlay,
            vendorId: restoredFromZero.vendorId,
            modelId: restoredFromZero.modelId,
            displayUUID: "UUID-MON-A",
            transportFamily: .dp
        )
        try ohExpectEqual(softDisabledInfo.isSmartMonitor, true)

        let monId = UUID()
        let mapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: [ohMakeBuiltinDisplay(isActive: true), softDisabledInfo],
            monitors: [.init(monitorId: monId, displayName: "主屏", linkedDisplayId: 2, linkedDisplayUUID: "UUID-MON-A")]
        )
        try ohExpectEqual(mapping.displayIdByMonitorId[monId], 2)

        // 若某活跃虚拟屏（非软关闭）复用了该 DisplayID 且无厂商 EDID，自动清空旧缓存避免误判
        let reusedByVirtual = DisplayPowerPolicy.resolveVendorAndModel(
            sanitizedVendorId: 0,
            sanitizedModelId: 0,
            isBuiltin: false,
            isActive: true,
            isTrackedDisabled: false,
            cachedVendorId: 0x61A9,
            cachedModelId: 0x27B3
        )
        try ohExpectEqual(reusedByVirtual.vendorId, 0)
        try ohExpectEqual(reusedByVirtual.updatedCachedVendorId, nil)
    }

    // 2. 端口租约钉住：自动软断开关闭 Mac DP 输出导致 tv_input 无信号时绝不误发 clear
    check("PortHost 租约保持：软断开期间维持钉住链路与本机端口，绝不误入 Rule 1 发送 clear") {
        let winLease = PortHostLease(port: 23, os: .win, hostId: "BEEF1234", uptimeSec: 100)
        let ownLease = PortHostLease(port: 29, os: .mac, hostId: "CAFE0001", uptimeSec: 95)
        // 模拟软断开后显示器仅检测到 HDMI1(23) 有信号，但软断开钉住逻辑将 29 并入 effectivePlugged
        let effectivePlugged: Set<Int> = Set([23]).union([29])
        let output = PortHostAttributionEngine.evaluate(.init(
            localHostId: "CAFE0001",
            localOS: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 23,
            lockedLocalPort: 29,
            rawLeases: [winLease, ownLease],
            pluggedPorts: effectivePlugged,
            supportedPorts: [23, 24, 29],
            allowDpToHdmiFallback: false
        ))
        try ohExpectEqual(output.lockedLocalPort, 29)
        try ohExpectEqual(output.action, .claim(source: 29))
        try ohExpectEqual(output.portHosts[29], .mac)
        try ohExpectEqual(output.portHosts[23], .win)
    }

    // 3. 归属判定、900ms 防抖断开、OSD 轮询防抖重置、0ms 立即重连与未知端口 fail-open
    check("归属与动作规划：900ms 防抖软断开、OSD 切口重置计时、乐观/远端切回 0ms 立即重连与未知端口 fail-open") {
        let monId = UUID()
        let builtin = ohMakeBuiltinDisplay(isActive: true)
        let extActive = ohMakeSmartDisplay(id: 2, isActive: true, uuid: "UUID-A")
        let extInactive = ohMakeSmartDisplay(id: 2, isActive: false, uuid: "UUID-A")
        var state = OffHostDisconnectState()

        // (a) lockedLocalPort == nil 时严格 fail-open：即使在 HDMI1(23) 满 5 秒也绝不软断开
        let noLock0 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: nil)]
            ),
            state: &state,
            now: 0.0
        )
        try ohExpectEqual(noLock0.actions, [])
        try ohExpectEqual(noLock0.nextWakeupDelay, nil)
        let noLock5 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: nil)]
            ),
            state: &state,
            now: 5.0
        )
        try ohExpectEqual(noLock5.actions, [])

        // (b) 非法输入源（如 Android 主页 0 或 nil）绝不软断开
        let invalidSrc = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 0, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 6.0
        )
        try ohExpectEqual(invalidSrc.actions, [])

        // (c) 模拟显示器 OSD 连续按键切口：t=10.0 切到 23，t=10.5 切到 24（重置 900ms），t=11.0 切回 29 -> 全程 0 次断开
        let osd1 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 10.0
        )
        try ohExpectEqual(osd1.actions, [])
        try ohExpect((osd1.nextWakeupDelay ?? 0) > 0.89 && (osd1.nextWakeupDelay ?? 0) <= 0.90, "应调度 0.9s 防抖")

        let osd2 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 24, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 10.5
        )
        try ohExpectEqual(osd2.actions, [])
        try ohExpect((osd2.nextWakeupDelay ?? 0) > 0.89, "切换至新异机端口应重新计算 0.9s 稳定窗口")

        // t=10.95（距切入 24 仅 0.45s < 0.9s）不应提前触发
        let osdMid = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 24, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 10.95
        )
        try ohExpectEqual(osdMid.actions, [])

        let osdBack = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 11.1
        )
        try ohExpectEqual(osdBack.actions, [])
        try ohExpectEqual(osdBack.nextWakeupDelay, nil)

        // (d) 正式切走至 Windows (HDMI1 = 23)：t=20.0 乐观切源 -> t=20.9 满 900ms 执行软断开
        let swStart = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 29, switchingTargetSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 20.0
        )
        try ohExpectEqual(swStart.actions, [])

        let swFire = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 20.9
        )
        try ohExpectEqual(
            swFire.actions,
            [.disconnect(monitorId: monId, displayId: 2, localPort: 29, remoteSource: 23)]
        )
        try ohExpectEqual(state.isAutoDisconnected(monId), true)

        // (e) 本机发起切回 (switchingTargetSource == pinnedLocalPort, lockedLocalPort 暂传 nil 验证 pinned 生效) -> 0ms 立即重连
        let localReturn = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extInactive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, switchingTargetSource: 29, lockedLocalPort: nil)]
            ),
            state: &state,
            now: 25.0
        )
        try ohExpectEqual(
            localReturn.actions,
            [.reconnect(monitorId: monId, displayId: 2, reason: .returnedToLocalHost)]
        )
        try ohExpectEqual(state.isAutoDisconnected(monId), false)

        // (f) 再次切走断开后，由 Windows 远端 BLE STATE 推送 currentSource == 29 -> 同样 0ms 立即重连
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 30.0
        )
        let dis2 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extActive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 30.9
        )
        try ohExpectEqual(dis2.actions.count, 1)

        let remoteReturn = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtin, extInactive],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 32.0
        )
        try ohExpectEqual(
            remoteReturn.actions,
            [.reconnect(monitorId: monId, displayId: 2, reason: .returnedToLocalHost)]
        )
        try ohExpectEqual(state.isAutoDisconnected(monId), false)
    }

    // 4. 双显示器同时互换（A: Win->Mac，B: Mac->Win）：Reconnect A 零延迟先行，Disconnect B 等待 A 真正激活，全程活跃屏绝不归零
    check("双屏同时互换（A Win->Mac + B Mac->Win）：立即重连 A，且 B 必须等待 A 真正点亮后才断开，活跃屏永不归零") {
        let monA = UUID()
        let monB = UUID()
        let builtinClosed = ohMakeBuiltinDisplay(isActive: false)
        let dispAInactive = ohMakeSmartDisplay(id: 2, name: "左屏", isActive: false, uuid: "UUID-A")
        let dispAActive = ohMakeSmartDisplay(id: 2, name: "左屏", isActive: true, uuid: "UUID-A")
        let dispBActive = ohMakeSmartDisplay(id: 3, name: "右屏", isActive: true, isMain: true, uuid: "UUID-B")

        var state = OffHostDisconnectState()
        // 初始态：合盖 Mac，B 在 Mac(DP=29) 活跃，A 此前切到 Win(HDMI1=23) 已被自动软断开
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 0.0
        )
        let initDis = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 0.9
        )
        try ohExpectEqual(initDis.actions, [.disconnect(monitorId: monA, displayId: 2, localPort: 29, remoteSource: 23)])

        // t=10.0：用户同时将 A 切回 Mac(29)、将 B 切去 Win(23)
        let swapStart = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAInactive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 10.0
        )
        // Reconnect A 立即在 t=10.0 发出，B 尚未断开
        try ohExpectEqual(
            swapStart.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .returnedToLocalHost)]
        )

        // t=10.95（已过 900ms 防抖），但假设显示器 A 的 DP 链路仍在训练中（dispA 仍为 isActive=false）：
        // 防全黑护栏必须拦截断开 B，确保活跃物理屏数量保持 1（绝不跌至 0）！
        let swapBeforeALit = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAInactive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 10.95
        )
        try ohExpectEqual(swapBeforeALit.actions, [], "A 尚未真正激活前绝不允许断开 B")

        // t=11.3：WindowServer 完成 A 点亮（A/B 同时活跃，共 2 块活跃屏），此时立即安全断开 B（活跃屏 2 -> 1）
        let swapAfterALit = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 11.3
        )
        try ohExpectEqual(
            swapAfterALit.actions,
            [.disconnect(monitorId: monB, displayId: 3, localPort: 29, remoteSource: 23)]
        )
    }

    // 5. 合盖/全屏切走防无头护栏 + 15 秒离线安全逃生重连
    check("防无头与全屏异机护栏 + 15s 连续离线安全重连逃生舱") {
        let monA = UUID()
        let monB = UUID()
        let builtinClosed = ohMakeBuiltinDisplay(isActive: false)
        let builtinOpen = ohMakeBuiltinDisplay(isActive: true)
        let dispAActive = ohMakeSmartDisplay(id: 2, name: "左屏", isActive: true, uuid: "UUID-A")
        let dispAInactive = ohMakeSmartDisplay(id: 2, name: "左屏", isActive: false, uuid: "UUID-A")
        let dispBActive = ohMakeSmartDisplay(id: 3, name: "右屏", isActive: true, isMain: true, uuid: "UUID-B")

        // (a) 合盖单外接屏切去 Windows -> 拒绝软断开
        var singleState = OffHostDisconnectState()
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &singleState,
            now: 0.0
        )
        let singleBlocked = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &singleState,
            now: 2.0
        )
        try ohExpectEqual(singleBlocked.actions, [])

        // (b) 合盖双外接屏同时全部切去 Windows -> 两台均拒绝软断开（无任何非 onOtherHost 的本机可见屏）
        var dualClosedState = OffHostDisconnectState()
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &dualClosedState,
            now: 0.0
        )
        let dualBlocked = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &dualClosedState,
            now: 1.5
        )
        try ohExpectEqual(dualBlocked.actions, [])

        // 一旦开盖点亮内置屏，内置屏成为本机可见物理屏，两台切去 Windows 的外接屏均可安全软断开
        let dualAfterOpenLid = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAActive, dispBActive],
                monitors: [
                    .init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monB, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &dualClosedState,
            now: 2.0
        )
        try ohExpectEqual(dualAfterOpenLid.actions.count, 2)

        // (c) 15s 离线逃生舱：A 已自动软断开，t=10.0 双通道掉线，t=20.0 (10s) 仍保持，t=25.0 (满 15s) 自动重连恢复
        var offlineState = OffHostDisconnectState()
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &offlineState,
            now: 0.0
        )
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &offlineState,
            now: 0.9
        )
        try ohExpectEqual(offlineState.isAutoDisconnected(monA), true)

        let offStart = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: false, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &offlineState,
            now: 10.0
        )
        try ohExpectEqual(offStart.actions, [])
        try ohExpectEqual(offStart.nextWakeupDelay, 15.0)

        let off10s = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: false, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &offlineState,
            now: 20.0
        )
        try ohExpectEqual(off10s.actions, [])

        let off15s = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: false, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &offlineState,
            now: 25.0
        )
        try ohExpectEqual(
            off15s.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .offlineSafetyTimeout)]
        )
        try ohExpectEqual(offlineState.isAutoDisconnected(monA), false)
    }

    // 6. 用户手动「屏幕开关」交互与总开关关闭隔离恢复
    check("用户手动开关覆盖：手动关屏不误开、异机手动开屏保持至下次切源、关闭总开关仅恢复自动断开屏") {
        let monAuto = UUID()
        let monManualOff = UUID()
        let builtinOpen = ohMakeBuiltinDisplay(isActive: true)
        let dispAutoActive = ohMakeSmartDisplay(id: 2, name: "自动屏", isActive: true, uuid: "UUID-AUTO")
        let dispAutoInactive = ohMakeSmartDisplay(id: 2, name: "自动屏", isActive: false, uuid: "UUID-AUTO")
        let dispManualOff = ohMakeSmartDisplay(id: 3, name: "手动关屏", isActive: false, uuid: "UUID-MANUAL")

        var state = OffHostDisconnectState()
        // monManualOff 已由用户在「屏幕开关」中手动关闭（isActive=false 且不在 autoDisconnected 中）
        state.noteUserManualDisable(monitorId: monManualOff)

        // 切源期间绝不自动把用户手动关闭的屏幕打开
        let manualStayOff = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 0.0
        )
        try ohExpectEqual(manualStayOff.actions, [])

        // monAuto 切到 HDMI1(23) 并完成自动软断开
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 1.0
        )
        let autoDis = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 1.9
        )
        try ohExpectEqual(
            autoDis.actions,
            [.disconnect(monitorId: monAuto, displayId: 2, localPort: 29, remoteSource: 23)]
        )
        try ohExpectEqual(state.isAutoDisconnected(monManualOff), false)

        // 用户在 monAuto 仍处于 HDMI1(23) 时手动在「屏幕开关」将其打开 -> 记录 manualStayOnSource = 23
        state.noteUserManualEnable(monitorId: monAuto, effectiveSource: 23, effectiveLocalPort: 29)
        try ohExpectEqual(state.isAutoDisconnected(monAuto), false)
        try ohExpectEqual(state.manualStayOnSourceByMonitorId[monAuto], 23)

        // 只要仍在 HDMI1(23)，即使过去 10 秒也尊重用户手动开启，不再次软断开
        let stayOn1 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 5.0
        )
        try ohExpectEqual(stayOn1.actions, [])
        let stayOn2 = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 12.0
        )
        try ohExpectEqual(stayOn2.actions, [])

        // 当输入源变化到 HDMI2(24) 时，旧覆盖自动解除并重新按 900ms 防抖软断开
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 24, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 15.0
        )
        try ohExpectEqual(state.manualStayOnSourceByMonitorId[monAuto], nil)
        let reDis = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAutoActive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 24, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 23, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 15.9
        )
        try ohExpectEqual(
            reDis.actions,
            [.disconnect(monitorId: monAuto, displayId: 2, localPort: 29, remoteSource: 24)]
        )

        // 用户在设置中关闭 featureEnabled 总开关：仅恢复 monAuto(id=2)，绝不误开启 monManualOff(id=3)
        let toggleOff = OffHostDisconnectPolicy.evaluate(
            .init(
                featureEnabled: false,
                currentDisplays: [builtinOpen, dispAutoInactive, dispManualOff],
                monitors: [
                    .init(monitorId: monAuto, linkedDisplayId: 2, isOnline: true, currentSource: 24, lockedLocalPort: 29),
                    .init(monitorId: monManualOff, linkedDisplayId: 3, isOnline: true, currentSource: 29, lockedLocalPort: 29),
                ]
            ),
            state: &state,
            now: 16.0
        )
        try ohExpectEqual(
            toggleOff.actions,
            [.reconnect(monitorId: monAuto, displayId: 2, reason: .featureDisabled)]
        )
    }

    // 7. 拓扑重建互斥与 Config 默认值及持久化往返
    check("拓扑重建冻结保护与 Config.offHostAutoDisconnectEnabled 默认开启及持久化往返") {
        let suite = "com.midisplay.tests.offHostConfig.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw OffHostTestFailure(description: "无法创建隔离 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        // 默认必须为 true
        try ohExpectEqual(Config.offHostAutoDisconnectEnabled(in: defaults), true)
        Config.setOffHostAutoDisconnectEnabled(false, in: defaults)
        try ohExpectEqual(Config.offHostAutoDisconnectEnabled(in: defaults), false)
        Config.setOffHostAutoDisconnectEnabled(true, in: defaults)
        try ohExpectEqual(Config.offHostAutoDisconnectEnabled(in: defaults), true)

        // isTopologyRebuildBusy 期间不触发自动软断开
        let monId = UUID()
        var state = OffHostDisconnectState()
        let busyEval = OffHostDisconnectPolicy.evaluate(
            .init(
                featureEnabled: true,
                isTopologyRebuildBusy: true,
                currentDisplays: [ohMakeBuiltinDisplay(isActive: true), ohMakeSmartDisplay(id: 2, isActive: true, uuid: "UUID-A")],
                monitors: [.init(monitorId: monId, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 100.0
        )
        try ohExpectEqual(busyEval.actions, [])
        try ohExpectEqual(busyEval.nextWakeupDelay, nil)
    }

    // 8. 对端 PeerLink 佐证暂缓离线逃生阀（含释放/断连立即恢复、无头必恢复、切回本机 0ms 恢复、离线可见性判定）
    check("对端 PeerLink 佐证暂缓 15s 离线逃生阀：有其他活跃屏时暂缓，释放/无头/切回本机立即恢复") {
        let monA = UUID()
        let builtinOpen = ohMakeBuiltinDisplay(isActive: true)
        let builtinClosed = ohMakeBuiltinDisplay(isActive: false)
        let dispAActive = ohMakeSmartDisplay(id: 2, name: "共享屏 A", isActive: true, uuid: "UUID-PEER-A")
        let dispAInactive = ohMakeSmartDisplay(id: 2, name: "共享屏 A", isActive: false, uuid: "UUID-PEER-A")

        var state = OffHostDisconnectState()
        // 先完成正常自动软断开（DP 29 -> Win HDMI1 23）
        _ = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 0.0
        )
        let dis = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAActive],
                monitors: [.init(monitorId: monA, linkedDisplayId: 2, isOnline: true, currentSource: 23, lockedLocalPort: 29)]
            ),
            state: &state,
            now: 0.9
        )
        try ohExpectEqual(dis.actions, [.disconnect(monitorId: monA, displayId: 2, localPort: 29, remoteSource: 23)])
        try ohExpectEqual(state.isAutoDisconnected(monA), true)

        // (1) 离线但 peerConfirmedActiveOnPeer == true 且本机有活跃内置屏：
        // 离线满 20s（t=10 -> t=30）仍暂缓 .offlineSafetyTimeout 且不返回空转 nextWakeupDelay
        let peerOffStart = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: false,
                    currentSource: 23,
                    lockedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                )]
            ),
            state: &state,
            now: 10.0
        )
        try ohExpectEqual(peerOffStart.actions, [])
        try ohExpectEqual(peerOffStart.nextWakeupDelay, nil, "对端佐证暂缓期间不应调度空转唤醒定时器")

        let peerOff20s = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: false,
                    currentSource: 23,
                    lockedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                )]
            ),
            state: &state,
            now: 30.0
        )
        try ohExpectEqual(peerOff20s.actions, [], "离线满 20s 仍有对端佐证与其他活跃屏时不应误接回")
        try ohExpectEqual(peerOff20s.nextWakeupDelay, nil)
        try ohExpectEqual(state.isAutoDisconnected(monA), true)

        // 同步验证：!isOnline && peerConfirmedActiveOnPeer 时 isVisiblyOnOtherHost 必须为 true（不误报为本机活跃屏）
        try ohExpectEqual(
            OffHostDisconnectPolicy.isVisiblyOnOtherHost(
                for: .init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: false,
                    currentSource: 23,
                    lockedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                ),
                in: state
            ),
            true
        )

        // (2) 对端释放/断连（peerConfirmedActiveOnPeer 变为 false）-> 离线已满 20s >= 15s，立即触发 .offlineSafetyTimeout
        var releaseState = state
        let peerReleased = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: false,
                    currentSource: 23,
                    lockedLocalPort: 29,
                    peerConfirmedActiveOnPeer: false
                )]
            ),
            state: &releaseState,
            now: 30.5
        )
        try ohExpectEqual(
            peerReleased.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .offlineSafetyTimeout)]
        )
        try ohExpectEqual(releaseState.isAutoDisconnected(monA), false)

        // (3) 本机无其他活跃屏（合盖）时，即使 peerConfirmedActiveOnPeer == true 也必须触发安全恢复（防无头）
        var headlessState = state
        let headlessRecover = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinClosed, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: false,
                    currentSource: 23,
                    lockedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                )]
            ),
            state: &headlessState,
            now: 30.5
        )
        try ohExpectEqual(
            headlessRecover.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .offlineSafetyTimeout)]
        )
        try ohExpectEqual(headlessState.isAutoDisconnected(monA), false)

        // (4a) 用户切回本机（switchingTargetSource == pinnedPort），即使 peerConfirmedActiveOnPeer == true 也 0ms 触发 .returnedToLocalHost
        var optimisticReturnState = state
        let optimisticReturn = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: true,
                    currentSource: 23,
                    switchingTargetSource: 29,
                    lockedLocalPort: nil,
                    pinnedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                )]
            ),
            state: &optimisticReturnState,
            now: 31.0
        )
        try ohExpectEqual(
            optimisticReturn.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .returnedToLocalHost)]
        )
        try ohExpectEqual(optimisticReturnState.isAutoDisconnected(monA), false)

        // (4b) 远端回报 currentSource == pinnedPort，即使 peerConfirmedActiveOnPeer == true 也 0ms 触发 .returnedToLocalHost
        var reportedReturnState = state
        let reportedReturn = OffHostDisconnectPolicy.evaluate(
            .init(
                currentDisplays: [builtinOpen, dispAInactive],
                monitors: [.init(
                    monitorId: monA,
                    linkedDisplayId: 2,
                    isOnline: true,
                    currentSource: 29,
                    lockedLocalPort: nil,
                    pinnedLocalPort: 29,
                    peerConfirmedActiveOnPeer: true
                )]
            ),
            state: &reportedReturnState,
            now: 31.0
        )
        try ohExpectEqual(
            reportedReturn.actions,
            [.reconnect(monitorId: monA, displayId: 2, reason: .returnedToLocalHost)]
        )
        try ohExpectEqual(reportedReturnState.isAutoDisconnected(monA), false)
    }

    if failed > 0 {
        fputs("❌ OffHostDisconnectTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 OffHostDisconnect 单元测试通过")
    }
}
