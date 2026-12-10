import Foundation

private struct DisplayIdentityAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func dirExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw DisplayIdentityAssertionFailure(description: message)
    }
}

private func dirExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw DisplayIdentityAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runDisplayIdentityRotationTests() {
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

    print("DisplayIdentityRotation:")

    check("旋转角度规范化为 0/90/180/270 与横竖屏 isPortrait 判定（含 1440×2560 兜底）") {
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(0), 0)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(90), 90)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(180), 180)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(270), 270)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(-90), 270)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(360), 0)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(450), 90)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(89.6), 90)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(270.4), 270)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(Double.nan), 0)
        try dirExpectEqual(SystemDisplayInfo.normalizeRotation(Double.infinity), 0)

        let landscape = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160
        )
        try dirExpectEqual(landscape.isPortrait, false)

        let upsideDown = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, rotationDegrees: 180, refreshRateHz: 160
        )
        try dirExpectEqual(upsideDown.isPortrait, false)

        let portrait90 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144
        )
        try dirExpectEqual(portrait90.isPortrait, true)

        let portrait270 = SystemDisplayInfo(
            id: 4, name: "Mi Monitor (3)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: -90, refreshRateHz: 144
        )
        try dirExpectEqual(portrait270.rotationDegrees, 270)
        try dirExpectEqual(portrait270.isPortrait, true)

        // rotationDegrees == 0 但像素高大于宽的外接屏也判定为竖屏
        let portraitByDimensions = SystemDisplayInfo(
            id: 5, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 0, refreshRateHz: 144
        )
        try dirExpectEqual(portraitByDimensions.isPortrait, true)

        // 内置屏始终不视为外接竖屏
        let builtin = SystemDisplayInfo(
            id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false,
            width: 1964, height: 3024, rotationDegrees: 90, refreshRateHz: 120
        )
        try dirExpectEqual(builtin.isPortrait, false)

        // 软件临时关闭但保留缓存旋转角度的外接竖屏，仍维持竖屏判定
        let softDisabledPortrait = SystemDisplayInfo(
            id: 6, name: "Mi Monitor (1)", isBuiltin: false, isActive: false, isOnline: true, isMain: false,
            width: 0, height: 0, rotationDegrees: 90, refreshRateHz: 144
        )
        try dirExpectEqual(softDisabledPortrait.isPortrait, true)
    }

    check("subtitle 与 pickerLabel：正确拼接角色、竖屏、分辨率与刷新率，无刷新率或 0Hz 自动省略") {
        let main160 = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160
        )
        try dirExpectEqual(main160.subtitle, "主屏 · 2560×1440 @ 160Hz")
        try dirExpectEqual(main160.pickerLabel, "Mi Monitor (2)（主屏 · 2560×1440 @ 160Hz）")

        let portrait144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144
        )
        try dirExpectEqual(portrait144.subtitle, "外接 · 竖屏 · 1440×2560 @ 144Hz")
        try dirExpectEqual(portrait144.pickerLabel, "Mi Monitor (1)（外接 · 竖屏 · 1440×2560 @ 144Hz）")

        let zeroHz = SystemDisplayInfo(
            id: 4, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 3840, height: 2160, rotationDegrees: 0, refreshRateHz: 0
        )
        try dirExpectEqual(zeroHz.refreshRateHz, nil)
        try dirExpectEqual(zeroHz.subtitle, "外接 · 3840×2160")

        let nilHzPortrait = SystemDisplayInfo(
            id: 5, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 270, refreshRateHz: nil
        )
        try dirExpectEqual(nilHzPortrait.subtitle, "外接 · 竖屏 · 1440×2560")

        let disabledCached = SystemDisplayInfo(
            id: 6, name: "Mi Monitor (1)", isBuiltin: false, isActive: false, isOnline: true, isMain: false,
            width: 0, height: 0, rotationDegrees: 90, refreshRateHz: 144
        )
        try dirExpectEqual(disabledCached.subtitle, "外接 · 竖屏 · 已关闭 · 144Hz")

        let builtin = SystemDisplayInfo(
            id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false,
            width: 3024, height: 1964
        )
        try dirExpectEqual(builtin.subtitle, "内置 · 3024×1964")
    }

    check("名称刷新率提取：识别 144hz/160Hz/120 HZ，忽略型号数字与模糊双刷新率") {
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "Redmi G Pro 27U 160hz"), 160)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "Redmi G Pro 27U 144Hz"), 144)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "副屏 @ 120 HZ"), 120)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "240hz副屏"), 240)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "Redmi G Pro 27U"), nil)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "0hz"), nil)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "1144hz"), nil)
        try dirExpectEqual(DisplayIdentityMapper.extractRefreshRateHz(from: "144hz / 160hz"), nil)
    }

    check("物理屏幕映射：显式绑定优先 + 名称刷新率智能配对 + 稳定顺序兜底") {
        let builtin = SystemDisplayInfo(
            id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false,
            width: 3024, height: 1964, rotationDegrees: 0, refreshRateHz: nil
        )
        let main160 = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160
        )
        let side144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144
        )
        let third60 = SystemDisplayInfo(
            id: 4, name: "Dell U2723QE", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 3840, height: 2160, rotationDegrees: 0, refreshRateHz: 60
        )
        let displays = [builtin, main160, side144, third60]

        let id144 = UUID()
        let id160 = UUID()

        // 1. 未显式绑定且配置顺序与主屏顺序相反：按名称中的 144hz / 160hz 精准配对
        let hzMonitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: nil),
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: nil),
        ]
        let hzMap = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: hzMonitors)
        try dirExpectEqual(hzMap.monitorIdByDisplayId[3], id144, "144Hz 竖屏应精准映射到 144hz 配置")
        try dirExpectEqual(hzMap.monitorIdByDisplayId[2], id160, "160Hz 主屏应精准映射到 160hz 配置")
        try dirExpectEqual(hzMap.displayIdByMonitorId[id144], 3)
        try dirExpectEqual(hzMap.displayIdByMonitorId[id160], 2)
        try dirExpectEqual(hzMap.monitorIdByDisplayId[1], nil, "内置屏不得映射红米配置")
        try dirExpectEqual(hzMap.monitorIdByDisplayId[4], nil, "第三台无关副屏不得被误映射")

        // 自定义名称贯通解析
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: main160, monitors: hzMonitors, mapping: hzMap),
            "Redmi G Pro 27U 160hz"
        )
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: side144, monitors: hzMonitors, mapping: hzMap),
            "Redmi G Pro 27U 144hz"
        )
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: builtin, monitors: hzMonitors, mapping: hzMap),
            "内置显示器"
        )
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: third60, monitors: hzMonitors, mapping: hzMap),
            "Dell U2723QE"
        )

        // 2. 显式 linkedDisplayId 永远优先（即便名称里含其他 Hz）
        let explicitMonitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: 2),
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: nil),
        ]
        let explicitMap = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: explicitMonitors)
        try dirExpectEqual(explicitMap.monitorIdByDisplayId[2], id144, "显式绑定应覆盖名称 Hz")
        // 剩余的 id160 找不到未占用的 160Hz 屏，于是按稳定顺序兜底到 ID 最小的未绑定活跃外接屏 (3)
        try dirExpectEqual(explicitMap.monitorIdByDisplayId[3], id160)

        // 3. 混合场景：仅一台带 144hz，另一台无刷新率标签，且含未改名空串回退
        let idUnnamed = UUID()
        let mixedMonitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: idUnnamed, displayName: "   ", linkedDisplayId: nil),
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "竖屏 144Hz", linkedDisplayId: nil),
        ]
        let mixedMap = DisplayIdentityMapper.resolvedMonitorMap(displays: [builtin, main160, side144], monitors: mixedMonitors)
        try dirExpectEqual(mixedMap.monitorIdByDisplayId[3], id144)
        try dirExpectEqual(mixedMap.monitorIdByDisplayId[2], idUnnamed)
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: main160, monitors: mixedMonitors, mapping: mixedMap),
            "Mi Monitor (2)",
            "空名称应回退系统屏幕名"
        )

        // 4. 刷新率冲突（两台外接屏同为 144Hz）时不盲猜，回退到主屏优先 → ID 升序
        let dupA = SystemDisplayInfo(
            id: 10, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 144
        )
        let dupB = SystemDisplayInfo(
            id: 20, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 144
        )
        let dupMap = DisplayIdentityMapper.resolvedMonitorMap(displays: [dupA, dupB], monitors: hzMonitors)
        try dirExpectEqual(dupMap.monitorIdByDisplayId[20], id144, "主屏应按稳定顺序匹配列表第一个未绑定配置")
        try dirExpectEqual(dupMap.monitorIdByDisplayId[10], id160)
    }

    check("软关闭外接屏保留缓存刷新率时仍维持自定义名称映射，且光标亮度键路由共享智能 Hz 匹配") {
        let main160 = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160
        )
        let disabled144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: false, isOnline: true, isMain: false,
            width: 0, height: 0, rotationDegrees: 90, refreshRateHz: 144
        )
        let id144 = UUID()
        let id160 = UUID()
        let entries = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: nil),
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: nil),
        ]
        let map = DisplayIdentityMapper.resolvedMonitorMap(displays: [main160, disabled144], monitors: entries)
        try dirExpectEqual(
            DisplayIdentityMapper.resolvedDisplayTitle(for: disabled144, monitors: entries, mapping: map),
            "Redmi G Pro 27U 144hz"
        )

        // 光标路由同样享受智能 Hz 配对
        let activeSide144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144
        )
        let bindings = [
            DisplayCursorResolver.MonitorBinding(monitorId: id144, linkedDisplayId: nil, isOnline: true, displayName: "Redmi G Pro 27U 144hz"),
            DisplayCursorResolver.MonitorBinding(monitorId: id160, linkedDisplayId: nil, isOnline: true, displayName: "Redmi G Pro 27U 160hz"),
        ]
        try dirExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: [main160, activeSide144], monitors: bindings),
            id160
        )
        try dirExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 3, displays: [main160, activeSide144], monitors: bindings),
            id144
        )
    }

    if failed > 0 {
        fputs("❌ DisplayIdentityRotationTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 DisplayIdentityRotation 单元测试通过")
    }
}
