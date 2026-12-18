import CoreGraphics
import Foundation

// MARK: - LocalSeamWarpEngine & DiagnosticReportBuilder 单元测试套件（独立自包含，由 test.sh 自动发现）

private var localSeamDiagPassed = 0
private var localSeamDiagFailed = 0

private func lswAssert(_ condition: @autoclosure () -> Bool, _ message: String, line: Int = #line) {
    if condition() {
        localSeamDiagPassed += 1
    } else {
        localSeamDiagFailed += 1
        fputs("  ✗ FAIL [LocalSeamWarpAndDiagTests:\(line)] \(message)\n", stderr)
    }
}

private func lswAssertNear(_ a: Double, _ b: Double, eps: Double = 1e-4, _ message: String, line: Int = #line) {
    let ok = a.isFinite && b.isFinite && abs(a - b) <= eps
    lswAssert(ok, "\(message) (actual=\(a), expected=\(b), eps=\(eps))", line: line)
}

private func makeTestDisplaysTwoSideBySide() -> [LocalSeamDisplay] {
    // 左屏：27" 4K 缩放至 2560x1440 pt，物理 597x336mm (~108.9 PPI)
    let left = LocalSeamDisplay(
        hostId: "mac-local",
        displayKey: "disp-27",
        boundsX: 0,
        boundsY: 0,
        boundsW: 2560,
        boundsH: 1440,
        xMm: 0,
        yMm: 0,
        widthMm: 597,
        heightMm: 336,
        pixelWidth: 3840,
        pixelHeight: 2160,
        isActive: true
    )
    // 右屏：14" 内置屏 1512x982 pt，物理 302x196mm (~127.2 PPI)，物理中心与左屏垂直居中对齐 (yMm = 70)
    // OS 坐标故意偏移至 boundsY = 200，制造显著的物理 vs OS 垂直错位
    let right = LocalSeamDisplay(
        hostId: "mac-local",
        displayKey: "disp-14",
        boundsX: 2560,
        boundsY: 200,
        boundsW: 1512,
        boundsH: 982,
        xMm: 597,
        yMm: 70,
        widthMm: 302,
        heightMm: 196,
        pixelWidth: 3024,
        pixelHeight: 1964,
        isActive: true
    )
    return [left, right]
}

private func testHeterogeneousPpiRecommendation() {
    // 1. 异构 PPI > 5%（108.9 PPI vs 127.2 PPI，差约 14.4%）-> 推荐开启
    let heteroDisplays = makeTestDisplaysTwoSideBySide()
    lswAssert(
        LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: heteroDisplays, localHostId: "mac-local"),
        "Heterogeneous PPI (~14.4%) adjacent local displays should recommend local seam warp"
    )

    // 2. 边界值：恰好 5.0%（100 PPI vs 95 PPI）-> 不推荐（严格 > 5%）
    let exact5A = UnifiedDisplayPlacement(
        hostId: "mac-local", hostOs: "macos", hostName: "Host",
        displayKey: "a", name: "A",
        widthMm: 254.0, heightMm: 254.0, logicalW: 1000.0, logicalH: 1000.0,
        xMm: 0.0, yMm: 0.0
    )
    let exact5B = UnifiedDisplayPlacement(
        hostId: "mac-local", hostOs: "macos", hostName: "Host",
        displayKey: "b", name: "B",
        widthMm: 254.0, heightMm: 254.0, logicalW: 950.0, logicalH: 950.0,
        xMm: 254.0, yMm: 0.0
    )
    lswAssert(
        !LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: [exact5A, exact5B], localHostId: "mac-local"),
        "Exact 5.0% PPI difference must NOT recommend local seam warp"
    )

    // 3. 略高于 5%（100 PPI vs 94.8 PPI，差 5.2%）-> 推荐
    let over5B = UnifiedDisplayPlacement(
        hostId: "mac-local", hostOs: "macos", hostName: "Host",
        displayKey: "b", name: "B",
        widthMm: 254.0, heightMm: 254.0, logicalW: 948.0, logicalH: 948.0,
        xMm: 254.0, yMm: 0.0
    )
    lswAssert(
        LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: [exact5A, over5B], localHostId: "mac-local"),
        "5.2% PPI difference (> 5%) must recommend local seam warp"
    )

    // 4. 跨主机屏（即使 PPI 差 40%）绝不触发本机推荐
    let peerScreen = UnifiedDisplayPlacement(
        hostId: "win-peer", hostOs: "windows", hostName: "Peer",
        displayKey: "peer-1", name: "Peer",
        widthMm: 254.0, heightMm: 254.0, logicalW: 600.0, logicalH: 600.0,
        xMm: 254.0, yMm: 0.0
    )
    lswAssert(
        !LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: [exact5A, peerScreen], localHostId: nil),
        "Cross-host displays must not trigger intra-host local seam warp recommendation"
    )

    // 5. PeerDisplayDescriptor 重载：> 5% 推荐 vs <= 5% 不推荐
    let descA = PeerDisplayDescriptor(
        displayKey: "d1", name: "27", pnpId: "DEL1000", serialNumber: 0,
        boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
        pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
        orientedWidthMm: 597, orientedHeightMm: 336, isActive: true,
        isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0
    )
    let descBHetero = PeerDisplayDescriptor(
        displayKey: "d2", name: "14", pnpId: "APP0001", serialNumber: 0,
        boundsX: 2560, boundsY: 200, boundsW: 1512, boundsH: 982,
        pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
        orientedWidthMm: 302, orientedHeightMm: 196, isActive: true,
        isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
    )
    let descBSame = PeerDisplayDescriptor(
        displayKey: "d3", name: "27-2", pnpId: "DEL1001", serialNumber: 0,
        boundsX: 2560, boundsY: 0, boundsW: 2560, boundsH: 1440,
        pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
        orientedWidthMm: 597, orientedHeightMm: 336, isActive: true,
        isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0
    )
    lswAssert(
        LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: [descA, descBHetero]),
        "PeerDisplayDescriptor heterogeneous adjacent screens should recommend warp"
    )
    lswAssert(
        !LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(displays: [descA, descBSame]),
        "PeerDisplayDescriptor homogeneous adjacent screens should NOT recommend warp"
    )
}

