import AppKit
import SwiftUI

// MARK: - M6 Audio UI Components (Audio-01..Audio-08 + D14 Forward-Looking Sync Slot)
// All components consume `@Environment(\.uiTheme)` tokens and `UIBase*` primitives:
// - Zero hardcoded blue accents or Emoji
// - Zero glass cards / zero glass-on-glass layering
// - Zero scroll-wheel interception on mixer sliders, tiles, and rotary dials
// - Strict pointer gesture state machine (`UIP4AudioSettings.AudioMixerGestureMachine`)
// - Theme / appearance rebuild deferral while actively dragging via `themeRuntime.beginInteraction()`

// MARK: - Shared Audio Theme Helpers

private enum UIP4AudioViewHelpers {
    static func waterLevelFill(for p: UIThemePaletteBridge) -> Color {
        p.isDark
            ? p.ink.opacity(0.16)
            : p.ink.opacity(0.11)
    }

    static func iconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headphones: return "headphones"
        case .displaySpeaker: return "display"
        case .builtInSpeaker: return "laptopcomputer"
        case .externalSpeaker: return "hifispeaker"
        case .builtInMic: return "mic"
        case .headsetMic: return "headphones"
        case .externalMic: return "music.mic"
        }
    }

    static func micIconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headsetMic: return "headphones"
        case .externalMic: return "music.mic"
        default: return "mic.fill"
        }
    }

    static func hostOS(for host: AudioMixerHostRow) -> ConnectedHostOS {
        if host.isLocal { return .mac }
        return host.osLabel.lowercased().contains("mac") ? .mac : .win
    }

    static func hostOS(forHostId hostId: String, hosts: [AudioMixerHostRow]) -> ConnectedHostOS {
        if let host = hosts.first(where: { $0.hostId == hostId }) {
            return hostOS(for: host)
        }
        return .win
    }

    static func outputDescriptors(
        outputs: [AudioMixerOutputRow],
        hosts: [AudioMixerHostRow]
    ) -> [UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor] {
        outputs.map { row in
            let hostName = hosts.first(where: { $0.hostId == row.descriptor.hostId })?.name ?? row.hostShortName
            return UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor(
                id: row.globalId,
                hostId: row.descriptor.hostId,
                hostDisplayName: hostName,
                deviceDisplayName: row.displayName
            )
        }
    }

    static func micDescriptors(
        mics: [AudioEndpointDescriptor],
        hosts: [AudioMixerHostRow]
    ) -> [UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor] {
        mics.map { mic in
            let hostName = hosts.first(where: { $0.hostId == mic.hostId })?.name ?? mic.hostShortName
            return UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor(
                id: mic.globalId,
                hostId: mic.hostId,
                hostDisplayName: hostName,
                deviceDisplayName: mic.displayName
            )
        }
    }

    static func outputPathKind(
        outputs: [AudioMixerOutputRow],
        activeAudioOutput: AudioOutputDeviceInfo?
    ) -> UIP4AudioSettings.AudioPreferenceDiagnostics.OutputPathKind {
        let onlineRouted = outputs.filter { $0.isOnline && !$0.isSuspendedByDisconnect && !$0.routedHostIds.isEmpty }
        if onlineRouted.contains(where: { $0.kind == .builtInSpeaker || $0.kind == .externalSpeaker || $0.kind == .displaySpeaker }) {
            return .loudspeaker
        }
        if !onlineRouted.isEmpty && onlineRouted.allSatisfy({ $0.kind == .headphones }) {
            return .headphones
        }
        if let active = activeAudioOutput {
            let lower = active.name.lowercased()
            if lower.contains("headphone") || lower.contains("airpod") || lower.contains("耳机") || active.transport == .bluetooth {
                return .headphones
            }
            return .loudspeaker
        }
        return .unknown
    }
}

// MARK: - D14 Forward-Looking Output Sync Metadata Slot (Zero Visual Noise When Empty)

struct UIP4AudioD14SyncSlotBadge: View {
    let slot: UIP4AudioSettings.AudioD14SyncSlot.OutputSyncSlot

    @Environment(\.uiTheme) private var theme

    var body: some View {
        if slot.hasVisibleMetadata {
            let p = theme.palette
            HStack(spacing: 6) {
                if let badge = slot.syncBadge {
                    HStack(spacing: 4) {
                        Image(systemName: badge == .sync ? "dot.radiowaves.left.and.right" : "speaker.wave.2")
                            .font(.system(size: 10, weight: .semibold))
                        Text(badge.label)
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                    }
                    .foregroundStyle(badge == .sync ? p.positiveText : p.secondary)
                    .padding(.horizontal, 7)
                    .padding(.vertical, 2)
                    .background {
                        Capsule().fill(badge == .sync ? p.positiveWash : p.surface)
                    }
                }

                if let latency = slot.formattedLatencyOffset {
                    Text("延迟 \(latency)")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .medium, forceTabular: true))
                        .foregroundStyle(p.secondary)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2)
                        .background {
                            Capsule().fill(p.surface)
                        }
                }

                if let cal = slot.bluetoothCalibrationState {
                    Text("蓝牙校准：\(cal.label)")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .medium))
                        .foregroundStyle(cal == .failed ? p.errorText : (cal == .calibrated ? p.positiveText : p.secondary))
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2)
                        .background {
                            Capsule().fill(cal == .failed ? p.errorWash : (cal == .calibrated ? p.positiveWash : p.surface))
                        }
                }
            }
            .accessibilityElement(children: .combine)
        }
    }
}

// MARK: - Zero-Scroll-Wheel Monochrome Slider (Used by Audio-01 Master & Audio-07 Mic Gain)

struct UIP4AudioNoWheelSlider: View {
    let kind: UIP4AudioSettings.AudioVolumeKind
    let accessibilityTitle: String
    let value: Int
    let isMuted: Bool
    let isDisabled: Bool
    @ObservedObject var adapter: UITransitionAdapter
    let onBegin: () -> Void
    let onPreview: (Int) -> Void
    let onCommit: (Int) -> Void

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @State private var isDragging = false
    @State private var localValue: Int = 0
    @State private var dragLockedPalette: UIThemePaletteBridge? = nil
    @State private var ignoreCurrentGestureUntilEnded = false

    private var displayedValue: Int {
        max(0, min(100, isDragging ? localValue : value))
    }

    private func performKeyboardStep(_ delta: Int) {
        guard !isDisabled else { return }
        let next = max(0, min(100, displayedValue + delta))
        guard next != displayedValue else { return }
        onBegin()
        localValue = next
        onPreview(next)
        onCommit(next)
    }

    var body: some View {
        let p = dragLockedPalette ?? theme.palette
        let fraction = CGFloat(displayedValue) / 100.0
        let fillColor: Color = {
            if isDisabled { return p.muted.opacity(0.45) }
            if isMuted && !isDragging { return p.muted.opacity(0.60) }
            return p.selected
        }()

        GeometryReader { geo in
            let trackHeight: CGFloat = 6
            let thumbSize: CGFloat = isDragging ? 18 : 16
            let usableWidth = max(1, geo.size.width - thumbSize)
            let thumbCenterX = thumbSize / 2 + usableWidth * fraction

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(p.tile)
                    .overlay {
                        Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }
                    .frame(height: trackHeight)

                Capsule()
                    .fill(fillColor)
                    .frame(width: max(trackHeight, thumbCenterX), height: trackHeight)

                Circle()
                    .fill(p.surface)
                    .frame(width: thumbSize, height: thumbSize)
                    .overlay {
                        Circle()
                            .strokeBorder(
                                isDragging ? p.ink : p.effectiveContourColor,
                                lineWidth: isDragging ? 1.5 : max(1.0, p.effectiveContourWidth)
                            )
                    }
                    .shadow(
                        color: p.shadowsEnabled ? p.shadow : .clear,
                        radius: p.shadowsEnabled ? 2.5 : 0,
                        x: 0,
                        y: p.shadowsEnabled ? 1.2 : 0
                    )
                    .position(x: thumbCenterX, y: geo.size.height / 2)
            }
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { gesture in
                        guard !isDisabled, !ignoreCurrentGestureUntilEnded else { return }
                        if !isDragging {
                            isDragging = true
                            dragLockedPalette = theme.palette
                            adapter.themeRuntime.beginInteraction()
                            onBegin()
                        }
                        let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                        let next = max(0, min(100, Int((Double(ratio) * 100.0).rounded())))
                        if next != localValue {
                            localValue = next
                            onPreview(next)
                        }
                    }
                    .onEnded { gesture in
                        if ignoreCurrentGestureUntilEnded {
                            ignoreCurrentGestureUntilEnded = false
                            return
                        }
                        guard isDragging else { return }
                        let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                        let finalVal = max(0, min(100, Int((Double(ratio) * 100.0).rounded())))
                        localValue = finalVal
                        isDragging = false
                        dragLockedPalette = nil
                        adapter.themeRuntime.endInteraction()
                        onCommit(finalVal)
                    }
            )
        }
        .frame(height: 24)
        .opacity(isDisabled ? 0.50 : 1.0)
        .focusable(!isDisabled)
        .focused($isFocused)
        .uiThemeFocusRing(isFocused: isFocused && !isDisabled, cornerRadius: 8)
        .onMoveCommand { direction in
            guard !isDisabled else { return }
            switch direction {
            case .left, .down:
                performKeyboardStep(-1)
            case .right, .up:
                performKeyboardStep(1)
            @unknown default:
                break
            }
        }
        .onAppear {
            if !isDragging { localValue = value }
        }
        .onChange(of: value) { updated in
            if !isDragging { localValue = updated }
        }
        .onChange(of: isDisabled) { disabled in
            if disabled {
                cancelDragWithoutCommit(markIgnoreUntilEnded: true)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { _ in
            cancelDragWithoutCommit(markIgnoreUntilEnded: true)
        }
        .onDisappear {
            cancelDragWithoutCommit(markIgnoreUntilEnded: false)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(kind.label)，\(accessibilityTitle)")
        .accessibilityValue(isMuted ? "已静音，\(displayedValue)%" : "\(displayedValue)%")
        .accessibilityAdjustableAction { direction in
            guard !isDisabled else { return }
            switch direction {
            case .increment:
                performKeyboardStep(1)
            case .decrement:
                performKeyboardStep(-1)
            @unknown default:
                break
            }
        }
    }

    private func cancelDragWithoutCommit(markIgnoreUntilEnded: Bool = true) {
        if !markIgnoreUntilEnded {
            ignoreCurrentGestureUntilEnded = false
        }
        guard isDragging else { return }
        if markIgnoreUntilEnded {
            ignoreCurrentGestureUntilEnded = true
        }
        isDragging = false
        dragLockedPalette = nil
        localValue = value
        adapter.themeRuntime.endInteraction()
    }
}

private extension View {
    @ViewBuilder
    func uiP4AudioKeyboardMuteTrigger(
        isDisabled: Bool,
        onToggleMute: @escaping () -> Void
    ) -> some View {
        if #available(macOS 14.0, *) {
            self
                .onKeyPress(.space) {
                    guard !isDisabled else { return .ignored }
                    onToggleMute()
                    return .handled
                }
                .onKeyPress(.return) {
                    guard !isDisabled else { return .ignored }
                    onToggleMute()
                    return .handled
                }
        } else {
            self
        }
    }
}

