import Foundation

// Pure-Foundation domain models, policies, and deterministic state machines for UI P4c:
// - M6 Audio Routing & Mixing (A01-A15, Audio-01..09, D14 forward-looking sync slot)
// - M7 General Settings, Permissions, Updates, Diagnostics & HUD (S01-S11, System-01..05)
// Zero AppKit or SwiftUI dependencies so ./test.sh compiles cleanly for macOS 13+ arm64/x86_64.
enum UIP4AudioSettings {
    // MARK: - 1. M6 Audio Models (A01-A15 / Audio-01..09)

    /// A01 <-> D05 mutual exclusion and Quick Audio tab visibility policy.
    /// Hiding the audio mixer card restores monitor hardware volume (D05) when supported
    /// and never stops the underlying audio session.
    enum AudioDeckVisibilityPolicy {
        enum QuickAudioTabState: Equatable, Sendable {
            case hiddenCardRecovery
            case noDevices
            case activeDeck
        }

        struct DeckVisibilityState: Equatable, Sendable {
            let showAudioMixerInPanel: Bool
            let showDisplayHardwareVolume: Bool
            let quickTabState: QuickAudioTabState
            let stopsAudioSessionOnHide: Bool
        }

        static func shouldShowDisplayHardwareVolume(
            showAudioMixerInPanel: Bool,
            monitorSupportsAudio: Bool
        ) -> Bool {
            !showAudioMixerInPanel && monitorSupportsAudio
        }

        /// Batch-gated variant: hiding display hardware volume (D05) is only valid when the
        /// Batch 6 audio mixer surfaces are actually enabled; otherwise D05 stays visible.
        static func shouldHideDisplayHardwareVolume(
            showAudioMixerInPanel: Bool,
            isAudioPagesEnabled: Bool
        ) -> Bool {
            showAudioMixerInPanel && isAudioPagesEnabled
        }

        static func quickAudioTabMode(
            showAudioMixerInPanel: Bool,
            hasOnlineOutputs: Bool
        ) -> QuickAudioTabState {
            guard showAudioMixerInPanel else {
                return .hiddenCardRecovery
            }
            return hasOnlineOutputs ? .activeDeck : .noDevices
        }

        static func stopsAudioSessionWhenHidden(showAudioMixerInPanel: Bool) -> Bool {
            _ = showAudioMixerInPanel
            return false
        }

        static func resolve(
            showAudioMixerInPanel: Bool,
            monitorSupportsAudio: Bool,
            hasOnlineOutputs: Bool
        ) -> DeckVisibilityState {
            DeckVisibilityState(
                showAudioMixerInPanel: showAudioMixerInPanel,
                showDisplayHardwareVolume: shouldShowDisplayHardwareVolume(
                    showAudioMixerInPanel: showAudioMixerInPanel,
                    monitorSupportsAudio: monitorSupportsAudio
                ),
                quickTabState: quickAudioTabMode(
                    showAudioMixerInPanel: showAudioMixerInPanel,
                    hasOnlineOutputs: hasOnlineOutputs
                ),
                stopsAudioSessionOnHide: stopsAudioSessionWhenHidden(
                    showAudioMixerInPanel: showAudioMixerInPanel
                )
            )
        }
    }

    /// Audio-03 fader/tile pointer gesture state machine (COMPONENTS.md §4.2 / §4.3):
    /// - Horizontal displacement < 4.0 pt released normally -> `.toggleMute`
    /// - Horizontal displacement >= 4.0 pt enters `.dragging`; even if dragged back near startX (< 4.0 pt),
    ///   release NEVER emits `.toggleMute` and only returns `.commitVolume(Int)`.
    /// - `cancel()`, `captureLost()`, and `windowDidResignKey()` reset immediately to `.idle` with `.cancelled`
    ///   and never emit a mute toggle.
    /// - Scroll wheel is unconditionally disabled on mixer controls.
    struct AudioMixerGestureMachine: Equatable, Sendable {
        static let horizontalDragThresholdPt: Double = 4.0
        static let allowsScrollWheel: Bool = false

        enum Phase: Equatable, Sendable {
            case idle
            case pressing(startX: Double)
            case dragging(startX: Double, initialValue: Int, currentValue: Int)
        }

        enum Outcome: Equatable, Sendable {
            case none
            case startedDrag(value: Int)
            case updatedDrag(value: Int)
            case toggleMute
            case commitVolume(Int)
            case cancelled
        }

        private(set) var phase: Phase = .idle
        private var pressedInitialValue: Int = 0

        var isDragging: Bool {
            if case .dragging = phase {
                return true
            }
            return false
        }

        /// Appearance / theme destructive rebuilds must defer while actively dragging.
        var shouldDeferDestructiveRebuild: Bool {
            isDragging
        }

        static func clampVolume(_ value: Int) -> Int {
            max(0, min(100, value))
        }

        static func shouldConsumeScrollWheel() -> Bool {
            allowsScrollWheel
        }

        mutating func pointerDown(startX: Double, initialValue: Int = 0) {
            let safeX = startX.isFinite ? startX : 0.0
            pressedInitialValue = Self.clampVolume(initialValue)
            phase = .pressing(startX: safeX)
        }

        mutating func pointerMoved(
            x: Double,
            trackWidthPt: Double = 120.0,
            proposedValue: Int? = nil
        ) -> Outcome {
            guard x.isFinite else { return .none }
            let safeWidth = (trackWidthPt.isFinite && trackWidthPt > 1.0) ? trackWidthPt : 1.0

            switch phase {
            case .idle:
                return .none

            case .pressing(let startX):
                let deltaX = x - startX
                guard abs(deltaX) >= Self.horizontalDragThresholdPt else {
                    return .none
                }
                let nextValue = resolveValue(
                    initialValue: pressedInitialValue,
                    deltaX: deltaX,
                    trackWidthPt: safeWidth,
                    proposedValue: proposedValue
                )
                phase = .dragging(
                    startX: startX,
                    initialValue: pressedInitialValue,
                    currentValue: nextValue
                )
                return .startedDrag(value: nextValue)

            case .dragging(let startX, let initialValue, let currentValue):
                let deltaX = x - startX
                let nextValue = resolveValue(
                    initialValue: initialValue,
                    deltaX: deltaX,
                    trackWidthPt: safeWidth,
                    proposedValue: proposedValue
                )
                phase = .dragging(
                    startX: startX,
                    initialValue: initialValue,
                    currentValue: nextValue
                )
                return nextValue == currentValue ? .none : .updatedDrag(value: nextValue)
            }
        }

