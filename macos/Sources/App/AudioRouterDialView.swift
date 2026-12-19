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
            // 1. Top Press-and-Drag Output Device Dock (Grouped by Physical Host + Optional < / > Arrows)
            PressDragDialDock(
                groups: groups,
                focusedOutputId: focusedOutput?.globalId,
                isOutputLive: { coordinator.isOutputLive(outputGlobalId: $0) },
                onSelectOutput: { globalId in
                    coordinator.focusedOutputId = globalId
                }
            )

            // 2. Center 168×168 Precision Monochrome Circular Rotary Knob + ±1% Trim Buttons
            ZStack {
                if let output = focusedOutput {
                    let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                    let isMuted = output.muted || output.isSuspendedByDisconnect

                    HStack {
                        DialTrimCircleButton(
                            systemName: "minus",
                            label: "减小音量 1%",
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
                            label: "增大音量 1%",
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
                        hostShortName: output.hostShortName,
                        iconName: AudioRouterHelpers.iconName(for: output.kind),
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

            // 3. Bottom Per-Host Source Volume (HostOSLogo + %) + Route Switch Channels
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
                        let hostOS = AudioRouterHelpers.hostOS(for: host)

                        HStack(spacing: 3) {
                            AudioRouterVolTile(
                                label: host.shortName,
                                accessibilityTitle: host.name,
                                tooltip: "\(host.name) · \(host.muted ? "已静音" : "音源音量 \(host.volume)%")（点击静音，横向拖动调音）",
                                volume: host.volume,
                                muted: host.muted,
                                style: compactChannels
                                    ? .hostCompactVertical(os: hostOS)
                                    : .hostInline(os: hostOS, useSolidBackground: true),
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
                                accessibilityLabel: "\(host.name) 至 \(output?.displayName ?? "")",
                                tooltip: "\(host.name) → \(output?.displayName ?? "当前输出")（\(isConnected ? "已接通，点击断开" : "未接通，点击接通")）"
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

// MARK: - Top Press-and-Drag Dock (Grouped by Physical Host + Left/Right Pagination Arrows)

private struct PressDragDialDock: View {
    let groups: [AudioRouterOutputHostGroup]
    let focusedOutputId: String?
    let isOutputLive: (String) -> Bool
    let onSelectOutput: (String) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var scrollOffset: CGFloat = 0
    @State private var dragStartOffset: CGFloat = 0
    @State private var wasDragging = false

    private static let itemWidth: CGFloat = 56
    private static let itemHeight: CGFloat = 44
    private static let gap: CGFloat = 4
    private static let sepTotalWidth: CGFloat = 5 // 1pt bar + 2pt horizontal margins each side
    private static let arrowButtonWidth: CGFloat = 24
    private static let arrowGap: CGFloat = 4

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
        let step = Self.itemWidth + Self.gap

        GeometryReader { geo in
            let fullInnerWidth = max(1, geo.size.width - 8)
            let needsArrows = metrics.totalWidth > fullInnerWidth + 1
            let viewportWidth = needsArrows
                ? max(1, fullInnerWidth - (Self.arrowButtonWidth + Self.arrowGap) * 2)
                : fullInnerWidth
            let maxOffset = max(0, metrics.totalWidth - viewportWidth)
            let clampedOffset = min(max(scrollOffset, 0), maxOffset)
            let canScrollLeft = clampedOffset > 1
            let canScrollRight = clampedOffset < maxOffset - 1

            HStack(spacing: Self.arrowGap) {
                if needsArrows {
                    DialDockArrowButton(
                        systemName: "chevron.left",
                        tooltip: "查看左侧隐藏设备",
                        isDisabled: !canScrollLeft
                    ) {
                        let next = max(0, clampedOffset - step)
                        if reduceMotion {
                            scrollOffset = next
                        } else {
                            withAnimation(.easeOut(duration: 0.20)) {
                                scrollOffset = next
                            }
                        }
                    }
                }

                HStack(spacing: Self.gap) {
                    ForEach(Array(groups.enumerated()), id: \.element.id) { gIdx, group in
                        if gIdx > 0 && !group.items.isEmpty {
                            Rectangle()
                                .fill(p.hairStrong)
                                .frame(width: 1, height: 28)
                                .padding(.horizontal, 2)
                        }

                        ForEach(group.items) { item in
                            let chosen = (item.globalId == focusedOutputId)
                            let live = isOutputLive(item.globalId)
                            DialDockItemView(
                                output: item,
                                hostOS: group.hostOS,
                                isChosen: chosen,
                                isLive: live
                            )
                            .frame(width: Self.itemWidth, height: Self.itemHeight)
                        }
                    }
                }
                .offset(x: -clampedOffset)
                .frame(width: viewportWidth, height: Self.itemHeight, alignment: .leading)
                .clipped()
                .contentShape(Rectangle())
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
                                let hitX = value.location.x + clampedOffset
                                if let hit = metrics.ranges.first(where: { hitX >= $0.minX && hitX <= $0.maxX }) {
                                    onSelectOutput(hit.globalId)
                                }
                            }
                        }
                )

                if needsArrows {
                    DialDockArrowButton(
                        systemName: "chevron.right",
                        tooltip: "查看右侧隐藏设备",
                        isDisabled: !canScrollRight
                    ) {
                        let next = min(maxOffset, clampedOffset + step)
                        if reduceMotion {
                            scrollOffset = next
                        } else {
                            withAnimation(.easeOut(duration: 0.20)) {
                                scrollOffset = next
                            }
                        }
                    }
                }
            }
            .padding(4)
            .frame(width: geo.size.width, height: 52, alignment: .leading)
            .background(p.tile, in: RoundedRectangle(cornerRadius: 14, style: .continuous))
            .onChange(of: metrics.totalWidth) { _ in
                if scrollOffset > maxOffset {
                    scrollOffset = maxOffset
                }
            }
        }
        .frame(height: 52)
    }
}

private struct DialDockArrowButton: View {
    let systemName: String
    let tooltip: String
    let isDisabled: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 9, style: .continuous)

        Button(action: action) {
            Image(systemName: systemName)
                .font(.system(size: 12, weight: .semibold))
                .foregroundStyle(p.ink)
                .frame(width: 24, height: 44)
                .background(
                    hovering && !isDisabled ? p.surfaceSolid : p.surfaceSolid.opacity(0.62),
                    in: shape
                )
                .overlay {
                    shape.strokeBorder(p.hairline, lineWidth: 0.5)
                }
                .contentShape(shape)
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.28 : 1.0)
        .onHover { hovering = $0 }
        .help(tooltip)
        .accessibilityLabel(tooltip)
    }
}

