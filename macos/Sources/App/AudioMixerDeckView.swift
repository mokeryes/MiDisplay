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
    let hostOS: ConnectedHostOS
    let isLocal: Bool
    let items: [AudioMixerOutputRow]

    var id: String { hostId }
}

struct AudioRouterMicHostGroup: Identifiable {
    let hostId: String
    let hostTitle: String
    let hostOS: ConnectedHostOS
    let isLocal: Bool
    let items: [AudioEndpointDescriptor]

    var id: String { hostId }
}

enum AudioRouterHelpers {
    static func iconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headphones: return "headphones"
        case .displaySpeaker: return "display"
        case .builtInSpeaker: return "laptopcomputer"
        case .externalSpeaker: return "hifispeaker"
        case .builtInMic: return "mic"
        case .headsetMic: return "headphones"
        case .externalMic: return "music.mic"
        }
    }

    static func micIconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headsetMic: return "headphones"
        case .externalMic: return "music.mic"
        default: return "mic.fill"
        }
    }

    static func hostIconName(isLocal: Bool) -> String {
        isLocal ? "laptopcomputer" : "desktopcomputer"
    }

    static func hostOS(for host: AudioMixerHostRow) -> ConnectedHostOS {
        if host.isLocal { return .mac }
        return host.osLabel.lowercased().contains("mac") ? .mac : .win
    }

    static func hostOS(forHostId hostId: String, hosts: [AudioMixerHostRow]) -> ConnectedHostOS {
        if let host = hosts.first(where: { $0.hostId == hostId }) {
            return hostOS(for: host)
        }
        return .win
    }

    static func chunked<T>(_ items: [T], size: Int) -> [[T]] {
        guard size > 0, !items.isEmpty else { return [] }
        var chunks: [[T]] = []
        var idx = 0
        while idx < items.count {
            let end = min(idx + size, items.count)
            chunks.append(Array(items[idx..<end]))
            idx = end
        }
        return chunks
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
                    hostOS: existing.hostOS,
                    isLocal: existing.isLocal,
                    items: existing.items + [output]
                )
            } else {
                indexByHost[hid] = groups.count
                let hostRow = coordinator.hosts.first(where: { $0.hostId == hid })
                let hostTitle = hostRow?.name ?? output.hostShortName
                let os = hostRow.map { hostOS(for: $0) } ?? (output.isLocal ? .mac : .win)
                groups.append(AudioRouterOutputHostGroup(
                    hostId: hid,
                    hostTitle: hostTitle,
                    hostOS: os,
                    isLocal: output.isLocal,
                    items: [output]
                ))
            }
        }
        return groups
    }

    /// 按 `coordinator.mics` 原始物理连接归属顺序分组，与输出设备分组完全对齐
    @MainActor
    static func groupedMics(coordinator: AudioMixerCoordinator) -> [AudioRouterMicHostGroup] {
        var groups: [AudioRouterMicHostGroup] = []
        var indexByHost: [String: Int] = [:]
        for mic in coordinator.mics {
            let hid = mic.hostId
            if let idx = indexByHost[hid] {
                let existing = groups[idx]
                groups[idx] = AudioRouterMicHostGroup(
                    hostId: existing.hostId,
                    hostTitle: existing.hostTitle,
                    hostOS: existing.hostOS,
                    isLocal: existing.isLocal,
                    items: existing.items + [mic]
                )
            } else {
                indexByHost[hid] = groups.count
                let hostRow = coordinator.hosts.first(where: { $0.hostId == hid })
                let hostTitle = hostRow?.name ?? mic.hostShortName
                let isLocal = hostRow?.isLocal ?? false
                let os = hostRow.map { hostOS(for: $0) } ?? (isLocal ? .mac : .win)
                groups.append(AudioRouterMicHostGroup(
                    hostId: hid,
                    hostTitle: hostTitle,
                    hostOS: os,
                    isLocal: isLocal,
                    items: [mic]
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

// MARK: - Top-Level Tray Audio Router Card (Collapsible <-> Dynamic Expand)

struct AudioMixerDeckView: View {
    @ObservedObject var coordinator: AudioMixerCoordinator
    var onOpenAudioSettings: () -> Void = {}

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hoveringHeader = false
    @State private var hoveringModeChip = false

    private static let cardCornerRadius: CGFloat = 24
    private static let cardPadding: CGFloat = 13

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: Self.cardCornerRadius, style: .continuous)

        VStack(alignment: .leading, spacing: 0) {
            // Card Header: Click left/title bar to expand or collapse; right shows mode icon (expanded) or AEC pill (collapsed)
            HStack(alignment: .center, spacing: 8) {
                Button(action: toggleExpanded) {
                    HStack(alignment: .center, spacing: 6) {
                        Image(systemName: "slider.horizontal.3")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("音频")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Image(systemName: "chevron.down")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(hoveringHeader ? p.ink : p.titanium)
                            .rotationEffect(.degrees(coordinator.routerExpanded ? 180 : 0))
                        Spacer(minLength: 4)
                    }
                    .frame(height: 26)
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .onHover { hoveringHeader = $0 }
                .help(coordinator.routerExpanded ? "折叠音频路由" : "展开音频路由")
                .accessibilityLabel("音频路由")
                .accessibilityValue(coordinator.routerExpanded ? "已展开" : "已折叠")

                if coordinator.routerExpanded {
                    Button(action: onOpenAudioSettings) {
                        HStack(spacing: 4) {
                            Image(systemName: coordinator.routerViewMode.sfSymbol)
                                .font(.system(size: 12.5, weight: .semibold))
                            Image(systemName: "chevron.right")
                                .font(.system(size: 10.5, weight: .semibold))
                        }
                        .foregroundStyle(hoveringModeChip ? p.ink : p.titanium)
                        .padding(.horizontal, 9)
                        .frame(height: 26)
                        .background(
                            Capsule().fill(hoveringModeChip ? p.tileHover : p.tile)
                        )
                        .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                    .onHover { hoveringModeChip = $0 }
                    .help("当前视图：\(coordinator.routerViewMode.displayName) · 点击前往设置切换")
                    .accessibilityLabel("切换音频路由视图，当前为\(coordinator.routerViewMode.displayName)")
                } else if coordinator.aecCurrentlyActive {
                    AudioAecStatusBadge(p: p)
                }
            }
            .padding(.horizontal, 2)
            .padding(.bottom, 10)

            // Body: Collapsed Classic Bar + Device Dot Matrix <-> Expanded Full Router
            if coordinator.routerExpanded {
                VStack(alignment: .leading, spacing: 0) {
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

                    AudioRouterMicSection(coordinator: coordinator)
                        .padding(.top, 10)

                    AudioRouterReadoutSection(coordinator: coordinator)
                        .padding(.top, 10)
                }
                .transition(.opacity.combined(with: .move(edge: .top)))
            } else {
                AudioCollapsedDeckBody(
                    coordinator: coordinator,
                    onExpand: toggleExpanded
                )
                .transition(.opacity.combined(with: .move(edge: .top)))
            }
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

    private func toggleExpanded() {
        if reduceMotion {
            coordinator.routerExpanded.toggle()
        } else {
            withAnimation(.spring(response: 0.28, dampingFraction: 0.86)) {
                coordinator.routerExpanded.toggle()
            }
        }
    }
}

private struct AudioAecStatusBadge: View {
    let p: AudioRouterPalette

    var body: some View {
        HStack(spacing: 4) {
            Image(systemName: "waveform")
                .font(.system(size: 12, weight: .semibold))
            Text("AEC")
                .font(.system(size: 12, weight: .semibold))
        }
        .foregroundStyle(p.jadeText)
        .padding(.horizontal, 8)
        .frame(height: 22)
        .background(Capsule().fill(p.jadeWash))
        .help("自动回声消除运行中")
        .accessibilityLabel("自动回声消除运行中")
    }
}

// MARK: - Collapsed Body: Classic Horizontal Master Volume Bar + Mic/Speaker Device Dot Matrix

private struct AudioCollapsedDeckBody: View {
    @ObservedObject var coordinator: AudioMixerCoordinator
    let onExpand: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var sliderValue: Double = 0
    @State private var isDraggingSlider = false
    @State private var hoveringMute = false
    @State private var hoveringDotStrip = false

    private var onlineMics: [AudioEndpointDescriptor] {
        coordinator.mics.filter(\.isOnline)
    }

    private var onlineOutputs: [AudioMixerOutputRow] {
        coordinator.outputs.filter(\.isOnline)
    }

    private func volumeIconName(summary: AudioCollapsedMasterVolumeMath.MasterVolumeSummary, value: Double) -> String {
        if summary.muted || value <= 0.5 {
            return "speaker.slash.fill"
        }
        if value < 34 {
            return "speaker.wave.1.fill"
        }
        if value < 68 {
            return "speaker.wave.2.fill"
        }
        return "speaker.wave.3.fill"
    }

    private func outputDotTooltip(_ output: AudioMixerOutputRow) -> String {
        let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
        if live {
            let routedSet = Set(output.routedHostIds)
            let effParts: [String] = coordinator.hosts
                .filter { routedSet.contains($0.hostId) }
                .compactMap { host in
                    let eff = coordinator.effectiveOutputVolume(outputGlobalId: output.globalId, hostId: host.hostId)
                    return eff > 0 ? "\(host.shortName) \(eff)%" : nil
                }
            let detail = effParts.isEmpty ? "\(output.volume)%" : effParts.joined(separator: " · ")
            return "\(output.hostShortName) · \(output.displayName) · 使用中 \(detail)"
        }
        return "\(output.hostShortName) · \(output.displayName) · 未使用"
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let summary = coordinator.collapsedMasterSummary
        let hasAnyOutput = !coordinator.outputs.isEmpty
        let displayedVol = Int((isDraggingSlider ? sliderValue : Double(summary.volume)).rounded())
        let targetTitle = coordinator.collapsedMasterTargetTitle

        VStack(alignment: .leading, spacing: 10) {
            // 1. Classic Horizontal Volume Bar (PrecisionSlider look, zero scroll-wheel)
            HStack(spacing: 8) {
                Button {
                    coordinator.toggleCollapsedMasterMute()
                } label: {
                    Image(systemName: volumeIconName(summary: summary, value: isDraggingSlider ? sliderValue : Double(summary.volume)))
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(summary.muted || !hasAnyOutput ? p.titanium2 : p.ink)
                        .frame(width: 28, height: 28)
                        .background(hoveringMute && hasAnyOutput ? p.tileHover : p.tile, in: Circle())
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .disabled(!hasAnyOutput)
                .onHover { hoveringMute = $0 }
                .accessibilityLabel(summary.muted ? "取消静音" : "静音")
                .help("\(summary.muted ? "取消静音" : "静音") · \(targetTitle)")

                AudioCollapsedMasterSlider(
                    value: $sliderValue,
                    range: 0...100,
                    isEnabled: hasAnyOutput,
                    isInactive: !summary.hasActiveOutputs || summary.muted,
                    onPreview: { val in
                        coordinator.previewCollapsedMasterVolume(Int(val.rounded()))
                    },
                    onEditingChanged: { editing in
                        isDraggingSlider = editing
                        if editing {
                            coordinator.beginMasterVolumeDrag()
                        } else {
                            coordinator.commitCollapsedMasterVolume(Int(sliderValue.rounded()))
                        }
                    }
                )
                .accessibilityLabel("音频主音量，\(targetTitle)")
                .accessibilityValue(summary.muted ? "静音，\(displayedVol)%" : "\(displayedVol)%")
                .help(targetTitle)
                .onAppear {
                    if !isDraggingSlider {
                        sliderValue = Double(summary.volume)
                    }
                }
                .onChange(of: summary.volume) { updated in
                    if !isDraggingSlider {
                        sliderValue = Double(updated)
                    }
                }

                Text("\(displayedVol)%")
                    .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(summary.muted || !summary.hasActiveOutputs ? p.titanium2 : p.ink)
                    .strikethrough(summary.muted, color: p.titanium2)
                    .frame(minWidth: 36, alignment: .trailing)
                    .fixedSize()
                    .help(targetTitle)
            }

            // 2. Device Status Dot Matrix Strip (Mic group | Speaker group; tap blank area to expand)
            let anyActiveMic = onlineMics.contains { coordinator.isMicActivelyCapturing($0.globalId) }
            let anyLiveOutput = onlineOutputs.contains { coordinator.isOutputLive(outputGlobalId: $0.globalId) }

            HStack(alignment: .center, spacing: 10) {
                // Left: Mic Logo + Dots
                HStack(alignment: .center, spacing: 6) {
                    Image(systemName: "mic.fill")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(anyActiveMic ? p.ink : p.titanium)
                        .help("麦克风设备（\(onlineMics.count) 台在线）")

                    if onlineMics.isEmpty {
                        Text("—")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium2)
                            .help("暂无在线麦克风")
                    } else {
                        let micRows = AudioRouterHelpers.chunked(onlineMics, size: 8)
                        VStack(alignment: .leading, spacing: 4) {
                            ForEach(Array(micRows.enumerated()), id: \.offset) { _, row in
                                HStack(spacing: 4) {
                                    ForEach(row) { mic in
                                        let active = coordinator.isMicActivelyCapturing(mic.globalId)
                                        AudioStatusPulseDot(
                                            isActive: active,
                                            palette: p,
                                            reduceMotion: reduceMotion
                                        )
                                        .help("\(mic.hostShortName) · \(mic.displayName) · \(active ? "使用中 \(coordinator.micVolume)%" : "未使用")")
                                        .accessibilityLabel("\(mic.hostShortName) \(mic.displayName)")
                                        .accessibilityValue(active ? "使用中" : "未使用")
                                    }
                                }
                            }
                        }
                    }
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(width: 0.5, height: 14)

                // Right: Speaker Logo + Dots
                HStack(alignment: .center, spacing: 6) {
                    Image(systemName: "speaker.wave.2.fill")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(anyLiveOutput ? p.ink : p.titanium)
                        .help("输出设备（\(onlineOutputs.count) 台在线）")

                    if onlineOutputs.isEmpty {
                        Text("—")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium2)
                            .help("暂无在线输出设备")
                    } else {
                        let outputRows = AudioRouterHelpers.chunked(onlineOutputs, size: 8)
                        VStack(alignment: .leading, spacing: 4) {
                            ForEach(Array(outputRows.enumerated()), id: \.offset) { _, row in
                                HStack(spacing: 4) {
                                    ForEach(row) { output in
                                        let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                                        AudioStatusPulseDot(
                                            isActive: live,
                                            palette: p,
                                            reduceMotion: reduceMotion
                                        )
                                        .help(outputDotTooltip(output))
                                        .accessibilityLabel("\(output.hostShortName) \(output.displayName)")
                                        .accessibilityValue(live ? "使用中" : "未使用")
                                    }
                                }
                            }
                        }
                    }
                }

                Spacer(minLength: 0)
            }
            .padding(.horizontal, 9)
            .padding(.vertical, 7)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                    .fill(hoveringDotStrip ? p.tileHover : p.tile)
            )
            .contentShape(RoundedRectangle(cornerRadius: 11, style: .continuous))
            .onHover { hoveringDotStrip = $0 }
            .onTapGesture {
                onExpand()
            }
            .help("点击展开音频路由详情")
        }
        .onDisappear {
            if isDraggingSlider {
                isDraggingSlider = false
                coordinator.commitCollapsedMasterVolume(Int(sliderValue.rounded()))
            }
        }
    }
}

/// PrecisionSlider-matched classic horizontal volume bar with ZERO scroll-wheel interception
private struct AudioCollapsedMasterSlider: View {
    @Binding var value: Double
    let range: ClosedRange<Double>
    let isEnabled: Bool
    let isInactive: Bool
    let onPreview: (Double) -> Void
    let onEditingChanged: (Bool) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isDragging = false

    private var fraction: CGFloat {
        let span = range.upperBound - range.lowerBound
        guard span > 0 else { return 0 }
        return CGFloat(min(max((value - range.lowerBound) / span, 0), 1))
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)

        GeometryReader { geo in
            let trackHeight: CGFloat = 6
            let thumbSize: CGFloat = isDragging ? 18 : 16
            let usableWidth = max(1, geo.size.width - thumbSize)
            let thumbCenterX = thumbSize / 2 + usableWidth * fraction
            let fillColor: Color = {
                if !isEnabled { return p.titanium2.opacity(0.35) }
                if isInactive && !isDragging { return p.titanium2.opacity(0.55) }
                return p.ink
            }()

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(p.tile)
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                    }
                    .frame(height: trackHeight)

                Capsule()
                    .fill(fillColor)
                    .frame(width: max(trackHeight, thumbCenterX), height: trackHeight)

                Circle()
                    .fill(Color.white)
                    .frame(width: thumbSize, height: thumbSize)
                    .overlay {
                        Circle()
                            .strokeBorder(p.ink.opacity(isEnabled ? 0.18 : 0.08), lineWidth: 0.75)
                    }
                    .shadow(color: Color.black.opacity(isEnabled ? 0.18 : 0.05), radius: 3, x: 0, y: 1.5)
                    .position(x: thumbCenterX, y: geo.size.height / 2)
            }
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { gesture in
                        guard isEnabled else { return }
                        if !isDragging {
                            isDragging = true
                            onEditingChanged(true)
                        }
                        let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                        let newValue = range.lowerBound + Double(ratio) * (range.upperBound - range.lowerBound)
                        value = newValue
                        onPreview(newValue)
                    }
                    .onEnded { _ in
                        guard isDragging else { return }
                        isDragging = false
                        onEditingChanged(false)
                    }
            )
        }
        .frame(height: 24)
        .opacity(isEnabled ? 1.0 : 0.55)
    }
}

private struct AudioStatusPulseDot: View {
    let isActive: Bool
    let palette: AudioRouterPalette
    let reduceMotion: Bool

    @State private var pulseExpanded = false

    var body: some View {
        ZStack {
            if isActive && !reduceMotion {
                Circle()
                    .fill(palette.jade)
                    .frame(width: 6.5, height: 6.5)
                    .scaleEffect(pulseExpanded ? 1.85 : 1.0)
                    .opacity(pulseExpanded ? 0.0 : 0.36)
            }
            Circle()
                .fill(isActive ? palette.jade : palette.steel)
                .frame(width: 6.5, height: 6.5)
                .opacity((isActive && !reduceMotion && pulseExpanded) ? 0.62 : 1.0)
        }
        .frame(width: 10, height: 10)
        .onAppear {
            restartPulseIfNeeded()
        }
        .onChange(of: isActive) { _ in
            restartPulseIfNeeded()
        }
        .onChange(of: reduceMotion) { _ in
            restartPulseIfNeeded()
        }
    }

    private func restartPulseIfNeeded() {
        pulseExpanded = false
        guard isActive && !reduceMotion else { return }
        DispatchQueue.main.async {
            withAnimation(.easeInOut(duration: 1.15).repeatForever(autoreverses: true)) {
                pulseExpanded = true
            }
        }
    }
}

// MARK: - Unified Volume Tile (Sticky Drag Guard, Zero ScrollWheel)

enum AudioRouterVolTileStyle {
    case inline(iconName: String?, muteIconName: String = "speaker.slash", useSolidBackground: Bool = false)
    case hostInline(os: ConnectedHostOS, useSolidBackground: Bool = false)
    case hostCompactVertical(os: ConnectedHostOS)
    case compactVertical
    case tapeGrid(iconName: String, isLive: Bool, hostOS: ConnectedHostOS? = nil)
    case matrixHeader(os: ConnectedHostOS)
    case matrixOutput(iconName: String)
}

struct AudioRouterVolTile: View {
    let label: String
    let accessibilityTitle: String
    var tooltip: String? = nil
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
        case .inline, .hostInline: return 38
        case .compactVertical, .hostCompactVertical: return 38
        case .tapeGrid: return 52
        case .matrixHeader: return 48
        case .matrixOutput: return 46
        }
    }

    private var usesSolidSurface: Bool {
        switch style {
        case .inline(_, _, let solid): return solid
        case .hostInline(_, let solid): return solid
        case .compactVertical, .hostCompactVertical: return true
        default: return false
        }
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
        .help(tooltip ?? "\(accessibilityTitle) · \(muted ? "已静音" : "\(clampedVol)%")")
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

        case .hostInline(let os, _):
            HStack(spacing: 6) {
                if muted {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.titanium2)
                        .frame(width: 19)
                } else {
                    HostOSLogo(os: os, style: .micro, tint: primaryColor)
                }
                Spacer(minLength: 4)
                percentText
                    .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 10)

        case .hostCompactVertical(let os):
            VStack(spacing: 2) {
                if muted {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 11.5, weight: .medium))
                        .foregroundStyle(p.titanium2)
                        .frame(height: 14)
                } else {
                    HostOSLogo(os: os, style: .custom(width: 16), tint: primaryColor)
                }
                percentText
                    .font(.system(size: 12, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 4)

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

        case .tapeGrid(let iconName, let isLive, let hostOS):
            VStack(spacing: 2) {
                HStack(spacing: 4) {
                    if isLive {
                        Circle()
                            .fill(p.jade)
                            .frame(width: 5.5, height: 5.5)
                    } else if let hostOS {
                        HostOSLogo(os: hostOS, style: .custom(width: 14), tint: p.titanium2)
                    }
                    Spacer(minLength: 2)
                    percentText
                        .font(.system(size: 12, weight: .semibold).monospacedDigit())
                        .foregroundStyle(primaryColor)
                        .fixedSize()
                }
                Spacer(minLength: 0)
                Image(systemName: muted ? "speaker.slash" : iconName)
                    .font(.system(size: 17, weight: .medium))
                    .foregroundStyle(primaryColor)
                Spacer(minLength: 1)
            }
            .padding(.horizontal, 9)
            .padding(.vertical, 6)

        case .matrixHeader(let os):
            VStack(spacing: 3) {
                if muted {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.titanium2)
                        .frame(height: 14.5)
                } else {
                    HostOSLogo(os: os, style: .micro, tint: primaryColor)
                }
                percentText
                    .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 4)

        case .matrixOutput(let iconName):
            HStack(spacing: 7) {
                Image(systemName: muted ? "speaker.slash" : iconName)
                    .font(.system(size: 14.5, weight: .medium))
                    .foregroundStyle(primaryColor)
                    .frame(width: 16)

                VStack(alignment: .leading, spacing: 1) {
                    Text(label)
                        .font(.system(size: 12, weight: .semibold))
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
            let phase = (time + Double(i) * 0.29) * (.pi / 0.7)
            let wave = 0.5 * (1.0 + cos(phase))
            return CGFloat(0.35 + 0.65 * wave)
        }
    }
}

