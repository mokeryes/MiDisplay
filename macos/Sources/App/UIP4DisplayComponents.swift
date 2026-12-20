import AppKit
import SwiftUI
import UniformTypeIdentifiers

// MARK: - Helper Formatters

private func uiP4ConcisePortLabel(_ rawName: String, isUsbC: Bool = false) -> String {
    let trimmed = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
    let upper = trimmed.uppercased()
    if isUsbC || upper.contains("TYPE-C") || upper.contains("USB-C") || upper == "USBC" {
        return "USB-C"
    }
    if upper.hasPrefix("DISPLAYPORT") {
        let suffix = trimmed.dropFirst("DisplayPort".count).trimmingCharacters(in: .whitespaces)
        return suffix.isEmpty ? "DP" : "DP \(suffix)"
    }
    return trimmed
}

private struct UIP4MonochromeSpinner: View {
    let tint: Color
    let reduceMotion: Bool
    @State private var rotating = false

    var body: some View {
        if reduceMotion {
            Circle()
                .fill(tint.opacity(0.75))
                .frame(width: 6, height: 6)
        } else {
            Circle()
                .trim(from: 0, to: 0.72)
                .stroke(tint, style: StrokeStyle(lineWidth: 1.6, lineCap: .round))
                .rotationEffect(.degrees(rotating ? 360 : 0))
                .onAppear {
                    withAnimation(.linear(duration: 0.75).repeatForever(autoreverses: false)) {
                        rotating = true
                    }
                }
        }
    }
}

// MARK: - Display-01 · Screen Selector (Stable Identity Selection)

struct UIP4DisplaySelectorList: View {
    let items: [UIP4DisplayLayout.DisplayIdentityItem]
    let selectedId: String?
    var compact: Bool = false
    let onSelect: (UIP4DisplayLayout.DisplayIdentityItem) -> Void

    @Environment(\.uiTheme) private var theme
    @Environment(\.quickPanelDensity) private var isQuickPanel

    var body: some View {
        let p = theme.palette
        if isQuickPanel && items.count > 1 {
            // Keep the full device name and transport available even in a narrow popup.
            LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 2), spacing: 6) {
                ForEach(items) { item in
                    compactDisplay(item, palette: p)
                }
            }
        } else {
            VStack(alignment: .leading, spacing: p.spaceInline) {
                ForEach(items) { item in
                    selectorRow(item: item, isSelected: item.id == selectedId, palette: p)
                }
            }
        }
    }

    private func compactDisplay(
        _ item: UIP4DisplayLayout.DisplayIdentityItem,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let selected = item.id == selectedId
        let transport = item.activeTransportLabel ?? item.subtitle
        let status = item.kind == .virtual ? "虚拟屏" : (!item.isOnline ? "离线" : (item.isSleeping ? "休眠" : "在线"))
        let detail = [item.isPrimary ? "主屏" : "", status, transport, item.latencyText ?? ""]
            .filter { !$0.isEmpty }.joined(separator: " · ")
        let shape = RoundedRectangle(cornerRadius: 12, style: .continuous)
        return Button {
            onSelect(item)
        } label: {
            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 5) {
                    Image(systemName: item.kind == .builtin ? "laptopcomputer" : "display")
                        .font(.system(size: 16, weight: .medium))
                    Text(item.displayName)
                        .lineLimit(1)
                        .truncationMode(.middle)
                    Spacer(minLength: 0)
                    if selected { Image(systemName: "checkmark") }
                }
                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                .foregroundStyle(selected ? p.onSelected : p.ink)
                Text(detail)
                    .font(p.captionFont)
                    .foregroundStyle(selected ? p.onSelected : p.secondary)
                    .lineLimit(1)
            }
            .padding(9)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(shape.fill(selected ? p.selected : p.tile))
            .overlay(shape.strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth))
            .contentShape(shape)
        }
        .buttonStyle(.plain)
        .help(item.displayName + " · " + detail)
        .accessibilityLabel(item.displayName + "，" + detail)
        .accessibilityAddTraits(selected ? [.isButton, .isSelected] : .isButton)
    }

    private func selectorRow(
        item: UIP4DisplayLayout.DisplayIdentityItem,
        isSelected: Bool,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let states: Set<UITheme.ControlState> = isSelected ? [.selected] : []
        let slots = p.slots(for: .display01, states: states)
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        let statusLabel: String = {
            if item.kind == .virtual { return item.activeTransportLabel ?? "虚拟屏" }
            if !item.isOnline { return "离线" }
            if item.isSleeping { return "休眠" }
            return "在线"
        }()

        let statusDotColor: Color = {
            if item.kind == .virtual { return p.secondary }
            if !item.isOnline { return p.error }
            if item.isSleeping { return p.warning }
            return p.positive
        }()

        let fillColor = isSelected
            ? (slots.fill?.swiftUIColor ?? p.selected)
            : (slots.fill?.swiftUIColor ?? p.tile)
        let textColor = isSelected
            ? (slots.text?.swiftUIColor ?? p.onSelected)
            : (slots.text?.swiftUIColor ?? p.ink)
        let detailColor = isSelected
            ? p.onSelected.opacity(0.82)
            : (slots.detail?.swiftUIColor ?? p.secondary)

        return Button {
            onSelect(item)
        } label: {
            HStack(spacing: p.spaceInline) {
                Circle()
                    .fill(statusDotColor)
                    .frame(width: 7, height: 7)
                    .accessibilityHidden(true)

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 6) {
                        Text(item.displayName)
                            .font(p.snapshot.common.typeBody.swiftUIFont(
                                sizeOverride: compact ? 13 : 13.5,
                                weightOverride: isSelected ? .semibold : .medium
                            ))
                            .foregroundStyle(textColor)
                            .lineLimit(1)
                            .truncationMode(.middle)

                        if item.isPrimary {
                            Text("主屏")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold))
                                .foregroundStyle(isSelected ? p.selected : p.onSelected)
                                .padding(.horizontal, 6)
                                .padding(.vertical, 1.5)
                                .background {
                                    Capsule().fill(isSelected ? p.onSelected : p.selected)
                                }
                                .fixedSize()
                        }

                        if item.kind == .offline {
                            Text(item.isOnline ? "无线在线" : "历史")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold))
                                .foregroundStyle(item.isOnline ? p.positiveText : detailColor)
                                .padding(.horizontal, 6)
                                .padding(.vertical, 1.5)
                                .background {
                                    Capsule().fill(item.isOnline ? p.positiveWash : p.surface)
                                }
                                .fixedSize()
                        }
                    }

                    let transport = item.activeTransportLabel ?? item.subtitle
                    let metaLine = item.latencyText.map { "\(statusLabel) · \(transport) · \($0)" }
                        ?? "\(statusLabel) · \(transport)"
                    Text(metaLine)
                        .font(p.captionFont)
                        .foregroundStyle(detailColor)
                        .lineLimit(1)
                }

                Spacer(minLength: p.spaceInline)

                if isSelected {
                    Image(systemName: "checkmark.circle.fill")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(p.onSelected)
                        .accessibilityHidden(true)
                }
            }
            .padding(.horizontal, p.spaceRow)
            .padding(.vertical, compact ? 7 : p.spaceInline)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .fill(fillColor)
            }
            .overlay {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .strokeBorder(
                        isSelected ? p.selected : p.effectiveContourColor,
                        lineWidth: p.effectiveContourWidth
                    )
            }
            .contentShape(RoundedRectangle(cornerRadius: innerRadius, style: .continuous))
        }
        .buttonStyle(.plain)
        .accessibilityLabel("\(item.displayName)，\(statusLabel)")
        .accessibilityValue(isSelected ? "已选中" : "未选中")
        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
    }
}

// MARK: - Display-02 · Brightness, Contrast (D04) & Monitor Volume (D05 Mutual Exclusion)

struct UIP4DisplayAdjustmentCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let screenId: String
    var hideVolumeControl: Bool = false

    @Environment(\.uiTheme) private var theme

    private var summaryScreen: UITransition.Screen? {
        adapter.summary.target(screenId)
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display02)

        if let smart = adapter.smartController(for: screenId) {
            UIP4SmartAdjustmentCard(
                adapter: adapter,
                controller: smart,
                screenId: screenId,
                summaryScreen: summaryScreen,
                hideVolumeControl: hideVolumeControl
            )
            .id("adj-smart-\(smart.id.uuidString)")
        } else if let ext = adapter.externalController(for: screenId) {
            UIP4ExternalAdjustmentCard(
                adapter: adapter,
                controller: ext,
                screenId: screenId,
                summaryScreen: summaryScreen,
                hideVolumeControl: hideVolumeControl
            )
            .id("adj-ext-\(ext.id.uuidString)")
        } else if let screen = summaryScreen, screenId.hasPrefix("builtin:") {
            UIP4BuiltinAdjustmentCard(
                adapter: adapter,
                screen: screen
            )
            .id("adj-builtin-\(screen.id)")
        } else {
            UIBaseGroup(
                title: "亮度与调节",
                subtitle: "当前显示器不支持亮度或音频调节"
            ) {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "只读扩展屏幕",
                    reason: "该屏幕为虚拟或随航扩展屏，请使用系统控制中心进行调节。"
                )
            }
        }
    }
}

private struct UIP4BuiltinAdjustmentCard: View {
    @ObservedObject var adapter: UITransitionAdapter
    let screen: UITransition.Screen

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let reading = adapter.brightnessFlow.reading(for: screen, isBuiltin: true)

        UIBaseGroup(
            title: "亮度调节",
            subtitle: "内置显示器"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseRangeSlider(
                    label: "\(screen.name)，亮度",
                    reading: reading,
                    range: 0...100,
                    step: 1,
                    unit: "%",
                    isDisabled: !screen.online,
                    scrollWheelEnabled: true,
                    showStepButtons: true,
                    onBegin: { _ in
                        _ = adapter.beginBrightnessDrag(targetId: screen.id)
                    },
                    onPreview: { val in
                        adapter.previewBrightness(val)
                    },
                    onCommit: { val, reason in
                        adapter.commitBrightness(val, reason: reason, fallbackTargetId: screen.id)
                    }
                )
                .id(screen.id)

                Text("原生 DisplayServices 控光；系统亮度键由 macOS 直接响应。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }
        }
    }
}

