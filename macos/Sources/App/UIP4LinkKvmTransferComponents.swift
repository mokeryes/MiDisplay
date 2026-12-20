import AppKit
import Carbon.HIToolbox
import Combine
import SwiftUI

// MARK: - Shared Small Badges & Formatting Helpers (P2 Theme Driven, Zero Blue, Zero Emoji)

private struct UIP4MetaTag: View {
    let text: String
    var symbol: String? = nil
    var tone: Tone = .neutral

    enum Tone {
        case neutral
        case positive
        case warning
        case error
    }

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let fg: Color = {
            switch tone {
            case .neutral: return p.secondary
            case .positive: return p.positiveText
            case .warning: return p.warningText
            case .error: return p.errorText
            }
        }()
        let bg: Color = {
            switch tone {
            case .neutral: return p.surface
            case .positive: return p.positiveWash
            case .warning: return p.warningWash
            case .error: return p.errorWash
            }
        }()

        HStack(spacing: 4) {
            if let symbol {
                Image(systemName: symbol)
                    .font(.system(size: 10, weight: .semibold))
            }
            Text(text)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold, forceTabular: true))
                .lineLimit(1)
        }
        .foregroundStyle(fg)
        .padding(.horizontal, 7.5)
        .padding(.vertical, 2.5)
        .background {
            Capsule().fill(bg)
        }
        .overlay {
            Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }
}

private enum UIP4TransferFormatting {
    static func formatSpeed(_ bytesPerSec: Double) -> String? {
        guard bytesPerSec.isFinite, bytesPerSec >= 1 else { return nil }
        return "\(TransferProgressSnapshot.formatByteCount(UInt64(bytesPerSec.rounded())))/s"
    }

    static func formatEta(_ seconds: Int?) -> String? {
        guard let seconds, seconds >= 0 else { return nil }
        if seconds < 60 { return "剩余 \(seconds) 秒" }
        let mins = seconds / 60
        let secs = seconds % 60
        if mins < 60 { return "剩余 \(mins) 分 \(secs) 秒" }
        let hours = mins / 60
        let remMins = mins % 60
        return "剩余 \(hours) 小时 \(remMins) 分"
    }

    static func osDisplayLabel(_ raw: String) -> String {
        let lower = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if lower == "windows" || lower == "win" { return "Windows" }
        if lower == "macos" || lower == "mac" || lower == "darwin" { return "macOS" }
        return raw.isEmpty ? "未知系统" : raw
    }

    static func osIconName(_ raw: String) -> String {
        let lower = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return (lower == "windows" || lower == "win") ? "desktopcomputer" : "laptopcomputer"
    }
}

// MARK: - Peer-02A · 入站连接请求置顶横幅 (N02)

struct UIP4PendingTrustRequestBanner: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme
    @State private var nowMs: Int64 = PeerLayoutEngine.currentEpochMs()

    private let ticker = Timer.publish(every: 1.0, on: .main, in: .common).autoconnect()

    var body: some View {
        if let request = adapter.pendingTrustRequestModel() {
            let p = theme.palette
            let status = request.evaluate(nowMs: nowMs)
            let canApprove = request.canApprove(nowMs: nowMs)
            let remainingSec: Int? = request.expiresAtMs.map { max(0, Int(($0 - nowMs + 999) / 1000)) }
            let subtitle: String = {
                switch status {
                case .pending:
                    let secPart = remainingSec.map { " · 约 \($0) 秒后过期" } ?? ""
                    return "\(request.os) · \(LanScanner.formatCompactDisplayIP(request.ip))\(secPart)"
                case .expired:
                    return "该连接请求已过期，请让对端重新发起连接"
                case .none:
                    return ""
                }
            }()

            UIBaseGroup(
                title: "收到新的连接请求",
                subtitle: "关闭窗口或切换页面不会代您同意此请求"
            ) {
                UIP4MetaTag(
                    text: status == .expired ? "已过期" : "待审批",
                    symbol: status == .expired ? "clock.badge.exclamationmark" : "person.badge.shield.checkmark",
                    tone: status == .expired ? .warning : .positive
                )
            } content: {
                HStack(alignment: .center, spacing: p.spaceRow) {
                    RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                        .fill(p.tile)
                        .frame(width: 38, height: 38)
                        .overlay {
                            Image(systemName: UIP4TransferFormatting.osIconName(request.os))
                                .font(.system(size: 16, weight: .semibold))
                                .foregroundStyle(p.ink)
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                        }

                    VStack(alignment: .leading, spacing: 3) {
                        Text("\(request.hostName) 请求建立多机协同连接")
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                        Text(subtitle)
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .medium, forceTabular: true))
                            .foregroundStyle(status == .expired ? p.warningText : p.secondary)
                            .lineLimit(2)
                    }

                    Spacer(minLength: p.spaceInline)

                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "拒绝",
                            variant: .outlined,
                            compact: true
                        ) {
                            state.peerLink.rejectPendingTrustRequest()
                            adapter.synchronize()
                        }

                        UIBaseActionButton(
                            title: "允许",
                            systemImage: "checkmark",
                            variant: .prominent,
                            isDisabled: !canApprove,
                            compact: true
                        ) {
                            guard request.canApprove(nowMs: PeerLayoutEngine.currentEpochMs()) else { return }
                            state.peerLink.approvePendingTrustRequest()
                            adapter.synchronize()
                        }
                    }
                }
            }
            .onReceive(ticker) { _ in
                nowMs = PeerLayoutEngine.currentEpochMs()
            }
            .onAppear {
                nowMs = PeerLayoutEngine.currentEpochMs()
            }
        }
    }
}

// MARK: - Peer-02B · 应用内点名二次确认横幅（解除配对 / 移除历史信任 / 主机切换防串台）

struct UIP4PeerConfirmationOverlayBanner: View {
    @ObservedObject var adapter: UITransitionAdapter

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            if let confirm = adapter.pendingPeerConfirmation {
                UIBaseInlineNotice(
                    kind: confirm.isDestructive ? .restricted : .recoverable,
                    title: confirm.title,
                    reason: confirm.message,
                    primaryActionTitle: confirm.confirmLabel,
                    onPrimaryAction: {
                        adapter.executeConfirmedPeerAction()
                    },
                    secondaryActionTitle: "取消",
                    onSecondaryAction: {
                        adapter.cancelPendingPeerConfirmations()
                    }
                )
            }

            if let switchPrompt = adapter.pendingPeerSwitchPrompt {
                UIBaseInlineNotice(
                    kind: .recoverable,
                    title: switchPrompt.title,
                    reason: switchPrompt.message,
                    primaryActionTitle: switchPrompt.confirmLabel,
                    onPrimaryAction: {
                        adapter.confirmPendingPeerSwitch()
                    },
                    secondaryActionTitle: "取消",
                    onSecondaryAction: {
                        adapter.cancelPendingPeerConfirmations()
                    }
                )
            }
        }
    }
}

// MARK: - Peer-02C · 当前连接与历史信任主机列表 (N03, N04, N05, D14)