// MARK: - Audio-03 · Source & Output Fader Tile (Strict AudioMixerGestureMachine + Zero Wheel)

struct UIP4AudioVolumeTile: View {
    enum LayoutStyle {
        case hostInline(os: ConnectedHostOS)
        case outputCard(iconName: String, isLive: Bool, hostOS: ConnectedHostOS?)
        case outputRow(iconName: String, isLive: Bool)
        case matrixHeader(os: ConnectedHostOS)
        case matrixOutput(iconName: String, isLive: Bool)
    }

    let volumeKind: UIP4AudioSettings.AudioVolumeKind
    let title: String
    let subtitle: String?
    let accessibilityTitle: String
    let volume: Int
    let muted: Bool
    let style: LayoutStyle
    var isDisabled: Bool = false
    var helpSuffix: String? = nil
    @ObservedObject var adapter: UITransitionAdapter
    var onDragBegin: (() -> Void)? = nil
    let onTapToggleMute: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @State private var gestureMachine = UIP4AudioSettings.AudioMixerGestureMachine()
    @State private var dragLockedPalette: UIThemePaletteBridge? = nil
    @State private var isHovering = false
    @State private var previewValue: Int? = nil
    @State private var ignoreCurrentGestureUntilEnded = false

    private var tileHeight: CGFloat {
        switch style {
        case .hostInline: return 46
        case .outputCard: return 60
        case .outputRow: return 46
        case .matrixHeader: return 50
        case .matrixOutput: return 50
        }
    }

    private var displayedVolume: Int {
        max(0, min(100, previewValue ?? volume))
    }

    private func performKeyboardStep(_ delta: Int) {
        guard !isDisabled else { return }
        let next = max(0, min(100, displayedVolume + delta))
        guard next != displayedVolume else { return }
        onDragBegin?()
        onPreviewVolume(next)
        onCommitVolume(next)
    }

    private var resolvedHelpText: String {
        let base = "\(volumeKind.label) · \(accessibilityTitle) · \(muted ? "已静音" : "\(displayedVolume)%")（点按静音，水平拖动或方向键调音，禁用滚轮）"
        if let helpSuffix, !helpSuffix.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return "\(base) · \(helpSuffix)"
        }
        return base
    }

    var body: some View {
        // Lock rendered palette during active drag so destructive theme rebuilds defer until release
        let p = dragLockedPalette ?? theme.palette
        let isDragging = gestureMachine.isDragging
        let _ = p.slots(for: .audio03, states: isDragging ? [.pressed] : (isHovering ? [.hover] : []))
        let cornerRadius = max(10, p.radiusWell + 2)
        let shape = RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
        let fillFraction: CGFloat = muted ? 0 : CGFloat(displayedVolume) / 100.0

        GeometryReader { geo in
            let trackWidth = max(105.0, Double(geo.size.width))
            let fillWidth = max(0, geo.size.width * fillFraction)

            ZStack(alignment: .leading) {
                if fillWidth > 0 {
                    Rectangle()
                        .fill(UIP4AudioViewHelpers.waterLevelFill(for: p))
                        .frame(width: fillWidth)
                        .overlay(alignment: .trailing) {
                            Rectangle()
                                .fill(p.effectiveContourColor)
                                .frame(width: max(0.75, p.effectiveContourWidth))
                        }
                        .animation((isDragging || p.reduceMotion) ? nil : p.feedbackAnimation, value: fillFraction)
                        .allowsHitTesting(false)
                }

                tileBody(palette: p, vol: displayedVolume)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
            .background {
                shape.fill(isHovering && !isDragging ? p.hover : p.tile)
            }
            .clipShape(shape)
            .overlay {
                shape.strokeBorder(
                    isDragging ? p.ink : p.effectiveContourColor,
                    lineWidth: isDragging ? max(1.5, p.effectiveContourWidth) : p.effectiveContourWidth
                )
            }
            .opacity(isDisabled ? 0.48 : 1.0)
            .contentShape(shape)
            .onHover { hovering in
                isHovering = hovering && !isDisabled
            }
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        guard !isDisabled, !ignoreCurrentGestureUntilEnded else { return }
                        if case .idle = gestureMachine.phase {
                            gestureMachine.pointerDown(
                                startX: Double(value.startLocation.x),
                                initialValue: max(0, min(100, self.volume))
                            )
                        }
                        let outcome = gestureMachine.pointerMoved(
                            x: Double(value.location.x),
                            trackWidthPt: trackWidth
                        )
                        switch outcome {
                        case .startedDrag(let nextVol):
                            dragLockedPalette = theme.palette
                            adapter.themeRuntime.beginInteraction()
                            previewValue = nextVol
                            onDragBegin?()
                            onPreviewVolume(nextVol)
                        case .updatedDrag(let nextVol):
                            previewValue = nextVol
                            onPreviewVolume(nextVol)
                        case .none, .toggleMute, .commitVolume, .cancelled:
                            break
                        }
                    }
                    .onEnded { value in
                        if ignoreCurrentGestureUntilEnded {
                            ignoreCurrentGestureUntilEnded = false
                            return
                        }
                        guard !isDisabled else {
                            cancelGestureSilently(markIgnoreUntilEnded: false)
                            return
                        }
                        let wasDragging = gestureMachine.isDragging
                        let outcome = gestureMachine.pointerUp(x: Double(value.location.x))
                        if wasDragging {
                            dragLockedPalette = nil
                            adapter.themeRuntime.endInteraction()
                        }
                        previewValue = nil

                        switch outcome {
                        case .toggleMute:
                            onTapToggleMute()
                        case .commitVolume(let finalVol):
                            onCommitVolume(finalVol)
                        case .none, .startedDrag, .updatedDrag, .cancelled:
                            break
                        }
                    }
            )
        }
        .frame(height: tileHeight)
        .focusable(!isDisabled)
        .focused($isFocused)
        .uiThemeFocusRing(isFocused: isFocused && !isDisabled, cornerRadius: cornerRadius)
        .onMoveCommand { direction in
            guard !isDisabled else { return }
            switch direction {
            case .left, .down:
                performKeyboardStep(-1)
            case .right, .up:
                performKeyboardStep(1)
            @unknown default:
                break
            }
        }
        .uiP4AudioKeyboardMuteTrigger(isDisabled: isDisabled, onToggleMute: onTapToggleMute)
        .onChange(of: isDisabled) { disabled in
            if disabled {
                cancelGestureSilently(markIgnoreUntilEnded: true)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { _ in
            cancelGestureSilently(markIgnoreUntilEnded: true)
        }
        .onDisappear {
            cancelGestureSilently(markIgnoreUntilEnded: false)
        }
        .help(resolvedHelpText)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(volumeKind.label)，\(accessibilityTitle)")
        .accessibilityValue(muted ? "已静音，\(displayedVolume)%" : "\(displayedVolume)%")
        .accessibilityHint("轻点或按空格切换静音，水平拖动或方向键调节音量")
        .accessibilityAddTraits(.isButton)
        .accessibilityAdjustableAction { direction in
            guard !isDisabled else { return }
            switch direction {
            case .increment:
                performKeyboardStep(1)
            case .decrement:
                performKeyboardStep(-1)
            @unknown default:
                break
            }
        }
        .accessibilityAction {
            guard !isDisabled else { return }
            onTapToggleMute()
        }
        .accessibilityAction(named: Text(muted ? "取消静音" : "静音")) {
            guard !isDisabled else { return }
            onTapToggleMute()
        }
    }

    private func cancelGestureSilently(markIgnoreUntilEnded: Bool = true) {
        let wasDragging = gestureMachine.isDragging
        if case .idle = gestureMachine.phase {
            if !markIgnoreUntilEnded {
                ignoreCurrentGestureUntilEnded = false
            }
            return
        }
        ignoreCurrentGestureUntilEnded = markIgnoreUntilEnded
        _ = gestureMachine.windowDidResignKey()
        previewValue = nil
        if wasDragging {
            dragLockedPalette = nil
            adapter.themeRuntime.endInteraction()
        }
    }

    @ViewBuilder
    private func tileBody(palette p: UIThemePaletteBridge, vol: Int) -> some View {
        let primaryColor = muted ? p.muted : p.ink
        let detailColor = muted ? p.muted : p.secondary
        let pctText = Text("\(vol)%")
            .strikethrough(muted, color: p.muted)

        switch style {
        case .hostInline(let os):
            HStack(spacing: 8) {
                if muted {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 13, weight: .medium))
                        .foregroundStyle(p.muted)
                        .frame(width: 20)
                } else {
                    HostOSLogo(os: os, style: .micro, tint: primaryColor)
                }

                VStack(alignment: .leading, spacing: 1) {
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                    Text(subtitle ?? volumeKind.label)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium))
                        .foregroundStyle(detailColor)
                        .lineLimit(1)
                }

                Spacer(minLength: 4)

                pctText
                    .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 13, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 10)

        case .outputCard(let iconName, let isLive, let hostOS):
            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 5) {
                    if isLive {
                        Circle()
                            .fill(p.positive)
                            .frame(width: 6, height: 6)
                    } else if let hostOS {
                        HostOSLogo(os: hostOS, style: .custom(width: 14), tint: detailColor)
                    }
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(primaryColor)
                    Spacer(minLength: 2)
                    pctText
                        .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                        .foregroundStyle(primaryColor)
                        .fixedSize()
                }

                Text(title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                    .foregroundStyle(primaryColor)
                    .lineLimit(1)
                    .truncationMode(.tail)

                if let subtitle, !subtitle.isEmpty {
                    Text(subtitle)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium))
                        .foregroundStyle(detailColor)
                        .lineLimit(1)
                }
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)

        case .outputRow(let iconName, let isLive):
            HStack(spacing: 8) {
                ZStack(alignment: .topTrailing) {
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(primaryColor)
                        .frame(width: 18)
                    if isLive {
                        Circle()
                            .fill(p.positive)
                            .frame(width: 5.5, height: 5.5)
                            .offset(x: 3, y: -2)
                    }
                }

                VStack(alignment: .leading, spacing: 1) {
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                    if let subtitle, !subtitle.isEmpty {
                        Text(subtitle)
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium))
                            .foregroundStyle(detailColor)
                            .lineLimit(1)
                    }
                }

                Spacer(minLength: 4)

                pctText
                    .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 10)

        case .matrixHeader(let os):
            VStack(spacing: 2) {
                if muted {
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.muted)
                        .frame(height: 14)
                } else {
                    HostOSLogo(os: os, style: .micro, tint: primaryColor)
                }
                Text(title)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .medium))
                    .foregroundStyle(detailColor)
                    .lineLimit(1)
                pctText
                    .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(primaryColor)
                    .fixedSize()
            }
            .padding(.horizontal, 4)

        case .matrixOutput(let iconName, let isLive):
            HStack(spacing: 7) {
                ZStack(alignment: .topTrailing) {
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(primaryColor)
                        .frame(width: 17)
                    if isLive {
                        Circle()
                            .fill(p.positive)
                            .frame(width: 5, height: 5)
                            .offset(x: 3, y: -2)
                    }
                }

                VStack(alignment: .leading, spacing: 1) {
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                        .foregroundStyle(primaryColor)
                        .lineLimit(1)
                        .truncationMode(.tail)
                    pctText
                        .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                        .foregroundStyle(detailColor)
                        .fixedSize()
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 9)
        }
    }
}