        mutating func pointerUp(x: Double? = nil) -> Outcome {
            switch phase {
            case .idle:
                return .none

            case .pressing(let startX):
                let initial = pressedInitialValue
                phase = .idle
                pressedInitialValue = 0
                if let releaseX = x, releaseX.isFinite,
                   abs(releaseX - startX) >= Self.horizontalDragThresholdPt {
                    // Coalesced pointer movement crossed drag threshold before pointerUp: do not toggle mute.
                    return .commitVolume(initial)
                }
                return .toggleMute

            case .dragging(_, _, let currentValue):
                // Once dragging began, releasing anywhere (even back at < 4.0 pt) commits and never toggles mute.
                phase = .idle
                pressedInitialValue = 0
                return .commitVolume(currentValue)
            }
        }

        mutating func cancel() -> Outcome {
            phase = .idle
            pressedInitialValue = 0
            return .cancelled
        }

        mutating func captureLost() -> Outcome {
            cancel()
        }

        mutating func windowDidResignKey() -> Outcome {
            cancel()
        }

        private func resolveValue(
            initialValue: Int,
            deltaX: Double,
            trackWidthPt: Double,
            proposedValue: Int?
        ) -> Int {
            if let proposedValue {
                return Self.clampVolume(proposedValue)
            }
            let deltaPercent = Int(((deltaX / trackWidthPt) * 100.0).rounded())
            return Self.clampVolume(initialValue + deltaPercent)
        }
    }

    /// Strict semantic separation of volume/level representations across Display and Audio UIs.
    enum AudioVolumeKind: String, CaseIterable, Equatable, Sendable {
        case masterOutput
        case monitorHardwareDdc
        case hostSourceRatio
        case outputDeviceVolume
        case microphoneGain
        case effectiveOutputLevelReadOnly

        var label: String {
            switch self {
            case .masterOutput:
                return "总输出音量"
            case .monitorHardwareDdc:
                return "显示器硬件音量"
            case .hostSourceRatio:
                return "主机音源比例"
            case .outputDeviceVolume:
                return "输出设备音量"
            case .microphoneGain:
                return "麦克风增益"
            case .effectiveOutputLevelReadOnly:
                return "有效输出电平（只读）"
            }
        }

        var isWritable: Bool {
            self != .effectiveOutputLevelReadOnly
        }

        /// Standard Display-02 hardware slider may opt into wheel input; all Audio-01/03/06/07 controls forbid it.
        var allowsScrollWheel: Bool {
            self == .monitorHardwareDdc
        }
    }

    /// Audio-02 / Audio-04 / Audio-05 / Audio-06 stable identity addressing, matrix accessibility,
    /// per-window dial instance keys (G10), and command-free view mode switching.
    enum AudioRouteCommandIdentity {
        struct RouteEndpointIdentity: Equatable, Hashable, Sendable {
            let hostId: String
            let outputEndpointId: String

            init(hostId: String, outputEndpointId: String) {
                self.hostId = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
                self.outputEndpointId = outputEndpointId.trimmingCharacters(in: .whitespacesAndNewlines)
            }

            var isValid: Bool {
                !hostId.isEmpty && !outputEndpointId.isEmpty
            }
        }

        struct RouteToggleCommand: Equatable, Sendable {
            let identity: RouteEndpointIdentity
            let connected: Bool
        }

        enum MatrixCellState: String, CaseIterable, Equatable, Sendable {
            case disconnected
            case connected
            case connectedMuted
            case pending

            var statusLabel: String {
                switch self {
                case .disconnected:
                    return "未连接"
                case .connected:
                    return "已接通"
                case .connectedMuted:
                    return "已接通但静音"
                case .pending:
                    return "确认中"
                }
            }

            var isConnected: Bool {
                self == .connected || self == .connectedMuted
            }
        }

        /// G10: Window-scoped dial identity isolating Quick Panel and Control Center instances.
        struct DialInstanceKey: Equatable, Hashable, Sendable {
            static let allowsScrollWheel: Bool = false

            let windowId: String
            let outputEndpointId: String
            let part: String

            init(windowId: String, outputEndpointId: String, part: String) {
                self.windowId = windowId.trimmingCharacters(in: .whitespacesAndNewlines)
                self.outputEndpointId = outputEndpointId.trimmingCharacters(in: .whitespacesAndNewlines)
                self.part = part.trimmingCharacters(in: .whitespacesAndNewlines)
            }

            var isValid: Bool {
                !windowId.isEmpty && !outputEndpointId.isEmpty && !part.isEmpty
            }

            var compositeKey: String {
                "\(windowId)::\(outputEndpointId)::\(part)"
            }
        }

        struct DialRotateOutcome: Equatable, Sendable {
            let volume: Int
            let emitsMuteToggle: Bool
        }

        struct NamedEndpointDescriptor: Equatable, Identifiable, Sendable {
            let id: String
            let hostId: String
            let hostDisplayName: String
            let deviceDisplayName: String
        }

        struct ViewModeSwitchPlan: Equatable, Sendable {
            let previousMode: AudioRouterViewMode
            let nextMode: AudioRouterViewMode
            let emitsAudioCommands: Bool
            let recreatesAudioSession: Bool
            let affectsGlobalTheme: Bool
        }

        static func validate(hostId: String, outputEndpointId: String) -> RouteEndpointIdentity? {
            let identity = RouteEndpointIdentity(hostId: hostId, outputEndpointId: outputEndpointId)
            return identity.isValid ? identity : nil
        }

        static func makeRouteCommand(
            hostId: String,
            outputEndpointId: String,
            connected: Bool
        ) -> RouteToggleCommand? {
            guard let identity = validate(hostId: hostId, outputEndpointId: outputEndpointId) else {
                return nil
            }
            return RouteToggleCommand(identity: identity, connected: connected)
        }