private struct UIP4SmartAdjustmentCard: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var controller: MonitorController
    let screenId: String
    let summaryScreen: UITransition.Screen?
    let hideVolumeControl: Bool

    @Environment(\.uiTheme) private var theme

    private var effectiveScreen: UITransition.Screen {
        if let summaryScreen {
            return summaryScreen
        }
        let raw = controller.hasKnownBacklight ? Int(controller.backlight.rounded()) : nil
        let normalized = UITransition.normalizeScreenBrightness(
            id: screenId,
            online: controller.online,
            sleeping: controller.isScreenOff,
            rawBrightness: raw,
            hasKnownReading: controller.hasKnownBacklight
        )
        return UITransition.Screen(
            id: screenId,
            name: controller.profile.displayName,
            online: controller.online,
            brightness: normalized,
            sleeping: controller.isScreenOff
        )
    }

    var body: some View {
        let p = theme.palette
        let screen = effectiveScreen
        let brightnessReading = adapter.brightnessFlow.reading(for: screen, isBuiltin: false)
        let volumeReading: UITheme.BaseRangeValue = controller.online
            ? .value(min(max(controller.volume, 0), max(controller.volumeMax, 1)))
            : .unknown

        UIBaseGroup(
            title: hideVolumeControl ? "背光调节" : "背光与音量",
            subtitle: "智能显示器"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                UIBaseRangeSlider(
                    label: "背光",
                    reading: brightnessReading,
                    range: 1...100,
                    step: 1,
                    unit: "%",
                    isDisabled: !controller.online || controller.isScreenOff,
                    scrollWheelEnabled: true,
                    showStepButtons: true,
                    onBegin: { _ in
                        _ = adapter.beginBrightnessDrag(targetId: screenId)
                    },
                    onPreview: { val in
                        adapter.previewBrightness(val)
                    },
                    onCommit: { val, reason in
                        adapter.commitBrightness(val, reason: reason, fallbackTargetId: screenId)
                    }
                )
                .id("smart-bl-\(controller.id.uuidString)")

                if !controller.online {
                    UIBaseInlineNotice(
                        kind: .offline,
                        title: "设备离线",
                        reason: "当前无法连通该智能显示器，请检查供电或无线连接后刷新。",
                        primaryActionTitle: "刷新状态",
                        onPrimaryAction: {
                            controller.refresh()
                            _ = adapter.send(.refresh)
                        }
                    )
                } else if controller.isScreenOff {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "屏幕处于休眠 / 熄屏状态",
                        reason: "休眠期间已阻止盲写背光，唤醒后可继续连续调节。",
                        primaryActionTitle: "唤醒至 10%",
                        onPrimaryAction: {
                            controller.setBacklight(10)
                            adapter.synchronize()
                        }
                    )
                }

                // D05: Monitor hardware volume is mutually exclusive with Audio Mixer card visibility (A01)
                if UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldShowDisplayHardwareVolume(
                    showAudioMixerInPanel: hideVolumeControl,
                    monitorSupportsAudio: true
                ) {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    HStack(alignment: .center, spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: controller.isMuted ? "已静音" : "静音",
                            systemImage: controller.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill",
                            variant: controller.isMuted ? .prominent : .standard,
                            isDisabled: !controller.online,
                            compact: true,
                            accessibilityHintText: controller.isMuted ? "取消显示器硬件静音" : "静音显示器硬件音量"
                        ) {
                            controller.toggleMute()
                        }

                        UIBaseRangeSlider(
                            label: UIP4AudioSettings.AudioVolumeKind.monitorHardwareDdc.label,
                            reading: volumeReading,
                            range: 0...max(controller.volumeMax, 1),
                            step: 1,
                            unit: "",
                            isDisabled: !controller.online,
                            scrollWheelEnabled: true,
                            showStepButtons: true,
                            onBegin: { _ in
                                adapter.themeRuntime.beginInteraction(token: "display.smart.volume")
                                controller.beginVolumeDrag()
                            },
                            onPreview: { val in
                                controller.previewVolume(Int(val.rounded()))
                            },
                            onCommit: { val, reason in
                                adapter.themeRuntime.endInteraction(token: "display.smart.volume")
                                if reason == .cancelled || reason == .captureLost {
                                    controller.cancelActiveDrags()
                                } else {
                                    controller.setVolume(Int(val.rounded()))
                                }
                            }
                        )
                        .id("smart-vol-\(controller.id.uuidString)")
                        .onDisappear {
                            adapter.themeRuntime.endInteraction(token: "display.smart.volume")
                        }
                    }
                }
            }
        }
    }
}

private struct UIP4ExternalAdjustmentCard: View {
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var controller: ExternalDisplayController
    let screenId: String
    let summaryScreen: UITransition.Screen?
    let hideVolumeControl: Bool

    @Environment(\.uiTheme) private var theme

    @Environment(\.quickPanelDensity) private var isQuickPanel

    private var shouldShowAlphaOverlayQuickToggle: Bool {
        controller.controlTier.isSoftwareDimming
            || controller.recommendsSoftwareOverlayFallback
            || !controller.alphaOverlayTriggerReasons.isEmpty
    }

    private var effectiveScreen: UITransition.Screen {
        if let summaryScreen { return summaryScreen }
        let hasKnown = controller.hasProbedOnce
        let raw = hasKnown ? Int(controller.brightness.rounded()) : nil
        let normalized = UITransition.normalizeScreenBrightness(
            id: screenId,
            online: controller.online,
            sleeping: controller.isScreenOff,
            rawBrightness: raw,
            hasKnownReading: hasKnown
        )
        return UITransition.Screen(
            id: screenId,
            name: controller.displayName,
            online: controller.online,
            brightness: normalized,
            sleeping: controller.isScreenOff
        )
    }

    var body: some View {
        let p = theme.palette
        let screen = effectiveScreen
        let brightnessReading = adapter.brightnessFlow.reading(for: screen, isBuiltin: false)

        // D04: Contrast is strictly scoped to this controller.id so previous display values never leak.
        let contrastState = UIP4DisplayLayout.DisplayAdjustmentState.ContrastState.make(
            ownerDisplayId: screenId,
            supported: controller.supportsContrast,
            value: controller.hasProbedOnce ? controller.contrast : nil
        )
        let contrastReading: UITheme.BaseRangeValue = {
            guard contrastState.supported else { return .unsupported }
            if let v = contrastState.value { return .value(v) }
            return .unknown
        }()

        // D05: Volume strictly respects mutual exclusion with Quick Panel audio mixer.
        let volumeState = UIP4DisplayLayout.DisplayAdjustmentState.MonitorVolumeState(
            supported: controller.backendKind == .ddc && controller.capabilities.supportsVolume,
            isAudioMixerVisible: hideVolumeControl,
            value: controller.volume,
            maxValue: 100,
            isMuted: controller.isMuted
        )

        UIBaseGroup(
            title: "亮度与画面",
            subtitle: isQuickPanel ? nil : "\(controller.shortBadgeText) · 外接显示器"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if let error = controller.lastError, !error.isEmpty {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "通道告警",
                        reason: error
                    )
                }

                UIBaseRangeSlider(
                    label: "亮度",
                    reading: brightnessReading,
                    range: 1...100,
                    step: 1,
                    unit: "%",
                    isDisabled: !controller.display.isActive || controller.isScreenOff,
                    scrollWheelEnabled: true,
                    showStepButtons: true,
                    onBegin: { _ in
                        _ = adapter.beginBrightnessDrag(targetId: screenId)
                    },
                    onPreview: { val in
                        adapter.previewBrightness(val)
                    },
                    onCommit: { val, reason in
                        adapter.commitBrightness(val, reason: reason, fallbackTargetId: screenId)
                    }
                )
                .id("ext-br-\(controller.id.uuidString)")

                if controller.isScreenOff {
                    UIBaseInlineNotice(
                        kind: .recoverable,
                        title: "屏幕已软熄屏",
                        reason: "唤醒至 10% 后可继续调节亮度。",
                        primaryActionTitle: "唤醒至 10%",
                        onPrimaryAction: {
                            controller.setBrightness(10)
                            adapter.synchronize()
                        }
                    )
                }

                if shouldShowAlphaOverlayQuickToggle {
                    let reasonsText = controller.alphaOverlayTriggerReasons
                        .map(\.summaryText)
                        .joined(separator: " · ")
                    UIBaseSettingsRow(
                        title: controller.isUsingAlphaOverlay ? "已启用软件遮罩调光" : "可切换软件遮罩调光",
                        summary: reasonsText.isEmpty ? "适合 HDR 或硬件调光无响应场景" : reasonsText,
                        systemImage: "circle.lefthalf.filled"
                    ) {
                        UIBaseActionButton(
                            title: controller.isUsingAlphaOverlay ? "退出遮罩" : "启用遮罩",
                            variant: controller.isUsingAlphaOverlay ? .prominent : .outlined,
                            compact: true
                        ) {
                            controller.setForceAlphaOverlay(!controller.isUsingAlphaOverlay)
                        }
                    }
                }

                if contrastState.supported {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    UIBaseRangeSlider(
                        label: "对比度",
                        reading: contrastReading,
                        range: contrastState.minValue...contrastState.maxValue,
                        step: 1,
                        unit: "%",
                        isDisabled: !controller.display.isActive,
                        scrollWheelEnabled: true,
                        showStepButtons: true,
                        onBegin: { _ in
                            adapter.themeRuntime.beginInteraction(token: "display.external.contrast")
                            controller.beginContrastDrag()
                        },
                        onPreview: { val in
                            controller.previewContrast(Int(val.rounded()))
                        },
                        onCommit: { val, reason in
                            adapter.themeRuntime.endInteraction(token: "display.external.contrast")
                            if reason == .cancelled || reason == .captureLost {
                                controller.cancelActiveDrags()
                            } else {
                                controller.setContrast(Int(val.rounded()))
                            }
                        }
                    )
                    .id("ext-ct-\(controller.id.uuidString)")
                    .onDisappear {
                        adapter.themeRuntime.endInteraction(token: "display.external.contrast")
                    }
                }

                if UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldShowDisplayHardwareVolume(
                    showAudioMixerInPanel: hideVolumeControl,
                    monitorSupportsAudio: volumeState.supported
                ) {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    HStack(alignment: .center, spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: controller.isMuted ? "已静音" : "静音",
                            systemImage: controller.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill",
                            variant: controller.isMuted ? .prominent : .standard,
                            isDisabled: !controller.display.isActive,
                            compact: true
                        ) {
                            controller.toggleMute()
                        }

                        UIBaseRangeSlider(
                            label: UIP4AudioSettings.AudioVolumeKind.monitorHardwareDdc.label,
                            reading: controller.hasProbedOnce ? .value(volumeState.value) : .unknown,
                            range: 0...volumeState.maxValue,
                            step: 1,
                            unit: "",
                            isDisabled: !controller.display.isActive,
                            scrollWheelEnabled: true,
                            showStepButtons: true,
                            onBegin: { _ in
                                adapter.themeRuntime.beginInteraction(token: "display.external.volume")
                                controller.beginVolumeDrag()
                            },
                            onPreview: { val in
                                controller.previewVolume(Int(val.rounded()))
                            },
                            onCommit: { val, reason in
                                adapter.themeRuntime.endInteraction(token: "display.external.volume")
                                if reason == .cancelled || reason == .captureLost {
                                    controller.cancelActiveDrags()
                                } else {
                                    controller.setVolume(Int(val.rounded()))
                                }
                            }
                        )
                        .id("ext-vol-\(controller.id.uuidString)")
                        .onDisappear {
                            adapter.themeRuntime.endInteraction(token: "display.external.volume")
                        }
                    }
                }
            }
        }
    }
}

// MARK: - Display-03 · Picture Mode & Local Dimming (D06 — Smart Displays ONLY)

struct UIP4PictureModeDimmingCard: View {
    @ObservedObject var controller: MonitorController
    var collapsible: Bool = true

