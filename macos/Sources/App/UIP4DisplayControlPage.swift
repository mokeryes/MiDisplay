import AppKit
import SwiftUI
import UniformTypeIdentifiers

/// Control Center `显示器控制` Page (M1: Display-01..Display-11, D01-D27).
/// Fully replaces the P3 brightness-only stub with zero fallback crutch to legacy Settings.
struct UIP4DisplayControlPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let routeObjectId: String?

    @Environment(\.uiTheme) private var theme

    @State private var selectedItemId: String? = nil
    @State private var bindingNotice: String? = nil
    @State private var bindingNoticeIsError: Bool = false
    @State private var dropTargetedDisplayId: CGDirectDisplayID? = nil
    @State private var showWirelessConnectSection: Bool = false

    private var directoryItems: [UIP4DisplayLayout.DisplayIdentityItem] {
        adapter.allDisplayIdentityItems()
    }

    private var activeItem: UIP4DisplayLayout.DisplayIdentityItem? {
        if let selectedItemId,
           let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, selectedItemId) }) {
            return match
        }
        if let routeObjectId,
           let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, routeObjectId) }) {
            return match
        }
        // When deep-linked target disappeared, avoid auto-substituting another display until user chooses.
        if adapter.navState.missingTargetNotice != nil {
            return nil
        }
        if let summarySelected = adapter.summary.selected,
           let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, summarySelected) }) {
            return match
        }
        return directoryItems.first
    }

    private var bindingTargets: [UIP4DisplayLayout.BindingTargetDescriptor] {
        directoryItems.map { item in
            let boundProfileId: String? = {
                if item.kind == .smart, let smart = adapter.smartController(for: item.id) {
                    return smart.profile.adb.normalizedAddress ?? smart.id.uuidString
                }
                return nil
            }()
            return UIP4DisplayLayout.BindingTargetDescriptor(
                id: item.id,
                name: item.displayName,
                kind: item.kind,
                boundSmartProfileId: boundProfileId
            )
        }
    }

    private var unassignedDiscoveredIps: [String] {
        let boundIps = Set(state.controllers.compactMap { $0.profile.hasAdb ? $0.profile.adb.normalizedAddress : nil })
        var seen = Set<String>()
        var result: [String] = []
        for raw in state.discoveredAdbDevices + state.lanDiscoveredAddresses {
            let normalized = Config.normalize(raw) ?? raw
            if !boundIps.contains(normalized) && seen.insert(normalized).inserted {
                result.append(normalized)
            }
        }
        return result
    }

    private var hasSmartMonitorPresent: Bool {
        !state.controllers.isEmpty || state.systemDisplays.contains(where: \.isSmartMonitor)
    }

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            if let dragNotice = adapter.activeDragNotice {
                UIBaseInlineNotice(
                    kind: .recoverable,
                    title: "亮度调节已安全中止",
                    reason: dragNotice,
                    primaryActionTitle: "刷新状态",
                    onPrimaryAction: {
                        adapter.dismissActiveDragNotice()
                        _ = adapter.send(.refresh)
                    },
                    onDismiss: {
                        adapter.dismissActiveDragNotice()
                    }
                )
            }

            // D22: In-app Base-12 confirmation for external midisplay:// / monitorswitch:// provision URLs
            UIP4ExternalUrlConfirmationBanner(adapter: adapter)

            if let bindingNotice, !bindingNotice.isEmpty {
                UIBaseInlineNotice(
                    kind: bindingNoticeIsError ? .recoverable : .empty,
                    title: bindingNoticeIsError ? "绑定操作未执行" : "绑定映射已更新",
                    reason: bindingNotice,
                    onDismiss: {
                        self.bindingNotice = nil
                        self.bindingNoticeIsError = false
                    }
                )
            }

            HStack(alignment: .top, spacing: p.spaceSection) {
                leftDirectoryColumn(palette: p)
                    .frame(width: 286)

                rightDetailColumn(palette: p)
                    .frame(maxWidth: .infinity, alignment: .topLeading)
            }

            // D10 / D11 / D12: Unified Display Power & Topology Recovery section
            UIP4DisplayPowerTopologyCard(
                state: state,
                adapter: adapter,
                showPowerSection: true,
                showTopologySection: state.showTopologyRebuildControl
            )
        }
        .onAppear {
            syncInitialSelection()
            state.refreshSystemDisplays()
            if hasSmartMonitorPresent {
                state.refreshAdbDevices()
            }
        }
        .onChange(of: routeObjectId) { nextRouteId in
            if let nextRouteId,
               let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, nextRouteId) }) {
                selectedItemId = match.id
            }
        }
    }

    private func syncInitialSelection() {
        if let routeObjectId,
           let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, routeObjectId) }) {
            selectedItemId = match.id
            return
        }
        if selectedItemId == nil, adapter.navState.missingTargetNotice == nil {
            if let selected = adapter.summary.selected,
               let match = directoryItems.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, selected) }) {
                selectedItemId = match.id
            } else {
                selectedItemId = directoryItems.first?.id
            }
        }
    }

    // MARK: - Left Directory Column (Display-01 + Display-06 + D13..D17)

    private func leftDirectoryColumn(palette p: UIThemePaletteBridge) -> some View {
        let targets = bindingTargets
        return VStack(alignment: .leading, spacing: p.spaceRow) {
            UIBaseGroup(
                title: "显示器目录",
                subtitle: "\(directoryItems.count) 项（含主屏、外接、虚拟与离线配置）",
                isEmpty: directoryItems.isEmpty,
                emptyMessage: "未检测到显示器，请点击刷新探测。"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    // Identify & LAN Scan actions (L05 & D16)
                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "识别屏幕",
                            systemImage: "rectangle.and.text.magnifyingglass",
                            variant: .outlined,
                            compact: true
                        ) {
                            let pulsing = activeItem.flatMap { adapter.smartController(for: $0.id) }
                            adapter.identifyAllScreens(pulsing: pulsing)
                        }

                        if hasSmartMonitorPresent || showWirelessConnectSection {
                            UIBaseActionButton(
                                title: state.isScanningLan ? "扫描中…" : "扫描局域网 IP",
                                systemImage: "dot.radiowaves.left.and.right",
                                variant: .outlined,
                                isBusy: state.isScanningLan,
                                isDisabled: state.isScanningLan,
                                compact: true
                            ) {
                                state.refreshAdbDevices()
                                state.scanLanForAdbMonitors()
                            }
                        }
                    }

                    if state.canSwapMonitorDisplayBindings {
                        UIBaseActionButton(
                            title: "互换双智能屏映射（不改排列）",
                            systemImage: "arrow.left.arrow.right",
                            variant: .standard,
                            compact: true,
                            accessibilityHintText: "仅互换两台智能屏的绑定映射关系，不影响物理空间排列"
                        ) {
                            state.swapMonitorDisplayBindings()
                            bindingNotice = "已互换两台智能显示器的绑定映射，物理空间排列保持不变。"
                            bindingNoticeIsError = false
                        }
                    }

                    // Screen directory rows with drag-drop AND keyboard binding equivalent (D17)
                    VStack(spacing: p.spaceInline) {
                        ForEach(directoryItems) { item in
                            directoryRow(item: item, targets: targets, palette: p)
                        }
                    }

                    // Collapsible "连接无线智能显示器" when none configured yet
                    if !hasSmartMonitorPresent {
                        Rectangle()
                            .fill(p.effectiveContourColor)
                            .frame(height: p.effectiveContourWidth)

                        Button {
                            showWirelessConnectSection.toggle()
                        } label: {
                            HStack(spacing: 6) {
                                Image(systemName: showWirelessConnectSection ? "chevron.down" : "chevron.right")
                                    .font(.system(size: 10.5, weight: .semibold))
                                Text("连接无线智能显示器")
                                    .font(p.captionFont)
                                Spacer()
                            }
                            .foregroundStyle(p.secondary)
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)

                        if showWirelessConnectSection {
                            Text("点击上方「扫描局域网 IP」发现开启无线 ADB 的智能显示器，或拖入/绑定到目标外接屏。")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }

                    // Unassigned discovered IP pool (D16 & D17: Drag-Drop + Keyboard Target Selection)
                    if !unassignedDiscoveredIps.isEmpty {
                        Rectangle()
                            .fill(p.effectiveContourColor)
                            .frame(height: p.effectiveContourWidth)

                        VStack(alignment: .leading, spacing: 6) {
                            Text("局域网待分配 IP（支持拖放或键盘绑定）")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)

                            ForEach(unassignedDiscoveredIps, id: \.self) { ip in
                                VStack(alignment: .leading, spacing: 4) {
                                    UIP4IpBindingPill(ip: ip, tone: .neutral)
                                        .onDrag {
                                            NSItemProvider(object: ScreenIpDropSource.pool(ip: ip).payloadString as NSString)
                                        }

                                    UIP4KeyboardBindingMenu(
                                        profileId: ip,
                                        currentTargetId: nil,
                                        targets: targets
                                    ) { operation in
                                        applyBindingOperation(operation, sourceIp: ip)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    private func directoryRow(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        targets: [UIP4DisplayLayout.BindingTargetDescriptor],
        palette p: UIThemePaletteBridge
    ) -> some View {
        let isSelected = (activeItem?.id == item.id)
        let smartController = adapter.smartController(for: item.id)
        let sysDisplay = adapter.systemDisplay(for: item.id)
        let isDropTarget = sysDisplay.map { dropTargetedDisplayId == $0.id } ?? false
        let boundIp = smartController?.profile.adb.normalizedAddress
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        return VStack(alignment: .leading, spacing: 6) {
            UIP4DisplaySelectorList(
                items: [item],
                selectedId: isSelected ? item.id : nil,
                compact: true
            ) { chosen in
                adapter.dismissMissingTargetNotice()
                selectedItemId = chosen.id
                if adapter.summary.target(chosen.id) != nil {
                    _ = adapter.send(.selectScreen(chosen.id))
                }
            }

            if item.kind == .smart, let boundIp, let sysDisplay {
                HStack(spacing: 6) {
                    UIP4IpBindingPill(
                        ip: boundIp,
                        tone: smartController?.adbHealth.online == true ? .connected : .neutral,
                        onUnbind: {
                            applyBindingOperation(.unbind(targetId: item.id), sourceIp: boundIp)
                        }
                    )
                    .onDrag {
                        NSItemProvider(object: ScreenIpDropSource.screen(displayId: sysDisplay.id).payloadString as NSString)
                    }

                    UIP4KeyboardBindingMenu(
                        profileId: boundIp,
                        currentTargetId: item.id,
                        targets: targets
                    ) { operation in
                        applyBindingOperation(operation, sourceIp: boundIp)
                    }
                }
                .padding(.horizontal, 4)
            }
        }
        .padding(isDropTarget ? 4 : 0)
        .overlay {
            if isDropTarget {
                RoundedRectangle(cornerRadius: innerRadius + 2, style: .continuous)
                    .strokeBorder(p.focus, lineWidth: p.strokeFocus)
            }
        }
        .onDrop(
            of: [UTType.plainText],
            isTargeted: Binding(
                get: { sysDisplay.map { dropTargetedDisplayId == $0.id } ?? false },
                set: { targeted in
                    guard let sysDisplay else { return }
                    if targeted {
                        dropTargetedDisplayId = sysDisplay.id
                    } else if dropTargetedDisplayId == sysDisplay.id {
                        dropTargetedDisplayId = nil
                    }
                }
            ),
            perform: { providers in
                handleDropOnItem(providers: providers, targetItem: item)
            }
        )
    }

    // MARK: - Binding Validation & Execution (D13, D17 — Shared by Drag-Drop & Keyboard)

    private func handleDropOnItem(
        providers: [NSItemProvider],
        targetItem: UIP4DisplayLayout.DisplayIdentityItem
    ) -> Bool {
        guard let provider = providers.first(where: { $0.canLoadObject(ofClass: NSString.self) }) else {
            return false
        }
        provider.loadObject(ofClass: NSString.self) { rawObj, _ in
            guard let raw = rawObj as? String,
                  let source = ScreenIpDropSource.parse(raw) else {
                return
            }
            Task { @MainActor in
                switch source {
                case .pool(let ip):
                    applyBindingOperation(.bind(profileId: ip, targetId: targetItem.id), sourceIp: ip)
                case .screen(let fromDisplayId):
                    guard let fromItem = directoryItems.first(where: { adapter.systemDisplay(for: $0.id)?.id == fromDisplayId }) else {
                        return
                    }
                    let fromIp = adapter.smartController(for: fromItem.id)?.profile.adb.normalizedAddress ?? fromItem.id
                    let targetHasBound = adapter.smartController(for: targetItem.id)?.profile.adb.normalizedAddress != nil
                    let op: UIP4DisplayLayout.BindingOperation = targetHasBound
                        ? .swap(firstTargetId: fromItem.id, secondTargetId: targetItem.id)
                        : .transfer(profileId: fromIp, fromTargetId: fromItem.id, toTargetId: targetItem.id)
                    applyBindingOperation(op, sourceIp: fromIp)
                }
            }
        }
        return true
    }

    private func applyBindingOperation(
        _ operation: UIP4DisplayLayout.BindingOperation,
        sourceIp: String
    ) {
        let targets = bindingTargets
        let placements = state.peerLink.unifiedLayout?.displays ?? []

        // First validate strictly via UIP4DisplayLayout.BindingTransferValidator
        let outcome = UIP4DisplayLayout.BindingTransferValidator.apply(
            operation,
            targets: targets,
            placements: placements
        )

        switch outcome {
        case .failure(let error):
            bindingNotice = error.message
            bindingNoticeIsError = true
            return

        case .success:
            switch operation {
            case .bind(let profileId, let targetId):
                guard let targetDisplay = adapter.systemDisplay(for: targetId), targetDisplay.isSmartMonitor else {
                    bindingNotice = "仅支持向智能外接显示器绑定无线 IP（普通外接屏请使用 DDC/CI 控制）。"
                    bindingNoticeIsError = true
                    return
                }
                let normalized = Config.normalize(profileId) ?? profileId
                state.upsertProfile(for: targetDisplay) { profile in
                    profile.adb = AdbConfig(enabled: true, address: normalized)
                }
                bindingNotice = "已将 \(normalized) 绑定至「\(targetDisplay.name)」（排列坐标保持不变）。"
                bindingNoticeIsError = false

            case .transfer(let profileId, let fromTargetId, let toTargetId):
                guard let fromDisplay = adapter.systemDisplay(for: fromTargetId),
                      let toDisplay = adapter.systemDisplay(for: toTargetId),
                      toDisplay.isSmartMonitor else {
                    bindingNotice = "目标显示器不是智能外接屏，已拒绝转移。"
                    bindingNoticeIsError = true
                    return
                }
                let ip = Config.normalize(profileId) ?? sourceIp
                state.persistScreenIpDrop(
                    sourceDisplay: fromDisplay,
                    targetDisplay: toDisplay,
                    sourceIp: ip,
                    targetIp: nil,
                    sourceCustomName: adapter.smartController(for: fromTargetId)?.profile.customName ?? "",
                    targetCustomName: adapter.smartController(for: toTargetId)?.profile.customName ?? ""
                )
                bindingNotice = "已将 \(ip) 从「\(fromDisplay.name)」转移至「\(toDisplay.name)」（排列坐标保持不变）。"
                bindingNoticeIsError = false

            case .swap(let firstTargetId, let secondTargetId):
                guard let firstDisplay = adapter.systemDisplay(for: firstTargetId),
                      let secondDisplay = adapter.systemDisplay(for: secondTargetId),
                      firstDisplay.isSmartMonitor,
                      secondDisplay.isSmartMonitor else {
                    bindingNotice = "互换映射仅支持两台智能外接显示器。"
                    bindingNoticeIsError = true
                    return
                }
                let firstIp = adapter.smartController(for: firstTargetId)?.profile.adb.normalizedAddress ?? ""
                let secondIp = adapter.smartController(for: secondTargetId)?.profile.adb.normalizedAddress ?? ""
                state.persistScreenIpDrop(
                    sourceDisplay: firstDisplay,
                    targetDisplay: secondDisplay,
                    sourceIp: firstIp,
                    targetIp: secondIp,
                    sourceCustomName: adapter.smartController(for: firstTargetId)?.profile.customName ?? "",
                    targetCustomName: adapter.smartController(for: secondTargetId)?.profile.customName ?? ""
                )
                bindingNotice = "已互换「\(firstDisplay.name)」与「\(secondDisplay.name)」的绑定映射（排列坐标保持不变）。"
                bindingNoticeIsError = false

            case .unbind(let targetId):
                guard let targetDisplay = adapter.systemDisplay(for: targetId) else {
                    bindingNotice = "未找到对应物理屏幕。"
                    bindingNoticeIsError = true
                    return
                }
                state.unbindScreenIp(for: targetDisplay)
                bindingNotice = "已解除「\(targetDisplay.name)」的无线 IP 绑定。"
                bindingNoticeIsError = false
            }
            adapter.synchronize()
        }
    }

    // MARK: - Right Detail Workspace (Context-Sensitive by Display Kind)

    @ViewBuilder
    private func rightDetailColumn(palette p: UIThemePaletteBridge) -> some View {
        if let item = activeItem {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                detailHeaderCard(item: item, palette: p)

                switch item.kind {
                case .smart:
                    smartDetailWorkspace(item: item, palette: p)
                case .externalDdc, .softwareGamma, .alphaOverlay:
                    externalDetailWorkspace(item: item, palette: p)
                case .builtin:
                    builtinDetailWorkspace(item: item, palette: p)
                case .virtual:
                    virtualDetailWorkspace(item: item, palette: p)
                case .offline:
                    offlineDetailWorkspace(item: item, palette: p)
                }
            }
        } else {
            UIBaseGroup(
                title: "请选择显示器",
                subtitle: "从左侧目录选择一台显示器以查看其通道与高级控制"
            ) {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "尚未选中显示器",
                    reason: "点击左侧任意显示器卡片进入控制与配置；离线历史配置也会保留在左侧列表中。"
                )
            }
        }
    }

    private func detailHeaderCard(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let sysDisplay = adapter.systemDisplay(for: item.id)
        let smartCtrl = adapter.smartController(for: item.id)

        return UIBaseGroup(
            title: item.displayName,
            subtitle: "\(item.subtitle) · \(item.activeTransportLabel ?? "")"
        ) {
            HStack(spacing: p.spaceInline) {
                if let sysDisplay {
                    UIBaseActionButton(
                        title: "识别此屏",
                        systemImage: "sparkles.rectangle.stack",
                        variant: .outlined,
                        compact: true
                    ) {
                        adapter.identifySingleScreen(displayId: sysDisplay.id, pulsing: smartCtrl)
                    }

                    if sysDisplay.isWorkspaceCalibratable {
                        UIBaseActionButton(
                            title: "物理尺寸",
                            systemImage: "ruler",
                            variant: .standard,
                            compact: true,
                            accessibilityHintText: "前往排列与校准页调整该显示器的物理对角线英寸"
                        ) {
                            _ = adapter.navigateToLayoutFromSource(
                                adapter.currentRoute,
                                targetDisplayId: sysDisplay.stableSettingsKey,
                                anchor: "physical-size"
                            )
                        }
                    }
                }
            }
        } content: {
            EmptyView()
        }
    }

    // MARK: - Smart Monitor Workspace

    @ViewBuilder
    private func smartDetailWorkspace(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let smartCtrl = adapter.smartController(for: item.id)
        let sysDisplay = adapter.systemDisplay(for: item.id)

        if let smartCtrl {
            UIP4SmartStatusBanners(
                state: state,
                adapter: adapter,
                controller: smartCtrl,
                showOpenDetailAction: false
            )
            UIP4DisplayAdjustmentCard(
                state: state,
                adapter: adapter,
                screenId: item.id,
                hideVolumeControl: UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
                    showAudioMixerInPanel: state.showAudioMixerInPanel,
                    isAudioPagesEnabled: adapter.isAudioPagesEnabled
                )
            )
            UIP4SmartInputSourceCard(state: state, controller: smartCtrl)
            UIP4PictureModeDimmingCard(controller: smartCtrl, collapsible: false)
        }

        if let sysDisplay {
            UIP4DisplayNameEditorCard(
                initialName: smartCtrl?.profile.customName ?? "",
                placeholder: sysDisplay.name
            ) { updated in
                state.upsertProfile(for: sysDisplay) { profile in
                    profile.name = updated.trimmingCharacters(in: .whitespacesAndNewlines)
                }
            }
            .id("smart-name-\(sysDisplay.id)")

            UIP4WirelessAdbCard(state: state, display: sysDisplay, controller: smartCtrl)
                .id("smart-adb-\(sysDisplay.id)")
            UIP4BluetoothPairingCard(state: state, display: sysDisplay, controller: smartCtrl)
                .id("smart-ble-\(sysDisplay.id)")
        }
    }

    // MARK: - External Non-Smart Workspace (DDC / Gamma / Alpha)

    @ViewBuilder
    private func externalDetailWorkspace(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        if let ext = adapter.externalController(for: item.id) {
            UIP4DisplayNameEditorCard(
                initialName: ext.settings.customName,
                placeholder: ext.display.name
            ) { updated in
                ext.setCustomName(updated)
            }
            .id("ext-name-\(ext.id.uuidString)")

            UIP4DisplayAdjustmentCard(
                state: state,
                adapter: adapter,
                screenId: item.id,
                hideVolumeControl: UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
                    showAudioMixerInPanel: state.showAudioMixerInPanel,
                    isAudioPagesEnabled: adapter.isAudioPagesEnabled
                )
            )

            if ext.backendKind == .ddc && ext.capabilities.supportsInputSwitch && !ext.inputOptions.isEmpty {
                UIP4ExternalInputSourceCard(state: state, controller: ext)
                UIP4PeerPullBackCard(state: state)
            }

            UIP4ExternalCapabilitiesCard(controller: ext)
                .id("ext-cap-\(ext.id.uuidString)")

            if ext.backendKind == .ddc {
                UIP4CustomInputPortsCard(state: state, controller: ext, screenId: item.id)
                    .id("ext-ports-\(ext.id.uuidString)")
            }

            UIP4CompatReportCard(state: state)
        }
    }

    // MARK: - Built-in Display Workspace (D02)

    private func builtinDetailWorkspace(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            UIP4DisplayAdjustmentCard(
                state: state,
                adapter: adapter,
                screenId: item.id,
                hideVolumeControl: true
            )

            UIBaseGroup(
                title: "内置显示器信息",
                subtitle: "内置屏幕不支持无线绑定、DDC 信号源切换或智能屏分区控光"
            ) {
                UIBaseStatusReadout(
                    title: "控制通道",
                    valueText: DisplayControlTier.builtinDisplayServices.badgeLabel,
                    status: item.isOnline ? .positive : .unknown,
                    reason: item.subtitle,
                    prominentNumber: false
                )
            }
        }
    }

    // MARK: - Virtual / Sidecar Workspace (D14)

    private func virtualDetailWorkspace(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        UIBaseGroup(
            title: "虚拟 / 无线扩展显示屏（只读）",
            subtitle: item.activeTransportLabel ?? "虚拟扩展屏"
        ) {
            UIBaseInlineNotice(
                kind: .empty,
                title: "该屏幕为系统虚拟或随航扩展显示",
                reason: "不支持硬件 DDC/CI、亮度写入或无线智能屏 IP 绑定；如需调整其空间位置，请前往「排列与校准」。"
            )
        }
    }

    // MARK: - Offline / Historical Smart Config Workspace (D15)

    @ViewBuilder
    private func offlineDetailWorkspace(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        if let controller = adapter.smartController(for: item.id) {
            UIP4OfflineConfigDetailCard(
                state: state,
                adapter: adapter,
                controller: controller,
                onDeleted: {
                    selectedItemId = nil
                    adapter.synchronize()
                }
            )
            .id("offline-\(controller.id.uuidString)")
        }
    }
}

