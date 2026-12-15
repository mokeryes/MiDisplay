import AppKit
import SwiftUI

// MARK: - Layer 1 · 右上角不抢焦点 Liquid Glass 悬浮传输进度胶囊（>250ms 出现，4.5s 自动折叠入菜单栏）

private final class TransferCapsulePanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@MainActor
final class TransferCapsuleModel: ObservableObject {
    @Published var snapshot: TransferProgressSnapshot?
    @Published var flashPulse: Bool = false
}

struct TransferCapsuleView: View {
    @ObservedObject var model: TransferCapsuleModel
    let onCollapse: () -> Void
    let onCancel: () -> Void
    let onRevealInFinder: () -> Void
    let onDismiss: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let capsuleWidth: CGFloat = 296
    static let shadowInset: CGFloat = 14

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        if let snap = model.snapshot {
            FloatingHudSurface(cornerRadius: 18) {
                capsuleBody(snap, p: p)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 10)
                    .frame(width: Self.capsuleWidth, alignment: .leading)
            }
            .overlay {
                if model.flashPulse {
                    RoundedRectangle(cornerRadius: 18, style: .continuous)
                        .strokeBorder(p.jade.opacity(0.65), lineWidth: 1.5)
                        .allowsHitTesting(false)
                }
            }
            .padding(Self.shadowInset)
        } else {
            Color.clear.frame(width: 1, height: 1)
        }
    }

    @ViewBuilder
    private func capsuleBody(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        switch snap.phase {
        case .preparing, .active:
            activeContent(snap, p: p)
        case .completed:
            completedContent(snap, p: p)
        case .failed(let message):
            errorContent(snap, message: message, p: p)
        case .cancelled:
            EmptyView()
        }
    }

    private func activeContent(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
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

                VStack(alignment: .leading, spacing: 1) {
                    HStack(spacing: 6) {
                        Text(snap.displayTitleWithCount)
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        Spacer(minLength: 4)
                        if snap.manifestFinal {
                            Text("\(snap.percentageInt)%")
                                .font(.system(size: 12, weight: .bold).monospacedDigit())
                                .foregroundStyle(p.ink)
                        }
                    }

                    HStack(spacing: 6) {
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
                }

                HStack(spacing: 4) {
                    Button(action: onCollapse) {
                        Image(systemName: "chevron.up")
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundStyle(p.titanium)
                            .frame(width: 20, height: 20)
                            .background(p.tile.opacity(0.8), in: Circle())
                    }
                    .buttonStyle(.plain)
                    .help("收起至菜单栏")

                    Button(action: onCancel) {
                        Image(systemName: "xmark")
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundStyle(p.titanium)
                            .frame(width: 20, height: 20)
                            .background(p.tile.opacity(0.8), in: Circle())
                    }
                    .buttonStyle(.plain)
                    .help("取消传输")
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

    private func completedContent(_ snap: TransferProgressSnapshot, p: DS.Palette) -> some View {
        HStack(alignment: .center, spacing: 9) {
            ZStack {
                Circle()
                    .fill(p.jadeWash)
                    .frame(width: 28, height: 28)
                Image(systemName: "checkmark")
                    .font(.system(size: 12, weight: .bold))
                    .foregroundStyle(p.jade)
            }

            VStack(alignment: .leading, spacing: 1.5) {
                Text(snap.direction == .receiving ? "已完成接收" : "已完成发送")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                Text("\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))")
                    .font(.system(size: 11, weight: .medium).monospacedDigit())
                    .foregroundStyle(p.titanium)
                    .lineLimit(1)
                    .truncationMode(.middle)
            }

            Spacer(minLength: 4)

            if snap.direction == .receiving && !snap.finalizedURLs.isEmpty {
                Button("在访达中显示", action: onRevealInFinder)
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                    .font(.system(size: 11, weight: .semibold))
            }

            Button(action: onDismiss) {
                Image(systemName: "xmark")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(p.titanium)
                    .frame(width: 20, height: 20)
            }
            .buttonStyle(.plain)
        }
    }

    private func errorContent(_ snap: TransferProgressSnapshot, message: String, p: DS.Palette) -> some View {
        HStack(alignment: .center, spacing: 9) {
            ZStack {
                Circle()
                    .fill(p.emberWash)
                    .frame(width: 28, height: 28)
                Image(systemName: "exclamationmark.triangle.fill")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.ember)
            }

            VStack(alignment: .leading, spacing: 1.5) {
                Text(snap.title)
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)
                Text(message)
                    .font(.system(size: 11, weight: .medium))
                    .foregroundStyle(p.ember)
                    .lineLimit(2)
            }

            Spacer(minLength: 4)

            Button(action: onDismiss) {
                Image(systemName: "xmark")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(p.titanium)
                    .frame(width: 20, height: 20)
            }
            .buttonStyle(.plain)
        }
    }
}

