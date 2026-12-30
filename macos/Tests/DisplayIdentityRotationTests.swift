import CoreGraphics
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
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160, vendorId: 0x61A9, modelId: 0x27B3
        )
        let side144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144, vendorId: 0x61A9, modelId: 0x27B3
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
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 144, vendorId: 0x61A9, modelId: 0x27B3
        )
        let dupB = SystemDisplayInfo(
            id: 20, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 144, vendorId: 0x61A9, modelId: 0x27B3
        )
        let dupMap = DisplayIdentityMapper.resolvedMonitorMap(displays: [dupA, dupB], monitors: hzMonitors)
        try dirExpectEqual(dupMap.monitorIdByDisplayId[20], id144, "主屏应按稳定顺序匹配列表第一个未绑定配置")
        try dirExpectEqual(dupMap.monitorIdByDisplayId[10], id160)
    }

    check("软关闭外接屏保留缓存刷新率时仍维持自定义名称映射，且光标亮度键路由共享智能 Hz 匹配") {
        let main160 = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 160, vendorId: 0x61A9, modelId: 0x27B3
        )
        let disabled144 = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: false, isOnline: true, isMain: false,
            width: 0, height: 0, rotationDegrees: 90, refreshRateHz: 144, vendorId: 0x61A9, modelId: 0x27B3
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
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 144, vendorId: 0x61A9, modelId: 0x27B3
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

    check("swappedBindings：同刷新率 120Hz 双屏未绑定时交叉互换产出显式映射，且支持往返互换与边界保护") {
        let builtin = SystemDisplayInfo(
            id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false,
            width: 3024, height: 1964, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: -1512, y: 458, width: 1512, height: 982)
        )
        let mainLandscape = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        let sidePortrait = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 120,
            bounds: CGRect(x: 2560, y: -560, width: 1440, height: 2560), vendorId: 0x61A9, modelId: 0x27B3
        )
        let displays = [builtin, mainLandscape, sidePortrait]

        let id160 = UUID()
        let id144 = UUID()

        // 1. 实机场景：两台同 120Hz、linkedDisplayId 均为 nil
        let initialMonitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: nil),
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: nil),
        ]
        let initialMap = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: initialMonitors)
        try dirExpectEqual(initialMap.displayIdByMonitorId[id160], 2)
        try dirExpectEqual(initialMap.displayIdByMonitorId[id144], 3)

        let firstSwap = DisplayIdentityMapper.swappedBindings(displays: displays, monitors: initialMonitors)
        try dirExpectEqual(firstSwap, [id160: 3, id144: 2], "首次互换应产出交叉后的显式 DisplayID")

        // 2. 落盘显式绑定后，再次调用可完整往返互换
        let explicitAfterFirstSwap = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: firstSwap?[id160]),
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: firstSwap?[id144]),
        ]
        let swappedMap = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: explicitAfterFirstSwap)
        try dirExpectEqual(swappedMap.displayIdByMonitorId[id160], 3)
        try dirExpectEqual(swappedMap.displayIdByMonitorId[id144], 2)

        let secondSwap = DisplayIdentityMapper.swappedBindings(displays: displays, monitors: explicitAfterFirstSwap)
        try dirExpectEqual(secondSwap, [id160: 2, id144: 3], "再次互换应恢复原始对应关系")

        // 3. 混合状态（仅 1 台显式绑定 + 1 台 nil）也可互换为双显式绑定
        let mixedMonitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: id160, displayName: "Redmi G Pro 27U 160hz", linkedDisplayId: 2),
            DisplayIdentityMapper.MonitorEntry(monitorId: id144, displayName: "Redmi G Pro 27U 144hz", linkedDisplayId: nil),
        ]
        try dirExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: displays, monitors: mixedMonitors),
            [id160: 3, id144: 2]
        )

        // 4. 边界：单外接屏 / 单配置 / 3 台已映射配置不支持二元互换
        try dirExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: [builtin, mainLandscape], monitors: initialMonitors),
            nil
        )
        try dirExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: displays, monitors: [initialMonitors[0]]),
            nil
        )
        let thirdExternal = SystemDisplayInfo(
            id: 4, name: "Third Smart", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 60,
            bounds: CGRect(x: 4000, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        // 3 外接屏但仅 2 台配置：允许互换这 2 台已映射配置
        try dirExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: displays + [thirdExternal], monitors: initialMonitors),
            [id160: 3, id144: 2]
        )
        // 3 外接屏且 3 台配置：返回 nil
        let threeMonitors = initialMonitors + [
            DisplayIdentityMapper.MonitorEntry(monitorId: UUID(), displayName: "Third", linkedDisplayId: nil),
        ]
        try dirExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: displays + [thirdExternal], monitors: threeMonitors),
            nil
        )
    }

    check("多外接屏相对方位标签 spatialTag（左屏/右屏、上屏/下屏）与引导页自动预选未绑定外接屏") {
        let builtin = SystemDisplayInfo(
            id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false,
            width: 3024, height: 1964, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: 0, y: 1440, width: 1512, height: 982)
        )
        let leftLandscape = SystemDisplayInfo(
            id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        let rightPortrait = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 120,
            bounds: CGRect(x: 2560, y: -560, width: 1440, height: 2560), vendorId: 0x61A9, modelId: 0x27B3
        )
        let horizontalDisplays = [builtin, leftLandscape, rightPortrait]

        try dirExpectEqual(leftLandscape.spatialTag(among: horizontalDisplays), "左屏")
        try dirExpectEqual(rightPortrait.spatialTag(among: horizontalDisplays), "右屏")
        try dirExpectEqual(builtin.spatialTag(among: horizontalDisplays), nil, "内置屏不参与外接屏方位标注")
        try dirExpectEqual(leftLandscape.spatialTag(among: [builtin, leftLandscape]), nil, "单外接屏不显示方位标签")

        // 负 X 坐标（左竖右横）同样准确判定
        let leftPortraitNegX = SystemDisplayInfo(
            id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90, refreshRateHz: 120,
            bounds: CGRect(x: -1440, y: -560, width: 1440, height: 2560), vendorId: 0x61A9, modelId: 0x27B3
        )
        try dirExpectEqual(leftPortraitNegX.spatialTag(among: [leftPortraitNegX, leftLandscape]), "左屏")
        try dirExpectEqual(leftLandscape.spatialTag(among: [leftPortraitNegX, leftLandscape]), "右屏")

        // 上下堆叠布局
        let topScreen = SystemDisplayInfo(
            id: 10, name: "Top", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: 0, y: -1440, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        let bottomScreen = SystemDisplayInfo(
            id: 11, name: "Bottom", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 120,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        try dirExpectEqual(topScreen.spatialTag(among: [topScreen, bottomScreen]), "上屏")
        try dirExpectEqual(bottomScreen.spatialTag(among: [topScreen, bottomScreen]), "下屏")

        // 镜像重合或无几何信息返回 nil
        let mirroredA = SystemDisplayInfo(
            id: 20, name: "Mirror A", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        let mirroredB = SystemDisplayInfo(
            id: 21, name: "Mirror B", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440), vendorId: 0x61A9, modelId: 0x27B3
        )
        try dirExpectEqual(mirroredA.spatialTag(among: [mirroredA, mirroredB]), nil)

        // 引导页自动挑选剩余未绑定外接屏
        let firstId = UUID()
        let secondId = UUID()
        // 第 1 台：尚未保存任何显示器 -> 优先选中主外接屏 (id=2)
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: []
            ),
            2
        )
        // 第 1 台已绑定 id=2 -> 添加第 2 台时自动预选剩余的 id=3
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: [
                    DisplayIdentityMapper.MonitorEntry(monitorId: firstId, displayName: "160hz", linkedDisplayId: 2),
                ]
            ),
            3
        )
        // 第 1 台已绑定 id=3 -> 添加第 2 台时自动预选剩余的 id=2
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: [
                    DisplayIdentityMapper.MonitorEntry(monitorId: firstId, displayName: "144hz", linkedDisplayId: 3),
                ]
            ),
            2
        )
        // 第 1 台旧配置 linkedDisplayId == nil（自动占用主屏 2）-> 添加第 2 台时避开已被自动占用的 2，预选 3
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: [
                    DisplayIdentityMapper.MonitorEntry(monitorId: firstId, displayName: "旧配置", linkedDisplayId: nil),
                ]
            ),
            3
        )
        // excludingMonitorId 排除自身占用
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: [
                    DisplayIdentityMapper.MonitorEntry(monitorId: firstId, displayName: "160hz", linkedDisplayId: 2),
                ],
                excludingMonitorId: firstId
            ),
            2
        )
        // 两块外接屏均已被占用 -> 返回 nil
        try dirExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(
                displays: horizontalDisplays,
                existingMonitors: [
                    DisplayIdentityMapper.MonitorEntry(monitorId: firstId, displayName: "160hz", linkedDisplayId: 2),
                    DisplayIdentityMapper.MonitorEntry(monitorId: secondId, displayName: "144hz", linkedDisplayId: 3),
                ]
            ),
            nil
        )
    }

    check("Loop 4 幽灵 displayKey 判定与 normalizeUUID：全零 UUID 归一化为 nil 并安全回退至 edidDisplayKey") {
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey(""), true)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("   \n\t "), true)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("00000000-0000-0000-0000-000000000000"), true)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("{00000000-0000-0000-0000-000000000000}"), true)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("0000:0000:00000000"), true)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("61A9:27B3:00000001"), false)
        try dirExpectEqual(DisplayIdentityMapper.isInvalidDisplayKey("12345678-1234-1234-1234-1234567890AB"), false)

        try dirExpectEqual(DisplayIdentityMapper.normalizeUUID("00000000-0000-0000-0000-000000000000"), nil)
        try dirExpectEqual(DisplayIdentityMapper.normalizeUUID(" {00000000-0000-0000-0000-000000000000} "), nil)
        try dirExpectEqual(DisplayIdentityMapper.normalizeUUID("0000:0000:00000000"), nil)
        try dirExpectEqual(DisplayIdentityMapper.normalizeUUID("abcd-1234"), "ABCD-1234")

        let ghostUuidDisplay = SystemDisplayInfo(
            id: 10, name: "Redmi G Pro", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, vendorId: 0x61A9, modelId: 0x27B3, serialNumber: 42,
            displayUUID: "00000000-0000-0000-0000-000000000000"
        )
        try dirExpectEqual(ghostUuidDisplay.displayUUID, nil, "全零 UUID 不得写入 SystemDisplayInfo.displayUUID")
        try dirExpectEqual(ghostUuidDisplay.stableSettingsKey, "61A9:27B3:0000002A", "全零 UUID 必须回退至 edidDisplayKey")
    }

    check("Loop 2B DisplayModeSelectionPolicy：优先 HiDPI > 缩放 > 1x，其次最高刷新率与最高像素总数") {
        let candidates: [DisplayModeCandidate] = [
            // index 0: 1x 160Hz
            DisplayModeCandidate(index: 0, width: 2560, height: 1440, pixelWidth: 2560, pixelHeight: 1440, refreshRate: 160.0, isUsableForDesktopGUI: true),
            // index 1: scaled 1.5x 144Hz
            DisplayModeCandidate(index: 1, width: 2560, height: 1440, pixelWidth: 3840, pixelHeight: 2160, refreshRate: 144.0, isUsableForDesktopGUI: true),
            // index 2: HiDPI 2x 60Hz
            DisplayModeCandidate(index: 2, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 60.0, isUsableForDesktopGUI: true),
            // index 3: HiDPI 2x 144Hz -> WINNER
            DisplayModeCandidate(index: 3, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 144.0, isUsableForDesktopGUI: true),
            // index 4: HiDPI 2x 240Hz but NOT usable for desktop GUI -> must skip
            DisplayModeCandidate(index: 4, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 240.0, isUsableForDesktopGUI: false),
            // index 5: wrong logical dimensions
            DisplayModeCandidate(index: 5, width: 1920, height: 1080, pixelWidth: 3840, pixelHeight: 2160, refreshRate: 160.0, isUsableForDesktopGUI: true),
        ]
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(from: candidates, targetLogicalWidth: 2560, targetLogicalHeight: 1440),
            3,
            "应优先选 HiDPI 2x 且刷新率最高的可用桌面模式"
        )

        // Without HiDPI modes, scaled beats 1x even at slightly lower Hz
        let noHiDPI = Array(candidates.prefix(2))
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(from: noHiDPI, targetLogicalWidth: 2560, targetLogicalHeight: 1440),
            1,
            "无 2x HiDPI 时应优先选缩放模式而非 1x"
        )

        // Tie-break on refresh rate -> highest pixel count wins
        let tieRate: [DisplayModeCandidate] = [
            DisplayModeCandidate(index: 10, width: 1440, height: 2560, pixelWidth: 2880, pixelHeight: 5120, refreshRate: 0.0, isUsableForDesktopGUI: true),
            DisplayModeCandidate(index: 11, width: 1440, height: 2560, pixelWidth: 3000, pixelHeight: 5333, refreshRate: -1.0, isUsableForDesktopGUI: true),
        ]
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(from: tieRate, targetLogicalWidth: 1440, targetLogicalHeight: 2560),
            11,
            "刷新率均 <= 0 时应按像素总数最高者胜出"
        )

        // No match -> nil
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(from: candidates, targetLogicalWidth: 3840, targetLogicalHeight: 2160),
            nil
        )
    }

    check("Pillar B DisplayModeSelectionPolicy：精确匹配 Hz/HiDPI、带宽降级取最高 Hz、90°/270° 自动转置与 4K/2K 防塌缩默认模式") {
        let modes4K: [DisplayModeCandidate] = [
            // 0: 1920x1080 1x @ 160Hz (collapsed!)
            DisplayModeCandidate(index: 0, width: 1920, height: 1080, pixelWidth: 1920, pixelHeight: 1080, refreshRate: 160.0, isUsableForDesktopGUI: true),
            // 1: 1920x1080 2x HiDPI @ 144Hz
            DisplayModeCandidate(index: 1, width: 1920, height: 1080, pixelWidth: 3840, pixelHeight: 2160, refreshRate: 144.0, isUsableForDesktopGUI: true),
            // 2: 2560x1440 1x @ 160Hz
            DisplayModeCandidate(index: 2, width: 2560, height: 1440, pixelWidth: 2560, pixelHeight: 1440, refreshRate: 160.0, isUsableForDesktopGUI: true),
            // 3: 2560x1440 2x HiDPI @ 60Hz
            DisplayModeCandidate(index: 3, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 60.0, isUsableForDesktopGUI: true),
            // 4: 2560x1440 2x HiDPI @ 120Hz
            DisplayModeCandidate(index: 4, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 120.0, isUsableForDesktopGUI: true),
            // 5: 2560x1440 2x HiDPI @ 144Hz
            DisplayModeCandidate(index: 5, width: 2560, height: 1440, pixelWidth: 5120, pixelHeight: 2880, refreshRate: 144.0, isUsableForDesktopGUI: true),
            // 6: 3840x2160 1x @ 160Hz
            DisplayModeCandidate(index: 6, width: 3840, height: 2160, pixelWidth: 3840, pixelHeight: 2160, refreshRate: 160.0, isUsableForDesktopGUI: true),
        ]

        // 1) Exact (logicalW, logicalH, preferHiDPI=true, refreshRateHz=120) -> index 4 (NOT 144Hz!)
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(
                from: modes4K,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                preferHiDPI: true,
                targetRefreshRateHz: 120
            ),
            4,
            "精确匹配目标刷新率 120Hz"
        )

        // 2) Exact preferHiDPI=false @ 160Hz -> index 2 (1x 2560x1440 @ 160Hz)
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(
                from: modes4K,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                preferHiDPI: false,
                targetRefreshRateHz: 160
            ),
            2,
            "preferHiDPI=false 必须选择 1x 非 HiDPI 模式"
        )

        // 3) Target Hz (160Hz) unavailable in 2560x1440 HiDPI bucket -> auto-fallback to HIGHEST available Hz (144Hz, index 5), NOT 60Hz!
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(
                from: modes4K,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                preferHiDPI: true,
                targetRefreshRateHz: 160
            ),
            5,
            "目标刷新率 160Hz 不可用时必须回落同桶最高刷新率 144Hz，严禁跌至 60Hz"
        )

        // 4) Auto-transpose under 90°/270°: landscape canonical (2560x1440) matches portrait candidate (1440x2560)!
        let portraitModes: [DisplayModeCandidate] = [
            DisplayModeCandidate(index: 0, width: 1080, height: 1920, pixelWidth: 1080, pixelHeight: 1920, refreshRate: 144.0, isUsableForDesktopGUI: true),
            DisplayModeCandidate(index: 1, width: 1440, height: 2560, pixelWidth: 2880, pixelHeight: 5120, refreshRate: 60.0, isUsableForDesktopGUI: true),
            DisplayModeCandidate(index: 2, width: 1440, height: 2560, pixelWidth: 2880, pixelHeight: 5120, refreshRate: 144.0, isUsableForDesktopGUI: true),
        ]
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectBestModeIndex(
                from: portraitModes,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                effectiveRotationDegrees: 90,
                preferHiDPI: true,
                targetRefreshRateHz: 144
            ),
            2,
            "90° 下必须将 2560x1440 自动转置匹配 1440x2560 HiDPI @ 144Hz"
        )

        // 5) selectOptimalDefaultMode rejects 1920x1080 1x collapse on 4K/2K panels (landscape & portrait)
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectOptimalDefaultMode(from: modes4K, effectiveRotationDegrees: 0),
            5,
            "4K 横屏默认模式必须选 2560x1440 HiDPI @ 144Hz 而非 1920x1080 1x"
        )
        try dirExpectEqual(
            DisplayModeSelectionPolicy.selectOptimalDefaultMode(from: portraitModes, effectiveRotationDegrees: 270),
            2,
            "4K 竖屏默认模式必须选 1440x2560 HiDPI @ 144Hz 而非 1080x1920 1x"
        )

        // 6) curateDisplayModes deduplicates, sorts rates descending, caps <= 24 modes & <= 16 rates, preserves active
        let packed = DisplayModeOptionSnapshot.packId(width: 2560, height: 1440, hidpi: true)
        let unpacked = DisplayModeOptionSnapshot.unpackId(packed)
        try dirExpectEqual(unpacked.width, 2560)
        try dirExpectEqual(unpacked.height, 1440)
        try dirExpectEqual(unpacked.hidpi, true)

        var manyModes: [DisplayModeCandidate] = []
        for i in 0..<30 {
            let w = 1280 + i * 64
            let h = 720 + i * 36
            for hz in stride(from: 30, through: 220, by: 10) { // 20 distinct rates
                manyModes.append(DisplayModeCandidate(
                    index: manyModes.count,
                    width: w, height: h,
                    pixelWidth: w * 2, pixelHeight: h * 2,
                    refreshRate: Double(hz),
                    isUsableForDesktopGUI: true
                ))
            }
        }
        let activeCandidate = manyModes.first! // smallest mode marked active -> MUST survive <= 24 cap!
        let curated = DisplayModeSelectionPolicy.curateDisplayModes(from: manyModes, activeMode: activeCandidate)
        try dirExpect(curated.count <= 24, "精选模式总数不得超过 24")
        try dirExpect(curated.contains(where: { $0.active && $0.w == activeCandidate.width && $0.h == activeCandidate.height }), "当前激活模式必须始终保留")
        for m in curated {
            try dirExpect(m.rates.count <= 16, "单模式刷新率列表不得超过 16")
            try dirExpectEqual(m.rates, m.rates.sorted(by: >), "刷新率必须降序去重排列")
        }
    }

    check("P0 旋转能力缓存：首次乐观返回 true 仅排 1 次探测、命中零重复、in-flight 去重与身份切换重探") {
        let store = DisplayCapabilityCacheStore()
        let idA = DisplayRotationIdentity(displayId: 2, vendorId: 0x61A9, modelId: 0x27B3, serialNumber: 101)
        let idB = DisplayRotationIdentity(displayId: 2, vendorId: 0x10AC, modelId: 0x4123, serialNumber: 202)

        // 1. 首次未命中：返回乐观 true 且仅调度 1 次后台探测
        let r1 = store.beginRotationLookup(identity: idA, isMonitorPanelAvailable: { true })
        try dirExpectEqual(r1, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 1))

        // 2. 第二次立即命中缓存：canRotateCacheHits == 1，不再触发探测
        let r2 = store.beginRotationLookup(identity: idA, isMonitorPanelAvailable: { true })
        try dirExpectEqual(r2, .hit(true))
        let snapAfterHit = store.perfTelemetrySnapshot()
        try dirExpectEqual(snapAfterHit.canRotateCalls, 2)
        try dirExpectEqual(snapAfterHit.canRotateCacheHits, 1)
        try dirExpectEqual(snapAfterHit.canRotateHwProbes, 0)

        // 3. 同 epoch 下缓存项被局部清理但探测仍在途：in-flight 去重禁止重复调度
        store.invalidate(for: idA.displayId, bumpEpoch: false)
        let r3 = store.beginRotationLookup(identity: idA, isMonitorPanelAvailable: { true })
        try dirExpectEqual(r3, .missOptimistic(canRotate: true, shouldScheduleProbe: false, epoch: 1))

        // 4. 真实探测返回 true（与乐观值一致）：不触发回调，后续命中 true
        let notifyTrue = store.completeRotationProbe(identity: idA, capturedEpoch: 1, actualCanRotate: true)
        try dirExpectEqual(notifyTrue, false, "探测结果与乐观值一致时不得触发异步纠偏回调")
        let r4 = store.beginRotationLookup(identity: idA, isMonitorPanelAvailable: { true })
        try dirExpectEqual(r4, .hit(true))

        // 5. 同一 displayId 被不同物理显示器身份（vendor/model/serial）复用：必须未命中并重新探测
        let rIdentityChange = store.beginRotationLookup(identity: idB, isMonitorPanelAvailable: { true })
        try dirExpectEqual(rIdentityChange, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 1))
        // 旧身份的延迟回包不得覆盖新身份缓存
        let staleIdentityNotify = store.completeRotationProbe(identity: idA, capturedEpoch: 1, actualCanRotate: false)
        try dirExpectEqual(staleIdentityNotify, false, "旧物理身份的回包必须丢弃")
        try dirExpectEqual(store.beginRotationLookup(identity: idB, isMonitorPanelAvailable: { true }), .hit(true))

        // 6. MonitorPanel 不可用时直接缓存 false 且不排探测
        let idC = DisplayRotationIdentity(displayId: 3, vendorId: 0x61A9, modelId: 0x27B3, serialNumber: 303)
        let rUnavailable = store.beginRotationLookup(identity: idC, isMonitorPanelAvailable: { false })
        try dirExpectEqual(rUnavailable, .missNoProbe(false))
        try dirExpectEqual(store.beginRotationLookup(identity: idC, isMonitorPanelAvailable: { false }), .hit(false))
    }

    check("P0 旋转能力异步回填纠偏与陈旧 topologyEpoch 强丢弃保护") {
        let store = DisplayCapabilityCacheStore()
        let id = DisplayRotationIdentity(displayId: 7, vendorId: 0x61A9, modelId: 0x27B3, serialNumber: 77)

        // 1. 乐观返回 true，随后后台探测返回 false -> 更新缓存为 false 且通知纠偏一次
        let first = store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true })
        try dirExpectEqual(first, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 1))
        let shouldNotify = store.completeRotationProbe(identity: id, capturedEpoch: 1, actualCanRotate: false)
        try dirExpectEqual(shouldNotify, true, "探测结果 false 与乐观值 true 不同，必须触发回调")
        let afterCorrection = store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true })
        try dirExpectEqual(afterCorrection, .hit(false), "纠偏后后续查询必须直接命中 false")

        // 2. 陈旧 topologyEpoch 丢弃：在 epoch 2 发起探测 -> 失效推进至 epoch 3 -> epoch 2 的 false 回包必须丢弃
        store.invalidate(for: id.displayId, bumpEpoch: true)
        try dirExpectEqual(store.currentTopologyEpoch, 2)
        let epoch2Lookup = store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true })
        try dirExpectEqual(epoch2Lookup, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 2))

        store.invalidate(for: id.displayId, bumpEpoch: true)
        try dirExpectEqual(store.currentTopologyEpoch, 3)

        // epoch 2 探测此时才返回 false：绝不得污染 epoch 3 缓存，绝不得触发回调
        let staleNotify = store.completeRotationProbe(identity: id, capturedEpoch: 2, actualCanRotate: false)
        try dirExpectEqual(staleNotify, false, "陈旧 epoch 探测回包不得触发回调")

        // epoch 3 重新查询仍应未命中并乐观返回 true（证明未被陈旧 false 污染）
        let epoch3Lookup = store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true })
        try dirExpectEqual(epoch3Lookup, .missOptimistic(canRotate: true, shouldScheduleProbe: true, epoch: 3))

        // 即使 epoch 3 已写入乐观条目，再次到来的陈旧 epoch 2 false 回包依然必须丢弃
        let staleLateNotify = store.completeRotationProbe(identity: id, capturedEpoch: 2, actualCanRotate: false)
        try dirExpectEqual(staleLateNotify, false)
        try dirExpectEqual(store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true }), .hit(true))

        // epoch 3 自身探测返回 true：确认并静默完成
        let epoch3Notify = store.completeRotationProbe(identity: id, capturedEpoch: 3, actualCanRotate: true)
        try dirExpectEqual(epoch3Notify, false)
        try dirExpectEqual(store.beginRotationLookup(identity: id, isMonitorPanelAvailable: { true }), .hit(true))
    }

    check("P0 SystemDisplayManager 缓存失效、epoch 推进与低开销遥测 API 联调") {
        let suiteName = "midisplay-test-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let mgr = SystemDisplayManager(defaults: defaults)
        try dirExpectEqual(mgr.currentTopologyEpoch, 1)

        var callbackRegistered = false
        mgr.onDisplayCapabilityCacheUpdated = { callbackRegistered = true }
        try dirExpect(mgr.onDisplayCapabilityCacheUpdated != nil, "onDisplayCapabilityCacheUpdated 回调应成功注册")
        try dirExpectEqual(callbackRegistered, false)

        // displayId == 0 立即返回 false 并计入 canRotateCalls，绝不阻塞
        try dirExpectEqual(mgr.canRotateDisplay(0), false)
        let s1 = mgr.perfTelemetrySnapshot()
        try dirExpectEqual(s1.canRotateCalls, 1)
        try dirExpectEqual(s1.mpDisplayMgrInitCount, 0)
        try dirExpectEqual(s1.topologyEpoch, 1)

        mgr.invalidateDisplayCaches(for: 2, bumpEpoch: false)
        try dirExpectEqual(mgr.currentTopologyEpoch, 1)
        mgr.invalidateDisplayCaches(for: 2, bumpEpoch: true)
        try dirExpectEqual(mgr.currentTopologyEpoch, 2)
        mgr.invalidateDisplayCaches(for: nil, bumpEpoch: true)
        try dirExpectEqual(mgr.currentTopologyEpoch, 3)

        // resetPerfTelemetry 仅清零遥测计数，保留 topologyEpoch
        mgr.resetPerfTelemetry()
        let sReset = mgr.perfTelemetrySnapshot()
        try dirExpectEqual(sReset.canRotateCalls, 0)
        try dirExpectEqual(sReset.topologyEpoch, 3)
    }

    if failed > 0 {
        fputs("❌ DisplayIdentityRotationTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 DisplayIdentityRotation 单元测试通过")
    }
}
