import Foundation

// Pure-Core P3 shell state machines (Shell-01..07, Display-01/02, Base-06, E01..E10).
// Value-oriented Foundation types only; safe to compile and verify via ./test.sh.
enum UIP3Shell {
    // MARK: - Quick Panel Tabs (Shell-03)

    enum QuickTab: String, CaseIterable, Equatable {
        case screen
        case synergy
        case audio

        var title: String {
            switch self {
            case .screen: return "屏幕"
            case .synergy: return "协同"
            case .audio: return "音频"
            }
        }

        var symbolName: String {
            switch self {
            case .screen: return "display"
            case .synergy: return "arrow.left.arrow.right"
            case .audio: return "waveform"
            }
        }
    }

    // MARK: - Status Item Icon Priority (Shell-01 / E03)

    enum StatusIconKind: Equatable {
        case transferActive(progress: Double)
        case transferPaused(progress: Double)
        case kvmActive(arrowVisible: Bool)
        case displaysOnline
        case displaysPartial
        case displaysOffline
        case unconfigured
        case adbMissing
    }

    static func resolveStatusIcon(
        transferProgress: Double?,
        transferPaused: Bool,
        kvmCrossingActive: Bool,
        kvmArrowVisible: Bool,
        onlineCount: Int,
        totalCount: Int,
        hasConfiguredDisplays: Bool,
        adbMissing: Bool
    ) -> StatusIconKind {
        if let progress = transferProgress {
            let clamped = progress.isFinite ? min(max(progress, 0.0), 1.0) : 0.0
            return transferPaused
                ? .transferPaused(progress: clamped)
                : .transferActive(progress: clamped)
        }
        if kvmCrossingActive {
            return .kvmActive(arrowVisible: kvmArrowVisible)
        }
        if !hasConfiguredDisplays || totalCount <= 0 {
            return .unconfigured
        }
        if adbMissing && onlineCount <= 0 {
            return .adbMissing
        }
        if onlineCount >= totalCount {
            return .displaysOnline
        }
        if onlineCount > 0 {
            return .displaysPartial
        }
        return .displaysOffline
    }

    // MARK: - Quick Panel Session & Empty Guidance (Shell-02 / Shell-03 / E01 / E05 / E06 / E09)

    enum OfflineReason: Equatable {
        case softOff
        case brightnessZero
        case remoteOccupied
        case unknown
    }

    enum EmptyDisplayGuidance: Equatable {
        case hasExternal
        case builtinOnly
        case allOffline(reason: OfflineReason)
        case unconfigured

        static func resolve(
            hasConfiguredDisplays: Bool,
            hasOnlineExternal: Bool,
            hasOnlineBuiltin: Bool,
            offlineReason: OfflineReason = .unknown
        ) -> EmptyDisplayGuidance {
            if hasOnlineExternal { return .hasExternal }
            if hasOnlineBuiltin { return .builtinOnly }
            if hasConfiguredDisplays { return .allOffline(reason: offlineReason) }
            return .unconfigured
        }
    }

    struct QuickPanelSession: Equatable {
        private(set) var isOpen: Bool = false
        private(set) var activeTab: QuickTab = .screen
        private(set) var hasOpenedOnce: Bool = false
        private(set) var rememberedTab: QuickTab = .screen
        private(set) var refreshCount: Int = 0
        private(set) var pendingCommands: Int = 0

        @discardableResult
        mutating func open(explicitTab: QuickTab? = nil) -> Bool {
            guard !isOpen else { return false }
            isOpen = true
            if let explicitTab {
                activeTab = explicitTab
            } else if !hasOpenedOnce {
                activeTab = .screen
                rememberedTab = .screen
            } else {
                activeTab = rememberedTab
            }
            hasOpenedOnce = true
            return true
        }

        mutating func selectTab(_ tab: QuickTab) {
            activeTab = tab
            rememberedTab = tab
        }

        mutating func dismiss() {
            isOpen = false
        }

        @discardableResult
        mutating func requestRefresh() -> Bool {
            guard isOpen, pendingCommands == 0 else { return false }
            pendingCommands += 1
            refreshCount += 1
            return true
        }

        mutating func finishRefresh() {
            if pendingCommands > 0 {
                pendingCommands -= 1
            }
        }
    }

    // MARK: - Module Visibility Prefs & Context Menu (Shell-04 / Shell-07 / E07 / E10)

    struct ModuleVisibilityPrefs: Equatable {
        var pictureControls: Bool
        var audioMixer: Bool
        var displayPower: Bool
        var topologyRebuild: Bool

        init(
            pictureControls: Bool = true,
            audioMixer: Bool = true,
            displayPower: Bool = true,
            topologyRebuild: Bool = true
        ) {
            self.pictureControls = pictureControls
            self.audioMixer = audioMixer
            self.displayPower = displayPower
            self.topologyRebuild = topologyRebuild
        }
    }

    enum ContextMenuSectionID: String, Equatable {
        case moduleVisibility
        case kvmAndCalibration
        case appActions
    }

    enum ContextMenuItemID: String, Equatable {
        case togglePictureControls
        case toggleAudioMixer
        case toggleDisplayPower
        case toggleTopologyRebuild
        case kvmToggleLock
        case kvmResume
        case kvmWaiting
        case calibrateDisplay
        case openPeerSettings
        case refresh
        case openControlCenter
        case quit
    }