private struct DialDockItemView: View {
    let output: AudioMixerOutputRow
    let hostOS: ConnectedHostOS
    let isChosen: Bool
    let isLive: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 10, style: .continuous)
        let fgColor = isChosen ? p.ink : p.titanium
        let isMuted = output.muted || output.isSuspendedByDisconnect

        VStack(spacing: 4) {
            Image(systemName: isMuted ? "speaker.slash" : AudioRouterHelpers.iconName(for: output.kind))
                .font(.system(size: 16.5, weight: .medium))
                .foregroundStyle(isMuted ? p.titanium2 : fgColor)

            HostOSLogo(
                os: hostOS,
                style: .custom(width: 14),
                tint: isChosen ? p.titanium : p.titanium2
            )
        }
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
        .overlay(alignment: .topTrailing) {
            if isLive {
                Circle()
                    .fill(p.jade)
                    .frame(width: 5.5, height: 5.5)
                    .padding(.top, 5)
                    .padding(.trailing, 5)
            }
        }
        .onHover { hovering = $0 }
        .help("\(output.hostShortName) · \(output.displayName)（\(isMuted ? "已静音" : "\(output.volume)%")）")
        .accessibilityLabel("\(output.hostShortName) \(output.displayName)")
        .accessibilityValue(isMuted ? "静音" : "\(output.volume)%")
    }
}

