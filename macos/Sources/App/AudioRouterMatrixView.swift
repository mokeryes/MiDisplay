import SwiftUI

// MARK: - View 2: 触点矩阵（固定高 316 pt）

struct AudioRouterMatrixView: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private static let viewHeight: CGFloat = 316
    private static let headHeight: CGFloat = 48
    private static let rowHeight: CGFloat = 46
    private static let colGap: CGFloat = 6

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let groups = AudioRouterHelpers.groupedOutputs(coordinator: coordinator)
        let hosts = coordinator.hosts

        GeometryReader { geo in
            let totalWidth = max(120, geo.size.width)
            let leftWidth = floor(totalWidth * 0.46)
            let hostCount = max(1, hosts.count)
            let rightArea = max(40, totalWidth - leftWidth - Self.colGap)
            let cellWidth = max(28, (rightArea - Self.colGap * CGFloat(hostCount - 1)) / CGFloat(hostCount))

            VStack(alignment: .leading, spacing: 6) {
                // Header Row (48 pt): Pure-Icon Axis Corner + HostOSLogo Source Volume Tiles
                HStack(spacing: Self.colGap) {
                    ZStack {
                        Image(systemName: "arrow.left.arrow.right")
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(p.titanium)
                    }
                    .frame(width: leftWidth, height: Self.headHeight)
                    .contentShape(Rectangle())
                    .help("行：输出设备 / 列：音源主机")
                    .accessibilityLabel("行：输出设备，列：音源主机")

                    ForEach(hosts) { host in
                        let os = AudioRouterHelpers.hostOS(for: host)
                        AudioRouterVolTile(
                            label: host.shortName,
                            accessibilityTitle: host.name,
                            tooltip: "\(host.name) · \(host.muted ? "已静音" : "音源音量 \(host.volume)%")（点击静音，横向拖动调音）",
                            volume: host.volume,
                            muted: host.muted,
                            style: .matrixHeader(os: os),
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
                        .frame(width: cellWidth, height: Self.headHeight)
                    }
                }
                .frame(height: Self.headHeight)

                // Scrollable Grouped Output Rows
                ScrollView(.vertical, showsIndicators: true) {
                    VStack(alignment: .leading, spacing: 6) {
                        if groups.isEmpty {
                            Text("暂无输出设备")
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 36)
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
                                    let routedSet = Set(output.routedHostIds)
                                    let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                                    let isMuted = output.muted || output.isSuspendedByDisconnect

                                    HStack(spacing: Self.colGap) {
                                        AudioRouterVolTile(
                                            label: output.displayName,
                                            accessibilityTitle: "\(output.hostShortName) \(output.displayName)",
                                            tooltip: "\(output.hostShortName) · \(output.displayName) · \(isMuted ? "已静音" : "\(output.volume)%")（点击静音，横向拖动调音）",
                                            volume: output.volume,
                                            muted: isMuted,
                                            style: .matrixOutput(
                                                iconName: AudioRouterHelpers.iconName(for: output.kind)
                                            ),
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
                                        .frame(width: leftWidth, height: Self.rowHeight)

                                        ForEach(hosts) { host in
                                            let isConnected = routedSet.contains(host.hostId)
                                            let eff = coordinator.effectiveOutputVolume(
                                                outputGlobalId: output.globalId,
                                                hostId: host.hostId
                                            )
                                            let cellTip: String = {
                                                if isConnected {
                                                    return eff > 0
                                                        ? "\(host.name) → \(output.displayName) · 已接通（有效音量 \(eff)% · 点击断开）"
                                                        : "\(host.name) → \(output.displayName) · 已接通（静音/0% · 点击断开）"
                                                }
                                                return "\(host.name) → \(output.displayName) · 未接通（点击接通）"
                                            }()
                                            MatrixRouteCell(
                                                isConnected: isConnected,
                                                isSilent: eff == 0,
                                                isDisabled: isDisabled,
                                                accessibilityLabel: "\(host.name) 至 \(output.displayName)",
                                                tooltip: cellTip
                                            ) {
                                                coordinator.toggleOutputHostRoute(
                                                    outputGlobalId: output.globalId,
                                                    hostId: host.hostId
                                                )
                                            }
                                            .frame(width: cellWidth, height: Self.rowHeight)
                                        }
                                    }
                                    .frame(height: Self.rowHeight)
                                }
                            }
                        }
                    }
                    .padding(.trailing, 2)
                }
            }
            .frame(width: totalWidth, height: Self.viewHeight, alignment: .topLeading)
        }
        .frame(height: Self.viewHeight)
    }
}

private struct MatrixRouteCell: View {
    let isConnected: Bool
    let isSilent: Bool
    let isDisabled: Bool
    let accessibilityLabel: String
    let tooltip: String
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)

        Button(action: action) {
            ZStack {
                if isConnected {
                    AudioRouterSignalBars(isSilent: isSilent)
                        .foregroundStyle(p.inkCapsuleText)
                } else {
                    Image(systemName: "plus")
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundStyle(p.titanium2)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(
                isConnected
                    ? p.inkCapsuleFill
                    : (hovering && !isDisabled ? p.tileHover : p.tile),
                in: shape
            )
            .overlay(alignment: .topTrailing) {
                if isConnected && !isSilent {
                    Circle()
                        .fill(p.jade)
                        .frame(width: 5, height: 5)
                        .padding(.top, 7)
                        .padding(.trailing, 7)
                }
            }
            .opacity(isDisabled ? 0.45 : 1.0)
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .onHover { hovering = $0 }
        .help(tooltip)
        .accessibilityLabel(accessibilityLabel)
        .accessibilityAddTraits(isConnected ? .isSelected : [])
    }
}
