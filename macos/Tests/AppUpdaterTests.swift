import Darwin
import Foundation

private struct AppUpdaterAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func updaterExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw AppUpdaterAssertionFailure(description: message)
    }
}

private func updaterExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AppUpdaterAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private final class UpdaterAsyncResultBox<T>: @unchecked Sendable {
    var result: Result<T, Error>?
}

private func updaterRunAsync<T: Sendable>(_ operation: @escaping @Sendable () async throws -> T) throws -> T {
    let sem = DispatchSemaphore(value: 0)
    let box = UpdaterAsyncResultBox<T>()
    Task.detached {
        do {
            let value = try await operation()
            box.result = .success(value)
        } catch {
            box.result = .failure(error)
        }
        sem.signal()
    }
    if sem.wait(timeout: .now() + 15) == .timedOut {
        throw AppUpdaterAssertionFailure(description: "async test operation timed out")
    }
    switch box.result {
    case .success(let value):
        return value
    case .failure(let error):
        throw error
    case .none:
        throw AppUpdaterAssertionFailure(description: "empty async test result")
    }
}

private func updaterRunShell(_ executablePath: String, arguments: [String]) throws -> (exitCode: Int32, output: String) {
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: executablePath)
    proc.arguments = arguments
    let pipe = Pipe()
    proc.standardOutput = pipe
    proc.standardError = pipe
    try proc.run()
    let data = pipe.fileHandleForReading.readDataToEndOfFile()
    proc.waitUntilExit()
    return (proc.terminationStatus, String(data: data, encoding: .utf8) ?? "")
}

private func updaterValidateZshSyntax(_ scriptContent: String, label: String) throws {
    let tmp = FileManager.default.temporaryDirectory
        .appendingPathComponent("midisplay-zsh-check-\(UUID().uuidString).sh")
    defer { try? FileManager.default.removeItem(at: tmp) }
    try scriptContent.write(to: tmp, atomically: true, encoding: .utf8)
    let res = try updaterRunShell("/bin/zsh", arguments: ["-n", tmp.path])
    try updaterExpect(res.exitCode == 0, "\(label) zsh -n 语法校验失败: \(res.output)")
}

private final class UpdaterTestUdsClient {
    private let fd: Int32
    private var readBuf = Data()

    init(socketPath: String) throws {
        let s = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard s >= 0 else {
            throw AppUpdaterAssertionFailure(description: "socket(AF_UNIX) failed: errno=\(errno)")
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(socketPath.utf8)
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard pathBytes.count < maxLen else {
            Darwin.close(s)
            throw AppUpdaterAssertionFailure(description: "UDS path too long: \(socketPath)")
        }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            for (i, b) in pathBytes.enumerated() {
                raw[i] = b
            }
            raw[pathBytes.count] = 0
        }
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(s, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard rc == 0 else {
            let err = errno
            Darwin.close(s)
            throw AppUpdaterAssertionFailure(description: "connect(\(socketPath)) failed: errno=\(err)")
        }
        var tv = timeval(tv_sec: 5, tv_usec: 0)
        _ = Darwin.setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        self.fd = s
    }

    deinit {
        Darwin.close(fd)
    }

    func sendLine(_ line: String) throws {
        let data = Data((line + "\n").utf8)
        try data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var written = 0
            while written < data.count {
                let n = Darwin.write(fd, base.advanced(by: written), data.count - written)
                guard n > 0 else {
                    throw AppUpdaterAssertionFailure(description: "UDS write failed: errno=\(errno)")
                }
                written += n
            }
        }
    }

    func readLine() throws -> String {
        while true {
            if let nlIndex = readBuf.firstIndex(of: 0x0A) {
                let lineData = readBuf.subdata(in: 0..<nlIndex)
                readBuf.removeSubrange(0...nlIndex)
                return String(data: lineData, encoding: .utf8) ?? ""
            }
            var chunk = [UInt8](repeating: 0, count: 4096)
            let n = Darwin.read(fd, &chunk, chunk.count)
            guard n > 0 else {
                throw AppUpdaterAssertionFailure(description: "UDS read failed/EOF: errno=\(errno)")
            }
            readBuf.append(contentsOf: chunk.prefix(n))
        }
    }
}

private func writeMinimalPlist(bundleID: String, executableName: String, to url: URL) throws {
    let plist: [String: Any] = [
        "CFBundleIdentifier": bundleID,
        "CFBundleName": executableName,
        "CFBundleExecutable": executableName,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": "2.9.0",
        "CFBundleVersion": "2.9.0",
    ]
    let data = try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
    try data.write(to: url)
}

