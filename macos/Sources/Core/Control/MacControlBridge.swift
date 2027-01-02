import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - Rust `md_control_*` C ABI Swift 桥接层（Phase 1 Step B）

struct MacControlPaths: Codable, Equatable, Sendable {
    let configDir: String
    let configFile: String
    let configLockFile: String
    let stateDir: String
    let stateFile: String
    let secretsFile: String
    let auditDir: String
    let instanceLockFile: String
    let controlEndpoint: String
    let agentEndpoint: String
    let isolated: Bool
    let hash8: String?

    enum CodingKeys: String, CodingKey {
        case configDir = "config_dir"
        case configFile = "config_file"
        case configLockFile = "config_lock_file"
        case stateDir = "state_dir"
        case stateFile = "state_file"
        case secretsFile = "secrets_file"
        case auditDir = "audit_dir"
        case instanceLockFile = "instance_lock_file"
        case controlEndpoint = "control_endpoint"
        case agentEndpoint = "agent_endpoint"
        case isolated
        case hash8
    }
}

struct MacControlRpcCallContext: Equatable, Sendable {
    let channel: MacControlChannel
    let effectiveActor: UInt8
    let intentFlags: UInt32
    let peerPid: UInt32
}

enum MacControlRpcCallResult: Sendable {
    /// `rc = 0`: `data` contains the JSON-RPC `result` value (empty => `null`)
    case result(Data)
    /// `rc = 1`: `data` contains the full JSON-RPC error object `{"code": ..., "message": ..., "data": ...}`
    case rpcError(Data)
    /// `rc < 0`: negative JSON-RPC error code with UTF-8 message
    case code(Int32, String)
}

/// 线程安全回调桥接上下文：在 `md_control_stop_ipc` / `md_control_destroy` 之前先行 `close()`，
/// 保证任何正在等待主线程的 IPC 工作线程立刻收到 `-32001` 退出，彻底避免关停死锁。
final class MacControlCallbackContext: @unchecked Sendable {
    typealias RpcHandler = @Sendable (MacControlRpcCallContext, String, Data) -> MacControlRpcCallResult
    typealias ReloadHandler = @Sendable (Bool, Data) -> Void

    private let lock = NSLock()
    private var closed = false
    private var rpcHandler: RpcHandler?
    private var reloadHandler: ReloadHandler?

    init(rpcHandler: RpcHandler?, reloadHandler: ReloadHandler?) {
        self.rpcHandler = rpcHandler
        self.reloadHandler = reloadHandler
    }

    var isClosed: Bool {
        lock.lock()
        defer { lock.unlock() }
        return closed
    }

    func close() {
        lock.lock()
        closed = true
        rpcHandler = nil
        reloadHandler = nil
        lock.unlock()
    }

    func invokeRpc(
        context: MacControlRpcCallContext,
        method: String,
        paramsData: Data
    ) -> MacControlRpcCallResult {
        lock.lock()
        let isClosedNow = closed
        let handler = rpcHandler
        lock.unlock()

        if isClosedNow {
            return .code(-32001, "Engine is shutting down")
        }
        guard let handler else {
            return .code(-32601, "No RPC handler registered for '\(method)'")
        }
        return handler(context, method, paramsData)
    }

    func invokeReload(ok: Bool, payloadData: Data) {
        lock.lock()
        let isClosedNow = closed
        let handler = reloadHandler
        lock.unlock()
        guard !isClosedNow, let handler else { return }
        handler(ok, payloadData)
    }
}

private func macControlAllocRustSlice(from data: Data, into outSlice: UnsafeMutablePointer<MdByteSlice>?) {
    guard let outSlice else { return }
    outSlice.pointee = MdByteSlice(ptr: nil, len: 0, cap: 0)
    guard !data.isEmpty else { return }
    data.withUnsafeBytes { raw in
        let base = raw.bindMemory(to: UInt8.self).baseAddress
        _ = md_control_alloc_slice(base, raw.count, outSlice)
    }
}