private func testPhysicalMmLinearMappingPrecisionAndClamp() {
    // 1. 直接验证公式 dstCoord = dstOrigin + clamp((uMm - dstStartMm) / dstExtentMm, 0, 1) * dstExtent
    let mappedMid = LocalSeamWarpEngine.mapPhysicalMmToTarget(
        uMm: 168.0,
        targetOrigin: 200.0,
        targetExtent: 982.0,
        targetStartMm: 70.0,
        targetExtentMm: 196.0
    )
    lswAssert(mappedMid != nil, "Midpoint mm mapping should succeed")
    lswAssertNear(mappedMid ?? -1, 691.0, eps: 1e-6, "Midpoint 168mm should map cleanly to 200 + 0.5*982 = 691.0")

    // 2. Clamp 下界（uMm < dstStartMm -> dstOrigin）
    let mappedLow = LocalSeamWarpEngine.mapPhysicalMmToTarget(
        uMm: 10.0,
        targetOrigin: 200.0,
        targetExtent: 982.0,
        targetStartMm: 70.0,
        targetExtentMm: 196.0
    )
    lswAssertNear(mappedLow ?? -1, 200.0, eps: 1e-6, "uMm below dstStartMm must clamp to dstOrigin")

    // 3. Clamp 上界（uMm > dstStartMm + dstExtentMm -> dstOrigin + dstExtent）
    let mappedHigh = LocalSeamWarpEngine.mapPhysicalMmToTarget(
        uMm: 320.0,
        targetOrigin: 200.0,
        targetExtent: 982.0,
        targetStartMm: 70.0,
        targetExtentMm: 196.0
    )
    lswAssertNear(mappedHigh ?? -1, 1182.0, eps: 1e-6, "uMm above dstEndMm must clamp to dstOrigin + dstExtent")

    // 4. 非法参数（extentMm <= 0 / NaN / Inf）安全兜底返回 nil，严禁产生 NaN/Inf
    lswAssert(
        LocalSeamWarpEngine.mapPhysicalMmToTarget(uMm: 100, targetOrigin: 0, targetExtent: 1000, targetStartMm: 0, targetExtentMm: 0) == nil,
        "targetExtentMm == 0 must safely return nil"
    )
    lswAssert(
        LocalSeamWarpEngine.mapPhysicalMmToTarget(uMm: 100, targetOrigin: 0, targetExtent: 1000, targetStartMm: 0, targetExtentMm: -50) == nil,
        "Negative targetExtentMm must safely return nil"
    )
    lswAssert(
        LocalSeamWarpEngine.mapPhysicalMmToTarget(uMm: .nan, targetOrigin: 0, targetExtent: 1000, targetStartMm: 0, targetExtentMm: 200) == nil,
        "NaN uMm must safely return nil"
    )
    lswAssert(
        LocalSeamWarpEngine.mapPhysicalMmToTarget(uMm: .infinity, targetOrigin: 0, targetExtent: 1000, targetStartMm: 0, targetExtentMm: 200) == nil,
        "Inf uMm must safely return nil"
    )

    // 5. 引擎垂直接缝精确映射 + 过滤跨机屏
    var displays = makeTestDisplaysTwoSideBySide()
    // 混入一块对端主机的屏，紧挨着 disp-14 右侧，验证绝对不生成跨机接缝
    displays.append(LocalSeamDisplay(
        hostId: "win-peer",
        displayKey: "peer-disp",
        boundsX: 4072, boundsY: 0, boundsW: 1920, boundsH: 1080,
        xMm: 899, yMm: 0, widthMm: 527, heightMm: 296,
        isActive: true
    ))
    var engine = LocalSeamWarpEngine(localHostId: "mac-local", displays: displays)
    lswAssert(engine.intraHostSeams.count == 1, "Should resolve exactly 1 intraHost seam and ignore cross-host peer display")

    let first = engine.processCursorMove(to: CGPoint(x: 2555, y: 720), nowMs: 1000, softKvmState: .locked)
    lswAssert(first == nil, "Initial cursor placement should not warp")

    let warp = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 1016, softKvmState: .locked)
    lswAssert(warp != nil, "Crossing vertical intraHost seam should trigger warp")
    if let warp {
        lswAssert(warp.sourceDisplayKey == "disp-27" && warp.targetDisplayKey == "disp-14", "Expected disp-27 -> disp-14")
        lswAssert(warp.axis == .vertical, "Expected vertical seam axis")
        lswAssertNear(warp.mappedPhysicalMm, 168.0, eps: 1e-4, "Expected mappedPhysicalMm == 168.0")
        lswAssertNear(Double(warp.warpedPoint.y), 691.0, eps: 1e-4, "Expected warpedPoint.y == 691.0")
        lswAssert(Double(warp.warpedPoint.x) >= 2561.0, "warpedPoint.x should sit safely inside target display")
    }

    // 6. 水平接缝（上下堆叠屏）映射精度验证
    let topDisp = LocalSeamDisplay(
        hostId: "mac-local", displayKey: "top",
        boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
        xMm: 0, yMm: 0, widthMm: 600, heightMm: 338
    )
    let bottomDisp = LocalSeamDisplay(
        hostId: "mac-local", displayKey: "bottom",
        boundsX: 500, boundsY: 1440, boundsW: 1500, boundsH: 1000,
        xMm: 150, yMm: 338, widthMm: 300, heightMm: 200
    )
    var hEngine = LocalSeamWarpEngine(localHostId: "mac-local", displays: [topDisp, bottomDisp])
    _ = hEngine.processCursorMove(to: CGPoint(x: 1280, y: 1435), nowMs: 2000, softKvmState: .locked)
    let hWarp = hEngine.processCursorMove(to: CGPoint(x: 1280, y: 1442), nowMs: 2016, softKvmState: .locked)
    lswAssert(hWarp != nil, "Crossing horizontal intraHost seam should trigger warp")
    if let hWarp {
        lswAssert(hWarp.axis == .horizontal, "Expected horizontal seam axis")
        // top midpoint x=1280 -> 300mm -> bottom midpoint (300 - 150) / 300 = 0.5 -> 500 + 0.5*1500 = 1250
        lswAssertNear(hWarp.mappedPhysicalMm, 300.0, eps: 1e-4, "Expected horizontal mappedPhysicalMm == 300.0")
        lswAssertNear(Double(hWarp.warpedPoint.x), 1250.0, eps: 1e-4, "Expected horizontal warpedPoint.x == 1250.0")
    }
}

