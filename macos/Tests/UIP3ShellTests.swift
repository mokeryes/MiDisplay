import Foundation

func runUIP3ShellTests() {
    typealias S = UIP3Shell
    typealias T = UITransition

    // 1. Shell-01 / E03: Status icon priority
    // active transfer > paused transfer (static, NOT active) > active KVM > display states
    do {
        // Active transfer beats KVM and display errors
        let active = S.resolveStatusIcon(
            transferProgress: 0.45,
            transferPaused: false,
            kvmCrossingActive: true,
            kvmArrowVisible: true,
            onlineCount: 0,
            totalCount: 1,
            hasConfiguredDisplays: true,
            adbMissing: true
        )
        precondition(active == .transferActive(progress: 0.45))

        // Paused transfer beats active KVM and stays static (.transferPaused, NOT .transferActive)
        let paused = S.resolveStatusIcon(
            transferProgress: 0.45,
            transferPaused: true,
            kvmCrossingActive: true,
            kvmArrowVisible: true,
            onlineCount: 1,
            totalCount: 1,
            hasConfiguredDisplays: true,
            adbMissing: false
        )
        precondition(paused == .transferPaused(progress: 0.45))

        // Clamp out-of-range and NaN transfer progress safely
        precondition(
            S.resolveStatusIcon(
                transferProgress: 1.8,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 1,
                totalCount: 1,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .transferActive(progress: 1.0)
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: .nan,
                transferPaused: true,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 1,
                totalCount: 1,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .transferPaused(progress: 0.0)
        )

        // Active KVM beats display states when no transfer
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: true,
                kvmArrowVisible: true,
                onlineCount: 0,
                totalCount: 2,
                hasConfiguredDisplays: true,
                adbMissing: true
            ) == .kvmActive(arrowVisible: true)
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: true,
                kvmArrowVisible: false,
                onlineCount: 1,
                totalCount: 1,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .kvmActive(arrowVisible: false)
        )

        // Display states
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 0,
                totalCount: 0,
                hasConfiguredDisplays: false,
                adbMissing: false
            ) == .unconfigured
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 0,
                totalCount: 1,
                hasConfiguredDisplays: true,
                adbMissing: true
            ) == .adbMissing
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 2,
                totalCount: 2,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .displaysOnline
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 1,
                totalCount: 2,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .displaysPartial
        )
        precondition(
            S.resolveStatusIcon(
                transferProgress: nil,
                transferPaused: false,
                kvmCrossingActive: false,
                kvmArrowVisible: false,
                onlineCount: 0,
                totalCount: 2,
                hasConfiguredDisplays: true,
                adbMissing: false
            ) == .displaysOffline
        )
    }

    // 2. Shell-02 / Shell-03 / E01 / E05 / E06 / E09: QuickPanelSession & EmptyDisplayGuidance
    do {
        precondition(S.QuickTab.allCases == [.screen, .synergy, .audio])
        precondition(S.QuickTab.allCases.map(\.title) == ["屏幕", "协同", "音频"])

        var session = S.QuickPanelSession()
        precondition(!session.isOpen && !session.hasOpenedOnce && session.activeTab == .screen)

        // First normal open lands on .screen
        precondition(session.open())
        precondition(session.isOpen && session.hasOpenedOnce && session.activeTab == .screen)
        precondition(session.refreshCount == 0 && session.pendingCommands == 0)

        // Repeated open while already open is idempotent and emits 0 duplicate commands
        precondition(!session.open())
        precondition(!session.open(explicitTab: .audio))
        precondition(session.activeTab == .screen && session.refreshCount == 0 && session.pendingCommands == 0)

        // Deduplicate in-flight refresh command
        precondition(session.requestRefresh())
        precondition(!session.requestRefresh())
        precondition(session.refreshCount == 1 && session.pendingCommands == 1)
        session.finishRefresh()
        precondition(session.pendingCommands == 0)

        // Remembered tab survives dismiss/reopen
        session.selectTab(.synergy)
        precondition(session.activeTab == .synergy && session.rememberedTab == .synergy)
        session.dismiss()
        precondition(!session.isOpen)
        precondition(session.open())
        precondition(session.activeTab == .synergy)

        // Explicit open jumps directly without clobbering remembered tab
        session.dismiss()
        precondition(session.open(explicitTab: .audio))
        precondition(session.activeTab == .audio && session.rememberedTab == .synergy)
        session.dismiss()
        precondition(session.open())
        precondition(session.activeTab == .synergy)

        // First open with explicit tab still preserves default remembered .screen
        var fresh = S.QuickPanelSession()
        precondition(fresh.open(explicitTab: .audio))
        precondition(fresh.activeTab == .audio)
        fresh.dismiss()
        precondition(fresh.open())
        precondition(fresh.activeTab == .screen)

        // E06 empty / offline display guidance
        precondition(
            S.EmptyDisplayGuidance.resolve(
                hasConfiguredDisplays: true,
                hasOnlineExternal: true,
                hasOnlineBuiltin: true
            ) == .hasExternal
        )
        precondition(
            S.EmptyDisplayGuidance.resolve(
                hasConfiguredDisplays: false,
                hasOnlineExternal: false,
                hasOnlineBuiltin: true
            ) == .builtinOnly
        )
        precondition(
            S.EmptyDisplayGuidance.resolve(
                hasConfiguredDisplays: false,
                hasOnlineExternal: false,
                hasOnlineBuiltin: false
            ) == .unconfigured
        )
        for reason: S.OfflineReason in [.softOff, .brightnessZero, .remoteOccupied, .unknown] {
            precondition(
                S.EmptyDisplayGuidance.resolve(
                    hasConfiguredDisplays: true,
                    hasOnlineExternal: false,
                    hasOnlineBuiltin: false,
                    offlineReason: reason
                ) == .allOffline(reason: reason)
            )
        }
    }

    // 3. Shell-04 / E07 / E10: Context menu section order & module visibility isolation
    do {
        var prefs = S.ModuleVisibilityPrefs()
        precondition(prefs.pictureControls && prefs.audioMixer && prefs.displayPower && prefs.topologyRebuild)
        prefs.audioMixer = false
        precondition(!prefs.audioMixer && prefs.pictureControls && prefs.displayPower && prefs.topologyRebuild)

        let sections = S.buildContextMenuSections(
            prefs: prefs,
            hasSmartDisplay: true,
            hasSoftOffDisplay: true,
            supportsTopologyRebuild: false,
            hasPairedPeer: true,
            peerConnected: true,
            kvmCrossingActive: true,
            kvmCursorLockedOnPeer: false,
            canCalibrate: true
        )
        precondition(sections.map(\.id) == [.moduleVisibility, .kvmAndCalibration, .appActions])
        precondition(sections[0].items.map(\.id) == [
            .togglePictureControls,
            .toggleAudioMixer,
            .toggleDisplayPower,
            .toggleTopologyRebuild
        ])
        precondition(sections[0].items[1].isToggle && !sections[0].items[1].isOn)
        precondition(sections[0].items[2].hint != nil)
        precondition(!sections[0].items[3].isEnabled && !sections[0].items[3].isOn)

        precondition(sections[1].items.map(\.id) == [
            .kvmToggleLock,
            .calibrateDisplay,
            .openPeerSettings
        ])
        precondition(sections[1].items[0].title == "锁定当前屏")

        precondition(sections[2].items.map(\.id) == [
            .refresh,
            .openControlCenter,
            .quit
        ])
        precondition(sections[2].items[2].hint != nil, "E10 quit hint must warn about soft-off restore")

        // When no smart display, pictureControls toggle is hidden; when peer disconnected, waiting is disabled
        let offlinePeerSections = S.buildContextMenuSections(
            prefs: S.ModuleVisibilityPrefs(),
            hasSmartDisplay: false,
            hasSoftOffDisplay: false,
            supportsTopologyRebuild: true,
            hasPairedPeer: true,
            peerConnected: false,
            kvmCrossingActive: false,
            kvmCursorLockedOnPeer: false,
            canCalibrate: false
        )
        precondition(offlinePeerSections[0].items.map(\.id) == [
            .toggleAudioMixer,
            .toggleDisplayPower,
            .toggleTopologyRebuild
        ])
        precondition(offlinePeerSections[0].items[2].isEnabled && offlinePeerSections[0].items[2].isOn)
        precondition(offlinePeerSections[1].items[0].id == .kvmWaiting && !offlinePeerSections[1].items[0].isEnabled)
        precondition(!offlinePeerSections[1].items[1].isEnabled)
        precondition(offlinePeerSections[2].items[2].hint == nil)

        // When peer connected but crossing inactive, offers resume
        let resumeSections = S.buildContextMenuSections(
            prefs: S.ModuleVisibilityPrefs(),
            hasSmartDisplay: false,
            hasSoftOffDisplay: false,
            supportsTopologyRebuild: true,
            hasPairedPeer: true,
            peerConnected: true,
            kvmCrossingActive: false,
            kvmCursorLockedOnPeer: false,
            canCalibrate: true
        )
        precondition(resumeSections[1].items[0].id == .kvmResume && resumeSections[1].items[0].isEnabled)
    }

    // 4. Shell-05 / E08: Control Center 15-target catalog, nav memory, deep-link priority, D04 no double-call
    do {
        typealias Nav = S.ControlCenterNavState
        precondition(Nav.catalog.count == 15)
        precondition(Nav.catalog.count == T.Page.allCases.count)
        precondition(Set(Nav.catalog.map(\.page)) == Set(T.Page.allCases))
        precondition(Nav.NavGroup.allCases.map(\.title) == [
            "桌面概览", "屏幕管理", "多机协同", "音频协同", "外观与主题", "通用设置", "关于"
        ])
        precondition(Nav.targets(in: .overview).map(\.page) == [.home])
        precondition(Nav.targets(in: .displays).map(\.page) == [.display, .layout])
        precondition(Nav.targets(in: .synergy).map(\.page) == [.peer, .kvm, .clip, .files])
        precondition(Nav.targets(in: .audio).map(\.page) == [.audio, .io])
        precondition(Nav.targets(in: .appearance).map(\.page) == [.theme])
        precondition(Nav.targets(in: .general).map(\.page) == [.startup, .keys, .permissions])
        precondition(Nav.targets(in: .about).map(\.page) == [.updates, .logs])

        let p4cPolicy = T.Policy(["MIDISPLAY_UI_NEW": "1"])
        let m0m1Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "3"])
        let m0m2Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "7"])
        let m3OnlyPolicy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "11"])
        let throughM4Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "31"])
        let m3m5Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "43"])
        let m0toM5Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "63"])
        let batch6OnlyPolicy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "75"])
        let batch7NoM5Policy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "223"])
        let m0OnlyPolicy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "1"])
        let legacyRescuePolicy = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_LEGACY_UI": "1"])

        // All 15 catalog targets are migrated in P4c (gated dynamically by policy & installed mask)
        for page in T.Page.allCases {
            precondition(Nav.meta(for: page).isMigratedInP3, "\(page.rawValue) metadata must be migrated")
        }

        // Default P4c policy (batches=255) permits all 15 targets when installed=255
        precondition(p4cPolicy.enabled && p4cPolicy.batches == 255)
        for page in T.Page.allCases {
            precondition(Nav.isMigrated(page, policy: p4cPolicy, installed: 255))
            precondition(Nav.isMigratedInP3(page, policy: p4cPolicy, installed: 255))
            precondition(!Nav.isMigrated(page, policy: legacyRescuePolicy, installed: 255))
        }

        // Installed dependency mask gates M0..M7 even under default batches=255
        precondition(Nav.isMigratedInP3(.home, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigratedInP3(.theme, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigratedInP3(.display, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigratedInP3(.layout, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigrated(.peer, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigrated(.kvm, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigrated(.clip, policy: p4cPolicy, installed: 63))
        precondition(Nav.isMigrated(.files, policy: p4cPolicy, installed: 63))
        precondition(!Nav.isMigratedInP3(.audio, policy: p4cPolicy, installed: 63))
        precondition(!Nav.isMigratedInP3(.io, policy: p4cPolicy, installed: 63))
        precondition(!Nav.isMigratedInP3(.startup, policy: p4cPolicy, installed: 127))
        precondition(!Nav.isMigratedInP3(.logs, policy: p4cPolicy, installed: 127))

        // Individual downgrade and installed dependency masks
        precondition(!Nav.isMigratedInP3(.layout, policy: p4cPolicy, installed: 3))
        precondition(!Nav.isMigratedInP3(.layout, policy: m0m1Policy, installed: 63))
        precondition(!Nav.isMigratedInP3(.display, policy: m0OnlyPolicy, installed: 3))
        precondition(!Nav.isMigratedInP3(.display, policy: p4cPolicy, installed: 1))
        precondition(!Nav.isMigrated(.peer, policy: m0m2Policy, installed: 255))
        precondition(Nav.isMigrated(.peer, policy: m3OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.layout, policy: m3OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.kvm, policy: m3OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.clip, policy: m3OnlyPolicy, installed: 255))
        precondition(Nav.isMigrated(.kvm, policy: throughM4Policy, installed: 255))
        precondition(!Nav.isMigrated(.clip, policy: throughM4Policy, installed: 255))
        precondition(Nav.isMigrated(.peer, policy: m3m5Policy, installed: 255))
        precondition(Nav.isMigrated(.clip, policy: m3m5Policy, installed: 255))
        precondition(Nav.isMigrated(.files, policy: m3m5Policy, installed: 255))
        precondition(!Nav.isMigrated(.layout, policy: m3m5Policy, installed: 255))
        precondition(!Nav.isMigrated(.kvm, policy: m3m5Policy, installed: 255))
        precondition(!Nav.isMigrated(.peer, policy: p4cPolicy, installed: 7))
        precondition(!Nav.isMigrated(.kvm, policy: p4cPolicy, installed: 15))
        precondition(!Nav.isMigrated(.clip, policy: p4cPolicy, installed: 31))
        precondition(!Nav.isMigrated(.files, policy: p4cPolicy, installed: 31))

        // Bitwise rollback: 63 (M0..M5 only), 75 (Batch 6 without Batch 7), 223 (Batch 7 without M5)
        precondition(Nav.isMigrated(.files, policy: m0toM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.audio, policy: m0toM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.io, policy: m0toM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.startup, policy: m0toM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.logs, policy: m0toM5Policy, installed: 255))

        precondition(Nav.isMigrated(.audio, policy: batch6OnlyPolicy, installed: 255))
        precondition(Nav.isMigrated(.io, policy: batch6OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.startup, policy: batch6OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.keys, policy: batch6OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.permissions, policy: batch6OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.updates, policy: batch6OnlyPolicy, installed: 255))
        precondition(!Nav.isMigrated(.logs, policy: batch6OnlyPolicy, installed: 255))

        precondition(Nav.isMigrated(.audio, policy: batch7NoM5Policy, installed: 255))
        precondition(Nav.isMigrated(.startup, policy: batch7NoM5Policy, installed: 255))
        precondition(Nav.isMigrated(.keys, policy: batch7NoM5Policy, installed: 255))
        precondition(Nav.isMigrated(.permissions, policy: batch7NoM5Policy, installed: 255))
        precondition(Nav.isMigrated(.updates, policy: batch7NoM5Policy, installed: 255))
        precondition(Nav.isMigrated(.logs, policy: batch7NoM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.clip, policy: batch7NoM5Policy, installed: 255))
        precondition(!Nav.isMigrated(.files, policy: batch7NoM5Policy, installed: 255))

        var nav = Nav()
        // First normal open -> .home
        precondition(nav.resolveOpenRoute(explicit: nil) == T.Route(page: .home))
        let displayA = T.Route(page: .display, object: "external:A", anchor: "brightness")
        nav.recordCommittedRoute(displayA, fromQuickPanel: true, previousRoute: T.Route(page: .home))
        precondition(nav.hasOpenedOnce && nav.lastNormalPage == .display)
        precondition(nav.openedFromQuickPanel && nav.sourceReturnRoute == T.Route(page: .home))
        precondition(nav.scrollAnchor(for: .display) == "brightness")

        // Subsequent normal open remembers last normal page
        precondition(nav.resolveOpenRoute(explicit: nil) == T.Route(page: .display))

        // Explicit deep-link always overrides remembered page
        let peerRoute = T.Route(page: .peer, object: "host-2")
        precondition(nav.resolveOpenRoute(explicit: peerRoute) == peerRoute)

        // Ephemeral route does not overwrite lastNormalPage
        nav.recordCommittedRoute(T.Route(page: .theme), fromQuickPanel: false, isEphemeral: true)
        precondition(nav.lastNormalPage == .display)

        // Missing target degrades to page list with notice
        let resolvedMissing = nav.resolveMissingTargetIfNeeded(
            T.Route(page: .display, object: "external:GONE", anchor: "brightness"),
            in: T.Summary(screens: [])
        )
        precondition(resolvedMissing == T.Route(page: .display))
        precondition(nav.missingTargetNotice != nil)

        // Unmigrated batch falls back to legacy; D04 failing new presenter must NOT call fallback
        let registry = T.Presenters()
        var legacyCalls = 0
        var batch0Calls = 0
        var batch1Calls = 0
        registry.register(batch: 0) { _ in batch0Calls += 1; return true }
        registry.register(batch: 1) { _ in batch1Calls += 1; return false }
        let fallback: (T.Pane) -> Bool = { _ in legacyCalls += 1; return true }

        // Layout (batch 2) not permitted in batches=3 -> legacy fallback once
        precondition(registry.present(T.Route(page: .layout), policy: m0m1Policy, fallback: fallback))
        precondition(legacyCalls == 1 && batch0Calls == 0 && batch1Calls == 0)

        // Layout (batch 2) unregistered even when batches=255 -> legacy fallback once
        precondition(registry.present(T.Route(page: .layout), policy: p4cPolicy, fallback: fallback))
        precondition(legacyCalls == 2 && batch0Calls == 0 && batch1Calls == 0)

        // Display (batch 1) IS permitted; presenter returns false -> NO fallback retry (D04)
        precondition(!registry.present(T.Route(page: .display, object: "external:A"), policy: p4cPolicy, fallback: fallback))
        precondition(batch1Calls == 1 && legacyCalls == 2)
    }

    // 5. Shell-06: Strictly read-only Desktop Overview projection & navigation intents
    do {
        let summary = T.Summary(
            screens: [
                T.Screen(id: "builtin:LCD", name: "Built-in", online: true, brightness: 0),
                T.Screen(id: "external:A", name: "Desk", online: true, brightness: 68),
                T.Screen(id: "external:BAD", name: "BadZero", online: true, brightness: 0),
                T.Screen(id: "external:NIL", name: "Unknown", online: true, brightness: nil),
                T.Screen(id: "external:SLP", name: "Sleeping", online: true, brightness: 40, sleeping: true),
                T.Screen(id: "external:OFF", name: "Offline", online: false, brightness: 50)
            ],
            selected: "external:A",
            connected: true,
            transfers: 2,
            outputs: 3
        )
        let proj = S.DesktopOverviewProjection(summary: summary)
        precondition(proj.screens.count == 6)
        precondition(proj.screens[0].isBuiltin && proj.screens[0].reading == .value(0))
        precondition(!proj.screens[1].isBuiltin && proj.screens[1].reading == .value(68))
        precondition(proj.screens[2].reading == .unknown, "non-builtin 0 while !sleeping must be .unknown")
        precondition(proj.screens[3].reading == .unknown, "nil brightness must be .unknown")
        precondition(proj.screens[4].reading == .value(0) && proj.screens[4].sleeping)
        precondition(proj.screens[5].reading == .unknown && !proj.screens[5].online)
        precondition(proj.peerConnected && proj.audioOutputCount == 3 && proj.activeTransferCount == 2)
        precondition(proj.route(for: .openDisplay("external:A")) == T.Route(page: .display, object: "external:A"))
        precondition(proj.route(for: .openPeer) == T.Route(page: .peer))
        precondition(proj.route(for: .openLayout) == T.Route(page: .layout))
        precondition(proj.route(for: .openAudio) == T.Route(page: .audio))
        precondition(proj.route(for: .openFiles) == T.Route(page: .files))
    }

    // 6. Shell-07: Theme Center P5 live model (default liveSwitchingEnabled == true, explicit false fallback, zero UserDefaults writes)
    do {
        let suiteName = "MiDisplayP3ShellTests." + UUID().uuidString
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        let envDisabled: [String: String] = [
            "MIDISPLAY_UI_THEME_ID": "hybrid-neumorphism",
            "MIDISPLAY_UI_APPEARANCE": "dark"
        ]
        let offPolicy = T.Policy(envDisabled)
        let offOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envDisabled, policy: offPolicy)
        precondition(offOverride.themeId == nil && offOverride.appearance == nil)

        let envEnabled: [String: String] = [
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME_ID": "hybrid-neumorphism",
            "MIDISPLAY_UI_APPEARANCE": "dark"
        ]
        let onPolicy = T.Policy(envEnabled)
        let onOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envEnabled, policy: onPolicy)
        precondition(onOverride.themeId == "hybrid-neumorphism" && onOverride.appearance == .dark)

        let skeleton = S.ThemeCenterSkeletonState.make(
            env: envEnabled,
            policy: onPolicy,
            systemMode: .light,
            persistedRecord: nil,
            moduleVisibility: S.ModuleVisibilityPrefs(audioMixer: false)
        )
        precondition(skeleton.activeThemeId == "hybrid-neumorphism")
        precondition(skeleton.activeAppearance == .dark)
        precondition(skeleton.resolvedMode == .dark)
        precondition(skeleton.isPreviewOverrideActive)
        precondition(skeleton.liveSwitchingEnabled, "P5 unlocks liveSwitchingEnabled by default when policy is enabled")
        precondition(skeleton.canRestoreDefault)
        precondition(skeleton.availableThemes.map(\.id) == ["liquid-glass", "hybrid-neumorphism"])
        precondition(!skeleton.moduleVisibility.audioMixer)
        precondition(defaults.object(forKey: T.Preferences.key) == nil, "preview override must never persist ThemeRecord")

        // Explicit liveSwitchingEnabled: false preserves read-only skeleton fallback
        let readOnlySkeleton = S.ThemeCenterSkeletonState.build(
            env: envEnabled,
            policy: onPolicy,
            systemMode: .light,
            persistedRecord: nil,
            moduleVisibility: S.ModuleVisibilityPrefs(audioMixer: false),
            liveSwitchingEnabled: false
        )
        precondition(!readOnlySkeleton.liveSwitchingEnabled)
        precondition(readOnlySkeleton.activeThemeId == "hybrid-neumorphism")

        // P2-3: MIDISPLAY_UI_THEME=1 (policy.candidate == true) parity with Windows ResolvePreviewOverride
        let envCandidateOnly: [String: String] = [
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME": "1"
        ]
        let candidatePolicy = T.Policy(envCandidateOnly)
        precondition(candidatePolicy.enabled && candidatePolicy.candidate)
        let candidateOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envCandidateOnly, policy: candidatePolicy)
        let candidatePolicyOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(policy: candidatePolicy)
        precondition(candidateOverride.themeId == "hybrid-neumorphism" && candidateOverride.appearance == nil)
        precondition(candidatePolicyOverride.themeId == "hybrid-neumorphism" && candidatePolicyOverride.appearance == nil)
        let candidateSkeleton = S.ThemeCenterSkeletonState.make(
            env: envCandidateOnly,
            policy: candidatePolicy,
            systemMode: .light,
            persistedRecord: nil
        )
        precondition(candidateSkeleton.activeThemeId == "hybrid-neumorphism")
        precondition(candidateSkeleton.activeAppearance == .system)
        precondition(candidateSkeleton.isPreviewOverrideActive)
        precondition(candidateSkeleton.liveSwitchingEnabled)
        precondition(defaults.object(forKey: T.Preferences.key) == nil, "candidate preview must never persist ThemeRecord")

        let candidateReadOnly = S.ThemeCenterSkeletonState.make(
            env: envCandidateOnly,
            policy: candidatePolicy,
            systemMode: .light,
            persistedRecord: nil,
            liveSwitchingEnabled: false
        )
        precondition(!candidateReadOnly.liveSwitchingEnabled)

        // Explicit MIDISPLAY_UI_THEME_ID takes precedence over MIDISPLAY_UI_THEME=1
        let envExplicitBeatsCandidate: [String: String] = [
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME": "1",
            "MIDISPLAY_UI_THEME_ID": "liquid-glass",
            "MIDISPLAY_UI_APPEARANCE": "light"
        ]
        let explicitPolicy = T.Policy(envExplicitBeatsCandidate)
        let explicitOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envExplicitBeatsCandidate, policy: explicitPolicy)
        let explicitPolicyOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(policy: explicitPolicy)
        precondition(explicitOverride.themeId == "liquid-glass" && explicitOverride.appearance == .light)
        precondition(explicitPolicyOverride.themeId == "liquid-glass" && explicitPolicyOverride.appearance == .light)

        // Unknown MIDISPLAY_UI_THEME_ID with MIDISPLAY_UI_THEME=1 falls back to hybrid-neumorphism
        let envInvalidIdWithCandidate: [String: String] = [
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME": "1",
            "MIDISPLAY_UI_THEME_ID": "unknown-theme"
        ]
        let invalidIdPolicy = T.Policy(envInvalidIdWithCandidate)
        let invalidIdOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envInvalidIdWithCandidate, policy: invalidIdPolicy)
        precondition(invalidIdOverride.themeId == "hybrid-neumorphism" && invalidIdOverride.appearance == nil)

        // Legacy rescue or missing umbrella gate disables candidate preview completely
        let envCandidateDisabled: [String: String] = [
            "MIDISPLAY_UI_THEME": "1"
        ]
        let disabledCandidatePolicy = T.Policy(envCandidateDisabled)
        let disabledCandidateOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envCandidateDisabled, policy: disabledCandidatePolicy)
        precondition(disabledCandidateOverride.themeId == nil && disabledCandidateOverride.appearance == nil)

        let envLegacyRescue: [String: String] = [
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME": "1",
            "MIDISPLAY_UI_THEME_ID": "hybrid-neumorphism",
            "MIDISPLAY_LEGACY_UI": "1"
        ]
        let rescuePolicy = T.Policy(envLegacyRescue)
        let rescueOverride = S.ThemeCenterSkeletonState.resolvePreviewOverride(env: envLegacyRescue, policy: rescuePolicy)
        precondition(rescueOverride.themeId == nil && rescueOverride.appearance == nil)
    }

    // 7. T03 Hotplug Identity Lock + N3 BrightnessFlowController
    do {
        var flow = S.BrightnessFlowController()
        let screenA = T.Screen(id: "external:A", name: "Desk", online: true, brightness: 40)
        let screenB = T.Screen(id: "external:B", name: "Desk", online: true, brightness: 85)
        let summaryA = T.Summary(screens: [screenA], selected: "external:A")

        // Slider range contract
        precondition(flow.sliderRange(for: "builtin:LCD") == 0.0...100.0)
        precondition(flow.sliderRange(for: "external:A") == 1.0...100.0)

        // N3 reading contract: nil / non-builtin 0 -> .unknown (never .value(0))
        precondition(flow.reading(for: T.Screen(id: "external:U", name: "U", online: true, brightness: nil)) == .unknown)
        precondition(flow.reading(for: T.Screen(id: "external:Z", name: "Z", online: true, brightness: 0)) == .unknown)
        precondition(flow.reading(for: T.Screen(id: "builtin:LCD", name: "LCD", online: true, brightness: 0)) == .value(0))
        precondition(flow.reading(for: T.Screen(id: "external:S", name: "S", online: true, brightness: 50, sleeping: true)) == .value(0))
        precondition(flow.reading(for: T.Screen(id: "external:O", name: "O", online: false, brightness: 50)) == .unknown)
        // Explicit isBuiltin override
        precondition(flow.reading(for: T.Screen(id: "panel", name: "Built", online: true, brightness: 0), isBuiltin: true) == .value(0))
        precondition(flow.reading(for: T.Screen(id: "builtin:spoof", name: "Ext", online: true, brightness: 0), isBuiltin: false) == .unknown)

        // Unknown / sleeping / non-builtin-0 cannot start drag
        let invalidSummary = T.Summary(
            screens: [
                T.Screen(id: "external:NIL", name: "N", online: true, brightness: nil),
                T.Screen(id: "external:Z", name: "Z", online: true, brightness: 0),
                T.Screen(id: "external:SLP", name: "S", online: true, brightness: 50, sleeping: true)
            ]
        )
        precondition(!flow.beginDrag(targetId: "external:NIL", summary: invalidSummary, revision: 1))
        precondition(!flow.beginDrag(targetId: "external:Z", summary: invalidSummary, revision: 1))
        precondition(!flow.beginDrag(targetId: "external:SLP", summary: invalidSummary, revision: 1))

        // Lock drag on external:A (name "Desk")
        var writesToB = 0
        precondition(flow.beginDrag(targetId: "external:A", summary: summaryA, revision: 1))
        precondition(flow.shouldIgnoreReadback(for: "external:A"))
        precondition(!flow.shouldIgnoreReadback(for: "external:B"))
        precondition(flow.preview(value: 0.2, summary: summaryA) == 1, "non-builtin preview must clamp to 1")
        precondition(flow.preview(value: 120, summary: summaryA) == 100)

        // Hotplug: unplug A and insert B (same name "Desk") at index 0
        let summaryB = T.Summary(screens: [screenB], selected: "external:B")
        let interrupt = flow.handleSummaryUpdate(summaryB, revision: 2)
        precondition(interrupt == .deviceUnavailable(lockedId: "external:A", reason: .missingOrDuplicate))
        precondition(flow.dragLock == nil)
        precondition(!flow.shouldIgnoreReadback(for: "external:A"))

        // Late preview / commit emit zero writes to B
        if flow.preview(value: 72, summary: summaryB) != nil { writesToB += 1 }
        if flow.commit(value: 72, reason: .pointerUp, summary: summaryB) != nil { writesToB += 1 }
        precondition(writesToB == 0, "ZERO writes must reach replacement display B")

        // Rediscover A with fresh snapshot brightness (33) -> must reload fresh reading
        let rediscoveredA = T.Screen(id: "external:A", name: "Desk", online: true, brightness: 33)
        let summaryBoth = T.Summary(screens: [screenB, rediscoveredA], selected: "external:A")
        precondition(flow.handleSummaryUpdate(summaryBoth, revision: 3) == nil)
        precondition(flow.shouldReloadReading(for: "external:A"))
        precondition(flow.reading(for: rediscoveredA) == .value(33))
        flow.acknowledgeReload(for: "external:A")
        precondition(!flow.shouldReloadReading(for: "external:A"))

        // Offline and sleeping interrupts during drag
        precondition(flow.beginDrag(targetId: "external:A", summary: summaryBoth, revision: 3))
        let offlineA = T.Summary(screens: [T.Screen(id: "external:A", name: "Desk", online: false, brightness: 33)])
        precondition(flow.handleSummaryUpdate(offlineA, revision: 4) == .deviceUnavailable(lockedId: "external:A", reason: .offline))
        precondition(flow.handleSummaryUpdate(summaryBoth, revision: 5) == nil)
        precondition(flow.shouldReloadReading(for: "external:A"))
        flow.acknowledgeReload(for: "external:A")

        precondition(flow.beginDrag(targetId: "external:A", summary: summaryBoth, revision: 5))
        let sleepA = T.Summary(screens: [T.Screen(id: "external:A", name: "Desk", online: true, brightness: 33, sleeping: true)])
        precondition(flow.handleSummaryUpdate(sleepA, revision: 6) == .deviceUnavailable(lockedId: "external:A", reason: .sleeping))

        // .cancelled and .captureLost emit zero writes; valid .pointerUp / .keyboard commit clamped value
        let builtinSummary = T.Summary(screens: [T.Screen(id: "builtin:LCD", name: "LCD", online: true, brightness: 50)])
        precondition(flow.beginDrag(targetId: "builtin:LCD", summary: builtinSummary, revision: 7))
        precondition(flow.commit(value: 15, reason: .cancelled, summary: builtinSummary) == nil)
        precondition(flow.dragLock == nil)

        precondition(flow.beginDrag(targetId: "builtin:LCD", summary: builtinSummary, revision: 7))
        precondition(flow.commit(value: 15, reason: .captureLost, summary: builtinSummary) == nil)
        precondition(flow.dragLock == nil)

        precondition(flow.beginDrag(targetId: "builtin:LCD", summary: builtinSummary, revision: 7))
        precondition(flow.commit(value: 0, reason: .pointerUp, summary: builtinSummary) == 0)

        precondition(flow.beginDrag(targetId: "external:B", summary: summaryB, revision: 8))
        precondition(flow.commit(value: 0, reason: .keyboard, summary: summaryB) == 1)

        // cancelDrag clears lock cleanly
        precondition(flow.beginDrag(targetId: "external:B", summary: summaryB, revision: 8))
        flow.cancelDrag(reason: .cancelled)
        precondition(flow.dragLock == nil)
    }

    // 8. INTERACTION.md §3.2: EscPriorityResolver strict priority order & P1-7 platform Priority 6
    do {
        for platform: S.EscPlatform in [.macOS, .windows] {
            precondition(
                S.EscPriorityResolver.resolve(
                    isCalibrationActive: true,
                    isSystemDialogOrMenuOpen: true,
                    isShortcutRecording: true,
                    hasActiveDragOrConfirm: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .calibration
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    isSystemDialogOrMenuOpen: true,
                    isShortcutRecording: true,
                    hasActiveDragOrConfirm: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .systemDialog
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    isShortcutRecording: true,
                    hasActiveDragOrConfirm: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .shortcutRecorder
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    hasActiveDragOrConfirm: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .activeDragOrConfirm
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .quickPanelOrMenu
            )
            precondition(S.EscPriorityResolver.resolve(platform: platform) == .none)
        }

        // Priority 6: Control Center closes on Esc ONLY on Windows; macOS preserves native Cmd+W
        precondition(
            S.EscPriorityResolver.resolve(
                isControlCenterOpen: true,
                platform: .macOS
            ) == .none
        )
        precondition(
            S.EscPriorityResolver.resolve(
                isControlCenterOpen: true
            ) == .none
        )
        precondition(
            S.EscPriorityResolver.resolve(
                isControlCenterOpen: true,
                platform: .windows
            ) == .controlCenter
        )
        precondition(S.EscPriorityResolver.resolve() == .none)

        // P5 Theme preview & pending theme switch Esc priority
        for platform: S.EscPlatform in [.macOS, .windows] {
            // Higher-priority interactive states must NEVER be preempted by theme preview or pending switch
            precondition(
                S.EscPriorityResolver.resolve(
                    isCalibrationActive: true,
                    hasOpenThemePreview: true,
                    hasPendingThemeSwitch: true,
                    platform: platform
                ) == .calibration
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    isSystemDialogOrMenuOpen: true,
                    hasOpenThemePreview: true,
                    hasPendingThemeSwitch: true,
                    platform: platform
                ) == .systemDialog
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    isShortcutRecording: true,
                    hasOpenThemePreview: true,
                    hasPendingThemeSwitch: true,
                    platform: platform
                ) == .shortcutRecorder
            )
            precondition(
                S.EscPriorityResolver.resolve(
                    hasActiveDragOrConfirm: true,
                    hasOpenThemePreview: true,
                    hasPendingThemeSwitch: true,
                    platform: platform
                ) == .activeDragOrConfirm
            )
            // Isolated theme preview closes before cancelling pending switch or dismissing quick panel/control center
            precondition(
                S.EscPriorityResolver.resolve(
                    hasOpenThemePreview: true,
                    hasPendingThemeSwitch: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .closeThemePreview
            )
            // Pending theme switch cancels before dismissing quick panel or control center
            precondition(
                S.EscPriorityResolver.resolve(
                    hasPendingThemeSwitch: true,
                    isQuickPanelOrMenuOpen: true,
                    isControlCenterOpen: true,
                    platform: platform
                ) == .cancelPendingThemeSwitch
            )
        }
    }

    print("UIP3Shell Swift tests passed")
}
