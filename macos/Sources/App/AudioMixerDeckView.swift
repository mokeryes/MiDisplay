import SwiftUI

// MARK: - Audio Router View Mode Presentation Metadata

extension AudioRouterViewMode {
    var displayName: String {
        switch self {
        case .tape: return "场景磁带"
        case .matrix: return "触点矩阵"
        case .dial: return "监听转盘"
        }
    }

    var tagline: String {
        switch self {
        case .tape: return "翻面连线，直观调音"
        case .matrix: return "交点直连，全局一览"
        case .dial: return "单台聚焦，旋钮微调"
        }
    }

    var sfSymbol: String {
        switch self {
        case .tape: return "recordingtape"
        case .matrix: return "square.grid.2x2"
        case .dial: return "dial.medium"
        }
    }
}

// MARK: - Audio Router Shared Palette & Helpers

struct AudioRouterPalette {
    let base: DS.Palette
    let isDark: Bool
    let highContrast: Bool

    init(colorScheme: ColorScheme, contrast: ColorSchemeContrast) {
        let dark = (colorScheme == .dark)
        let hc = (contrast == .increased)
        self.isDark = dark
        self.highContrast = hc
        self.base = DS.Palette(isDark: dark, highContrast: hc)
    }

    var surface: Color { base.surface }
    var surfaceSolid: Color { isDark ? Color(hex: 0x202127) : Color.white }
    var tile: Color { isDark ? Color(hex: 0x272930) : Color(hex: 0xF2F3F6) }
    var tileHover: Color { isDark ? Color(hex: 0x30323B) : Color(hex: 0xE9EBEF) }
    var ink: Color { base.ink }
    var inkCapsuleFill: Color { base.inkCapsuleFill }
    var inkCapsuleText: Color { base.inkCapsuleText }
    var titanium: Color { base.titanium }
    var titanium2: Color { base.titanium2 }
    var hairline: Color { base.hairline }
    var hairStrong: Color {
        isDark
            ? Color.white.opacity(highContrast ? 0.28 : 0.16)
            : Color(hex: 0x111114, opacity: highContrast ? 0.28 : 0.14)
    }
    var fillVol: Color {
        isDark
            ? Color(hex: 0xF4F4F7, opacity: 0.145)
            : Color(hex: 0x111114, opacity: 0.105)
    }
    var rimTop: Color { base.rimTop }
    var rimBottom: Color { base.rimBottom }
    var cardShadow: Color { base.cardShadow }
    var jade: Color { base.jade }
    var jadeText: Color { base.jadeText }
    var jadeWash: Color { base.jadeWash }
    var steel: Color { isDark ? Color(hex: 0x4B4D57) : Color(hex: 0xD0D2D9) }
    var knobTop: Color { isDark ? Color(hex: 0x444650) : Color.white }
    var knobBottom: Color { isDark ? Color(hex: 0x25262D) : Color(hex: 0xDCDFE5) }
}

struct AudioRouterOutputHostGroup: Identifiable {
    let hostId: String
    let hostTitle: String
    let isLocal: Bool
    let items: [AudioMixerOutputRow]

    var id: String { hostId }
}