    struct ContextMenuItemDescriptor: Equatable {
        let id: ContextMenuItemID
        let title: String
        let symbolName: String
        let isToggle: Bool
        let isOn: Bool
        let isEnabled: Bool
        let hint: String?
    }

    struct ContextMenuSectionDescriptor: Equatable {
        let id: ContextMenuSectionID
        let items: [ContextMenuItemDescriptor]
    }

    /// Builds context menu descriptors in exact spec order:
    /// (1) Module visibility toggles -> (2) KVM & Calibration -> (3) Refresh, Control Center, Quit.
    static func buildContextMenuSections(
        prefs: ModuleVisibilityPrefs,
        hasSmartDisplay: Bool,
        hasSoftOffDisplay: Bool,
        supportsTopologyRebuild: Bool,
        hasPairedPeer: Bool,
        peerConnected: Bool,
        kvmCrossingActive: Bool,
        kvmCursorLockedOnPeer: Bool,
        canCalibrate: Bool
    ) -> [ContextMenuSectionDescriptor] {
        var visibilityItems: [ContextMenuItemDescriptor] = []
        if hasSmartDisplay {
            visibilityItems.append(
                ContextMenuItemDescriptor(
                    id: .togglePictureControls,
                    title: "画面与控光",
                    symbolName: "slider.horizontal.3",
                    isToggle: true,
                    isOn: prefs.pictureControls,
                    isEnabled: true,
                    hint: nil
                )
            )
        }
        visibilityItems.append(
            ContextMenuItemDescriptor(
                id: .toggleAudioMixer,
                title: "音频路由",
                symbolName: "waveform",
                isToggle: true,
                isOn: prefs.audioMixer,
                isEnabled: true,
                hint: nil
            )
        )
        visibilityItems.append(
            ContextMenuItemDescriptor(
                id: .toggleDisplayPower,
                title: "屏幕开关",
                symbolName: "rectangle.on.rectangle",
                isToggle: true,
                isOn: prefs.displayPower,
                isEnabled: true,
                hint: hasSoftOffDisplay ? "有屏幕由本应用关闭" : nil
            )
        )
        visibilityItems.append(
            ContextMenuItemDescriptor(
                id: .toggleTopologyRebuild,
                title: "显示拓扑",
                symbolName: "square.3.layers.3d",
                isToggle: true,
                isOn: supportsTopologyRebuild && prefs.topologyRebuild,
                isEnabled: supportsTopologyRebuild,
                hint: supportsTopologyRebuild ? nil : "需 ≥ 2 台显示器"
            )
        )

        var kvmItems: [ContextMenuItemDescriptor] = []
        if hasPairedPeer {
            if kvmCrossingActive {
                kvmItems.append(
                    ContextMenuItemDescriptor(
                        id: .kvmToggleLock,
                        title: kvmCursorLockedOnPeer ? "解锁跨屏" : "锁定当前屏",
                        symbolName: kvmCursorLockedOnPeer ? "lock.open" : "lock",
                        isToggle: false,
                        isOn: false,
                        isEnabled: true,
                        hint: nil
                    )
                )
            } else if peerConnected {
                kvmItems.append(
                    ContextMenuItemDescriptor(
                        id: .kvmResume,
                        title: "恢复跨屏",
                        symbolName: "arrow.left.arrow.right",
                        isToggle: false,
                        isOn: false,
                        isEnabled: true,
                        hint: nil
                    )
                )
            } else {
                kvmItems.append(
                    ContextMenuItemDescriptor(
                        id: .kvmWaiting,
                        title: "等待连接",
                        symbolName: "arrow.left.arrow.right",
                        isToggle: false,
                        isOn: false,
                        isEnabled: false,
                        hint: nil
                    )
                )
            }
        }
        kvmItems.append(
            ContextMenuItemDescriptor(
                id: .calibrateDisplay,
                title: "实屏标尺校准",
                symbolName: "ruler",
                isToggle: false,
                isOn: false,
                isEnabled: canCalibrate,
                hint: nil
            )
        )
        kvmItems.append(
            ContextMenuItemDescriptor(
                id: .openPeerSettings,
                title: "多机协同设置…",
                symbolName: "rectangle.connected.to.line.below",
                isToggle: false,
                isOn: false,
                isEnabled: true,
                hint: nil
            )
        )

        let appItems: [ContextMenuItemDescriptor] = [
            ContextMenuItemDescriptor(
                id: .refresh,
                title: "刷新",
                symbolName: "arrow.clockwise",
                isToggle: false,
                isOn: false,
                isEnabled: true,
                hint: nil
            ),
            ContextMenuItemDescriptor(
                id: .openControlCenter,
                title: "控制中心…",
                symbolName: "gearshape",
                isToggle: false,
                isOn: false,
                isEnabled: true,
                hint: nil
            ),
            ContextMenuItemDescriptor(
                id: .quit,
                title: "退出 MiDisplay",
                symbolName: "power",
                isToggle: false,
                isOn: false,
                isEnabled: true,
                hint: hasSoftOffDisplay ? "退出时将自动恢复软关闭屏幕" : nil
            )
        ]

        return [
            ContextMenuSectionDescriptor(id: .moduleVisibility, items: visibilityItems),
            ContextMenuSectionDescriptor(id: .kvmAndCalibration, items: kvmItems),
            ContextMenuSectionDescriptor(id: .appActions, items: appItems)
        ]
    }

    // MARK: - Control Center Navigation (Shell-05 / E08)

    struct ControlCenterNavState: Equatable {
        enum NavGroup: String, CaseIterable, Equatable {
            case overview
            case displays
            case synergy
            case audio
            case appearance
            case general
            case about

