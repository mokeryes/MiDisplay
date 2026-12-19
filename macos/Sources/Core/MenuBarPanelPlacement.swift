import CoreGraphics
import Foundation

/// 菜单栏面板各可选功能模块的可见性解析（纯函数，便于单元测试）
struct MenuBarPanelVisibility: Equatable {
    let showPictureControls: Bool
    let showDisplayPowerSection: Bool
    let showTopologyInDisplayPowerCard: Bool
    let showStandaloneTopologyCard: Bool
    let showAudioMixer: Bool

    init(
        showPictureControls: Bool,
        showDisplayPowerSection: Bool,
        showTopologyInDisplayPowerCard: Bool,
        showStandaloneTopologyCard: Bool,
        showAudioMixer: Bool = true
    ) {
        self.showPictureControls = showPictureControls
        self.showDisplayPowerSection = showDisplayPowerSection
        self.showTopologyInDisplayPowerCard = showTopologyInDisplayPowerCard
        self.showStandaloneTopologyCard = showStandaloneTopologyCard
        self.showAudioMixer = showAudioMixer
    }

    static func resolve(
        showPictureControlsPref: Bool,
        showDisplayPowerPref: Bool,
        showTopologyRebuildPref: Bool,
        hasSystemDisplays: Bool,
        supportsTopologyRebuild: Bool,
        isTopologyRebuildBusy: Bool,
        showAudioMixerPref: Bool = true
    ) -> MenuBarPanelVisibility {
        // 屏幕开关：完全尊重用户的显隐开关；即便曾通过本应用软关闭屏幕，也有退出自动恢复与拔线防全黑自愈兜底，不再锁死面板模块
        let showDisplayPower = hasSystemDisplays && showDisplayPowerPref
        // 显示拓扑：需配置至少 2 台显示器；重建进行中时强制展示进度反馈
        let showTopology = supportsTopologyRebuild && (showTopologyRebuildPref || isTopologyRebuildBusy)

        return MenuBarPanelVisibility(
            showPictureControls: showPictureControlsPref,
            showDisplayPowerSection: showDisplayPower,
            showTopologyInDisplayPowerCard: showDisplayPower && showTopology,
            showStandaloneTopologyCard: !showDisplayPower && showTopology,
            showAudioMixer: showAudioMixerPref
        )
    }
}

/// 菜单栏弹窗贴顶锚定几何计算（纯函数，消除 SwiftUI MenuBarExtra 顶部留白漂移）
enum MenuBarPanelPlacement {
    /// 面板内容的最小「可信」自然高度：真实 PanelContent（页眉 + 至少一张卡片 + 页脚）远高于此值；
    /// 低于该值的测量结果几乎必然来自未挂载 / 未布局的离屏视图（曾导致首次弹出只剩 ~160 pt 切片）。
    static let minimumTrustedContentHeight: CGFloat = 240

    /// 测量不可信且无历史缓存时的安全兜底高度，随后由真实布局上报的高度立即校正。
    static let fallbackContentHeight: CGFloat = 520

    /// 右键模块弹窗（268 pt 宽）的最小可信自然高度 / 安全兜底高度（真实内容约 270–290 pt）。
    static let contextMinimumTrustedContentHeight: CGFloat = 180
    static let contextFallbackContentHeight: CGFloat = 290

    /// 面板可用最大高度：顶边贴状态栏按钮底边下 `topGap`，底边保留 `bottomMargin` 屏幕安全边距。
    static func maxPanelHeight(
        anchorRect: CGRect,
        visibleFrame: CGRect,
        topGap: CGFloat = 4,
        bottomMargin: CGFloat = 8,
        minimum: CGFloat = 240
    ) -> CGFloat {
        max(minimum, floor((anchorRect.minY - topGap) - (visibleFrame.minY + bottomMargin)))
    }

    /// 解析首次弹出时应使用的内容高度（纯函数，保证绝不以被裁切的短高度打开）：
    /// 1. 离屏测量可信（≥ `minimumTrustedContentHeight` 且为有限值）→ 采用；
    /// 2. 否则采用上一次真实布局上报的缓存高度（若可信）；
    /// 3. 否则采用安全兜底高度；结果始终不超过 `maxHeight`。
    static func resolvedContentHeight(
        measured: CGFloat,
        cached: CGFloat?,
        maxHeight: CGFloat,
        minimumTrusted: CGFloat = minimumTrustedContentHeight,
        fallback: CGFloat = fallbackContentHeight
    ) -> CGFloat {
        let candidates: [CGFloat?] = [measured, cached]
        for candidate in candidates {
            if let value = candidate,
               value.isFinite,
               value >= minimumTrusted {
                return min(ceil(value), maxHeight)
            }
        }
        return min(fallback, maxHeight)
    }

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
