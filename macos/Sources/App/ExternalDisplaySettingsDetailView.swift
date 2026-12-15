import SwiftUI

/// 非智能物理外接屏（Tier 2 DDC/CI 硬件控制 / Tier 3 软件调光模式）专属设置详情页：
/// 严格遵循 DESIGN.md 单色 Liquid Glass 规范（墨黑 / 钛灰 / 唯一翡翠绿状态点 / 零系统蓝 / 零 Emoji）。
struct ExternalDisplaySettingsDetailView: View {
    @ObservedObject var controller: ExternalDisplayController
    var peerMatch: PeerMatchedDdcMonitor? = nil
    var peerConnected: Bool = false
    var onSwitchInput: ((UInt16) -> Void)? = nil
    var onPullBackViaPeer: ((PeerMatchedDdcMonitor) -> Void)? = nil

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var nameDraft: String = ""
    @State private var newPortLabel: String = ""
    @State private var newPortCodeText: String = ""
    @State private var portInputError: String?

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        VStack(alignment: .leading, spacing: 14) {
            overviewAndBackendCard(p)
            keyboardAudioCard(p)
            if controller.backendKind == .ddc {
                inputSourceEditorCard(p)
            }
        }
        .onAppear {
            nameDraft = controller.settings.customName
        }
        .onChange(of: controller.id) { _ in
            nameDraft = controller.settings.customName
            newPortLabel = ""
            newPortCodeText = ""
            portInputError = nil
        }
    }

    // MARK: - 1. 屏幕概况与后端模式（DDC/CI 硬件控制 vs 软件调光模式）

    private func overviewAndBackendCard(_ p: DS.Palette) -> some View {
        let isDdc = controller.backendKind == .ddc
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
                            backendModeBadge(p, isDdc: isDdc)
                        }
                        Text("\(controller.display.subtitle) · EDID \(controller.edidDisplayKey)")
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

                // 硬件能力摘要胶囊
                HStack(spacing: 6) {
                    capabilityChip(
                        p,
                        title: controller.capabilities.isBlindWriteBrightness ? "亮度（盲写）" : "硬件亮度",
                        active: isDdc && controller.capabilities.supportsBrightness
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

                // 手动回退软件 Gamma 调光开关
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "sun.min")
                    VStack(alignment: .leading, spacing: 2) {
                        Text("强制使用软件调光模式")
                            .font(.system(size: 13.5, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text("当 HDR 锁定硬件背光或转接线不支持 DDC/CI 时，通过平滑 RGB Gamma 曲线调节亮度并在退出时无损恢复")
                            .font(.system(size: 12))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Spacer(minLength: 10)
                    InkToggle(
                        isOn: Binding(
                            get: { controller.settings.forceSoftwareGamma },
                            set: { controller.setForceSoftwareGamma($0) }
                        )
                    )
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

    private func backendModeBadge(_ p: DS.Palette, isDdc: Bool) -> some View {
        HStack(spacing: 5) {
            Image(systemName: isDdc ? "circle.fill" : "circle.dashed")
                .font(.system(size: 6, weight: .bold))
                .foregroundStyle(isDdc ? p.jade : p.titanium2)
            Text(controller.backendKind.detailedLabel)
                .font(.system(size: 11.5, weight: .semibold))
                .foregroundStyle(isDdc ? p.jade : p.titanium)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 3)
        .background {
            Capsule().fill(isDdc ? p.jadeWash : p.tile)
        }
        .fixedSize()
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

    // MARK: - 2. 音频与键盘音量键接管开关（按屏独立控制）

    private func keyboardAudioCard(_ p: DS.Palette) -> some View {
        let supportsHardwareAudio = controller.backendKind == .ddc && controller.capabilities.supportsVolume
        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 12) {
                    AirIconWell(systemImage: "speaker.wave.2")
                    VStack(alignment: .leading, spacing: 2) {
                        Text("接管键盘音量键")
                            .font(.system(size: 14, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text(
                            supportsHardwareAudio
                                ? "开启后，鼠标在此屏幕时按 F10/F11/F12 将通过 DDC 控制显示器扬声器；外接独立音箱或耳机时可关闭以保留 macOS 原生音量"
                                : "当前模式或该显示器未探测到 DDC/CI 音频通道（VCP 0x62），键盘音量键自动放行给 macOS 原生音量"
                        )
                        .font(.system(size: 12))
                        .foregroundStyle(p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                    }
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
    }

    // MARK: - 3. 信号源（VCP 0x60）端口列表编辑器（自动探测 + 自定义十六进制/十进制码）

    private func inputSourceEditorCard(_ p: DS.Palette) -> some View {
        let options = controller.inputOptions
        let hasCustomChanges = !controller.settings.customInputPorts.isEmpty
            || !controller.settings.hiddenPresetCodes.isEmpty

        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 8) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("信号源端口列表（VCP 0x60）")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        if let anchored = controller.anchoredLocalInputCode {
                            let label = controller.anchoredInputLabel ?? DdcInputPresetCatalog.defaultLabel(for: anchored, vendorId: controller.display.vendorId)
                            if peerConnected, let match = peerMatch {
                                Text("本机已自动锚定：\(label) (\(String(format: "0x%02X", anchored))) · 已与 \(match.peerHostName) 建立双向 DDC 接力")
                                    .font(.system(size: 12).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            } else {
                                Text("本机已自动锚定端口：\(label) (\(String(format: "0x%02X", anchored))) · 切离后为单向切换")
                                    .font(.system(size: 12).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                            }
                        } else {
                            Text("优先来自显示器 MCCS Capabilities 探测，缺省使用 EDID 品牌预设；支持按需自定义端口码与名称")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                        }
                    }

                    Spacer(minLength: 6)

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

                                if let match = peerMatch, match.peerAnchoredVcp60 == option.code {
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
                                    if let onSwitchInput {
                                        onSwitchInput(option.code)
                                    } else {
                                        controller.switchInputSource(to: option.code)
                                    }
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
                                .help("立即向显示器发送 VCP 0x60 = \(option.hexCodeString)")

                                Button {
                                    controller.removeInputPort(code: option.code)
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

                // 添加或覆盖自定义端口
                VStack(alignment: .leading, spacing: 6) {
                    Text("添加或覆盖端口")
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

                        TextField("代码（如 0x1B 或 27）", text: $newPortCodeText)
                            .textFieldStyle(.plain)
                            .font(.system(size: 12.5).monospacedDigit())
                            .foregroundStyle(p.ink)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 6)
                            .frame(width: 146)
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

    private func commitNewCustomPort() {
        guard let parsedCode = DdcCustomInputPort.parseCode(newPortCodeText), parsedCode > 0 else {
            portInputError = "请输入有效的 VCP 0x60 端口码（十六进制如 0x1B / 0F，或十进制如 27）"
            return
        }
        portInputError = nil
        controller.addOrUpdateCustomInputPort(code: parsedCode, label: newPortLabel)
        newPortLabel = ""
        newPortCodeText = ""
    }
}
