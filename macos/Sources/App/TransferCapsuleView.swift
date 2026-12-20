import AppKit
import SwiftUI

// MARK: - Layer 1 · 屏幕右下角不抢焦点 Liquid Glass 堆叠悬浮传输胶囊（支持单行紧凑 / 2~3 行堆叠 / >3 项汇总栏 + 单任务暂停/继续/取消）

private final class TransferCapsulePanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@MainActor
final class TransferCapsuleModel: ObservableObject {
    @Published var snapshots: [TransferProgressSnapshot] = []
    @Published var flashPulse: Bool = false
    /// File-07 只读主题上下文：新 UI 激活时同步 P2 `UIThemeRenderContext`；旧 UI 保持 `nil`。
    @Published var themeContext: UIThemeRenderContext? = nil
}

/// 胶囊行内圆形微操按钮（带清晰 hover 反馈与 Tooltip）
private struct CapsuleCircleActionButton: View {
    let systemImage: String
    let helpText: String
    var iconSize: CGFloat = 9.5
    var accentForeground: Color? = nil
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isHovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            Image(systemName: systemImage)
                .font(.system(size: iconSize, weight: .semibold))
                .foregroundStyle(isHovering ? (accentForeground ?? p.ink) : (accentForeground ?? p.titanium))
                .frame(width: 22, height: 22)
                .background(
                    (isHovering ? p.tileHover : p.tile.opacity(0.82)),
                    in: Circle()
                )
                .overlay {
                    Circle()
                        .strokeBorder(p.hairline.opacity(isHovering ? 1.4 : 0.7), lineWidth: 0.5)
                }
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isHovering = hovering
            }
        }
        .help(helpText)
        .accessibilityLabel(helpText)
    }
}

/// 超过 3 项时的底部 24pt 汇总栏
private struct CapsuleOverflowFooter: View {
    let overflowCount: Int
    let onOpenPanel: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isHovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: onOpenPanel) {
            HStack(spacing: 6) {
                Text("+\(overflowCount) 项传输中，点击面板查看全部")
                    .font(.system(size: 10.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(isHovering ? p.ink : p.titanium)
                    .lineLimit(1)
                Spacer(minLength: 4)
                Image(systemName: "chevron.right")
                    .font(.system(size: 9, weight: .semibold))
                    .foregroundStyle(isHovering ? p.ink : p.titanium2)
            }
            .padding(.horizontal, 12)
            .frame(height: TransferCapsuleView.overflowFooterHeight)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(isHovering ? p.tileHover.opacity(0.55) : Color.clear)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isHovering = hovering
            }
        }
        .help("打开主面板查看全部传输任务")
    }
}

struct TransferCapsuleView: View {
    @ObservedObject var model: TransferCapsuleModel
    let onPause: (String) -> Void
    let onResume: (String) -> Void
    let onCancel: (String) -> Void
    let onDismiss: (String) -> Void
    let onReveal: (String) -> Void
    let onOpenPanel: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let capsuleWidth: CGFloat = 316
    static let fallbackCapsuleWidth: CGFloat = 336
    static let maxVisibleRows: Int = 3
    static let overflowFooterHeight: CGFloat = 24
    static let shadowInset: CGFloat = 14

    var body: some View {
        if let themeContext = model.themeContext {
            themedBody(context: themeContext)
                .environment(\.uiTheme, themeContext)
        } else {
            legacyBody
        }
    }

    private var legacyBody: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let visibleSnapshots = Array(model.snapshots.prefix(Self.maxVisibleRows))
        let overflowCount = max(0, model.snapshots.count - Self.maxVisibleRows)

