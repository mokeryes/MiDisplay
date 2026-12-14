import SwiftUI
import AppKit

@MainActor
final class OnboardingPanelController: NSObject, NSWindowDelegate {
    static let shared = OnboardingPanelController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    private static let windowSize = NSSize(width: 480, height: 520)

    func show(state: AppState) {
        boundState = state
        let view = OnboardingView(state: state) { [weak self] in
            self?.close()
        }
        if let window {
            window.title = "MiDisplay — 系统权限"
            window.setContentSize(Self.windowSize)
            window.contentView = NSHostingView(rootView: view)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(origin: .zero, size: Self.windowSize),
            styleMask: [.titled, .closable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newWindow.title = "MiDisplay — 系统权限"
        newWindow.titlebarAppearsTransparent = true
        newWindow.titleVisibility = .hidden
        newWindow.isMovableByWindowBackground = true
        newWindow.contentView = NSHostingView(rootView: view)
        newWindow.isReleasedWhenClosed = false
        newWindow.delegate = self
        newWindow.center()
        newWindow.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        window = newWindow
    }

    func close() {
        window?.close()
    }

    func windowWillClose(_ notification: Notification) {
        boundState?.setOnboardingVisible(false)
        if boundState?.permissionSnapshot.allGranted == true {
            Config.onboardingCompleted = true
        }
        boundState?.applyDockPolicy()
    }
}

struct OnboardingView: View {
    @ObservedObject var state: AppState
    let onFinish: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        let snapshot = state.permissionSnapshot

        ZStack(alignment: .bottom) {
            // Level 0 · 静谧空气微光画布
            AirBackdrop(showAmbientGlow: true, ignoresSafeArea: true)

            // Level 1 · 可滚动内容层（在紧凑窗口中于底部悬浮玻璃操作栏下方柔和滑过）
            ScrollView(.vertical, showsIndicators: false) {
                VStack(alignment: .leading, spacing: 20) {
                    // 静谧光学头图：64 pt 悬浮液态玻璃球 + 双色无衬线标题
                    VStack(alignment: .leading, spacing: 14) {
                        Image(systemName: "display")
                            .font(.system(size: 26, weight: .medium))
                            .foregroundStyle(p.ink)
                            .frame(width: 64, height: 64)
                            .floatingGlassCircleSurface(interactive: false)
                            .accessibilityHidden(true)

                        VStack(alignment: .leading, spacing: 4) {
                            Text("欢迎使用 MiDisplay")
                                .font(.system(size: 28, weight: .bold))
                                .foregroundStyle(p.ink)

                            Text("授权系统权限，开启无感控屏")
                                .font(.system(size: 28, weight: .bold))
                                .foregroundStyle(p.titanium)
                        }
                        .lineSpacing(3)

                        Text("用于发现局域网 ADB 设备、BLE 无线唤醒与全局快捷键联动。")
                            .font(.system(size: 13.5, weight: .regular))
                            .foregroundStyle(p.titanium)
                            .lineSpacing(2)
                    }
                    .padding(.horizontal, 4)

                    // 权限引导卡片（26 pt continuous 圆角 + 14 pt 内边距 + 12 pt 同心内块）
                    AirCard(radius: DS.cardRadius, padding: DS.cardPadding) {
                        VStack(alignment: .leading, spacing: 12) {
                            HStack(alignment: .center, spacing: 8) {
                                AirSectionHeader(
                                    title: "系统权限",
                                    subtitle: snapshot.allGranted ? "已就绪" : "还差 \(snapshot.pendingCount) 项",
                                    size: 16
                                )

                                Spacer(minLength: 8)

                                progressBadge(snapshot: snapshot, palette: p)
                            }
                            .padding(.horizontal, 2)

                            VStack(spacing: 8) {
                                permissionRow(
                                    systemImage: "network",
                                    title: "本地网络",
                                    caption: "局域网自动发现并连接 ADB 显示器",
                                    isGranted: snapshot.localNetwork == .granted,
                                    palette: p
                                ) {
                                    state.refreshSystemPermissions(reprobeLocalNetwork: true)
                                    state.openLocalNetworkSettings()
                                }

                                permissionRow(
                                    systemImage: "dot.radiowaves.left.and.right",
                                    title: "蓝牙",
                                    caption: "通过 BLE 唤醒与息屏状态联动",
                                    isGranted: snapshot.bluetooth == .allowed,
                                    palette: p
                                ) {
                                    state.openBluetoothSettings()
                                }

                                permissionRow(
                                    systemImage: "command",
                                    title: "辅助功能",
                                    caption: "接管亮度与音量键（macOS 27 为设备控制和数据访问）",
                                    isGranted: snapshot.accessibility,
                                    palette: p
                                ) {
                                    state.openAccessibilitySettings()
                                }
                            }
                        }
                    }
                }
                .padding(.top, 30)
                .padding(.horizontal, 20)
                .padding(.bottom, 86)
            }
            .softTopScrollEdge()

            // Level 2 · 悬浮玻璃操作栏（左侧非阻塞跳过入口 + 右侧刷新圆钮与烟熏墨黑主胶囊，无实底遮罩）
            HStack(alignment: .center, spacing: 10) {
                if !snapshot.allGranted {
                    Button {
                        Config.onboardingCompleted = true
                        onFinish()
                        state.openSettings(pane: .monitors)
                    } label: {
                        Text("稍后设置（仅使用菜单栏点控）")
                            .lineLimit(1)
                            .minimumScaleFactor(0.9)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 44))
                    .help("跳过系统权限引导，直接进入显示器设置并仅通过菜单栏面板控制")
                }

                Spacer(minLength: 0)

                GlassControlGroup(spacing: 10) {
                    GlassCircleButton(
                        systemImage: "arrow.clockwise",
                        label: "重新检测系统权限",
                        size: 44
                    ) {
                        state.refreshSystemPermissions(reprobeLocalNetwork: true)
                    }

                    Button {
                        Config.onboardingCompleted = true
                        onFinish()
                        state.openSettings(pane: .monitors)
                    } label: {
                        HStack(spacing: 6) {
                            Text("进入显示器设置")
                            Image(systemName: "arrow.right")
                                .font(.system(size: 12, weight: .semibold))
                        }
                        .lineLimit(1)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 44))
                    .disabled(!snapshot.allGranted)
                    .keyboardShortcut(.defaultAction)
                }
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 18)
        }
        .frame(width: 480, height: 520)
        .onAppear {
            state.setOnboardingVisible(true)
        }
        .onDisappear {
            state.setOnboardingVisible(false)
        }
    }

    @ViewBuilder
    private func progressBadge(snapshot: SystemPermissionSnapshot, palette p: DS.Palette) -> some View {
        let allGranted = snapshot.allGranted
        HStack(spacing: 4) {
            if allGranted {
                Image(systemName: "checkmark")
                    .font(.system(size: 10, weight: .bold))
                Text("全部就绪")
                    .font(.system(size: 12, weight: .semibold))
            } else {
                Text("\(snapshot.grantedCount) / 3")
                    .font(.system(size: 12, weight: .semibold).monospacedDigit())
            }
        }
        .foregroundStyle(allGranted ? p.jade : p.titanium)
        .padding(.horizontal, 10)
        .padding(.vertical, 4)
        .background {
            Capsule()
                .fill(allGranted ? p.jadeWash : p.tile)
        }
        .fixedSize()
    }

    @ViewBuilder
    private func permissionRow(
        systemImage: String,
        title: String,
        caption: String,
        isGranted: Bool,
        palette p: DS.Palette,
        onAuthorize: @escaping () -> Void
    ) -> some View {
        AirInnerTile(radius: DS.innerTileRadius, padding: 10) {
            HStack(spacing: 11) {
                AirIconWell(systemImage: systemImage, size: 32, iconSize: 15, radius: DS.iconWellRadius)

                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)

                    Text(caption)
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }

                Spacer(minLength: 8)

                if isGranted {
                    HStack(spacing: 4) {
                        Image(systemName: "checkmark")
                            .font(.system(size: 10, weight: .bold))
                        Text("已授权")
                            .font(.system(size: 12, weight: .semibold))
                    }
                    .foregroundStyle(p.jade)
                    .padding(.horizontal, 10)
                    .frame(height: 28)
                    .background {
                        Capsule()
                            .fill(p.jadeWash)
                    }
                    .fixedSize()
                } else {
                    Button("授权", action: onAuthorize)
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                }
            }
        }
    }
}
