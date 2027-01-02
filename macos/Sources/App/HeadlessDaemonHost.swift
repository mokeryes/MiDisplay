import AppKit
import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - 死锁免疫主线程 RPC 派发闸门（先于 md_control_stop_ipc 解除所有在途等待）

final class MainThreadRpcDispatchGate: @unchecked Sendable {
    private let lock = NSLock()
    private var closed = false
    private var activeWaiters: [DispatchSemaphore] = []

    func close() {
        lock.lock()
        closed = true
        let pending = activeWaiters
        activeWaiters.removeAll()
        lock.unlock()
        for sem in pending {
            sem.signal()
        }
    }

    func runOnMain(
        timeoutSeconds: TimeInterval = 9.0,
        _ work: @escaping @MainActor () -> MacControlRpcCallResult
    ) -> MacControlRpcCallResult {
        if Thread.isMainThread {
            return MainActor.assumeIsolated { work() }
        }

        let sem = DispatchSemaphore(value: 0)
        lock.lock()
        if closed {
            lock.unlock()
            return .code(-32001, "Engine is shutting down")
        }
        activeWaiters.append(sem)
        lock.unlock()

        final class Box: @unchecked Sendable {
            var value: MacControlRpcCallResult?
        }
        let box = Box()

        DispatchQueue.main.async { [weak self] in
            if let self {
                self.lock.lock()
                let isClosedNow = self.closed
                self.lock.unlock()
                if isClosedNow {
                    sem.signal()
                    return
                }
            }
            box.value = work()
            sem.signal()
        }

        let waitResult = sem.wait(timeout: .now() + timeoutSeconds)
        lock.lock()
        let isClosedAfter = closed
        if let idx = activeWaiters.firstIndex(where: { $0 === sem }) {
            activeWaiters.remove(at: idx)
        }
        lock.unlock()

        if let value = box.value {
            return value
        }
        if isClosedAfter {
            return .code(-32001, "Engine is shutting down")
        }
        if waitResult == .timedOut {
            return .code(-32004, "Main thread RPC dispatch timed out")
        }
        return .code(-32603, "Empty main thread RPC dispatch result")
    }
}

// MARK: - 统一 macOS 控制面服务运行时（HeadlessDaemonHost 与 DisplaySession 共用）

@MainActor
final class MacControlServiceRuntime {
    let backend: AppStateControlBackend
    let dispatcher: MacControlRpcDispatcher
    private(set) var bridge: MacControlBridge?
    private let rpcGate = MainThreadRpcDispatchGate()
    private var stopped = false

    init(
        state: AppState,
        options: DaemonLaunchOptions,
        uiConnectedProvider: @escaping () -> Bool,
        onStopRequested: @escaping (Bool, Bool) -> Void
    ) {
        let backend = AppStateControlBackend(
            state: state,
            launchOptions: options,
            uiConnectedProvider: uiConnectedProvider,
            onStopRequested: { graceful, restoreDisplays in
                // 延迟 50ms 停机，确保 daemon.stop 的 JSON-RPC 响应完整冲刷到 CLI 套接字
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
                    onStopRequested(graceful, restoreDisplays)
                }
            }
        )
        let dispatcher = MacControlRpcDispatcher(backend: backend)
        self.backend = backend
        self.dispatcher = dispatcher

