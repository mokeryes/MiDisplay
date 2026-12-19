import SwiftUI

// MARK: - View 3: 监听转盘（固定高 316 pt）

struct AudioRouterDialView: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private static let viewHeight: CGFloat = 316

    private var focusedOutput: AudioMixerOutputRow? {
        if let found = coordinator.outputs.first(where: { $0.globalId == coordinator.focusedOutputId }) {
            return found
        }
        return coordinator.outputs.first
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let groups = AudioRouterHelpers.groupedOutputs(coordinator: coordinator)
        let compactChannels = coordinator.hosts.count >= 3

        VStack(spacing: 9) {
            // 1. Top Press-and-Drag Output Device Dock (Grouped by Physical Host + 1pt Separator)
            PressDragDialDock(
                groups: groups,
                focusedOutputId: focusedOutput?.globalId,
                isOutputLive: { coordinator.isOutputLive(outputGlobalId: $0) },
                onSelectOutput: { globalId in
                    coordinator.focusedOutputId = globalId
                }
            )

            // 2. Center 168×168 Precision Monochrome Rotary Knob + ±1% Trim Buttons
            ZStack {
                if let output = focusedOutput {
                    let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                    let isMuted = output.muted || output.isSuspendedByDisconnect

                    HStack {
                        DialTrimCircleButton(
                            systemName: "minus",
                            label: "减小音量",
                            isDisabled: isDisabled
                        ) {
                            coordinator.commitOutputVolume(
                                globalId: output.globalId,
                                volume: max(0, output.volume - 1)
                            )
                        }
                        .padding(.leading, 8)

                        Spacer(minLength: 0)

                        DialTrimCircleButton(
                            systemName: "plus",
                            label: "增大音量",
                            isDisabled: isDisabled
                        ) {
                            coordinator.commitOutputVolume(
                                globalId: output.globalId,
                                volume: min(100, output.volume + 1)
                            )
                        }
                        .padding(.trailing, 8)
                    }

                    AudioRouterRotaryKnob(
                        outputName: output.displayName,
                        volume: output.volume,
                        muted: isMuted,
                        isDisabled: isDisabled,
                        onDragBegin: { coordinator.beginOutputDrag() },
                        onTapToggleMute: {
                            coordinator.toggleOutputMute(globalId: output.globalId)
                        },
                        onPreviewVolume: { vol in
                            coordinator.previewOutputVolume(globalId: output.globalId, volume: vol)
                        },
                        onCommitVolume: { vol in
                            coordinator.commitOutputVolume(globalId: output.globalId, volume: vol)
                        }
                    )
                } else {
                    Text("暂无输出设备")
                        .font(.system(size: 13, weight: .medium))
                        .foregroundStyle(p.titanium)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .frame(minHeight: 178)

            // 3. Bottom Per-Host Source Volume + Route Switch Channels
            if !coordinator.hosts.isEmpty {
                HStack(spacing: 6) {
                    ForEach(coordinator.hosts) { host in
                        let output = focusedOutput
                        let isConnected = output?.routedHostIds.contains(host.hostId) ?? false
                        let eff = output.map {
                            coordinator.effectiveOutputVolume(
                                outputGlobalId: $0.globalId,
                                hostId: host.hostId
                            )
                        } ?? 0
                        let routeDisabled = (output == nil) || (output?.isSuspendedByDisconnect == true && output?.isOnline == false)

                        HStack(spacing: 3) {
                            AudioRouterVolTile(
                                label: host.shortName,
                                accessibilityTitle: host.name,
                                volume: host.volume,
                                muted: host.muted,
                                style: compactChannels
                                    ? .compactVertical
                                    : .inline(iconName: nil, useSolidBackground: true),
                                onTapToggleMute: {
                                    coordinator.toggleHostMute(hostId: host.hostId)
                                },
                                onPreviewVolume: { vol in
                                    coordinator.previewHostVolume(hostId: host.hostId, volume: vol)
                                },
                                onCommitVolume: { vol in
                                    coordinator.commitHostVolume(hostId: host.hostId, volume: vol)
                                }
                            )

                            DialChannelRouteSwitch(
                                isConnected: isConnected,
                                isSilent: eff == 0,
                                isCompact: compactChannels,
                                isDisabled: routeDisabled,
                                accessibilityLabel: "\(host.name) 至 \(output?.displayName ?? "")"
                            ) {
                                if let outId = output?.globalId {
                                    coordinator.toggleOutputHostRoute(
                                        outputGlobalId: outId,
                                        hostId: host.hostId
                                    )
                                }
                            }
                        }
                        .padding(3)
                        .background(p.tile, in: RoundedRectangle(cornerRadius: 13, style: .continuous))
                    }
                }
                .frame(height: 44)
            }
        }
        .frame(height: Self.viewHeight)
        .onAppear {
            syncFocusedOutputIfNeeded()
        }
        .onChange(of: coordinator.outputs.map(\.globalId)) { _ in
            syncFocusedOutputIfNeeded()
        }
    }

    private func syncFocusedOutputIfNeeded() {
        guard !coordinator.outputs.isEmpty else { return }
        if !coordinator.outputs.contains(where: { $0.globalId == coordinator.focusedOutputId }) {
            coordinator.focusedOutputId = coordinator.outputs[0].globalId
        }
    }
}

// MARK: - Top Press-and-Drag Dock (Grouped by Physical Host)

private struct PressDragDialDock: View {
    let groups: [AudioRouterOutputHostGroup]
    let focusedOutputId: String?
    let isOutputLive: (String) -> Bool
    let onSelectOutput: (String) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var scrollOffset: CGFloat = 0
    @State private var dragStartOffset: CGFloat = 0
    @State private var wasDragging = false

    private static let itemWidth: CGFloat = 78
    private static let itemHeight: CGFloat = 44
    private static let gap: CGFloat = 4
    private static let sepTotalWidth: CGFloat = 5 // 1pt bar + 2pt horizontal margins each side

    private struct DockHitRange {
        let globalId: String
        let minX: CGFloat
        let maxX: CGFloat
    }

    private var layoutMetrics: (totalWidth: CGFloat, ranges: [DockHitRange]) {
        var x: CGFloat = 0
        var ranges: [DockHitRange] = []
        var firstElement = true

        for (gIdx, group) in groups.enumerated() {
            if gIdx > 0 && !group.items.isEmpty {
                if !firstElement { x += Self.gap }
                x += Self.sepTotalWidth
                firstElement = false
            }
            for item in group.items {
                if !firstElement { x += Self.gap }
                let start = x
                let end = start + Self.itemWidth
                ranges.append(DockHitRange(globalId: item.globalId, minX: start, maxX: end))
                x = end
                firstElement = false
            }
        }
        return (x, ranges)
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let metrics = layoutMetrics

        GeometryReader { geo in
            let innerWidth = max(1, geo.size.width - 8)
            let maxOffset = max(0, metrics.totalWidth - innerWidth)
            let clampedOffset = min(max(scrollOffset, 0), maxOffset)

            HStack(spacing: Self.gap) {
                ForEach(Array(groups.enumerated()), id: \.element.id) { gIdx, group in
                    if gIdx > 0 && !group.items.isEmpty {
                        Rectangle()
                            .fill(p.hairStrong)
                            .frame(width: 1, height: 30)
                            .padding(.horizontal, 2)
                    }

                    ForEach(group.items) { item in
                        let chosen = (item.globalId == focusedOutputId)
                        let live = isOutputLive(item.globalId)
                        DialDockItemView(
                            output: item,
                            isChosen: chosen,
                            isLive: live
                        )
                        .frame(width: Self.itemWidth, height: Self.itemHeight)
                    }
                }
            }
            .offset(x: -clampedOffset)
            .frame(width: innerWidth, height: Self.itemHeight, alignment: .leading)
            .clipped()
            .padding(4)
            .background(p.tile, in: RoundedRectangle(cornerRadius: 14, style: .continuous))
            .contentShape(RoundedRectangle(cornerRadius: 14, style: .continuous))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        guard maxOffset > 0 else { return }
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
                            let hitX = (value.location.x - 4) + clampedOffset
                            if let hit = metrics.ranges.first(where: { hitX >= $0.minX && hitX <= $0.maxX }) {
                                onSelectOutput(hit.globalId)
                            }
                        }
                    }
            )
            .onChange(of: metrics.totalWidth) { _ in
                if scrollOffset > maxOffset {
                    scrollOffset = maxOffset
                }
            }
        }
        .frame(height: 52)
    }
}

