import Foundation

private struct ScreenSettingsTestError: Error, CustomStringConvertible {
    let description: String
}

private func ssExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw ScreenSettingsTestError(description: message)
    }
}

private func ssExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ScreenSettingsTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runScreenSettingsTests() {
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

    print("ScreenSettings:")

    check("MonitorProfile 名称留空自动回退系统识别名，输入自定义名优先显示，清空后恢复系统名") {
        var profile = MonitorProfile(
            name: "",
            bluetooth: BluetoothConfig(enabled: false),
            adb: AdbConfig(enabled: true, address: "192.168.3.160:5555"),
            linkedDisplayId: 2,
            fallbackName: "Mi Monitor (2)"
        )
        try ssExpectEqual(profile.customName, nil)
        try ssExpectEqual(profile.resolvedName(systemDisplayName: "Mi Monitor (2)"), "Mi Monitor (2)")
        try ssExpectEqual(profile.displayName, "Mi Monitor (2)")

        // 用户手动输入自定义名称后优先展示自定义名
        profile.name = "  Redmi 160Hz  "
        try ssExpectEqual(profile.customName, "Redmi 160Hz")
        try ssExpectEqual(profile.resolvedName(systemDisplayName: "Mi Monitor (2)"), "Redmi 160Hz")
        try ssExpectEqual(profile.displayName, "Redmi 160Hz")

        // 清空自定义名称后恢复系统识别名
        profile.name = "   "
        try ssExpectEqual(profile.customName, nil)
        try ssExpectEqual(profile.resolvedName(systemDisplayName: "Mi Monitor (2)"), "Mi Monitor (2)")
        try ssExpectEqual(profile.displayName, "Mi Monitor (2)")

        // 实时系统名称优先于缓存 fallbackName
        try ssExpectEqual(profile.resolvedName(systemDisplayName: "Mi Monitor (1)"), "Mi Monitor (1)")

        // 向后兼容：旧版 JSON 无 fallbackName 字段也能无损解码
        let legacyJson = """
        {"id":"00000000-0000-0000-0000-000000000001","name":"","bluetooth":{"enabled":false,"token":"MonitorSwitchBLE"},"adb":{"enabled":true,"address":"192.168.3.160:5555"}}
        """
        let decoded = try JSONDecoder().decode(MonitorProfile.self, from: Data(legacyJson.utf8))
        try ssExpectEqual(decoded.fallbackName, nil)
        try ssExpectEqual(decoded.customName, nil)
        try ssExpectEqual(decoded.resolvedName(systemDisplayName: "Mi Monitor (2)"), "Mi Monitor (2)")
        try ssExpectEqual(decoded.displayName, "Redmi G Pro 27U")
    }

    check("ScreenIpDropSource 载荷编解码往返及非法输入防御") {
        let fromScreen = ScreenIpDropSource.screen(displayId: 42)
        try ssExpectEqual(ScreenIpDropSource.parse(fromScreen.payloadString), fromScreen)

        let fromPool = ScreenIpDropSource.pool(ip: "192.168.3.160:5555")
        try ssExpectEqual(ScreenIpDropSource.parse(fromPool.payloadString), fromPool)

        // 支持裸 IP 文本拖入并自动补齐 :5555
        try ssExpectEqual(ScreenIpDropSource.parse("192.168.3.75"), .pool(ip: "192.168.3.75:5555"))
        try ssExpectEqual(ScreenIpDropSource.parse("not-an-ip"), nil)
        try ssExpectEqual(ScreenIpDropSource.parse("midisplay-screen:abc"), nil)
    }

    check("局域网扫描 IP 自动预分配：跳过内置屏、溢出入待分配池、尊重用户主动解绑") {
        let initialSlots = [
            ScreenIpSlot(displayId: 1, isBuiltin: true),
            ScreenIpSlot(displayId: 2, isBuiltin: false),
            ScreenIpSlot(displayId: 3, isBuiltin: false),
        ]

        // 扫出 3 个 IP，仅 2 块外接屏 -> 前 2 个预分配给外接屏，第 3 个进待分配池，内置屏绝不分配
        let first = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: ["192.168.3.160", "192.168.3.75:5555", "192.168.3.88:5555"],
            slots: initialSlots,
            unassignedIps: []
        )
        try ssExpectEqual(first.changed, true)
        try ssExpectEqual(first.slots[0].adbIp, "")
        try ssExpectEqual(first.slots[0].adbEnabled, false)
        try ssExpectEqual(first.slots[1].adbIp, "192.168.3.160:5555")
        try ssExpectEqual(first.slots[1].adbEnabled, true)
        try ssExpectEqual(first.slots[2].adbIp, "192.168.3.75:5555")
        try ssExpectEqual(first.slots[2].adbEnabled, true)
        try ssExpectEqual(first.unassignedIps, ["192.168.3.88:5555"])

        // 若某 IP 曾被用户显式解绑，再次扫描时留在待分配池而不强行重新填回空屏幕
        let slotsWithFree = [
            ScreenIpSlot(displayId: 1, isBuiltin: true),
            ScreenIpSlot(displayId: 2, isBuiltin: false, adbIp: "192.168.3.160:5555", adbEnabled: true),
            ScreenIpSlot(displayId: 3, isBuiltin: false, adbIp: "", adbEnabled: false),
        ]
        let second = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: ["192.168.3.160:5555", "192.168.3.75:5555"],
            slots: slotsWithFree,
            unassignedIps: [],
            explicitlyUnboundIps: ["192.168.3.75:5555"]
        )
        try ssExpectEqual(second.slots[2].adbIp, "", "主动解绑过的 IP 不应自动重绑回屏幕")
        try ssExpectEqual(second.unassignedIps, ["192.168.3.75:5555"])
    }

    check("屏幕间拖拽 IP：双屏均有 IP 时精准互换，拖入无 IP 屏幕时转移并清空源屏幕") {
        let slots = [
            ScreenIpSlot(displayId: 1, isBuiltin: true),
            ScreenIpSlot(displayId: 2, isBuiltin: false, adbIp: "192.168.3.160:5555", adbEnabled: true),
            ScreenIpSlot(displayId: 3, isBuiltin: false, adbIp: "192.168.3.75:5555", adbEnabled: true),
            ScreenIpSlot(displayId: 4, isBuiltin: false, adbIp: "", adbEnabled: false),
        ]

        // 1. 屏幕 2 -> 屏幕 3（两者都有 IP）：互换
        let swapped = ScreenIpBindingEngine.applyDrop(
            source: .screen(displayId: 2),
            targetDisplayId: 3,
            slots: slots,
            unassignedIps: []
        )
        try ssExpectEqual(swapped.changed, true)
        try ssExpectEqual(swapped.slots[1].adbIp, "192.168.3.75:5555")
        try ssExpectEqual(swapped.slots[2].adbIp, "192.168.3.160:5555")

        // 2. 屏幕 2 -> 屏幕 4（目标无 IP，如把误配给 LG 的 IP 拖到 Redmi）：转移并还原屏幕 2 为普通屏
        let transferred = ScreenIpBindingEngine.applyDrop(
            source: .screen(displayId: 2),
            targetDisplayId: 4,
            slots: slots,
            unassignedIps: []
        )
        try ssExpectEqual(transferred.changed, true)
        try ssExpectEqual(transferred.slots[1].adbIp, "")
        try ssExpectEqual(transferred.slots[1].adbEnabled, false)
        try ssExpectEqual(transferred.slots[1].bleEnabled, false)
        try ssExpectEqual(transferred.slots[3].adbIp, "192.168.3.160:5555")
        try ssExpectEqual(transferred.slots[3].adbEnabled, true)

        // 3. 拖到内置屏或拖到自身：拒绝变更
        let ontoBuiltin = ScreenIpBindingEngine.applyDrop(
            source: .screen(displayId: 2),
            targetDisplayId: 1,
            slots: slots,
            unassignedIps: []
        )
        try ssExpectEqual(ontoBuiltin.changed, false)

        let ontoSelf = ScreenIpBindingEngine.applyDrop(
            source: .screen(displayId: 2),
            targetDisplayId: 2,
            slots: slots,
            unassignedIps: []
        )
        try ssExpectEqual(ontoSelf.changed, false)
    }

    check("待分配 IP 池拖入与点击 × 解绑：支持退回池、替换旧 IP 及按蓝牙状态决定是否移除配置") {
        let slots = [
            ScreenIpSlot(displayId: 1, isBuiltin: true),
            ScreenIpSlot(displayId: 2, isBuiltin: false, adbIp: "192.168.3.160:5555", adbEnabled: true, blePaired: false, bleEnabled: false),
            ScreenIpSlot(displayId: 3, isBuiltin: false, adbIp: "192.168.3.75:5555", adbEnabled: true, blePaired: true, bleEnabled: true),
            ScreenIpSlot(displayId: 4, isBuiltin: false, adbIp: "", adbEnabled: false),
        ]

        // 1. 解绑未配对蓝牙的屏幕 2：IP 进待分配池，且应移除 MonitorProfile 还原为纯粹普通外接屏
        let unbindPlain = ScreenIpBindingEngine.unbindIp(
            displayId: 2,
            slots: slots,
            unassignedIps: []
        )
        try ssExpectEqual(unbindPlain.result.changed, true)
        try ssExpectEqual(unbindPlain.unboundIp, "192.168.3.160:5555")
        try ssExpectEqual(unbindPlain.shouldRemoveProfile, true)
        try ssExpectEqual(unbindPlain.result.slots[1].adbIp, "")
        try ssExpectEqual(unbindPlain.result.slots[1].adbEnabled, false)
        try ssExpectEqual(unbindPlain.result.unassignedIps, ["192.168.3.160:5555"])

        // 2. 解绑已配对蓝牙的屏幕 3：IP 进待分配池，但保留 MonitorProfile 与蓝牙通道
        let unbindBle = ScreenIpBindingEngine.unbindIp(
            displayId: 3,
            slots: unbindPlain.result.slots,
            unassignedIps: unbindPlain.result.unassignedIps
        )
        try ssExpectEqual(unbindBle.result.changed, true)
        try ssExpectEqual(unbindBle.shouldRemoveProfile, false)
        try ssExpectEqual(unbindBle.result.slots[2].adbIp, "")
        try ssExpectEqual(unbindBle.result.slots[2].blePaired, true)
        try ssExpectEqual(unbindBle.result.slots[2].bleEnabled, true)
        try ssExpectEqual(unbindBle.result.unassignedIps, ["192.168.3.160:5555", "192.168.3.75:5555"])

        // 3. 从待分配池拖入空白屏幕 4：填入并自动开启无线 ADB
        let dropToEmpty = ScreenIpBindingEngine.applyDrop(
            source: .pool(ip: "192.168.3.160:5555"),
            targetDisplayId: 4,
            slots: unbindBle.result.slots,
            unassignedIps: unbindBle.result.unassignedIps
        )
        try ssExpectEqual(dropToEmpty.changed, true)
        try ssExpectEqual(dropToEmpty.slots[3].adbIp, "192.168.3.160:5555")
        try ssExpectEqual(dropToEmpty.slots[3].adbEnabled, true)
        try ssExpectEqual(dropToEmpty.unassignedIps, ["192.168.3.75:5555"])

        // 4. 从待分配池拖入已有 IP 的屏幕 4：新 IP 替换上去，原 IP 自动退回待分配池
        let dropReplace = ScreenIpBindingEngine.applyDrop(
            source: .pool(ip: "192.168.3.75:5555"),
            targetDisplayId: 4,
            slots: dropToEmpty.slots,
            unassignedIps: dropToEmpty.unassignedIps
        )
        try ssExpectEqual(dropReplace.changed, true)
        try ssExpectEqual(dropReplace.slots[3].adbIp, "192.168.3.75:5555")
        try ssExpectEqual(dropReplace.unassignedIps, ["192.168.3.160:5555"])
    }

    check("两阶段蓝牙遮罩门禁与配对凭证判定：配对后关闭 ADB 仍保持解锁") {
        // 默认未配置 BluetoothConfig 不算已配对
        let freshBle = BluetoothConfig(enabled: false)
        try ssExpectEqual(freshBle.hasPairedCredentials, false)

        // 一键配置或手动保存非默认 Token 后，即使关闭蓝牙开关仍保持已配对状态
        let pairedOff = BluetoothConfig(enabled: false, token: "13663747", deviceId: "651A-EBBB")
        try ssExpectEqual(pairedOff.hasPairedCredentials, true)

        // 空 Token 绝不算已配对
        let emptyToken = BluetoothConfig(enabled: false, token: "")
        try ssExpectEqual(emptyToken.hasPairedCredentials, false)

        // 阶段一：未配对且无线 ADB 未启用或未连通验证 -> 锁定
        try ssExpectEqual(
            ScreenIpBindingEngine.isBluetoothCardUnlocked(adbEnabled: false, adbVerified: false, blePaired: false),
            false
        )
        try ssExpectEqual(
            ScreenIpBindingEngine.isBluetoothCardUnlocked(adbEnabled: true, adbVerified: false, blePaired: false),
            false
        )
        try ssExpectEqual(
            ScreenIpBindingEngine.isBluetoothCardUnlocked(adbEnabled: false, adbVerified: true, blePaired: false),
            false
        )

        // 阶段二：无线 ADB 已开启并验证连通 -> 解锁
        try ssExpectEqual(
            ScreenIpBindingEngine.isBluetoothCardUnlocked(adbEnabled: true, adbVerified: true, blePaired: false),
            true
        )

        // 配对后关闭无线 ADB / 断网 -> 依然保持解锁
        try ssExpectEqual(
            ScreenIpBindingEngine.isBluetoothCardUnlocked(adbEnabled: false, adbVerified: false, blePaired: true),
            true
        )
    }

    if failed > 0 {
        fputs("❌ ScreenSettingsTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 ScreenSettings 单元测试通过")
}
