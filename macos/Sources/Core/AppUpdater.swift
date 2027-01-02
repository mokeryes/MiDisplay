import CryptoKit
import Foundation
import MiDisplayCoreFFI

/// 应用原地更新的前置资格检查结果
enum InstallEligibility: Equatable {
    case eligible(targetAppURL: URL, requiresAdminPrivileges: Bool)
    case ineligible(reason: String)
}

/// 代码签名身份归类（用于判断跨版本更新后 macOS TCC 权限是否会被保留）
enum CodeSignIdentityKind: Equatable {
    case adHoc
    case appleTeam(teamID: String)
    case selfSigned(leafHash: String)
    case unknown
}

/// 跨版本覆盖安装时的签名过渡评估
enum SignatureTransitionAssessment: Equatable {
    case preserved
    case warning(reason: String)
}

/// 更新安装错误
enum AppUpdateError: LocalizedError, Equatable {
    case ineligible(String)
    case cancelled
    case downloadFailed(String)
    case checksumMissing(String)
    case checksumMismatch(expected: String, actual: String)
    case extractionFailed(String)
    case invalidAppBundle(String)
    case signatureVerificationFailed(String)
    case helperLaunchFailed(String)

    var errorDescription: String? {
        switch self {
        case .ineligible(let reason):
            return reason
        case .cancelled:
            return "已取消更新下载"
        case .downloadFailed(let detail):
            return "下载更新包失败：\(detail)"
        case .checksumMissing(let detail):
            return "更新包校验清单不可用：\(detail)"
        case .checksumMismatch:
            return "更新包 SHA-256 校验不一致，已中止安装"
        case .extractionFailed(let detail):
            return "解压更新包失败：\(detail)"
        case .invalidAppBundle(let detail):
            return "更新包校验失败：\(detail)"
        case .signatureVerificationFailed(let detail):
            return "新版应用签名校验失败：\(detail)"
        case .helperLaunchFailed(let detail):
            return "无法启动自动覆盖安装助手：\(detail)"
        }
    }
}

/// 更新前运行态快照与优雅停机协同结果（§6.3）
struct PreUpdateModeSnapshot: Equatable, Sendable {
    let uiConnected: Bool
    let statePersisted: Bool
    let uiQuitSent: Bool

    /// 纯无头引擎运行（无已连接 MiDisplayUI）时，更新后需按 `--daemon` 原样恢复
    var restoreHeadless: Bool { !uiConnected }
}

/// 已下载并完成校验、随时可以触发原子替换与重启的就绪更新包
struct PreparedAppUpdate: Equatable {
    let version: String
    let stagedAppURL: URL
    let targetAppURL: URL
    let workDirURL: URL
    let requiresAdminPrivileges: Bool
    let signatureAssessment: SignatureTransitionAssessment
}

/// 无外部依赖的 macOS 应用内免卸载原地更新核心（下载、fail-closed SHA-256 校验、多包签名检查、原子替换、SMAppService 清理与原态恢复）
enum AppUpdater {
    static let expectedBundleIdentifier = "com.midisplay.app"
    static let expectedExecutableName = "MiDisplay"
    static let expectedCliExecutableName = "midisplay-cli"
    static let expectedUiHelperRelativePath = "Contents/Helpers/MiDisplayUI.app"
    static let expectedUiBundleIdentifier = "com.midisplay.ui"
    static let expectedUiExecutableName = "MiDisplayUI"
    static let maxChecksumBodyBytes = 1_048_576

    // MARK: - 纯函数策略与解析（全单元测试覆盖）

    /// 检查当前运行的应用包是否满足原地原子覆盖条件
    static func evaluateInstallEligibility(
        bundleURL: URL = Bundle.main.bundleURL,
        fileManager: FileManager = .default,
        isWritable: ((String) -> Bool)? = nil
    ) -> InstallEligibility {
        let standardized = bundleURL.standardizedFileURL
        let path = standardized.path

        guard standardized.pathExtension.lowercased() == "app" else {
            return .ineligible(reason: "当前并非以 .app 应用包运行，请使用手动下载安装")
        }
        if path.contains("/AppTranslocation/") {
            return .ineligible(reason: "应用正在系统临时隔离路径运行，请先将其移入「应用程序」文件夹后再使用一键更新")
        }
        if path.hasPrefix("/Volumes/") {
            return .ineligible(reason: "应用正在只读磁盘映像中运行，请先拖入「应用程序」文件夹后再更新")
        }

        let parentPath = standardized.deletingLastPathComponent().path
        let checkWritable = isWritable ?? { fileManager.isWritableFile(atPath: $0) }
        let targetWritable = checkWritable(parentPath) && (!fileManager.fileExists(atPath: path) || checkWritable(path))
        return .eligible(targetAppURL: standardized, requiresAdminPrivileges: !targetWritable)
    }

