import SwiftUI

// MARK: - 1. Control Center「音频路由」Page (.audio — M6: Audio-02..06 + Read-Only Level + D14 Slot)

struct UIP4AudioRoutingPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject private var coordinator: AudioMixerCoordinator

    @Environment(\.uiTheme) private var theme

    init(state: AppState, adapter: UITransitionAdapter) {
        self.state = state
        self.adapter = adapter
        self._coordinator = ObservedObject(wrappedValue: state.audioMixer)
    }

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // 1. Audio-02: 3-Way Router View Mode Picker (Command-Free, Independent of Shell-07 Theme)
            UIP4AudioViewModePicker(
                adapter: adapter,
                coordinator: coordinator,
                compact: false
            )

            // 2. Active Router Workspace (Audio-04 Tape / Audio-05 Matrix / Audio-06 Dial)
            UIBaseGroup(
                title: coordinator.routerViewMode.displayName,
                subtitle: coordinator.routerViewMode.tagline
            ) {
                switch coordinator.routerViewMode {
                case .tape:
                    UIP4AudioTapeView(
                        adapter: adapter,
                        coordinator: coordinator,
                        compact: false
                    )
                case .matrix:
                    UIP4AudioMatrixView(
                        adapter: adapter,
                        coordinator: coordinator,
                        compact: false
                    )
                case .dial:
                    UIP4AudioDialView(
                        windowId: "control-center",
                        adapter: adapter,
                        coordinator: coordinator,
                        compact: false
                    )
                }
            }

            // 3. Audio-03 Dedicated Mix Strip (Explicitly Separating Host Source Ratio vs Output Device Volume)
            UIP4AudioMixLevelsCard(
                adapter: adapter,
                coordinator: coordinator
            )

            // 4. Read-Only Effective Output Level Readout (Zero Write Commands)
            UIP4AudioEffectiveLevelReadout(coordinator: coordinator)

            // 5. Cross-Link to Input & Output (.io)
            UIBaseGroup(
                title: "输入、麦克风与偏好设置",
                subtitle: "管理混音器面板显隐（A01）、麦克风分发（A10/A11）与 AEC / 虚拟驱动 / 音量键接管"
            ) {
                UIBaseSettingsRow(
                    title: "前往「输入与输出」",
                    summary: "查看混音器摘要、麦克风输入与分发、自动回声消除及虚拟麦克风驱动检测",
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
        .onAppear {
            adapter.synchronize()
        }
    }
}

/// Dedicated Audio-03 summary strip on `.audio` clearly separating Host Source Ratios (A08),
/// Output Device Volumes (A09), and D14 forward-looking sync metadata slots.
private struct UIP4AudioMixLevelsCard: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let labels = adapter.audioOutputDisambiguatedLabels()

        UIBaseGroup(
            title: "音源比例与输出音量细调",
            subtitle: "明确区分「\(UIP4AudioSettings.AudioVolumeKind.hostSourceRatio.label)」与「\(UIP4AudioSettings.AudioVolumeKind.outputDeviceVolume.label)」；点按静音，水平拖动调音（禁用滚轮）"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if !coordinator.hosts.isEmpty {
                    VStack(alignment: .leading, spacing: 6) {
                        Text(UIP4AudioSettings.AudioVolumeKind.hostSourceRatio.label)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)

                        ForEach(coordinator.hosts, id: \.hostId) { host in
                            let os: ConnectedHostOS = host.isLocal
                                ? .mac
                                : (host.osLabel.lowercased().contains("mac") ? .mac : .win)
                            let hostSubtitle: String = {
                                if let hint = host.captureUnavailableHint, !hint.isEmpty {
                                    return hint
                                }
                                return "仅调整 \(host.shortName) 的音源混音比例，不影响其他主机"
                            }()
                            UIP4AudioVolumeTile(
                                volumeKind: .hostSourceRatio,
                                title: host.name,
                                subtitle: hostSubtitle,
                                accessibilityTitle: host.name,
                                volume: host.volume,
                                muted: host.muted,
                                style: .hostInline(os: os),
                                helpSuffix: host.captureUnavailableHint,
                                adapter: adapter,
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
                }

                if !coordinator.outputs.isEmpty {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    VStack(alignment: .leading, spacing: 6) {
                        Text(UIP4AudioSettings.AudioVolumeKind.outputDeviceVolume.label)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)

                        ForEach(coordinator.outputs, id: \.globalId) { output in
                            let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                            let isMuted = output.muted || output.isSuspendedByDisconnect
                            let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                            let displayLabel = labels[output.globalId] ?? output.displayName
                            let iconName = AudioRouterHelpers.iconName(for: output.kind)

                            VStack(alignment: .leading, spacing: 4) {
                                UIP4AudioVolumeTile(
                                    volumeKind: .outputDeviceVolume,
                                    title: displayLabel,
                                    subtitle: output.isOnline
                                        ? (live ? "正在输出音频" : "在线待机")
                                        : (output.isSuspendedByDisconnect ? "已断开挂起（防外放保护）" : "离线"),
                                    accessibilityTitle: displayLabel,
                                    volume: output.volume,
                                    muted: isMuted,
                                    style: .outputRow(iconName: iconName, isLive: live),
                                    isDisabled: isDisabled,
                                    adapter: adapter,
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

                                // D14 forward-looking output sync slot (renders zero UI when empty)
                                UIP4AudioD14SyncSlotBadge(slot: .empty)
                            }
                        }
                    }
                }
            }
        }
    }
}