        let gate = self.rpcGate
        do {
            let createdBridge = try MacControlBridge(
                configDirOverride: options.configDir,
                engineVersion: AppBuildInfo.appVersion(),
                hostId: state.peerLink.localHostId,
                headlessMode: options.isDaemon,
                enableFileWatcher: true,
                onRpcDispatch: { [weak dispatcher] callCtx, method, paramsData in
                    gate.runOnMain {
                        guard let dispatcher else {
                            return .code(-32001, "Engine is shutting down")
                        }
                        let actor: MacControlActor = (
                            callCtx.channel == .agent
                                || callCtx.effectiveActor == UInt8(MD_CONTROL_ACTOR_AGENT)
                        ) ? .agent : .human
                        return dispatcher.dispatchMethod(
                            method: method,
                            paramsData: paramsData,
                            channel: callCtx.channel,
                            effectiveActor: actor,
                            subscriberId: "ipc:\(callCtx.peerPid)"
                        )
                    }
                },
                onConfigReload: { [weak backend] ok, payloadData in
                    guard ok else {
                        let detail = String(data: payloadData, encoding: .utf8) ?? ""
                        AppLogger.shared.warning("config.toml 外部热重载校验失败，已保留当前内存配置: \(detail)", category: .app)
                        return
                    }
                    DispatchQueue.main.async {
                        backend?.applyConfigReloadPayload(payloadData)
                    }
                }
            )
            self.bridge = createdBridge
            backend.attachControlBridge(createdBridge)

            // 首次非隔离启动且 config.toml 尚不存在时执行幂等只读旧配置迁移（严禁删改旧存储）
            if !options.isIsolatedConfigDir,
               let paths = createdBridge.getPaths(),
               !FileManager.default.fileExists(atPath: paths.configFile) {
                let baseDir = options.effectiveDataDirectoryURL()
                let peerURL = baseDir.appendingPathComponent("peer_identity.json", isDirectory: false)
                let wsURL = baseDir.appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false)
                let snap = LegacyMacConfigExporter.exportSnapshot(
                    defaults: .standard,
                    peerIdentityURL: peerURL,
                    displayWorkspaceURL: wsURL,
                    launchAtLoginProvider: { state.launchAtLoginEnabled },
                    includeSecrets: false
                )
                if snap.hasLegacyData,
                   let migrationPayload = try? LegacyMacConfigExporter.exportRustMigrationPayloadJSONData(
                       defaults: .standard,
                       peerIdentityURL: peerURL,
                       displayWorkspaceURL: wsURL,
                       launchAtLoginProvider: { state.launchAtLoginEnabled },
                       includeSecrets: true
                   ) {
                    let outcome = createdBridge.migrateLegacyJson(
                        source: "macos_defaults",
                        legacyJson: migrationPayload,
                        checkOnly: false,
                        force: false
                    )
                    AppLogger.shared.info(
                        "首次启动完成 macOS 旧配置幂等迁移 (status=\(outcome.status), legacyPreserved=true)",
                        category: .app
                    )
                }
            }

            backend.syncSmartMonitorSecretsToControlBridge()

            dispatcher.onStructuredEvent = { [weak createdBridge] topic, kind, structural, payloadData in
                _ = createdBridge?.broadcastEvent(
                    topic: topic,
                    kind: kind,
                    structural: structural,
                    payloadJson: payloadData
                )
            }

            try createdBridge.startIpc()
            if let paths = createdBridge.getPaths() {
                AppLogger.shared.info(
                    "MacControlBridge IPC 已就绪 (control=\(paths.controlEndpoint), agent=\(paths.agentEndpoint), config=\(paths.configFile), isolated=\(paths.isolated))",
                    category: .app
                )
            }
        } catch {
            AppLogger.shared.error("启动 MacControlBridge IPC 失败: \(error)", category: .app)
        }
    }

    func stop() {
        guard !stopped else { return }
        stopped = true
        // 严格顺序：先解除所有在途主线程等待，再停止 IPC、冲刷 config.toml 并销毁 Rust 句柄
        rpcGate.close()
        dispatcher.onStructuredEvent = nil
        backend.attachControlBridge(nil)
        bridge?.stopIpc()
        bridge?.destroy()
        bridge = nil
        backend.cleanupIsolatedDefaultsIfNeeded()
    }
}

// MARK: - macOS 纯无头服务引擎宿主（`--daemon`，零 GPUI / 零 Metal / 零菜单栏 / 零 Dock）

@MainActor
final class HeadlessDaemonHost: NSObject, NSApplicationDelegate {
    /// 强持有当前无头宿主实例（`NSApplication.delegate` 为 weak 引用，防止 `NSApp.run()` 期间被 ARC 提前释放）
    private static var retainedHost: HeadlessDaemonHost?

    private let options: DaemonLaunchOptions
    private let releaseLock: () -> Void

    private(set) var state: AppState?
    private(set) var promptDelegate: HeadlessEngineUiPromptDelegate?
    private(set) var controlRuntime: MacControlServiceRuntime?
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
    /// - 启动 `md_control_*` 双通道 UDS IPC 服务器与 `config.toml` 父目录热重载；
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
        VolumeHUDController.shared.isHeadlessEngineMode = true
        InputSwitchHUD.shared.isHeadlessEngineMode = true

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

        self.controlRuntime = MacControlServiceRuntime(
            state: appState,
            options: options,
            uiConnectedProvider: { false },
            onStopRequested: { [weak self] _, restoreDisplays in
                self?.requestGracefulShutdown(restoreDisplays: restoreDisplays, reason: "rpc_daemon_stop")
            }
        )

        AppLogger.shared.info(
            "HeadlessDaemonHost 已启动 (pid=\(getpid()), noLanBind=\(options.noLanBind), configDir=\(options.configDir ?? "default"))",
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

        controlRuntime?.stop()
        controlRuntime = nil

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
        self.state = nil

        AppLogger.shared.flush()
        releaseLock()
    }
}
