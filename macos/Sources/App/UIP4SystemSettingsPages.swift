import AppKit
import SwiftUI

// MARK: - 1. Control Center「启动与行为」Page (.startup — System-02, S02 / S03)

struct UIP4StartupSettingsPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var startupModel: UIP4AudioSettings.SystemStartupPrefsModel.State {
        UIP4AudioSettings.SystemStartupPrefsModel.fromLaunchAtLoginStatus(
            state.launchAtLoginStatus,
            showDockIcon: state.showDockIcon,
            errorMessage: state.launchAtLoginError
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .system02)
        let model = startupModel

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // S02: Launch at Login (Strictly Governed by System Readback)
            UIBaseGroup(
                title: "登录自启",
                subtitle: "由 macOS 登录项服务实时回读状态，避免展示与系统不一致的假开关"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    UIBaseSettingsRow(
                        title: "登录时自动启动 MiDisplay",
                        summary: "系统当前状态：\(model.statusLabel)",
                        systemImage: "power"
                    ) {
                        UIBaseToggle(
                            value: model.readbackEnabled,
                            label: "登录时自动启动 MiDisplay",
                            isPending: model.isReadbackPending,
                            isFailed: model.lastErrorMessage != nil
                        ) { next in
                            state.setLaunchAtLogin(next)
                        }
                    }

                    if model.requiresApproval {
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "需要在系统设置中批准登录项",
                            reason: "macOS 要求您在「系统设置 → 通用 → 登录项」中允许 MiDisplay 登录自启；批准后请点击重新检查以同步真实状态。",
                            primaryActionTitle: "打开登录项设置",
                            onPrimaryAction: {
                                state.openLoginItemsSettings()
                            },
                            secondaryActionTitle: "重新检查",
                            onSecondaryAction: {
                                state.refreshLaunchAtLoginStatus()
                            }
                        )
                    } else if let errorMsg = model.lastErrorMessage, !errorMsg.isEmpty {
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "登录项状态更新未完成",
                            reason: errorMsg,
                            primaryActionTitle: "打开登录项设置",
                            onPrimaryAction: {
                                state.openLoginItemsSettings()
                            },
                            secondaryActionTitle: "重新检查",
                            onSecondaryAction: {
                                state.refreshLaunchAtLoginStatus()
                            }
                        )
                    } else {
                        HStack(spacing: p.spaceInline) {
                            UIBaseActionButton(
                                title: "打开登录项设置",
                                systemImage: "gearshape",
                                variant: .outlined,
                                compact: true
                            ) {
                                state.openLoginItemsSettings()
                            }

                            UIBaseActionButton(
                                title: "重新检查",
                                systemImage: "arrow.clockwise",
                                variant: .standard,
                                compact: true
                            ) {
                                state.refreshLaunchAtLoginStatus()
                            }
                        }
                    }
                }
            }

            // S03: Dock Icon Visibility (Menu Bar Entry Always Accessible)
            UIBaseGroup(
                title: "应用入口与 Dock 显示",
                subtitle: "隐藏 Dock 图标后仍可随时通过屏幕顶部菜单栏图标打开快捷面板与控制中心"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    UIBaseSettingsRow(
                        title: "在 Dock 中显示应用图标",
                        summary: model.menuBarEntryHint,
                        systemImage: "dock.rectangle"
                    ) {
                        UIBaseToggle(
                            value: state.showDockIcon,
                            label: "在 Dock 中显示应用图标"
                        ) { next in
                            state.showDockIcon = next
                        }
                    }

                    if !state.showDockIcon {
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "已切换为菜单栏常驻模式",
                            reason: "关闭所有窗口后应用不会退出，点击顶部菜单栏 MiDisplay 图标即可重新唤出快捷面板或控制中心。"
                        )
                    }
                }
            }
        }
        .onAppear {
            state.refreshLaunchAtLoginStatus()
        }
    }
}

// MARK: - 2. Control Center「快捷键」Page (.keys — System-03, S04 / S06; No Windows-Only S05 Recorder)