    /// 从 `shasum -a 256` 文本中解析目标文件名对应的 64 位小写 SHA-256 摘要
    static func parseSHA256Sums(_ text: String, matchingFileName: String?) -> String? {
        var entries: [(hash: String, name: String)] = []
        for rawLine in text.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !line.isEmpty, !line.hasPrefix("#") else { continue }
            guard let splitIndex = line.firstIndex(where: { $0 == " " || $0 == "\t" }) else { continue }

            let hash = String(line[..<splitIndex]).lowercased()
            guard hash.count == 64, hash.allSatisfy({ $0.isHexDigit }) else { continue }

            var remainder = String(line[splitIndex...]).trimmingCharacters(in: .whitespaces)
            if remainder.hasPrefix("*") {
                remainder.removeFirst()
            }
            if remainder.hasPrefix("./") {
                remainder.removeFirst(2)
            }
            let baseName = URL(fileURLWithPath: remainder).lastPathComponent
            entries.append((hash: hash, name: baseName))
        }

        guard !entries.isEmpty else { return nil }
        if let target = matchingFileName, !target.isEmpty {
            let targetBase = URL(fileURLWithPath: target).lastPathComponent.lowercased()
            if let matched = entries.first(where: { $0.name.lowercased() == targetBase }) {
                return matched.hash
            }
            return nil
        }
        return entries.count == 1 ? entries[0].hash : nil
    }

    /// 流式计算本地文件 SHA-256（64 KB 分块）
    static func sha256Hex(ofFile url: URL) throws -> String {
        let handle = try FileHandle(forReadingFrom: url)
        defer { try? handle.close() }

        var hasher = SHA256()
        while true {
            let chunk = try handle.read(upToCount: 65_536) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
    }

    /// 根据 `codesign -dvvv` 与 `codesign -dr -` 输出识别应用的签名身份类型
    static func parseCodeSignIdentity(
        codesignDetails: String,
        designatedRequirement: String
    ) -> CodeSignIdentityKind {
        let detailsLower = codesignDetails.lowercased()
        let dr = designatedRequirement

        if detailsLower.contains("signature=adhoc") || dr.contains("cdhash ") {
            return .adHoc
        }

        // 1. 优先从 DR 中提取 subject.OU = "<TEAM>" 或不带引号的 subject.OU = <TEAM>（macOS codesign -dr - 实测输出常不带引号）
        if let ou = firstRegexMatch(in: dr, pattern: #"subject\.OU\]\s*=\s*"?([A-Za-z0-9]+)"?"#) {
            return .appleTeam(teamID: ou)
        }

        // 2. 从 codesign -dvvv 中提取 TeamIdentifier=<TEAM>
        if let team = firstRegexMatch(in: codesignDetails, pattern: #"(?m)^TeamIdentifier=([A-Za-z0-9]+)$"#),
           team.lowercased() != "not" {
            return .appleTeam(teamID: team)
        }

        // 3. 本地自签名证书：DR 包含 certificate leaf = H"<hex>"
        if let leaf = firstRegexMatch(in: dr, pattern: #"certificate leaf\s*=\s*H"([0-9A-Fa-f]+)""#) {
            return .selfSigned(leafHash: leaf.lowercased())
        }

        return .unknown
    }

    /// 评估从旧签名过渡到新签名是否会破坏 macOS「设备控制和数据访问（辅助功能）」授权
    static func assessSignatureTransition(
        current: CodeSignIdentityKind,
        incoming: CodeSignIdentityKind
    ) -> SignatureTransitionAssessment {
        switch (current, incoming) {
        case (.adHoc, _), (.unknown, _):
            return .preserved
        case (.appleTeam(let a), .appleTeam(let b)) where a == b:
            return .preserved
        case (.selfSigned(let a), .selfSigned(let b)) where a == b:
            return .preserved
        case (_, .adHoc):
            return .warning(
                reason: "新版安装包使用临时（ad-hoc）签名，而当前版本使用固定证书签名。覆盖安装后，macOS「设备控制和数据访问（辅助功能）」权限可能需要重新授权一次。"
            )
        default:
            return .warning(
                reason: "新版安装包与当前已安装版本的代码签名证书不一致。覆盖安装后，macOS「设备控制和数据访问（辅助功能）」权限可能需要重新授权一次。"
            )
        }
    }

    /// Fail-closed 校验本地更新包与远端 `SHA256SUMS.txt` 的 SHA-256 摘要（对齐 Windows `Updater.cpp`）：
    /// 缺失校验清单 URL、非 2xx HTTP 状态、空内容/编码无效、超长响应、缺少目标资产条目或摘要不一致均强制失败。
    static func verifyArchiveChecksum(
        archiveURL: URL,
        checksumURL: URL?,
        assetFileName: String? = nil,
        fetchChecksum: ((URL) async throws -> (Data, Int))? = nil
    ) async throws {
        guard let checksumURL else {
            throw AppUpdateError.checksumMissing("发布缺少 SHA256SUMS.txt 校验清单，已中止更新")
        }

        let data: Data
        let statusCode: Int
        if let fetchChecksum {
            do {
                (data, statusCode) = try await fetchChecksum(checksumURL)
            } catch let err as AppUpdateError {
                throw err
            } catch {
                throw AppUpdateError.checksumMissing("下载 SHA256SUMS.txt 失败：\(error.localizedDescription)")
            }
        } else {
            var req = URLRequest(url: checksumURL, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 15)
            req.setValue("MiDisplay-macOS/\(UpdateChecker.currentAppVersion)", forHTTPHeaderField: "User-Agent")
            do {
                let (respData, resp) = try await URLSession.shared.data(for: req)
                data = respData
                if let http = resp as? HTTPURLResponse {
                    statusCode = http.statusCode
                } else if checksumURL.isFileURL {
                    statusCode = 200
                } else {
                    throw AppUpdateError.checksumMissing("SHA256SUMS.txt 返回无效响应类型")
                }
            } catch let err as AppUpdateError {
                throw err
            } catch {
                throw AppUpdateError.checksumMissing("下载 SHA256SUMS.txt 失败：\(error.localizedDescription)")
            }
        }

        guard (200...299).contains(statusCode) else {
            throw AppUpdateError.checksumMissing("下载 SHA256SUMS.txt 返回 HTTP \(statusCode)，已中止更新")
        }
        guard !data.isEmpty, data.count <= maxChecksumBodyBytes else {
            throw AppUpdateError.checksumMissing("SHA256SUMS.txt 内容为空或超出大小限制，已中止更新")
        }
        guard let text = String(data: data, encoding: .utf8) else {
            throw AppUpdateError.checksumMissing("SHA256SUMS.txt 编码无效，已中止更新")
        }

        let resolvedTargetName: String
        if let assetFileName, !assetFileName.isEmpty {
            resolvedTargetName = assetFileName
        } else {
            resolvedTargetName = archiveURL.lastPathComponent
        }
        guard let expectedHash = parseSHA256Sums(text, matchingFileName: resolvedTargetName) else {
            throw AppUpdateError.checksumMissing("SHA256SUMS.txt 中未找到 \(resolvedTargetName) 的有效 SHA-256 条目，已中止更新")
        }

        let actualHash: String
        do {
            actualHash = try sha256Hex(ofFile: archiveURL)
        } catch {
            throw AppUpdateError.checksumMissing("无法计算本地更新包 SHA-256：\(error.localizedDescription)")
        }
        guard actualHash == expectedHash else {
            throw AppUpdateError.checksumMismatch(expected: expectedHash, actual: actualHash)
        }
    }

    /// 评估主包与内置 `MiDisplayUI.app` 联合的跨版本签名连续性
    static func assessMultiBundleSignatureTransition(
        currentApp: CodeSignIdentityKind,
        incomingApp: CodeSignIdentityKind,
        incomingUiHelper: CodeSignIdentityKind
    ) -> SignatureTransitionAssessment {
        let outerAssessment = assessSignatureTransition(current: currentApp, incoming: incomingApp)
        if case .warning = outerAssessment {
            return outerAssessment
        }
        let uiAssessment = assessSignatureTransition(current: currentApp, incoming: incomingUiHelper)
        if case .warning(let reason) = uiAssessment {
            return .warning(reason: "内置图形界面 MiDisplayUI.app 签名异常：\(reason)")
        }
        let internalConsistency = assessSignatureTransition(current: incomingApp, incoming: incomingUiHelper)
        if case .warning(let reason) = internalConsistency {
            return .warning(reason: "新版主包与内置 MiDisplayUI.app 签名身份不一致：\(reason)")
        }
        return .preserved
    }

    /// 从 `MacControlBridge.uiStatusJson()` 的 JSON 中解析当前是否存在已连接的 `MiDisplayUI` 客户端
    static func parseUiConnected(from uiStatusData: Data?) -> Bool {
        guard let data = uiStatusData,
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            return false
        }
        if let connected = obj["connected"] as? Bool {
            return connected
        }
        if let clients = obj["clients"] as? [Any] {
            return !clients.isEmpty
        }
        return false
    }

    /// 更新前准备（§6.3）：查询 `MacControlBridge.uiStatusJson()`，将 `pre_update_ui_connected` 原子写入 `state.json`，
    /// 并在有已连接的 `MiDisplayUI` 时提前下发 `ui.quit` 优雅退出指令。
    static func preparePreUpdateMode(bridge: MacControlBridge?) -> PreUpdateModeSnapshot {
        guard let bridge else {
            return PreUpdateModeSnapshot(uiConnected: false, statePersisted: false, uiQuitSent: false)
        }
        let uiConnected = parseUiConnected(from: bridge.uiStatusJson())
        let patch = Data("{\"pre_update_ui_connected\":\(uiConnected ? "true" : "false")}".utf8)
        let persisted = bridge.stateMergeJson(patch)

        var quitSent = false
        if uiConnected {
            let outcome = bridge.sendUiDirective(action: "ui.quit", paramsJson: Data("{}".utf8))
            quitSent = (outcome.status == Int32(MD_OK.rawValue))
        }
        return PreUpdateModeSnapshot(
            uiConnected: uiConnected,
            statePersisted: persisted,
            uiQuitSent: quitSent
        )
    }

    /// 清除 `state.json` 中尚未消费的 `pre_update_ui_connected` 标记
    @discardableResult
    static func clearPreUpdateUiConnected(bridge: MacControlBridge?) -> Bool {
        guard let bridge else { return false }
        return bridge.stateMergeJson(Data("{\"pre_update_ui_connected\":null}".utf8))
    }

    /// 新版启动时读取并一次性消费 `state.json` 中的 `pre_update_ui_connected` 标记
    static func consumePreUpdateUiConnected(bridge: MacControlBridge?) -> Bool? {
        guard let bridge,
              let stateData = bridge.stateGetJson(),
              let obj = try? JSONSerialization.jsonObject(with: stateData) as? [String: Any],
              let value = obj["pre_update_ui_connected"] as? Bool else {
            return nil
        }
        _ = clearPreUpdateUiConnected(bridge: bridge)
        return value
    }

    /// POSIX 安全单引号转义，防止路径含空格、引号或特殊符号导致脚本异常
    static func shellSingleQuote(_ value: String) -> String {
        "'" + value.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }

    /// 生成脱离父进程执行的原子覆盖安装与原态自动重启脚本（含双进程停机、失败回滚、SMAppService 抢跑清理与无头/桌面原态恢复）
    static func buildInstallScript(
        pid: Int32,
        stagedAppPath: String,
        targetAppPath: String,
        workDirPath: String,
        requiresAdminPrivileges: Bool,
        restoreHeadless: Bool = false
    ) -> String {
        let qStaged = shellSingleQuote(stagedAppPath)
        let qTarget = shellSingleQuote(targetAppPath)
        let qWorkDir = shellSingleQuote(workDirPath)
        let targetParent = URL(fileURLWithPath: targetAppPath).deletingLastPathComponent().path
        let targetName = URL(fileURLWithPath: targetAppPath).lastPathComponent
        let backupPath = URL(fileURLWithPath: targetParent)
            .appendingPathComponent(".\(targetName).backup.\(pid)")
            .path
        let qBackup = shellSingleQuote(backupPath)
        let removeLegacyCmd = targetAppPath == "/Applications/MiDisplay.app"
            ? "rm -rf '/Applications/MonitorSwitch.app' 2>/dev/null || true"
            : ":"
        let restoreHeadlessValue = restoreHeadless ? "1" : "0"

        let replaceCore = """
        rm -rf \(qBackup)
        if [ -e \(qTarget) ]; then
          mv \(qTarget) \(qBackup)
        fi
        if mv \(qStaged) \(qTarget); then
          xattr -dr com.apple.quarantine \(qTarget) 2>/dev/null || true
          rm -rf \(qBackup)
          \(removeLegacyCmd)
        else
          rm -rf \(qTarget) 2>/dev/null || true
          if [ -e \(qBackup) ]; then
            mv \(qBackup) \(qTarget)
          fi
          exit 1
        fi
        """

        let replaceBlock: String
        if requiresAdminPrivileges {
            let oneLineSh = replaceCore
                .split(separator: "\n", omittingEmptySubsequences: true)
                .map { $0.trimmingCharacters(in: .whitespaces) }
                .reduce(into: "") { acc, line in
                    if acc.isEmpty {
                        acc = line
                    } else if acc.hasSuffix("then") || acc.hasSuffix("else") || acc.hasSuffix("do") {
                        acc += " " + line
                    } else {
                        acc += "; " + line
                    }
                }
            let escapedForAppleScript = oneLineSh
                .replacingOccurrences(of: "\\", with: "\\\\")
                .replacingOccurrences(of: "\"", with: "\\\"")
            replaceBlock = """
            /usr/bin/osascript <<'MIDISPLAY_APPLESCRIPT_EOF'
            do shell script "\(escapedForAppleScript)" with administrator privileges
            MIDISPLAY_APPLESCRIPT_EOF
            """
        } else {
            replaceBlock = replaceCore
        }

        return """
        #!/bin/zsh
        set -euo pipefail

        OLD_PID=\(pid)
        RESTORE_HEADLESS=\(restoreHeadlessValue)

        # 1. 优雅停止 MiDisplayUI 与 MiDisplay（最长等待 10 秒，超时后 SIGTERM/SIGKILL 兜底）
        sleep 0.2
        pkill -TERM -x MiDisplayUI 2>/dev/null || true
        for _ in {1..50}; do
          if ! kill -0 "$OLD_PID" 2>/dev/null && ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MiDisplay >/dev/null 2>&1; then
            break
          fi
          sleep 0.2
        done

        if kill -0 "$OLD_PID" 2>/dev/null; then
          kill -TERM "$OLD_PID" 2>/dev/null || true
        fi
        if pgrep -x MiDisplayUI >/dev/null 2>&1; then
          pkill -TERM -x MiDisplayUI 2>/dev/null || true
        fi
        if pgrep -x MiDisplay >/dev/null 2>&1; then
          pkill -TERM -x MiDisplay 2>/dev/null || true
        fi
        for _ in {1..10}; do
          if ! kill -0 "$OLD_PID" 2>/dev/null && ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MiDisplay >/dev/null 2>&1; then
            break
          fi
          sleep 0.2
        done

        if kill -0 "$OLD_PID" 2>/dev/null; then
          kill -KILL "$OLD_PID" 2>/dev/null || true
        fi
        if pgrep -x MiDisplayUI >/dev/null 2>&1; then
          pkill -KILL -x MiDisplayUI 2>/dev/null || true
        fi
        if pgrep -x MiDisplay >/dev/null 2>&1; then
          pkill -KILL -x MiDisplay 2>/dev/null || true
        fi
        sleep 0.2

        # 2. 同卷原子替换、失败自动回滚并清理 com.apple.quarantine
        \(replaceBlock)

        # 3. 若开启了开机自启（SMAppService），launchd 可能在 mv 窗口内从已删除的 .backup inode 抢跑拉起实例导致 TCC -67068；
        # 替换落盘后清理任何抢跑进程，确保最终实例 100% 从新应用包启动。
        if pgrep -x MiDisplayUI >/dev/null 2>&1 || pgrep -x MiDisplay >/dev/null 2>&1; then
          pkill -TERM -x MiDisplayUI 2>/dev/null || true
          pkill -TERM -x MiDisplay 2>/dev/null || true
          for _ in {1..15}; do
            if ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MiDisplay >/dev/null 2>&1; then
              break
            fi
            sleep 0.1
          done
          if pgrep -x MiDisplayUI >/dev/null 2>&1; then
            pkill -KILL -x MiDisplayUI 2>/dev/null || true
          fi
          if pgrep -x MiDisplay >/dev/null 2>&1; then
            pkill -KILL -x MiDisplay 2>/dev/null || true
          fi
        fi

        # 4. 按更新前模式原样重启（RESTORE_HEADLESS=1 仅拉起无头引擎 --daemon，否则正常拉起）
        if [[ "$RESTORE_HEADLESS" == "1" ]]; then
          /usr/bin/open -g -j -n -a \(qTarget) --args --daemon || true
        else
          /usr/bin/open -n \(qTarget) || true
        fi

        rm -rf \(qWorkDir) 2>/dev/null || true
        rm -f "$0" 2>/dev/null || true
        """
    }

    // MARK: - 进程工具辅助

    static func inspectCodeSignIdentity(at appURL: URL) -> CodeSignIdentityKind {
        let details = runProcess("/usr/bin/codesign", arguments: ["-dvvv", appURL.path])
        let dr = runProcess("/usr/bin/codesign", arguments: ["-dr", "-", appURL.path])
        return parseCodeSignIdentity(
            codesignDetails: details.combinedOutput,
            designatedRequirement: dr.combinedOutput
        )
    }

    static func verifyAppBundle(at appURL: URL) throws {
        let fm = FileManager.default
        let infoPlistURL = appURL.appendingPathComponent("Contents/Info.plist")
        guard let data = try? Data(contentsOf: infoPlistURL),
              let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any] else {
            throw AppUpdateError.invalidAppBundle("缺少或无法读取 Contents/Info.plist")
        }

        let bundleID = plist["CFBundleIdentifier"] as? String ?? ""
        guard bundleID == expectedBundleIdentifier else {
            throw AppUpdateError.invalidAppBundle("应用标识不匹配（期望 \(expectedBundleIdentifier)，实际 \(bundleID)）")
        }

        let executableURL = appURL.appendingPathComponent("Contents/MacOS/\(expectedExecutableName)")
        guard fm.isExecutableFile(atPath: executableURL.path) else {
            throw AppUpdateError.invalidAppBundle("缺少可执行文件 Contents/MacOS/\(expectedExecutableName)")
        }

        let cliURL = appURL.appendingPathComponent("Contents/MacOS/\(expectedCliExecutableName)")
        guard fm.isExecutableFile(atPath: cliURL.path) else {
            throw AppUpdateError.invalidAppBundle("缺少 CLI 可执行文件 Contents/MacOS/\(expectedCliExecutableName)")
        }

        if let engineInode = (try? fm.attributesOfItem(atPath: executableURL.path))?[.systemFileNumber] as? NSNumber,
           let cliInode = (try? fm.attributesOfItem(atPath: cliURL.path))?[.systemFileNumber] as? NSNumber,
           engineInode == cliInode {
            throw AppUpdateError.invalidAppBundle("Contents/MacOS/\(expectedExecutableName) 与 \(expectedCliExecutableName) 指向同一 inode（大小写冲突）")
        }

        let uiHelperURL = appURL.appendingPathComponent(expectedUiHelperRelativePath, isDirectory: true)
        var isUiDir: ObjCBool = false
        guard fm.fileExists(atPath: uiHelperURL.path, isDirectory: &isUiDir), isUiDir.boolValue else {
            throw AppUpdateError.invalidAppBundle("缺少内置图形界面包 \(expectedUiHelperRelativePath)")
        }

        let uiInfoPlistURL = uiHelperURL.appendingPathComponent("Contents/Info.plist")
        guard let uiData = try? Data(contentsOf: uiInfoPlistURL),
              let uiPlist = try? PropertyListSerialization.propertyList(from: uiData, format: nil) as? [String: Any] else {
            throw AppUpdateError.invalidAppBundle("缺少或无法读取 \(expectedUiHelperRelativePath)/Contents/Info.plist")
        }

        let uiBundleID = uiPlist["CFBundleIdentifier"] as? String ?? ""
        guard uiBundleID == expectedUiBundleIdentifier else {
            throw AppUpdateError.invalidAppBundle("MiDisplayUI 应用标识不匹配（期望 \(expectedUiBundleIdentifier)，实际 \(uiBundleID)）")
        }

        let uiExecutableURL = uiHelperURL.appendingPathComponent("Contents/MacOS/\(expectedUiExecutableName)")
        guard fm.isExecutableFile(atPath: uiExecutableURL.path) else {
            throw AppUpdateError.invalidAppBundle("缺少内置图形界面可执行文件 \(expectedUiHelperRelativePath)/Contents/MacOS/\(expectedUiExecutableName)")
        }

        // 先校验内置 MiDisplayUI.app，再校验外层 MiDisplay.app（均启用 --deep --strict）
        let uiVerifyResult = runProcess("/usr/bin/codesign", arguments: ["--verify", "--deep", "--strict", uiHelperURL.path])
        guard uiVerifyResult.exitCode == 0 else {
            let reason = uiVerifyResult.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines)
            throw AppUpdateError.signatureVerificationFailed(
                "MiDisplayUI.app 签名校验失败：\(reason.isEmpty ? "退出码 \(uiVerifyResult.exitCode)" : reason)"
            )
        }

        let verifyResult = runProcess("/usr/bin/codesign", arguments: ["--verify", "--deep", "--strict", appURL.path])
        guard verifyResult.exitCode == 0 else {
            let reason = verifyResult.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines)
            throw AppUpdateError.signatureVerificationFailed(reason.isEmpty ? "退出码 \(verifyResult.exitCode)" : reason)
        }
    }

    /// 写入并脱离启动更新脚本，供调用方随后立即执行 `NSApp.terminate(nil)`
    static func launchInstallerHelper(
        for prepared: PreparedAppUpdate,
        restoreHeadless: Bool = false
    ) throws {
        let scriptContent = buildInstallScript(
            pid: ProcessInfo.processInfo.processIdentifier,
            stagedAppPath: prepared.stagedAppURL.path,
            targetAppPath: prepared.targetAppURL.path,
            workDirPath: prepared.workDirURL.path,
            requiresAdminPrivileges: prepared.requiresAdminPrivileges,
            restoreHeadless: restoreHeadless
        )

        let scriptURL = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-update-\(UUID().uuidString).sh")
        do {
            try scriptContent.write(to: scriptURL, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o700], ofItemAtPath: scriptURL.path)
        } catch {
            throw AppUpdateError.helperLaunchFailed(error.localizedDescription)
        }

        let launcher = Process()
        launcher.executableURL = URL(fileURLWithPath: "/bin/zsh")
        var env = ProcessInfo.processInfo.environment
        env["RESTORE_HEADLESS"] = restoreHeadless ? "1" : "0"
        launcher.environment = env
        launcher.arguments = [
            "-c",
            "nohup /bin/zsh \(shellSingleQuote(scriptURL.path)) >/dev/null 2>&1 </dev/null &"
        ]
        launcher.standardOutput = FileHandle.nullDevice
        launcher.standardError = FileHandle.nullDevice

        do {
            try launcher.run()
            launcher.waitUntilExit()
            guard launcher.terminationStatus == 0 else {
                throw AppUpdateError.helperLaunchFailed("启动器返回状态码 \(launcher.terminationStatus)")
            }
        } catch let err as AppUpdateError {
            throw err
        } catch {
            throw AppUpdateError.helperLaunchFailed(error.localizedDescription)
        }
    }

    fileprivate struct ProcessOutput {
        let exitCode: Int32
        let combinedOutput: String
    }

    fileprivate static func runProcess(_ executablePath: String, arguments: [String]) -> ProcessOutput {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executablePath)
        proc.arguments = arguments

        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = pipe

        do {
            try proc.run()
        } catch {
            return ProcessOutput(exitCode: -1, combinedOutput: error.localizedDescription)
        }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        proc.waitUntilExit()
        let text = String(data: data, encoding: .utf8) ?? ""
        return ProcessOutput(exitCode: proc.terminationStatus, combinedOutput: text)
    }

    private static func firstRegexMatch(in text: String, pattern: String) -> String? {
        guard let regex = try? NSRegularExpression(pattern: pattern) else { return nil }
        let range = NSRange(text.startIndex..<text.endIndex, in: text)
        guard let match = regex.firstMatch(in: text, range: range),
              match.numberOfRanges > 1,
              let captureRange = Range(match.range(at: 1), in: text) else {
            return nil
        }
        return String(text[captureRange])
    }
}