        /// Disambiguates duplicate device display names by appending the owning host label.
        static func disambiguatedDisplayLabels(
            for endpoints: [NamedEndpointDescriptor]
        ) -> [String: String] {
            var counts: [String: Int] = [:]
            for endpoint in endpoints {
                let key = endpoint.deviceDisplayName
                    .trimmingCharacters(in: .whitespacesAndNewlines)
                    .lowercased()
                counts[key, default: 0] += 1
            }

            var labels: [String: String] = [:]
            labels.reserveCapacity(endpoints.count)
            for endpoint in endpoints {
                let baseName = endpoint.deviceDisplayName.trimmingCharacters(in: .whitespacesAndNewlines)
                let fallbackName = baseName.isEmpty ? endpoint.id : baseName
                let key = baseName.lowercased()
                if (counts[key] ?? 0) > 1 {
                    let hostName = endpoint.hostDisplayName.trimmingCharacters(in: .whitespacesAndNewlines)
                    let owner = hostName.isEmpty ? endpoint.hostId : hostName
                    labels[endpoint.id] = "\(fallbackName)（\(owner)）"
                } else {
                    labels[endpoint.id] = fallbackName
                }
            }
            return labels
        }

        static func matrixAccessibilityLabel(
            hostName: String,
            outputName: String,
            state: MatrixCellState
        ) -> String {
            "\(hostName) 至 \(outputName)，\(state.statusLabel)"
        }

        static func stepDialVolume(current: Int, delta: Int) -> Int {
            let clampedCurrent = max(0, min(100, current))
            let sum = clampedCurrent + delta
            return max(0, min(100, sum))
        }

        static func stepDialVolumeOnePercent(current: Int, increase: Bool) -> Int {
            stepDialVolume(current: current, delta: increase ? 1 : -1)
        }

        /// Rotating the monitoring dial adjusts volume only and never emits a mute toggle.
        static func rotateDial(current: Int, delta: Int) -> DialRotateOutcome {
            DialRotateOutcome(
                volume: stepDialVolume(current: current, delta: delta),
                emitsMuteToggle: false
            )
        }

        /// Switching Tape / Matrix / Dial changes local view state only; emits zero audio commands
        /// and remains strictly independent from global theme (Shell-07).
        static func planViewModeSwitch(
            from previous: AudioRouterViewMode,
            to next: AudioRouterViewMode
        ) -> ViewModeSwitchPlan {
            ViewModeSwitchPlan(
                previousMode: previous,
                nextMode: next,
                emitsAudioCommands: false,
                recreatesAudioSession: false,
                affectsGlobalTheme: false
            )
        }
    }

    /// Audio-07 (A10 / A11, G03): separates intended mic selection, actively capturing mic,
    /// and stable hostId receiver authorization so offline receivers never leak authorization
    /// to replacement hosts sitting at the same list position.
    enum AudioMicDispatchPolicy {
        struct MicReceiverHost: Equatable, Identifiable, Sendable {
            let id: String
            var hostId: String { id }
            let hostName: String
            let isOnline: Bool

            init(hostId: String, hostName: String, isOnline: Bool) {
                self.id = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
                self.hostName = hostName
                self.isOnline = isOnline
            }
        }

        struct MicCaptureSelectionState: Equatable, Sendable {
            let selectedMicId: String?
            let activelyCapturingMicId: String?
            let authorizedReceiverHostIds: Set<String>

            var isSelectedMicCapturing: Bool {
                guard let selected = selectedMicId?.trimmingCharacters(in: .whitespacesAndNewlines),
                      !selected.isEmpty,
                      let capturing = activelyCapturingMicId?.trimmingCharacters(in: .whitespacesAndNewlines),
                      !capturing.isEmpty else {
                    return false
                }
                return selected == capturing
            }

            var hasSelectionWithoutCapture: Bool {
                guard let selected = selectedMicId?.trimmingCharacters(in: .whitespacesAndNewlines),
                      !selected.isEmpty else {
                    return false
                }
                return !isSelectedMicCapturing
            }
        }

        struct MicDispatchReconciliation: Equatable, Sendable {
            let activeSendingHostIds: [String]
            let offlineSuspendedHostIds: [String]
            let unauthorizedOnlineHostIds: [String]
            let preservedAuthorizedHostIds: Set<String>
            let didReassignToReplacementHost: Bool
        }

        static func reconcileReceivers(
            authorized: Set<String>,
            onlineHosts: [MicReceiverHost]
        ) -> MicDispatchReconciliation {
            let cleanedAuthorized = Set(
                authorized
                    .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
                    .filter { !$0.isEmpty }
            )
            let onlineHostIds = Set(
                onlineHosts
                    .filter { $0.isOnline && !$0.id.isEmpty }
                    .map(\.id)
            )

            let active = cleanedAuthorized.intersection(onlineHostIds).sorted()
            let suspended = cleanedAuthorized.subtracting(onlineHostIds).sorted()
            let unauthorizedOnline = onlineHostIds.subtracting(cleanedAuthorized).sorted()

            return MicDispatchReconciliation(
                activeSendingHostIds: active,
                offlineSuspendedHostIds: suspended,
                unauthorizedOnlineHostIds: unauthorizedOnline,
                preservedAuthorizedHostIds: cleanedAuthorized,
                didReassignToReplacementHost: false
            )
        }

        /// Evaluates whether the specified microphone is truly actively capturing audio,
        /// aligned with `AudioMixerCoordinator.prepareMicPipelinePlan()`:
        /// - Must match `activeMicGlobalId`, be online, and not muted.
        /// - Local mic requires `(localReceivesMic && localVirtualMicAvailable)` OR a connected peer
        ///   that is actively subscribed (`remoteSubscribedActiveMic`) or authorized to receive (`connectedPeerReceivesMic`).
        /// - Remote mic requires its owning peer to be connected AND an active consumer.
        static func isMicActivelyCapturing(
            micGlobalId: String,
            activeMicGlobalId: String?,
            micIsOnline: Bool,
            micMuted: Bool,
            isLocalMic: Bool,
            localReceivesMic: Bool,
            localVirtualMicAvailable: Bool,
            peerConnected: Bool,
            owningPeerConnected: Bool,
            remoteSubscribedActiveMic: Bool,
            connectedPeerReceivesMic: Bool
        ) -> Bool {
            guard let activeMicGlobalId,
                  !activeMicGlobalId.isEmpty,
                  micGlobalId == activeMicGlobalId,
                  micIsOnline,
                  !micMuted else {
                return false
            }
            let localConsumerActive = localReceivesMic && localVirtualMicAvailable
            let remoteConsumerActive = peerConnected && (remoteSubscribedActiveMic || connectedPeerReceivesMic)
            if isLocalMic {
                return localConsumerActive || remoteConsumerActive
            }
            guard peerConnected && owningPeerConnected else {
                return false
            }
            return localConsumerActive || remoteConsumerActive
        }
    }