enum AudioRouterHelpers {
    static func iconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headphones: return "headphones"
        case .displaySpeaker: return "display"
        case .builtInSpeaker: return "laptopcomputer"
        case .externalSpeaker: return "hifispeaker"
        case .builtInMic, .headsetMic, .externalMic: return "mic"
        }
    }

    static func hostIconName(isLocal: Bool) -> String {
        isLocal ? "laptopcomputer" : "desktopcomputer"
    }

    /// 按 `coordinator.outputs` 原始物理连接归属顺序分组，绝不重排
    @MainActor
    static func groupedOutputs(coordinator: AudioMixerCoordinator) -> [AudioRouterOutputHostGroup] {
        var groups: [AudioRouterOutputHostGroup] = []
        var indexByHost: [String: Int] = [:]
        for output in coordinator.outputs {
            let hid = output.descriptor.hostId
            if let idx = indexByHost[hid] {
                let existing = groups[idx]
                groups[idx] = AudioRouterOutputHostGroup(
                    hostId: existing.hostId,
                    hostTitle: existing.hostTitle,
                    isLocal: existing.isLocal,
                    items: existing.items + [output]
                )
            } else {
                indexByHost[hid] = groups.count
                let hostRow = coordinator.hosts.first(where: { $0.hostId == hid })
                let hostTitle = hostRow?.name ?? output.hostShortName
                groups.append(AudioRouterOutputHostGroup(
                    hostId: hid,
                    hostTitle: hostTitle,
                    isLocal: output.isLocal,
                    items: [output]
                ))
            }
        }
        return groups
    }

    static func joinedRoutedHostNames(
        routedHostIds: [String],
        hosts: [AudioMixerHostRow],
        separator: String = " + "
    ) -> String {
        let routedSet = Set(routedHostIds)
        return hosts
            .filter { routedSet.contains($0.hostId) }
            .map(\.shortName)
            .joined(separator: separator)
    }

    @MainActor
    static func activeLiveOutputCount(coordinator: AudioMixerCoordinator) -> Int {
        coordinator.outputs.filter { coordinator.isOutputLive(outputGlobalId: $0.globalId) }.count
    }
}

// MARK: - Top-Level Tray Audio Router Card

struct AudioMixerDeckView: View {
    @ObservedObject var coordinator: AudioMixerCoordinator
    var onOpenAudioSettings: () -> Void = {}

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hoveringModeChip = false

    private static let cardCornerRadius: CGFloat = 24
    private static let cardPadding: CGFloat = 13

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: Self.cardCornerRadius, style: .continuous)

        VStack(alignment: .leading, spacing: 0) {
            // Card Header: "音频路由" + Mode Chip -> opens Settings "音频输入输出"
            HStack(alignment: .center, spacing: 8) {
                Text("音频路由")
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(p.ink)

                Spacer(minLength: 8)

                Button(action: onOpenAudioSettings) {
                    HStack(spacing: 5) {
                        Image(systemName: coordinator.routerViewMode.sfSymbol)
                            .font(.system(size: 12, weight: .semibold))
                        Text(coordinator.routerViewMode.displayName)
                            .font(.system(size: 12, weight: .semibold))
                        Image(systemName: "chevron.right")
                            .font(.system(size: 12, weight: .semibold))
                    }
                    .foregroundStyle(hoveringModeChip ? p.ink : p.titanium)
                    .padding(.horizontal, 10)
                    .frame(height: 26)
                    .background(
                        Capsule().fill(hoveringModeChip ? p.tileHover : p.tile)
                    )
                    .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .onHover { hoveringModeChip = $0 }
                .accessibilityLabel("切换音频路由视图，当前为\(coordinator.routerViewMode.displayName)")
            }
            .padding(.horizontal, 2)
            .padding(.bottom, 10)

            // Active Router Instrument View (3 Modes Only)
            Group {
                switch coordinator.routerViewMode {
                case .tape:
                    AudioRouterTapeView(coordinator: coordinator)
                case .matrix:
                    AudioRouterMatrixView(coordinator: coordinator)
                case .dial:
                    AudioRouterDialView(coordinator: coordinator)
                }
            }

            // Shared Microphone Section
            AudioRouterMicSection(coordinator: coordinator)
                .padding(.top, 10)

            // Shared Real-Time Output Readout Section
            AudioRouterReadoutSection(coordinator: coordinator)
                .padding(.top, 10)
        }
        .padding(Self.cardPadding)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            shape
                .fill(p.surface)
                .shadow(color: p.cardShadow, radius: 14, x: 0, y: 6)
        }
        .overlay {
            shape
                .strokeBorder(
                    LinearGradient(
                        colors: [p.rimTop, p.rimBottom],
                        startPoint: .top,
                        endPoint: .bottom
                    ),
                    lineWidth: 0.5
                )
        }
        .overlay {
            shape.strokeBorder(p.hairline, lineWidth: 0.5)
        }
    }
}

// MARK: - Unified Volume Tile (Sticky Drag Guard, Zero ScrollWheel)