// MARK: - Audio-01 · Mixer Summary Card (A01 / A03 / A04)

struct UIP4AudioSummaryCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    var compact: Bool = false
    var showPanelVisibilityToggle: Bool = true
    var showExpandToggle: Bool = false

    @Environment(\.uiTheme) private var theme

    private var disambiguatedOutputs: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.outputDescriptors(outputs: coordinator.outputs, hosts: coordinator.hosts)
        )
    }

    private var disambiguatedMics: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.micDescriptors(mics: coordinator.mics, hosts: coordinator.hosts)
        )
    }

    private var onlineOutputs: [AudioMixerOutputRow] {
        coordinator.outputs.filter(\.isOnline)
    }

    private var activeMicLabel: String {
        if let micId = coordinator.activeMicGlobalId,
           let mic = coordinator.mics.first(where: { $0.globalId == micId }) {
            let name = disambiguatedMics[mic.globalId] ?? mic.displayName
            if coordinator.isMicActivelyCapturing(mic.globalId) {
                return "\(name)（采集中）"
            }
            return "\(name)（待机）"
        }
        return "未选择麦克风"
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio01)
        let summary = coordinator.collapsedMasterSummary
        let hasOutputs = !coordinator.outputs.isEmpty
        let labels = disambiguatedOutputs
        let masterTargetTitle = coordinator.collapsedMasterTargetTitle

        UIBaseGroup(
            title: "混音器摘要",
            subtitle: "\(UIP4AudioSettings.AudioVolumeKind.masterOutput.label) · \(masterTargetTitle)"
        ) {
            HStack(spacing: 6) {
                if coordinator.aecCurrentlyActive {
                    Text("AEC 运行中")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                        .foregroundStyle(p.positiveText)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background {
                            Capsule().fill(p.positiveWash)
                        }
                }
                if showExpandToggle {
                    UIBaseActionButton(
                        title: coordinator.routerExpanded ? "收起路由" : "展开路由",
                        systemImage: coordinator.routerExpanded ? "chevron.up" : "chevron.down",
                        variant: .standard,
                        compact: true
                    ) {
                        coordinator.routerExpanded.toggle()
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // 1. Master Volume Bar (Zero Scroll Wheel) + Mute Toggle
                VStack(alignment: .leading, spacing: 5) {
                    HStack(spacing: p.spaceInline) {
                        Text(UIP4AudioSettings.AudioVolumeKind.masterOutput.label)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                        Spacer(minLength: 4)
                        Text(summary.muted ? "已静音 (\(summary.volume)%)" : "\(summary.volume)%")
                            .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(summary.muted ? p.muted : p.ink)
                    }

                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: summary.muted ? "已静音" : "静音",
                            systemImage: summary.muted ? "speaker.slash.fill" : "speaker.wave.2.fill",
                            variant: summary.muted ? .prominent : .standard,
                            isDisabled: !hasOutputs,
                            compact: true,
                            accessibilityHintText: summary.muted ? "取消总输出静音" : "总输出静音"
                        ) {
                            coordinator.toggleCollapsedMasterMute()
                        }

                        UIP4AudioNoWheelSlider(
                            kind: .masterOutput,
                            accessibilityTitle: masterTargetTitle,
                            value: summary.volume,
                            isMuted: summary.muted,
                            isDisabled: !hasOutputs,
                            adapter: adapter,
                            onBegin: { coordinator.beginMasterVolumeDrag() },
                            onPreview: { coordinator.previewCollapsedMasterVolume($0) },
                            onCommit: { coordinator.commitCollapsedMasterVolume($0) }
                        )
                    }
                }

                // 2. Primary Output & Input Summary Readouts (Full Mode)
                if !compact {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "主输出摘要",
                            valueText: masterTargetTitle,
                            status: summary.hasActiveOutputs ? .positive : .normal,
                            reason: "在线输出 \(onlineOutputs.count) 台",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "当前输入摘要",
                            valueText: activeMicLabel,
                            status: coordinator.activeMicGlobalId.map { coordinator.isMicActivelyCapturing($0) } == true ? .positive : .normal,
                            reason: "在线麦克风 \(coordinator.mics.filter(\.isOnline).count) 台",
                            prominentNumber: false
                        )
                    }
                }

                // 3. Online Outputs Quick Strip (Stable ID + Disambiguated Host Name)
                if !onlineOutputs.isEmpty {
                    VStack(alignment: .leading, spacing: 6) {
                        Text("在线输出设备（\(onlineOutputs.count)）")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)

                        UIBaseFlowLayout(spacing: 6, lineSpacing: 6) {
                            ForEach(onlineOutputs, id: \.globalId) { output in
                                let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                                let isMuted = output.muted || output.isSuspendedByDisconnect
                                let displayLabel = labels[output.globalId] ?? output.displayName
                                Button {
                                    coordinator.focusedOutputId = output.globalId
                                    coordinator.toggleOutputMute(globalId: output.globalId)
                                } label: {
                                    HStack(spacing: 5) {
                                        Circle()
                                            .fill(live ? p.positive : p.muted)
                                            .frame(width: 6, height: 6)
                                        Image(systemName: isMuted ? "speaker.slash" : UIP4AudioViewHelpers.iconName(for: output.kind))
                                            .font(.system(size: 11, weight: .medium))
                                        Text(displayLabel)
                                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium))
                                            .lineLimit(1)
                                        Text(isMuted ? "静音" : "\(output.volume)%")
                                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold, forceTabular: true))
                                            .foregroundStyle(isMuted ? p.muted : p.secondary)
                                    }
                                    .foregroundStyle(isMuted ? p.muted : p.ink)
                                    .padding(.horizontal, 9)
                                    .padding(.vertical, 5)
                                    .background {
                                        Capsule().fill(p.tile)
                                    }
                                    .overlay {
                                        Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                                    }
                                }
                                .buttonStyle(.plain)
                                .help("\(displayLabel) · 点击切换静音")
                                .accessibilityLabel("\(displayLabel)，\(isMuted ? "已静音" : "\(output.volume)%")")
                            }
                        }
                    }
                } else {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "暂无在线输出设备",
                        reason: "检测到可用的本机或协同主机发声设备后将自动显示。"
                    )
                }

                // 3.5 A15 Read-Only Speaker-Guard Notice (Headphone Disconnect Auto-Mute Protection)
                let suspendedOutputs = coordinator.outputs.filter(\.isSuspendedByDisconnect)
                if !suspendedOutputs.isEmpty {
                    let suspendedNames = suspendedOutputs
                        .map { labels[$0.globalId] ?? $0.displayName }
                        .joined(separator: "、")
                    UIBaseInlineNotice(
                        kind: .restricted,
                        title: "耳机已断开 · 已自动静音防止外放",
                        reason: "受保护设备：\(suspendedNames)。该防外放静音状态将持续保留，直至您重新接入耳机或主动调整音量。"
                    )
                }

                // 4. A01 <-> D05 Mutual Exclusion Toggle (Never stops audio session when hidden)
                if showPanelVisibilityToggle {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    UIBaseSettingsRow(
                        title: "在快捷面板显示音频卡片",
                        summary: state.showAudioMixerInPanel
                            ? "已开启 · 快捷面板「屏幕」页与显示器控制已收起重复的显示器硬件音量滑杆"
                            : "已隐藏 · 后台音频会话继续运行，并已立即恢复支持音频的显示器硬件音量滑杆（D05）",
                        systemImage: "slider.horizontal.3"
                    ) {
                        UIBaseToggle(
                            value: state.showAudioMixerInPanel,
                            label: "在快捷面板显示音频卡片"
                        ) { next in
                            state.showAudioMixerInPanel = next
                        }
                    }
                }
            }
        }
    }
}

// MARK: - Audio-01 · Hidden Card Recovery State (Quick Panel Audio Tab when A01 == false)

struct UIP4AudioHiddenRecoveryCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var onDismissQuickPanel: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio01)

        UIBaseGroup(
            title: "音频卡片已隐藏",
            subtitle: "后台音频会话保持运行，显示器硬件音量（D05）已恢复显示"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "当前已关闭快捷面板音频卡片",
                    reason: "隐藏音频卡片不会停止正在运行的跨设备音频混音与麦克风分发；同时「屏幕」页已自动恢复支持音频的显示器硬件音量滑杆。",
                    primaryActionTitle: "重新显示音频卡片",
                    onPrimaryAction: {
                        state.showAudioMixerInPanel = true
                    },
                    secondaryActionTitle: "打开控制中心音频设置",
                    onSecondaryAction: {
                        onDismissQuickPanel?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .audio),
                            fromQuickPanel: true
                        )
                    }
                )
            }
        }
    }
}

// MARK: - Audio-02 · Router View Mode Picker (A02 — Command-Free, Independent from Global Theme)

struct UIP4AudioViewModePicker: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio02)

        if compact {
            let items = AudioRouterViewMode.allCases.map { mode in
                UIBaseOptionItem(id: mode, title: mode.displayName, systemImage: mode.sfSymbol)
            }
            UIBaseOptionGroup(
                items: items,
                mode: .single(
                    selected: coordinator.routerViewMode,
                    onSelect: { mode in
                        adapter.setAudioRouterViewMode(mode)
                    }
                ),
                height: 32
            )
            .accessibilityLabel("音频路由视图切换")
        } else {
            UIBaseGroup(
                title: "路由视图模式",
                subtitle: "场景磁带、触点矩阵与监听转盘共享同一底层路由状态，切换视图不会改写连线或重启会话"
            ) {
                HStack(spacing: p.spaceRow) {
                    ForEach(AudioRouterViewMode.allCases) { mode in
                        let isSelected = (coordinator.routerViewMode == mode)
                        let shape = RoundedRectangle(cornerRadius: max(10, p.radiusWell + 4), style: .continuous)

                        Button {
                            adapter.setAudioRouterViewMode(mode)
                        } label: {
                            VStack(alignment: .leading, spacing: 6) {
                                HStack(spacing: 6) {
                                    Image(systemName: mode.sfSymbol)
                                        .font(.system(size: 14, weight: .semibold))
                                        .foregroundStyle(isSelected ? p.onSelected : p.ink)
                                    Text(mode.displayName)
                                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                                        .foregroundStyle(isSelected ? p.onSelected : p.ink)
                                    Spacer(minLength: 4)
                                    if isSelected {
                                        Image(systemName: "checkmark.circle.fill")
                                            .font(.system(size: 13, weight: .semibold))
                                            .foregroundStyle(p.onSelected)
                                    }
                                }
                                Text(mode.tagline)
                                    .font(p.captionFont)
                                    .foregroundStyle(isSelected ? p.onSelected.opacity(0.82) : p.secondary)
                                    .lineLimit(2)
                            }
                            .padding(12)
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
                        .accessibilityLabel("\(mode.displayName)，\(mode.tagline)")
                        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
                    }
                }
            }
        }
    }
}

// MARK: - Audio-04 · Scene Tape Router (A05)

