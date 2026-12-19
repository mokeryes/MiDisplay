import AppKit
import SwiftUI

// MARK: - 设置窗口第 3 页签：「音频输入输出」（方案 A，Apple 极简风）

struct AudioSettingsPaneView: View {
    @ObservedObject var state: AppState
    @ObservedObject private var coordinator: AudioMixerCoordinator

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var isRescanningVirtualMic = false

    init(state: AppState) {
        self.state = state
        self._coordinator = ObservedObject(wrappedValue: state.audioMixer)
    }

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let needsAccessibility = state.captureVolumeKeys && !state.volumeTapActive

        ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: 22) {
                // 分组 1：托盘视图
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "托盘视图", size: 17)
                        .padding(.horizontal, 4)

                    AirCard(padding: 16) {
                        VStack(alignment: .leading, spacing: 0) {
                            // 3 列等宽视图选择卡片
                            HStack(spacing: 12) {
                                ForEach(AudioRouterViewMode.allCases) { mode in
                                    ViewModeSchemeCard(
                                        mode: mode,
                                        isSelected: coordinator.routerViewMode == mode
                                    ) {
                                        if reduceMotion {
                                            coordinator.routerViewMode = mode
                                        } else {
                                            withAnimation(.easeOut(duration: 0.16)) {
                                                coordinator.routerViewMode = mode
                                            }
                                        }
                                    }
                                }
                            }

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.vertical, 12)

                            // 在菜单栏显示音频路由
                            HStack(alignment: .center, spacing: 12) {
                                AirIconWell(systemImage: "slider.horizontal.3")

                                VStack(alignment: .leading, spacing: 2) {
                                    Text("在菜单栏显示音频路由")
                                        .font(.system(size: 14, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    Text("关闭后恢复显示器音量滑块")
                                        .font(.system(size: 12, weight: .regular))
                                        .foregroundStyle(p.titanium)
                                }

                                Spacer(minLength: 12)

                                InkToggle(isOn: $state.showAudioMixerInPanel)
                                    .accessibilityLabel("在菜单栏显示音频路由")
                            }
                            .frame(minHeight: 36)
                        }
                    }
                }

                // 分组 2：音频与输入
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "音频与输入", size: 17)
                        .padding(.horizontal, 4)

                    AirCard(padding: 16) {
                        VStack(alignment: .leading, spacing: 0) {
                            // 1. 自动回声消除
                            HStack(alignment: .center, spacing: 12) {
                                AirIconWell(systemImage: "waveform")

                                VStack(alignment: .leading, spacing: 2) {
                                    Text("自动回声消除")
                                        .font(.system(size: 14, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    if coordinator.aecCurrentlyActive {
                                        HStack(spacing: 6) {
                                            Circle()
                                                .fill(p.jade)
                                                .frame(width: 6, height: 6)
                                            Text("运行中")
                                                .font(.system(size: 12, weight: .medium))
                                                .foregroundStyle(p.jadeText)
                                        }
                                    } else {
                                        Text("外放扬声器时自动开启")
                                            .font(.system(size: 12, weight: .regular))
                                            .foregroundStyle(p.titanium)
                                    }
                                }

                                Spacer(minLength: 12)

                                InkToggle(
                                    isOn: Binding(
                                        get: { coordinator.autoSpeakerAec },
                                        set: { coordinator.autoSpeakerAec = $0 }
                                    )
                                )
                                .accessibilityLabel("自动回声消除")
                            }
                            .frame(minHeight: 36)

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)
                                .padding(.vertical, 12)

                            // 2. 虚拟麦克风
                            HStack(alignment: .center, spacing: 12) {
                                AirIconWell(systemImage: "mic")

                                VStack(alignment: .leading, spacing: 2) {
                                    Text("虚拟麦克风")
                                        .font(.system(size: 14, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    if coordinator.virtualMicStatus.isAvailable {
                                        HStack(spacing: 6) {
                                            Circle()
                                                .fill(p.jade)
                                                .frame(width: 6, height: 6)
                                            Text("\(coordinator.virtualMicStatus.deviceName) 已就绪")
                                                .font(.system(size: 12, weight: .medium))
                                                .foregroundStyle(p.jadeText)
                                        }
                                    } else {
                                        Text("未检测到驱动")
                                            .font(.system(size: 12, weight: .regular))
                                            .foregroundStyle(p.titanium)
                                    }
                                }

                                Spacer(minLength: 12)

                                HStack(spacing: 7) {
                                    if !coordinator.virtualMicStatus.isAvailable {
                                        Button("获取") {
                                            if let url = URL(string: "https://existential.audio/blackhole/") {
                                                NSWorkspace.shared.open(url)
                                            }
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                    }

                                    Button(isRescanningVirtualMic ? "检测中…" : "重新检测") {
                                        triggerVirtualMicRescan()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                    .disabled(isRescanningVirtualMic)
                                }
                            }
                            .frame(minHeight: 36)

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)
                                .padding(.vertical, 12)

                            // 3. 接管键盘音量键
                            HStack(alignment: .center, spacing: 12) {
                                AirIconWell(systemImage: "speaker.wave.2")

                                VStack(alignment: .leading, spacing: 2) {
                                    Text("接管键盘音量键")
                                        .font(.system(size: 14, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    Text("按住 Option 使用系统音量")
                                        .font(.system(size: 12, weight: .regular))
                                        .foregroundStyle(p.titanium)
                                }

                                Spacer(minLength: 12)

                                InkToggle(isOn: $state.captureVolumeKeys)
                                    .accessibilityLabel("接管键盘音量键")
                            }
                            .frame(minHeight: 36)

                            if needsAccessibility {
                                volumeKeyPermissionBanner(p)
                                    .padding(.top, 12)
                            }
                        }
                    }
                }
            }
            .padding(.horizontal, 24)
            .padding(.top, 22)
            .padding(.bottom, 28)
        }
        .softTopScrollEdge()
    }

    private func triggerVirtualMicRescan() {
        isRescanningVirtualMic = true
        coordinator.rescanVirtualMic()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.45) {
            isRescanningVirtualMic = false
        }
    }

    private func volumeKeyPermissionBanner(_ p: AudioRouterPalette) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Label(
                state.accessibilityGranted
                    ? "事件拦截未生效，请重新检测或在「辅助功能 / 设备控制和数据访问」中重新勾选。"
                    : "需要授予「辅助功能」（macOS 27 为「设备控制和数据访问」）权限才能接管键盘音量键。",
                systemImage: "exclamationmark.triangle.fill"
            )
            .font(.system(size: 12, weight: .medium))
            .foregroundStyle(p.base.ember)
            .fixedSize(horizontal: false, vertical: true)

            HStack(spacing: 8) {
                Button("打开系统设置") {
                    state.openAccessibilitySettings()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))

                Button("重新检测") {
                    state.refreshVolumeKeyCapture()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
            }
        }
        .padding(10)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(
            p.base.emberWash,
            in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
        )
    }
}