enum AudioRouterVolTileStyle {
    case inline(iconName: String?, muteIconName: String = "speaker.slash", useSolidBackground: Bool = false)
    case compactVertical
    case tapeGrid(iconName: String, isLive: Bool)
    case matrixHeader
    case matrixOutput(iconName: String)
}

struct AudioRouterVolTile: View {
    let label: String
    let accessibilityTitle: String
    let volume: Int
    let muted: Bool
    let style: AudioRouterVolTileStyle
    var isDisabled: Bool = false
    var onDragBegin: (() -> Void)? = nil
    let onTapToggleMute: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var wasDragging = false
    @State private var dragStartVolume: Int?
    @State private var isHovering = false

    private var tileHeight: CGFloat {
        switch style {
        case .inline: return 38
        case .compactVertical: return 38
        case .tapeGrid: return 52
        case .matrixHeader: return 48
        case .matrixOutput: return 46
        }
    }

    private var usesSolidSurface: Bool {
        if case .inline(_, _, let solid) = style { return solid }
        if case .compactVertical = style { return true }
        return false
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
        let clampedVol = max(0, min(100, volume))
        let fillFraction: CGFloat = muted ? 0 : CGFloat(clampedVol) / 100.0

        GeometryReader { geo in
            let tileWidth = max(105.0, Double(geo.size.width))
            let fillWidth = max(0, geo.size.width * fillFraction)

            ZStack(alignment: .leading) {
                // Water-level fill
                if fillWidth > 0 {
                    Rectangle()
                        .fill(p.fillVol)
                        .frame(width: fillWidth)
                        .overlay(alignment: .trailing) {
                            Rectangle()
                                .fill(p.hairline)
                                .frame(width: 1)
                        }
                        .animation(
                            (wasDragging || reduceMotion) ? nil : .easeOut(duration: 0.14),
                            value: fillFraction
                        )
                        .allowsHitTesting(false)
                }

                tileContent(p, clampedVol: clampedVol)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
            .background(
                usesSolidSurface
                    ? (isHovering && !wasDragging ? p.tileHover : p.surfaceSolid)
                    : (isHovering && !wasDragging ? p.tileHover : p.tile),
                in: shape
            )
            .clipShape(shape)
            .overlay {
                if wasDragging {
                    shape.strokeBorder(p.ink, lineWidth: 1.5)
                }
            }
            .opacity(isDisabled ? 0.5 : 1.0)
            .contentShape(shape)
            .onHover { hovering in
                isHovering = hovering && !isDisabled
            }
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        guard !isDisabled else { return }
                        if dragStartVolume == nil {
                            dragStartVolume = clampedVol
                        }
                        let dx = Double(value.translation.width)
                        if !wasDragging && abs(dx) >= 4.0 {
                            wasDragging = true
                            onDragBegin?()
                        }
                        if wasDragging {
                            let startV = Double(dragStartVolume ?? clampedVol)
                            let delta = dx * 100.0 / max(105.0, tileWidth)
                            let nextVol = max(0, min(100, Int((startV + delta).rounded())))
                            onPreviewVolume(nextVol)
                        }
                    }
                    .onEnded { value in
                        guard !isDisabled else {
                            wasDragging = false
                            dragStartVolume = nil
                            return
                        }
                        let didDrag = wasDragging
                        let startV = Double(dragStartVolume ?? clampedVol)
                        wasDragging = false
                        dragStartVolume = nil

                        if didDrag {
                            let dx = Double(value.translation.width)
                            let delta = dx * 100.0 / max(105.0, tileWidth)
                            let finalVol = max(0, min(100, Int((startV + delta).rounded())))
                            onCommitVolume(finalVol)
                        } else {
                            onTapToggleMute()
                        }
                    }
            )
        }
        .frame(height: tileHeight)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(accessibilityTitle)
        .accessibilityValue(muted ? "静音，\(clampedVol)%" : "\(clampedVol)%")
        .accessibilityAddTraits(.isButton)
    }

    @ViewBuilder
    private func tileContent(_ p: AudioRouterPalette, clampedVol: Int) -> some View {
        let primaryColor = muted ? p.titanium2 : p.ink
        let percentText = Text("\(clampedVol)%")
            .strikethrough(muted, color: p.titanium2)

        switch style {
        case .inline(let iconName, let muteIconName, _):
            HStack(spacing: 6) {
                if let iconName {
                    Image(systemName: muted ? muteIconName : iconName)
                        .font(.system(size: 13.5, weight: .medium))
                        .foregroundStyle(primaryColor)
                        .frame(width: 15)
                }
                if !label.isEmpty {
                    Text(label)
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                }
                Spacer(minLength: 4)
                percentText
                    .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 10)

        case .compactVertical:
            VStack(spacing: 0) {
                Text(label)
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(primaryColor)
                    .lineLimit(1)
                    .truncationMode(.tail)
                percentText
                    .font(.system(size: 12, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 4)

        case .tapeGrid(let iconName, let isLive):
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 4) {
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 13, weight: .medium))
                        .foregroundStyle(primaryColor)
                    Spacer(minLength: 2)
                    percentText
                        .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                        .foregroundStyle(primaryColor)
                        .fixedSize()
                }
                Spacer(minLength: 0)
                HStack(spacing: 4) {
                    if isLive {
                        Circle()
                            .fill(p.jade)
                            .frame(width: 5, height: 5)
                    }
                    Text(label)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                }
            }
            .padding(.horizontal, 9)
            .padding(.vertical, 7)

        case .matrixHeader:
            VStack(spacing: 1) {
                Text(label)
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(primaryColor)
                    .lineLimit(1)
                    .truncationMode(.tail)
                percentText
                    .font(.system(size: 13.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 4)

        case .matrixOutput(let iconName):
            HStack(spacing: 7) {
                Image(systemName: muted ? "speaker.slash" : iconName)
                    .font(.system(size: 14, weight: .medium))
                    .foregroundStyle(primaryColor)
                    .frame(width: 16)

                VStack(alignment: .leading, spacing: 1) {
                    Text(label)
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                    percentText
                        .font(.system(size: 12, weight: .medium).monospacedDigit())
                        .foregroundStyle(muted ? p.titanium2 : p.titanium)
                        .fixedSize()
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 9)
        }
    }
}

