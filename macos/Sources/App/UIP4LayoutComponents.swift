import AppKit
import SwiftUI

// MARK: - Layout-04 · Unified Calibration Entry Button (L06 — Shared by Quick Panel & Layout Page)

struct UIP4CalibrationEntryButton: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var compact: Bool = true
    var prominentWhenReady: Bool = false
    var onBeforeStart: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .layout04)
        let entry = adapter.calibrationEntryState()

        switch entry.status {
        case .insufficientScreens(let count):
            UIBaseActionButton(
                title: "校准屏幕",
                systemImage: "ruler",
                variant: .standard,
                isDisabled: true,
                compact: compact,
                accessibilityHintText: "当前仅 \(count) 台活跃显示器，至少需要 2 台屏幕方可启动实屏标尺校准"
            ) {}

        case .ready(let count):
            UIBaseActionButton(
                title: "校准屏幕",
                systemImage: "ruler",
                variant: prominentWhenReady ? .prominent : .standard,
                isDisabled: false,
                compact: compact,
                accessibilityHintText: "在 \(count) 台活跃屏幕上启动实屏标尺校准"
            ) {
                onBeforeStart?()
                adapter.syncOverlayThemes()
                state.screenCalibration.startCalibrationFromLocal()
            }

        case .localSessionActive:
            UIBaseActionButton(
                title: "完成校准",
                systemImage: "checkmark.circle",
                variant: .prominent,
                isDisabled: false,
                compact: compact,
                accessibilityHintText: "保存当前接缝对齐坐标并结束实屏校准"
            ) {
                state.screenCalibration.commitAndFinishCalibration()
            }

        case .peerSessionOccupied(let peerName):
            UIBaseActionButton(
                title: "对端校准中",
                systemImage: "person.2",
                variant: .outlined,
                isDisabled: true,
                compact: compact,
                accessibilityHintText: "\(peerName) 正在主导实屏校准会话"
            ) {}
        }
    }
}

// MARK: - Layout-01 · Proportional Physical-mm Arrangement Canvas (L01, L02)