private struct DialDockItemView: View {
    let output: AudioMixerOutputRow
    let isChosen: Bool
    let isLive: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)

        VStack(spacing: 2) {
            Image(systemName: AudioRouterHelpers.iconName(for: output.kind))
                .font(.system(size: 14, weight: .medium))
            HStack(spacing: 4) {
                if isLive {
                    Circle()
                        .fill(p.jade)
                        .frame(width: 5, height: 5)
                }
                Text(output.displayName)
                    .font(.system(size: 12, weight: .semibold))
                    .lineLimit(1)
                    .truncationMode(.tail)
            }
        }
        .foregroundStyle(isChosen ? p.ink : p.titanium)
        .padding(.horizontal, 6)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background {
            if isChosen {
                shape
                    .fill(p.surfaceSolid)
                    .shadow(color: Color.black.opacity(0.08), radius: 3, x: 0, y: 2)
            } else if hovering {
                shape.fill(p.tileHover)
            }
        }
        .onHover { hovering = $0 }
        .help("\(output.hostShortName) · \(output.displayName)")
    }
}

// MARK: - Precision 168×168 Monochrome Rotary Knob (71 Radial Ticks)

private struct AudioRouterRotaryKnob: View {
    let outputName: String
    let volume: Int
    let muted: Bool
    let isDisabled: Bool
    let onDragBegin: () -> Void
    let onTapToggleMute: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var wasDragging = false
    @State private var lockedAxis: Axis? = nil
    @State private var dragStartVolume: Int? = nil

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let clampedVol = max(0, min(100, volume))
        let angleDeg = Double(clampedVol) * 2.8 - 140.0

