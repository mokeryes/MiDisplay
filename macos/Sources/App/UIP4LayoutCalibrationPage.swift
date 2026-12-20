import AppKit
import SwiftUI

/// Control Center `排列与校准` Page (M2: Layout-01..Layout-05, L01-L09).
struct UIP4LayoutCalibrationPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let routeObjectId: String?

    @Environment(\.uiTheme) private var theme
    @State private var selectedDisplayKey: String? = nil

    private var selectedSystemDisplay: SystemDisplayInfo? {
        let calibratable = state.systemDisplays.filter { $0.isWorkspaceCalibratable && $0.isActive }
        if let key = selectedDisplayKey,
           let matched = calibratable.first(where: { $0.stableSettingsKey == key }) {
            return matched
        }
        return calibratable.first(where: { !$0.isBuiltin }) ?? calibratable.first
    }

    var body: some View {
        let p = theme.palette
        let entry = adapter.calibrationEntryState()

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Layout-01: Proportional Physical-mm Interactive Arrangement Canvas (L01, L02)
            UIP4LayoutCanvasCard(
                state: state,
                adapter: adapter,
                isReadOnly: false,
                selectedDisplayKey: $selectedDisplayKey
            )

            // Layout-03 (Screen Identify) & Layout-04 / Layout-05 (Real-Screen Calibration Entry & Safety)
            UIBaseGroup(
                title: "屏幕识别与实屏标尺校准",
                subtitle: calibrationSubtitle(for: entry)
            ) {
                HStack(spacing: p.spaceInline) {
                    UIP4ScreenIdentifyStrip(
                        state: state,
                        adapter: adapter,
                        selectedDisplay: selectedSystemDisplay,
                        pulsingMonitor: selectedSystemDisplay.flatMap { state.controller(forDisplayId: $0.id) }
                    )

                    UIP4CalibrationEntryButton(
                        state: state,
                        adapter: adapter,
                        compact: true,
                        prominentWhenReady: true
                    )
                }
            } content: {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "可校准活跃屏幕",
                            valueText: "\(entry.totalActiveScreenCount)",
                            unit: "台",
                            status: entry.totalActiveScreenCount >= 2 ? .positive : .unknown,
                            reason: "本机 \(entry.localActiveCount) 台 · 对端 \(entry.connectedPeerActiveCount) 台",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "实屏校准会话",
                            valueText: calibrationStatusTitle(for: entry),
                            status: calibrationStatusBadge(for: entry),
                            reason: calibrationStatusDetail(for: entry),
                            prominentNumber: false
                        )
                    }

                    // L08 / T05 contract: accurately document single-Esc behavior (never label as "撤销全部")
                    UIBaseInlineNotice(
                        kind: state.screenCalibration.isActive ? .recoverable : .empty,
                        title: state.screenCalibration.isActive
                            ? "实屏标尺校准正在进行中"
                            : "实屏标尺校准与安全退出说明",
                        reason: "校准期间拖动屏幕边缘的亮色光轨滑块即可对齐跨屏接缝；按单次 Esc 仅取消当前未松手的拖拽草稿并安全释放捕获，同时保留此前已提交的接缝对齐坐标。"
                    )
                }
            }

            // Layout-02: Physical Size Calibration & Cross-Screen Seam Warp (L03, L04)
            UIP4PhysicalSizeSeamWarpSection(
                state: state,
                selectedDisplayKey: $selectedDisplayKey
            )

            // Display-05 quick recovery strip so soft-disconnected displays remain reachable from Layout
            if state.hasDisabledSystemDisplay || state.hasMissingExternalDisplay {
                UIP4DisplayPowerTopologyCard(
                    state: state,
                    adapter: adapter,
                    showPowerSection: true,
                    showTopologySection: state.showTopologyRebuildControl
                )
            }
        }
        .onAppear {
            state.refreshSystemDisplays()
            state.syncPeerLinkTopology()
            syncInitialSelection()
        }
        .onChange(of: routeObjectId) { nextId in
            if let nextId, !nextId.isEmpty {
                selectedDisplayKey = nextId
            }
        }
    }

    private func syncInitialSelection() {
        if let routeObjectId, !routeObjectId.isEmpty {
            if let disp = adapter.systemDisplay(for: routeObjectId) {
                selectedDisplayKey = disp.stableSettingsKey
                return
            }
            if state.systemDisplays.contains(where: { $0.stableSettingsKey == routeObjectId }) {
                selectedDisplayKey = routeObjectId
                return
            }
        }
        if selectedDisplayKey == nil {
            let active = state.systemDisplays.filter { $0.isWorkspaceCalibratable && $0.isActive }
            selectedDisplayKey = (active.first(where: { !$0.isBuiltin }) ?? active.first)?.stableSettingsKey
        }
    }

    private func calibrationSubtitle(for entry: UIP4DisplayLayout.CalibrationEntryState) -> String {
        switch entry.status {
        case .insufficientScreens(let count):
            return "当前仅 \(count) 台活跃屏幕，连接第 2 台屏幕或建立多机协同后可启用"
        case .ready(let count):
            return "已就绪 · \(count) 台活跃屏幕可启动实屏光轨对齐"
        case .localSessionActive:
            return "正在本机主导实屏标尺校准 · 完成后点击「完成校准」保存"
        case .peerSessionOccupied(let peerName):
            return "当前由 \(peerName) 主导实屏校准，本机只读同步光轨"
        }
    }

    private func calibrationStatusTitle(for entry: UIP4DisplayLayout.CalibrationEntryState) -> String {
        switch entry.status {
        case .insufficientScreens: return "未满足条件"
        case .ready: return "可启动"
        case .localSessionActive: return "校准中"
        case .peerSessionOccupied: return "对端主导中"
        }
    }

    private func calibrationStatusBadge(for entry: UIP4DisplayLayout.CalibrationEntryState) -> UIBaseStatusReadout.Status {
        switch entry.status {
        case .insufficientScreens: return .unknown
        case .ready: return .normal
        case .localSessionActive: return .positive
        case .peerSessionOccupied: return .stale
        }
    }

    private func calibrationStatusDetail(for entry: UIP4DisplayLayout.CalibrationEntryState) -> String {
        switch entry.status {
        case .insufficientScreens: return "至少需要 2 台活跃屏幕"
        case .ready: return "点击右上角「校准屏幕」开始"
        case .localSessionActive: return "拖动接缝滑块或按单次 Esc 安全退出"
        case .peerSessionOccupied(let peerName): return "等待 \(peerName) 完成或结束校准"
        }
    }
}
