import CoreBluetooth
import Darwin
import Foundation
import Network

private struct PermissionAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func permExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw PermissionAssertionFailure(description: message)
    }
}

private func permExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw PermissionAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runPermissionManagerTests() {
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

    print("PermissionManager:")

    check("首次启动默认开启按键接管偏好，且绝不覆盖老用户已有显式开关偏好") {
        // 1. 全新安装：两项键均未写入时，自动预设为 true
        let freshSuite = "com.wuhan.monitorswitch.test.perm.fresh.\(UUID().uuidString)"
        let freshDefaults = UserDefaults(suiteName: freshSuite)!
        defer { freshDefaults.removePersistentDomain(forName: freshSuite) }

        let freshResult = PermissionManager.applyDefaultMediaKeyPreferencesIfUnset(in: freshDefaults)
        try permExpectEqual(freshResult.captureVolumeKeys, true)
        try permExpectEqual(freshResult.captureBrightnessKeys, true)
        try permExpectEqual(freshResult.appliedVolumeDefault, true)
        try permExpectEqual(freshResult.appliedBrightnessDefault, true)
        try permExpectEqual(freshDefaults.bool(forKey: PermissionManager.captureVolumeKeysDefaultsKey), true)
        try permExpectEqual(freshDefaults.bool(forKey: PermissionManager.captureBrightnessKeysDefaultsKey), true)

        // 2. 老用户已显式关闭两项开关：绝不覆盖
        let existingSuite = "com.wuhan.monitorswitch.test.perm.existing.\(UUID().uuidString)"
        let existingDefaults = UserDefaults(suiteName: existingSuite)!
        defer { existingDefaults.removePersistentDomain(forName: existingSuite) }
        existingDefaults.set(false, forKey: PermissionManager.captureVolumeKeysDefaultsKey)
        existingDefaults.set(false, forKey: PermissionManager.captureBrightnessKeysDefaultsKey)

        let existingResult = PermissionManager.applyDefaultMediaKeyPreferencesIfUnset(in: existingDefaults)
        try permExpectEqual(existingResult.captureVolumeKeys, false)
        try permExpectEqual(existingResult.captureBrightnessKeys, false)
        try permExpectEqual(existingResult.appliedVolumeDefault, false)
        try permExpectEqual(existingResult.appliedBrightnessDefault, false)

        // 3. 老用户仅显式关闭音量键、未设置亮度键：仅补齐未设置的亮度键
        let mixedSuite = "com.wuhan.monitorswitch.test.perm.mixed.\(UUID().uuidString)"
        let mixedDefaults = UserDefaults(suiteName: mixedSuite)!
        defer { mixedDefaults.removePersistentDomain(forName: mixedSuite) }
        mixedDefaults.set(false, forKey: PermissionManager.captureVolumeKeysDefaultsKey)

        let mixedResult = PermissionManager.applyDefaultMediaKeyPreferencesIfUnset(in: mixedDefaults)
        try permExpectEqual(mixedResult.captureVolumeKeys, false)
        try permExpectEqual(mixedResult.captureBrightnessKeys, true)
        try permExpectEqual(mixedResult.appliedVolumeDefault, false)
        try permExpectEqual(mixedResult.appliedBrightnessDefault, true)
    }

    check("首次启动辅助功能弹窗门控：仅未授权的首次启动弹一次，拒绝后冷启动不再强弹") {
        let suite = "com.wuhan.monitorswitch.test.perm.ax.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let first = PermissionManager.consumeInitialAccessibilityPromptIfNeeded(
            accessibilityGranted: false,
            in: defaults
        )
        try permExpectEqual(first, true, "首次启动未授权应弹出一次引导")

        let second = PermissionManager.consumeInitialAccessibilityPromptIfNeeded(
            accessibilityGranted: false,
            in: defaults
        )
        try permExpectEqual(second, false, "用户拒绝后下次冷启动不得再次强弹")

        // 若首次启动时已授权，无需弹窗但仍记录已完成首次检查
        let grantedSuite = "com.wuhan.monitorswitch.test.perm.axgranted.\(UUID().uuidString)"
        let grantedDefaults = UserDefaults(suiteName: grantedSuite)!
        defer { grantedDefaults.removePersistentDomain(forName: grantedSuite) }
        let grantedFirst = PermissionManager.consumeInitialAccessibilityPromptIfNeeded(
            accessibilityGranted: true,
            in: grantedDefaults
        )
        try permExpectEqual(grantedFirst, false)
        try permExpectEqual(grantedDefaults.bool(forKey: PermissionManager.initialAccessibilityPromptedKey), true)
    }

    check("三项权限汇总摘要状态判定：全就绪自动收缩，任一未就绪准确统计待处理数") {
        let allReady = SystemPermissionSnapshot(
            localNetwork: .granted,
            bluetooth: .allowed,
            accessibility: true
        )
        try permExpectEqual(allReady.allGranted, true)
        try permExpectEqual(allReady.hasPendingItems, false)
        try permExpectEqual(allReady.grantedCount, 3)
        try permExpectEqual(allReady.pendingCount, 0)
        try permExpectEqual(allReady.summaryState, .allReady)

        let missingAX = SystemPermissionSnapshot(
            localNetwork: .granted,
            bluetooth: .allowed,
            accessibility: false
        )
        try permExpectEqual(missingAX.allGranted, false)
        try permExpectEqual(missingAX.hasPendingItems, true)
        try permExpectEqual(missingAX.grantedCount, 2)
        try permExpectEqual(missingAX.summaryState, .needsAttention(pendingCount: 1))

        let noneReady = SystemPermissionSnapshot(
            localNetwork: .blocked,
            bluetooth: .notDetermined,
            accessibility: false
        )
        try permExpectEqual(noneReady.allGranted, false)
        try permExpectEqual(noneReady.grantedCount, 0)
        try permExpectEqual(noneReady.summaryState, .needsAttention(pendingCount: 3))
    }

    check("本地网络从待定/拦截变为就绪时，单次触发 ADB 重启门控，后续重复刷新不重复重启") {
        // 路径 1：.checking -> .granted 触发一次
        var gate1 = LocalNetworkAdbRecoveryGate()
        try permExpectEqual(gate1.shouldTriggerAdbRestart(for: .checking), false)
        try permExpectEqual(gate1.shouldTriggerAdbRestart(for: .granted), true)
        try permExpectEqual(gate1.shouldTriggerAdbRestart(for: .granted), false)
        try permExpectEqual(gate1.hasTriggeredRecovery, true)

        // 路径 2：.checking -> .blocked -> .granted 触发一次
        var gate2 = LocalNetworkAdbRecoveryGate()
        try permExpectEqual(gate2.shouldTriggerAdbRestart(for: .blocked), false)
        try permExpectEqual(gate2.shouldTriggerAdbRestart(for: .granted), true)
        try permExpectEqual(gate2.shouldTriggerAdbRestart(for: .blocked), false)
        try permExpectEqual(gate2.shouldTriggerAdbRestart(for: .granted), false)

        // 路径 3：始终未就绪绝不触发
        var gate3 = LocalNetworkAdbRecoveryGate()
        try permExpectEqual(gate3.shouldTriggerAdbRestart(for: .checking), false)
        try permExpectEqual(gate3.shouldTriggerAdbRestart(for: .blocked), false)
        try permExpectEqual(gate3.hasTriggeredRecovery, false)
    }

    check("NWError 与 POSIX 错误分类：准确识别 -65570 与 EHOSTUNREACH/EACCES 拦截") {
        try permExpectEqual(
            PermissionManager.classifyNWBrowserError(.dns(PermissionManager.dnsPolicyDeniedErrorCode)),
            .blocked
        )
        try permExpectEqual(PermissionManager.classifyNWBrowserError(.posix(.EACCES)), .blocked)
        try permExpectEqual(PermissionManager.classifyNWBrowserError(.posix(.EHOSTUNREACH)), .blocked)
        try permExpectEqual(PermissionManager.classifyNWBrowserError(.posix(.EPERM)), .blocked)
        try permExpectEqual(PermissionManager.classifyNWBrowserError(.posix(.ETIMEDOUT)), .checking)

        try permExpectEqual(PermissionManager.classifyPosixErrno(EHOSTUNREACH), .blocked)
        try permExpectEqual(PermissionManager.classifyPosixErrno(EACCES), .blocked)
        try permExpectEqual(PermissionManager.classifyPosixErrno(EPERM), .blocked)
        try permExpectEqual(PermissionManager.classifyPosixErrno(ECONNREFUSED), nil)
    }

    check("BleAuthorizationStatus 映射覆盖全部 CoreBluetooth 授权枚举") {
        try permExpectEqual(BleAuthorizationStatus(.notDetermined), .notDetermined)
        try permExpectEqual(BleAuthorizationStatus(.allowedAlways), .allowed)
        try permExpectEqual(BleAuthorizationStatus(.denied), .denied)
        try permExpectEqual(BleAuthorizationStatus(.restricted), .restricted)
        try permExpectEqual(BleAuthorizationStatus.allowed.isGranted, true)
        try permExpectEqual(BleAuthorizationStatus.denied.isGranted, false)
    }

    check("冷启动被动快照 refreshPassiveAuthorizationState 零弹窗：不触发本地网络探测且保留默认媒体键策略") {
        let suite = "com.wuhan.monitorswitch.test.perm.passive.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        let manager = PermissionManager(
            localNetwork: .checking,
            bluetooth: .notDetermined,
            accessibility: false
        )
        let snap = manager.refreshPassiveAuthorizationState(defaults: defaults)
        try permExpectEqual(manager.hasStartedLocalNetworkProbe, false, "被动快照不得启动 NWBrowser 或网关探测")
        try permExpectEqual(snap.localNetwork, .checking, "未主动探测时本地网络状态应保持被动待用")
        try permExpectEqual(defaults.bool(forKey: PermissionManager.captureVolumeKeysDefaultsKey), true)
        try permExpectEqual(defaults.bool(forKey: PermissionManager.captureBrightnessKeysDefaultsKey), true)

        var gate = LocalNetworkAdbRecoveryGate()
        try permExpectEqual(gate.shouldTriggerAdbRestart(for: snap.localNetwork), false)
    }

    if failed > 0 {
        fputs("❌ PermissionManager 测试失败 \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
}
