import Foundation

func runUIP4AudioSettingsTests() {
    typealias M = UIP4AudioSettings
    var assertionCount = 0

    func expect(_ condition: @autoclosure () -> Bool, _ message: String = "", line: UInt = #line) {
        assertionCount += 1
        precondition(condition(), message.isEmpty ? "UIP4AudioSettingsTests failed at line \(line)" : "\(message) (line \(line))")
    }

    // 1. A01 <-> D05 mutual exclusion & quick audio tab mode
    do {
        typealias V = M.AudioDeckVisibilityPolicy
        expect(V.shouldShowDisplayHardwareVolume(showAudioMixerInPanel: false, monitorSupportsAudio: true))
        expect(!V.shouldShowDisplayHardwareVolume(showAudioMixerInPanel: true, monitorSupportsAudio: true))
        expect(!V.shouldShowDisplayHardwareVolume(showAudioMixerInPanel: false, monitorSupportsAudio: false))
        expect(!V.shouldShowDisplayHardwareVolume(showAudioMixerInPanel: true, monitorSupportsAudio: false))
        expect(V.quickAudioTabMode(showAudioMixerInPanel: false, hasOnlineOutputs: true) == .hiddenCardRecovery)
        expect(V.quickAudioTabMode(showAudioMixerInPanel: false, hasOnlineOutputs: false) == .hiddenCardRecovery)
        expect(V.quickAudioTabMode(showAudioMixerInPanel: true, hasOnlineOutputs: false) == .noDevices)
        expect(V.quickAudioTabMode(showAudioMixerInPanel: true, hasOnlineOutputs: true) == .activeDeck)
        expect(!V.stopsAudioSessionWhenHidden(showAudioMixerInPanel: false))

        let resolved = V.resolve(showAudioMixerInPanel: false, monitorSupportsAudio: true, hasOnlineOutputs: true)
        expect(resolved.showDisplayHardwareVolume)
        expect(resolved.quickTabState == .hiddenCardRecovery)
        expect(!resolved.stopsAudioSessionOnHide)
    }

    // 2. Audio-03 gesture machine (3.9pt mute, 4.0pt drag, drag-back no mute, captureLost, resignKey, wheel disabled, defer rebuild)
    do {
        typealias G = M.AudioMixerGestureMachine
        expect(G.horizontalDragThresholdPt == 4.0)
        expect(!G.allowsScrollWheel)
        expect(!G.shouldConsumeScrollWheel())

        // 3.9pt move then release -> toggleMute
        var g = G()
        expect(g.phase == .idle && !g.isDragging && !g.shouldDeferDestructiveRebuild)
        g.pointerDown(startX: 100.0, initialValue: 50)
        expect(g.phase == .pressing(startX: 100.0))
        expect(g.pointerMoved(x: 103.9, proposedValue: 55) == .none)
        expect(g.phase == .pressing(startX: 100.0) && !g.isDragging)
        expect(g.pointerUp(x: 103.9) == .toggleMute)
        expect(g.phase == .idle)

        // Exact 4.0pt move enters dragging and defers destructive rebuild
        g.pointerDown(startX: 100.0, initialValue: 40)
        expect(g.pointerMoved(x: 104.0, proposedValue: 44) == .startedDrag(value: 44))
        expect(g.isDragging && g.shouldDeferDestructiveRebuild)
        expect(g.phase == .dragging(startX: 100.0, initialValue: 40, currentValue: 44))

        // Dragging back within < 4.0pt (0pt delta) and releasing commits volume, NEVER toggles mute
        expect(g.pointerMoved(x: 100.0, proposedValue: 40) == .updatedDrag(value: 40))
        expect(g.isDragging)
        expect(g.pointerUp(x: 100.0) == .commitVolume(40))
        expect(g.phase == .idle && !g.isDragging && !g.shouldDeferDestructiveRebuild)

        // Dragging left by -4.0pt also enters dragging and clamps out-of-range values
        g.pointerDown(startX: 50.0, initialValue: 10)
        expect(g.pointerMoved(x: 46.0, proposedValue: -20) == .startedDrag(value: 0))
        expect(g.pointerMoved(x: 180.0, proposedValue: 140) == .updatedDrag(value: 100))
        expect(g.pointerUp(x: 50.5) == .commitVolume(100))

        // captureLost / windowDidResignKey / cancel reset to idle without mute toggle
        g.pointerDown(startX: 20.0, initialValue: 60)
        expect(g.captureLost() == .cancelled)
        expect(g.phase == .idle && !g.isDragging)

        g.pointerDown(startX: 20.0, initialValue: 60)
        expect(g.pointerMoved(x: 40.0, proposedValue: 75) == .startedDrag(value: 75))
        expect(g.windowDidResignKey() == .cancelled)
        expect(g.phase == .idle && !g.isDragging && !g.shouldDeferDestructiveRebuild)

        g.pointerDown(startX: 20.0, initialValue: 60)
        expect(g.cancel() == .cancelled)
        expect(g.phase == .idle)

        // Coalesced pointerUp at >= 4.0pt without intermediate pointerMoved must NOT toggle mute
        g.pointerDown(startX: 10.0, initialValue: 35)
        expect(g.pointerUp(x: 14.0) == .commitVolume(35))
        expect(g.phase == .idle)
    }

    // 3. AudioVolumeKind semantic separation
    do {
        expect(M.AudioVolumeKind.allCases.count == 6)
        expect(M.AudioVolumeKind.masterOutput.isWritable)
        expect(M.AudioVolumeKind.monitorHardwareDdc.isWritable)
        expect(M.AudioVolumeKind.hostSourceRatio.isWritable)
        expect(M.AudioVolumeKind.outputDeviceVolume.isWritable)
        expect(M.AudioVolumeKind.microphoneGain.isWritable)
        expect(!M.AudioVolumeKind.effectiveOutputLevelReadOnly.isWritable)
        expect(!M.AudioVolumeKind.masterOutput.allowsScrollWheel)
        expect(!M.AudioVolumeKind.hostSourceRatio.allowsScrollWheel)
        expect(!M.AudioVolumeKind.outputDeviceVolume.allowsScrollWheel)
        expect(!M.AudioVolumeKind.microphoneGain.allowsScrollWheel)
        expect(!M.AudioVolumeKind.effectiveOutputLevelReadOnly.allowsScrollWheel)
        expect(M.AudioVolumeKind.monitorHardwareDdc.allowsScrollWheel)
        expect(Set(M.AudioVolumeKind.allCases.map(\.label)).count == 6)
    }

    // 4. Audio-02 / 04 / 05 / 06 stable identity, disambiguation, matrix a11y, dial G10 isolation & +/-1% step
    do {
        typealias R = M.AudioRouteCommandIdentity
        expect(R.validate(hostId: "", outputEndpointId: "out-1") == nil)
        expect(R.validate(hostId: "host-1", outputEndpointId: "  ") == nil)
        expect(R.makeRouteCommand(hostId: "", outputEndpointId: "out-1", connected: true) == nil)
        let cmd = R.makeRouteCommand(hostId: "host-mac", outputEndpointId: "host-win::hdmi-1", connected: true)
        expect(cmd?.identity.hostId == "host-mac")
        expect(cmd?.identity.outputEndpointId == "host-win::hdmi-1")
        expect(cmd?.connected == true)

        // Disambiguate duplicate device display names using owner host name
        let endpoints = [
            R.NamedEndpointDescriptor(id: "h1::airpods", hostId: "h1", hostDisplayName: "MacBook", deviceDisplayName: "AirPods Pro"),
            R.NamedEndpointDescriptor(id: "h2::airpods", hostId: "h2", hostDisplayName: "Windows", deviceDisplayName: "AirPods Pro"),
            R.NamedEndpointDescriptor(id: "h1::desk", hostId: "h1", hostDisplayName: "MacBook", deviceDisplayName: "Redmi 27U")
        ]
        let labels = R.disambiguatedDisplayLabels(for: endpoints)
        expect(labels["h1::airpods"] == "AirPods Pro（MacBook）")
        expect(labels["h2::airpods"] == "AirPods Pro（Windows）")
        expect(labels["h1::desk"] == "Redmi 27U")

        // All 4 matrix states produce explicit accessible labels with both endpoints and status
        expect(R.MatrixCellState.allCases.count == 4)
        for cellState in R.MatrixCellState.allCases {
            let text = R.matrixAccessibilityLabel(hostName: "MacBook", outputName: "Redmi 27U", state: cellState)
            expect(text.contains("MacBook") && text.contains("Redmi 27U") && text.contains(cellState.statusLabel))
        }
        expect(!R.MatrixCellState.disconnected.isConnected)
        expect(R.MatrixCellState.connected.isConnected)
        expect(R.MatrixCellState.connectedMuted.isConnected)
        expect(!R.MatrixCellState.pending.isConnected)

        // G10 window-scoped dial instance isolation & +/-1% clamping
        let quickDial = R.DialInstanceKey(windowId: "quick-panel", outputEndpointId: "h1::out", part: "volume-ring")
        let centerDial = R.DialInstanceKey(windowId: "control-center", outputEndpointId: "h1::out", part: "volume-ring")
        expect(quickDial.isValid && centerDial.isValid)
        expect(quickDial != centerDial)
        expect(quickDial.compositeKey != centerDial.compositeKey)
        expect(!R.DialInstanceKey.allowsScrollWheel)
        expect(R.stepDialVolume(current: 0, delta: -1) == 0)
        expect(R.stepDialVolume(current: 100, delta: 1) == 100)
        expect(R.stepDialVolumeOnePercent(current: 42, increase: true) == 43)
        expect(R.stepDialVolumeOnePercent(current: 42, increase: false) == 41)
        let rot = R.rotateDial(current: 50, delta: 3)
        expect(rot.volume == 53 && !rot.emitsMuteToggle)

        // View mode switching emits zero audio commands and stays decoupled from Shell-07 global theme
        let plan = R.planViewModeSwitch(from: .tape, to: .matrix)
        expect(plan.previousMode == .tape && plan.nextMode == .matrix)
        expect(!plan.emitsAudioCommands && !plan.recreatesAudioSession && !plan.affectsGlobalTheme)
    }

    // 5. Audio-07 (A10 / A11, G03): mic selection vs capture & no authorization inheritance on replacement host
    do {
        typealias Mic = M.AudioMicDispatchPolicy
        let selection = Mic.MicCaptureSelectionState(
            selectedMicId: "h1::mic-a",
            activelyCapturingMicId: "h1::mic-b",
            authorizedReceiverHostIds: ["host-old"]
        )
        expect(!selection.isSelectedMicCapturing)
        expect(selection.hasSelectionWithoutCapture)

        let aligned = Mic.MicCaptureSelectionState(
            selectedMicId: "h1::mic-a",
            activelyCapturingMicId: "h1::mic-a",
            authorizedReceiverHostIds: ["host-old"]
        )
        expect(aligned.isSelectedMicCapturing && !aligned.hasSelectionWithoutCapture)

        // Authorized host "host-old" went offline; new replacement "host-new" sits at index 0
        let hosts = [
            Mic.MicReceiverHost(hostId: "host-new", hostName: "ReplacementPC", isOnline: true),
            Mic.MicReceiverHost(hostId: "host-old", hostName: "OldPC", isOnline: false),
            Mic.MicReceiverHost(hostId: "host-peer", hostName: "StudioMac", isOnline: true)
        ]
        let rec = Mic.reconcileReceivers(
            authorized: ["host-old", "host-peer"],
            onlineHosts: hosts
        )
        expect(rec.activeSendingHostIds == ["host-peer"])
        expect(rec.offlineSuspendedHostIds == ["host-old"])
        expect(rec.unauthorizedOnlineHostIds == ["host-new"])
        expect(rec.preservedAuthorizedHostIds == ["host-old", "host-peer"])
        expect(!rec.didReassignToReplacementHost)
    }

    // 6. Audio-08 (A12 / A13 / A14): AEC pref vs running, virtual mic click != ready, volume key takeover
    do {
        typealias Diag = M.AudioPreferenceDiagnostics
        let aecHeadphones = Diag.AecStatusPresentation(autoEnablePref: true, isCurrentlyRunning: false, outputPath: .headphones)
        expect(aecHeadphones.showsPreferenceRunningMismatch)
        expect(aecHeadphones.statusLabel.contains("耳机") && aecHeadphones.statusLabel.contains("未运行"))

        let aecActive = Diag.AecStatusPresentation(autoEnablePref: true, isCurrentlyRunning: true, outputPath: .loudspeaker)
        expect(!aecActive.showsPreferenceRunningMismatch)
        expect(aecActive.statusLabel.contains("运行中"))

        let aecDisabled = Diag.AecStatusPresentation(autoEnablePref: false, isCurrentlyRunning: false, outputPath: .loudspeaker)
        expect(!aecDisabled.showsPreferenceRunningMismatch)
        expect(aecDisabled.statusLabel.contains("已关闭"))

        var driver = Diag.VirtualMicDriverPresentation(state: .missing)
        driver.markGetDriverClicked()
        expect(driver.didOpenDriverGuide)
        expect(driver.state == .missing, "Clicking get driver must never mark driver ready")
        driver.applyRecheckReadback(isInstalled: false)
        expect(driver.state == .missing)
        driver.applyRecheckReadback(isInstalled: true)
        expect(driver.state == .ready)

        let blockedTakeover = Diag.VolumeKeyTakeoverPresentation.resolve(
            takeoverEnabledPref: true,
            accessibilityGranted: false,
            targetDescription: "Redmi 27U"
        )
        expect(!blockedTakeover.isEffectivelyActive && blockedTakeover.needsAccessibilityPermission)
        expect(blockedTakeover.optionFallbackHint.contains("Option"))

        let activeTakeover = Diag.VolumeKeyTakeoverPresentation.resolve(
            takeoverEnabledPref: true,
            accessibilityGranted: true,
            targetDescription: "Redmi 27U"
        )
        expect(activeTakeover.isEffectivelyActive && !activeTakeover.needsAccessibilityPermission)
        expect(activeTakeover.statusLabel.contains("Redmi 27U"))
    }

    // 7. D14 AudioD14SyncSlot forward-looking optional metadata
    do {
        typealias Slot = M.AudioD14SyncSlot
        let empty = Slot.OutputSyncSlot.empty
        expect(!empty.hasVisibleMetadata)
        expect(empty.formattedLatencyOffset == nil)

        let withOffset = Slot.OutputSyncSlot(latencyOffsetMs: 35)
        expect(withOffset.hasVisibleMetadata)
        expect(withOffset.formattedLatencyOffset == "+35 ms")

        let withNegativeOffset = Slot.OutputSyncSlot(latencyOffsetMs: -12, bluetoothCalibrationState: .calibrated, syncBadge: .sync)
        expect(withNegativeOffset.hasVisibleMetadata)
        expect(withNegativeOffset.formattedLatencyOffset == "-12 ms")
        expect(withNegativeOffset.bluetoothCalibrationState == .calibrated)
        expect(withNegativeOffset.syncBadge == .sync)

        let badgeOnly = Slot.OutputSyncSlot(syncBadge: .solo)
        expect(badgeOnly.hasVisibleMetadata)
    }

    // 8. Audio-09 HUD read-only & speaker guard persistence
    do {
        typealias Hud = M.AudioHudPresentation
        let guarded = Hud.make(
            targetLabel: "MacBook",
            feedback: .speakerGuardProtected(disconnectedDeviceName: "AirPods Pro")
        )
        expect(guarded.isSpeakerGuardProtected)
        expect(!guarded.canEmitUnmuteCommand)
        expect(!guarded.canMutateDisplayTopology)
        expect(!guarded.stealsFocus)

        // Switching pages or theme redraw with updated brightness feedback must preserve speaker guard
        let refreshed = Hud.preservingGuardOnPresentationRefresh(
            guarded,
            updatedFeedback: .brightness(percent: 55)
        )
        expect(refreshed.isSpeakerGuardProtected)
        expect(refreshed.guardReason == guarded.guardReason)
        expect(!refreshed.canEmitUnmuteCommand && !refreshed.canMutateDisplayTopology)

        let countdown = Hud.make(
            targetLabel: "Redmi 27U",
            feedback: .screenOffHoldCountdown(remainingSeconds: 5.0, totalSeconds: 3.0)
        )
        expect(countdown.feedback == .screenOffHoldCountdown(remainingSeconds: 3.0, totalSeconds: 3.0))
        expect(!countdown.canEmitUnmuteCommand && !countdown.canMutateDisplayTopology)

        let cleared = Hud.clearSpeakerGuardExplicitly(refreshed)
        expect(!cleared.isSpeakerGuardProtected && cleared.guardReason == nil)
    }

    // 9. System-01 Permissions (macOS 27+ wording, no cold-start storm, recheck without prompt, return route)
    do {
        typealias P = M.SystemPermissionsModel
        let origin = UITransition.Route(page: .keys)
        var guide = P.GuideState.make(
            accessibility: .notRequested,
            localNetwork: .restricted,
            bluetooth: .granted,
            returnRoute: origin
        )
        expect(guide.items.count == 3)
        expect(!guide.autoPromptAllOnColdStart)
        expect(guide.item(for: .accessibility)?.title == "辅助功能（设备控制和数据访问）")
        expect(guide.pendingCount == 2 && !guide.allGranted)
        expect(guide.items.allSatisfy { !$0.recheckPromptsSystemDialog })

        expect(guide.deferForNow() == .deferLater && guide.deferredByUser)
        expect(guide.recheck(accessibility: .granted, localNetwork: .granted, bluetooth: .granted) == .recheckWithoutPrompt)
        expect(!guide.lastRecheckPromptedSystem && guide.allGranted && guide.pendingCount == 0)
        expect(guide.returnAction() == .returnToSource(origin))
    }

    // 10. System-02 Startup prefs (readback authoritative over optimistic UI, Dock hidden keeps menu bar hint)
    do {
        typealias St = M.SystemStartupPrefsModel
        var prefs = St.fromLaunchAtLoginStatus(.notRegistered, showDockIcon: true)
        expect(!prefs.readbackEnabled && !prefs.requiresApproval)

        prefs.beginWrite()
        expect(prefs.isReadbackPending)
        prefs.applyWriteFailure(actualReadbackEnabled: false, actualRequiresApproval: false, errorMessage: "注册被系统拒绝")
        expect(!prefs.isReadbackPending && !prefs.readbackEnabled && prefs.lastErrorMessage == "注册被系统拒绝")

        prefs.applyReadback(enabled: false, requiresApproval: true)
        expect(!prefs.readbackEnabled && prefs.requiresApproval)
        expect(prefs.statusLabel.contains("批准"))

        prefs.setDockIconVisible(false)
        expect(!prefs.showDockIcon && prefs.menuBarEntryAlwaysRemainsAccessible)
        expect(prefs.menuBarEntryHint.contains("菜单栏"))
    }

    // 11. System-03 Brightness key target (offline fixed target preserved, no hotkey recording, S06 summary)
    do {
        typealias Bk = M.SystemBrightnessKeyModel
        expect(!Bk.supportsCustomBrightnessHotkeyRecording)
        expect(Bk.screenOffRuleSummary.clampMinimumWhileDimming == 1)
        expect(Bk.screenOffRuleSummary.holdDurationSeconds == 3.0)
        expect(Bk.screenOffRuleSummary.screenOffLevel == 0)
        expect(Bk.screenOffRuleSummary.wakeLevel == 10)
        expect(Bk.screenOffRuleSummary.text.contains("3 秒"))

        let fixedMode = Bk.TargetMode.fixedDisplay(id: "external:SAVED-1", cachedName: "Desk 4K")
        let onlineOnlyOther = [Bk.OnlineDisplayRef(id: "external:OTHER-2", name: "Side Monitor")]
        let resolvedOffline = Bk.resolveTargetDisplay(mode: fixedMode, onlineDisplays: onlineOnlyOther)
        expect(resolvedOffline == .offlinePreserved(savedId: "external:SAVED-1", displayName: "Desk 4K"))
        expect(resolvedOffline.preservesSavedConfiguration)
        // Original mode remains untouched
        expect(fixedMode == .fixedDisplay(id: "external:SAVED-1", cachedName: "Desk 4K"))

        let resolvedOnline = Bk.resolveTargetDisplay(
            mode: fixedMode,
            onlineDisplays: [Bk.OnlineDisplayRef(id: "external:SAVED-1", name: "Desk 4K")]
        )
        expect(resolvedOnline == .active(id: "external:SAVED-1", name: "Desk 4K"))
        expect(Bk.resolveTargetDisplay(mode: .cursor, onlineDisplays: []) == .followCursor)
        expect(Bk.resolveTargetDisplay(mode: .selected, onlineDisplays: []) == .followSelected)
    }

    // 12. System-04 Update phase capabilities & S10 signature degradation decision
    do {
        typealias Up = M.SystemUpdatePresentation
        let releaseURL = URL(string: "https://github.com/mokeryes/MiDisplay/releases/tag/v9.9.9")!

        // Downloading at 100% is cancellable and NOT yet verified
        let downloading100 = Up.capabilities(for: .downloading(version: "9.9.9", progress: 1.0))
        expect(downloading100.canCancel && downloading100.showsCancelButton)
        expect(!downloading100.isVerified)
        expect(downloading100.progressPercent == 100)

        // NaN download progress clamps safely to 0%
        let downloadingNaN = Up.capabilities(for: .downloading(version: "9.9.9", progress: .nan))
        expect(downloadingNaN.progressPercent == 0 && downloadingNaN.canCancel)

        // Verifying is NOT cancellable and NOT yet verified
        let verifying = Up.capabilities(for: .verifying(version: "9.9.9"))
        expect(!verifying.canCancel && !verifying.showsCancelButton && !verifying.isVerified)

        // Installing is NOT cancellable, hides cancel button, and restores soft-off displays before exit
        let installing = Up.capabilities(for: .installing(version: "9.9.9"))
        expect(!installing.canCancel && !installing.showsCancelButton)
        expect(installing.isVerified && installing.restoresSoftOffBeforeExit)

        // Failed keeps retry and manual download link
        let failed = Up.capabilities(for: .failed(message: "网络断开", manualDownloadURL: releaseURL))
        expect(failed.canCheck && failed.canStartUpdate && !failed.canCancel)
        expect(failed.showsManualDownloadLink && failed.manualDownloadURL == releaseURL)

        // S10 signature degradation: Apple Team -> ad-hoc requires native confirmation; cancel returns to .available
        let degraded = Up.SignatureDegradationDecision.evaluate(
            current: .appleTeam(teamID: "TEAM123456"),
            incoming: .adHoc,
            version: "9.9.9",
            releasePageURL: releaseURL
        )
        expect(degraded.requiresNativeConfirmation && !degraded.shouldProceedInstall)
        expect(degraded.warningReason != nil)
        if case .awaitingSignatureConfirm(let ver, _) = degraded.nextPhase {
            expect(ver == "9.9.9")
        } else {
            expect(false, "Expected .awaitingSignatureConfirm")
        }

        let cancelled = Up.SignatureDegradationDecision.resolveUserResponse(
            confirmed: false,
            version: "9.9.9",
            releasePageURL: releaseURL
        )
        expect(!cancelled.shouldProceedInstall)
        expect(cancelled.nextPhase == .available(version: "9.9.9", releasePageURL: releaseURL))

        let confirmed = Up.SignatureDegradationDecision.resolveUserResponse(
            confirmed: true,
            version: "9.9.9",
            releasePageURL: releaseURL
        )
        expect(confirmed.shouldProceedInstall && confirmed.nextPhase == .installing(version: "9.9.9"))

        // Same team signature proceeds directly without warning dialog
        let preserved = Up.SignatureDegradationDecision.evaluate(
            current: .appleTeam(teamID: "TEAM123456"),
            incoming: .appleTeam(teamID: "TEAM123456"),
            version: "9.9.9",
            releasePageURL: releaseURL
        )
        expect(!preserved.requiresNativeConfirmation && preserved.shouldProceedInstall)
        expect(preserved.nextPhase == .installing(version: "9.9.9"))
    }

    // 13. System-05 Diagnostics (clear two-step cancel, export cancelled vs failed, separation from D27)
    do {
        typealias D = M.SystemDiagnosticsModel
        var diag = D.State(logSizeBytes: 2 * 1024 * 1024, verboseLoggingEnabled: false)
        expect(diag.formattedLogSize == "2.0 MB")

        // Confirm without prior requestClear must do nothing
        expect(!diag.confirmClear())
        expect(diag.clearExecutionCount == 0 && diag.logSizeBytes == 2 * 1024 * 1024)

        // Request clear then cancel -> NEVER clears
        diag.requestClear()
        expect(diag.clearState == .awaitingConfirmation)
        diag.cancelClear()
        expect(diag.clearState == .idle && diag.clearExecutionCount == 0 && diag.logSizeBytes == 2 * 1024 * 1024)

        // Export cancelled vs failed vs exported
        diag.recordExportResult(.cancelled)
        let cancelledResult = diag.exportResult
        diag.recordExportResult(.failed("磁盘空间不足"))
        let failedResult = diag.exportResult
        expect(cancelledResult != failedResult)
        expect(cancelledResult.statusLabel.contains("取消"))
        expect(failedResult.statusLabel.contains("磁盘空间不足"))
        diag.recordExportResult(.exported("/tmp/midisplay.log"))
        expect(diag.exportResult == .exported("/tmp/midisplay.log"))

        // Confirm while awaiting confirmation executes exactly once
        diag.requestClear()
        expect(diag.confirmClear())
        expect(diag.clearState == .confirmedCleared && diag.clearExecutionCount == 1 && diag.logSizeBytes == 0)
        expect(!diag.confirmClear())
        diag.acknowledgeCleared()
        expect(diag.clearState == .idle)

        // Strict separation between S11 diagnostics logs and D27 compatibility report
        expect(D.DiagnosticDomainAction.generateCompatibilityReport.isCompatibilityReportD27)
        expect(!D.DiagnosticDomainAction.generateCompatibilityReport.isDiagnosticLogS11)
        expect(D.DiagnosticDomainAction.exportDiagnosticsLog.isDiagnosticLogS11)
        expect(D.DiagnosticDomainAction.openLogsDirectory.isDiagnosticLogS11)
        expect(D.DiagnosticDomainAction.requestClearLogs.isDiagnosticLogS11)
    }

    // 14. Wave 4 L4 Audit Regression Checks (P1-01, P1-02, P1-03, P1-06, P2-02)
    do {
        // P1-06: isMicActivelyCapturing aligns strictly with real pipeline consumers
        typealias Mic = M.AudioMicDispatchPolicy

        // Single Mac with NO virtual mic driver and NO connected peer -> NOT actively capturing
        expect(!Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: "mac-local:mic-1",
            micIsOnline: true,
            micMuted: false,
            isLocalMic: true,
            localReceivesMic: true,
            localVirtualMicAvailable: false,
            peerConnected: false,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: false,
            connectedPeerReceivesMic: false
        ))

        // Single Mac WITH virtual mic driver and localReceivesMic -> actively capturing
        expect(Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: "mac-local:mic-1",
            micIsOnline: true,
            micMuted: false,
            isLocalMic: true,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: false,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: false,
            connectedPeerReceivesMic: false
        ))

        // Local mic muted or offline -> NEVER capturing
        expect(!Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: "mac-local:mic-1",
            micIsOnline: true,
            micMuted: true,
            isLocalMic: true,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: true,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: true,
            connectedPeerReceivesMic: true
        ))
        expect(!Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: "mac-local:mic-1",
            micIsOnline: false,
            micMuted: false,
            isLocalMic: true,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: true,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: true,
            connectedPeerReceivesMic: true
        ))

        // Local mic without virtual mic, but connected peer subscribes/receives -> capturing
        expect(Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: "mac-local:mic-1",
            micIsOnline: true,
            micMuted: false,
            isLocalMic: true,
            localReceivesMic: false,
            localVirtualMicAvailable: false,
            peerConnected: true,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: true,
            connectedPeerReceivesMic: false
        ))

        // Remote mic when owning peer disconnected -> NOT capturing
        expect(!Mic.isMicActivelyCapturing(
            micGlobalId: "win-peer:mic-9",
            activeMicGlobalId: "win-peer:mic-9",
            micIsOnline: true,
            micMuted: false,
            isLocalMic: false,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: false,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: false,
            connectedPeerReceivesMic: false
        ))

        // Remote mic when owning peer connected and local virtual mic receives -> capturing
        expect(Mic.isMicActivelyCapturing(
            micGlobalId: "win-peer:mic-9",
            activeMicGlobalId: "win-peer:mic-9",
            micIsOnline: true,
            micMuted: false,
            isLocalMic: false,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: true,
            owningPeerConnected: true,
            remoteSubscribedActiveMic: false,
            connectedPeerReceivesMic: false
        ))

        // Active mic nil -> never falls back to another mic
        expect(!Mic.isMicActivelyCapturing(
            micGlobalId: "mac-local:mic-1",
            activeMicGlobalId: nil,
            micIsOnline: true,
            micMuted: false,
            isLocalMic: true,
            localReceivesMic: true,
            localVirtualMicAvailable: true,
            peerConnected: false,
            owningPeerConnected: false,
            remoteSubscribedActiveMic: false,
            connectedPeerReceivesMic: false
        ))

        // Offline paired peer appears in offlineSuspendedHostIds without reassignment
        let rec = Mic.reconcileReceivers(
            authorized: ["mac-local", "win-paired-offline"],
            onlineHosts: [
                Mic.MicReceiverHost(hostId: "mac-local", hostName: "MacBook Pro", isOnline: true),
                Mic.MicReceiverHost(hostId: "win-paired-offline", hostName: "Windows PC", isOnline: false),
            ]
        )
        expect(rec.activeSendingHostIds == ["mac-local"])
        expect(rec.offlineSuspendedHostIds == ["win-paired-offline"])
        expect(!rec.didReassignToReplacementHost)

        // P1-02: deterministic stable external display UUID matching ExternalDisplayController
        let uuidA1 = M.SystemBrightnessKeyModel.stableExternalDisplayUUID(for: "ddc:dell:u2723qe:sn12345")
        let uuidA2 = M.SystemBrightnessKeyModel.stableExternalDisplayUUID(for: "ddc:dell:u2723qe:sn12345")
        let uuidB = M.SystemBrightnessKeyModel.stableExternalDisplayUUID(for: "ddc:lg:27up850:sn99999")
        expect(uuidA1 == uuidA2)
        expect(uuidA1 != uuidB)

        // P1-03: cancelling a subsequent export replaces previous exported result
        var diag = M.SystemDiagnosticsModel.State()
        diag.recordExportResult(.exported("MiDisplay-Diagnostic-1.log"))
        expect(diag.exportResult == .exported("MiDisplay-Diagnostic-1.log"))
        diag.recordExportResult(.cancelled)
        expect(diag.exportResult == .cancelled)
        expect(diag.exportResult.statusLabel == "已取消导出")

        // P2-02: Batch 6 disabled keeps display hardware volume visible even when showAudioMixerInPanel is true
        expect(!M.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
            showAudioMixerInPanel: true,
            isAudioPagesEnabled: false
        ))
        expect(M.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
            showAudioMixerInPanel: true,
            isAudioPagesEnabled: true
        ))
        expect(!M.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
            showAudioMixerInPanel: false,
            isAudioPagesEnabled: true
        ))

        // P1-01: resign-key during press or drag returns .cancelled and subsequent release is .none
        var gm = M.AudioMixerGestureMachine()
        gm.pointerDown(startX: 20, initialValue: 50)
        expect(gm.windowDidResignKey() == .cancelled)
        expect(gm.pointerUp(x: 20) == .none)

        gm.pointerDown(startX: 20, initialValue: 50)
        if case .startedDrag = gm.pointerMoved(x: 40, trackWidthPt: 100) {
            expect(gm.isDragging)
        } else {
            expect(false, "Expected drag start")
        }
        expect(gm.windowDidResignKey() == .cancelled)
        expect(!gm.isDragging)
        expect(gm.pointerUp(x: 21) == .none)
    }

    print("UIP4AudioSettings Swift tests passed (\(assertionCount) assertions)")
}