struct UIP4PeerConnectionAndHistorySection: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let directory = adapter.peerDirectoryModel()
        let activePeer = directory.activePeer
        let trustedHistory = directory.trustedHistoryPeers

        VStack(alignment: .leading, spacing: p.spaceSection) {
            UIP4PeerConfirmationOverlayBanner(adapter: adapter)

            UIBaseGroup(
                title: "当前连接",
                subtitle: activePeer != nil
                    ? "节点目录共 \(directory.peers.count) 台记录 · 已同步双向通道"
                    : "尚未配对活动对端，可在下方发现列表或历史信任记录中发起连接"
            ) {
                if let peer = activePeer {
                    peerStateTag(for: peer.state)
                }
            } content: {
                if let peer = activePeer {
                    activePeerContent(peer: peer, palette: p)
                } else {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "当前无活动连接主机",
                        reason: "在局域网或有线直连中扫描并选择目标电脑，或点击下方历史信任主机一键重连。"
                    )
                }

                if let err = state.peerLink.connectionError, !err.isEmpty {
                    UIBaseInlineNotice(
                        kind: .restricted,
                        title: "连接异常",
                        reason: err
                    )
                }

                if let notice = state.peerLink.lastRelayNotice, !notice.isEmpty {
                    UIBaseInlineNotice(
                        kind: state.peerLink.lastRelayNoticeIsError ? .recoverable : .empty,
                        title: state.peerLink.lastRelayNoticeIsError ? "中继提示" : "中继状态",
                        reason: notice
                    )
                }
            }

            if !trustedHistory.isEmpty {
                UIBaseGroup(
                    title: activePeer != nil ? "其他已信任主机" : "历史信任主机",
                    subtitle: "已过滤当前活动对端 · 切换主机将清理旧会话输入并暂停旧传输以防串台"
                ) {
                    UIP4MetaTag(text: "\(trustedHistory.count) 台")
                } content: {
                    VStack(spacing: p.spaceInline) {
                        ForEach(trustedHistory) { peer in
                            trustedHistoryRow(peer: peer, hasActivePeer: activePeer != nil, palette: p)
                        }
                    }
                }
            }
        }
    }

    private func activePeerContent(
        peer: UIP4LinkKvmTransfer.PeerSummary,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let diag = state.peerLink.linkDiagnostics
        let discovered = state.peerLink.pairedDiscoveredHost

        return VStack(alignment: .leading, spacing: p.spaceRow) {
            HStack(alignment: .center, spacing: p.spaceRow) {
                RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                    .fill(p.tile)
                    .frame(width: 40, height: 40)
                    .overlay {
                        Image(systemName: UIP4TransferFormatting.osIconName(peer.os))
                            .font(.system(size: 17, weight: .semibold))
                            .foregroundStyle(p.ink)
                    }
                    .overlay {
                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                            .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }

                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 6) {
                        Text(peer.hostName)
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 15, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)

                        UIP4MetaTag(text: UIP4TransferFormatting.osDisplayLabel(peer.os))

                        if !peer.localTransportLabel.isEmpty {
                            UIP4MetaTag(
                                text: peer.localTransportLabel,
                                symbol: peer.isWired ? "cable.connector" : "wifi",
                                tone: peer.isWired ? .positive : .neutral
                            )
                        }

                        if peer.shouldRenderActiveAgentSession, let session = peer.activeAgentSession {
                            UIP4MetaTag(
                                text: "\(session.agentLabel) · \(session.stateLabel)",
                                symbol: "sparkles",
                                tone: .neutral
                            )
                        }
                    }

                    HStack(spacing: 8) {
                        if let pollingLabel = peer.mousePollingRateLabel {
                            Text("鼠标回报率 \(pollingLabel)")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                                .foregroundStyle(p.ink)
                        }
                        if let rtt = peer.rttMs {
                            Text("RTT \(rtt) ms")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(peer.isHighLatencyWarning ? p.warningText : p.secondary)
                        }
                        if !peer.activeIp.isEmpty {
                            Text(LanScanner.formatCompactDisplayIP(peer.activeIp))
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(p.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                    }
                }

                Spacer(minLength: p.spaceInline)

                HStack(spacing: p.spaceInline) {
                    if !state.peerLink.isConnected && discovered != nil {
                        UIBaseActionButton(
                            title: "重连",
                            systemImage: "arrow.clockwise",
                            variant: .prominent,
                            compact: true
                        ) {
                            state.peerLink.reconnectNow()
                        }
                    }

                    UIBaseActionButton(
                        title: "断开",
                        variant: .outlined,
                        compact: true,
                        accessibilityHintText: "断开当前会话但保留历史信任槽位"
                    ) {
                        adapter.requestDisconnectActivePeer()
                    }

                    UIBaseActionButton(
                        title: "解除配对",
                        variant: .destructive,
                        compact: true,
                        accessibilityHintText: "打开二次确认，清除当前活动信任关系"
                    ) {
                        adapter.requestUnpairActivePeer()
                    }
                }
            }

            if state.peerLink.isConnected && (diag.advisory.isWarning || peer.isHighLatencyWarning) {
                UIBaseInlineNotice(
                    kind: .recoverable,
                    title: diag.advisory.isWarning ? diag.advisory.title : "当前链路延迟偏高",
                    reason: diag.advisory.isWarning
                        ? diag.advisory.suggestion
                        : "建议使用网线或雷电/USB 有线直连以获得更稳定的键鼠响应与传输速率。"
                )
            }
        }
    }

    private func trustedHistoryRow(
        peer: UIP4LinkKvmTransfer.PeerSummary,
        hasActivePeer: Bool,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let matchingSlot = state.trustedPeerSlots.first(where: { $0.peerHostId == peer.hostId })
        let isNearbyOnline = state.peerLink.discoveredHosts.contains(where: { $0.hostId == peer.hostId })
        let summaryParts: [String] = {
            var parts = [UIP4TransferFormatting.osDisplayLabel(peer.os)]
            if isNearbyOnline { parts.append("附近在线") }
            if !peer.activeIp.isEmpty { parts.append(LanScanner.formatCompactDisplayIP(peer.activeIp)) }
            return parts
        }()

        return UIBaseSettingsRow(
            title: peer.hostName,
            summary: summaryParts.joined(separator: " · "),
            systemImage: UIP4TransferFormatting.osIconName(peer.os)
        ) {
            HStack(spacing: p.spaceInline) {
                if let slot = matchingSlot {
                    UIBaseActionButton(
                        title: hasActivePeer ? "切换" : "连接",
                        variant: isNearbyOnline ? .prominent : .standard,
                        isDisabled: state.peerLink.isConnecting,
                        compact: true
                    ) {
                        adapter.switchToTrustedPeerSlot(slot)
                    }
                }

                UIBaseActionButton(
                    title: "移除",
                    variant: .destructive,
                    compact: true,
                    accessibilityHintText: "弹出二次确认后移除「\(peer.hostName)」"
                ) {
                    adapter.confirmRemoveTrustedPeer(hostId: peer.hostId)
                }
            }
        }
    }

    private func peerStateTag(for nodeState: UIP4LinkKvmTransfer.PeerNodeState) -> UIP4MetaTag {
        switch nodeState {
        case .connected:
            return UIP4MetaTag(text: "已连接", symbol: "checkmark.circle.fill", tone: .positive)
        case .connecting:
            return UIP4MetaTag(text: "连接中", symbol: "arrow.triangle.2.circlepath", tone: .neutral)
        case .reconnecting:
            return UIP4MetaTag(text: "等待重连", symbol: "clock.arrow.circlepath", tone: .warning)
        case .offline:
            return UIP4MetaTag(text: "已离线", symbol: "wifi.slash", tone: .neutral)
        case .discovered:
            return UIP4MetaTag(text: "已发现", symbol: "dot.radiowaves.left.and.right", tone: .neutral)
        case .trustedHistory:
            return UIP4MetaTag(text: "历史信任", symbol: "checkmark.shield", tone: .neutral)
        }
    }
}