// MARK: - 6-Bar Dynamic Signal Meter (Respects Silent & Reduce Motion)

struct AudioRouterSignalBars: View {
    let isSilent: Bool

    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    private static let baseHeights: [CGFloat] = [5, 12, 16, 9, 14, 7]

    var body: some View {
        if isSilent || reduceMotion {
            barsRow(scaleFactors: Self.staticScales(isSilent: isSilent))
        } else {
            TimelineView(.animation(minimumInterval: 1.0 / 30.0)) { context in
                let t = context.date.timeIntervalSinceReferenceDate
                barsRow(scaleFactors: Self.animatedScales(time: t))
            }
        }
    }

    private func barsRow(scaleFactors: [CGFloat]) -> some View {
        HStack(alignment: .center, spacing: 2) {
            ForEach(0..<Self.baseHeights.count, id: \.self) { idx in
                RoundedRectangle(cornerRadius: 1.5, style: .continuous)
                    .fill(Color.primary)
                    .frame(width: 2, height: max(2, Self.baseHeights[idx] * scaleFactors[idx]))
            }
        }
        .frame(height: 16)
        .accessibilityHidden(true)
    }

    private static func staticScales(isSilent: Bool) -> [CGFloat] {
        let factor: CGFloat = isSilent ? 0.32 : 0.78
        return Array(repeating: factor, count: baseHeights.count)
    }

    private static func animatedScales(time: TimeInterval) -> [CGFloat] {
        (0..<baseHeights.count).map { i in
            // 0.7s half-cycle alternating between 1.0 and 0.35, staggered by 0.29s
            let phase = (time + Double(i) * 0.29) * (.pi / 0.7)
            let wave = 0.5 * (1.0 + cos(phase))
            return CGFloat(0.35 + 0.65 * wave)
        }
    }
}

// MARK: - Press-and-Drag Horizontal Rail (Max 4 Visible Items, Sticky Drag Guard, Edge Fade)

