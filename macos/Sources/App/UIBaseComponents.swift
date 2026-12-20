import SwiftUI
import AppKit

// MARK: - Shared Wrapping Flow Layout (macOS 13+)

struct UIBaseFlowLayout: Layout {
    var spacing: CGFloat = 8
    var lineSpacing: CGFloat = 8

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let maxWidth = proposal.width ?? .infinity
        var currentX: CGFloat = 0
        var currentY: CGFloat = 0
        var rowHeight: CGFloat = 0
        var totalWidth: CGFloat = 0

        for subview in subviews {
            let size = subview.sizeThatFits(.unspecified)
            if currentX > 0 && currentX + size.width > maxWidth {
                currentX = 0
                currentY += rowHeight + lineSpacing
                rowHeight = 0
            }
            currentX += size.width
            totalWidth = max(totalWidth, currentX)
            currentX += spacing
            rowHeight = max(rowHeight, size.height)
        }
        return CGSize(width: totalWidth, height: currentY + rowHeight)
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        var currentX = bounds.minX
        var currentY = bounds.minY
        var rowHeight: CGFloat = 0

        for subview in subviews {
            let size = subview.sizeThatFits(.unspecified)
            if currentX > bounds.minX && currentX + size.width > bounds.maxX {
                currentX = bounds.minX
                currentY += rowHeight + lineSpacing
                rowHeight = 0
            }
            subview.place(
                at: CGPoint(x: currentX, y: currentY),
                proposal: ProposedViewSize(width: size.width, height: size.height)
            )
            currentX += size.width + spacing
            rowHeight = max(rowHeight, size.height)
        }
    }
}

// MARK: - Base-01 · Content Group (内容分组)

private struct QuickPanelDensityKey: EnvironmentKey {
    static let defaultValue = false
}

extension EnvironmentValues {
    var quickPanelDensity: Bool {
        get { self[QuickPanelDensityKey.self] }
        set { self[QuickPanelDensityKey.self] = newValue }
    }
}

struct UIBaseGroup<Trailing: View, Content: View>: View {
    let title: String
    var subtitle: String? = nil
    var isCollapsible: Bool = false
    var isExpanded: Binding<Bool>? = nil
    var isEmpty: Bool = false
    var emptyMessage: String = "暂无可显示的项目"
    @ViewBuilder let trailing: () -> Trailing
    @ViewBuilder let content: () -> Content

    @Environment(\.uiTheme) private var theme
    @State private var localExpanded: Bool = true
    @Environment(\.quickPanelDensity) private var isQuickPanel

    private var expandedValue: Bool {
        isExpanded?.wrappedValue ?? localExpanded
    }

    private func toggleExpanded() {
        let next = !expandedValue
        if let anim = theme.palette.transitionAnimation {
            withAnimation(anim) {
                if let binding = isExpanded {
                    binding.wrappedValue = next
                } else {
                    localExpanded = next
                }
            }
        } else {
            if let binding = isExpanded {
                binding.wrappedValue = next
            } else {
                localExpanded = next
            }
        }
    }

    var body: some View {
        let p = theme.palette
        let slots = p.slots(for: .base01)
        let cardRadius = CGFloat(slots.radius ?? Double(p.radiusCard))
        let cardFill = slots.fill?.swiftUIColor ?? p.surface
        let titleColor = (slots.text?.swiftUIColor ?? p.ink).opacity(p.isHighContrast ? 1 : 0.88)
        let detailColor = slots.detail?.swiftUIColor ?? p.secondary
        let borderColor = p.isHighContrast || p.suppressShadows
            ? p.effectiveContourColor
            : (slots.line?.swiftUIColor ?? p.line)
        let basePadding = CGFloat(slots.gap ?? Double(p.spaceCard))
        let cardPadding = isQuickPanel ? min(14, basePadding) : basePadding

        VStack(alignment: .leading, spacing: isQuickPanel ? 7 : p.spaceRow) {
            HStack(alignment: .center, spacing: p.spaceInline) {
                if isCollapsible {
                    Button(action: toggleExpanded) {
                        HStack(spacing: 7) {
                            Image(systemName: expandedValue ? "chevron.down" : "chevron.right")
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(detailColor)
                                .frame(width: 14)

                            VStack(alignment: .leading, spacing: 2) {
                                Text(title)
                                    .font(p.snapshot.common.typeSection.swiftUIFont(sizeOverride: isQuickPanel ? 14 : 16, weightOverride: .semibold))
                                    .foregroundStyle(titleColor)
                                if let subtitle, !subtitle.isEmpty {
                                    Text(subtitle)
                                        .font(p.captionFont)
                                        .foregroundStyle(detailColor)
                                }
                            }
                        }
                        .contentShape(Rectangle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("\(title)，\(expandedValue ? "已展开" : "已折叠")")
                    .accessibilityHint("点按切换展开或收起")
                } else {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(title)
                            .font(p.snapshot.common.typeSection.swiftUIFont(sizeOverride: isQuickPanel ? 14 : 16, weightOverride: .semibold))
                            .foregroundStyle(titleColor)
                        if let subtitle, !subtitle.isEmpty {
                            Text(subtitle)
                                .font(p.captionFont)
                                .foregroundStyle(detailColor)
                        }
                    }
                    .accessibilityElement(children: .combine)
                    .accessibilityAddTraits(.isHeader)
                }

                Spacer(minLength: 8)
                trailing()
            }

            if !isCollapsible || expandedValue {
                if isEmpty {
                    HStack(spacing: 8) {
                        Image(systemName: "tray")
                            .font(.system(size: 13, weight: .medium))
                            .foregroundStyle(detailColor)
                        Text(emptyMessage)
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13))
                            .foregroundStyle(detailColor)
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(12)
                    .background {
                        RoundedRectangle(
                            cornerRadius: max(6, p.concentricRadius(outer: cardRadius, inset: cardPadding)),
                            style: .continuous
                        )
                        .fill(p.tile)
                    }
                } else {
                    content()
                }
            }
        }
        .padding(cardPadding)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            // Content layer is strictly opaque & flat (never glass, never neumorphic bulge)
            RoundedRectangle(cornerRadius: cardRadius, style: .continuous)
                .fill(cardFill)
        }
        .overlay {
            if p.isHybridNeumorphism || p.isHighContrast || p.suppressShadows || p.reduceTransparency {
                RoundedRectangle(cornerRadius: cardRadius, style: .continuous)
                    .strokeBorder(borderColor, lineWidth: p.effectiveContourWidth)
            } else {
                RoundedRectangle(cornerRadius: cardRadius, style: .continuous)
                    .strokeBorder(
                        LinearGradient(
                            colors: [
                                p.rim.opacity(p.isDark ? 0.55 : 0.90),
                                borderColor
                            ],
                            startPoint: .top,
                            endPoint: .bottom
                        ),
                        lineWidth: p.effectiveContourWidth
                    )
            }
        }
        .shadow(
            color: (p.shadowsEnabled && !p.isHybridNeumorphism && !p.reduceTransparency) ? p.shadow : .clear,
            radius: (p.shadowsEnabled && !p.isHybridNeumorphism && !p.reduceTransparency) ? 14 : 0,
            x: 0,
            y: (p.shadowsEnabled && !p.isHybridNeumorphism && !p.reduceTransparency) ? 6 : 0
        )
    }
}

extension UIBaseGroup where Trailing == EmptyView {
    init(
        title: String,
        subtitle: String? = nil,
        isCollapsible: Bool = false,
        isExpanded: Binding<Bool>? = nil,
        isEmpty: Bool = false,
        emptyMessage: String = "暂无可显示的项目",
        @ViewBuilder content: @escaping () -> Content
    ) {
        self.title = title
        self.subtitle = subtitle
        self.isCollapsible = isCollapsible
        self.isExpanded = isExpanded
        self.isEmpty = isEmpty
        self.emptyMessage = emptyMessage
        self.trailing = { EmptyView() }
        self.content = content
    }
}

// MARK: - Base-02 · Action Button (动作按钮)

struct UIBaseActionButton: View {
    enum Variant: Equatable {
        case standard
        case outlined
        case prominent
        case destructive
    }

    let title: String
    var systemImage: String? = nil
    var variant: Variant = .standard
    var isBusy: Bool = false
    var isDisabled: Bool = false
    var usesFloatingMaterial: Bool = false
    var compact: Bool = false
    var iconOnly: Bool = false
    var accessibilityHintText: String? = nil
    let action: () -> Void

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @State private var isHovering: Bool = false

    private var canInteract: Bool {
        !isDisabled && !isBusy
    }

    var body: some View {
        let p = theme.palette
        Button {
            guard canInteract else { return }
            action()
        } label: {
            Text(title) // Label rendered inside style for press state visibility
        }
        .buttonStyle(
            UIBaseActionButtonStyle(
                title: title,
                systemImage: systemImage,
                variant: variant,
                isBusy: isBusy,
                isDisabled: isDisabled,
                isHovering: canInteract ? isHovering : false,
                usesFloatingMaterial: usesFloatingMaterial,
                compact: compact,
                iconOnly: iconOnly && systemImage != nil
            )
        )
        .disabled(!canInteract)
        .focusable(canInteract)
        .focused($isFocused)
        .uiThemeFocusRing(isFocused: isFocused && canInteract, isCapsule: true)
        .onHover { hovering in
            isHovering = canInteract ? hovering : false
        }
        .onChange(of: canInteract) { enabled in
            if !enabled {
                isHovering = false
                isFocused = false
            }
        }
        .accessibilityLabel(title)
        .accessibilityValue(isBusy ? "处理中" : (isDisabled ? "不可用" : ""))
        .accessibilityHint(accessibilityHintText ?? "")
        .accessibilityAddTraits(.isButton)
        .animation(p.feedbackAnimation, value: isHovering)
    }
}