// MARK: - Peer-01 · 电脑发现、手动 IPv4/IPv6 连接与 macOS 本地网络权限引导 (N01, N08)

struct UIP4PeerDiscoveryCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme
    @State private var manualDraft = UIP4LinkKvmTransfer.ManualConnectDraft()
    @State private var manualPortError: String? = nil

    private var manualErrorText: String? {
        if let manualPortError, !manualPortError.isEmpty {
            return manualPortError
        }
        guard let validation = manualDraft.lastValidation else { return nil }
        switch validation {
        case .valid:
            return nil
        case .empty:
            return "请输入目标电脑的 IPv4 或 IPv6 地址后再点击连接"
        case .invalidFormat(let reason):
            return reason
        }
    }

    var body: some View {
        let p = theme.palette
        let activeId = state.peerLink.pairedPeer?.peerHostId
        let discoveredHosts = state.peerLink.discoveredHosts.filter { host in
            activeId == nil || host.hostId != activeId
        }
        let localNetState = adapter.macLocalNetworkAccessState()

        UIBaseGroup(
            title: "发现附近电脑与手动连接",
            subtitle: "支持局域网自动发现与 IPv4 / IPv6（含 Link-Local %网卡名）直连"
        ) {
            UIBaseActionButton(
                title: state.peerLink.isScanning ? "扫描中" : "扫描附近",
                systemImage: "arrow.clockwise",
                variant: .standard,
                isBusy: state.peerLink.isScanning,
                compact: true
            ) {
                state.peerLink.scanNow()
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // N08: macOS Local Network Access Guidance (NEVER fabricates Windows Firewall items)
                if localNetState != .granted {
                    UIBaseInlineNotice(
                        kind: localNetState == .denied ? .restricted : .recoverable,
                        title: localNetState == .denied ? "本地网络访问受限" : "检查 macOS 本地网络权限",
                        reason: localNetState.guidanceText,
                        primaryActionTitle: "打开系统设置",
                        onPrimaryAction: {
                            state.openLocalNetworkSettings()
                        },
                        secondaryActionTitle: "重新检测",
                        onSecondaryAction: {
                            state.refreshSystemPermissions(reprobeLocalNetwork: true)
                        }
                    )
                } else {
                    HStack(spacing: 6) {
                        Image(systemName: "checkmark.shield.fill")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(p.positive)
                        Text(localNetState.guidanceText)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }
                }

                // Discovered hosts list
                if discoveredHosts.isEmpty {
                    UIBaseInlineNotice(
                        kind: state.peerLink.isScanning ? .loading : .empty,
                        title: state.peerLink.isScanning ? "正在扫描局域网设备…" : "暂未发现其他待连接电脑",
                        reason: "请确保另一台电脑已运行 MiDisplay 且位于同一局域网或已通过网线直连，也可在下方手动输入 IP 地址。"
                    )
                } else {
                    VStack(spacing: p.spaceInline) {
                        ForEach(discoveredHosts) { host in
                            let linkLabel = host.isDirectLinkLocal ? "有线直连" : (host.isWired ? "有线" : "无线")
                            UIBaseSettingsRow(
                                title: host.hostName,
                                summary: "\(host.osDisplayLabel) · \(linkLabel) · \(LanScanner.formatCompactDisplayIP(host.activeEndpoint.ip))",
                                systemImage: UIP4TransferFormatting.osIconName(host.os)
                            ) {
                                UIBaseActionButton(
                                    title: "连接",
                                    variant: .prominent,
                                    isDisabled: state.peerLink.isConnecting,
                                    compact: true
                                ) {
                                    state.peerLink.connect(to: host)
                                }
                            }
                        }
                    }
                }

                // Manual IP / IPv6 explicit draft submit (typing NEVER auto-connects)
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    let draftBinding = Binding<String>(
                        get: { manualDraft.text },
                        set: {
                            manualPortError = nil
                            manualDraft.updateText($0)
                        }
                    )
                    HStack(alignment: .bottom, spacing: p.spaceInline) {
                        UIBaseTextField(
                            label: "手动输入 IP 地址（需点击连接提交）",
                            text: draftBinding,
                            placeholder: "192.168.1.100 或 fe80::1%en8",
                            helperText: manualErrorText == nil ? "支持 IPv4、IPv4:端口、IPv6 及 [IPv6]:端口格式" : nil,
                            errorText: manualErrorText,
                            isDisabled: state.peerLink.isConnecting,
                            onSubmit: submitManualConnect
                        )

                        UIBaseActionButton(
                            title: "连接",
                            systemImage: "arrow.right.circle",
                            variant: .prominent,
                            isBusy: state.peerLink.isConnecting,
                            compact: false,
                            action: submitManualConnect
                        )
                        .padding(.bottom, 18)
                    }
                }
            }
        }
    }

    private func submitManualConnect() {
        manualPortError = nil
        let validation = manualDraft.submit()
        if case .valid(let normalized) = validation {
            manualPortError = adapter.connectManualPeerTarget(normalized)
        }
    }
}

// MARK: - Peer-03 · 共享显示器归属、接力切回与排列联动 (N06, N07, L09)

struct UIP4SharedDisplayRelayCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let relayItems = adapter.sharedDisplayRelayItems()

        UIBaseGroup(
            title: "共享显示器与跨设备排列",
            subtitle: "清晰区分异机占用自动避让、手动软断开与亮度归零"
        ) {
            if !relayItems.isEmpty {
                UIP4MetaTag(text: "\(relayItems.count) 台共享监测")
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if relayItems.isEmpty {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "当前未检测到跨机共享显示器接力项",
                        reason: "当本机与对端共接同一台外接 DDC 或智能显示器时，可在此查看信号归属并一键切回本机。"
                    )
                } else {
                    VStack(spacing: p.spaceInline) {
                        ForEach(relayItems) { item in
                            sharedDisplayRow(item: item, palette: p)
                        }
                    }
                }

                // L09: Direct jump to Layout & Calibration preserving return-to-source
                UIBaseSettingsRow(
                    title: "前往排列与校准",
                    summary: "调整跨设备物理毫米比例画布与实屏标尺校准，完成后可一键返回本页",
                    systemImage: "rectangle.on.rectangle.angled",
                    isNavigable: true,
                    onOpen: {
                        _ = adapter.openLayoutFromPeer()
                    }
                )
            }
        }
    }

    private func sharedDisplayRow(
        item: UIP4LinkKvmTransfer.SharedDisplayRelayItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let ownershipTag: (String, UIP4MetaTag.Tone) = {
            switch item.ownership {
            case .local:
                return ("本机活跃", .positive)
            case .peerOccupied(let peerName):
                return ("\(peerName) 占用", .warning)
            case .pullingBack:
                return ("请求切回中", .neutral)
            case .relayUnavailable:
                return ("中继不可用", .error)
            case .failed:
                return ("切回失败", .error)
            }
        }()

        let matchedDdc = state.peerLink.matchedDdcMonitors.first(where: { $0.id == item.id })

        return VStack(alignment: .leading, spacing: 6) {
            UIBaseSettingsRow(
                title: item.displayName,
                summary: item.yieldState.displayLabel,
                systemImage: "display"
            ) {
                HStack(spacing: p.spaceInline) {
                    UIP4MetaTag(text: ownershipTag.0, tone: ownershipTag.1)

                    if item.canPullBack {
                        UIBaseActionButton(
                            title: "切回本机",
                            systemImage: "arrow.uturn.left",
                            variant: .prominent,
                            compact: true
                        ) {
                            adapter.pullBackSharedDisplay(itemId: item.id)
                        }
                    } else if let match = matchedDdc,
                              match.local.isCurrentlyActiveLocally,
                              let peerCode = match.peerAnchoredVcp60,
                              let ext = state.externalControllers.first(where: { $0.displayKey == match.local.displayKey }) {
                        UIBaseActionButton(
                            title: "切至 \(match.peerHostName)",
                            variant: .outlined,
                            compact: true
                        ) {
                            state.switchExternalDisplayInput(ext, to: peerCode)
                        }
                    }
                }
            }

            if let hint = item.physicalSwitchHint, !hint.isEmpty {
                Text(hint)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .padding(.horizontal, 12)
            }
        }
    }
}