    @Environment(\.uiTheme) private var theme
    @AppStorage("MonitorSwitch.expandPictureControls") private var isExpanded: Bool = false

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display03)
        let pictureState = UIP4DisplayLayout.DisplayAdjustmentState.PictureAndDimmingState.make(
            kind: .smart,
            isOnline: controller.online,
            isHdr: controller.isHdr,
            pictureMode: controller.pictureMode?.rawValue,
            localDimming: controller.localDimming.map { String($0.rawValue) }
        )
        let summaryText = controller.online && !controller.pictureControlsSummary.isEmpty
            ? controller.pictureControlsSummary
            : (controller.online ? "标准 / 精密控光" : "设备离线")

        UIBaseGroup(
            title: "画面与控光",
            subtitle: summaryText,
            isCollapsible: collapsible,
            isExpanded: collapsible ? $isExpanded : nil
        ) {
            if pictureState.isHdr {
                Text("HDR")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .bold))
                    .foregroundStyle(p.ink)
                    .padding(.horizontal, 7)
                    .padding(.vertical, 2)
                    .background { Capsule().fill(p.tile) }
                    .overlay { Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth) }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if !pictureState.canAdjust {
                    UIBaseInlineNotice(
                        kind: .offline,
                        title: "画面控制不可用",
                        reason: "智能显示器离线时无法下发画面模式与分区控光指令。"
                    )
                }

                VStack(alignment: .leading, spacing: p.spaceInline) {
                    HStack(spacing: 6) {
                        Text("画面模式")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                        if pictureState.isHdr {
                            Text("当前处于 HDR 信号（部分预设由显示器固件接管）")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                        }
                    }

                    let modeItems = PictureMode.allCases.map { mode in
                        UIBaseOptionItem(
                            id: mode,
                            title: mode.label,
                            isDisabled: !pictureState.canAdjust
                        )
                    }
                    UIBaseOptionGroup(
                        items: modeItems,
                        mode: .single(
                            selected: controller.pictureMode ?? .standard,
                            onSelect: { mode in
                                guard pictureState.canAdjust else { return }
                                controller.setPictureMode(mode)
                            }
                        ),
                        height: 30
                    )
                }

                VStack(alignment: .leading, spacing: p.spaceInline) {
                    Text("精密控光")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)

                    let dimmingItems = LocalDimmingLevel.allCases.map { level in
                        UIBaseOptionItem(
                            id: level,
                            title: level.label,
                            isDisabled: !pictureState.canAdjust
                        )
                    }
                    UIBaseOptionGroup(
                        items: dimmingItems,
                        mode: .single(
                            selected: controller.localDimming ?? .off,
                            onSelect: { level in
                                guard pictureState.canAdjust else { return }
                                controller.setLocalDimming(level)
                            }
                        ),
                        height: 30
                    )
                }

                if controller.online,
                   controller.activeTransport == .bluetooth,
                   let bleError = controller.bluetoothError,
                   !bleError.isEmpty {
                    let safeError = UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(
                        bleError,
                        token: controller.profile.bluetooth.token
                    )
                    Text(safeError)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }
}

// MARK: - Display-04 · Input Source Selector (D07, D08, D09)