            var title: String {
                switch self {
                case .overview: return "桌面概览"
                case .displays: return "屏幕管理"
                case .synergy: return "多机协同"
                case .audio: return "音频协同"
                case .appearance: return "外观与主题"
                case .general: return "通用设置"
                case .about: return "关于"
                }
            }
        }

        struct NavTargetMeta: Equatable {
            let page: UITransition.Page
            let title: String
            let group: NavGroup
            let symbolName: String
            let isMigratedInP3: Bool
        }

        static let catalog: [NavTargetMeta] = [
            NavTargetMeta(page: .home, title: "桌面概览", group: .overview, symbolName: "rectangle.3.group", isMigratedInP3: true),
            NavTargetMeta(page: .display, title: "显示器控制", group: .displays, symbolName: "display", isMigratedInP3: true),
            NavTargetMeta(page: .layout, title: "排列与校准", group: .displays, symbolName: "rectangle.on.rectangle.angled", isMigratedInP3: true),
            NavTargetMeta(page: .peer, title: "设备与连接", group: .synergy, symbolName: "rectangle.connected.to.line.below", isMigratedInP3: true),
            NavTargetMeta(page: .kvm, title: "键鼠共享", group: .synergy, symbolName: "cursorarrow.and.square.on.square.dashed", isMigratedInP3: true),
            NavTargetMeta(page: .clip, title: "剪贴板共享", group: .synergy, symbolName: "doc.on.clipboard", isMigratedInP3: true),
            NavTargetMeta(page: .files, title: "文件传输", group: .synergy, symbolName: "arrow.up.arrow.down.circle", isMigratedInP3: true),
            NavTargetMeta(page: .audio, title: "音频路由", group: .audio, symbolName: "waveform", isMigratedInP3: true),
            NavTargetMeta(page: .io, title: "输入与输出", group: .audio, symbolName: "speaker.wave.2", isMigratedInP3: true),
            NavTargetMeta(page: .theme, title: "外观与主题", group: .appearance, symbolName: "paintpalette", isMigratedInP3: true),
            NavTargetMeta(page: .startup, title: "启动与行为", group: .general, symbolName: "gearshape", isMigratedInP3: true),
            NavTargetMeta(page: .keys, title: "快捷键", group: .general, symbolName: "keyboard", isMigratedInP3: true),
            NavTargetMeta(page: .permissions, title: "系统权限", group: .general, symbolName: "hand.raised", isMigratedInP3: true),
            NavTargetMeta(page: .updates, title: "软件更新", group: .about, symbolName: "arrow.down.circle", isMigratedInP3: true),
            NavTargetMeta(page: .logs, title: "诊断与日志", group: .about, symbolName: "doc.text.magnifyingglass", isMigratedInP3: true)
        ]

        static func meta(for page: UITransition.Page) -> NavTargetMeta {
            catalog.first(where: { $0.page == page })!
        }

        static func targets(in group: NavGroup) -> [NavTargetMeta] {
            catalog.filter { $0.group == group }
        }

        static func isMigrated(
            _ page: UITransition.Page,
            policy: UITransition.Policy,
            installed: UInt8
        ) -> Bool {
            policy.permits(page, installed: installed)
        }

        static func isMigratedInP3(
            _ page: UITransition.Page,
            policy: UITransition.Policy,
            installed: UInt8
        ) -> Bool {
            isMigrated(page, policy: policy, installed: installed)
        }

        private(set) var hasOpenedOnce: Bool = false
        private(set) var lastNormalPage: UITransition.Page = .home
        private(set) var sourceReturnRoute: UITransition.Route? = nil
        private(set) var openedFromQuickPanel: Bool = false
        private(set) var scrollAnchors: [UITransition.Page: String] = [:]
        var missingTargetNotice: String? = nil

        func resolveOpenRoute(explicit: UITransition.Route?) -> UITransition.Route {
            if let explicit { return explicit }
            if !hasOpenedOnce { return UITransition.Route(page: .home) }
            return UITransition.Route(page: lastNormalPage)
        }

        mutating func recordCommittedRoute(
            _ route: UITransition.Route,
            fromQuickPanel: Bool,
            isEphemeral: Bool = false,
            previousRoute: UITransition.Route? = nil
        ) {
            hasOpenedOnce = true
            if !isEphemeral {
                lastNormalPage = route.page
            }
            if let anchor = route.anchor, !anchor.isEmpty {
                scrollAnchors[route.page] = anchor
            }
            if fromQuickPanel {
                openedFromQuickPanel = true
                sourceReturnRoute = previousRoute
            } else if let previousRoute {
                openedFromQuickPanel = false
                sourceReturnRoute = previousRoute
            }
        }

        mutating func setScrollAnchor(_ anchor: String?, for page: UITransition.Page) {
            if let anchor, !anchor.isEmpty {
                scrollAnchors[page] = anchor
            } else {
                scrollAnchors.removeValue(forKey: page)
            }
        }

        func scrollAnchor(for page: UITransition.Page) -> String? {
            scrollAnchors[page]
        }

        mutating func resolveMissingTargetIfNeeded(
            _ route: UITransition.Route,
            in summary: UITransition.Summary
        ) -> UITransition.Route {
            let resolved = route.resolving(in: summary)
            if resolved.object == nil, let missing = route.object, !missing.isEmpty {
                missingTargetNotice = "目标设备已离线或移除，已返回\(Self.meta(for: route.page).title)列表。"
            } else {
                missingTargetNotice = nil
            }
            return resolved
        }

