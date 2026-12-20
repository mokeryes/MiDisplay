import AppKit
import SwiftUI

/// P3 Native Context Menu Popover (Shell-04, E02, E07, E10).
///
/// Consumes `@Environment(\.uiTheme)` and `UIBase*` components exclusively,
/// rendering sections in exact `COMPONENTS.md` Shell-04 order via `UIP3Shell.buildContextMenuSections`:
/// 1. Panel module visibility toggles (E07)
/// 2. KVM & Calibration actions
/// 3. Refresh, Open Control Center, and Quit (E10)
struct UIP3ContextMenuView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let onDismiss: () -> Void

    @Environment(\.uiTheme) private var theme

    static let width: CGFloat = 268

    private var visibilityPrefs: UIP3Shell.ModuleVisibilityPrefs {
        UIP3Shell.ModuleVisibilityPrefs(
            pictureControls: state.showPictureControlsInPanel,
            audioMixer: state.showAudioMixerInPanel,
            displayPower: state.showDisplayPowerInPanel,
            topologyRebuild: state.showTopologyRebuildInPanel
        )
    }

    private var sections: [UIP3Shell.ContextMenuSectionDescriptor] {
        UIP3Shell.buildContextMenuSections(
            prefs: visibilityPrefs,
            hasSmartDisplay: !state.controllers.isEmpty,
            hasSoftOffDisplay: state.hasTrackedDisabledSystemDisplay,
            supportsTopologyRebuild: state.showTopologyRebuildControl,
            hasPairedPeer: state.peerLink.pairedPeer != nil,
            peerConnected: state.peerLink.isConnected,
            kvmCrossingActive: state.kvmCrossingActive,
            kvmCursorLockedOnPeer: state.kvmCursorLockedOnPeer,
            canCalibrate: state.screenCalibration.canStartCalibration
        )
    }

    var body: some View {
        let p = theme.palette
        VStack(alignment: .leading, spacing: p.spaceRow) {
            ForEach(sections, id: \.id) { section in
                switch section.id {
                case .moduleVisibility:
                    moduleVisibilitySection(items: section.items, palette: p)
                case .kvmAndCalibration:
                    kvmAndCalibrationSection(items: section.items, palette: p)
                case .appActions:
                    appActionsSection(items: section.items, palette: p)
                }
            }
        }
        .padding(p.spaceRow)
        .frame(width: Self.width, alignment: .leading)
    }

    // MARK: - Section 1: Module Visibility Toggles (E07)

    private func moduleVisibilitySection(
        items: [UIP3Shell.ContextMenuItemDescriptor],
        palette p: UIThemePaletteBridge
    ) -> some View {
        let enabledCount = items.filter(\.isOn).count
        return UIBaseGroup(
            title: "面板模块显隐",
            subtitle: "\(enabledCount) / \(items.count) 已开启"
        ) {
            VStack(spacing: p.spaceInline) {
                ForEach(items, id: \.id) { item in
                    UIBaseSettingsRow(
                        title: item.title,
                        summary: item.hint,
                        systemImage: item.symbolName
                    ) {
                        UIBaseToggle(
                            value: item.isOn,
                            label: item.title,
                            isDisabled: !item.isEnabled
                        ) { nextValue in
                            applyVisibilityToggle(item.id, value: nextValue)
                        }
                    }
                }
            }
        }
    }

    private func applyVisibilityToggle(_ id: UIP3Shell.ContextMenuItemID, value: Bool) {
        switch id {
        case .togglePictureControls:
            state.showPictureControlsInPanel = value
        case .toggleAudioMixer:
            state.showAudioMixerInPanel = value
        case .toggleDisplayPower:
            state.showDisplayPowerInPanel = value
        case .toggleTopologyRebuild:
            state.showTopologyRebuildInPanel = value
        default:
            break
        }
    }

    // MARK: - Section 2: KVM & Calibration (Batch-4 Gated 5-State KvmSessionMode with P3 Fallback)

    private func kvmAndCalibrationSection(
        items: [UIP3Shell.ContextMenuItemDescriptor],
        palette p: UIThemePaletteBridge
    ) -> some View {
        UIBaseGroup(title: "键鼠与校准") {
            VStack(spacing: p.spaceInline) {
                if adapter.isKvmPageEnabled {
                    let mode = adapter.kvmSessionMode()
                    let nonKvmItems = items.filter {
                        $0.id != .kvmToggleLock && $0.id != .kvmResume && $0.id != .kvmWaiting
                    }

                    switch mode {
                    case .noPeer:
                        if state.peerLink.pairedPeer != nil {
                            UIBaseActionButton(
                                title: "等待对端连接",
                                systemImage: "arrow.left.arrow.right",
                                variant: .standard,
                                isDisabled: true,
                                usesFloatingMaterial: true,
                                compact: true
                            ) {}
                            .frame(maxWidth: .infinity, alignment: .leading)
                        }
                    case .disabled:
                        UIBaseActionButton(
                            title: "开启跨屏",
                            systemImage: "arrow.left.arrow.right",
                            variant: .standard,
                            isDisabled: !state.softKvm.isAccessibilityTrusted,
                            usesFloatingMaterial: true,
                            compact: true
                        ) {
                            onDismiss()
                            adapter.resumeOrToggleKvmCrossing()
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    case .open:
                        UIBaseActionButton(
                            title: "锁定当前屏",
                            systemImage: "lock",
                            variant: .standard,
                            usesFloatingMaterial: true,
                            compact: true
                        ) {
                            handleAction(.kvmToggleLock)
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)

                        UIBaseActionButton(
                            title: "紧急收回跨屏",
                            systemImage: "escape",
                            variant: .outlined,
                            compact: true
                        ) {
                            onDismiss()
                            adapter.reclaimKvmFromUI()
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    case .lockedCurrentScreen:
                        UIBaseActionButton(
                            title: "解锁跨屏",
                            systemImage: "lock.open",
                            variant: .prominent,
                            compact: true
                        ) {
                            handleAction(.kvmToggleLock)
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)

                        UIBaseActionButton(
                            title: "紧急收回跨屏",
                            systemImage: "escape",
                            variant: .outlined,
                            compact: true
                        ) {
                            onDismiss()
                            adapter.reclaimKvmFromUI()
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    case .reclaimed:
                        UIBaseActionButton(
                            title: "恢复跨屏",
                            systemImage: "arrow.left.arrow.right",
                            variant: .prominent,
                            compact: true
                        ) {
                            onDismiss()
                            adapter.resumeOrToggleKvmCrossing()
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }

                    ForEach(nonKvmItems, id: \.id) { item in
                        UIBaseActionButton(
                            title: item.title,
                            systemImage: item.symbolName,
                            variant: .standard,
                            isDisabled: !item.isEnabled,
                            usesFloatingMaterial: true,
                            compact: true
                        ) {
                            handleAction(item.id)
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }
                } else {
                    ForEach(items, id: \.id) { item in
                        UIBaseActionButton(
                            title: item.title,
                            systemImage: item.symbolName,
                            variant: .standard,
                            isDisabled: !item.isEnabled,
                            usesFloatingMaterial: true,
                            compact: true
                        ) {
                            handleAction(item.id)
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }
                }
            }
        }
    }

    // MARK: - Section 3: Refresh, Control Center, Quit (E10)

    private func appActionsSection(
        items: [UIP3Shell.ContextMenuItemDescriptor],
        palette p: UIThemePaletteBridge
    ) -> some View {
        let quitItem = items.first(where: { $0.id == .quit })
        let nonQuitItems = items.filter { $0.id != .quit }

        return VStack(alignment: .leading, spacing: p.spaceInline) {
            HStack(spacing: p.spaceInline) {
                ForEach(nonQuitItems, id: \.id) { item in
                    UIBaseActionButton(
                        title: item.title,
                        systemImage: item.symbolName,
                        variant: .standard,
                        isDisabled: !item.isEnabled,
                        usesFloatingMaterial: true,
                        compact: true
                    ) {
                        handleAction(item.id)
                    }
                }
            }
            .frame(maxWidth: .infinity)

            if let quitItem {
                if let hint = quitItem.hint {
                    Text(hint)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                UIBaseActionButton(
                    title: quitItem.title,
                    systemImage: quitItem.symbolName,
                    variant: .destructive,
                    isDisabled: !quitItem.isEnabled,
                    compact: true,
                    accessibilityHintText: "退出 MiDisplay 并自动恢复软关闭屏幕"
                ) {
                    handleAction(.quit)
                }
                .frame(maxWidth: .infinity, alignment: .center)
            }
        }
    }

    private func handleAction(_ id: UIP3Shell.ContextMenuItemID) {
        switch id {
        case .kvmToggleLock:
            onDismiss()
            state.toggleKvmCursorLock()
        case .kvmResume:
            onDismiss()
            state.toggleKvmCrossing()
        case .calibrateDisplay:
            onDismiss()
            state.screenCalibration.startCalibrationFromLocal()
        case .openPeerSettings:
            onDismiss()
            _ = adapter.navigate(to: UITransition.Route(page: .peer), fromQuickPanel: true)
        case .refresh:
            onDismiss()
            _ = adapter.send(.refresh)
        case .openControlCenter:
            onDismiss()
            _ = adapter.openControlCenter(explicitRoute: nil, fromQuickPanel: true)
        case .quit:
            onDismiss()
            NSApp.terminate(nil)
        case .kvmWaiting, .togglePictureControls, .toggleAudioMixer, .toggleDisplayPower, .toggleTopologyRebuild:
            break
        }
    }
}
