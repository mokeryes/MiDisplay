import Foundation

/// 管道数据收集器：readabilityHandler 多线程回调安全累积
private final class PipeCollector {
    private let lock = NSLock()
    private var data = Data()

    func append(_ chunk: Data) {
        lock.lock()
        data.append(chunk)
        lock.unlock()
    }

    var text: String {
        lock.lock()
        defer { lock.unlock() }
        return String(data: data, encoding: .utf8) ?? ""
    }
}

struct AdbProbeResult: Equatable {
    let online: Bool
    let latencyMs: Int?
    let errorDetail: String?
    let needsLocalNetworkPermission: Bool
}

final class Adb {
    private static let binaryLock = NSLock()
    private static var cachedBinary: String?

    /// 按显示器地址隔离的串行队列：单台显示器 I/O 严格串行，多台显示器彼此并发互不阻塞
    private static let queueLock = NSLock()
    private static var queues: [String: DispatchQueue] = [:]

    private static func queue(for address: String) -> DispatchQueue {
        queueLock.lock()
        defer { queueLock.unlock() }
        if let existing = queues[address] {
            return existing
        }
        let created = DispatchQueue(label: "monitorswitch.adb.io.\(address)", qos: .userInitiated)
        queues[address] = created
        return created
    }

    static var defaultBinaryCandidates: [String] {
        [
            "/opt/homebrew/bin/adb",
            "/usr/local/bin/adb",
            NSHomeDirectory() + "/Library/Android/sdk/platform-tools/adb",
        ]
    }

    /// 随应用包内置的 adb 路径（build.sh 打入 Contents/Resources/adb）
    static var bundledBinaryPath: String? {
        Bundle.main.url(forResource: "adb", withExtension: nil)?.path
    }

    /// 解析 `/bin/zsh -lc "command -v adb"` 的输出：
    /// 按换行切分，从后往前取最后一个非空白且以 `/` 开头的行，防止用户 `.zshrc` 打印欢迎语导致匹配失败。
    static func parseCommandVOutput(_ raw: String) -> String? {
        for rawLine in raw.components(separatedBy: .newlines).reversed() {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if !line.isEmpty && line.hasPrefix("/") {
                return line
            }
        }
        return nil
    }

    /// 按优先级探测可用的 adb 路径（纯函数，便于单元测试注入）：
    /// 1. 应用包内置 `Contents/Resources/adb`
    /// 2. 常见安装路径（`/opt/homebrew/bin/adb`、`/usr/local/bin/adb`、`~/Library/Android/sdk/platform-tools/adb`）
    /// 3. 登录 shell `command -v adb` 输出经 `parseCommandVOutput` 提取出的绝对路径
    static func resolveBinaryPath(
        bundledPath: String?,
        candidates: [String] = defaultBinaryCandidates,
        isExecutable: (String) -> Bool = { FileManager.default.isExecutableFile(atPath: $0) },
        shellFallback: () -> String?
    ) -> String? {
        if let bundled = bundledPath?.trimmingCharacters(in: .whitespacesAndNewlines),
           !bundled.isEmpty,
           isExecutable(bundled) {
            return bundled
        }
        for rawCandidate in candidates {
            let candidate = rawCandidate.trimmingCharacters(in: .whitespacesAndNewlines)
            if !candidate.isEmpty && isExecutable(candidate) {
                return candidate
            }
        }
        if let rawShellOutput = shellFallback(),
           let parsed = parseCommandVOutput(rawShellOutput),
           isExecutable(parsed) {
            return parsed
        }
        return nil
    }

    static func binary() -> String? {
        binaryLock.lock()
        if let cached = cachedBinary {
            binaryLock.unlock()
            return cached
        }
        binaryLock.unlock()

        let resolved = resolveBinaryPath(
            bundledPath: bundledBinaryPath,
            candidates: defaultBinaryCandidates,
            isExecutable: { FileManager.default.isExecutableFile(atPath: $0) },
            shellFallback: {
                let which = run("/bin/zsh", ["-lc", "command -v adb"])
                return which.code == 0 ? which.out : nil
            }
        )
        if let resolved {
            binaryLock.lock()
            cachedBinary = resolved
            binaryLock.unlock()
        }
        return resolved
    }

    private static func run(_ path: String, _ args: [String], timeout: TimeInterval = 3) -> (code: Int32, out: String, err: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = args
        let stdoutPipe = Pipe()
        let stderrPipe = Pipe()
        process.standardOutput = stdoutPipe
        process.standardError = stderrPipe

        // 后台持续排空两个管道：子进程写满 64KB 缓冲会阻塞在 write 上导致永久死锁
        let out = PipeCollector()
        let err = PipeCollector()
        let outDone = DispatchSemaphore(value: 0)
        let errDone = DispatchSemaphore(value: 0)
        stdoutPipe.fileHandleForReading.readabilityHandler = { handle in
            let chunk = handle.availableData
            out.append(chunk)
            if chunk.isEmpty {
                handle.readabilityHandler = nil
                outDone.signal()
            }
        }
        stderrPipe.fileHandleForReading.readabilityHandler = { handle in
            let chunk = handle.availableData
            err.append(chunk)
            if chunk.isEmpty {
                handle.readabilityHandler = nil
                errDone.signal()
            }
        }

        let exited = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in exited.signal() }