// MARK: - Shared Microphone Section (Full-Width Gain Card <-> Dynamic Unified Grid Card)

struct AudioRouterMicSection: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var wasDraggingGain = false
    @State private var dragStartGain: Int?
    @State private var hoveringCard = false
    @State private var hoveringMute = false

    private var activeMic: AudioEndpointDescriptor? {
        coordinator.mics.first(where: { $0.globalId == coordinator.activeMicGlobalId }) ?? coordinator.mics.first
    }

    private var receivingHosts: [AudioMixerHostRow] {
        coordinator.hosts.filter(\.receivesActiveMic)
    }

    private var cardTooltip: String {
        guard let mic = activeMic else { return "未检测到麦克风" }
        let gainDesc = coordinator.micMuted ? "已静音" : "增益 \(coordinator.micVolume)%"
        let sendNames = receivingHosts.map(\.shortName).joined(separator: " + ")
        let sendDesc = sendNames.isEmpty ? "未发送" : "发送至 \(sendNames)"
        return "\(mic.hostShortName) · \(mic.displayName) · \(gainDesc) · \(sendDesc)（横向拖动调增益，点击展开）"
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let outerShape = RoundedRectangle(cornerRadius: 14, style: .continuous)
        let clampedGain = max(0, min(100, coordinator.micVolume))
        let fillFraction: CGFloat = (activeMic == nil || coordinator.micMuted) ? 0 : CGFloat(clampedGain) / 100.0
        let primaryColor = (activeMic == nil || coordinator.micMuted) ? p.titanium2 : p.ink
        let isCapturing = activeMic.map { coordinator.isMicActivelyCapturing($0.globalId) } ?? false

        VStack(alignment: .leading, spacing: 0) {
            // Full-Width 42pt Monochrome Gain Card (Independent Left Mute + Horizontal Drag Gain + Tap Expand)
            GeometryReader { geo in
                let trackWidth = max(105.0, Double(geo.size.width))
                let fillWidth = max(0, geo.size.width * fillFraction)

                ZStack(alignment: .leading) {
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
                                (wasDraggingGain || reduceMotion) ? nil : .easeOut(duration: 0.14),
                                value: fillFraction
                            )
                            .allowsHitTesting(false)
                    }

                    HStack(spacing: 6) {
                        // Independent Left Mute Button
                        Button {
                            coordinator.toggleActiveMicMute()
                        } label: {
                            ZStack(alignment: .topTrailing) {
                                Image(systemName: (activeMic == nil || coordinator.micMuted) ? "mic.slash" : "mic.fill")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(primaryColor)
                                if isCapturing {
                                    Circle()
                                        .fill(p.jade)
                                        .frame(width: 5, height: 5)
                                        .offset(x: 3, y: -2)
                                }
                            }
                            .frame(width: 30, height: 32)
                            .background(
                                Circle().fill(hoveringMute && activeMic != nil ? p.surfaceSolid.opacity(0.8) : Color.clear)
                            )
                            .contentShape(Circle())
                        }
                        .buttonStyle(.plain)
                        .disabled(activeMic == nil)
                        .onHover { hoveringMute = $0 }
                        .help(coordinator.micMuted ? "取消静音当前麦克风" : "静音当前麦克风")
                        .accessibilityLabel(coordinator.micMuted ? "取消静音当前麦克风" : "静音当前麦克风")

                        // Middle + Right Interactive Gain Scrub & Expand Area
                        HStack(spacing: 6) {
                            Text(activeMic?.displayName ?? "无麦克风")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(primaryColor)
                                .lineLimit(1)
                                .truncationMode(.tail)

                            Spacer(minLength: 4)

                            if activeMic != nil {
                                Text("\(clampedGain)%")
                                    .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(primaryColor)
                                    .strikethrough(coordinator.micMuted, color: p.titanium2)
                                    .fixedSize()
                            }

                            // Active receiver micro HostOSLogo badges
                            if !receivingHosts.isEmpty {
                                HStack(spacing: 3) {
                                    ForEach(receivingHosts) { host in
                                        HostOSLogo(
                                            os: AudioRouterHelpers.hostOS(for: host),
                                            style: .custom(width: 15),
                                            tint: p.titanium
                                        )
                                    }
                                }
                                .accessibilityHidden(true)
                            } else {
                                Image(systemName: "slash.circle")
                                    .font(.system(size: 11.5, weight: .medium))
                                    .foregroundStyle(p.titanium2)
                            }

                            Image(systemName: "chevron.down")
                                .font(.system(size: 11.5, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .rotationEffect(.degrees(coordinator.micExpanded ? 180 : 0))
                        }
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                        .contentShape(Rectangle())
                        .gesture(
                            DragGesture(minimumDistance: 0)
                                .onChanged { value in
                                    guard activeMic != nil else { return }
                                    if dragStartGain == nil {
                                        dragStartGain = clampedGain
                                    }
                                    let dx = Double(value.translation.width)
                                    if !wasDraggingGain && abs(dx) >= 4.0 {
                                        wasDraggingGain = true
                                    }
                                    if wasDraggingGain {
                                        let startV = Double(dragStartGain ?? clampedGain)
                                        let delta = dx * 100.0 / max(105.0, trackWidth)
                                        let nextVol = max(0, min(100, Int((startV + delta).rounded())))
                                        coordinator.previewActiveMicVolume(nextVol)
                                    }
                                }
                                .onEnded { value in
                                    let didDrag = wasDraggingGain
                                    let startV = Double(dragStartGain ?? clampedGain)
                                    wasDraggingGain = false
                                    dragStartGain = nil

                                    if didDrag && activeMic != nil {
                                        let dx = Double(value.translation.width)
                                        let delta = dx * 100.0 / max(105.0, trackWidth)
                                        let finalVol = max(0, min(100, Int((startV + delta).rounded())))
                                        coordinator.commitActiveMicVolume(finalVol)
                                    } else {
                                        toggleMicExpanded()
                                    }
                                }
                        )
                    }
                    .padding(.leading, 5)
                    .padding(.trailing, 10)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                }
                .clipShape(outerShape)
            }
            .frame(height: 42)
            .help(cardTooltip)
            .accessibilityLabel(activeMic.map { "麦克风 \($0.displayName)" } ?? "无麦克风")
            .accessibilityValue(coordinator.micMuted ? "静音，\(clampedGain)%" : "\(clampedGain)%")

            // Expanded Dynamic Card: Unified 3-Col Grouped Input Grid + HostOSLogo Send Targets
            if coordinator.micExpanded {
                expandedMicDrawer(p)
                    .transition(.opacity.combined(with: .move(edge: .top)))
            }
        }
        .background(
            (hoveringCard && !wasDraggingGain && !coordinator.micExpanded) ? p.tileHover : p.tile,
            in: outerShape
        )
        .overlay {
            if wasDraggingGain {
                outerShape.strokeBorder(p.ink, lineWidth: 1.5)
            } else {
                outerShape.strokeBorder(p.hairline, lineWidth: 0.5)
            }
        }
        .onHover { hoveringCard = $0 }
    }

    private func toggleMicExpanded() {
        if reduceMotion {
            coordinator.micExpanded.toggle()
        } else {
            withAnimation(.spring(response: 0.26, dampingFraction: 0.86)) {
                coordinator.micExpanded.toggle()
            }
        }
    }

    @ViewBuilder
    private func expandedMicDrawer(_ p: AudioRouterPalette) -> some View {
        let groups = AudioRouterHelpers.groupedMics(coordinator: coordinator)

        VStack(alignment: .leading, spacing: 8) {
            Rectangle()
                .fill(p.hairline)
                .frame(height: 0.5)

            // Input Device 3-Col Grid (Grouped by Physical Host, Unified with Output Cards)
            if groups.isEmpty {
                Text("未检测到麦克风")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.titanium2)
                    .padding(.horizontal, 4)
                    .padding(.vertical, 6)
            } else {
                VStack(alignment: .leading, spacing: 7) {
                    ForEach(groups) { group in
                        HStack(spacing: 5) {
                            HostOSLogo(os: group.hostOS, style: .custom(width: 14), tint: p.titanium)
                            Text(group.hostTitle)
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                            Spacer(minLength: 0)
                        }
                        .padding(.horizontal, 2)

                        let rows = AudioRouterHelpers.chunked(group.items, size: 3)
                        VStack(spacing: 6) {
                            ForEach(Array(rows.enumerated()), id: \.offset) { _, rowItems in
                                HStack(spacing: 6) {
                                    ForEach(rowItems) { mic in
                                        let isSelected = (mic.globalId == activeMic?.globalId)
                                        let isCapturing = coordinator.isMicActivelyCapturing(mic.globalId)
                                        MicDeviceGridCard(
                                            mic: mic,
                                            isSelected: isSelected,
                                            isCapturing: isCapturing
                                        ) {
                                            coordinator.selectActiveMic(globalId: mic.globalId)
                                        }
                                    }
                                    if rowItems.count < 3 {
                                        ForEach(0..<(3 - rowItems.count), id: \.self) { _ in
                                            Color.clear
                                                .frame(maxWidth: .infinity)
                                                .frame(height: 50)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Send Destinations Row (HostOSLogo + Checkmark/Plus Icon Cards)
            if !coordinator.hosts.isEmpty {
                HStack(spacing: 6) {
                    Image(systemName: "paperplane.fill")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(p.titanium)
                        .frame(width: 18)
                        .help("选择接收麦克风音频的主机")

                    ForEach(coordinator.hosts) { host in
                        MicSendHostButton(
                            host: host,
                            os: AudioRouterHelpers.hostOS(for: host),
                            isSelected: host.receivesActiveMic
                        ) {
                            coordinator.toggleMicReceiver(hostId: host.hostId)
                        }
                    }
                }
                .padding(.top, 2)
            }
        }
        .padding(.horizontal, 8)
        .padding(.bottom, 8)
    }
}

private struct MicDeviceGridCard: View {
    let mic: AudioEndpointDescriptor
    let isSelected: Bool
    let isCapturing: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)

        Button(action: action) {
            VStack(spacing: 3) {
                HStack(spacing: 4) {
                    Image(systemName: AudioRouterHelpers.micIconName(for: mic.kind))
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(isSelected ? p.ink : p.titanium)
                    Spacer(minLength: 2)
                    if isCapturing {
                        Circle()
                            .fill(p.jade)
                            .frame(width: 5.5, height: 5.5)
                    } else if isSelected {
                        Circle()
                            .fill(p.ink)
                            .frame(width: 5, height: 5)
                    }
                }
                Spacer(minLength: 0)
                Text(mic.displayName)
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(isSelected ? p.ink : p.titanium)
                    .lineLimit(1)
                    .truncationMode(.tail)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(.horizontal, 8)
            .padding(.vertical, 7)
            .frame(maxWidth: .infinity)
            .frame(height: 50)
            .background(
                isSelected
                    ? p.surfaceSolid
                    : (hovering ? p.tileHover : p.surfaceSolid.opacity(0.72)),
                in: shape
            )
            .overlay {
                if isSelected {
                    shape.strokeBorder(p.ink, lineWidth: 1.5)
                } else {
                    shape.strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .help("\(mic.hostShortName) · \(mic.displayName)\(isCapturing ? " · 使用中" : (isSelected ? " · 当前选中" : ""))")
        .accessibilityLabel("\(mic.hostShortName) \(mic.displayName)")
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }
}

private struct MicSendHostButton: View {
    let host: AudioMixerHostRow
    let os: ConnectedHostOS
    let isSelected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)
        let fgColor = isSelected ? p.inkCapsuleText : p.ink

        Button(action: action) {
            HStack(spacing: 6) {
                HostOSLogo(os: os, style: .badge, tint: fgColor)
                Image(systemName: isSelected ? "checkmark" : "plus")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(fgColor)
            }
            .frame(maxWidth: .infinity)
            .frame(height: 34)
            .background(
                isSelected
                    ? p.inkCapsuleFill
                    : (hovering ? p.tileHover : p.surfaceSolid),
                in: shape
            )
            .overlay {
                if !isSelected {
                    shape.strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .help("发送麦克风音频至 \(host.name)（\(isSelected ? "已开启" : "已关闭")）")
        .accessibilityLabel("发送麦克风至 \(host.name)")
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }
}

// MARK: - Shared Real-Time Output Readout Section (Icon-First)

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
                Image(systemName: "speaker.wave.2")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.titanium)
                    .help("实时有效输出读数")
                    .accessibilityLabel("实时有效输出读数")

                Spacer(minLength: 4)

                if coordinator.aecCurrentlyActive {
                    AudioAecStatusBadge(p: p)
                }
            }

            if routedOutputs.isEmpty {
                HStack(spacing: 5) {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium2)
                    Text("无输出")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium2)
                }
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
        let tooltipBreakdown = connectedHosts.map { host -> String in
            let eff = coordinator.effectiveOutputVolume(outputGlobalId: output.globalId, hostId: host.hostId)
            let isMuted = host.muted || output.muted || output.isSuspendedByDisconnect
            if eff > 0 {
                return "\(host.name) \(eff)%"
            }
            return "\(host.name) \(isMuted ? "静音" : "0%")"
        }.joined(separator: " · ")

        return HStack(alignment: .center, spacing: 8) {
            HStack(spacing: 5) {
                Image(systemName: AudioRouterHelpers.iconName(for: output.kind))
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(live ? p.ink : p.titanium2)
                    .frame(width: 15)
                if live {
                    Circle()
                        .fill(p.jade)
                        .frame(width: 5.5, height: 5.5)
                }
                Text(output.displayName)
                    .font(.system(size: 12, weight: .medium))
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
                    let os = AudioRouterHelpers.hostOS(for: host)

                    HStack(spacing: 4) {
                        HostOSLogo(
                            os: os,
                            style: .custom(width: 15),
                            tint: eff > 0 ? p.titanium : p.titanium2
                        )
                        if eff > 0 {
                            Text("\(eff)%")
                                .font(.system(size: 12.5, weight: .bold).monospacedDigit())
                                .foregroundStyle(p.jadeText)
                        } else if isMuted {
                            Image(systemName: "speaker.slash")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(p.titanium2)
                        } else {
                            Text("0%")
                                .font(.system(size: 12, weight: .medium).monospacedDigit())
                                .foregroundStyle(p.titanium2)
                        }
                    }
                }
            }
            .fixedSize()
        }
        .frame(minHeight: 22)
        .help("\(output.hostShortName) · \(output.displayName) ← \(tooltipBreakdown)")
    }
}