        /// Navigates from Peer/Synergy context into `.layout` while preserving `source` for Return-to-Source (L09).
        @discardableResult
        mutating func navigateToLayout(
            from source: UITransition.Route,
            targetDisplayId: String? = nil,
            anchor: String? = nil
        ) -> UITransition.Route {
            let normalizedObject = (targetDisplayId?.isEmpty == false) ? targetDisplayId : nil
            let normalizedAnchor = (anchor?.isEmpty == false) ? anchor : nil
            let destination = UITransition.Route(
                page: .layout,
                object: normalizedObject,
                anchor: normalizedAnchor
            )
            recordCommittedRoute(
                destination,
                fromQuickPanel: false,
                isEphemeral: false,
                previousRoute: source
            )
            return destination
        }

        /// Returns and clears the preserved Return-to-Source route (e.g. returning from `.layout` to `.peer` or `.kvm`).
        mutating func consumeSourceReturnRoute() -> UITransition.Route? {
            guard let source = sourceReturnRoute else { return nil }
            sourceReturnRoute = nil
            openedFromQuickPanel = false
            return source
        }
    }

    // MARK: - Read-only Desktop Overview Projection (Shell-06)

    enum OverviewNavigationIntent: Equatable {
        case openDisplay(String)
        case openPeer
        case openLayout
        case openAudio
        case openFiles
    }

    struct DesktopOverviewProjection: Equatable {
        struct ScreenCard: Equatable {
            let id: String
            let name: String
            let online: Bool
            let sleeping: Bool
            let reading: UITheme.BaseRangeController.Reading
            let isBuiltin: Bool
        }

        let screens: [ScreenCard]
        let peerConnected: Bool
        let peerSummary: String
        let audioOutputCount: Int
        let activeTransferCount: Int
        let activeLayoutSummary: String

        init(
            screens: [ScreenCard],
            peerConnected: Bool,
            peerSummary: String,
            audioOutputCount: Int,
            activeTransferCount: Int,
            activeLayoutSummary: String
        ) {
            self.screens = screens
            self.peerConnected = peerConnected
            self.peerSummary = peerSummary
            self.audioOutputCount = max(0, audioOutputCount)
            self.activeTransferCount = max(0, activeTransferCount)
            self.activeLayoutSummary = activeLayoutSummary
        }

        init(
            summary: UITransition.Summary,
            peerSummary: String? = nil,
            activeLayoutSummary: String? = nil
        ) {
            self.screens = summary.screens.map { screen in
                let isBuiltin = screen.id.hasPrefix("builtin:")
                let reading: UITheme.BaseRangeController.Reading
                if !screen.online {
                    reading = .unknown
                } else if screen.sleeping {
                    reading = .value(0)
                } else if let normalized = UITransition.normalizeScreenBrightness(
                    id: screen.id,
                    online: screen.online,
                    sleeping: screen.sleeping,
                    rawBrightness: screen.brightness,
                    hasKnownReading: screen.brightness != nil
                ) {
                    reading = .value(Double(normalized))
                } else {
                    reading = .unknown
                }
                return ScreenCard(
                    id: screen.id,
                    name: screen.name,
                    online: screen.online,
                    sleeping: screen.sleeping,
                    reading: reading,
                    isBuiltin: isBuiltin
                )
            }
            self.peerConnected = summary.connected
            self.peerSummary = peerSummary ?? (summary.connected ? "已连接" : "未连接")
            self.audioOutputCount = max(0, summary.outputs)
            self.activeTransferCount = max(0, summary.transfers)
            let onlineCount = summary.screens.filter(\.online).count
            self.activeLayoutSummary = activeLayoutSummary
                ?? (summary.screens.isEmpty ? "暂无活跃屏幕" : "\(onlineCount)/\(summary.screens.count) 台在线")
        }

        func route(for intent: OverviewNavigationIntent) -> UITransition.Route {
            switch intent {
            case .openDisplay(let id):
                return id.isEmpty
                    ? UITransition.Route(page: .display)
                    : UITransition.Route(page: .display, object: id)
            case .openPeer:
                return UITransition.Route(page: .peer)
            case .openLayout:
                return UITransition.Route(page: .layout)
            case .openAudio:
                return UITransition.Route(page: .audio)
            case .openFiles:
                return UITransition.Route(page: .files)
            }
        }
    }

    // MARK: - Theme Center Model (Shell-07 / P5 Live Switching)

    enum ThemeItemStatus: Equatable {
        case available
        case applied
        case preparing
        case waitingSafePoint
        case unavailable(reason: String)
        case failed(reason: String)
    }

    struct ThemeCardMeta: Equatable {
        let id: String
        let displayName: String
        let subtitle: String
        let isBuiltin: Bool
        let status: ThemeItemStatus
        let isRetryable: Bool
        let previewAvailable: Bool

        init(
            id: String,
            displayName: String,
            subtitle: String,
            isBuiltin: Bool = true,
            status: ThemeItemStatus = .available,
            isRetryable: Bool = false,
            previewAvailable: Bool = true
        ) {
            self.id = id
            self.displayName = displayName
            self.subtitle = subtitle
            self.isBuiltin = isBuiltin
            self.status = status
            self.isRetryable = isRetryable
            self.previewAvailable = previewAvailable
        }
    }

    struct ThemePreviewState: Equatable {
        let isOpen: Bool
        let themeId: String
        let displayName: String
        let version: String
        let mode: UITheme.Mode
    }

