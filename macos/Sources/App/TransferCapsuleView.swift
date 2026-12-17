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

    private var amberAccent: Color {
        colorScheme == .dark ? Color(hex: 0xF59E0B) : Color(hex: 0xD97706)
    }

    private var amberWash: Color {
        amberAccent.opacity(colorScheme == .dark ? 0.18 : 0.12)
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let visibleSnapshots = Array(model.snapshots.prefix(Self.maxVisibleRows))
        let overflowCount = max(0, model.snapshots.count - Self.maxVisibleRows)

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
                        .strokeBorder(amberAccent.opacity(0.48), lineWidth: 1.0)
                        .allowsHitTesting(false)
                }
            }
            .padding(Self.shadowInset)
        } else {
            Color.clear.frame(width: 1, height: 1)
        }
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
                        .fill(amberWash)
                        .frame(width: 26, height: 26)
                    Image(systemName: "folder.badge.questionmark")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(amberAccent)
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
                    .foregroundStyle(p.ember)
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
    private let model = TransferCapsuleModel()
    private var panel: TransferCapsulePanel?
    private var hostingView: NSHostingView<TransferCapsuleView>?
    private var flashResetWorkItem: DispatchWorkItem?
    private var hideGeneration: UInt64 = 0

    var onPause: ((String) -> Void)?
    var onResume: ((String) -> Void)?
    var onCancel: ((String) -> Void)?
    var onDismiss: ((String) -> Void)?
    var onReveal: ((String) -> Void)?
    var onOpenPanel: (() -> Void)?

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
            onPause: { [weak self] id in self?.onPause?(id) },
            onResume: { [weak self] id in self?.onResume?(id) },
            onCancel: { [weak self] id in self?.onCancel?(id) },
            onDismiss: { [weak self] id in self?.onDismiss?(id) },
            onReveal: { [weak self] id in self?.onReveal?(id) },
            onOpenPanel: { [weak self] in self?.onOpenPanel?() }
        )
        let hosting = NSHostingView(rootView: root)
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        newPanel.contentView = hosting

        self.panel = newPanel
        self.hostingView = hosting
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