private struct UIBaseActionButtonStyle: ButtonStyle {
    let title: String
    let systemImage: String?
    let variant: UIBaseActionButton.Variant
    let isBusy: Bool
    let isDisabled: Bool
    let isHovering: Bool
    let usesFloatingMaterial: Bool
    let compact: Bool
    let iconOnly: Bool

    @Environment(\.uiTheme) private var theme

    func makeBody(configuration: Configuration) -> some View {
        let p = theme.palette
        let effectivePressed = (!isDisabled && !isBusy) ? configuration.isPressed : false
        let effectiveHover = (!isDisabled && !isBusy) ? isHovering : false

        var states: Set<UITheme.ControlState> = []
        if isDisabled {
            states.insert(.disabled)
        } else {
            if effectiveHover { states.insert(.hover) }
            if effectivePressed { states.insert(.pressed) }
        }
        if isBusy { states.insert(.busy) }
        if variant == .prominent { states.insert(.selected) }
        if variant == .destructive { states.insert(.error) }

        let slots = p.slots(for: .base02, states: states)
        let height: CGFloat = iconOnly ? 36 : (compact ? 28 : 34)
        let hPadding: CGFloat = iconOnly ? 0 : (compact ? 11 : 15)

        let foregroundColor: Color = {
            switch variant {
            case .prominent:
                return slots.text?.swiftUIColor ?? p.onSelected
            case .destructive:
                return slots.text?.swiftUIColor ?? p.errorText
            case .standard, .outlined:
                return slots.text?.swiftUIColor ?? p.ink
            }
        }()

        let labelContent = HStack(spacing: compact ? 5 : 6) {
            if isBusy {
                ProgressView()
                    .controlSize(.small)
                    .scaleEffect(0.75)
                    .frame(width: 13, height: 13)
            } else if let systemImage {
                Image(systemName: systemImage)
                    .font(.system(size: iconOnly ? 19 : (compact ? 15 : 17), weight: iconOnly ? .medium : .semibold))
            }
            if !iconOnly {
                Text(title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(
                        sizeOverride: compact ? 12 : 13,
                        weightOverride: variant == .prominent ? .semibold : .medium
                    ))
                    .lineLimit(1)
            }
        }
        .foregroundStyle(foregroundColor)
        .padding(.horizontal, hPadding)
        .frame(width: iconOnly ? height : nil, height: height)
        .contentShape(Capsule())

        return Group {
            switch variant {
            case .prominent:
                labelContent
                    .uiThemeFloatingSurface(
                        shape: Capsule(),
                        material: p.materialPrimary,
                        isProminent: true,
                        isPressed: effectivePressed,
                        isHovering: effectiveHover,
                        isInteractive: !isDisabled && !isBusy
                    )
            case .outlined:
                let showNeumorphic = p.neumorphicReliefEnabled && !isDisabled
                labelContent
                    .background {
                        Capsule()
                            .fill(effectivePressed ? p.tile : (effectiveHover ? p.hover : (showNeumorphic ? p.canvas : Color.clear)))
                    }
                    .overlay {
                        if showNeumorphic {
                            Capsule()
                                .stroke(
                                    LinearGradient(
                                        colors: effectivePressed
                                            ? [p.shadow.opacity(0.65), p.rim.opacity(0.75)]
                                            : [p.rim, p.shadow.opacity(0.28)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ),
                                    lineWidth: 1.1
                                )
                                .clipShape(Capsule())
                        }
                    }
                    .overlay {
                        UIThemePillOutline(lineWidth: max(1.0, p.effectiveContourWidth))
                            .stroke(
                                p.isHighContrast ? p.ink : p.ink.opacity(p.isDark ? 0.34 : 0.28),
                                lineWidth: max(1.0, p.effectiveContourWidth)
                            )
                    }
                    .shadow(
                        color: (showNeumorphic && !effectivePressed) ? p.shadow.opacity(0.65) : .clear,
                        radius: (showNeumorphic && !effectivePressed) ? 4 : 0,
                        x: (showNeumorphic && !effectivePressed) ? 1.5 : 0,
                        y: (showNeumorphic && !effectivePressed) ? 2 : 0
                    )
            case .destructive:
                let showNeumorphic = p.neumorphicReliefEnabled && !isDisabled
                labelContent
                    .background {
                        Capsule()
                            .fill(effectivePressed ? p.errorWash.opacity(1.5) : (effectiveHover ? p.errorWash : p.surface))
                    }
                    .overlay {
                        if showNeumorphic && !effectivePressed {
                            Capsule()
                                .stroke(
                                    LinearGradient(
                                        colors: [p.rim.opacity(0.85), p.shadow.opacity(0.25)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ),
                                    lineWidth: 1.0
                                )
                                .clipShape(Capsule())
                        }
                    }
                    .overlay {
                        Capsule()
                            .strokeBorder(p.error.opacity(p.isHighContrast ? 0.95 : 0.55), lineWidth: max(1.0, p.effectiveContourWidth))
                    }
                    .shadow(
                        color: (showNeumorphic && !effectivePressed) ? p.shadow.opacity(0.65) : .clear,
                        radius: (showNeumorphic && !effectivePressed) ? 4 : 0,
                        x: (showNeumorphic && !effectivePressed) ? 2 : 0,
                        y: (showNeumorphic && !effectivePressed) ? 2 : 0
                    )
            case .standard:
                let resolvedMaterial: UITheme.MaterialKind = usesFloatingMaterial
                    ? (slots.material ?? p.materialFloating)
                    : (p.isHybridNeumorphism ? .solid : (slots.material ?? .solid))
                let customFill: Color? = {
                    if resolvedMaterial == .solid && !p.isHybridNeumorphism {
                        if effectivePressed { return p.tile }
                        if effectiveHover { return p.hover }
                        return slots.fill?.swiftUIColor ?? p.tile
                    }
                    return nil
                }()
                labelContent
                    .uiThemeFloatingSurface(
                        shape: Capsule(),
                        material: resolvedMaterial,
                        isProminent: false,
                        isPressed: effectivePressed,
                        isHovering: effectiveHover,
                        isInteractive: !isDisabled && !isBusy,
                        customFill: customFill
                    )
            }
        }
        .opacity(isDisabled ? 0.46 : (isBusy ? 0.80 : 1.0))
        .scaleEffect(effectivePressed && !p.reduceMotion ? 0.985 : 1.0)
        .animation(p.feedbackAnimation, value: effectivePressed)
    }
}

// MARK: - Base-03 · Settings Row (设置行)

struct UIBaseSettingsRow<Trailing: View>: View {
    let title: String
    var summary: String? = nil
    var systemImage: String? = nil
    var isNavigable: Bool = false
    var onOpen: (() -> Void)? = nil
    @ViewBuilder let trailing: () -> Trailing

    @Environment(\.uiTheme) private var theme
    @State private var isHoveringRow: Bool = false

    private var canNavigate: Bool {
        isNavigable && onOpen != nil
    }

    var body: some View {
        let p = theme.palette
        let slots = p.slots(for: .base03, states: (isHoveringRow && canNavigate) ? [.hover] : [])
        let titleColor = (slots.text?.swiftUIColor ?? p.ink).opacity(p.isHighContrast ? 1 : 0.88)
        let detailColor = slots.detail?.swiftUIColor ?? p.secondary
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        HStack(spacing: p.spaceRow) {
            // Leading interactive region triggers navigation; trailing sibling controls NEVER trigger onOpen.
            if canNavigate, let openAction = onOpen {
                Button(action: openAction) {
                    leadingInfo(palette: p, titleColor: titleColor, detailColor: detailColor)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel(summary.map { "\(title)，\($0)" } ?? title)
                .accessibilityHint("点按进入详情")
            } else {
                leadingInfo(palette: p, titleColor: titleColor, detailColor: detailColor)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }

            // Trailing controls sit outside the row button so their clicks are exclusively handled first.
            trailing()

            if canNavigate, let openAction = onOpen {
                Button(action: openAction) {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(detailColor)
                        .frame(width: 20, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("打开 \(title)")
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 10)
        .background {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .fill(isHoveringRow && canNavigate ? p.hover : p.tile.opacity(0.65))
        }
        .overlay {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
        .onHover { isHoveringRow = $0 }
        .animation(p.feedbackAnimation, value: isHoveringRow)
    }

    @ViewBuilder
    private func leadingInfo(
        palette p: UIThemePaletteBridge,
        titleColor: Color,
        detailColor: Color
    ) -> some View {
        HStack(spacing: p.spaceRow) {
            if let systemImage {
                RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                    .fill(p.surface)
                    .frame(width: 32, height: 32)
                    .overlay {
                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                            .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }
                    .overlay {
                        Image(systemName: systemImage)
                            .font(.system(size: 18, weight: .medium))
                            .foregroundStyle(titleColor)
                    }
                    .accessibilityHidden(true)
            }

            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .medium))
                    .foregroundStyle(titleColor)
                    .lineLimit(1)
                if let summary, !summary.isEmpty {
                    Text(summary)
                        .font(p.captionFont)
                        .foregroundStyle(detailColor)
                        .lineLimit(2)
                }
            }
        }
    }
}

extension UIBaseSettingsRow where Trailing == EmptyView {
    init(
        title: String,
        summary: String? = nil,
        systemImage: String? = nil,
        isNavigable: Bool = false,
        onOpen: (() -> Void)? = nil
    ) {
        self.title = title
        self.summary = summary
        self.systemImage = systemImage
        self.isNavigable = isNavigable
        self.onOpen = onOpen
        self.trailing = { EmptyView() }
    }
}

// MARK: - Base-04 · Toggle (开关 — 严格分离已确认值与用户意图回调)

struct UIBaseToggle: View {
    /// Confirmed value from state owner. Programmatic updates NEVER fire `onRequestChange`.
    let value: Bool
    var label: String = "开关"
    var isPending: Bool = false
    var isFailed: Bool = false
    var isDisabled: Bool = false
    var usePositiveTintWhenOn: Bool = false
    let onRequestChange: (Bool) -> Void

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @State private var isHovering: Bool = false

    private var canInteract: Bool {
        !isDisabled && !isPending
    }

    var body: some View {
        let p = theme.palette
        let states: Set<UITheme.ControlState> = {
            var s: Set<UITheme.ControlState> = []
            if isDisabled {
                s.insert(.disabled)
            } else if isHovering {
                s.insert(.hover)
            }
            if isPending { s.insert(.busy) }
            if isFailed { s.insert(.error) }
            return s
        }()

        let slots = p.slots(for: .base04, states: states)
        let offTrack = slots.track?.swiftUIColor ?? p.tile
        let onTrack: Color = usePositiveTintWhenOn ? p.positive : p.selected
        let trackFill = value ? onTrack : offTrack
        let knobFill: Color = value ? (usePositiveTintWhenOn ? Color.white : p.onSelected) : p.surface
        let borderColor: Color = isFailed
            ? p.error
            : (p.isHighContrast || p.suppressShadows ? p.effectiveContourColor : (slots.line?.swiftUIColor ?? p.line))
        let showNeumorphic = p.neumorphicReliefEnabled

        HStack(spacing: 6) {
            if isFailed {
                Image(systemName: "exclamationmark.circle.fill")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.error)
                    .help("状态同步失败，请重试")
            }

            Button {
                guard canInteract else { return }
                onRequestChange(!value)
            } label: {
                ZStack {
                    // Track
                    Capsule()
                        .fill(trackFill)
                        .overlay {
                            // Subtle inner recess in Hybrid Neumorphism when shadows are enabled
                            if showNeumorphic && !value {
                                Capsule()
                                    .stroke(
                                        LinearGradient(
                                            colors: [p.shadow.opacity(0.68), p.rim.opacity(0.85)],
                                            startPoint: .topLeading,
                                            endPoint: .bottomTrailing
                                        ),
                                        lineWidth: 2.2
                                    )
                                    .clipShape(Capsule())
                            }
                        }
                        .overlay {
                            Capsule()
                                .strokeBorder(
                                    borderColor,
                                    lineWidth: isFailed ? max(1.5, p.effectiveContourWidth) : max(0.85, p.effectiveContourWidth)
                                )
                        }

                    // Geometric position cues so ON/OFF remains unmistakable without color or shadows
                    HStack {
                        Capsule()
                            .fill((usePositiveTintWhenOn ? Color.white : p.onSelected).opacity(value ? 0.85 : 0))
                            .frame(width: 1.8, height: 8)
                            .padding(.leading, 9)
                        Spacer()
                        Circle()
                            .stroke(p.secondary.opacity(value ? 0 : 0.65), lineWidth: 1.2)
                            .frame(width: 6, height: 6)
                            .padding(.trailing, 8)
                    }

                    // Thumb
                    HStack {
                        if value { Spacer(minLength: 0) }
                        Circle()
                            .fill(knobFill)
                            .frame(width: 20, height: 20)
                            .overlay {
                                Circle()
                                    .strokeBorder(
                                        p.isHighContrast || p.suppressShadows
                                            ? p.ink.opacity(0.55)
                                            : (showNeumorphic ? p.rim : p.line),
                                        lineWidth: p.isHighContrast || p.suppressShadows ? 1.2 : 0.75
                                    )
                            }
                            .overlay {
                                if isPending {
                                    ProgressView()
                                        .controlSize(.mini)
                                        .scaleEffect(0.62)
                                }
                            }
                            .shadow(
                                color: p.shadowsEnabled ? p.shadow.opacity(p.isDark ? 0.9 : 1.0) : .clear,
                                radius: p.shadowsEnabled ? 2.5 : 0,
                                x: showNeumorphic ? 1.0 : 0,
                                y: p.shadowsEnabled ? 1.5 : 0
                            )
                            .padding(3)
                        if !value { Spacer(minLength: 0) }
                    }
                }
                .frame(width: 46, height: 26)
                .frame(height: 32)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .disabled(!canInteract)
            .focusable(canInteract)
            .focused($isFocused)
            .uiThemeFocusRing(isFocused: isFocused && canInteract, isCapsule: true)
            .onHover { hovering in
                isHovering = canInteract ? hovering : false
            }
            .opacity(isDisabled && !p.isHighContrast ? 0.45 : 1.0)
            .animation(p.feedbackAnimation, value: value)
            .accessibilityRepresentation {
                Toggle(label, isOn: Binding(
                    get: { value },
                    set: { next in
                        guard canInteract, next != value else { return }
                        onRequestChange(next)
                    }
                ))
                .toggleStyle(.switch)
                .disabled(!canInteract)
                .accessibilityValue(
                    isPending ? "等待确认，当前\(value ? "已开启" : "已关闭")" :
                    (isFailed ? "设置失败，当前\(value ? "已开启" : "已关闭")" : (value ? "已开启" : "已关闭"))
                )
            }
        }
    }
}

// MARK: - Base-05 · Option Group (选项组 — 单选分段胶囊 / 显式多选芯片组)

struct UIBaseOptionItem<ID: Hashable>: Identifiable, Equatable {
    let id: ID
    let title: String
    var systemImage: String? = nil
    var isDisabled: Bool = false
}

struct UIBaseOptionGroup<ID: Hashable>: View {
    enum Mode {
        case single(selected: ID, onSelect: (ID) -> Void)
        case multi(selected: Set<ID>, onToggle: (ID, Bool) -> Void)
    }

    let items: [UIBaseOptionItem<ID>]
    let mode: Mode
    var usesFloatingMaterial: Bool = false
    var height: CGFloat = 34

    @Environment(\.uiTheme) private var theme
    @State private var hoveredID: ID? = nil
    @FocusState private var focusedID: ID?

    var body: some View {
        switch mode {
        case .single(let selected, let onSelect):
            singleSelectView(selected: selected, onSelect: onSelect)
        case .multi(let selected, let onToggle):
            multiSelectView(selected: selected, onToggle: onToggle)
        }
    }

    // Moving focus must not switch inputs until activation.
    private func moveFocus(from id: ID, direction: MoveCommandDirection) {
        let enabled = items.filter { !$0.isDisabled }
        guard let index = enabled.firstIndex(where: { $0.id == id }) else { return }
        let delta: Int
        switch direction {
        case .left, .up: delta = -1
        case .right, .down: delta = 1
        default: return
        }
        focusedID = enabled[(index + delta + enabled.count) % enabled.count].id
    }

    private func singleSelectView(selected: ID, onSelect: @escaping (ID) -> Void) -> some View {
        let p = theme.palette
        let inset: CGFloat = 3
        let showNeumorphic = p.neumorphicReliefEnabled

        return HStack(spacing: 3) {
            ForEach(items) { item in
                let isSelected = item.id == selected
                let isHovering = hoveredID == item.id && !item.isDisabled
                let states: Set<UITheme.ControlState> = {
                    var s: Set<UITheme.ControlState> = []
                    if item.isDisabled {
                        s.insert(.disabled)
                    } else if isHovering {
                        s.insert(.hover)
                    }
                    if isSelected { s.insert(.selected) }
                    return s
                }()
                let slots = p.slots(for: .base05, states: states)
                let textColor: Color = isSelected
                    ? (slots.text?.swiftUIColor ?? p.onSelected)
                    : (item.isDisabled ? p.muted : p.secondary)
                let fillColor: Color = isSelected
                    ? (slots.fill?.swiftUIColor ?? p.selected)
                    : (isHovering ? p.hover : Color.clear)

                Button {
                    guard !item.isDisabled, !isSelected else { return }
                    onSelect(item.id)
                } label: {
                    HStack(spacing: 5) {
                        if let icon = item.systemImage {
                            Image(systemName: icon)
                                .font(.system(size: 17, weight: isSelected ? .semibold : .medium))
                        }
                        Text(item.title)
                            .font(p.snapshot.common.typeBody.swiftUIFont(
                                sizeOverride: 12.5,
                                weightOverride: isSelected ? .semibold : .medium
                            ))
                            .lineLimit(1)
                    }
                    .foregroundStyle(textColor.opacity(isSelected || p.isHighContrast ? 1 : 0.86))
                    .padding(.horizontal, 12)
                    .frame(maxWidth: .infinity)
                    .frame(height: height - inset * 2)
                    .background {
                        Capsule()
                            .fill(fillColor)
                            .overlay {
                                if isSelected && (p.isHighContrast || p.suppressShadows || p.reduceTransparency) {
                                    Capsule().strokeBorder(p.ink, lineWidth: 1.2)
                                } else if isSelected && showNeumorphic {
                                    Capsule().strokeBorder(p.rim.opacity(0.45), lineWidth: 0.9)
                                }
                            }
                            .shadow(
                                color: (isSelected && showNeumorphic) ? p.shadow.opacity(0.75) : .clear,
                                radius: (isSelected && showNeumorphic) ? 3 : 0,
                                x: (isSelected && showNeumorphic) ? 1 : 0,
                                y: (isSelected && showNeumorphic) ? 1.5 : 0
                            )
                    }
                    .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .disabled(item.isDisabled)
                .focusable(!item.isDisabled)
                .focused($focusedID, equals: item.id)
                .onMoveCommand { moveFocus(from: item.id, direction: $0) }
                .uiThemeFocusRing(isFocused: focusedID == item.id && !item.isDisabled, isCapsule: true)
                .opacity(item.isDisabled ? 0.45 : 1.0)
                .onHover { hovering in
                    hoveredID = hovering ? item.id : (hoveredID == item.id ? nil : hoveredID)
                }
                .accessibilityLabel(item.title)
                .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
                .animation(p.feedbackAnimation, value: isSelected)
            }
        }
        .padding(inset)
        .frame(height: height)
        .background {
            if usesFloatingMaterial && p.allowsNativeGlass && !p.isHybridNeumorphism {
                Color.clear
            } else {
                Capsule()
                    .fill(p.tile)
                    .overlay {
                        if showNeumorphic {
                            Capsule()
                                .stroke(
                                    LinearGradient(
                                        colors: [p.shadow.opacity(0.60), p.rim.opacity(0.85)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ),
                                    lineWidth: 1.8
                                )
                                .clipShape(Capsule())
                        }
                    }
                    .overlay {
                        Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }
            }
        }
        .modifier(
            ConditionalFloatingCapsuleModifier(
                enabled: usesFloatingMaterial && p.allowsNativeGlass && !p.isHybridNeumorphism
            )
        )
    }

    private func multiSelectView(
        selected: Set<ID>,
        onToggle: @escaping (ID, Bool) -> Void
    ) -> some View {
        let p = theme.palette
        let baseSlots = p.slots(for: .base05)
        let gap = CGFloat(baseSlots.gap ?? Double(p.spaceInline))

        return UIBaseFlowLayout(spacing: gap, lineSpacing: gap) {
            ForEach(items) { item in
                let isSelected = selected.contains(item.id)
                let isHovering = hoveredID == item.id && !item.isDisabled
                let states: Set<UITheme.ControlState> = {
                    var s: Set<UITheme.ControlState> = []
                    if item.isDisabled {
                        s.insert(.disabled)
                    } else if isHovering {
                        s.insert(.hover)
                    }
                    if isSelected { s.insert(.selected) }
                    return s
                }()
                let slots = p.slots(for: .base05, states: states)

                let chipFill = isSelected
                    ? (slots.fill?.swiftUIColor ?? p.selected)
                    : (isHovering ? p.hover : (p.isHybridNeumorphism ? p.canvas : p.tile))
                let chipText = isSelected
                    ? (slots.text?.swiftUIColor ?? p.onSelected)
                    : (item.isDisabled ? p.muted : p.ink)

                Button {
                    guard !item.isDisabled else { return }
                    onToggle(item.id, !isSelected)
                } label: {
                    HStack(spacing: 5) {
                        Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                            .font(.system(size: 12, weight: .semibold))
                        if let icon = item.systemImage {
                            Image(systemName: icon)
                                .font(.system(size: 16, weight: .medium))
                        }
                        Text(item.title)
                            .font(p.snapshot.common.typeBody.swiftUIFont(
                                sizeOverride: 12.5,
                                weightOverride: isSelected ? .semibold : .medium
                            ))
                            .lineLimit(1)
                    }
                    .foregroundStyle(chipText)
                    .padding(.horizontal, 11)
                    .padding(.vertical, 6)
                    .background {
                        Capsule().fill(chipFill)
                    }
                    .overlay {
                        if p.neumorphicReliefEnabled && !isSelected && !item.isDisabled {
                            Capsule()
                                .stroke(
                                    LinearGradient(
                                        colors: [p.rim, p.shadow.opacity(0.28)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ),
                                    lineWidth: 1.0
                                )
                                .clipShape(Capsule())
                        }
                    }
                    .overlay {
                        Capsule()
                            .strokeBorder(
                                isSelected ? p.selected : p.effectiveContourColor,
                                lineWidth: isSelected ? max(1.0, p.effectiveContourWidth) : p.effectiveContourWidth
                            )
                    }
                    .shadow(
                        color: (p.neumorphicReliefEnabled && !isSelected && !item.isDisabled)
                            ? p.shadow.opacity(0.65)
                            : .clear,
                        radius: 3.5,
                        x: 1.5,
                        y: 2
                    )
                    .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .disabled(item.isDisabled)
                .focusable(!item.isDisabled)
                .focused($focusedID, equals: item.id)
                .onMoveCommand { moveFocus(from: item.id, direction: $0) }
                .uiThemeFocusRing(isFocused: focusedID == item.id && !item.isDisabled, isCapsule: true)
                .opacity(item.isDisabled ? 0.45 : 1.0)
                .onHover { hovering in
                    hoveredID = hovering ? item.id : (hoveredID == item.id ? nil : hoveredID)
                }
                .accessibilityLabel(item.title)
                .accessibilityValue(isSelected ? "已选中" : "未选中")
                .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
                .animation(p.feedbackAnimation, value: isSelected)
            }
        }
    }
}

private struct ConditionalFloatingCapsuleModifier: ViewModifier {
    let enabled: Bool

    @ViewBuilder
    func body(content: Content) -> some View {
        if enabled {
            content.uiThemeFloatingSurface(
                shape: Capsule(),
                material: .glass,
                isInteractive: false
            )
        } else {
            content
        }
    }
}

// MARK: - Base-06 · Range Slider (数值调节器 — 严格区分 .unsupported / .unknown / .value(0))

struct UIBaseRangeSlider: View {
    let label: String
    let reading: UITheme.BaseRangeValue
    var range: ClosedRange<Double> = 0...100
    var step: Double = 1
    var unit: String = "%"
    var isDisabled: Bool = false
    var scrollWheelEnabled: Bool = true
    var showStepButtons: Bool = true
    var onBegin: ((Double) -> Void)? = nil
    var onPreview: ((Double) -> Void)? = nil
    var onCommit: ((Double, UITheme.RangeEndReason) -> Void)? = nil

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool
    @GestureState private var isDragGestureActive: Bool = false
    @State private var isDragging: Bool = false
    @State private var draftValue: Double? = nil
    @State private var isScrollEditing: Bool = false
    @State private var scrollCommitWorkItem: DispatchWorkItem? = nil

    private var effectiveNumericValue: Double? {
        if isDragging || isScrollEditing, let draft = draftValue {
            return draft
        }
        if case .value(let v) = reading {
            return v
        }
        return nil
    }

    private var isInteractive: Bool {
        guard !isDisabled else { return false }
        if case .value = reading { return true }
        return false
    }

    private var normalizedFraction: CGFloat? {
        guard let v = effectiveNumericValue else { return nil }
        let span = range.upperBound - range.lowerBound
        guard span > 0 else { return 0 }
        return CGFloat(min(max((v - range.lowerBound) / span, 0), 1))
    }

    private var readoutText: String {
        switch reading {
        case .unsupported:
            return "不支持"
        case .unknown:
            return "--"
        case .value:
            guard let v = effectiveNumericValue else { return "--" }
            if step >= 1 {
                return "\(Int(v.rounded()))\(unit)"
            }
            return String(format: "%.1f%@", v, unit)
        }
    }

    private var statusTag: String? {
        switch reading {
        case .unsupported: return "设备不支持此调节项"
        case .unknown: return "未知（尚未读回有效值）"
        case .value: return nil
        }
    }

    var body: some View {
        let p = theme.palette
        let states: Set<UITheme.ControlState> = {
            var s: Set<UITheme.ControlState> = []
            if !isInteractive { s.insert(.disabled) }
            if isDragging { s.insert(.dragging) }
            return s
        }()

        let slots = p.slots(for: .base06, states: states)
        let trackColor = slots.track?.swiftUIColor ?? p.tile
        let indicatorColor = slots.indicator?.swiftUIColor ?? p.ink
        let textColor = slots.text?.swiftUIColor ?? p.ink
        let showNeumorphic = p.neumorphicReliefEnabled

        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .firstTextBaseline, spacing: 8) {
                Text(label)
                    .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .medium))
                    .foregroundStyle(isInteractive ? textColor : p.secondary)

                if let statusTag {
                    Text(statusTag)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                }

                Spacer(minLength: 6)

                if showStepButtons {
                    HStack(spacing: 4) {
                        stepButton(symbol: "minus", accessibility: "减少 \(label)", deltaSteps: -1, palette: p)
                        Text(readoutText)
                            .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 15, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(isInteractive ? textColor : p.secondary)
                            .frame(minWidth: 44, alignment: .trailing)
                        stepButton(symbol: "plus", accessibility: "增加 \(label)", deltaSteps: 1, palette: p)
                    }
                } else {
                    Text(readoutText)
                        .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 15, weightOverride: .semibold, forceTabular: true))
                        .foregroundStyle(isInteractive ? textColor : p.secondary)
                }
            }

            GeometryReader { geo in
                let trackHeight: CGFloat = p.isHybridNeumorphism ? 8 : 6
                let thumbSize: CGFloat = isDragging ? 20 : 18
                let usableWidth = max(1, geo.size.width - thumbSize)
                let thumbX: CGFloat? = normalizedFraction.map { thumbSize / 2 + usableWidth * $0 }

                ZStack(alignment: .leading) {
                    // Track (recessed under Hybrid Neumorphism when shadows are enabled; crisp border when off)
                    Capsule()
                        .fill(trackColor)
                        .overlay {
                            if showNeumorphic {
                                Capsule()
                                    .stroke(
                                        LinearGradient(
                                            colors: [p.shadow.opacity(0.70), p.rim.opacity(0.90)],
                                            startPoint: .top,
                                            endPoint: .bottom
                                        ),
                                        lineWidth: 1.8
                                    )
                                    .clipShape(Capsule())
                            }
                        }
                        .overlay {
                            Capsule()
                                .strokeBorder(
                                    p.effectiveContourColor,
                                    lineWidth: max(0.75, p.effectiveContourWidth)
                                )
                        }
                        .frame(height: trackHeight)

                    // Only render active fill & thumb when reading is a real .value(...)! Never fake 0 for .unknown!
                    if let thumbX {
                        Capsule()
                            .fill(isInteractive ? indicatorColor : p.muted)
                            .frame(width: max(trackHeight, thumbX), height: trackHeight)

                        Circle()
                            .fill(p.isDark && isInteractive ? p.ink : p.surface)
                            .frame(width: thumbSize, height: thumbSize)
                            .overlay {
                                if showNeumorphic {
                                    Circle()
                                        .strokeBorder(
                                            LinearGradient(
                                                colors: [p.rim, p.shadow.opacity(0.45)],
                                                startPoint: .topLeading,
                                                endPoint: .bottomTrailing
                                            ),
                                            lineWidth: 1.2
                                        )
                                }
                            }
                            .overlay {
                                Circle()
                                    .strokeBorder(
                                        p.isHighContrast || p.suppressShadows
                                            ? p.ink
                                            : (p.isDark ? p.canvas : p.ink).opacity(isInteractive ? 0.35 : 0.12),
                                        lineWidth: p.isHighContrast || p.suppressShadows ? 1.5 : 0.85
                                    )
                            }
                            .shadow(
                                color: (showNeumorphic && isInteractive) ? p.rim.opacity(p.isDark ? 0.28 : 0.85) : .clear,
                                radius: 2.5,
                                x: -1.5,
                                y: -1.5
                            )
                            .shadow(
                                color: (p.shadowsEnabled && isInteractive) ? p.shadow.opacity(1.1) : .clear,
                                radius: showNeumorphic ? 4.5 : 3,
                                x: showNeumorphic ? 2 : 0,
                                y: showNeumorphic ? 2.5 : 1.5
                            )
                            .position(x: thumbX, y: geo.size.height / 2)
                    } else if case .unknown = reading {
                        // Subtle dashed center marker clarifying unknown state (distinct from 0%)
                        HStack(spacing: 4) {
                            Spacer()
                            ForEach(0..<3, id: \.self) { _ in
                                Circle()
                                    .fill(p.secondary.opacity(0.45))
                                    .frame(width: 3, height: 3)
                            }
                            Spacer()
                        }
                    }
                }
                .background {
                    if scrollWheelEnabled {
                        UIBaseSliderScrollBridge(
                            isEnabled: isInteractive,
                            isDragging: isDragging,
                            onStep: handleScrollStep
                        )
                    }
                }
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(minimumDistance: 0)
                        .updating($isDragGestureActive) { _, state, _ in
                            state = true
                        }
                        .onChanged { gesture in
                            guard isInteractive else { return }
                            cancelScrollDebounce()
                            let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                            let raw = range.lowerBound + Double(ratio) * (range.upperBound - range.lowerBound)
                            let snapped = clampAndSnap(raw)
                            if !isDragging {
                                isDragging = true
                                draftValue = snapped
                                if isScrollEditing {
                                    isScrollEditing = false
                                } else {
                                    onBegin?(snapped)
                                }
                            } else {
                                draftValue = snapped
                            }
                            onPreview?(snapped)
                        }
                        .onEnded { _ in
                            guard isDragging else { return }
                            let finalVal = draftValue ?? effectiveNumericValue ?? range.lowerBound
                            isDragging = false
                            draftValue = nil
                            onCommit?(finalVal, .pointerUp)
                        }
                )
            }
            .frame(height: 26)
            .focusable(isInteractive)
            .focused($isFocused)
            .uiThemeFocusRing(isFocused: isFocused && isInteractive, cornerRadius: 8)
            .onMoveCommand { direction in
                guard isInteractive else { return }
                switch direction {
                case .left, .down:
                    performKeyboardStep(deltaSteps: -1)
                case .right, .up:
                    performKeyboardStep(deltaSteps: 1)
                @unknown default:
                    break
                }
            }
            .accessibilityElement(children: .ignore)
            .accessibilityLabel(label)
            .accessibilityValue(readoutText)
            .accessibilityAdjustableAction { direction in
                guard isInteractive else { return }
                switch direction {
                case .increment: performKeyboardStep(deltaSteps: 1)
                case .decrement: performKeyboardStep(deltaSteps: -1)
                @unknown default: break
                }
            }
        }
        .opacity(isDisabled ? 0.50 : 1.0)
        .onChange(of: reading) { newReading in
            if case .value = newReading {
                return
            }
            abortActiveInteraction(reason: .cancelled)
        }
        .onChange(of: isDisabled) { disabled in
            if disabled {
                abortActiveInteraction(reason: .captureLost)
            }
        }
        .onChange(of: isDragGestureActive) { active in
            if !active && isDragging {
                abortActiveInteraction(reason: .captureLost)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { _ in
            if isDragging || isScrollEditing {
                abortActiveInteraction(reason: .captureLost)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didResignActiveNotification)) { _ in
            if isDragging || isScrollEditing {
                abortActiveInteraction(reason: .captureLost)
            }
        }
        .onDisappear {
            abortActiveInteraction(reason: .captureLost)
        }
    }

    private func stepButton(
        symbol: String,
        accessibility: String,
        deltaSteps: Int,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let showNeumorphic = p.neumorphicReliefEnabled && isInteractive
        return Button {
            performKeyboardStep(deltaSteps: deltaSteps)
        } label: {
            Image(systemName: symbol)
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(isInteractive ? p.ink : p.muted)
                .frame(width: 22, height: 22)
                .background {
                    Circle().fill(showNeumorphic ? p.canvas : p.tile)
                }
                .overlay {
                    if showNeumorphic {
                        Circle().strokeBorder(p.rim.opacity(0.75), lineWidth: 0.9)
                    }
                }
                .overlay {
                    Circle().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                }
                .shadow(
                    color: showNeumorphic ? p.shadow.opacity(0.65) : .clear,
                    radius: showNeumorphic ? 2.5 : 0,
                    x: showNeumorphic ? 1 : 0,
                    y: showNeumorphic ? 1.5 : 0
                )
        }
        .buttonStyle(.plain)
        .disabled(!isInteractive)
        .accessibilityLabel(accessibility)
    }

    private func clampAndSnap(_ raw: Double) -> Double {
        let clamped = min(max(raw, range.lowerBound), range.upperBound)
        guard step > 0 else { return clamped }
        let steps = ((clamped - range.lowerBound) / step).rounded()
        let snapped = range.lowerBound + steps * step
        return min(max(snapped, range.lowerBound), range.upperBound)
    }

    private func performKeyboardStep(deltaSteps: Int) {
        guard isInteractive, let current = effectiveNumericValue else { return }
        let effectiveStep = step > 0 ? step : 1.0
        let next = clampAndSnap(current + Double(deltaSteps) * effectiveStep)
        guard next != current else { return }
        onCommit?(next, .keyboard)
    }

    private func handleScrollStep(_ deltaSteps: Double) {
        guard isInteractive, !isDragging, deltaSteps != 0, let current = effectiveNumericValue else { return }
        let effectiveStep = step > 0 ? step : 1.0
        let next = clampAndSnap(current + deltaSteps * effectiveStep)
        guard next != current else { return }

        if !isScrollEditing {
            isScrollEditing = true
            draftValue = next
            onBegin?(current)
        } else {
            draftValue = next
        }
        onPreview?(next)

        scrollCommitWorkItem?.cancel()
        let work = DispatchWorkItem {
            guard isScrollEditing else { return }
            let finalVal = draftValue ?? next
            isScrollEditing = false
            draftValue = nil
            scrollCommitWorkItem = nil
            onCommit?(finalVal, .pointerUp)
        }
        scrollCommitWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work)
    }

    private func cancelScrollDebounce() {
        scrollCommitWorkItem?.cancel()
        scrollCommitWorkItem = nil
    }

    private func abortActiveInteraction(reason: UITheme.RangeEndReason) {
        cancelScrollDebounce()
        if isDragging || isScrollEditing {
            let last = draftValue ?? effectiveNumericValue ?? range.lowerBound
            isDragging = false
            isScrollEditing = false
            draftValue = nil
            onCommit?(last, reason)
        }
    }
}

private struct UIBaseSliderScrollBridge: NSViewRepresentable {
    let isEnabled: Bool
    let isDragging: Bool
    let onStep: (Double) -> Void

    func makeNSView(context: Context) -> UIBaseSliderScrollNSView {
        let view = UIBaseSliderScrollNSView()
        view.isInteractionEnabled = isEnabled
        view.isDragging = isDragging
        view.onStep = onStep
        return view
    }

    func updateNSView(_ nsView: UIBaseSliderScrollNSView, context: Context) {
        nsView.isInteractionEnabled = isEnabled
        nsView.isDragging = isDragging
        nsView.onStep = onStep
    }

    static func dismantleNSView(_ nsView: UIBaseSliderScrollNSView, coordinator: ()) {
        nsView.tearDownMonitor()
    }
}

private final class UIBaseSliderScrollNSView: NSView {
    var isInteractionEnabled = false
    var isDragging = false
    var onStep: ((Double) -> Void)?

    private var scrollMonitor: Any?
    private var preciseAccumulator: CGFloat = 0
    private var lastPreciseUptime: TimeInterval = 0

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        if window != nil {
            installMonitorIfNeeded()
        } else {
            tearDownMonitor()
        }
    }

    override func viewWillMove(toWindow newWindow: NSWindow?) {
        if newWindow == nil {
            tearDownMonitor()
        }
        super.viewWillMove(toWindow: newWindow)
    }

    deinit {
        if let scrollMonitor {
            NSEvent.removeMonitor(scrollMonitor)
        }
    }

    func tearDownMonitor() {
        if let scrollMonitor {
            NSEvent.removeMonitor(scrollMonitor)
            self.scrollMonitor = nil
        }
        preciseAccumulator = 0
    }

    private func installMonitorIfNeeded() {
        guard scrollMonitor == nil else { return }
        scrollMonitor = NSEvent.addLocalMonitorForEvents(matching: .scrollWheel) { [weak self] event in
            guard let self else { return event }
            return self.handleScroll(event)
        }
    }

    private func handleScroll(_ event: NSEvent) -> NSEvent? {
        guard isInteractionEnabled,
              !isDragging,
              let window,
              event.window === window,
              !isHiddenOrHasHiddenAncestor else {
            return event
        }
        let local = convert(event.locationInWindow, from: nil)
        guard bounds.contains(local) else { return event }
        if event.phase == .ended || event.phase == .cancelled {
            preciseAccumulator = 0
            return event
        }
        if event.momentumPhase != [] { return event }

        let dx = event.scrollingDeltaX
        let dy = event.scrollingDeltaY
        let absX = abs(dx)
        let absY = abs(dy)
        guard absX > 0.001 || absY > 0.001 else { return event }

        let isVerticalDominant = absY >= absX
        if isVerticalDominant {
            let threshold: CGFloat = event.hasPreciseScrollingDeltas ? 28 : 10
            if absY >= threshold && absY > absX * 1.5 {
                preciseAccumulator = 0
                return event
            }
        }

        let directional: CGFloat = isVerticalDominant
            ? (event.isDirectionInvertedFromDevice ? -dy : dy)
            : (event.isDirectionInvertedFromDevice ? dx : -dx)

        if event.hasPreciseScrollingDeltas {
            let now = ProcessInfo.processInfo.systemUptime
            if event.phase == .began || now - lastPreciseUptime > 0.25 {
                preciseAccumulator = 0
            }
            lastPreciseUptime = now
            preciseAccumulator += directional
            let steps = Int((preciseAccumulator / 8.0).rounded(.towardZero))
            if steps != 0 {
                preciseAccumulator -= CGFloat(steps) * 8.0
                onStep?(Double(steps))
            }
            return nil
        } else {
            preciseAccumulator = 0
            let stepSize: Double = event.modifierFlags.contains(.shift) ? 1.0 : 2.0
            onStep?((directional > 0 ? 1.0 : -1.0) * stepSize)
            return nil
        }
    }
}

// MARK: - Base-07 · Text Field (编辑字段 — 支持常规输入与敏感密码输入)

struct UIBaseTextField: View {
    let label: String
    @Binding var text: String
    var placeholder: String = ""
    var helperText: String? = nil
    var errorText: String? = nil
    var isSecure: Bool = false
    var isDisabled: Bool = false
    var onSubmit: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme
    @FocusState private var isFocused: Bool