    /// Single-announcement contract for TH12: `sequence` advances at most once per confirmed persisted commit.
    struct ThemeCenterAnnouncement: Equatable {
        let sequence: UInt64
        let message: String
    }

    struct ThemeCenterSkeletonState: Equatable {
        let activeThemeId: String
        let activeAppearance: UITheme.Appearance
        let resolvedMode: UITheme.Mode
        let isPreviewOverrideActive: Bool
        let liveSwitchingEnabled: Bool
        let availableThemes: [ThemeCardMeta]
        var moduleVisibility: ModuleVisibilityPrefs
        let pendingThemeId: String?
        let pendingAppearance: UITheme.Appearance?
        let isPreparing: Bool
        let isWaitingSafePoint: Bool
        let canCancelPending: Bool
        let deferredMessage: String?
        let lastError: String?
        let retryThemeId: String?
        let startupFallbackNotice: String?
        let preview: ThemePreviewState?
        let canRestoreDefault: Bool
        let lastAnnouncement: ThemeCenterAnnouncement?

        init(
            activeThemeId: String,
            activeAppearance: UITheme.Appearance,
            resolvedMode: UITheme.Mode,
            isPreviewOverrideActive: Bool,
            liveSwitchingEnabled: Bool = true,
            availableThemes: [ThemeCardMeta],
            moduleVisibility: ModuleVisibilityPrefs = ModuleVisibilityPrefs(),
            pendingThemeId: String? = nil,
            pendingAppearance: UITheme.Appearance? = nil,
            isPreparing: Bool = false,
            isWaitingSafePoint: Bool = false,
            canCancelPending: Bool = false,
            deferredMessage: String? = nil,
            lastError: String? = nil,
            retryThemeId: String? = nil,
            startupFallbackNotice: String? = nil,
            preview: ThemePreviewState? = nil,
            canRestoreDefault: Bool? = nil,
            lastAnnouncement: ThemeCenterAnnouncement? = nil
        ) {
            self.activeThemeId = activeThemeId
            self.activeAppearance = activeAppearance
            self.resolvedMode = resolvedMode
            self.isPreviewOverrideActive = isPreviewOverrideActive
            self.liveSwitchingEnabled = liveSwitchingEnabled
            self.availableThemes = availableThemes
            self.moduleVisibility = moduleVisibility
            self.pendingThemeId = pendingThemeId
            self.pendingAppearance = pendingAppearance
            self.isPreparing = isPreparing
            self.isWaitingSafePoint = isWaitingSafePoint
            self.canCancelPending = canCancelPending
            self.deferredMessage = deferredMessage
            self.lastError = lastError
            self.retryThemeId = retryThemeId
            self.startupFallbackNotice = startupFallbackNotice
            self.preview = preview
            self.canRestoreDefault = canRestoreDefault ?? (
                activeThemeId != UITheme.BuiltinThemes.liquidGlassID
                    || activeAppearance != .system
                    || isPreviewOverrideActive
            )
            self.lastAnnouncement = lastAnnouncement
        }

        static let builtinCatalog: [ThemeCardMeta] = [
            ThemeCardMeta(
                id: UITheme.BuiltinThemes.liquidGlassID,
                displayName: "液态玻璃",
                subtitle: "半透明材质与单色分层",
                isBuiltin: true
            ),
            ThemeCardMeta(
                id: UITheme.BuiltinThemes.hybridNeumorphismID,
                displayName: "混合新拟态",
                subtitle: "纯色信息面与实体触感控件",
                isBuiltin: true
            )
        ]

        /// G08 contract: restoring default theme alters ONLY `themeId = "liquid-glass"` and `appearance = .system`.
        /// All module visibility toggles, accessibility flags, and audio router view preferences remain untouched.
        static func restoreDefaultPreservedFields() -> [String] {
            [
                "showPictureControlsInPanel",
                "showAudioMixerInPanel",
                "showDisplayPowerInPanel",
                "showTopologyRebuildInPanel",
                "accessibility.highContrast",
                "accessibility.reduceTransparency",
                "accessibility.reduceMotion",
                "audioRouterViewMode"
            ]
        }

        static func verifiesRestoreDefaultPreservation(
            beforeVisibility: ModuleVisibilityPrefs,
            afterVisibility: ModuleVisibilityPrefs,
            beforeEnvironment: UITheme.Environment,
            afterEnvironment: UITheme.Environment,
            beforeAudioRouterView: String,
            afterAudioRouterView: String
        ) -> Bool {
            beforeVisibility == afterVisibility
                && beforeEnvironment.highContrast == afterEnvironment.highContrast
                && beforeEnvironment.reduceTransparency == afterEnvironment.reduceTransparency
                && beforeEnvironment.reduceMotion == afterEnvironment.reduceMotion
                && beforeAudioRouterView == afterAudioRouterView
        }

        /// Advances the accessibility announcement strictly once per confirmed persisted commit (TH12).
        static func nextAnnouncement(
            for outcome: UITheme.Coordinator.ApplyOutcome,
            themeDisplayName: String,
            previous: ThemeCenterAnnouncement?
        ) -> ThemeCenterAnnouncement? {
            guard case .applied(let snapshot) = outcome else {
                return previous
            }
            if let prev = previous, snapshot.sequence <= prev.sequence {
                return prev
            }
            let modeLabel = (snapshot.resolvedMode == .dark) ? "深色" : "浅色"
            return ThemeCenterAnnouncement(
                sequence: snapshot.sequence,
                message: "已应用主题「\(themeDisplayName)」（\(modeLabel)）"
            )
        }

