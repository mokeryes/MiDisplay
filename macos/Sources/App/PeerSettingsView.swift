import AppKit
import Carbon.HIToolbox
import SwiftUI

/// 「多机协同」设置面板（Apple 极简风 + 严格遵循 DESIGN.md 单色 Liquid Glass 规范：
/// 墨黑 `#111114` / 钛灰 `#63636A` / 浅气背景 `#F3F4F6` / 翡翠绿 `#1A9E6F` ≤ 2% / 零蓝色 / 零 Emoji）。
struct PeerSettingsView: View {
    @ObservedObject var state: AppState
    @ObservedObject var peerLink: PeerLinkController
    var onOpenMonitorsArrangement: (() -> Void)? = nil

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var manualIpText: String = ""
    @State private var showManualIpField = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var activePeerForFiltering: TrustedPeerRecord? {
        peerLink.pairedPeer
    }

    private var visibleTrustedPeerSlots: [AppState.TrustedPeerSlot] {
        guard let active = activePeerForFiltering else {
            return state.trustedPeerSlots
        }
        let activeId = active.peerHostId.trimmingCharacters(in: .whitespacesAndNewlines)
        let activeName = active.peerHostName.trimmingCharacters(in: .whitespacesAndNewlines)
        return state.trustedPeerSlots.filter { slot in
            if !activeId.isEmpty && slot.peerHostId == activeId {
                return false
            }
            if activeId.isEmpty && !activeName.isEmpty && slot.peerHostName == activeName {
                return false
            }
            return true
        }
    }