// MARK: - Reusable Display Name Editor Card

private struct UIP4DisplayNameEditorCard: View {
    let initialName: String
    let placeholder: String
    let onCommit: (String) -> Void

    @State private var draft: String = ""

    var body: some View {
        UIBaseGroup(
            title: "显示名称",
            subtitle: "留空则自动使用系统识别名称"
        ) {
            HStack(alignment: .bottom, spacing: 8) {
                UIBaseTextField(
                    label: "自定义名称",
                    text: $draft,
                    placeholder: placeholder,
                    onSubmit: { onCommit(draft) }
                )

                UIBaseActionButton(
                    title: "保存名称",
                    variant: .outlined,
                    compact: false
                ) {
                    onCommit(draft)
                }
            }
        }
        .onAppear { draft = initialName }
        .onChange(of: initialName) { updated in
            draft = updated
        }
    }
}

// MARK: - D15 Offline / Historical Monitor Management Card (Rename, Reconnect, Base-12 Explicit Delete)

private struct UIP4OfflineConfigDetailCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var controller: MonitorController
    let onDeleted: () -> Void

    @Environment(\.uiTheme) private var theme
    @State private var nameDraft: String = ""
    @State private var adbValidator = UIP4DisplayLayout.AdbDraftValidator()
    @State private var adbFeedback: String? = nil

    private var adbDraftBinding: Binding<String> {
        Binding(
            get: { adbValidator.ipDraft },
            set: { adbValidator.updateDraft($0) }
        )
    }

    var body: some View {
        let p = theme.palette
        let title = state.resolvedMonitorName(for: controller)

        VStack(alignment: .leading, spacing: p.spaceRow) {
            UIBaseInlineNotice(
                kind: controller.online ? .empty : .offline,
                title: controller.online ? "无线在线（未接视频线）" : "历史离线配置（已保留，不会自动删除）",
                reason: controller.online
                    ? "该显示器当前未接入本机视频线，正通过无线通道受控，您可以直接调节或重连。"
                    : "该配置当前未连接至本机视频线且无线通道离线；您可以编辑名称、修正无线地址重连，或手动删除配置。",
                primaryActionTitle: "尝试重新连接",
                onPrimaryAction: {
                    controller.refresh()
                    adapter.synchronize()
                }
            )

            if controller.online {
                let smartId = UIP4DisplayLayout.DisplayIdentityItem.smartId(controller.id)
                UIP4DisplayAdjustmentCard(
                    state: state,
                    adapter: adapter,
                    screenId: smartId,
                    hideVolumeControl: UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
                        showAudioMixerInPanel: state.showAudioMixerInPanel,
                        isAudioPagesEnabled: adapter.isAudioPagesEnabled
                    )
                )
                UIP4SmartInputSourceCard(state: state, controller: controller)
            }

            UIBaseGroup(
                title: "重命名与无线重连",
                subtitle: "修改后点击保存即可更新历史配置"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(alignment: .bottom, spacing: p.spaceInline) {
                        UIBaseTextField(
                            label: "配置名称",
                            text: $nameDraft,
                            placeholder: controller.profile.fallbackName ?? "显示器名称",
                            onSubmit: { saveName() }
                        )
                        UIBaseActionButton(title: "保存名称", variant: .outlined, compact: false) {
                            saveName()
                        }
                    }

                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    UIBaseSettingsRow(
                        title: "无线 ADB 通道",
                        summary: controller.adbHealth.online ? "已连接" : "未连接",
                        systemImage: "wifi"
                    ) {
                        UIBaseToggle(
                            value: controller.profile.adb.enabled,
                            label: "启用无线 ADB"
                        ) { enabled in
                            state.upsertMonitorProfile(id: controller.id) { profile in
                                profile.adb.enabled = enabled
                            }
                        }
                    }

                    if controller.profile.adb.enabled {
                        HStack(alignment: .bottom, spacing: p.spaceInline) {
                            UIBaseTextField(
                                label: "无线 ADB 地址",
                                text: adbDraftBinding,
                                placeholder: "192.168.3.160:5555",
                                errorText: adbValidator.validationError?.rawValue,
                                onSubmit: { saveAndReconnectAdb() }
                            )
                            UIBaseActionButton(title: "保存并重连", variant: .prominent, compact: false) {
                                saveAndReconnectAdb()
                            }
                        }
                    }

                    if let adbFeedback, !adbFeedback.isEmpty {
                        Text(adbFeedback)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }

                    if controller.profile.bluetooth.hasPairedCredentials {
                        Rectangle()
                            .fill(p.effectiveContourColor)
                            .frame(height: p.effectiveContourWidth)

                        UIBaseSettingsRow(
                            title: "蓝牙（BLE）通道",
                            summary: controller.profile.bluetooth.deviceId.map {
                                "设备 ID \(Config.formatDeviceId($0)) · \(controller.bluetoothHealth.online ? "已连接" : "未连接")"
                            } ?? (controller.bluetoothHealth.online ? "已连接" : "已配对（未连接）"),
                            systemImage: "dot.radiowaves.left.and.right"
                        ) {
                            HStack(spacing: 8) {
                                if controller.profile.bluetooth.enabled && !controller.bluetoothHealth.online {
                                    UIBaseActionButton(title: "重连", variant: .outlined, compact: true) {
                                        controller.refresh()
                                    }
                                }
                                UIBaseToggle(
                                    value: controller.profile.bluetooth.enabled,
                                    label: "启用蓝牙通道"
                                ) { enabled in
                                    state.upsertMonitorProfile(id: controller.id) { profile in
                                        profile.bluetooth.enabled = enabled
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // D15: Explicit destructive delete with Base-12 confirmation naming the exact config
            UIBaseGroup(
                title: "危险操作",
                subtitle: "删除后将永久移除该历史配置的无线 ADB 与蓝牙凭证"
            ) {
                UIBaseConfirmationTrigger(
                    title: "删除离线显示器配置",
                    riskDescription: "此操作将永久移除「\(title)」的配置与配对信息，且不可撤销。未确认前不会执行任何删除。",
                    targetLabel: title,
                    actionTitle: "删除配置",
                    isDestructive: true,
                    status: .ready,
                    alertTitle: "确认删除「\(title)」的配置？",
                    alertMessage: "将永久删除显示器配置「\(title)」及其已保存的无线 ADB / 蓝牙配对信息。",
                    onConfirm: {
                        state.removeMonitor(id: controller.id)
                        onDeleted()
                    }
                )
            }
        }
        .onAppear { syncDrafts() }
        .onChange(of: controller.id) { _ in syncDrafts() }
    }

    private func syncDrafts() {
        nameDraft = controller.profile.name
        adbValidator = UIP4DisplayLayout.AdbDraftValidator(savedAddress: controller.profile.adb.normalizedAddress)
        adbFeedback = nil
    }

    private func saveName() {
        let trimmed = nameDraft.trimmingCharacters(in: .whitespacesAndNewlines)
        state.upsertMonitorProfile(id: controller.id) { profile in
            profile.name = trimmed
        }
    }

    private func saveAndReconnectAdb() {
        switch adbValidator.commit(.connect) {
        case .failure(let error):
            adbFeedback = error.rawValue
        case .success(let normalized):
            state.upsertMonitorProfile(id: controller.id) { profile in
                profile.adb = AdbConfig(enabled: true, address: normalized)
            }
            controller.refresh()
            adbFeedback = "已保存 \(normalized) 并触发重连探测。"
        }
    }
}