    private var hasError: Bool {
        if let errorText, !errorText.isEmpty { return true }
        return false
    }

    var body: some View {
        let p = theme.palette
        let states: Set<UITheme.ControlState> = {
            var s: Set<UITheme.ControlState> = []
            if isDisabled { s.insert(.disabled) }
            if hasError { s.insert(.error) }
            return s
        }()

        let slots = p.slots(for: .base07, states: states)
        let fieldFill = p.isHybridNeumorphism ? p.tile : (slots.fill?.swiftUIColor ?? p.surface)
        let textColor = hasError ? p.ink : (slots.text?.swiftUIColor ?? p.ink)
        let borderColor: Color = hasError
            ? p.error
            : (isFocused ? p.focus : p.effectiveContourColor)
        let borderWidth: CGFloat = hasError ? max(1.5, p.effectiveContourWidth) : (isFocused ? p.strokeFocus : max(0.85, p.effectiveContourWidth))

        VStack(alignment: .leading, spacing: 5) {
            HStack(spacing: 6) {
                Text(label)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                    .foregroundStyle(p.ink)
                if isSecure {
                    Image(systemName: "lock")
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(p.secondary)
                        .accessibilityLabel("敏感输入")
                }
            }

            Group {
                if isSecure {
                    SecureField(placeholder, text: $text)
                } else {
                    TextField(placeholder, text: $text)
                }
            }
            .textFieldStyle(.plain)
            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5))
            .foregroundStyle(textColor)
            .disabled(isDisabled)
            .focused($isFocused)
            .onSubmit {
                onSubmit?()
            }
            .padding(.horizontal, 11)
            .padding(.vertical, 8)
            .background {
                RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)
                    .fill(fieldFill)
            }
            .overlay {
                RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)
                    .strokeBorder(borderColor, lineWidth: borderWidth)
            }
            .uiThemeFocusRing(isFocused: isFocused && !isDisabled, cornerRadius: p.radiusWell + 2)
            .opacity(isDisabled ? 0.50 : 1.0)

            if let errorText, !errorText.isEmpty {
                HStack(spacing: 5) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(p.error)
                    Text(errorText)
                        .font(p.captionFont)
                        .foregroundStyle(p.errorText)
                }
                .accessibilityElement(children: .combine)
            } else if let helperText, !helperText.isEmpty {
                Text(helperText)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }
        }
    }
}