        ZStack {
            // 71 Radial Ticks (i = 0...70, deg = i * 4 - 140)
            Canvas { ctx, size in
                let center = CGPoint(x: size.width * 0.5, y: size.height * 0.5)
                let outerR: CGFloat = 81.0

                for i in 0...70 {
                    let deg = Double(i) * 4.0 - 140.0
                    let isMajor = (i % 5 == 0)
                    let tickLen: CGFloat = isMajor ? 10.0 : 5.5
                    let lineWidth: CGFloat = isMajor ? 2.1 : 1.35
                    let lit = (deg <= angleDeg) && !muted

                    let rad = (deg - 90.0) * .pi / 180.0
                    let cosA = CGFloat(cos(rad))
                    let sinA = CGFloat(sin(rad))

                    let startPt = CGPoint(x: center.x + outerR * cosA, y: center.y + outerR * sinA)
                    let endPt = CGPoint(
                        x: center.x + (outerR - tickLen) * cosA,
                        y: center.y + (outerR - tickLen) * sinA
                    )

                    var path = Path()
                    path.move(to: startPt)
                    path.addLine(to: endPt)
                    ctx.stroke(
                        path,
                        with: .color(lit ? p.ink : p.steel),
                        style: StrokeStyle(lineWidth: lineWidth, lineCap: .round)
                    )
                }
            }
            .frame(width: 168, height: 168)
            .allowsHitTesting(false)

            // Inner 122×122 Machined Metallic Face
            ZStack {
                Circle()
                    .fill(
                        LinearGradient(
                            colors: [p.knobTop, p.knobBottom],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        )
                    )
                    .overlay {
                        Circle()
                            .strokeBorder(p.hairline, lineWidth: 1)
                    }
                    .shadow(color: Color.black.opacity(p.isDark ? 0.32 : 0.10), radius: 6, x: 0, y: 5)

                Circle()
                    .fill(
                        AngularGradient(
                            colors: [p.knobTop, p.tile, p.knobTop, p.tile, p.knobTop],
                            center: .center,
                            angle: .degrees(20)
                        )
                    )
                    .padding(5)
                    .overlay {
                        Circle()
                            .strokeBorder(p.hairline, lineWidth: 1)
                            .padding(5)
                    }

                // Rotating Pointer Needle
                VStack {
                    Capsule()
                        .fill(muted ? p.titanium2 : p.ink)
                        .frame(width: 3, height: 9)
                        .padding(.top, 7)
                    Spacer(minLength: 0)
                }
                .frame(width: 122, height: 122)
                .rotationEffect(.degrees(angleDeg))
                .animation(
                    (wasDragging || reduceMotion) ? nil : .easeOut(duration: 0.2),
                    value: angleDeg
                )

                // Center Readout
                VStack(spacing: 1) {
                    HStack(alignment: .firstTextBaseline, spacing: 1) {
                        Text("\(clampedVol)")
                            .font(.system(size: 30, weight: .semibold).monospacedDigit())
                            .foregroundStyle(muted ? p.titanium2 : p.ink)
                            .strikethrough(muted, color: p.titanium2)
                        Text("%")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(muted ? p.titanium2 : p.ink)
                    }
                    Text(muted ? "静音" : outputName)
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                        .truncationMode(.tail)
                        .frame(maxWidth: 94)
                }
            }
            .frame(width: 122, height: 122)
            .overlay {
                if wasDragging {
                    Circle().strokeBorder(p.ink, lineWidth: 1.5)
                }
            }
        }
        .frame(width: 168, height: 168)
        .opacity(isDisabled ? 0.5 : 1.0)
        .contentShape(Circle())
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { value in
                    guard !isDisabled else { return }
                    if dragStartVolume == nil {
                        dragStartVolume = clampedVol
                    }
                    let dx = Double(value.translation.width)
                    let dy = Double(-value.translation.height)
                    if !wasDragging && hypot(dx, dy) >= 4.0 {
                        wasDragging = true
                        lockedAxis = abs(dx) > abs(dy) ? .horizontal : .vertical
                        onDragBegin()
                    }
                    if wasDragging {
                        let delta = (lockedAxis == .horizontal ? dx : dy) / 1.5
                        let nextVol = max(0, min(100, Int((Double(dragStartVolume ?? clampedVol) + delta).rounded())))
                        onPreviewVolume(nextVol)
                    }
                }
                .onEnded { value in
                    guard !isDisabled else {
                        wasDragging = false
                        lockedAxis = nil
                        dragStartVolume = nil
                        return
                    }
                    let didDrag = wasDragging
                    let axis = lockedAxis
                    let startV = Double(dragStartVolume ?? clampedVol)
                    wasDragging = false
                    lockedAxis = nil
                    dragStartVolume = nil

                    if didDrag {
                        let dx = Double(value.translation.width)
                        let dy = Double(-value.translation.height)
                        let delta = (axis == .horizontal ? dx : dy) / 1.5
                        let finalVol = max(0, min(100, Int((startV + delta).rounded())))
                        onCommitVolume(finalVol)
                    } else {
                        onTapToggleMute()
                    }
                }
        )
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(outputName)
        .accessibilityValue(muted ? "静音，\(clampedVol)%" : "\(clampedVol)%")
        .accessibilityAddTraits(.isButton)
    }
}

