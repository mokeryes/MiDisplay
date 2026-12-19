// MiDisplay — Redmi G Pro 27U 多显示器控制工具（菜单栏 + Dock）
// 原理与命令提取自 YiHoooong/Mimonitor_Toolbox（MIT）：
//   切源: am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY
//         -n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity --ei input <ID> -f 0x10000000
//   读源: settings get global mitv.tvplayer.hdmi.last.source
//   ID:   23=HDMI1 24=HDMI2 29=DP 30=USB-C
import SwiftUI
import AppKit

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var appState: AppState?
    private var menuBarController: MenuBarController?
    private var galleryWindowController: UIThemeGalleryWindowController?
    private var isIsolatedPreviewMode = false
    private var terminationSignalSources: [DispatchSourceSignal] = []

    func applicationWillFinishLaunching(_ notification: Notification) {
        // midisplay:// / monitorswitch:// 链接（脚本或 AI 助手触发一键配置）
        NSAppleEventManager.shared().setEventHandler(
            self,
            andSelector: #selector(handleGetURLEvent(_:withReplyEvent:)),
            forEventClass: AEEventClass(kInternetEventClass),
            andEventID: AEEventID(kAEGetURL)
        )
    }

    @objc private func handleGetURLEvent(_ event: NSAppleEventDescriptor, withReplyEvent reply: NSAppleEventDescriptor) {
        guard !isIsolatedPreviewMode else { return }
        guard let text = event.paramDescriptor(forKeyword: keyDirectObject)?.stringValue,
              let url = URL(string: text) else { return }
        // 冷启动时 URL 事件可能早于 AppState 创建，稍等一拍再处理
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
            AppState.current?.handleOpenURL(url)
        }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        if UITheme.PreviewLaunchMode.from(environment: ProcessInfo.processInfo.environment) {
            isIsolatedPreviewMode = true
            NSApp.setActivationPolicy(.regular)
            installStandardMenus()
            installTerminationSignalHandlers()
            let controller = UIThemeGalleryWindowController()
            self.galleryWindowController = controller
            controller.showWindowAndActivate()
            return
        }

        let state = AppState()
        self.appState = state
        self.menuBarController = MenuBarController(state: state)

        let buildHeader = AppBuildInfo.startupFingerprintHeader()
        let displaySnapshot = state.displayManager.diagnosticSnapshotSummary(displays: state.systemDisplays)
        AppLogger.shared.info(
            "\(buildHeader) debug=\(state.debugLoggingEnabled) \(displaySnapshot)",
            category: .app
        )

        state.applyDockPolicy()
        installStandardMenus()
        installTerminationSignalHandlers()
    }

    func applicationWillTerminate(_ notification: Notification) {
        if isIsolatedPreviewMode {
            return
        }
        AppLogger.shared.info("应用即将退出，开始恢复软关闭屏幕与色彩曲线", category: .app)
        // 软关闭的屏幕只有本应用能重新打开：退出前必须全部恢复，否则用户只能注销重登
        appState?.restoreSystemDisplaysBeforeExit()
        AppLogger.shared.info("=== MiDisplay 退出完成 ===", category: .app)
        AppLogger.shared.flush()
    }

    /// SIGTERM / SIGINT（如 install.sh 的 pkill、注销）默认直接杀进程、不走 applicationWillTerminate，
    /// 这里改为走正常退出流程，保证屏幕得到恢复。
    private func installTerminationSignalHandlers() {
        for sig in [SIGTERM, SIGINT] {
            signal(sig, SIG_IGN)
            let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
            source.setEventHandler {
                NSApp.terminate(nil)
            }
            source.resume()
            terminationSignalSources.append(source)
        }
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if isIsolatedPreviewMode {
            galleryWindowController?.showWindowAndActivate()
            return true
        }
        // 菜单栏浮动面板为无标题栏面板，这里仅检测是否有可见的普通主窗口；若无则打开主控制窗或首次引导。
        let hasVisibleAppWindow = sender.windows.contains {
            $0.isVisible && $0.canBecomeKey && $0.styleMask.contains(.titled)
        }
        if !hasVisibleAppWindow {
            AppState.current?.openMainWindowOrOnboarding()
        }
        return true
    }

    /// 遵循 macOS HIG（the-menu-bar.md & settings.md）：确保常驻 Dock 时具备标准 App 菜单与 ⌘, / ⌘R / ⌘W 快捷键
    private func installStandardMenus() {
        let mainMenu = NSApp.mainMenu ?? NSMenu()
        if NSApp.mainMenu == nil {
            NSApp.mainMenu = mainMenu
        }

        // 确保应用主菜单包含「设置… (⌘,)」「刷新全部 (⌘R)」「退出 (⌘Q)」
        let appMenuItem: NSMenuItem
        if let existing = mainMenu.items.first {
            appMenuItem = existing
        } else {
            appMenuItem = NSMenuItem()
            mainMenu.addItem(appMenuItem)
        }
        let appMenu = NSMenu(title: "MiDisplay")
        appMenu.addItem(withTitle: "关于 MiDisplay", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())

        let settingsItem = NSMenuItem(title: "设置…", action: #selector(openSettingsCommand), keyEquivalent: ",")
        settingsItem.target = self
        appMenu.addItem(settingsItem)

        let refreshItem = NSMenuItem(title: "刷新显示器状态", action: #selector(refreshAllCommand), keyEquivalent: "r")
        refreshItem.target = self
        appMenu.addItem(refreshItem)

        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "隐藏 MiDisplay", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        let hideOthers = NSMenuItem(title: "隐藏其他", action: #selector(NSApplication.hideOtherApplications(_:)), keyEquivalent: "h")
        hideOthers.keyEquivalentModifierMask = [.command, .option]
        appMenu.addItem(hideOthers)
        appMenu.addItem(withTitle: "全部显示", action: #selector(NSApplication.unhideAllApplications(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "退出 MiDisplay", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu

        // 编辑菜单：保证文本框内 ⌘C / ⌘V / ⌘X / ⌘A 正常工作
        if !mainMenu.items.contains(where: { $0.submenu?.title == "编辑" }) {
            let editMenuItem = NSMenuItem()
            let editMenu = NSMenu(title: "编辑")
            editMenu.addItem(withTitle: "剪切", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
            editMenu.addItem(withTitle: "拷贝", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
            editMenu.addItem(withTitle: "粘贴", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
            editMenu.addItem(withTitle: "全选", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
            editMenuItem.submenu = editMenu
            mainMenu.addItem(editMenuItem)
        }

        // 窗口菜单：保证 ⌘W 关闭当前窗口 / ⌘M 最小化正常工作
        if !mainMenu.items.contains(where: { $0.submenu?.title == "窗口" }) {
            let windowMenuItem = NSMenuItem()
            let windowMenu = NSMenu(title: "窗口")
            windowMenu.addItem(withTitle: "关闭窗口", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
            windowMenu.addItem(withTitle: "最小化", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
            windowMenu.addItem(.separator())
            let showMainItem = NSMenuItem(title: "显示主控制窗口", action: #selector(openMainWindowCommand), keyEquivalent: "1")
            showMainItem.target = self
            windowMenu.addItem(showMainItem)
            windowMenuItem.submenu = windowMenu
            mainMenu.addItem(windowMenuItem)
            NSApp.windowsMenu = windowMenu
        }
    }

    @objc private func openSettingsCommand() {
        if let adapter = menuBarController?.transition, adapter.isNewShellEnabled {
            _ = adapter.openControlCenter(explicitRoute: nil, fromQuickPanel: false)
        } else {
            AppState.current?.openSettings()
        }
    }

    @objc private func refreshAllCommand() {
        if let adapter = menuBarController?.transition, adapter.isNewShellEnabled {
            _ = adapter.send(.refresh)
        } else {
            AppState.current?.refreshAll()
        }
    }

    @objc private func openMainWindowCommand() {
        if let adapter = menuBarController?.transition, adapter.isNewShellEnabled, let state = appState {
            menuBarController?.closePanel()
            MainWindowController.shared.show(state: state)
        } else {
            AppState.current?.openMainWindowOrOnboarding()
        }
    }
}

@main
enum MiDisplayApp {
    @MainActor
    static func main() {
        let app = NSApplication.shared
        let delegate = AppDelegate()
        app.delegate = delegate
        withExtendedLifetime(delegate) {
            app.run()
        }
    }
}