struct UIP4AudioTapeView: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme
    @State private var isEditingRoutes = false
    @State private var editingOutputId: String? = nil

    private var disambiguatedOutputs: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.outputDescriptors(outputs: coordinator.outputs, hosts: coordinator.hosts)
        )
    }

    private var liveCount: Int {
        coordinator.outputs.filter { coordinator.isOutputLive(outputGlobalId: $0.globalId) }.count
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio04)
        let labels = disambiguatedOutputs

        VStack(alignment: .leading, spacing: p.spaceRow) {
            // 1. Host Source Ratio Bar (Audio-03: .hostSourceRatio)
            if !coordinator.hosts.isEmpty {
                VStack(alignment: .leading, spacing: 5) {
                    Text(UIP4AudioSettings.AudioVolumeKind.hostSourceRatio.label)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)

                    HStack(spacing: p.spaceInline) {
                        ForEach(coordinator.hosts) { host in
                            let os = UIP4AudioViewHelpers.hostOS(for: host)
                            let hostSubtitle: String? = {
                                if let hint = host.captureUnavailableHint, !hint.isEmpty {
                                    return hint
                                }
                                return compact ? nil : host.osLabel
                            }()
                            UIP4AudioVolumeTile(
                                volumeKind: .hostSourceRatio,
                                title: host.shortName,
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
            }

            // 2. Tape Deck Header & Flip Editing Switch
            HStack(spacing: p.spaceInline) {
                HStack(spacing: 6) {
                    Circle()
                        .fill(liveCount > 0 ? p.positive : p.muted)
                        .frame(width: 7, height: 7)
                    Text(isEditingRoutes ? "翻面编辑连线 · 仅修改所选输出接入的音源" : "场景磁带 · \(liveCount) 路活跃输出")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .lineLimit(1)
                }

                Spacer(minLength: 6)

                UIBaseActionButton(
                    title: isEditingRoutes ? "完成" : "翻面编辑连线",
                    systemImage: isEditingRoutes ? "checkmark" : "arrow.2.squarepath",
                    variant: isEditingRoutes ? .prominent : .outlined,
                    compact: true,
                    accessibilityHintText: isEditingRoutes ? "退出编辑态，不重写现有路由" : "翻转卡片编辑每个输出设备接入的主机音源"
                ) {
                    editingOutputId = nil
                    isEditingRoutes.toggle()
                }
            }

            // 3. Front (Output Cards) or Back (Per-Output Route Editor)
            if coordinator.outputs.isEmpty {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "暂无输出设备",
                    reason: "接入扬声器、耳机或外接显示器音频后将在此显示。"
                )
            } else if isEditingRoutes {
                backRouteEditor(palette: p, labels: labels)
            } else {
                frontOutputDeck(palette: p, labels: labels)
            }
        }
    }

    private func frontOutputDeck(
        palette p: UIThemePaletteBridge,
        labels: [String: String]
    ) -> some View {
        let cols = compact ? 2 : 3
        let chunks = AudioRouterHelpers.chunked(coordinator.outputs, size: cols)

        return VStack(alignment: .leading, spacing: p.spaceInline) {
            // Minimal Monochrome Tape Deck Status Bar (Tap to flip)
            Button {
                isEditingRoutes = true
            } label: {
                HStack(spacing: p.spaceRow) {
                    Image(systemName: "recordingtape")
                        .font(.system(size: compact ? 18 : 22, weight: .medium))
                        .foregroundStyle(p.ink)
                        .frame(width: compact ? 32 : 38, height: compact ? 32 : 38)
                        .background {
                            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                .fill(p.surface)
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                        }

                    VStack(alignment: .leading, spacing: 2) {
                        Text(liveCount > 0 ? "正在向 \(liveCount) 台设备输出混音" : "当前无活跃输出")
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                        Text("点击翻面为单台输出勾选或断开主机音源")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }

                    Spacer(minLength: 4)

                    Image(systemName: "arrow.triangle.2.circlepath")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.secondary)
                }
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background {
                    RoundedRectangle(cornerRadius: max(10, p.radiusWell + 2), style: .continuous)
                        .fill(p.tile)
                }
                .overlay {
                    RoundedRectangle(cornerRadius: max(10, p.radiusWell + 2), style: .continuous)
                        .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                }
                .contentShape(RoundedRectangle(cornerRadius: max(10, p.radiusWell + 2), style: .continuous))
            }
            .buttonStyle(.plain)

            Text(UIP4AudioSettings.AudioVolumeKind.outputDeviceVolume.label)
                .font(p.captionFont)
                .foregroundStyle(p.secondary)

            VStack(spacing: p.spaceInline) {
                ForEach(Array(chunks.enumerated()), id: \.offset) { _, rowItems in
                    HStack(spacing: p.spaceInline) {
                        ForEach(rowItems, id: \.globalId) { output in
                            let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                            let isMuted = output.muted || output.isSuspendedByDisconnect
                            let displayLabel = labels[output.globalId] ?? output.displayName
                            let routedNames = AudioRouterHelpers.joinedRoutedHostNames(
                                routedHostIds: output.routedHostIds,
                                hosts: coordinator.hosts,
                                separator: " + "
                            )
                            let hostOS = UIP4AudioViewHelpers.hostOS(forHostId: output.descriptor.hostId, hosts: coordinator.hosts)

                            VStack(alignment: .leading, spacing: 4) {
                                UIP4AudioVolumeTile(
                                    volumeKind: .outputDeviceVolume,
                                    title: displayLabel,
                                    subtitle: routedNames.isEmpty ? "未接线" : "接入：\(routedNames)",
                                    accessibilityTitle: displayLabel,
                                    volume: output.volume,
                                    muted: isMuted,
                                    style: .outputCard(
                                        iconName: UIP4AudioViewHelpers.iconName(for: output.kind),
                                        isLive: live,
                                        hostOS: hostOS
                                    ),
                                    isDisabled: output.isSuspendedByDisconnect && !output.isOnline,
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

                                // D14 forward-looking slot: hidden when backend provides no sync metadata
                                UIP4AudioD14SyncSlotBadge(slot: .empty)
                            }
                        }

                        if rowItems.count < cols {
                            ForEach(0..<(cols - rowItems.count), id: \.self) { _ in
                                Color.clear
                                    .frame(maxWidth: .infinity)
                                    .frame(height: 60)
                            }
                        }
                    }
                }
            }
        }
    }

    private func backRouteEditor(
        palette p: UIThemePaletteBridge,
        labels: [String: String]
    ) -> some View {
        let groups = AudioRouterHelpers.groupedOutputs(coordinator: coordinator)
        let innerRadius = max(10, p.radiusWell + 2)

        return VStack(alignment: .leading, spacing: p.spaceRow) {
            ForEach(groups) { group in
                VStack(alignment: .leading, spacing: 6) {
                    HStack(spacing: 6) {
                        HostOSLogo(os: group.hostOS, style: .custom(width: 14), tint: p.secondary)
                        Text(group.hostTitle)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }

                    ForEach(group.items, id: \.globalId) { output in
                        let isEditingThis = (editingOutputId == output.globalId)
                        let displayLabel = labels[output.globalId] ?? output.displayName
                        let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                        let routedSet = Set(output.routedHostIds)
                        let routedNames = AudioRouterHelpers.joinedRoutedHostNames(
                            routedHostIds: output.routedHostIds,
                            hosts: coordinator.hosts,
                            separator: " + "
                        )

                        VStack(alignment: .leading, spacing: 8) {
                            HStack(spacing: p.spaceInline) {
                                Image(systemName: UIP4AudioViewHelpers.iconName(for: output.kind))
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                    .frame(width: 18)

                                VStack(alignment: .leading, spacing: 2) {
                                    Text(displayLabel)
                                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13, weightOverride: .semibold))
                                        .foregroundStyle(p.ink)
                                        .lineLimit(1)
                                    Text(routedNames.isEmpty ? "当前未接入主机音源" : "已接入：\(routedNames)")
                                        .font(p.captionFont)
                                        .foregroundStyle(p.secondary)
                                        .lineLimit(1)
                                }

                                Spacer(minLength: 4)

                                UIBaseActionButton(
                                    title: isEditingThis ? "收起" : "选音源",
                                    systemImage: isEditingThis ? "chevron.up" : "slider.horizontal.3",
                                    variant: isEditingThis ? .prominent : .outlined,
                                    isDisabled: isDisabled,
                                    compact: true
                                ) {
                                    editingOutputId = isEditingThis ? nil : output.globalId
                                }
                            }

                            if isEditingThis {
                                VStack(alignment: .leading, spacing: 6) {
                                    ForEach(coordinator.hosts) { host in
                                        let isConnected = routedSet.contains(host.hostId)
                                        Button {
                                            if let cmd = UIP4AudioSettings.AudioRouteCommandIdentity.makeRouteCommand(
                                                hostId: host.hostId,
                                                outputEndpointId: output.globalId,
                                                connected: !isConnected
                                            ) {
                                                coordinator.setOutputHostRoute(
                                                    outputGlobalId: cmd.identity.outputEndpointId,
                                                    hostId: cmd.identity.hostId,
                                                    connected: cmd.connected
                                                )
                                            }
                                        } label: {
                                            HStack(spacing: 8) {
                                                HostOSLogo(
                                                    os: UIP4AudioViewHelpers.hostOS(for: host),
                                                    style: .micro,
                                                    tint: isConnected ? p.onSelected : p.ink
                                                )
                                                Text(host.name)
                                                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: .medium))
                                                Spacer(minLength: 4)
                                                Text(isConnected ? "已接入" : "未接入")
                                                    .font(p.captionFont)
                                                Image(systemName: isConnected ? "checkmark" : "plus")
                                                    .font(.system(size: 11.5, weight: .semibold))
                                            }
                                            .foregroundStyle(isConnected ? p.onSelected : p.ink)
                                            .padding(.horizontal, 10)
                                            .padding(.vertical, 7)
                                            .frame(maxWidth: .infinity, alignment: .leading)
                                            .background {
                                                RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                                    .fill(isConnected ? p.selected : p.surface)
                                            }
                                            .overlay {
                                                RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                                                    .strokeBorder(
                                                        isConnected ? p.selected : p.effectiveContourColor,
                                                        lineWidth: p.effectiveContourWidth
                                                    )
                                            }
                                            .contentShape(RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous))
                                        }
                                        .buttonStyle(.plain)
                                        .disabled(isDisabled)
                                    }

                                    HStack(spacing: 8) {
                                        UIBaseActionButton(
                                            title: "断开全部音源",
                                            systemImage: "xmark.circle",
                                            variant: .destructive,
                                            isDisabled: isDisabled || output.routedHostIds.isEmpty,
                                            compact: true
                                        ) {
                                            coordinator.disconnectAllOutputRoutes(outputGlobalId: output.globalId)
                                        }

                                        Spacer(minLength: 4)

                                        // "完成" ONLY exits editing mode and NEVER rewrites routes!
                                        UIBaseActionButton(
                                            title: "完成",
                                            systemImage: "checkmark",
                                            variant: .prominent,
                                            compact: true
                                        ) {
                                            editingOutputId = nil
                                        }
                                    }
                                }
                                .padding(.top, 2)
                            }
                        }
                        .padding(10)
                        .background {
                            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                                .fill(p.tile)
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                        }
                    }
                }
            }
        }
    }
}

// MARK: - Audio-05 · Contact Matrix Router (A06 — 4 Cell States + Stable (hostId, outputEndpointId))