// MARK: - 2. Control Center「输入与输出」Page (.io — M6: Audio-01 + Audio-07 + Audio-08)

struct UIP4AudioIOPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject private var coordinator: AudioMixerCoordinator

    @Environment(\.uiTheme) private var theme

    init(state: AppState, adapter: UITransitionAdapter) {
        self.state = state
        self.adapter = adapter
        self._coordinator = ObservedObject(wrappedValue: state.audioMixer)
    }

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // 1. Audio-01: Mixer Summary & Quick Panel Visibility Toggle (A01 <-> D05)
            UIP4AudioSummaryCard(
                state: state,
                adapter: adapter,
                coordinator: coordinator,
                compact: false,
                showPanelVisibilityToggle: true,
                showExpandToggle: false
            )

            // 2. Audio-07: Microphone Input & Dispatch (A10 / A11 / G03)
            UIP4AudioMicSection(
                adapter: adapter,
                coordinator: coordinator,
                compact: false
            )

            // 3. Audio-08: Audio Preferences & Diagnostics (A12 / A13 / A14)
            UIP4AudioPreferencesCard(
                state: state,
                adapter: adapter,
                coordinator: coordinator
            )

            // 4. Cross-Link to Audio Routing (.audio)
            UIBaseGroup(
                title: "多设备音频路由工作台",
                subtitle: "在场景磁带、触点矩阵与监听转盘间切换并编排跨主机音频流向"
            ) {
                UIBaseSettingsRow(
                    title: "前往「音频路由」",
                    summary: "当前视图：\(coordinator.routerViewMode.displayName) · 调整主机音源比例与输出连线",
                    systemImage: "waveform",
                    isNavigable: true,
                    onOpen: {
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .audio),
                            fromQuickPanel: false
                        )
                    }
                )
            }
        }
        .onAppear {
            adapter.synchronize()
        }
    }
}

// MARK: - 3. Quick Panel「音频」Tab (Compact Interactive Audio Workbench, Batch 6 Gated)

struct UIP4QuickAudioTabView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject private var coordinator: AudioMixerCoordinator
    var onDismiss: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme
    @State private var workbenchExpanded: Bool = true

    init(
        state: AppState,
        adapter: UITransitionAdapter,
        onDismiss: (() -> Void)? = nil
    ) {
        self.state = state
        self.adapter = adapter
        self._coordinator = ObservedObject(wrappedValue: state.audioMixer)
        self.onDismiss = onDismiss
    }

    var body: some View {
        let p = theme.palette
        let visibility = UIP4AudioSettings.AudioDeckVisibilityPolicy.resolve(
            showAudioMixerInPanel: state.showAudioMixerInPanel,
            monitorSupportsAudio: true,
            hasOnlineOutputs: coordinator.outputs.contains(where: \.isOnline)
        )

        VStack(alignment: .leading, spacing: p.spaceRow) {
            if visibility.quickTabState == .hiddenCardRecovery {
                // A01 = false: Audio Tab remains in 3-Tab navigation with explicit recovery card
                UIP4AudioHiddenRecoveryCard(
                    state: state,
                    adapter: adapter,
                    onDismissQuickPanel: onDismiss
                )
            } else {
                // 1. Audio-01 Compact Master Summary
                UIP4AudioSummaryCard(
                    state: state,
                    adapter: adapter,
                    coordinator: coordinator,
                    compact: true,
                    showPanelVisibilityToggle: false,
                    showExpandToggle: false
                )

                // 2. Audio-02 Compact View Switcher + Active Router View (Audio-04 / 05 / 06)
                UIBaseGroup(
                    title: "音频路由",
                    subtitle: coordinator.routerViewMode.displayName,
                    isCollapsible: true,
                    isExpanded: $workbenchExpanded
                ) {
                    VStack(alignment: .leading, spacing: p.spaceRow) {
                        UIP4AudioViewModePicker(
                            adapter: adapter,
                            coordinator: coordinator,
                            compact: true
                        )

                        switch coordinator.routerViewMode {
                        case .tape:
                            UIP4AudioTapeView(
                                adapter: adapter,
                                coordinator: coordinator,
                                compact: true
                            )
                        case .matrix:
                            UIP4AudioMatrixView(
                                adapter: adapter,
                                coordinator: coordinator,
                                compact: true
                            )
                        case .dial:
                            UIP4AudioDialView(
                                windowId: "quick-panel",
                                adapter: adapter,
                                coordinator: coordinator,
                                compact: true
                            )
                        }
                    }
                }

                // 3. Audio-07 Compact Microphone Input & Dispatch
                UIP4AudioMicSection(
                    adapter: adapter,
                    coordinator: coordinator,
                    compact: true
                )

                // 4. Quick Navigation Footer to Control Center .audio & .io
                HStack(spacing: p.spaceInline) {
                    UIBaseActionButton(
                        title: "音频路由",
                        systemImage: "waveform",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "在控制中心打开完整音频路由页面"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .audio),
                            fromQuickPanel: true
                        )
                    }

                    UIBaseActionButton(
                        title: "输入与输出",
                        systemImage: "speaker.wave.2",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "在控制中心打开输入与输出设置页面"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .io),
                            fromQuickPanel: true
                        )
                    }
                }
            }
        }
    }
}