/// 负责管理单次更新下载进度、取消与本地解压校验的会话包装
final class AppUpdateDownloader: NSObject, URLSessionDownloadDelegate {
    private var session: URLSession?
    private var downloadTask: URLSessionDownloadTask?
    private var progressHandler: ((Double) -> Void)?
    private var completion: ((Result<URL, Error>) -> Void)?
    private var destinationURL: URL?
    private var isCancelled = false

    func download(
        from url: URL,
        to destinationURL: URL,
        onProgress: @escaping (Double) -> Void
    ) async throws -> URL {
        try await withCheckedThrowingContinuation { continuation in
            self.isCancelled = false
            self.destinationURL = destinationURL
            self.progressHandler = onProgress
            self.completion = { result in
                switch result {
                case .success(let savedURL):
                    continuation.resume(returning: savedURL)
                case .failure(let error):
                    continuation.resume(throwing: error)
                }
            }

            let config = URLSessionConfiguration.ephemeral
            config.timeoutIntervalForRequest = 30
            config.timeoutIntervalForResource = 300
            let session = URLSession(configuration: config, delegate: self, delegateQueue: nil)
            self.session = session

            var request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 30)
            request.setValue("MiDisplay-macOS/\(UpdateChecker.currentAppVersion)", forHTTPHeaderField: "User-Agent")

            let task = session.downloadTask(with: request)
            self.downloadTask = task
            task.resume()
        }
    }

    func cancel() {
        isCancelled = true
        downloadTask?.cancel()
        session?.invalidateAndCancel()
    }

    func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didWriteData bytesWritten: Int64,
        totalBytesWritten: Int64,
        totalBytesExpectedToWrite: Int64
    ) {
        guard totalBytesExpectedToWrite > 0 else { return }
        let ratio = min(max(Double(totalBytesWritten) / Double(totalBytesExpectedToWrite), 0), 1)
        progressHandler?(ratio)
    }

    func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didFinishDownloadingTo location: URL
    ) {
        guard let destinationURL else {
            finish(.failure(AppUpdateError.downloadFailed("未指定保存路径")))
            return
        }
        if let http = downloadTask.response as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
            finish(.failure(AppUpdateError.downloadFailed("服务器返回 HTTP \(http.statusCode)")))
            return
        }
        do {
            let fm = FileManager.default
            if fm.fileExists(atPath: destinationURL.path) {
                try fm.removeItem(at: destinationURL)
            }
            try fm.moveItem(at: location, to: destinationURL)
            finish(.success(destinationURL))
        } catch {
            finish(.failure(AppUpdateError.downloadFailed(error.localizedDescription)))
        }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard let error else { return }
        if isCancelled || (error as? URLError)?.code == .cancelled {
            finish(.failure(AppUpdateError.cancelled))
        } else {
            finish(.failure(AppUpdateError.downloadFailed(error.localizedDescription)))
        }
    }

    private func finish(_ result: Result<URL, Error>) {
        guard let cb = completion else { return }
        completion = nil
        progressHandler = nil
        downloadTask = nil
        session?.finishTasksAndInvalidate()
        session = nil
        cb(result)
    }

    /// 完整下载、fail-closed SHA-256 校验、解压与双包签名验证流水线
    func downloadAndPrepare(
        version: String,
        downloadURL: URL,
        checksumURL: URL?,
        assetName: String?,
        currentBundleURL: URL = Bundle.main.bundleURL,
        fetchChecksum: ((URL) async throws -> (Data, Int))? = nil,
        onProgress: @escaping (Double) -> Void,
        onPhaseVerify: @escaping () -> Void
    ) async throws -> PreparedAppUpdate {
        let eligibility = AppUpdater.evaluateInstallEligibility(bundleURL: currentBundleURL)
        let targetAppURL: URL
        let requiresAdmin: Bool
        switch eligibility {
        case .eligible(let url, let admin):
            targetAppURL = url
            requiresAdmin = admin
        case .ineligible(let reason):
            throw AppUpdateError.ineligible(reason)
        }

        // Fail-closed：缺少 SHA256SUMS.txt URL 直接拒绝，避免白下载大体积压缩包
        guard let checksumURL else {
            throw AppUpdateError.checksumMissing("发布缺少 SHA256SUMS.txt 校验清单，已中止更新")
        }

        let fm = FileManager.default
        let cachesRoot = fm.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? fm.temporaryDirectory
        let workDir = cachesRoot
            .appendingPathComponent("com.midisplay.app/Updates/\(version)-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

        let archiveName = assetName ?? downloadURL.lastPathComponent
        let resolvedArchiveName = archiveName.isEmpty ? "MiDisplay-\(version)-macOS.zip" : archiveName
        guard resolvedArchiveName.lowercased().hasSuffix(".zip") else {
            throw AppUpdateError.ineligible("当前发布包并非 .zip 归档，请点击手动下载完成安装")
        }
        let archiveURL = workDir.appendingPathComponent(resolvedArchiveName)

        do {
            _ = try await download(from: downloadURL, to: archiveURL, onProgress: onProgress)
            onPhaseVerify()

            // Fail-closed SHA256SUMS.txt 完整性校验（任何网络/HTTP/格式/条目缺失/摘要不匹配均中止安装）
            try await AppUpdater.verifyArchiveChecksum(
                archiveURL: archiveURL,
                checksumURL: checksumURL,
                assetFileName: archiveURL.lastPathComponent,
                fetchChecksum: fetchChecksum
            )

            // 解压 .zip（ditto 完整保留符号链接与可执行位）
            let extractDir = workDir.appendingPathComponent("extracted", isDirectory: true)
            try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
            let unzip = AppUpdater.runProcess("/usr/bin/ditto", arguments: ["-x", "-k", archiveURL.path, extractDir.path])
            guard unzip.exitCode == 0 else {
                throw AppUpdateError.extractionFailed(unzip.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines))
            }

            let extractedItems = (try? fm.contentsOfDirectory(at: extractDir, includingPropertiesForKeys: nil)) ?? []
            guard let extractedApp = extractedItems.first(where: { $0.pathExtension.lowercased() == "app" }) else {
                throw AppUpdateError.invalidAppBundle("压缩包内未找到 .app 应用包")
            }

            // 清除可能存在的 quarantine 属性
            _ = AppUpdater.runProcess("/usr/bin/xattr", arguments: ["-dr", "com.apple.quarantine", extractedApp.path])

            // 验证外层 MiDisplay.app、midisplay-cli、内置 MiDisplayUI.app 及双包 codesign --verify --deep --strict
            try AppUpdater.verifyAppBundle(at: extractedApp)

            // 对比当前安装版本与新版主包/内置 UI 包的签名身份连续性（防止意外降级回 ad-hoc 丢权限）
            let currentSign = AppUpdater.inspectCodeSignIdentity(at: targetAppURL)
            let incomingSign = AppUpdater.inspectCodeSignIdentity(at: extractedApp)
            let incomingUiSign = AppUpdater.inspectCodeSignIdentity(
                at: extractedApp.appendingPathComponent(AppUpdater.expectedUiHelperRelativePath, isDirectory: true)
            )
            let assessment = AppUpdater.assessMultiBundleSignatureTransition(
                currentApp: currentSign,
                incomingApp: incomingSign,
                incomingUiHelper: incomingUiSign
            )

            // 将解压出的 .app 移至同卷稳定暂存路径，确保后续原子 mv 必定同文件系统
            let stagedURL = workDir.appendingPathComponent("MiDisplay.app", isDirectory: true)
            if fm.fileExists(atPath: stagedURL.path) {
                try fm.removeItem(at: stagedURL)
            }
            try fm.moveItem(at: extractedApp, to: stagedURL)

            return PreparedAppUpdate(
                version: version,
                stagedAppURL: stagedURL,
                targetAppURL: targetAppURL,
                workDirURL: workDir,
                requiresAdminPrivileges: requiresAdmin,
                signatureAssessment: assessment
            )
        } catch {
            try? fm.removeItem(at: workDir)
            throw error
        }
    }
}
