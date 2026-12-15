import AppKit
import Carbon.HIToolbox
import SwiftUI

/// 「双机协同」设置面板（严格遵循 DESIGN.md 单色 Liquid Glass 规范：
/// 墨黑 `#111114` / 钛灰 `#63636A` / 浅气背景 `#F3F4F6` / 仅状态点与重叠接缝使用翡翠绿 `#1A9E6F` ≤ 2% / 零蓝色 / 零 Emoji / 零品牌商标）。
struct PeerSettingsView: View {
    @ObservedObject var state: AppState
    @ObservedObject var peerLink: PeerLinkController

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var selectedHostId: String?
    @State private var manualIpText: String = ""
    @State private var enteredCodeText: String = ""
    @State private var showManualIpField = false
    @State private var confirmUnpair = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var selectedDiscoveredHost: PeerDiscoveredHost? {
        if let selectedHostId,
           let match = peerLink.discoveredHosts.first(where: { $0.hostId == selectedHostId }) {
            return match
        }
        return peerLink.discoveredHosts.first(where: \.pairingOpen) ?? peerLink.discoveredHosts.first
    }

    var body: some View {
        let p = palette
        ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: 14) {
                connectionAndPairingCard(p)
                SoftKvmSettingsSection(softKvm: state.softKvm)
                clipboardSyncSettingsCard(p)
                PeerLayoutCanvasCard(peerLink: peerLink)
                if peerLink.pairedPeer != nil && !peerLink.matchedDdcMonitors.isEmpty {
                    sharedDdcMonitorsCard(p)
                }
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 22)
        }
        .softTopScrollEdge()
        .onAppear {
            peerLink.broadcastBeaconNow()
            state.syncPeerLinkTopology()
            state.softKvm.refreshAccessibilityStatus()
        }
    }

    // MARK: - 1. 连接状态与 6 位配对卡片

    private func connectionAndPairingCard(_ p: DS.Palette) -> some View {
        AirCard {
            VStack(alignment: .leading, spacing: 14) {
                // 顶部：本机名 + 指纹 + 在线状态胶囊（仅在线态点亮 Jade 点）
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "laptopcomputer", size: 38, iconSize: 17, radius: 11)

                    VStack(alignment: .leading, spacing: 2) {
                        Text(peerLink.localHostName)
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                        Text("本机指纹 \(peerLink.localFingerprint.uppercased()) · 支持局域网与 169.254 网线直连")
                            .font(.system(size: 12).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }

                    Spacer(minLength: 8)

                    StatusPill(
                        text: peerLink.connectionStatusText,
                        isOnline: peerLink.isConnected
                    )
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)

                if let paired = peerLink.pairedPeer {
                    pairedPeerSection(p, peer: paired)
                } else {
                    unpairedPairingSection(p)
                }

                if let notice = peerLink.lastRelayNotice, !notice.isEmpty {
                    Label(notice, systemImage: peerLink.lastRelayNoticeIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(peerLink.lastRelayNoticeIsError ? p.ember : p.jade)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private func pairedPeerSection(_ p: DS.Palette, peer: TrustedPeerRecord) -> some View {
        let discovered = peerLink.pairedDiscoveredHost
        let osLabel = peer.peerOs.lowercased() == "windows" ? "Windows" : "macOS"
        return VStack(alignment: .leading, spacing: 10) {
            AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(
                        systemImage: peer.peerOs.lowercased() == "windows" ? "desktopcomputer" : "laptopcomputer",
                        size: 36,
                        iconSize: 16,
                        radius: 10
                    )

                    VStack(alignment: .leading, spacing: 3) {
                        HStack(spacing: 8) {
                            Text(peer.peerHostName)
                                .font(.system(size: 15, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                            Text(osLabel)
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(p.titanium)
                                .padding(.horizontal, 7)
                                .padding(.vertical, 2)
                                .background(p.surface, in: Capsule())
                                .overlay {
                                    Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                                }
                        }

                        HStack(spacing: 8) {
                            if let ep = discovered?.activeEndpoint {
                                Text(ep.ip)
                                    .font(.system(size: 12).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            }
                            Text("加密信道 \(peerLink.isConnected ? "AES-256-GCM" : "待命")")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                            if peerLink.isBulkConnected {
                                Text("· 高速数据通道就绪")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                            }
                        }
                        .lineLimit(1)
                    }

                    Spacer(minLength: 8)

                    if !peerLink.isConnected && discovered != nil {
                        Button("立即重连") {
                            peerLink.reconnectNow()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
                    }

                    if confirmUnpair {
                        HStack(spacing: 6) {
                            Button("取消") {
                                confirmUnpair = false
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                            Button {
                                confirmUnpair = false
                                peerLink.unpair()
                            } label: {
                                Text("确认解除")
                                    .font(.system(size: 12.5, weight: .semibold))
                                    .foregroundStyle(Color.white)
                                    .padding(.horizontal, 12)
                                    .frame(height: 28)
                                    .background(p.ember, in: Capsule())
                            }
                            .buttonStyle(.plain)
                        }
                    } else {
                        Button("解除配对") {
                            confirmUnpair = true
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))
                    }
                }
            }
        }
    }

    private func unpairedPairingSection(_ p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(alignment: .top, spacing: 12) {
                // 左栏：本机展示 6 位配对码
                AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack {
                            Text("在本机展示配对码")
                                .font(.system(size: 13.5, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Spacer()
                            if peerLink.activePairingCode != nil {
                                Text(formattedCountdown(peerLink.pairingRemainingSeconds))
                                    .font(.system(size: 12, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            }
                        }

                        if let code = peerLink.activePairingCode {
                            let formatted = "\(code.prefix(3)) \(code.suffix(3))"
                            Text(formatted)
                                .font(.system(size: 30, weight: .bold, design: .monospaced))
                                .tracking(2)
                                .foregroundStyle(p.ink)
                                .frame(maxWidth: .infinity, alignment: .center)
                                .padding(.vertical, 8)
                                .background(p.surface, in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                                .overlay {
                                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                                        .strokeBorder(p.hairline, lineWidth: 0.75)
                                }

                            HStack {
                                Text("请在对端输入此 6 位数字")
                                    .font(.system(size: 11.5))
                                    .foregroundStyle(p.titanium)
                                Spacer()
                                Button("关闭配对码") {
                                    peerLink.closePairingCode()
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                            }
                        } else {
                            Text("生成 5 分钟有效的一次性 6 位数字配对码，供对端 MiDisplay 发起端到端加密配对。")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                                .fixedSize(horizontal: false, vertical: true)

                            Button {
                                peerLink.openSixDigitPairingCode()
                            } label: {
                                Label("展示 6 位配对码", systemImage: "lock.shield")
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 32))
                        }
                    }
                }
                .frame(maxWidth: .infinity)

                // 右栏：选择附近设备或手动 IP + 输入对端 6 位配对码
                AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack {
                            Text("输入对端配对码")
                                .font(.system(size: 13.5, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Spacer()
                            Button(showManualIpField ? "选择附近设备" : "手动填 IP") {
                                showManualIpField.toggle()
                            }
                            .buttonStyle(.plain)
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(p.titanium)
                        }

                        if showManualIpField {
                            TextField("对端 IP（如 169.254.10.2 或 192.168.3.20）", text: $manualIpText)
                                .textFieldStyle(.plain)
                                .font(.system(size: 12.5).monospacedDigit())
                                .foregroundStyle(p.ink)
                                .padding(.horizontal, 10)
                                .padding(.vertical, 6)
                                .background(p.surface, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                                .overlay {
                                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                                        .strokeBorder(p.hairline, lineWidth: 0.75)
                                }
                        } else if peerLink.discoveredHosts.isEmpty {
                            HStack(spacing: 8) {
                                ProgressView()
                                    .controlSize(.small)
                                    .scaleEffect(0.75)
                                Text("正在搜索同局域网或网线直连的 MiDisplay 设备…")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            .padding(.vertical, 4)
                        } else {
                            VStack(spacing: 6) {
                                ForEach(peerLink.discoveredHosts) { host in
                                    let isSelected = selectedDiscoveredHost?.hostId == host.hostId
                                    Button {
                                        selectedHostId = host.hostId
                                    } label: {
                                        HStack(spacing: 8) {
                                            Image(systemName: host.os.lowercased() == "windows" ? "desktopcomputer" : "laptopcomputer")
                                                .font(.system(size: 12.5, weight: .medium))
                                                .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                                            VStack(alignment: .leading, spacing: 1) {
                                                Text(host.hostName)
                                                    .font(.system(size: 12.5, weight: .semibold))
                                                    .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                                                    .lineLimit(1)
                                                Text("\(host.formattedLinkBadge) · \(host.activeEndpoint.ip)")
                                                    .font(.system(size: 11).monospacedDigit())
                                                    .foregroundStyle(isSelected ? p.inkCapsuleText.opacity(0.78) : p.titanium)
                                                    .lineLimit(1)
                                            }
                                            Spacer(minLength: 4)
                                            if host.pairingOpen {
                                                Text("可配对")
                                                    .font(.system(size: 10.5, weight: .semibold))
                                                    .foregroundStyle(isSelected ? p.inkCapsuleText : p.jade)
                                                    .padding(.horizontal, 6)
                                                    .padding(.vertical, 2)
                                                    .background(
                                                        isSelected ? Color.white.opacity(0.18) : p.jadeWash,
                                                        in: Capsule()
                                                    )
                                            }
                                        }
                                        .padding(.horizontal, 9)
                                        .padding(.vertical, 6)
                                        .background(
                                            isSelected ? p.inkCapsuleFill : p.surface,
                                            in: RoundedRectangle(cornerRadius: 9, style: .continuous)
                                        )
                                        .overlay {
                                            if !isSelected {
                                                RoundedRectangle(cornerRadius: 9, style: .continuous)
                                                    .strokeBorder(p.hairline, lineWidth: 0.5)
                                            }
                                        }
                                        .contentShape(RoundedRectangle(cornerRadius: 9, style: .continuous))
                                    }
                                    .buttonStyle(.plain)
                                }
                            }
                        }

                        HStack(spacing: 8) {
                            TextField("输入 6 位配对码", text: $enteredCodeText)
                                .textFieldStyle(.plain)
                                .font(.system(size: 13.5, weight: .semibold, design: .monospaced))
                                .foregroundStyle(p.ink)
                                .padding(.horizontal, 10)
                                .padding(.vertical, 6)
                                .background(p.surface, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                                .overlay {
                                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                                        .strokeBorder(p.hairline, lineWidth: 0.75)
                                }
                                .onChange(of: enteredCodeText) { updated in
                                    let digits = String(updated.filter(\.isNumber).prefix(6))
                                    if digits != updated {
                                        enteredCodeText = digits
                                    }
                                }
                                .onSubmit {
                                    submitPairing()
                                }

                            Button {
                                submitPairing()
                            } label: {
                                if peerLink.isPairingInProgress {
                                    ProgressView()
                                        .controlSize(.small)
                                        .scaleEffect(0.75)
                                } else {
                                    Text("连接配对")
                                }
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 32))
                            .disabled(peerLink.isPairingInProgress || !canSubmitPairing)
                        }
                    }
                }
                .frame(maxWidth: .infinity)
            }

            if let err = peerLink.pairingError, !err.isEmpty {
                Label(err, systemImage: "exclamationmark.triangle.fill")
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private var canSubmitPairing: Bool {
        let codeOk = enteredCodeText.filter(\.isNumber).count == 6
        guard codeOk else { return false }
        if showManualIpField {
            return LanScanner.parseIPv4(manualIpText) != nil
        }
        return selectedDiscoveredHost != nil
    }

    private func submitPairing() {
        let code = enteredCodeText.filter(\.isNumber)
        guard code.count == 6 else { return }
        if showManualIpField {
            peerLink.pairWithAddress(ip: manualIpText, code: code)
        } else if let host = selectedDiscoveredHost {
            peerLink.pairWithHost(host, code: code)
        }
    }

    private func formattedCountdown(_ totalSeconds: Int) -> String {
        let mins = max(0, totalSeconds) / 60
        let secs = max(0, totalSeconds) % 60
        return String(format: "%02d:%02d", mins, secs)
    }

    // MARK: - 1.5 剪贴板与跨机文件粘贴协同设置卡片

    private func clipboardSyncSettingsCard(_ p: DS.Palette) -> some View {
        let syncEnabledBinding = Binding<Bool>(
            get: { state.clipboardSync.isEnabled },
            set: { state.clipboardSync.isEnabled = $0 }
        )

        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "doc.on.clipboard", size: 34, iconSize: 15, radius: 10)

                    VStack(alignment: .leading, spacing: 2) {
                        Text("剪贴板与跨机文件粘贴同步")
                            .font(.system(size: 14.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("自动同步文本与图片；文件与文件夹仅发轻量索引，在访达或聊天窗按 ⌘V 时直连流式传输。")
                            .font(.system(size: 12))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }

                    Spacer(minLength: 10)

                    InkToggle(isOn: syncEnabledBinding, useJadeWhenOn: true)
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)

                AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                    HStack(alignment: .center, spacing: 10) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("默认粘贴接收目录")
                                .font(.system(size: 13, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Text(state.clipboardSync.displayDefaultPasteDirectoryPath)
                                .font(.system(size: 12).monospacedDigit())
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }

                        Spacer(minLength: 8)

                        Button("选择目录…") {
                            state.clipboardSync.chooseDefaultPasteDirectory()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Button("打开") {
                            state.clipboardSync.openDefaultPasteDirectory()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                    }
                }
            }
        }
    }

    // MARK: - 3. 跨机共享 DDC 物理显示器与双向切源接力卡

    private func sharedDdcMonitorsCard(_ p: DS.Palette) -> some View {
        AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    Text("共享物理显示器（双向 DDC 接力）")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Spacer()
                    Text("\(peerLink.matchedDdcMonitors.count) 台已自动匹配")
                        .font(.system(size: 12).monospacedDigit())
                        .foregroundStyle(p.titanium)
                }

                VStack(spacing: 8) {
                    ForEach(peerLink.matchedDdcMonitors) { match in
                        AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                            HStack(spacing: 10) {
                                AirIconWell(systemImage: "display", size: 32, iconSize: 15, radius: 9)

                                VStack(alignment: .leading, spacing: 2) {
                                    Text(match.local.displayName)
                                        .font(.system(size: 13.5, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                        .lineLimit(1)
                                    let localCodeStr = match.local.anchoredLocalVcp60.map { String(format: "本机 0x%02X", $0) } ?? "本机口待探测"
                                    let peerCodeStr = match.peerAnchoredVcp60.map { String(format: "%@ 0x%02X", match.peerHostName, $0) } ?? "\(match.peerHostName) 口待探测"
                                    Text("\(match.local.pnpId) · \(localCodeStr) · \(peerCodeStr)")
                                        .font(.system(size: 11.5).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                        .lineLimit(1)
                                }

                                Spacer(minLength: 6)

                                if match.canPullBackViaPeerRelay {
                                    Button("切回本机 (经 \(match.peerHostName) 接力)") {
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
                                    Text(match.local.isCurrentlyActiveLocally ? "当前在本机" : "对端离线")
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

// MARK: - 2. 交互式双机物理尺寸布局画布卡片（严格按 orientedWidthMm × orientedHeightMm 等比绘制）

struct PeerLayoutCanvasCard: View {
    @ObservedObject var peerLink: PeerLinkController

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var anchorDisplay: PeerDisplayDescriptor? {
        guard let topo = peerLink.localTopology else { return nil }
        if let adj = peerLink.sharedLayout?.adjacency,
           let matched = topo.displays.first(where: { $0.displayKey == adj.anchorDisplayKey }) {
            return matched
        }
        return peerLink.preferredLocalAnchorDisplay()
    }

    private var peerDisplay: PeerDisplayDescriptor? {
        guard let peerTopo = peerLink.peerTopology else { return nil }
        if let adj = peerLink.sharedLayout?.adjacency,
           let matched = peerTopo.displays.first(where: { $0.displayKey == adj.peerDisplayKey }) {
            return matched
        }
        return peerLink.preferredPeerDisplay(in: peerTopo)
    }

    private var currentEdge: PeerScreenEdge {
        peerLink.sharedLayout?.adjacency.edgeOnAnchor ?? .right
    }

    private var currentOffsetMm: Double {
        if let adj = peerLink.sharedLayout?.adjacency {
            return adj.offsetMm
        }
        if let a = anchorDisplay, let b = peerDisplay {
            return (a.orientedHeightMm - b.orientedHeightMm) / 2.0
        }
        return 0
    }

    var body: some View {
        let p = palette
        AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 8) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("双机物理布局画布")
                            .font(.system(size: 15, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("按真实物理毫米尺寸比例绘制，拖动对端屏幕吸附至四边并沿边界微调对齐位置")
                            .font(.system(size: 12))
                            .foregroundStyle(p.titanium)
                    }
                    Spacer(minLength: 6)

                    if anchorDisplay != nil && peerDisplay != nil {
                        Button("居中重置") {
                            peerLink.resetLayoutToDefault()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    }
                }

                if let anchor = anchorDisplay, let peer = peerDisplay {
                    PeerLayoutCanvasView(
                        anchorDisplay: anchor,
                        anchorHostName: peerLink.localHostName,
                        peerDisplay: peer,
                        peerHostName: peerLink.peerTopology?.hostName ?? peerLink.pairedPeer?.peerHostName ?? "对端设备",
                        edgeOnAnchor: currentEdge,
                        offsetMm: currentOffsetMm
                    ) { newEdge, newOffsetMm in
                        peerLink.updateSharedAdjacency(
                            anchorDisplayKey: anchor.displayKey,
                            peerDisplayKey: peer.displayKey,
                            edgeOnAnchor: newEdge,
                            offsetMm: newOffsetMm
                        )
                    }

                    // 快捷四边吸附胶囊 + 实时物理参数摘要
                    HStack(alignment: .center, spacing: 8) {
                        HStack(spacing: 4) {
                            ForEach(PeerScreenEdge.allCases, id: \.self) { edge in
                                let selected = edge == currentEdge
                                Button(edge.localizedTitle) {
                                    let centeredOffset: Double
                                    if edge.isVerticalBoundary {
                                        centeredOffset = (anchor.orientedHeightMm - peer.orientedHeightMm) / 2.0
                                    } else {
                                        centeredOffset = (anchor.orientedWidthMm - peer.orientedWidthMm) / 2.0
                                    }
                                    peerLink.updateSharedAdjacency(
                                        anchorDisplayKey: anchor.displayKey,
                                        peerDisplayKey: peer.displayKey,
                                        edgeOnAnchor: edge,
                                        offsetMm: centeredOffset
                                    )
                                }
                                .buttonStyle(.plain)
                                .font(.system(size: 11.5, weight: selected ? .semibold : .medium))
                                .foregroundStyle(selected ? p.inkCapsuleText : p.titanium)
                                .padding(.horizontal, 10)
                                .padding(.vertical, 4)
                                .background(selected ? p.inkCapsuleFill : p.tile, in: Capsule())
                                .overlay {
                                    if !selected {
                                        Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                                    }
                                }
                            }
                        }

                        Spacer(minLength: 6)

                        let seam = PeerLayoutEngine.computeOverlapSeam(
                            anchor: anchor,
                            peer: peer,
                            edgeOnAnchor: currentEdge,
                            offsetMm: currentOffsetMm
                        )
                        let seamText = seam.map { String(format: "重叠 %.0f mm", $0.overlapLengthMm) } ?? "无重叠"
                        let rev = peerLink.sharedLayout?.revision ?? 0
                        Text("\(currentEdge.localizedTitle) · 偏移 \(String(format: "%.1f", currentOffsetMm)) mm · \(seamText) · v\(rev)")
                            .font(.system(size: 11.5).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }
                } else {
                    emptyCanvasPlaceholder(p)
                }
            }
        }
    }

    private func emptyCanvasPlaceholder(_ p: DS.Palette) -> some View {
        AirInnerTile(radius: DS.innerTileRadius, padding: 18) {
            VStack(spacing: 8) {
                Image(systemName: "rectangle.split.2x1")
                    .font(.system(size: 24, weight: .light))
                    .foregroundStyle(p.titanium2)
                Text(peerLink.pairedPeer == nil ? "配对对端设备后将在此呈现双机真实物理尺寸布局" : "等待对端上线并同步物理显示器尺寸信息…")
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(p.titanium)
                    .multilineTextAlignment(.center)
                if let local = anchorDisplay {
                    Text("本机主屏参考尺寸：\(Int(local.orientedWidthMm.rounded())) × \(Int(local.orientedHeightMm.rounded())) mm")
                        .font(.system(size: 11.5).monospacedDigit())
                        .foregroundStyle(p.titanium2)
                }
            }
            .frame(maxWidth: .infinity)
            .frame(minHeight: 150)
        }
    }
}

/// 可拖拽物理比例双机屏幕画布：
/// - 严格按 `orientedWidthMm × orientedHeightMm` 渲染本机与对端屏幕块；
/// - 拖拽对端屏幕自动吸附至本机屏幕 `left / right / top / bottom` 边缘并实时滑动 `offsetMm`；
/// - 使用唯一语义色 Jade (`#1A9E6F`) 绘制共享边界上的有效物理重叠接缝段。
struct PeerLayoutCanvasView: View {
    let anchorDisplay: PeerDisplayDescriptor
    let anchorHostName: String
    let peerDisplay: PeerDisplayDescriptor
    let peerHostName: String
    let edgeOnAnchor: PeerScreenEdge
    let offsetMm: Double
    let onCommit: (PeerScreenEdge, Double) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var dragEdge: PeerScreenEdge?
    @State private var dragOffsetMm: Double?
    @State private var dragStartPeerCenter: CGPoint?
    @State private var isDragging = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var effectiveEdge: PeerScreenEdge {
        dragEdge ?? edgeOnAnchor
    }

    private var effectiveOffsetMm: Double {
        dragOffsetMm ?? offsetMm
    }

    var body: some View {
        let p = palette
        GeometryReader { geo in
            let canvasSize = geo.size
            let scale = computeMmToPointScale(canvasSize: canvasSize)
            let anchorW = CGFloat(anchorDisplay.orientedWidthMm) * scale
            let anchorH = CGFloat(anchorDisplay.orientedHeightMm) * scale
            let peerW = CGFloat(peerDisplay.orientedWidthMm) * scale
            let peerH = CGFloat(peerDisplay.orientedHeightMm) * scale

            let rects = computeDisplayRects(
                canvasSize: canvasSize,
                anchorSize: CGSize(width: anchorW, height: anchorH),
                peerSize: CGSize(width: peerW, height: peerH),
                edge: effectiveEdge,
                offsetMm: effectiveOffsetMm,
                scale: scale
            )

            let seamSegment = computeSeamLinePoints(
                anchorRect: rects.anchor,
                peerRect: rects.peer,
                edge: effectiveEdge
            )

            ZStack(alignment: .topLeading) {
                // 静谧精密网格底衬（tile 底 + 极淡 hairline 参考点）
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(p.tile)
                    .overlay {
                        RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                            .strokeBorder(p.hairline, lineWidth: 0.75)
                    }

                // 本机（Anchor）屏幕块（固定锚点）
                displayBlockView(
                    p: p,
                    hostLabel: anchorHostName,
                    display: anchorDisplay,
                    isPeer: false,
                    isDragging: false
                )
                .frame(width: rects.anchor.width, height: rects.anchor.height)
                .position(x: rects.anchor.midX, y: rects.anchor.midY)

                // 对端（Peer）屏幕块（可拖拽吸附四边与沿边滑动）
                displayBlockView(
                    p: p,
                    hostLabel: peerHostName,
                    display: peerDisplay,
                    isPeer: true,
                    isDragging: isDragging
                )
                .frame(width: rects.peer.width, height: rects.peer.height)
                .position(x: rects.peer.midX, y: rects.peer.midY)
                .gesture(
                    DragGesture(minimumDistance: 2, coordinateSpace: .named("peerLayoutCanvas"))
                        .onChanged { value in
                            if !isDragging {
                                isDragging = true
                                dragStartPeerCenter = CGPoint(x: rects.peer.midX, y: rects.peer.midY)
                            }
                            let baseCenter = dragStartPeerCenter ?? CGPoint(x: rects.peer.midX, y: rects.peer.midY)
                            let proposedCenter = CGPoint(
                                x: baseCenter.x + value.translation.width,
                                y: baseCenter.y + value.translation.height
                            )
                            let snapped = snapPeerBlock(
                                proposedCenter: proposedCenter,
                                anchorRect: rects.anchor,
                                peerSize: CGSize(width: peerW, height: peerH),
                                scale: scale
                            )
                            dragEdge = snapped.edge
                            dragOffsetMm = snapped.offsetMm
                        }
                        .onEnded { _ in
                            let finalEdge = dragEdge ?? edgeOnAnchor
                            let finalOffset = dragOffsetMm ?? offsetMm
                            isDragging = false
                            dragStartPeerCenter = nil
                            dragEdge = nil
                            dragOffsetMm = nil
                            onCommit(finalEdge, finalOffset)
                        }
                )

                // 物理重叠接缝高亮导轨（Jade #1A9E6F，≤ 2% 面积唯一积极信号色）
                if let seam = seamSegment {
                    Path { path in
                        path.move(to: seam.start)
                        path.addLine(to: seam.end)
                    }
                    .stroke(p.jade.opacity(0.24), style: StrokeStyle(lineWidth: 7, lineCap: .round))
                    .allowsHitTesting(false)

                    Path { path in
                        path.move(to: seam.start)
                        path.addLine(to: seam.end)
                    }
                    .stroke(p.jade, style: StrokeStyle(lineWidth: 2.5, lineCap: .round))
                    .allowsHitTesting(false)
                }
            }
            .coordinateSpace(name: "peerLayoutCanvas")
        }
        .frame(height: 244)
    }

    private func displayBlockView(
        p: DS.Palette,
        hostLabel: String,
        display: PeerDisplayDescriptor,
        isPeer: Bool,
        isDragging: Bool
    ) -> some View {
        RoundedRectangle(cornerRadius: 10, style: .continuous)
            .fill(isPeer ? (isDragging ? p.inkCapsuleFill : p.surface) : p.surface)
            .overlay {
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .strokeBorder(
                        isPeer
                            ? (isDragging ? p.ink : p.ink.opacity(0.55))
                            : p.hairline,
                        lineWidth: isPeer ? (isDragging ? 1.5 : 1.0) : 0.75
                    )
            }
            .shadow(color: p.cardShadow.opacity(isDragging ? 1.6 : 0.7), radius: isDragging ? 10 : 4, x: 0, y: 2)
            .overlay {
                VStack(spacing: 3) {
                    Text(hostLabel)
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(isDragging ? p.inkCapsuleText : p.ink)
                        .lineLimit(1)
                    Text(display.name)
                        .font(.system(size: 10, weight: .medium))
                        .foregroundStyle(isDragging ? p.inkCapsuleText.opacity(0.82) : p.titanium)
                        .lineLimit(1)
                    Text("\(Int(display.orientedWidthMm.rounded()))×\(Int(display.orientedHeightMm.rounded()))mm")
                        .font(.system(size: 9.5).monospacedDigit())
                        .foregroundStyle(isDragging ? p.inkCapsuleText.opacity(0.75) : p.titanium2)
                        .lineLimit(1)
                    if isPeer {
                        Text(isDragging ? "释放以同步" : "可拖动对齐")
                            .font(.system(size: 9, weight: .medium))
                            .foregroundStyle(isDragging ? p.inkCapsuleText.opacity(0.75) : p.titanium2)
                            .lineLimit(1)
                    }
                }
                .padding(6)
            }
    }

    private func computeMmToPointScale(canvasSize: CGSize) -> CGFloat {
        let totalHorizontalMm = max(100.0, anchorDisplay.orientedWidthMm + peerDisplay.orientedWidthMm)
        let totalVerticalMm = max(100.0, anchorDisplay.orientedHeightMm + peerDisplay.orientedHeightMm)
        let maxW = max(120.0, Double(canvasSize.width) - 56.0)
        let maxH = max(120.0, Double(canvasSize.height) - 44.0)
        // 为上下/左右两种排布都预留足够空间，同时限制单屏不会过大
        let scaleForHorizontal = min(maxW / totalHorizontalMm, maxH / max(anchorDisplay.orientedHeightMm, peerDisplay.orientedHeightMm))
        let scaleForVertical = min(maxW / max(anchorDisplay.orientedWidthMm, peerDisplay.orientedWidthMm), maxH / totalVerticalMm)
        return CGFloat(min(scaleForHorizontal, scaleForVertical) * 0.92)
    }

    private func computeDisplayRects(
        canvasSize: CGSize,
        anchorSize: CGSize,
        peerSize: CGSize,
        edge: PeerScreenEdge,
        offsetMm: Double,
        scale: CGFloat
    ) -> (anchor: CGRect, peer: CGRect) {
        let offsetPt = CGFloat(offsetMm) * scale
        let rawAnchor = CGRect(origin: .zero, size: anchorSize)
        let rawPeer: CGRect
        switch edge {
        case .right:
            rawPeer = CGRect(x: rawAnchor.maxX, y: rawAnchor.minY + offsetPt, width: peerSize.width, height: peerSize.height)
        case .left:
            rawPeer = CGRect(x: rawAnchor.minX - peerSize.width, y: rawAnchor.minY + offsetPt, width: peerSize.width, height: peerSize.height)
        case .bottom:
            rawPeer = CGRect(x: rawAnchor.minX + offsetPt, y: rawAnchor.maxY, width: peerSize.width, height: peerSize.height)
        case .top:
            rawPeer = CGRect(x: rawAnchor.minX + offsetPt, y: rawAnchor.minY - peerSize.height, width: peerSize.width, height: peerSize.height)
        }

        let union = rawAnchor.union(rawPeer)
        let dx = (canvasSize.width - union.width) / 2.0 - union.minX
        let dy = (canvasSize.height - union.height) / 2.0 - union.minY
        return (
            anchor: rawAnchor.offsetBy(dx: dx, dy: dy),
            peer: rawPeer.offsetBy(dx: dx, dy: dy)
        )
    }

    private func snapPeerBlock(
        proposedCenter: CGPoint,
        anchorRect: CGRect,
        peerSize: CGSize,
        scale: CGFloat
    ) -> (edge: PeerScreenEdge, offsetMm: Double) {
        let dx = proposedCenter.x - anchorRect.midX
        let dy = proposedCenter.y - anchorRect.midY
        let normX = dx / max(anchorRect.width / 2.0 + peerSize.width / 2.0, 1.0)
        let normY = dy / max(anchorRect.height / 2.0 + peerSize.height / 2.0, 1.0)

        let edge: PeerScreenEdge
        if abs(normX) >= abs(normY) {
            edge = dx >= 0 ? .right : .left
        } else {
            edge = dy >= 0 ? .bottom : .top
        }

        let safeScale = max(Double(scale), 0.01)
        let minOverlapMm = 30.0
        if edge.isVerticalBoundary {
            let proposedTop = proposedCenter.y - peerSize.height / 2.0
            let rawOffsetMm = Double(proposedTop - anchorRect.minY) / safeScale
            let minOff = -(peerDisplay.orientedHeightMm - min(minOverlapMm, peerDisplay.orientedHeightMm * 0.5))
            let maxOff = anchorDisplay.orientedHeightMm - min(minOverlapMm, anchorDisplay.orientedHeightMm * 0.5)
            return (edge, PeerLayoutEngine.clamp(rawOffsetMm, min: minOff, max: maxOff))
        } else {
            let proposedLeft = proposedCenter.x - peerSize.width / 2.0
            let rawOffsetMm = Double(proposedLeft - anchorRect.minX) / safeScale
            let minOff = -(peerDisplay.orientedWidthMm - min(minOverlapMm, peerDisplay.orientedWidthMm * 0.5))
            let maxOff = anchorDisplay.orientedWidthMm - min(minOverlapMm, anchorDisplay.orientedWidthMm * 0.5)
            return (edge, PeerLayoutEngine.clamp(rawOffsetMm, min: minOff, max: maxOff))
        }
    }

    private func computeSeamLinePoints(
        anchorRect: CGRect,
        peerRect: CGRect,
        edge: PeerScreenEdge
    ) -> (start: CGPoint, end: CGPoint)? {
        switch edge {
        case .right:
            let y0 = max(anchorRect.minY, peerRect.minY)
            let y1 = min(anchorRect.maxY, peerRect.maxY)
            guard y1 - y0 > 2 else { return nil }
            return (CGPoint(x: anchorRect.maxX, y: y0), CGPoint(x: anchorRect.maxX, y: y1))
        case .left:
            let y0 = max(anchorRect.minY, peerRect.minY)
            let y1 = min(anchorRect.maxY, peerRect.maxY)
            guard y1 - y0 > 2 else { return nil }
            return (CGPoint(x: anchorRect.minX, y: y0), CGPoint(x: anchorRect.minX, y: y1))
        case .bottom:
            let x0 = max(anchorRect.minX, peerRect.minX)
            let x1 = min(anchorRect.maxX, peerRect.maxX)
            guard x1 - x0 > 2 else { return nil }
            return (CGPoint(x: x0, y: anchorRect.maxY), CGPoint(x: x1, y: anchorRect.maxY))
        case .top:
            let x0 = max(anchorRect.minX, peerRect.minX)
            let x1 = min(anchorRect.maxX, peerRect.maxX)
            guard x1 - x0 > 2 else { return nil }
            return (CGPoint(x: x0, y: anchorRect.minY), CGPoint(x: x1, y: anchorRect.minY))
        }
    }
}

// MARK: - 4. 跨屏键鼠共享 (Soft KVM) 设置卡片与自定义快捷键录制器

struct SoftKvmSettingsSection: View {
    @ObservedObject var softKvm: SoftKvmController

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var isRecordingCustom = false
    @State private var recordedModifiersRaw: UInt64 = 0
    @State private var eventMonitor: Any?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private static let presetOptions: [(preset: HoldToCrossTriggerPreset, label: String)] = [
        (.controlOption, "⌃ + ⌥ (Control + Option)"),
        (.rightOption, "右侧 ⌥ Option"),
        (.controlCommand, "⌃ + ⌘"),
        (.mouseSide4, "鼠标侧键 4"),
        (.mouseSide5, "鼠标侧键 5"),
    ]

    var body: some View {
        let p = palette
        VStack(alignment: .leading, spacing: 8) {
            AirSectionHeader(
                title: "跨屏键鼠共享",
                subtitle: "Soft KVM · 按住解锁跨屏",
                size: 16
            )
            .padding(.horizontal, 4)

            AirCard {
                VStack(alignment: .leading, spacing: 12) {
                    // 1. 总开关
                    HStack(alignment: .center, spacing: 12) {
                        AirIconWell(systemImage: "keyboard", size: 34, iconSize: 15, radius: 10)

                        VStack(alignment: .leading, spacing: 2) {
                            Text("启用一套键鼠跨屏操作")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Text("按住跨屏快捷键时屏幕边缘浮现门户光环与 2pt 翡翠接缝，滑过即可无缝操控对端。")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                                .fixedSize(horizontal: false, vertical: true)
                        }

                        Spacer(minLength: 10)

                        InkToggle(isOn: $softKvm.isEnabled, useJadeWhenOn: true)
                    }

                    // 辅助功能权限状态提示（复用已有辅助功能权限，不新增任何 TCC 弹窗）
                    if softKvm.isEnabled && !softKvm.isAccessibilityTrusted {
                        AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                            HStack(alignment: .center, spacing: 10) {
                                Image(systemName: "exclamationmark.triangle.fill")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(p.ember)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("需要授予「辅助功能 / 设备控制和数据访问」权限")
                                        .font(.system(size: 12.5, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    Text("复用键盘音量/亮度键同一系统权限，授权后跨屏键鼠将自动激活。")
                                        .font(.system(size: 11.5))
                                        .foregroundStyle(p.titanium)
                                }
                                Spacer(minLength: 8)
                                Button("前往授权") {
                                    softKvm.requestAccessibilityPermission()
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                            }
                        }
                    }

                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)

                    // 2. 按住解锁跨屏快捷键选择器（预设胶囊 + 自定义录制）
                    AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                        VStack(alignment: .leading, spacing: 8) {
                            HStack(alignment: .center, spacing: 8) {
                                Text("按住解锁跨屏快捷键")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                Spacer()
                                Text("当前：\(softKvm.triggerConfig.displayLabel)")
                                    .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            }

                            // 预设胶囊行
                            LazyVGrid(
                                columns: [GridItem(.adaptive(minimum: 112), spacing: 6)],
                                alignment: .leading,
                                spacing: 6
                            ) {
                                ForEach(Self.presetOptions, id: \.preset) { item in
                                    let selected = !isRecordingCustom && softKvm.triggerConfig.preset == item.preset
                                    Button {
                                        stopCustomRecording()
                                        softKvm.triggerConfig = HoldToCrossTriggerConfig(preset: item.preset)
                                    } label: {
                                        Text(item.label)
                                            .font(.system(size: 11.5, weight: selected ? .semibold : .medium))
                                            .foregroundStyle(selected ? p.inkCapsuleText : p.ink)
                                            .lineLimit(1)
                                            .minimumScaleFactor(0.85)
                                            .frame(maxWidth: .infinity)
                                            .padding(.horizontal, 10)
                                            .padding(.vertical, 6)
                                            .background(selected ? p.inkCapsuleFill : p.surface, in: Capsule())
                                            .overlay {
                                                if !selected {
                                                    Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                                                }
                                            }
                                    }
                                    .buttonStyle(.plain)
                                }

                                // 自定义快捷键录制按钮
                                let isCustomSelected = softKvm.triggerConfig.preset == .custom
                                Button {
                                    if isRecordingCustom {
                                        stopCustomRecording()
                                    } else {
                                        startCustomRecording()
                                    }
                                } label: {
                                    let title: String = {
                                        if isRecordingCustom {
                                            return "请按组合键 (Esc 取消)"
                                        }
                                        if isCustomSelected {
                                            return "自定义：\(softKvm.triggerConfig.displayLabel)"
                                        }
                                        return "录制自定义…"
                                    }()
                                    Text(title)
                                        .font(.system(size: 11.5, weight: (isRecordingCustom || isCustomSelected) ? .semibold : .medium))
                                        .foregroundStyle(
                                            isRecordingCustom
                                                ? p.jade
                                                : (isCustomSelected ? p.inkCapsuleText : p.titanium)
                                        )
                                        .lineLimit(1)
                                        .minimumScaleFactor(0.85)
                                        .frame(maxWidth: .infinity)
                                        .padding(.horizontal, 10)
                                        .padding(.vertical, 6)
                                        .background(
                                            isRecordingCustom
                                                ? p.jadeWash
                                                : (isCustomSelected ? p.inkCapsuleFill : p.surface),
                                            in: Capsule()
                                        )
                                        .overlay {
                                            Capsule().strokeBorder(
                                                isRecordingCustom ? p.jade.opacity(0.65) : p.hairline,
                                                lineWidth: isRecordingCustom ? 1.0 : 0.5
                                            )
                                        }
                                }
                                .buttonStyle(.plain)
                            }

                            if isRecordingCustom {
                                Text("按下任意修饰键组合（如 ⌃ + ⇧）松手确认，或按修饰键 + 主键立即保存，按 Esc 取消。")
                                    .font(.system(size: 11))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                        }
                    }

                    // 3. 互换 Command 与 Ctrl 开关（默认开启）
                    AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                        HStack(alignment: .center, spacing: 10) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("Mac 控 Windows 时互换 ⌘ Command 与 Ctrl")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                Text("操控对端 Windows 时沿用 ⌘C / ⌘V / ⌘W 等习惯手势，松手后不残留修饰键。")
                                    .font(.system(size: 11.5))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer(minLength: 10)
                            InkToggle(isOn: $softKvm.swapCmdCtrl, useJadeWhenOn: true)
                        }
                    }

                    // 4. 切源时自动跟随移交键鼠焦点（默认关闭，可选）
                    AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
                        HStack(alignment: .center, spacing: 10) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("切源时自动跟随移交键鼠焦点")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                Text("主动将显示器信号源切往对端主机时，自动将键鼠焦点移交至该屏幕。")
                                    .font(.system(size: 11.5))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer(minLength: 10)
                            InkToggle(isOn: $softKvm.switchFocusFollow, useJadeWhenOn: true)
                        }
                    }

                    // 5. 极简单色底注
                    Text("未按住跨屏键时屏幕边缘默认锁死防误触 · 连按 3 次 Esc 随时强制收回本机键鼠")
                        .font(.system(size: 11.5))
                        .foregroundStyle(p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                        .padding(.horizontal, 2)
                }
            }
        }
        .onDisappear {
            stopCustomRecording()
        }
    }

    // MARK: - 自定义跨屏快捷键录制（支持纯修饰键组合或修饰键+主键）

    private func startCustomRecording() {
        stopCustomRecording()
        isRecordingCustom = true
        recordedModifiersRaw = 0
        softKvm.isRecordingCustomTrigger = true

        eventMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .flagsChanged]) { event in
            if event.type == .keyDown {
                let code = event.keyCode
                if code == UInt16(kVK_Escape) {
                    stopCustomRecording()
                    return nil
                }
                let cgFlags = Self.cgModifierFlags(from: event.modifierFlags)
                softKvm.triggerConfig = HoldToCrossTriggerConfig(
                    preset: .custom,
                    customModifierFlagsRaw: cgFlags.rawValue,
                    customKeyCode: code
                )
                stopCustomRecording()
                return nil
            }

            if event.type == .flagsChanged {
                let cgFlags = Self.cgModifierFlags(from: event.modifierFlags)
                let currentRaw = cgFlags.rawValue
                if currentRaw != 0 {
                    // 记录按下过程中的并集修饰键（如 ⌃ + ⇧）
                    recordedModifiersRaw |= currentRaw
                } else if recordedModifiersRaw != 0 {
                    // 修饰键全部松开，保存为纯修饰键按住触发组合
                    softKvm.triggerConfig = HoldToCrossTriggerConfig(
                        preset: .custom,
                        customModifierFlagsRaw: recordedModifiersRaw,
                        customKeyCode: nil
                    )
                    stopCustomRecording()
                }
                return nil
            }
            return event
        }
    }

    private func stopCustomRecording() {
        if let monitor = eventMonitor {
            NSEvent.removeMonitor(monitor)
            eventMonitor = nil
        }
        recordedModifiersRaw = 0
        isRecordingCustom = false
        softKvm.isRecordingCustomTrigger = false
    }

    private static func cgModifierFlags(from flags: NSEvent.ModifierFlags) -> CGEventFlags {
        var out: CGEventFlags = []
        if flags.contains(.control) { out.insert(.maskControl) }
        if flags.contains(.option) { out.insert(.maskAlternate) }
        if flags.contains(.shift) { out.insert(.maskShift) }
        if flags.contains(.command) { out.insert(.maskCommand) }
        return out
    }
}