        return Group {
            if !visibleSnapshots.isEmpty {
                let hasFallbackNotice = visibleSnapshots.contains { $0.isDropFallbackToDefault && $0.phase == .completed }
                let width = hasFallbackNotice ? Self.fallbackCapsuleWidth : Self.capsuleWidth
                let shape = RoundedRectangle(cornerRadius: 18, style: .continuous)

                FloatingHudSurface(cornerRadius: 18) {
                    VStack(alignment: .leading, spacing: 0) {
                        ForEach(Array(visibleSnapshots.enumerated()), id: \.element.transferId) { index, snap in
                            if index > 0 {
                                Rectangle()
                                    .fill(p.hairline)
                                    .frame(height: 1)
                                    .padding(.horizontal, 12)
                            }
                            capsuleRow(snap, p: p)
                                .padding(.horizontal, 12)
                                .padding(.vertical, 10)
                        }

                        if overflowCount > 0 {
                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 1)
                            CapsuleOverflowFooter(overflowCount: overflowCount, onOpenPanel: onOpenPanel)
                        }
                    }
                    .frame(width: width, alignment: .leading)
                    .clipShape(shape)
                }
                .overlay {
                    if model.flashPulse {
                        shape
                            .strokeBorder(p.jade.opacity(0.65), lineWidth: 1.5)
                            .allowsHitTesting(false)
                    } else if hasFallbackNotice && visibleSnapshots.count == 1 {
                        shape
                            .strokeBorder(p.amber.opacity(0.48), lineWidth: 1.0)
                            .allowsHitTesting(false)
                    }
                }
                .padding(Self.shadowInset)
            } else {
                Color.clear.frame(width: 1, height: 1)
            }
        }
    }

    // MARK: - File-07 P2 主题只读渲染（平面进度条，严禁凹凸阴影，点击查看全部路由至控制中心 .files）

    private func themedBody(context: UIThemeRenderContext) -> some View {
        let p = context.palette
        let visibleSnapshots = Array(model.snapshots.prefix(Self.maxVisibleRows))
        let overflowCount = max(0, model.snapshots.count - Self.maxVisibleRows)

        return Group {
            if !visibleSnapshots.isEmpty {
                let hasFallbackNotice = visibleSnapshots.contains { $0.isDropFallbackToDefault && $0.phase == .completed }
                let width = hasFallbackNotice ? Self.fallbackCapsuleWidth : Self.capsuleWidth
                let radius: CGFloat = min(18, p.radiusCard)
                let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)

                VStack(alignment: .leading, spacing: 0) {
                    ForEach(Array(visibleSnapshots.enumerated()), id: \.element.transferId) { index, snap in
                        if index > 0 {
                            Rectangle()
                                .fill(p.effectiveContourColor)
                                .frame(height: max(0.5, p.effectiveContourWidth))
                                .padding(.horizontal, 12)
                        }
                        themedCapsuleRow(snap, p: p)
                            .padding(.horizontal, 12)
                            .padding(.vertical, 10)
                    }

                    if overflowCount > 0 {
                        Rectangle()
                            .fill(p.effectiveContourColor)
                            .frame(height: max(0.5, p.effectiveContourWidth))
                        Button(action: onOpenPanel) {
                            HStack(spacing: 6) {
                                Text("+\(overflowCount) 项传输中 · 查看全部")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                                    .lineLimit(1)
                                Spacer(minLength: 4)
                                Image(systemName: "chevron.right")
                                    .font(.system(size: 9, weight: .semibold))
                                    .foregroundStyle(p.secondary)
                            }
                            .padding(.horizontal, 12)
                            .frame(height: Self.overflowFooterHeight)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                        .help("打开控制中心文件传输页查看全部任务")
                    }
                }
                .frame(width: width, alignment: .leading)
                .background {
                    shape.fill(p.surface)
                }
                .clipShape(shape)
                .overlay {
                    shape.strokeBorder(
                        model.flashPulse
                            ? p.positive.opacity(0.75)
                            : ((hasFallbackNotice && visibleSnapshots.count == 1) ? p.warning.opacity(0.60) : p.effectiveContourColor),
                        lineWidth: model.flashPulse ? 1.5 : max(0.85, p.effectiveContourWidth)
                    )
                    .allowsHitTesting(false)
                }
                .shadow(
                    color: (p.shadowsEnabled && !p.isHybridNeumorphism) ? p.shadow : .clear,
                    radius: (p.shadowsEnabled && !p.isHybridNeumorphism) ? 12 : 0,
                    x: 0,
                    y: (p.shadowsEnabled && !p.isHybridNeumorphism) ? 5 : 0
                )
                .padding(Self.shadowInset)
            } else {
                Color.clear.frame(width: 1, height: 1)
            }
        }
    }

    @ViewBuilder
    private func themedCapsuleRow(_ snap: TransferProgressSnapshot, p: UIThemePaletteBridge) -> some View {
        switch snap.phase {
        case .preparing, .active:
            themedActiveOrPausedRow(snap, isPaused: false, p: p)
        case .paused:
            themedActiveOrPausedRow(snap, isPaused: true, p: p)
        case .completed:
            themedCompletedRow(snap, p: p)
        case .failed(let message):
            themedErrorRow(snap, message: message, p: p)
        case .cancelled:
            EmptyView()
        }
    }

    private func themedActiveOrPausedRow(
        _ snap: TransferProgressSnapshot,
        isPaused: Bool,
        p: UIThemePaletteBridge
    ) -> some View {
        let isVerifying = (!isPaused
            && snap.phase == .active
            && snap.manifestFinal
            && snap.totalBytes > 0
            && snap.bytesDone >= snap.totalBytes)

        return VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .fill(p.tile)
                    .frame(width: 26, height: 26)
                    .overlay {
                        Image(systemName: snap.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(isPaused ? p.secondary : p.ink)
                    }

                VStack(alignment: .leading, spacing: 1.5) {
                    HStack(spacing: 6) {
                        Text(snap.displayTitleWithCount)
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        Spacer(minLength: 4)
                        if isVerifying {
                            Text("校验中")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold, forceTabular: true))
                                .foregroundStyle(p.warningText)
                        } else if snap.manifestFinal {
                            Text("\(snap.percentageInt)%")
                                .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 11.5, weightOverride: .bold, forceTabular: true))
                                .foregroundStyle(isPaused ? p.warningText : p.ink)
                        }
                    }

                    HStack(spacing: 5) {
                        if isVerifying {
                            Text("正在校验完整性并落盘…")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(p.warningText)
                                .lineLimit(1)
                        } else if isPaused {
                            Text("已暂停 · \(snap.sizeSummaryText)")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(p.warningText)
                                .lineLimit(1)
                        } else {
                            Text(snap.sizeSummaryText)
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(p.secondary)
                                .lineLimit(1)
                            if let speed = snap.speedText {
                                Text("· \(speed)")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                                    .lineLimit(1)
                            }
                            if let eta = snap.etaText {
                                Text("· \(eta)")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                                    .lineLimit(1)
                            }
                        }
                    }
                    .lineLimit(1)
                }

                HStack(spacing: 5) {
                    if !isVerifying {
                        themedCircleButton(
                            systemImage: isPaused ? "play.fill" : "pause.fill",
                            helpText: isPaused ? "继续传输" : "暂停传输",
                            p: p
                        ) {
                            if isPaused { onResume(snap.transferId) } else { onPause(snap.transferId) }
                        }
                    }
                    themedCircleButton(
                        systemImage: "xmark",
                        helpText: "取消传输",
                        p: p
                    ) {
                        onCancel(snap.transferId)
                    }
                }
            }

            // Strictly FLAT linear progress bar (Base-11 compliant: zero shadows, zero bevels, zero slider thumb)
            GeometryReader { geo in
                let barColor: Color = (isPaused || isVerifying) ? p.warning : p.positive
                let fraction = min(max(snap.fraction, 0), 1)
                let fillWidth = snap.manifestFinal
                    ? max(fraction > 0 ? 4 : 0, geo.size.width * CGFloat(fraction))
                    : max(24, geo.size.width * 0.28)
                ZStack(alignment: .leading) {
                    RoundedRectangle(cornerRadius: 2, style: .continuous)
                        .fill(p.tile)
                    RoundedRectangle(cornerRadius: 2, style: .continuous)
                        .fill(barColor)
                        .frame(width: fillWidth)
                }
            }
            .frame(height: 4)
        }
    }

    private func themedCompletedRow(_ snap: TransferProgressSnapshot, p: UIThemePaletteBridge) -> some View {
        let isFallback = snap.isDropFallbackToDefault
        let titleText = isFallback
            ? (snap.fallbackNoticeTitle ?? "未识别落点目录，已存至默认目录")
            : (snap.direction == .receiving ? "已完成接收" : "已完成发送")
        let detailText: String = {
            if isFallback {
                let pathLabel = snap.fallbackNoticePathSummary
                    ?? snap.destinationURL.map { ($0.path as NSString).abbreviatingWithTildeInPath }
                    ?? ""
                return pathLabel.isEmpty
                    ? "\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))"
                    : "\(pathLabel) · \(snap.title)"
            }
            return "\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))"
        }()

        return VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 9) {
                Circle()
                    .fill(isFallback ? p.warningWash : p.positiveWash)
                    .frame(width: 26, height: 26)
                    .overlay {
                        Image(systemName: isFallback ? "folder.badge.questionmark" : "checkmark")
                            .font(.system(size: 11.5, weight: .bold))
                            .foregroundStyle(isFallback ? p.warningText : p.positive)
                    }

                VStack(alignment: .leading, spacing: 1.5) {
                    Text(titleText)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(isFallback ? 2 : 1)
                    Text(detailText)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                        .foregroundStyle(p.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)
                }

                Spacer(minLength: 4)

                if !isFallback, snap.direction == .receiving && (!snap.finalizedURLs.isEmpty || snap.destinationURL != nil) {
                    UIBaseActionButton(
                        title: "在访达中显示",
                        variant: .outlined,
                        compact: true
                    ) {
                        onReveal(snap.transferId)
                    }
                }

                themedCircleButton(systemImage: "xmark", helpText: "关闭提示", p: p) {
                    onDismiss(snap.transferId)
                }
            }

            if isFallback, snap.direction == .receiving && (!snap.finalizedURLs.isEmpty || snap.destinationURL != nil) {
                HStack(spacing: 8) {
                    Text(TransferProgressSnapshot.formatByteCount(snap.totalBytes))
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium, forceTabular: true))
                        .foregroundStyle(p.secondary)
                    Spacer(minLength: 4)
                    UIBaseActionButton(
                        title: "在访达中显示",
                        variant: .outlined,
                        compact: true
                    ) {
                        onReveal(snap.transferId)
                    }
                }
            }
        }
    }

    private func themedErrorRow(_ snap: TransferProgressSnapshot, message: String, p: UIThemePaletteBridge) -> some View {
        HStack(alignment: .center, spacing: 9) {
            Circle()
                .fill(p.errorWash)
                .frame(width: 26, height: 26)
                .overlay {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(p.error)
                }

            VStack(alignment: .leading, spacing: 1.5) {
                Text(snap.title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)
                Text(message)
                    .font(p.captionFont)
                    .foregroundStyle(p.errorText)
                    .lineLimit(2)
            }

            Spacer(minLength: 4)

            themedCircleButton(systemImage: "xmark", helpText: "关闭提示", p: p) {
                onDismiss(snap.transferId)
            }
        }
    }

    private func themedCircleButton(
        systemImage: String,
        helpText: String,
        p: UIThemePaletteBridge,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            Image(systemName: systemImage)
                .font(.system(size: 9.5, weight: .semibold))
                .foregroundStyle(p.ink)
                .frame(width: 22, height: 22)
                .background(p.tile, in: Circle())
                .overlay {
                    Circle().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                }
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .help(helpText)
        .accessibilityLabel(helpText)
    }

    @ViewBuilder
    private func capsuleRow(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        switch snap.phase {
        case .preparing, .active:
            activeRow(snap, p: p)
        case .paused:
            pausedRow(snap, p: p)
        case .completed:
            completedRow(snap, p: p)
        case .failed(let message):
            errorRow(snap, message: message, p: p)
        case .cancelled:
            EmptyView()
        }
    }

    private func activeRow(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                ZStack {
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(p.tile)
                        .frame(width: 26, height: 26)
                    Image(systemName: snap.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.ink)
                }

                VStack(alignment: .leading, spacing: 1.5) {
                    HStack(spacing: 6) {
                        Text(snap.displayTitleWithCount)
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        Spacer(minLength: 4)
                        if snap.manifestFinal {
                            Text("\(snap.percentageInt)%")
                                .font(.system(size: 11.5, weight: .bold).monospacedDigit())
                                .foregroundStyle(p.ink)
                        }
                    }

                    HStack(spacing: 5) {
                        Text(snap.sizeSummaryText)
                            .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                        if let speed = snap.speedText {
                            Text("· \(speed)")
                                .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                        if let eta = snap.etaText {
                            Text("· \(eta)")
                                .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                    }
                    .lineLimit(1)
                }

                HStack(spacing: 5) {
                    CapsuleCircleActionButton(
                        systemImage: "pause.fill",
                        helpText: "暂停传输",
                        iconSize: 9
                    ) {
                        onPause(snap.transferId)
                    }
                    CapsuleCircleActionButton(
                        systemImage: "xmark",
                        helpText: "取消传输",
                        iconSize: 9.5
                    ) {
                        onCancel(snap.transferId)
                    }
                }
            }

            // 单色极简进度轨道 + 翡翠绿进度填充
            GeometryReader { geo in
                let width = max(4, geo.size.width * CGFloat(snap.fraction))
                ZStack(alignment: .leading) {
                    Capsule()
                        .fill(p.tile)
                    Capsule()
                        .fill(p.jade)
                        .frame(width: snap.manifestFinal ? width : max(24, width))
                }
            }
            .frame(height: 3.5)
        }
    }

    private func pausedRow(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                ZStack {
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(p.tile)
                        .frame(width: 26, height: 26)
                    Image(systemName: snap.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.titanium)
                }

                VStack(alignment: .leading, spacing: 1.5) {
                    HStack(spacing: 6) {
                        Text(snap.displayTitleWithCount)
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        Spacer(minLength: 4)
                        if snap.manifestFinal {
                            Text("\(snap.percentageInt)%")
                                .font(.system(size: 11.5, weight: .bold).monospacedDigit())
                                .foregroundStyle(p.titanium)
                        }
                    }

                    Text("已暂停 · \(snap.sizeSummaryText)")
                        .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }

                HStack(spacing: 5) {
                    CapsuleCircleActionButton(
                        systemImage: "play.fill",
                        helpText: "继续传输",
                        iconSize: 9,
                        accentForeground: p.ink
                    ) {
                        onResume(snap.transferId)
                    }
                    CapsuleCircleActionButton(
                        systemImage: "xmark",
                        helpText: "取消传输",
                        iconSize: 9.5
                    ) {
                        onCancel(snap.transferId)
                    }
                }
            }

            // 已暂停态：静默钛灰进度条
            GeometryReader { geo in
                let width = max(4, geo.size.width * CGFloat(snap.fraction))
                ZStack(alignment: .leading) {
                    Capsule()
                        .fill(p.tile)
                    Capsule()
                        .fill(p.titanium.opacity(0.65))
                        .frame(width: snap.manifestFinal ? width : max(24, width))
                }
            }
            .frame(height: 3.5)
        }
    }

    @ViewBuilder
    private func completedRow(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        if snap.isDropFallbackToDefault {
            fallbackCompletedRow(snap, p: p)
        } else {
            HStack(alignment: .center, spacing: 9) {
                ZStack {
                    Circle()
                        .fill(p.jadeWash)
                        .frame(width: 26, height: 26)
                    Image(systemName: "checkmark")
                        .font(.system(size: 11.5, weight: .bold))
                        .foregroundStyle(p.jade)
                }

                VStack(alignment: .leading, spacing: 1.5) {
                    Text(snap.direction == .receiving ? "已完成接收" : "已完成发送")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                    Text("\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))")
                        .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                        .truncationMode(.middle)
                }

                Spacer(minLength: 4)

                if snap.direction == .receiving && (!snap.finalizedURLs.isEmpty || snap.destinationURL != nil) {
                    Button("在访达中显示") {
                        onReveal(snap.transferId)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                    .font(.system(size: 11, weight: .semibold))
                }

                CapsuleCircleActionButton(
                    systemImage: "xmark",
                    helpText: "关闭提示",
                    iconSize: 9.5
                ) {
                    onDismiss(snap.transferId)
                }
            }
        }
    }

    private func fallbackCompletedRow(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        let noticeTitle = snap.fallbackNoticeTitle ?? "未识别落点目录，已存至默认目录"
        let pathLabel = snap.fallbackNoticePathSummary
            ?? snap.destinationURL.map { ($0.path as NSString).abbreviatingWithTildeInPath }
            ?? ""
        let detailLine: String
        if pathLabel.isEmpty {
            detailLine = "\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))"
        } else {
            detailLine = "\(pathLabel) · \(snap.title)"
        }

        return VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .top, spacing: 9) {
                ZStack {
                    Circle()
                        .fill(p.amberWash)
                        .frame(width: 26, height: 26)
                    Image(systemName: "folder.badge.questionmark")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(p.amberText)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(noticeTitle)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(2)
                        .fixedSize(horizontal: false, vertical: true)
                    Text(detailLine)
                        .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                        .truncationMode(.middle)
                }

                Spacer(minLength: 4)

                CapsuleCircleActionButton(
                    systemImage: "xmark",
                    helpText: "关闭提示",
                    iconSize: 9.5
                ) {
                    onDismiss(snap.transferId)
                }
            }

            if snap.direction == .receiving && (!snap.finalizedURLs.isEmpty || snap.destinationURL != nil) {
                HStack(spacing: 8) {
                    Text(TransferProgressSnapshot.formatByteCount(snap.totalBytes))
                        .font(.system(size: 10.5, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium2)
                    Spacer(minLength: 4)
                    Button("在访达中显示") {
                        onReveal(snap.transferId)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                    .font(.system(size: 11, weight: .semibold))
                }
            }
        }
    }

    private func errorRow(_ snap: TransferProgressSnapshot, message: String, p: DS.Palette) -> some View {
        HStack(alignment: .center, spacing: 9) {
            ZStack {
                Circle()
                    .fill(p.emberWash)
                    .frame(width: 26, height: 26)
                Image(systemName: "exclamationmark.triangle.fill")
                    .font(.system(size: 11.5, weight: .semibold))
                    .foregroundStyle(p.ember)
            }

            VStack(alignment: .leading, spacing: 1.5) {
                Text(snap.title)
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)
                Text(message)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(p.emberText)
                    .lineLimit(2)
            }

            Spacer(minLength: 4)

            CapsuleCircleActionButton(
                systemImage: "xmark",
                helpText: "关闭提示",
                iconSize: 9.5
            ) {
                onDismiss(snap.transferId)
            }
        }
    }
}