// MARK: - Peer-04 · 跨屏状态条与五态对称控制 (K01, K03, K07)

struct UIP4KvmSessionControlCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let mode = adapter.kvmSessionMode()
        let peerName = state.peerLink.pairedPeer?.peerHostName ?? "未连接设备"
        let focusName = state.kvmActiveFocusHostName
        let pollingHz = state.kvmMousePollingHz

        let modeMeta: (title: String, detail: String, status: UIBaseStatusReadout.Status, tagTone: UIP4MetaTag.Tone) = {
            switch mode {
            case .noPeer:
                return ("无对端连接", "连接任意电脑后可启用对等无主从跨屏键鼠共享", .unknown, .neutral)
            case .disabled:
                return ("会话未开启", "可点击开启跨屏或检查系统输入权限与接缝排列", .normal, .neutral)
            case .open:
                return ("跨屏开放中", "当前焦点：\(focusName) · 光标推过共享边即可无缝穿越", .positive, .positive)
            case .lockedCurrentScreen:
                return ("已锁定当前屏", "共享光标固定于 \(focusName)，解锁后恢复自由穿越", .stale, .warning)
            case .reclaimed:
                return ("已收回独立控制", "已释放全部按键并退出跨屏，点击恢复跨屏即可重新启用", .stale, .warning)
            }
        }()

        return UIBaseGroup(
            title: "键鼠跨屏会话",
            subtitle: compact ? nil : "双端对等无主从设计 · 800 ms 内连按三次独立 Esc 可随时紧急收回"
        ) {
            UIP4MetaTag(text: modeMeta.title, tone: modeMeta.tagTone)
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if !compact {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "跨屏状态",
                            valueText: modeMeta.title,
                            status: modeMeta.status,
                            reason: modeMeta.detail,
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "对端与回报率",
                            valueText: state.peerLink.isConnected && pollingHz > 0 ? "\(pollingHz)" : "--",
                            unit: state.peerLink.isConnected && pollingHz > 0 ? "Hz" : nil,
                            status: state.peerLink.isConnected ? .normal : .unknown,
                            reason: state.peerLink.isConnected ? "对端：\(peerName)" : "等待对端在线",
                            prominentNumber: false
                        )
                    }
                } else {
                    Text(modeMeta.detail)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }

                // Five-state independent action strip
                HStack(spacing: p.spaceInline) {
                    switch mode {
                    case .noPeer:
                        UIBaseActionButton(
                            title: "锁定当前屏",
                            systemImage: "lock",
                            variant: .outlined,
                            isDisabled: true,
                            compact: compact
                        ) {}
                    case .disabled:
                        UIBaseActionButton(
                            title: "开启跨屏",
                            systemImage: "arrow.left.arrow.right",
                            variant: .prominent,
                            isDisabled: !state.softKvm.isAccessibilityTrusted,
                            compact: compact
                        ) {
                            adapter.resumeOrToggleKvmCrossing()
                        }
                    case .open:
                        UIBaseActionButton(
                            title: "锁定当前屏",
                            systemImage: "lock",
                            variant: .standard,
                            compact: compact
                        ) {
                            state.toggleKvmCursorLock()
                        }
                        UIBaseActionButton(
                            title: "紧急收回",
                            systemImage: "escape",
                            variant: .outlined,
                            compact: compact
                        ) {
                            adapter.reclaimKvmFromUI()
                        }
                    case .lockedCurrentScreen:
                        UIBaseActionButton(
                            title: "解锁跨屏",
                            systemImage: "lock.open",
                            variant: .prominent,
                            compact: compact
                        ) {
                            state.toggleKvmCursorLock()
                        }
                        UIBaseActionButton(
                            title: "紧急收回",
                            systemImage: "escape",
                            variant: .outlined,
                            compact: compact
                        ) {
                            adapter.reclaimKvmFromUI()
                        }
                    case .reclaimed:
                        UIBaseActionButton(
                            title: "恢复跨屏",
                            systemImage: "arrow.left.arrow.right",
                            variant: .prominent,
                            compact: compact
                        ) {
                            adapter.resumeOrToggleKvmCrossing()
                        }
                        UIBaseActionButton(
                            title: "锁定当前屏",
                            systemImage: "lock",
                            variant: .outlined,
                            isDisabled: true,
                            compact: compact
                        ) {}
                    }
                }

                if let notice = state.softKvm.lastStatusNotice, !notice.isEmpty {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "跨屏状态提示",
                        reason: notice
                    )
                }
            }
        }
    }
}

// MARK: - Peer-05 · 快捷键录制 (K02) + 只读按键映射说明 (K04) + 切源跟焦 (K05)

@MainActor
private final class UIP4KvmHotkeyEventMonitor: ObservableObject {
    private enum Mode {
        case stopped
        case recording
        case escapeTailWindow
    }

    private var monitor: Any?
    private var mode: Mode = .stopped
    private var tailWindowTimer: DispatchWorkItem?
    private var onTailWindowExpired: (() -> Void)?

    var isObservingEscapeTailWindow: Bool {
        mode == .escapeTailWindow
    }

    func startRecording(
        isStillRecording: @escaping () -> Bool,
        onEscape: @escaping (NSEvent) -> UIP4LinkKvmTransfer.KvmHotkeyRecorderMachine.EscapeOutcome,
        onKeyDown: @escaping (NSEvent) -> Bool,
        onTailWindowExpired: @escaping () -> Void
    ) {
        stop()
        mode = .recording
        self.onTailWindowExpired = onTailWindowExpired
        monitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .flagsChanged]) { [weak self] event in
            guard let self else { return event }
            switch self.mode {
            case .stopped:
                self.stop()
                return event

            case .escapeTailWindow:
                // 仅观察 800ms 裸 Esc 尾窗态：所有非裸 Esc 或长按重复事件一律零拦截原样放行
                guard event.type == .keyDown else {
                    return event
                }
                let relevantMods = event.modifierFlags.intersection([.command, .option, .control, .shift])
                guard event.keyCode == UIP4LinkKvmTransfer.KvmHotkeyDescriptor.escapeKeyCode,
                      relevantMods.isEmpty else {
                    return event
                }
                guard !event.isARepeat else {
                    return event
                }
                let outcome = onEscape(event)
                if outcome == .passthroughEmergencyReclaim {
                    self.stop()
                }
                return event

            case .recording:
                guard isStillRecording() else {
                    self.stop()
                    return event
                }
                if event.type == .flagsChanged {
                    return nil
                }
                let relevantMods = event.modifierFlags.intersection([.command, .option, .control, .shift])
                if event.keyCode == UIP4LinkKvmTransfer.KvmHotkeyDescriptor.escapeKeyCode && relevantMods.isEmpty {
                    guard !event.isARepeat else {
                        return nil
                    }
                    let outcome = onEscape(event)
                    switch outcome {
                    case .passthroughEmergencyReclaim:
                        self.stop()
                        return event
                    case .cancelledRecordingKeepPrevious:
                        self.enterEscapeTailWindow()
                        return nil
                    case .notRecording:
                        self.stop()
                        return event
                    }
                }
                let didCommitValid = onKeyDown(event)
                if didCommitValid {
                    self.stop()
                }
                return nil
            }
        }
    }

    private func enterEscapeTailWindow() {
        mode = .escapeTailWindow
        tailWindowTimer?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            let expireCallback = self.onTailWindowExpired
            self.stop()
            expireCallback?()
        }
        tailWindowTimer = work
        let delaySec = Double(UIP4LinkKvmTransfer.EmergencyReclaimGuard.windowMs) / 1000.0
        DispatchQueue.main.asyncAfter(deadline: .now() + delaySec, execute: work)
    }

    func stop() {
        tailWindowTimer?.cancel()
        tailWindowTimer = nil
        mode = .stopped
        onTailWindowExpired = nil
        if let monitor {
            NSEvent.removeMonitor(monitor)
            self.monitor = nil
        }
    }

    deinit {
        tailWindowTimer?.cancel()
        if let monitor {
            NSEvent.removeMonitor(monitor)
        }
    }
}

struct UIP4KvmHotkeyAndRulesCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme
    @StateObject private var keyMonitor = UIP4KvmHotkeyEventMonitor()

    private var isRecording: Bool {
        adapter.isKvmHotkeyRecording
    }

    private var recorderErrorMessage: String? {
        if case .error(let msg, _) = adapter.kvmHotkeyRecorder.state {
            return msg
        }
        return nil
    }

    private var isDefaultHotkey: Bool {
        state.softKvm.toggleHotkey == .defaultToggle
    }

    var body: some View {
        let p = theme.palette
        let topology = adapter.kvmPeerTopologyKind()
        let mappingRows = UIP4LinkKvmTransfer.KvmKeyMappingSpec.rows(for: topology)

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // K02: Hotkey Recorder & K05: Switch Focus Follow
            UIBaseGroup(
                title: "跨屏快捷键与焦点跟随",
                subtitle: "录制期间自动暂停跨屏拦截；单次 Esc 取消录制，800 ms 内三次独立 Esc 仍直通紧急收回"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    // K02 Hotkey Row
                    VStack(alignment: .leading, spacing: 6) {
                        HStack(alignment: .center, spacing: p.spaceRow) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("锁定 / 解锁跨屏快捷键")
                                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .medium))
                                    .foregroundStyle(p.ink)
                                Text(isRecording
                                    ? "请直接按下目标组合键；单次 Esc 取消并保留原绑定"
                                    : "已入池时锁定/解锁当前屏，紧急收回后按一次恢复跨屏")
                                    .font(p.captionFont)
                                    .foregroundStyle(isRecording ? p.ink : p.secondary)
                            }

                            Spacer(minLength: p.spaceInline)

                            HStack(spacing: p.spaceInline) {
                                Button {
                                    if isRecording {
                                        stopRecordingAndCancel()
                                    } else {
                                        startRecording()
                                    }
                                } label: {
                                    HStack(spacing: 6) {
                                        if isRecording {
                                            Image(systemName: "record.circle")
                                                .font(.system(size: 11, weight: .semibold))
                                                .foregroundStyle(p.warning)
                                        }
                                        Text(isRecording ? "监听中… (Esc 取消)" : state.softKvm.toggleHotkey.displayString)
                                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                                            .foregroundStyle(p.ink)
                                    }
                                    .padding(.horizontal, 12)
                                    .padding(.vertical, 6)
                                    .background {
                                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                            .fill(isRecording ? p.hover : p.tile)
                                    }
                                    .overlay {
                                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                            .strokeBorder(
                                                isRecording ? p.focus : p.effectiveContourColor,
                                                lineWidth: isRecording ? p.strokeFocus : max(0.85, p.effectiveContourWidth)
                                            )
                                    }
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel("跨屏快捷键")
                                .accessibilityValue(isRecording ? "正在录制" : state.softKvm.toggleHotkey.displayString)

                                if isRecording {
                                    UIBaseActionButton(
                                        title: "取消",
                                        variant: .outlined,
                                        compact: true
                                    ) {
                                        stopRecordingAndCancel()
                                    }
                                } else {
                                    UIBaseActionButton(
                                        title: "恢复默认",
                                        systemImage: "arrow.counterclockwise",
                                        variant: .standard,
                                        isDisabled: isDefaultHotkey,
                                        compact: true,
                                        accessibilityHintText: "恢复为默认快捷键 Control+Command+K"
                                    ) {
                                        keyMonitor.stop()
                                        adapter.restoreDefaultKvmHotkey()
                                    }
                                }
                            }
                        }

                        if let err = recorderErrorMessage, !err.isEmpty {
                            HStack(spacing: 5) {
                                Image(systemName: "exclamationmark.triangle.fill")
                                    .font(.system(size: 11, weight: .semibold))
                                    .foregroundStyle(p.error)
                                Text(err)
                                    .font(p.captionFont)
                                    .foregroundStyle(p.errorText)
                            }
                        }
                    }

                    // K05: Switch-Source Focus Follow (explicitly independent from D08 multi-screen sync switch)
                    UIBaseSettingsRow(
                        title: "切源自动跟随焦点",
                        summary: "主动将显示器信号源切往对端时自动移交键鼠焦点（独立于「显示器控制」中的多屏同步切源开关）",
                        systemImage: "arrow.triangle.2.circlepath"
                    ) {
                        UIBaseToggle(
                            value: state.softKvm.switchFocusFollow,
                            label: "切源自动跟随焦点",
                            usePositiveTintWhenOn: true
                        ) { next in
                            state.softKvm.switchFocusFollow = next
                        }
                    }
                }
            }

            // K04: Strictly Read-Only Key Mapping Table (ZERO editable mapping controls)
            UIBaseGroup(
                title: "修饰键映射说明（只读）",
                subtitle: topologySubtitle(for: topology)
            ) {
                UIP4MetaTag(text: "只读规则")
            } content: {
                VStack(spacing: p.spaceInline) {
                    ForEach(mappingRows) { row in
                        HStack(spacing: p.spaceRow) {
                            Text(row.localKey)
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                                .frame(width: 84, alignment: .leading)

                            Image(systemName: "arrow.right")
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(p.secondary)

                            Text(row.remoteKey)
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                                .frame(width: 84, alignment: .leading)

                            Spacer(minLength: 8)

                            Text(row.note)
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                                .lineLimit(1)
                        }
                        .padding(.horizontal, 12)
                        .padding(.vertical, 8)
                        .background {
                            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                .fill(p.tile.opacity(0.70))
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                        }
                    }
                }
            }
        }
        .onAppear {
            let monitor = keyMonitor
            adapter.onStopKvmHotkeyMonitor = { [weak monitor] in
                monitor?.stop()
            }
        }
        .onChange(of: adapter.isKvmHotkeyRecording) { recording in
            if !recording && !keyMonitor.isObservingEscapeTailWindow {
                keyMonitor.stop()
            }
        }
        .onDisappear {
            keyMonitor.stop()
            adapter.onStopKvmHotkeyMonitor = nil
            adapter.resetKvmEmergencyReclaimGuard()
            if adapter.isKvmHotkeyRecording {
                adapter.cancelKvmHotkeyRecording()
            }
        }
    }

    private func topologySubtitle(for topology: UIP4LinkKvmTransfer.KvmPeerTopologyKind) -> String {
        switch topology {
        case .homogeneousMacToMac:
            return "当前为 Mac ↔ Mac 同构连接，修饰键原生直通"
        case .crossOsMacToWindows:
            return "当前为 Mac ↔ Windows 跨系统连接，自动映射 Option → Win、Command → Alt"
        case .unknown:
            return "按对端系统自动应用同构直通或跨系统默认映射规则，不支持自定义改键"
        }
    }

    private func startRecording() {
        let monitor = keyMonitor
        adapter.onStopKvmHotkeyMonitor = { [weak monitor] in
            monitor?.stop()
        }
        adapter.beginKvmHotkeyRecording()
        keyMonitor.startRecording(
            isStillRecording: { [weak adapter] in
                adapter?.isKvmHotkeyRecording == true
            },
            onEscape: { [weak adapter] event in
                guard let adapter else { return .notRecording }
                return adapter.handleKvmHotkeyEscape(
                    timestampMs: PeerLayoutEngine.currentEpochMs(),
                    isAutoRepeat: event.isARepeat
                )
            },
            onKeyDown: { [weak adapter] event in
                guard let adapter else { return true }
                let candidate = Self.descriptor(from: event)
                return adapter.commitKvmHotkey(candidate: candidate) == .valid
            },
            onTailWindowExpired: { [weak adapter] in
                adapter?.resetKvmEmergencyReclaimGuard()
            }
        )
    }

    private func stopRecordingAndCancel() {
        keyMonitor.stop()
        adapter.cancelKvmHotkeyRecording()
    }

    private static func descriptor(from event: NSEvent) -> UIP4LinkKvmTransfer.KvmHotkeyDescriptor {
        let relevant = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
        var mods: UInt = 0
        if relevant.contains(.control) { mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.controlMask }
        if relevant.contains(.option) { mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.optionMask }
        if relevant.contains(.shift) { mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.shiftMask }
        if relevant.contains(.command) { mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.commandMask }
        let tempConfig = SoftKvmToggleHotkeyConfig(keyCode: event.keyCode, modifierFlagsRaw: UInt64(mods))
        return UIP4LinkKvmTransfer.KvmHotkeyDescriptor(
            keyCode: event.keyCode,
            modifiersRawValue: mods,
            displayLabel: tempConfig.displayString
        )
    }
}

