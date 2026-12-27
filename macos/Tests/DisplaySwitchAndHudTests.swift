import CoreGraphics
import Foundation

private struct DisplaySwitchAndHudTestError: Error, CustomStringConvertible {
    let description: String
}

private func dshExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw DisplaySwitchAndHudTestError(description: message)
    }
}

private func dshExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw DisplaySwitchAndHudTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

private func dshMakeDescriptor(
    key: String,
    name: String = "Monitor",
    pnpId: String = "DEL4192",
    serialNumber: UInt32 = 12345,
    isActive: Bool = true,
    isBuiltin: Bool = false,
    isSmartMonitor: Bool = false,
    supportsDdcInput: Bool = false,
    anchoredVcp60: UInt16 = 0,
    smartMonitorId: String? = nil,
    transportFamily: String? = "dp",
    brightnessPercent: Int? = nil
) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: key,
        name: name,
        pnpId: pnpId,
        serialNumber: serialNumber,
        boundsX: 0,
        boundsY: 0,
        boundsW: 2560,
        boundsH: 1440,
        pixelWidth: 2560,
        pixelHeight: 1440,
        scaleFactor: 1.0,
        rotationDegrees: 0,
        orientedWidthMm: 597,
        orientedHeightMm: 336,
        isActive: isActive,
        isBuiltin: isBuiltin,
        isPrimary: false,
        isSmartMonitor: isSmartMonitor,
        supportsDdcInput: supportsDdcInput,
        anchoredVcp60: anchoredVcp60,
        smartMonitorId: smartMonitorId,
        manufactureWeek: 40,
        manufactureYear: 2025,
        transportFamily: transportFamily,
        refreshRateHz: 144,
        brightnessPercent: brightnessPercent
    )
}