struct UIP4KeysSettingsPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var onlineTargetRefs: [UIP4AudioSettings.SystemBrightnessKeyModel.OnlineDisplayRef] {
        var refs: [UIP4AudioSettings.SystemBrightnessKeyModel.OnlineDisplayRef] = []
        for smart in state.controllers where smart.online {
            refs.append(
                UIP4AudioSettings.SystemBrightnessKeyModel.OnlineDisplayRef(
                    id: smart.id.uuidString,
                    name: state.resolvedMonitorName(for: smart)
                )
            )
        }
        for ext in state.externalControllers where ext.online {
            refs.append(
                UIP4AudioSettings.SystemBrightnessKeyModel.OnlineDisplayRef(
                    id: ext.id.uuidString,
                    name: ext.displayName
                )
            )
        }
        return refs
    }

    private var currentTargetMode: UIP4AudioSettings.SystemBrightnessKeyModel.TargetMode {
        switch state.brightnessKeyTarget {
        case .cursor:
            return .cursor
        case .selected:
            return .selected
        case .monitor(let uuid):
            let cachedName = state.cachedDisplayName(forFixedTargetUUID: uuid)
                ?? "已保存显示器（\(uuid.uuidString.prefix(8))）"
            return .fixedDisplay(id: uuid.uuidString, cachedName: cachedName)
        }
    }

    private var resolvedTarget: UIP4AudioSettings.SystemBrightnessKeyModel.ResolvedTarget {
        UIP4AudioSettings.SystemBrightnessKeyModel.resolveTargetDisplay(
            mode: currentTargetMode,
            onlineDisplays: onlineTargetRefs
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .system03)
        let targetStatus = resolvedTarget
        let ruleSummary = UIP4AudioSettings.SystemBrightnessKeyModel.screenOffRuleSummary

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // S04: macOS F1 / F2 Brightness Key Takeover (No Windows-only S05 hotkey recorder)
            UIBaseGroup(
                title: "亮度快捷键接管（F1 / F2）",
                subtitle: "接管键盘亮度键以直接调节外接显示器；macOS 原生按键无需自定义组合热键录制"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    UIBaseSettingsRow(
                        title: "接管键盘亮度键（F1 / F2）",
                        summary: state.captureBrightnessKeys
                            ? (state.volumeTapActive ? "已启用并正在监听亮度按键" : "已启用，等待辅助功能权限生效")
                            : "关闭后键盘亮度键将交由 macOS 系统默认处理",
                        systemImage: "sun.max"
                    ) {
                        UIBaseToggle(
                            value: state.captureBrightnessKeys,
                            label: "接管键盘亮度键"
                        ) { next in
                            state.captureBrightnessKeys = next
                        }
                    }

                    if state.captureBrightnessKeys && !state.volumeTapActive {
                        UIBaseInlineNotice(
                            kind: .restricted,
                            title: "需要「辅助功能（设备控制和数据访问）」权限",
                            reason: state.accessibilityGranted
                                ? "系统显示已授权但事件拦截尚未生效，请前往「系统权限」检查或点击重新检测。"
                                : "接管键盘亮度键必须授予辅助功能权限；未授权前按键保持由系统原生响应。",
                            primaryActionTitle: "前往系统权限",
                            onPrimaryAction: {
                                _ = adapter.navigateToPermissionsFromSource(adapter.currentRoute)
                            },
                            secondaryActionTitle: "重新检测",
                            onSecondaryAction: {
                                state.refreshVolumeKeyCapture()
                            }
                        )
                    } else if state.captureBrightnessKeys && state.volumeTapActive {
                        UIBaseStatusReadout(
                            title: "辅助功能监听状态",
                            valueText: "已授权并生效",
                            status: .positive,
                            reason: targetStatus.statusHint,
                            prominentNumber: false
                        )
                    }
                }
            }

            // S04 Target Selection (Strictly Preserves Offline Fixed Display Configuration)
            UIBaseGroup(
                title: "亮度键控制目标",
                subtitle: "若已保存的固定显示器当前离线，系统将保留原配置等待重连，绝不静默改写为其他显示器"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    targetModeOptionList(palette: p)

                    if case .offlinePreserved(_, let displayName) = targetStatus {
                        UIBaseInlineNotice(
                            kind: .offline,
                            title: "固定目标「\(displayName)」当前离线",
                            reason: "已完整保留您的固定显示器配置，等待该显示器重新连接后恢复控制；如需更改目标，请手动点选上方其他选项。"
                        )
                    }
                }
            }

            // S06: Hold-to-Screen-Off Read-Only Rule Card
            UIBaseGroup(
                title: "长按亮度键软熄屏规则（只读）",
                subtitle: "内置防误触保护，与显示器物理背光及 HUD 倒计时联动"
            ) {
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    UIBaseSettingsRow(
                        title: "第 1 步：连续降亮最低停在 \(ruleSummary.clampMinimumWhileDimming)%",
                        summary: "连续按降亮键不会直接黑屏，避免在暗光环境下误操作熄屏。",
                        systemImage: "sun.min"
                    )

                    UIBaseSettingsRow(
                        title: "第 2 步：松手后再次长按 \(Int(ruleSummary.holdDurationSeconds)) 秒倒计时熄屏（\(ruleSummary.screenOffLevel)%）",
                        summary: "松开按键后再次按住降亮键，屏幕将浮现 3 秒倒计时 HUD，中途松手随时取消，计时结束进入软熄屏。",
                        systemImage: "moon"
                    )

                    UIBaseSettingsRow(
                        title: "第 3 步：任意亮度键立即唤醒至 \(ruleSummary.wakeLevel)%",
                        summary: "软熄屏期间按 F1 或 F2 任意亮度键均会先安全唤醒背光至 10%，且不写入异常亮度值。",
                        systemImage: "sunrise"
                    )
                }
            }

            // Direct Cross-Links to KVM Hotkey (K02) & Volume Key Takeover (A14)
            UIBaseGroup(
                title: "其他按键与快捷键设置",
                subtitle: "按功能域分区管理，可一键直达对应页面"
            ) {
                VStack(spacing: p.spaceInline) {
                    UIBaseSettingsRow(
                        title: "键鼠共享切换快捷键（K02）",
                        summary: "当前：\(state.softKvm.toggleHotkey.displayString) · 前往「键鼠共享」录制或还原默认快捷键",
                        systemImage: "cursorarrow.and.square.on.square.dashed",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(
                                to: UITransition.Route(page: .kvm),
                                fromQuickPanel: false
                            )
                        }
                    )

                    UIBaseSettingsRow(
                        title: "键盘音量键接管与 Option 兜底（A14）",
                        summary: state.captureVolumeKeys
                            ? "已开启音量键接管 · 按住 Option 键可随时调整系统音量"
                            : "当前未接管音量键 · 前往「输入与输出」开启与配置",
                        systemImage: "speaker.wave.2",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(
                                to: UITransition.Route(page: .io),
                                fromQuickPanel: false
                            )
                        }
                    )
                }
            }
        }
        .onAppear {
            state.refreshVolumeKeyCapture()
        }
    }

    private func targetModeOptionList(palette p: UIThemePaletteBridge) -> some View {
        let onlineSmart = state.controllers.filter(\.online)
        let onlineExternal = state.externalControllers.filter(\.online)
        let savedOfflineTarget: (uuid: UUID, name: String)? = {
            guard case .monitor(let uuid) = state.brightnessKeyTarget else { return nil }
            let isOnlineSmart = onlineSmart.contains { $0.id == uuid }
            let isOnlineExt = onlineExternal.contains { $0.id == uuid }
            guard !isOnlineSmart && !isOnlineExt else { return nil }
            let resolvedName = state.cachedDisplayName(forFixedTargetUUID: uuid)
                ?? "已保存显示器（\(uuid.uuidString.prefix(8))）"
            return (uuid, resolvedName)
        }()

        return VStack(spacing: p.spaceInline) {
            targetOptionButton(
                title: "跟随鼠标所在屏幕",
                subtitle: "自动调节当前鼠标指针所在的显示器",
                systemImage: "cursorarrow",
                isSelected: state.brightnessKeyTarget == .cursor,
                isOffline: false,
                palette: p
            ) {
                state.brightnessKeyTarget = .cursor
            }

            targetOptionButton(
                title: "跟随面板当前选中屏幕",
                subtitle: "始终调节快捷面板当前选中的显示器",
                systemImage: "rectangle.inset.filled",
                isSelected: state.brightnessKeyTarget == .selected,
                isOffline: false,
                palette: p
            ) {
                state.brightnessKeyTarget = .selected
            }

            ForEach(onlineSmart) { controller in
                let isSelected = (state.brightnessKeyTarget == .monitor(controller.id))
                targetOptionButton(
                    title: "固定：\(state.resolvedMonitorName(for: controller))",
                    subtitle: "智能显示器 · 在线",
                    systemImage: "display",
                    isSelected: isSelected,
                    isOffline: false,
                    palette: p
                ) {
                    state.brightnessKeyTarget = .monitor(controller.id)
                }
            }

            ForEach(onlineExternal) { ext in
                let isSelected = (state.brightnessKeyTarget == .monitor(ext.id))
                targetOptionButton(
                    title: "固定：\(ext.displayName)",
                    subtitle: "外接显示器 · 在线",
                    systemImage: "display",
                    isSelected: isSelected,
                    isOffline: false,
                    palette: p
                ) {
                    state.brightnessKeyTarget = .monitor(ext.id)
                }
            }

            if let offline = savedOfflineTarget {
                targetOptionButton(
                    title: "固定：\(offline.name)（离线，已保留配置）",
                    subtitle: "显示器重连后自动恢复，不会静默切换至其他屏幕",
                    systemImage: "wifi.slash",
                    isSelected: true,
                    isOffline: true,
                    palette: p
                ) {
                    // Already selected; clicking preserves the saved offline target
                }
            }
        }
    }

    private func targetOptionButton(
        title: String,
        subtitle: String,
        systemImage: String,
        isSelected: Bool,
        isOffline: Bool,
        palette p: UIThemePaletteBridge,
        action: @escaping () -> Void
    ) -> some View {
        let shape = RoundedRectangle(cornerRadius: max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard)), style: .continuous)

        return Button(action: action) {
            HStack(spacing: p.spaceRow) {
                Image(systemName: systemImage)
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(isSelected ? p.onSelected : (isOffline ? p.warningText : p.ink))
                    .frame(width: 20)

                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: isSelected ? .semibold : .medium))
                        .foregroundStyle(isSelected ? p.onSelected : p.ink)
                    Text(subtitle)
                        .font(p.captionFont)
                        .foregroundStyle(isSelected ? p.onSelected.opacity(0.82) : p.secondary)
                }

                Spacer(minLength: 4)

                if isSelected {
                    Image(systemName: "checkmark.circle.fill")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.onSelected)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 9)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background {
                shape.fill(isSelected ? p.selected : p.tile)
            }
            .overlay {
                shape.strokeBorder(
                    isSelected ? p.selected : p.effectiveContourColor,
                    lineWidth: p.effectiveContourWidth
                )
            }
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .accessibilityLabel("\(title)，\(subtitle)")
        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
    }
}