    /// Audio-08 (A12 / A13 / A14): AEC preference vs runtime state, virtual mic driver check
    /// discipline, and macOS volume key takeover diagnostics.
    enum AudioPreferenceDiagnostics {
        enum OutputPathKind: String, Equatable, Sendable {
            case loudspeaker
            case headphones
            case unknown
        }

        struct AecStatusPresentation: Equatable, Sendable {
            let autoEnablePref: Bool
            let isCurrentlyRunning: Bool
            let outputPath: OutputPathKind

            init(
                autoEnablePref: Bool,
                isCurrentlyRunning: Bool,
                outputPath: OutputPathKind = .unknown
            ) {
                self.autoEnablePref = autoEnablePref
                self.isCurrentlyRunning = isCurrentlyRunning
                self.outputPath = outputPath
            }

            var showsPreferenceRunningMismatch: Bool {
                autoEnablePref != isCurrentlyRunning
            }

            var statusLabel: String {
                if isCurrentlyRunning {
                    return outputPath == .loudspeaker
                        ? "回声消除运行中（外放）"
                        : "回声消除运行中"
                }
                if autoEnablePref {
                    switch outputPath {
                    case .headphones:
                        return "已允许扬声器自动开启（当前耳机输出，未运行）"
                    case .loudspeaker:
                        return "已允许扬声器自动开启（当前未运行）"
                    case .unknown:
                        return "已允许扬声器自动开启（待检测运行状态）"
                    }
                }
                return "已关闭自动开启（未运行）"
            }
        }

        enum VirtualMicDriverState: String, Equatable, Sendable {
            case unchecked
            case missing
            case ready

            var label: String {
                switch self {
                case .unchecked:
                    return "未检测"
                case .missing:
                    return "未检测到虚拟麦克风驱动"
                case .ready:
                    return "驱动已就绪"
                }
            }
        }

        struct VirtualMicDriverPresentation: Equatable, Sendable {
            private(set) var state: VirtualMicDriverState
            private(set) var didOpenDriverGuide: Bool

            init(
                state: VirtualMicDriverState = .unchecked,
                didOpenDriverGuide: Bool = false
            ) {
                self.state = state
                self.didOpenDriverGuide = didOpenDriverGuide
            }

            var statusLabel: String {
                state.label
            }

            /// Clicking "获取驱动" opens external guidance only and MUST NOT mark driver as `.ready`.
            mutating func markGetDriverClicked() {
                didOpenDriverGuide = true
            }

            /// Only real system readback via "重新检测" updates `.missing` / `.ready`.
            mutating func applyRecheckReadback(isInstalled: Bool) {
                state = isInstalled ? .ready : .missing
            }
        }

        struct VolumeKeyTakeoverPresentation: Equatable, Sendable {
            static let defaultOptionFallbackHint = "按住 Option 调系统音量"

            let takeoverEnabledPref: Bool
            let accessibilityGranted: Bool
            let isEffectivelyActive: Bool
            let targetDescription: String
            let optionFallbackHint: String
            let needsAccessibilityPermission: Bool

            var statusLabel: String {
                if !takeoverEnabledPref {
                    return "未接管（交由系统调节音量）"
                }
                if !accessibilityGranted {
                    return "需授予辅助功能权限后方可接管音量键"
                }
                return "已接管音量键：\(targetDescription)"
            }

            static func resolve(
                takeoverEnabledPref: Bool,
                accessibilityGranted: Bool,
                targetDescription: String,
                optionFallbackHint: String = defaultOptionFallbackHint
            ) -> VolumeKeyTakeoverPresentation {
                let normalizedTarget = targetDescription.trimmingCharacters(in: .whitespacesAndNewlines)
                let resolvedTarget = normalizedTarget.isEmpty ? "当前活跃输出" : normalizedTarget
                let active = takeoverEnabledPref && accessibilityGranted
                return VolumeKeyTakeoverPresentation(
                    takeoverEnabledPref: takeoverEnabledPref,
                    accessibilityGranted: accessibilityGranted,
                    isEffectivelyActive: active,
                    targetDescription: resolvedTarget,
                    optionFallbackHint: optionFallbackHint,
                    needsAccessibilityPermission: takeoverEnabledPref && !accessibilityGranted
                )
            }
        }
    }

    /// D14 forward-looking audio sync metadata slot (no `core-rs/` changes required).
    /// Renders zero UI placeholders when all optional fields are `nil`.
    enum AudioD14SyncSlot {
        enum BluetoothCalibrationState: String, Equatable, Sendable {
            case uncalibrated
            case calibrating
            case calibrated
            case failed

            var label: String {
                switch self {
                case .uncalibrated: return "未校准"
                case .calibrating: return "校准中"
                case .calibrated: return "已校准"
                case .failed: return "校准失败"
                }
            }
        }

        enum SoloSyncMode: String, Equatable, Sendable {
            case solo
            case sync

            var label: String {
                switch self {
                case .solo: return "Solo"
                case .sync: return "Sync"
                }
            }
        }

        struct OutputSyncSlot: Equatable, Sendable {
            static let empty = OutputSyncSlot()

            let latencyOffsetMs: Int?
            let bluetoothCalibrationState: BluetoothCalibrationState?
            let syncBadge: SoloSyncMode?

            init(
                latencyOffsetMs: Int? = nil,
                bluetoothCalibrationState: BluetoothCalibrationState? = nil,
                syncBadge: SoloSyncMode? = nil
            ) {
                self.latencyOffsetMs = latencyOffsetMs
                self.bluetoothCalibrationState = bluetoothCalibrationState
                self.syncBadge = syncBadge
            }

            var hasVisibleMetadata: Bool {
                latencyOffsetMs != nil || bluetoothCalibrationState != nil || syncBadge != nil
            }