// MARK: - Base-08 · Shortcut Recorder (快捷键录制器 — Esc 取消不截断紧急收回)

struct UIBaseShortcut: Equatable, Hashable {
    let keyDisplay: String
    let modifiers: [String]

    var displayTokens: [String] { modifiers + [keyDisplay] }
    var summary: String { displayTokens.joined(separator: " ") }
}

@MainActor
private final class UIBaseShortcutMonitorController: ObservableObject {
    @Published private(set) var isRecording: Bool = false
    private var keyMonitor: Any?

    func start(
        onEscape: @escaping () -> Void,
        onCapture: @escaping (UIBaseShortcut) -> Void
    ) {
        stop()
        isRecording = true
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, self.isRecording else { return event }
            let flags = event.modifierFlags.intersection([.command, .option, .control, .shift])

            // Single Esc immediately cancels recording and leaves event unconsumed so emergency recall stays intact.
            if event.keyCode == 53 && flags.isEmpty {
                self.stop()
                onEscape()
                return event
            }

            guard let keyDisplay = Self.keyDisplay(for: event) else {
                return nil
            }
            let isFunctionKey = Self.isFunctionKeyCode(event.keyCode)
            // Require at least one modifier unless a function key (F1-F12) is pressed.
            guard !flags.isEmpty || isFunctionKey else {
                return nil
            }

            var mods: [String] = []
            if flags.contains(.control) { mods.append("⌃") }
            if flags.contains(.option) { mods.append("⌥") }
            if flags.contains(.shift) { mods.append("⇧") }
            if flags.contains(.command) { mods.append("⌘") }

            let captured = UIBaseShortcut(keyDisplay: keyDisplay, modifiers: mods)
            self.stop()
            onCapture(captured)
            return nil
        }
    }

    func stop() {
        if let keyMonitor {
            NSEvent.removeMonitor(keyMonitor)
            self.keyMonitor = nil
        }
        if isRecording {
            isRecording = false
        }
    }

    deinit {
        if let keyMonitor {
            NSEvent.removeMonitor(keyMonitor)
        }
    }

    private static func isFunctionKeyCode(_ keyCode: UInt16) -> Bool {
        let fnCodes: Set<UInt16> = [122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111]
        return fnCodes.contains(keyCode)
    }

    private static func keyDisplay(for event: NSEvent) -> String? {
        switch event.keyCode {
        case 36: return "↩"
        case 48: return "⇥"
        case 49: return "Space"
        case 51: return "⌫"
        case 123: return "←"
        case 124: return "→"
        case 125: return "↓"
        case 126: return "↑"
        case 122: return "F1"
        case 120: return "F2"
        case 99: return "F3"
        case 118: return "F4"
        case 96: return "F5"
        case 97: return "F6"
        case 98: return "F7"
        case 100: return "F8"
        case 101: return "F9"
        case 109: return "F10"
        case 103: return "F11"
        case 111: return "F12"
        default:
            guard let chars = event.charactersIgnoringModifiers?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !chars.isEmpty else {
                return nil
            }
            return chars.uppercased()
        }
    }
}

