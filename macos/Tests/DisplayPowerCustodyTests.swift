import CoreGraphics
import Foundation

private struct DisplayPowerCustodyTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func dpcExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw DisplayPowerCustodyTestFailure(description: message)
    }
}

private func dpcExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw DisplayPowerCustodyTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private final class MockMonitorPanelManagerWithRemoveNotifications: NSObject {
    var removeNotificationsCallCount = 0

    @objc func _removeNotifications() {
        removeNotificationsCallCount += 1
    }
}

private final class MockMonitorPanelManagerWithoutRemoveNotifications: NSObject {
    var dummyValue = 42
}

func runDisplayPowerCustodyTests() {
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

    print("DisplayPowerCustody (P0-1 MPDisplayMgr Lifecycle & P2-5 Refresh-Rate Degradation):")

    check("P0-1 teardownMonitorPanelManager：存在 _removeNotifications 时准确调用并返回 true，缺失时安全返回 false") {
        let withSelector = MockMonitorPanelManagerWithRemoveNotifications()
        try dpcExpectEqual(withSelector.removeNotificationsCallCount, 0)

        let helperResult = MonitorPanelLifecycleHelper.teardownMonitorPanelManager(withSelector)
        try dpcExpectEqual(helperResult, true, "MonitorPanelLifecycleHelper should invoke _removeNotifications and return true")
        try dpcExpectEqual(withSelector.removeNotificationsCallCount, 1)

        let managerResult = SystemDisplayManager.teardownMonitorPanelManager(withSelector)
        try dpcExpectEqual(managerResult, true, "SystemDisplayManager static wrapper should invoke _removeNotifications and return true")
        try dpcExpectEqual(withSelector.removeNotificationsCallCount, 2)

        let withoutSelector = MockMonitorPanelManagerWithoutRemoveNotifications()
        try dpcExpectEqual(
            MonitorPanelLifecycleHelper.teardownMonitorPanelManager(withoutSelector),
            false,
            "object without _removeNotifications must safely return false"
        )
        try dpcExpectEqual(
            SystemDisplayManager.teardownMonitorPanelManager(withoutSelector),
            false,
            "SystemDisplayManager wrapper on object without _removeNotifications must safely return false"
        )
        try dpcExpectEqual(
            MonitorPanelLifecycleHelper.teardownMonitorPanelManager(NSObject()),
            false,
            "plain NSObject must safely return false without crashing"
        )
    }

    check("P0-1 DisplayRotationCapabilityPolicy：覆盖 displayId=0/内置屏/离线/非活跃/虚拟屏/无可用模式/框架缺失/正常外接物理屏全矩阵") {
        // 正常活跃外接物理屏 -> true
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            true,
            "active online external physical display with modes and MonitorPanel support must be rotatable"
        )

        // displayId == 0 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 0,
                isBuiltin: false,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            false,
            "displayId == 0 must not be rotatable"
        )

        // 内置屏 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 1,
                isBuiltin: true,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            false,
            "built-in display must not be rotatable"
        )

        // 离线屏 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: false,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            false,
            "offline display must not be rotatable"
        )

        // 非活跃屏 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: true,
                isActive: false,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            false,
            "inactive display must not be rotatable"
        )

        // 虚拟屏 / AirPlay / Sidecar -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: true,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: true
            ),
            false,
            "virtual/AirPlay/Sidecar display must not be rotatable"
        )

        // 无可用桌面模式 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: false,
                monitorPanelOrientationSupported: true
            ),
            false,
            "display without available modes must not be rotatable"
        )

        // MonitorPanel 框架或 setOrientation: 缺失 -> false
        try dpcExpectEqual(
            DisplayRotationCapabilityPolicy.canRotate(
                displayId: 2,
                isBuiltin: false,
                isOnline: true,
                isActive: true,
                isVirtualDisplay: false,
                hasAvailableModes: true,
                monitorPanelOrientationSupported: false
            ),
            false,
            "missing MonitorPanel orientation selector must disable rotation"
        )
    }

    check("P0-1 canRotateDisplay 全链路零 MPDisplayMgr 实例化且保持 DisplayCapabilityCacheStore 遥测兼容") {
        let suiteName = "midisplay-custody-test-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let mgr = SystemDisplayManager(defaults: defaults)
        let baseline = mgr.perfTelemetrySnapshot()
        try dpcExpectEqual(baseline.mpDisplayMgrInitCount, 0)

        // 纯元数据检查不会实例化 MPDisplayMgr
        _ = MonitorPanelLifecycleHelper.supportsMonitorPanelOrientationSelector()
        _ = SystemDisplayManager.supportsMonitorPanelOrientationSelector()

        // displayId == 0 走早退路径，不实例化 MPDisplayMgr
        try dpcExpectEqual(mgr.canRotateDisplay(0), false)

        // 对当前本机所有可枚举显示器（含主屏与任何外接屏）反复调用 canRotateDisplay
        let displays = mgr.listDisplays()
        for display in displays {
            _ = mgr.canRotateDisplay(display.id)
            _ = mgr.canRotateDisplay(display.id)
        }
        // 给后台 monitorPanelQueue 探测留出短暂执行时间，确认异步 probeCanRotateOnQueue 也绝不初始化 MPDisplayMgr
        Thread.sleep(forTimeInterval: 0.05)

        let afterProbes = mgr.perfTelemetrySnapshot()
        try dpcExpectEqual(
            afterProbes.mpDisplayMgrInitCount,
            0,
            "canRotateDisplay (including background probeCanRotateOnQueue) must never instantiate MPDisplayMgr"
        )
        try dpcExpect(
            afterProbes.canRotateCalls >= 1 + displays.count * 2,
            "canRotateCalls telemetry should record all lookups"
        )

        // setDisplayRotation(0, ...) 也绝不初始化 MPDisplayMgr
        try dpcExpectEqual(mgr.setDisplayRotation(0, degrees: 90), false)
        try dpcExpectEqual(mgr.perfTelemetrySnapshot().mpDisplayMgrInitCount, 0)

        // 直接验证 DisplayCapabilityCacheStore 乐观命中、异步纠偏与 on-demand init 遥测兼容
        let store = DisplayCapabilityCacheStore()
        let extIdentity = DisplayRotationIdentity(displayId: 42, vendorId: 0x61A9, modelId: 0x27B3, serialNumber: 9001)
        let firstLookup = store.beginRotationLookup(identity: extIdentity) { true }
        try dpcExpectEqual(firstLookup, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 1))
        let notify = store.completeRotationProbe(identity: extIdentity, capturedEpoch: 1, actualCanRotate: true)
        try dpcExpectEqual(notify, false)
        let cachedLookup = store.beginRotationLookup(identity: extIdentity) { true }
        try dpcExpectEqual(cachedLookup, .hit(true))

        let storeSnapBeforeRotation = store.perfTelemetrySnapshot()
        try dpcExpectEqual(storeSnapBeforeRotation.canRotateCalls, 2)
        try dpcExpectEqual(storeSnapBeforeRotation.canRotateCacheHits, 1)
        try dpcExpectEqual(storeSnapBeforeRotation.canRotateHwProbes, 1)
        try dpcExpectEqual(storeSnapBeforeRotation.mpDisplayMgrInitCount, 0)

        // 模拟按需旋转时的短生命周期初始化统计仍保持向后兼容
        store.recordMpDisplayMgrInit(durationMs: 6.5)
        let storeSnapAfterRotation = store.perfTelemetrySnapshot()
        try dpcExpectEqual(storeSnapAfterRotation.mpDisplayMgrInitCount, 1)
        try dpcExpectEqual(storeSnapAfterRotation.mpDisplayMgrInitLastMs, 6.5)
        try dpcExpectEqual(storeSnapAfterRotation.mpDisplayMgrInitMaxMs, 6.5)
    }

    check("P2-5 DisplayModeRestorePolicy：高刷未就绪强制降级 .forSession，匹配时保留调用方级别") {
        // 1. 期望 144Hz 但仅枚举到 60Hz -> 强制降级 .forSession 且 refreshRateDegraded == true
        try dpcExpectEqual(
            DisplayModeRestorePolicy.isRefreshRateDegraded(targetRefreshRateHz: 144, chosenRefreshRateHz: 60.0),
            true
        )
        let degraded60 = DisplayModeRestorePolicy.effectiveConfigureOption(
            requested: .permanently,
            targetRefreshRateHz: 144,
            chosenRefreshRateHz: 60.0
        )
        try dpcExpectEqual(degraded60.option, .forSession, "60Hz fallback for 144Hz target must downgrade to .forSession")
        try dpcExpectEqual(degraded60.refreshRateDegraded, true)

        // 2. 期望 144Hz 且候选 143.9Hz / 144.0Hz / 145.0Hz（±1.0Hz 容差内）-> 保留 .permanently 且 refreshRateDegraded == false
        for matchingHz in [143.0, 143.9, 144.0, 144.4, 145.0] {
            try dpcExpectEqual(
                DisplayModeRestorePolicy.isRefreshRateDegraded(targetRefreshRateHz: 144, chosenRefreshRateHz: matchingHz),
                false,
                "\(matchingHz)Hz should satisfy 144Hz within ±1.0Hz"
            )
            let okPerm = DisplayModeRestorePolicy.effectiveConfigureOption(
                requested: .permanently,
                targetRefreshRateHz: 144,
                chosenRefreshRateHz: matchingHz
            )
            try dpcExpectEqual(okPerm.option, .permanently)
            try dpcExpectEqual(okPerm.refreshRateDegraded, false)
        }

        // 超出 ±1.0Hz 边界 -> 判定降级
        for outOfToleranceHz in [142.9, 145.1] {
            let outRes = DisplayModeRestorePolicy.effectiveConfigureOption(
                requested: .permanently,
                targetRefreshRateHz: 144,
                chosenRefreshRateHz: outOfToleranceHz
            )
            try dpcExpectEqual(outRes.option, .forSession, "\(outOfToleranceHz)Hz exceeds ±1.0Hz tolerance")
            try dpcExpectEqual(outRes.refreshRateDegraded, true)
        }

        // 3. 期望 144Hz 且候选 0Hz / 0.5Hz / nil / NaN / Infinity -> 强制 .forSession 且 refreshRateDegraded == true
        let invalidRates: [Double?] = [nil, 0.0, -60.0, 0.5, .nan, .infinity, -.infinity]
        for rate in invalidRates {
            try dpcExpectEqual(
                DisplayModeRestorePolicy.isRefreshRateDegraded(targetRefreshRateHz: 144, chosenRefreshRateHz: rate),
                true,
                "invalid/missing chosen rate \(String(describing: rate)) must be treated as degraded"
            )
            let res = DisplayModeRestorePolicy.effectiveConfigureOption(
                requested: .permanently,
                targetRefreshRateHz: 144,
                chosenRefreshRateHz: rate
            )
            try dpcExpectEqual(res.option, .forSession)
            try dpcExpectEqual(res.refreshRateDegraded, true)
        }

        // 4. 未指定 targetRefreshRateHz（nil 或 <= 0）-> 保留调用方 requested 且 refreshRateDegraded == false
        for noTarget: Int? in [nil, 0, -1] {
            let permRes = DisplayModeRestorePolicy.effectiveConfigureOption(
                requested: .permanently,
                targetRefreshRateHz: noTarget,
                chosenRefreshRateHz: 60.0
            )
            try dpcExpectEqual(permRes.option, .permanently)
            try dpcExpectEqual(permRes.refreshRateDegraded, false)

            let sessRes = DisplayModeRestorePolicy.effectiveConfigureOption(
                requested: .forSession,
                targetRefreshRateHz: noTarget,
                chosenRefreshRateHz: nil
            )
            try dpcExpectEqual(sessRes.option, .forSession)
            try dpcExpectEqual(sessRes.refreshRateDegraded, false)
        }

        // 5. 调用方传 .forSession 时即使刷新率精确匹配也保留 .forSession
        let sessionMatched = DisplayModeRestorePolicy.effectiveConfigureOption(
            requested: .forSession,
            targetRefreshRateHz: 144,
            chosenRefreshRateHz: 144.0
        )
        try dpcExpectEqual(sessionMatched.option, .forSession)
        try dpcExpectEqual(sessionMatched.refreshRateDegraded, false)
    }

    check("P2-5 restoreDisplayModeDetailed 无效 displayId 返回结构化失败且保持向后兼容") {
        let suiteName = "midisplay-mode-detail-test-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let mgr = SystemDisplayManager(defaults: defaults)
        let detail = mgr.restoreDisplayModeDetailed(
            0,
            targetLogicalWidth: 2560,
            targetLogicalHeight: 1440,
            preferHiDPI: true,
            targetRefreshRateHz: 144,
            configureOption: .permanently
        )
        try dpcExpectEqual(
            detail,
            DisplayModeRestoreResult(
                succeeded: false,
                refreshRateDegraded: true,
                appliedConfigureOption: .forSession,
                chosenRefreshRateHz: nil,
                targetRefreshRateHz: 144
            )
        )
        try dpcExpectEqual(
            mgr.restoreDisplayMode(
                0,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                preferHiDPI: true,
                targetRefreshRateHz: 144,
                configureOption: .permanently
            ),
            false
        )
    }

    print("DisplayPowerCustody tests: \(passed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
