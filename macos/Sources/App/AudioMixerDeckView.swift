import SwiftUI

// MARK: - 3-Column Accordion Audio Mixer Deck View (§2.1–§2.4, DESIGN.md Monochrome Liquid Glass)

struct AudioMixerDeckView: View {
    private struct OutputHostGroup: Identifiable {
        let hostId: String
        let hostShortName: String
        let isLocal: Bool
        let items: [AudioMixerOutputRow]

        var id: String { hostId }
    }

    private struct MicHostGroup: Identifiable {
        let hostId: String
        let hostShortName: String
        let isLocal: Bool
        let items: [AudioEndpointDescriptor]

        var id: String { hostId }
    }
    @ObservedObject var coordinator: AudioMixerCoordinator

    @AppStorage(Config.audioExpandedColumnKey) private var expandedCol: String = "mic"
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    // Exact §2.1 geometry constants (344 pt card -> 324 pt inner -> 310 pt columns + 2×7 pt gaps)
    private static let cardCornerRadius: CGFloat = 24
    private static let cardPadding: CGFloat = 10
    private static let deckHeight: CGFloat = 312
    private static let columnSpacing: CGFloat = 7
    private static let columnCornerRadius: CGFloat = 16
    private static let collapsedColumnWidth: CGFloat = 56
    private static let expandedColumnWidth: CGFloat = 198
    private static let allClosedColumnWidth: CGFloat = 310.0 / 3.0

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var deckSurface: Color {
        colorScheme == .dark
            ? Color(hex: 0x1F1F24, opacity: colorContrast == .increased ? 0.98 : 0.92)
            : Color.white.opacity(colorContrast == .increased ? 0.96 : 0.92)
    }

    private var surfaceSolid: Color {
        colorScheme == .dark ? Color(hex: 0x232329) : Color.white
    }

    private var hairStrong: Color {
        colorScheme == .dark
            ? Color.white.opacity(colorContrast == .increased ? 0.28 : 0.16)
            : Color(hex: 0x111114, opacity: colorContrast == .increased ? 0.28 : 0.15)
    }

    private var springAnimation: Animation? {
        reduceMotion ? nil : .spring(response: 0.36, dampingFraction: 0.84, blendDuration: 0.1)
    }

    private func columnWidth(for id: String) -> CGFloat {
        if expandedCol.isEmpty {
            return Self.allClosedColumnWidth
        }
        return expandedCol == id ? Self.expandedColumnWidth : Self.collapsedColumnWidth
    }

    private func toggleColumn(_ id: String) {
        withAnimation(springAnimation) {
            expandedCol = (expandedCol == id) ? "" : id
        }
    }