struct UIP4LayoutCanvasCard: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var isReadOnly: Bool = false
    var selectedDisplayKey: Binding<String?>? = nil
    var onOpenLayoutPage: (() -> Void)? = nil

    @Environment(\.uiTheme) private var theme

    @State private var interactiveCanvas: UIP4DisplayLayout.LayoutCanvasState? = nil
    @State private var localSelectedId: String? = nil
    @State private var isKeyboardNudgeMode: Bool = false
    @State private var activeDragNodeId: String? = nil
    @State private var frozenScale: Double? = nil
    @State private var fineStepMm: Double = 5.0
    @GestureState private var isDraggingGesture: Bool = false
    @FocusState private var nudgeFocused: Bool

    private var sourcePlacements: [UnifiedDisplayPlacement] {
        state.screenCalibration.liveDraftDisplays
            ?? state.peerLink.unifiedLayout?.displays
            ?? fallbackLocalPlacements()
    }

    private var scaleFactorsById: [String: Double] {
        var map: [String: Double] = [:]
        let hostId = state.peerLink.localHostId
        for screen in NSScreen.screens {
            guard let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
                continue
            }
            let displayId = CGDirectDisplayID(num.uint32Value)
            if let info = state.systemDisplays.first(where: { $0.id == displayId }) {
                map["\(hostId)#\(info.stableSettingsKey)"] = Double(screen.backingScaleFactor)
            }
        }
        return map
    }

    private var effectiveCanvasState: UIP4DisplayLayout.LayoutCanvasState {
        if let interactiveCanvas, !isReadOnly {
            return interactiveCanvas
        }
        return UIP4DisplayLayout.LayoutCanvasState(
            placements: sourcePlacements,
            isReadOnly: isReadOnly,
            snapThresholdMm: 12.0,
            scaleFactorsById: scaleFactorsById
        )
    }

    private var effectiveSelectedId: String? {
        if let key = selectedDisplayKey?.wrappedValue,
           let matched = effectiveCanvasState.placements.first(where: { $0.displayKey == key || $0.id == key }) {
            return matched.id
        }
        if let localSelectedId,
           effectiveCanvasState.placements.contains(where: { $0.id == localSelectedId }) {
            return localSelectedId
        }
        return effectiveCanvasState.placements.first?.id
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .layout01)
        let canvas = effectiveCanvasState
        let subtitle: String = {
            if canvas.isEmpty { return "暂无活跃显示器" }
            if isReadOnly {
                return canvas.isCrossPc
                    ? "只读物理比例预览 · 跨设备 \(canvas.placements.count) 台屏幕"
                    : "只读物理比例预览 · \(canvas.placements.count) 台屏幕"
            }
            if isKeyboardNudgeMode {
                return "键盘微调模式 · 方向键移动，完成后点按「完成调整」或「取消」"
            }
            return canvas.isCrossPc
                ? "拖动任意屏幕进行粗排（自动磁吸与防重叠） · 跨设备 \(canvas.placements.count) 屏"
                : "拖动任意屏幕进行粗排（自动磁吸与防重叠） · \(canvas.placements.count) 屏"
        }()

        UIBaseGroup(
            title: isReadOnly ? "桌面排列概览" : "多屏物理比例画布",
            subtitle: subtitle
        ) {
            HStack(spacing: p.spaceInline) {
                if isReadOnly, let onOpenLayoutPage {
                    UIBaseActionButton(
                        title: "前往排列与校准",
                        systemImage: "arrow.up.right",
                        variant: .outlined,
                        compact: true
                    ) {
                        onOpenLayoutPage()
                    }
                } else if !isReadOnly && !canvas.isEmpty {
                    if isKeyboardNudgeMode {
                        UIBaseActionButton(
                            title: "完成调整",
                            systemImage: "checkmark",
                            variant: .prominent,
                            compact: true
                        ) {
                            commitKeyboardNudgeSession()
                        }
                        UIBaseActionButton(
                            title: "取消",
                            variant: .outlined,
                            compact: true
                        ) {
                            cancelKeyboardNudgeSession()
                        }
                    } else {
                        UIBaseActionButton(
                            title: "键盘微调",
                            systemImage: "arrow.up.and.down.and.arrow.left.and.right",
                            variant: .outlined,
                            isDisabled: effectiveSelectedId == nil,
                            compact: true,
                            accessibilityHintText: "使用方向键或微调按钮按毫米精确移动所选显示器"
                        ) {
                            beginKeyboardNudgeSession()
                        }
                    }
                }
            }
        } content: {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                if canvas.isEmpty {
                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "暂无可排列的活跃显示器",
                        reason: "连接外接显示器或与对端设备建立协同后，此处将按真实物理毫米比例展示屏幕拓扑。"
                    )
                } else {
                    canvasViewport(canvas: canvas, palette: p)
                        .frame(height: isReadOnly ? 176 : 244)

                    if !isReadOnly && isKeyboardNudgeMode {
                        keyboardNudgeControlBar(palette: p)
                    } else if !isReadOnly {
                        HStack(spacing: p.spaceInline) {
                            Text("提示：拖拽屏幕仅调整物理空间排列，不影响无线智能屏 IP 绑定映射。")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                            Spacer()
                            if let sel = effectiveSelectedId,
                               let node = canvas.placements.first(where: { $0.id == sel }) {
                                Text("\(node.name) · \(Int(node.widthMm.rounded()))×\(Int(node.heightMm.rounded())) mm")
                                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .medium, forceTabular: true))
                                    .foregroundStyle(p.secondary)
                            }
                        }
                    }
                }
            }
        }
        .onAppear {
            guard !isReadOnly else { return }
            adapter.onCancelLayoutDraft = {
                cancelAllDrafts()
            }
            adapter.layoutDraftActive = (activeDragNodeId != nil || isKeyboardNudgeMode)
        }
        .onDisappear {
            guard !isReadOnly else { return }
            cancelAllDrafts()
            adapter.onCancelLayoutDraft = nil
        }
        .onChange(of: isDraggingGesture) { dragging in
            if !dragging && activeDragNodeId != nil {
                cancelActiveDragSession()
            }
        }
        .onChange(of: sourcePlacements.map(\.id)) { _ in
            if activeDragNodeId != nil || isKeyboardNudgeMode || interactiveCanvas != nil {
                cancelAllDrafts()
            }
        }
        .onChange(of: sourcePlacements) { _ in
            if activeDragNodeId == nil && !isKeyboardNudgeMode {
                interactiveCanvas = nil
            }
        }
    }

    private func canvasViewport(
        canvas: UIP4DisplayLayout.LayoutCanvasState,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let innerRadius = max(8, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))

        return GeometryReader { geo in
            let viewport = UIP4DisplayLayout.LayoutCanvasState.ViewportSize(
                width: Double(geo.size.width),
                height: Double(geo.size.height),
                padding: isReadOnly ? 16 : 24
            )
            let nodes = canvas.project(viewport: viewport)
            let liveScale = computeViewportScale(placements: canvas.placements, viewport: viewport)
            let dragScale = frozenScale ?? liveScale

            ZStack(alignment: .topLeading) {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .fill(p.tile)
                    .overlay {
                        RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                            .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }

                // Snap feedback indicator during interactive drag
                if let session = canvas.dragSession, (session.isSnappedX || session.isSnappedY),
                   let activeNode = nodes.first(where: { $0.id == session.displayId }) {
                    if session.isSnappedX {
                        Path { path in
                            let x = CGFloat(activeNode.viewportRect.x)
                            path.move(to: CGPoint(x: x, y: 8))
                            path.addLine(to: CGPoint(x: x, y: geo.size.height - 8))
                        }
                        .stroke(p.positive.opacity(0.75), style: StrokeStyle(lineWidth: 1, dash: [4, 3]))
                    }
                    if session.isSnappedY {
                        Path { path in
                            let y = CGFloat(activeNode.viewportRect.y)
                            path.move(to: CGPoint(x: 8, y: y))
                            path.addLine(to: CGPoint(x: geo.size.width - 8, y: y))
                        }
                        .stroke(p.positive.opacity(0.75), style: StrokeStyle(lineWidth: 1, dash: [4, 3]))
                    }
                }

                ForEach(nodes) { node in
                    let isSelected = (node.id == effectiveSelectedId)
                    let isDragging = (activeDragNodeId == node.id)
                    canvasNodeTile(
                        node: node,
                        isSelected: isSelected,
                        isDragging: isDragging,
                        palette: p
                    )
                    .frame(
                        width: max(44, CGFloat(node.viewportRect.width)),
                        height: max(32, CGFloat(node.viewportRect.height))
                    )
                    .position(
                        x: CGFloat(node.viewportRect.x + node.viewportRect.width * 0.5),
                        y: CGFloat(node.viewportRect.y + node.viewportRect.height * 0.5)
                    )
                    .zIndex(isDragging ? 10 : (isSelected ? 5 : 1))
                    .onTapGesture {
                        guard !isReadOnly else {
                            onOpenLayoutPage?()
                            return
                        }
                        selectNode(node)
                    }
                    .gesture(
                        DragGesture(minimumDistance: isReadOnly ? 9999 : 3)
                            .updating($isDraggingGesture) { _, state, _ in
                                state = true
                            }
                            .onChanged { value in
                                guard !isReadOnly, !isKeyboardNudgeMode else { return }
                                if activeDragNodeId != node.id {
                                    var next = interactiveCanvas ?? canvas
                                    guard next.beginDrag(displayKey: node.id) else { return }
                                    interactiveCanvas = next
                                    activeDragNodeId = node.id
                                    frozenScale = max(liveScale, 0.01)
                                    adapter.layoutDraftActive = true
                                    adapter.themeRuntime.beginInteraction(token: "layout.canvas.drag")
                                    selectNode(node)
                                }
                                let safeScale = max(dragScale, 0.01)
                                let deltaMm = UIP4DisplayLayout.LayoutCanvasState.PointMm(
                                    x: Double(value.translation.width) / safeScale,
                                    y: Double(value.translation.height) / safeScale
                                )
                                interactiveCanvas?.previewDrag(deltaMm: deltaMm, snap: true)
                            }
                            .onEnded { _ in
                                guard !isReadOnly, activeDragNodeId == node.id else { return }
                                let committed = interactiveCanvas?.commitDrag()
                                activeDragNodeId = nil
                                frozenScale = nil
                                adapter.layoutDraftActive = false
                                adapter.themeRuntime.endInteraction(token: "layout.canvas.drag")
                                if let committed {
                                    adapter.commitCoarseArrangement(committed)
                                }
                                interactiveCanvas = nil
                            }
                    )
                }
            }
        }
    }

    private func canvasNodeTile(
        node: UIP4DisplayLayout.LayoutCanvasState.CanvasNode,
        isSelected: Bool,
        isDragging: Bool,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let hostOS: ConnectedHostOS = node.hostOs.lowercased() == "windows" ? .win : .mac
        let fillColor: Color = isDragging
            ? p.selected
            : (isSelected && !isReadOnly ? p.selected : p.surface)
        let fgColor: Color = (isDragging || (isSelected && !isReadOnly)) ? p.onSelected : p.ink
        let subFgColor: Color = (isDragging || (isSelected && !isReadOnly)) ? p.onSelected.opacity(0.82) : p.secondary
        let isPortrait = node.rotationDegrees == 90 || node.rotationDegrees == 270
            || node.physicalRectMm.height > node.physicalRectMm.width

        return VStack(spacing: 3) {
            HStack(spacing: 4) {
                HostOSLogo(os: hostOS, style: .micro, tint: fgColor)
                    .accessibilityHidden(true)
                if node.isPrimary {
                    Text("主")
                        .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 9.5, weightOverride: .bold))
                        .foregroundStyle(fgColor)
                }
                if isPortrait {
                    Image(systemName: "rectangle.portrait")
                        .font(.system(size: 9, weight: .semibold))
                        .foregroundStyle(subFgColor)
                }
            }

            Text(node.name)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold))
                .foregroundStyle(fgColor)
                .lineLimit(1)
                .truncationMode(.middle)

            if !isReadOnly {
                let scaleTag = node.backingScaleFactor > 1.05
                    ? String(format: "%.0f×", node.backingScaleFactor)
                    : "1×"
                Text("\(Int(node.physicalRectMm.width.rounded()))×\(Int(node.physicalRectMm.height.rounded()))mm · \(scaleTag)")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 9.5, weightOverride: .medium, forceTabular: true))
                    .foregroundStyle(subFgColor)
                    .lineLimit(1)
            }
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 4)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .fill(fillColor)
        }
        .overlay {
            RoundedRectangle(cornerRadius: p.radiusWell, style: .continuous)
                .strokeBorder(
                    isDragging ? p.focus : (isSelected && !isReadOnly ? p.selected : p.effectiveContourColor),
                    lineWidth: isDragging ? p.strokeFocus : max(1.0, p.effectiveContourWidth)
                )
        }
        .shadow(
            color: (p.shadowsEnabled && isDragging) ? p.shadow : .clear,
            radius: isDragging ? 8 : 0,
            x: 0,
            y: isDragging ? 4 : 0
        )
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(node.name)，\(node.hostName)，物理尺寸 \(Int(node.physicalRectMm.width.rounded())) 乘 \(Int(node.physicalRectMm.height.rounded())) 毫米")
    }

    private func keyboardNudgeControlBar(palette p: UIThemePaletteBridge) -> some View {
        HStack(spacing: p.spaceRow) {
            VStack(alignment: .leading, spacing: 2) {
                Text("键盘方向键微调（当前步长 \(Int(fineStepMm)) mm）")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                    .foregroundStyle(p.ink)
                Text("使用下方方向键或键盘方向键移动所选屏幕，松手或完成后自动去重防重叠。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }

            Spacer(minLength: p.spaceInline)

            UIBaseOptionGroup(
                items: [
                    UIBaseOptionItem(id: 1.0, title: "1 mm"),
                    UIBaseOptionItem(id: 5.0, title: "5 mm"),
                    UIBaseOptionItem(id: 20.0, title: "20 mm")
                ],
                mode: .single(selected: fineStepMm, onSelect: { fineStepMm = $0 }),
                height: 28
            )
            .frame(width: 186)

            HStack(spacing: 4) {
                nudgeArrowButton(symbol: "arrow.left", label: "向左移动", dx: -1, dy: 0)
                nudgeArrowButton(symbol: "arrow.up", label: "向上移动", dx: 0, dy: -1)
                nudgeArrowButton(symbol: "arrow.down", label: "向下移动", dx: 0, dy: 1)
                nudgeArrowButton(symbol: "arrow.right", label: "向右移动", dx: 1, dy: 0)
            }
        }
        .padding(10)
        .background {
            RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)
                .fill(p.tile)
        }
        .overlay {
            RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)
                .strokeBorder(p.focus.opacity(0.65), lineWidth: p.strokeFocus)
        }
        .focusable(true)
        .focused($nudgeFocused)
        .onAppear {
            nudgeFocused = true
        }
        .onMoveCommand { direction in
            switch direction {
            case .left: nudgeActiveDisplay(dx: -1, dy: 0)
            case .right: nudgeActiveDisplay(dx: 1, dy: 0)
            case .up: nudgeActiveDisplay(dx: 0, dy: -1)
            case .down: nudgeActiveDisplay(dx: 0, dy: 1)
            @unknown default: break
            }
        }
    }

    private func nudgeArrowButton(symbol: String, label: String, dx: Double, dy: Double) -> some View {
        UIBaseActionButton(
            title: "",
            systemImage: symbol,
            variant: .standard,
            compact: true,
            accessibilityHintText: label
        ) {
            nudgeActiveDisplay(dx: dx, dy: dy)
        }
    }

    private func selectNode(_ node: UIP4DisplayLayout.LayoutCanvasState.CanvasNode) {
        localSelectedId = node.id
        selectedDisplayKey?.wrappedValue = node.displayKey
    }

    private func beginKeyboardNudgeSession() {
        guard !isReadOnly, let targetId = effectiveSelectedId else { return }
        var stateCopy = effectiveCanvasState
        guard stateCopy.beginDrag(displayKey: targetId) else { return }
        interactiveCanvas = stateCopy
        isKeyboardNudgeMode = true
        adapter.layoutDraftActive = true
        adapter.themeRuntime.beginInteraction(token: "layout.canvas.drag")
        DispatchQueue.main.async {
            nudgeFocused = true
        }
    }

    private func nudgeActiveDisplay(dx: Double, dy: Double) {
        guard isKeyboardNudgeMode else { return }
        _ = interactiveCanvas?.keyboardNudge(dxMm: dx, dyMm: dy, stepMm: fineStepMm)
    }

    private func commitKeyboardNudgeSession() {
        let committed = interactiveCanvas?.commitDrag()
        isKeyboardNudgeMode = false
        nudgeFocused = false
        interactiveCanvas = nil
        if !isReadOnly {
            adapter.layoutDraftActive = false
            adapter.themeRuntime.endInteraction(token: "layout.canvas.drag")
        }
        if let committed {
            adapter.commitCoarseArrangement(committed)
        }
    }

    private func cancelKeyboardNudgeSession() {
        interactiveCanvas?.cancelDrag()
        isKeyboardNudgeMode = false
        nudgeFocused = false
        interactiveCanvas = nil
        if !isReadOnly {
            adapter.layoutDraftActive = false
            adapter.themeRuntime.endInteraction(token: "layout.canvas.drag")
        }
    }

    private func cancelActiveDragSession() {
        interactiveCanvas?.cancelDrag()
        activeDragNodeId = nil
        frozenScale = nil
        interactiveCanvas = nil
        if !isReadOnly {
            adapter.layoutDraftActive = isKeyboardNudgeMode
            if !isKeyboardNudgeMode {
                adapter.themeRuntime.endInteraction(token: "layout.canvas.drag")
            }
        }
    }

    private func cancelAllDrafts() {
        interactiveCanvas?.cancelDrag()
        activeDragNodeId = nil
        frozenScale = nil
        isKeyboardNudgeMode = false
        nudgeFocused = false
        interactiveCanvas = nil
        if !isReadOnly {
            adapter.layoutDraftActive = false
            adapter.themeRuntime.endInteraction(token: "layout.canvas.drag")
        }
    }

    private func computeViewportScale(
        placements: [UnifiedDisplayPlacement],
        viewport: UIP4DisplayLayout.LayoutCanvasState.ViewportSize
    ) -> Double {
        guard !placements.isEmpty else { return 1.0 }
        let minX = placements.map(\.xMm).min() ?? 0
        let minY = placements.map(\.yMm).min() ?? 0
        let maxX = placements.map(\.maxXMm).max() ?? 1
        let maxY = placements.map(\.maxYMm).max() ?? 1
        let totalW = max(maxX - minX, 1.0)
        let totalH = max(maxY - minY, 1.0)
        let availW = max(viewport.width - viewport.padding * 2, 1.0)
        let availH = max(viewport.height - viewport.padding * 2, 1.0)
        return min(availW / totalW, availH / totalH)
    }

    private func fallbackLocalPlacements() -> [UnifiedDisplayPlacement] {
        let active = state.systemDisplays.filter { $0.isWorkspaceCalibratable && $0.isActive }
        guard !active.isEmpty else { return [] }
        let hostId = state.peerLink.localHostId
        let hostName = Host.current().localizedName ?? "Mac"
        var cursorX: Double = 0
        return active.map { disp in
            let wMm = max(disp.orientedWidthMm, 120)
            let hMm = max(disp.orientedHeightMm, 80)
            let logicalW = disp.bounds.width > 0 ? Double(disp.bounds.width) : Double(max(disp.width, 1))
            let logicalH = disp.bounds.height > 0 ? Double(disp.bounds.height) : Double(max(disp.height, 1))
            let placement = UnifiedDisplayPlacement(
                hostId: hostId,
                hostOs: "macos",
                hostName: hostName,
                displayKey: disp.stableSettingsKey,
                name: disp.name,
                isBuiltin: disp.isBuiltin,
                isPrimary: disp.isMain,
                rotationDegrees: disp.rotationDegrees,
                widthMm: wMm,
                heightMm: hMm,
                logicalW: logicalW,
                logicalH: logicalH,
                xMm: cursorX,
                yMm: 0
            )
            cursorX += wMm
            return placement
        }
    }
}