struct UIP4SmartInputSourceCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var controller: MonitorController

    @Environment(\.uiTheme) private var theme

    private var hasAnyOnlineSwitchable: Bool {
        state.controllers.contains(where: \.online)
            || state.externalControllers.contains(where: { $0.display.isActive && $0.backendKind == .ddc && $0.capabilities.supportsInputSwitch })
    }

    private var canSyncMultiScreen: Bool {
        state.canSyncSwitchAllDisplays
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display04)
        let items = controller.availableSourceItems
        let canSwitch = controller.online || (canSyncMultiScreen && state.syncInputSwitchInPanel && hasAnyOnlineSwitchable)
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        UIBaseGroup(
            title: "信号源切换",
            subtitle: controller.online && controller.currentSource != nil
                ? "当前：\(controller.currentSourceName)"
                : (controller.online ? "选择目标信号源" : "设备离线")
        ) {
            if canSyncMultiScreen {
                HStack(spacing: 6) {
                    Text("多屏同步")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                    UIBaseToggle(
                        value: state.syncInputSwitchInPanel,
                        label: "多屏同步切源"
                    ) { enabled in
                        state.syncInputSwitchInPanel = enabled
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceInline) {
                let columns = items.count == 3 ? 3 : 2
                let rows = stride(from: 0, to: items.count, by: columns).map { idx in
                    Array(items[idx..<min(idx + columns, items.count)])
                }

                VStack(spacing: p.spaceInline) {
                    ForEach(Array(rows.enumerated()), id: \.offset) { _, row in
                        HStack(spacing: p.spaceInline) {
                            ForEach(row) { item in
                                smartSourceTile(
                                    item: item,
                                    isSelected: controller.online && controller.currentSource == item.id,
                                    isSwitching: controller.online && controller.switchingTargetSource == item.id,
                                    isEnabled: canSwitch,
                                    innerRadius: innerRadius,
                                    palette: p
                                )
                            }
                            if rows.count > 1 && row.count < columns {
                                ForEach(0..<(columns - row.count), id: \.self) { _ in
                                    Color.clear.frame(maxWidth: .infinity, maxHeight: 0)
                                }
                            }
                        }
                    }
                }

                if canSyncMultiScreen && state.syncInputSwitchInPanel {
                    Text("多屏同步已开启：点击任一接口将同时向所有在线且支持切源的显示器下发对应信号源。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private func smartSourceTile(
        item: SourceItem,
        isSelected: Bool,
        isSwitching: Bool,
        isEnabled: Bool,
        innerRadius: CGFloat,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let isUsbC = item.id == 30 || item.name.uppercased().contains("USB") || item.name.uppercased().contains("TYPE-C")
        let label = uiP4ConcisePortLabel(item.name, isUsbC: isUsbC)
        let hostOS = controller.portHosts[item.id]

        return Button {
            guard isEnabled else { return }
            if let source = InputSource.from(sourceId: item.id) {
                state.setInputFromPanel(source, for: controller)
            } else {
                controller.switchSource(item.id)
            }
        } label: {
            HStack(spacing: 6) {
                Image(systemName: isUsbC ? "cable.connector" : "display")
                    .font(.system(size: 12, weight: .medium))
                Text(label)
                    .font(p.snapshot.common.typeBody.swiftUIFont(
                        sizeOverride: 12.5,
                        weightOverride: isSelected ? .semibold : .medium
                    ))
                    .lineLimit(1)
                    .minimumScaleFactor(0.85)
                Spacer(minLength: 0)
                if let hostOS {
                    HostOSLogo(
                        os: hostOS,
                        style: .micro,
                        tint: isSelected ? p.onSelected : (isEnabled ? p.ink : p.muted)
                    )
                    .accessibilityHidden(true)
                }
                if isSwitching {
                    UIP4MonochromeSpinner(
                        tint: isSelected ? p.onSelected : p.ink,
                        reduceMotion: p.reduceMotion
                    )
                    .frame(width: 11, height: 11)
                } else if isSelected {
                    Image(systemName: "checkmark")
                        .font(.system(size: 11, weight: .bold))
                }
            }
            .foregroundStyle(isSelected ? p.onSelected : (isEnabled ? p.ink : p.muted))
            .padding(.horizontal, 10)
            .frame(maxWidth: .infinity)
            .frame(height: 36)
            .background {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .fill(isSelected ? p.selected : p.tile)
            }
            .overlay {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .strokeBorder(isSelected ? p.selected : p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
            }
            .contentShape(RoundedRectangle(cornerRadius: innerRadius, style: .continuous))
        }
        .buttonStyle(.plain)
        .disabled(!isEnabled)
        .opacity(isEnabled ? 1.0 : 0.48)
        .accessibilityLabel("信号源 \(item.name)")
        .accessibilityValue(isSwitching ? "切换中" : (isSelected ? "当前信号源" : ""))
    }
}

struct UIP4ExternalInputSourceCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var controller: ExternalDisplayController

    @Environment(\.uiTheme) private var theme

    private var peerMatch: PeerMatchedDdcMonitor? {
        state.peerLink.peerMatch(forDisplayKey: controller.displayKey)
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display04)
        let options = controller.inputOptions
        let anchoredSpec = controller.anchoredLocalInputCode.map { DdcInputPortSpec(value: $0) }
        let ddcPlan = UIP4DisplayLayout.InputSwitchPlan.GenericDdcInputState(
            anchoredPort: anchoredSpec,
            peerRelayAvailable: state.peerLink.isConnected && peerMatch != nil
        )
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        UIBaseGroup(
            title: "信号源切换（DDC）",
            subtitle: controller.anchoredInputLabel.map { "本机锚定口：\($0)" } ?? "通用外接显示器输入源"
        ) {
            if state.canSyncSwitchAllDisplays {
                HStack(spacing: 6) {
                    Text("多屏同步")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                    UIBaseToggle(
                        value: state.syncInputSwitchInPanel,
                        label: "多屏同步切源"
                    ) { enabled in
                        state.syncInputSwitchInPanel = enabled
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceInline) {
                if state.peerLink.isConnected, let match = peerMatch, let peerPort = match.peerAnchoredVcp60 {
                    UIBaseActionButton(
                        title: "一键切换至 \(match.peerHostName)（\(String(format: "0x%02X", peerPort))）",
                        systemImage: "arrow.left.arrow.right",
                        variant: .prominent,
                        compact: false
                    ) {
                        triggerSwitch(DdcInputPortSpec(value: peerPort))
                    }
                }

                let columns = options.count == 3 ? 3 : 2
                let rows = stride(from: 0, to: options.count, by: columns).map { idx in
                    Array(options[idx..<min(idx + columns, options.count)])
                }

                VStack(spacing: p.spaceInline) {
                    ForEach(Array(rows.enumerated()), id: \.offset) { _, row in
                        HStack(spacing: p.spaceInline) {
                            ForEach(row) { option in
                                let isSelected = controller.currentInputSpec == option.spec
                                    || (controller.currentInputSpec == nil
                                        && option.vcpOpcode == DdcVcpCode.inputSource
                                        && controller.currentInputCode == option.code)
                                let peerTag: String? = (state.peerLink.isConnected
                                    && option.vcpOpcode == DdcVcpCode.inputSource
                                    && peerMatch?.peerAnchoredVcp60 == option.code)
                                    ? peerMatch?.peerHostName
                                    : nil

                                Button {
                                    triggerSwitch(option.spec)
                                } label: {
                                    HStack(spacing: 5) {
                                        VStack(alignment: .leading, spacing: 1) {
                                            Text(uiP4ConcisePortLabel(option.label))
                                                .font(p.snapshot.common.typeBody.swiftUIFont(
                                                    sizeOverride: 12.5,
                                                    weightOverride: isSelected ? .semibold : .medium
                                                ))
                                                .lineLimit(1)
                                            if option.isAnchoredLocal {
                                                Text("本机锚定")
                                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10, weightOverride: .semibold))
                                                    .foregroundStyle(isSelected ? p.onSelected.opacity(0.85) : p.positiveText)
                                            } else if let peerTag {
                                                Text(peerTag)
                                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10, weightOverride: .medium))
                                                    .foregroundStyle(isSelected ? p.onSelected.opacity(0.85) : p.secondary)
                                                    .lineLimit(1)
                                            }
                                        }
                                        Spacer(minLength: 0)
                                        if isSelected {
                                            Image(systemName: "checkmark")
                                                .font(.system(size: 10.5, weight: .bold))
                                        }
                                    }
                                    .foregroundStyle(isSelected ? p.onSelected : p.ink)
                                    .padding(.horizontal, 10)
                                    .frame(maxWidth: .infinity)
                                    .frame(height: 38)
                                    .background {
                                        RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                                            .fill(isSelected ? p.selected : p.tile)
                                    }
                                    .overlay {
                                        RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                                            .strokeBorder(isSelected ? p.selected : p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                                    }
                                    .contentShape(RoundedRectangle(cornerRadius: innerRadius, style: .continuous))
                                }
                                .buttonStyle(.plain)
                            }
                            if rows.count > 1 && row.count < columns {
                                ForEach(0..<(columns - row.count), id: \.self) { _ in
                                    Color.clear.frame(maxWidth: .infinity, maxHeight: 0)
                                }
                            }
                        }
                    }
                }

                if ddcPlan.peerRelayAvailable, let match = peerMatch {
                    Text("已连接 \(match.peerHostName) · 支持双向 DDC 接力切回本机。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                } else {
                    Text("通用 DDC 切离本机为单向切换；若需双向切回，请配对并连接对端设备。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private func triggerSwitch(_ spec: DdcInputPortSpec) {
        if state.syncInputSwitchInPanel && state.canSyncSwitchAllDisplays {
            state.syncSwitchAllDisplays(initiatedBy: controller, to: spec)
        } else {
            state.switchExternalDisplayInput(controller, to: spec)
        }
    }
}

struct UIP4PeerPullBackCard: View {
    @ObservedObject var state: AppState

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        VStack(alignment: .leading, spacing: p.spaceInline) {
            if state.peerLink.isConnected && !state.peerLink.pullBackCandidates.isEmpty {
                UIBaseGroup(
                    title: "双机接力切回",
                    subtitle: state.peerLink.connectionStatusText
                ) {
                    VStack(spacing: p.spaceInline) {
                        ForEach(state.peerLink.pullBackCandidates) { match in
                            UIBaseSettingsRow(
                                title: match.local.displayName,
                                summary: "当前位于 \(match.peerHostName)",
                                systemImage: "arrow.uturn.left.circle"
                            ) {
                                UIBaseActionButton(
                                    title: "切回本机",
                                    variant: .prominent,
                                    compact: true
                                ) {
                                    state.pullBackDdcMonitorFromPeer(match)
                                }
                            }
                        }
                    }
                }
            }

            if let notice = state.peerLink.lastRelayNotice, !notice.isEmpty {
                UIBaseInlineNotice(
                    kind: state.peerLink.lastRelayNoticeIsError ? .recoverable : .empty,
                    title: state.peerLink.lastRelayNoticeIsError ? "接力切换提示" : "接力切换结果",
                    reason: notice
                )
            }
        }
    }
}

// MARK: - Display-05 · Display Power & Topology Rebuild (D10, D11, D12)

struct UIP4DisplayPowerTopologyCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var showPowerSection: Bool = true
    var showTopologySection: Bool = true

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display05)
        let activeCount = state.systemDisplays.filter(\.isActive).count
        let identityEntries = state.displayIdentityEntries
        let identityMapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: state.systemDisplays,
            monitors: identityEntries
        )

        UIBaseGroup(
            title: showPowerSection ? "屏幕开关与恢复" : "显示拓扑重建",
            subtitle: showPowerSection ? "\(activeCount) / \(state.systemDisplays.count) 台活跃" : "重新握手唤醒未就绪外接屏"
        ) {
            HStack(spacing: 6) {
                if showPowerSection && state.canSwapMonitorDisplayBindings {
                    UIBaseActionButton(
                        title: "互换映射",
                        systemImage: "arrow.left.arrow.right",
                        variant: .outlined,
                        compact: true,
                        accessibilityHintText: "互换两台智能显示器的屏幕绑定关系"
                    ) {
                        state.swapMonitorDisplayBindings()
                    }
                }
                if showPowerSection && state.hasDisabledSystemDisplay && state.displayPowerSupported {
                    UIBaseActionButton(
                        title: "全部恢复",
                        systemImage: "power",
                        variant: .prominent,
                        compact: true,
                        accessibilityHintText: "重新开启所有已软关闭的显示器"
                    ) {
                        state.enableAllSystemDisplays()
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if showPowerSection {
                    VStack(spacing: p.spaceInline) {
                        ForEach(state.systemDisplays) { display in
                            let isLastActive = display.isActive && !state.canDisableSystemDisplay(display.id)
                            let title = DisplayIdentityMapper.resolvedDisplayTitle(
                                for: display,
                                monitors: identityEntries,
                                mapping: identityMapping
                            )
                            let offReason = adapter.displayPowerOffReason(for: display)
                            let recoveryTitle = UIP4DisplayLayout.DisplayPowerRecoveryState.recoveryActionTitle(for: offReason)

                            UIBaseSettingsRow(
                                title: title,
                                summary: offReason == .none
                                    ? display.subtitle
                                    : "\(display.subtitle) · \(offReasonLabel(offReason))",
                                systemImage: display.isBuiltin ? "laptopcomputer" : "display"
                            ) {
                                HStack(spacing: 8) {
                                    if offReason != .none && !recoveryTitle.isEmpty {
                                        UIBaseActionButton(
                                            title: recoveryTitle,
                                            variant: .outlined,
                                            compact: true
                                        ) {
                                            adapter.recoverDisplay(display, reason: offReason)
                                        }
                                    }

                                    UIBaseToggle(
                                        value: display.isActive,
                                        label: "\(title) 屏幕开关",
                                        isDisabled: !state.displayPowerSupported || isLastActive
                                    ) { enabled in
                                        state.setSystemDisplayEnabled(display.id, enabled: enabled)
                                    }
                                }
                            }
                        }
                    }

                    if let error = state.displayPowerError, !error.isEmpty {
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "屏幕开关提示",
                            reason: error
                        )
                    }
                }

                if showTopologySection && state.showTopologyRebuildControl {
                    if showPowerSection {
                        Rectangle()
                            .fill(p.effectiveContourColor)
                            .frame(height: p.effectiveContourWidth)
                    }
                    topologyRebuildBlock(palette: p)
                }
            }
        }
    }

    private func offReasonLabel(_ reason: UIP4DisplayLayout.DisplayPowerRecoveryState.DisplayOffReason) -> String {
        switch reason {
        case .none: return ""
        case .softDisconnected: return "已软断开"
        case .zeroBrightness: return "亮度为 0 / 休眠"
        case .inputSwitched: return "信号源位于对端"
        }
    }

    private func topologyRebuildBlock(palette p: UIThemePaletteBridge) -> some View {
        let phase = state.topologyRebuildPhase
        let isBusy = state.isTopologyRebuildBusy
        let hasMissing = state.hasMissingExternalDisplay

        let progressPhase: UIBaseProgressIndicator.Phase? = {
            if state.isPreparingTopologyRebuild || phase.isRunning {
                return .indeterminate
            }
            if phase == .succeeded {
                return .completed
            }
            if case .failed = phase {
                return .failed
            }
            return nil
        }()

        return VStack(alignment: .leading, spacing: p.spaceInline) {
            HStack(alignment: .center, spacing: p.spaceInline) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("显示拓扑重建（macOS）")
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                        .foregroundStyle(p.ink)
                    Text(hasMissing ? "检测到外接显示器未就绪，可尝试重建显示握手" : "重新握手唤醒唤醒异常或未识别的外接显示器")
                        .font(p.captionFont)
                        .foregroundStyle(hasMissing ? p.warningText : p.secondary)
                }

                Spacer(minLength: 8)

                UIBaseActionButton(
                    title: isBusy ? "重建中…" : "重建拓扑",
                    systemImage: "arrow.triangle.2.circlepath",
                    variant: hasMissing ? .prominent : .outlined,
                    isBusy: isBusy,
                    isDisabled: isBusy,
                    compact: true,
                    accessibilityHintText: "重建 macOS 显示拓扑以重新唤醒外接屏"
                ) {
                    guard !state.isTopologyRebuildBusy else { return }
                    state.rebuildDisplayTopology()
                }
            }

            if let progressPhase {
                let detailText: String = {
                    if state.isPreparingTopologyRebuild { return "正在探测显示器连接…" }
                    if case .failed(let reason) = phase { return reason }
                    return phase.statusText
                }()
                UIBaseProgressIndicator(
                    title: "拓扑重建进度",
                    phase: progressPhase,
                    detail: detailText
                )
            }
        }
    }
}

// MARK: - Banners (Local Network D18, BLE Auth D21, External URL Confirmation D22)

struct UIP4SmartStatusBanners: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var controller: MonitorController
    var showOpenDetailAction: Bool = false
    var onDismissQuickPanel: (() -> Void)? = nil

    var body: some View {
        let smartId = UIP4DisplayLayout.DisplayIdentityItem.smartId(controller.id)
        let repairState = state.bleRepairStates[controller.id]
        let canRepair = state.canRepairBluetoothAuthViaAdb(for: controller)

        VStack(alignment: .leading, spacing: 8) {
            if !controller.online && controller.adbNeedsLocalNetwork {
                UIBaseInlineNotice(
                    kind: .restricted,
                    title: "本地网络权限被拦截",
                    reason: "无线 ADB 无法访问局域网（No route to host），请在系统设置允许后重启 ADB。",
                    primaryActionTitle: "重启 ADB",
                    onPrimaryAction: {
                        state.restartAdbServerAndRefresh()
                    },
                    secondaryActionTitle: "打开系统设置",
                    onSecondaryAction: {
                        state.openLocalNetworkSettings()
                    }
                )
            }

            if controller.profile.hasBluetooth && (controller.bluetoothStatus == .authFailed || repairState != nil) {
                bleAuthBanner(
                    smartId: smartId,
                    repairState: repairState,
                    canRepair: canRepair
                )
            }
        }
    }

    @ViewBuilder
    private func bleAuthBanner(
        smartId: String,
        repairState: AppState.BleRepairState?,
        canRepair: Bool
    ) -> some View {
        switch repairState {
        case .repairing(let step):
            UIBaseInlineNotice(
                kind: .loading,
                title: "正在通过 ADB 同步修复蓝牙配对",
                reason: UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(step, token: controller.profile.bluetooth.token)
            )
        case .succeeded(let deviceId):
            UIBaseInlineNotice(
                kind: .empty,
                title: "蓝牙配对已同步修复",
                reason: "设备 ID \(Config.formatDeviceId(deviceId)) 已同步，正在自动重连蓝牙。"
            )
        case .failed(let message):
            let redacted = UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(
                message,
                token: controller.profile.bluetooth.token
            )
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "蓝牙鉴权修复未完成",
                reason: redacted,
                primaryActionTitle: canRepair ? "重试 ADB 修复" : nil,
                onPrimaryAction: canRepair ? { state.repairBluetoothAuthViaAdb(for: controller) } : nil,
                secondaryActionTitle: showOpenDetailAction ? "打开配对设置" : nil,
                onSecondaryAction: showOpenDetailAction ? {
                    onDismissQuickPanel?()
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .display, object: smartId, anchor: "ble-pairing"),
                        fromQuickPanel: true
                    )
                } : nil
            )
        case .none:
            let bannerMsg = adapter.bleAuthTracker.banner(for: smartId)?.message
                ?? "蓝牙 Token 验证失败，可通过无线 ADB 重新写入并同步配对凭证。"
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "蓝牙鉴权失败",
                reason: bannerMsg,
                primaryActionTitle: canRepair ? "通过 ADB 同步修复" : (showOpenDetailAction ? "打开配对设置" : nil),
                onPrimaryAction: canRepair ? {
                    state.repairBluetoothAuthViaAdb(for: controller)
                } : (showOpenDetailAction ? {
                    onDismissQuickPanel?()
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .display, object: smartId, anchor: "ble-pairing"),
                        fromQuickPanel: true
                    )
                } : nil),
                secondaryActionTitle: (canRepair && showOpenDetailAction) ? "查看详情" : nil,
                onSecondaryAction: (canRepair && showOpenDetailAction) ? {
                    onDismissQuickPanel?()
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .display, object: smartId, anchor: "ble-pairing"),
                        fromQuickPanel: true
                    )
                } : nil
            )
        }
    }
}