@MainActor
final class TransferCapsuleController {
    private final class WeakControllerBox {
        weak var value: TransferCapsuleController?
        init(_ value: TransferCapsuleController) { self.value = value }
    }

    /// 供 `UITransitionAdapter` 同步全局只读主题上下文与 `.files` 路由/守卫覆盖，自动同步至所有在役胶囊实例。
    static let shared = TransferCapsuleController(isSharedProxy: true)
    private static var liveInstances: [WeakControllerBox] = []
    private static var sharedActiveThemeContextStorage: UIThemeRenderContext? = nil
    private static var sharedOnOpenFilesPageOverrideStorage: (() -> Bool)? = nil
    private static var sharedOnTransferActionOverrideStorage: ((UIP4LinkKvmTransfer.TransferActionGuard.ActionKind, String) -> Bool)? = nil

    private let isSharedProxy: Bool
    private let model = TransferCapsuleModel()
    private var panel: TransferCapsulePanel?
    private var hostingView: NSHostingView<TransferCapsuleView>?
    private var flashResetWorkItem: DispatchWorkItem?
    private var hideGeneration: UInt64 = 0

    var activeThemeContext: UIThemeRenderContext? = nil {
        didSet {
            model.themeContext = activeThemeContext
            if isSharedProxy {
                Self.sharedActiveThemeContextStorage = activeThemeContext
                Self.liveInstances.removeAll { $0.value == nil }
                for box in Self.liveInstances {
                    box.value?.activeThemeContext = activeThemeContext
                }
            } else {
                syncPanelAppearanceForTheme()
            }
        }
    }