        do {
            try process.run()
        } catch {
            stdoutPipe.fileHandleForReading.readabilityHandler = nil
            stderrPipe.fileHandleForReading.readabilityHandler = nil
            return (-1, "", error.localizedDescription)
        }
        // 超时强杀：adb 碰上网络抖动可能无限挂起，绝不能拖死调用线程。
        // 用退出回调唤醒而非轮询，避免给每条命令（及 RTT 采样）平白加上几十毫秒。
        if exited.wait(timeout: .now() + timeout) == .timedOut {
            process.terminate()
            if exited.wait(timeout: .now() + 0.3) == .timedOut {
                kill(process.processIdentifier, SIGKILL)
            }
            stdoutPipe.fileHandleForReading.readabilityHandler = nil
            stderrPipe.fileHandleForReading.readabilityHandler = nil
            return (-1, "", "timeout")
        }
        // 等两个管道读到 EOF 再取结果；adb 拉起的守护进程可能继承并长期占住管道写端，所以只等很短时间
        let drainDeadline = DispatchTime.now() + 0.2
        _ = outDone.wait(timeout: drainDeadline)
        _ = errDone.wait(timeout: drainDeadline)
        stdoutPipe.fileHandleForReading.readabilityHandler = nil
        stderrPipe.fileHandleForReading.readabilityHandler = nil
        let text = out.text.trimmingCharacters(in: .whitespacesAndNewlines)
        let errText = err.text.trimmingCharacters(in: .whitespacesAndNewlines)
        return (process.terminationStatus, text, errText)
    }

    /// 重启本机 adb 守护进程（授予 macOS「本地网络」权限后必须重启旧守护进程才会生效）
    static func restartServer() {
        guard let bin = binary() else { return }
        _ = run(bin, ["kill-server"], timeout: 3)
        _ = run(bin, ["start-server"], timeout: 5)
    }

    /// 根据 adb connect / get-state 原始输出诊断真实失败原因
    static func diagnoseFailure(connectOutput: String, stateOutput: String) -> (detail: String, needsLocalNetwork: Bool) {
        let combined = (connectOutput + "\n" + stateOutput).lowercased()
        if combined.contains("no route to host")
            || combined.contains("host is down")
            || combined.contains("operation not permitted")
            || combined.contains("permission denied") {
            return (
                "被 macOS「本地网络」权限拦截（No route to host），请在系统设置开启 MiDisplay 的本地网络权限后点「重启 ADB」",
                true
            )
        }
        if combined.contains("unauthorized") {
            return ("显示器尚未允许 ADB 授权，请用遥控器在显示器弹窗选择「始终允许」", false)
        }
        if combined.contains("connection refused") {
            return ("连接被拒绝，请确认显示器已开启「网络 ADB 调试」且 IP 正确", false)
        }
        if combined.contains("offline") {
            return ("设备处于 offline 状态，请尝试点击「重启 ADB」重新连接", false)
        }
        if combined.contains("timeout") || combined.contains("timed out") {
            return ("连接超时，请确认显示器与 Mac 处于同一局域网", false)
        }
        let raw = connectOutput.isEmpty ? stateOutput : connectOutput
        let firstLine = raw.components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .first(where: { !$0.isEmpty })
        if let firstLine {
            return ("连接失败：\(firstLine)", false)
        }
        return ("连接失败，请确认显示器网络与 ADB 状态", false)
    }

    /// 列出本机 adb 已连接的网络设备地址（供设置引导/配置页一键填入）
    static func connectedDevices() -> [String] {
        guard let bin = binary() else { return [] }
        let res = run(bin, ["devices"], timeout: 3)
        guard res.code == 0 else { return [] }
        return parseConnectedDevices(res.out)
    }

    static func parseConnectedDevices(_ output: String) -> [String] {
        var devices: [String] = []
        for rawLine in output.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !line.isEmpty, !line.hasPrefix("List of devices") else { continue }
            let parts = line.split(whereSeparator: { $0 == "\t" || $0 == " " })
            guard parts.count >= 2, parts[1] == "device" else { continue }
            let serial = String(parts[0])
            if let normalized = Config.normalize(serial), !devices.contains(normalized) {
                devices.append(normalized)
            }
        }
        return devices
    }

    /// adb -s <address> ...；找不到 adb 或地址无效返回 nil
    static func exec(_ args: [String], address: String, timeout: TimeInterval = 3) -> (code: Int32, out: String)? {
        guard let bin = binary(), let normalized = Config.normalize(address) else { return nil }
        var result: (code: Int32, out: String)?
        queue(for: normalized).sync {
            let r = run(bin, ["-s", normalized] + args, timeout: timeout)
            result = (r.code, r.out)
        }
        return result
    }

    /// 同 exec，但同时返回 stderr（adb install 等命令的失败原因写在 stderr）
    static func execDetailed(
        _ args: [String],
        address: String,
        timeout: TimeInterval = 3
    ) -> (code: Int32, out: String, err: String)? {
        guard let bin = binary(), let normalized = Config.normalize(address) else { return nil }
        var result: (code: Int32, out: String, err: String)?
        queue(for: normalized).sync {
            result = run(bin, ["-s", normalized] + args, timeout: timeout)
        }
        return result
    }

    /// 探测并按需连接目标 ADB 显示器，返回真实延迟与失败诊断
    static func probeDetailed(address: String) -> AdbProbeResult {
        guard let bin = binary() else {
            return AdbProbeResult(
                online: false,
                latencyMs: nil,
                errorDetail: "未找到内置或系统 adb，请重新下载完整发布包或安装 android-platform-tools",
                needsLocalNetworkPermission: false
            )
        }
        guard let normalized = Config.normalize(address) else {
            return AdbProbeResult(
                online: false,
                latencyMs: nil,
                errorDetail: "ADB 地址无效",
                needsLocalNetworkPermission: false
            )
        }

        var result = AdbProbeResult(online: false, latencyMs: nil, errorDetail: nil, needsLocalNetworkPermission: false)
        queue(for: normalized).sync {
            let startFast = DispatchTime.now()
            let stateFast = run(bin, ["-s", normalized, "get-state"], timeout: 2.5)
            if stateFast.code == 0 && stateFast.out == "device" {
                let elapsed = Int((DispatchTime.now().uptimeNanoseconds - startFast.uptimeNanoseconds) / 1_000_000)
                result = AdbProbeResult(online: true, latencyMs: max(1, elapsed), errorDetail: nil, needsLocalNetworkPermission: false)
                return
            }

            if (stateFast.out + "\n" + stateFast.err).lowercased().contains("offline") {
                _ = run(bin, ["disconnect", normalized], timeout: 2.0)
            }

            var connectRes = run(bin, ["connect", normalized], timeout: 3.5)
            var start = DispatchTime.now()
            var state = run(bin, ["-s", normalized, "get-state"], timeout: 2.5)
            if state.code == 0 && state.out == "device" {
                let elapsed = Int((DispatchTime.now().uptimeNanoseconds - start.uptimeNanoseconds) / 1_000_000)
                result = AdbProbeResult(online: true, latencyMs: max(1, elapsed), errorDetail: nil, needsLocalNetworkPermission: false)
                return
            }

            let retrySignal = (connectRes.out + "\n" + connectRes.err + "\n" + state.out + "\n" + state.err).lowercased()
            if retrySignal.contains("offline") || retrySignal.contains("already connected") {
                _ = run(bin, ["disconnect", normalized], timeout: 2.0)
                connectRes = run(bin, ["connect", normalized], timeout: 3.5)
                start = DispatchTime.now()
                state = run(bin, ["-s", normalized, "get-state"], timeout: 2.5)
                if state.code == 0 && state.out == "device" {
                    let elapsed = Int((DispatchTime.now().uptimeNanoseconds - start.uptimeNanoseconds) / 1_000_000)
                    result = AdbProbeResult(online: true, latencyMs: max(1, elapsed), errorDetail: nil, needsLocalNetworkPermission: false)
                    return
                }
            }

            let connectCombined = [connectRes.out, connectRes.err].filter { !$0.isEmpty }.joined(separator: "\n")
            let stateCombined = [state.out, state.err].filter { !$0.isEmpty }.joined(separator: "\n")
            let diagnosed = diagnoseFailure(connectOutput: connectCombined, stateOutput: stateCombined)
            result = AdbProbeResult(
                online: false,
                latencyMs: nil,
                errorDetail: diagnosed.detail,
                needsLocalNetworkPermission: diagnosed.needsLocalNetwork
            )
        }
        return result
    }

    static func probe(address: String) -> (online: Bool, latencyMs: Int?) {
        let r = probeDetailed(address: address)
        return (r.online, r.latencyMs)
    }

    static func connect(address: String) -> Bool {
        probe(address: address).online
    }

    static func shell(_ command: String, address: String, timeout: TimeInterval = 3) -> String? {
        exec(["shell", command], address: address, timeout: timeout)?.out
    }

    static func push(_ localPath: String, _ remotePath: String, address: String) -> Bool {
        guard let bin = binary(), let normalized = Config.normalize(address) else { return false }
        var code: Int32 = -1
        queue(for: normalized).sync { code = run(bin, ["-s", normalized, "push", localPath, remotePath], timeout: 10).code }
        return code == 0
    }

    /// 借 TvService（系统权限）执行命令。parts 中的空格以字面量 ${IFS} 编码，
    /// 由设备端 sh -c eval 展开——这是 TvService runSystemCommand 的调用约定
    /// （提取自 Mimonitor_Toolbox adb.py，勿改成真实空格，会静默失败）。
    @discardableResult
    static func tvServiceRun(_ parts: [String], address: String) -> String? {
        let encoded = parts.map { "\\${IFS}\($0)" }.joined()
        return shell("service call TvService 3 s16 \"sh -c eval\(encoded)\"", address: address)
    }
}
