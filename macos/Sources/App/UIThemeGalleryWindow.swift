import SwiftUI
import AppKit
import Combine

// MARK: - Isolated P2 Dual-Theme & Base-01–12 Gallery Window Controller

@MainActor
final class UIThemeGalleryWindowController: NSObject, NSWindowDelegate {
    private let store: UIThemeObservableStore
    private var window: NSWindow?
    private var appearanceCancellable: AnyCancellable?

    override init() {
        self.store = UIThemeObservableStore(isIsolatedPreview: true, persistHandler: nil)
        super.init()
        setupWindow()
    }

    func showWindowAndActivate() {
        if window == nil {
            setupWindow()
        }
        guard let window else { return }
        syncWindowAppearance()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func windowWillClose(_ notification: Notification) {
        appearanceCancellable = nil
        window = nil
        NSApp.terminate(nil)
    }

    private func setupWindow() {
        let contentView = UIThemeGalleryRootView(store: store)
        let hostingController = NSHostingController(rootView: contentView)

        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1040, height: 760),
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = "MiDisplay · P2 双主题与基础组件样件预览（隔离模式）"
        win.titleVisibility = .visible
        win.titlebarAppearsTransparent = true
        win.minSize = NSSize(width: 860, height: 620)
        win.contentViewController = hostingController
        win.delegate = self
        win.isReleasedWhenClosed = false
        win.center()
        self.window = win

        syncWindowAppearance()
        appearanceCancellable = store.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.syncWindowAppearance()
                }
            }
    }

    /// Applies light/dark appearance strictly to this isolated preview window — never mutates system or app preferences.
    private func syncWindowAppearance() {
        guard let window else { return }
        let mode = store.effectiveResolvedMode
        let targetName: NSAppearance.Name = (mode == .dark) ? .darkAqua : .aqua
        if window.appearance?.name != targetName {
            window.appearance = NSAppearance(named: targetName)
        }
    }
}

// MARK: - Root Gallery View

private struct UIThemeGalleryRootView: View {
    @ObservedObject var store: UIThemeObservableStore

    // Event log for interactive contract verification
    @State private var eventCounter: Int = 0
    @State private var eventLog: [String] = ["隔离样件窗口已就绪（零偏好写入，零设备访问）"]

    // Section A states
    @State private var demoButtonBusy: Bool = false
    @State private var demoSliderValue: Double = 68
    @State private var demoZeroSliderValue: Double = 0
    @State private var demoToggleConfirmed: Bool = true
    @State private var demoTogglePending: Bool = false
    @State private var demoToggleFailed: Bool = false
    @State private var demoToggleSyncCount: Int = 0
    @State private var demoToggleUserCallbacks: Int = 0

    // Section B (Base-01..12) states
    @State private var b01Expanded: Bool = true
    @State private var b01Empty: Bool = false
    @State private var b02Busy: Bool = false
    @State private var b02Disabled: Bool = false
    @State private var b03RowToggleValue: Bool = true
    @State private var b03OpenCount: Int = 0
    @State private var b03ToggleCount: Int = 0
    @State private var b04Confirmed: Bool = false
    @State private var b04Pending: Bool = false
    @State private var b04Failed: Bool = false
    @State private var b04CallbackCount: Int = 0
    @State private var b05SingleChoice: String = "dp"
    @State private var b05MultiChoice: Set<String> = ["text", "image"]
    @State private var b06Mode: String = "value"
    @State private var b06NumericValue: Double = 56
    @State private var b07NameText: String = "Redmi G Pro 27U"
    @State private var b07PinText: String = "270128"
    @State private var b07ShowError: Bool = false
    @State private var b08Shortcut: UIBaseShortcut? = UIBaseShortcut(keyDisplay: "K", modifiers: ["⌘", "⇧"])
    @State private var b10NoticeKind: String = "recoverable"
    @State private var b10Dismissed: Bool = false
    @State private var b11PhaseChoice: String = "determinate"
    @State private var b11DeterminateValue: Double = 0.64
    @State private var b12Status: UIBaseConfirmationTrigger.Status = .ready

    // Section C (D14) states
    @State private var d14Scenario: String = "healthy"

    private var themeContext: UIThemeRenderContext {
        store.renderContext
    }

    var body: some View {
        let context = themeContext
        let p = context.palette

        ZStack(alignment: .top) {
            UIThemeAirBackdrop()
                .ignoresSafeArea()

            // Scrolling content runs cleanly underneath the floating top bar so Liquid Glass refracts real cards
            ScrollView {
                VStack(alignment: .leading, spacing: p.spaceSection) {
                    // Spacer reserve below floating top bar (plus diagnostic banner when visible)
                    Color.clear
                        .frame(height: store.lastDiagnostic == nil ? 132 : 196)

                    sectionACoreGateShowcase(palette: p)
                    sectionBAllBaseComponents(palette: p)
                    sectionCD14ForwardSlots(palette: p)

                    // Bottom breathing room
                    HStack {
                        Text("MiDisplay P2 原生主题引擎 · Base-01–12 样件窗口（仅隔离预览）")
                            .font(p.captionFont)
                            .foregroundStyle(p.muted)
                        Spacer()
                        Text("Theme: \(context.snapshot.themeId) v\(context.snapshot.version.description) · seq #\(context.snapshot.sequence)")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                            .foregroundStyle(p.muted)
                    }
                    .padding(.top, 4)
                    .padding(.bottom, 28)
                }
                .padding(.horizontal, 24)
            }
            .uiThemeSoftTopScrollEdge()

            floatingTopBar(palette: p, context: context)
                .padding(.top, 30)
                .padding(.horizontal, 20)
        }
        .environment(\.uiTheme, context)
        .environment(\.colorScheme, context.snapshot.resolvedMode == .dark ? .dark : .light)
    }

    // MARK: - Top Floating Control Bar

