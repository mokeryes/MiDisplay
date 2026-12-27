import Foundation

/// 通过无线 ADB 一键完成显示器端蓝牙配置：
/// 安装随应用内置的 MiDisplayBLE.apk → 授权与保活 → 写入配对 Token → 读回设备短 ID。
/// 与 android/install-apk.sh 做同一件事，但由 Mac 端生成 Token 并直接拿到设备 ID，用户无需手动抄写。
enum BleProvisioner {
    static let package = "com.monitorswitch.ble"
    static let tokenDigits = 8
    private static let accessibilityService = package + "/.KeepAliveAccessibilityService"
    private static let accessibilityServiceFull = package + "/" + package + ".KeepAliveAccessibilityService"
    private static let permissions = [
        "BLUETOOTH_ADVERTISE", "BLUETOOTH_CONNECT", "BLUETOOTH_SCAN",
        "POST_NOTIFICATIONS", "WRITE_SECURE_SETTINGS",
    ]

    struct Result: Equatable {
        let token: String
        let deviceId: String
    }

    enum Failure: Error, Equatable {
        case apkMissing
        case adbMissing
        case invalidAddress
        case offline(String)
        case installFailed(String)
        case signatureMismatch
        case tokenRejected
        case deviceIdMissing
        case serviceNotRunning

        var message: String {
            switch self {
            case .apkMissing:
                return "此应用包未内置显示器端 APK（本地构建请先运行 android/build-apk.sh 再 build.sh）"
            case .adbMissing:
                return "未找到内置或系统 adb（请重新下载完整发布包，或安装 android-platform-tools）"
            case .invalidAddress:
                return "ADB 地址无效，请输入显示器的局域网 IP"
            case .offline(let detail):
                return detail
            case .installFailed(let detail):
                return "安装显示器端 APK 失败：\(detail)"
            case .signatureMismatch:
                return "显示器上已装有不同签名的 MiDisplay BLE，无法覆盖。请先在显示器上卸载它（会重置其 Token 与设备 ID），再重试"
            case .tokenRejected:
                return "显示器端 APK 未接受配对 Token，请重试"
            case .deviceIdMissing:
                return "未能从显示器读回设备 ID，请打开显示器上的 MiDisplay BLE 查看后手动填写"
            case .serviceNotRunning:
                return "显示器端蓝牙服务未能启动，请在显示器上打开一次 MiDisplay BLE"
            }
        }
    }

    /// 随应用内置的显示器端 APK 路径（兼容新版 MiDisplayBLE.apk 与旧版 MonitorSwitchBLE.apk）
    static var bundledApkPath: String? {
        Bundle.main.url(forResource: "MiDisplayBLE", withExtension: "apk")?.path
            ?? Bundle.main.url(forResource: "MonitorSwitchBLE", withExtension: "apk")?.path
    }

    // MARK: - 纯函数（可单元测试）

    static func randomToken() -> String {
        var generator = SystemRandomNumberGenerator()
        return String((0..<tokenDigits).map { _ in
            Character(UnicodeScalar(UInt8(48 + Int.random(in: 0...9, using: &generator))))
        })
    }

    /// 已有的非默认合法 Token 继续沿用（不打断其他已配对的电脑），否则生成新的随机 Token
    static func tokenToProvision(existing: String?) -> String {
        if let existing, !existing.isEmpty, existing != Config.defaultBleToken,
           existing.utf8.count <= 113,
           (try? BleProtocol.Command.auth(existing).encode()) != nil {
            return existing
        }
        return randomToken()
    }

    static func hexEncode(_ text: String) -> String {
        text.utf8.map { String(format: "%02x", $0) }.joined()
    }