struct UIBaseShortcutRecorder: View {
    let label: String
    let shortcut: UIBaseShortcut?
    var defaultShortcut: UIBaseShortcut? = nil
    var reservedConflicts: [UIBaseShortcut: String] = [:]
    var isDisabled: Bool = false
    let onBind: (UIBaseShortcut) -> Void
    let onClear: () -> Void
    var onRestoreDefault: (() -> Void)? = nil
    var onCancel: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme
    @StateObject private var monitor = UIBaseShortcutMonitorController()
    @State private var conflictMessage: String? = nil

    var body: some View {
        let p = theme.palette
        let states: Set<UITheme.ControlState> = {
            var s: Set<UITheme.ControlState> = []
            if isDisabled { s.insert(.disabled) }
            if conflictMessage != nil { s.insert(.warning) }
            return s
        }()
        let slots = p.slots(for: .base08, states: states)
        let borderColor: Color = monitor.isRecording
            ? p.focus
            : (conflictMessage != nil ? p.warning : p.effectiveContourColor)

        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: p.spaceRow) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(label)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .medium))
                        .foregroundStyle(slots.text?.swiftUIColor ?? p.ink)
                    Text(monitor.isRecording ? "请按下组合键，按单次 Esc 立即取消" : "点按右侧键帽区开始录制")
                        .font(p.captionFont)
                        .foregroundStyle(monitor.isRecording ? p.ink : p.secondary)
                }

                Spacer(minLength: 8)

                Button {
                    guard !isDisabled else { return }
                    if monitor.isRecording {
                        monitor.stop()
                        onCancel?()
                    } else {
                        conflictMessage = nil
                        monitor.start(
                            onEscape: {
                                onCancel?()
                            },
                            onCapture: { captured in
                                if let reason = reservedConflicts[captured] {
                                    conflictMessage = "与「\(reason)」冲突（\(captured.summary)），未覆盖当前绑定"
                                } else {
                                    conflictMessage = nil
                                    onBind(captured)
                                }
                            }
                        )
                    }
                } label: {
                    HStack(spacing: 4) {
                        if monitor.isRecording {
                            Image(systemName: "record.circle")
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(p.warning)
                            Text("监听中… (Esc 取消)")
                                .font(p.captionFont)
                                .foregroundStyle(p.ink)
                        } else if let shortcut {
                            ForEach(Array(shortcut.displayTokens.enumerated()), id: \.offset) { _, token in
                                Text(token)
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold, forceTabular: true))
                                    .foregroundStyle(p.ink)
                                    .padding(.horizontal, 7)
                                    .padding(.vertical, 3)
                                    .background {
                                        RoundedRectangle(cornerRadius: 6, style: .continuous)
                                            .fill(p.surface)
                                    }
                                    .overlay {
                                        RoundedRectangle(cornerRadius: 6, style: .continuous)
                                            .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                                    }
                            }
                        } else {
                            Text("未绑定")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                        }
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .frame(minWidth: 116)
                    .background {
                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                            .fill(monitor.isRecording ? p.hover : p.tile)
                    }
                    .overlay {
                        RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                            .strokeBorder(
                                borderColor,
                                lineWidth: monitor.isRecording ? p.strokeFocus : max(0.85, p.effectiveContourWidth)
                            )
                    }
                }
                .buttonStyle(.plain)
                .disabled(isDisabled)
                .accessibilityLabel("\(label) 快捷键")
                .accessibilityValue(monitor.isRecording ? "正在录制" : (shortcut?.summary ?? "未绑定"))

                if shortcut != nil {
                    UIBaseActionButton(
                        title: "清除",
                        variant: .outlined,
                        isDisabled: isDisabled,
                        compact: true
                    ) {
                        monitor.stop()
                        conflictMessage = nil
                        onClear()
                    }
                }

                if let defaultShortcut, let onRestoreDefault {
                    UIBaseActionButton(
                        title: "还原默认",
                        variant: .standard,
                        isDisabled: isDisabled || shortcut == defaultShortcut,
                        compact: true
                    ) {
                        monitor.stop()
                        conflictMessage = nil
                        onRestoreDefault()
                    }
                }
            }

            if let conflictMessage {
                HStack(spacing: 5) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(p.warning)
                    Text(conflictMessage)
                        .font(p.captionFont)
                        .foregroundStyle(p.warningText)
                }
            }
        }
        .opacity(isDisabled ? 0.50 : 1.0)
        .onChange(of: isDisabled) { disabled in
            if disabled { monitor.stop() }
        }
        .onDisappear {
            monitor.stop()
        }
    }
}