    var onOpenFilesPageOverride: (() -> Bool)? = nil {
        didSet {
            if isSharedProxy {
                Self.sharedOnOpenFilesPageOverrideStorage = onOpenFilesPageOverride
                Self.liveInstances.removeAll { $0.value == nil }
                for box in Self.liveInstances {
                    box.value?.onOpenFilesPageOverride = onOpenFilesPageOverride
                }
            }
        }
    }

    /// 新 UI 传输守卫接管回调：返回 `true` 表示已由 `TransferActionGuard` 处理或拦截，绝不再回落旧直调。
    var onTransferActionOverride: ((UIP4LinkKvmTransfer.TransferActionGuard.ActionKind, String) -> Bool)? = nil {
        didSet {
            if isSharedProxy {
                Self.sharedOnTransferActionOverrideStorage = onTransferActionOverride
                Self.liveInstances.removeAll { $0.value == nil }
                for box in Self.liveInstances {
                    box.value?.onTransferActionOverride = onTransferActionOverride
                }
            }
        }
    }

    var onPause: ((String) -> Void)?
    var onResume: ((String) -> Void)?
    var onCancel: ((String) -> Void)?
    var onDismiss: ((String) -> Void)?
    var onReveal: ((String) -> Void)?
    var onOpenPanel: (() -> Void)?