struct UIP4AudioMatrixView: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme
    @State private var pendingCells: Set<UIP4AudioSettings.AudioRouteCommandIdentity.RouteEndpointIdentity> = []

    private var disambiguatedOutputs: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.outputDescriptors(outputs: coordinator.outputs, hosts: coordinator.hosts)
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio05)
        let groups = AudioRouterHelpers.groupedOutputs(coordinator: coordinator)
        let hosts = coordinator.hosts
        let labels = disambiguatedOutputs

        VStack(alignment: .leading, spacing: p.spaceInline) {
            if coordinator.outputs.isEmpty || hosts.isEmpty {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "触点矩阵暂不可用",
                    reason: "需要至少 1 台音源主机与 1 台在线输出设备。"
                )
            } else {
                // Header Row: Axis Legend + Host Source Ratio Columns
                HStack(spacing: 6) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("输出设备 \\ 音源主机")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                            .foregroundStyle(p.secondary)
                        Text("按稳定设备 ID 派发")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10, weightOverride: .regular))
                            .foregroundStyle(p.muted)
                    }
                    .frame(width: compact ? 132 : 196, alignment: .leading)

                    ForEach(hosts, id: \.hostId) { host in
                        let os = UIP4AudioViewHelpers.hostOS(for: host)
                        UIP4AudioVolumeTile(
                            volumeKind: .hostSourceRatio,
                            title: host.shortName,
                            subtitle: host.captureUnavailableHint,
                            accessibilityTitle: host.name,
                            volume: host.volume,
                            muted: host.muted,
                            style: .matrixHeader(os: os),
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
                        .frame(maxWidth: .infinity)
                    }
                }

                // Output Rows Grouped by Host
                ForEach(groups) { group in
                    HStack(spacing: 5) {
                        HostOSLogo(os: group.hostOS, style: .custom(width: 13), tint: p.secondary)
                        Text(group.hostTitle)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }
                    .padding(.top, 4)

                    ForEach(group.items, id: \.globalId) { output in
                        let routedSet = Set(output.routedHostIds)
                        let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                        let isMuted = output.muted || output.isSuspendedByDisconnect
                        let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                        let displayLabel = labels[output.globalId] ?? output.displayName

                        HStack(spacing: 6) {
                            UIP4AudioVolumeTile(
                                volumeKind: .outputDeviceVolume,
                                title: displayLabel,
                                subtitle: nil,
                                accessibilityTitle: displayLabel,
                                volume: output.volume,
                                muted: isMuted,
                                style: .matrixOutput(
                                    iconName: UIP4AudioViewHelpers.iconName(for: output.kind),
                                    isLive: live
                                ),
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
                            .frame(width: compact ? 132 : 196)

                            ForEach(hosts, id: \.hostId) { host in
                                let identity = UIP4AudioSettings.AudioRouteCommandIdentity.RouteEndpointIdentity(
                                    hostId: host.hostId,
                                    outputEndpointId: output.globalId
                                )
                                let isConnected = routedSet.contains(host.hostId)
                                let eff = coordinator.effectiveOutputVolume(
                                    outputGlobalId: output.globalId,
                                    hostId: host.hostId
                                )
                                let cellState: UIP4AudioSettings.AudioRouteCommandIdentity.MatrixCellState = {
                                    if pendingCells.contains(identity) {
                                        return .pending
                                    }
                                    if !isConnected {
                                        return .disconnected
                                    }
                                    if eff == 0 || host.muted || isMuted {
                                        return .connectedMuted
                                    }
                                    return .connected
                                }()

                                matrixCellButton(
                                    host: host,
                                    output: output,
                                    outputLabel: displayLabel,
                                    state: cellState,
                                    effectiveVolume: eff,
                                    isDisabled: isDisabled,
                                    palette: p
                                )
                                .frame(maxWidth: .infinity)
                            }
                        }
                    }
                }

                // 4-state legend
                HStack(spacing: 12) {
                    legendDot(color: p.positive, label: "已接通", palette: p)
                    legendDot(color: p.warning, label: "已接通但静音", palette: p)
                    legendDot(color: p.secondary, label: "确认中", palette: p)
                    legendDot(color: p.muted, label: "未连接", palette: p)
                }
                .padding(.top, 4)
            }
        }
    }

    private func legendDot(color: Color, label: String, palette p: UIThemePaletteBridge) -> some View {
        HStack(spacing: 4) {
            Circle().fill(color).frame(width: 6, height: 6)
            Text(label).font(p.captionFont).foregroundStyle(p.secondary)
        }
    }

    private func matrixCellButton(
        host: AudioMixerHostRow,
        output: AudioMixerOutputRow,
        outputLabel: String,
        state: UIP4AudioSettings.AudioRouteCommandIdentity.MatrixCellState,
        effectiveVolume: Int,
        isDisabled: Bool,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let shape = RoundedRectangle(cornerRadius: max(8, p.radiusWell + 2), style: .continuous)
        let a11yLabel = UIP4AudioSettings.AudioRouteCommandIdentity.matrixAccessibilityLabel(
            hostName: host.name,
            outputName: outputLabel,
            state: state
        )

        let bgColor: Color = {
            switch state {
            case .connected: return p.selected
            case .connectedMuted: return p.warningWash
            case .pending: return p.hover
            case .disconnected: return p.tile
            }
        }()

        let fgColor: Color = {
            switch state {
            case .connected: return p.onSelected
            case .connectedMuted: return p.warningText
            case .pending: return p.secondary
            case .disconnected: return p.muted
            }
        }()

        return Button {
            guard !isDisabled, state != .pending else { return }
            let targetConnected = !state.isConnected
            guard let cmd = UIP4AudioSettings.AudioRouteCommandIdentity.makeRouteCommand(
                hostId: host.hostId,
                outputEndpointId: output.globalId,
                connected: targetConnected
            ) else {
                return
            }
            pendingCells.insert(cmd.identity)
            coordinator.setOutputHostRoute(
                outputGlobalId: cmd.identity.outputEndpointId,
                hostId: cmd.identity.hostId,
                connected: cmd.connected
            )
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
                pendingCells.remove(cmd.identity)
            }
        } label: {
            VStack(spacing: 2) {
                switch state {
                case .connected:
                    Image(systemName: "waveform")
                        .font(.system(size: 13, weight: .semibold))
                    Text("\(effectiveVolume)%")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold, forceTabular: true))
                case .connectedMuted:
                    Image(systemName: "speaker.slash")
                        .font(.system(size: 12.5, weight: .semibold))
                    Text("已静音")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10, weightOverride: .semibold))
                case .pending:
                    ProgressView()
                        .controlSize(.mini)
                    Text("确认中")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10, weightOverride: .medium))
                case .disconnected:
                    Image(systemName: "plus")
                        .font(.system(size: 13, weight: .semibold))
                }
            }
            .foregroundStyle(fgColor)
            .frame(maxWidth: .infinity)
            .frame(height: 50)
            .background {
                shape.fill(bgColor)
            }
            .overlay {
                shape.strokeBorder(
                    state == .connected ? p.selected : (state == .connectedMuted ? p.warning.opacity(0.6) : p.effectiveContourColor),
                    lineWidth: p.effectiveContourWidth
                )
            }
            .overlay(alignment: .topTrailing) {
                if state == .connected {
                    Circle()
                        .fill(p.positive)
                        .frame(width: 5.5, height: 5.5)
                        .padding(6)
                }
            }
            .opacity(isDisabled ? 0.45 : 1.0)
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .help(a11yLabel)
        .accessibilityLabel(a11yLabel)
        .accessibilityAddTraits(state.isConnected ? [.isButton, .isSelected] : .isButton)
    }
}

// MARK: - Audio-06 · Monitoring Dial (A07, G10 Window-Scoped Instance Isolation, Zero Wheel)

struct UIP4AudioDialView: View {
    let windowId: String
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme
    /// Window-scoped local focus so Quick Panel and Control Center dials remain strictly independent (G10).
    @State private var localFocusedOutputId: String? = nil