// MARK: - Peer-06 · macOS 输入权限诊断卡 (K06，与配对状态解耦)

struct UIP4MacInputPermissionCard: View {
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let diag = adapter.macInputPermissionDiagnostic()
        let statusMeta: (title: String, detail: String, status: UIBaseStatusReadout.Status, noticeKind: UIBaseInlineNotice.Kind?) = {
            switch diag.state {
            case .granted:
                return ("权限与事件通道正常", "「设备控制和数据访问」已授权，全局输入事件监听（EventTap）运行正常。", .positive, nil)
            case .standby:
                return ("按需待命", "辅助功能已授权 · 事件监听按需待命（连接对端或校准时自动激活）。", .positive, nil)
            case .tapInactive:
                return ("事件监听未激活", "系统权限已授予，但全局 EventTap 尚未就绪，可点击重新检测尝试恢复。", .stale, .recoverable)
            case .denied:
                return ("需要系统输入权限", "未授予「设备控制和数据访问（辅助功能）」权限，无法捕获或转发跨屏键鼠事件。", .error, .restricted)
            }
        }()
        let tapValueText: String = {
            switch diag.state {
            case .granted: return "运行中"
            case .standby: return "按需待命"
            case .tapInactive, .denied: return "未激活"
            }
        }()
        let tapStatus: UIBaseStatusReadout.Status = {
            switch diag.state {
            case .granted: return .positive
            case .standby: return .normal
            case .tapInactive: return .stale
            case .denied: return .unknown
            }
        }()
        let tapReason: String = {
            switch diag.state {
            case .standby:
                return "辅助功能已授权 · 连接对端或校准时自动激活"
            default:
                return statusMeta.title
            }
        }()

        UIBaseGroup(
            title: "macOS 输入权限诊断",
            subtitle: "与对端配对状态解耦；重检不会重复弹出系统授权弹窗"
        ) {
            HStack(spacing: p.spaceInline) {
                UIBaseActionButton(
                    title: "重新检测",
                    systemImage: "arrow.clockwise",
                    variant: .standard,
                    compact: true
                ) {
                    adapter.recheckMacInputPermission()
                }

                UIBaseActionButton(
                    title: "打开系统设置",
                    systemImage: "gearshape",
                    variant: diag.state == .denied ? .prominent : .outlined,
                    compact: true
                ) {
                    PermissionManager.openAccessibilityPrivacySettings()
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                HStack(spacing: p.spaceRow) {
                    UIBaseStatusReadout(
                        title: "设备控制和数据访问",
                        valueText: diag.isAccessibilityTrusted ? "已授权" : "未授权",
                        status: diag.isAccessibilityTrusted ? .positive : .error,
                        reason: "系统设置 → 隐私与安全性",
                        prominentNumber: false
                    )

                    UIBaseStatusReadout(
                        title: "EventTap 监听通道",
                        valueText: tapValueText,
                        status: tapStatus,
                        reason: tapReason,
                        prominentNumber: false
                    )
                }

                if let kind = statusMeta.noticeKind {
                    UIBaseInlineNotice(
                        kind: kind,
                        title: statusMeta.title,
                        reason: statusMeta.detail
                    )
                }
            }
        }
    }
}

// MARK: - File-01 · 单一剪贴板与文件共享开关 (C01, C02)

struct UIP4ClipboardShareSwitchCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var isReadOnlySummary: Bool = false
    var compact: Bool = false
    var onOpenClipboardSettings: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let policy = adapter.clipboardSharePolicy()

        UIBaseGroup(
            title: "剪贴板与文件共享",
            subtitle: compact
                ? nil
                : "单一开关统一控制文字、图片后台同步与跨机文件粘贴/拖拽，不保留剪贴板历史记录"
        ) {
            UIP4MetaTag(
                text: policy.effectiveStateLabel,
                tone: (policy.isEnabled && policy.peerConnected) ? .positive : .neutral
            )
        } content: {
            if isReadOnlySummary {
                UIBaseSettingsRow(
                    title: "共享总开关（只读状态）",
                    summary: policy.isEnabled
                        ? "当前已开启；文字/图片后台静默同步且不存历史，文件经按需确认拉流。"
                        : "当前已关闭；开启后即可使用剪贴板同步与跨机文件传输。",
                    systemImage: "doc.on.clipboard"
                ) {
                    UIBaseActionButton(
                        title: "前往剪贴板页设置",
                        systemImage: "arrow.up.right",
                        variant: policy.isEnabled ? .outlined : .prominent,
                        compact: true
                    ) {
                        if let onOpenClipboardSettings {
                            onOpenClipboardSettings()
                        } else {
                            _ = adapter.navigate(to: UITransition.Route(page: .clip), fromQuickPanel: false)
                        }
                    }
                }
            } else {
                UIBaseSettingsRow(
                    title: "开启剪贴板与文件共享",
                    summary: "文字与图片后台自动同步（不存历史）；文件仅先同步索引，按 ⌘V 或点击粘贴才开始拉流",
                    systemImage: "doc.on.clipboard"
                ) {
                    UIBaseToggle(
                        value: state.clipboardSync.isEnabled,
                        label: "剪贴板与文件共享",
                        usePositiveTintWhenOn: true
                    ) { next in
                        state.clipboardSync.isEnabled = next
                        adapter.synchronize()
                    }
                }
            }
        }
    }
}