    private func floatingTopBar(palette p: UIThemePaletteBridge, context: UIThemeRenderContext) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            VStack(alignment: .leading, spacing: 10) {
                // Row 1: Isolation badge + snapshot telemetry + corrupted candidate drill
                HStack(spacing: 10) {
                    HStack(spacing: 6) {
                        Image(systemName: "shield.lefthalf.filled")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(p.positive)
                        Text("隔离预览模式 · 零偏好写入 · 零业务副作用")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 5)
                    .background {
                        Capsule().fill(p.positiveWash)
                    }
                    .overlay {
                        Capsule().strokeBorder(p.positive.opacity(0.35), lineWidth: 0.75)
                    }

                    HStack(spacing: 6) {
                        Text(context.snapshot.localizedName(preferredLanguages: ["zh-CN", "en"]))
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                            .foregroundStyle(p.ink)
                        Text("(\(context.snapshot.themeId))")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .regular, forceTabular: true))
                            .foregroundStyle(p.secondary)
                        Text("·")
                            .foregroundStyle(p.muted)
                        Text("seq #\(context.snapshot.sequence)")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(p.ink)
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 5)
                    .background {
                        Capsule().fill(p.tile.opacity(0.85))
                    }
                    .overlay {
                        Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }

                    Spacer(minLength: 8)

