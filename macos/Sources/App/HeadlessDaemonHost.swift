import AppKit
import Darwin
import Foundation

// MARK: - macOS 纯无头服务引擎宿主（`--daemon`，零 GPUI / 零 Metal / 零菜单栏 / 零 Dock）

@MainActor
final class HeadlessDaemonHost: NSObject, NSApplicationDelegate {
    /// 强持有当前无头宿主实例（`NSApplication.delegate` 为 weak 引用，防止 `NSApp.run()` 期间被 ARC 提前释放）
    private static var retainedHost: HeadlessDaemonHost?

    private let options: DaemonLaunchOptions
    private let releaseLock: () -> Void

    private(set) var state: AppState?
    private(set) var promptDelegate: HeadlessEngineUiPromptDelegate?
    private(set) var controlBackend: AppStateControlBackend?
    private(set) var rpcDispatcher: MacControlRpcDispatcher?
    private var signalSources: [DispatchSourceSignal] = []
    private var hasShutDown = false

    init(options: DaemonLaunchOptions, releaseLock: @escaping () -> Void) {
        self.options = options
        self.releaseLock = releaseLock
        super.init()
    }

    /// 以纯无头 `NSApplication` 事件循环启动服务引擎：
    /// - `NSApplication.shared.setActivationPolicy(.prohibited)`（零 Dock 图标、零 Dock 弹跳）；
    /// - 零 `md_run`、零 GPUI、零 Metal、零 `NSStatusItem`；
    /// - 完整拉起 `AppState`（BLE/ADB/DDC/Audio/KVM/Clipboard/Peer，遵循 `--no-lan-bind` 与 `--config-dir`）；
    /// - 挂接 `SIGTERM`/`SIGINT`/`SIGHUP` 优雅退出恢复链路与 `application(_:open:)` 无头 URL 处理。
    static func run(options: DaemonLaunchOptions, releaseLock: @escaping () -> Void) {
        let app = NSApplication.shared
        app.setActivationPolicy(.prohibited)

        let delegate = HeadlessDaemonHost(options: options, releaseLock: releaseLock)
        retainedHost = delegate
        // 在 NSApp.run() 之前即注册信号源，彻底消除启动窗口内 SIGTERM 被 SIG_IGN 吞没的竞态
        delegate.installSignalHandlers()
        app.delegate = delegate
        app.run()
        retainedHost = nil
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.prohibited)

        let headlessPrompt = HeadlessEngineUiPromptDelegate()
        let appState = AppState(
            deferStartupServices: false,
            isHeadlessDaemon: true,
            disableLanBind: options.noLanBind,
            configDirURL: options.configDirURL,
            uiPromptDelegate: headlessPrompt
        )
        self.promptDelegate = headlessPrompt
        self.state = appState

        appState.onRequestGracefulQuit = { [weak self] in
            self?.requestGracefulShutdown(restoreDisplays: true, reason: "app_state_quit")
        }

        // 仅非隔离模式探测旧 UserDefaults 迁移；隔离 --config-dir 严禁污染或偷读宿主机 UserDefaults
        let baseDir = options.effectiveDataDirectoryURL()
        let legacyHasData: Bool
        if !options.isIsolatedConfigDir {
            let legacySnapshot = LegacyMacConfigExporter.exportSnapshot(
                defaults: .standard,
                peerIdentityURL: baseDir.appendingPathComponent("peer_identity.json", isDirectory: false),
                displayWorkspaceURL: baseDir.appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false),
                launchAtLoginProvider: { appState.launchAtLoginEnabled },
                includeSecrets: false
            )
            legacyHasData = legacySnapshot.hasLegacyData
        } else {
            legacyHasData = false
        }

        let backend = AppStateControlBackend(
            state: appState,
            launchOptions: options,
            uiConnectedProvider: { false },
            ipcPathProvider: { "" },
            onStopRequested: { [weak self] _, restoreDisplays in
                self?.requestGracefulShutdown(restoreDisplays: restoreDisplays, reason: "rpc_daemon_stop")
            }
        )
        self.controlBackend = backend
        self.rpcDispatcher = MacControlRpcDispatcher(backend: backend)

        AppLogger.shared.info(
            "HeadlessDaemonHost 已启动 (pid=\(getpid()), noLanBind=\(options.noLanBind), configDir=\(options.configDir ?? "default"), legacyData=\(legacyHasData))",
            category: .app
        )
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        for url in urls {
            guard let scheme = url.scheme?.lowercased(),
                  ["midisplay", "monitorswitch"].contains(scheme) else {
                continue
            }
            AppLogger.shared.info("HeadlessDaemonHost 收到 URL scheme 请求: \(url.scheme ?? "")://\(url.host ?? "")", category: .app)
            state?.handleOpenURL(url)
        }
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        performGracefulShutdown(restoreDisplays: true, reason: "app_should_terminate")
        return .terminateNow
    }

    func applicationWillTerminate(_ notification: Notification) {
        performGracefulShutdown(restoreDisplays: true, reason: "app_will_terminate")
    }

    // MARK: - 信号监听与幂等优雅停机

    private func installSignalHandlers() {
        for sig in [SIGINT, SIGTERM, SIGHUP] {
            signal(sig, SIG_IGN)
            let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
            source.setEventHandler { [weak self] in
                MainActor.assumeIsolated {
                    self?.requestGracefulShutdown(restoreDisplays: true, reason: "signal_\(sig)")
                }
            }
            source.resume()
            signalSources.append(source)
        }
    }

    func requestGracefulShutdown(restoreDisplays: Bool, reason: String) {
        performGracefulShutdown(restoreDisplays: restoreDisplays, reason: reason)
        NSApp.terminate(nil)
    }

    private func performGracefulShutdown(restoreDisplays: Bool, reason: String) {
        guard !hasShutDown else { return }
        hasShutDown = true

        AppLogger.shared.info(
            "HeadlessDaemonHost 开始优雅退出 (reason=\(reason), restoreDisplays=\(restoreDisplays))",
            category: .app
        )

        for source in signalSources {
            source.cancel()
        }
        signalSources.removeAll()

        if let state {
            state.stopBleDiscovery()
            if restoreDisplays {
                state.restoreSystemDisplaysBeforeExit()
            } else {
                state.audioMixer.stop()
                state.screenCalibration.stop()
                state.softKvm.stop()
                state.clipboardSync.stop()
                state.peerLink.stop()
                state.releasePortHostsBeforeExit()
            }
        }
        controlBackend?.cleanupIsolatedDefaultsIfNeeded()
        self.controlBackend = nil
        self.state = nil
        self.rpcDispatcher = nil

        AppLogger.shared.flush()
        releaseLock()
    }
}