private func macControlOnRpcDispatch(
    userData: UnsafeMutableRawPointer?,
    channelRaw: UInt8,
    effectiveActor: UInt8,
    intentFlags: UInt32,
    peerPid: UInt32,
    methodPtr: UnsafePointer<CChar>?,
    paramsPtr: UnsafePointer<UInt8>?,
    paramsLen: Int,
    outResponse: UnsafeMutablePointer<MdByteSlice>?
) -> Int32 {
    guard let userData else {
        macControlAllocRustSlice(from: Data("Missing callback context".utf8), into: outResponse)
        return -32603
    }
    let ctx = Unmanaged<MacControlCallbackContext>.fromOpaque(userData).takeUnretainedValue()
    let method = methodPtr.map { String(cString: $0) } ?? ""
    let paramsData: Data
    if let paramsPtr, paramsLen > 0 {
        paramsData = Data(bytes: paramsPtr, count: paramsLen)
    } else {
        paramsData = Data("{}".utf8)
    }
    let channel: MacControlChannel = (channelRaw == UInt8(MD_CONTROL_CHANNEL_AGENT)) ? .agent : .control
    let callCtx = MacControlRpcCallContext(
        channel: channel,
        effectiveActor: effectiveActor,
        intentFlags: intentFlags,
        peerPid: peerPid
    )

    switch ctx.invokeRpc(context: callCtx, method: method, paramsData: paramsData) {
    case .result(let data):
        macControlAllocRustSlice(from: data, into: outResponse)
        return 0
    case .rpcError(let data):
        macControlAllocRustSlice(from: data, into: outResponse)
        return 1
    case .code(let code, let message):
        macControlAllocRustSlice(from: Data(message.utf8), into: outResponse)
        return code < 0 ? code : -32603
    }
}

private func macControlOnConfigReload(
    userData: UnsafeMutableRawPointer?,
    ok: UInt8,
    payloadPtr: UnsafePointer<UInt8>?,
    payloadLen: Int
) {
    guard let userData else { return }
    let ctx = Unmanaged<MacControlCallbackContext>.fromOpaque(userData).takeUnretainedValue()
    let payload: Data
    if let payloadPtr, payloadLen > 0 {
        payload = Data(bytes: payloadPtr, count: payloadLen)
    } else {
        payload = Data()
    }
    ctx.invokeReload(ok: ok != 0, payloadData: payload)
}

private func macControlOnLog(
    userData: UnsafeMutableRawPointer?,
    level: UInt8,
    domainPtr: UnsafePointer<CChar>?,
    msgPtr: UnsafePointer<CChar>?
) {
    _ = userData
    let domain = domainPtr.map { String(cString: $0) } ?? "control"
    let msg = msgPtr.map { String(cString: $0) } ?? ""
    switch level {
    case 0: AppLogger.shared.debug("[\(domain)] \(msg)", category: .app)
    case 1: AppLogger.shared.info("[\(domain)] \(msg)", category: .app)
    case 2: AppLogger.shared.warning("[\(domain)] \(msg)", category: .app)
    default: AppLogger.shared.error("[\(domain)] \(msg)", category: .app)
    }
}

enum MacControlBridgeError: Error, Equatable, CustomStringConvertible {
    case createFailed(Int32)
    case startIpcFailed(Int32)
    case destroyed

    var description: String {
        switch self {
        case .createFailed(let code): return "md_control_create failed (status=\(code))"
        case .startIpcFailed(let code): return "md_control_start_ipc failed (status=\(code))"
        case .destroyed: return "MacControlBridge already destroyed"
        }
    }
}

/// 持有 Rust `MdControlHost*` 生命周期与全部 `md_control_*` C ABI 封装。
final class MacControlBridge: @unchecked Sendable {
    private let stateLock = NSLock()
    private var host: OpaquePointer?
    private let callbackContext: MacControlCallbackContext
    private var retainedContextPtr: UnsafeMutableRawPointer?
    private var ipcStarted = false