struct PressDragHorizontalRail<Item: Identifiable, ItemView: View>: View {
    let items: [Item]
    let height: CGFloat
    var spacing: CGFloat = 5
    var maxFitCount: Int = 4
    var peekMargin: CGFloat = 24
    let onSelect: (Item) -> Void
    @ViewBuilder let itemContent: (Item) -> ItemView

    @State private var scrollOffset: CGFloat = 0
    @State private var dragStartOffset: CGFloat = 0
    @State private var wasDragging = false

    var body: some View {
        GeometryReader { geo in
            let viewportWidth = max(1, geo.size.width)
            let hasMore = items.count > maxFitCount

            if !hasMore {
                HStack(spacing: spacing) {
                    ForEach(items) { item in
                        Button {
                            onSelect(item)
                        } label: {
                            itemContent(item)
                                .frame(maxWidth: .infinity)
                                .frame(height: height)
                        }
                        .buttonStyle(.plain)
                    }
                }
                .frame(width: viewportWidth, height: height, alignment: .leading)
            } else {
                let itemWidth = max(44, (viewportWidth - peekMargin) / CGFloat(maxFitCount))
                let totalWidth = CGFloat(items.count) * itemWidth + CGFloat(max(0, items.count - 1)) * spacing
                let maxOffset = max(0, totalWidth - viewportWidth)
                let clampedOffset = min(max(scrollOffset, 0), maxOffset)
                let scrolled = clampedOffset > 3
                let atEnd = clampedOffset >= maxOffset - 3

                HStack(spacing: spacing) {
                    ForEach(items) { item in
                        itemContent(item)
                            .frame(width: itemWidth, height: height)
                    }
                }
                .offset(x: -clampedOffset)
                .frame(width: viewportWidth, height: height, alignment: .leading)
                .clipped()
                .mask {
                    railEdgeFadeMask(scrolled: scrolled, atEnd: atEnd)
                }
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(minimumDistance: 0)
                        .onChanged { value in
                            let dx = value.translation.width
                            if !wasDragging && abs(dx) >= 4 {
                                wasDragging = true
                                dragStartOffset = clampedOffset
                            }
                            if wasDragging {
                                scrollOffset = min(max(dragStartOffset - dx, 0), maxOffset)
                            }
                        }
                        .onEnded { value in
                            let didDrag = wasDragging
                            wasDragging = false
                            if didDrag {
                                scrollOffset = min(max(dragStartOffset - value.translation.width, 0), maxOffset)
                            } else {
                                let hitX = value.location.x + clampedOffset
                                let stride = itemWidth + spacing
                                let rawIndex = Int(floor(hitX / stride))
                                if rawIndex >= 0 && rawIndex < items.count {
                                    let localX = hitX - CGFloat(rawIndex) * stride
                                    if localX <= itemWidth {
                                        onSelect(items[rawIndex])
                                    }
                                }
                            }
                        }
                )
                .onChange(of: items.count) { _ in
                    if scrollOffset > maxOffset {
                        scrollOffset = maxOffset
                    }
                }
            }
        }
        .frame(height: height)
    }

    private func railEdgeFadeMask(scrolled: Bool, atEnd: Bool) -> some View {
        let stops: [Gradient.Stop] = {
            if scrolled && !atEnd {
                return [
                    .init(color: .clear, location: 0.0),
                    .init(color: .black, location: 0.10),
                    .init(color: .black, location: 0.88),
                    .init(color: .clear, location: 1.0),
                ]
            } else if scrolled && atEnd {
                return [
                    .init(color: .clear, location: 0.0),
                    .init(color: .black, location: 0.10),
                    .init(color: .black, location: 1.0),
                ]
            } else {
                return [
                    .init(color: .black, location: 0.0),
                    .init(color: .black, location: 0.88),
                    .init(color: .clear, location: 1.0),
                ]
            }
        }()
        return LinearGradient(stops: stops, startPoint: .leading, endPoint: .trailing)
    }
}

// MARK: - Shared Microphone Section