// MARK: - 托盘视图方案选择卡片（极简矢量缩略图 + 墨黑勾选圆标）

private struct ViewModeSchemeCard: View {
    let mode: AudioRouterViewMode
    let isSelected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = AudioRouterPalette(colorScheme: colorScheme, contrast: colorContrast)
        let cardShape = RoundedRectangle(cornerRadius: 16, style: .continuous)
        let previewShape = RoundedRectangle(cornerRadius: 11, style: .continuous)

        Button(action: action) {
            VStack(alignment: .leading, spacing: 10) {
                ZStack(alignment: .topTrailing) {
                    SchemeThumbnailCanvas(mode: mode, palette: p)
                        .padding(8)
                        .frame(maxWidth: .infinity)
                        .frame(height: 112)
                        .background(p.base.airBase, in: previewShape)
                        .overlay {
                            previewShape.strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                    // Top-right 20×20 Ink Check Badge
                    ZStack {
                        Circle()
                            .fill(p.inkCapsuleFill)
                            .frame(width: 20, height: 20)
                        Image(systemName: "checkmark")
                            .font(.system(size: 12, weight: .bold))
                            .foregroundStyle(p.inkCapsuleText)
                    }
                    .padding(8)
                    .opacity(isSelected ? 1 : 0)
                    .scaleEffect(isSelected ? 1.0 : 0.75)
                    .animation(reduceMotion ? nil : .easeOut(duration: 0.16), value: isSelected)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(mode.displayName)
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                    Text(mode.tagline)
                        .font(.system(size: 12, weight: .regular))
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }
                .padding(.horizontal, 2)
            }
            .padding(11)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                isSelected
                    ? p.surfaceSolid
                    : (hovering ? p.tileHover : p.tile),
                in: cardShape
            )
            .overlay {
                cardShape.strokeBorder(isSelected ? p.ink : Color.clear, lineWidth: 1.5)
            }
            .shadow(
                color: isSelected ? Color.black.opacity(p.isDark ? 0.24 : 0.06) : .clear,
                radius: 9,
                x: 0,
                y: 6
            )
            .contentShape(cardShape)
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .accessibilityElement(children: .combine)
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }
}