        /// Read-only dev/test preview override parser. Never writes MiDisplay.UI.ThemeRecord.
        /// Matches Windows `ResolvePreviewOverride`: explicit `MIDISPLAY_UI_THEME_ID` takes precedence;
        /// otherwise `policy.candidate == true` (`MIDISPLAY_UI_THEME=1`) previews `hybrid-neumorphism` in-memory.
        static func resolvePreviewOverride(
            env: [String: String],
            policy: UITransition.Policy
        ) -> (themeId: String?, appearance: UITheme.Appearance?) {
            guard policy.enabled else { return (nil, nil) }
            let parsed = UITransition.ThemePreviewOverride.parse(env, enabled: policy.enabled)
            let themeId: String?
            if let explicitThemeId = parsed?.themeId {
                themeId = explicitThemeId
            } else if policy.candidate {
                themeId = UITheme.BuiltinThemes.hybridNeumorphismID
            } else {
                themeId = nil
            }
            let appearance = parsed?.appearance.map { UITheme.Appearance(transitionAppearance: $0) }
            return (themeId, appearance)
        }

        static func resolvePreviewOverride(
            policy: UITransition.Policy
        ) -> (themeId: String?, appearance: UITheme.Appearance?) {
            guard policy.enabled else { return (nil, nil) }
            let themeId: String?
            if let explicitThemeId = policy.previewOverride?.themeId {
                themeId = explicitThemeId
            } else if policy.candidate {
                themeId = UITheme.BuiltinThemes.hybridNeumorphismID
            } else {
                themeId = nil
            }
            let appearance = policy.previewOverride?.appearance.map { UITheme.Appearance(transitionAppearance: $0) }
            return (themeId, appearance)
        }

        static func make(
            env: [String: String],
            policy: UITransition.Policy,
            systemMode: UITheme.Mode,
            persistedRecord: UITransition.Record? = nil,
            moduleVisibility: ModuleVisibilityPrefs = ModuleVisibilityPrefs(),
            liveSwitchingEnabled: Bool = true
        ) -> ThemeCenterSkeletonState {
            build(
                env: env,
                policy: policy,
                systemMode: systemMode,
                persistedRecord: persistedRecord,
                moduleVisibility: moduleVisibility,
                liveSwitchingEnabled: liveSwitchingEnabled
            )
        }

        static func build(
            env: [String: String],
            policy: UITransition.Policy,
            systemMode: UITheme.Mode,
            persistedRecord: UITransition.Record? = nil,
            moduleVisibility: ModuleVisibilityPrefs = ModuleVisibilityPrefs(),
            liveSwitchingEnabled: Bool = true
        ) -> ThemeCenterSkeletonState {
            let baseThemeId = persistedRecord?.active.themeId ?? UITheme.BuiltinThemes.liquidGlassID
            let baseAppearance = persistedRecord.map {
                UITheme.Appearance(transitionAppearance: $0.active.appearance)
            } ?? .system
            let override = resolvePreviewOverride(env: env, policy: policy)
            let activeThemeId = override.themeId ?? baseThemeId
            let activeAppearance = override.appearance ?? baseAppearance
            let resolvedMode = UITheme.Resolver.effectiveMode(for: activeAppearance, systemMode: systemMode)
            let isPreviewOverride = (override.themeId != nil || override.appearance != nil)
            let effectiveLive = policy.enabled && liveSwitchingEnabled
            let cards = builtinCatalog.map { item in
                ThemeCardMeta(
                    id: item.id,
                    displayName: item.displayName,
                    subtitle: item.subtitle,
                    isBuiltin: item.isBuiltin,
                    status: item.id == activeThemeId ? .applied : .available,
                    isRetryable: false,
                    previewAvailable: true
                )
            }
            return ThemeCenterSkeletonState(
                activeThemeId: activeThemeId,
                activeAppearance: activeAppearance,
                resolvedMode: resolvedMode,
                isPreviewOverrideActive: isPreviewOverride,
                liveSwitchingEnabled: effectiveLive,
                availableThemes: cards,
                moduleVisibility: moduleVisibility
            )
        }