/// D22: In-app Base-12 confirmation for external `midisplay://` / `monitorswitch://` provision URLs.
struct UIP4ExternalUrlConfirmationBanner: View {
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        VStack(alignment: .leading, spacing: p.spaceInline) {
            if let descriptor = adapter.externalUrlConfirm.pending, !adapter.externalUrlProvisionBusy {
                UIBaseGroup(
                    title: "外部链接配置请求（\(descriptor.scheme)://）",
                    subtitle: descriptor.isLegacyScheme ? "兼容旧版链接协议 · 需显式确认后方可执行部署" : "请确认该请求由您本人发起"
                ) {
                    VStack(alignment: .leading, spacing: p.spaceRow) {
                        UIBaseConfirmationTrigger(
                            title: "为「\(descriptor.targetName)」一键启用蓝牙",
                            riskDescription: "将通过无线 ADB（\(descriptor.adbAddress)）安装并配置蓝牙控制服务、写入配对凭证并添加该显示器。点按取消将不执行任何部署。",
                            targetLabel: "\(descriptor.targetName) (\(descriptor.adbAddress))",
                            actionTitle: "确认启用蓝牙",
                            isDestructive: false,
                            status: .ready,
                            alertTitle: "确认通过外部链接部署蓝牙服务？",
                            alertMessage: "目标地址：\(descriptor.adbAddress)\n目标名称：\(descriptor.targetName)\n如果这不是您发起的操作，请点击取消。",
                            onConfirm: {
                                adapter.confirmExternalUrlProvision(expected: descriptor.requestId)
                            },
                            onCancel: {
                                adapter.cancelExternalUrlProvision(expected: descriptor.requestId)
                            }
                        )

                        HStack {
                            Spacer()
                            UIBaseActionButton(
                                title: "取消本次请求",
                                variant: .outlined,
                                isDisabled: adapter.externalUrlProvisionBusy,
                                compact: true
                            ) {
                                adapter.cancelExternalUrlProvision(expected: descriptor.requestId)
                            }
                        }
                    }
                }
            }

            if adapter.externalUrlProvisionBusy {
                UIBaseProgressIndicator(
                    title: "正在执行外部链接蓝牙部署",
                    phase: .indeterminate,
                    detail: adapter.externalUrlProvisionMessage
                )
            } else if let msg = adapter.externalUrlProvisionMessage, !msg.isEmpty {
                UIBaseInlineNotice(
                    kind: adapter.externalUrlProvisionIsError ? .recoverable : .empty,
                    title: adapter.externalUrlProvisionIsError ? "外部链接部署失败" : "外部链接部署状态",
                    reason: msg,
                    onDismiss: {
                        adapter.dismissExternalUrlProvisionMessage()
                    }
                )
            }
        }
    }
}

// MARK: - Display-06 · Wireless IP Pill & Keyboard-Accessible Binding Target Menu (D13, D17)

struct UIP4IpBindingPill: View {
    enum PillTone {
        case connected
        case neutral
        case failed
    }

    let ip: String
    let tone: PillTone
    var onUnbind: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display06)
        let dotColor: Color = {
            switch tone {
            case .connected: return p.positive
            case .failed: return p.error
            case .neutral: return p.secondary
            }
        }()

        HStack(spacing: 6) {
            Circle()
                .fill(dotColor)
                .frame(width: 6, height: 6)
            Text(ip)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                .foregroundStyle(p.ink)
                .lineLimit(1)
            Spacer(minLength: 4)
            if let onUnbind {
                Button(action: onUnbind) {
                    Image(systemName: "xmark")
                        .font(.system(size: 9.5, weight: .semibold))
                        .foregroundStyle(p.secondary)
                        .frame(width: 18, height: 18)
                }
                .buttonStyle(.plain)
                .accessibilityLabel("解绑 \(ip)")
            }
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 5)
        .background {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .fill(p.surface)
        }
        .overlay {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }
}

struct UIP4KeyboardBindingMenu: View {
    let profileId: String
    let currentTargetId: String?
    let targets: [UIP4DisplayLayout.BindingTargetDescriptor]
    let onApply: (UIP4DisplayLayout.BindingOperation) -> Void

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let options = UIP4DisplayLayout.BindingTransferValidator.keyboardOptions(
            forProfileId: profileId,
            currentTargetId: currentTargetId,
            targets: targets
        )
        Menu {
            ForEach(options) { option in
                if let op = option.operation, option.isEnabled {
                    Button(option.label) {
                        onApply(op)
                    }
                } else {
                    Button("\(option.label)（\(option.disabledReason ?? "不可用")）") {}
                        .disabled(true)
                }
            }
        } label: {
            HStack(spacing: 4) {
                Image(systemName: "arrow.left.arrow.right")
                    .font(.system(size: 10.5, weight: .semibold))
                Text("绑定 / 转移")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold))
            }
            .foregroundStyle(p.ink)
            .padding(.horizontal, 9)
            .padding(.vertical, 4)
            .background { Capsule().fill(p.surface) }
            .overlay { Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth) }
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .accessibilityLabel("键盘选择绑定或转移目标显示器")
    }
}

// MARK: - Display-07 · Wireless ADB Channel Card (D18 — Explicit Commit Draft Validator)

struct UIP4WirelessAdbCard: View {
    @ObservedObject var state: AppState
    let display: SystemDisplayInfo
    var controller: MonitorController?

    @Environment(\.uiTheme) private var theme
    @State private var adbEnabled: Bool = false
    @State private var validator = UIP4DisplayLayout.AdbDraftValidator()
    @State private var isConnecting: Bool = false
    @State private var statusMessage: String? = nil
    @State private var statusIsError: Bool = false
    @State private var needsLocalNetwork: Bool = false

    private var ipBinding: Binding<String> {
        Binding(
            get: { validator.ipDraft },
            set: { validator.updateDraft($0) }
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display07)
        let isOnline = controller?.adbHealth.online == true
        let latencyText = controller.map { $0.latencyText(for: .adb) } ?? ""

        UIBaseGroup(
            title: "无线 ADB 通道",
            subtitle: isOnline
                ? (latencyText.isEmpty ? "已连接" : "已连接 · \(latencyText)")
                : (adbEnabled ? "输入 IP 后点按「连接并保存」生效" : "已关闭")
        ) {
            UIBaseToggle(
                value: adbEnabled,
                label: "启用无线 ADB"
            ) { enabled in
                adbEnabled = enabled
                if !enabled {
                    statusMessage = nil
                    needsLocalNetwork = false
                    if let controller {
                        state.upsertMonitorProfile(id: controller.id) { profile in
                            profile.adb.enabled = false
                        }
                    }
                } else if let saved = validator.savedAddress {
                    state.upsertProfile(for: display) { profile in
                        profile.adb = AdbConfig(enabled: true, address: saved)
                    }
                }
            }
        } content: {
            if adbEnabled {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(alignment: .bottom, spacing: p.spaceInline) {
                        UIBaseTextField(
                            label: "无线 ADB 地址",
                            text: ipBinding,
                            placeholder: "192.168.3.160:5555",
                            helperText: "仅在点击「连接并保存」或「测试连接」时校验并写入配置。",
                            errorText: validator.validationError?.rawValue,
                            isDisabled: isConnecting,
                            onSubmit: {
                                commitAndConnect(action: .connect)
                            }
                        )

                        UIBaseActionButton(
                            title: isConnecting ? "连接中…" : "连接并保存",
                            systemImage: "wifi",
                            variant: isOnline ? .outlined : .prominent,
                            isBusy: isConnecting,
                            isDisabled: isConnecting,
                            compact: false
                        ) {
                            commitAndConnect(action: .connect)
                        }
                    }

                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "仅保存地址",
                            variant: .outlined,
                            isDisabled: isConnecting,
                            compact: true
                        ) {
                            commitOnlySave()
                        }

                        if validator.ipDraft != (validator.savedAddress ?? "") {
                            UIBaseActionButton(
                                title: "还原草稿",
                                variant: .standard,
                                isDisabled: isConnecting,
                                compact: true
                            ) {
                                validator.revertDraft()
                            }
                        }
                    }

                    if let statusMessage, !statusMessage.isEmpty {
                        UIBaseInlineNotice(
                            kind: statusIsError ? (needsLocalNetwork ? .restricted : .recoverable) : .empty,
                            title: statusIsError ? "无线 ADB 连接提示" : "无线 ADB 已就绪",
                            reason: statusMessage,
                            primaryActionTitle: needsLocalNetwork ? "重启 ADB 并重试" : nil,
                            onPrimaryAction: needsLocalNetwork ? {
                                restartAndReconnect()
                            } : nil,
                            secondaryActionTitle: needsLocalNetwork ? "打开本地网络设置" : nil,
                            onSecondaryAction: needsLocalNetwork ? {
                                state.openLocalNetworkSettings()
                            } : nil
                        )
                    }
                }
            } else {
                Text("启用后可通过局域网无线 ADB 控制智能显示器并执行蓝牙一键部署。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }
        }
        .onAppear { syncFromController() }
        .onChange(of: display.id) { _ in syncFromController() }
        .onChange(of: controller?.profile.adb.address ?? "") { _ in syncFromController() }
    }

    private func syncFromController() {
        let profile = controller?.profile
        adbEnabled = profile?.adb.enabled ?? false
        validator = UIP4DisplayLayout.AdbDraftValidator(savedAddress: profile?.adb.normalizedAddress)
        needsLocalNetwork = controller?.adbNeedsLocalNetwork ?? false
        if controller?.adbHealth.online == true {
            statusMessage = "无线 ADB 已连接。"
            statusIsError = false
        } else {
            statusMessage = nil
            statusIsError = false
        }
    }

    private func commitOnlySave() {
        switch validator.commit(.save) {
        case .failure(let error):
            statusMessage = error.rawValue
            statusIsError = true
        case .success(let normalized):
            state.upsertProfile(for: display) { profile in
                profile.adb = AdbConfig(enabled: true, address: normalized)
            }
            statusMessage = "已保存地址 \(normalized)。"
            statusIsError = false
        }
    }

    private func commitAndConnect(action: UIP4DisplayLayout.AdbDraftValidator.CommitAction) {
        switch validator.commit(action) {
        case .failure(let error):
            isConnecting = false
            statusMessage = error.rawValue
            statusIsError = true
            return
        case .success(let normalized):
            isConnecting = true
            statusMessage = nil
            statusIsError = false
            needsLocalNetwork = false

            let targetDisplay = display
            DispatchQueue.global(qos: .userInitiated).async {
                let probe = Adb.probeDetailed(address: normalized)
                Task { @MainActor in
                    isConnecting = false
                    if probe.online {
                        state.permissionManager.reportLocalNetworkGranted()
                        state.upsertProfile(for: targetDisplay) { profile in
                            profile.adb = AdbConfig(enabled: true, address: normalized)
                        }
                        statusMessage = "已连接至 \(normalized)。"
                        statusIsError = false
                        needsLocalNetwork = false
                    } else {
                        if probe.needsLocalNetworkPermission {
                            state.permissionManager.reportLocalNetworkBlocked()
                        }
                        needsLocalNetwork = probe.needsLocalNetworkPermission
                        statusIsError = true
                        statusMessage = probe.needsLocalNetworkPermission
                            ? "本地网络权限被拦截，请在系统设置允许后重启 ADB。"
                            : "无法连接到 \(normalized)，请确认显示器已开启无线调试。"
                    }
                }
            }
        }
    }

    private func restartAndReconnect() {
        isConnecting = true
        statusMessage = "正在重启 ADB 服务…"
        statusIsError = false
        state.restartAdbServerAndRefresh {
            isConnecting = false
            commitAndConnect(action: .connect)
        }
    }
}

// MARK: - Display-08 · Bluetooth Pairing Wizard (D19, D20, D21)