func runDisplaySwitchAndHudTests() {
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

    print("DisplaySwitchAndHud (HardwareSwitchKind, Anti-Blackout, 0-Screen Switch, HUD Split, 0x16/0x17 & Cursor Brightness):")

    // 1. HardwareSwitchKind classification & remoteLight mapping
    check("HardwareSwitchKind 分级：未配对白名单智能屏 -> none+needsSmartPairing，已配对 -> smart，普通 DDC -> ddc/peerDdc，无 DDC -> none") {
        let localHost = "MAC00001"
        let peerHost = "WIN00001"

        // 1a. 未配对白名单智能屏（即使 supportsDdcInput 误标 true 也严禁归类为 ddc）
        let unpairedSmartLocal = dshMakeDescriptor(
            key: "MAC-SMART",
            name: "Redmi G Pro 27U",
            pnpId: "XMI27B3",
            serialNumber: 0,
            isActive: true,
            isSmartMonitor: true,
            supportsDdcInput: true,
            smartMonitorId: nil,
            transportFamily: "dp"
        )
        let unpairedSmartPeer = dshMakeDescriptor(
            key: "WIN-SMART",
            name: "Redmi G Pro 27U",
            pnpId: "XMI27B3",
            serialNumber: 0,
            isActive: false,
            isSmartMonitor: true,
            supportsDdcInput: true,
            smartMonitorId: nil,
            transportFamily: "hdmi",
            brightnessPercent: 64
        )
        let mergedSmartCfg = PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: localHost,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-smart",
                    endpointKeys: ["\(localHost)|MAC-SMART", "\(peerHost)|WIN-SMART"],
                    activePortId: "det:\(localHost)|MAC-SMART",
                    ports: []
                )
            ]
        )
        let resUnpaired = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [unpairedSmartLocal]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [unpairedSmartPeer]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: mergedSmartCfg,
            activeLocalPhysicalCount: 1,
            pairedSmartMonitorIds: []
        )
        try dshExpectEqual(resUnpaired.monitors.count, 1)
        try dshExpectEqual(resUnpaired.monitors[0].hardwareSwitchKind, .none)
        try dshExpectEqual(resUnpaired.monitors[0].needsSmartPairing, true)
        try dshExpectEqual(resUnpaired.monitors[0].remoteLight, 64)

        // 1b. 已配对智能屏（通过 pairedSmartMonitorIds 或对端 smartPortClaims 可达） -> .smart
        let pairedSmartLocal = dshMakeDescriptor(
            key: "MAC-SMART",
            name: "Redmi G Pro 27U",
            pnpId: "XMI27B3",
            serialNumber: 0,
            isActive: true,
            isSmartMonitor: true,
            supportsDdcInput: false,
            smartMonitorId: "AABBCCDD",
            transportFamily: "dp"
        )
        let resPairedLocal = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [pairedSmartLocal]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [unpairedSmartPeer]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: mergedSmartCfg,
            activeLocalPhysicalCount: 1,
            pairedSmartMonitorIds: ["AABBCCDD"]
        )
        try dshExpectEqual(resPairedLocal.monitors[0].hardwareSwitchKind, .smart)
        try dshExpectEqual(resPairedLocal.monitors[0].needsSmartPairing, false)

        // 1c. 仅对端已配对并声明 smartPortClaims -> 在线时 .smart，离线时 .none + needsSmartPairing == true
        let peerSmartDesc = dshMakeDescriptor(
            key: "WIN-SMART",
            name: "Redmi G Pro 27U",
            pnpId: "XMI27B3",
            serialNumber: 0,
            isActive: true,
            isSmartMonitor: true,
            supportsDdcInput: false,
            smartMonitorId: "11223344",
            transportFamily: "hdmi",
            brightnessPercent: 80
        )
        let peerTopoWithClaim = PeerHostTopology(
            hostId: peerHost,
            hostName: "Win",
            os: "windows",
            activeDisplayCount: 1,
            displays: [peerSmartDesc],
            smartPortClaims: [
                PeerSmartPortClaim(smartMonitorId: "11223344", port: 23, hostOs: "win")
            ]
        )
        let resPeerSmartOnline = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [unpairedSmartLocal]),
            peerTopology: peerTopoWithClaim,
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: mergedSmartCfg,
            activeLocalPhysicalCount: 1,
            pairedSmartMonitorIds: []
        )
        try dshExpectEqual(resPeerSmartOnline.monitors[0].hardwareSwitchKind, .smart)
        try dshExpectEqual(resPeerSmartOnline.monitors[0].needsSmartPairing, false)
        try dshExpectEqual(resPeerSmartOnline.monitors[0].remoteLight, 80)

        let resPeerSmartOffline = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [unpairedSmartLocal]),
            peerTopology: peerTopoWithClaim,
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: false,
            config: mergedSmartCfg,
            activeLocalPhysicalCount: 1,
            pairedSmartMonitorIds: []
        )
        try dshExpectEqual(resPeerSmartOffline.monitors[0].hardwareSwitchKind, .none)
        try dshExpectEqual(resPeerSmartOffline.monitors[0].needsSmartPairing, true)
        try dshExpectEqual(resPeerSmartOffline.monitors[0].remoteLight, -1)

        // 1d. 普通 DDC 屏：本机活跃支持 DDC -> .ddc；仅对端活跃支持 DDC 且在线 -> .peerDdc；双端无 DDC -> .none + needsSmartPairing == false
        let ddcLocalActive = dshMakeDescriptor(key: "MAC-DDC", pnpId: "DEL4192", serialNumber: 99, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x0F, transportFamily: "dp")
        let ddcPeerInactive = dshMakeDescriptor(key: "WIN-DDC", pnpId: "DEL4192", serialNumber: 99, isActive: false, supportsDdcInput: true, anchoredVcp60: 0x11, transportFamily: "hdmi")
        let resLocalDdc = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [ddcLocalActive]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [ddcPeerInactive]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 1
        )
        try dshExpectEqual(resLocalDdc.monitors[0].hardwareSwitchKind, .ddc)
        try dshExpectEqual(resLocalDdc.monitors[0].needsSmartPairing, false)

        let ddcLocalInactive = dshMakeDescriptor(key: "MAC-DDC", pnpId: "DEL4192", serialNumber: 99, isActive: false, supportsDdcInput: false, anchoredVcp60: 0x0F, transportFamily: "dp")
        let ddcPeerActive = dshMakeDescriptor(key: "WIN-DDC", pnpId: "DEL4192", serialNumber: 99, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x12, transportFamily: "hdmi", brightnessPercent: 55)
        let resPeerDdc = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [ddcLocalInactive]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [ddcPeerActive]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 0
        )
        try dshExpectEqual(resPeerDdc.monitors[0].hardwareSwitchKind, .peerDdc)
        try dshExpectEqual(resPeerDdc.monitors[0].needsSmartPairing, false)
        try dshExpectEqual(resPeerDdc.monitors[0].remoteLight, 55)

        let noDdcLocal = dshMakeDescriptor(key: "MAC-NODDC", pnpId: "AOC2790", serialNumber: 77, isActive: true, supportsDdcInput: false, transportFamily: "dp")
        let noDdcPeer = dshMakeDescriptor(key: "WIN-NODDC", pnpId: "AOC2790", serialNumber: 77, isActive: false, supportsDdcInput: false, transportFamily: "hdmi")
        let resNoDdc = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [noDdcLocal]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [noDdcPeer]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 1
        )
        try dshExpectEqual(resNoDdc.monitors[0].hardwareSwitchKind, .none)
        try dshExpectEqual(resNoDdc.monitors[0].needsSmartPairing, false)
    }

    // 2. Anti-blackout OS soft-disconnect redline, DDC 0x12 gating, manual mark (value=2), & anchoredVcp60 precise labels
    check("切源防断屏红线：hardwareSwitched==false 或手动归属(value=2) 严禁软断开；0x12 双向校验；anchoredVcp60 精确编号标签") {
        // 2a. OS soft-disconnect redline
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: true, hardwareSwitchKind: .none),
            false,
            "无硬件切源严禁触发 OS disable"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: true, hardwareSwitchKind: .ddc),
            false,
            "本机发起但 hardwareSwitched==false 时严禁触发 OS disable"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: true, isLocalInitiated: true, hardwareSwitchKind: .ddc, manualMarkOnly: true),
            false,
            "value=2 纯手动归属校正严禁触发 OS disable"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: true, isLocalInitiated: true, hardwareSwitchKind: .smart, manualMarkOnly: false),
            true,
            "硬件切源成功后允许触发 OS disable"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .none, manualMarkOnly: false),
            false,
            "对端发起但该屏无硬件切源能力时严禁 OS disable"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .smart, manualMarkOnly: false),
            true,
            "对端发起且该合并屏具备 Tier 1/2 硬件切源能力时允许 OS disable"
        )

        // 2b. DDC 0x12 send gating
        let peerDdcOk = dshMakeDescriptor(key: "W1", isSmartMonitor: false, supportsDdcInput: true)
        let peerDdcNo = dshMakeDescriptor(key: "W2", isSmartMonitor: false, supportsDdcInput: false)
        let peerSmart = dshMakeDescriptor(key: "W3", isSmartMonitor: true, supportsDdcInput: true)
        try dshExpectEqual(PhysicalTopologyEngine.canSendDdcRelayRequest(localIsSmartMonitor: false, peerDisplay: peerDdcOk, peerOnline: true), true)
        try dshExpectEqual(PhysicalTopologyEngine.canSendDdcRelayRequest(localIsSmartMonitor: true, peerDisplay: peerDdcOk, peerOnline: true), false, "本机智能屏禁发 0x12")
        try dshExpectEqual(PhysicalTopologyEngine.canSendDdcRelayRequest(localIsSmartMonitor: false, peerDisplay: peerSmart, peerOnline: true), false, "对端智能屏禁发 0x12")
        try dshExpectEqual(PhysicalTopologyEngine.canSendDdcRelayRequest(localIsSmartMonitor: false, peerDisplay: peerDdcNo, peerOnline: true), false, "对端无 DDC 禁发 0x12")
        try dshExpectEqual(PhysicalTopologyEngine.canSendDdcRelayRequest(localIsSmartMonitor: false, peerDisplay: peerDdcOk, peerOnline: false), false, "对端离线禁发 0x12")

        // 2c. anchoredVcp60 precise default labels (synthesized + persisted unconfirmed upgrade, confirmed preserved)
        let localHost = "MAC1"
        let peerHost = "WIN1"
        let macDp2 = dshMakeDescriptor(key: "M-DP2", pnpId: "DEL1001", serialNumber: 111, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x10, transportFamily: "dp")
        let winHdmi2 = dshMakeDescriptor(key: "W-HDMI2", pnpId: "DEL1001", serialNumber: 111, isActive: false, supportsDdcInput: true, anchoredVcp60: 0x12, transportFamily: "hdmi")
        let macUsbc = dshMakeDescriptor(key: "M-USBC", pnpId: "DEL2002", serialNumber: 222, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x1B, transportFamily: "dp")

        let resSynthesized = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macDp2, macUsbc]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winHdmi2]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 2
        )
        let mergedMon = try dshUnwrap(resSynthesized.monitors.first(where: { $0.merged }))
        let macPort = try dshUnwrap(mergedMon.ports.first(where: { $0.hostId == localHost }))
        let winPort = try dshUnwrap(mergedMon.ports.first(where: { $0.hostId == peerHost }))
        try dshExpectEqual(macPort.label, "DP 2", "0x10 应推导精确标签 DP 2")
        try dshExpectEqual(winPort.label, "HDMI 2", "0x12 应推导精确标签 HDMI 2")

        let usbcMon = try dshUnwrap(resSynthesized.monitors.first(where: { !$0.merged }))
        try dshExpectEqual(usbcMon.ports[0].label, "USB-C", "0x1B 应推导精确标签 USB-C")
        try dshExpectEqual(usbcMon.ports[0].kind, "usbc")

        // Persisted unconfirmed generic "HDMI" upgrades to "HDMI 2"; persisted confirmed "DP" is preserved
        let persistedCfg = PhysicalTopologyConfig(
            revision: 3,
            updatedAtMs: 5000,
            originHostId: localHost,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-lbl",
                    endpointKeys: ["\(localHost)|M-DP2", "\(peerHost)|W-HDMI2"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: localHost, endpointKey: "\(localHost)|M-DP2", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: peerHost, endpointKey: "\(peerHost)|W-HDMI2", confirmed: false, detected: true),
                    ]
                )
            ]
        )
        let resPersisted = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDp2]),
            peerTopology: PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winHdmi2]),
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: persistedCfg,
            activeLocalPhysicalCount: 1
        )
        try dshExpectEqual(resPersisted.monitors[0].ports.first(where: { $0.portId == "p-mac" })?.label, "DP", "confirmed==true 端口标签不得被覆盖")
        try dshExpectEqual(resPersisted.monitors[0].ports.first(where: { $0.portId == "p-win" })?.label, "HDMI 2", "confirmed==false 泛化 HDMI 应升级为 HDMI 2")
    }

    // 3. Removal of last-display .protected on signal switch; offline power button protection preserved
    check("切源移除最后 1 屏 .protected 拦截与回滚；单机离线电源键关闭唯一屏仍保留保护") {
        // 3a. evaluateActivationOutcome 永不返回 .protected
        try dshExpectEqual(
            PhysicalTopologyEngine.evaluateActivationOutcome(hardwareSwitched: false, blockedByAntiHeadless: true, isLocalInitiated: true),
            .applied
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.evaluateActivationOutcome(hardwareSwitched: true, blockedByAntiHeadless: true, isLocalInitiated: true),
            .applied
        )

        // 3b. 盒盖单外接屏全部分配给对端：activatePort 成功更新 activePortId，不回滚，布局归属立即转移到对端
        let localHost = "MAC-CLAMSHELL"
        let peerHost = "WIN-PC"
        let macOnly = dshMakeDescriptor(key: "MAC-EXT1", name: "Redmi 27U", pnpId: "XMI27B3", serialNumber: 888, isActive: true, isSmartMonitor: true, smartMonitorId: "DEADBEEF", transportFamily: "dp")
        let winSame = dshMakeDescriptor(key: "WIN-EXT1", name: "Redmi 27U", pnpId: "XMI27B3", serialNumber: 888, isActive: true, isSmartMonitor: true, smartMonitorId: "DEADBEEF", transportFamily: "hdmi")
        let macTopo = PeerHostTopology(hostId: localHost, hostName: "MacBook", os: "macos", activeDisplayCount: 1, displays: [macOnly])
        let winTopo = PeerHostTopology(hostId: peerHost, hostName: "WinPC", os: "windows", activeDisplayCount: 1, displays: [winSame])

        let initialResolved = PhysicalTopologyEngine.resolve(
            localTopology: macTopo,
            peerTopology: winTopo,
            localHostId: localHost,
            localHostName: "MacBook",
            peerHostId: peerHost,
            peerHostName: "WinPC",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 1,
            pairedSmartMonitorIds: ["DEADBEEF"]
        )
        let mon = try dshUnwrap(initialResolved.monitors.first)
        let winPort = try dshUnwrap(mon.ports.first(where: { $0.hostId == peerHost }))
        let act = try dshUnwrap(PhysicalTopologyEngine.activatePort(
            monitorKey: mon.stableKey,
            portId: winPort.portId,
            in: .empty,
            resolved: initialResolved,
            localHostId: localHost,
            nowMs: 20_000
        ))
        try dshExpectEqual(act.materializedGroup?.activePortId, winPort.portId)

        let layout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macTopo,
            peerTopology: winTopo,
            updatedByHostId: localHost,
            updatedAtMs: 20_000,
            physicalTopology: act.config
        )
        try dshExpectEqual(layout.displays.count, 1)
        try dshExpectEqual(layout.displays[0].hostId, peerHost, "即使 Mac 跳过 0-屏 CGS 禁用保持 isActive=true，统一布局仍按 activePortId 归属对端")

        // 3c. 单机离线电源键关闭唯一物理屏保留保护；互联在线不阻断；多屏离线允许关闭
        let soleExt = SystemDisplayInfo(id: 10, name: "External", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440)
        let builtin = SystemDisplayInfo(id: 1, name: "Built-in", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 1512, height: 982)
        try dshExpectEqual(
            PhysicalTopologyEngine.canDisableSystemDisplayForPowerControl(displayId: 10, among: [soleExt], peerConnected: false),
            false,
            "单机离线关闭唯一物理屏必须拦截保护"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.canDisableSystemDisplayForPowerControl(displayId: 10, among: [soleExt], peerConnected: true, hasCrossHostDisplayOrSwitch: true),
            true,
            "互联在线时电源关闭不阻断"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.canDisableSystemDisplayForPowerControl(displayId: 10, among: [soleExt, builtin], peerConnected: false),
            true,
            "本机有多块活跃物理屏时离线允许关闭其中一块"
        )
    }

    // 4. HUD switch split: showScreenHudOverlay (default true) vs showMonitorVolumeOsd (default false)
    check("showScreenHudOverlay 默认 true 与 showMonitorVolumeOsd 默认 false 彻底分离互不干扰") {
        let suite = "com.midisplay.app.test.hudSplit.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw DisplaySwitchAndHudTestError(description: "无法创建测试 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        try dshExpect(Config.showScreenHudOverlayKey != Config.showMonitorVolumeOsdKey, "两个开关的 UserDefaults Key 必须彻底分离")
        try dshExpectEqual(Config.showScreenHudOverlayKey, "MiDisplay.showScreenHudOverlay")
        try dshExpectEqual(Config.showMonitorVolumeOsdKey, "MiDisplay.showMonitorVolumeOsd")

        // 默认值：屏幕 HUD 浮层为 true，显示器原厂 BLE 绿色 OSD 为 false
        try dshExpectEqual(Config.showScreenHudOverlay(in: defaults), true, "新装环境默认开启屏幕 HUD 浮层")
        try dshExpectEqual(Config.showMonitorVolumeOsd(in: defaults), false, "原厂 BLE 音量 OSD 必须保持默认关闭")

        // 切换 showScreenHudOverlay 不影响 showMonitorVolumeOsd
        Config.setShowScreenHudOverlay(false, in: defaults)
        try dshExpectEqual(Config.showScreenHudOverlay(in: defaults), false)
        try dshExpectEqual(Config.showMonitorVolumeOsd(in: defaults), false)

        // 切换 showMonitorVolumeOsd 不影响 showScreenHudOverlay
        Config.setShowMonitorVolumeOsd(true, in: defaults)
        try dshExpectEqual(Config.showMonitorVolumeOsd(in: defaults), true)
        try dshExpectEqual(Config.showScreenHudOverlay(in: defaults), false)

        Config.setShowScreenHudOverlay(true, in: defaults)
        try dshExpectEqual(Config.showScreenHudOverlay(in: defaults), true)
        try dshExpectEqual(Config.showMonitorVolumeOsd(in: defaults), true)
    }

    // 5. Wire 0x16 / 0x17 & PeerDisplayDescriptor.brightnessPercent round-trip + strict cursor brightness routing
    check("0x16/0x17 协议与 brightnessPercent Wire 编解码往返，以及亮度跟指针无跨屏乱跳回退") {
        // 5a. Opcode values
        try dshExpectEqual(PeerMessageType.displayBrightnessStep.rawValue, 0x16)
        try dshExpectEqual(PeerMessageType.displayBrightnessHud.rawValue, 0x17)

        // 5b. 0x16 DisplayBrightnessStep round-trip + framing + normalization
        let step = PeerDisplayBrightnessStep(
            senderHostId: "MAC00001",
            direction: 1,
            isRepeat: true,
            released: false,
            targetDisplayKey: "DEL4192#1234",
            physicalGroupId: "grp-12ab34cd",
            targetPercent: 75,
            relayExecutionOnly: true
        )
        let stepJson = try JSONEncoder().encode(step)
        let stepFrame = try PeerPlaintextFrameCodec.encode(msgType: .displayBrightnessStep, seqLow32: 42, payload: stepJson)
        var decoder = PeerPlaintextFrameStreamDecoder()
        let decodedFrames = try decoder.append(stepFrame)
        try dshExpectEqual(decodedFrames.count, 1)
        try dshExpectEqual(decodedFrames[0].header.messageType, .displayBrightnessStep)
        let decodedStep = try JSONDecoder().decode(PeerDisplayBrightnessStep.self, from: decodedFrames[0].payload)
        try dshExpectEqual(decodedStep, step)

        // Windows sending targetPercent = -1 and empty targetDisplayKey -> normalized to nil
        let winStepJson = Data(#"{"senderHostId":"WIN1","direction":-1,"isRepeat":false,"released":false,"targetDisplayKey":"","targetPercent":-1}"#.utf8)
        let winDecodedStep = try JSONDecoder().decode(PeerDisplayBrightnessStep.self, from: winStepJson)
        try dshExpectEqual(winDecodedStep.senderHostId, "WIN1")
        try dshExpectEqual(winDecodedStep.direction, -1)
        try dshExpectEqual(winDecodedStep.targetDisplayKey, nil)
        try dshExpectEqual(winDecodedStep.targetPercent, nil)
        try dshExpectEqual(winDecodedStep.relayExecutionOnly, nil)

        // 5c. 0x17 DisplayBrightnessHud round-trip + hold countdown + clamping
        let hud = PeerDisplayBrightnessHud(
            senderHostId: "MAC00001",
            targetDisplayKey: "DEL4192#1234",
            physicalGroupId: "grp-12ab34cd",
            monitorName: "Redmi 27U",
            percent: 72,
            holdRemainingSec: 2,
            holdProgress: 0.65
        )
        let hudJson = try JSONEncoder().encode(hud)
        let hudFrame = try PeerPlaintextFrameCodec.encode(msgType: .displayBrightnessHud, seqLow32: 43, payload: hudJson)
        let hudFrames = try decoder.append(hudFrame)
        try dshExpectEqual(hudFrames.count, 1)
        try dshExpectEqual(hudFrames[0].header.messageType, .displayBrightnessHud)
        let decodedHud = try JSONDecoder().decode(PeerDisplayBrightnessHud.self, from: hudFrames[0].payload)
        try dshExpectEqual(decodedHud, hud)

        // 5d. PeerDisplayDescriptor.brightnessPercent round-trip & -1/omission handling
        let descWithLight = dshMakeDescriptor(key: "D1", brightnessPercent: 83)
        let descJson = try JSONEncoder().encode(descWithLight)
        let descDecoded = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: descJson)
        try dshExpectEqual(descDecoded.brightnessPercent, 83)

        let descNeg = dshMakeDescriptor(key: "D2", brightnessPercent: -1)
        try dshExpectEqual(descNeg.brightnessPercent, nil)
        let descNegJson = String(data: try JSONEncoder().encode(descNeg), encoding: .utf8) ?? ""
        try dshExpect(!descNegJson.contains("brightnessPercent"), "未知亮度不应冗余序列化")

        // 5e. Cursor brightness routing: strictly follows cursor, ZERO cross-screen fallback
        let localHost = "MAC00001"
        let peerHost = "WIN00001"
        let smartUuid = UUID()
        let dispSmart = SystemDisplayInfo(
            id: 101,
            name: "Redmi 27U",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 3840,
            height: 2160,
            vendorId: 0x61A9,
            modelId: 0x27B3,
            displayUUID: "UUID-SMART-1"
        )
        let dispUncontrollable = SystemDisplayInfo(
            id: 102,
            name: "Generic HDMI",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 1920,
            height: 1080,
            vendorId: 0x10AC,
            modelId: 0x4192,
            displayUUID: "UUID-PLAIN-2"
        )
        let smartBinding = DisplayCursorResolver.MonitorBinding(
            monitorId: smartUuid,
            linkedDisplayId: 101,
            isOnline: true,
            displayName: "Redmi 27U",
            linkedDisplayUUID: "UUID-SMART-1"
        )

        // 光标取不到（nil）且存在在线智能屏：严禁回退到 dispSmart，必须放行
        try dshExpectEqual(
            PhysicalTopologyEngine.routeCursorBrightnessKey(
                isPooledRemoteFocus: false,
                peerConnected: true,
                cursorDisplayId: nil,
                displays: [dispSmart, dispUncontrollable],
                localHostId: localHost,
                smartBindings: [smartBinding],
                controllableExternalDisplayIds: [],
                shouldPassThroughBuiltinOrAppleNative: false,
                resolvedTopology: nil,
                peerTopology: nil
            ),
            .passThrough,
            "光标屏幕为 nil 时严禁回退到其他在线屏"
        )

        // 光标在不可控的 dispUncontrollable 上，而 dispSmart 在线：严禁跨屏跳去调 dispSmart！
        try dshExpectEqual(
            PhysicalTopologyEngine.routeCursorBrightnessKey(
                isPooledRemoteFocus: false,
                peerConnected: true,
                cursorDisplayId: 102,
                displays: [dispSmart, dispUncontrollable],
                localHostId: localHost,
                smartBindings: [smartBinding],
                controllableExternalDisplayIds: [],
                shouldPassThroughBuiltinOrAppleNative: false,
                resolvedTopology: nil,
                peerTopology: nil
            ),
            .passThrough,
            "光标在不可控屏上时绝不误调旁边另一台在线智能屏"
        )

        // 跨机焦点 isPooledRemoteFocus == true：必须转发给对端（.remoteKvmForward），即使本机是内屏！
        try dshExpectEqual(
            PhysicalTopologyEngine.routeCursorBrightnessKey(
                isPooledRemoteFocus: true,
                peerConnected: true,
                cursorDisplayId: 101,
                displays: [dispSmart],
                localHostId: localHost,
                smartBindings: [smartBinding],
                controllableExternalDisplayIds: [101],
                shouldPassThroughBuiltinOrAppleNative: true,
                resolvedTopology: nil,
                peerTopology: nil
            ),
            .remoteKvmForward,
            "跨机焦点态必须转发 0x16 给对端"
        )

        // 合并屏 activeOnLocal == false 时拒绝本机误调；activeOnLocal == true 且仅对端配对智能屏时走 .peerSmartRelay
        let mergedLocalEp = dshMakeDescriptor(key: "UUID-PLAIN-2", name: "Redmi 27U", pnpId: "XMI27B3", isActive: true, isSmartMonitor: true, transportFamily: "dp")
        let mergedPeerEp = dshMakeDescriptor(key: "WIN-SMART-2", name: "Redmi 27U", pnpId: "XMI27B3", isActive: true, isSmartMonitor: true, smartMonitorId: "CAFEBABE", transportFamily: "hdmi")
        let peerTopoClaim = PeerHostTopology(
            hostId: peerHost,
            hostName: "Win",
            os: "windows",
            activeDisplayCount: 1,
            displays: [mergedPeerEp],
            smartPortClaims: [PeerSmartPortClaim(smartMonitorId: "CAFEBABE", port: 23, hostOs: "win")]
        )
        let localTopoMerged = PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [mergedLocalEp])

        let cfgPeerActive = PhysicalTopologyConfig(
            revision: 2,
            updatedAtMs: 2000,
            originHostId: localHost,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-relay",
                    endpointKeys: ["\(localHost)|UUID-PLAIN-2", "\(peerHost)|WIN-SMART-2"],
                    activePortId: "det:\(peerHost)|WIN-SMART-2",
                    ports: []
                )
            ]
        )
        let resolvedPeerActive = PhysicalTopologyEngine.resolve(
            localTopology: localTopoMerged,
            peerTopology: peerTopoClaim,
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: cfgPeerActive,
            activeLocalPhysicalCount: 1
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.routeCursorBrightnessKey(
                isPooledRemoteFocus: false,
                peerConnected: true,
                cursorDisplayId: 102,
                displays: [dispUncontrollable],
                localHostId: localHost,
                smartBindings: [],
                controllableExternalDisplayIds: [102],
                shouldPassThroughBuiltinOrAppleNative: false,
                resolvedTopology: resolvedPeerActive,
                peerTopology: peerTopoClaim
            ),
            .passThrough,
            "合并屏 activeOnLocal == false 时必须拒绝本机误调"
        )

        var cfgLocalActive = cfgPeerActive
        cfgLocalActive.mergedGroups[0].activePortId = "det:\(localHost)|UUID-PLAIN-2"
        let resolvedLocalActive = PhysicalTopologyEngine.resolve(
            localTopology: localTopoMerged,
            peerTopology: peerTopoClaim,
            localHostId: localHost,
            localHostName: "Mac",
            peerHostId: peerHost,
            peerHostName: "Win",
            peerOnline: true,
            config: cfgLocalActive,
            activeLocalPhysicalCount: 1
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.routeCursorBrightnessKey(
                isPooledRemoteFocus: false,
                peerConnected: true,
                cursorDisplayId: 102,
                displays: [dispUncontrollable],
                localHostId: localHost,
                smartBindings: [],
                controllableExternalDisplayIds: [102],
                shouldPassThroughBuiltinOrAppleNative: false,
                resolvedTopology: resolvedLocalActive,
                peerTopology: peerTopoClaim
            ),
            .peerSmartRelay(
                groupId: "grp-relay",
                peerDisplayKey: "WIN-SMART-2",
                localDisplayId: 102,
                monitorName: "Redmi 27U"
            ),
            "合并屏归属本机且本机无智能控制器、对端有已配对智能屏时必须借道 0x16 relayExecutionOnly"
        )
    }

    // 6. P0-2: PhysicalTopologyConfig.manualAttributionOnly Wire 编解码往返 & 生命周期自动重置
    check("PhysicalTopologyConfig.manualAttributionOnly 编解码往返（false 省键 / true 显式输出 / 缺失与 null 解码为 false）") {
        let cfgFalse = PhysicalTopologyConfig(
            revision: 3,
            updatedAtMs: 12_345,
            originHostId: "MAC00001",
            mergedGroups: [],
            standaloneOverrides: [],
            splitPairs: [],
            manualAttributionOnly: false
        )
        let dataFalse = try JSONEncoder().encode(cfgFalse)
        let strFalse = String(data: dataFalse, encoding: .utf8) ?? ""
        try dshExpect(!strFalse.contains("manualAttributionOnly"), "manualAttributionOnly==false 时严禁输出 JSON 键以兼容旧版")
        let decodedFalse = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: dataFalse)
        try dshExpectEqual(decodedFalse.manualAttributionOnly, false)
        try dshExpectEqual(decodedFalse, cfgFalse)

        let cfgTrue = PhysicalTopologyConfig(
            revision: 4,
            updatedAtMs: 12_346,
            originHostId: "MAC00001",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-manual",
                    endpointKeys: ["MAC00001|D1", "WIN00001|D2"],
                    activePortId: "det:WIN00001|D2",
                    ports: []
                )
            ],
            standaloneOverrides: [],
            splitPairs: [],
            manualAttributionOnly: true
        )
        let dataTrue = try JSONEncoder().encode(cfgTrue)
        let jsonObjTrue = try JSONSerialization.jsonObject(with: dataTrue) as? [String: Any]
        try dshExpectEqual(jsonObjTrue?["manualAttributionOnly"] as? Bool, true, "manualAttributionOnly==true 必须输出 \"manualAttributionOnly\": true")
        let decodedTrue = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: dataTrue)
        try dshExpectEqual(decodedTrue.manualAttributionOnly, true)
        try dshExpectEqual(decodedTrue, cfgTrue)

        // 旧版 JSON 缺省键 & 显式 null 均解码为 false
        let legacyJson = Data(#"{"revision":7,"updatedAtMs":9999,"originHostId":"WIN1","mergedGroups":[],"standaloneOverrides":[],"splitPairs":[]}"#.utf8)
        let decodedLegacy = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: legacyJson)
        try dshExpectEqual(decodedLegacy.manualAttributionOnly, false, "缺省 JSON 必须解码为 false")

        let nullJson = Data(#"{"revision":8,"updatedAtMs":10000,"originHostId":"WIN1","mergedGroups":[],"standaloneOverrides":[],"splitPairs":[],"manualAttributionOnly":null}"#.utf8)
        let decodedNull = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: nullJson)
        try dshExpectEqual(decodedNull.manualAttributionOnly, false, "manualAttributionOnly: null 必须解码为 false")

        // 0x11 UnifiedWorkspaceLayout 嵌套往返
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 20_000,
            updatedByHostId: "MAC00001",
            displays: [],
            physicalTopology: cfgTrue
        )
        let layoutData = try JSONEncoder().encode(layout)
        let decodedLayout = try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: layoutData)
        try dshExpectEqual(decodedLayout.physicalTopology?.manualAttributionOnly, true)
    }

    // 7. P0-2: activatePort(..., manualAttributionOnly: true) 置 true，普通操作/切源/回滚自动重置 false
    check("activatePort(manualAttributionOnly: true) 置 true，随后普通切源/改名/改线/增删口/拆分/回滚均自动重置为 false") {
        let localHost = "MAC-M2"
        let peerHost = "WIN-M2"
        let macDesc = dshMakeDescriptor(key: "M-EXT", name: "Dell U2723QE", pnpId: "DEL4192", serialNumber: 555, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x0F, transportFamily: "dp")
        let winDesc = dshMakeDescriptor(key: "W-EXT", name: "Dell U2723QE", pnpId: "DEL4192", serialNumber: 555, isActive: true, supportsDdcInput: true, anchoredVcp60: 0x11, transportFamily: "hdmi")
        let localTopo = PeerHostTopology(hostId: localHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDesc])
        let peerTopo = PeerHostTopology(hostId: peerHost, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDesc])

        func resolve(_ cfg: PhysicalTopologyConfig) -> ResolvedPhysicalTopology {
            PhysicalTopologyEngine.resolve(
                localTopology: localTopo,
                peerTopology: peerTopo,
                localHostId: localHost,
                localHostName: "Mac",
                peerHostId: peerHost,
                peerHostName: "Win",
                peerOnline: true,
                config: cfg,
                activeLocalPhysicalCount: 1
            )
        }

        let r0 = resolve(.empty)
        let mon0 = try dshUnwrap(r0.monitors.first)
        let winPort0 = try dshUnwrap(mon0.ports.first(where: { $0.hostId == peerHost }))
        let macPort0 = try dshUnwrap(mon0.ports.first(where: { $0.hostId == localHost }))

        // mode == 2: manualAttributionOnly == true
        let actManual = try dshUnwrap(PhysicalTopologyEngine.activatePort(
            monitorKey: mon0.stableKey,
            portId: winPort0.portId,
            in: .empty,
            resolved: r0,
            localHostId: localHost,
            nowMs: 1000,
            manualAttributionOnly: true
        ))
        try dshExpectEqual(actManual.config.manualAttributionOnly, true, "mode==2 必须置 manualAttributionOnly=true")
        let cfgManual = actManual.config
        let rManual = resolve(cfgManual)
        let monManual = try dshUnwrap(rManual.monitors.first)

        // mode == 1: 普通切源自动重置 false
        let actNormal = try dshUnwrap(PhysicalTopologyEngine.activatePort(
            monitorKey: monManual.stableKey,
            portId: macPort0.portId,
            in: cfgManual,
            resolved: rManual,
            localHostId: localHost,
            nowMs: 1010,
            manualAttributionOnly: false
        ))
        try dshExpectEqual(actNormal.config.manualAttributionOnly, false, "普通切源(mode==1)必须重置 manualAttributionOnly=false")

        // setPortLabel 自动重置 false
        let afterLabel = try dshUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: monManual.stableKey,
            portId: winPort0.portId,
            label: "HDMI 2",
            in: cfgManual,
            resolved: rManual,
            localHostId: localHost,
            nowMs: 1020
        ))
        try dshExpectEqual(afterLabel.manualAttributionOnly, false, "portLabel 必须重置 manualAttributionOnly=false")

        // wirePort 自动重置 false
        let afterWire = try dshUnwrap(PhysicalTopologyEngine.wirePort(
            monitorKey: monManual.stableKey,
            portId: winPort0.portId,
            targetHostUiId: 0,
            in: cfgManual,
            resolved: rManual,
            localHostId: localHost,
            nowMs: 1030
        ))
        try dshExpectEqual(afterWire.manualAttributionOnly, false, "wirePort 必须重置 manualAttributionOnly=false")

        // addManualPort 自动重置 false
        let afterAdd = try dshUnwrap(PhysicalTopologyEngine.addManualPort(
            monitorKey: monManual.stableKey,
            kindCode: 3,
            in: cfgManual,
            resolved: rManual,
            localHostId: localHost,
            nowMs: 1040
        ))
        try dshExpectEqual(afterAdd.manualAttributionOnly, false, "portAdd 必须重置 manualAttributionOnly=false")

        // splitGroup 自动重置 false
        let afterSplit = try dshUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: monManual.stableKey,
            in: cfgManual,
            resolved: rManual,
            localHostId: localHost,
            nowMs: 1050
        ))
        try dshExpectEqual(afterSplit.manualAttributionOnly, false, "splitGroup 必须重置 manualAttributionOnly=false")

        // rollbackFailedActivation 自动重置 false
        let afterRollback = PhysicalTopologyEngine.rollbackFailedActivation(
            previous: cfgManual,
            failed: actNormal.config,
            localHostId: localHost,
            nowMs: 1060
        )
        try dshExpectEqual(afterRollback.manualAttributionOnly, false, "rollbackFailedActivation 必须重置 manualAttributionOnly=false")
    }

    // 8. P0-1: shouldAllowOsSoftDisconnect 精确矩阵（!isLocalInitiated 下非 Smart DDC 严禁软断开）
    check("shouldAllowOsSoftDisconnect 完整真值表：远端 0x11 对 .ddc/.peerDdc/.none 恒 false、仅 .smart 且非手动归属返回 true") {
        // manualAttributionOnly == true: 任意组合永远 false
        for kind in [HardwareSwitchKind.none, .smart, .ddc, .peerDdc] {
            for localInit in [false, true] {
                for hwSwitched in [false, true] {
                    try dshExpectEqual(
                        PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(
                            hardwareSwitched: hwSwitched,
                            isLocalInitiated: localInit,
                            hardwareSwitchKind: kind,
                            manualMarkOnly: true
                        ),
                        false,
                        "manualMarkOnly==true 必须恒为 false (kind=\(kind), local=\(localInit), hw=\(hwSwitched))"
                    )
                }
            }
        }

        // !isLocalInitiated (收到远端 0x11): 仅 .smart 返回 true，.ddc / .peerDdc / .none 恒 false（即使 hardwareSwitched==true）
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .ddc, manualMarkOnly: false),
            false,
            "远端 0x11 下普通 DDC 屏严禁抢先 OS 软断开"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: true, isLocalInitiated: false, hardwareSwitchKind: .ddc, manualMarkOnly: false),
            false,
            "远端 0x11 下普通 DDC 屏即便传入 hardwareSwitched=true 也不得在 0x11 抢跑软断开"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .peerDdc, manualMarkOnly: false),
            false,
            "远端 0x11 下 peerDdc 屏严禁抢先 OS 软断开"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .none, manualMarkOnly: false),
            false,
            "远端 0x11 下无硬件切源能力的屏严禁软断开"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: .smart, manualMarkOnly: false),
            true,
            "远端 0x11 下已配对智能屏且 !manualAttributionOnly 允许 OS 软断开"
        )

        // isLocalInitiated == true: 仅 hardwareSwitched == true 时允许
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: true, isLocalInitiated: true, hardwareSwitchKind: .ddc, manualMarkOnly: false),
            true,
            "本机发起且 DDC 硬件切源已确认成功时允许 OS 软断开"
        )
        try dshExpectEqual(
            PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(hardwareSwitched: false, isLocalInitiated: true, hardwareSwitchKind: .smart, manualMarkOnly: false),
            false,
            "本机发起但未完成硬件切源时严禁软断开"
        )
    }

    if failed > 0 {
        fputs("❌ DisplaySwitchAndHudTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 DisplaySwitchAndHud 单元测试通过")
}

private func dshUnwrap<T>(_ value: T?, _ message: String = "unexpected nil") throws -> T {
    guard let value else {
        throw DisplaySwitchAndHudTestError(description: message)
    }
    return value
}