            var formattedLatencyOffset: String? {
                guard let latencyOffsetMs else { return nil }
                return latencyOffsetMs >= 0 ? "+\(latencyOffsetMs) ms" : "\(latencyOffsetMs) ms"
            }
        }
    }

    /// Audio-09 (A15 / S06 / S07): read-only HUD projection.
    /// Never emits unmute commands, never mutates display topology, never steals focus,
    /// and preserves speaker-guard protection across page switches and theme redraws.
    enum AudioHudPresentation {
        enum HudFeedbackKind: Equatable, Sendable {
            case volume(percent: Int, muted: Bool)
            case brightness(percent: Int)
            case screenOffHoldCountdown(remainingSeconds: Double, totalSeconds: Double)
            case screenOffHoldCancelled(restoredPercent: Int)
            case screenOffEntered
            case speakerGuardProtected(disconnectedDeviceName: String)
        }

        struct State: Equatable, Sendable {
            let targetLabel: String
            let feedback: HudFeedbackKind
            let isSpeakerGuardProtected: Bool
            let guardReason: String?
            let canEmitUnmuteCommand: Bool
            let canMutateDisplayTopology: Bool
            let stealsFocus: Bool
        }

        static func make(
            targetLabel: String,
            feedback: HudFeedbackKind,
            isSpeakerGuardProtected: Bool = false,
            guardReason: String? = nil
        ) -> State {
            let normalizedFeedback: HudFeedbackKind
            var resolvedGuard = isSpeakerGuardProtected
            var resolvedReason = guardReason

            switch feedback {
            case .volume(let percent, let muted):
                normalizedFeedback = .volume(percent: max(0, min(100, percent)), muted: muted)
            case .brightness(let percent):
                normalizedFeedback = .brightness(percent: max(0, min(100, percent)))
            case .screenOffHoldCountdown(let remaining, let total):
                let safeTotal = (total.isFinite && total > 0) ? total : BrightnessScreenOffStateMachine.defaultHoldDuration
                let safeRemaining = remaining.isFinite ? min(max(remaining, 0), safeTotal) : 0
                normalizedFeedback = .screenOffHoldCountdown(remainingSeconds: safeRemaining, totalSeconds: safeTotal)
            case .screenOffHoldCancelled(let restored):
                normalizedFeedback = .screenOffHoldCancelled(restoredPercent: max(0, min(100, restored)))
            case .screenOffEntered:
                normalizedFeedback = .screenOffEntered
            case .speakerGuardProtected(let name):
                let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
                let deviceLabel = trimmed.isEmpty ? "耳机" : trimmed
                normalizedFeedback = .speakerGuardProtected(disconnectedDeviceName: deviceLabel)
                resolvedGuard = true
                if resolvedReason == nil || resolvedReason?.isEmpty == true {
                    resolvedReason = "\(deviceLabel)已断开，已自动静音防止外放"
                }
            }

            return State(
                targetLabel: targetLabel,
                feedback: normalizedFeedback,
                isSpeakerGuardProtected: resolvedGuard,
                guardReason: resolvedGuard ? resolvedReason : nil,
                canEmitUnmuteCommand: false,
                canMutateDisplayTopology: false,
                stealsFocus: false
            )
        }

        /// Page navigation or theme redraws must never clear active speaker-guard protection.
        static func preservingGuardOnPresentationRefresh(
            _ state: State,
            updatedFeedback: HudFeedbackKind? = nil,
            updatedTargetLabel: String? = nil
        ) -> State {
            make(
                targetLabel: updatedTargetLabel ?? state.targetLabel,
                feedback: updatedFeedback ?? state.feedback,
                isSpeakerGuardProtected: state.isSpeakerGuardProtected,
                guardReason: state.guardReason
            )
        }

        /// Clears speaker-guard projection only after explicit confirmation from the audio layer.
        static func clearSpeakerGuardExplicitly(_ state: State) -> State {
            make(
                targetLabel: state.targetLabel,
                feedback: state.feedback,
                isSpeakerGuardProtected: false,
                guardReason: nil
            )
        }
    }

    // MARK: - 2. M7 General Settings, Permissions, Updates & Diagnostics (S01-S11 / System-01..05)

    /// System-01 (S01 macOS): 3 core permissions projection with macOS 27+ Accessibility naming,
    /// deferred setup, non-prompting recheck, and return-to-source routing.
    enum SystemPermissionsModel {
        enum PermissionKind: String, CaseIterable, Equatable, Sendable {
            case accessibility
            case localNetwork
            case bluetooth

            var title: String {
                switch self {
                case .accessibility:
                    return "辅助功能（设备控制和数据访问）"
                case .localNetwork:
                    return "本地网络"
                case .bluetooth:
                    return "蓝牙"
                }
            }

            var subtitle: String {
                switch self {
                case .accessibility:
                    return "用于接管键盘亮度键、音量键及跨屏键鼠共享"
                case .localNetwork:
                    return "用于发现局域网显示器与协同主机"
                case .bluetooth:
                    return "用于连接支持蓝牙协议的显示器控制通道"
                }
            }
        }

        enum PermissionStatus: Equatable, Sendable {
            case notRequested
            case restricted
            case granted
            case pendingRecheck

            var isGranted: Bool {
                self == .granted
            }

            var statusLabel: String {
                switch self {
                case .notRequested:
                    return "尚未授权"
                case .restricted:
                    return "已受限"
                case .granted:
                    return "已授权"
                case .pendingRecheck:
                    return "待复查"
                }
            }
        }

        enum PermissionAction: Equatable, Sendable {
            case authorize(PermissionKind)
            case deferLater
            case recheckWithoutPrompt
            case returnToSource(UITransition.Route?)
        }

        struct Item: Equatable, Identifiable, Sendable {
            var id: PermissionKind { kind }
            let kind: PermissionKind
            let title: String
            let subtitle: String
            let status: PermissionStatus
            let recheckPromptsSystemDialog: Bool
        }

        struct GuideState: Equatable, Sendable {
            private(set) var items: [Item]
            let returnRoute: UITransition.Route?
            let autoPromptAllOnColdStart: Bool
            private(set) var deferredByUser: Bool
            private(set) var lastRecheckPromptedSystem: Bool

