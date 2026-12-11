import CoreGraphics
import Foundation

private struct MenuBarPanelTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func mbpExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw MenuBarPanelTestFailure(description: message)
    }
}

private func mbpExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw MenuBarPanelTestFailure(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runMenuBarPanelTests() {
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

    print("MenuBarPanel (module toggles / visibility / placement):")

    check("Config：面板功能模块开关默认全开，写入与读回持久化一致") {
        let suite = "com.midisplay.test.panelModules.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }

        try mbpExpectEqual(Config.showPictureControlsInPanel(in: defaults), true)
        try mbpExpectEqual(Config.showDisplayPowerInPanel(in: defaults), true)
        try mbpExpectEqual(Config.showTopologyRebuildInPanel(in: defaults), true)

        Config.setShowPictureControlsInPanel(false, in: defaults)
        Config.setShowDisplayPowerInPanel(false, in: defaults)
        Config.setShowTopologyRebuildInPanel(false, in: defaults)

        try mbpExpectEqual(Config.showPictureControlsInPanel(in: defaults), false)
        try mbpExpectEqual(Config.showDisplayPowerInPanel(in: defaults), false)
        try mbpExpectEqual(Config.showTopologyRebuildInPanel(in: defaults), false)
    }

    check("MenuBarPanelVisibility：画质与控光、屏幕开关、显示拓扑可独立开关且支持独立拓扑卡片") {
        // 1. 双屏全开：显示拓扑内嵌在屏幕开关卡片底部
        let allOn = MenuBarPanelVisibility.resolve(
            showPictureControlsPref: true,
            showDisplayPowerPref: true,
            showTopologyRebuildPref: true,
            hasSystemDisplays: true,
            hasDisabledSystemDisplay: false,
            supportsTopologyRebuild: true,
            isTopologyRebuildBusy: false
        )
        try mbpExpectEqual(allOn, MenuBarPanelVisibility(
            showPictureControls: true,
            showDisplayPowerSection: true,
            showTopologyInDisplayPowerCard: true,
            showStandaloneTopologyCard: false
        ))

        // 2. 关屏幕开关 + 开显示拓扑：自动切换为独立显示拓扑卡片
        let topologyOnly = MenuBarPanelVisibility.resolve(
            showPictureControlsPref: false,
            showDisplayPowerPref: false,
            showTopologyRebuildPref: true,
            hasSystemDisplays: true,
            hasDisabledSystemDisplay: false,
            supportsTopologyRebuild: true,
            isTopologyRebuildBusy: false
        )
        try mbpExpectEqual(topologyOnly, MenuBarPanelVisibility(
            showPictureControls: false,
            showDisplayPowerSection: false,
            showTopologyInDisplayPowerCard: false,
            showStandaloneTopologyCard: true
        ))

        // 3. 开屏幕开关 + 关显示拓扑：只显示屏幕开关，不显示拓扑页脚
        let powerOnly = MenuBarPanelVisibility.resolve(
            showPictureControlsPref: true,
            showDisplayPowerPref: true,
            showTopologyRebuildPref: false,
            hasSystemDisplays: true,
            hasDisabledSystemDisplay: false,
            supportsTopologyRebuild: true,
            isTopologyRebuildBusy: false
        )
        try mbpExpectEqual(powerOnly, MenuBarPanelVisibility(
            showPictureControls: true,
            showDisplayPowerSection: true,
            showTopologyInDisplayPowerCard: false,
            showStandaloneTopologyCard: false
        ))

        // 4. 安全兜底：即便隐藏了屏幕开关，若存在已软关闭的屏幕仍兜底展示；若拓扑正在重建中仍展示进度
        let safetyFallback = MenuBarPanelVisibility.resolve(
            showPictureControlsPref: false,
            showDisplayPowerPref: false,
            showTopologyRebuildPref: false,
            hasSystemDisplays: true,
            hasDisabledSystemDisplay: true,
            supportsTopologyRebuild: true,
            isTopologyRebuildBusy: true
        )
        try mbpExpectEqual(safetyFallback, MenuBarPanelVisibility(
            showPictureControls: false,
            showDisplayPowerSection: true,
            showTopologyInDisplayPowerCard: true,
            showStandaloneTopologyCard: false
        ))

        // 5. 单显示器主机关闭屏幕开关后：屏幕开关与拓扑均完全隐藏
        let singleMonitorClean = MenuBarPanelVisibility.resolve(
            showPictureControlsPref: true,
            showDisplayPowerPref: false,
            showTopologyRebuildPref: true,
            hasSystemDisplays: true,
            hasDisabledSystemDisplay: false,
            supportsTopologyRebuild: false,
            isTopologyRebuildBusy: false
        )
        try mbpExpectEqual(singleMonitorClean, MenuBarPanelVisibility(
            showPictureControls: true,
            showDisplayPowerSection: false,
            showTopologyInDisplayPowerCard: false,
            showStandaloneTopologyCard: false
        ))
    }

    check("MenuBarPanelPlacement：紧贴顶栏底边定位，左右自动防裁切，改高度时顶边锁定不动") {
        let visible = CGRect(x: 0, y: 0, width: 1512, height: 945)

        // 1. 常规位置：顶边精确落在 anchor.minY - 4，水平以图标居中
        let midAnchor = CGRect(x: 1100, y: 945, width: 28, height: 37)
        let f1 = MenuBarPanelPlacement.frame(
            anchorRect: midAnchor,
            contentSize: CGSize(width: 376, height: 420),
            visibleFrame: visible,
            topGap: 4
        )
        try mbpExpectEqual(f1.maxY, 941, "顶边应紧贴顶栏下 4pt")
        try mbpExpectEqual(f1.minX, 926, "应以状态栏图标中线居中")
        try mbpExpectEqual(f1.width, 376)
        try mbpExpectEqual(f1.height, 420)

        // 2. 靠近屏幕最右侧：右边缘受 horizontalMargin = 8 约束，绝不裁切出屏
        let rightAnchor = CGRect(x: 1470, y: 945, width: 28, height: 37)
        let f2 = MenuBarPanelPlacement.frame(
            anchorRect: rightAnchor,
            contentSize: CGSize(width: 376, height: 420),
            visibleFrame: visible,
            topGap: 4
        )
        try mbpExpectEqual(f2.maxX, 1504, "右边缘应留 8pt 安全边距")
        try mbpExpectEqual(f2.maxY, 941, "顶边仍紧贴顶栏下 4pt")

        // 3. 动态展开/收起模块引起高度变化：顶边 maxY 保持完全不动，仅向下伸缩
        let expanded = MenuBarPanelPlacement.resizedFramePreservingTop(
            currentFrame: f1,
            contentSize: CGSize(width: 376, height: 560),
            visibleFrame: visible
        )
        try mbpExpectEqual(expanded.maxY, f1.maxY, "展开后面板顶边不得漂移")
        try mbpExpectEqual(expanded.minX, f1.minX)
        try mbpExpectEqual(expanded.height, 560)

        // 4. 超高内容不超过屏幕可视高度
        let tall = MenuBarPanelPlacement.frame(
            anchorRect: midAnchor,
            contentSize: CGSize(width: 376, height: 1400),
            visibleFrame: visible,
            topGap: 4
        )
        try mbpExpect(tall.minY >= visible.minY + 8, "底边不得越出屏幕可视区域")
        try mbpExpectEqual(tall.maxY, 941)
    }

    if failed > 0 {
        fputs("❌ MenuBarPanelTests: \(failed) 项失败（\(passed) 项通过）\n", stderr)
        exit(1)
    }
    print("  MenuBarPanelTests: 全部 \(passed) 项通过")
}