// MARK: - 3. Control Center「系统权限」Page (.permissions — System-01, S01)

struct UIP4PermissionsSettingsPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme
    @State private var lastRecheckAt: Date? = nil

    private var guideState: UIP4AudioSettings.SystemPermissionsModel.GuideState {
        let snapshot = state.permissionSnapshot
        let accStatus: UIP4AudioSettings.SystemPermissionsModel.PermissionStatus = snapshot.accessibility
            ? .granted
            : .notRequested
        let lanStatus: UIP4AudioSettings.SystemPermissionsModel.PermissionStatus = {
            switch snapshot.localNetwork {
            case .granted: return .granted
            case .blocked: return .restricted
            case .checking: return .pendingRecheck
            }
        }()
        let bleStatus: UIP4AudioSettings.SystemPermissionsModel.PermissionStatus = {
            switch snapshot.bluetooth {
            case .allowed: return .granted
            case .denied, .restricted: return .restricted
            case .notDetermined: return .notRequested
            }
        }()
        return UIP4AudioSettings.SystemPermissionsModel.GuideState.make(
            accessibility: accStatus,
            localNetwork: lanStatus,
            bluetooth: bleStatus,
            returnRoute: adapter.navState.sourceReturnRoute
        )
    }

    private var canReturnToSource: Bool {
        adapter.navState.sourceReturnRoute != nil || adapter.navState.openedFromQuickPanel
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .system01)
        let guide = guideState

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Summary Readout Strip
            HStack(spacing: p.spaceRow) {
                UIBaseStatusReadout(
                    title: "权限就绪概览",
                    valueText: guide.allGranted ? "全部就绪" : "待处理 \(guide.pendingCount) 项",
                    status: guide.allGranted ? .positive : .stale,
                    reason: "仅按需前往系统设置授权，不会在冷启动时连续弹窗",
                    prominentNumber: false
                )

                UIBaseStatusReadout(
                    title: "按键事件拦截",
                    valueText: state.volumeTapActive ? "运行中" : "未启动",
                    status: state.volumeTapActive ? .positive : .normal,
                    reason: state.wantsMediaKeyTap ? "已开启亮度或音量键接管" : "尚未启用键盘快捷键接管",
                    prominentNumber: false
                )
            }

            // 3 Core macOS Permissions List
            UIBaseGroup(
                title: "macOS 核心系统权限",
                subtitle: "点击「重新检测」仅被动刷新状态，绝不重弹系统授权弹窗"
            ) {
                HStack(spacing: p.spaceInline) {
                    if canReturnToSource {
                        UIBaseActionButton(
                            title: "返回来源页面",
                            systemImage: "arrow.uturn.backward",
                            variant: .outlined,
                            compact: true
                        ) {
                            adapter.returnToSource()
                        }
                    }

                    UIBaseActionButton(
                        title: "重新检测全部",
                        systemImage: "arrow.clockwise",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "仅被动读取当前权限状态，不触发系统授权弹窗"
                    ) {
                        passiveRecheckPermissions()
                    }
                }
            } content: {
                VStack(spacing: p.spaceInline) {
                    ForEach(guide.items) { item in
                        permissionRow(item: item, palette: p)
                    }

                    if let lastRecheckAt {
                        Text("最近一次被动检测：\(Self.timeFormatter.string(from: lastRecheckAt))（未触发系统弹窗）")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(.top, 2)
                    }
                }
            }

            // Standalone Onboarding Window Entry
            UIBaseGroup(
                title: "独立权限引导窗口",
                subtitle: "可在独立向导窗口中逐步查看并完成权限配置"
            ) {
                UIBaseSettingsRow(
                    title: "打开系统权限引导",
                    summary: "显示完整三项权限说明与快捷跳转，可随时稍后设置",
                    systemImage: "checkmark.shield"
                ) {
                    UIBaseActionButton(
                        title: "打开引导窗口",
                        systemImage: "arrow.up.forward.square",
                        variant: .outlined,
                        compact: true
                    ) {
                        state.setOnboardingVisible(true)
                        OnboardingPanelController.shared.show(state: state) {
                            _ = adapter.navigate(
                                to: UITransition.Route(page: .permissions),
                                fromQuickPanel: false
                            )
                        }
                    }
                }
            }
        }
        .onAppear {
            // Passive snapshot read only: NEVER triggers first-time local network prompt;
            // once previously probed, re-reads live status without prompting.
            state.refreshSystemPermissions(
                reprobeLocalNetwork: state.permissionManager.hasStartedLocalNetworkProbe
            )
        }
    }

    private func permissionRow(
        item: UIP4AudioSettings.SystemPermissionsModel.Item,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let iconName: String = {
            switch item.kind {
            case .accessibility: return "command"
            case .localNetwork: return "network"
            case .bluetooth: return "dot.radiowaves.left.and.right"
            }
        }()

        let badgeFg: Color = {
            switch item.status {
            case .granted: return p.positiveText
            case .restricted: return p.errorText
            case .pendingRecheck: return p.warningText
            case .notRequested: return p.secondary
            }
        }()

        let badgeBg: Color = {
            switch item.status {
            case .granted: return p.positiveWash
            case .restricted: return p.errorWash
            case .pendingRecheck: return p.warningWash
            case .notRequested: return p.surface
            }
        }()

        return UIBaseSettingsRow(
            title: item.title,
            summary: item.subtitle,
            systemImage: iconName
        ) {
            HStack(spacing: 6) {
                Text(item.status.statusLabel)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                    .foregroundStyle(badgeFg)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 3)
                    .background {
                        Capsule().fill(badgeBg)
                    }

                if !item.status.isGranted {
                    UIBaseActionButton(
                        title: "前往授权",
                        systemImage: "arrow.up.right.square",
                        variant: .outlined,
                        compact: true
                    ) {
                        openSystemSettings(for: item.kind)
                    }
                }

                UIBaseActionButton(
                    title: "重新检测",
                    systemImage: "arrow.clockwise",
                    variant: .standard,
                    compact: true,
                    accessibilityHintText: "仅刷新 \(item.title) 状态，不重弹系统弹窗"
                ) {
                    passiveRecheckPermissions()
                }
            }
        }
    }

    private func openSystemSettings(for kind: UIP4AudioSettings.SystemPermissionsModel.PermissionKind) {
        switch kind {
        case .accessibility:
            state.openAccessibilitySettings()
        case .localNetwork:
            // Explicitly trigger local network registration probe so the app appears in
            // System Settings -> Local Network, then open Settings.
            state.refreshSystemPermissions(reprobeLocalNetwork: true)
            state.openLocalNetworkSettings()
        case .bluetooth:
            state.openBluetoothSettings()
        }
    }

    /// Passive recheck: strictly reads current permission state without prompting first-time dialogs;
    /// if local network was previously probed by user action, safely re-verifies live status.
    private func passiveRecheckPermissions() {
        state.refreshSystemPermissions(
            reprobeLocalNetwork: state.permissionManager.hasStartedLocalNetworkProbe
        )
        state.refreshVolumeKeyCapture()
        lastRecheckAt = Date()
    }

    private static let timeFormatter: DateFormatter = {
        let df = DateFormatter()
        df.dateFormat = "HH:mm:ss"
        return df
    }()
}