            static func make(
                accessibility: PermissionStatus,
                localNetwork: PermissionStatus,
                bluetooth: PermissionStatus,
                returnRoute: UITransition.Route? = nil,
                deferredByUser: Bool = false
            ) -> GuideState {
                let ordered: [(PermissionKind, PermissionStatus)] = [
                    (.accessibility, accessibility),
                    (.localNetwork, localNetwork),
                    (.bluetooth, bluetooth)
                ]
                return GuideState(
                    items: ordered.map { kind, status in
                        Item(
                            kind: kind,
                            title: kind.title,
                            subtitle: kind.subtitle,
                            status: status,
                            recheckPromptsSystemDialog: false
                        )
                    },
                    returnRoute: returnRoute,
                    autoPromptAllOnColdStart: false,
                    deferredByUser: deferredByUser,
                    lastRecheckPromptedSystem: false
                )
            }

            var allGranted: Bool {
                items.allSatisfy { $0.status.isGranted }
            }

            var pendingCount: Int {
                items.filter { !$0.status.isGranted }.count
            }

            func item(for kind: PermissionKind) -> Item? {
                items.first(where: { $0.kind == kind })
            }

            func authorizeAction(for kind: PermissionKind) -> PermissionAction {
                .authorize(kind)
            }

            mutating func deferForNow() -> PermissionAction {
                deferredByUser = true
                return .deferLater
            }

            /// Re-reads permission snapshot passively without triggering system authorization prompts.
            mutating func recheck(
                accessibility: PermissionStatus,
                localNetwork: PermissionStatus,
                bluetooth: PermissionStatus
            ) -> PermissionAction {
                lastRecheckPromptedSystem = false
                let updated: [PermissionKind: PermissionStatus] = [
                    .accessibility: accessibility,
                    .localNetwork: localNetwork,
                    .bluetooth: bluetooth
                ]
                items = items.map { item in
                    Item(
                        kind: item.kind,
                        title: item.title,
                        subtitle: item.subtitle,
                        status: updated[item.kind] ?? item.status,
                        recheckPromptsSystemDialog: false
                    )
                }
                return .recheckWithoutPrompt
            }

            func returnAction() -> PermissionAction {
                .returnToSource(returnRoute)
            }
        }
    }

    /// System-02 (S02 / S03 macOS): login item state is governed strictly by system readback;
    /// hiding Dock icon keeps menu bar entry accessible.
    enum SystemStartupPrefsModel {
        struct State: Equatable, Sendable {
            private(set) var readbackEnabled: Bool
            private(set) var requiresApproval: Bool
            private(set) var lastErrorMessage: String?
            private(set) var showDockIcon: Bool
            private(set) var isReadbackPending: Bool

            init(
                readbackEnabled: Bool = false,
                requiresApproval: Bool = false,
                lastErrorMessage: String? = nil,
                showDockIcon: Bool = true,
                isReadbackPending: Bool = false
            ) {
                self.readbackEnabled = readbackEnabled
                self.requiresApproval = requiresApproval
                self.lastErrorMessage = lastErrorMessage
                self.showDockIcon = showDockIcon
                self.isReadbackPending = isReadbackPending
            }

            var menuBarEntryAlwaysRemainsAccessible: Bool {
                true
            }

            var menuBarEntryHint: String {
                if !showDockIcon {
                    return "已隐藏 Dock 图标，仍可通过菜单栏图标打开快捷面板与控制中心。"
                }
                return "同时在 Dock 与菜单栏中保留 MiDisplay 入口。"
            }

            var statusLabel: String {
                if isReadbackPending {
                    return "正在读取系统状态…"
                }
                if requiresApproval {
                    return "需在「系统设置 → 通用 → 登录项」中批准"
                }
                return readbackEnabled ? "已启用" : "未启用"
            }

            mutating func beginWrite() {
                isReadbackPending = true
                lastErrorMessage = nil
            }

            /// Authoritative system readback overrides any optimistic UI toggle state.
            mutating func applyReadback(
                enabled: Bool,
                requiresApproval: Bool,
                errorMessage: String? = nil
            ) {
                readbackEnabled = enabled
                self.requiresApproval = requiresApproval
                lastErrorMessage = errorMessage
                isReadbackPending = false
            }

            mutating func applyWriteFailure(
                actualReadbackEnabled: Bool,
                actualRequiresApproval: Bool,
                errorMessage: String
            ) {
                applyReadback(
                    enabled: actualReadbackEnabled,
                    requiresApproval: actualRequiresApproval,
                    errorMessage: errorMessage
                )
            }

            mutating func setDockIconVisible(_ visible: Bool) {
                showDockIcon = visible
            }
        }

        static func fromLaunchAtLoginStatus(
            _ status: LaunchAtLoginStatus,
            showDockIcon: Bool = true,
            errorMessage: String? = nil
        ) -> State {
            State(
                readbackEnabled: status.isEnabled,
                requiresApproval: status.requiresApproval,
                lastErrorMessage: errorMessage,
                showDockIcon: showDockIcon,
                isReadbackPending: false
            )
        }
    }

    /// System-03 (S04 / S06 macOS): brightness key target selection preserving offline fixed targets,
    /// hiding Windows-only brightness hotkey recording, and exposing the S06 3s hold rule summary.
    enum SystemBrightnessKeyModel {
        static let supportsCustomBrightnessHotkeyRecording: Bool = false
        static let holdScreenOffSummary: String = "连降最低停在 1%；松手后再次按住 3 秒倒计时熄屏至 0%；熄屏时按任意亮度键唤醒至 10%。"

        enum TargetMode: Equatable, Sendable {
            case cursor
            case selected
            case fixedDisplay(id: String, cachedName: String)

            var displayLabel: String {
                switch self {
                case .cursor:
                    return "跟随鼠标所在屏"
                case .selected:
                    return "面板当前选中屏"
                case .fixedDisplay(let id, let cachedName):
                    let trimmed = cachedName.trimmingCharacters(in: .whitespacesAndNewlines)
                    return trimmed.isEmpty ? id : trimmed
                }
            }
        }

        struct OnlineDisplayRef: Equatable, Identifiable, Sendable {
            let id: String
            let name: String
        }

        enum ResolvedTarget: Equatable, Sendable {
            case followCursor
            case followSelected
            case active(id: String, name: String)
            case offlinePreserved(savedId: String, displayName: String)