struct UIP4BluetoothPairingCard: View {
    @ObservedObject var state: AppState
    let display: SystemDisplayInfo
    var controller: MonitorController?

    @Environment(\.uiTheme) private var theme
    @State private var isDeploying: Bool = false
    @State private var deployStepText: String = ""
    @State private var showManualSetup: Bool = false
    @State private var deviceIdDraft: String = ""
    @State private var tokenDraft: String = ""
    @State private var selectedPeripheralUUID: UUID? = nil
    @State private var statusMessage: String? = nil
    @State private var statusIsError: Bool = false

    private var currentAdbAddress: String? {
        controller?.profile.adb.normalizedAddress
    }

    private var bleEnabled: Bool {
        controller?.profile.bluetooth.enabled == true
    }

    private var blePaired: Bool {
        controller?.profile.bluetooth.hasPairedCredentials == true
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display08)
        let deployCheck = UIP4DisplayLayout.BlePairingGuard.canStartAdbDeploy(
            adbDraftOrSaved: currentAdbAddress,
            isDeploying: isDeploying
        )
        let showAuthRepair = controller.map {
            $0.profile.hasBluetooth && ($0.bluetoothStatus == .authFailed || state.bleRepairStates[$0.id] != nil)
        } ?? false

        UIBaseGroup(
            title: "蓝牙低功耗通道（BLE）",
            subtitle: bleSubtitle
        ) {
            UIBaseToggle(
                value: bleEnabled,
                label: "启用蓝牙通道",
                isDisabled: isDeploying || !blePaired
            ) { enabled in
                guard let controller else { return }
                state.upsertMonitorProfile(id: controller.id) { profile in
                    profile.bluetooth.enabled = enabled
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if let controller, showAuthRepair {
                    bleRepairSection(for: controller)
                }

                // D19: One-click ADB Auto-Deploy
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    HStack(alignment: .center, spacing: p.spaceInline) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("一键 ADB 自动部署蓝牙服务")
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                            Text(deployCheck.canDeploy
                                 ? "使用当前无线 ADB（\(deployCheck.normalizedAdbAddress ?? "")）自动部署并配对"
                                 : (deployCheck.reason ?? "需先完成无线 ADB 配置"))
                                .font(p.captionFont)
                                .foregroundStyle(deployCheck.canDeploy ? p.secondary : p.warningText)
                        }
                        Spacer(minLength: 8)
                        UIBaseActionButton(
                            title: isDeploying ? "部署中…" : (blePaired ? "重新部署" : "一键部署"),
                            systemImage: "bolt.horizontal.circle",
                            variant: blePaired ? .outlined : .prominent,
                            isBusy: isDeploying,
                            isDisabled: !deployCheck.canDeploy,
                            compact: true
                        ) {
                            startOneClickDeploy(address: deployCheck.normalizedAdbAddress)
                        }
                    }

                    if isDeploying {
                        UIBaseProgressIndicator(
                            title: "蓝牙服务部署进度",
                            phase: .indeterminate,
                            detail: deployStepText.isEmpty ? "正在准备部署…" : deployStepText
                        )
                    }
                }

                Rectangle()
                    .fill(p.effectiveContourColor)
                    .frame(height: p.effectiveContourWidth)

                // D20: Manual BLE Scan & Secure Token Input (Base-07 isSecure: true)
                HStack {
                    Text("手动配对（扫描设备 ID 与敏感配对 Token）")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                    Spacer()
                    UIBaseActionButton(
                        title: showManualSetup ? "收起手动配对" : "手动配对",
                        variant: .outlined,
                        compact: true
                    ) {
                        showManualSetup.toggle()
                        if !showManualSetup {
                            state.stopBleDiscovery()
                        }
                    }
                }

                if showManualSetup {
                    VStack(alignment: .leading, spacing: p.spaceRow) {
                        HStack(alignment: .bottom, spacing: p.spaceInline) {
                            UIBaseTextField(
                                label: "设备短 ID（8 位十六进制）",
                                text: $deviceIdDraft,
                                placeholder: "如 651A-EBBB"
                            )

                            UIBaseActionButton(
                                title: state.isScanningBle ? "停止扫描" : "扫描蓝牙",
                                systemImage: state.isScanningBle ? "stop.circle" : "dot.radiowaves.left.and.right",
                                variant: .outlined,
                                compact: false
                            ) {
                                if state.isScanningBle {
                                    state.stopBleDiscovery()
                                } else {
                                    state.startBleDiscovery()
                                }
                            }
                        }

                        if state.isScanningBle || !state.discoveredBleMonitors.isEmpty {
                            VStack(alignment: .leading, spacing: 6) {
                                if state.discoveredBleMonitors.isEmpty {
                                    UIBaseProgressIndicator(
                                        title: "正在扫描附近智能显示器蓝牙广播",
                                        phase: .indeterminate
                                    )
                                } else {
                                    ForEach(state.discoveredBleMonitors) { item in
                                        let isPicked = (item.deviceId != nil && Config.normalizeDeviceId(deviceIdDraft) == item.deviceId)
                                            || (item.deviceId == nil && selectedPeripheralUUID == item.peripheralUUID)
                                        UIBaseSettingsRow(
                                            title: item.name,
                                            summary: item.displaySubtitle,
                                            systemImage: isPicked ? "checkmark.circle.fill" : "dot.radiowaves.left.and.right"
                                        ) {
                                            UIBaseActionButton(
                                                title: isPicked ? "已选择" : "选择",
                                                variant: isPicked ? .prominent : .outlined,
                                                compact: true
                                            ) {
                                                if let id = item.deviceId {
                                                    deviceIdDraft = Config.formatDeviceId(id)
                                                }
                                                selectedPeripheralUUID = item.peripheralUUID
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        // D20 HARD RULE: Token MUST use isSecure: true and NEVER echo in previews/errors!
                        HStack(alignment: .bottom, spacing: p.spaceInline) {
                            UIBaseTextField(
                                label: "配对 Token（敏感凭证）",
                                text: $tokenDraft,
                                placeholder: "输入配对 Token",
                                helperText: "敏感 Token 全程掩码输入，绝不在错误提示或日志中回显。",
                                isSecure: true,
                                onSubmit: {
                                    saveManualPairing()
                                }
                            )

                            UIBaseActionButton(
                                title: "保存配对",
                                variant: .prominent,
                                compact: false
                            ) {
                                saveManualPairing()
                            }
                        }
                    }
                }

                if let statusMessage, !statusMessage.isEmpty {
                    let safeMessage = UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(
                        statusMessage,
                        token: tokenDraft
                    )
                    UIBaseInlineNotice(
                        kind: statusIsError ? .recoverable : .empty,
                        title: statusIsError ? "蓝牙配置提示" : "蓝牙配置状态",
                        reason: safeMessage,
                        primaryActionTitle: (statusIsError && deployCheck.canDeploy) ? "重试一键部署" : nil,
                        onPrimaryAction: (statusIsError && deployCheck.canDeploy) ? {
                            startOneClickDeploy(address: deployCheck.normalizedAdbAddress)
                        } : nil
                    )
                }
            }
        }
        .onAppear { syncDraft() }
        .onChange(of: display.id) { _ in syncDraft() }
        .onDisappear { state.stopBleDiscovery() }
    }

    private var bleSubtitle: String {
        guard let controller else { return "需先配置无线 ADB 或手动配对" }
        if controller.bluetoothHealth.online {
            let ms = controller.latencyText(for: .bluetooth)
            return ms.isEmpty ? "蓝牙已连接" : "蓝牙已连接 · \(ms)"
        }
        if let devId = controller.profile.bluetooth.deviceId {
            return "已配对 · 设备 ID \(Config.formatDeviceId(devId))"
        }
        return blePaired ? "已保存配对凭证（当前未连接）" : "未配对"
    }

    private func syncDraft() {
        deviceIdDraft = controller?.profile.bluetooth.deviceId.map(Config.formatDeviceId) ?? ""
        selectedPeripheralUUID = controller?.profile.bluetooth.peripheralUUID
        tokenDraft = ""
        statusMessage = nil
        statusIsError = false
    }

    @ViewBuilder
    private func bleRepairSection(for controller: MonitorController) -> some View {
        let repairState = state.bleRepairStates[controller.id]
        let canRepair = state.canRepairBluetoothAuthViaAdb(for: controller)
        switch repairState {
        case .repairing(let step):
            UIBaseProgressIndicator(
                title: "正在通过 ADB 同步修复蓝牙配对",
                phase: .indeterminate,
                detail: UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(step, token: controller.profile.bluetooth.token)
            )
        case .succeeded(let deviceId):
            UIBaseInlineNotice(
                kind: .empty,
                title: "蓝牙配对已同步修复",
                reason: "设备 ID \(Config.formatDeviceId(deviceId)) 已同步，正在自动重连。"
            )
        case .failed(let msg):
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "同步修复失败",
                reason: UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(msg, token: controller.profile.bluetooth.token),
                primaryActionTitle: canRepair ? "重试 ADB 修复" : nil,
                onPrimaryAction: canRepair ? { state.repairBluetoothAuthViaAdb(for: controller) } : nil
            )
        case .none:
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "蓝牙 Token 验证失败",
                reason: canRepair
                    ? "可通过无线 ADB 将配对 Token 重新同步至显示器并自动恢复蓝牙连接。"
                    : "请先启用并连接无线 ADB，再执行同步修复或手动重新配对。",
                primaryActionTitle: canRepair ? "通过 ADB 同步修复" : nil,
                onPrimaryAction: canRepair ? { state.repairBluetoothAuthViaAdb(for: controller) } : nil
            )
        }
    }

    private func startOneClickDeploy(address: String?) {
        guard let address, !isDeploying else { return }
        isDeploying = true
        deployStepText = "正在连接无线 ADB \(address)…"
        statusMessage = nil
        statusIsError = false

        let existingToken = controller.flatMap {
            $0.profile.bluetooth.hasPairedCredentials ? $0.profile.bluetooth.token : nil
        }
        let targetDisplay = display

        state.provisionBluetooth(
            address: address,
            existingToken: existingToken,
            progress: { step in
                Task { @MainActor in
                    deployStepText = step
                }
            }
        ) { outcome in
            isDeploying = false
            switch outcome {
            case .success(let result):
                deviceIdDraft = Config.formatDeviceId(result.deviceId)
                tokenDraft = ""
                state.upsertProfile(for: targetDisplay) { profile in
                    profile.bluetooth = BluetoothConfig(
                        enabled: true,
                        token: result.token,
                        deviceId: result.deviceId,
                        peripheralUUID: nil
                    )
                    profile.adb = AdbConfig(enabled: true, address: address)
                }
                statusMessage = "蓝牙一键部署已完成（设备 ID \(Config.formatDeviceId(result.deviceId))）。"
                statusIsError = false
            case .failure(let failure):
                statusMessage = UIP4DisplayLayout.BlePairingGuard.redactSensitiveToken(
                    failure.message,
                    token: existingToken ?? ""
                )
                statusIsError = true
            }
        }
    }

    private func saveManualPairing() {
        let trimmedToken = tokenDraft.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmedToken.isEmpty,
              (try? BleProtocol.Command.auth(trimmedToken).encode()) != nil else {
            statusMessage = "请输入有效的配对 Token（不能为空且需符合协议格式）。"
            statusIsError = true
            return
        }

        let trimmedId = deviceIdDraft.trimmingCharacters(in: .whitespacesAndNewlines)
        var normalizedDeviceId: String? = nil
        if !trimmedId.isEmpty {
            guard let parsed = Config.normalizeDeviceId(trimmedId) else {
                statusMessage = "设备 ID 需为 8 位十六进制（例如 651A-EBBB）。"
                statusIsError = true
                return
            }
            normalizedDeviceId = parsed
        }

        state.stopBleDiscovery()
        state.upsertProfile(for: display) { profile in
            profile.bluetooth = BluetoothConfig(
                enabled: true,
                token: trimmedToken,
                deviceId: normalizedDeviceId,
                peripheralUUID: selectedPeripheralUUID
            )
        }
        tokenDraft = ""
        showManualSetup = false
        statusMessage = normalizedDeviceId.map {
            "手动蓝牙配对已保存（设备 ID \(Config.formatDeviceId($0))）。"
        } ?? "手动蓝牙配对已保存。"
        statusIsError = false
    }
}

// MARK: - Display-09 · External Capabilities & Dimming Mode (D23, D24)

struct UIP4ExternalCapabilitiesCard: View {
    @ObservedObject var controller: ExternalDisplayController

