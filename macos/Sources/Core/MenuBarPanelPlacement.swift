import CoreGraphics
import Foundation

/// 菜单栏面板各可选功能模块的可见性解析（纯函数，便于单元测试）
struct MenuBarPanelVisibility: Equatable {
    let showPictureControls: Bool
    let showDisplayPowerSection: Bool
    let showTopologyInDisplayPowerCard: Bool
    let showStandaloneTopologyCard: Bool

    static func resolve(
        showPictureControlsPref: Bool,
        showDisplayPowerPref: Bool,
        showTopologyRebuildPref: Bool,
        hasSystemDisplays: Bool,
        hasDisabledSystemDisplay: Bool,
        supportsTopologyRebuild: Bool,
        isTopologyRebuildBusy: Bool
    ) -> MenuBarPanelVisibility {
        // 屏幕开关：用户开启时显示；即便用户关闭，若存在已被本应用软关闭的屏幕，仍兜底展示以便随时恢复
        let showDisplayPower = hasSystemDisplays && (showDisplayPowerPref || hasDisabledSystemDisplay)
        // 显示拓扑：需配置至少 2 台显示器；重建进行中时强制展示进度反馈
        let showTopology = supportsTopologyRebuild && (showTopologyRebuildPref || isTopologyRebuildBusy)

        return MenuBarPanelVisibility(
            showPictureControls: showPictureControlsPref,
            showDisplayPowerSection: showDisplayPower,
            showTopologyInDisplayPowerCard: showDisplayPower && showTopology,
            showStandaloneTopologyCard: !showDisplayPower && showTopology
        )
    }
}

/// 菜单栏弹窗贴顶锚定几何计算（纯函数，消除 SwiftUI MenuBarExtra 顶部留白漂移）
enum MenuBarPanelPlacement {
    /// 计算面板在全局屏幕坐标系（左下原点）下的精确 frame：
    /// - 顶部紧贴状态栏按钮底边（仅保留极小 `topGap`，默认 4pt）；
    /// - 水平以状态栏图标中线居中，并约束在屏幕 `visibleFrame` 左右安全边距内；
    /// - 高度超过可用屏幕高度时自动裁切，确保底边不越出屏幕可视区域。
    static func frame(
        anchorRect: CGRect,
        contentSize: CGSize,
        visibleFrame: CGRect,
        topGap: CGFloat = 4,
        horizontalMargin: CGFloat = 8,
        bottomMargin: CGFloat = 8
    ) -> CGRect {
        let width = max(1, ceil(contentSize.width))
        let topY = anchorRect.minY - topGap
        let maxHeight = max(120, floor(topY - (visibleFrame.minY + bottomMargin)))
        let height = min(max(1, ceil(contentSize.height)), maxHeight)

        let idealX = anchorRect.midX - width * 0.5
        let minX = visibleFrame.minX + horizontalMargin
        let maxX = max(minX, visibleFrame.maxX - width - horizontalMargin)
        let clampedX = min(max(idealX, minX), maxX)
        let originY = topY - height

        return CGRect(x: round(clampedX), y: round(originY), width: width, height: height)
    }

    /// 面板展开/收起模块引起高度变化时，保持顶边 `maxY` 固定不动、仅向下平滑伸缩。
    static func resizedFramePreservingTop(
        currentFrame: CGRect,
        contentSize: CGSize,
        visibleFrame: CGRect,
        bottomMargin: CGFloat = 8
    ) -> CGRect {
        let width = max(1, ceil(contentSize.width))
        let topY = currentFrame.maxY
        let maxHeight = max(120, floor(topY - (visibleFrame.minY + bottomMargin)))
        let height = min(max(1, ceil(contentSize.height)), maxHeight)
        return CGRect(x: currentFrame.minX, y: round(topY - height), width: width, height: height)
    }
}