private func testAntiBounceCooldownAndHysteresis() {
    let config = LocalSeamWarpConfig(cooldownMs: 100, hysteresisDistancePx: 12.0, entryInsetPx: 1.0)
    var engine = LocalSeamWarpEngine(
        localHostId: "mac-local",
        displays: makeTestDisplaysTwoSideBySide(),
        config: config
    )

    // 初始在左屏，向右跨入右屏 -> 触发第 1 次重映射
    _ = engine.processCursorMove(to: CGPoint(x: 2550, y: 720), nowMs: 1000, softKvmState: .locked)
    let firstWarp = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 1010, softKvmState: .locked)
    lswAssert(firstWarp != nil, "Initial crossing must warp")
    let warpedY = Double(firstWarp?.warpedPoint.y ?? 691.0)

    // 高频边界抖动模拟：在接缝左右 2px 范围内疯狂来回跨越 20 次（覆盖冷却窗内 1015..1105ms 及冷却窗外 1120..1400ms）
    var jitterWarpCount = 0
    for step in 0..<20 {
        let ts = Int64(1015 + step * 20)
        let x: Double = (step % 2 == 0) ? 2558.0 : 2562.0
        if engine.processCursorMove(to: CGPoint(x: x, y: warpedY), nowMs: ts, softKvmState: .locked) != nil {
            jitterWarpCount += 1
        }
    }
    lswAssert(jitterWarpCount == 0, "High-frequency boundary jitter must produce 0 bounces (got \(jitterWarpCount))")

    // 指针真正向右屏深入 20px（>= 12px 滞回阈值）后，再在冷却窗外正常向左跨回左屏 -> 允许反方向重映射
    let deepMove = engine.processCursorMove(to: CGPoint(x: 2585, y: warpedY), nowMs: 1500, softKvmState: .locked)
    lswAssert(deepMove == nil, "Moving inside destination display should not warp")
    lswAssert(engine.activeLatch?.hasClearedHysteresis == true, "Moving >= hysteresisDistancePx into target must clear hysteresis")

    let reverseWarp = engine.processCursorMove(to: CGPoint(x: 2556, y: warpedY), nowMs: 1520, softKvmState: .locked)
    lswAssert(reverseWarp != nil, "Deliberate return crossing after clearing hysteresis & cooldown must warp")
    if let reverseWarp {
        lswAssert(reverseWarp.sourceDisplayKey == "disp-14" && reverseWarp.targetDisplayKey == "disp-27", "Expected disp-14 -> disp-27")
        lswAssertNear(Double(reverseWarp.warpedPoint.y), 720.0, eps: 1e-3, "Reverse warp should map back to ~720.0 on left display")
    }
}