    convenience init() {
        self.init(isSharedProxy: false)
    }

    private init(isSharedProxy: Bool) {
        self.isSharedProxy = isSharedProxy
        if !isSharedProxy {
            self.activeThemeContext = Self.sharedActiveThemeContextStorage
            self.onOpenFilesPageOverride = Self.sharedOnOpenFilesPageOverrideStorage
            self.onTransferActionOverride = Self.sharedOnTransferActionOverrideStorage
            self.model.themeContext = Self.sharedActiveThemeContextStorage
            Self.liveInstances.removeAll { $0.value == nil }
            Self.liveInstances.append(WeakControllerBox(self))
        }
    }

    private func syncPanelAppearanceForTheme() {
        guard let panel else { return }
        if let ctx = activeThemeContext {
            let targetName: NSAppearance.Name = (ctx.palette.isDark) ? .darkAqua : .aqua
            if panel.appearance?.name != targetName {
                panel.appearance = NSAppearance(named: targetName)
            }
        } else {
            panel.appearance = nil
        }
    }

    func show(snapshots: [TransferProgressSnapshot]) {
        guard !snapshots.isEmpty else {
            hide()
            return
        }
        hideGeneration &+= 1
        model.snapshots = snapshots
        let panel = ensurePanel()
        let wasVisible = panel.isVisible
        layoutAndPosition(panel, animateResize: wasVisible)
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0
            panel.animator().alphaValue = 1
        }
        panel.alphaValue = 1
        panel.orderFrontRegardless()
    }

    func update(snapshots: [TransferProgressSnapshot]) {
        guard !snapshots.isEmpty else {
            hide()
            return
        }
        model.snapshots = snapshots
        guard let panel, panel.isVisible else { return }
        layoutAndPosition(panel, animateResize: true)
    }

    func flash(snapshots: [TransferProgressSnapshot]) {
        guard !snapshots.isEmpty else { return }
        show(snapshots: snapshots)
        model.flashPulse = true
        flashResetWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.model.flashPulse = false
        }
        flashResetWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
    }

    func hide() {
        hideGeneration &+= 1
        let gen = hideGeneration
        flashResetWorkItem?.cancel()
        model.flashPulse = false
        model.snapshots = []
        guard let panel, panel.isVisible else { return }
        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
            panel.orderOut(nil)
            panel.alphaValue = 1
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.2
            panel.animator().alphaValue = 0
        }, completionHandler: { [weak self, weak panel] in
            Task { @MainActor in
                guard let self, self.hideGeneration == gen else { return }
                panel?.orderOut(nil)
                panel?.alphaValue = 1
            }
        })
    }

    private func ensurePanel() -> TransferCapsulePanel {
        if let panel { return panel }

        let inset = TransferCapsuleView.shadowInset
        let initialSize = NSSize(width: TransferCapsuleView.capsuleWidth + inset * 2, height: 64 + inset * 2)
        let newPanel = TransferCapsulePanel(
            contentRect: NSRect(origin: .zero, size: initialSize),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        newPanel.isFloatingPanel = true
        newPanel.level = .statusBar
        newPanel.backgroundColor = .clear
        newPanel.isOpaque = false
        newPanel.hasShadow = false
        newPanel.ignoresMouseEvents = false
        newPanel.hidesOnDeactivate = false
        newPanel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let root = TransferCapsuleView(
            model: model,
            onPause: { [weak self] id in
                if self?.onTransferActionOverride?(.pause, id) == true { return }
                self?.onPause?(id)
            },
            onResume: { [weak self] id in
                if self?.onTransferActionOverride?(.resume, id) == true { return }
                self?.onResume?(id)
            },
            onCancel: { [weak self] id in
                if self?.onTransferActionOverride?(.cancel, id) == true { return }
                self?.onCancel?(id)
            },
            onDismiss: { [weak self] id in
                if self?.onTransferActionOverride?(.dismiss, id) == true { return }
                self?.onDismiss?(id)
            },
            onReveal: { [weak self] id in
                if self?.onTransferActionOverride?(.reveal, id) == true { return }
                self?.onReveal?(id)
            },
            onOpenPanel: { [weak self] in
                if self?.onOpenFilesPageOverride?() == true { return }
                self?.onOpenPanel?()
            }
        )
        let hosting = NSHostingView(rootView: root)
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        newPanel.contentView = hosting

        self.panel = newPanel
        self.hostingView = hosting
        syncPanelAppearanceForTheme()
        return newPanel
    }

    private func layoutAndPosition(_ panel: TransferCapsulePanel, animateResize: Bool) {
        let inset = TransferCapsuleView.shadowInset
        let visibleSnapshots = Array(model.snapshots.prefix(TransferCapsuleView.maxVisibleRows))
        let hasFallback = visibleSnapshots.contains { $0.isDropFallbackToDefault && $0.phase == .completed }
        let targetCapsuleWidth = hasFallback ? TransferCapsuleView.fallbackCapsuleWidth : TransferCapsuleView.capsuleWidth

        let mouseScreen = NSScreen.screens.first { NSMouseInRect(NSEvent.mouseLocation, $0.frame, false) }
        guard let screen = mouseScreen ?? NSScreen.main ?? NSScreen.screens.first else { return }
        let vis = screen.visibleFrame

        hostingView?.layoutSubtreeIfNeeded()
        let fallbackRowHeight: CGFloat = 64
        let footerHeight: CGFloat = model.snapshots.count > TransferCapsuleView.maxVisibleRows
            ? TransferCapsuleView.overflowFooterHeight
            : 0
        let estimatedHeight = CGFloat(max(1, visibleSnapshots.count)) * fallbackRowHeight + footerHeight + inset * 2
        let fitting = hostingView?.fittingSize ?? NSSize(width: targetCapsuleWidth + inset * 2, height: estimatedHeight)

        let maxAllowedHeight = max(84 + inset * 2, vis.height - 24)
        let targetHeight = min(maxAllowedHeight, max(60 + inset * 2, ceil(fitting.height)))
        let size = NSSize(width: targetCapsuleWidth + inset * 2, height: targetHeight)

        // 锚定屏幕右下角安全区（Cocoa 坐标系原点在左下，严格不越出屏幕边界）
        let marginRight: CGFloat = 14
        let marginBottom: CGFloat = 14
        let rawX = vis.maxX - size.width - marginRight + inset
        let rawY = vis.minY + marginBottom - inset
        let clampedX = round(min(max(vis.minX + 8 - inset, rawX), vis.maxX - size.width + inset))
        let clampedY = round(min(max(vis.minY - inset, rawY), vis.maxY - size.height + inset))
        let targetFrame = NSRect(origin: NSPoint(x: clampedX, y: clampedY), size: size)

        let shouldAnimate = animateResize
            && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
            && abs(panel.frame.height - targetFrame.height) >= 1.5

        if shouldAnimate {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.18
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                panel.animator().setFrame(targetFrame, display: true)
            }
        } else {
            panel.setFrame(targetFrame, display: true)
        }
        hostingView?.frame = NSRect(origin: .zero, size: size)
    }
}