    /// 解析 `am broadcast` 输出，兼容旧格式 `data="CB4E64FF"` 与新格式 `data="CB4E64FF:<effectiveToken>"`
    static func parseBroadcastDetailed(_ output: String) -> (accepted: Bool, deviceId: String?, effectiveToken: String?) {
        let accepted = output.contains("result=-1")
        var deviceId: String?
        var effectiveToken: String?
        if let range = output.range(of: "data=\"") {
            let rest = output[range.upperBound...]
            if let end = rest.firstIndex(of: "\"") {
                let raw = String(rest[..<end])
                let parts = raw.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false)
                deviceId = Config.normalizeDeviceId(String(parts[0]))
                if parts.count == 2 {
                    let tok = String(parts[1])
                    if !tok.isEmpty, tok.utf8.count <= 113,
                       (try? BleProtocol.Command.auth(tok).encode()) != nil {
                        effectiveToken = tok
                    }
                }
            }
        }
        return (accepted, deviceId, effectiveToken)
    }

    /// 解析 `am broadcast` 输出，例如 `Broadcast completed: result=-1, data="CB4E64FF"`
    static func parseBroadcast(_ output: String) -> (accepted: Bool, deviceId: String?) {
        let detailed = parseBroadcastDetailed(output)
        return (detailed.accepted, detailed.deviceId)
    }

    /// 把保活无障碍服务并入已启用列表；返回 nil 表示无需改动，或现有列表含不安全字符而放弃改动
    static func mergedAccessibilityServices(_ current: String) -> String? {
        let trimmed = current.trimmingCharacters(in: .whitespacesAndNewlines)
        let existing = (trimmed.isEmpty || trimmed == "null") ? "" : trimmed
        let items = existing.split(separator: ":").map(String.init)
        if items.contains(accessibilityService) || items.contains(accessibilityServiceFull) {
            return nil
        }
        let allowed = Set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._/:$")
        guard existing.allSatisfy(allowed.contains) else { return nil }
        return existing.isEmpty ? accessibilityService : existing + ":" + accessibilityService
    }

    /// 解析 `midisplay://provision?adb=<IP[:端口]>&name=<显示名称>`（同时向后兼容 `monitorswitch://provision`）。
    /// URL 中不携带任何密钥：Token 由应用生成，且执行前必须经用户确认。
    static func parseProvisionURL(_ url: URL) -> (address: String, name: String?)? {
        let scheme = url.scheme?.lowercased()
        guard (scheme == "midisplay" || scheme == "monitorswitch"),
              url.host?.lowercased() == "provision",
              let items = URLComponents(url: url, resolvingAgainstBaseURL: false)?.queryItems,
              let raw = items.first(where: { $0.name == "adb" })?.value,
              isIPv4Endpoint(raw),
              let address = Config.normalize(raw) else { return nil }
        let name = items.first(where: { $0.name == "name" })?.value?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let cleaned = name.map { String($0.filter { !$0.isNewline }.prefix(40)) }
        return (address, (cleaned?.isEmpty ?? true) ? nil : cleaned)
    }

    /// 外部传入的地址只接受 IPv4 字面量加可选端口，拒绝主机名与任何多余字符
    static func isIPv4Endpoint(_ text: String) -> Bool {
        let isDigit: (Character) -> Bool = { ("0"..."9").contains($0) }
        let parts = text.split(separator: ":", omittingEmptySubsequences: false)
        guard parts.count == 1 || parts.count == 2 else { return false }
        let octets = parts[0].split(separator: ".", omittingEmptySubsequences: false)
        guard octets.count == 4, octets.allSatisfy({ part in
            !part.isEmpty && part.count <= 3 && part.allSatisfy(isDigit) && Int(part)! <= 255
        }) else { return false }
        if parts.count == 2 {
            let port = parts[1]
            guard !port.isEmpty, port.count <= 5, port.allSatisfy(isDigit),
                  let value = Int(port), (1...65535).contains(value) else { return false }
        }
        return true
    }

    static func classifyInstallFailure(_ output: String) -> Failure {
        if output.contains("INSTALL_FAILED_UPDATE_INCOMPATIBLE") || output.contains("signatures do not match") {
            return .signatureMismatch
        }
        let line = output.components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .last(where: { !$0.isEmpty }) ?? "未知错误"
        return .installFailed(line)
    }

    /// 解析 `pm path <package>` 输出，判定显示器端是否已安装目标套件。
    static func isPackageInstalled(pmPathOutput: String) -> Bool {
        pmPathOutput.components(separatedBy: .newlines).contains { line in
            let trimmed = line.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.hasPrefix("package:") && trimmed.count > "package:".count
        }
    }

    // MARK: - 执行（阻塞，请在后台队列调用）

    private static func waitForService(serial: String, attempts: Int) -> Bool {
        for attempt in 0..<attempts {
            if attempt > 0 { Thread.sleep(forTimeInterval: 1.0) }
            let services = Adb.shell("dumpsys activity services \(package)", address: serial, timeout: 8) ?? ""
            if services.contains("BleControlService") { return true }
        }
        return false
    }

    static func provision(
        address: String,
        existingToken: String?,
        progress: @escaping (String) -> Void
    ) -> Swift.Result<Result, Failure> {
        guard Adb.binary() != nil else { return .failure(.adbMissing) }
        guard let serial = Config.normalize(address) else { return .failure(.invalidAddress) }

        progress("正在连接显示器…")
        let probe = Adb.probeDetailed(address: serial)
        guard probe.online else {
            return .failure(.offline(probe.errorDetail ?? "无法通过 ADB 连接显示器"))
        }

        if let apk = bundledApkPath {
            progress("正在安装显示器端蓝牙服务…")
            guard let install = Adb.execDetailed(["install", "-r", "-d", apk], address: serial, timeout: 120) else {
                return .failure(.adbMissing)
            }
            let installOutput = install.out + "\n" + install.err
            guard install.code == 0, installOutput.contains("Success") else {
                return .failure(classifyInstallFailure(installOutput))
            }
        } else {
            progress("正在检测显示器端蓝牙服务…")
            let pmOutput = Adb.shell("pm path \(package)", address: serial, timeout: 8) ?? ""
            guard isPackageInstalled(pmPathOutput: pmOutput) else {
                return .failure(.apkMissing)
            }
        }

        progress("正在授予蓝牙权限并开启保活…")
        let grants = permissions.map { "pm grant \(package) android.permission.\($0)" }.joined(separator: "; ")
        _ = Adb.shell(grants, address: serial, timeout: 15)
        _ = Adb.shell("cmd deviceidle whitelist +\(package)", address: serial)
        let enabled = Adb.shell("settings get secure enabled_accessibility_services", address: serial) ?? ""
        if let merged = mergedAccessibilityServices(enabled) {
            _ = Adb.shell("settings put secure enabled_accessibility_services '\(merged)'", address: serial)
        }
        _ = Adb.shell("settings put secure accessibility_enabled 1", address: serial)

        // 顺带预置三个硬件直写 JAR，确保蓝牙配置完成即 100% 就位
        _ = Mtk.deployJar(address: serial)
        _ = VolDirect.deployJar(address: serial)
        _ = HpdAdbRunner.deployJarIfNeeded(address: serial)

        progress("正在写入配对 Token…")
        let token = tokenToProvision(existing: existingToken)
        let broadcast = Adb.shell(
            "am broadcast --include-stopped-packages "
                + "-n '\(package)/.MainActivity$TokenReceiver' "
                + "-a \(package).ACTION_SET_TOKEN --es token_hex \(hexEncode(token)) --ez preserve_existing true",
            address: serial,
            timeout: 10
        ) ?? ""
        let parsed = parseBroadcastDetailed(broadcast)
        guard parsed.accepted else { return .failure(.tokenRejected) }

        progress("正在启动蓝牙服务…")
        // 写 Token 的广播本身就会拉起蓝牙前台服务，通常无需打开 APK 界面，电脑画面不受打扰
        var running = waitForService(serial: serial, attempts: 4)
        if !running {
            // 兜底：打开一次 APK 界面来启动服务。它会盖住电脑画面，所以先记下信号源，随后切回
            let sourceBefore = Adb.shell("settings get global mitv.tvplayer.hdmi.last.source", address: serial)
                .flatMap { Int($0.trimmingCharacters(in: .whitespacesAndNewlines)) }
            _ = Adb.shell("am start -W -n \(package)/.MainActivity", address: serial, timeout: 15)
            running = waitForService(serial: serial, attempts: 6)
            if let sourceBefore, SourceItem.all.contains(where: { $0.id == sourceBefore }) {
                _ = Adb.shell(
                    "am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                        + "-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                        + "--ei input \(sourceBefore) -f 0x10000000",
                    address: serial
                )
            }
        }

        guard running else { return .failure(.serviceNotRunning) }
        guard let deviceId = parsed.deviceId else { return .failure(.deviceIdMissing) }
        return .success(Result(token: parsed.effectiveToken ?? token, deviceId: deviceId))
    }
}