// MARK: - Precision 168×168 Monochrome Circular Rotary Knob (71 Radial Ticks + Polar-Angle Drag)

private struct AudioRouterRotaryKnob: View {
    let outputName: String
    let hostShortName: String
    let iconName: String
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
    @State private var dragStartPoint: CGPoint? = nil
    @State private var exactVolume: Double = 0
    @State private var lastAngleDeg: Double? = nil

    private static let centerX: Double = 84.0
    private static let centerY: Double = 84.0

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

                // Center Readout (Big Tabular % + Compact Device Icon)
                VStack(spacing: 3) {
                    HStack(alignment: .firstTextBaseline, spacing: 1) {
                        Text("\(clampedVol)")
                            .font(.system(size: 30, weight: .semibold).monospacedDigit())
                            .foregroundStyle(muted ? p.titanium2 : p.ink)
                            .strikethrough(muted, color: p.titanium2)
                        Text("%")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(muted ? p.titanium2 : p.ink)
                    }
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 13.5, weight: .medium))
                        .foregroundStyle(muted ? p.titanium2 : p.titanium)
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
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { value in
                    guard !isDisabled else { return }
                    let pt = value.location
                    if dragStartPoint == nil {
                        dragStartPoint = pt
                        exactVolume = Double(clampedVol)
                        lastAngleDeg = nil
                    }
                    let startPt = dragStartPoint ?? pt
                    let moveDist = hypot(Double(pt.x - startPt.x), Double(pt.y - startPt.y))
                    if !wasDragging && moveDist >= 4.0 {
                        wasDragging = true
                        onDragBegin()
                    }
                    if wasDragging {
                        let radius = hypot(Double(pt.x) - Self.centerX, Double(pt.y) - Self.centerY)
                        guard radius >= AudioRotaryKnobMath.minCenterRadiusPt else {
                            return
                        }
                        let curAngle = AudioRotaryKnobMath.polarAngleDegrees(
                            x: Double(pt.x),
                            y: Double(pt.y),
                            centerX: Self.centerX,
                            centerY: Self.centerY
                        )
                        if let prevAngle = lastAngleDeg {
                            let delta = AudioRotaryKnobMath.unwrapAngleDeltaDegrees(
                                from: prevAngle,
                                to: curAngle
                            )
                            exactVolume = AudioRotaryKnobMath.applyAngularDelta(
                                currentExactVolume: exactVolume,
                                deltaDegrees: delta
                            )
                            lastAngleDeg = curAngle
                            onPreviewVolume(Int(exactVolume.rounded()))
                        } else {
                            // Zero-jump anchor on first point outside center deadzone after drag threshold
                            lastAngleDeg = curAngle
                        }
                    }
                }
                .onEnded { _ in
                    guard !isDisabled else {
                        wasDragging = false
                        dragStartPoint = nil
                        lastAngleDeg = nil
                        return
                    }
                    let didDrag = wasDragging
                    let finalVol = max(0, min(100, Int(exactVolume.rounded())))
                    wasDragging = false
                    dragStartPoint = nil
                    lastAngleDeg = nil

                    if didDrag {
                        onCommitVolume(finalVol)
                    } else {
                        onTapToggleMute()
                    }
                }
        )
        .help("\(hostShortName) · \(outputName)（\(muted ? "已静音" : "\(clampedVol)%") · 按住绕圆心旋转调音，单击静音）")
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(hostShortName) \(outputName)")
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
        .help(label)
        .accessibilityLabel(label)
    }
}

private struct DialChannelRouteSwitch: View {
    let isConnected: Bool
    let isSilent: Bool
    let isCompact: Bool
    let isDisabled: Bool
    let accessibilityLabel: String
    let tooltip: String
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
        .help(tooltip)
        .accessibilityLabel(accessibilityLabel)
        .accessibilityAddTraits(isConnected ? .isSelected : [])
    }
}