private func testSoftKvmAbsoluteSuppression() {
    // 1. 状态映射验证（Toggle 常驻 ArmedLocal 不再静音本机双屏接缝，仅 CrossedToPeer / ControlledByPeer 让位）
    lswAssert(!LocalSeamWarpEngine.isSuppressed(by: .armedLocal), "armedLocal must NOT suppress local seam warp in Toggle mode")
    lswAssert(LocalSeamWarpEngine.isSuppressed(by: .crossedToPeer(sessionId: 99)), "crossedToPeer must suppress local seam warp")
    lswAssert(LocalSeamWarpEngine.isSuppressed(by: .controlledByPeer(sessionId: 99)), "controlledByPeer must suppress local seam warp")
    lswAssert(!LocalSeamWarpEngine.isSuppressed(by: .locked), "locked must NOT suppress local seam warp")
    lswAssert(!LocalSeamWarpEngine.isSuppressed(by: .blockedNoPeerDisplay), "blockedNoPeerDisplay must NOT suppress local seam warp")

    // 2. ArmedLocal 正常重映射本机双屏接缝；CrossedToPeer / isSuppressedBySoftKvm=true 100% 静音让位并清空追踪基准
    var engine = LocalSeamWarpEngine(localHostId: "mac-local", displays: makeTestDisplaysTwoSideBySide())
    _ = engine.processCursorMove(to: CGPoint(x: 2550, y: 720), nowMs: 3000, softKvmState: .locked)

    let armedResult = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 3010, softKvmState: .armedLocal)
    lswAssert(armedResult != nil, "ArmedLocal must allow local intra-host seam warp")

    let crossedResult = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 3020, softKvmState: .crossedToPeer(sessionId: 7))
    lswAssert(crossedResult == nil, "CrossedToPeer must return nil")

    let boolSuppressedResult = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 3030, isSuppressedBySoftKvm: true)
    lswAssert(boolSuppressedResult == nil, "isSuppressedBySoftKvm=true must return nil")

    // 3. Soft KVM 回到 locked 后，首帧重新锚定不误跳，随后正常跨越接缝重映射（离开滞回带且超过冷却期）
    let firstAfterResume = engine.processCursorMove(to: CGPoint(x: 2540, y: 720), nowMs: 3240, softKvmState: .locked)
    lswAssert(firstAfterResume == nil, "First move after Soft KVM suppression must re-anchor cleanly without stale teleport")
    let resumed = engine.processCursorMove(to: CGPoint(x: 2562, y: 720), nowMs: 3250, softKvmState: .locked)
    lswAssert(resumed != nil, "After re-anchoring in locked state, local seam warp should resume cleanly")
}

