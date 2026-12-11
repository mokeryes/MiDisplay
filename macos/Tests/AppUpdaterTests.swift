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

    print("AppUpdater (原地免卸载更新与签名一致性校验):")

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

    check("CodeSignIdentity 解析与跨版本签名过渡评估（拦截稳定签名退化为 ad-hoc）") {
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
    }

    check("buildInstallScript：路径单引号安全转义、原子备份回滚与自动重启指令完整") {
        let script = AppUpdater.buildInstallScript(
            pid: 4242,
            stagedAppPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.5.0/MiDisplay.app",
            targetAppPath: "/Applications/MiDisplay.app",
            workDirPath: "/Users/moker/Library/Caches/com.midisplay.app/Updates/2.5.0",
            requiresAdminPrivileges: false
        )
        try updaterExpect(script.contains("OLD_PID=4242"), "应等待旧进程 PID 退出")
        try updaterExpect(script.contains(".MiDisplay.app.backup.4242"), "应先原子备份旧包")
        try updaterExpect(script.contains("mv '/Applications/.MiDisplay.app.backup.4242' '/Applications/MiDisplay.app'"), "替换失败时必须自动回滚")
        try updaterExpect(script.contains("/usr/bin/open -n '/Applications/MiDisplay.app'"), "替换后应自动重启新版")
        try updaterExpect(!script.contains("osascript"), "可写目录无需提权脚本")

        let adminScript = AppUpdater.buildInstallScript(
            pid: 99,
            stagedAppPath: "/tmp/moker's dir/MiDisplay.app",
            targetAppPath: "/Applications/MiDisplay.app",
            workDirPath: "/tmp/moker's dir",
            requiresAdminPrivileges: true
        )
        try updaterExpect(adminScript.contains("with administrator privileges"), "不可写目录应走管理员提权")
        try updaterExpect(adminScript.contains("moker'\\''s dir"), "单引号路径必须正确转义")
    }

    if failed > 0 {
        fputs("❌ AppUpdater 测试失败 \(failed) 项\n", stderr)
        exit(1)
    } else {
        print("  -> AppUpdater 全部 \(passed) 项测试通过")
    }
}
