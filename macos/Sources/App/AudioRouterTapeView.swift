import SwiftUI

// MARK: - View 1: 场景磁带（无「写入」按钮、无底部预设行、输出最多 3 列自然换行）

struct AudioRouterTapeView: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var isFlipped = false
    @State private var pickingOutputId: String? = nil
    @State private var hoveringFlip = false

    private var liveCount: Int {
        AudioRouterHelpers.activeLiveOutputCount(coordinator: coordinator)
    }

    private var outputChunksOfThree: [[AudioMixerOutputRow]] {
        AudioRouterHelpers.chunked(coordinator.outputs, size: 3)
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)

        ZStack {
            VStack(alignment: .leading, spacing: 9) {
                // 1. Top Host Source Bar (HostOSLogo + % tiles, 38 pt)
                if !coordinator.hosts.isEmpty {
                    HStack(spacing: 6) {
                        ForEach(coordinator.hosts) { host in
                            let os = AudioRouterHelpers.hostOS(for: host)
                            AudioRouterVolTile(
                                label: host.shortName,
                                accessibilityTitle: host.name,
                                tooltip: "\(host.name) · \(host.muted ? "已静音" : "音源音量 \(host.volume)%")（点击静音，横向拖动调音）",
                                volume: host.volume,
                                muted: host.muted,
                                style: .hostInline(os: os, useSolidBackground: false),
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
                        }
                    }
                    .frame(height: 38)
                }

                // 2. Tape Control Bar (Icon-First Status + Pure Icon Flip Capsule)
                HStack(alignment: .center, spacing: 8) {
                    HStack(spacing: 5) {
                        Circle()
                            .fill(liveCount > 0 ? p.jade : p.steel)
                            .frame(width: 6, height: 6)
                        Image(systemName: isFlipped ? "arrow.2.squarepath" : "speaker.wave.2.fill")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(p.titanium)
                        Text("\(liveCount)")
                            .font(.system(size: 12, weight: .semibold).monospacedDigit())
                            .foregroundStyle(p.titanium)
                    }
                    .padding(.leading, 2)
                    .help(
                        isFlipped
                            ? "编辑模式 · 为各输出设备选择接入的音源主机"
                            : (liveCount > 0 ? "当前 \(liveCount) 台设备正在输出音频" : "当前暂无活跃输出")
                    )

                    Spacer(minLength: 6)

                    Button {
                        toggleFlip()
                    } label: {
                        Image(systemName: isFlipped ? "checkmark" : "arrow.2.squarepath")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(isFlipped ? p.inkCapsuleText : p.ink)
                            .frame(width: 34, height: 28)
                            .background(
                                Capsule().fill(
                                    isFlipped
                                        ? p.inkCapsuleFill
                                        : (hoveringFlip ? p.tileHover : p.tile)
                                )
                            )
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                    .onHover { hoveringFlip = $0 }
                    .help(isFlipped ? "完成编辑" : "编辑音频线路")
                    .accessibilityLabel(isFlipped ? "完成编辑音频线路" : "编辑音频线路")
                }

                // 3. Front (Cassette + 3-Col Icon-First Output Grid) or Back (Grouped Routing Editor)
                if isFlipped {
                    backRoutingEditor(p)
                } else {
                    frontCassetteAndGrid(p)
                }
            }

            // Frosted Source Picker Sheet Overlay
            if let outId = pickingOutputId,
               let output = coordinator.outputs.first(where: { $0.globalId == outId }) {
                sourcePickerSheet(p, output: output)
                    .transition(.opacity)
            }
        }
        .clipped()
    }

    private func toggleFlip() {
        pickingOutputId = nil
        if reduceMotion {
            isFlipped.toggle()
        } else {
            withAnimation(.easeOut(duration: 0.22)) {
                isFlipped.toggle()
            }
        }
    }

    // MARK: - Front Side

    private func frontCassetteAndGrid(_ p: AudioRouterPalette) -> some View {
        VStack(alignment: .leading, spacing: 9) {
            Button {
                toggleFlip()
            } label: {
                CassetteCanvasView(liveCount: liveCount, reduceMotion: reduceMotion)
                    .frame(maxWidth: .infinity)
                    .frame(height: 142)
                    .contentShape(RoundedRectangle(cornerRadius: 15, style: .continuous))
            }
            .buttonStyle(.plain)
            .help("点击翻面编辑音频线路")
            .accessibilityLabel("翻面编辑线路")

            // Static 3-column icon-first output grid (deterministic offscreen measurement)
            if coordinator.outputs.isEmpty {
                Text("暂无输出设备")
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(p.titanium)
                    .frame(maxWidth: .infinity, minHeight: 52)
            } else {
                VStack(spacing: 6) {
                    ForEach(Array(outputChunksOfThree.enumerated()), id: \.offset) { _, rowItems in
                        HStack(spacing: 6) {
                            ForEach(rowItems) { output in
                                let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                                let isMuted = output.muted || output.isSuspendedByDisconnect
                                let hostOS = AudioRouterHelpers.hostOS(
                                    forHostId: output.descriptor.hostId,
                                    hosts: coordinator.hosts
                                )
                                AudioRouterVolTile(
                                    label: output.displayName,
                                    accessibilityTitle: "\(output.hostShortName) \(output.displayName)",
                                    tooltip: "\(output.hostShortName) · \(output.displayName) · \(isMuted ? "已静音" : "\(output.volume)%")（点击静音，横向拖动调音）",
                                    volume: output.volume,
                                    muted: isMuted,
                                    style: .tapeGrid(
                                        iconName: AudioRouterHelpers.iconName(for: output.kind),
                                        isLive: live,
                                        hostOS: hostOS
                                    ),
                                    isDisabled: output.isSuspendedByDisconnect && !output.isOnline,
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
                            }
                            if rowItems.count < 3 {
                                ForEach(0..<(3 - rowItems.count), id: \.self) { _ in
                                    Color.clear
                                        .frame(maxWidth: .infinity)
                                        .frame(height: 52)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // MARK: - Back Side (Grouped Output Routing Editor)

    private func backRoutingEditor(_ p: AudioRouterPalette) -> some View {
        let groups = AudioRouterHelpers.groupedOutputs(coordinator: coordinator)
        // Compute deterministic height capped at 224 pt so offscreen popover measurement never jitters
        let estimatedHeight = CGFloat(groups.count) * 26 + CGFloat(coordinator.outputs.count) * 44
        let editorHeight = max(84, min(224, estimatedHeight))

        return ScrollView(.vertical, showsIndicators: true) {
            VStack(alignment: .leading, spacing: 6) {
                if groups.isEmpty {
                    Text("暂无输出设备")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 20)
                } else {
                    ForEach(Array(groups.enumerated()), id: \.element.id) { gIdx, group in
                        HStack(spacing: 5) {
                            HostOSLogo(os: group.hostOS, style: .custom(width: 14), tint: p.titanium)
                            Text(group.hostTitle)
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                            Spacer(minLength: 0)
                        }
                        .padding(.top, gIdx == 0 ? 0 : 4)
                        .padding(.horizontal, 2)

                        ForEach(group.items) { output in
                            TapeEditOutputRow(
                                output: output,
                                hosts: coordinator.hosts,
                                onDragBegin: { coordinator.beginOutputDrag() },
                                onTapToggleMute: {
                                    coordinator.toggleOutputMute(globalId: output.globalId)
                                },
                                onPreviewVolume: { vol in
                                    coordinator.previewOutputVolume(globalId: output.globalId, volume: vol)
                                },
                                onCommitVolume: { vol in
                                    coordinator.commitOutputVolume(globalId: output.globalId, volume: vol)
                                },
                                onPickSources: {
                                    if reduceMotion {
                                        pickingOutputId = output.globalId
                                    } else {
                                        withAnimation(.easeOut(duration: 0.16)) {
                                            pickingOutputId = output.globalId
                                        }
                                    }
                                }
                            )
                        }
                    }
                }
            }
            .padding(.trailing, 2)
        }
        .frame(height: editorHeight)
    }

    // MARK: - Source Picker Overlay Sheet

    private func sourcePickerSheet(_ p: AudioRouterPalette, output: AudioMixerOutputRow) -> some View {
        let shape = RoundedRectangle(cornerRadius: 16, style: .continuous)
        let routedSet = Set(output.routedHostIds)

        return VStack(alignment: .leading, spacing: 11) {
            HStack(spacing: 7) {
                Image(systemName: AudioRouterHelpers.iconName(for: output.kind))
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(p.ink)
                Text(output.displayName)
                    .font(.system(size: 15, weight: .bold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.tail)
                Spacer(minLength: 0)
            }

            VStack(spacing: 6) {
                ForEach(coordinator.hosts) { host in
                    let isOn = routedSet.contains(host.hostId)
                    TapeSheetHostChoiceRow(
                        title: host.name,
                        hostOS: AudioRouterHelpers.hostOS(for: host),
                        isSelected: isOn
                    ) {
                        coordinator.toggleOutputHostRoute(
                            outputGlobalId: output.globalId,
                            hostId: host.hostId
                        )
                    }
                }
            }

            HStack(spacing: 7) {
                Button {
                    coordinator.disconnectAllOutputRoutes(outputGlobalId: output.globalId)
                    pickingOutputId = nil
                } label: {
                    Text("断开")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .frame(maxWidth: .infinity)
                        .frame(height: 36)
                        .background(p.tile, in: RoundedRectangle(cornerRadius: 11, style: .continuous))
                        .contentShape(RoundedRectangle(cornerRadius: 11, style: .continuous))
                }
                .buttonStyle(.plain)

                Button {
                    pickingOutputId = nil
                } label: {
                    Text("完成")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.inkCapsuleText)
                        .frame(maxWidth: .infinity)
                        .frame(height: 36)
                        .background(p.inkCapsuleFill, in: RoundedRectangle(cornerRadius: 11, style: .continuous))
                        .contentShape(RoundedRectangle(cornerRadius: 11, style: .continuous))
                }
                .buttonStyle(.plain)
            }
            .padding(.top, 2)
        }
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background {
            shape
                .fill(.ultraThinMaterial)
                .overlay {
                    shape.fill(p.surface.opacity(0.86))
                }
        }
        .overlay {
            shape.strokeBorder(p.hairStrong, lineWidth: 0.5)
        }
        .clipShape(shape)
    }
}

// MARK: - Tape Back-Side Edit Row

private struct TapeEditOutputRow: View {
    let output: AudioMixerOutputRow
    let hosts: [AudioMixerHostRow]
    let onDragBegin: () -> Void
    let onTapToggleMute: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void
    let onPickSources: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hoveringPick = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let routedSet = Set(output.routedHostIds)
        let connectedHosts = hosts.filter { routedSet.contains($0.hostId) }
        let joined = AudioRouterHelpers.joinedRoutedHostNames(
            routedHostIds: output.routedHostIds,
            hosts: hosts,
            separator: " + "
        )
        let isEmpty = connectedHosts.isEmpty
        let isMuted = output.muted || output.isSuspendedByDisconnect

        HStack(spacing: 6) {
            AudioRouterVolTile(
                label: output.displayName,
                accessibilityTitle: "\(output.hostShortName) \(output.displayName)",
                tooltip: "\(output.hostShortName) · \(output.displayName) · \(isMuted ? "已静音" : "\(output.volume)%")",
                volume: output.volume,
                muted: isMuted,
                style: .inline(
                    iconName: AudioRouterHelpers.iconName(for: output.kind),
                    muteIconName: "speaker.slash",
                    useSolidBackground: false
                ),
                isDisabled: output.isSuspendedByDisconnect && !output.isOnline,
                onDragBegin: onDragBegin,
                onTapToggleMute: onTapToggleMute,
                onPreviewVolume: onPreviewVolume,
                onCommitVolume: onCommitVolume
            )

            Button(action: onPickSources) {
                HStack(spacing: 5) {
                    if isEmpty {
                        Image(systemName: "plus")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(p.titanium2)
                    } else {
                        HStack(spacing: 4) {
                            ForEach(connectedHosts) { host in
                                HostOSLogo(
                                    os: AudioRouterHelpers.hostOS(for: host),
                                    style: .custom(width: 16),
                                    tint: p.ink
                                )
                            }
                        }
                    }
                    Spacer(minLength: 2)
                    Image(systemName: "chevron.down")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(isEmpty ? p.titanium2 : p.titanium)
                }
                .padding(.horizontal, 10)
                .frame(width: 82, height: 38)
                .background(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .fill(hoveringPick ? p.tileHover : p.tile)
                )
                .contentShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
            }
            .buttonStyle(.plain)
            .onHover { hoveringPick = $0 }
            .disabled(output.isSuspendedByDisconnect && !output.isOnline)
            .help(isEmpty ? "为 \(output.displayName) 选择接入音源" : "\(output.displayName) 已接入：\(joined) · 点击修改")
            .accessibilityLabel("\(output.displayName) 接入音源：\(isEmpty ? "未连接" : joined)")
        }
        .frame(height: 38)
    }
}

private struct TapeSheetHostChoiceRow: View {
    let title: String
    let hostOS: ConnectedHostOS
    let isSelected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
        let fg = isSelected ? p.inkCapsuleText : p.ink

        Button(action: action) {
            HStack(spacing: 8) {
                HostOSLogo(os: hostOS, style: .micro, tint: fg)
                Text(title)
                    .font(.system(size: 13, weight: .semibold))
                    .lineLimit(1)
                Spacer(minLength: 4)
                Image(systemName: isSelected ? "checkmark" : "plus")
                    .font(.system(size: 13, weight: .semibold))
            }
            .foregroundStyle(fg)
            .padding(.horizontal, 13)
            .frame(maxWidth: .infinity)
            .frame(height: 40)
            .background(
                isSelected ? p.inkCapsuleFill : (hovering ? p.tileHover : p.tile),
                in: shape
            )
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
    }
}

// MARK: - Vector Cassette Canvas (310 × 160 Exact Mockup Proportions, 7s/rev Reels)

private struct CassetteCanvasView: View {
    let liveCount: Int
    let reduceMotion: Bool

    var body: some View {
        if liveCount > 0 && !reduceMotion {
            TimelineView(.animation(minimumInterval: 1.0 / 30.0)) { context in
                let sec = context.date.timeIntervalSinceReferenceDate
                let angleRad = (sec.truncatingRemainder(dividingBy: 7.0) / 7.0) * 2.0 * .pi
                drawCassette(reelAngleRad: angleRad)
            }
        } else {
            drawCassette(reelAngleRad: 0)
        }
    }

    private func drawCassette(reelAngleRad: Double) -> some View {
        Canvas { ctx, size in
            let scale = min(size.width / 310.0, size.height / 160.0)
            let dx = (size.width - 310.0 * scale) * 0.5
            let dy = (size.height - 160.0 * scale) * 0.5
            ctx.translateBy(x: dx, y: dy)
            ctx.scaleBy(x: scale, y: scale)

            // Outer obsidian shell
            let outerRect = RoundedRectangle(cornerRadius: 16, style: .continuous)
                .path(in: CGRect(x: 2, y: 2, width: 306, height: 156))
            ctx.fill(outerRect, with: .color(Color(hex: 0x18191D)))

            // Inner shell with rim stroke
            let innerRect = RoundedRectangle(cornerRadius: 14, style: .continuous)
                .path(in: CGRect(x: 4, y: 3, width: 302, height: 151))
            ctx.fill(innerRect, with: .color(Color(hex: 0x2E2F36)))
            ctx.stroke(innerRect, with: .color(Color(hex: 0x55565E)), lineWidth: 1.0)

            // Cream label
            let labelRect = RoundedRectangle(cornerRadius: 10, style: .continuous)
                .path(in: CGRect(x: 19, y: 13, width: 272, height: 109))
            ctx.fill(labelRect, with: .color(Color(hex: 0xF2F1ED)))

            // Label horizontal decorative stripes
            let stripeColor = Color(hex: 0xB2B3B9)
            ctx.fill(Path(CGRect(x: 19, y: 88, width: 272, height: 6)), with: .color(stripeColor))
            ctx.fill(Path(CGRect(x: 19, y: 97, width: 272, height: 3.5)), with: .color(stripeColor))
            ctx.fill(Path(CGRect(x: 19, y: 103.5, width: 272, height: 2)), with: .color(stripeColor))

            // Status dot + labels
            let dotColor = liveCount > 0 ? Color(hex: 0x1A9E6F) : Color(hex: 0x9C9CA3)
            ctx.fill(Path(ellipseIn: CGRect(x: 31, y: 26, width: 8, height: 8)), with: .color(dotColor))

            let statusText = Text(liveCount > 0 ? "\(liveCount) 路输出中" : "已静音")
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundColor(Color(hex: 0x1C1D21))
            ctx.draw(statusText, at: CGPoint(x: 46, y: 30), anchor: .leading)

            let brandText = Text("MiDisplay")
                .font(.system(size: 12, weight: .semibold))
                .foregroundColor(Color(hex: 0x63636A))
            ctx.draw(brandText, at: CGPoint(x: 278, y: 30), anchor: .trailing)

            // Dark tape window capsule
            let windowPill = RoundedRectangle(cornerRadius: 29, style: .continuous)
                .path(in: CGRect(x: 46, y: 46, width: 218, height: 58))
            ctx.fill(windowPill, with: .color(Color(hex: 0x1D1E23)))
            ctx.stroke(windowPill, with: .color(Color(hex: 0xA6A7AE)), lineWidth: 1.8)

            // Clipped center tape window + 15 white ticks
            let winClip = RoundedRectangle(cornerRadius: 5, style: .continuous)
                .path(in: CGRect(x: 113, y: 61, width: 84, height: 28))
            ctx.drawLayer { layerCtx in
                layerCtx.clip(to: winClip)
                layerCtx.fill(Path(CGRect(x: 113, y: 61, width: 84, height: 28)), with: .color(Color(hex: 0xC7C8CC)))
                layerCtx.fill(Path(ellipseIn: CGRect(x: 80 - 54, y: 75 - 54, width: 108, height: 108)), with: .color(Color(hex: 0x3E3F46)))
                layerCtx.fill(Path(ellipseIn: CGRect(x: 230 - 43, y: 75 - 43, width: 86, height: 86)), with: .color(Color(hex: 0x3E3F46)))

                var ticksPath = Path()
                for i in 0..<15 {
                    let tx = 120.0 + 5.0 * Double(i)
                    let th = (i % 2 == 1) ? 4.0 : 7.0
                    ticksPath.move(to: CGPoint(x: tx, y: 62))
                    ticksPath.addLine(to: CGPoint(x: tx, y: 62 + th))
                }
                layerCtx.stroke(ticksPath, with: .color(.white), lineWidth: 1.2)
            }

            // Left & right spindles
            drawSpindle(in: &ctx, cx: 80, cy: 77, angleRad: reelAngleRad)
            drawSpindle(in: &ctx, cx: 230, cy: 77, angleRad: reelAngleRad)

            // Bottom trapezoid
            var trap = Path()
            trap.move(to: CGPoint(x: 58, y: 153))
            trap.addLine(to: CGPoint(x: 68, y: 130))
            trap.addLine(to: CGPoint(x: 242, y: 130))
            trap.addLine(to: CGPoint(x: 252, y: 153))
            trap.closeSubpath()
            ctx.fill(trap, with: .color(Color(hex: 0x25262B)))
            ctx.stroke(trap, with: .color(Color(hex: 0x45464D)), lineWidth: 1.0)

            // Bottom alignment cutouts
            let holeColor = Color(hex: 0x15161B)
            ctx.fill(Path(ellipseIn: CGRect(x: 86 - 5.5, y: 144 - 5.5, width: 11, height: 11)), with: .color(holeColor))
            ctx.fill(Path(ellipseIn: CGRect(x: 224 - 5.5, y: 144 - 5.5, width: 11, height: 11)), with: .color(holeColor))
            ctx.fill(
                RoundedRectangle(cornerRadius: 2, style: .continuous)
                    .path(in: CGRect(x: 112, y: 139, width: 10, height: 8)),
                with: .color(holeColor)
            )
            ctx.fill(
                RoundedRectangle(cornerRadius: 2, style: .continuous)
                    .path(in: CGRect(x: 188, y: 139, width: 10, height: 8)),
                with: .color(holeColor)
            )

            // 5 Screws
            for pt in [(13.0, 13.0), (297.0, 13.0), (13.0, 144.0), (297.0, 144.0), (155.0, 141.0)] {
                drawScrew(in: &ctx, cx: pt.0, cy: pt.1)
            }
        }
        .shadow(color: Color.black.opacity(0.11), radius: 4, x: 0, y: 4)
    }

    private func drawSpindle(in ctx: inout GraphicsContext, cx: CGFloat, cy: CGFloat, angleRad: Double) {
        let outer = Path(ellipseIn: CGRect(x: cx - 22, y: cy - 22, width: 44, height: 44))
        ctx.fill(outer, with: .color(Color(hex: 0x525359)))
        ctx.stroke(outer, with: .color(Color(hex: 0x8F9097)), lineWidth: 1.0)

        let ring = Path(ellipseIn: CGRect(x: cx - 19, y: cy - 19, width: 38, height: 38))
        ctx.fill(ring, with: .color(Color(hex: 0xEFEFF1)))

        ctx.drawLayer { reelCtx in
            reelCtx.translateBy(x: cx, y: cy)
            reelCtx.rotate(by: .radians(angleRad))

            let hub = Path(ellipseIn: CGRect(x: -13, y: -13, width: 26, height: 26))
            reelCtx.fill(hub, with: .color(Color(hex: 0x25262C)))

            for j in 0..<6 {
                reelCtx.drawLayer { toothCtx in
                    toothCtx.rotate(by: .degrees(Double(j) * 60.0))
                    toothCtx.fill(Path(CGRect(x: -2, y: -15, width: 4, height: 7)), with: .color(Color(hex: 0xEFEFF1)))
                }
            }
        }
    }

    private func drawScrew(in ctx: inout GraphicsContext, cx: CGFloat, cy: CGFloat) {
        let r: CGFloat = 3.2
        ctx.fill(Path(ellipseIn: CGRect(x: cx - r, y: cy - r, width: r * 2, height: r * 2)), with: .color(Color(hex: 0x525359)))
        var cross = Path()
        cross.move(to: CGPoint(x: cx - 1.5, y: cy - 1.5))
        cross.addLine(to: CGPoint(x: cx + 1.5, y: cy + 1.5))
        cross.move(to: CGPoint(x: cx - 1.5, y: cy + 1.5))
        cross.addLine(to: CGPoint(x: cx + 1.5, y: cy - 1.5))
        ctx.stroke(cross, with: .color(Color(hex: 0xA8A9B0)), lineWidth: 0.9)
    }
}