    var body: some View {
        let p = palette
        let trustedSlots = visibleTrustedPeerSlots
        ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: 14) {
                if let pending = peerLink.pendingTrustRequest {
                    incomingTrustBanner(p, request: pending)
                }

                connectionCard(p)

                if !trustedSlots.isEmpty {
                    trustedPeersQuickSwitchCard(p, slots: trustedSlots)
                }

                arrangementShortcutStrip(p)

                SynergyControlsCard(
                    softKvm: state.softKvm,
                    clipboardSync: state.clipboardSync,
                    peerOs: peerLink.pairedPeer?.peerOs
                )

                if peerLink.pairedPeer != nil && !peerLink.matchedDdcMonitors.isEmpty {
                    sharedDdcMonitorsCard(p)
                }
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 22)
        }
        .softTopScrollEdge()
        .onAppear {
            state.syncTrustedPeerSlotsFromPeerLink()
            state.syncPeerLinkTopology()
            state.softKvm.refreshAccessibilityStatus()
            peerLink.refreshLinkDiagnostics()
            peerLink.scanNow()
        }
    }

    // MARK: - 0. 顶部入站连接请求审批横幅

    private func incomingTrustBanner(_ p: DS.Palette, request: PendingTrustRequest) -> some View {
        AirCard {
            HStack(alignment: .center, spacing: 12) {
                AirIconWell(
                    systemImage: request.os == "windows" ? "desktopcomputer" : "laptopcomputer",
                    size: 36,
                    iconSize: 16,
                    radius: 10
                )

                Text("\(request.hostName) (\(request.osDisplayLabel)) 请求连接")
                    .font(.system(size: 14.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)

                Spacer(minLength: 8)

                Button("拒绝") {
                    peerLink.rejectPendingTrustRequest()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))

                Button("允许") {
                    peerLink.approvePendingTrustRequest()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
            }
        }
    }

    // MARK: - 1. 极简连接卡片（已连接 / 附近设备一键直连）

    private func connectionCard(_ p: DS.Palette) -> some View {
        AirCard {
            VStack(alignment: .leading, spacing: 12) {
                if let paired = peerLink.pairedPeer {
                    connectedPeerSection(p, peer: paired)
                } else {
                    unpairedDiscoverySection(p)
                }

                if peerLink.isConnected && peerLink.linkDiagnostics.advisory.isWarning {
                    let advisory = peerLink.linkDiagnostics.advisory
                    AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                        HStack(alignment: .center, spacing: 8) {
                            Image(systemName: "wifi.exclamationmark")
                                .font(.system(size: 13, weight: .semibold))
                                .foregroundStyle(p.ember)

                            Text(advisory.title)
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)

                            Spacer(minLength: 8)

                            Text(advisory.suggestion)
                                .font(.system(size: 11.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                    }
                }

                if let err = peerLink.connectionError, !err.isEmpty {
                    Label(err, systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.ember)
                }

                if let notice = peerLink.lastRelayNotice, !notice.isEmpty {
                    Label(
                        notice,
                        systemImage: peerLink.lastRelayNoticeIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill"
                    )
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(peerLink.lastRelayNoticeIsError ? p.ember : p.jade)
                }
            }
        }
    }

    private func connectedPeerSection(_ p: DS.Palette, peer: TrustedPeerRecord) -> some View {
        let peerOS: ConnectedHostOS = peer.peerOs.lowercased() == "windows" ? .win : .mac
        let osLabel = peerOS == .win ? "Windows" : "macOS"
        let discovered = peerLink.pairedDiscoveredHost
        let diag = peerLink.linkDiagnostics

        return HStack(alignment: .center, spacing: 12) {
            ZStack {
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                    .fill(p.tile)
                    .overlay {
                        RoundedRectangle(cornerRadius: 11, style: .continuous)
                            .strokeBorder(p.hairline, lineWidth: 0.5)
                    }
                HostOSLogo(os: peerOS, style: .well(width: 24), tint: p.ink.opacity(0.90))
            }
            .frame(width: 38, height: 38)
            .accessibilityHidden(true)

            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 8) {
                    Text(peer.peerHostName)
                        .font(.system(size: 15.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)

                    osCapsuleTag(p, title: osLabel)
                }

                if peerLink.isConnected, let metaLine = diag.connectionMetadataLine {
                    let pollingHz = state.kvmMousePollingHz
                    let fullTooltip: String = {
                        var parts = [diag.displayTransportLabel]
                        if pollingHz > 0 { parts.append("鼠标回报率 \(pollingHz) Hz") }
                        if let r = diag.remoteIP, !r.isEmpty { parts.append("对端 \(r)") }
                        if let l = diag.localIP, !l.isEmpty { parts.append("本机 \(l)") }
                        return parts.joined(separator: " · ")
                    }()
                    HStack(spacing: 6) {
                        HStack(spacing: 4) {
                            Image(systemName: diag.displayTransportSymbol)
                                .font(.system(size: 10.5, weight: .semibold))
                            Text(diag.displayTransportLabel)
                                .font(.system(size: 11, weight: .semibold))
                        }
                        .foregroundStyle(p.ink)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2)
                        .background(p.tile, in: Capsule())
                        .overlay {
                            Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                        let ipSummary: String = {
                            var segs: [String] = []
                            if pollingHz > 0 {
                                segs.append("\(pollingHz) Hz")
                            }
                            if let r = diag.remoteIP, !r.isEmpty {
                                segs.append("对端 \(LanScanner.formatCompactDisplayIP(r))")
                            }
                            if let l = diag.localIP, !l.isEmpty {
                                segs.append("本机 \(LanScanner.formatCompactDisplayIP(l))")
                            }
                            return segs.joined(separator: " · ")
                        }()
                        if !ipSummary.isEmpty {
                            Text(ipSummary)
                                .font(.system(size: 12, weight: .medium).monospacedDigit())
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                    }
                    .help(fullTooltip.isEmpty ? metaLine : fullTooltip)
                }
            }

            Spacer(minLength: 8)

            StatusPill(
                text: peerLink.connectionStatusText,
                isOnline: peerLink.isConnected
            )

            if !peerLink.isConnected && discovered != nil {
                Button("重连") {
                    peerLink.reconnectNow()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
            }

            Button("断开") {
                state.disconnectActivePeerKeepingSlot()
            }
            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))

            Button {
                state.forgetPeer(hostId: peer.peerHostId)
            } label: {
                Image(systemName: "xmark")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(p.titanium)
                    .frame(width: 28, height: 28)
                    .background(p.tile, in: Circle())
                    .overlay {
                        Circle().strokeBorder(p.hairline, lineWidth: 0.5)
                    }
            }
            .buttonStyle(.plain)
            .accessibilityLabel("取消信任并移除 \(peer.peerHostName)")
            .help("断开并从已信任设备列表中移除")
        }
    }

    private func unpairedDiscoverySection(_ p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(alignment: .center, spacing: 8) {
                Text("附近设备")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(p.ink)

                Spacer(minLength: 8)

                Button {
                    peerLink.scanNow()
                } label: {
                    HStack(spacing: 5) {
                        if peerLink.isScanning {
                            ProgressView()
                                .controlSize(.small)
                                .scaleEffect(0.72)
                        } else {
                            Image(systemName: "arrow.clockwise")
                                .font(.system(size: 11, weight: .semibold))
                        }
                        Text("扫描")
                    }
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                .disabled(peerLink.isScanning)
            }

            if peerLink.discoveredHosts.isEmpty {
                AirInnerTile(radius: DS.innerTileRadius, padding: 14) {
                    HStack(spacing: 8) {
                        if peerLink.isScanning {
                            ProgressView()
                                .controlSize(.small)
                                .scaleEffect(0.75)
                            Text("正在扫描…")
                                .font(.system(size: 13))
                                .foregroundStyle(p.titanium)
                        } else {
                            Text("未发现设备")
                                .font(.system(size: 13))
                                .foregroundStyle(p.titanium)
                        }
                        Spacer()
                    }
                }
            } else {
                VStack(spacing: 8) {
                    ForEach(peerLink.discoveredHosts) { host in
                        AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                            HStack(alignment: .center, spacing: 10) {
                                let hostOS: ConnectedHostOS = host.os.lowercased() == "windows" ? .win : .mac
                                ZStack {
                                    RoundedRectangle(cornerRadius: 9, style: .continuous)
                                        .fill(p.surface)
                                        .overlay {
                                            RoundedRectangle(cornerRadius: 9, style: .continuous)
                                                .strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                    HostOSLogo(os: hostOS, style: .well(width: 20), tint: p.ink.opacity(0.88))
                                }
                                .frame(width: 32, height: 32)
                                .accessibilityHidden(true)

                                VStack(alignment: .leading, spacing: 2) {
                                    HStack(spacing: 6) {
                                        Text(host.hostName)
                                            .font(.system(size: 14, weight: .semibold))
                                            .foregroundStyle(p.ink)
                                            .lineLimit(1)

                                        osCapsuleTag(p, title: host.osDisplayLabel)
                                    }

                                    HStack(spacing: 5) {
                                        Image(systemName: host.isWired ? "cable.connector" : "wifi")
                                            .font(.system(size: 10.5, weight: .medium))
                                            .foregroundStyle(p.titanium)

                                        let linkLabel = host.isDirectLinkLocal ? "有线直连" : (host.isWired ? "有线" : "无线")
                                        Text("\(linkLabel) · \(LanScanner.formatCompactDisplayIP(host.activeEndpoint.ip))")
                                            .font(.system(size: 12, weight: .medium, design: .monospaced))
                                            .foregroundStyle(p.titanium)
                                            .lineLimit(1)
                                            .truncationMode(.middle)
                                    }
                                    .help(host.activeEndpoint.ip)
                                }

                                Spacer(minLength: 8)

                                Button("连接") {
                                    peerLink.connect(to: host)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                                .disabled(peerLink.isConnecting)
                            }
                        }
                    }
                }
            }

            // 低调可展开的手动 IP 回退
            VStack(alignment: .leading, spacing: 8) {
                Button {
                    withAnimation(.easeInOut(duration: 0.16)) {
                        showManualIpField.toggle()
                    }
                } label: {
                    HStack(spacing: 4) {
                        Text("手动输入 IP")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                        Image(systemName: showManualIpField ? "chevron.up" : "chevron.down")
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(p.titanium2)
                    }
                }
                .buttonStyle(.plain)

                if showManualIpField {
                    HStack(spacing: 8) {
                        TextField("192.168.1.100 或 fe80::...%en8", text: $manualIpText)
                            .textFieldStyle(.plain)
                            .font(.system(size: 13).monospacedDigit())
                            .foregroundStyle(p.ink)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 6)
                            .background(p.tile, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                            .overlay {
                                RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                            .onSubmit {
                                peerLink.connectToManualIP(manualIpText)
                            }

                        Button("连接") {
                            peerLink.connectToManualIP(manualIpText)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
                        .disabled(peerLink.isConnecting || !LanScanner.isValidHostIP(manualIpText))
                    }
                }
            }
        }
    }

    private func osCapsuleTag(_ p: DS.Palette, title: String) -> some View {
        Text(title)
            .font(.system(size: 11, weight: .semibold))
            .foregroundStyle(p.titanium)
            .padding(.horizontal, 7.5)
            .padding(.vertical, 2.5)
            .background(p.surface, in: Capsule())
            .overlay {
                Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
            }
    }

    // MARK: - 1.5 多信任设备快速切换槽

    private func trustedPeersQuickSwitchCard(_ p: DS.Palette, slots: [AppState.TrustedPeerSlot]) -> some View {
        let hasActivePeer = activePeerForFiltering != nil
        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 8) {
                    Text(hasActivePeer ? "其他已信任设备" : "已信任设备")
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Text("\(slots.count) 台")
                        .font(.system(size: 12, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                    Spacer(minLength: 6)
                    if hasActivePeer {
                        Text("点击可一键切换对端")
                            .font(.system(size: 11.5))
                            .foregroundStyle(p.titanium2)
                    }
                }

                VStack(spacing: 8) {
                    ForEach(slots) { slot in
                        let discovered = peerLink.discoveredHosts.first(where: { $0.hostId == slot.peerHostId })
                        let hostOS: ConnectedHostOS = slot.peerOs.lowercased() == "windows" ? .win : .mac
                        let osLabel = hostOS == .win ? "Windows" : "macOS"
                        let endpointIP = discovered?.activeEndpoint.ip ?? slot.lastKnownIP

                        AirInnerTile(radius: DS.innerTileRadius, padding: 10, isSelected: false) {
                            HStack(alignment: .center, spacing: 10) {
                                ZStack {
                                    RoundedRectangle(cornerRadius: 9, style: .continuous)
                                        .fill(p.surface)
                                        .overlay {
                                            RoundedRectangle(cornerRadius: 9, style: .continuous)
                                                .strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                    HostOSLogo(os: hostOS, style: .well(width: 20), tint: p.ink.opacity(0.88))
                                }
                                .frame(width: 32, height: 32)
                                .accessibilityHidden(true)

                                VStack(alignment: .leading, spacing: 2) {
                                    HStack(spacing: 6) {
                                        Text(slot.peerHostName)
                                            .font(.system(size: 13.5, weight: .semibold))
                                            .foregroundStyle(p.ink)
                                            .lineLimit(1)

                                        osCapsuleTag(p, title: osLabel)

                                        if discovered != nil {
                                            Text("附近在线")
                                                .font(.system(size: 11, weight: .medium))
                                                .foregroundStyle(p.titanium)
                                                .padding(.horizontal, 7)
                                                .padding(.vertical, 2)
                                                .background(p.surface, in: Capsule())
                                        }
                                    }

                                    if let endpointIP, !endpointIP.isEmpty {
                                        Text(LanScanner.formatCompactDisplayIP(endpointIP))
                                            .font(.system(size: 11.5, weight: .medium, design: .monospaced))
                                            .foregroundStyle(p.titanium)
                                            .lineLimit(1)
                                            .truncationMode(.middle)
                                    }
                                }

                                Spacer(minLength: 6)

                                Button(hasActivePeer ? "切换" : "连接") {
                                    state.connectToTrustedPeerSlot(slot)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: discovered != nil, height: 26))
                                .disabled(peerLink.isConnecting)

                                Button {
                                    state.removeTrustedPeerSlot(slot)
                                } label: {
                                    Image(systemName: "xmark")
                                        .font(.system(size: 10, weight: .semibold))
                                        .foregroundStyle(p.titanium)
                                        .frame(width: 24, height: 24)
                                        .background(p.surface, in: Circle())
                                        .overlay {
                                            Circle().strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel("移除已信任设备 \(slot.peerHostName)")
                                .help("从已信任设备列表中移除")
                            }
                        }
                    }
                }
            }
        }
    }

    private func arrangementShortcutStrip(_ p: DS.Palette) -> some View {
        AirCard(padding: 12) {
            HStack(alignment: .center, spacing: 10) {
                AirIconWell(systemImage: "rectangle.split.2x1", size: 30, iconSize: 13.5, radius: 9)
                VStack(alignment: .leading, spacing: 2) {
                    Text("屏幕排列与物理校准")
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Text("多屏等比画布与实屏标尺校准统一位于「显示器与排列」页签")
                        .font(.system(size: 12))
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }
                Spacer(minLength: 8)
                if let onOpenMonitorsArrangement {
                    Button("前往排列") {
                        onOpenMonitorsArrangement()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                }
            }
        }
    }

    // MARK: - 4. 共享物理显示器快速切换（极简单行）

    private func sharedDdcMonitorsCard(_ p: DS.Palette) -> some View {
        AirCard {
            VStack(alignment: .leading, spacing: 10) {
                Text("共享显示器")
                    .font(.system(size: 14.5, weight: .semibold))
                    .foregroundStyle(p.ink)

                VStack(spacing: 8) {
                    ForEach(peerLink.matchedDdcMonitors) { match in
                        AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                            HStack(spacing: 10) {
                                AirIconWell(systemImage: "display", size: 30, iconSize: 14, radius: 9)

                                Text(match.local.displayName)
                                    .font(.system(size: 13.5, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                    .lineLimit(1)

                                Spacer(minLength: 8)

                                if match.canPullBackViaPeerRelay {
                                    Button("切回本机") {
                                        state.pullBackDdcMonitorFromPeer(match)
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                                } else if match.local.isCurrentlyActiveLocally,
                                          let peerCode = match.peerAnchoredVcp60,
                                          let ext = state.externalControllers.first(where: { $0.displayKey == match.local.displayKey }) {
                                    Button("切换至 \(match.peerHostName)") {
                                        state.switchExternalDisplayInput(ext, to: peerCode)
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                } else {
                                    Text(match.local.isCurrentlyActiveLocally ? "本机活跃" : "离线")
                                        .font(.system(size: 12, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

// MARK: - 2. 全屏全局多机排列画布卡片（笔记本/外接显示器剪影 + 纯单色矢量 Apple / Windows Logo）

struct UnifiedArrangementCanvasCard: View {
    @ObservedObject var peerLink: PeerLinkController
    @ObservedObject var calibration: ScreenCalibrationController

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var coarseDragDisplays: [UnifiedDisplayPlacement]?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var displayedItems: [UnifiedDisplayPlacement] {
        coarseDragDisplays
            ?? calibration.liveDraftDisplays
            ?? peerLink.unifiedLayout?.displays
            ?? []
    }

    var body: some View {
        let p = palette
        AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 8) {
                    Text("排列")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(p.ink)

                    if calibration.isActive {
                        Text("校准中 · 拖动调整粗排")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }

                    Spacer(minLength: 8)

                    if calibration.isActive {
                        if calibration.isInitiator {
                            Button("完成校准") {
                                coarseDragDisplays = nil
                                calibration.commitAndFinishCalibration()
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                        } else {
                            Text("对端校准中")
                                .font(.system(size: 12, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .padding(.horizontal, 11)
                                .frame(height: 28)
                                .background(p.tile, in: Capsule())
                                .overlay {
                                    Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                                }
                        }
                    } else {
                        Button("校准屏幕") {
                            coarseDragDisplays = nil
                            calibration.startCalibrationFromLocal()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        .disabled(!calibration.canStartCalibration)
                    }
                }

                if displayedItems.isEmpty {
                    AirInnerTile(radius: DS.innerTileRadius, padding: 18) {
                        VStack(spacing: 8) {
                            Image(systemName: "rectangle.split.2x1")
                                .font(.system(size: 22, weight: .light))
                                .foregroundStyle(p.titanium2)
                            Text("暂无活跃显示器")
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                        }
                        .frame(maxWidth: .infinity)
                        .frame(minHeight: 170)
                    }
                } else {
                    UnifiedArrangementCanvasView(
                        displays: displayedItems,
                        isInteractive: calibration.isActive,
                        onPreviewDraft: { updated in
                            coarseDragDisplays = updated
                        },
                        onCommitDraft: { committed in
                            coarseDragDisplays = nil
                            calibration.applyCoarseArrangementChange(committed)
                        }
                    )
                }
            }
        }
        .onChange(of: calibration.isActive) { active in
            if !active {
                coarseDragDisplays = nil
            }
        }
    }
}

/// 全局俯视多屏等比排列画布（+X 右，+Y 下；默认只读预览，校准态解锁全屏独立磁吸粗排，渲染笔记本/显示器轮廓与方案 A 融合式桌面布局骨架）
private struct UnifiedArrangementCanvasView: View {
    let displays: [UnifiedDisplayPlacement]
    let isInteractive: Bool
    let onPreviewDraft: ([UnifiedDisplayPlacement]) -> Void
    let onCommitDraft: ([UnifiedDisplayPlacement]) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var draggingId: String?
    @State private var dragStartOriginMm: CGPoint?
    @State private var frozenLayoutScale: CGFloat?
    @State private var frozenWorldOrigin: CGPoint?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        GeometryReader { geo in
            let canvasSize = geo.size
            let transform = computeTransform(canvasSize: canvasSize)
            let activeScale = frozenLayoutScale ?? transform.scale
            let activeOffset = frozenWorldOrigin ?? transform.offset

            let seams = computeSeamSegments(scale: activeScale, offset: activeOffset)

            ZStack(alignment: .topLeading) {
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(p.tile)
                    .overlay {
                        RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                            .strokeBorder(p.hairline, lineWidth: 0.75)
                    }

                ForEach(displays) { disp in
                    let screenRect = rectInCanvas(for: disp, scale: activeScale, offset: activeOffset)
                    let isDragging = (draggingId == disp.id)
                    let hardwareFootExtra: CGFloat = disp.isBuiltin ? 6.5 : 10.0
                    let lipWidth = disp.isBuiltin ? screenRect.width * 1.14 : screenRect.width
                    let totalFrameW = max(screenRect.width, lipWidth)
                    let totalFrameH = screenRect.height + hardwareFootExtra

                    DisplaySilhouetteTile(
                        display: disp,
                        screenSize: screenRect.size,
                        isDragging: isDragging,
                        palette: p,
                        isDark: colorScheme == .dark
                    )
                    .frame(width: totalFrameW, height: totalFrameH, alignment: .top)
                    .position(
                        x: screenRect.midX,
                        y: screenRect.minY + totalFrameH / 2.0
                    )
                    .zIndex(isDragging ? 10 : 1)
                    .allowsHitTesting(isInteractive)
                    .gesture(
                        DragGesture(minimumDistance: 2, coordinateSpace: .named("unifiedArrangeCanvas"))
                            .onChanged { value in
                                guard isInteractive else { return }
                                if draggingId != disp.id {
                                    draggingId = disp.id
                                    dragStartOriginMm = CGPoint(x: disp.xMm, y: disp.yMm)
                                    frozenLayoutScale = transform.scale
                                    frozenWorldOrigin = transform.offset
                                }
                                let startMm = dragStartOriginMm ?? CGPoint(x: disp.xMm, y: disp.yMm)
                                let safeScale = max(Double(activeScale), 0.01)
                                let rawXMm = Double(startMm.x) + Double(value.translation.width) / safeScale
                                let rawYMm = Double(startMm.y) + Double(value.translation.height) / safeScale
                                let snapped = snapDisplay(
                                    moving: disp,
                                    proposedXMm: rawXMm,
                                    proposedYMm: rawYMm,
                                    others: displays.filter { $0.id != disp.id },
                                    snapThresholdMm: 10.0 / safeScale
                                )
                                var next = displays
                                if let idx = next.firstIndex(where: { $0.id == disp.id }) {
                                    next[idx].xMm = PeerLayoutEngine.round1(snapped.x)
                                    next[idx].yMm = PeerLayoutEngine.round1(snapped.y)
                                    onPreviewDraft(next)
                                }
                            }
                            .onEnded { _ in
                                guard isInteractive else {
                                    draggingId = nil
                                    dragStartOriginMm = nil
                                    frozenLayoutScale = nil
                                    frozenWorldOrigin = nil
                                    return
                                }
                                if let idx = displays.firstIndex(where: { $0.id == disp.id }) {
                                    let others = displays.filter { $0.id != disp.id }
                                    let resolved = resolveFinalNonOverlap(
                                        moving: displays[idx],
                                        others: others
                                    )
                                    var next = displays
                                    next[idx] = resolved
                                    onCommitDraft(next)
                                }
                                draggingId = nil
                                dragStartOriginMm = nil
                                frozenLayoutScale = nil
                                frozenWorldOrigin = nil
                            },
                        including: isInteractive ? .all : .none
                    )
                }

                // 同机相邻屏磁吸缝（柔和单色）
                ForEach(Array(seams.intraHost.enumerated()), id: \.offset) { _, seg in
                    Path { path in
                        path.move(to: seg.start)
                        path.addLine(to: seg.end)
                    }
                    .stroke(p.seamIntraHost, style: StrokeStyle(lineWidth: 1.5, lineCap: .round))
                    .allowsHitTesting(false)
                }

                // 跨机接触光学翡翠缝（支持 Mac ↔ Win 与 Mac ↔ Mac 同构双机）
                ForEach(Array(seams.crossHost.enumerated()), id: \.offset) { _, seg in
                    Path { path in
                        path.move(to: seg.start)
                        path.addLine(to: seg.end)
                    }
                    .stroke(p.seamCrossHost.opacity(0.24), style: StrokeStyle(lineWidth: 6, lineCap: .round))
                    .allowsHitTesting(false)

                    Path { path in
                        path.move(to: seg.start)
                        path.addLine(to: seg.end)
                    }
                    .stroke(p.seamCrossHost, style: StrokeStyle(lineWidth: 2.0, lineCap: .round))
                    .allowsHitTesting(false)
                }
            }
            .coordinateSpace(name: "unifiedArrangeCanvas")
        }
        .frame(height: 268)
    }

    private func computeTransform(canvasSize: CGSize) -> (scale: CGFloat, offset: CGPoint) {
        guard let box = PeerLayoutEngine.boundingBoxMm(of: displays) else {
            return (0.15, CGPoint(x: canvasSize.width / 2, y: canvasSize.height / 2))
        }
        let padX: CGFloat = 46
        let padY: CGFloat = 38
        let availW = max(120, canvasSize.width - padX * 2)
        let availH = max(100, canvasSize.height - padY * 2)
        let fitScale = min(availW / max(box.width, 100), availH / max(box.height, 100))
        let clampedScale = min(max(fitScale, 0.05), 0.28)
        let scaledW = box.width * clampedScale
        let scaledH = box.height * clampedScale
        let offsetX = (canvasSize.width - scaledW) / 2.0 - box.minX * clampedScale
        let offsetY = (canvasSize.height - scaledH) / 2.0 - box.minY * clampedScale - 3.0
        return (clampedScale, CGPoint(x: offsetX, y: offsetY))
    }

    private func rectInCanvas(for disp: UnifiedDisplayPlacement, scale: CGFloat, offset: CGPoint) -> CGRect {
        CGRect(
            x: CGFloat(disp.xMm) * scale + offset.x,
            y: CGFloat(disp.yMm) * scale + offset.y,
            width: max(28, CGFloat(disp.widthMm) * scale),
            height: max(22, CGFloat(disp.heightMm) * scale)
        )
    }

    private func snapDisplay(
        moving: UnifiedDisplayPlacement,
        proposedXMm: Double,
        proposedYMm: Double,
        others: [UnifiedDisplayPlacement],
        snapThresholdMm: Double
    ) -> (x: Double, y: Double) {
        var bestX = proposedXMm
        var bestDx = snapThresholdMm
        var bestY = proposedYMm
        var bestDy = snapThresholdMm

        for other in others {
            // 水平边缘吸附 + 对齐参考线（左右贴边、左/中/右对齐）
            let xCandidates: [Double] = [
                other.maxXMm,
                other.xMm - moving.widthMm,
                other.xMm,
                other.maxXMm - moving.widthMm,
                other.midXMm - moving.widthMm * 0.5,
            ]
            for cx in xCandidates {
                let d = abs(proposedXMm - cx)
                if d < bestDx {
                    bestDx = d
                    bestX = cx
                }
            }

            // 垂直边缘吸附 + 对齐参考线（上下贴边、顶/中/底对齐）
            let yCandidates: [Double] = [
                other.maxYMm,
                other.yMm - moving.heightMm,
                other.yMm,
                other.maxYMm - moving.heightMm,
                other.midYMm - moving.heightMm * 0.5,
            ]
            for cy in yCandidates {
                let d = abs(proposedYMm - cy)
                if d < bestDy {
                    bestDy = d
                    bestY = cy
                }
            }
        }
        return (bestX, bestY)
    }

    private func resolveFinalNonOverlap(
        moving: UnifiedDisplayPlacement,
        others: [UnifiedDisplayPlacement]
    ) -> UnifiedDisplayPlacement {
        let pushed = PeerLayoutEngine.pushOverlappingDisplaysOutward(moving: [moving], fixed: others)
        return pushed.first ?? moving
    }

    private func computeSeamSegments(
        scale: CGFloat,
        offset: CGPoint
    ) -> (crossHost: [(start: CGPoint, end: CGPoint)], intraHost: [(start: CGPoint, end: CGPoint)]) {
        var crossHost: [(start: CGPoint, end: CGPoint)] = []
        var intraHost: [(start: CGPoint, end: CGPoint)] = []
        let maxGapMm = 15.0
        let minOverlapMm = 20.0

        for i in 0..<displays.count {
            for j in (i + 1)..<displays.count {
                let a = displays[i]
                let b = displays[j]
                let isCrossHost = a.hostId != b.hostId

                let vStart = max(a.yMm, b.yMm)
                let vEnd = min(a.maxYMm, b.maxYMm)
                if vEnd - vStart >= minOverlapMm {
                    if abs(b.xMm - a.maxXMm) <= maxGapMm {
                        let xMm = (a.maxXMm + b.xMm) * 0.5
                        let seg = (
                            CGPoint(x: CGFloat(xMm) * scale + offset.x, y: CGFloat(vStart) * scale + offset.y),
                            CGPoint(x: CGFloat(xMm) * scale + offset.x, y: CGFloat(vEnd) * scale + offset.y)
                        )
                        if isCrossHost { crossHost.append(seg) } else { intraHost.append(seg) }
                    } else if abs(a.xMm - b.maxXMm) <= maxGapMm {
                        let xMm = (b.maxXMm + a.xMm) * 0.5
                        let seg = (
                            CGPoint(x: CGFloat(xMm) * scale + offset.x, y: CGFloat(vStart) * scale + offset.y),
                            CGPoint(x: CGFloat(xMm) * scale + offset.x, y: CGFloat(vEnd) * scale + offset.y)
                        )
                        if isCrossHost { crossHost.append(seg) } else { intraHost.append(seg) }
                    }
                }

                let hStart = max(a.xMm, b.xMm)
                let hEnd = min(a.maxXMm, b.maxXMm)
                if hEnd - hStart >= minOverlapMm {
                    if abs(b.yMm - a.maxYMm) <= maxGapMm {
                        let yMm = (a.maxYMm + b.yMm) * 0.5
                        let seg = (
                            CGPoint(x: CGFloat(hStart) * scale + offset.x, y: CGFloat(yMm) * scale + offset.y),
                            CGPoint(x: CGFloat(hEnd) * scale + offset.x, y: CGFloat(yMm) * scale + offset.y)
                        )
                        if isCrossHost { crossHost.append(seg) } else { intraHost.append(seg) }
                    } else if abs(a.yMm - b.maxYMm) <= maxGapMm {
                        let yMm = (b.maxYMm + a.yMm) * 0.5
                        let seg = (
                            CGPoint(x: CGFloat(hStart) * scale + offset.x, y: CGFloat(yMm) * scale + offset.y),
                            CGPoint(x: CGFloat(hEnd) * scale + offset.x, y: CGFloat(yMm) * scale + offset.y)
                        )
                        if isCrossHost { crossHost.append(seg) } else { intraHost.append(seg) }
                    }
                }
            }
        }
        return (crossHost, intraHost)
    }
}

/// 单个屏幕硬件轮廓块（内置屏 = 笔记本剪影 + 键盘底座；外接屏 = 显示器边框 + 支架颈 + 扁平底座；
/// 融合式方案 A 桌面布局骨架：macOS 顶部菜单栏 + 底部居中悬浮 Dock；Windows 顶部留空 + 底部贯穿实心任务栏）
private struct DisplaySilhouetteTile: View {
    let display: UnifiedDisplayPlacement
    let screenSize: CGSize
    let isDragging: Bool
    let palette: DS.Palette
    let isDark: Bool

    var body: some View {
        let hostOS: ConnectedHostOS = display.hostOs.lowercased() == "windows" ? .win : .mac
        let skeletonTint: Color = {
            if isDragging {
                return palette.inkCapsuleText
            }
            return isDark
                ? Color(hex: 0xF5F5F7)
                : Color(hex: 0x111114)
        }()
        let bezelColor = isDragging ? palette.ink : palette.ink.opacity(isDark ? 0.54 : 0.46)
        let standColor = isDragging ? palette.ink.opacity(0.85) : palette.titanium.opacity(0.75)
        let screenCornerRadius: CGFloat = 7.0
        let borderWidth: CGFloat = 1.6
        // 为底部任务栏或顶栏+Dock留出文字视觉重心呼吸空间
        let labelBottomPadding: CGFloat = hostOS == .win
            ? min(10.0, max(5.0, screenSize.height * 0.11))
            : 1.0

        VStack(spacing: 0) {
            ZStack {
                RoundedRectangle(cornerRadius: screenCornerRadius, style: .continuous)
                    .fill(isDragging ? palette.inkCapsuleFill : palette.surface)
                    .overlay {
                        DisplayDesktopSkeletonOverlay(
                            os: hostOS,
                            cornerRadius: screenCornerRadius,
                            borderWidth: borderWidth,
                            tint: skeletonTint,
                            isInverted: isDragging
                        )
                    }
                    .overlay {
                        RoundedRectangle(cornerRadius: screenCornerRadius, style: .continuous)
                            .strokeBorder(bezelColor, lineWidth: borderWidth)
                    }
                    .shadow(
                        color: palette.cardShadow.opacity(isDragging ? 1.8 : 0.7),
                        radius: isDragging ? 10 : 3,
                        x: 0,
                        y: isDragging ? 4 : 1.5
                    )

                VStack(spacing: 2.5) {
                    if !display.hostName.isEmpty && screenSize.height >= 42 {
                        Text(display.hostName)
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(isDragging ? palette.inkCapsuleText.opacity(0.95) : palette.ink)
                            .lineLimit(1)
                            .truncationMode(.tail)
                            .padding(.horizontal, 6)
                            .padding(.vertical, 1.5)
                            .background {
                                Capsule().fill(
                                    isDragging
                                        ? palette.inkCapsuleText.opacity(0.18)
                                        : palette.tile.opacity(0.94)
                                )
                            }
                            .padding(.horizontal, 5)
                    }

                    if screenSize.height >= 64 {
                        Text(display.name)
                            .font(.system(size: 10.5, weight: .medium))
                            .foregroundStyle(isDragging ? palette.inkCapsuleText.opacity(0.84) : palette.titanium)
                            .lineLimit(1)
                            .truncationMode(.tail)
                            .padding(.horizontal, 6)
                    }
                }
                .padding(.bottom, labelBottomPadding)
            }
            .frame(width: screenSize.width, height: screenSize.height)

            // 硬件形态底座：内置屏 -> 笔记本键盘唇；外接屏 -> 显示器支架颈 + 底座
            if display.isBuiltin {
                LaptopBaseLipShape()
                    .fill(standColor)
                    .frame(width: screenSize.width * 1.14, height: 4.5)
                    .padding(.top, 1.0)
            } else {
                Rectangle()
                    .fill(standColor)
                    .frame(width: 7, height: 5)
                Capsule()
                    .fill(standColor)
                    .frame(width: min(max(screenSize.width * 0.36, 18), 34), height: 3)
            }
        }
    }
}

/// 笔记本底座键盘唇（平顶圆底，兼容 macOS 13+）
private struct LaptopBaseLipShape: Shape {
    func path(in rect: CGRect) -> Path {
        let r = min(3.5, min(rect.height, rect.width / 2.0))
        var path = Path()
        path.move(to: CGPoint(x: rect.minX, y: rect.minY))
        path.addLine(to: CGPoint(x: rect.maxX, y: rect.minY))
        path.addLine(to: CGPoint(x: rect.maxX, y: rect.maxY - r))
        path.addQuadCurve(
            to: CGPoint(x: rect.maxX - r, y: rect.maxY),
            control: CGPoint(x: rect.maxX, y: rect.maxY)
        )
        path.addLine(to: CGPoint(x: rect.minX + r, y: rect.maxY))
        path.addQuadCurve(
            to: CGPoint(x: rect.minX, y: rect.maxY - r),
            control: CGPoint(x: rect.minX, y: rect.maxY)
        )
        path.closeSubpath()
        return path
    }
}

// MARK: - 3. 极简 Apple 风格控制行卡片（跨屏键鼠 + 剪贴板与文件共享，零冗长段落说明）

private struct SynergyControlsCard: View {
    @ObservedObject var softKvm: SoftKvmController
    @ObservedObject var clipboardSync: ClipboardSyncController
    let peerOs: String?

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        let clipEnabledBinding = Binding<Bool>(
            get: { clipboardSync.isEnabled },
            set: { clipboardSync.isEnabled = $0 }
        )
        let roleBinding = Binding<SoftKvmRole>(
            get: { softKvm.role },
            set: { softKvm.setRole($0) }
        )

        AirCard {
            VStack(alignment: .leading, spacing: 0) {
                // Row 1: 跨屏键鼠
                controlRow(p, icon: "keyboard", title: "跨屏键鼠") {
                    InkToggle(isOn: $softKvm.isEnabled, useJadeWhenOn: true)
                }

                if softKvm.isEnabled && !softKvm.isAccessibilityTrusted {
                    rowDivider(p)
                    HStack(spacing: 10) {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.ember)
                        Text("需要「设备控制和数据访问」权限")
                            .font(.system(size: 13, weight: .medium))
                            .foregroundStyle(p.ink)
                        Spacer(minLength: 8)
                        Button("前往授权") {
                            softKvm.requestAccessibilityPermission()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
                    }
                    .padding(.vertical, 10)
                }

                rowDivider(p)

                // Row 2: 设备角色（主控 / 被控）
                controlRow(p, icon: "switch.2", title: "设备角色") {
                    GlassSegmentedCapsule(
                        selection: roleBinding,
                        options: [SoftKvmRole.controller, .controlled],
                        height: 30
                    ) { role in
                        role == .controller ? "主控" : "被控"
                    }
                    .frame(width: 132)
                }

                if softKvm.role == .controller {
                    rowDivider(p)

                    // Row 3: 穿越快捷键（Toggle 模式可点击录制自定义 + 一键恢复默认 ⌃ + ⌘ + K，仅主控显示）
                    KvmToggleHotkeyControlRow(softKvm: softKvm)
                }

                rowDivider(p)

                // Row 4: 修饰键映射（同构 Mac ↔ Mac 原生直通；跨系统 Option → Win，Cmd → Alt）
                controlRow(p, icon: "arrow.left.arrow.right", title: "按键映射") {
                    let isHomogeneousMac = peerOs?.lowercased() == "macos"
                    staticSpecBadge(
                        p,
                        text: isHomogeneousMac ? "同构直通（⌘ / ⌥ 原生保持）" : "⌥ → Win · ⌘ → Alt"
                    )
                }

                rowDivider(p)

                // Row 4: 剪贴板共用与跨机文件拖拽
                controlRow(p, icon: "doc.on.clipboard", title: "剪贴板共用与文件拖拽") {
                    InkToggle(isOn: clipEnabledBinding, useJadeWhenOn: true)
                }

                rowDivider(p)

                // Row 5: 接收文件夹
                controlRow(p, icon: "folder", title: "接收文件夹") {
                    let folderName = URL(fileURLWithPath: clipboardSync.defaultPasteDirectoryPath).lastPathComponent
                    HStack(spacing: 6) {
                        Button(folderName.isEmpty ? "下载" : folderName) {
                            clipboardSync.chooseDefaultPasteDirectory()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Button {
                            clipboardSync.openDefaultPasteDirectory()
                        } label: {
                            Image(systemName: "arrow.up.forward.square")
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .frame(width: 28, height: 28)
                                .background(p.tile, in: Circle())
                        }
                        .buttonStyle(.plain)
                        .help("在访达中打开")
                    }
                }
            }
        }
    }

    private func staticSpecBadge(_ p: DS.Palette, text: String) -> some View {
        Text(text)
            .font(.system(size: 12.5, weight: .medium))
            .foregroundStyle(p.titanium)
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(p.tile, in: Capsule())
            .overlay {
                Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
            }
    }

    private func controlRow<Trailing: View>(
        _ p: DS.Palette,
        icon: String,
        title: String,
        @ViewBuilder trailing: () -> Trailing
    ) -> some View {
        HStack(alignment: .center, spacing: 12) {
            AirIconWell(systemImage: icon, size: 30, iconSize: 13.5, radius: 9)
            Text(title)
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(p.ink)
            Spacer(minLength: 10)
            trailing()
        }
        .padding(.vertical, 9)
    }

    private func rowDivider(_ p: DS.Palette) -> some View {
        Rectangle()
            .fill(p.hairline)
            .frame(height: 0.5)
            .padding(.leading, 42)
    }
}

// MARK: - Toggle 穿越快捷键可点击录制控件（默认 ⌃ + ⌘ + K + 一键恢复默认 + 合法性与冲突内联单色提示）

private struct KvmToggleHotkeyControlRow: View {
    @ObservedObject var softKvm: SoftKvmController

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var isRecording = false
    @State private var validationHint: String?
    @State private var keyMonitor: Any?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        let isDefault = (softKvm.toggleHotkey == .defaultToggle)

        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 12) {
                AirIconWell(systemImage: "command", size: 30, iconSize: 13.5, radius: 9)
                VStack(alignment: .leading, spacing: 1.5) {
                    Text("穿越快捷键")
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(p.ink)
                    Text("按一次切换跨屏通道开关")
                        .font(.system(size: 11.5, weight: .regular))
                        .foregroundStyle(p.titanium2)
                }
                Spacer(minLength: 10)

                HStack(spacing: 6) {
                    Button {
                        if isRecording {
                            stopRecording(clearHint: true)
                        } else {
                            startRecording()
                        }
                    } label: {
                        HStack(spacing: 5) {
                            if isRecording {
                                Circle()
                                    .fill(p.ink)
                                    .frame(width: 5.5, height: 5.5)
                            }
                            Text(isRecording ? "请按下快捷键…" : softKvm.toggleHotkey.displayString)
                                .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                                .foregroundStyle(isRecording ? p.ink : p.ink)
                                .lineLimit(1)
                        }
                        .padding(.horizontal, 11)
                        .padding(.vertical, 5.5)
                        .background(isRecording ? p.surface : p.tile, in: Capsule())
                        .overlay {
                            Capsule()
                                .strokeBorder(isRecording ? p.ink.opacity(0.65) : p.hairline, lineWidth: isRecording ? 1.2 : 0.75)
                        }
                    }
                    .buttonStyle(.plain)
                    .help(isRecording ? "点击取消录制" : "点击录制自定义跨屏切换快捷键")

                    if isRecording {
                        Button("取消") {
                            stopRecording(clearHint: true)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    } else if !isDefault {
                        Button {
                            softKvm.toggleHotkey = .defaultToggle
                            validationHint = nil
                        } label: {
                            Image(systemName: "arrow.counterclockwise")
                                .font(.system(size: 11.5, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .frame(width: 26, height: 26)
                                .background(p.tile, in: Circle())
                                .overlay {
                                    Circle().strokeBorder(p.hairline, lineWidth: 0.75)
                                }
                        }
                        .buttonStyle(.plain)
                        .help("恢复默认（\(SoftKvmToggleHotkeyConfig.defaultToggle.displayString)）")
                        .accessibilityLabel("恢复默认穿越快捷键")
                    }
                }
            }
            .padding(.vertical, 9)

            if let hint = validationHint, !hint.isEmpty {
                HStack(spacing: 6) {
                    Image(systemName: "exclamationmark.circle")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(p.ember)
                    Text(hint)
                        .font(.system(size: 11.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .lineLimit(2)
                }
                .padding(.leading, 42)
                .padding(.bottom, 8)
            }
        }
        .onDisappear {
            stopRecording(clearHint: false)
        }
    }

    private func startRecording() {
        stopRecording(clearHint: false)
        validationHint = nil
        isRecording = true
        softKvm.isRecordingCustomTrigger = true

        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .flagsChanged]) { event in
            guard isRecording else { return event }
            if event.type == .flagsChanged {
                return nil
            }
            handleRecordedKeyDown(event)
            return nil
        }
    }

    private func stopRecording(clearHint: Bool) {
        if let monitor = keyMonitor {
            NSEvent.removeMonitor(monitor)
            keyMonitor = nil
        }
        if isRecording {
            isRecording = false
            softKvm.isRecordingCustomTrigger = false
        }
        if clearHint {
            validationHint = nil
        }
    }

    private func handleRecordedKeyDown(_ event: NSEvent) {
        let keyCode = event.keyCode
        let cgFlags = Self.cgEventFlags(from: event.modifierFlags)
        let validation = SoftKvmToggleHotkeyConfig.validate(
            keyCode: keyCode,
            modifierFlagsRaw: cgFlags.rawValue
        )
        guard validation.isValid else {
            validationHint = validation.errorMessage ?? "无效快捷键组合"
            return
        }

        let candidate = SoftKvmToggleHotkeyConfig(
            keyCode: keyCode,
            modifierFlagsRaw: cgFlags.rawValue
        )
        if let conflictMessage = Self.detectConflict(for: candidate) {
            validationHint = conflictMessage
            return
        }

        softKvm.toggleHotkey = candidate
        validationHint = nil
        stopRecording(clearHint: false)
    }

    private static func cgEventFlags(from flags: NSEvent.ModifierFlags) -> CGEventFlags {
        let relevant = flags.intersection(.deviceIndependentFlagsMask)
        var out: CGEventFlags = []
        if relevant.contains(.control) { out.insert(.maskControl) }
        if relevant.contains(.option) { out.insert(.maskAlternate) }
        if relevant.contains(.shift) { out.insert(.maskShift) }
        if relevant.contains(.command) { out.insert(.maskCommand) }
        return out
    }

    private static func detectConflict(for candidate: SoftKvmToggleHotkeyConfig) -> String? {
        let mods = CGEventFlags(rawValue: candidate.modifierFlagsRaw)
        let onlyCmd = (mods == .maskCommand)
        let reservedCmdKeyCodes: Set<UInt16> = [
            UInt16(kVK_ANSI_Q),
            UInt16(kVK_ANSI_W),
            UInt16(kVK_ANSI_H),
            UInt16(kVK_ANSI_M),
            UInt16(kVK_Tab),
            UInt16(kVK_Space),
        ]
        if onlyCmd && reservedCmdKeyCodes.contains(candidate.keyCode) {
            return "与系统常用快捷键 \(candidate.displayString) 冲突，请更换组合"
        }

        let carbonMods = carbonModifiers(from: mods)
        let inputBindings = InputHotkeyStore().allBindings()
        for (source, binding) in inputBindings {
            if binding.keyCode == UInt32(candidate.keyCode) && binding.carbonModifiers == carbonMods {
                return "与切源快捷键（\(source.displayName)）冲突，请更换组合"
            }
        }
        return nil
    }

    private static func carbonModifiers(from flags: CGEventFlags) -> UInt32 {
        var mask: UInt32 = 0
        if flags.contains(.maskControl) { mask |= HotkeyBinding.controlMask }
        if flags.contains(.maskAlternate) { mask |= HotkeyBinding.optionMask }
        if flags.contains(.maskShift) { mask |= HotkeyBinding.shiftMask }
        if flags.contains(.maskCommand) { mask |= HotkeyBinding.commandMask }
        return mask
    }
}
