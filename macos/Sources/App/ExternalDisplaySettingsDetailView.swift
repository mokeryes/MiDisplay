import SwiftUI

/// 非智能物理外接屏（Tier 0 原生控光 / Tier 2 DDC/CI 硬件控制 / Tier 3 软件 Gamma / Tier 4 软件遮罩）专属设置详情页：
/// 严格遵循 DESIGN.md 单色 Liquid Glass 规范（墨黑 / 钛灰 / 唯一翡翠绿状态点 / 零系统蓝 / 零 Emoji）。
struct ExternalDisplaySettingsDetailView: View {
    @ObservedObject var controller: ExternalDisplayController
    var peerMatch: PeerMatchedDdcMonitor? = nil
    var peerConnected: Bool = false
    var manualDiagonalInches: Double? = nil
    var onUpdateManualDiagonalInches: ((Double?) -> Void)? = nil
    var onSwitchInput: ((UInt16) -> Void)? = nil
    var onSwitchInputSpec: ((DdcInputPortSpec) -> Void)? = nil
    var onPullBackViaPeer: ((PeerMatchedDdcMonitor) -> Void)? = nil
    var onCopyDiagnosticReport: (() -> Void)? = nil

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var nameDraft: String = ""
    @State private var diagonalInchesDraft: String = ""
    @State private var diagonalInputError: String?
    @State private var newPortLabel: String = ""
    @State private var newPortCodeText: String = ""
    @State private var portInputError: String?
    @State private var showPortLearningWizard = false
    @State private var pendingGuardrailSwitch: PendingPortSwitchConfirmation?
    @State private var copiedReportNotice = false

