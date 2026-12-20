import SwiftUI

// MARK: - 1. Control Center「设备与连接」Page (M3: N01-N08, Peer-01..03, D14)

struct UIP4PeerPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Peer-02A: 入站连接请求置顶横幅（如有）
            UIP4PendingTrustRequestBanner(state: state, adapter: adapter)

            // Peer-02C: 当前连接卡片 + 历史信任主机列表（已过滤当前活动对端）
            UIP4PeerConnectionAndHistorySection(state: state, adapter: adapter)

            // Peer-01: 附近电脑发现 + 手动 IPv4/IPv6 显式提交 + macOS 本地网络权限引导
            UIP4PeerDiscoveryCard(state: state, adapter: adapter)

            // Peer-03: 共享显示器归属与接力切回 + L09 返回来源排列入口
            UIP4SharedDisplayRelayCard(state: state, adapter: adapter)
        }
        .onAppear {
            state.syncTrustedPeerSlotsFromPeerLink()
            state.syncPeerLinkTopology()
            state.peerLink.refreshLinkDiagnostics()
            state.refreshSystemPermissions(reprobeLocalNetwork: false)
            state.peerLink.scanNow()
            adapter.synchronize()
        }
        .onDisappear {
            // 离页清理临时确认条，绝不代用户同意任何入站信任请求
            adapter.cancelPendingPeerConfirmations()
        }
    }
}

// MARK: - 2. Control Center「键鼠共享」Page (M4: K01-K08, Peer-04..07)

struct UIP4KvmPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Peer-04: 对称五态跨屏会话控制（无主从）
            UIP4KvmSessionControlCard(state: state, adapter: adapter, compact: false)

            // Peer-05: 快捷键录制（不吞三次 Esc）+ 只读修饰键映射表 + 切源自动跟焦
            UIP4KvmHotkeyAndRulesCard(state: state, adapter: adapter)

            // Peer-06: macOS 输入权限与 EventTap 诊断（与配对解耦，重检不重复弹窗）
            UIP4MacInputPermissionCard(adapter: adapter)

            // K07 / K08: 紧急收回（800 ms 三次独立 Esc）与边缘辉光/随行徽标视觉反馈说明
            kvmSafetyAndVisualsCard(palette: p)
        }
        .onAppear {
            adapter.recheckMacInputPermission()
        }
        .onDisappear {
            // 离页自动取消活跃的快捷键录制并恢复旧值
            adapter.cancelKvmHotkeyRecording()
        }
    }

    private func kvmSafetyAndVisualsCard(palette p: UIThemePaletteBridge) -> some View {
        UIBaseGroup(
            title: "紧急收回与视觉反馈说明",
            subtitle: "全程零主从、零系统级拦截残留；悬浮反馈完全点击穿透且不抢占焦点"
        ) {
            VStack(alignment: .leading, spacing: p.spaceInline) {
                UIBaseSettingsRow(
                    title: "紧急收回：800 ms 内连按三次独立 Esc",
                    summary: "长按 Esc 触发的自动重复事件不计入防误触窗口；触发后立即释放全部按键并切入「已收回」态，按跨屏快捷键或点击「恢复跨屏」重新启用。",
                    systemImage: "escape"
                )

                UIBaseSettingsRow(
                    title: "近边门户辉光与拖拽随行徽标（Peer-07）",
                    summary: "光标贴近跨机共享边时按需淡入细窄辉光提示可穿越接缝；跨机携带文件时显示随行徽标，松手或取消后瞬间熄灭。",
                    systemImage: "sparkles.rectangle.stack"
                )

                UIBaseSettingsRow(
                    title: "调整跨设备共享屏幕边缘",
                    summary: "前往「排列与校准」对齐跨机共享边与实屏标尺，完成后可一键返回本页",
                    systemImage: "rectangle.on.rectangle.angled",
                    isNavigable: true,
                    onOpen: {
                        _ = adapter.openLayoutFromPeer()
                    }
                )
            }
        }
    }
}

// MARK: - 3. Control Center「剪贴板共享」Page (M5: C01-C04, File-01..02)

struct UIP4ClipboardPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // File-01: 单一剪贴板与文件共享总开关
            UIP4ClipboardShareSwitchCard(
                state: state,
                adapter: adapter,
                isReadOnlySummary: false,
                compact: false
            )

            // File-02: 待粘贴远程文件索引条（无索引时自动隐藏）
            UIP4ArmedFileIndexBanner(state: state, adapter: adapter, compact: false)

            // C02 / C03: 同步规则与前往文件传输页快捷入口
            UIBaseGroup(
                title: "剪贴板同步规则与文件队列",
                subtitle: "轻量、低延迟且默认不落盘历史剪贴板"
            ) {
                VStack(alignment: .leading, spacing: p.spaceInline) {
                    UIBaseSettingsRow(
                        title: "文字与图片：后台即时同步，不保留历史",
                        summary: "在已连接对端复制纯文本或截图后自动同步至本机剪贴板；软件退出或覆盖后不会留存历史剪贴板库。",
                        systemImage: "text.and.command.macwindow"
                    )

                    UIBaseSettingsRow(
                        title: "文件与文件夹：先传索引，按需粘贴拉流",
                        summary: "复制大文件或目录时仅同步轻量索引，直到您按下 ⌘V 或点击「粘贴至默认目录」才会建立高速文件流，避免无意义占用带宽。",
                        systemImage: "doc.on.doc"
                    )

                    UIBaseSettingsRow(
                        title: "查看并行文件传输与接收目录",
                        summary: "管理在途并行传输任务的暂停、继续、取消、落盘定位与默认接收文件夹",
                        systemImage: "arrow.up.arrow.down.circle",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(
                                to: UITransition.Route(page: .files),
                                fromQuickPanel: false
                            )
                        }
                    )
                }
            }
        }
        .onAppear {
            adapter.synchronize()
        }
    }
}

// MARK: - 4. Control Center「文件传输」Page (M5: F01-F08, File-01..06)

struct UIP4FilesPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // File-01: 只读开关状态摘要 + 跳转剪贴板页修改
            UIP4ClipboardShareSwitchCard(
                state: state,
                adapter: adapter,
                isReadOnlySummary: true,
                compact: false,
                onOpenClipboardSettings: {
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .clip),
                        fromQuickPanel: false
                    )
                }
            )

            // File-02: 待粘贴远程文件索引条（无索引隐藏）
            UIP4ArmedFileIndexBanner(state: state, adapter: adapter, compact: false)

            // File-05 / File-06: 并行传输任务队列与单任务控制（经 TransferActionGuard 防串台）
            UIP4TransferQueueCard(state: state, adapter: adapter, compact: false)

            // File-03: 默认接收目录选择与回退落点说明
            UIP4PasteDirectoryCard(state: state, adapter: adapter)

            // File-04: 跨机拖放落点与会话交接说明
            UIP4CrossDeviceDragInfoCard()
        }
        .onAppear {
            adapter.synchronize()
        }
    }
}