    @Environment(\.uiTheme) private var theme

    private var capabilitySnapshot: UIP4DisplayLayout.CapabilitySnapshot {
        let isDdc = controller.backendKind == .ddc
        let hasProbed = controller.hasProbedOnce
        func resolve(_ flag: Bool) -> UIP4DisplayLayout.CapabilitySupport {
            guard hasProbed else { return .unknown }
            return flag ? .supported : .unsupported
        }
        return UIP4DisplayLayout.CapabilitySnapshot(
            brightness: controller.controlTier == .builtinDisplayServices
                ? .supported
                : resolve(isDdc && controller.capabilities.supportsBrightness),
            contrast: resolve(controller.supportsContrast),
            volume: resolve(isDdc && controller.capabilities.supportsVolume),
            inputSwitch: resolve(isDdc && controller.capabilities.supportsInputSwitch),
            pictureAndLocalDimming: .unsupported,
            dimmingBackend: controller.isUsingAlphaOverlay
                ? .alphaOverlay
                : (controller.controlTier == .softwareGamma ? .softwareGamma : .hardware),
            alphaTriggerReasons: controller.alphaOverlayTriggerReasons,
            forceSoftwareGamma: controller.settings.forceSoftwareGamma,
            forceAlphaOverlay: controller.settings.forceAlphaOverlay
        )
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display09)
        let snap = capabilitySnapshot

        UIBaseGroup(
            title: "硬件能力与调光通道",
            subtitle: controller.controlTier.detailedLabel
        ) {
            UIBaseActionButton(
                title: controller.isProbing ? "探测中…" : "重新探测",
                systemImage: "arrow.clockwise",
                variant: .outlined,
                isBusy: controller.isProbing,
                isDisabled: controller.isProbing,
                compact: true,
                accessibilityHintText: "重新探测该显示器的 DDC/CI 硬件通道能力"
            ) {
                controller.startProbe(force: true)
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if controller.isProbing {
                    UIBaseProgressIndicator(
                        title: "正在重新探测 DDC/CI 能力（保留上次已知状态）",
                        phase: .indeterminate
                    )
                }

                // 3-state capability chips: .supported / .unsupported / .unknown (NEVER render .unknown as .supported!)
                UIBaseFlowLayout(spacing: p.spaceInline, lineSpacing: p.spaceInline) {
                    capabilityBadge(
                        title: controller.capabilities.isBlindWriteBrightness ? "硬件亮度（盲写）" : "硬件亮度",
                        support: snap.brightness,
                        palette: p
                    )
                    capabilityBadge(title: "硬件对比度", support: snap.contrast, palette: p)
                    capabilityBadge(title: "硬件音量", support: snap.volume, palette: p)
                    capabilityBadge(title: "信号源切换", support: snap.inputSwitch, palette: p)
                }

                Rectangle()
                    .fill(p.effectiveContourColor)
                    .frame(height: p.effectiveContourWidth)

                UIBaseSettingsRow(
                    title: "软件调光模式（Tier 3 Gamma LUT）",
                    summary: "硬件 DDC 背光无响应或转接线不透传 I2C 时的 SDR 调光方案（与快捷面板同步）",
                    systemImage: "sun.min"
                ) {
                    UIBaseToggle(
                        value: controller.settings.forceSoftwareGamma,
                        label: "强制软件 Gamma 调光"
                    ) { enabled in
                        controller.setForceSoftwareGamma(enabled)
                    }
                }

                UIBaseSettingsRow(
                    title: "强制软件遮罩模式（Tier 4 Alpha）",
                    summary: "HDR / EDR 或 Gamma 写入受限时启用点击穿透黑色遮罩平滑调暗（与快捷面板同步）",
                    systemImage: "square.stack.3d.down.right"
                ) {
                    UIBaseToggle(
                        value: controller.settings.forceAlphaOverlay,
                        label: "强制软件 Alpha 遮罩"
                    ) { enabled in
                        controller.setForceAlphaOverlay(enabled)
                    }
                }

                if controller.isUsingAlphaOverlay && !controller.alphaOverlayTriggerReasons.isEmpty {
                    let reasons = controller.alphaOverlayTriggerReasons
                        .map(\.summaryText)
                        .joined(separator: " · ")
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "当前已启用 Tier 4 软件遮罩",
                        reason: "触发原因：\(reasons)"
                    )
                }
            }
        }
    }

    private func capabilityBadge(
        title: String,
        support: UIP4DisplayLayout.CapabilitySupport,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let icon: String
        let stateLabel: String
        let fg: Color
        let bg: Color

        switch support {
        case .supported:
            icon = "checkmark.circle.fill"
            stateLabel = "支持"
            fg = p.positiveText
            bg = p.positiveWash
        case .unsupported:
            icon = "minus.circle"
            stateLabel = "不支持"
            fg = p.muted
            bg = p.tile
        case .unknown:
            icon = "questionmark.circle"
            stateLabel = "未知"
            fg = p.secondary
            bg = p.tile
        }

        return HStack(spacing: 5) {
            Image(systemName: icon)
                .font(.system(size: 11, weight: .semibold))
            Text("\(title)：\(stateLabel)")
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium))
        }
        .foregroundStyle(fg)
        .padding(.horizontal, 9)
        .padding(.vertical, 5)
        .background { Capsule().fill(bg) }
        .overlay { Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth) }
    }
}

// MARK: - Display-10 · Custom Input Ports & G01 Safe Port Learning Wizard (D25, D26)

