import CoreGraphics
import Foundation

private struct ZeroTccTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func ztExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw ZeroTccTestFailure(description: message)
    }
}

private func ztExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ZeroTccTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func ztExpectClose(_ actual: Double, _ expected: Double, tol: Double = 1e-6, _ message: String = "") throws {
    if abs(actual - expected) > tol {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ZeroTccTestFailure(
            description: "\(prefix)expected \(expected) (±\(tol)), got \(actual)"
        )
    }
}

func runZeroTccCalibrationWorkspaceTests() {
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

    print("ZeroTccCalibrationWorkspace:")

    // MARK: 1. iPad Sidecar 随航纳管 + isPhysical 防全黑保护零回归

    check("SystemDisplayInfo.isWorkspaceCalibratable：纳管 iPad Sidecar 且严守 isPhysical 防全黑红线") {
        let builtin = SystemDisplayInfo(
            id: 1, name: "MacBook Pro", isBuiltin: true, isActive: true, isOnline: true, isMain: true,
            width: 3024, height: 1964, bounds: CGRect(x: 0, y: 0, width: 1512, height: 982)
        )
        let external = SystemDisplayInfo(
            id: 2, name: "External 4K", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 3840, height: 2160, bounds: CGRect(x: 1512, y: 0, width: 1920, height: 1080)
        )
        let sidecar = SystemDisplayInfo(
            id: 3, name: "iPad Pro", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2388, height: 1668, bounds: CGRect(x: -1194, y: 0, width: 1194, height: 834),
            isVirtual: false, isAirPlay: true
        )
        let tinyAirplay = SystemDisplayInfo(
            id: 4, name: "Tiny DFR", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 200, height: 60, bounds: CGRect(x: 0, y: 0, width: 200, height: 60),
            isVirtual: false, isAirPlay: true
        )
        let virtualDummy = SystemDisplayInfo(
            id: 5, name: "BetterDisplay Dummy", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1920, height: 1080, bounds: CGRect(x: 3432, y: 0, width: 1920, height: 1080),
            isVirtual: true, isAirPlay: false
        )
        let virtualAirplay = SystemDisplayInfo(
            id: 6, name: "Virtual AirPlay", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1920, height: 1080, bounds: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            isVirtual: true, isAirPlay: true
        )

        try ztExpect(builtin.isPhysical && builtin.isWorkspaceCalibratable, "内置屏既是物理屏又可校准")
        try ztExpect(external.isPhysical && external.isWorkspaceCalibratable, "物理外接屏既是物理屏又可校准")
        try ztExpect(!sidecar.isPhysical, "Sidecar 绝不能算作 isPhysical，防全黑保护不可破坏")
        try ztExpect(sidecar.isWorkspaceCalibratable, "有效分辨率 iPad Sidecar 应纳入工作区校准")
        try ztExpect(!tinyAirplay.isWorkspaceCalibratable, "低分辨率非有效扩展 AirPlay/DFR 不应纳管")
        try ztExpect(!virtualDummy.isPhysical && !virtualDummy.isWorkspaceCalibratable, "虚拟占位屏不应纳管")
        try ztExpect(!virtualAirplay.isWorkspaceCalibratable, "同时标记 virtual 与 AirPlay 不应纳管")

        // 防全黑保护校验：仅剩 1 块内置物理屏 + 1 块 Sidecar 时，仍禁止软关闭内置屏
        let policyDisplays = [builtin, sidecar]
        try ztExpect(
            !DisplayPowerPolicy.canDisable(displayId: builtin.id, among: policyDisplays),
            "仅有 MacBook 内置屏 + Sidecar 时，严禁软关闭最后一块真实物理屏"
        )
    }

    // MARK: 2. 独立工作区持久化 + 解绑无损剥离远端屏

    check("PeerIdentityStore / DisplayWorkspaceStore：单机校准永久落盘且解绑 100% 保留本机毫米坐标") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("MiDisplay-ZeroTccTests-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)

        let idURL = tmpDir.appendingPathComponent("peer_identity.json", isDirectory: false)
        let wsURL = tmpDir.appendingPathComponent("display_workspace.json", isDirectory: false)
        let store = PeerIdentityStore(storageURL: idURL)

        let localId = store.hostId
        let peerId = "peer-win-001"
        let localMain = UnifiedDisplayPlacement(
            hostId: localId, hostOs: "macos", hostName: "Mac",
            displayKey: "MAC-MAIN", pnpId: "", serialNumber: 0, name: "Built-in",
            isBuiltin: true, isPrimary: true, rotationDegrees: 0,
            widthMm: 310, heightMm: 200, logicalW: 1512, logicalH: 982,
            xMm: 0, yMm: 0
        )
        let localExt = UnifiedDisplayPlacement(
            hostId: localId, hostOs: "macos", hostName: "Mac",
            displayKey: "MAC-EXT", pnpId: "DEL1234", serialNumber: 42, name: "Studio",
            isBuiltin: false, isPrimary: false, rotationDegrees: 0,
            widthMm: 600, heightMm: 340, logicalW: 2560, logicalH: 1440,
            xMm: 310, yMm: -83.5
        )
        let remoteWin = UnifiedDisplayPlacement(
            hostId: peerId, hostOs: "windows", hostName: "WinPC",
            displayKey: "WIN-1", pnpId: "SAM9999", serialNumber: 99, name: "Gaming",
            isBuiltin: false, isPrimary: true, rotationDegrees: 0,
            widthMm: 600, heightMm: 340, logicalW: 2560, logicalH: 1440,
            xMm: 910, yMm: -40.0
        )

        let singleHostLayout = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: 1000,
            updatedByHostId: localId,
            applyToSystem: false,
            displays: [localMain, localExt]
        )
        // 未配对单机状态直接写入独立工作区文件
        store.saveUnifiedLayout(singleHostLayout)
        try ztExpect(FileManager.default.fileExists(atPath: wsURL.path), "单机校准应落盘 display_workspace.json")

        let reloadedSingle = PeerIdentityStore(storageURL: idURL)
        try ztExpectEqual(reloadedSingle.unifiedLayout?.displays.count, 2, "重启后应无损恢复单机 2 屏校准")
        let restoredExt = reloadedSingle.unifiedLayout?.displays.first(where: { $0.displayKey == "MAC-EXT" })
        try ztExpectClose(restoredExt?.yMm ?? 0, -83.5, "单机 Y 毫米坐标应 100% 保留")

        // 配对并保存双机布局后解绑：仅剥离对端屏，本机 2 屏校准毫米坐标零损失
        store.savePairedPeer(TrustedPeerRecord(peerHostId: peerId, peerHostName: "WinPC", peerOs: "windows"))
        let dualLayout = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: 2000,
            updatedByHostId: localId,
            applyToSystem: false,
            displays: [localMain, localExt, remoteWin]
        )
        store.saveUnifiedLayout(dualLayout)

        let stripped = PeerLayoutEngine.stripRemotePeerDisplaysOnUnpair(
            from: dualLayout,
            localHostId: localId,
            rememberedOrigins: store.rememberedDisplayOriginRecords,
            nowMs: 3000
        )
        try ztExpectEqual(stripped.layout?.displays.count, 2, "解绑剥离后应仅保留本机 2 屏")
        try ztExpect(
            stripped.rememberedOrigins["\(peerId)#WIN-1"] == nil,
            "解绑后远端记忆原点应清理"
        )
        try ztExpectClose(
            stripped.rememberedOrigins["\(localId)#MAC-EXT"]?.yMm ?? 0,
            -83.5,
            "解绑后本机记忆原点应保持校准值"
        )

        store.clearPairedPeer(nowMs: 3000)
        let afterUnpairReload = PeerIdentityStore(storageURL: idURL)
        try ztExpectEqual(afterUnpairReload.pairedPeer, nil, "解绑后 pairedPeer 应清空")
        try ztExpectEqual(afterUnpairReload.unifiedLayout?.displays.count, 2, "解绑重读后本机 2 屏布局应完好")
        let postUnpairExt = afterUnpairReload.unifiedLayout?.displays.first(where: { $0.displayKey == "MAC-EXT" })
        try ztExpectClose(postUnpairExt?.yMm ?? 0, -83.5, "解绑重读后本机已校准 Y 毫米偏移绝不退化")
    }

    // MARK: 3. WakeTopologyFreezeGate 8.0s 冻结窗口与残缺广播拦截

    check("WakeTopologyFreezeGate：休眠唤醒 8.0s 内拦截真子集残缺广播，屏幕到齐或过期立即放行") {
        var gate = WakeTopologyFreezeGate()
        let remembered: Set<String> = ["MAC-HDMI", "MAC-DP"]

        gate.enterSleep(nowMs: 10_000)
        try ztExpect(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 10_500), "睡眠期必须抑制 OS 重排")
        try ztExpect(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["MAC-HDMI"],
                rememberedLocalDisplayKeys: remembered,
                nowMs: 10_500
            ),
            "睡眠期真子集必须拦截残缺广播"
        )

        // 唤醒触发默认 8000ms 冻结窗
        gate.handleWake(nowMs: 20_000)
        try ztExpectEqual(gate.remainingFreezeMs(nowMs: 20_000), 8000, "默认唤醒冻结窗应为 8000ms")
        try ztExpect(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["MAC-HDMI"],
                rememberedLocalDisplayKeys: remembered,
                nowMs: 23_000
            ),
            "唤醒 3s 后仅 HDMI 上线（DP 慢醒未到齐）必须拦截残缺广播"
        )
        try ztExpect(
            !gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["MAC-HDMI", "MAC-DP"],
                rememberedLocalDisplayKeys: remembered,
                nowMs: 23_000
            ),
            "DP 到齐（不再是真子集）时应立即放行收敛"
        )
        try ztExpect(
            !gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["MAC-HDMI"],
                rememberedLocalDisplayKeys: remembered,
                nowMs: 28_001
            ),
            "8.0s 窗口到期后应放行最终状态收敛"
        )

        // suppressOsLayoutPush 同步延长窗口
        gate.extendSuppression(durationMs: 2500, nowMs: 30_000)
        try ztExpect(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 31_000), "延长抑制窗口应生效")
        try ztExpect(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["MAC-HDMI"],
                rememberedLocalDisplayKeys: remembered,
                nowMs: 31_000
            ),
            "延长抑制窗口内真子集亦应暂缓残缺广播"
        )
    }

    // MARK: 4. SoftKvmContext 同构 OS 检测与 swapCmdCtrl 自动关闭

    check("SoftKvmContext：Mac↔Mac 同构配对强制关闭 effectiveSwapCmdCtrl，Mac↔Windows 保持互换") {
        let homoCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            role: .controller,
            localHostId: "mac-a",
            peerHostName: "Mac B",
            localTopology: nil,
            peerTopology: nil,
            swapCmdCtrl: true,
            localOs: "macos",
            peerOs: "macos"
        )
        try ztExpect(homoCtx.isHomogeneousOsPeer, "macOS ↔ macOS 应识别为同构 OS")
        try ztExpect(!homoCtx.effectiveSwapCmdCtrl, "同构 macOS 配对必须关闭 Cmd/Ctrl 互换")

        let heteroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            role: .controller,
            localHostId: "mac-a",
            peerHostName: "Win PC",
            localTopology: nil,
            peerTopology: nil,
            swapCmdCtrl: true,
            localOs: "macos",
            peerOs: "windows"
        )
        try ztExpect(!heteroCtx.isHomogeneousOsPeer, "macOS ↔ Windows 为异构 OS")
        try ztExpect(heteroCtx.effectiveSwapCmdCtrl, "异构配对在 swapCmdCtrl=true 时保持互换")
    }

    // MARK: 5. Cocoa <-> CoreGraphics 坐标翻转与拖拽增量符号纯函数校验

    check("CalibrationCoordinateTransform：Cocoa 左下角原点与 CG 主屏左上角原点精确互转（含副屏负坐标）") {
        let primaryH: CGFloat = 1080.0

        // 主屏左上角：Cocoa (0, 1080) <-> CG (0, 0)
        let cgTopLeft = CalibrationCoordinateTransform.cocoaScreenPointToCG(
            CGPoint(x: 0, y: 1080),
            primaryScreenHeight: primaryH
        )
        try ztExpectClose(Double(cgTopLeft.x), 0.0)
        try ztExpectClose(Double(cgTopLeft.y), 0.0)

        // 主屏右下角：Cocoa (1920, 0) <-> CG (1920, 1080)
        let cgBottomRight = CalibrationCoordinateTransform.cocoaScreenPointToCG(
            CGPoint(x: 1920, y: 0),
            primaryScreenHeight: primaryH
        )
        try ztExpectClose(Double(cgBottomRight.x), 1920.0)
        try ztExpectClose(Double(cgBottomRight.y), 1080.0)

        // 位于主屏上方的副屏点（Cocoa y = 1500 -> CG y = -420）
        let abovePrimaryCocoa = CGPoint(x: 640, y: 1500)
        let abovePrimaryCG = CalibrationCoordinateTransform.cocoaScreenPointToCG(
            abovePrimaryCocoa,
            primaryScreenHeight: primaryH
        )
        try ztExpectClose(Double(abovePrimaryCG.x), 640.0)
        try ztExpectClose(Double(abovePrimaryCG.y), -420.0)
        let roundTrip = CalibrationCoordinateTransform.cgPointToCocoaScreen(
            abovePrimaryCG,
            primaryScreenHeight: primaryH
        )
        try ztExpectClose(Double(roundTrip.x), Double(abovePrimaryCocoa.x))
        try ztExpectClose(Double(roundTrip.y), Double(abovePrimaryCocoa.y))

        // 位于主屏左下方的副屏矩形往返转换
        let cgRect = CGRect(x: -1440, y: 200, width: 1440, height: 900)
        let cocoaRect = CalibrationCoordinateTransform.cgRectToCocoaScreen(cgRect, primaryScreenHeight: primaryH)
        try ztExpectClose(Double(cocoaRect.origin.x), -1440.0)
        try ztExpectClose(Double(cocoaRect.origin.y), -20.0)
        let cgRectBack = CalibrationCoordinateTransform.cocoaScreenRectToCG(cocoaRect, primaryScreenHeight: primaryH)
        try ztExpectEqual(cgRectBack, cgRect, "Cocoa <-> CG 矩形往返应严格相等")
    }

    check("CalibrationCoordinateTransform.appKitDragDeltaToCG：拖拽增量符号与 CGEvent.mouseEventDeltaY 100% 一致") {
        // NSEvent.deltaX/deltaY 向下拖为正、向上拖为负，与 CGEvent 一致
        let down = CalibrationCoordinateTransform.appKitDragDeltaToCG(eventDeltaX: 3.5, eventDeltaY: 18.0)
        try ztExpectClose(down.dx, 3.5)
        try ztExpectClose(down.dy, 18.0)

        let up = CalibrationCoordinateTransform.appKitDragDeltaToCG(eventDeltaX: -4.0, eventDeltaY: -12.5)
        try ztExpectClose(up.dx, -4.0)
        try ztExpectClose(up.dy, -12.5)

        // 当 eventDelta 为 0 回退到 Cocoa 屏幕坐标差时：向下移动导致 cocoaY 减小，翻转后 CG deltaY 必须为正
        let fallbackDown = CalibrationCoordinateTransform.appKitDragDeltaToCG(
            eventDeltaX: 0,
            eventDeltaY: 0,
            previousCocoaPoint: CGPoint(x: 100, y: 500),
            currentCocoaPoint: CGPoint(x: 112, y: 470)
        )
        try ztExpectClose(fallbackDown.dx, 12.0, "向右移动 dx 应为正")
        try ztExpectClose(fallbackDown.dy, 30.0, "Cocoa Y 减小（向下拖）翻转后 CG dy 应为正")

        let fallbackUp = CalibrationCoordinateTransform.appKitDragDeltaToCG(
            eventDeltaX: 0,
            eventDeltaY: 0,
            previousCocoaPoint: CGPoint(x: 100, y: 500),
            currentCocoaPoint: CGPoint(x: 95, y: 525)
        )
        try ztExpectClose(fallbackUp.dx, -5.0, "向左移动 dx 应为负")
        try ztExpectClose(fallbackUp.dy, -25.0, "Cocoa Y 增大（向上拖）翻转后 CG dy 应为负")
    }

    print("ZeroTccCalibrationWorkspace summary: \(passed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