// MARK: - 4. Control Center「软件更新」Page (.updates — System-04, S08 / S09 / S10)

struct UIP4UpdatesSettingsPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var presentationPhase: UIP4AudioSettings.SystemUpdatePresentation.Phase {
        switch state.updateState {
        case .idle:
            return .idle
        case .checking:
            return .checking
        case .upToDate(let current):
            return .upToDate(currentVersion: current)
        case .available(let version, _, _, _, let releasePageURL):
            return .available(version: version, releasePageURL: releasePageURL)
        case .downloading(let version, let progress):
            return .downloading(version: version, progress: progress)
        case .verifying(let version):
            return .verifying(version: version)
        case .awaitingSignatureConfirm(let version, let reason):
            return .awaitingSignatureConfirm(version: version, warningReason: reason)
        case .installing(let version):
            return .installing(version: version)
        case .failed(let message, let fallbackURL):
            return .failed(
                message: message,
                manualDownloadURL: fallbackURL ?? UpdateChecker.fallbackReleasePageURL
            )
        }
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .system04)
        let phase = presentationPhase
        let caps = UIP4AudioSettings.SystemUpdatePresentation.capabilities(for: phase)

        VStack(alignment: .leading, spacing: p.spaceSection) {
            UIBaseGroup(
                title: "软件版本与原地覆盖升级",
                subtitle: "免卸载直接覆盖安装 · 自动执行 SHA-256 完整性校验、严格代码签名检查与退出前恢复软关闭屏幕"
            ) {
                UIBaseActionButton(
                    title: state.isCheckingForUpdates ? "检查中…" : "检查更新",
                    systemImage: "arrow.clockwise",
                    variant: .standard,
                    isBusy: state.isCheckingForUpdates,
                    isDisabled: !caps.canCheck || state.isUpdateBusy,
                    compact: true
                ) {
                    state.checkForUpdates()
                }
            } content: {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "当前安装版本",
                            valueText: "v\(state.currentAppVersion)",
                            status: .normal,
                            reason: "macOS 通用二进制（Apple Silicon + Intel）",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "更新状态",
                            valueText: caps.statusLabel,
                            status: statusKind(for: phase),
                            reason: statusHint(for: phase),
                            prominentNumber: false
                        )
                    }

                    updatePhaseDetail(phase: phase, caps: caps, palette: p)
                }
            }

            // S09 / S10 Security & Rollback Guarantees (Read-Only)
            UIBaseGroup(
                title: "安全覆盖升级保障",
                subtitle: "由本地更新校验器与脱离进程脚本保证权限连贯性与异常回滚"
            ) {
                VStack(spacing: p.spaceInline) {
                    UIBaseSettingsRow(
                        title: "SHA-256 与代码签名双重校验（S09）",
                        summary: "下载完成仅表示传输结束，进入安装前必经 SHA-256 哈希核验与 codesign --verify --deep --strict 严格签名校验。",
                        systemImage: "checkmark.seal"
                    )

                    UIBaseSettingsRow(
                        title: "签名退化保护确认（S10）",
                        summary: "若检测到新版从稳定证书退化为临时签名（ad-hoc）或更换证书，系统将弹出原生确认框提示辅助功能权限影响。",
                        systemImage: "exclamationmark.shield"
                    )

                    UIBaseSettingsRow(
                        title: "优雅退出、屏幕恢复与失败自动回滚",
                        summary: "覆盖安装前优雅退出应用以恢复全部软关闭屏幕；同卷原子替换失败时自动回滚至原版本。",
                        systemImage: "arrow.uturn.backward.circle"
                    )
                }
            }
        }
    }

    @ViewBuilder
    private func updatePhaseDetail(
        phase: UIP4AudioSettings.SystemUpdatePresentation.Phase,
        caps: UIP4AudioSettings.SystemUpdatePresentation.Capabilities,
        palette p: UIThemePaletteBridge
    ) -> some View {
        switch phase {
        case .idle:
            UIBaseInlineNotice(
                kind: .empty,
                title: "尚未检查更新",
                reason: "点击右上角「检查更新」从 GitHub Releases 查询最新正式版本。",
                primaryActionTitle: "立即检查更新",
                onPrimaryAction: {
                    state.checkForUpdates()
                }
            )

        case .checking:
            UIBaseProgressIndicator(
                title: "正在检查更新",
                phase: .indeterminate,
                detail: "正在查询最新 macOS 通用发行版信息…"
            )

        case .upToDate(let current):
            UIBaseInlineNotice(
                kind: .empty,
                title: "已是最新版本（v\(current)）",
                reason: "当前运行版本已是最新正式版，无需更新。"
            )

        case .available(let version, let releasePageURL):
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "发现新版本 v\(version)",
                    reason: "无需先卸载旧版，点击一键更新即可下载、校验完整性与代码签名并安全覆盖重启。",
                    primaryActionTitle: "一键下载并安装 v\(version)",
                    onPrimaryAction: {
                        state.installAvailableUpdate()
                    },
                    secondaryActionTitle: "查看更新日志",
                    onSecondaryAction: {
                        NSWorkspace.shared.open(releasePageURL)
                    }
                )
            }

        case .downloading(let version, let progress):
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // Strictly flat Base-11 progress bar
                UIBaseProgressIndicator(
                    title: "正在下载 v\(version)",
                    phase: .determinate(progress),
                    detail: "下载完成后将自动进入完整性与代码签名校验阶段"
                )

                if caps.showsCancelButton {
                    HStack {
                        Spacer()
                        UIBaseActionButton(
                            title: "取消下载",
                            systemImage: "xmark.circle",
                            variant: .outlined,
                            compact: true
                        ) {
                            state.cancelUpdateDownload()
                        }
                    }
                }
            }

        case .verifying(let version):
            // 100% downloaded != verified; cancel button strictly hidden!
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseProgressIndicator(
                    title: "正在校验 v\(version) 完整性与代码签名…",
                    phase: .verifying,
                    detail: "正在核对 SHA-256 与 codesign 严格签名，请勿关闭应用（此阶段不可取消）"
                )
            }

        case .awaitingSignatureConfirm(let version, let warningReason):
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "等待确认 v\(version) 签名变更",
                reason: warningReason
            )

        case .installing(let version):
            // Strictly uncancellable; cancel button hidden!
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseProgressIndicator(
                    title: "正在准备安全覆盖升级 v\(version) 并自动重启…",
                    phase: .indeterminate,
                    detail: "即将优雅退出（自动恢复软关闭屏幕）并原子替换应用，请稍候（此阶段不可取消）"
                )
            }

        case .failed(let message, let manualDownloadURL):
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "更新检查或安装失败",
                reason: message,
                primaryActionTitle: "重试检查",
                onPrimaryAction: {
                    state.checkForUpdates()
                },
                secondaryActionTitle: "手动下载安装包",
                onSecondaryAction: {
                    NSWorkspace.shared.open(manualDownloadURL)
                }
            )
        }
    }

    private func statusKind(for phase: UIP4AudioSettings.SystemUpdatePresentation.Phase) -> UIBaseStatusReadout.Status {
        switch phase {
        case .upToDate, .installing: return .positive
        case .failed, .awaitingSignatureConfirm: return .error
        case .available, .verifying: return .stale
        case .idle, .checking, .downloading: return .normal
        }
    }

    private func statusHint(for phase: UIP4AudioSettings.SystemUpdatePresentation.Phase) -> String {
        switch phase {
        case .idle: return "支持一键检查与免卸载覆盖升级"
        case .checking: return "正在连接 GitHub Releases"
        case .upToDate: return "无需更新"
        case .available: return "建议安装最新版本"
        case .downloading: return "仅在下载阶段允许取消"
        case .verifying: return "下载完成 ≠ 校验通过"
        case .awaitingSignatureConfirm: return "请在原生确认弹窗中选择是否继续"
        case .installing: return "不可取消 · 退出前自动恢复软关闭屏幕"
        case .failed: return "可重试或前往 GitHub 手动下载 .pkg / .zip"
        }
    }
}