        /// Builds a live P5 Shell-07 state projection directly from a `UITheme.Coordinator`.
        static func build(
            coordinator: UITheme.Coordinator,
            isPreviewOverrideActive: Bool = false,
            liveSwitchingEnabled: Bool = true,
            moduleVisibility: ModuleVisibilityPrefs = ModuleVisibilityPrefs(),
            lastAnnouncement: ThemeCenterAnnouncement? = nil,
            preferredLanguages: [String] = []
        ) -> ThemeCenterSkeletonState {
            let activeThemeId = coordinator.active.themeId
            let activeAppearance = UITheme.Appearance(transitionAppearance: coordinator.selection.appearance)
            let resolvedMode = coordinator.active.resolvedMode

            let pendingReq = coordinator.pending
            let pendingThemeId = pendingReq?.selection.themeId
            let pendingAppearance = pendingReq.map { UITheme.Appearance(transitionAppearance: $0.selection.appearance) }
            let isPreparing = (pendingReq?.phase == .preparing || pendingReq?.phase == .committing)
            let isWaitingSafePoint = (pendingReq?.phase == .waitingSafePoint)
            let canCancelPending = (pendingReq != nil)
            let deferredMessage = isWaitingSafePoint ? "当前操作结束后应用" : nil

            let knownNames: [String: String] = Dictionary(
                uniqueKeysWithValues: builtinCatalog.map { ($0.id, $0.displayName) }
            )
            let knownSubtitles: [String: String] = Dictionary(
                uniqueKeysWithValues: builtinCatalog.map { ($0.id, $0.subtitle) }
            )

            let skippedCrashId = coordinator.startupSkippedCrashTheme?.themeId
            let failedThemeId = coordinator.lastFailedThemeId
            let definitions = coordinator.catalog.allDefinitions
            let cards: [ThemeCardMeta] = definitions.map { def in
                let displayName = knownNames[def.id] ?? def.localizedName(preferredLanguages: preferredLanguages)
                let subtitle = knownSubtitles[def.id] ?? "版本 \(def.version.description)"
                let status: ThemeItemStatus
                var isRetryable = false

                if def.minAppVersion > coordinator.environment.appVersion {
                    status = .unavailable(reason: "需要更高版本的 MiDisplay（\(def.minAppVersion)）")
                } else if pendingThemeId == def.id {
                    status = isWaitingSafePoint ? .waitingSafePoint : .preparing
                } else if activeThemeId == def.id && !coordinator.active.isEmergencyFallback {
                    status = .applied
                } else if failedThemeId == def.id, let err = coordinator.lastError {
                    status = .failed(reason: err)
                    isRetryable = true
                } else if skippedCrashId == def.id {
                    status = .failed(reason: coordinator.startupFallbackNotice ?? "上次首次绘制异常中断")
                    isRetryable = true
                } else {
                    status = .available
                }

                return ThemeCardMeta(
                    id: def.id,
                    displayName: displayName,
                    subtitle: subtitle,
                    isBuiltin: def.isBuiltin,
                    status: status,
                    isRetryable: isRetryable,
                    previewAvailable: def.minAppVersion <= coordinator.environment.appVersion
                )
            }

            let previewState: ThemePreviewState?
            if let prevSnap = coordinator.preview {
                let prevName = knownNames[prevSnap.themeId]
                    ?? prevSnap.localizedName(preferredLanguages: preferredLanguages)
                previewState = ThemePreviewState(
                    isOpen: true,
                    themeId: prevSnap.themeId,
                    displayName: prevName,
                    version: prevSnap.version.description,
                    mode: prevSnap.resolvedMode
                )
            } else {
                previewState = nil
            }

            let persistedDeviatesFromDefault: Bool = {
                guard let committed = coordinator.lastCommittedRecord else { return false }
                return committed.active.themeId != UITheme.BuiltinThemes.liquidGlassID
                    || committed.active.appearance != .system
            }()

            let canRestoreDefault = (
                activeThemeId != UITheme.BuiltinThemes.liquidGlassID
                    || activeAppearance != .system
                    || coordinator.active.isEmergencyFallback
                    || isPreviewOverrideActive
                    || persistedDeviatesFromDefault
                    || coordinator.startupFallbackNotice != nil
                    || coordinator.startupSkippedCrashTheme != nil
            )

            let retryThemeId = coordinator.lastFailedThemeId ?? skippedCrashId

            return ThemeCenterSkeletonState(
                activeThemeId: activeThemeId,
                activeAppearance: activeAppearance,
                resolvedMode: resolvedMode,
                isPreviewOverrideActive: isPreviewOverrideActive,
                liveSwitchingEnabled: liveSwitchingEnabled,
                availableThemes: cards.isEmpty ? builtinCatalog : cards,
                moduleVisibility: moduleVisibility,
                pendingThemeId: pendingThemeId,
                pendingAppearance: pendingAppearance,
                isPreparing: isPreparing,
                isWaitingSafePoint: isWaitingSafePoint,
                canCancelPending: canCancelPending,
                deferredMessage: deferredMessage,
                lastError: coordinator.lastError,
                retryThemeId: retryThemeId,
                startupFallbackNotice: coordinator.startupFallbackNotice,
                preview: previewState,
                canRestoreDefault: canRestoreDefault,
                lastAnnouncement: lastAnnouncement
            )
        }
    }

    // MARK: - Brightness Flow Controller & Hotplug Identity Lock (Display-01 / Display-02 / Base-06 / §4.2)

    struct BrightnessFlowController: Equatable {
        struct DragLock: Equatable {
            let targetId: String
            let startRevision: UInt64
            var pendingValue: Int
        }

        enum DragInterruptReason: Equatable {
            case missingOrDuplicate
            case offline
            case sleeping
        }

        enum DragInterruptEvent: Equatable {
            case deviceUnavailable(lockedId: String, reason: DragInterruptReason)
        }

        private(set) var dragLock: DragLock? = nil
        private var unavailableScreenIds: Set<String> = []
        private(set) var screensNeedingReload: Set<String> = []

        func sliderRange(for screenId: String) -> ClosedRange<Double> {
            Double(UITransition.minimumBrightness(for: screenId))...100.0
        }

        func reading(
            for screen: UITransition.Screen,
            isBuiltin: Bool? = nil
        ) -> UITheme.BaseRangeController.Reading {
            guard screen.online else { return .unknown }
            if screen.sleeping { return .value(0) }
            let effectiveId: String
            if let isBuiltin {
                effectiveId = isBuiltin ? "builtin:\(screen.id)" : (screen.id.hasPrefix("builtin:") ? "external:\(screen.id)" : screen.id)
            } else {
                effectiveId = screen.id
            }
            guard let normalized = UITransition.normalizeScreenBrightness(
                id: effectiveId,
                online: screen.online,
                sleeping: screen.sleeping,
                rawBrightness: screen.brightness,
                hasKnownReading: screen.brightness != nil
            ) else {
                return .unknown
            }
            return .value(Double(normalized))
        }