// MARK: - File-02 · 待粘贴文件索引条 (C03, C04)

struct UIP4ArmedFileIndexBanner: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme

    var body: some View {
        if let armed = adapter.armedFileIndexModel(), armed.shouldShowBanner {
            let p = theme.palette
            let sizeText = armed.knownBytes > 0
                ? TransferProgressSnapshot.formatByteCount(armed.knownBytes)
                : "大小待统计"
            let dirNote = armed.hasDirectories ? "含文件夹 · " : ""

            UIBaseGroup(
                title: "待粘贴远程文件索引",
                subtitle: "清除索引仅清空待粘贴状态，绝不取消正在进行的传输任务，也不会触发拉流"
            ) {
                UIP4MetaTag(
                    text: "\(armed.itemCount) 项 · \(sizeText)",
                    symbol: armed.hasDirectories ? "folder" : "doc",
                    tone: .positive
                )
            } content: {
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    HStack(alignment: .center, spacing: p.spaceRow) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(armed.headlineName)
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                                .truncationMode(.middle)
                            Text("\(dirNote)来源主机：\(armed.peerName)")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                                .lineLimit(1)
                        }

                        Spacer(minLength: p.spaceInline)

                        HStack(spacing: p.spaceInline) {
                            UIBaseActionButton(
                                title: compact ? "粘贴" : "粘贴至默认目录",
                                systemImage: "doc.on.clipboard",
                                variant: .prominent,
                                compact: true
                            ) {
                                state.clipboardSync.pasteArmedFilesToDefaultDirectory()
                            }

                            UIBaseActionButton(
                                title: "清除索引",
                                variant: .outlined,
                                compact: true,
                                accessibilityHintText: "仅清除待粘贴文件索引，不影响在途传输"
                            ) {
                                adapter.clearArmedRemoteFilesIndex()
                            }
                        }
                    }
                }
            }
        }
    }
}

// MARK: - File-03 · 接收目录与回退落点说明 (F01, F02)

struct UIP4PasteDirectoryCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let dir = adapter.pasteDirectoryModel()

        UIBaseGroup(
            title: "默认接收目录与回退落点",
            subtitle: "在微信、浏览器或未识别目标目录的窗口中粘贴或投放文件时，将安全保存至此目录"
        ) {
            UIP4MetaTag(
                text: dir.isWritable ? "可写" : "需检查权限",
                tone: dir.isWritable ? .positive : .warning
            )
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseSettingsRow(
                    title: dir.displayName,
                    summary: dir.fullPath,
                    systemImage: "folder"
                ) {
                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "选择目录",
                            systemImage: "folder.badge.gearshape",
                            variant: .standard,
                            compact: true,
                            accessibilityHintText: "打开系统目录选择器；取消选择不会修改当前配置"
                        ) {
                            state.clipboardSync.chooseDefaultPasteDirectory()
                            adapter.synchronize()
                        }

                        UIBaseActionButton(
                            title: "在访达中打开",
                            systemImage: "arrow.up.forward.square",
                            variant: .outlined,
                            compact: true
                        ) {
                            state.clipboardSync.openDefaultPasteDirectory()
                        }
                    }
                }

                if let fallbackReason = dir.fallbackReason, !fallbackReason.isEmpty {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "接收目录写入提醒",
                        reason: fallbackReason
                    )
                }

                Text("当跨机拖放落点为访达窗口或桌面时，文件将直接落盘至目标文件夹；若落点无法解析为本地目录，将自动回退至上述默认接收目录并在任务行与悬浮胶囊中标明。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }
}

// MARK: - File-04 · 跨机拖放落点与会话交接说明 (F03)

struct UIP4CrossDeviceDragInfoCard: View {
    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette

        UIBaseGroup(
            title: "跨机文件拖放说明",
            subtitle: "独立于普通剪贴板通道，绝不覆写已复制的文字或图片"
        ) {
            VStack(alignment: .leading, spacing: p.spaceInline) {
                infoRow(
                    symbol: "arrow.left.arrow.right.square",
                    title: "双向跨屏拖放与反向拖回",
                    detail: "按住文件拖过共享屏幕边缘即可携带至对端释放；支持反向拖回源主机或在释放前取消，取消后自动吊销一次性传输令牌。",
                    palette: p
                )
                infoRow(
                    symbol: "doc.on.clipboard",
                    title: "与剪贴板完全隔离",
                    detail: "跨机拖拽使用独立会话令牌（0x2B/0x2C），不会覆盖本机或对端的常规系统剪贴板内容。",
                    palette: p
                )
                infoRow(
                    symbol: "folder.badge.questionmark",
                    title: "目标目录解析与安全回退",
                    detail: "在访达目录或桌面松手将直落目标目录；若释放于非目录窗口，自动回退保存至默认接收目录并保留重名保护。",
                    palette: p
                )
            }
        }
    }

    private func infoRow(
        symbol: String,
        title: String,
        detail: String,
        palette p: UIThemePaletteBridge
    ) -> some View {
        HStack(alignment: .top, spacing: p.spaceRow) {
            Image(systemName: symbol)
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundStyle(p.ink)
                .frame(width: 22, height: 22)
                .padding(.top, 1)

            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                    .foregroundStyle(p.ink)
                Text(detail)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(10)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .fill(p.tile.opacity(0.65))
        }
        .overlay {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }
}

// MARK: - File-05 & File-06 · 并行传输任务汇总与单任务行 (F04–F08)