    var body: some View {
        let p = palette
        let shape = RoundedRectangle(cornerRadius: Self.cardCornerRadius, style: .continuous)

        VStack(spacing: 8) {
            // 3-Column Horizontal Accordion Track (Fixed 312 pt height -> zero offscreen measurement jitter)
            HStack(spacing: Self.columnSpacing) {
                micColumn(p)
                    .frame(width: columnWidth(for: "mic"), height: Self.deckHeight)

                hostsColumn(p)
                    .frame(width: columnWidth(for: "hosts"), height: Self.deckHeight)

                outputsColumn(p)
                    .frame(width: columnWidth(for: "outputs"), height: Self.deckHeight)
            }
            .frame(height: Self.deckHeight)

            // Footer Gesture Hint (14 pt)
            HStack(spacing: 4) {
                Text("点栏顶图标展开/折叠")
                Spacer(minLength: 4)
                Text("单击静音 · 按住横拖调音量")
            }
            .font(.system(size: 10.5, weight: .regular))
            .foregroundStyle(p.titanium)
            .frame(height: 14)
            .padding(.horizontal, 4)
        }
        .padding(Self.cardPadding)
        .background {
            shape
                .fill(deckSurface)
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
        .frame(maxWidth: .infinity)
    }

    // MARK: - Column 1: Microphone (Persistent Dual-Layer Reveal Stage)

    @ViewBuilder
    private func micColumn(_ p: DS.Palette) -> some View {
        let isExpanded = (expandedCol == "mic")
        let shape = RoundedRectangle(cornerRadius: Self.columnCornerRadius, style: .continuous)

        ZStack {
            if isExpanded {
                micExpandedView(p)
                    .padding(.top, 10)
                    .padding(.horizontal, 9)
                    .padding(.bottom, 9)
            } else {
                collapsedPillar(
                    p,
                    iconName: coordinator.micMuted ? "mic.slash" : "mic",
                    dots: coordinator.hosts.map { host in
                        (!coordinator.micMuted && host.receivesActiveMic) ? p.jade : hairStrong
                    },
                    meterFraction: coordinator.micMuted ? 0 : CGFloat(coordinator.micVolume) / 100.0,
                    meterMuted: coordinator.micMuted,
                    summaryText: coordinator.micMuted ? "闭麦" : "\(coordinator.micVolume)%"
                )
                .contentShape(Rectangle())
                .onTapGesture {
                    toggleColumn("mic")
                }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(isExpanded ? surfaceSolid : p.tile, in: shape)
        .overlay {
            shape.strokeBorder(isExpanded ? hairStrong : p.hairline, lineWidth: 0.5)
        }
        .clipShape(shape)
    }

    private var groupedOutputs: [OutputHostGroup] {
        var groups: [OutputHostGroup] = []
        var indexByHost: [String: Int] = [:]
        for output in coordinator.outputs {
            let hid = output.descriptor.hostId
            if let idx = indexByHost[hid] {
                let existing = groups[idx]
                groups[idx] = OutputHostGroup(
                    hostId: existing.hostId,
                    hostShortName: existing.hostShortName,
                    isLocal: existing.isLocal,
                    items: existing.items + [output]
                )
            } else {
                indexByHost[hid] = groups.count
                groups.append(OutputHostGroup(
                    hostId: hid,
                    hostShortName: output.hostShortName,
                    isLocal: output.isLocal,
                    items: [output]
                ))
            }
        }
        return groups
    }

    private var groupedMics: [MicHostGroup] {
        let localHostId = coordinator.hosts.first(where: \.isLocal)?.hostId
        var groups: [MicHostGroup] = []
        var indexByHost: [String: Int] = [:]
        for mic in coordinator.mics {
            let hid = mic.hostId
            if let idx = indexByHost[hid] {
                let existing = groups[idx]
                groups[idx] = MicHostGroup(
                    hostId: existing.hostId,
                    hostShortName: existing.hostShortName,
                    isLocal: existing.isLocal,
                    items: existing.items + [mic]
                )
            } else {
                indexByHost[hid] = groups.count
                let isLocal = coordinator.hosts.first(where: { $0.hostId == hid })?.isLocal ?? (hid == localHostId)
                groups.append(MicHostGroup(
                    hostId: hid,
                    hostShortName: mic.hostShortName,
                    isLocal: isLocal,
                    items: [mic]
                ))
            }
        }
        return groups
    }

    private func hostGroupHeader(_ p: DS.Palette, isLocal: Bool, hostShortName: String, trailingText: String) -> some View {
        HStack(spacing: 4) {
            Text("\(isLocal ? "本机" : "对端") · \(hostShortName)")
                .font(.system(size: 10.5, weight: .semibold))
                .foregroundStyle(p.titanium)
                .lineLimit(1)
                .truncationMode(.tail)
            Spacer(minLength: 4)
            Text(trailingText)
                .font(.system(size: 10, weight: .semibold).monospacedDigit())
                .foregroundStyle(p.titanium)
                .lineLimit(1)
        }
        .padding(.horizontal, 2)
    }

    private func micExpandedView(_ p: DS.Palette) -> some View {
        let activeMic = coordinator.mics.first(where: { $0.globalId == coordinator.activeMicGlobalId }) ?? coordinator.mics.first
        let micGroups = groupedMics
        let recvCount = coordinator.hosts.filter(\.receivesActiveMic).count
        let revealed = coordinator.micRevealed && activeMic != nil

        return VStack(spacing: 0) {
            // Column Header
            HStack(spacing: 6) {
                HStack(spacing: 6) {
                    columnLogo(p, systemName: coordinator.micMuted ? "mic.slash" : "mic", inverted: true)
                    Text("麦克风")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                Button {
                    withAnimation(springAnimation) {
                        coordinator.micRevealed.toggle()
                    }
                } label: {
                    Text(revealed ? "换麦" : "返回")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(revealed ? p.titanium : p.inkCapsuleText)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(
                            Capsule().fill(revealed ? p.tile : p.ink)
                        )
                }
                .buttonStyle(.plain)
            }
            .frame(minHeight: 26)
            .contentShape(Rectangle())
            .onTapGesture {
                toggleColumn("mic")
            }
            .padding(.bottom, 8)

            // Persistent Top Pinned Active Mic Slot (smooth height/opacity collapse, never destroyed)
            Group {
                if let mic = activeMic {
                    LiquidScrubTile(
                        title: mic.displayName,
                        subtitle: "\(mic.hostShortName) · \(coordinator.micMuted ? "已闭麦" : "唯一收音中")",
                        volume: coordinator.micVolume,
                        muted: coordinator.micMuted,
                        mutedLabel: "闭麦",
                        leadingDotColor: coordinator.micMuted ? p.ember : p.jade,
                        leadingIconName: nil,
                        isPinnedActive: true,
                        isDisabled: false,
                        onTapToggleMute: {
                            coordinator.toggleActiveMicMute()
                        },
                        onDragBegin: {},
                        onPreviewVolume: { vol in
                            coordinator.previewActiveMicVolume(vol)
                        },
                        onCommitVolume: { vol in
                            coordinator.commitActiveMicVolume(vol)
                        }
                    )
                }
            }
            .frame(maxHeight: revealed ? 62 : 0)
            .opacity(revealed ? 1 : 0)
            .clipped()
            .allowsHitTesting(revealed)
            .padding(.bottom, revealed ? 8 : 0)
            .animation(springAnimation, value: revealed)

            // Persistent Lower Dual-Layer Stage (Hidden 2-Col Hosts Grid + Slide-Aside Curtain)
            GeometryReader { geo in
                let stageHeight = max(80, geo.size.height)
                let curtainOffsetY: CGFloat = revealed ? max(0, stageHeight - 30) : 0

                ZStack(alignment: .top) {
                    // Bottom Layer: 2-Column Receiver Hosts Grid (Static paired HStacks for deterministic height)
                    ScrollView(.vertical, showsIndicators: false) {
                        VStack(alignment: .leading, spacing: 6) {
                            HStack(spacing: 4) {
                                Text("收音送往电脑（可多选）")
                                    .font(.system(size: 10.5, weight: .semibold))
                                    .foregroundStyle(p.titanium)
                                    .lineLimit(1)
                                Spacer(minLength: 2)
                                Text("\(recvCount)/\(coordinator.hosts.count)")
                                    .font(.system(size: 10.5, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            }
                            .padding(.horizontal, 2)

                            staticTwoColumnHostGrid(p)
                        }
                        .padding(.top, 2)
                        .padding(.horizontal, 1)
                        .padding(.bottom, 36) // Clearance for 30pt bottom curtain handle
                    }
                    .scaleEffect(revealed ? 1.0 : 0.95)
                    .opacity(revealed ? 1.0 : 0.0)
                    .allowsHitTesting(revealed)
                    .animation(springAnimation, value: revealed)

                    // Top Layer: Slide-Aside Fixed-Order Mics Curtain (Persistent node, never removes active mic)
                    VStack(spacing: 6) {
                        if revealed {
                            Button {
                                withAnimation(springAnimation) {
                                    coordinator.micRevealed = false
                                }
                            } label: {
                                HStack(spacing: 4) {
                                    Text(coordinator.mics.isEmpty ? "暂无可用麦克风" : "共 \(coordinator.mics.count) 个麦克风")
                                        .font(.system(size: 11, weight: .semibold))
                                        .foregroundStyle(p.titanium)
                                        .lineLimit(1)
                                    Spacer(minLength: 2)
                                    if !coordinator.mics.isEmpty {
                                        Image(systemName: "chevron.up")
                                            .font(.system(size: 10, weight: .semibold))
                                            .foregroundStyle(p.titanium)
                                    }
                                }
                                .padding(.horizontal, 9)
                                .frame(height: 30)
                                .background(
                                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                                        .fill(p.tile)
                                        .overlay(
                                            RoundedRectangle(cornerRadius: 10, style: .continuous)
                                                .strokeBorder(hairStrong, lineWidth: 0.5)
                                        )
                                )
                            }
                            .buttonStyle(.plain)
                            .disabled(coordinator.mics.isEmpty)
                        }

                        ScrollView(.vertical, showsIndicators: false) {
                            VStack(alignment: .leading, spacing: 0) {
                                if micGroups.isEmpty {
                                    Text("未检测到可用麦克风")
                                        .font(.system(size: 11, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                        .frame(maxWidth: .infinity)
                                        .padding(.vertical, 16)
                                } else {
                                    ForEach(Array(micGroups.enumerated()), id: \.element.id) { groupIdx, group in
                                        VStack(alignment: .leading, spacing: 4) {
                                            hostGroupHeader(
                                                p,
                                                isLocal: group.isLocal,
                                                hostShortName: group.hostShortName,
                                                trailingText: "\(group.items.count)"
                                            )
                                            VStack(spacing: 6) {
                                                ForEach(group.items) { mic in
                                                    let isCurrent = (mic.globalId == activeMic?.globalId)
                                                    micPickerRow(p, mic: mic, isCurrent: isCurrent)
                                                }
                                            }
                                        }
                                        .padding(.top, groupIdx == 0 ? 0 : 8)
                                    }
                                }
                            }
                            .padding(.vertical, 1)
                        }
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
                    .background(surfaceSolid)
                    .clipShape(RoundedRectangle(cornerRadius: revealed ? 11 : 12, style: .continuous))
                    .shadow(
                        color: revealed ? Color.black.opacity(colorScheme == .dark ? 0.36 : 0.08) : .clear,
                        radius: revealed ? 12 : 0,
                        x: 0,
                        y: revealed ? -4 : 0
                    )
                    .offset(y: curtainOffsetY)
                    .animation(springAnimation, value: revealed)
                }
            }
            .clipShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
        }
    }

    @ViewBuilder
    private func staticTwoColumnHostGrid(_ p: DS.Palette) -> some View {
        let hostList = coordinator.hosts
        let rowCount = (hostList.count + 1) / 2
        let activeMicHostId = coordinator.mics.first(where: { $0.globalId == coordinator.activeMicGlobalId })?.hostId
        let anyCheckedNeedsVirtualMic = hostList.contains { host in
            host.receivesActiveMic
                && !host.hasVirtualMicSink
                && (activeMicHostId != nil && activeMicHostId != host.hostId)
        }

        VStack(alignment: .leading, spacing: 6) {
            ForEach(0..<rowCount, id: \.self) { rowIdx in
                let leftIdx = rowIdx * 2
                let rightIdx = leftIdx + 1
                HStack(spacing: 6) {
                    hostReceiverGridTile(p, host: hostList[leftIdx], activeMicHostId: activeMicHostId)
                    if rightIdx < hostList.count {
                        hostReceiverGridTile(p, host: hostList[rightIdx], activeMicHostId: activeMicHostId)
                    } else {
                        Color.clear
                            .frame(maxWidth: .infinity)
                    }
                }
            }

            if anyCheckedNeedsVirtualMic {
                Text("跨机收音需在接收端安装 BlackHole / VB-Cable")
                    .font(.system(size: 10, weight: .regular))
                    .foregroundStyle(p.titanium)
                    .lineLimit(2)
                    .padding(.horizontal, 2)
                    .padding(.top, 1)
            }
        }
    }

    private func hostReceiverGridTile(
        _ p: DS.Palette,
        host: AudioMixerHostRow,
        activeMicHostId: String?
    ) -> some View {
        let isOn = host.receivesActiveMic
        let shape = RoundedRectangle(cornerRadius: 11, style: .continuous)
        let needsVirtualMic = !host.hasVirtualMicSink && (activeMicHostId != nil && activeMicHostId != host.hostId)
        let statusText: String = {
            if isOn {
                return coordinator.micMuted ? "主麦已闭" : "接收收音"
            }
            return "未接收"
        }()

        return Button {
            coordinator.toggleMicReceiver(hostId: host.hostId)
        } label: {
            VStack(alignment: .leading, spacing: 5) {
                HStack(spacing: 4) {
                    Image(systemName: "laptopcomputer")
                        .font(.system(size: 11, weight: .medium))
                    Spacer(minLength: 2)
                    Image(systemName: isOn ? "mic" : "mic.slash")
                        .font(.system(size: 11, weight: .medium))
                        .opacity(isOn ? 1.0 : 0.5)
                }
                .foregroundStyle(isOn ? p.inkCapsuleText : p.ink)

                Text(host.shortName)
                    .font(.system(size: 11.5, weight: .semibold))
                    .foregroundStyle(isOn ? p.inkCapsuleText : p.ink)
                    .lineLimit(1)
                    .truncationMode(.tail)

                HStack(spacing: 3) {
                    Text(statusText)
                        .font(.system(size: 10, weight: .regular))
                        .foregroundStyle(isOn ? p.inkCapsuleText.opacity(0.78) : p.titanium)
                        .lineLimit(1)
                    if needsVirtualMic {
                        Text("需虚拟麦")
                            .font(.system(size: 10, weight: .regular))
                            .foregroundStyle(isOn ? p.inkCapsuleText.opacity(0.75) : p.titanium)
                            .lineLimit(1)
                    }
                }
            }
            .padding(8)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(isOn ? p.ink : p.tile, in: shape)
            .overlay {
                shape.strokeBorder(isOn ? Color.clear : p.hairline, lineWidth: 0.5)
            }
        }
        .buttonStyle(.plain)
    }

    private func micPickerRow(_ p: DS.Palette, mic: AudioEndpointDescriptor, isCurrent: Bool) -> some View {
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
        let fillPct: CGFloat = isCurrent && !coordinator.micMuted ? CGFloat(coordinator.micVolume) / 100.0 : 0

        return Button {
            withAnimation(springAnimation) {
                coordinator.selectActiveMic(globalId: mic.globalId)
            }
        } label: {
            ZStack(alignment: .leading) {
                GeometryReader { geo in
                    Rectangle()
                        .fill(colorScheme == .dark ? Color(hex: 0xF2F2F5, opacity: 0.16) : Color(hex: 0x111114, opacity: 0.13))
                        .frame(width: max(0, geo.size.width * fillPct))
                }
                .allowsHitTesting(false)

                HStack(spacing: 6) {
                    HStack(spacing: 7) {
                        Circle()
                            .fill(isCurrent ? (coordinator.micMuted ? p.ember : p.jade) : hairStrong)
                            .frame(width: 6, height: 6)

                        VStack(alignment: .leading, spacing: 1) {
                            Text(mic.displayName)
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                                .truncationMode(.tail)
                            Text("\(mic.hostShortName)\(isCurrent ? " · 当前" : " · 点击选中")")
                                .font(.system(size: 10, weight: .regular))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                    }

                    Spacer(minLength: 4)

                    Text(isCurrent ? (coordinator.micMuted ? "闭麦" : "\(coordinator.micVolume)%") : "选择")
                        .font(.system(size: 11, weight: .semibold).monospacedDigit())
                        .foregroundStyle(isCurrent && coordinator.micMuted ? p.emberText : p.titanium)
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 8)
            }
            .background(isCurrent ? surfaceSolid : p.tile, in: shape)
            .overlay {
                shape.strokeBorder(isCurrent ? p.ink : p.hairline, lineWidth: isCurrent ? 1 : 0.5)
            }
            .clipShape(shape)
        }
        .buttonStyle(.plain)
    }

    // MARK: - Column 2: Host Audio Sources

    @ViewBuilder
    private func hostsColumn(_ p: DS.Palette) -> some View {
        let isExpanded = (expandedCol == "hosts")
        let shape = RoundedRectangle(cornerRadius: Self.columnCornerRadius, style: .continuous)
        let activeHosts = coordinator.hosts.filter { !$0.muted }
        let avgVol: CGFloat = activeHosts.isEmpty
            ? 0
            : CGFloat(activeHosts.reduce(0) { $0 + $1.volume }) / CGFloat(activeHosts.count * 100)
        let allOn = !coordinator.hosts.isEmpty && coordinator.hosts.allSatisfy { !$0.muted }

        ZStack {
            if isExpanded {
                VStack(spacing: 0) {
                    HStack(spacing: 6) {
                        HStack(spacing: 6) {
                            columnLogo(p, systemName: "laptopcomputer", inverted: true)
                            Text("电脑音源")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                        }
                        Spacer(minLength: 4)
                        Button {
                            coordinator.toggleAllHostSources()
                        } label: {
                            Text(allOn ? "全关" : "全开")
                                .font(.system(size: 10.5, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .padding(.horizontal, 8)
                                .padding(.vertical, 3)
                                .background(Capsule().fill(p.tile))
                        }
                        .buttonStyle(.plain)
                    }
                    .frame(minHeight: 26)
                    .contentShape(Rectangle())
                    .onTapGesture {
                        toggleColumn("hosts")
                    }
                    .padding(.bottom, 8)

                    ScrollView(.vertical, showsIndicators: false) {
                        VStack(spacing: 6) {
                            ForEach(coordinator.hosts) { host in
                                let subText: String = {
                                    if let hint = host.captureUnavailableHint {
                                        return hint
                                    }
                                    return host.muted ? "音源已静音" : host.osLabel
                                }()
                                LiquidScrubTile(
                                    title: host.name,
                                    subtitle: subText,
                                    volume: host.volume,
                                    muted: host.muted,
                                    mutedLabel: "静音",
                                    leadingDotColor: nil,
                                    leadingIconName: nil,
                                    isPinnedActive: false,
                                    isDisabled: host.captureUnavailableHint != nil && host.isLocal && coordinator.hosts.count > 1,
                                    onTapToggleMute: {
                                        coordinator.toggleHostMute(hostId: host.hostId)
                                    },
                                    onDragBegin: {},
                                    onPreviewVolume: { vol in
                                        coordinator.previewHostVolume(hostId: host.hostId, volume: vol)
                                    },
                                    onCommitVolume: { vol in
                                        coordinator.commitHostVolume(hostId: host.hostId, volume: vol)
                                    }
                                )
                            }
                        }
                    }
                }
                .padding(.top, 10)
                .padding(.horizontal, 9)
                .padding(.bottom, 9)
            } else {
                collapsedPillar(
                    p,
                    iconName: "laptopcomputer",
                    dots: coordinator.hosts.map { !$0.muted ? p.ink : hairStrong },
                    meterFraction: avgVol,
                    meterMuted: activeHosts.isEmpty,
                    summaryText: "\(activeHosts.count)/\(coordinator.hosts.count)"
                )
                .contentShape(Rectangle())
                .onTapGesture {
                    toggleColumn("hosts")
                }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(isExpanded ? surfaceSolid : p.tile, in: shape)
        .overlay {
            shape.strokeBorder(isExpanded ? hairStrong : p.hairline, lineWidth: 0.5)
        }
        .clipShape(shape)
    }

    // MARK: - Column 3: Output Devices

    @ViewBuilder
    private func outputsColumn(_ p: DS.Palette) -> some View {
        let isExpanded = (expandedCol == "outputs")
        let shape = RoundedRectangle(cornerRadius: Self.columnCornerRadius, style: .continuous)
        let activeOutputs = coordinator.outputs.filter { !$0.muted && $0.isOnline && !$0.isSuspendedByDisconnect }
        let avgVol: CGFloat = activeOutputs.isEmpty
            ? 0
            : CGFloat(activeOutputs.reduce(0) { $0 + $1.volume }) / CGFloat(activeOutputs.count * 100)

        ZStack {
            if isExpanded {
                VStack(spacing: 0) {
                    HStack(spacing: 6) {
                        HStack(spacing: 6) {
                            columnLogo(p, systemName: "speaker.wave.2", inverted: true)
                            Text("发声设备")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                        }
                        Spacer(minLength: 4)
                        Text("多选 · \(activeOutputs.count)")
                            .font(.system(size: 10.5, weight: .semibold).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(Capsule().fill(p.tile))
                    }
                    .frame(minHeight: 26)
                    .contentShape(Rectangle())
                    .onTapGesture {
                        toggleColumn("outputs")
                    }
                    .padding(.bottom, 8)

                    ScrollView(.vertical, showsIndicators: false) {
                        let outputGroups = groupedOutputs
                        VStack(alignment: .leading, spacing: 0) {
                            if outputGroups.isEmpty {
                                Text("未检测到可用发声设备")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundStyle(p.titanium)
                                    .frame(maxWidth: .infinity)
                                    .padding(.vertical, 20)
                            } else {
                                ForEach(Array(outputGroups.enumerated()), id: \.element.id) { groupIdx, group in
                                    let activeInGroup = group.items.filter {
                                        !$0.muted && $0.isOnline && !$0.isSuspendedByDisconnect
                                    }.count
                                    VStack(alignment: .leading, spacing: 4) {
                                        hostGroupHeader(
                                            p,
                                            isLocal: group.isLocal,
                                            hostShortName: group.hostShortName,
                                            trailingText: "已开 \(activeInGroup)/\(group.items.count)"
                                        )
                                        VStack(spacing: 6) {
                                            ForEach(group.items) { output in
                                                let kindIcon: String? = {
                                                    switch output.kind {
                                                    case .headphones: return "headphones"
                                                    case .displaySpeaker: return "display"
                                                    default: return nil
                                                    }
                                                }()
                                                let subtitle = output.isSuspendedByDisconnect ? "已断连挂起" : output.hostShortName
                                                LiquidScrubTile(
                                                    title: output.displayName,
                                                    subtitle: subtitle,
                                                    volume: output.volume,
                                                    muted: output.muted || output.isSuspendedByDisconnect,
                                                    mutedLabel: "静音",
                                                    leadingDotColor: nil,
                                                    leadingIconName: kindIcon,
                                                    isPinnedActive: false,
                                                    isDisabled: output.isSuspendedByDisconnect && !output.isOnline,
                                                    onTapToggleMute: {
                                                        coordinator.toggleOutputMute(globalId: output.globalId)
                                                    },
                                                    onDragBegin: {
                                                        coordinator.beginOutputDrag()
                                                    },
                                                    onPreviewVolume: { vol in
                                                        coordinator.previewOutputVolume(globalId: output.globalId, volume: vol)
                                                    },
                                                    onCommitVolume: { vol in
                                                        coordinator.commitOutputVolume(globalId: output.globalId, volume: vol)
                                                    }
                                                )
                                            }
                                        }
                                    }
                                    .padding(.top, groupIdx == 0 ? 0 : 8)
                                }
                            }
                        }
                    }
                }
                .padding(.top, 10)
                .padding(.horizontal, 9)
                .padding(.bottom, 9)
            } else {
                collapsedPillar(
                    p,
                    iconName: "speaker.wave.2",
                    dots: Array(coordinator.outputs.prefix(6)).map {
                        (!$0.muted && $0.isOnline && !$0.isSuspendedByDisconnect) ? p.ink : hairStrong
                    },
                    meterFraction: avgVol,
                    meterMuted: activeOutputs.isEmpty,
                    summaryText: "\(activeOutputs.count) 路"
                )
                .contentShape(Rectangle())
                .onTapGesture {
                    toggleColumn("outputs")
                }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(isExpanded ? surfaceSolid : p.tile, in: shape)
        .overlay {
            shape.strokeBorder(isExpanded ? hairStrong : p.hairline, lineWidth: 0.5)
        }
        .clipShape(shape)
    }

    // MARK: - Shared Subcomponents

    private func columnLogo(_ p: DS.Palette, systemName: String, inverted: Bool) -> some View {
        ZStack {
            RoundedRectangle(cornerRadius: 8, style: .continuous)
                .fill(inverted ? p.ink : p.tile)
                .frame(width: 26, height: 26)
            Image(systemName: systemName)
                .font(.system(size: 12.5, weight: .semibold))
                .foregroundStyle(inverted ? p.inkCapsuleText : p.ink)
        }
    }

    private func collapsedPillar(
        _ p: DS.Palette,
        iconName: String,
        dots: [Color],
        meterFraction: CGFloat,
        meterMuted: Bool,
        summaryText: String
    ) -> some View {
        VStack(spacing: 10) {
            columnLogo(p, systemName: iconName, inverted: false)

            VStack(spacing: 8) {
                // Status dot stack (6x6, 4pt vertical spacing)
                VStack(spacing: 4) {
                    ForEach(Array(dots.enumerated()), id: \.offset) { _, dotColor in
                        Circle()
                            .fill(dotColor)
                            .frame(width: 6, height: 6)
                    }
                }

                // Vertical liquid meter (8pt wide, max 120pt tall)
                GeometryReader { geo in
                    let trackHeight = min(120, max(24, geo.size.height))
                    let fillHeight = trackHeight * min(max(meterFraction, 0), 1)
                    ZStack(alignment: .bottom) {
                        Capsule()
                            .fill(p.hairline)
                            .frame(width: 8, height: trackHeight)
                        Capsule()
                            .fill(meterMuted ? p.titanium2.opacity(0.45) : p.ink)
                            .frame(width: 8, height: fillHeight)
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .center)
                }
                .frame(maxHeight: 120)

                Text(summaryText)
                    .font(.system(size: 10.5, weight: .semibold).monospacedDigit())
                    .foregroundStyle(p.titanium)
                    .lineLimit(1)
            }
            .frame(maxHeight: .infinity)
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 4)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

// MARK: - Unified Zero-Slider Liquid Scrub Tile (§2.4)

private struct LiquidScrubTile: View {
    let title: String
    let subtitle: String
    let volume: Int
    let muted: Bool
    let mutedLabel: String
    let leadingDotColor: Color?
    let leadingIconName: String?
    let isPinnedActive: Bool
    let isDisabled: Bool

    let onTapToggleMute: () -> Void
    let onDragBegin: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var isDragging = false
    @State private var dragStartVolume: Int?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var fillActiveColor: Color {
        colorScheme == .dark
            ? Color(hex: 0xF2F2F5, opacity: 0.16)
            : Color(hex: 0x111114, opacity: 0.13)
    }

    private var fillMutedColor: Color {
        colorScheme == .dark
            ? Color.white.opacity(0.04)
            : Color(hex: 0x111114, opacity: 0.04)
    }

    private var surfaceSolid: Color {
        colorScheme == .dark ? Color(hex: 0x232329) : Color.white
    }

    var body: some View {
        let p = palette
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
        let effectiveFillFraction: CGFloat = muted ? 0 : CGFloat(max(0, min(100, volume))) / 100.0

        GeometryReader { geo in
            let tileWidth = max(100.0, Double(geo.size.width))

            ZStack(alignment: .leading) {
                Rectangle()
                    .fill(muted ? fillMutedColor : fillActiveColor)
                    .frame(width: max(0, geo.size.width * effectiveFillFraction))
                    .allowsHitTesting(false)

                HStack(spacing: 6) {
                    HStack(spacing: 7) {
                        if let dotColor = leadingDotColor {
                            Circle()
                                .fill(dotColor)
                                .frame(width: 6, height: 6)
                        }
                        if let iconName = leadingIconName {
                            Image(systemName: iconName)
                                .font(.system(size: 11.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text(title)
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                                .truncationMode(.tail)
                            Text(subtitle)
                                .font(.system(size: 10, weight: .regular))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                                .truncationMode(.tail)
                        }
                    }

                    Spacer(minLength: 4)

                    if muted {
                        Text(mutedLabel)
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(p.emberText)
                            .frame(minWidth: 28, alignment: .trailing)
                    } else {
                        Text("\(volume)%")
                            .font(.system(size: 11.5, weight: .bold).monospacedDigit())
                            .foregroundStyle(p.ink)
                            .frame(minWidth: 32, alignment: .trailing)
                    }
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 8)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(isPinnedActive ? surfaceSolid : p.tile, in: shape)
            .overlay {
                shape.strokeBorder(
                    (isDragging || isPinnedActive) ? p.ink : p.hairline,
                    lineWidth: (isDragging || isPinnedActive) ? 1.0 : 0.5
                )
            }
            .clipShape(shape)
            .opacity(muted ? 0.68 : 1.0)
            .scaleEffect(isDragging ? 0.992 : 1.0)
            .contentShape(shape)
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        guard !isDisabled else { return }
                        if dragStartVolume == nil {
                            dragStartVolume = muted ? 0 : volume
                        }
                        let dx = Double(value.translation.width)
                        if !isDragging && LiquidScrubMath.isDragGesture(dx: dx) {
                            isDragging = true
                            onDragBegin()
                        }
                        if isDragging {
                            let startV = dragStartVolume ?? volume
                            let nextVol = LiquidScrubMath.computeTargetVolume(
                                startVolume: startV,
                                dx: dx,
                                tileWidth: tileWidth
                            )
                            onPreviewVolume(nextVol)
                        }
                    }
                    .onEnded { value in
                        guard !isDisabled else {
                            isDragging = false
                            dragStartVolume = nil
                            return
                        }
                        let wasDragging = isDragging
                        let startV = dragStartVolume ?? volume
                        isDragging = false
                        dragStartVolume = nil

                        if wasDragging {
                            let dx = Double(value.translation.width)
                            let finalVol = LiquidScrubMath.computeTargetVolume(
                                startVolume: startV,
                                dx: dx,
                                tileWidth: tileWidth
                            )
                            onCommitVolume(finalVol)
                        } else {
                            onTapToggleMute()
                        }
                    }
            )
        }
        .frame(height: 46)
    }
}