    init(
        configDirOverride: String?,
        engineVersion: String,
        hostId: String,
        headlessMode: Bool,
        enableFileWatcher: Bool = true,
        onRpcDispatch: MacControlCallbackContext.RpcHandler?,
        onConfigReload: MacControlCallbackContext.ReloadHandler?
    ) throws {
        let cbCtx = MacControlCallbackContext(rpcHandler: onRpcDispatch, reloadHandler: onConfigReload)
        self.callbackContext = cbCtx
        let rawCtx = Unmanaged.passRetained(cbCtx).toOpaque()
        self.retainedContextPtr = rawCtx

        var outHost: OpaquePointer?
        let status: Int32 = withOptionalCString(configDirOverride) { cfgDirPtr in
            engineVersion.withCString { verPtr in
                hostId.withCString { hostIdPtr in
                    var cfg = MdControlHostConfig(
                        abi_version: UInt32(MD_CORE_ABI_VERSION),
                        config_dir_override_utf8: cfgDirPtr,
                        engine_version_utf8: verPtr,
                        host_id_utf8: hostIdPtr,
                        headless_mode: headlessMode ? 1 : 0,
                        enable_file_watcher: enableFileWatcher ? 1 : 0,
                        _reserved: (0, 0, 0, 0, 0, 0),
                        user_data: rawCtx,
                        on_rpc_dispatch: macControlOnRpcDispatch,
                        on_config_reload: macControlOnConfigReload,
                        on_log: macControlOnLog
                    )
                    return md_control_create(&cfg, &outHost)
                }
            }
        }

        guard status == Int32(MD_OK.rawValue), let created = outHost else {
            cbCtx.close()
            Unmanaged<MacControlCallbackContext>.fromOpaque(rawCtx).release()
            self.retainedContextPtr = nil
            throw MacControlBridgeError.createFailed(status)
        }
        self.host = created
    }

    deinit {
        destroy()
    }

    func startIpc() throws {
        stateLock.lock()
        guard let h = host else {
            stateLock.unlock()
            throw MacControlBridgeError.destroyed
        }
        if ipcStarted {
            stateLock.unlock()
            return
        }
        ipcStarted = true
        stateLock.unlock()

        let status = md_control_start_ipc(h)
        if status != Int32(MD_OK.rawValue) {
            stateLock.lock()
            ipcStarted = false
            stateLock.unlock()
            throw MacControlBridgeError.startIpcFailed(status)
        }
    }

    func stopIpc() {
        // 先关闭回调上下文，避免任何阻塞在主线程派发的在途 RPC 阻塞停机
        callbackContext.close()

        stateLock.lock()
        guard let h = host else {
            stateLock.unlock()
            return
        }
        let wasStarted = ipcStarted
        ipcStarted = false
        stateLock.unlock()

        if wasStarted {
            _ = md_control_stop_ipc(h)
        }
        _ = md_control_config_flush(h)
    }

    func destroy() {
        callbackContext.close()

        stateLock.lock()
        let h = host
        host = nil
        let wasStarted = ipcStarted
        ipcStarted = false
        let ctxPtr = retainedContextPtr
        retainedContextPtr = nil
        stateLock.unlock()

        if let h {
            if wasStarted {
                _ = md_control_stop_ipc(h)
            }
            _ = md_control_config_flush(h)
            md_control_destroy(h)
        }
        if let ctxPtr {
            Unmanaged<MacControlCallbackContext>.fromOpaque(ctxPtr).release()
        }
    }

