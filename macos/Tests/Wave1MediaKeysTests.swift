import CoreGraphics
import Foundation

private struct Wave1MediaKeysAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func w1cExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw Wave1MediaKeysAssertionFailure(description: message)
    }
}

private func w1cExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw Wave1MediaKeysAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runWave1MediaKeysTests() {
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

    print("Wave1MediaKeys & CursorScreenClassification:")

    check("DisplayCursorResolver.classifyScreen：区分内置屏、在线智能屏、离线/未绑定智能屏、普通外接屏与未知屏") {
        let builtin = SystemDisplayInfo(
            id: 1,
            name: "Built-in Retina Display",
            isBuiltin: true,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 1512,
            height: 982
        )
        let smartOnline = SystemDisplayInfo(
            id: 2,
            name: "Redmi G Pro 27U",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: true,
            width: 3840,
            height: 2160,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            displayUUID: "UUID-SMART-ONLINE"
        )
        let smartOffline = SystemDisplayInfo(
            id: 3,
            name: "Redmi G Pro 27U (2)",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 3840,
            height: 2160,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            displayUUID: "UUID-SMART-OFFLINE"
        )
        let smartUnbound = SystemDisplayInfo(
            id: 4,
            name: "Redmi G Pro 27U (3)",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 3840,
            height: 2160,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            displayUUID: "UUID-SMART-UNBOUND"
        )
        let ordinaryExternal = SystemDisplayInfo(
            id: 5,
            name: "Redmi 2K",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 2560,
            height: 1440,
            vendorId: 0x61A9,
            modelId: 0x27B2,
            displayUUID: "UUID-ORDINARY"
        )

        let displays = [builtin, smartOnline, smartOffline, smartUnbound, ordinaryExternal]
        let onlineMonitorId = UUID()
        let offlineMonitorId = UUID()
        let bindings = [
            DisplayCursorResolver.MonitorBinding(
                monitorId: onlineMonitorId,
                linkedDisplayId: 2,
                isOnline: true,
                displayName: "Main 27U",
                linkedDisplayUUID: "UUID-SMART-ONLINE"
            ),
            DisplayCursorResolver.MonitorBinding(
                monitorId: offlineMonitorId,
                linkedDisplayId: 3,
                isOnline: false,
                displayName: "Offline 27U",
                linkedDisplayUUID: "UUID-SMART-OFFLINE"
            ),
        ]

        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 1, displays: displays, monitors: bindings),
            .builtin
        )
        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 2, displays: displays, monitors: bindings),
            .smartMonitor(onlineMonitorId)
        )
        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 3, displays: displays, monitors: bindings),
            .offlineOrUnboundSmartMonitor
        )
        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 4, displays: displays, monitors: bindings),
            .offlineOrUnboundSmartMonitor
        )
        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 5, displays: displays, monitors: bindings),
            .ordinaryExternal
        )
        try w1cExpectEqual(
            DisplayCursorResolver.classifyScreen(atDisplayId: 999, displays: displays, monitors: bindings),
            .unknown
        )

        // 校验旧签名 resolveMonitor 行为完全兼容
        try w1cExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: displays, monitors: bindings),
            onlineMonitorId
        )
        try w1cExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 1, displays: displays, monitors: bindings),
            nil
        )
        try w1cExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 3, displays: displays, monitors: bindings),
            nil
        )
        try w1cExpectEqual(
            DisplayCursorResolver.resolveMonitor(atDisplayId: 5, displays: displays, monitors: bindings),
            nil
        )
    }

    check("BrightnessKeyMapper：F14/F15 映射、普通键放行与修饰键过滤") {
        let f14Down = BrightnessKeyMapper.decodeFunctionBrightnessKey(
            keyCode: 107,
            isDown: true,
            isRepeat: false,
            modifiers: []
        )
        try w1cExpectEqual(
            f14Down,
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, isRepeat: false, modifiers: [])
        )

        let f15Repeat = BrightnessKeyMapper.decodeFunctionBrightnessKey(
            keyCode: 113,
            isDown: true,
            isRepeat: true,
            modifiers: []
        )
        try w1cExpectEqual(
            f15Repeat,
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: true, modifiers: [])
        )

        let f15Up = BrightnessKeyMapper.decodeFunctionBrightnessKey(
            keyCode: 113,
            isDown: false,
            isRepeat: true,
            modifiers: []
        )
        try w1cExpectEqual(
            f15Up,
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .up, isRepeat: false, modifiers: [])
        )

        // 允许 Shift+Option（微调）与 Option 交由 VolumeKeyPolicy 处理
        let f14ShiftOpt = BrightnessKeyMapper.decodeFunctionBrightnessKey(
            keyCode: 107,
            isDown: true,
            isRepeat: false,
            modifiers: [.shift, .option]
        )
        try w1cExpect(f14ShiftOpt != nil, "Shift+Option+F14 应构造亮度事件交由策略决定")

        // 含 Command 或 Control 时原样放行（返回 nil）
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeFunctionBrightnessKey(keyCode: 107, isDown: true, isRepeat: false, modifiers: [.command]),
            nil
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeFunctionBrightnessKey(keyCode: 113, isDown: true, isRepeat: false, modifiers: [.control]),
            nil
        )

        // 普通按键必须返回 nil
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeFunctionBrightnessKey(keyCode: 0, isDown: true, isRepeat: false, modifiers: []),
            nil
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeFunctionBrightnessKey(keyCode: 36, isDown: true, isRepeat: false, modifiers: []),
            nil
        )

        // 与 VolumeKeyPolicy 联动验证
        var policy = VolumeKeyPolicy()
        try w1cExpectEqual(
            policy.decide(event: f14Down!, shouldCaptureVolume: false, shouldCaptureBrightness: true),
            .consume(.brightnessDown(isRepeat: false))
        )
        let f14Up = BrightnessKeyMapper.decodeFunctionBrightnessKey(
            keyCode: 107,
            isDown: false,
            isRepeat: false,
            modifiers: []
        )!
        try w1cExpectEqual(
            policy.decide(event: f14Up, shouldCaptureVolume: false, shouldCaptureBrightness: true),
            .consume(.brightnessDownReleased)
        )
        try w1cExpectEqual(
            policy.decide(event: f14ShiftOpt!, shouldCaptureVolume: false, shouldCaptureBrightness: true),
            .passThrough
        )
    }

    check("BrightnessKeyMapper：HID Consumer Page (0x0C) 0x006F/0x0070 解码") {
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x0C, usage: 0x006F, integerValue: 1),
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, modifiers: [])
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x0C, usage: 0x006F, integerValue: 0),
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .up, isRepeat: false, modifiers: [])
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x0C, usage: 0x0070, integerValue: 1),
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, isRepeat: false, modifiers: [])
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x0C, usage: 0x0070, integerValue: 0),
            VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .up, isRepeat: false, modifiers: [])
        )
        // 非 Consumer Page 或非亮度 Usage 必须忽略
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x07, usage: 0x006F, integerValue: 1),
            nil
        )
        try w1cExpectEqual(
            BrightnessKeyMapper.decodeHIDConsumerBrightness(usagePage: 0x0C, usage: 0x00E9, integerValue: 1),
            nil
        )
    }

    check("BrightnessKeyDeduplicator：CGEventTap 与 IOHID 40ms 双向去重窗口与边界") {
        var dedup = BrightnessKeyDeduplicator(windowSeconds: 0.040)

        // 1. CGEventTap 先到，IOHID 在 15ms 后到达 -> 忽略 IOHID
        try w1cExpectEqual(
            dedup.recordCGEventAndShouldDispatch(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, at: 10.000),
            true
        )
        try w1cExpectEqual(
            dedup.shouldAcceptHIDEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, at: 10.015),
            false
        )

        // 2. 同一按键不同状态（up）不被 down 去重误杀
        try w1cExpectEqual(
            dedup.shouldAcceptHIDEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .up, at: 10.020),
            true
        )

        // 3. 超过 40ms 窗口后 IOHID 正常放行
        try w1cExpectEqual(
            dedup.recordCGEventAndShouldDispatch(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, isRepeat: false, at: 20.000),
            true
        )
        try w1cExpectEqual(
            dedup.shouldAcceptHIDEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, at: 20.045),
            true
        )

        // 4. IOHID 先到，CGEventTap 10ms 后到达 -> CGEventTap 不重复派发，但 repeat 事件不抑制
        try w1cExpectEqual(
            dedup.shouldAcceptHIDEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, at: 30.000),
            true
        )
        try w1cExpectEqual(
            dedup.recordCGEventAndShouldDispatch(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, at: 30.010),
            false
        )
        try w1cExpectEqual(
            dedup.recordCGEventAndShouldDispatch(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: true, at: 30.020),
            true
        )

        // 5. reset 清空历史记录
        dedup.reset()
        try w1cExpectEqual(
            dedup.shouldAcceptHIDEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, at: 30.025),
            true
        )
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 Wave1MediaKeys 单元测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 Wave1MediaKeys 测试失败\n", stderr)
        exit(1)
    }
}