            /// Fixed target offline never silently rewrites the persisted target configuration.
            var preservesSavedConfiguration: Bool {
                true
            }

            var statusHint: String {
                switch self {
                case .followCursor:
                    return "亮度键将调节鼠标指针所在的显示器"
                case .followSelected:
                    return "亮度键将调节快捷面板当前选中的显示器"
                case .active(_, let name):
                    return "固定目标在线：\(name)"
                case .offlinePreserved(_, let displayName):
                    return "固定目标「\(displayName)」当前离线，已保留原配置等待重连"
                }
            }
        }

        struct RuleSummary: Equatable, Sendable {
            let clampMinimumWhileDimming: Int
            let holdDurationSeconds: TimeInterval
            let screenOffLevel: Int
            let wakeLevel: Int
            let text: String
        }

        static let screenOffRuleSummary = RuleSummary(
            clampMinimumWhileDimming: 1,
            holdDurationSeconds: BrightnessScreenOffStateMachine.defaultHoldDuration,
            screenOffLevel: 0,
            wakeLevel: BrightnessScreenOffStateMachine.wakeBacklightLevel,
            text: holdScreenOffSummary
        )

        static func resolveTargetDisplay(
            mode: TargetMode,
            onlineDisplays: [OnlineDisplayRef]
        ) -> ResolvedTarget {
            switch mode {
            case .cursor:
                return .followCursor
            case .selected:
                return .followSelected
            case .fixedDisplay(let id, let cachedName):
                let trimmedId = id.trimmingCharacters(in: .whitespacesAndNewlines)
                let matches = onlineDisplays.filter { !$0.id.isEmpty && $0.id == trimmedId }
                if matches.count == 1 {
                    let match = matches[0]
                    return .active(id: match.id, name: match.name)
                }
                let trimmedCached = cachedName.trimmingCharacters(in: .whitespacesAndNewlines)
                return .offlinePreserved(
                    savedId: trimmedId,
                    displayName: trimmedCached.isEmpty ? trimmedId : trimmedCached
                )
            }
        }

        /// Deterministic FNV-1a 128-bit UUID matching `ExternalDisplayController.stableUUID(for:)`
        /// so persisted `DdcDisplaySettings.displayKey` records can be reverse-looked up by UUID
        /// even when the external display is unplugged/offline.
        static func stableExternalDisplayUUID(for displayKey: String) -> UUID {
            var h1: UInt64 = 0xcbf29ce484222325
            var h2: UInt64 = 0x84222325cbf29ce4
            for byte in displayKey.utf8 {
                h1 ^= UInt64(byte)
                h1 = h1 &* 0x100000001b3
                h2 ^= UInt64(byte) &+ 0x9e3779b97f4a7c15
                h2 = h2 &* 0x100000001b3
            }
            var bytes = [UInt8](repeating: 0, count: 16)
            for i in 0..<8 {
                bytes[i] = UInt8((h1 >> (i * 8)) & 0xFF)
                bytes[8 + i] = UInt8((h2 >> (i * 8)) & 0xFF)
            }
            bytes[6] = (bytes[6] & 0x0F) | 0x50
            bytes[8] = (bytes[8] & 0x3F) | 0x80
            return UUID(uuid: (
                bytes[0], bytes[1], bytes[2], bytes[3],
                bytes[4], bytes[5], bytes[6], bytes[7],
                bytes[8], bytes[9], bytes[10], bytes[11],
                bytes[12], bytes[13], bytes[14], bytes[15]
            ))
        }
    }

    /// System-04 (S08 / S09 / S10 macOS): update phase UI capability mapping & signature degradation decision.
    enum SystemUpdatePresentation {
        enum Phase: Equatable, Sendable {
            case idle
            case checking
            case upToDate(currentVersion: String)
            case available(version: String, releasePageURL: URL)
            case downloading(version: String, progress: Double)
            case verifying(version: String)
            case awaitingSignatureConfirm(version: String, warningReason: String)
            case installing(version: String)
            case failed(message: String, manualDownloadURL: URL)
        }

        struct Capabilities: Equatable, Sendable {
            let canCheck: Bool
            let canStartUpdate: Bool
            let canCancel: Bool
            let isVerified: Bool
            let showsCancelButton: Bool
            let showsManualDownloadLink: Bool
            let restoresSoftOffBeforeExit: Bool
            let manualDownloadURL: URL?
            let progressPercent: Int?
            let statusLabel: String
        }

        static func capabilities(
            for phase: Phase,
            fallbackManualURL: URL = UpdateChecker.fallbackReleasePageURL
        ) -> Capabilities {
            switch phase {
            case .idle:
                return Capabilities(
                    canCheck: true,
                    canStartUpdate: false,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: nil,
                    progressPercent: nil,
                    statusLabel: "尚未检查更新"
                )

            case .checking:
                return Capabilities(
                    canCheck: false,
                    canStartUpdate: false,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: nil,
                    progressPercent: nil,
                    statusLabel: "正在检查更新…"
                )

            case .upToDate(let currentVersion):
                return Capabilities(
                    canCheck: true,
                    canStartUpdate: false,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: nil,
                    progressPercent: nil,
                    statusLabel: "已是最新版本（v\(currentVersion)）"
                )

            case .available(let version, let releasePageURL):
                return Capabilities(
                    canCheck: true,
                    canStartUpdate: true,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: true,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: releasePageURL,
                    progressPercent: nil,
                    statusLabel: "发现新版本 v\(version)"
                )

            case .downloading(let version, let progress):
                let clamped = progress.isFinite ? min(max(progress, 0.0), 1.0) : 0.0
                let percent = Int((clamped * 100.0).rounded())
                return Capabilities(
                    canCheck: false,
                    canStartUpdate: false,
                    canCancel: true,
                    isVerified: false,
                    showsCancelButton: true,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: fallbackManualURL,
                    progressPercent: percent,
                    statusLabel: "正在下载 v\(version)（\(percent)%）"
                )

            case .verifying(let version):
                return Capabilities(
                    canCheck: false,
                    canStartUpdate: false,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: nil,
                    progressPercent: 100,
                    statusLabel: "正在校验 v\(version) 完整性与签名…"
                )

            case .awaitingSignatureConfirm(let version, let warningReason):
                return Capabilities(
                    canCheck: false,
                    canStartUpdate: false,
                    canCancel: true,
                    isVerified: true,
                    showsCancelButton: true,
                    showsManualDownloadLink: true,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: fallbackManualURL,
                    progressPercent: 100,
                    statusLabel: "等待确认 v\(version) 签名变更：\(warningReason)"
                )

            case .installing(let version):
                return Capabilities(
                    canCheck: false,
                    canStartUpdate: false,
                    canCancel: false,
                    isVerified: true,
                    showsCancelButton: false,
                    showsManualDownloadLink: false,
                    restoresSoftOffBeforeExit: true,
                    manualDownloadURL: nil,
                    progressPercent: 100,
                    statusLabel: "正在安装 v\(version)，退出前将自动恢复软断开屏幕…"
                )

            case .failed(let message, let manualDownloadURL):
                return Capabilities(
                    canCheck: true,
                    canStartUpdate: true,
                    canCancel: false,
                    isVerified: false,
                    showsCancelButton: false,
                    showsManualDownloadLink: true,
                    restoresSoftOffBeforeExit: false,
                    manualDownloadURL: manualDownloadURL,
                    progressPercent: nil,
                    statusLabel: message
                )
            }
        }

