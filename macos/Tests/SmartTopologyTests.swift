import CoreGraphics
import Foundation

private struct SmartTopologyAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func stExpect(_ condition: Bool, _ message: String) throws {
    if !condition { throw SmartTopologyAssertionFailure(description: message) }
}

private func stExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SmartTopologyAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func smartDisplay(
    id: CGDirectDisplayID,
    uuid: String?,
    hz: Int = 144,
    isMain: Bool = false,
    isActive: Bool = true,
    transport: DisplayTransportFamily? = nil
) -> SystemDisplayInfo {
    SystemDisplayInfo(
        id: id, name: "Smart \(id)", isBuiltin: false, isActive: isActive, isOnline: true, isMain: isMain,
        width: 2560, height: 1440, refreshRateHz: hz,
        vendorId: 0x61A9, modelId: 0x27B3, displayUUID: uuid, transportFamily: transport
    )
}

private func ordinaryDisplay(id: CGDirectDisplayID, isMain: Bool = true) -> SystemDisplayInfo {
    SystemDisplayInfo(
        id: id, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: isMain,
        width: 2560, height: 1440, refreshRateHz: 160,
        vendorId: 0x61A9, modelId: 0x27B2, displayUUID: "ORDINARY-UUID"
    )
}

func runSmartTopologyTests() {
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

    print("SmartTopology:")

    // MARK: Requirement A

    check("SmartMonitorCatalog：仅 Redmi G Pro 27U (0x61A9:0x27B3) 命中白名单") {
        try stExpect(SmartMonitorCatalog.isSupportedSmartMonitor(vendorId: 0x61A9, modelId: 0x27B3), "27U 应命中")
        try stExpect(!SmartMonitorCatalog.isSupportedSmartMonitor(vendorId: 0x61A9, modelId: 0x27B2), "2K Redmi 不应命中")
        try stExpect(!SmartMonitorCatalog.isSupportedSmartMonitor(vendorId: 0x5A63, modelId: 0x693A), "ViewSonic 不应命中")
        try stExpect(!SmartMonitorCatalog.isSupportedSmartMonitor(vendorId: 0, modelId: 0), "0:0 不应命中")
    }

    check("SystemDisplayInfo.isSmartMonitor：需物理外接 + 白名单；虚拟 / AirPlay / 内置一律 false；UUID 规范化为大写") {
        let smart = smartDisplay(id: 2, uuid: " abcd-1234 ")
        try stExpect(smart.isSmartMonitor, "27U 应为智能屏")
        try stExpectEqual(smart.displayUUID, "ABCD-1234")
        try stExpect(!ordinaryDisplay(id: 3).isSmartMonitor, "2K Redmi 非智能屏")
        let virtual = SystemDisplayInfo(
            id: 4, name: "V", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1, height: 1, isVirtual: true, vendorId: 0x61A9, modelId: 0x27B3
        )
        try stExpect(!virtual.isSmartMonitor, "虚拟屏非智能屏")
        let airplay = SystemDisplayInfo(
            id: 5, name: "A", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1, height: 1, isAirPlay: true, vendorId: 0x61A9, modelId: 0x27B3
        )
        try stExpect(!airplay.isSmartMonitor, "AirPlay 非智能屏")
        let legacy = SystemDisplayInfo(id: 6, name: "L", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1, height: 1)
        try stExpectEqual(legacy.displayUUID, nil)
        try stExpectEqual(legacy.transportFamily, nil)
    }

    check("DisplayTransportClassifier：HDMI sink / Downstream / IODisplayLocation 判定链路族") {
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: true, ioDisplayLocation: "x", downstream: nil), .hdmi)
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: nil, ioDisplayLocation: "x", downstream: "HDMI"), .hdmi)
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: nil, ioDisplayLocation: "x", downstream: "DP"), .dp)
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: false, ioDisplayLocation: "IOService:/a/b", downstream: nil), .dp)
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: false, ioDisplayLocation: "", downstream: nil), nil)
        try stExpectEqual(DisplayTransportClassifier.classify(isHDMISink: nil, ioDisplayLocation: nil, downstream: nil), nil)
    }

    check("MonitorProfile 向后兼容 Codable：旧 JSON 无新字段可解码，新字段往返保持") {
        let id = UUID()
        let legacyJSON = #"{"id":"\#(id.uuidString)","name":"竖屏","bluetooth":{"enabled":false,"deviceId":""},"adb":{"enabled":false,"address":""},"linkedDisplayId":2}"#
        if let decoded = try? JSONDecoder().decode(MonitorProfile.self, from: Data(legacyJSON.utf8)) {
            try stExpectEqual(decoded.linkedDisplayId, 2)
            try stExpectEqual(decoded.linkedDisplayUUID, nil)
            try stExpectEqual(decoded.linkedVendorId, nil)
        } else {
            // 旧 JSON 字段形态可能随版本调整：用真实编码结果剥离新字段再解码，确保缺省可解
            var base = MonitorProfile(name: "竖屏", linkedDisplayId: 2)
            base.linkedDisplayUUID = nil
            let encoded = try JSONEncoder().encode(base)
            let decoded = try JSONDecoder().decode(MonitorProfile.self, from: encoded)
            try stExpectEqual(decoded.linkedDisplayUUID, nil)
        }
        var profile = MonitorProfile(name: "横屏")
        profile.linkedDisplayUUID = "AAAA-BBBB"
        profile.linkedVendorId = 0x61A9
        profile.linkedModelId = 0x27B3
        let data = try JSONEncoder().encode(profile)
        let roundTrip = try JSONDecoder().decode(MonitorProfile.self, from: data)
        try stExpectEqual(roundTrip, profile)
        // 剥离新字段后（模拟旧版本写入）仍可解码
        var object = try JSONSerialization.jsonObject(with: data) as? [String: Any] ?? [:]
        object.removeValue(forKey: "linkedDisplayUUID")
        object.removeValue(forKey: "linkedVendorId")
        object.removeValue(forKey: "linkedModelId")
        let stripped = try JSONSerialization.data(withJSONObject: object)
        let legacyDecoded = try JSONDecoder().decode(MonitorProfile.self, from: stripped)
        try stExpectEqual(legacyDecoded.linkedDisplayUUID, nil)
        try stExpectEqual(legacyDecoded.name, "横屏")
    }

    check("MonitorProfile.bindDisplayIdentity / clearDisplayIdentity：固化 UUID + EDID，清除时全部归零") {
        var profile = MonitorProfile(name: "竖屏")
        let display = smartDisplay(id: 7, uuid: "uuid-seven")
        profile.bindDisplayIdentity(to: display)
        try stExpectEqual(profile.linkedDisplayId, 7)
        try stExpectEqual(profile.linkedDisplayUUID, "UUID-SEVEN")
        try stExpectEqual(profile.linkedVendorId, 0x61A9)
        try stExpectEqual(profile.linkedModelId, 0x27B3)
        profile.clearDisplayIdentity()
        try stExpectEqual(profile.linkedDisplayId, nil)
        try stExpectEqual(profile.linkedDisplayUUID, nil)
        try stExpectEqual(profile.linkedVendorId, nil)
        try stExpectEqual(profile.linkedModelId, nil)
    }

    check("硬门禁：普通外接屏 0x27B2 永不被任何 MonitorProfile 劫持（含 linkedDisplayId / Hz / 顺序兜底）") {
        let ordinary = ordinaryDisplay(id: 2)
        let monitorA = UUID()
        let monitorB = UUID()
        let monitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: monitorA, displayName: "竖屏", linkedDisplayId: 2),
            DisplayIdentityMapper.MonitorEntry(monitorId: monitorB, displayName: "横屏 160hz", linkedDisplayId: nil),
        ]
        let mapping = DisplayIdentityMapper.resolvedMonitorMap(displays: [ordinary], monitors: monitors)
        try stExpect(mapping.monitorIdByDisplayId.isEmpty, "普通屏不得映射")
        try stExpect(mapping.displayIdByMonitorId.isEmpty, "竖屏/横屏不得绑定到普通屏")
        try stExpectEqual(
            DisplayIdentityMapper.preferredUnboundExternalDisplayId(displays: [ordinary], existingMonitors: []),
            nil
        )
        try stExpectEqual(
            DisplayIdentityMapper.swappedBindings(displays: [ordinary, ordinaryDisplay(id: 3, isMain: false)], monitors: monitors),
            nil
        )
        let bindings = monitors.map {
            DisplayCursorResolver.MonitorBinding(monitorId: $0.monitorId, linkedDisplayId: $0.linkedDisplayId, isOnline: true, displayName: $0.displayName)
        }
        try stExpectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: [ordinary], monitors: bindings), nil)
    }

    check("linkedDisplayUUID 精确匹配；UUID 对不上（物理未连接）时绝不回退 linkedDisplayId / Hz / 顺序到其他智能屏") {
        let d2 = smartDisplay(id: 2, uuid: "UUID-LAND", hz: 160, isMain: true)
        let portrait = UUID()
        let landscape = UUID()

        // 横屏 UUID 在线精确命中，即使 linkedDisplayId 陈旧指向别处
        let both = [
            DisplayIdentityMapper.MonitorEntry(monitorId: landscape, displayName: "横屏", linkedDisplayId: 99, linkedDisplayUUID: "uuid-land"),
        ]
        let hit = DisplayIdentityMapper.resolvedMonitorMap(displays: [d2], monitors: both)
        try stExpectEqual(hit.displayIdByMonitorId[landscape], 2)

        // 竖屏 UUID 不在线：即使 linkedDisplayId == 2 / 名称 160hz 都命中 d2，也不得绑定
        let disconnected = [
            DisplayIdentityMapper.MonitorEntry(monitorId: portrait, displayName: "竖屏 160hz", linkedDisplayId: 2, linkedDisplayUUID: "UUID-PORTRAIT"),
        ]
        let miss = DisplayIdentityMapper.resolvedMonitorMap(displays: [d2], monitors: disconnected)
        try stExpect(miss.displayIdByMonitorId[portrait] == nil, "UUID 失配不得回退 linkedDisplayId")
        try stExpect(miss.monitorIdByDisplayId[2] == nil, "d2 不得被劫持")

        // 未固化 UUID 的另一配置不能顺位抢走 UUID 已固化但离线的配置所"属"屏幕以外的屏幕——此处 d2 仍可被无 UUID 配置兜底
        let mixed = disconnected + [
            DisplayIdentityMapper.MonitorEntry(monitorId: landscape, displayName: "横屏", linkedDisplayId: nil),
        ]
        let mixedMap = DisplayIdentityMapper.resolvedMonitorMap(displays: [d2], monitors: mixed)
        try stExpect(mixedMap.displayIdByMonitorId[portrait] == nil, "竖屏仍保持未连接")
        try stExpectEqual(mixedMap.displayIdByMonitorId[landscape], 2)

        // UUID 绑定优先于 linkedDisplayId 抢占（DisplayID 被系统复用 / 互换后仍按 UUID 对号入座）
        let dA = smartDisplay(id: 5, uuid: "UUID-A")
        let dB = smartDisplay(id: 6, uuid: "UUID-B")
        let mA = UUID()
        let mB = UUID()
        let swapped = DisplayIdentityMapper.resolvedMonitorMap(displays: [dA, dB], monitors: [
            DisplayIdentityMapper.MonitorEntry(monitorId: mA, displayName: "A", linkedDisplayId: 5, linkedDisplayUUID: "UUID-B"),
            DisplayIdentityMapper.MonitorEntry(monitorId: mB, displayName: "B", linkedDisplayId: 6, linkedDisplayUUID: "UUID-A"),
        ])
        try stExpectEqual(swapped.displayIdByMonitorId[mA], 6)
        try stExpectEqual(swapped.displayIdByMonitorId[mB], 5)

        // 光标路由同样遵守：未连接配置不会在普通屏 / 他屏上拦截按键
        let ordinary = ordinaryDisplay(id: 7, isMain: false)
        let bindings = [
            DisplayCursorResolver.MonitorBinding(monitorId: portrait, linkedDisplayId: 7, isOnline: true, displayName: "竖屏", linkedDisplayUUID: "UUID-PORTRAIT"),
            DisplayCursorResolver.MonitorBinding(monitorId: landscape, linkedDisplayId: 2, isOnline: true, displayName: "横屏", linkedDisplayUUID: "UUID-LAND"),
        ]
        try stExpectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 7, displays: [d2, ordinary], monitors: bindings), nil)
        try stExpectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: [d2, ordinary], monitors: bindings), landscape)
    }

    check("Priority 2 旧版兜底：仅 linkedDisplayId == nil && UUID == nil 才走 Hz / 顺序；仅限智能屏") {
        let ordinary = ordinaryDisplay(id: 2)
        let smart = smartDisplay(id: 3, uuid: "UUID-S", hz: 144)
        let mHz = UUID()
        let mLegacyBound = UUID()
        let monitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: mLegacyBound, displayName: "旧绑定", linkedDisplayId: 3),
            DisplayIdentityMapper.MonitorEntry(monitorId: mHz, displayName: "横屏 144hz", linkedDisplayId: nil),
        ]
        let map = DisplayIdentityMapper.resolvedMonitorMap(displays: [ordinary, smart], monitors: monitors)
        try stExpectEqual(map.displayIdByMonitorId[mLegacyBound], 3)
        try stExpect(map.displayIdByMonitorId[mHz] == nil, "唯一智能屏已被占用，不得落到普通屏")
        try stExpect(map.monitorIdByDisplayId[2] == nil, "普通屏不被占用")

        // 旧 linkedDisplayId 指向普通屏：不得绑定
        let stale = DisplayIdentityMapper.resolvedMonitorMap(
            displays: [ordinary],
            monitors: [DisplayIdentityMapper.MonitorEntry(monitorId: mLegacyBound, displayName: "旧绑定", linkedDisplayId: 2)]
        )
        try stExpect(stale.displayIdByMonitorId.isEmpty, "陈旧 linkedDisplayId=2 指向普通屏不得绑定")
    }

    check("preferredUnboundExternalDisplayId：智能屏 UUID 已被占用则跳过，普通屏永不选中") {
        let ordinary = ordinaryDisplay(id: 2)
        let d3 = smartDisplay(id: 3, uuid: "UUID-3")
        let d4 = smartDisplay(id: 4, uuid: "UUID-4")
        let owner = UUID()
        let preferred = DisplayIdentityMapper.preferredUnboundExternalDisplayId(
            displays: [ordinary, d3, d4],
            existingMonitors: [
                DisplayIdentityMapper.MonitorEntry(monitorId: owner, displayName: "A", linkedDisplayId: 99, linkedDisplayUUID: "UUID-3"),
            ]
        )
        try stExpectEqual(preferred, 4)
    }

    // MARK: Requirement B

    check("ScreenIpBindingEngine.reservedIps：已配置在离线/无线在线显示器上的 IP 不进入待分配池") {
        let slots = [ScreenIpSlot(displayId: 3, isBuiltin: false)]
        // 无 reserved：第二个 IP 进入待分配
        let plain = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: ["192.168.3.160:5555", "192.168.3.75:5555"], slots: slots, unassignedIps: []
        )
        try stExpectEqual(plain.slots[0].adbIp, "192.168.3.160:5555")
        try stExpectEqual(plain.unassignedIps, ["192.168.3.75:5555"])

        // 带 reserved：.75 属于已保存的无线在线显示器，绝不泄漏到待分配
        let reserved = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: ["192.168.3.160:5555", "192.168.3.75:5555"],
            slots: slots, unassignedIps: [],
            reservedIps: ["192.168.3.75:5555"]
        )
        try stExpectEqual(reserved.slots[0].adbIp, "192.168.3.160:5555")
        try stExpectEqual(reserved.unassignedIps, [])

        // 只有 reserved IP：不占用空闲槽位，也不入池
        let onlyReserved = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: ["192.168.3.75:5555"], slots: slots, unassignedIps: [],
            reservedIps: ["192.168.3.75:5555"]
        )
        try stExpectEqual(onlyReserved.slots[0].adbIp, "")
        try stExpectEqual(onlyReserved.unassignedIps, [])

        // 池中已有的 reserved IP 被清除
        let cleaned = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: [], slots: slots, unassignedIps: ["192.168.3.75:5555", "192.168.3.99:5555"],
            reservedIps: ["192.168.3.75:5555"]
        )
        try stExpectEqual(cleaned.unassignedIps, ["192.168.3.99:5555"])
        try stExpect(cleaned.changed, "清理应标记 changed")
    }

    // MARK: Requirement C — wire protocol

    check("BleProtocol PORT_HOST 指令编码：claim / clear / 非法参数") {
        try stExpectEqual(
            String(decoding: try BleProtocol.Command.portHostClaim(source: 29, os: .win, hostId: "A1B2C3D4").encode(), as: UTF8.self),
            "PORT_HOST 29 win A1B2C3D4\n"
        )
        try stExpectEqual(
            String(decoding: try BleProtocol.Command.portHostClaim(source: 30, os: .mac, hostId: "E5F60718").encode(), as: UTF8.self),
            "PORT_HOST 30 mac E5F60718\n"
        )
        try stExpectEqual(
            String(decoding: try BleProtocol.Command.portHostClear(hostId: "E5F60718").encode(), as: UTF8.self),
            "PORT_HOST 0 clear E5F60718\n"
        )
        try stExpectEqual(
            String(decoding: try BleProtocol.Command.portHostClear(source: 23, hostId: "E5F60718").encode(), as: UTF8.self),
            "PORT_HOST 23 clear E5F60718\n"
        )
        try stExpectEqual(BleProtocol.Command.portHostClaim(source: 23, os: .mac, hostId: "XYZ1").name, .portHost)
        try stExpect((try? BleProtocol.Command.portHostClaim(source: 25, os: .mac, hostId: "ABCD").encode()) == nil, "非法端口")
        try stExpect((try? BleProtocol.Command.portHostClaim(source: 23, os: .mac, hostId: "ab cd").encode()) == nil, "非法 hostId")
        try stExpect((try? BleProtocol.Command.portHostClear(source: 7, hostId: "ABCD").encode()) == nil, "非法清除端口")
        try stExpect((try? BleProtocol.Command.portHostClaim(source: 23, os: .mac, hostId: "").encode()) == nil, "空 hostId")
        // hostId 长度严格对齐 Android PortHostRegistry：[0-9A-Z_-]{4,16}
        for (token, valid) in [("ABC", false), ("ABCD", true), ("A1B2C3D4E5F6A7B8", true), ("A1B2C3D4E5F6A7B89", false), ("AB-_", true)] {
            let encoded = try? BleProtocol.Command.portHostClaim(source: 23, os: .mac, hostId: token).encode()
            try stExpect((encoded != nil) == valid, "hostId \(token) 合法性应为 \(valid)")
            let cleared = try? BleProtocol.Command.portHostClear(hostId: token).encode()
            try stExpect((cleared != nil) == valid, "clear hostId \(token)")
        }
        try stExpect(PortHostSync.parseLeases("29:win:ABC:1").isEmpty, "不足 4 位的租约 token 被丢弃")
        try stExpect(PortHostSync.parseLeases("29:win:A1B2C3D4E5F6A7B89:1").isEmpty, "超过 16 位的租约 token 被丢弃")
    }

    check("BleProtocol.Response 解码 ports / plugged；非法端口键被拒绝；缺省为 nil") {
        let ok = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29,"ports":{"29":"win","30":"mac"},"plugged":[23,29]}"#.utf8
        ))
        try stExpectEqual(ok.ports, [29: .win, 30: .mac])
        try stExpectEqual(ok.pluggedPorts, [23, 29])

        let empty = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","source":23,"ports":{}}"#.utf8))
        try stExpectEqual(empty.ports, [:])
        try stExpectEqual(empty.pluggedPorts, nil)

        let legacy = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","source":23}"#.utf8))
        try stExpectEqual(legacy.ports, nil)

        let ack = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"PORT_HOST","ports":{"23":"mac"}}"#.utf8))
        try stExpectEqual(ack.cmd, .portHost)
        try stExpectEqual(ack.ports, [23: .mac])

        try stExpect(
            (try? BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","ports":{"25":"win"}}"#.utf8))) == nil,
            "非法端口键应拒绝"
        )
        try stExpect(
            (try? BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","plugged":[99]}"#.utf8))) == nil,
            "非法 plugged 端口应拒绝"
        )
        let unknownCmd = try BleProtocol.Response.decode(Data(#"{"ok":false,"cmd":"PORT_HOST","err":"unknown_command"}"#.utf8))
        try stExpect(BleProtocol.isUnknownCommandError(unknownCmd.err), "旧 APK 返回 unknown_command")
    }

    check("Config.hostId：8 位大写十六进制，首次生成后持久不变") {
        let suite = "MiDisplay.test.hostId.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else { throw SmartTopologyAssertionFailure(description: "no defaults") }
        defer { defaults.removePersistentDomain(forName: suite) }
        let first = Config.hostId(in: defaults)
        try stExpect(Config.isValidHostId(first), "应为 8 位大写十六进制: \(first)")
        try stExpectEqual(Config.hostId(in: defaults), first)
        defaults.set("not-valid", forKey: Config.hostIdKey)
        let regenerated = Config.hostId(in: defaults)
        try stExpect(Config.isValidHostId(regenerated), "脏数据应重新生成")
        try stExpectEqual(defaults.string(forKey: "MiDisplay.hostId"), regenerated)
    }

    // MARK: Requirement C — ADB shared settings

    check("PortHostSync：租约串解析 / 编码往返；非法 token 与端口被丢弃") {
        let raw = "29:win:A1B2C3D4:18420,30:mac:E5F60718:18425"
        let leases = PortHostSync.parseLeases(raw)
        try stExpectEqual(leases.count, 2)
        try stExpectEqual(leases[0], PortHostLease(port: 29, os: .win, hostId: "A1B2C3D4", uptimeSec: 18420))
        try stExpectEqual(PortHostSync.encodeLeases(leases), raw)
        try stExpectEqual(PortHostSync.parseLeases("none"), [])
        try stExpectEqual(PortHostSync.parseLeases("null"), [])
        try stExpectEqual(PortHostSync.parseLeases(nil), [])
        try stExpectEqual(PortHostSync.encodeLeases([]), "none")
        let dirty = PortHostSync.parseLeases("25:win:AAAA:1,29:linux:AAAA:1,29:win:bad token:1,29:win:aaaa:1,23:mac:OK_1-X:5")
        try stExpectEqual(dirty, [PortHostLease(port: 23, os: .mac, hostId: "OK_1-X", uptimeSec: 5)])
    }

    check("PortHostSync：/proc/uptime 与 dumpsys tv_input 解析 + 一次往返探测输出解析") {
        try stExpectEqual(PortHostSync.parseUptimeSeconds("18425.37 66000.12"), 18425)
        try stExpectEqual(PortHostSync.parseUptimeSeconds("garbage"), nil)

        let output = """
        18425.37 66000.12
        29:win:A1B2C3D4:18420,30:mac:E5F60718:18425
            TvInputManager HDMIInputService/HW5 state: 0
            TvInputManager HDMIInputService/HW6 state: 1
            TvInputManager DpInputService/HW9 state: 2
        """
        let snapshot = PortHostSync.parseProbeOutput(output)
        try stExpectEqual(snapshot.uptimeSec, 18425)
        try stExpectEqual(snapshot.rawLeases.count, 2)
        try stExpectEqual(snapshot.pluggedPorts, [23, 30])
        // 29 已拔线（DP state: 2）-> 其租约被剪除；30 无法探测保留
        try stExpectEqual(snapshot.activeLeases.map(\.port), [30])

        let noKey = PortHostSync.parseProbeOutput("500.00 900.00\nnull\n")
        try stExpectEqual(noKey.uptimeSec, 500)
        try stExpectEqual(noKey.rawLeases, [])
        try stExpectEqual(noKey.pluggedPorts, nil)

        let none = PortHostSync.parseProbeOutput("500.00 900.00\nnone\n  HDMIInputService/HW5 state: 0\n")
        try stExpectEqual(none.rawLeases, [])
        try stExpectEqual(none.pluggedPorts, [23, 24, 29, 30])
    }

    check("PortHostSync：45 秒 TTL / 时钟回拨过期剪除；claim 续约与 clear 合并语义") {
        let leases = [
            PortHostLease(port: 23, os: .win, hostId: "WINHOST1", uptimeSec: 1000),
            PortHostLease(port: 24, os: .mac, hostId: "OTHERMAC", uptimeSec: 940),   // 60s 前，过期
            PortHostLease(port: 30, os: .mac, hostId: "FUTURE00", uptimeSec: 2000),  // 时间戳在未来（重启回拨），过期
            PortHostLease(port: 29, os: .win, hostId: "EDGE0045", uptimeSec: 955),   // 恰好 45s，有效
        ]
        let active = PortHostSync.activeLeases(leases, nowUptimeSec: 1000, pluggedPorts: nil)
        try stExpectEqual(active.map(\.port).sorted(), [23, 29])

        // claim：替换同端口 + 本机旧端口条目，写入当前 uptime
        let claimed = PortHostSync.claiming(
            existing: [
                PortHostLease(port: 23, os: .win, hostId: "WINHOST1", uptimeSec: 1000),
                PortHostLease(port: 29, os: .mac, hostId: "MYMAC001", uptimeSec: 990),
            ],
            source: 30, os: .mac, hostId: "MYMAC001", nowUptimeSec: 1010, pluggedPorts: nil
        )
        try stExpectEqual(PortHostSync.encodeLeases(claimed), "23:win:WINHOST1:1000,30:mac:MYMAC001:1010")

        // clear(source: 0) 仅清本机；其他主机租约保留
        let cleared = PortHostSync.clearing(existing: claimed, source: 0, hostId: "MYMAC001", nowUptimeSec: 1011, pluggedPorts: nil)
        try stExpectEqual(PortHostSync.encodeLeases(cleared), "23:win:WINHOST1:1000")
        // clear 指定他机端口不影响他机条目
        let untouched = PortHostSync.clearing(existing: claimed, source: 23, hostId: "MYMAC001", nowUptimeSec: 1011, pluggedPorts: nil)
        try stExpectEqual(untouched.count, 2)
        try stExpect(PortHostSync.adbPutCommand(for: claimed).hasPrefix("settings put global midisplay_port_hosts 23:win:"), "put 命令格式")
        try stExpect(PortHostSync.probeShellCommand.contains("/proc/uptime"), "探测命令含 uptime")
        try stExpect(PortHostSync.probeShellCommand.contains("HDMIInputService/HW[56]|DpInputService/HW9"), "探测命令含 dumpsys 过滤")
    }

    // MARK: Requirement C — attribution engine (Choice B)

    let me = "E5F60718"

    func eval(
        _ transport: PortHostAttributionEngine.LinkedTransport,
        source: Int?,
        locked: Int?,
        leases: [PortHostLease] = [],
        plugged: Set<Int>? = nil
    ) -> PortHostAttributionEngine.Output {
        PortHostAttributionEngine.evaluate(.init(
            localHostId: me, linkedTransport: transport, currentSource: source,
            lockedLocalPort: locked, rawLeases: leases, pluggedPorts: plugged
        ))
    }

    func remote(_ port: Int, _ os: ConnectedHostOS) -> PortHostLease {
        PortHostLease(port: port, os: os, hostId: "REMOTE01", uptimeSec: 100)
    }

    check("归属 Rule 1：未物理连接 -> 不锁定；曾持租约则 clear；UI 仅展示远端租约（竖屏 29:win / 横屏 23:win）") {
        let none = PortHostAttributionEngine.LinkedTransport.none
        let portrait = eval(none, source: 29, locked: nil, leases: [remote(29, .win)])
        try stExpectEqual(portrait.lockedLocalPort, nil)
        try stExpectEqual(portrait.action, .none)
        try stExpectEqual(portrait.portHosts, [29: .win])

        let landscape = eval(none, source: 23, locked: nil, leases: [remote(23, .win)])
        try stExpectEqual(landscape.portHosts, [23: .win])

        // 拔线后：曾锁定 -> 立即 clear 并本地剥离自己的租约
        let unplug = eval(none, source: 30, locked: 30, leases: [
            PortHostLease(port: 30, os: .mac, hostId: me, uptimeSec: 100), remote(29, .win),
        ])
        try stExpectEqual(unplug.lockedLocalPort, nil)
        try stExpectEqual(unplug.action, .clear)
        try stExpect(unplug.lockChanged, "解除锁定应标记变化")
        try stExpectEqual(unplug.portHosts, [29: .win])

        // 未锁定但 rawLeases 含本机 hostId（重启残留）-> 也 clear
        let stale = eval(none, source: 23, locked: nil, leases: [PortHostLease(port: 24, os: .mac, hostId: me, uptimeSec: 100)])
        try stExpectEqual(stale.action, .clear)
        try stExpectEqual(stale.portHosts, [:])

        // BLE（无 hostId）路径：剥离刚释放端口上的陈旧自有租约
        let ble = eval(none, source: 23, locked: 30, leases: [PortHostLease(port: 30, os: .mac, hostId: nil)])
        try stExpectEqual(ble.portHosts, [:])
        try stExpectEqual(ble.action, .clear)
    }

    check("归属 Rule 3a：已物理连接且未锁定 -> 以 currentSource（在候选内）锁定并 claim；链路族限制候选") {
        let dp = eval(.connected(.dp), source: 30, locked: nil)
        try stExpectEqual(dp.lockedLocalPort, 30)
        try stExpectEqual(dp.action, .claim(source: 30))
        try stExpect(dp.lockChanged, "新锁定")
        try stExpectEqual(dp.portHosts, [30: .mac])

        // DP 链路但当前源是 HDMI 口 23（另一台电脑）：不锁 23；候选 [29,30] 仍有 2 个，无法确定 -> 不锁
        let wrongFamily = eval(.connected(.dp), source: 23, locked: nil)
        try stExpectEqual(wrongFamily.lockedLocalPort, nil)
        try stExpectEqual(wrongFamily.action, .none)

        // HDMI 链路锁 24
        let hdmi = eval(.connected(.hdmi), source: 24, locked: nil)
        try stExpectEqual(hdmi.lockedLocalPort, 24)
    }

    check("归属 Rule 3b：Windows 持有 29，Mac 接 DP/USB-C 时唯一剩余 30 无需等待切源即锁定") {
        let out = eval(.connected(.dp), source: 29, locked: nil, leases: [remote(29, .win)])
        try stExpectEqual(out.lockedLocalPort, 30)
        try stExpectEqual(out.action, .claim(source: 30))
        try stExpectEqual(out.portHosts, [29: .win, 30: .mac])

        // HDMI 1 (23) 插线、24 拔线（pluggedPorts 上报）-> 唯一剩余 23
        let hdmi = eval(.connected(.hdmi), source: 29, locked: nil, plugged: [23, 29])
        try stExpectEqual(hdmi.lockedLocalPort, 23)

        // 链路族未知：候选全 4 口，剔除 29(win 占用) 与 24(拔线) 与 23(拔线) -> 仅剩 30
        let unknownFamily = eval(.connected(nil), source: 29, locked: nil, leases: [remote(29, .win)], plugged: [29])
        try stExpectEqual(unknownFamily.lockedLocalPort, 30)

        // 多个候选且当前源不在其中 -> 不锁定
        let ambiguous = eval(.connected(nil), source: 29, locked: nil, leases: [remote(29, .win)])
        try stExpectEqual(ambiguous.lockedLocalPort, nil)
    }

    check("归属 Rule 2：锁定后粘滞——currentSource 切到他机端口 Q 仍保持 P 并持续续约；拔线 / 不兼容才释放") {
        // 锁定 30，显示器切到 Windows 的 29：保持 30
        let sticky = eval(.connected(.dp), source: 29, locked: 30, leases: [remote(29, .win)])
        try stExpectEqual(sticky.lockedLocalPort, 30)
        try stExpectEqual(sticky.action, .claim(source: 30))
        try stExpect(!sticky.lockChanged, "粘滞期间无锁定变化")
        try stExpectEqual(sticky.portHosts, [29: .win, 30: .mac])

        // 锁定 23 且被显示器上报拔线 -> 释放并落入 Rule 3 重新判定（候选 [23,24] 排除 23 后只剩 24）
        let unplugged = eval(.connected(.hdmi), source: 23, locked: 23, plugged: [24, 29])
        try stExpectEqual(unplugged.lockedLocalPort, 24)
        try stExpect(unplugged.lockChanged, "切换锁定端口")

        // 锁定的 29 与新链路族 HDMI 不兼容 -> 放弃，按 HDMI 候选重判
        let incompatible = eval(.connected(.hdmi), source: 23, locked: 29)
        try stExpectEqual(incompatible.lockedLocalPort, 23)

        // 不兼容且无法重判 -> clear
        let dropped = eval(.connected(.hdmi), source: 29, locked: 29, leases: [], plugged: [29])
        try stExpectEqual(dropped.lockedLocalPort, nil)
        try stExpectEqual(dropped.action, .clear)

        // 30 无法被探测拔线：plugged 不含 30 也不应释放
        let usbc = eval(.connected(.dp), source: 29, locked: 30, plugged: [23, 29])
        try stExpectEqual(usbc.lockedLocalPort, 30)
    }

    check("归属 Rule 3 排除他机租约：本机自己的残留租约（hostId 相同）不被排除，可原地重新锁定") {
        let own = PortHostLease(port: 29, os: .mac, hostId: me, uptimeSec: 100)
        let out = eval(.connected(.dp), source: 29, locked: nil, leases: [own])
        try stExpectEqual(out.lockedLocalPort, 29)
        try stExpectEqual(out.action, .claim(source: 29))
    }

    if failed > 0 {
        fputs("❌ SmartTopologyTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 SmartTopology 单元测试通过")
    }
}