// MARK: - 3 套视图精确矢量缩略图 Canvas（180 × 94 Mockup 比例）

private struct SchemeThumbnailCanvas: View {
    let mode: AudioRouterViewMode
    let palette: AudioRouterPalette

    var body: some View {
        Canvas { ctx, size in
            let scale = min(size.width / 180.0, size.height / 94.0)
            let dx = (size.width - 180.0 * scale) * 0.5
            let dy = (size.height - 94.0 * scale) * 0.5
            ctx.translateBy(x: dx, y: dy)
            ctx.scaleBy(x: scale, y: scale)

            switch mode {
            case .tape:
                drawTapeThumbnail(&ctx)
            case .matrix:
                drawMatrixThumbnail(&ctx)
            case .dial:
                drawDialThumbnail(&ctx)
            }
        }
        .allowsHitTesting(false)
        .accessibilityHidden(true)
    }

    private func drawTapeThumbnail(_ ctx: inout GraphicsContext) {
        // Top 2 host volume tiles
        let host1 = RoundedRectangle(cornerRadius: 4.5, style: .continuous).path(in: CGRect(x: 8, y: 4, width: 79, height: 12))
        ctx.fill(host1, with: .color(palette.tileHover))
        ctx.fill(
            RoundedRectangle(cornerRadius: 4.5, style: .continuous).path(in: CGRect(x: 8, y: 4, width: 50, height: 12)),
            with: .color(palette.fillVol)
        )

        let host2 = RoundedRectangle(cornerRadius: 4.5, style: .continuous).path(in: CGRect(x: 93, y: 4, width: 79, height: 12))
        ctx.fill(host2, with: .color(palette.tileHover))
        ctx.fill(
            RoundedRectangle(cornerRadius: 4.5, style: .continuous).path(in: CGRect(x: 93, y: 4, width: 60, height: 12)),
            with: .color(palette.fillVol)
        )

        // Center cassette
        ctx.fill(
            RoundedRectangle(cornerRadius: 8, style: .continuous).path(in: CGRect(x: 18, y: 21, width: 144, height: 46)),
            with: .color(Color(hex: 0x2C2D34))
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 26, y: 26, width: 128, height: 29)),
            with: .color(Color(hex: 0xF2F1ED))
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 8.5, style: .continuous).path(in: CGRect(x: 44, y: 34, width: 92, height: 17)),
            with: .color(Color(hex: 0x1D1E23))
        )

        for cx in [62.0, 118.0] {
            ctx.fill(Path(ellipseIn: CGRect(x: cx - 6.5, y: 42.5 - 6.5, width: 13, height: 13)), with: .color(Color(hex: 0xEFEFF1)))
            ctx.fill(Path(ellipseIn: CGRect(x: cx - 3.2, y: 42.5 - 3.2, width: 6.4, height: 6.4)), with: .color(Color(hex: 0x2C2D34)))
        }
        ctx.fill(
            RoundedRectangle(cornerRadius: 2.5, style: .continuous).path(in: CGRect(x: 75, y: 38, width: 30, height: 9)),
            with: .color(Color(hex: 0xC4C5C9))
        )

        // Bottom 3-column output volume tiles (no ABCD preset row)
        let cols: [(CGFloat, CGFloat)] = [(8.0, 34.0), (64.5, 24.0), (121.0, 30.0)]
        for (x, fillW) in cols {
            let box = RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: x, y: 73, width: 51, height: 16))
            ctx.fill(box, with: .color(palette.surfaceSolid))
            ctx.stroke(box, with: .color(palette.hairline), lineWidth: 0.75)
            ctx.fill(
                RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: x, y: 73, width: fillW, height: 16)),
                with: .color(palette.fillVol)
            )
        }
    }

    private func drawMatrixThumbnail(_ ctx: inout GraphicsContext) {
        // Top 2 host headers
        ctx.fill(
            RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 86, y: 5, width: 41, height: 16)),
            with: .color(palette.tileHover)
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 132, y: 5, width: 41, height: 16)),
            with: .color(palette.tileHover)
        )

        // 3 output rows × 2 host cells
        let fillWidths: [CGFloat] = [48, 32, 40]
        for r in 0..<3 {
            let y = CGFloat(26 + r * 22)
            let on1 = (r == 0 || r == 1)
            let on2 = (r == 2 || r == 1)

            let outBox = RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 7, y: y, width: 73, height: 17))
            ctx.fill(outBox, with: .color(palette.surfaceSolid))
            ctx.stroke(outBox, with: .color(palette.hairline), lineWidth: 0.75)
            ctx.fill(
                RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 7, y: y, width: fillWidths[r], height: 17)),
                with: .color(palette.fillVol)
            )

            let cell1 = RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 86, y: y, width: 41, height: 17))
            ctx.fill(cell1, with: .color(on1 ? palette.ink : palette.tileHover))
            if on1 {
                ctx.fill(Path(ellipseIn: CGRect(x: 119, y: y + 3, width: 4, height: 4)), with: .color(palette.jade))
            }

            let cell2 = RoundedRectangle(cornerRadius: 5, style: .continuous).path(in: CGRect(x: 132, y: y, width: 41, height: 17))
            ctx.fill(cell2, with: .color(on2 ? palette.ink : palette.tileHover))
            if on2 {
                ctx.fill(Path(ellipseIn: CGRect(x: 165, y: y + 3, width: 4, height: 4)), with: .color(palette.jade))
            }
        }
    }

    private func drawDialThumbnail(_ ctx: inout GraphicsContext) {
        // Top dock
        ctx.fill(
            RoundedRectangle(cornerRadius: 6, style: .continuous).path(in: CGRect(x: 16, y: 4, width: 148, height: 13)),
            with: .color(palette.tileHover)
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 4.5, style: .continuous).path(in: CGRect(x: 19, y: 6, width: 38, height: 9)),
            with: .color(palette.surfaceSolid)
        )
        ctx.fill(Path(ellipseIn: CGRect(x: 24, y: 8.5, width: 4, height: 4)), with: .color(palette.jade))

        // 25 radial ticks around (90, 48)
        let center = CGPoint(x: 90, y: 48)
        for i in 0..<25 {
            let deg = Double(i) * 10.0 - 120.0
            let rad = (deg - 90.0) * .pi / 180.0
            let cosA = CGFloat(cos(rad))
            let sinA = CGFloat(sin(rad))
            let p1 = CGPoint(x: center.x + 28 * cosA, y: center.y + 28 * sinA)
            let p2 = CGPoint(x: center.x + 23 * cosA, y: center.y + 23 * sinA)
            var tick = Path()
            tick.move(to: p1)
            tick.addLine(to: p2)
            ctx.stroke(
                tick,
                with: .color(i <= 16 ? palette.ink : palette.steel),
                style: StrokeStyle(lineWidth: i % 4 == 0 ? 1.7 : 1.1, lineCap: .round)
            )
        }

        // Center knob + needle
        let knob = Path(ellipseIn: CGRect(x: 70, y: 28, width: 40, height: 40))
        ctx.fill(knob, with: .color(palette.surfaceSolid))
        ctx.stroke(knob, with: .color(palette.hairStrong), lineWidth: 1.0)

        let needleRad = (36.0 - 90.0) * .pi / 180.0
        let nCos = CGFloat(cos(needleRad))
        let nSin = CGFloat(sin(needleRad))
        var needle = Path()
        needle.move(to: CGPoint(x: center.x + 15 * nCos, y: center.y + 15 * nSin))
        needle.addLine(to: CGPoint(x: center.x + 9 * nCos, y: center.y + 9 * nSin))
        ctx.stroke(needle, with: .color(palette.ink), style: StrokeStyle(lineWidth: 2, lineCap: .round))

        // Side trim circles
        ctx.fill(Path(ellipseIn: CGRect(x: 41, y: 41, width: 14, height: 14)), with: .color(palette.tileHover))
        ctx.fill(Path(ellipseIn: CGRect(x: 125, y: 41, width: 14, height: 14)), with: .color(palette.tileHover))

        // Bottom 2 channel bars
        ctx.fill(
            RoundedRectangle(cornerRadius: 5.5, style: .continuous).path(in: CGRect(x: 12, y: 75, width: 74, height: 14)),
            with: .color(palette.tileHover)
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 4, style: .continuous).path(in: CGRect(x: 67, y: 77, width: 17, height: 10)),
            with: .color(palette.ink)
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 5.5, style: .continuous).path(in: CGRect(x: 94, y: 75, width: 74, height: 14)),
            with: .color(palette.tileHover)
        )
        ctx.fill(
            RoundedRectangle(cornerRadius: 4, style: .continuous).path(in: CGRect(x: 149, y: 77, width: 17, height: 10)),
            with: .color(palette.surfaceSolid)
        )
    }
}