// MARK: - Base-09 · Status & Numeric Readout (状态与数值读数 — 只读)

struct UIBaseStatusReadout: View {
    enum Status: Equatable {
        case normal
        case positive
        case unknown
        case stale
        case error
    }

    let title: String
    let valueText: String
    var unit: String? = nil
    var status: Status = .normal
    var reason: String? = nil
    var prominentNumber: Bool = true

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        var states: Set<UITheme.ControlState> = []
        if status == .stale { states.insert(.warning) }
        if status == .error { states.insert(.error) }
        let slots = p.slots(for: .base09, states: states)

        let symbolName: String
        let statusTag: String
        let markColor: Color
        let tagTextColor: Color

        switch status {
        case .normal:
            symbolName = "circle.fill"
            statusTag = "正常"
            markColor = slots.mark?.swiftUIColor ?? p.ink
            tagTextColor = p.secondary
        case .positive:
            symbolName = "checkmark.circle.fill"
            statusTag = "健康"
            markColor = p.positive
            tagTextColor = p.positiveText
        case .unknown:
            symbolName = "questionmark.circle"
            statusTag = "未知"
            markColor = p.secondary
            tagTextColor = p.secondary
        case .stale:
            symbolName = "clock.arrow.circlepath"
            statusTag = "已过期"
            markColor = slots.mark?.swiftUIColor ?? p.warning
            tagTextColor = p.warningText
        case .error:
            symbolName = "exclamationmark.triangle.fill"
            statusTag = "异常"
            markColor = slots.mark?.swiftUIColor ?? p.error
            tagTextColor = p.errorText
        }