    func getPaths() -> MacControlPaths? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st = md_control_get_paths_json(h, &slice)
        guard st == Int32(MD_OK.rawValue), let data = Self.consumeSlice(slice) else { return nil }
        return try? JSONDecoder().decode(MacControlPaths.self, from: data)
    }

    func uiStatusJson() -> Data? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st = md_control_ui_status_json(h, &slice)
        guard st == Int32(MD_OK.rawValue) else {
            Self.freeSliceIfNeeded(slice)
            return nil
        }
        return Self.consumeSlice(slice)
    }

    func sendUiDirective(
        action: String,
        paramsJson: Data = Data("{}".utf8)
    ) -> (status: Int32, data: Data?) {
        guard let h = liveHost() else { return (Int32(MD_ERR_NOT_INITIALIZED.rawValue), nil) }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = action.withCString { actionPtr in
            paramsJson.withUnsafeBytes { raw in
                let base = raw.bindMemory(to: UInt8.self).baseAddress
                return md_control_send_ui_directive(h, actionPtr, base, raw.count, &slice)
            }
        }
        return (st, Self.consumeSlice(slice))
    }

    @discardableResult
    func broadcastEvent(
        topic: String,
        kind: String,
        structural: Bool,
        payloadJson: Data
    ) -> UInt64? {
        guard let h = liveHost() else { return nil }
        var seq: UInt64 = 0
        let st: Int32 = topic.withCString { topicPtr in
            kind.withCString { kindPtr in
                payloadJson.withUnsafeBytes { raw in
                    let base = raw.bindMemory(to: UInt8.self).baseAddress
                    return md_control_broadcast_event(
                        h,
                        topicPtr,
                        kindPtr,
                        structural ? 1 : 0,
                        base,
                        raw.count,
                        &seq
                    )
                }
            }
        }
        return st == Int32(MD_OK.rawValue) ? seq : nil
    }

    func configGetJson(key: String? = nil) -> Data? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = withOptionalCString(key) { keyPtr in
            md_control_config_get_json(h, keyPtr, &slice)
        }
        guard st == Int32(MD_OK.rawValue) else {
            Self.freeSliceIfNeeded(slice)
            return nil
        }
        return Self.consumeSlice(slice)
    }

    func configSetJson(entriesJson: Data, dryRun: Bool = false) -> (status: Int32, data: Data?) {
        guard let h = liveHost() else { return (Int32(MD_ERR_NOT_INITIALIZED.rawValue), nil) }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = entriesJson.withUnsafeBytes { raw in
            let base = raw.bindMemory(to: UInt8.self).baseAddress
            return md_control_config_set_json(h, base, raw.count, dryRun ? 1 : 0, &slice)
        }
        return (st, Self.consumeSlice(slice))
    }

    func configUnsetJson(keysJson: Data) -> (status: Int32, data: Data?) {
        guard let h = liveHost() else { return (Int32(MD_ERR_NOT_INITIALIZED.rawValue), nil) }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = keysJson.withUnsafeBytes { raw in
            let base = raw.bindMemory(to: UInt8.self).baseAddress
            return md_control_config_unset_json(h, base, raw.count, &slice)
        }
        return (st, Self.consumeSlice(slice))
    }

    static func configValidateToml(_ tomlText: String) -> Data? {
        let bytes = Data(tomlText.utf8)
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = bytes.withUnsafeBytes { raw in
            let base = raw.bindMemory(to: UInt8.self).baseAddress
            return md_control_config_validate_toml(base, raw.count, &slice)
        }
        // 注意：TOML 语法/Schema 错误时 md_control_config_validate_toml 返回 MD_ERR_PROTO 并同时写入 {"valid":false,"errors":[...]}
        if let data = Self.consumeSlice(slice), !data.isEmpty {
            return data
        }
        return st == Int32(MD_OK.rawValue) ? Data("{\"valid\":true,\"errors\":[]}".utf8) : nil
    }

    func configReload() -> (status: Int32, data: Data?) {
        guard let h = liveHost() else { return (Int32(MD_ERR_NOT_INITIALIZED.rawValue), nil) }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st = md_control_config_reload(h, &slice)
        return (st, Self.consumeSlice(slice))
    }

    @discardableResult
    func configFlush() -> Bool {
        guard let h = liveHost() else { return false }
        return md_control_config_flush(h) == Int32(MD_OK.rawValue)
    }

    func migrateLegacyJson(
        source: String = "macos_defaults",
        legacyJson: Data,
        checkOnly: Bool = false,
        force: Bool = false
    ) -> (status: Int32, data: Data?) {
        guard let h = liveHost() else { return (Int32(MD_ERR_NOT_INITIALIZED.rawValue), nil) }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = source.withCString { srcPtr in
            legacyJson.withUnsafeBytes { raw in
                let base = raw.bindMemory(to: UInt8.self).baseAddress
                return md_control_config_migrate_legacy_json(
                    h,
                    srcPtr,
                    base,
                    raw.count,
                    checkOnly ? 1 : 0,
                    force ? 1 : 0,
                    &slice
                )
            }
        }
        return (st, Self.consumeSlice(slice))
    }

    func stateGetJson() -> Data? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st = md_control_state_get_json(h, &slice)
        guard st == Int32(MD_OK.rawValue) else {
            Self.freeSliceIfNeeded(slice)
            return nil
        }
        return Self.consumeSlice(slice)
    }

    @discardableResult
    func stateMergeJson(_ patchJson: Data) -> Bool {
        guard let h = liveHost() else { return false }
        let st: Int32 = patchJson.withUnsafeBytes { raw in
            let base = raw.bindMemory(to: UInt8.self).baseAddress
            return md_control_state_merge_json(h, base, raw.count)
        }
        return st == Int32(MD_OK.rawValue)
    }

    func getBleToken(monitorId: String) -> String? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = monitorId.withCString { idPtr in
            md_control_secrets_get_ble_token(h, idPtr, &slice)
        }
        guard st == Int32(MD_OK.rawValue), let data = Self.consumeSlice(slice), !data.isEmpty else {
            return nil
        }
        return String(data: data, encoding: .utf8)
    }

    /// 传入 `nil` 或空串会从 `secrets.json` 中删除该显示器对应的陈旧 BLE Token。
    @discardableResult
    func setBleToken(monitorId: String, token: String?) -> Bool {
        guard let h = liveHost() else { return false }
        let normalized = token?.trimmingCharacters(in: .whitespacesAndNewlines)
        let effective = (normalized?.isEmpty == false) ? normalized : nil
        let st: Int32 = monitorId.withCString { idPtr in
            withOptionalCString(effective) { tokPtr in
                md_control_secrets_set_ble_token(h, idPtr, tokPtr)
            }
        }
        return st == Int32(MD_OK.rawValue)
    }

    func getPeerIdentityJson() -> Data? {
        guard let h = liveHost() else { return nil }
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st = md_control_secrets_get_peer_identity_json(h, &slice)
        guard st == Int32(MD_OK.rawValue) else {
            Self.freeSliceIfNeeded(slice)
            return nil
        }
        return Self.consumeSlice(slice)
    }

    @discardableResult
    func setPeerIdentityJson(_ json: Data) -> Bool {
        guard let h = liveHost() else { return false }
        let st: Int32 = json.withUnsafeBytes { raw in
            let base = raw.bindMemory(to: UInt8.self).baseAddress
            return md_control_secrets_set_peer_identity_json(h, base, raw.count)
        }
        return st == Int32(MD_OK.rawValue)
    }

    static func resolveTargetJson(
        selector: String,
        candidatesJson: Data,
        allowAll: Bool,
        cursorAvailable: Bool
    ) -> (status: Int32, data: Data?) {
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let st: Int32 = selector.withCString { selPtr in
            candidatesJson.withUnsafeBytes { raw in
                let base = raw.bindMemory(to: UInt8.self).baseAddress
                return md_control_resolve_target_json(
                    selPtr,
                    base,
                    raw.count,
                    allowAll ? 1 : 0,
                    cursorAvailable ? 1 : 0,
                    &slice
                )
            }
        }
        return (st, Self.consumeSlice(slice))
    }

    // MARK: - 内部辅助

    private func liveHost() -> OpaquePointer? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return host
    }

    private static func consumeSlice(_ slice: MdByteSlice) -> Data? {
        defer { freeSliceIfNeeded(slice) }
        guard let ptr = slice.ptr, slice.len > 0 else {
            return Data()
        }
        return Data(bytes: ptr, count: slice.len)
    }

    private static func freeSliceIfNeeded(_ slice: MdByteSlice) {
        if slice.ptr != nil || slice.cap > 0 {
            md_core_free_slice(slice)
        }
    }
}

private func withOptionalCString<R>(_ string: String?, _ body: (UnsafePointer<CChar>?) -> R) -> R {
    guard let string, !string.isEmpty else {
        return body(nil)
    }
    return string.withCString { body($0) }
}