        func shouldIgnoreReadback(for screenId: String) -> Bool {
            dragLock?.targetId == screenId
        }

        func shouldReloadReading(for screenId: String) -> Bool {
            screensNeedingReload.contains(screenId)
        }

        mutating func acknowledgeReload(for screenId: String) {
            screensNeedingReload.remove(screenId)
        }

        @discardableResult
        mutating func beginDrag(
            targetId: String,
            summary: UITransition.Summary,
            revision: UInt64
        ) -> Bool {
            guard dragLock == nil,
                  let screen = summary.target(targetId),
                  screen.online,
                  !screen.sleeping else {
                return false
            }
            let minimum = UITransition.minimumBrightness(for: targetId)
            guard let raw = screen.brightness, (minimum...100).contains(raw) else {
                return false
            }
            dragLock = DragLock(targetId: targetId, startRevision: revision, pendingValue: raw)
            return true
        }

        mutating func preview(
            value: Double,
            summary: UITransition.Summary
        ) -> Int? {
            guard var lock = dragLock else { return nil }
            guard let screen = summary.target(lock.targetId),
                  screen.online,
                  !screen.sleeping else {
                unavailableScreenIds.insert(lock.targetId)
                dragLock = nil
                return nil
            }
            guard value.isFinite else { return nil }
            let clamped = clampBrightness(value, for: lock.targetId)
            lock.pendingValue = clamped
            dragLock = lock
            return clamped
        }

        @discardableResult
        mutating func handleSummaryUpdate(
            _ newSummary: UITransition.Summary,
            revision: UInt64
        ) -> DragInterruptEvent? {
            _ = revision
            var stillUnavailable: Set<String> = []
            for id in unavailableScreenIds {
                if let screen = newSummary.target(id), screen.online, !screen.sleeping {
                    screensNeedingReload.insert(id)
                } else {
                    stillUnavailable.insert(id)
                }
            }
            unavailableScreenIds = stillUnavailable

            guard let lock = dragLock else { return nil }
            guard let screen = newSummary.target(lock.targetId) else {
                dragLock = nil
                unavailableScreenIds.insert(lock.targetId)
                return .deviceUnavailable(lockedId: lock.targetId, reason: .missingOrDuplicate)
            }
            if !screen.online {
                dragLock = nil
                unavailableScreenIds.insert(lock.targetId)
                return .deviceUnavailable(lockedId: lock.targetId, reason: .offline)
            }
            if screen.sleeping {
                dragLock = nil
                unavailableScreenIds.insert(lock.targetId)
                return .deviceUnavailable(lockedId: lock.targetId, reason: .sleeping)
            }
            return nil
        }

        mutating func commit(
            value: Double,
            reason: UITheme.BaseRangeController.CommitReason,
            summary: UITransition.Summary
        ) -> Int? {
            guard let lock = dragLock else { return nil }
            dragLock = nil
            if reason == .cancelled || reason == .captureLost {
                return nil
            }
            guard let screen = summary.target(lock.targetId),
                  screen.online,
                  !screen.sleeping else {
                unavailableScreenIds.insert(lock.targetId)
                return nil
            }
            guard value.isFinite else { return nil }
            return clampBrightness(value, for: lock.targetId)
        }

        mutating func cancelDrag(reason: UITheme.BaseRangeController.CommitReason) {
            _ = reason
            dragLock = nil
        }

        private func clampBrightness(_ value: Double, for targetId: String) -> Int {
            let minimum = UITransition.minimumBrightness(for: targetId)
            let rounded = Int(value.rounded())
            return min(max(rounded, minimum), 100)
        }
    }

    // MARK: - Single-Esc Priority Resolver (INTERACTION.md §3.2)

    enum EscPlatform: Equatable {
        case macOS
        case windows
    }

    enum EscTarget: Equatable {
        case calibration
        case systemDialog
        case shortcutRecorder
        case activeDragOrConfirm
        case closeThemePreview
        case cancelPendingThemeSwitch
        case quickPanelOrMenu
        case controlCenter
        case none
    }

    enum EscPriorityResolver {
        typealias EscPlatform = UIP3Shell.EscPlatform

        static func resolve(
            isCalibrationActive: Bool = false,
            isSystemDialogOrMenuOpen: Bool = false,
            isShortcutRecording: Bool = false,
            hasActiveDragOrConfirm: Bool = false,
            hasOpenThemePreview: Bool = false,
            hasPendingThemeSwitch: Bool = false,
            isQuickPanelOrMenuOpen: Bool = false,
            isControlCenterOpen: Bool = false,
            platform: EscPlatform = .macOS
        ) -> EscTarget {
            if isCalibrationActive { return .calibration }
            if isSystemDialogOrMenuOpen { return .systemDialog }
            if isShortcutRecording { return .shortcutRecorder }
            if hasActiveDragOrConfirm { return .activeDragOrConfirm }
            if hasOpenThemePreview { return .closeThemePreview }
            if hasPendingThemeSwitch { return .cancelPendingThemeSwitch }
            if isQuickPanelOrMenuOpen { return .quickPanelOrMenu }
            if isControlCenterOpen && platform == .windows { return .controlCenter }
            return .none
        }
    }
}
