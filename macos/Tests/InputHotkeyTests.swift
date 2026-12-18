import Carbon.HIToolbox
import Foundation

private struct InputHotkeyTestError: Error, CustomStringConvertible {
    let description: String
}

private func ihExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw InputHotkeyTestError(description: message)
    }
}

private func ihExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw InputHotkeyTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runInputHotkeyTests() {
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

    print("InputHotkey & KVM Sync:")

    check("InputSource 与 SourceItem 硬件信号源 ID 一一对齐且 Carbon ID 唯一") {
        try ihExpectEqual(InputSource.dp.sourceId, 29)
        try ihExpectEqual(InputSource.hdmi1.sourceId, 23)
        try ihExpectEqual(InputSource.hdmi2.sourceId, 24)
        try ihExpectEqual(InputSource.usbc.sourceId, 30)

        for item in SourceItem.all {
            let mapped = InputSource.from(sourceId: item.id)
            try ihExpect(mapped != nil, "SourceItem \(item.id) 必须可映射为 InputSource")
            try ihExpectEqual(mapped?.displayName, item.name)
        }
        try ihExpectEqual(InputSource.from(sourceId: 999), nil)

        let ids = Set(InputSource.allCases.map(\.carbonHotKeyId))
        try ihExpectEqual(ids.count, InputSource.allCases.count, "Carbon HotKey ID 不可重复")
    }

    check("快捷键合法性校验：拒绝无主修饰键的单字母/数字/单 Shift、Esc 与纯修饰键") {
        // 无修饰键的单字母 / 数字
        try ihExpect(!HotkeyBinding(keyCode: UInt32(kVK_ANSI_1), carbonModifiers: 0).isValid, "裸数字键必须拒绝")
        try ihExpect(!HotkeyBinding(keyCode: UInt32(kVK_ANSI_A), carbonModifiers: 0).isValid, "裸字母键必须拒绝")
        try ihExpect(HotkeyBinding.makeValid(keyCode: UInt32(kVK_F1), carbonModifiers: 0) == nil, "无修饰键 F1 必须拒绝")

        // 仅 Shift 修饰键（易劫持大写输入与符号输入）
        try ihExpect(
            !HotkeyBinding(keyCode: UInt32(kVK_ANSI_A), carbonModifiers: HotkeyBinding.shiftMask).isValid,
            "单 Shift + 字母必须拒绝"
        )
        try ihExpect(
            !HotkeyBinding(keyCode: UInt32(kVK_ANSI_1), carbonModifiers: HotkeyBinding.shiftMask).isValid,
            "单 Shift + 数字必须拒绝"
        )

        // Esc 与纯修饰键即使附带修饰掩码也不可绑定
        let rejectedKeys: [Int] = [
            kVK_Escape, kVK_Command, kVK_RightCommand, kVK_Shift, kVK_RightShift,
            kVK_CapsLock, kVK_Option, kVK_RightOption, kVK_Control, kVK_RightControl, kVK_Function,
        ]
        for rawKey in rejectedKeys {
            try ihExpect(
                HotkeyBinding.makeValid(
                    keyCode: UInt32(rawKey),
                    carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
                ) == nil,
                "特殊键 \(rawKey) 不可绑定"
            )
        }
        try ihExpect(
            HotkeyBinding.makeValid(keyCode: 0xFF, carbonModifiers: HotkeyBinding.commandMask) == nil,
            "越界虚拟键码不可绑定"
        )

        // 合法组合键（至少含 Control / Option / Command 之一），并自动剥离无关修饰位
        let dirtyMods = HotkeyBinding.controlMask | HotkeyBinding.optionMask | 0xF0000
        let valid = HotkeyBinding.makeValid(keyCode: UInt32(kVK_ANSI_1), carbonModifiers: dirtyMods)
        try ihExpect(valid != nil, "⌃⌥1 应通过校验")
        try ihExpectEqual(valid?.carbonModifiers, HotkeyBinding.controlMask | HotkeyBinding.optionMask)
    }

    check("快捷键显示字符串格式化：覆盖 ⌃⌥⌘1、⌃⇧F1..F19、字母、方向键与导航键") {
        let ctrlOpt1 = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_1),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
        )
        try ihExpectEqual(ctrlOpt1.displayString, "⌃⌥1")

        let ctrlOptCmd1 = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_1),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask | HotkeyBinding.commandMask
        )
        try ihExpectEqual(ctrlOptCmd1.displayString, "⌃⌥⌘1")

        let ctrlShiftF1 = HotkeyBinding(
            keyCode: UInt32(kVK_F1),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.shiftMask
        )
        try ihExpectEqual(ctrlShiftF1.displayString, "⌃⇧F1")

        let allModsF19 = HotkeyBinding(
            keyCode: UInt32(kVK_F19),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask | HotkeyBinding.shiftMask | HotkeyBinding.commandMask
        )
        try ihExpectEqual(allModsF19.displayString, "⌃⌥⇧⌘F19")

        try ihExpectEqual(
            HotkeyBinding(keyCode: UInt32(kVK_ANSI_K), carbonModifiers: HotkeyBinding.optionMask | HotkeyBinding.commandMask).displayString,
            "⌥⌘K"
        )
        try ihExpectEqual(
            HotkeyBinding(keyCode: UInt32(kVK_LeftArrow), carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask).displayString,
            "⌃⌥←"
        )
        try ihExpectEqual(
            HotkeyBinding(keyCode: UInt32(kVK_RightArrow), carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask).displayString,
            "⌃⌥→"
        )
        try ihExpectEqual(
            HotkeyBinding(keyCode: UInt32(kVK_UpArrow), carbonModifiers: HotkeyBinding.commandMask).displayString,
            "⌘↑"
        )
        try ihExpectEqual(
            HotkeyBinding(keyCode: UInt32(kVK_DownArrow), carbonModifiers: HotkeyBinding.commandMask).displayString,
            "⌘↓"
        )
    }

    check("JSON 与 UserDefaults 编解码、冲突组合自动去重及损坏数据防御") {
        let suite = "MonitorSwitchTests.inputHotkeys.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw InputHotkeyTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        let store = InputHotkeyStore(defaults: defaults)
        try ihExpectEqual(store.allBindings(), [:])
        try ihExpectEqual(store.inputHotkeyTarget, .allOnline)
        try ihExpectEqual(store.syncInputSwitchInPanel, false)

        let dpCombo = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_1),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
        )
        let hdmi1Combo = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_2),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
        )
        let invalidBare = HotkeyBinding(keyCode: UInt32(kVK_ANSI_3), carbonModifiers: 0)

        try ihExpect(store.setBinding(dpCombo, for: .dp), "应保存合法 DP 热键")
        try ihExpect(store.setBinding(hdmi1Combo, for: .hdmi1), "应保存合法 HDMI 1 热键")
        try ihExpect(!store.setBinding(invalidBare, for: .usbc), "应拒绝保存非法无修饰键绑定")

        // 重新实例化验证落盘读取
        let reloaded = InputHotkeyStore(defaults: defaults)
        try ihExpectEqual(reloaded.binding(for: .dp), dpCombo)
        try ihExpectEqual(reloaded.binding(for: .hdmi1), hdmi1Combo)
        try ihExpectEqual(reloaded.binding(for: .usbc), nil)

        // 将同一组合键重新绑定到 USB-C 时，旧的 DP 绑定应自动解绑以避免 Carbon 冲突
        try ihExpect(reloaded.setBinding(dpCombo, for: .usbc), "应允许将组合键迁移到新信号源")
        try ihExpectEqual(reloaded.binding(for: .dp), nil)
        try ihExpectEqual(reloaded.binding(for: .usbc), dpCombo)

        // 目标枚举与面板多屏同步开关落盘
        let fixedId = UUID()
        for target in [InputHotkeyTarget.selected, .cursor, .allOnline, .monitor(fixedId)] {
            reloaded.inputHotkeyTarget = target
            try ihExpectEqual(InputHotkeyStore(defaults: defaults).inputHotkeyTarget, target)
        }
        reloaded.syncInputSwitchInPanel = true
        try ihExpectEqual(InputHotkeyStore(defaults: defaults).syncInputSwitchInPanel, true)

        // 全部清除后应移除存储键
        reloaded.setBinding(nil, for: .hdmi1)
        reloaded.setBinding(nil, for: .usbc)
        try ihExpectEqual(reloaded.allBindings(), [:])
        try ihExpect(defaults.object(forKey: InputHotkeyStore.bindingsKey) == nil, "清空后应移除落盘键")

        // 注入含非法无修饰键的脏 JSON，读取时应自动过滤
        let corruptedJSON = #"{"dp":{"keyCode":18,"carbonModifiers":0},"hdmi2":{"keyCode":19,"carbonModifiers":6144}}"#
        defaults.set(Data(corruptedJSON.utf8), forKey: InputHotkeyStore.bindingsKey)
        let sanitized = InputHotkeyStore(defaults: defaults).allBindings()
        try ihExpectEqual(sanitized[.dp], nil)
        try ihExpectEqual(sanitized[.hdmi2]?.displayString, "⌃⌥2")
    }

    check("软 KVM 目标路由解析纯逻辑：allOnline / cursor（回退当前选中）/ selected / 指定显示器 / 面板多屏同步") {
        let leftId = UUID()
        let rightId = UUID()
        let offlineId = UUID()

        let displays: [SystemDisplayInfo] = [
            SystemDisplayInfo(id: 1, name: "Built-in", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964),
            SystemDisplayInfo(id: 10, name: "Redmi Left", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 3840, height: 2160, vendorId: 0x61A9, modelId: 0x27B3),
            SystemDisplayInfo(id: 20, name: "Redmi Right", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 3840, height: 2160, vendorId: 0x61A9, modelId: 0x27B3),
        ]
        let monitors: [InputHotkeyResolver.MonitorCandidate] = [
            .init(id: leftId, linkedDisplayId: 10, isOnline: true),
            .init(id: rightId, linkedDisplayId: 20, isOnline: true),
            .init(id: offlineId, linkedDisplayId: nil, isOnline: false),
        ]

        // 1. allOnline：联动所有在线显示器，跳过离线显示器
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .allOnline,
                monitors: monitors,
                selectedMonitorId: rightId,
                cursorDisplayId: 10,
                systemDisplays: displays
            ),
            [leftId, rightId]
        )

        // 2. selected：仅命中当前选中（若选中离线则返回空）
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .selected,
                monitors: monitors,
                selectedMonitorId: rightId
            ),
            [rightId]
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .selected,
                monitors: monitors,
                selectedMonitorId: offlineId
            ),
            []
        )

        // 3. cursor：鼠标在外接屏 10 上命中 leftId；鼠标移到内置屏 1 时自动回退当前选中 rightId
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .cursor,
                monitors: monitors,
                selectedMonitorId: rightId,
                cursorDisplayId: 10,
                systemDisplays: displays
            ),
            [leftId]
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .cursor,
                monitors: monitors,
                selectedMonitorId: rightId,
                cursorDisplayId: 1,
                systemDisplays: displays
            ),
            [rightId]
        )

        // 4. monitor(UUID)：指定在线显示器精准命中；指定离线显示器绝不误切其他屏；指定已删除 UUID 回退当前选中
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .monitor(leftId),
                monitors: monitors,
                selectedMonitorId: rightId
            ),
            [leftId]
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .monitor(offlineId),
                monitors: monitors,
                selectedMonitorId: rightId
            ),
            []
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolveTargets(
                for: .monitor(UUID()),
                monitors: monitors,
                selectedMonitorId: rightId
            ),
            [rightId]
        )

        // 5. 面板多屏同步解析：开启且 >=2 台配置时同步所有在线显示器；关闭或仅 1 台时只切当前显示器
        try ihExpectEqual(
            InputHotkeyResolver.resolvePanelTargets(
                syncEnabled: true,
                monitors: monitors,
                initiatedMonitorId: leftId
            ),
            [leftId, rightId]
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolvePanelTargets(
                syncEnabled: false,
                monitors: monitors,
                initiatedMonitorId: leftId
            ),
            [leftId]
        )
        try ihExpectEqual(
            InputHotkeyResolver.resolvePanelTargets(
                syncEnabled: true,
                monitors: [monitors[0]],
                initiatedMonitorId: leftId
            ),
            [leftId]
        )
    }

    check("Carbon RegisterEventHotKey -9878 冲突与非 noErr 错误状态映射及跨信号源追踪") {
        try ihExpectEqual(InputHotkeyRegistrationMapper.eventHotKeyExistsStatus, -9878)

        let dpBinding = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_1),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
        )
        let hdmi1Binding = HotkeyBinding(
            keyCode: UInt32(kVK_Space),
            carbonModifiers: HotkeyBinding.commandMask
        )
        let hdmi2Binding = HotkeyBinding(
            keyCode: UInt32(kVK_ANSI_2),
            carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.optionMask
        )

        let okStatus = InputHotkeyRegistrationMapper.map(binding: dpBinding, osStatus: noErr)
        try ihExpectEqual(okStatus, .registered(dpBinding))
        try ihExpect(!okStatus.isConflict, "noErr 不应标记冲突")
        try ihExpect(!okStatus.hasError, "noErr 不应标记错误")
        try ihExpectEqual(okStatus.errorReason, nil)
        try ihExpectEqual(okStatus.osStatus, noErr)

        let conflictStatus = InputHotkeyRegistrationMapper.map(
            binding: hdmi1Binding,
            osStatus: OSStatus(eventHotKeyExistsErr)
        )
        try ihExpect(conflictStatus.isConflict, "-9878 必须识别为冲突")
        try ihExpect(conflictStatus.hasError, "-9878 必须标记 hasError")
        try ihExpectEqual(conflictStatus.osStatus, -9878)
        let conflictReason = conflictStatus.errorReason ?? ""
        try ihExpect(conflictReason.contains("⌘Space"), "冲突提示需包含具体组合键")
        try ihExpect(conflictReason.contains("冲突"), "冲突提示需给出清晰中文冲突说明")
        try ihExpect(conflictReason.contains("-9878"), "冲突提示需包含 -9878 状态码")

        let otherFailure = InputHotkeyRegistrationMapper.map(
            binding: hdmi2Binding,
            osStatus: OSStatus(paramErr)
        )
        try ihExpect(!otherFailure.isConflict, "非 -9878 错误不应误标为 -9878 冲突")
        try ihExpect(otherFailure.hasError, "非 noErr 必须标记 hasError")
        try ihExpectEqual(otherFailure.osStatus, OSStatus(paramErr))
        let failReason = otherFailure.errorReason ?? ""
        try ihExpect(failReason.contains("\(paramErr)"), "其他失败提示需包含系统错误码")

        var tracker = InputHotkeyConflictTracker()
        try ihExpect(!tracker.hasAnyConflict, "初始追踪器不应含冲突")
        try ihExpectEqual(tracker.status(for: .dp), .unregistered)

        tracker.record(source: .dp, binding: dpBinding, osStatus: noErr)
        tracker.record(source: .hdmi1, binding: hdmi1Binding, osStatus: -9878)
        tracker.record(source: .hdmi2, binding: hdmi2Binding, osStatus: OSStatus(paramErr))

        try ihExpect(tracker.hasAnyConflict, "存在冲突/失败项时 hasAnyConflict 应为 true")
        try ihExpectEqual(tracker.conflicts.count, 2, "仅冲突与失败项计入 conflicts")
        try ihExpectEqual(tracker.conflictMessage(for: .dp), nil)
        try ihExpect(tracker.conflictMessage(for: .hdmi1)?.contains("-9878") == true, "应暴露 HDMI 1 的 -9878 冲突原因")
        try ihExpect(tracker.conflictMessage(for: .hdmi2)?.contains("\(paramErr)") == true, "应暴露 HDMI 2 的注册失败原因")

        tracker.remove(source: .hdmi1)
        try ihExpectEqual(tracker.status(for: .hdmi1), .unregistered)
        try ihExpectEqual(tracker.conflicts.count, 1)

        tracker.reset()
        try ihExpect(!tracker.hasAnyConflict, "reset 后冲突追踪器应清空")
        try ihExpect(tracker.statuses.isEmpty, "reset 后状态表应为空")
    }

    if failed > 0 {
        fputs("✗ InputHotkeyTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
}