private struct DialTrimCircleButton: View {
    let systemName: String
    let label: String
    let isDisabled: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)

        Button(action: action) {
            Image(systemName: systemName)
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundStyle(p.ink)
                .frame(width: 32, height: 32)
                .background(
                    Circle().fill(hovering && !isDisabled ? p.tileHover : p.tile)
                )
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.42 : 1.0)
        .onHover { hovering = $0 }
        .accessibilityLabel(label)
    }
}

private struct DialChannelRouteSwitch: View {
    let isConnected: Bool
    let isSilent: Bool
    let isCompact: Bool
    let isDisabled: Bool
    let accessibilityLabel: String
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)

        Button(action: action) {
            ZStack {
                if isConnected {
                    AudioRouterSignalBars(isSilent: isSilent)
                        .foregroundStyle(p.inkCapsuleText)
                } else {
                    Image(systemName: "power")
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(p.titanium2)
                }
            }
            .frame(width: isCompact ? 30 : 36, height: 38)
            .background(
                isConnected
                    ? p.inkCapsuleFill
                    : (hovering && !isDisabled ? p.tileHover : Color.clear),
                in: shape
            )
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.45 : 1.0)
        .onHover { hovering = $0 }
        .accessibilityLabel(accessibilityLabel)
        .accessibilityAddTraits(isConnected ? .isSelected : [])
    }
}