private func createSyntheticAppBundle(
    at appURL: URL,
    includeCli: Bool = true,
    includeUiHelper: Bool = true,
    uiBundleID: String = AppUpdater.expectedUiBundleIdentifier,
    signUiHelper: Bool = true,
    signOuter: Bool = true
) throws {
    let fm = FileManager.default
    let macosDir = appURL.appendingPathComponent("Contents/MacOS", isDirectory: true)
    try fm.createDirectory(at: macosDir, withIntermediateDirectories: true)
    try writeMinimalPlist(
        bundleID: AppUpdater.expectedBundleIdentifier,
        executableName: AppUpdater.expectedExecutableName,
        to: appURL.appendingPathComponent("Contents/Info.plist")
    )

    // Use a real system Mach-O binary so `codesign` can sign & verify it deterministically
    let templateBin = URL(fileURLWithPath: "/usr/bin/true")
    let engineBin = macosDir.appendingPathComponent(AppUpdater.expectedExecutableName)
    try fm.copyItem(at: templateBin, to: engineBin)
    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: engineBin.path)

    if includeCli {
        let cliBin = macosDir.appendingPathComponent(AppUpdater.expectedCliExecutableName)
        try fm.copyItem(at: templateBin, to: cliBin)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: cliBin.path)
    }

    let uiAppURL = appURL.appendingPathComponent(AppUpdater.expectedUiHelperRelativePath, isDirectory: true)
    if includeUiHelper {
        let uiMacosDir = uiAppURL.appendingPathComponent("Contents/MacOS", isDirectory: true)
        try fm.createDirectory(at: uiMacosDir, withIntermediateDirectories: true)
        try writeMinimalPlist(
            bundleID: uiBundleID,
            executableName: AppUpdater.expectedUiExecutableName,
            to: uiAppURL.appendingPathComponent("Contents/Info.plist")
        )
        let uiBin = uiMacosDir.appendingPathComponent(AppUpdater.expectedUiExecutableName)
        try fm.copyItem(at: templateBin, to: uiBin)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: uiBin.path)

        if signUiHelper {
            let res = try updaterRunShell("/usr/bin/codesign", arguments: ["--force", "--sign", "-", uiAppURL.path])
            try updaterExpect(res.exitCode == 0, "signing synthetic MiDisplayUI.app failed: \(res.output)")
        } else {
            _ = try? updaterRunShell("/usr/bin/codesign", arguments: ["--remove-signature", uiBin.path])
        }
    }

    if includeCli && signOuter {
        let cliBin = macosDir.appendingPathComponent(AppUpdater.expectedCliExecutableName)
        let res = try updaterRunShell("/usr/bin/codesign", arguments: ["--force", "--sign", "-", cliBin.path])
        try updaterExpect(res.exitCode == 0, "signing synthetic midisplay-cli failed: \(res.output)")
    }

    if signOuter {
        let res = try updaterRunShell("/usr/bin/codesign", arguments: ["--force", "--sign", "-", appURL.path])
        try updaterExpect(res.exitCode == 0, "signing synthetic MiDisplay.app failed: \(res.output)")
    } else {
        _ = try? updaterRunShell("/usr/bin/codesign", arguments: ["--remove-signature", engineBin.path])
    }
}