struct AudioRouterMicSection: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hoveringToggle = false

    private var activeMic: AudioEndpointDescriptor? {
        coordinator.mics.first(where: { $0.globalId == coordinator.activeMicGlobalId }) ?? coordinator.mics.first
    }

    private var sendSummaryText: String {
        let names = coordinator.hosts.filter(\.receivesActiveMic).map(\.shortName)
        return names.isEmpty ? "未发送" : names.joined(separator: "+")
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let boxShape = RoundedRectangle(cornerRadius: 15, style: .continuous)

        VStack(alignment: .leading, spacing: 0) {
            // Main Mic Bar (38 pt)
            HStack(spacing: 5) {
                if let mic = activeMic {
                    AudioRouterVolTile(
                        label: mic.displayName,
                        accessibilityTitle: mic.displayName,
                        volume: coordinator.micVolume,
                        muted: coordinator.micMuted,
                        style: .inline(iconName: "mic", muteIconName: "mic.slash", useSolidBackground: true),
                        onTapToggleMute: {
                            coordinator.toggleActiveMicMute()
                        },
                        onPreviewVolume: { vol in
                            coordinator.previewActiveMicVolume(vol)
                        },
                        onCommitVolume: { vol in
                            coordinator.commitActiveMicVolume(vol)
                        }
                    )
                } else {
                    HStack(spacing: 6) {
                        Image(systemName: "mic.slash")
                            .font(.system(size: 13.5, weight: .medium))
                            .foregroundStyle(p.titanium2)
                        Text("无麦克风")
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.titanium2)
                        Spacer(minLength: 0)
                    }
                    .padding(.horizontal, 10)
                    .frame(maxWidth: .infinity)
                    .frame(height: 38)
                    .background(p.surfaceSolid, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                }

                Button {
                    if reduceMotion {
                        coordinator.micExpanded.toggle()
                    } else {
                        withAnimation(.easeOut(duration: 0.18)) {
                            coordinator.micExpanded.toggle()
                        }
                    }
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: "arrow.right")
                            .font(.system(size: 12, weight: .semibold))
                        Text(sendSummaryText)
                            .font(.system(size: 12.5, weight: .semibold))
                            .lineLimit(1)
                        Image(systemName: "chevron.down")
                            .font(.system(size: 12, weight: .semibold))
                            .rotationEffect(.degrees(coordinator.micExpanded ? 180 : 0))
                    }
                    .foregroundStyle(p.ink)
                    .padding(.horizontal, 9)
                    .frame(height: 38)
                    .background(
                        RoundedRectangle(cornerRadius: 11, style: .continuous)
                            .fill(hoveringToggle ? p.tileHover : Color.clear)
                    )
                    .contentShape(RoundedRectangle(cornerRadius: 11, style: .continuous))
                }
                .buttonStyle(.plain)
                .onHover { hoveringToggle = $0 }
                .accessibilityLabel("展开或折叠麦克风输入与发送对象")
                .accessibilityValue(sendSummaryText)
            }
            .frame(height: 38)

            // Expanded Input Devices + Send Destinations
            if coordinator.micExpanded {
                VStack(alignment: .leading, spacing: 8) {
                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)
                        .padding(.top, 7)

                    Text("输入")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.titanium)
                        .padding(.horizontal, 2)

                    if coordinator.mics.isEmpty {
                        Text("未检测到麦克风")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium2)
                            .padding(.horizontal, 2)
                    } else {
                        PressDragHorizontalRail(
                            items: coordinator.mics,
                            height: 36,
                            spacing: 5,
                            maxFitCount: 4,
                            peekMargin: 24,
                            onSelect: { mic in
                                coordinator.selectActiveMic(globalId: mic.globalId)
                            }
                        ) { mic in
                            MicRailPill(
                                title: mic.displayName,
                                tooltip: "\(mic.hostShortName) · \(mic.displayName)",
                                isSelected: mic.globalId == activeMic?.globalId
                            )
                        }
                    }

                    Text("发送至")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.titanium)
                        .padding(.horizontal, 2)

                    HStack(spacing: 5) {
                        ForEach(coordinator.hosts) { host in
                            MicSendHostButton(
                                shortName: host.shortName,
                                isSelected: host.receivesActiveMic
                            ) {
                                coordinator.toggleMicReceiver(hostId: host.hostId)
                            }
                        }
                    }
                }
                .padding(.horizontal, 2)
                .padding(.bottom, 2)
            }
        }
        .padding(6)
        .background(p.tile, in: boxShape)
    }
}