private func testSanitizedDiagnosticReportBuilder() {
    let context = DiagnosticSanitizationContext(
        hostName: "Zhang-Studio.local",
        userName: "zhangsan",
        fullUserName: "Zhang San",
        knownSerialNumbers: ["CN0ABC987654", "DEADBEEF01"],
        rawAudioDeviceNames: ["Zhang's AirPods Pro"]
    )

    // 音频设备分类严格脱敏，绝不保留个人名称
    let audioCategory = DiagnosticAudioOutputCategory.classify(
        transportHint: "Bluetooth",
        rawDeviceName: "Zhang's AirPods Pro"
    )
    lswAssert(audioCategory == .bluetooth, "Bluetooth AirPods should classify as .bluetooth")
    lswAssert(
        DiagnosticAudioOutputCategory.classify(transportHint: "DisplayPort", rawDeviceName: "DELL U2723QE") == .hdmiDp,
        "DisplayPort audio should classify as .hdmiDp"
    )
    lswAssert(
        DiagnosticAudioOutputCategory.classify(transportHint: "Built-in", rawDeviceName: "MacBook Pro Speakers") == .builtIn,
        "Built-in speakers should classify as .builtIn"
    )

    // 故意在自由文本中注入所有红线隐私字段（含 IPv4-mapped IPv6、Serial Number: XXX、尾句点 IPv4），验证全部被剥离/掩码
    let dirtyNote = "probe via 192.168.1.42:5555 & 10.0.0.8. & ::ffff:192.168.1.5 & fe80::1a2b:3c4d:5e6f:7890%en0 host=Zhang-Studio.local user=zhangsan Serial Number: C02XK1ABCD12 serial=CN0ABC987654 edid=61A9:27B3:DEADBEEF path=/Users/zhangsan/Library/Logs/midisplay.log win=C:\\Users\\zhangsan\\AppData\\log.txt audio=Zhang's AirPods Pro"
    let sanitizedNote = DiagnosticReportBuilder.sanitize(dirtyNote, context: context)
    lswAssert(!sanitizedNote.contains("168.1.5"), "IPv4-mapped IPv6 must not leak trailing IPv4 octets")
    lswAssert(!sanitizedNote.contains("10.0.0.8"), "Trailing-period IPv4 must be redacted")
    lswAssert(!sanitizedNote.contains("C02XK1ABCD12"), "Serial Number: XXX must be redacted")

    let input = DiagnosticReportInput(
        appVersion: "1.4.0",
        osPlatform: "macOS",
        osVersion: "macOS 15.4 (arm64)",
        displays: [
            DiagnosticDisplayReportEntry(
                edidVendorCode: "DEL",
                modelName: "U2723QE S/N:CN0ABC987654",
                resolutionWidth: 3840,
                resolutionHeight: 2160,
                physicalWidthMm: 597,
                physicalHeightMm: 336,
                controlTier: .tier2,
                supportedVcpCodes: [0x10, 0x12, 0x60, 0x62, 0x8D],
                hdrState: .hdrActive,
                capabilitiesNote: dirtyNote
            ),
            DiagnosticDisplayReportEntry(
                edidVendorCode: "XMI27B3",
                modelName: "Redmi G Pro 27U",
                resolutionWidth: 3840,
                resolutionHeight: 2160,
                physicalWidthMm: 597,
                physicalHeightMm: 336,
                controlTier: .tier1,
                supportedVcpCodes: [0x10, 0x60, 0x62],
                hdrState: .edrActive
            ),
            DiagnosticDisplayReportEntry(
                edidVendorCode: "GSM",
                modelName: "27GP950",
                resolutionWidth: 3840,
                resolutionHeight: 2160,
                physicalWidthMm: 597,
                physicalHeightMm: 336,
                controlTier: .tier3,
                supportedVcpCodes: [],
                hdrState: .sdr
            ),
        ],
        defaultAudioOutputCategory: audioCategory,
        audioRoutingPolicy: "FollowActiveDisplay (fallback from Zhang's AirPods Pro)",
        localSeamWarpEnabled: true,
        localSeamWarpRecommended: true
    )

    let report = DiagnosticReportBuilder.buildReport(from: input, context: context)
    let md = report.markdown

    // 1. 完整性校验：必须包含所有非敏感兼容信息
    lswAssert(md.contains("1.4.0"), "Report must contain App version")
    lswAssert(md.contains("macOS 15.4 (arm64)"), "Report must contain OS platform/version")
    lswAssert(md.contains("`DEL`"), "Report must contain EDID vendor code DEL")
    lswAssert(md.contains("`XMI`"), "Report must normalize XMI27B3 to 3-letter EDID code XMI")
    lswAssert(md.contains("`GSM`"), "Report must contain EDID vendor code GSM")
    lswAssert(md.contains("U2723QE"), "Report must contain display model name")
    lswAssert(md.contains("3840x2160"), "Report must contain resolution")
    lswAssert(md.contains("597x336 mm"), "Report must contain physical size in mm")
    lswAssert(md.contains("Tier 1"), "Report must contain Tier 1")
    lswAssert(md.contains("Tier 2"), "Report must contain Tier 2")
    lswAssert(md.contains("Tier 3"), "Report must contain Tier 3")
    lswAssert(md.contains("0x10, 0x12, 0x60, 0x62, 0x8D"), "Report must contain MCCS VCP list")
    lswAssert(md.contains("HDR Active"), "Report must contain HDR state")
    lswAssert(md.contains("EDR Active"), "Report must contain EDR state")
    lswAssert(md.contains("`Bluetooth`"), "Report must contain sanitized audio category")
    lswAssert(md.contains("FollowActiveDisplay"), "Report must contain audio routing policy")
    lswAssert(md.contains("`Enabled`"), "Report must contain local seam warp enabled status")

    // 2. 隐私红线零泄露校验（IP / 主机名 / 用户名 / 序列号 / 文件路径 / 个人蓝牙名）
    let forbiddenSubstrings = [
        "192.168.1.42",
        "10.0.0.8",
        "fe80::1a2b",
        "Zhang-Studio",
        "zhangsan",
        "Zhang San",
        "CN0ABC987654",
        "DEADBEEF",
        "/Users/",
        "C:\\Users\\",
        "midisplay.log",
        "Zhang's AirPods",
        "AirPods Pro",
    ]
    for secret in forbiddenSubstrings {
        lswAssert(
            !md.localizedCaseInsensitiveContains(secret),
            "Sanitized diagnostic report MUST NOT leak sensitive token '\(secret)'"
        )
    }

    // 3. 合法非敏感字符串不被误伤（Windows 10.0.26100.1742、HDMI/DP、DDC/CI、HDR/EDR）
    let safeText = "Windows 11 24H2 (10.0.26100.1742) HDMI/DP DDC/CI HDR/EDR"
    let sanitizedSafe = DiagnosticReportBuilder.sanitize(safeText, context: context)
    lswAssert(sanitizedSafe == safeText, "Legitimate version/protocol strings must not be corrupted: \(sanitizedSafe)")

    // 4. 中文个人蓝牙设备名与方括号 IPv6 也必须脱敏
    let extraDirty = "link=[fe80::1]:19527 ipv6=2001:db8::42 dev=张三的 AirPods Max path=~/Documents/a.txt"
    let extraClean = DiagnosticReportBuilder.sanitize(extraDirty, context: context)
    lswAssert(!extraClean.contains("fe80::1"), "Bracketed IPv6 must be redacted")
    lswAssert(!extraClean.contains("2001:db8::42"), "Global IPv6 must be redacted")
    lswAssert(!extraClean.contains("张三"), "Chinese personal audio name must be redacted")
    lswAssert(!extraClean.contains("~/Documents"), "Home tilde path must be redacted")
}

func runLocalSeamWarpAndDiagTests() {
    localSeamDiagPassed = 0
    localSeamDiagFailed = 0
    print("=== LocalSeamWarpEngine & DiagnosticReportBuilder Tests ===")
    testHeterogeneousPpiRecommendation()
    testPhysicalMmLinearMappingPrecisionAndClamp()
    testAntiBounceCooldownAndHysteresis()
    testSoftKvmAbsoluteSuppression()
    testSanitizedDiagnosticReportBuilder()
    print("  LocalSeamWarpAndDiagTests: \(localSeamDiagPassed) passed, \(localSeamDiagFailed) failed")
    if localSeamDiagFailed > 0 {
        exit(1)
    }
}
