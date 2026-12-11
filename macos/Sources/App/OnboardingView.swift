import SwiftUI
import AppKit

@MainActor
final class OnboardingPanelController: NSObject, NSWindowDelegate {
    static let shared = OnboardingPanelController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    private static let windowSize = NSSize(width: 440, height: 390)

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

        ZStack {
            AirBackdrop(showAmbientGlow: true)

            VStack(spacing: 14) {
                // 顶部品牌头（图标 + 精简标题，无啰嗦副标题）
                VStack(spacing: 8) {
                    if let iconPath = Bundle.main.path(forResource: "AppIcon", ofType: "icns"),
                       let nsImage = NSImage(contentsOfFile: iconPath) {
                        Image(nsImage: nsImage)
                            .resizable()
                            .frame(width: 54, height: 54)
                            .clipShape(RoundedRectangle(cornerRadius: 13, style: .continuous))
                            .shadow(color: p.cardShadow, radius: 10, x: 0, y: 4)
                    } else {
                        RoundedRectangle(cornerRadius: 13, style: .continuous)
                            .fill(p.inkCapsuleFill)
                            .frame(width: 54, height: 54)
                            .overlay {
                                Image(systemName: "display")
                                    .font(.system(size: 24, weight: .semibold))
                                    .foregroundStyle(p.inkCapsuleText)
                            }
                            .shadow(color: p.cardShadow, radius: 10, x: 0, y: 4)
                    }

                    Text("欢迎使用 MiDisplay")
                        .font(.system(size: 21, weight: .bold))
                        .foregroundStyle(p.ink)
                }
                .frame(maxWidth: .infinity)

                // 中部系统权限卡片
                AirCard(padding: 16) {
                    VStack(alignment: .leading, spacing: 12) {
                        HStack(alignment: .center) {
                            Text("系统权限")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(p.ink)

                            Spacer()

                            progressBadge(snapshot: snapshot, palette: p)
                        }

                        VStack(spacing: 8) {
                            permissionRow(
                                title: "本地网络",
                                isGranted: snapshot.localNetwork == .granted,
                                palette: p
                            ) {
                                state.refreshSystemPermissions(reprobeLocalNetwork: true)
                                state.openLocalNetworkSettings()
                            }

                            permissionRow(
                                title: "蓝牙",
                                isGranted: snapshot.bluetooth == .allowed,
                                palette: p
                            ) {
                                state.openBluetoothSettings()
                            }

                            permissionRow(
                                title: "辅助功能",
                                isGranted: snapshot.accessibility,
                                palette: p
                            ) {
                                state.openAccessibilitySettings()
                            }
                        }
                    }
                }

                Spacer(minLength: 0)

                // 底部操作栏（硬性全授权门禁）
                HStack {
                    Spacer()
                    Button("进入显示器设置") {
                        Config.onboardingCompleted = true
                        UserDefaults.standard.set(
                            SettingsPane.monitors.rawValue,
                            forKey: "MonitorSwitch.lastSettingsPane"
                        )
                        onFinish()
                        state.openSettings()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 36))
                    .disabled(!snapshot.allGranted)
                    .keyboardShortcut(.defaultAction)
                }
            }
            .padding(.top, 24)
            .padding(.horizontal, 22)
            .padding(.bottom, 16)
        }
        .frame(width: 440, height: 390)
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
        Text(allGranted ? "✓ 全部就绪" : "\(snapshot.grantedCount) / 3")
            .font(.system(size: 12, weight: .semibold).monospacedDigit())
            .foregroundStyle(allGranted ? p.jade : p.titanium)
            .padding(.horizontal, 9)
            .padding(.vertical, 3)
            .background {
                Capsule()
                    .fill(allGranted ? p.jadeWash : p.tile)
            }
    }

    @ViewBuilder
    private func permissionRow(
        title: String,
        isGranted: Bool,
        palette p: DS.Palette,
        onAuthorize: @escaping () -> Void
    ) -> some View {
        HStack(spacing: 10) {
            Circle()
                .fill(isGranted ? p.jade : p.ember)
                .frame(width: 8, height: 8)

            Text(title)
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundStyle(p.ink)

            Spacer(minLength: 8)

            if isGranted {
                Text("已授权")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.jade)
                    .padding(.horizontal, 10)
                    .frame(height: 26)
                    .background {
                        Capsule()
                            .fill(p.jadeWash)
                    }
            } else {
                Button("授权", action: onAuthorize)
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
            }
        }
        .padding(.horizontal, 13)
        .padding(.vertical, 7)
        .background(p.tile, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
    }
}