        return VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 6) {
                Text(title)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                Spacer(minLength: 4)
                HStack(spacing: 4) {
                    Image(systemName: symbolName)
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(markColor)
                    Text(statusTag)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                        .foregroundStyle(tagTextColor)
                }
            }

            HStack(alignment: .firstTextBaseline, spacing: 4) {
                Text(valueText)
                    .font(p.snapshot.common.typeNumber.swiftUIFont(
                        sizeOverride: prominentNumber ? CGFloat(p.snapshot.common.typeNumber.size) : 18,
                        weightOverride: .semibold,
                        forceTabular: true
                    ))
                    .foregroundStyle(status == .unknown ? p.secondary : p.ink)
                if let unit, !unit.isEmpty {
                    Text(unit)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12.5, weightOverride: .medium))
                        .foregroundStyle(p.secondary)
                }
            }

            if let reason, !reason.isEmpty {
                Text(reason)
                    .font(p.captionFont)
                    .foregroundStyle(status == .error ? p.errorText : (status == .stale ? p.warningText : p.secondary))
                    .lineLimit(2)
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            RoundedRectangle(cornerRadius: max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard)), style: .continuous)
                .fill(p.tile)
        }
        .overlay {
            RoundedRectangle(cornerRadius: max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard)), style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(title)，\(valueText)\(unit ?? "")，状态\(statusTag)" + (reason.map { "，\($0)" } ?? ""))
    }
}

// MARK: - Base-10 · Inline Notice & Empty State (行内提示与空态)

struct UIBaseInlineNotice: View {
    enum Kind: Equatable {
        case loading
        case empty
        case offline
        case recoverable
        case restricted
    }

    let kind: Kind
    let title: String
    let reason: String
    var primaryActionTitle: String? = nil
    var onPrimaryAction: (() -> Void)? = nil
    var secondaryActionTitle: String? = nil
    var onSecondaryAction: (() -> Void)? = nil
    var onDismiss: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        var states: Set<UITheme.ControlState> = []
        if kind == .offline || kind == .recoverable { states.insert(.warning) }
        if kind == .restricted { states.insert(.error) }
        _ = p.slots(for: .base10, states: states)

        let iconName: String
        let accentColor: Color
        let washFill: Color
        let kindTag: String

        switch kind {
        case .loading:
            iconName = "arrow.triangle.2.circlepath"
            accentColor = p.ink
            washFill = p.tile
            kindTag = "加载中"
        case .empty:
            iconName = "tray"
            accentColor = p.secondary
            washFill = p.tile
            kindTag = "空态"
        case .offline:
            iconName = "wifi.slash"
            accentColor = p.warning
            washFill = p.warningWash
            kindTag = "离线"
        case .recoverable:
            iconName = "exclamationmark.arrow.circlepath"
            accentColor = p.warning
            washFill = p.warningWash
            kindTag = "可恢复"
        case .restricted:
            iconName = "lock.shield"
            accentColor = p.error
            washFill = p.errorWash
            kindTag = "受限"
        }

        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        return HStack(alignment: .top, spacing: p.spaceRow) {
            Group {
                if kind == .loading {
                    ProgressView()
                        .controlSize(.small)
                        .frame(width: 22, height: 22)
                } else {
                    Image(systemName: iconName)
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundStyle(accentColor)
                        .frame(width: 22, height: 22)
                }
            }
            .padding(.top, 1)

            VStack(alignment: .leading, spacing: 5) {
                HStack(spacing: 6) {
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                        .foregroundStyle(p.ink)
                    Text(kindTag)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold))
                        .foregroundStyle(kind == .restricted ? p.errorText : (kind == .offline || kind == .recoverable ? p.warningText : p.secondary))
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background {
                            Capsule().fill(p.surface.opacity(0.85))
                        }
                }