func runAppUpdaterTests() {
    setbuf(stdout, nil)
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("AppUpdater (原地免卸载更新、fail-closed 校验、双包验证与原态恢复):")

    check("InstallEligibility：区分 /Applications、只读卷、AppTranslocation 与非 .app 路径") {
        let appURL = URL(fileURLWithPath: "/Applications/MiDisplay.app")
        try updaterExpectEqual(
            AppUpdater.evaluateInstallEligibility(bundleURL: appURL, isWritable: { _ in true }),
            .eligible(targetAppURL: appURL, requiresAdminPrivileges: false),
            "可写 /Applications 应免提权"
        )
        try updaterExpectEqual(
            AppUpdater.evaluateInstallEligibility(bundleURL: appURL, isWritable: { _ in false }),
            .eligible(targetAppURL: appURL, requiresAdminPrivileges: true),
            "不可写 /Applications 应标记需管理员提权"
        )

        let translocated = URL(fileURLWithPath: "/private/var/folders/xx/AppTranslocation/ABCD/d/MiDisplay.app")
        if case .ineligible = AppUpdater.evaluateInstallEligibility(bundleURL: translocated, isWritable: { _ in true }) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "AppTranslocation 路径应拒绝原地替换")
        }

        let dmgURL = URL(fileURLWithPath: "/Volumes/MiDisplay/MiDisplay.app")
        if case .ineligible = AppUpdater.evaluateInstallEligibility(bundleURL: dmgURL, isWritable: { _ in true }) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "/Volumes 只读卷路径应拒绝原地替换")
        }

        let cliURL = URL(fileURLWithPath: "/usr/local/bin/MiDisplay")
        if case .ineligible = AppUpdater.evaluateInstallEligibility(bundleURL: cliURL, isWritable: { _ in true }) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "非 .app 路径应拒绝原地替换")
        }
    }

    check("parseSHA256Sums 与 sha256Hex：精准匹配多文件校验清单并校验真实文件摘要") {
        let zipHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        let pkgHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        let sums = """
        # MiDisplay checksums
        \(zipHash.uppercased())  MiDisplay-2.5.0-macOS.zip
        \(pkgHash) *./MiDisplay-2.5.0-macOS.pkg
        """

        try updaterExpectEqual(
            AppUpdater.parseSHA256Sums(sums, matchingFileName: "MiDisplay-2.5.0-macOS.zip"),
            zipHash
        )
        try updaterExpectEqual(
            AppUpdater.parseSHA256Sums(sums, matchingFileName: "MiDisplay-2.5.0-macOS.pkg"),
            pkgHash
        )
        try updaterExpectEqual(
            AppUpdater.parseSHA256Sums(sums, matchingFileName: "Other.zip"),
            nil
        )

        // 空文件的标准 SHA-256 应等于 e3b0c44...
        let tmp = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-sha256-test-\(UUID().uuidString).bin")
        defer { try? FileManager.default.removeItem(at: tmp) }
        try Data().write(to: tmp)
        try updaterExpectEqual(try AppUpdater.sha256Hex(ofFile: tmp), zipHash)
    }

    check("verifyArchiveChecksum (fail-closed)：缺 URL / HTTP 404 / 空清单 / 缺目标条目 / 摘要不匹配均强制失败，合法摘要通过") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-checksum-fc-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let archiveURL = tmpDir.appendingPathComponent("MiDisplay-2.9.0-macOS.zip")
        try Data("midisplay-phase3-archive-payload".utf8).write(to: archiveURL)
        let realHash = try AppUpdater.sha256Hex(ofFile: archiveURL)
        let dummySumsURL = URL(string: "https://example.invalid/MiDisplay-2.9.0-macOS-SHA256SUMS.txt")!

        // 1. Missing checksum URL -> fail-closed (.checksumMissing)
        do {
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(archiveURL: archiveURL, checksumURL: nil)
            }
            throw AppUpdaterAssertionFailure(description: "缺少 checksumURL 必须失败")
        } catch AppUpdateError.checksumMissing {
            // expected
        }

        // 2. HTTP 404 -> fail-closed (.checksumMissing)
        do {
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(
                    archiveURL: archiveURL,
                    checksumURL: dummySumsURL,
                    fetchChecksum: { _ in (Data("Not Found".utf8), 404) }
                )
            }
            throw AppUpdaterAssertionFailure(description: "HTTP 404 必须失败，绝不可静默跳过")
        } catch AppUpdateError.checksumMissing(let detail) {
            try updaterExpect(detail.contains("404"), "错误信息应包含 HTTP 404")
        }

        // 3. Empty checksum body -> fail-closed (.checksumMissing)
        do {
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(
                    archiveURL: archiveURL,
                    checksumURL: dummySumsURL,
                    fetchChecksum: { _ in (Data(), 200) }
                )
            }
            throw AppUpdaterAssertionFailure(description: "空 SHA256SUMS.txt 必须失败")
        } catch AppUpdateError.checksumMissing {
            // expected
        }

        // 4. Unparseable checksum text -> fail-closed (.checksumMissing)
        do {
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(
                    archiveURL: archiveURL,
                    checksumURL: dummySumsURL,
                    fetchChecksum: { _ in (Data("corrupted-non-sha-content\n".utf8), 200) }
                )
            }
            throw AppUpdaterAssertionFailure(description: "无法解析的 SHA256SUMS.txt 必须失败")
        } catch AppUpdateError.checksumMissing {
            // expected
        }

        // 5. Missing target asset entry -> fail-closed (.checksumMissing)
        do {
            let otherOnly = "\(realHash)  MiDisplay-2.9.0-macOS.pkg\n"
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(
                    archiveURL: archiveURL,
                    checksumURL: dummySumsURL,
                    fetchChecksum: { _ in (Data(otherOnly.utf8), 200) }
                )
            }
            throw AppUpdaterAssertionFailure(description: "清单缺少目标资产条目必须失败")
        } catch AppUpdateError.checksumMissing {
            // expected
        }

        // 6. Bad hash -> fail-closed (.checksumMismatch)
        let badHash = String(repeating: "0", count: 64)
        do {
            let badSums = "\(badHash)  MiDisplay-2.9.0-macOS.zip\n"
            try updaterRunAsync {
                try await AppUpdater.verifyArchiveChecksum(
                    archiveURL: archiveURL,
                    checksumURL: dummySumsURL,
                    fetchChecksum: { _ in (Data(badSums.utf8), 200) }
                )
            }
            throw AppUpdaterAssertionFailure(description: "SHA-256 不一致必须失败")
        } catch AppUpdateError.checksumMismatch(let expected, let actual) {
            try updaterExpectEqual(expected, badHash)
            try updaterExpectEqual(actual, realHash)
        }

        // 7. Valid hash -> PASS
        let validSums = """
        # release sums
        \(realHash.uppercased())  MiDisplay-2.9.0-macOS.zip
        \(badHash)  MiDisplay-2.9.0-macOS.pkg
        """
        try updaterRunAsync {
            try await AppUpdater.verifyArchiveChecksum(
                archiveURL: archiveURL,
                checksumURL: dummySumsURL,
                fetchChecksum: { _ in (Data(validSums.utf8), 200) }
            )
        }

        // 8. AppUpdateDownloader.downloadAndPrepare with checksumURL == nil fails immediately before downloading
        let fakeCurrentApp = tmpDir.appendingPathComponent("MiDisplay.app", isDirectory: true)
        try FileManager.default.createDirectory(at: fakeCurrentApp, withIntermediateDirectories: true)
        do {
            let downloader = AppUpdateDownloader()
            _ = try updaterRunAsync {
                try await downloader.downloadAndPrepare(
                    version: "2.9.0",
                    downloadURL: archiveURL,
                    checksumURL: nil,
                    assetName: "MiDisplay-2.9.0-macOS.zip",
                    currentBundleURL: fakeCurrentApp,
                    onProgress: { _ in },
                    onPhaseVerify: {}
                )
            }
            throw AppUpdaterAssertionFailure(description: "downloadAndPrepare 缺少 checksumURL 必须 fail-closed")
        } catch AppUpdateError.checksumMissing {
            // expected
        }
    }

    check("CodeSignIdentity 解析与跨版本多包签名过渡评估（拦截主包或 MiDisplayUI 退化）") {
        let adHoc = AppUpdater.parseCodeSignIdentity(
            codesignDetails: "Signature=adhoc\nTeamIdentifier=not set\n",
            designatedRequirement: "# designated => cdhash H\"d309525f4bded1cbf0886a13c3160a8ac3384958\""
        )
        try updaterExpectEqual(adHoc, .adHoc)

        let appleTeam = AppUpdater.parseCodeSignIdentity(
            codesignDetails: "Authority=Apple Development: demo@example.com\nTeamIdentifier=R743M6RVJ8\n",
            designatedRequirement: "# designated => identifier \"com.midisplay.app\" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = \"R743M6RVJ8\""
        )
        try updaterExpectEqual(appleTeam, .appleTeam(teamID: "R743M6RVJ8"))

        // macOS codesign -dr - 实测常输出不带引号的 subject.OU = R743M6RVJ8
        let appleTeamUnquoted = AppUpdater.parseCodeSignIdentity(
            codesignDetails: "Authority=Apple Development: demo@example.com\n",
            designatedRequirement: "designated => identifier \"com.midisplay.ui\" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8"
        )
        try updaterExpectEqual(appleTeamUnquoted, .appleTeam(teamID: "R743M6RVJ8"))

        let selfSigned = AppUpdater.parseCodeSignIdentity(
            codesignDetails: "Authority=MiDisplay Dev\nTeamIdentifier=not set\n",
            designatedRequirement: "# designated => identifier \"com.midisplay.app\" and certificate leaf = H\"aabbccddeeff00112233445566778899aabbccdd\""
        )
        try updaterExpectEqual(selfSigned, .selfSigned(leafHash: "aabbccddeeff00112233445566778899aabbccdd"))

        // 同 Team（含证书年度续期）保持保留
        try updaterExpectEqual(
            AppUpdater.assessSignatureTransition(current: appleTeam, incoming: .appleTeam(teamID: "R743M6RVJ8")),
            .preserved
        )
        // ad-hoc 升级到稳定证书安全放行
        try updaterExpectEqual(
            AppUpdater.assessSignatureTransition(current: .adHoc, incoming: appleTeam),
            .preserved
        )
        // 稳定证书退化为 ad-hoc 必须告警
        if case .warning(let reason) = AppUpdater.assessSignatureTransition(current: appleTeam, incoming: .adHoc) {
            try updaterExpect(reason.contains("ad-hoc"), "告警应说明临时签名退化")
        } else {
            throw AppUpdaterAssertionFailure(description: "稳定签名降级为 ad-hoc 应触发警告")
        }
        // 切换不同自签名证书也应告警
        if case .warning = AppUpdater.assessSignatureTransition(
            current: selfSigned,
            incoming: .selfSigned(leafHash: "1111111111111111111111111111111111111111")
        ) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "切换不同证书指纹应触发警告")
        }

        // 多包联合评估：主包与 MiDisplayUI.app 均同 Team -> preserved
        try updaterExpectEqual(
            AppUpdater.assessMultiBundleSignatureTransition(
                currentApp: appleTeam,
                incomingApp: .appleTeam(teamID: "R743M6RVJ8"),
                incomingUiHelper: .appleTeam(teamID: "R743M6RVJ8")
            ),
            .preserved
        )
        // 主包稳定但 MiDisplayUI.app 退化为 ad-hoc -> warning
        if case .warning = AppUpdater.assessMultiBundleSignatureTransition(
            currentApp: appleTeam,
            incomingApp: appleTeam,
            incomingUiHelper: .adHoc
        ) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "内置 MiDisplayUI.app 退化为 ad-hoc 必须触发警告")
        }
        // 从 ad-hoc 升级，但新版内部主包与 MiDisplayUI 签名不一致 -> warning
        if case .warning = AppUpdater.assessMultiBundleSignatureTransition(
            currentApp: .adHoc,
            incomingApp: appleTeam,
            incomingUiHelper: .adHoc
        ) {
            // ok
        } else {
            throw AppUpdaterAssertionFailure(description: "新版主包与 MiDisplayUI 签名不一致必须触发警告")
        }
    }

    check("verifyAppBundle：校验 MiDisplay、midisplay-cli、Helpers/MiDisplayUI.app 与双包 codesign --verify --deep --strict") {
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-bundle-verify-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }

        // 1. Complete signed multi-process bundle passes
        let goodApp = root.appendingPathComponent("Good.app", isDirectory: true)
        try createSyntheticAppBundle(at: goodApp)
        try AppUpdater.verifyAppBundle(at: goodApp)

        // 2. Missing midisplay-cli fails with invalidAppBundle
        let noCliApp = root.appendingPathComponent("NoCli.app", isDirectory: true)
        try createSyntheticAppBundle(at: noCliApp, includeCli: false)
        do {
            try AppUpdater.verifyAppBundle(at: noCliApp)
            throw AppUpdaterAssertionFailure(description: "缺少 midisplay-cli 必须被拦截")
        } catch AppUpdateError.invalidAppBundle(let msg) {
            try updaterExpect(msg.contains("midisplay-cli"), "报错应指明缺少 midisplay-cli")
        }

        // 3. Missing Helpers/MiDisplayUI.app fails with invalidAppBundle
        let noUiApp = root.appendingPathComponent("NoUi.app", isDirectory: true)
        try createSyntheticAppBundle(at: noUiApp, includeUiHelper: false)
        do {
            try AppUpdater.verifyAppBundle(at: noUiApp)
            throw AppUpdaterAssertionFailure(description: "缺少 MiDisplayUI.app 必须被拦截")
        } catch AppUpdateError.invalidAppBundle(let msg) {
            try updaterExpect(msg.contains("MiDisplayUI.app"), "报错应指明缺少 MiDisplayUI.app")
        }

        // 4. Wrong MiDisplayUI bundle ID fails with invalidAppBundle
        let badUiIdApp = root.appendingPathComponent("BadUiId.app", isDirectory: true)
        try createSyntheticAppBundle(at: badUiIdApp, uiBundleID: "com.wrong.ui")
        do {
            try AppUpdater.verifyAppBundle(at: badUiIdApp)
            throw AppUpdaterAssertionFailure(description: "MiDisplayUI.app 错误 Bundle ID 必须被拦截")
        } catch AppUpdateError.invalidAppBundle {
            // expected
        }

        // 5. Tampered MiDisplayUI.app fails codesign verification
        let badUiSigApp = root.appendingPathComponent("BadUiSig.app", isDirectory: true)
        try createSyntheticAppBundle(at: badUiSigApp, signUiHelper: false, signOuter: false)
        do {
            try AppUpdater.verifyAppBundle(at: badUiSigApp)
            throw AppUpdaterAssertionFailure(description: "未签名 MiDisplayUI.app 必须触发签名校验失败")
        } catch AppUpdateError.signatureVerificationFailed(let msg) {
            try updaterExpect(msg.contains("MiDisplayUI.app"), "报错应指明 MiDisplayUI.app 签名校验失败")
        }
    }

    check("Live MacControlBridge：更新前持久化 pre_update_ui_connected、发送 ui.quit 并在重启后一次性消费") {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-preupdate-\(getpid())-\(UUID().uuidString.prefix(8))", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let bridge = try MacControlBridge(
            configDirOverride: tempDir.path,
            engineVersion: "2.9.0-test",
            hostId: "MAC-P3-UPD",
            headlessMode: true,
            enableFileWatcher: false,
            onRpcDispatch: { _, _, _ in .result(Data("{\"ok\":true}".utf8)) },
            onConfigReload: nil
        )
        defer {
            bridge.stopIpc()
            bridge.destroy()
        }
        try bridge.startIpc()
        guard let paths = bridge.getPaths() else {
            throw AppUpdaterAssertionFailure(description: "bridge.getPaths() returned nil")
        }

        // Case A: 纯无头运行（无已连接 MiDisplayUI）
        let headlessSnap = AppUpdater.preparePreUpdateMode(bridge: bridge)
        try updaterExpectEqual(headlessSnap.uiConnected, false)
        try updaterExpectEqual(headlessSnap.restoreHeadless, true)
        try updaterExpectEqual(headlessSnap.statePersisted, true)
        try updaterExpectEqual(headlessSnap.uiQuitSent, false)

        let stateTextA = try String(contentsOfFile: paths.stateFile, encoding: .utf8)
        try updaterExpect(stateTextA.contains("\"pre_update_ui_connected\": false"), "state.json 应持久化 pre_update_ui_connected=false")
        try updaterExpectEqual(AppUpdater.consumePreUpdateUiConnected(bridge: bridge), false)
        try updaterExpectEqual(AppUpdater.consumePreUpdateUiConnected(bridge: bridge), nil, "消费后应已清除")

        // Case B: 连接真实 UDS GUI 客户端 -> 持久化 true 并向 MiDisplayUI 推送 ui.quit
        let guiClient = try UpdaterTestUdsClient(socketPath: paths.controlEndpoint)
        try guiClient.sendLine(
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.hello\",\"params\":{\"protocol_version\":1,\"client_kind\":\"gui\",\"client_name\":\"MiDisplayUI-P3\",\"pid\":\(getpid())}}"
        )
        let helloResp = try guiClient.readLine()
        try updaterExpect(helloResp.contains("\"result\""), "GUI rpc.hello 应成功: \(helloResp)")

        let guiSnap = AppUpdater.preparePreUpdateMode(bridge: bridge)
        try updaterExpectEqual(guiSnap.uiConnected, true)
        try updaterExpectEqual(guiSnap.restoreHeadless, false)
        try updaterExpectEqual(guiSnap.statePersisted, true)
        try updaterExpectEqual(guiSnap.uiQuitSent, true)

        let pushedLine = try guiClient.readLine()
        try updaterExpect(pushedLine.contains("\"method\":\"ui.directive\""), "应向 GUI 推送 ui.directive: \(pushedLine)")
        try updaterExpect(pushedLine.contains("\"action\":\"ui.quit\""), "ui.directive 应为 ui.quit: \(pushedLine)")

        let stateTextB = try String(contentsOfFile: paths.stateFile, encoding: .utf8)
        try updaterExpect(stateTextB.contains("\"pre_update_ui_connected\": true"), "state.json 应持久化 pre_update_ui_connected=true")
        try updaterExpectEqual(AppUpdater.consumePreUpdateUiConnected(bridge: bridge), true)
        try updaterExpectEqual(AppUpdater.consumePreUpdateUiConnected(bridge: bridge), nil)
    }

    check("buildInstallScript：双进程停机、SMAppService 抢跑清理、headless/GUI 双模式恢复与 zsh -n 语法校验") {
        let guiScript = AppUpdater.buildInstallScript(
            pid: 4242,
            stagedAppPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.9.0/MiDisplay.app",
            targetAppPath: "/Applications/MiDisplay.app",
            workDirPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.9.0",
            requiresAdminPrivileges: false,
            restoreHeadless: false
        )
        try updaterExpect(guiScript.contains("OLD_PID=4242"), "应等待旧进程 PID 退出")
        try updaterExpect(guiScript.contains("RESTORE_HEADLESS=0"), "非无头更新应设置 RESTORE_HEADLESS=0")
        try updaterExpect(guiScript.contains("pkill -TERM -x MiDisplayUI"), "应先优雅停止 MiDisplayUI")
        try updaterExpect(guiScript.contains("pkill -KILL -x MiDisplayUI"), "超时后应 SIGKILL 兜底 MiDisplayUI")
        try updaterExpect(guiScript.contains("pkill -KILL -x MiDisplay"), "超时后应 SIGKILL 兜底 MiDisplay")
        try updaterExpect(guiScript.contains(".MiDisplay.app.backup.4242"), "应先原子备份旧包")
        try updaterExpect(guiScript.contains("mv '/Applications/.MiDisplay.app.backup.4242' '/Applications/MiDisplay.app'"), "替换失败时必须自动回滚")
        try updaterExpect(guiScript.contains("xattr -dr com.apple.quarantine '/Applications/MiDisplay.app'"), "应清理 quarantine")
        try updaterExpect(guiScript.contains("SMAppService"), "应包含 post-mv SMAppService 抢跑清理")
        try updaterExpect(guiScript.contains("/usr/bin/open -n '/Applications/MiDisplay.app'"), "桌面模式替换后应正常拉起")
        try updaterExpect(!guiScript.contains("osascript"), "可写目录无需提权脚本")

        // 验证 SMAppService 清理位于原子替换之后、重新拉起之前
        guard let swapRange = guiScript.range(of: "xattr -dr com.apple.quarantine"),
              let respawnRange = guiScript.range(of: "SMAppService"),
              let relaunchRange = guiScript.range(of: "/usr/bin/open -g -j -n -a") else {
            throw AppUpdaterAssertionFailure(description: "安装脚本缺少关键阶段标记")
        }
        try updaterExpect(swapRange.upperBound < respawnRange.lowerBound, "SMAppService 清理必须在 mv 替换之后")
        try updaterExpect(respawnRange.upperBound < relaunchRange.lowerBound, "SMAppService 清理必须在重新拉起之前")
        try updaterValidateZshSyntax(guiScript, label: "buildInstallScript(restoreHeadless: false)")

        let headlessScript = AppUpdater.buildInstallScript(
            pid: 4243,
            stagedAppPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.9.0/MiDisplay.app",
            targetAppPath: "/Applications/MiDisplay.app",
            workDirPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.9.0",
            requiresAdminPrivileges: false,
            restoreHeadless: true
        )
        try updaterExpect(headlessScript.contains("RESTORE_HEADLESS=1"), "无头更新应设置 RESTORE_HEADLESS=1")
        try updaterExpect(
            headlessScript.contains("/usr/bin/open -g -j -n -a '/Applications/MiDisplay.app' --args --daemon"),
            "无头模式应使用 open -g -j -n -a <target> --args --daemon 重启"
        )
        try updaterValidateZshSyntax(headlessScript, label: "buildInstallScript(restoreHeadless: true)")

        let adminScript = AppUpdater.buildInstallScript(
            pid: 99,
            stagedAppPath: "/tmp/moker's dir/MiDisplay.app",
            targetAppPath: "/Applications/MiDisplay.app",
            workDirPath: "/tmp/moker's dir",
            requiresAdminPrivileges: true,
            restoreHeadless: true
        )
        try updaterExpect(adminScript.contains("with administrator privileges"), "不可写目录应走管理员提权")
        try updaterExpect(adminScript.contains("moker'\\''s dir"), "单引号路径必须正确转义")
        try updaterExpect(!adminScript.contains("then;"), "AppleScript 拼接的 POSIX sh 不可包含非法 'then;' 语法")
        try updaterValidateZshSyntax(adminScript, label: "buildInstallScript(requiresAdminPrivileges: true)")
    }

    check("Phase 3 打包与发布脚本：zsh -n 语法校验与多进程/软链/签名门禁断言") {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent() // macos/Tests
            .deletingLastPathComponent() // macos
            .deletingLastPathComponent() // repo root

        let scripts = [
            "build.sh",
            "install.sh",
            "scripts/package-pkg.sh",
            "scripts/release-macos-local.sh",
        ]
        for rel in scripts {
            let scriptURL = repoRoot.appendingPathComponent(rel)
            try updaterExpect(FileManager.default.fileExists(atPath: scriptURL.path), "缺少脚本: \(rel)")
            let res = try updaterRunShell("/bin/zsh", arguments: ["-n", scriptURL.path])
            try updaterExpect(res.exitCode == 0, "\(rel) zsh -n 语法失败: \(res.output)")
        }

        let pkgScript = try String(contentsOf: repoRoot.appendingPathComponent("scripts/package-pkg.sh"), encoding: .utf8)
        try updaterExpect(pkgScript.contains("pkill -TERM -x MiDisplayUI"), "package-pkg.sh preinstall 应优雅停止 MiDisplayUI")
        try updaterExpect(pkgScript.contains("pkill -TERM -x MiDisplay"), "package-pkg.sh preinstall 应优雅停止 MiDisplay")
        try updaterExpect(pkgScript.contains("pkill -TERM -x MonitorSwitch"), "package-pkg.sh preinstall 应优雅停止 MonitorSwitch")
        try updaterExpect(pkgScript.contains("SMAppService"), "package-pkg.sh postinstall 应包含 SMAppService 抢跑清理")
        try updaterExpect(pkgScript.contains("mkdir -p /usr/local/bin"), "package-pkg.sh postinstall 应确保 /usr/local/bin 存在")
        try updaterExpect(
            pkgScript.contains("ln -sfn \"$APP_DEST/Contents/MacOS/midisplay-cli\" /usr/local/bin/midisplay"),
            "package-pkg.sh postinstall 应使用 ln -sfn 创建 /usr/local/bin/midisplay 软链"
        )
        try updaterExpect(pkgScript.contains("launchctl asuser"), "package-pkg.sh postinstall 应经 launchctl asuser 重启")
        try updaterExpect(pkgScript.contains("BundleIsRelocatable"), "package-pkg.sh 应禁用 BundleIsRelocatable")

        let installScript = try String(contentsOf: repoRoot.appendingPathComponent("install.sh"), encoding: .utf8)
        try updaterExpect(installScript.contains("pkill -TERM -x MiDisplayUI"), "install.sh 应停止 MiDisplayUI")
        try updaterExpect(installScript.contains("pkill -TERM -x MiDisplay"), "install.sh 应停止 MiDisplay")
        try updaterExpect(installScript.contains("SMAppService"), "install.sh 应保留 post-mv SMAppService 抢跑清理")
        try updaterExpect(installScript.contains("/usr/local/bin/midisplay"), "install.sh 应支持 /usr/local/bin/midisplay 优先级 1")
        try updaterExpect(installScript.contains("/opt/homebrew/bin/midisplay"), "install.sh 应支持 /opt/homebrew/bin/midisplay 优先级 2")
        try updaterExpect(installScript.contains(".local/bin"), "install.sh 应支持 ~/.local/bin/midisplay 兜底并提示 PATH")
        try updaterExpect(installScript.contains("Contents/MacOS/midisplay-cli"), "install.sh 软链目标须为 Contents/MacOS/midisplay-cli")
        try updaterExpect(installScript.contains("Contents/Helpers/MiDisplayUI.app"), "install.sh 应校验 MiDisplayUI.app 零 cdhash")

        let releaseScript = try String(contentsOf: repoRoot.appendingPathComponent("scripts/release-macos-local.sh"), encoding: .utf8)
        try updaterExpect(releaseScript.contains("codesign --verify --deep --strict \"$UI_BUNDLE\""), "release-macos-local.sh 应校验 MiDisplayUI.app 签名")
        try updaterExpect(releaseScript.contains("codesign --verify --deep --strict \"$APP_BUNDLE\""), "release-macos-local.sh 应校验 MiDisplay.app 签名")
        try updaterExpect(releaseScript.contains("UI_DR_OUT"), "release-macos-local.sh 应校验 MiDisplayUI.app 零 cdhash")
        try updaterExpect(releaseScript.contains("libMiDisplayGallery.dylib"), "release-macos-local.sh 应校验 libMiDisplayGallery.dylib 通用架构")
        try updaterExpect(releaseScript.contains("ENGINE_INODE") && releaseScript.contains("CLI_INODE"), "release-macos-local.sh 应校验 MiDisplay 与 midisplay-cli 独立 inode")
    }

    if failed > 0 {
        fputs("❌ AppUpdater 测试失败 \(failed) 项\n", stderr)
        exit(1)
    } else {
        print("  -> AppUpdater 全部 \(passed) 项测试通过")
    }
}