struct UIP4TransferQueueCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let summary = adapter.transferQueueSummary()
        let bannerInfo = overallBannerMeta(for: summary.overallBannerState)

        UIBaseGroup(
            title: "并行文件传输队列",
            subtitle: compact
                ? bannerInfo.subtitle
                : "每项任务绑定所属主机与会话代次，主机切换后自动拦截旧主机控制指令；关闭悬浮胶囊不会中止后台传输"
        ) {
            UIP4MetaTag(text: bannerInfo.badge, tone: bannerInfo.tone)
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if let guardNotice = adapter.transferGuardNotice, !guardNotice.isEmpty {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "已拦截跨主机控制指令",
                        reason: guardNotice,
                        onDismiss: {
                            adapter.dismissTransferGuardNotice()
                        }
                    )
                }

                if summary.tasks.isEmpty {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "当前无文件传输任务",
                        reason: "在对端复制文件后按 ⌘V，或将文件拖过共享屏幕边缘即可启动并行文件流传输。"
                    )
                } else {
                    VStack(spacing: p.spaceInline) {
                        ForEach(summary.tasks) { item in
                            transferTaskRow(item: item, palette: p)
                        }
                    }
                }
            }
        }
    }

    private func overallBannerMeta(
        for state: UIP4LinkKvmTransfer.TransferQueueSummary.OverallBannerState
    ) -> (badge: String, subtitle: String, tone: UIP4MetaTag.Tone) {
        switch state {
        case .empty:
            return ("空闲", "暂无在途或近期传输任务", .neutral)
        case .active(let running, let paused):
            let sub = paused > 0 ? "\(running) 项传输中 · \(paused) 项已暂停" : "\(running) 项正在传输"
            return (sub, sub, .positive)
        case .pausedOnly(let paused):
            // 严禁在仅剩暂停任务时显示“持续传输中”
            return ("仅余 \(paused) 项已暂停", "全部在途任务均处于暂停态，点击继续恢复传输", .warning)
        case .finished(let completed, let failed):
            if failed > 0 {
                return ("\(completed) 项完成 · \(failed) 项失败", "近期传输记录", .warning)
            }
            return ("\(completed) 项已校验落盘", "近期已完成传输", .positive)
        }
    }

    private func transferTaskRow(
        item: UIP4LinkKvmTransfer.TransferTaskItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let progressPhase: UIBaseProgressIndicator.Phase = {
            switch item.phase {
            case .preparing:
                return .indeterminate
            case .running:
                return .determinate(Double(item.percent) / 100.0)
            case .paused:
                return .paused(Double(item.percent) / 100.0)
            case .verifying:
                return .verifying
            case .completed:
                return .completed
            case .failed, .cancelled:
                return .failed
            }
        }()

        let completedBytesStr = TransferProgressSnapshot.formatByteCount(item.bytesDone)
        let totalBytesStr: String? = item.totalBytes > 0
            ? TransferProgressSnapshot.formatByteCount(item.totalBytes)
            : nil

        let detailLine: String? = {
            if let err = item.errorMessage, !err.isEmpty {
                return err
            }
            if item.phase == .verifying {
                return "字节已收齐，正在校验完整性并原子落盘（完成后开放定位）"
            }
            if item.phase == .completed && item.isDropFallbackToDefault {
                return "未识别落点目录，已自动保存至默认接收目录"
            }
            var parts: [String] = []
            parts.append(item.direction == .receiving ? "接收" : "发送")
            if item.totalFiles > 0 {
                parts.append("\(item.filesDone)/\(item.totalFiles) 项")
            }
            if item.phase == .running, let speed = UIP4TransferFormatting.formatSpeed(item.bytesPerSecond) {
                parts.append(speed)
            }
            if item.phase == .running, let eta = UIP4TransferFormatting.formatEta(item.etaSeconds) {
                parts.append(eta)
            }
            return parts.joined(separator: " · ")
        }()

        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        return VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .center, spacing: 8) {
                Image(systemName: item.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc")
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(p.ink)

                Text(item.headline)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)

                Spacer(minLength: 6)

                UIP4MetaTag(
                    text: item.phaseLabel,
                    tone: tagTone(for: item.phase)
                )
            }

            UIBaseProgressIndicator(
                title: item.direction == .receiving ? "接收进度" : "发送进度",
                phase: progressPhase,
                completedAmount: completedBytesStr,
                totalAmount: totalBytesStr,
                detail: detailLine
            )

            // Per-task action controls (ALL routed through TransferActionGuard)
            HStack(spacing: p.spaceInline) {
                if item.canPause {
                    UIBaseActionButton(
                        title: "暂停",
                        systemImage: "pause.fill",
                        variant: .standard,
                        compact: true
                    ) {
                        adapter.performTransferAction(.pause, item: item)
                    }
                }

                if item.canResume {
                    UIBaseActionButton(
                        title: "继续",
                        systemImage: "play.fill",
                        variant: .prominent,
                        compact: true
                    ) {
                        adapter.performTransferAction(.resume, item: item)
                    }
                }

                if item.canCancel {
                    UIBaseActionButton(
                        title: "取消",
                        systemImage: "xmark",
                        variant: .destructive,
                        compact: true
                    ) {
                        adapter.performTransferAction(.cancel, item: item)
                    }
                }

                if item.canRevealResult {
                    UIBaseActionButton(
                        title: item.revealActionLabel,
                        systemImage: "folder",
                        variant: .outlined,
                        compact: true
                    ) {
                        adapter.performTransferAction(.reveal, item: item)
                    }
                }

                Spacer(minLength: 4)

                if item.canDismiss {
                    UIBaseActionButton(
                        title: "清除提示",
                        variant: .outlined,
                        compact: true,
                        accessibilityHintText: "仅从列表清除此任务提示，不会删除已保存的本地文件"
                    ) {
                        adapter.performTransferAction(.dismiss, item: item)
                    }
                }
            }
        }
        .padding(12)
        .background {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .fill(p.tile.opacity(0.68))
        }
        .overlay {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }

    private func tagTone(for phase: UIP4LinkKvmTransfer.TransferPhase) -> UIP4MetaTag.Tone {
        switch phase {
        case .completed: return .positive
        case .paused, .verifying: return .warning
        case .failed: return .error
        case .preparing, .running, .cancelled: return .neutral
        }
    }
}

// MARK: - Quick Panel Synergy Peer Summary (Read-Only Pending Request Jump, Never Direct Approval)

struct UIP4QuickPeerSummaryCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let onOpenPeerPage: () -> Void

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let directory = adapter.peerDirectoryModel()
        let activePeer = directory.activePeer
        let pendingTrust = adapter.pendingTrustRequestModel()

        VStack(alignment: .leading, spacing: p.spaceRow) {
            if let pending = pendingTrust {
                UIBaseInlineNotice(
                    kind: .recoverable,
                    title: "收到 \(pending.hostName) 的连接请求",
                    reason: "为确保审批安全，请前往控制中心「设备与连接」页面核对信息后再允许或拒绝。",
                    primaryActionTitle: "前往审批",
                    onPrimaryAction: onOpenPeerPage
                )
            }

            UIBaseGroup(
                title: "当前协同连接",
                subtitle: activePeer != nil ? nil : "前往设备与连接扫描附近电脑"
            ) {
                if let peer = activePeer {
                    UIP4MetaTag(
                        text: peer.state == .connected ? "已连接" : (peer.state == .connecting ? "连接中" : "未在线"),
                        tone: peer.state == .connected ? .positive : .neutral
                    )
                }
            } content: {
                if let peer = activePeer {
                    HStack(alignment: .center, spacing: p.spaceRow) {
                        VStack(alignment: .leading, spacing: 3) {
                            HStack(spacing: 6) {
                                Text(peer.hostName)
                                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .semibold))
                                    .foregroundStyle(p.ink)
                                    .lineLimit(1)
                                UIP4MetaTag(text: UIP4TransferFormatting.osDisplayLabel(peer.os))
                            }

                            HStack(spacing: 6) {
                                if !peer.localTransportLabel.isEmpty {
                                    Text(peer.localTransportLabel)
                                        .font(p.captionFont)
                                        .foregroundStyle(p.secondary)
                                }
                                if let pollingLabel = peer.mousePollingRateLabel {
                                    Text("· \(pollingLabel)")
                                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                                        .foregroundStyle(p.ink)
                                }
                                if let rtt = peer.rttMs {
                                    Text("· \(rtt) ms")
                                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                                        .foregroundStyle(peer.isHighLatencyWarning ? p.warningText : p.secondary)
                                }
                            }
                        }

                        Spacer(minLength: 6)

                        UIBaseActionButton(
                            title: "管理",
                            systemImage: "arrow.up.right",
                            variant: .outlined,
                            compact: true,
                            action: onOpenPeerPage
                        )
                    }
                } else {
                    HStack(spacing: p.spaceInline) {
                        Text("当前未配对活动主机")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                        Spacer(minLength: 4)
                        UIBaseActionButton(
                            title: "发现电脑",
                            systemImage: "dot.radiowaves.left.and.right",
                            variant: .prominent,
                            compact: true,
                            action: onOpenPeerPage
                        )
                    }
                }
            }
        }
    }
}