                    UIBaseActionButton(
                        title: "模拟损坏候选拦截",
                        systemImage: "exclamationmark.shield",
                        variant: .outlined,
                        compact: true
                    ) {
                        store.simulateCorruptedCandidate()
                        if let diag = store.lastDiagnostic {
                            recordEvent("校验器拦截损坏候选：\(diag)")
                        }
                    }
                }

                // Row 2: Theme switcher + Appearance switcher + A11y / Shadow comparison toggles
                HStack(spacing: 10) {
                    UIBaseOptionGroup(
                        items: [
                            UIBaseOptionItem(id: UITheme.BuiltinThemes.liquidGlassID, title: "液态玻璃"),
                            UIBaseOptionItem(id: UITheme.BuiltinThemes.hybridNeumorphismID, title: "混合新拟态"),
                            UIBaseOptionItem(id: UITheme.BuiltinThemes.minimalMonochromeID, title: "最小单色保底")
                        ],
                        mode: .single(selected: store.currentThemeSelectionID) { newID in
                            store.selectTheme(id: newID)
                            recordEvent("切换主题 -> \(newID) (seq #\(store.effectiveSnapshot.sequence))")
                        },
                        height: 30
                    )
                    .frame(width: 316)

                    UIBaseOptionGroup(
                        items: [
                            UIBaseOptionItem(id: UITheme.ResolvedMode.light, title: "浅色", systemImage: "sun.max"),
                            UIBaseOptionItem(id: UITheme.ResolvedMode.dark, title: "深色", systemImage: "moon")
                        ],
                        mode: .single(selected: store.effectiveResolvedMode) { mode in
                            store.setAppearance(mode == .dark ? .dark : .light)
                            recordEvent("切换预览外观 -> \(mode == .dark ? "深色" : "浅色")")
                        },
                        height: 30
                    )
                    .frame(width: 152)

                    Spacer(minLength: 4)

                    a11yToggleChip(
                        title: "减少透明度",
                        isOn: store.coordinator.environment.reduceTransparency,
                        palette: p
                    ) { next in
                        store.updateEnvironment { $0.reduceTransparency = next }
                        recordEvent("辅助功能：减少透明度 = \(next ? "开" : "关")")
                    }

                    a11yToggleChip(
                        title: "减少动态",
                        isOn: store.coordinator.environment.reduceMotion,
                        palette: p
                    ) { next in
                        store.updateEnvironment { $0.reduceMotion = next }
                        recordEvent("辅助功能：减少动态效果 = \(next ? "开" : "关")")
                    }

                    a11yToggleChip(
                        title: "高对比度",
                        isOn: store.coordinator.environment.highContrast,
                        palette: p
                    ) { next in
                        store.updateEnvironment { $0.highContrast = next }
                        recordEvent("辅助功能：高对比度 = \(next ? "开" : "关")")
                    }

                    a11yToggleChip(
                        title: "关闭阴影对照",
                        isOn: store.suppressShadowsForComparison,
                        palette: p
                    ) { next in
                        store.suppressShadowsForComparison = next
                        recordEvent("对照开关：关闭阴影 = \(next ? "开（仅保留轮廓与文字）" : "关")")
                    }
                }
            }
            .padding(.horizontal, 14)
            .padding(.vertical, 11)
            .uiThemeFloatingSurface(
                shape: RoundedRectangle(cornerRadius: 20, style: .continuous),
                material: p.materialFloating,
                isInteractive: false
            )

            // Corrupted candidate rejection diagnostic banner
            if let diagnostic = store.lastDiagnostic {
                HStack(spacing: 10) {
                    Image(systemName: "checkmark.shield.fill")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.error)

                    VStack(alignment: .leading, spacing: 2) {
                        HStack(spacing: 6) {
                            Text("已拦截非法主题候选（当前生效：\(context.snapshot.themeId) · seq #\(context.snapshot.sequence) 纹丝不动）")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                                .foregroundStyle(p.errorText)
                            if let path = store.lastDiagnosticPath {
                                Text("字段路径：\(path)")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold, forceTabular: true))
                                    .foregroundStyle(p.ink)
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1.5)
                                    .background { Capsule().fill(p.surface) }
                            }
                        }
                        Text(diagnostic)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                            .lineLimit(2)
                    }

                    Spacer(minLength: 6)

                    Button {
                        store.clearDiagnostic()
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(p.secondary)
                            .frame(width: 22, height: 22)
                            .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("关闭诊断条")
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 9)
                .background {
                    RoundedRectangle(cornerRadius: 14, style: .continuous)
                        .fill(p.surface)
                        .overlay {
                            RoundedRectangle(cornerRadius: 14, style: .continuous)
                                .fill(p.errorWash)
                        }
                }
                .overlay {
                    RoundedRectangle(cornerRadius: 14, style: .continuous)
                        .strokeBorder(p.error.opacity(0.55), lineWidth: max(1.0, p.effectiveContourWidth))
                }
            }
        }
    }

    private func a11yToggleChip(
        title: String,
        isOn: Bool,
        palette p: UIThemePaletteBridge,
        onToggle: @escaping (Bool) -> Void
    ) -> some View {
        Button {
            onToggle(!isOn)
        } label: {
            HStack(spacing: 4) {
                Image(systemName: isOn ? "checkmark.circle.fill" : "circle")
                    .font(.system(size: 10.5, weight: .semibold))
                Text(title)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: isOn ? .semibold : .medium))
                    .lineLimit(1)
            }
            .foregroundStyle(isOn ? p.onSelected : p.ink)
            .padding(.horizontal, 9)
            .padding(.vertical, 5)
            .background {
                Capsule().fill(isOn ? p.selected : p.tile)
            }
            .overlay {
                Capsule().strokeBorder(isOn ? p.selected : p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
            }
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
        .accessibilityValue(isOn ? "已开启" : "已关闭")
        .accessibilityAddTraits(isOn ? [.isButton, .isSelected] : .isButton)
    }

    // MARK: - Section A: P2 Gate 4 Core Comparison Cards

    private func sectionACoreGateShowcase(palette p: UIThemePaletteBridge) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            sectionHeader(
                badge: "分区 A",
                title: "P2 门禁四类核心样件对照",
                subtitle: "按钮 · 滑杆 · 开关 · 浮层（对比液态玻璃 / 混合新拟态 / 关闭阴影）",
                palette: p
            )

            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                // Card 1: Base-02 Action Buttons
                UIBaseGroup(
                    title: "样件 1 · Base-02 动作按钮",
                    subtitle: "烟熏墨主操作 / 凹凸受光实体 / 关闭阴影保留轮廓"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack(spacing: 8) {
                            UIBaseActionButton(
                                title: "立即应用",
                                systemImage: "checkmark",
                                variant: .prominent,
                                isBusy: demoButtonBusy
                            ) {
                                recordEvent("样件 A · 点击主操作按钮")
                            }
                            UIBaseActionButton(
                                title: "刷新状态",
                                systemImage: "arrow.clockwise",
                                variant: .standard,
                                usesFloatingMaterial: true
                            ) {
                                recordEvent("样件 A · 点击标准按钮")
                            }
                            UIBaseActionButton(
                                title: "轮廓",
                                variant: .outlined
                            ) {
                                recordEvent("样件 A · 点击轮廓按钮")
                            }
                        }

                        HStack(spacing: 8) {
                            UIBaseActionButton(
                                title: "解除配对",
                                systemImage: "trash",
                                variant: .destructive,
                                compact: true
                            ) {
                                recordEvent("样件 A · 点击破坏性按钮")
                            }
                            UIBaseActionButton(
                                title: demoButtonBusy ? "结束忙态" : "切换忙态",
                                variant: .outlined,
                                compact: true
                            ) {
                                demoButtonBusy.toggle()
                                recordEvent("样件 A · 按钮忙态 = \(demoButtonBusy)")
                            }
                            UIBaseActionButton(
                                title: "已禁用",
                                variant: .standard,
                                isDisabled: true,
                                compact: true
                            ) {
                                recordEvent("不应触发：禁用按钮")
                            }
                        }
                    }
                }

                // Card 2: Base-06 Range Sliders
                UIBaseGroup(
                    title: "样件 2 · Base-06 数值调节器",
                    subtitle: "区分有效值 0% / 未知（不伪造 0）/ 不支持，支持键盘与滚轮"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseRangeSlider(
                            label: "外接屏亮度",
                            reading: .value(demoSliderValue),
                            range: 0...100,
                            step: 1,
                            unit: "%",
                            onBegin: { v in recordEvent("样件 A · 滑杆开始拖动 (\(Int(v))%)") },
                            onPreview: { v in demoSliderValue = v },
                            onCommit: { v, reason in
                                demoSliderValue = v
                                recordEvent("样件 A · 滑杆提交 \(Int(v))% (\(reason.rawValue))")
                            }
                        )

                        HStack(spacing: 12) {
                            UIBaseRangeSlider(
                                label: "真实零值",
                                reading: .value(demoZeroSliderValue),
                                range: 0...100,
                                step: 5,
                                unit: "%",
                                showStepButtons: false,
                                onPreview: { v in demoZeroSliderValue = v },
                                onCommit: { v, reason in
                                    demoZeroSliderValue = v
                                    recordEvent("样件 A · 零值滑杆提交 \(Int(v))% (\(reason.rawValue))")
                                }
                            )

                            UIBaseRangeSlider(
                                label: "未知读数",
                                reading: .unknown,
                                showStepButtons: false
                            )
                        }
                    }
                }

                // Card 3: Base-04 Toggles
                UIBaseGroup(
                    title: "样件 3 · Base-04 开关",
                    subtitle: "确认值与意图回调严格分离（程序回填回调计数 +0）"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack(spacing: 14) {
                            VStack(alignment: .leading, spacing: 4) {
                                Text("主控开关")
                                    .font(p.captionFont)
                                    .foregroundStyle(p.secondary)
                                UIBaseToggle(
                                    value: demoToggleConfirmed,
                                    label: "主控开关",
                                    isPending: demoTogglePending,
                                    isFailed: demoToggleFailed,
                                    usePositiveTintWhenOn: true
                                ) { desired in
                                    demoToggleUserCallbacks += 1
                                    demoToggleFailed = false
                                    demoToggleConfirmed = desired
                                    recordEvent("样件 A · 用户触发开关 -> \(desired ? "开" : "关") (用户回调 #\(demoToggleUserCallbacks))")
                                }
                            }

                            VStack(alignment: .leading, spacing: 4) {
                                Text("禁用态")
                                    .font(p.captionFont)
                                    .foregroundStyle(p.secondary)
                                UIBaseToggle(value: true, label: "禁用开关", isDisabled: true) { _ in }
                            }

                            Spacer(minLength: 4)

                            VStack(alignment: .trailing, spacing: 4) {
                                Text("用户回调 \(demoToggleUserCallbacks) 次 · 外部回填 \(demoToggleSyncCount) 次")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .medium, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                                HStack(spacing: 6) {
                                    UIBaseActionButton(title: "程序回填翻转", variant: .outlined, compact: true) {
                                        demoToggleSyncCount += 1
                                        demoToggleConfirmed.toggle()
                                        recordEvent("样件 A · 程序外部回填 value=\(demoToggleConfirmed)（用户回调计数仍为 \(demoToggleUserCallbacks)）")
                                    }
                                    UIBaseActionButton(title: demoTogglePending ? "结束等待" : "等待", variant: .standard, compact: true) {
                                        demoTogglePending.toggle()
                                    }
                                    UIBaseActionButton(title: demoToggleFailed ? "清除失败" : "失败", variant: .destructive, compact: true) {
                                        demoToggleFailed.toggle()
                                    }
                                }
                            }
                        }
                    }
                }

                // Card 4: overlay Floating HUD & Transfer Capsule
                UIBaseGroup(
                    title: "样件 4 · overlay 悬浮胶囊与 HUD 浮层",
                    subtitle: "Liquid Glass 折射浮层 vs Hybrid Neumorphism 实心边缘"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        // Simulated Audio-09 Volume / Brightness HUD
                        HStack(spacing: 12) {
                            Image(systemName: "sun.max.fill")
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(p.ink)
                                .frame(width: 22)

                            VStack(alignment: .leading, spacing: 4) {
                                HStack {
                                    Text("Redmi G Pro 27U · 硬件亮度 HUD")
                                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold))
                                        .foregroundStyle(p.ink)
                                    Spacer()
                                    Text("\(Int(demoSliderValue.rounded()))%")
                                        .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 13, weightOverride: .semibold, forceTabular: true))
                                        .foregroundStyle(p.ink)
                                }
                                GeometryReader { g in
                                    ZStack(alignment: .leading) {
                                        Capsule().fill(p.tile)
                                        Capsule()
                                            .fill(p.ink)
                                            .frame(width: max(6, g.size.width * CGFloat(demoSliderValue / 100.0)))
                                    }
                                }
                                .frame(height: 5)
                            }
                        }
                        .padding(.horizontal, 14)
                        .padding(.vertical, 10)
                        .uiThemeFloatingSurface(
                            shape: Capsule(),
                            material: p.slots(for: .audio09).material ?? p.materialFloating,
                            isInteractive: false
                        )

                        // Simulated File-07 Transfer Capsule Overlay
                        HStack(spacing: 10) {
                            Image(systemName: "arrow.up.arrow.down.circle.fill")
                                .font(.system(size: 15, weight: .semibold))
                                .foregroundStyle(p.positive)
                            VStack(alignment: .leading, spacing: 1) {
                                Text("跨机文件传输胶囊（模拟浮层）")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                                    .foregroundStyle(p.ink)
                                Text("design-assets.zip · 42.8 / 64.0 MB · 118 MB/s")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .medium, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                            }
                            Spacer()
                            Text("67%")
                                .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 13, weightOverride: .semibold, forceTabular: true))
                                .foregroundStyle(p.positiveText)
                        }
                        .padding(.horizontal, 14)
                        .padding(.vertical, 9)
                        .uiThemeFloatingSurface(
                            shape: RoundedRectangle(cornerRadius: 16, style: .continuous),
                            material: p.slots(for: .file07).material ?? p.materialFloating,
                            isInteractive: false
                        )
                    }
                }
            }
        }
    }

    // MARK: - Section B: Complete Base-01 to Base-12 Interactive Library

    private func sectionBAllBaseComponents(palette p: UIThemePaletteBridge) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            sectionHeader(
                badge: "分区 B",
                title: "完整 Base-01–Base-12 原生基础组件库",
                subtitle: "全部消费 @Environment(\\.uiTheme) 与 snapshot.resolvedSlots，零硬编码蓝与 Emoji",
                palette: p
            )

            // Live event log strip
            HStack(alignment: .top, spacing: 10) {
                Image(systemName: "terminal")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(p.secondary)
                    .padding(.top, 2)

                VStack(alignment: .leading, spacing: 3) {
                    Text("实时交互事件日志（最新 4 条，累计 \(eventCounter) 次事件）")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                        .foregroundStyle(p.ink)
                    ForEach(Array(eventLog.prefix(4).enumerated()), id: \.offset) { idx, line in
                        Text(line)
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: idx == 0 ? .medium : .regular, forceTabular: true))
                            .foregroundStyle(idx == 0 ? p.ink : p.secondary)
                            .lineLimit(1)
                    }
                }

                Spacer(minLength: 6)

                UIBaseActionButton(title: "清空日志", variant: .outlined, compact: true) {
                    eventLog = ["日志已清空"]
                }
            }
            .padding(12)
            .background {
                RoundedRectangle(cornerRadius: 14, style: .continuous).fill(p.surface)
            }
            .overlay {
                RoundedRectangle(cornerRadius: 14, style: .continuous)
                    .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
            }

            // Base-01
            UIBaseGroup(
                title: "Base-01 · 内容分组（可折叠与空态演示）",
                subtitle: "内容表面保持不透明与平面清晰，容器不吞子控件点击",
                isCollapsible: true,
                isExpanded: $b01Expanded,
                isEmpty: b01Empty,
                emptyMessage: "空态示例：当前分组没有绑定的显示器设备。",
                trailing: {
                    UIBaseActionButton(
                        title: b01Empty ? "恢复内容" : "切换空态",
                        variant: .outlined,
                        compact: true
                    ) {
                        b01Empty.toggle()
                        recordEvent("Base-01 · 切换空态 = \(b01Empty)")
                    }
                }
            ) {
                Text("分组正文区域：内容卡采用 continuous 同心圆角、不透明 surface 填充与清晰轮廓，绝不施加毛玻璃或凹凸拟态阴影。")
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5))
                    .foregroundStyle(p.secondary)
            }

            // Base-02 & Base-03
            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                UIBaseGroup(
                    title: "Base-02 · 动作按钮",
                    subtitle: "四种变体 + 忙态/禁用态拦截（禁用态屏蔽悬停/按压覆盖）"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseFlowLayout(spacing: 8, lineSpacing: 8) {
                            UIBaseActionButton(
                                title: "主操作",
                                systemImage: "sparkles",
                                variant: .prominent,
                                isBusy: b02Busy,
                                isDisabled: b02Disabled
                            ) {
                                recordEvent("Base-02 · 主操作触发")
                            }
                            UIBaseActionButton(
                                title: "标准动作",
                                systemImage: "slider.horizontal.3",
                                variant: .standard,
                                isBusy: b02Busy,
                                isDisabled: b02Disabled
                            ) {
                                recordEvent("Base-02 · 标准动作触发")
                            }
                            UIBaseActionButton(
                                title: "轮廓动作",
                                variant: .outlined,
                                isBusy: b02Busy,
                                isDisabled: b02Disabled
                            ) {
                                recordEvent("Base-02 · 轮廓动作触发")
                            }
                            UIBaseActionButton(
                                title: "破坏性动作",
                                systemImage: "trash",
                                variant: .destructive,
                                isBusy: b02Busy,
                                isDisabled: b02Disabled
                            ) {
                                recordEvent("Base-02 · 破坏性动作触发")
                            }
                        }

                        HStack(spacing: 8) {
                            UIBaseActionButton(title: b02Busy ? "关闭忙态" : "模拟忙态", variant: .outlined, compact: true) {
                                b02Busy.toggle()
                                recordEvent("Base-02 · isBusy = \(b02Busy)")
                            }
                            UIBaseActionButton(title: b02Disabled ? "恢复启用" : "模拟禁用", variant: .outlined, compact: true) {
                                b02Disabled.toggle()
                                recordEvent("Base-02 · isDisabled = \(b02Disabled)")
                            }
                        }
                    }
                }

                UIBaseGroup(
                    title: "Base-03 · 设置行（尾控件优先）",
                    subtitle: "点按右侧开关绝不触发整行 onOpen（进入详情 \(b03OpenCount) · 开关 \(b03ToggleCount)）"
                ) {
                    VStack(spacing: 8) {
                        UIBaseSettingsRow(
                            title: "跨屏键鼠共享",
                            summary: "点按行文字或右箭头进入详情；点按右侧开关仅切开关",
                            systemImage: "cursorarrow.motionlines",
                            isNavigable: true,
                            onOpen: {
                                b03OpenCount += 1
                                recordEvent("Base-03 · 进入设置行详情 (#\(b03OpenCount))")
                            }
                        ) {
                            UIBaseToggle(value: b03RowToggleValue, label: "跨屏键鼠共享开关") { next in
                                b03ToggleCount += 1
                                b03RowToggleValue = next
                                recordEvent("Base-03 · 仅触发尾开关 -> \(next ? "开" : "关")（详情计数保持 \(b03OpenCount)）")
                            }
                        }

                        UIBaseSettingsRow(
                            title: "只读设备通道",
                            summary: "无导航箭头，仅展示静态状态与尾部动作",
                            systemImage: "cable.connector"
                        ) {
                            UIBaseActionButton(title: "重检", variant: .outlined, compact: true) {
                                recordEvent("Base-03 · 点击尾动作按钮「重检」")
                            }
                        }
                    }
                }
            }

            // Base-04 & Base-05
            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                UIBaseGroup(
                    title: "Base-04 · 开关状态矩阵",
                    subtitle: "用户意图回调 \(b04CallbackCount) 次；外部回填绝不反触发"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack(spacing: 14) {
                            UIBaseToggle(
                                value: b04Confirmed,
                                label: "剪贴板共享开关",
                                isPending: b04Pending,
                                isFailed: b04Failed
                            ) { next in
                                b04CallbackCount += 1
                                b04Failed = false
                                b04Confirmed = next
                                recordEvent("Base-04 · 用户请求切换 -> \(next ? "开" : "关") (第 \(b04CallbackCount) 次)")
                            }

                            Text(b04Confirmed ? "当前已确认：开启" : "当前已确认：关闭")
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .medium))
                                .foregroundStyle(p.ink)
                        }

                        UIBaseFlowLayout(spacing: 6, lineSpacing: 6) {
                            UIBaseActionButton(title: "外部程序回填", variant: .outlined, compact: true) {
                                b04Confirmed.toggle()
                                recordEvent("Base-04 · 程序回填 value=\(b04Confirmed)，回调计数仍为 \(b04CallbackCount)")
                            }
                            UIBaseActionButton(title: b04Pending ? "结束等待" : "模拟等待", variant: .standard, compact: true) {
                                b04Pending.toggle()
                            }
                            UIBaseActionButton(title: b04Failed ? "清除失败" : "模拟失败", variant: .destructive, compact: true) {
                                b04Failed.toggle()
                            }
                        }
                    }
                }

                UIBaseGroup(
                    title: "Base-05 · 选项组（单选胶囊 + 显式多选芯片）",
                    subtitle: "支持单项禁用（部分不可用态）与反相选中"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(id: "hdmi1", title: "HDMI 1"),
                                UIBaseOptionItem(id: "dp", title: "DP"),
                                UIBaseOptionItem(id: "usbc", title: "USB-C"),
                                UIBaseOptionItem(id: "hdmi2", title: "HDMI 2（离线）", isDisabled: true)
                            ],
                            mode: .single(selected: b05SingleChoice) { picked in
                                b05SingleChoice = picked
                                recordEvent("Base-05 单选 -> \(picked)")
                            }
                        )

                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(id: "text", title: "文本同步", systemImage: "doc.text"),
                                UIBaseOptionItem(id: "image", title: "图片同步", systemImage: "photo"),
                                UIBaseOptionItem(id: "file", title: "文件索引", systemImage: "folder"),
                                UIBaseOptionItem(id: "audio", title: "蓝牙直通（未授权）", systemImage: "wave.3.right", isDisabled: true)
                            ],
                            mode: .multi(selected: b05MultiChoice) { id, selected in
                                if selected {
                                    b05MultiChoice.insert(id)
                                } else {
                                    b05MultiChoice.remove(id)
                                }
                                recordEvent("Base-05 多选 \(id) -> \(selected ? "选中" : "取消")")
                            }
                        )
                    }
                }
            }

            // Base-06 & Base-11 side-by-side comparison!
            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                UIBaseGroup(
                    title: "Base-06 · 数值调节器",
                    subtitle: "拖动 / 滚轮 / 聚焦后方向键或 +/- 步进；绝不把未知渲染为 0"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(id: "value", title: "有效值"),
                                UIBaseOptionItem(id: "zero", title: "有效 0%"),
                                UIBaseOptionItem(id: "unknown", title: "未知"),
                                UIBaseOptionItem(id: "unsupported", title: "不支持")
                            ],
                            mode: .single(selected: b06Mode) { mode in
                                b06Mode = mode
                                if mode == "zero" { b06NumericValue = 0 }
                                if mode == "value" && b06NumericValue == 0 { b06NumericValue = 56 }
                                recordEvent("Base-06 切换读数状态 -> \(mode)")
                            },
                            height: 28
                        )

                        let currentReading: UITheme.BaseRangeValue = {
                            switch b06Mode {
                            case "unsupported": return .unsupported
                            case "unknown": return .unknown
                            case "zero": return .value(0)
                            default: return .value(b06NumericValue)
                            }
                        }()

                        UIBaseRangeSlider(
                            label: "背光亮度",
                            reading: currentReading,
                            range: 0...100,
                            step: 2,
                            unit: "%",
                            onBegin: { v in recordEvent("Base-06 begin: \(Int(v))%") },
                            onPreview: { v in
                                b06NumericValue = v
                                if b06Mode == "zero" && v > 0 { b06Mode = "value" }
                            },
                            onCommit: { v, reason in
                                b06NumericValue = v
                                if b06Mode == "zero" && v > 0 { b06Mode = "value" }
                                recordEvent("Base-06 commit: \(Int(v))% (\(reason.rawValue))")
                            }
                        )
                    }
                }

                UIBaseGroup(
                    title: "Base-11 · 进度指示器（严格平面，严禁凹凸拟态）",
                    subtitle: "只读线性条，与左侧可拖动滑杆 Base-06 明确可区分；未知总量不伪造百分比"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(id: "indeterminate", title: "不定"),
                                UIBaseOptionItem(id: "determinate", title: "确定"),
                                UIBaseOptionItem(id: "paused", title: "暂停"),
                                UIBaseOptionItem(id: "verifying", title: "校验"),
                                UIBaseOptionItem(id: "completed", title: "完成"),
                                UIBaseOptionItem(id: "failed", title: "失败")
                            ],
                            mode: .single(selected: b11PhaseChoice) { phase in
                                b11PhaseChoice = phase
                                recordEvent("Base-11 切换阶段 -> \(phase)")
                            },
                            height: 28
                        )

                        let phase: UIBaseProgressIndicator.Phase = {
                            switch b11PhaseChoice {
                            case "indeterminate": return .indeterminate
                            case "paused": return .paused(0.42)
                            case "verifying": return .verifying
                            case "completed": return .completed
                            case "failed": return .failed
                            default: return .determinate(b11DeterminateValue)
                            }
                        }()

                        UIBaseProgressIndicator(
                            title: "固件与主题资源包同步",
                            phase: phase,
                            completedAmount: b11PhaseChoice == "indeterminate" ? "18.4" : (b11PhaseChoice == "completed" ? "64.0" : "41.0"),
                            totalAmount: b11PhaseChoice == "indeterminate" ? nil : "64.0",
                            unit: "MB",
                            detail: b11PhaseChoice == "failed" ? "SHA-256 校验未通过，已保留原文件" : "只读进度反馈，不可拖动"
                        )
                    }
                }
            }

            // Base-07 & Base-08
            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                UIBaseGroup(
                    title: "Base-07 · 编辑字段（常规 + 安全密码）",
                    subtitle: "保留原生输入法与 ⌘C/⌘V 编辑菜单，错误态保留原因说明",
                    trailing: {
                        UIBaseActionButton(
                            title: b07ShowError ? "清除校验错" : "模拟校验错",
                            variant: .outlined,
                            compact: true
                        ) {
                            b07ShowError.toggle()
                        }
                    }
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseTextField(
                            label: "显示器自定义名称",
                            text: $b07NameText,
                            placeholder: "例如：主桌 Redmi 27U",
                            helperText: "仅用于界面显示，不影响设备稳定身份 ID。",
                            errorText: b07ShowError ? "名称不可包含尖括号或保留控制字符，请修改后重试。" : nil,
                            onSubmit: {
                                recordEvent("Base-07 · 提交名称：\(b07NameText)")
                            }
                        )

                        UIBaseTextField(
                            label: "蓝牙配对凭据（敏感输入）",
                            text: $b07PinText,
                            placeholder: "请输入 6 位配对码",
                            helperText: "使用原生 SecureField，主题层绝不接触明文凭据。",
                            isSecure: true
                        )
                    }
                }

                UIBaseGroup(
                    title: "Base-08 · 快捷键录制器",
                    subtitle: "支持真实按键捕获、单次 Esc 立即取消（不截断紧急收回）、冲突检测"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseShortcutRecorder(
                            label: "跨屏焦点锁定快捷键",
                            shortcut: b08Shortcut,
                            defaultShortcut: UIBaseShortcut(keyDisplay: "K", modifiers: ["⌘", "⇧"]),
                            reservedConflicts: [
                                UIBaseShortcut(keyDisplay: "Q", modifiers: ["⌘"]): "系统退出应用",
                                UIBaseShortcut(keyDisplay: ",", modifiers: ["⌘"]): "应用设置快捷键"
                            ],
                            onBind: { captured in
                                b08Shortcut = captured
                                recordEvent("Base-08 · 绑定新快捷键：\(captured.summary)")
                            },
                            onClear: {
                                b08Shortcut = nil
                                recordEvent("Base-08 · 已清除快捷键绑定")
                            },
                            onRestoreDefault: {
                                b08Shortcut = UIBaseShortcut(keyDisplay: "K", modifiers: ["⌘", "⇧"])
                                recordEvent("Base-08 · 已还原默认快捷键 ⌘ ⇧ K")
                            },
                            onCancel: {
                                recordEvent("Base-08 · 已取消录制（单次 Esc 不截断紧急收回）")
                            }
                        )

                        Text("演示提示：进入监听态后可按 ⌘ , 触发内置冲突提醒，或按单次 Esc 立即取消。")
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                    }
                }
            }

            // Base-09
            UIBaseGroup(
                title: "Base-09 · 状态与数值读数（只读）",
                subtitle: "等宽数字（monospacedDigit）+ 图形符号与文字双表达，绝不单靠颜色"
            ) {
                LazyVGrid(
                    columns: [
                        GridItem(.flexible(), spacing: 10),
                        GridItem(.flexible(), spacing: 10),
                        GridItem(.flexible(), spacing: 10),
                        GridItem(.flexible(), spacing: 10),
                        GridItem(.flexible(), spacing: 10)
                    ],
                    spacing: 10
                ) {
                    UIBaseStatusReadout(title: "常规读数", valueText: "72", unit: "%", status: .normal, reason: "硬件 DDC 实测")
                    UIBaseStatusReadout(title: "往返延迟", valueText: "1.4", unit: "ms", status: .positive, reason: "局域网直连健康")
                    UIBaseStatusReadout(title: "对比度", valueText: "--", status: .unknown, reason: "尚未读回有效值")
                    UIBaseStatusReadout(title: "上次快照", valueText: "68", unit: "%", status: .stale, reason: "5 分钟前读数")
                    UIBaseStatusReadout(title: "无线 ADB", valueText: "离线", status: .error, reason: "5555 端口超时")
                }
            }

            // Base-10 & Base-12
            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: p.spaceCard),
                    GridItem(.flexible(), spacing: p.spaceCard)
                ],
                spacing: p.spaceCard
            ) {
                UIBaseGroup(
                    title: "Base-10 · 行内提示与空态（五态演示）",
                    subtitle: "加载 / 空 / 离线 / 可恢复 / 受限，不抢焦点"
                ) {
                    VStack(alignment: .leading, spacing: 10) {
                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(id: "loading", title: "加载"),
                                UIBaseOptionItem(id: "empty", title: "空态"),
                                UIBaseOptionItem(id: "offline", title: "离线"),
                                UIBaseOptionItem(id: "recoverable", title: "可恢复"),
                                UIBaseOptionItem(id: "restricted", title: "受限")
                            ],
                            mode: .single(selected: b10NoticeKind) { kind in
                                b10NoticeKind = kind
                                b10Dismissed = false
                            },
                            height: 28
                        )

                        if b10Dismissed {
                            UIBaseActionButton(title: "重新显示行内提示", variant: .outlined, compact: true) {
                                b10Dismissed = false
                            }
                        } else {
                            let noticeConfig: (UIBaseInlineNotice.Kind, String, String, String?, String?) = {
                                switch b10NoticeKind {
                                case "loading":
                                    return (.loading, "正在探测外接显示器能力", "正在通过原生通道读取亮度与输入源支持项。", nil, nil)
                                case "empty":
                                    return (.empty, "尚未发现局域网主机", "确保对端已启动 MiDisplay 并处于同一局域网。", "重新扫描", nil)
                                case "offline":
                                    return (.offline, "对端主机当前离线", "已保留设备身份与信任记录，恢复在线后将自动重连。", "立即重试", "查看诊断")
                                case "restricted":
                                    return (.restricted, "缺少「设备控制和数据访问」权限", "跨屏键鼠需要系统授权；请在系统设置开启后点击复查。", "前往系统设置", "复查权限")
                                default:
                                    return (.recoverable, "检测到 1 台软关闭屏幕可恢复", "点击下方按钮可立即重新启用被软断开的外接显示器。", "全部恢复", "稍后处理")
                                }
                            }()

                            UIBaseInlineNotice(
                                kind: noticeConfig.0,
                                title: noticeConfig.1,
                                reason: noticeConfig.2,
                                primaryActionTitle: noticeConfig.3,
                                onPrimaryAction: noticeConfig.3 != nil ? {
                                    recordEvent("Base-10 · 主操作：\(noticeConfig.3 ?? "")")
                                } : nil,
                                secondaryActionTitle: noticeConfig.4,
                                onSecondaryAction: noticeConfig.4 != nil ? {
                                    recordEvent("Base-10 · 次操作：\(noticeConfig.4 ?? "")")
                                } : nil,
                                onDismiss: {
                                    b10Dismissed = true
                                    recordEvent("Base-10 · 关闭行内提示")
                                }
                            )
                        }
                    }
                }

                UIBaseGroup(
                    title: "Base-12 · 确认与选择器触发器",
                    subtitle: "应用内风险说明 + 系统原生 NSAlert（对话框外观完全交由系统）",
                    trailing: {
                        UIBaseActionButton(
                            title: b12Status == .staleTarget ? "恢复就绪" : "模拟目标过期",
                            variant: .outlined,
                            compact: true
                        ) {
                            b12Status = (b12Status == .staleTarget) ? .ready : .staleTarget
                            recordEvent("Base-12 · 目标状态 -> \(b12Status == .staleTarget ? "staleTarget" : "ready")")
                        }
                    }
                ) {
                    UIBaseConfirmationTrigger(
                        title: "移除历史配对主机",
                        riskDescription: "移除后将撤销此主机的免确认连接信任，再次连接需重新配对确认。",
                        targetLabel: "Win-Workstation (192.168.1.42)",
                        actionTitle: "移除记录",
                        isDestructive: true,
                        status: b12Status,
                        alertTitle: "确认移除历史配对主机？",
                        alertMessage: "这是 P2 隔离预览模式下的原生 NSAlert 演示，不会修改任何真实配对记录。",
                        onConfirm: {
                            b12Status = .ready
                            recordEvent("Base-12 · 原生 NSAlert 用户确认（隔离演示，零业务副作用）")
                        },
                        onCancel: {
                            b12Status = .cancelled
                            recordEvent("Base-12 · 原生 NSAlert 用户取消")
                        }
                    )
                }
            }
        }
    }

    // MARK: - Section C: D14 Forward-Looking core-rs Read-Only Slots

    private func sectionCD14ForwardSlots(palette p: UIThemePaletteBridge) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            sectionHeader(
                badge: "分区 C",
                title: "D14 远期 core-rs 只读状态插槽预览",
                subtitle: "多节点 Peer（N ≥ 2）· M7 同步音频延迟与蓝牙校准 · Phase 5 Agent 会话",
                palette: p
            )

            UIBaseGroup(
                title: "只读状态徽章行（UIThemeD14BadgeRow）",
                subtitle: "严格单色 + 语义色（positive/warning/error）与等宽数字，零写入副作用",
                trailing: {
                    UIBaseOptionGroup(
                        items: [
                            UIBaseOptionItem(id: "healthy", title: "多机健康"),
                            UIBaseOptionItem(id: "warning", title: "重连/待审"),
                            UIBaseOptionItem(id: "blocked", title: "受阻告警")
                        ],
                        mode: .single(selected: d14Scenario) { scenario in
                            d14Scenario = scenario
                            recordEvent("分区 C · 切换 D14 只读样例 -> \(scenario)")
                        },
                        height: 28
                    )
                    .frame(width: 240)
                }
            ) {
                let sample = d14SampleData(for: d14Scenario)
                UIThemeD14BadgeRow(
                    peers: sample.peers,
                    audioSync: sample.audio,
                    agentSession: sample.agent
                )
            }
        }
    }

    private func d14SampleData(for scenario: String) -> (
        peers: [UITheme.PeerNodeBadge],
        audio: UITheme.AudioSyncBadge,
        agent: UITheme.AgentSessionBadge
    ) {
        switch scenario {
        case "warning":
            return (
                peers: [
                    UITheme.PeerNodeBadge(peerId: "mac-studio", displayName: "Mac Studio", status: .online, rttMs: 2),
                    UITheme.PeerNodeBadge(peerId: "win-desk", displayName: "Win Desk", status: .reconnecting, rttMs: nil),
                    UITheme.PeerNodeBadge(peerId: "mbp-14", displayName: "MacBook Pro", status: .offline, rttMs: nil)
                ],
                audio: UITheme.AudioSyncBadge(mode: .sync, delayMs: 38, bluetoothCalibrated: false),
                agent: UITheme.AgentSessionBadge(sessionId: "ag-042", state: .awaitingReview, summary: "等待用户确认音频路由方案")
            )
        case "blocked":
            return (
                peers: [
                    UITheme.PeerNodeBadge(peerId: "mac-studio", displayName: "Mac Studio", status: .online, rttMs: 3),
                    UITheme.PeerNodeBadge(peerId: "win-desk", displayName: "Win Desk", status: .offline, rttMs: nil)
                ],
                audio: UITheme.AudioSyncBadge(mode: .solo, delayMs: 0, bluetoothCalibrated: true),
                agent: UITheme.AgentSessionBadge(sessionId: "ag-099", state: .blocked, summary: "受阻：等待辅助功能授权")
            )
        default:
            return (
                peers: [
                    UITheme.PeerNodeBadge(peerId: "mac-studio", displayName: "Mac Studio", status: .online, rttMs: 1),
                    UITheme.PeerNodeBadge(peerId: "win-desk", displayName: "Win Workstation", status: .online, rttMs: 2),
                    UITheme.PeerNodeBadge(peerId: "mbp-14", displayName: "MacBook Air", status: .offline, rttMs: nil)
                ],
                audio: UITheme.AudioSyncBadge(mode: .sync, delayMs: 12, bluetoothCalibrated: true),
                agent: UITheme.AgentSessionBadge(sessionId: "ag-018", state: .running, summary: "正在同步双端显示布局")
            )
        }
    }

    // MARK: - Helpers

    private func sectionHeader(
        badge: String,
        title: String,
        subtitle: String,
        palette p: UIThemePaletteBridge
    ) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 10) {
            Text(badge)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                .foregroundStyle(p.onSelected)
                .padding(.horizontal, 8)
                .padding(.vertical, 3)
                .background { Capsule().fill(p.selected) }

            Text(title)
                .font(p.sectionFont)
                .foregroundStyle(p.ink)

            Text(subtitle)
                .font(p.captionFont)
                .foregroundStyle(p.secondary)
                .lineLimit(1)
        }
        .accessibilityElement(children: .combine)
        .accessibilityAddTraits(.isHeader)
    }

    private func recordEvent(_ message: String) {
        eventCounter += 1
        let stamped = "#\(eventCounter)  \(message)"
        eventLog.insert(stamped, at: 0)
        if eventLog.count > 20 {
            eventLog.removeLast(eventLog.count - 20)
        }
    }
}