@MainActor
final class TransferCapsuleController {
    private let model = TransferCapsuleModel()
    private var panel: TransferCapsulePanel?
    private var hostingView: NSHostingView<TransferCapsuleView>?
    private var flashResetWorkItem: DispatchWorkItem?

    var onCollapse: (() -> Void)?
    var onCancel: (() -> Void)?
    var onRevealInFinder: (() -> Void)?
    var onDismiss: (() -> Void)?

    func show(snapshot: TransferProgressSnapshot) {
        model.snapshot = snapshot
        let panel = ensurePanel()
        layoutAndPosition(panel)
        if !panel.isVisible {
            panel.alphaValue = 1
            panel.orderFrontRegardless()
        }
    }

    func update(snapshot: TransferProgressSnapshot) {
        model.snapshot = snapshot
        guard let panel, panel.isVisible else { return }
        layoutAndPosition(panel)
    }

    func flash(snapshot: TransferProgressSnapshot) {
        show(snapshot: snapshot)
        model.flashPulse = true
        flashResetWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.model.flashPulse = false
        }
        flashResetWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
    }

    func hide() {
        flashResetWorkItem?.cancel()
        model.flashPulse = false
        guard let panel, panel.isVisible else { return }
        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
            panel.orderOut(nil)
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.2
            panel.animator().alphaValue = 0
        }, completionHandler: { [weak panel] in
            Task { @MainActor in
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
            onCollapse: { [weak self] in self?.onCollapse?() },
            onCancel: { [weak self] in self?.onCancel?() },
            onRevealInFinder: { [weak self] in self?.onRevealInFinder?() },
            onDismiss: { [weak self] in self?.onDismiss?() }
        )
        let hosting = NSHostingView(rootView: root)
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        newPanel.contentView = hosting

        self.panel = newPanel
        self.hostingView = hosting
        return newPanel
    }

    private func layoutAndPosition(_ panel: TransferCapsulePanel) {
        let inset = TransferCapsuleView.shadowInset
        hostingView?.layoutSubtreeIfNeeded()
        let fitting = hostingView?.fittingSize ?? NSSize(width: TransferCapsuleView.capsuleWidth + inset * 2, height: 64 + inset * 2)
        let size = NSSize(
            width: TransferCapsuleView.capsuleWidth + inset * 2,
            height: max(56 + inset * 2, ceil(fitting.height))
        )
        panel.setContentSize(size)
        hostingView?.frame = NSRect(origin: .zero, size: size)

        let mouseScreen = NSScreen.screens.first { NSMouseInRect(NSEvent.mouseLocation, $0.frame, false) }
        guard let screen = mouseScreen ?? NSScreen.main ?? NSScreen.screens.first else { return }
        let vis = screen.visibleFrame
        let x = round(vis.maxX - size.width - 12 + inset)
        let y = round(vis.maxY - size.height - 10 + inset)
        panel.setFrameOrigin(NSPoint(x: x, y: y))
    }
}