        struct SignatureDegradationDecision: Equatable, Sendable {
            let requiresNativeConfirmation: Bool
            let warningReason: String?
            let shouldProceedInstall: Bool
            let nextPhase: Phase

            static func evaluate(
                current: CodeSignIdentityKind,
                incoming: CodeSignIdentityKind,
                version: String,
                releasePageURL: URL = UpdateChecker.fallbackReleasePageURL
            ) -> SignatureDegradationDecision {
                _ = releasePageURL
                switch AppUpdater.assessSignatureTransition(current: current, incoming: incoming) {
                case .preserved:
                    return SignatureDegradationDecision(
                        requiresNativeConfirmation: false,
                        warningReason: nil,
                        shouldProceedInstall: true,
                        nextPhase: .installing(version: version)
                    )
                case .warning(let reason):
                    return SignatureDegradationDecision(
                        requiresNativeConfirmation: true,
                        warningReason: reason,
                        shouldProceedInstall: false,
                        nextPhase: .awaitingSignatureConfirm(version: version, warningReason: reason)
                    )
                }
            }

            static func resolveUserResponse(
                confirmed: Bool,
                version: String,
                releasePageURL: URL
            ) -> SignatureDegradationDecision {
                if confirmed {
                    return SignatureDegradationDecision(
                        requiresNativeConfirmation: true,
                        warningReason: nil,
                        shouldProceedInstall: true,
                        nextPhase: .installing(version: version)
                    )
                }
                return SignatureDegradationDecision(
                    requiresNativeConfirmation: true,
                    warningReason: nil,
                    shouldProceedInstall: false,
                    nextPhase: .available(version: version, releasePageURL: releasePageURL)
                )
            }
        }
    }

    /// System-05 (S11 vs D27): diagnostic log management state machine with strict separation
    /// from Display-11 compatibility report generation, distinct export outcomes, and two-step
    /// clear-log confirmation.
    enum SystemDiagnosticsModel {
        enum DiagnosticDomainAction: String, CaseIterable, Equatable, Sendable {
            case exportDiagnosticsLog
            case openLogsDirectory
            case requestClearLogs
            case generateCompatibilityReport

            var isCompatibilityReportD27: Bool {
                self == .generateCompatibilityReport
            }

            var isDiagnosticLogS11: Bool {
                !isCompatibilityReportD27
            }

            var title: String {
                switch self {
                case .exportDiagnosticsLog:
                    return "导出诊断日志"
                case .openLogsDirectory:
                    return "打开日志目录"
                case .requestClearLogs:
                    return "清空日志"
                case .generateCompatibilityReport:
                    return "生成脱敏兼容报告"
                }
            }
        }

        enum ExportResult: Equatable, Sendable {
            case idle
            case cancelled
            case failed(String)
            case exported(String)

            var statusLabel: String {
                switch self {
                case .idle:
                    return ""
                case .cancelled:
                    return "已取消导出"
                case .failed(let reason):
                    return "导出失败：\(reason)"
                case .exported(let path):
                    return "已导出至 \(path)"
                }
            }
        }

        enum ClearConfirmationState: Equatable, Sendable {
            case idle
            case awaitingConfirmation
            case confirmedCleared
        }

        struct State: Equatable, Sendable {
            private(set) var logSizeBytes: UInt64
            private(set) var verboseLoggingEnabled: Bool
            private(set) var exportResult: ExportResult
            private(set) var clearState: ClearConfirmationState
            private(set) var clearExecutionCount: Int

            init(
                logSizeBytes: UInt64 = 0,
                verboseLoggingEnabled: Bool = false,
                exportResult: ExportResult = .idle,
                clearState: ClearConfirmationState = .idle,
                clearExecutionCount: Int = 0
            ) {
                self.logSizeBytes = logSizeBytes
                self.verboseLoggingEnabled = verboseLoggingEnabled
                self.exportResult = exportResult
                self.clearState = clearState
                self.clearExecutionCount = clearExecutionCount
            }

            var formattedLogSize: String {
                AppLogger.formattedByteSize(logSizeBytes)
            }

            mutating func setVerboseLogging(_ enabled: Bool) {
                verboseLoggingEnabled = enabled
            }

            mutating func updateLogSizeBytes(_ bytes: UInt64) {
                logSizeBytes = bytes
            }

            mutating func recordExportResult(_ result: ExportResult) {
                exportResult = result
            }

            mutating func requestClear() {
                clearState = .awaitingConfirmation
            }

            mutating func cancelClear() {
                clearState = .idle
            }

            /// Executes log clearing ONLY while `.awaitingConfirmation`; returns `false` otherwise.
            @discardableResult
            mutating func confirmClear() -> Bool {
                guard clearState == .awaitingConfirmation else {
                    return false
                }
                clearState = .confirmedCleared
                logSizeBytes = 0
                clearExecutionCount += 1
                return true
            }

            mutating func acknowledgeCleared() {
                if clearState == .confirmedCleared {
                    clearState = .idle
                }
            }
        }
    }
}