// MARK: - Layout-02 · Physical Size Calibration & Cross-Screen Seam Warp (L03, L04)

struct UIP4PhysicalSizeSeamWarpSection: View {
    @ObservedObject var state: AppState
    @Binding var selectedDisplayKey: String?

    @Environment(\.uiTheme) private var theme
    @State private var inchesDraft: String = ""
    @State private var validationError: String? = nil

    private var calibratableDisplays: [SystemDisplayInfo] {
        state.systemDisplays.filter { $0.isWorkspaceCalibratable && $0.isActive }
    }

    private var activeDisplay: SystemDisplayInfo? {
        if let key = selectedDisplayKey,
           let matched = calibratableDisplays.first(where: { $0.stableSettingsKey == key }) {
            return matched
        }
        return calibratableDisplays.first(where: { !$0.isBuiltin }) ?? calibratableDisplays.first
    }

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .layout02)
        let presets: [Double] = [24, 27, 32, 34]

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // L03: Physical Diagonal Size Calibration (lives in 排列与校准 for dual-platform parity)
            UIBaseGroup(
                title: "物理尺寸校准（对角线英寸）",
                subtitle: "调整物理尺寸将立即更新上方画布比例与跨屏接缝尺度，不影响远端键鼠会话",
                isEmpty: calibratableDisplays.isEmpty,
                emptyMessage: "当前未检测到可校准物理尺寸的活跃显示器。"
            ) {
                if let display = activeDisplay {
                    let lockedInches = state.manualDiagonalInches(forDisplayKey: display.stableSettingsKey)
                    let widthMm = Int(display.orientedWidthMm.rounded())
                    let heightMm = Int(display.orientedHeightMm.rounded())
                    let edidDiagonalInches = hypot(display.orientedWidthMm, display.orientedHeightMm) / 25.4
                    let sizeState = UIP4DisplayLayout.PhysicalSizeValidator.State(
                        estimatedInches: edidDiagonalInches,
                        lockedInches: lockedInches
                    )

                    VStack(alignment: .leading, spacing: p.spaceRow) {
                        if calibratableDisplays.count >= 2 {
                            let selectorItems = calibratableDisplays.map { disp in
                                UIBaseOptionItem(
                                    id: disp.stableSettingsKey,
                                    title: disp.name,
                                    systemImage: disp.isBuiltin ? "laptopcomputer" : "display"
                                )
                            }
                            UIBaseOptionGroup(
                                items: selectorItems,
                                mode: .single(
                                    selected: display.stableSettingsKey,
                                    onSelect: { key in
                                        selectedDisplayKey = key
                                        syncDraft(forKey: key)
                                    }
                                ),
                                height: 32
                            )
                        }

                        HStack(spacing: p.spaceRow) {
                            UIBaseStatusReadout(
                                title: "当前生效对角线",
                                valueText: String(format: "%.1f", sizeState.effectiveInches),
                                unit: "英寸",
                                status: sizeState.isLocked ? .positive : .normal,
                                reason: sizeState.isLocked ? "已手动锁定尺寸" : "来自系统 EDID 估算",
                                prominentNumber: false
                            )

                            UIBaseStatusReadout(
                                title: "有效物理宽高",
                                valueText: "\(widthMm) × \(heightMm)",
                                unit: "mm",
                                status: .normal,
                                reason: display.subtitle,
                                prominentNumber: false
                            )
                        }

                        // Preset buttons 24" / 27" / 32" / 34"
                        HStack(spacing: p.spaceInline) {
                            ForEach(presets, id: \.self) { inch in
                                let isChosen = lockedInches.map { abs($0 - inch) < 0.05 } ?? false
                                UIBaseActionButton(
                                    title: "\(Int(inch))\"",
                                    variant: isChosen ? .prominent : .standard,
                                    compact: true
                                ) {
                                    applyInches(inch, forDisplayKey: display.stableSettingsKey)
                                }
                            }

                            Spacer(minLength: p.spaceInline)

                            if sizeState.isLocked {
                                UIBaseActionButton(
                                    title: "还原 EDID",
                                    systemImage: "arrow.uturn.backward",
                                    variant: .outlined,
                                    compact: true
                                ) {
                                    validationError = nil
                                    inchesDraft = ""
                                    state.setManualDiagonalInches(nil, forDisplayKey: display.stableSettingsKey)
                                }
                            }
                        }

                        HStack(alignment: .bottom, spacing: p.spaceInline) {
                            UIBaseTextField(
                                label: "自定义对角线英寸（5.0–200.0）",
                                text: $inchesDraft,
                                placeholder: String(format: "EDID 约 %.1f", edidDiagonalInches),
                                errorText: validationError,
                                onSubmit: {
                                    commitCustomInches(forDisplayKey: display.stableSettingsKey)
                                }
                            )

                            UIBaseActionButton(
                                title: "应用尺寸",
                                variant: .prominent,
                                compact: false
                            ) {
                                commitCustomInches(forDisplayKey: display.stableSettingsKey)
                            }
                        }
                    }
                    .onAppear {
                        syncDraft(forKey: display.stableSettingsKey)
                    }
                    .onChange(of: display.stableSettingsKey) { nextKey in
                        syncDraft(forKey: nextKey)
                    }
                }
            }

            // L04: Local Cross-Screen Seam Warp (Strictly decoupled from remote KVM toggle)
            UIBaseGroup(
                title: "本机物理尺寸跨屏补偿",
                subtitle: "独立于多机协同 KVM 开关，仅作用于本机不同 PPI 显示器接缝处的光标平滑过渡"
            ) {
                UIBaseSettingsRow(
                    title: "按物理尺寸跨屏",
                    summary: state.isLocalSeamWarpRecommended
                        ? "推荐开启 · 检测到本机多屏 PPI 差异超过 5%，开启后跨屏光标高度按真实毫米对齐"
                        : "根据各显示器真实物理毫米尺寸自动映射跨屏接缝位置",
                    systemImage: "arrow.left.and.right"
                ) {
                    HStack(spacing: 8) {
                        if state.isLocalSeamWarpRecommended {
                            Text("推荐开启")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                                .foregroundStyle(p.positiveText)
                                .padding(.horizontal, 8)
                                .padding(.vertical, 3)
                                .background { Capsule().fill(p.positiveWash) }
                        }

                        UIBaseToggle(
                            value: state.localSeamWarpEnabled,
                            label: "按物理尺寸跨屏"
                        ) { enabled in
                            state.localSeamWarpEnabled = enabled
                        }
                    }
                }
            }
        }
    }

    private func syncDraft(forKey displayKey: String) {
        validationError = nil
        if let locked = state.manualDiagonalInches(forDisplayKey: displayKey), locked > 0 {
            if abs(locked.rounded() - locked) < 0.05 {
                inchesDraft = String(format: "%.0f", locked.rounded())
            } else {
                inchesDraft = String(format: "%.1f", locked)
            }
        } else {
            inchesDraft = ""
        }
    }

    private func applyInches(_ inches: Double, forDisplayKey displayKey: String) {
        switch UIP4DisplayLayout.PhysicalSizeValidator.validate(diagonalInches: inches) {
        case .failure(let error):
            validationError = error.message
        case .success(let valid):
            validationError = nil
            inchesDraft = abs(valid.rounded() - valid) < 0.05
                ? String(format: "%.0f", valid.rounded())
                : String(format: "%.1f", valid)
            state.setManualDiagonalInches(valid, forDisplayKey: displayKey)
        }
    }

    private func commitCustomInches(forDisplayKey displayKey: String) {
        let trimmed = inchesDraft.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            validationError = nil
            state.setManualDiagonalInches(nil, forDisplayKey: displayKey)
            return
        }
        guard let parsed = Double(trimmed) else {
            validationError = "请输入有效数字（范围 5.0 至 200.0 英寸）"
            return
        }
        applyInches(parsed, forDisplayKey: displayKey)
    }
}

// MARK: - Layout-03 · Screen Identify Action Strip (L05)

struct UIP4ScreenIdentifyStrip: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var selectedDisplay: SystemDisplayInfo? = nil
    var pulsingMonitor: MonitorController? = nil

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let _ = p.slots(for: .layout03)

        HStack(spacing: p.spaceInline) {
            UIBaseActionButton(
                title: "识别全部屏幕",
                systemImage: "rectangle.and.text.magnifyingglass",
                variant: .outlined,
                compact: true,
                accessibilityHintText: "在所有活跃屏幕中央显示点击穿透的编号识别浮层"
            ) {
                adapter.identifyAllScreens(pulsing: pulsingMonitor)
            }

            if let selectedDisplay {
                UIBaseActionButton(
                    title: "识别「\(selectedDisplay.name)」",
                    systemImage: "sparkles.rectangle.stack",
                    variant: .standard,
                    compact: true,
                    accessibilityHintText: "仅在选中的显示器中央显示点击穿透的识别浮层"
                ) {
                    adapter.identifySingleScreen(displayId: selectedDisplay.id, pulsing: pulsingMonitor)
                }
            }
        }
    }
}