private struct MicRailPill: View {
    let title: String
    let tooltip: String
    let isSelected: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)

        Text(title)
            .font(.system(size: 12, weight: .semibold))
            .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
            .lineLimit(1)
            .truncationMode(.tail)
            .padding(.horizontal, 6)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(
                isSelected
                    ? p.inkCapsuleFill
                    : (hovering ? p.tileHover : p.surfaceSolid),
                in: shape
            )
            .contentShape(shape)
            .onHover { hovering = $0 }
            .help(tooltip)
    }
}

private struct MicSendHostButton: View {
    let shortName: String
    let isSelected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)

        Button(action: action) {
            HStack(spacing: 5) {
                Image(systemName: isSelected ? "checkmark" : "plus")
                    .font(.system(size: 12, weight: .semibold))
                Text(shortName)
                    .font(.system(size: 12.5, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
            .frame(maxWidth: .infinity)
            .frame(height: 36)
            .background(
                isSelected
                    ? p.inkCapsuleFill
                    : (hovering ? p.tileHover : p.surfaceSolid),
                in: shape
            )
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .accessibilityLabel("发送麦克风至 \(shortName)")
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }
}

// MARK: - Shared Real-Time Output Readout Section

struct AudioRouterReadoutSection: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var routedOutputs: [AudioMixerOutputRow] {
        coordinator.outputs.filter { !$0.routedHostIds.isEmpty }
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)

        VStack(alignment: .leading, spacing: 5) {
            Rectangle()
                .fill(p.hairline)
                .frame(height: 0.5)
                .padding(.bottom, 4)

            HStack(alignment: .center, spacing: 8) {
                Text("输出")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.titanium)

                Spacer(minLength: 4)

                if coordinator.aecCurrentlyActive {
                    HStack(spacing: 4) {
                        Image(systemName: "waveform")
                            .font(.system(size: 12, weight: .semibold))
                        Text("AEC")
                            .font(.system(size: 12, weight: .semibold))
                    }
                    .foregroundStyle(p.jadeText)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 2)
                    .background(Capsule().fill(p.jadeWash))
                }
            }

            if routedOutputs.isEmpty {
                Text("无输出")
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(p.titanium2)
                    .frame(minHeight: 22, alignment: .leading)
            } else {
                ForEach(routedOutputs) { output in
                    readoutRow(p, output: output)
                }
            }
        }
        .padding(.horizontal, 3)
    }

    private func readoutRow(_ p: AudioRouterPalette, output: AudioMixerOutputRow) -> some View {
        let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
        let routedSet = Set(output.routedHostIds)
        let connectedHosts = coordinator.hosts.filter { routedSet.contains($0.hostId) }

        return HStack(alignment: .center, spacing: 8) {
            HStack(spacing: 6) {
                if live {
                    Circle()
                        .fill(p.jade)
                        .frame(width: 5.5, height: 5.5)
                }
                Text(output.displayName)
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.tail)
            }

            Spacer(minLength: 6)

            HStack(spacing: 8) {
                ForEach(connectedHosts) { host in
                    let eff = coordinator.effectiveOutputVolume(
                        outputGlobalId: output.globalId,
                        hostId: host.hostId
                    )
                    let isMuted = host.muted || output.muted || output.isSuspendedByDisconnect

                    if eff > 0 {
                        HStack(spacing: 3) {
                            Text(host.shortName)
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                            Text("\(eff)%")
                                .font(.system(size: 12.5, weight: .bold).monospacedDigit())
                                .foregroundStyle(p.jadeText)
                        }
                    } else {
                        Text("\(host.shortName) \(isMuted ? "静音" : "0%")")
                            .font(.system(size: 12.5, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium2)
                    }
                }
            }
            .fixedSize()
        }
        .frame(minHeight: 22)
    }
}