    private var disambiguatedOutputs: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.outputDescriptors(outputs: coordinator.outputs, hosts: coordinator.hosts)
        )
    }

    private var focusedOutput: AudioMixerOutputRow? {
        if let localId = localFocusedOutputId,
           let match = coordinator.outputs.first(where: { $0.globalId == localId }) {
            return match
        }
        if let coordMatch = coordinator.outputs.first(where: { $0.globalId == coordinator.focusedOutputId }) {
            return coordMatch
        }
        return coordinator.outputs.first
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio06)
        let labels = disambiguatedOutputs

        VStack(alignment: .leading, spacing: p.spaceRow) {
            if coordinator.outputs.isEmpty {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "暂无输出设备",
                    reason: "接入发声设备后可使用监听转盘精细调音。"
                )
            } else {
                // 1. Scrollable Focus Output Dock (Scoped to this windowId)
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 6) {
                        ForEach(coordinator.outputs, id: \.globalId) { output in
                            let isChosen = (output.globalId == focusedOutput?.globalId)
                            let live = coordinator.isOutputLive(outputGlobalId: output.globalId)
                            let displayLabel = labels[output.globalId] ?? output.displayName
                            let dockKey = UIP4AudioSettings.AudioRouteCommandIdentity.DialInstanceKey(
                                windowId: windowId,
                                outputEndpointId: output.globalId,
                                part: "dock"
                            )

                            Button {
                                localFocusedOutputId = output.globalId
                            } label: {
                                HStack(spacing: 6) {
                                    Circle()
                                        .fill(live ? p.positive : p.muted)
                                        .frame(width: 6, height: 6)
                                    Image(systemName: UIP4AudioViewHelpers.iconName(for: output.kind))
                                        .font(.system(size: 12, weight: .medium))
                                    Text(displayLabel)
                                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: isChosen ? .semibold : .medium))
                                        .lineLimit(1)
                                }
                                .foregroundStyle(isChosen ? p.onSelected : p.ink)
                                .padding(.horizontal, 10)
                                .padding(.vertical, 6)
                                .background {
                                    Capsule().fill(isChosen ? p.selected : p.tile)
                                }
                                .overlay {
                                    Capsule().strokeBorder(
                                        isChosen ? p.selected : p.effectiveContourColor,
                                        lineWidth: p.effectiveContourWidth
                                    )
                                }
                            }
                            .buttonStyle(.plain)
                            .id(dockKey.compositeKey)
                        }
                    }
                }

                // 2. Precision Rotary Knob + ±1% Trim Buttons
                if let output = focusedOutput {
                    let displayLabel = labels[output.globalId] ?? output.displayName
                    let isDisabled = output.isSuspendedByDisconnect && !output.isOnline
                    let isMuted = output.muted || output.isSuspendedByDisconnect
                    let knobKey = UIP4AudioSettings.AudioRouteCommandIdentity.DialInstanceKey(
                        windowId: windowId,
                        outputEndpointId: output.globalId,
                        part: "knob"
                    )

                    HStack(alignment: .center, spacing: p.spaceRow) {
                        Spacer(minLength: 0)

                        UIBaseActionButton(
                            title: "-1%",
                            systemImage: "minus",
                            variant: .standard,
                            isDisabled: isDisabled || output.volume <= 0,
                            compact: true,
                            accessibilityHintText: "降低 \(displayLabel) 音量 1%"
                        ) {
                            let next = UIP4AudioSettings.AudioRouteCommandIdentity.stepDialVolumeOnePercent(
                                current: output.volume,
                                increase: false
                            )
                            coordinator.commitOutputVolume(globalId: output.globalId, volume: next)
                        }

                        UIP4AudioRotaryKnob(
                            instanceKey: knobKey,
                            outputLabel: displayLabel,
                            iconName: UIP4AudioViewHelpers.iconName(for: output.kind),
                            volume: output.volume,
                            muted: isMuted,
                            isDisabled: isDisabled,
                            diameter: compact ? 138 : 158,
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
                        .id(knobKey.compositeKey)

                        UIBaseActionButton(
                            title: "+1%",
                            systemImage: "plus",
                            variant: .standard,
                            isDisabled: isDisabled || output.volume >= 100,
                            compact: true,
                            accessibilityHintText: "提高 \(displayLabel) 音量 1%"
                        ) {
                            let next = UIP4AudioSettings.AudioRouteCommandIdentity.stepDialVolumeOnePercent(
                                current: output.volume,
                                increase: true
                            )
                            coordinator.commitOutputVolume(globalId: output.globalId, volume: next)
                        }

                        Spacer(minLength: 0)
                    }

                    // D14 forward-looking slot for focused output (hidden when empty)
                    UIP4AudioD14SyncSlotBadge(slot: .empty)

                    // 3. Per-Host Source Volume + Route Switch for Focused Output
                    if !coordinator.hosts.isEmpty {
                        VStack(alignment: .leading, spacing: 6) {
                            Text("接入「\(displayLabel)」的音源主机")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)

                            ForEach(coordinator.hosts, id: \.hostId) { host in
                                let isConnected = output.routedHostIds.contains(host.hostId)
                                let os = UIP4AudioViewHelpers.hostOS(for: host)

                                HStack(spacing: p.spaceInline) {
                                    UIP4AudioVolumeTile(
                                        volumeKind: .hostSourceRatio,
                                        title: host.name,
                                        subtitle: UIP4AudioSettings.AudioVolumeKind.hostSourceRatio.label,
                                        accessibilityTitle: host.name,
                                        volume: host.volume,
                                        muted: host.muted,
                                        style: .hostInline(os: os),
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

                                    UIBaseActionButton(
                                        title: isConnected ? "已接入" : "切入",
                                        systemImage: isConnected ? "checkmark" : "power",
                                        variant: isConnected ? .prominent : .outlined,
                                        isDisabled: isDisabled,
                                        compact: true,
                                        accessibilityHintText: isConnected
                                            ? "断开 \(host.name) 至 \(displayLabel)"
                                            : "接通 \(host.name) 至 \(displayLabel)"
                                    ) {
                                        if let cmd = UIP4AudioSettings.AudioRouteCommandIdentity.makeRouteCommand(
                                            hostId: host.hostId,
                                            outputEndpointId: output.globalId,
                                            connected: !isConnected
                                        ) {
                                            coordinator.setOutputHostRoute(
                                                outputGlobalId: cmd.identity.outputEndpointId,
                                                hostId: cmd.identity.hostId,
                                                connected: cmd.connected
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        .onAppear {
            if localFocusedOutputId == nil {
                localFocusedOutputId = coordinator.outputs.first(where: { $0.globalId == coordinator.focusedOutputId })?.globalId
                    ?? coordinator.outputs.first?.globalId
            }
        }
        .onChange(of: coordinator.outputs.map(\.globalId)) { liveIds in
            if let localId = localFocusedOutputId, !liveIds.contains(localId) {
                localFocusedOutputId = liveIds.first
            }
        }
    }
}

private struct UIP4AudioRotaryKnob: View {
    let instanceKey: UIP4AudioSettings.AudioRouteCommandIdentity.DialInstanceKey
    let outputLabel: String
    let iconName: String
    let volume: Int
    let muted: Bool
    let isDisabled: Bool
    let diameter: CGFloat
    @ObservedObject var adapter: UITransitionAdapter
    let onDragBegin: () -> Void
    let onTapToggleMute: () -> Void
    let onPreviewVolume: (Int) -> Void
    let onCommitVolume: (Int) -> Void

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @State private var isRotating = false
    @State private var dragStartPoint: CGPoint? = nil
    @State private var exactVolume: Double = 0
    @State private var lastAngleDeg: Double? = nil
    @State private var dragLockedPalette: UIThemePaletteBridge? = nil
    @State private var ignoreCurrentGestureUntilEnded = false

    private var currentDisplayedVolume: Int {
        max(0, min(100, isRotating ? Int(exactVolume.rounded()) : volume))
    }

    private func performKeyboardStep(_ delta: Int) {
        guard !isDisabled else { return }
        let base = currentDisplayedVolume
        let outcome = UIP4AudioSettings.AudioRouteCommandIdentity.rotateDial(
            current: base,
            delta: delta
        )
        guard outcome.volume != base else { return }
        onDragBegin()
        onPreviewVolume(outcome.volume)
        onCommitVolume(outcome.volume)
    }

    var body: some View {
        let p = dragLockedPalette ?? theme.palette
        let clampedVol = currentDisplayedVolume
        let angleDeg = Double(clampedVol) * 2.8 - 140.0
        let centerCoord = Double(diameter * 0.5)
        let innerDiameter = diameter * 0.72

        ZStack {
            // Radial Monochrome Ticks
            Canvas { ctx, size in
                let center = CGPoint(x: size.width * 0.5, y: size.height * 0.5)
                let outerR = min(size.width, size.height) * 0.48

                for i in 0...56 {
                    let deg = Double(i) * 5.0 - 140.0
                    let isMajor = (i % 4 == 0)
                    let tickLen: CGFloat = isMajor ? 9.0 : 5.0
                    let lineWidth: CGFloat = isMajor ? 2.0 : 1.25
                    let lit = (deg <= angleDeg) && !muted

                    let rad = (deg - 90.0) * .pi / 180.0
                    let cosA = CGFloat(cos(rad))
                    let sinA = CGFloat(sin(rad))

                    var path = Path()
                    path.move(to: CGPoint(x: center.x + outerR * cosA, y: center.y + outerR * sinA))
                    path.addLine(to: CGPoint(x: center.x + (outerR - tickLen) * cosA, y: center.y + (outerR - tickLen) * sinA))
                    ctx.stroke(
                        path,
                        with: .color(lit ? p.ink : p.line),
                        style: StrokeStyle(lineWidth: lineWidth, lineCap: .round)
                    )
                }
            }
            .frame(width: diameter, height: diameter)
            .allowsHitTesting(false)

            // Center Monochrome Knob Face
            ZStack {
                Circle()
                    .fill(p.surface)
                    .overlay {
                        Circle().strokeBorder(
                            isRotating ? p.ink : p.effectiveContourColor,
                            lineWidth: isRotating ? 1.5 : p.effectiveContourWidth
                        )
                    }
                    .shadow(
                        color: p.shadowsEnabled ? p.shadow : .clear,
                        radius: p.shadowsEnabled ? 5 : 0,
                        x: 0,
                        y: p.shadowsEnabled ? 3 : 0
                    )

                // Pointer Needle
                VStack {
                    Capsule()
                        .fill(muted ? p.muted : p.ink)
                        .frame(width: 3, height: 8)
                        .padding(.top, 7)
                    Spacer(minLength: 0)
                }
                .frame(width: innerDiameter, height: innerDiameter)
                .rotationEffect(.degrees(angleDeg))
                .animation((isRotating || p.reduceMotion) ? nil : p.feedbackAnimation, value: angleDeg)

                // Center Readout
                VStack(spacing: 2) {
                    HStack(alignment: .firstTextBaseline, spacing: 1) {
                        Text("\(clampedVol)")
                            .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 24, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(muted ? p.muted : p.ink)
                            .strikethrough(muted, color: p.muted)
                        Text("%")
                            .font(p.captionFont)
                            .foregroundStyle(muted ? p.muted : p.secondary)
                    }
                    Image(systemName: muted ? "speaker.slash" : iconName)
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(muted ? p.muted : p.secondary)
                    Text(muted ? "点击取消静音" : "点击静音")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 9.5, weightOverride: .medium))
                        .foregroundStyle(p.muted)
                }
            }
            .frame(width: innerDiameter, height: innerDiameter)
        }
        .frame(width: diameter, height: diameter)
        .opacity(isDisabled ? 0.48 : 1.0)
        .contentShape(Circle())
        .gesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { value in
                    guard !isDisabled, !ignoreCurrentGestureUntilEnded else { return }
                    let pt = value.location
                    if dragStartPoint == nil {
                        dragStartPoint = pt
                        exactVolume = Double(max(0, min(100, volume)))
                        lastAngleDeg = nil
                    }
                    let startPt = dragStartPoint ?? pt
                    let moveDist = hypot(Double(pt.x - startPt.x), Double(pt.y - startPt.y))
                    if !isRotating && moveDist >= UIP4AudioSettings.AudioMixerGestureMachine.horizontalDragThresholdPt {
                        isRotating = true
                        dragLockedPalette = theme.palette
                        adapter.themeRuntime.beginInteraction()
                        onDragBegin()
                    }
                    if isRotating {
                        let radius = hypot(Double(pt.x) - centerCoord, Double(pt.y) - centerCoord)
                        guard radius >= AudioRotaryKnobMath.minCenterRadiusPt else { return }
                        let curAngle = AudioRotaryKnobMath.polarAngleDegrees(
                            x: Double(pt.x),
                            y: Double(pt.y),
                            centerX: centerCoord,
                            centerY: centerCoord
                        )
                        if let prev = lastAngleDeg {
                            let deltaDeg = AudioRotaryKnobMath.unwrapAngleDeltaDegrees(from: prev, to: curAngle)
                            let prevVol = Int(exactVolume.rounded())
                            exactVolume = AudioRotaryKnobMath.applyAngularDelta(
                                currentExactVolume: exactVolume,
                                deltaDegrees: deltaDeg
                            )
                            let nextRounded = Int(exactVolume.rounded())
                            let outcome = UIP4AudioSettings.AudioRouteCommandIdentity.rotateDial(
                                current: prevVol,
                                delta: nextRounded - prevVol
                            )
                            lastAngleDeg = curAngle
                            onPreviewVolume(outcome.volume)
                        } else {
                            lastAngleDeg = curAngle
                        }
                    }
                }
                .onEnded { _ in
                    if ignoreCurrentGestureUntilEnded {
                        ignoreCurrentGestureUntilEnded = false
                        return
                    }
                    guard !isDisabled else {
                        cancelRotationSilently(markIgnoreUntilEnded: false)
                        return
                    }
                    guard dragStartPoint != nil else {
                        return
                    }
                    let didRotate = isRotating
                    let finalVol = max(0, min(100, Int(exactVolume.rounded())))
                    isRotating = false
                    dragStartPoint = nil
                    lastAngleDeg = nil
                    if didRotate {
                        dragLockedPalette = nil
                        adapter.themeRuntime.endInteraction()
                        // Rotating NEVER emits mute toggle
                        onCommitVolume(finalVol)
                    } else {
                        onTapToggleMute()
                    }
                }
        )
        .focusable(!isDisabled)
        .focused($isFocused)
        .uiThemeFocusRing(isFocused: isFocused && !isDisabled, cornerRadius: diameter / 2, isCapsule: true)
        .onMoveCommand { direction in
            guard !isDisabled else { return }
            switch direction {
            case .left, .down:
                performKeyboardStep(-1)
            case .right, .up:
                performKeyboardStep(1)
            @unknown default:
                break
            }
        }
        .uiP4AudioKeyboardMuteTrigger(isDisabled: isDisabled, onToggleMute: onTapToggleMute)
        .onChange(of: isDisabled) { disabled in
            if disabled {
                cancelRotationSilently(markIgnoreUntilEnded: true)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { _ in
            cancelRotationSilently(markIgnoreUntilEnded: true)
        }
        .onDisappear {
            cancelRotationSilently(markIgnoreUntilEnded: false)
        }
        .help("\(UIP4AudioSettings.AudioVolumeKind.outputDeviceVolume.label) · \(outputLabel)（旋转或方向键调音，单击中心或按空格静音，禁用滚轮）")
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(UIP4AudioSettings.AudioVolumeKind.outputDeviceVolume.label)，\(outputLabel)")
        .accessibilityValue(muted ? "已静音，\(clampedVol)%" : "\(clampedVol)%")
        .accessibilityHint("绕圆心旋转或方向键调节音量，轻点中心或按空格切换静音")
        .accessibilityAddTraits(.isButton)
        .accessibilityAdjustableAction { direction in
            guard !isDisabled else { return }
            switch direction {
            case .increment:
                performKeyboardStep(1)
            case .decrement:
                performKeyboardStep(-1)
            @unknown default:
                break
            }
        }
        .accessibilityAction {
            guard !isDisabled else { return }
            onTapToggleMute()
        }
        .accessibilityAction(named: Text(muted ? "取消静音" : "静音")) {
            guard !isDisabled else { return }
            onTapToggleMute()
        }
    }

    private func cancelRotationSilently(markIgnoreUntilEnded: Bool = true) {
        let hadActiveGesture = isRotating || dragStartPoint != nil
        let wasRotating = isRotating
        if hadActiveGesture && markIgnoreUntilEnded {
            ignoreCurrentGestureUntilEnded = true
        } else if !markIgnoreUntilEnded {
            ignoreCurrentGestureUntilEnded = false
        }
        isRotating = false
        dragStartPoint = nil
        lastAngleDeg = nil
        if wasRotating {
            dragLockedPalette = nil
            adapter.themeRuntime.endInteraction()
        }
    }
}

// MARK: - Read-Only Effective Output Level Readout (Strictly Non-Writable)

struct UIP4AudioEffectiveLevelReadout: View {
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.uiTheme) private var theme

    private var routedOutputs: [AudioMixerOutputRow] {
        coordinator.outputs.filter { !$0.routedHostIds.isEmpty }
    }

    private var disambiguatedOutputs: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.outputDescriptors(outputs: coordinator.outputs, hosts: coordinator.hosts)
        )
    }

    var body: some View {
        let p = theme.palette
        let labels = disambiguatedOutputs

        UIBaseGroup(
            title: UIP4AudioSettings.AudioVolumeKind.effectiveOutputLevelReadOnly.label,
            subtitle: "按主机音源比例 × 输出设备音量实时换算，仅供观测，不触发写入命令",
            isEmpty: routedOutputs.isEmpty,
            emptyMessage: "当前没有已接线的音频输出。"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                ForEach(routedOutputs, id: \.globalId) { output in
                    let displayLabel = labels[output.globalId] ?? output.displayName
                    let routedSet = Set(output.routedHostIds)
                    let connectedHosts = coordinator.hosts.filter { routedSet.contains($0.hostId) }
                    let maxEff = connectedHosts.map {
                        coordinator.effectiveOutputVolume(outputGlobalId: output.globalId, hostId: $0.hostId)
                    }.max() ?? 0
                    let breakdown = connectedHosts.map { host -> String in
                        let eff = coordinator.effectiveOutputVolume(outputGlobalId: output.globalId, hostId: host.hostId)
                        let muted = host.muted || output.muted || output.isSuspendedByDisconnect
                        return "\(host.shortName) \(muted ? "静音" : "\(eff)%")"
                    }.joined(separator: " · ")

                    // Strictly flat Base-11 read-only progress indicator (zero interaction)
                    UIBaseProgressIndicator(
                        title: displayLabel,
                        phase: .determinate(Double(maxEff) / 100.0),
                        detail: breakdown
                    )
                    .allowsHitTesting(false)
                }
            }
        }
    }
}

// MARK: - Audio-07 · Microphone Input & Dispatch (A10 / A11 / G03)

struct UIP4AudioMicSection: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator
    @ObservedObject private var peerLink: PeerLinkController
    var compact: Bool = false

    @Environment(\.uiTheme) private var theme

    init(
        adapter: UITransitionAdapter,
        coordinator: AudioMixerCoordinator,
        compact: Bool = false
    ) {
        self.adapter = adapter
        self.coordinator = coordinator
        self._peerLink = ObservedObject(wrappedValue: adapter.state.peerLink)
        self.compact = compact
    }

    private var disambiguatedMics: [String: String] {
        UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(
            for: UIP4AudioViewHelpers.micDescriptors(mics: coordinator.mics, hosts: coordinator.hosts)
        )
    }

    private var activeMic: AudioEndpointDescriptor? {
        guard let activeId = coordinator.activeMicGlobalId, !activeId.isEmpty else {
            return nil
        }
        return coordinator.mics.first(where: { $0.globalId == activeId })
    }

    private var allReceiverHosts: [UIP4AudioSettings.AudioMicDispatchPolicy.MicReceiverHost] {
        var rows = coordinator.hosts.map { host in
            UIP4AudioSettings.AudioMicDispatchPolicy.MicReceiverHost(
                hostId: host.hostId,
                hostName: host.name,
                isOnline: true
            )
        }
        if let paired = peerLink.pairedPeer {
            let trimmedId = paired.peerHostId.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmedId.isEmpty && !rows.contains(where: { $0.hostId == trimmedId }) {
                let pairedName = paired.peerHostName.trimmingCharacters(in: .whitespacesAndNewlines)
                rows.append(
                    UIP4AudioSettings.AudioMicDispatchPolicy.MicReceiverHost(
                        hostId: trimmedId,
                        hostName: pairedName.isEmpty ? "已配对主机" : pairedName,
                        isOnline: false
                    )
                )
            }
        }
        return rows
    }

    private var captureSelectionState: UIP4AudioSettings.AudioMicDispatchPolicy.MicCaptureSelectionState {
        let selectedId = activeMic?.globalId
        let capturingId: String? = selectedId.flatMap { coordinator.isMicActivelyCapturing($0) ? $0 : nil }
        let authorizedIds = coordinator.authorizedMicReceiverHostIds
        return UIP4AudioSettings.AudioMicDispatchPolicy.MicCaptureSelectionState(
            selectedMicId: selectedId,
            activelyCapturingMicId: capturingId,
            authorizedReceiverHostIds: authorizedIds
        )
    }

    private var dispatchReconciliation: UIP4AudioSettings.AudioMicDispatchPolicy.MicDispatchReconciliation {
        UIP4AudioSettings.AudioMicDispatchPolicy.reconcileReceivers(
            authorized: captureSelectionState.authorizedReceiverHostIds,
            onlineHosts: allReceiverHosts
        )
    }

    private func hostDisplayName(for hostId: String) -> String {
        if let row = allReceiverHosts.first(where: { $0.hostId == hostId }) {
            return row.hostName
        }
        return "主机（\(hostId.prefix(8))）"
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio07)
        let micLabels = disambiguatedMics
        let captureState = captureSelectionState
        let reconciliation = dispatchReconciliation
        let selectedName = activeMic.map { micLabels[$0.globalId] ?? $0.displayName }
            ?? (coordinator.mics.isEmpty ? "未检测到麦克风" : "未选择麦克风")
        let sendingHosts = coordinator.hosts.filter { reconciliation.activeSendingHostIds.contains($0.hostId) }
        let hasOfflineTargets = !reconciliation.offlineSuspendedHostIds.isEmpty
        let sendingSummary: String = {
            if sendingHosts.isEmpty {
                return hasOfflineTargets ? "部分目标离线（已暂停发送）" : "未向任何主机发送"
            }
            let base = "发送目标：\(sendingHosts.map(\.shortName).joined(separator: " + "))"
            return hasOfflineTargets ? "\(base)（另有离线目标已暂停）" : base
        }()

        UIBaseGroup(
            title: "麦克风输入与分发",
            subtitle: captureState.isSelectedMicCapturing
                ? "实际采集中 · \(selectedName) · \(sendingSummary)"
                : (captureState.hasSelectionWithoutCapture
                    ? "已选「\(selectedName)」但当前未采集（静音、缺少虚拟麦克风或无在线接收端）"
                    : "选择输入麦克风并按稳定主机 ID 授权发送"),
            isCollapsible: true,
            isExpanded: Binding(
                get: { coordinator.micExpanded },
                set: { coordinator.micExpanded = $0 }
            )
        ) {
            // Independent Mute Button ONLY toggles mute (never expands/collapses)
            UIBaseActionButton(
                title: coordinator.micMuted ? "已静音" : "静音",
                systemImage: coordinator.micMuted ? "mic.slash.fill" : "mic.fill",
                variant: coordinator.micMuted ? .prominent : .standard,
                isDisabled: activeMic == nil,
                compact: true,
                accessibilityHintText: coordinator.micMuted ? "取消静音当前麦克风" : "静音当前麦克风"
            ) {
                coordinator.toggleActiveMicMute()
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // 1. Explicit Separation of Selected / Actively Capturing / Dispatch Targets
                HStack(spacing: p.spaceInline) {
                    micStatusPill(
                        label: "已选麦克风",
                        value: selectedName,
                        isPositive: activeMic != nil,
                        palette: p
                    )
                    micStatusPill(
                        label: "采集状态",
                        value: captureState.isSelectedMicCapturing ? "实际采集中" : "未采集",
                        isPositive: captureState.isSelectedMicCapturing,
                        palette: p
                    )
                }

                // 2. Microphone Gain Slider (AudioVolumeKind.microphoneGain, Zero Scroll Wheel)
                VStack(alignment: .leading, spacing: 5) {
                    HStack {
                        Text(UIP4AudioSettings.AudioVolumeKind.microphoneGain.label)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                        Spacer()
                        Text(coordinator.micMuted ? "已静音 (\(coordinator.micVolume)%)" : "\(coordinator.micVolume)%")
                            .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(coordinator.micMuted ? p.muted : p.ink)
                    }

                    UIP4AudioNoWheelSlider(
                        kind: .microphoneGain,
                        accessibilityTitle: selectedName,
                        value: coordinator.micVolume,
                        isMuted: coordinator.micMuted,
                        isDisabled: activeMic == nil,
                        adapter: adapter,
                        onBegin: {},
                        onPreview: { coordinator.previewActiveMicVolume($0) },
                        onCommit: { coordinator.commitActiveMicVolume($0) }
                    )
                }

                // 3. Single-Select Input Microphone List
                VStack(alignment: .leading, spacing: 6) {
                    Text("输入麦克风（单选）")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)

                    if coordinator.mics.isEmpty {
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "未检测到麦克风设备",
                            reason: "接入本机或外接麦克风后将自动列出。"
                        )
                    } else {
                        VStack(spacing: 6) {
                            ForEach(coordinator.mics, id: \.globalId) { mic in
                                let isSelected = (mic.globalId == activeMic?.globalId)
                                let isCapturing = coordinator.isMicActivelyCapturing(mic.globalId)
                                let label = micLabels[mic.globalId] ?? mic.displayName
                                let shape = RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)

                                Button {
                                    coordinator.selectActiveMic(globalId: mic.globalId)
                                } label: {
                                    HStack(spacing: 8) {
                                        Image(systemName: UIP4AudioViewHelpers.micIconName(for: mic.kind))
                                            .font(.system(size: 13, weight: .medium))
                                        Text(label)
                                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: isSelected ? .semibold : .medium))
                                            .lineLimit(1)
                                        Spacer(minLength: 4)
                                        if isCapturing {
                                            Text("采集中")
                                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold))
                                                .foregroundStyle(isSelected ? p.selected : p.positiveText)
                                                .padding(.horizontal, 6)
                                                .padding(.vertical, 2)
                                                .background {
                                                    Capsule().fill(isSelected ? p.onSelected : p.positiveWash)
                                                }
                                        } else if isSelected {
                                            Text("已选中")
                                                .font(p.captionFont)
                                        }
                                    }
                                    .foregroundStyle(isSelected ? p.onSelected : p.ink)
                                    .padding(.horizontal, 10)
                                    .padding(.vertical, 7)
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
                                .accessibilityLabel("\(label)，\(isCapturing ? "实际采集中" : (isSelected ? "已选中" : "未选中"))")
                                .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
                            }
                        }
                    }
                }

                // 4. Multi-Select Receiver Hosts Bound Strictly by Stable hostId (G03)
                if !coordinator.hosts.isEmpty || !reconciliation.offlineSuspendedHostIds.isEmpty {
                    VStack(alignment: .leading, spacing: 6) {
                        Text("发送目标主机（多选 · 按稳定主机 ID 绑定，离线自动暂停且不改派）")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)

                        UIBaseFlowLayout(spacing: 8, lineSpacing: 8) {
                            ForEach(coordinator.hosts, id: \.hostId) { host in
                                let authorized = host.receivesActiveMic
                                let os = UIP4AudioViewHelpers.hostOS(for: host)
                                let shape = Capsule()

                                Button {
                                    coordinator.toggleMicReceiver(hostId: host.hostId)
                                } label: {
                                    HStack(spacing: 6) {
                                        HostOSLogo(os: os, style: .micro, tint: authorized ? p.onSelected : p.ink)
                                        Text(host.name)
                                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12.5, weightOverride: authorized ? .semibold : .medium))
                                            .lineLimit(1)
                                        Image(systemName: authorized ? "checkmark" : "plus")
                                            .font(.system(size: 11, weight: .semibold))
                                    }
                                    .foregroundStyle(authorized ? p.onSelected : p.ink)
                                    .padding(.horizontal, 11)
                                    .padding(.vertical, 6)
                                    .background {
                                        shape.fill(authorized ? p.selected : p.tile)
                                    }
                                    .overlay {
                                        shape.strokeBorder(
                                            authorized ? p.selected : p.effectiveContourColor,
                                            lineWidth: p.effectiveContourWidth
                                        )
                                    }
                                    .contentShape(shape)
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel("发送麦克风至 \(host.name)")
                                .accessibilityValue(authorized ? "已授权发送" : "未授权")
                                .accessibilityAddTraits(authorized ? [.isButton, .isSelected] : .isButton)
                            }
                        }

                        if !reconciliation.offlineSuspendedHostIds.isEmpty {
                            let offlineNames = reconciliation.offlineSuspendedHostIds
                                .map { hostDisplayName(for: $0) }
                                .joined(separator: "、")
                            UIBaseInlineNotice(
                                kind: .offline,
                                title: "部分目标离线（已暂停发送，不自动改派）",
                                reason: "离线接收目标：\(offlineNames)。已保留按稳定主机 ID 绑定的发送授权，重连后自动恢复，不会改派给其他主机。"
                            )
                        }
                    }
                }
            }
        }
    }

    private func micStatusPill(
        label: String,
        value: String,
        isPositive: Bool,
        palette p: UIThemePaletteBridge
    ) -> some View {
        HStack(spacing: 5) {
            Circle()
                .fill(isPositive ? p.positive : p.muted)
                .frame(width: 6, height: 6)
            Text("\(label)：\(value)")
                .font(p.captionFont)
                .foregroundStyle(isPositive ? p.ink : p.secondary)
                .lineLimit(1)
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 4)
        .background {
            Capsule().fill(p.tile)
        }
        .overlay {
            Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }
}