struct UIP4CustomInputPortsCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var controller: ExternalDisplayController
    let screenId: String

    @Environment(\.uiTheme) private var theme
    @State private var newPortName: String = ""
    @State private var newPortCode: String = ""
    @State private var editorError: String? = nil
    @State private var trialError: String? = nil
    @State private var showWizard: Bool = false
    @State private var learningController = UIP4DisplayLayout.SafePortLearningController()
    @State private var pendingCandidateLabel: String = ""
    @State private var trialTimer: Timer? = nil

    private var isTrialProtected: Bool {
        learningController.isTrialLocked
    }

    private var activeExternalScreenIds: Set<String> {
        Set(state.externalControllers.filter(\.display.isActive).map {
            UIP4DisplayLayout.DisplayIdentityItem.externalId($0.displayKey)
        })
    }

    private var hasOtherActiveScreens: Bool {
        state.systemDisplays.filter(\.isActive).count >= 2
    }

    private var hasCustomChanges: Bool {
        !controller.settings.customInputPorts.isEmpty || !controller.settings.hiddenPresetCodes.isEmpty
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display10)
        let options = controller.inputOptions
        let rawCandidates = controller.inputLearningCandidates
        let anchoredSpec = controller.anchoredLocalInputCode.map { DdcInputPortSpec(value: $0) }
        let safeCandidateSpecs = Set(learningController.candidatePorts(from: rawCandidates.map(\.spec)))
        let candidates = rawCandidates.filter { safeCandidateSpecs.contains($0.spec) }

        UIBaseGroup(
            title: "自定义信号源与安全端口学习",
            subtitle: "支持标准 VCP 0x60、16-bit 端口码与专有二元组；本机锚定口受保护"
        ) {
            HStack(spacing: 6) {
                if !candidates.isEmpty {
                    UIBaseActionButton(
                        title: showWizard ? "收起学习向导" : "安全端口学习",
                        systemImage: "shield.lefthalf.filled",
                        variant: showWizard ? .prominent : .outlined,
                        compact: true
                    ) {
                        showWizard.toggle()
                        if !showWizard {
                            cancelActiveTrial()
                        }
                    }
                }
                if hasCustomChanges {
                    UIBaseActionButton(
                        title: "还原默认",
                        variant: .outlined,
                        isDisabled: isTrialProtected,
                        compact: true
                    ) {
                        guard !isTrialProtected else { return }
                        controller.resetInputPortsToDefault()
                        editorError = nil
                        rebuildLearningController()
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                // Active ports list with anchor protection badge
                VStack(spacing: p.spaceInline) {
                    ForEach(options) { option in
                        let isAnchored = option.isAnchoredLocal || (anchoredSpec == option.spec)
                        UIBaseSettingsRow(
                            title: option.label,
                            summary: isAnchored
                                ? "\(option.hexCodeString) · 本机锚定端口（受保护，不可删除或试切）"
                                : option.hexCodeString,
                            systemImage: isAnchored ? "lock.shield" : "cable.connector"
                        ) {
                            HStack(spacing: 6) {
                                if isAnchored {
                                    Text("本机当前")
                                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                                        .foregroundStyle(p.positiveText)
                                        .padding(.horizontal, 8)
                                        .padding(.vertical, 3)
                                        .background { Capsule().fill(p.positiveWash) }
                                } else {
                                    UIBaseActionButton(
                                        title: "移除",
                                        variant: .outlined,
                                        isDisabled: isTrialProtected,
                                        compact: true
                                    ) {
                                        guard !isTrialProtected else { return }
                                        controller.removeInputPort(spec: option.spec)
                                        rebuildLearningController()
                                    }
                                }
                            }
                        }
                    }
                }

                // G01 Safe Port Learning Wizard
                if showWizard {
                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    safeLearningWizardSection(candidates: candidates, palette: p)
                }

                Rectangle()
                    .fill(p.effectiveContourColor)
                    .frame(height: p.effectiveContourWidth)

                // Custom Port Editor (D25)
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    Text("新增或覆盖自定义端口")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)

                    HStack(alignment: .bottom, spacing: p.spaceInline) {
                        UIBaseTextField(
                            label: "端口名称",
                            text: $newPortName,
                            placeholder: "如 USB-C / 主机",
                            errorText: nil,
                            isDisabled: isTrialProtected
                        )

                        UIBaseTextField(
                            label: "端口码",
                            text: $newPortCode,
                            placeholder: "0x1B / 27 / 0xF4:0x0090",
                            isDisabled: isTrialProtected,
                            onSubmit: { addCustomPort() }
                        )

                        UIBaseActionButton(
                            title: "添加",
                            variant: .prominent,
                            isDisabled: isTrialProtected,
                            compact: false
                        ) {
                            addCustomPort()
                        }
                    }

                    if let editorError, !editorError.isEmpty {
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "端口参数校验未通过",
                            reason: editorError
                        )
                    }
                }
            }
        }
        .onAppear { rebuildLearningController() }
        .onChange(of: controller.id) { _ in
            cancelActiveTrial()
            rebuildLearningController()
        }
        .onChange(of: activeExternalScreenIds) { activeIds in
            let outcome = learningController.handleTopologyChange(activeScreenIds: activeIds)
            if case .aborted(.targetDisconnected) = outcome.state {
                stopTrialTimer()
            }
        }
        .onDisappear {
            cancelActiveTrial()
        }
    }

    @ViewBuilder
    private func safeLearningWizardSection(
        candidates: [DdcInputLearningCandidate],
        palette p: UIThemePaletteBridge
    ) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            Text("安全端口学习向导（单屏定时试切 · 忽略多屏同步开关 · 自动排除本机锚定口）")
                .font(p.captionFont)
                .foregroundStyle(p.secondary)

            // Active state machine feedback & G01 Base-12 confirmation
            switch learningController.state {
            case .idle:
                EmptyView()

            case .awaitingSingleScreenRiskConfirm(let requestId, _, let portSpec, let hasOther, _):
                UIBaseConfirmationTrigger(
                    title: "单屏安全试切确认：\(pendingCandidateLabel)（\(portSpec.displayCodeString)）",
                    riskDescription: hasOther
                        ? "本次试切仅绑定当前屏幕，自动忽略多屏同步开关。确认后将向该屏发送一次定时试切指令；点按取消将不发送任何硬件指令。"
                        : "当前仅有一块活跃屏幕，试切至无信号端口可能导致黑屏且需使用显示器机身按键切回。点按取消将不发送任何硬件指令。",
                    targetLabel: "\(controller.displayName) · \(portSpec.displayCodeString)",
                    actionTitle: "确认开始试切",
                    isDestructive: !hasOther,
                    status: .ready,
                    alertTitle: "确认向「\(controller.displayName)」发起单屏试切？",
                    alertMessage: "端口：\(pendingCandidateLabel)（\(portSpec.displayCodeString)）\n本试切严格忽略多屏同步设置，仅作用于当前屏幕。点按取消将不发送任何 DDC 硬件指令。",
                    onConfirm: {
                        // P1-3: Re-verify target display state and DDC backend before issuing hardware switch.
                        guard activeExternalScreenIds.contains(screenId),
                              controller.display.isActive,
                              controller.backendKind == .ddc else {
                            stopTrialTimer()
                            _ = learningController.cancelTrial()
                            trialError = "目标外接显示器当前不可用或已不支持 DDC/CI，已中止试切且未启动倒计时。若未切回，请使用显示器物理按键切回本机端口。"
                            return
                        }
                        let outcome = learningController.confirmStartTrial(requestId: requestId)
                        guard outcome.emitsHardwareCommand, let boundSpec = outcome.boundPortSpec else {
                            return
                        }
                        // G01: Strictly invoke single-screen switch, NEVER syncSwitchAllDisplays!
                        let switched = controller.switchInputSource(to: boundSpec)
                        guard switched else {
                            stopTrialTimer()
                            _ = learningController.cancelTrial()
                            trialError = "DDC 切源指令发送失败，已中止试切且未启动倒计时。若未切回，请使用显示器物理按键切回本机端口。"
                            return
                        }
                        trialError = nil
                        startTrialTimer()
                    },
                    onCancel: {
                        // G01: Cancel emits strictly 0 hardware commands!
                        trialError = nil
                        _ = learningController.cancelBeforeConfirm()
                    }
                )

            case .trialActive(let binding):
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    UIBaseProgressIndicator(
                        title: "单屏试切进行中：\(pendingCandidateLabel)（\(binding.portSpec.displayCodeString)）",
                        phase: .determinate(
                            Double(UIP4DisplayLayout.SafePortLearningController.defaultTrialDurationSeconds - binding.remainingSeconds)
                                / Double(UIP4DisplayLayout.SafePortLearningController.defaultTrialDurationSeconds)
                        ),
                        detail: "剩余 \(binding.remainingSeconds) 秒 · 如画面符合预期请点击「确认并保存」"
                    )

                    HStack(spacing: p.spaceInline) {
                        UIBaseActionButton(
                            title: "确认并保存",
                            systemImage: "checkmark.circle",
                            variant: .prominent,
                            compact: true
                        ) {
                            commitSaveLearnedPort(
                                requestId: binding.requestId,
                                screenId: binding.screenId,
                                portSpec: binding.portSpec
                            )
                        }
                        UIBaseActionButton(
                            title: "取消试切",
                            variant: .outlined,
                            compact: true
                        ) {
                            cancelActiveTrial()
                        }
                    }
                }

            case .awaitingExplicitSave(let requestId, let boundScreenId, let portSpec):
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "试切已就绪，等待显式保存",
                    reason: "端口 \(pendingCandidateLabel)（\(portSpec.displayCodeString)）尚未写入端口列表，请点击「确认并保存」完成保存。",
                    primaryActionTitle: "确认并保存",
                    onPrimaryAction: {
                        commitSaveLearnedPort(
                            requestId: requestId,
                            screenId: boundScreenId,
                            portSpec: portSpec
                        )
                    },
                    secondaryActionTitle: "放弃",
                    onSecondaryAction: {
                        cancelActiveTrial()
                    }
                )

            case .aborted(let reason):
                UIBaseInlineNotice(
                    kind: .recoverable,
                    title: "端口学习已中止",
                    reason: trialError ?? abortReasonText(reason),
                    onDismiss: {
                        trialError = nil
                        learningController.reset()
                    }
                )

            case .saved(_, let portSpec):
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "已保存自定义端口",
                    reason: "端口 \(pendingCandidateLabel)（\(portSpec.displayCodeString)）已加入该显示器端口列表。",
                    onDismiss: {
                        trialError = nil
                        learningController.reset()
                    }
                )
            }

            if candidates.isEmpty {
                Text("暂无可学习的候选端口（本机锚定口已自动排除）。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            } else {
                VStack(spacing: p.spaceInline) {
                    ForEach(candidates) { candidate in
                        UIBaseSettingsRow(
                            title: candidate.suggestedLabel,
                            summary: "\(candidate.hexCodeString) · \(candidateSourceLabel(candidate.source))",
                            systemImage: "antenna.radiowaves.left.and.right"
                        ) {
                            HStack(spacing: 6) {
                                UIBaseActionButton(
                                    title: "安全试切",
                                    variant: .outlined,
                                    isDisabled: isTrialProtected,
                                    compact: true
                                ) {
                                    guard !isTrialProtected else { return }
                                    stopTrialTimer()
                                    trialError = nil
                                    pendingCandidateLabel = candidate.suggestedLabel
                                    _ = learningController.requestTrialSwitch(
                                        screenId: screenId,
                                        portSpec: candidate.spec,
                                        hasOtherActiveScreens: hasOtherActiveScreens,
                                        syncInputSwitch: state.syncInputSwitchInPanel
                                    )
                                }

                                UIBaseActionButton(
                                    title: "直接保存",
                                    variant: .standard,
                                    isDisabled: isTrialProtected,
                                    compact: true
                                ) {
                                    guard !isTrialProtected else { return }
                                    controller.addOrUpdateCustomInputPort(
                                        spec: candidate.spec,
                                        label: candidate.suggestedLabel
                                    )
                                    rebuildLearningController()
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    private func rebuildLearningController() {
        let anchored = controller.anchoredLocalInputCode.map { DdcInputPortSpec(value: $0) }
        let entries = controller.inputOptions.map {
            UIP4DisplayLayout.SafePortLearningController.CustomPortEntry(
                name: $0.label,
                spec: $0.spec,
                isAnchored: $0.isAnchoredLocal || anchored == $0.spec
            )
        }
        if isTrialProtected {
            learningController.refreshCustomPorts(entries)
            return
        }
        learningController = UIP4DisplayLayout.SafePortLearningController(
            anchoredPort: anchored,
            customPorts: entries
        )
    }

    private func addCustomPort() {
        guard !isTrialProtected else { return }
        switch learningController.addCustomPort(name: newPortName, rawCode: newPortCode) {
        case .failure(let error):
            editorError = error.rawValue
        case .success(let entry):
            editorError = nil
            controller.addOrUpdateCustomInputPort(spec: entry.spec, label: entry.name)
            newPortName = ""
            newPortCode = ""
        }
    }

    private func commitSaveLearnedPort(requestId: UUID, screenId: String, portSpec: DdcInputPortSpec) {
        stopTrialTimer()
        let result = learningController.confirmAndSave(
            requestId: requestId,
            screenId: screenId,
            portSpec: portSpec,
            name: pendingCandidateLabel
        )
        if case .success = result {
            trialError = nil
            controller.addOrUpdateCustomInputPort(spec: portSpec, label: pendingCandidateLabel)
        }
    }

    private func startTrialTimer() {
        stopTrialTimer()
        let timer = Timer(timeInterval: 1.0, repeats: true) { _ in
            Task { @MainActor in
                let outcome = learningController.tick(elapsedSeconds: 1)
                if case .trialActive = outcome.state {
                    return
                }
                stopTrialTimer()
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        trialTimer = timer
    }

    private func stopTrialTimer() {
        trialTimer?.invalidate()
        trialTimer = nil
    }

    private func cancelActiveTrial() {
        stopTrialTimer()
        _ = learningController.cancelTrial()
    }

    private func candidateSourceLabel(_ source: DdcInputLearningCandidate.Source) -> String {
        switch source {
        case .capabilities: return "MCCS 探测"
        case .vendorPreset: return "品牌预设"
        case .standardMccs: return "标准预设"
        case .proprietaryPreset: return "专有协议"
        case .custom: return "自定义"
        }
    }

    private func abortReasonText(_ reason: UIP4DisplayLayout.SafePortLearningController.AbortReason) -> String {
        switch reason {
        case .cancelledBeforeConfirm:
            return "您已取消试切确认，未发送任何硬件切换指令。"
        case .cancelledDuringTrial:
            return "已取消本次端口学习，未写入任何自定义端口。若未切回，请使用显示器物理按键切回本机端口。"
        case .timedOut:
            return "试切计时已结束且未显式保存，已自动中止。若未切回，请使用显示器物理按键切回本机端口。"
        case .targetDisconnected:
            return "目标外接显示器在学习期间已断开连接，已立即中止且未转移至其他屏幕。"
        case .anchorProtected:
            return "本机锚定端口受保护，不允许试切或删除。"
        case .invalidRequest:
            return "请求参数无效或已过期，请重新发起。"
        }
    }
}

// MARK: - Display-11 · Sanitized Compatibility Report (D27 — Explicitly "兼容报告")

struct UIP4CompatReportCard: View {
    @ObservedObject var state: AppState

    @Environment(\.uiTheme) private var theme
    @State private var reportState = UIP4DisplayLayout.CompatReportState()

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .display11)

        UIBaseGroup(
            title: reportState.title,
            subtitle: "独立于诊断日志 · 自动脱敏剥离 IP、序列号、主机名与用户名"
        ) {
            UIBaseActionButton(
                title: reportState.status == .copied ? "已复制兼容报告" : "复制脱敏兼容报告",
                systemImage: reportState.status == .copied ? "checkmark" : "doc.on.clipboard",
                variant: reportState.status == .copied ? .prominent : .outlined,
                compact: true
            ) {
                guard reportState.beginGenerate() else { return }
                let text = state.copySanitizedCompatibilityReportToPasteboard()
                reportState.markCopied(reportText: text)
                DispatchQueue.main.asyncAfter(deadline: .now() + 3.5) {
                    if reportState.status == .copied {
                        reportState.reset()
                    }
                }
            }
        } content: {
            if case .copied = reportState.status {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "已复制脱敏兼容报告至剪贴板",
                    reason: "可直接粘贴用于显示器 DDC/调光适配反馈，不包含任何隐私或敏感 Token。"
                )
            } else {
                Text("生成当前外接显示器 EDID、DDC/CI VCP 能力与调光分级摘要，所有隐私标识均已脱敏。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }
        }
    }
}