// MARK: - 5. Control Center「诊断与日志」Page (.logs — System-05, S11 strictly separated from D27)

struct UIP4LogsDiagnosticsPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme
    @State private var diagnosticsState = UIP4AudioSettings.SystemDiagnosticsModel.State()

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .system05)

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Section 1: S11 Diagnostic Log Management (Export / Open Dir / Verbose Toggle / Two-Step Clear)
            UIBaseGroup(
                title: "诊断与日志管理（S11）",
                subtitle: "自动轮转并脱敏敏感信息 · 独立于显示器兼容报告（D27）"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "当前日志占用空间",
                            valueText: state.logSizeDescription,
                            status: .normal,
                            reason: "上限 \(AppLogger.formattedByteSize(AppLogger.defaultMaxTotalSizeBytes))（自动轮转）",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "日志级别",
                            valueText: state.debugLoggingEnabled ? "详细调试" : "标准记录",
                            status: state.debugLoggingEnabled ? .stale : .positive,
                            reason: state.debugLoggingEnabled ? "排查问题后建议关闭以减少磁盘写入" : "仅记录关键事件与异常",
                            prominentNumber: false
                        )
                    }

                    UIBaseSettingsRow(
                        title: "详细调试日志记录",
                        summary: "开启后将记录更多显示器通道、音频路由与协同握手细节用于排障",
                        systemImage: "doc.text.magnifyingglass"
                    ) {
                        UIBaseToggle(
                            value: state.debugLoggingEnabled,
                            label: "详细调试日志记录"
                        ) { next in
                            state.debugLoggingEnabled = next
                            diagnosticsState.setVerboseLogging(next)
                        }
                    }

                    switch diagnosticsState.exportResult {
                    case .idle:
                        if let notice = state.diagnosticLogNotice, !notice.isEmpty {
                            UIBaseInlineNotice(
                                kind: state.diagnosticLogNoticeIsError ? .recoverable : .empty,
                                title: state.diagnosticLogNoticeIsError ? "日志操作提示" : "日志操作完成",
                                reason: notice
                            )
                        }
                    case .cancelled:
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: diagnosticsState.exportResult.statusLabel,
                            reason: "您已取消本次诊断日志保存，未写入任何文件。",
                            onDismiss: {
                                diagnosticsState.recordExportResult(.idle)
                            }
                        )
                    case .exported:
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "诊断日志导出成功",
                            reason: diagnosticsState.exportResult.statusLabel,
                            onDismiss: {
                                diagnosticsState.recordExportResult(.idle)
                            }
                        )
                    case .failed:
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "诊断日志导出失败",
                            reason: diagnosticsState.exportResult.statusLabel,
                            onDismiss: {
                                diagnosticsState.recordExportResult(.idle)
                            }
                        )
                    }

                    if diagnosticsState.clearState == .confirmedCleared {
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "已清空全部本地日志文件",
                            reason: "历史日志已安全清理，新日志将从空白文件继续记录。",
                            onDismiss: {
                                diagnosticsState.acknowledgeCleared()
                            }
                        )
                    }

                    // Action Bar
                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "打开日志目录",
                            systemImage: "folder",
                            variant: .outlined,
                            compact: true
                        ) {
                            state.openLogsInFinder()
                        }

                        UIBaseActionButton(
                            title: "导出脱敏诊断日志",
                            systemImage: "square.and.arrow.up",
                            variant: .prominent,
                            compact: true,
                            accessibilityHintText: "打开系统保存面板导出脱敏后的完整运行诊断日志"
                        ) {
                            let result = state.exportDiagnosticLogWithResult()
                            diagnosticsState.recordExportResult(result)
                        }

                        Spacer(minLength: 4)

                        UIBaseActionButton(
                            title: "清空日志…",
                            systemImage: "trash",
                            variant: .destructive,
                            isDisabled: diagnosticsState.clearState == .awaitingConfirmation,
                            compact: true
                        ) {
                            diagnosticsState.requestClear()
                        }
                    }

                    // Mandatory Two-Step Clear Confirmation (Cancelling NEVER clears logs)
                    if diagnosticsState.clearState == .awaitingConfirmation {
                        UIBaseInlineNotice(
                            kind: .restricted,
                            title: "确认清空全部本地诊断日志？",
                            reason: "此操作将永久删除当前 \(state.logSizeDescription) 的全部运行日志文件且不可撤销；如需保留排障记录，请先取消并导出日志。",
                            primaryActionTitle: "确认清空日志",
                            onPrimaryAction: {
                                if diagnosticsState.confirmClear() {
                                    diagnosticsState.recordExportResult(.idle)
                                    state.clearLogs()
                                }
                            },
                            secondaryActionTitle: "取消",
                            onSecondaryAction: {
                                diagnosticsState.cancelClear()
                            }
                        )
                    }
                }
            }

            // Section 2: D27 Compatibility Report (Strictly Separated from S11 Diagnostic Logs)
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIP4CompatReportCard(state: state)

                UIBaseGroup(
                    title: "显示器硬件诊断入口",
                    subtitle: "查看单台外接显示器的 EDID、DDC/CI 探测结果与调光能力分级"
                ) {
                    UIBaseSettingsRow(
                        title: "前往「显示器控制」查看硬件诊断",
                        summary: "在显示器详情中管理自定义输入端口、通道能力探测与兼容报告",
                        systemImage: "display",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(
                                to: UITransition.Route(page: .display),
                                fromQuickPanel: false
                            )
                        }
                    )
                }
            }
        }
        .onAppear {
            state.refreshLogSize()
            diagnosticsState.setVerboseLogging(state.debugLoggingEnabled)
        }
        .onDisappear {
            diagnosticsState.cancelClear()
        }
    }
}