// MARK: - Audio-08 · Audio Preferences & Diagnostics (A12 / A13 / A14)

struct UIP4AudioPreferencesCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var coordinator: AudioMixerCoordinator

    @Environment(\.uiTheme) private var theme
    @State private var virtualMicPresentation = UIP4AudioSettings.AudioPreferenceDiagnostics.VirtualMicDriverPresentation()
    @State private var isRescanningVirtualMic = false

    private var aecPresentation: UIP4AudioSettings.AudioPreferenceDiagnostics.AecStatusPresentation {
        let outputPath = UIP4AudioViewHelpers.outputPathKind(
            outputs: coordinator.outputs,
            activeAudioOutput: state.activeAudioOutput
        )
        return UIP4AudioSettings.AudioPreferenceDiagnostics.AecStatusPresentation(
            autoEnablePref: coordinator.autoSpeakerAec,
            isCurrentlyRunning: coordinator.aecCurrentlyActive,
            outputPath: outputPath
        )
    }

    private var volumeKeyPresentation: UIP4AudioSettings.AudioPreferenceDiagnostics.VolumeKeyTakeoverPresentation {
        UIP4AudioSettings.AudioPreferenceDiagnostics.VolumeKeyTakeoverPresentation.resolve(
            takeoverEnabledPref: state.captureVolumeKeys,
            accessibilityGranted: state.accessibilityGranted && state.volumeTapActive,
            targetDescription: coordinator.collapsedMasterTargetTitle
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .audio08)
        let aec = aecPresentation
        let volKey = volumeKeyPresentation

        UIBaseGroup(
            title: "音频偏好与硬件检测",
            subtitle: "自动回声消除（A12）、虚拟麦克风驱动检测（A13）与音量键接管（A14）"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // 1. A12: AEC (Preference Toggle vs Real-Time Running Badge)
                UIBaseSettingsRow(
                    title: "扬声器外放时自动开启回声消除（AEC）",
                    summary: aec.statusLabel,
                    systemImage: "waveform"
                ) {
                    HStack(spacing: 8) {
                        Text(aec.isCurrentlyRunning ? "正在生效" : "未运行")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                            .foregroundStyle(aec.isCurrentlyRunning ? p.positiveText : p.secondary)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background {
                                Capsule().fill(aec.isCurrentlyRunning ? p.positiveWash : p.surface)
                            }

                        UIBaseToggle(
                            value: coordinator.autoSpeakerAec,
                            label: "允许扬声器自动开启回声消除"
                        ) { next in
                            coordinator.autoSpeakerAec = next
                        }
                    }
                }

                // 2. A13: Virtual Microphone Driver (Get Driver NEVER marks ready; Recheck uses real readback)
                UIBaseSettingsRow(
                    title: "虚拟麦克风驱动",
                    summary: virtualMicStatusDetail,
                    systemImage: "mic.badge.plus"
                ) {
                    HStack(spacing: 6) {
                        if virtualMicPresentation.state != .ready {
                            UIBaseActionButton(
                                title: "获取驱动",
                                systemImage: "arrow.up.right.square",
                                variant: .outlined,
                                compact: true,
                                accessibilityHintText: "打开 BlackHole 虚拟麦克风驱动下载页面，安装后请点击重新检测"
                            ) {
                                virtualMicPresentation.markGetDriverClicked()
                                if let url = URL(string: "https://existential.audio/blackhole/") {
                                    NSWorkspace.shared.open(url)
                                }
                            }
                        }

                        UIBaseActionButton(
                            title: isRescanningVirtualMic ? "检测中…" : "重新检测",
                            systemImage: "arrow.clockwise",
                            variant: .standard,
                            isBusy: isRescanningVirtualMic,
                            isDisabled: isRescanningVirtualMic,
                            compact: true
                        ) {
                            triggerVirtualMicRecheck()
                        }
                    }
                }

                if virtualMicPresentation.didOpenDriverGuide && virtualMicPresentation.state != .ready {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "已打开驱动获取页面",
                        reason: "安装虚拟麦克风驱动完成后，请点击「重新检测」由系统回读真实就绪状态。"
                    )
                }

                // 3. A14: Volume Key Takeover (Explicit Option fallback hint + .permissions link)
                UIBaseSettingsRow(
                    title: "接管键盘音量键",
                    summary: "\(volKey.statusLabel) · \(volKey.optionFallbackHint)",
                    systemImage: "speaker.wave.2"
                ) {
                    UIBaseToggle(
                        value: state.captureVolumeKeys,
                        label: "接管键盘音量键"
                    ) { next in
                        state.captureVolumeKeys = next
                    }
                }

                if volKey.needsAccessibilityPermission || (state.captureVolumeKeys && !state.volumeTapActive) {
                    UIBaseInlineNotice(
                        kind: .restricted,
                        title: "需要辅助功能权限才能接管音量键",
                        reason: state.accessibilityGranted
                            ? "事件拦截尚未生效，请前往「系统权限」重新确认授权或点击重新检测。（\(volKey.optionFallbackHint)）"
                            : "请授予「辅助功能（设备控制和数据访问）」权限；未授权期间按键将保持由系统处理。（\(volKey.optionFallbackHint)）",
                        primaryActionTitle: "前往系统权限",
                        onPrimaryAction: {
                            _ = adapter.navigateToPermissionsFromSource(adapter.currentRoute)
                        },
                        secondaryActionTitle: "重新检测",
                        onSecondaryAction: {
                            state.refreshVolumeKeyCapture()
                        }
                    )
                }
            }
        }
        .onAppear {
            syncVirtualMicReadbackFromCoordinator()
        }
        .onChange(of: coordinator.virtualMicStatus) { _ in
            syncVirtualMicReadbackFromCoordinator()
        }
    }

    private var virtualMicStatusDetail: String {
        switch virtualMicPresentation.state {
        case .unchecked:
            return "\(virtualMicPresentation.statusLabel) · 点击「重新检测」读取本机虚拟环回驱动"
        case .missing:
            return "\(virtualMicPresentation.statusLabel) · 可安装 BlackHole 2ch 后点击「重新检测」"
        case .ready:
            let deviceName = coordinator.virtualMicStatus.deviceName
            return deviceName.isEmpty
                ? virtualMicPresentation.statusLabel
                : "\(virtualMicPresentation.statusLabel)（\(deviceName)）"
        }
    }

    private func syncVirtualMicReadbackFromCoordinator() {
        virtualMicPresentation.applyRecheckReadback(isInstalled: coordinator.virtualMicStatus.isAvailable)
    }

    private func triggerVirtualMicRecheck() {
        isRescanningVirtualMic = true
        coordinator.rescanVirtualMic()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.45) {
            isRescanningVirtualMic = false
            syncVirtualMicReadbackFromCoordinator()
        }
    }
}