    private struct PendingPortSwitchConfirmation: Equatable {
        let spec: DdcInputPortSpec
        let label: String
        let offerSaveOnConfirm: Bool
    }

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        VStack(alignment: .leading, spacing: 14) {
            overviewAndBackendCard(p)
            physicalDiagonalCalibrationCard(p)
            keyboardAudioCard(p)
            if controller.backendKind == .ddc {
                inputSourceEditorCard(p)
            }
            compatibilityDiagnosticCard(p)
        }
        .onAppear {
            syncLocalDrafts()
        }
        .onChange(of: controller.id) { _ in
            syncLocalDrafts()
            newPortLabel = ""
            newPortCodeText = ""
            portInputError = nil
            showPortLearningWizard = false
            pendingGuardrailSwitch = nil
        }
        .onChange(of: manualDiagonalInches) { updated in
            diagonalInchesDraft = Self.formatInches(updated)
        }
        .confirmationDialog(
            pendingGuardrailSwitch.map { "确认试切端口「\($0.label)（\($0.spec.displayCodeString)）」？" } ?? "",
            isPresented: Binding(
                get: { pendingGuardrailSwitch != nil },
                set: { if !$0 { pendingGuardrailSwitch = nil } }
            ),
            titleVisibility: .visible
        ) {
            if let pending = pendingGuardrailSwitch {
                Button("确认切换") {
                    executeSwitch(spec: pending.spec)
                    pendingGuardrailSwitch = nil
                }
                if pending.offerSaveOnConfirm {
                    Button("切换并保存到列表") {
                        controller.addOrUpdateCustomInputPort(spec: pending.spec, label: pending.label)
                        executeSwitch(spec: pending.spec)
                        pendingGuardrailSwitch = nil
                    }
                }
                Button("取消", role: .cancel) {
                    pendingGuardrailSwitch = nil
                }
            }
        } message: {
            Text("单机环境下切换至未验证端口可能导致当前屏幕黑屏且无法盲切回本机。请确认显示器机身按键可手动切回，或已连接多机协同对端后再执行。")
        }
    }

    private func syncLocalDrafts() {
        nameDraft = controller.settings.customName
        diagonalInchesDraft = Self.formatInches(manualDiagonalInches)
        diagonalInputError = nil
    }

    private static func formatInches(_ value: Double?) -> String {
        guard let value, value.isFinite, value > 0 else { return "" }
        if abs(value.rounded() - value) < 0.05 {
            return String(format: "%.0f", value.rounded())
        }
        return String(format: "%.1f", value)
    }

    private func executeSwitch(spec: DdcInputPortSpec) {
        if let onSwitchInputSpec {
            onSwitchInputSpec(spec)
        } else if spec.isStandardInputVcp, let onSwitchInput {
            onSwitchInput(spec.value)
        } else {
            controller.switchInputSource(to: spec)
        }
    }

    private func requestSafeSwitch(
        spec: DdcInputPortSpec,
        label: String,
        isAnchoredLocal: Bool,
        isKnownPeerPort: Bool,
        offerSaveOnConfirm: Bool
    ) {
        let shouldConfirm = !peerConnected && !isAnchoredLocal && !isKnownPeerPort
        if shouldConfirm {
            pendingGuardrailSwitch = PendingPortSwitchConfirmation(
                spec: spec,
                label: label,
                offerSaveOnConfirm: offerSaveOnConfirm
            )
        } else {
            executeSwitch(spec: spec)
        }
    }

    // MARK: - 1. 屏幕概况与后端模式（Tier 0 / Tier 2 DDC / Tier 3 软件 Gamma / Tier 4 软件遮罩）

    private func overviewAndBackendCard(_ p: DS.Palette) -> some View {
        let isDdc = controller.backendKind == .ddc
        let isNativeOrDdc = controller.controlTier == .hardwareDdc || controller.controlTier == .builtinDisplayServices
        return AirCard {
            VStack(alignment: .leading, spacing: 14) {
                HStack(alignment: .center, spacing: 12) {
                    ZStack {
                        RoundedRectangle(cornerRadius: 12, style: .continuous)
                            .fill(p.tile)
                        MonitorOrientationIcon(
                            isBuiltin: false,
                            isPortrait: controller.display.isPortrait,
                            rotationDegrees: controller.display.rotationDegrees,
                            isActive: controller.display.isActive,
                            size: 20
                        )
                        .foregroundStyle(p.ink)
                    }
                    .frame(width: 42, height: 42)

                    VStack(alignment: .leading, spacing: 3) {
                        HStack(spacing: 8) {
                            Text(controller.displayName)
                                .font(.system(size: 16, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)
                            backendModeBadge(p, isHardwareActive: isNativeOrDdc)
                        }
                        Text(controller.display.subtitle)
                            .font(.system(size: 12).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }

                    Spacer(minLength: 8)

                    Button {
                        controller.startProbe(force: true)
                    } label: {
                        HStack(spacing: 5) {
                            if controller.isProbing {
                                ProgressView()
                                    .controlSize(.small)
                                    .scaleEffect(0.75)
                            } else {
                                Image(systemName: "arrow.clockwise")
                                    .font(.system(size: 11.5, weight: .semibold))
                            }
                            Text(controller.isProbing ? "探测中…" : "重新探测")
                        }
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                    .disabled(controller.isProbing)
                    .help("重新探测该显示器的 DDC/CI 硬件通道与能力")
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)

                // 自定义名称
                HStack(spacing: 12) {
                    Text("显示名称")
                        .font(.system(size: 13.5, weight: .medium))
                        .foregroundStyle(p.ink)
                        .frame(width: 72, alignment: .leading)

                    TextField(controller.display.name, text: $nameDraft)
                        .textFieldStyle(.plain)
                        .font(.system(size: 13))
                        .foregroundStyle(p.ink)
                        .padding(.horizontal, 10)
                        .padding(.vertical, 6)
                        .background(p.tile, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                        .overlay {
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.75)
                        }
                        .onSubmit {
                            controller.setCustomName(nameDraft)
                        }
                        .onChange(of: nameDraft) { updated in
                            controller.setCustomName(updated)
                        }
                }

                // 硬件能力摘要胶囊（亮度 / 对比度 0x12 / 音量 / 信号源切换）
                HStack(spacing: 6) {
                    capabilityChip(
                        p,
                        title: controller.controlTier == .builtinDisplayServices
                            ? "原生亮度"
                            : (controller.capabilities.isBlindWriteBrightness ? "亮度（盲写）" : "硬件亮度"),
                        active: controller.controlTier == .builtinDisplayServices
                            || (isDdc && controller.capabilities.supportsBrightness)
                    )
                    capabilityChip(
                        p,
                        title: "对比度",
                        active: controller.supportsContrast
                    )
                    capabilityChip(
                        p,
                        title: "硬件音量",
                        active: isDdc && controller.capabilities.supportsVolume
                    )
                    capabilityChip(
                        p,
                        title: "信号源切换",
                        active: isDdc && controller.capabilities.supportsInputSwitch
                    )
                    Spacer(minLength: 0)
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)

                // Tier 3：手动回退软件 Gamma 调光开关
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "sun.min")
                    VStack(alignment: .leading, spacing: 2) {
                        Text("软件调光模式（Gamma LUT）")
                            .font(.system(size: 13.5, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text("适用于硬件 DDC 背光无响应或转接线不透传 I2C 的 SDR 场景")
                            .font(.system(size: 11.5))
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }
                    Spacer(minLength: 10)
                    InkToggle(
                        isOn: Binding(
                            get: { controller.settings.forceSoftwareGamma },
                            set: { controller.setForceSoftwareGamma($0) }
                        )
                    )
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)
                    .padding(.leading, 44)

                // Tier 4：强制点击穿透黑色 Alpha 遮罩开关
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "square.stack.3d.down.right")
                    VStack(alignment: .leading, spacing: 2) {
                        Text("强制软件遮罩模式（Tier 4 Alpha）")
                            .font(.system(size: 13.5, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text("HDR / EDR 或 Gamma 写入失败时采用点击穿透黑色遮罩平滑调暗")
                            .font(.system(size: 11.5))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Spacer(minLength: 10)
                    InkToggle(
                        isOn: Binding(
                            get: { controller.settings.forceAlphaOverlay },
                            set: { controller.setForceAlphaOverlay($0) }
                        )
                    )
                }

                if controller.isUsingAlphaOverlay && !controller.alphaOverlayTriggerReasons.isEmpty {
                    let reasonsText = controller.alphaOverlayTriggerReasons
                        .map(\.summaryText)
                        .joined(separator: " · ")
                    AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                        HStack(spacing: 8) {
                            Image(systemName: "info.circle")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.titanium)
                            Text("当前遮罩触发原因：\(reasonsText)")
                                .font(.system(size: 12, weight: .medium))
                                .foregroundStyle(p.ink)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }

                if let error = controller.lastError, !error.isEmpty {
                    Label(error, systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 12))
                        .foregroundStyle(p.ember)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private func backendModeBadge(_ p: DS.Palette, isHardwareActive: Bool) -> some View {
        HStack(spacing: 5) {
            Image(systemName: isHardwareActive ? "circle.fill" : "circle.dashed")
                .font(.system(size: 6, weight: .bold))
                .foregroundStyle(isHardwareActive ? p.jade : p.titanium2)
            Text(controller.controlTier.badgeLabel)
                .font(.system(size: 11.5, weight: .semibold))
                .foregroundStyle(isHardwareActive ? p.jade : p.titanium)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 3)
        .background {
            Capsule().fill(isHardwareActive ? p.jadeWash : p.tile)
        }
        .fixedSize()
        .help(controller.controlTier.detailedLabel)
    }

    private func capabilityChip(_ p: DS.Palette, title: String, active: Bool) -> some View {
        HStack(spacing: 4) {
            Image(systemName: active ? "checkmark" : "minus")
                .font(.system(size: 9.5, weight: .bold))
                .foregroundStyle(active ? p.ink : p.titanium2)
            Text(title)
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(active ? p.ink : p.titanium2)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .background(p.tile, in: Capsule())
        .overlay {
            Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
        }
        .opacity(active ? 1.0 : 0.65)
    }

    // MARK: - 1.5 手动对角线英寸物理尺寸校准

    private func physicalDiagonalCalibrationCard(_ p: DS.Palette) -> some View {
        let presets: [Double] = [24, 27, 32, 34]
        let widthMm = Int(controller.display.orientedWidthMm.rounded())
        let heightMm = Int(controller.display.orientedHeightMm.rounded())
        let isOverridden = manualDiagonalInches != nil

        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 10) {
                    AirIconWell(systemImage: "ruler")
                    VStack(alignment: .leading, spacing: 2) {
                        HStack(spacing: 6) {
                            Text("物理尺寸校准（对角线英寸）")
                                .font(.system(size: 14, weight: .medium))
                                .foregroundStyle(p.ink)
                            if isOverridden {
                                Text("已手动校准")
                                    .font(.system(size: 11, weight: .semibold))
                                    .foregroundStyle(p.jade)
                                    .padding(.horizontal, 7)
                                    .padding(.vertical, 2)
                                    .background(p.jadeWash, in: Capsule())
                            }
                        }
                        Text("当前物理尺寸：\(widthMm) × \(heightMm) mm（用于排列比例与异构 PPI 接缝重映射）")
                            .font(.system(size: 11.5).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }
                    Spacer(minLength: 4)
                }

                HStack(spacing: 6) {
                    ForEach(presets, id: \.self) { inch in
                        let isSelected = manualDiagonalInches.map { abs($0 - inch) < 0.05 } ?? false
                        Button("\(Int(inch))\"") {
                            diagonalInputError = nil
                            diagonalInchesDraft = "\(Int(inch))"
                            onUpdateManualDiagonalInches?(inch)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: isSelected, height: 26))
                    }

                    TextField("英寸（如 27）", text: $diagonalInchesDraft)
                        .textFieldStyle(.plain)
                        .font(.system(size: 12.5).monospacedDigit())
                        .foregroundStyle(p.ink)
                        .padding(.horizontal, 9)
                        .padding(.vertical, 5)
                        .frame(width: 94)
                        .background(p.tile, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                        .overlay {
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.75)
                        }
                        .onSubmit {
                            commitManualDiagonalInches()
                        }

                    Button("应用") {
                        commitManualDiagonalInches()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))

                    if isOverridden {
                        Button("还原 EDID") {
                            diagonalInputError = nil
                            diagonalInchesDraft = ""
                            onUpdateManualDiagonalInches?(nil)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    }
                }

                if let diagonalInputError {
                    Text(diagonalInputError)
                        .font(.system(size: 11.5))
                        .foregroundStyle(p.ember)
                }
            }
        }
    }

    private func commitManualDiagonalInches() {
        let trimmed = diagonalInchesDraft.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            diagonalInputError = nil
            onUpdateManualDiagonalInches?(nil)
            return
        }
        guard let parsed = Double(trimmed), parsed.isFinite, parsed >= 5.0, parsed <= 200.0 else {
            diagonalInputError = "请输入 5.0 ~ 200.0 之间的有效对角线英寸值（如 27 或 31.5）"
            return
        }
        diagonalInputError = nil
        onUpdateManualDiagonalInches?(parsed)
    }

    // MARK: - 2. 音频与键盘音量键接管开关（按屏独立控制）

    private func keyboardAudioCard(_ p: DS.Palette) -> some View {
        let supportsHardwareAudio = controller.backendKind == .ddc && controller.capabilities.supportsVolume
        return AirCard {
            HStack(alignment: .center, spacing: 12) {
                AirIconWell(systemImage: "speaker.wave.2")
                Text("接管键盘音量键")
                    .font(.system(size: 14, weight: .medium))
                    .foregroundStyle(p.ink)
                Spacer(minLength: 10)
                InkToggle(
                    isOn: Binding(
                        get: { controller.settings.captureVolumeKeys },
                        set: { controller.setCaptureVolumeKeys($0) }
                    ),
                    isDisabled: !supportsHardwareAudio
                )
            }
        }
    }

    // MARK: - 3. 信号源（VCP 0x60 / 16-bit / 0xF4）端口列表与安全学习向导

    private func inputSourceEditorCard(_ p: DS.Palette) -> some View {
        let options = controller.inputOptions
        let candidates = controller.inputLearningCandidates
        let hasCustomChanges = !controller.settings.customInputPorts.isEmpty
            || !controller.settings.hiddenPresetCodes.isEmpty

        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 8) {
                    Text("信号源")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)

                    Spacer(minLength: 6)

                    if !candidates.isEmpty {
                        Button(showPortLearningWizard ? "收起学习向导" : "端口学习向导") {
                            withAnimation(.easeInOut(duration: 0.16)) {
                                showPortLearningWizard.toggle()
                            }
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    }

                    if hasCustomChanges {
                        Button("还原默认") {
                            controller.resetInputPortsToDefault()
                            portInputError = nil
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    }
                }

                // 已生效端口列表
                VStack(spacing: 6) {
                    ForEach(options) { option in
                        let isPeerAnchored = peerMatch.map { option.vcpOpcode == DdcVcpCode.inputSource && $0.peerAnchoredVcp60 == option.code } ?? false
                        AirInnerTile(radius: DS.innerTileRadius, padding: 8) {
                            HStack(spacing: 10) {
                                Text(option.hexCodeString)
                                    .font(.system(size: 12, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(p.ink)
                                    .padding(.horizontal, 7)
                                    .padding(.vertical, 3)
                                    .background(p.surface, in: RoundedRectangle(cornerRadius: 6, style: .continuous))
                                    .overlay {
                                        RoundedRectangle(cornerRadius: 6, style: .continuous)
                                            .strokeBorder(p.hairline, lineWidth: 0.5)
                                    }

                                Text(option.label)
                                    .font(.system(size: 13, weight: .medium))
                                    .foregroundStyle(p.ink)
                                    .lineLimit(1)

                                if option.isAnchoredLocal {
                                    Text("本机当前")
                                        .font(.system(size: 11, weight: .semibold))
                                        .foregroundStyle(p.jade)
                                        .padding(.horizontal, 6.5)
                                        .padding(.vertical, 2)
                                        .background(p.jadeWash, in: Capsule())
                                }

                                if let match = peerMatch, isPeerAnchored {
                                    Text("切换至 \(match.peerHostName)")
                                        .font(.system(size: 11, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                        .padding(.horizontal, 6.5)
                                        .padding(.vertical, 2)
                                        .background(p.surface, in: Capsule())
                                        .overlay {
                                            Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                }

                                if option.isCustom {
                                    Text("自定义")
                                        .font(.system(size: 11, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                        .padding(.horizontal, 6.5)
                                        .padding(.vertical, 2)
                                        .background(p.surface, in: Capsule())
                                }

                                Spacer(minLength: 4)

                                Button {
                                    requestSafeSwitch(
                                        spec: option.spec,
                                        label: option.label,
                                        isAnchoredLocal: option.isAnchoredLocal,
                                        isKnownPeerPort: isPeerAnchored,
                                        offerSaveOnConfirm: false
                                    )
                                } label: {
                                    Text("测试切换")
                                        .font(.system(size: 11.5, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                        .padding(.horizontal, 8)
                                        .padding(.vertical, 3.5)
                                        .background(p.surface, in: Capsule())
                                        .overlay {
                                            Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                }
                                .buttonStyle(.plain)
                                .help("向显示器发送 \(option.hexCodeString)")

                                Button {
                                    controller.removeInputPort(spec: option.spec)
                                } label: {
                                    Image(systemName: "xmark")
                                        .font(.system(size: 10.5, weight: .semibold))
                                        .foregroundStyle(p.titanium)
                                        .frame(width: 24, height: 24)
                                        .background(p.surface, in: Circle())
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel("移除端口 \(option.label)")
                                .help("从面板列表中移除该端口")
                            }
                        }
                    }
                }

                // 安全端口学习向导（支持 16-bit / LG 0xF4 候选逐项试切与防切黑二次确认护栏）
                if showPortLearningWizard && !candidates.isEmpty {
                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)

                    VStack(alignment: .leading, spacing: 8) {
                        HStack(spacing: 6) {
                            Image(systemName: "shield.lefthalf.filled")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Text("安全端口学习向导")
                                .font(.system(size: 13, weight: .semibold))
                                .foregroundStyle(p.ink)
                            Spacer()
                            Text("已自动排除本机锚定口")
                                .font(.system(size: 11.5))
                                .foregroundStyle(p.titanium)
                        }

                        Text("逐项试切候选代码（含标准 0x60、16-bit 高位码及 LG 0xF4 专有码）；单机模式下试切前会自动弹出防切黑二次确认。")
                            .font(.system(size: 11.5))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)

                        VStack(spacing: 6) {
                            ForEach(candidates) { candidate in
                                AirInnerTile(radius: DS.innerTileRadius, padding: 8) {
                                    HStack(spacing: 8) {
                                        Text(candidate.hexCodeString)
                                            .font(.system(size: 11.5, weight: .semibold).monospacedDigit())
                                            .foregroundStyle(p.ink)
                                            .padding(.horizontal, 6.5)
                                            .padding(.vertical, 2.5)
                                            .background(p.surface, in: RoundedRectangle(cornerRadius: 6, style: .continuous))
                                            .overlay {
                                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                                    .strokeBorder(p.hairline, lineWidth: 0.5)
                                            }

                                        Text(candidate.suggestedLabel)
                                            .font(.system(size: 12.5, weight: .medium))
                                            .foregroundStyle(p.ink)
                                            .lineLimit(1)

                                        Text(learningSourceBadge(candidate.source))
                                            .font(.system(size: 10.5, weight: .medium))
                                            .foregroundStyle(p.titanium)
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 2)
                                            .background(p.surface, in: Capsule())

                                        Spacer(minLength: 4)

                                        Button("试切") {
                                            requestSafeSwitch(
                                                spec: candidate.spec,
                                                label: candidate.suggestedLabel,
                                                isAnchoredLocal: false,
                                                isKnownPeerPort: false,
                                                offerSaveOnConfirm: true
                                            )
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))

                                        Button("保存") {
                                            controller.addOrUpdateCustomInputPort(
                                                spec: candidate.spec,
                                                label: candidate.suggestedLabel
                                            )
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                                    }
                                }
                            }
                        }
                    }
                }

                if peerConnected, let match = peerMatch, match.canPullBackViaPeerRelay {
                    HStack {
                        Text("检测到该屏当前在对端 \(match.peerHostName) 活跃")
                            .font(.system(size: 12))
                            .foregroundStyle(p.titanium)
                        Spacer()
                        Button("切回本机 (经 \(match.peerHostName) 接力)") {
                            onPullBackViaPeer?(match)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                    }
                }

                Rectangle()
                    .fill(p.hairline)
                    .frame(height: 0.5)

                // 添加或覆盖自定义端口（统一使用 DdcInputPortSpec.parse，支持 0x / dec / 16-bit / 0xF4:0x0090）
                VStack(alignment: .leading, spacing: 6) {
                    Text("添加或覆盖端口（支持 16-bit 与 VCP 二元组）")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.titanium)

                    HStack(spacing: 8) {
                        TextField("端口名称（如 USB-C / 主机）", text: $newPortLabel)
                            .textFieldStyle(.plain)
                            .font(.system(size: 12.5))
                            .foregroundStyle(p.ink)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 6)
                            .background(p.tile, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                            .overlay {
                                RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }

                        TextField("0x1B / 27 / 0xF4:0x0090", text: $newPortCodeText)
                            .textFieldStyle(.plain)
                            .font(.system(size: 12.5).monospacedDigit())
                            .foregroundStyle(p.ink)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 6)
                            .frame(width: 168)
                            .background(p.tile, in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                            .overlay {
                                RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                            .onSubmit {
                                commitNewCustomPort()
                            }

                        Button("添加") {
                            commitNewCustomPort()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
                    }

                    if let portInputError {
                        Text(portInputError)
                            .font(.system(size: 12))
                            .foregroundStyle(p.ember)
                    }
                }
            }
        }
    }

    private func learningSourceBadge(_ source: DdcInputLearningCandidate.Source) -> String {
        switch source {
        case .capabilities: return "MCCS"
        case .vendorPreset: return "品牌预设"
        case .standardMccs: return "标准"
        case .proprietaryPreset: return "专有协议"
        case .custom: return "自定义"
        }
    }

    private func commitNewCustomPort() {
        guard let spec = DdcInputPortSpec.parse(newPortCodeText), spec.value > 0 else {
            portInputError = "请输入有效端口代码（十六进制 0x1B / 0x0F01、十进制 27，或二元组 0xF4:0x0090 / 244:144）"
            return
        }
        portInputError = nil
        controller.addOrUpdateCustomInputPort(spec: spec, label: newPortLabel)
        newPortLabel = ""
        newPortCodeText = ""
    }

    // MARK: - 4. 一键复制脱敏兼容诊断报告

    private func compatibilityDiagnosticCard(_ p: DS.Palette) -> some View {
        AirCard {
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "doc.on.clipboard")
                    VStack(alignment: .leading, spacing: 2) {
                        Text("兼容性诊断报告")
                            .font(.system(size: 14, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text("自动脱敏剥离 IP、序列号、主机名与用户名，便于直接粘贴反馈适配问题")
                            .font(.system(size: 11.5))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Spacer(minLength: 8)
                    Button("复制脱敏报告") {
                        onCopyDiagnosticReport?()
                        copiedReportNotice = true
                        DispatchQueue.main.asyncAfter(deadline: .now() + 3.5) {
                            copiedReportNotice = false
                        }
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                    .disabled(onCopyDiagnosticReport == nil)
                }

                if copiedReportNotice {
                    Label("已复制脱敏兼容报告至剪贴板", systemImage: "checkmark.circle.fill")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.jade)
                        .padding(.leading, 44)
                }
            }
        }
    }
}