                Text(reason)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .fixedSize(horizontal: false, vertical: true)

                if primaryActionTitle != nil || secondaryActionTitle != nil {
                    HStack(spacing: 8) {
                        if let primaryActionTitle, let onPrimaryAction {
                            UIBaseActionButton(
                                title: primaryActionTitle,
                                variant: kind == .restricted ? .destructive : .prominent,
                                compact: true,
                                action: onPrimaryAction
                            )
                        }
                        if let secondaryActionTitle, let onSecondaryAction {
                            UIBaseActionButton(
                                title: secondaryActionTitle,
                                variant: .outlined,
                                compact: true,
                                action: onSecondaryAction
                            )
                        }
                    }
                    .padding(.top, 2)
                }
            }

            Spacer(minLength: 4)

            if let onDismiss {
                Button(action: onDismiss) {
                    Image(systemName: "xmark")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(p.secondary)
                        .frame(width: 22, height: 22)
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("关闭提示")
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .fill(washFill)
        }
        .overlay {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .strokeBorder(
                    kind == .restricted ? p.error.opacity(0.45) : p.effectiveContourColor,
                    lineWidth: p.effectiveContourWidth
                )
        }
    }
}

// MARK: - Base-11 · Progress Indicator (进度指示器 — 强制平面清晰，严禁凹凸拟态阴影或滑块外观)

/// Static dashes indicate an unknown total without inventing a filled length.
struct UIBaseProgressTrack: View {
    let fraction: Double?
    let segmented: Bool
    let track: Color
    let fill: Color
    let height: CGFloat
    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        GeometryReader { geo in
            ZStack(alignment: .leading) {
                Capsule().fill(track)
                if segmented {
                    Canvas { context, size in
                        for x in stride(from: CGFloat.zero, to: size.width, by: 12) {
                            let rect = CGRect(x: x, y: 0, width: min(7, size.width - x), height: size.height)
                            context.fill(Path(roundedRect: rect, cornerRadius: size.height / 2), with: .color(fill))
                        }
                    }
                } else if let fraction, fraction.isFinite, fraction > 0 {
                    Capsule().fill(fill)
                        .frame(width: geo.size.width * CGFloat(min(fraction, 1)))
                }
            }
            .overlay {
                Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.isHighContrast ? 1 : 0.5)
            }
        }
        .frame(height: height)
        .accessibilityHidden(true)
    }
}

struct UIBaseProgressIndicator: View {
    enum Phase: Equatable {
        case indeterminate
        case determinate(Double) // 0.0...1.0
        case paused(Double)      // 0.0...1.0
        case verifying
        case completed
        case failed
    }

    let title: String
    let phase: Phase
    var completedAmount: String? = nil
    var totalAmount: String? = nil
    var unit: String? = nil
    var detail: String? = nil

    @Environment(\.uiTheme) private var theme

    private var phaseMeta: (label: String, icon: String, fraction: Double?, isFlatIndeterminate: Bool) {
        switch phase {
        case .indeterminate:
            return ("准备与计算中", "ellipsis.circle", nil, true)
        case .determinate(let f):
            guard f.isFinite else { return ("进行中", "ellipsis.circle", nil, true) }
            let clamped = min(max(f, 0), 1)
            return ("\(Int((clamped * 100).rounded()))%", "arrow.down.circle", clamped, false)
        case .paused(let f):
            guard f.isFinite else { return ("已暂停", "pause.circle", nil, true) }
            let clamped = min(max(f, 0), 1)
            return ("已暂停 · \(Int((clamped * 100).rounded()))%", "pause.circle", clamped, false)
        case .verifying:
            return ("校验完整性中", "checkmark.shield", nil, true)
        case .completed:
            return ("已完成", "checkmark.circle.fill", 1.0, false)
        case .failed:
            return ("失败", "xmark.circle.fill", nil, false)
        }
    }

    var body: some View {
        let p = theme.palette
        let states: Set<UITheme.ControlState> = {
            var s: Set<UITheme.ControlState> = []
            if case .paused = phase { s.insert(.warning) }
            if case .failed = phase { s.insert(.error) }
            return s
        }()
        let slots = p.slots(for: .base11, states: states)

        let meta = phaseMeta
        let trackFill = slots.track?.swiftUIColor ?? p.tile
        let barColor: Color = {
            switch phase {
            case .completed: return p.positive
            case .paused: return p.warning
            case .failed: return p.error
            default: return slots.indicator?.swiftUIColor ?? p.ink
            }
        }()
        let statusTextColor: Color = {
            switch phase {
            case .completed: return p.positiveText
            case .paused: return p.warningText
            case .failed: return p.errorText
            default: return p.secondary
            }
        }()

        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .firstTextBaseline, spacing: 8) {
                HStack(spacing: 5) {
                    Image(systemName: meta.icon)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(barColor)
                    Text(title)
                        .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .medium))
                        .foregroundStyle(p.ink)
                }

                Spacer(minLength: 6)

                Text(meta.label)
                    .font(p.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(statusTextColor)
            }

            UIBaseProgressTrack(
                fraction: meta.fraction, segmented: meta.isFlatIndeterminate,
                track: trackFill, fill: barColor, height: 6
            )

            HStack(spacing: 8) {
                if let completedAmount {
                    let amountSummary: String = {
                        if let totalAmount, !totalAmount.isEmpty {
                            return "\(completedAmount) / \(totalAmount)\(unit.map { " \($0)" } ?? "")"
                        }
                        return "已完成 \(completedAmount)\(unit.map { " \($0)" } ?? "")（总大小未知）"
                    }()
                    Text(amountSummary)
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                        .foregroundStyle(p.secondary)
                }

                if let detail, !detail.isEmpty {
                    Text(detail)
                        .font(p.captionFont)
                        .foregroundStyle(phase == .failed ? p.errorText : p.secondary)
                        .lineLimit(1)
                }
            }
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(title)，\(meta.label)" + (detail.map { "，\($0)" } ?? ""))
    }
}

// MARK: - Base-12 · Confirmation & Native Picker Trigger (确认与选择器触发器)

struct UIBaseConfirmationTrigger: View {
    enum Status: Equatable {
        case ready
        case cancelled
        case staleTarget
    }

    let title: String
    let riskDescription: String
    let targetLabel: String
    let actionTitle: String
    var isDestructive: Bool = true
    var status: Status = .ready
    var alertTitle: String? = nil
    var alertMessage: String? = nil
    let onConfirm: () -> Void
    var onCancel: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let slots = p.slots(for: .base12)
        let titleColor = (slots.text?.swiftUIColor ?? p.ink).opacity(p.isHighContrast ? 1 : 0.88)
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .top, spacing: p.spaceRow) {
                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 6) {
                        Text(title)
                            .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .semibold))
                            .foregroundStyle(titleColor)

                        Text("影响对象：\(targetLabel)")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                            .foregroundStyle(p.secondary)
                            .padding(.horizontal, 7)
                            .padding(.vertical, 2)
                            .background {
                                Capsule().fill(p.surface)
                            }
                            .overlay {
                                Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                            }
                    }

                    Text(riskDescription)
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }

                Spacer(minLength: 8)

                UIBaseActionButton(
                    title: actionTitle,
                    systemImage: isDestructive ? "exclamationmark.triangle" : "checkmark.shield",
                    variant: isDestructive ? .destructive : .prominent,
                    isDisabled: status == .staleTarget,
                    compact: true
                ) {
                    presentSystemAlert()
                }
            }

            if status == .cancelled {
                HStack(spacing: 5) {
                    Image(systemName: "arrow.uturn.backward.circle")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(p.secondary)
                    Text("已取消确认，未对「\(targetLabel)」执行任何修改。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                }
            } else if status == .staleTarget {
                HStack(spacing: 5) {
                    Image(systemName: "clock.badge.exclamationmark")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(p.warning)
                    Text("目标对象「\(targetLabel)」已过期或失效，请刷新列表后再操作。")
                        .font(p.captionFont)
                        .foregroundStyle(p.warningText)
                }
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .fill(p.tile)
        }
        .overlay {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .strokeBorder(
                    status == .staleTarget ? p.warning.opacity(0.6) : p.effectiveContourColor,
                    lineWidth: p.effectiveContourWidth
                )
        }
    }

    private func presentSystemAlert() {
        guard status != .staleTarget else { return }
        let alert = NSAlert()
        alert.alertStyle = isDestructive ? .critical : .warning
        alert.messageText = alertTitle ?? "确认执行「\(actionTitle)」？"
        alert.informativeText = alertMessage ?? "影响对象：\(targetLabel)\n\(riskDescription)"
        alert.addButton(withTitle: actionTitle)
        alert.addButton(withTitle: "取消")
        let response = alert.runModal()
        if response == .alertFirstButtonReturn {
            onConfirm()
        } else {
            onCancel?()
        }
    }
}
