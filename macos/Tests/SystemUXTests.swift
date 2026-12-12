import Foundation

private struct SystemUXAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func suxExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw SystemUXAssertionFailure(description: message)
    }
}

private func suxExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SystemUXAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private final class MockLaunchAtLoginService: LaunchAtLoginServicing {
    var status: LaunchAtLoginStatus
    var registerCallCount = 0
    var unregisterCallCount = 0
    var openSettingsCallCount = 0
    var nextStatusOnRegister: LaunchAtLoginStatus = .enabled
    var nextStatusOnUnregister: LaunchAtLoginStatus = .notRegistered
    var shouldThrowOnRegister = false

    init(status: LaunchAtLoginStatus = .notRegistered) {
        self.status = status
    }

    func register() throws {
        registerCallCount += 1
        if shouldThrowOnRegister {
            status = nextStatusOnRegister
            throw NSError(domain: "SMAppServiceErrorDomain", code: 1, userInfo: [NSLocalizedDescriptionKey: "denied by user"])
        }
        status = nextStatusOnRegister
    }

    func unregister() throws {
        unregisterCallCount += 1
        status = nextStatusOnUnregister
    }

    func openSystemSettingsLoginItems() {
        openSettingsCallCount += 1
    }
}

func runSystemUXTests() {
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

    print("SystemUX (SemVer / UpdateChecker / LaunchAtLogin):")

    check("SemVer：解析标准版本、v/macos-v 前缀与多位数版本数值比较") {
        try suxExpectEqual(SemVer.parse("1.4.0"), SemVer(major: 1, minor: 4, patch: 0))
        try suxExpectEqual(SemVer.parse(" v1.4.1 \n"), SemVer(major: 1, minor: 4, patch: 1))
        try suxExpectEqual(SemVer.parse("macos-v1.10.2"), SemVer(major: 1, minor: 10, patch: 2))
        try suxExpectEqual(SemVer.parse("1.4.0+20261210"), SemVer(major: 1, minor: 4, patch: 0))

        // 按整数而非字典序比较：1.10.0 > 1.9.9，2.0.0 > 1.99.99
        try suxExpect(SemVer.parse("1.10.0")! > SemVer.parse("1.9.9")!, "1.10.0 应大于 1.9.9")
        try suxExpect(SemVer.parse("2.0.0")! > SemVer.parse("1.99.99")!, "2.0.0 应大于 1.99.99")
        try suxExpect(SemVer.parse("1.4.1")! > SemVer.parse("1.4.0")!, "1.4.1 应大于 1.4.0")

        // 拒绝预发布版本、段数错误与 Windows 标签前缀
        for invalid in ["", "1.4", "1.4.0.1", "1.5.0-beta.1", "v1.6.0-rc1", "windows-v1.5.0", "1.-1.0", "abc"] {
            try suxExpect(SemVer.parse(invalid) == nil, "应拒绝非法版本号: \(invalid)")
        }

        try suxExpectEqual(SemVer.parseMacReleaseTag("macos-v1.4.1"), SemVer(major: 1, minor: 4, patch: 1))
        try suxExpectEqual(SemVer.parseMacReleaseTag("v1.6.0"), SemVer(major: 1, minor: 6, patch: 0))
        try suxExpect(SemVer.parseMacReleaseTag("windows-v1.5.0") == nil, "windows-v* 不得被识别为 macOS 标签")
        try suxExpectEqual(
            SemVer.parseMacAssetVersion("MiDisplay-2.0.0-macOS.zip"),
            SemVer(major: 2, minor: 0, patch: 0)
        )
        try suxExpectEqual(
            SemVer.parseMacAssetVersion("MonitorSwitch-1.4.2-macOS.zip"),
            SemVer(major: 1, minor: 4, patch: 2)
        )
        try suxExpect(
            SemVer.parseMacAssetVersion("MiDisplay-2.0.0-Windows-x64.zip") == nil,
            "Windows 压缩包不得被识别为 macOS 资产"
        )
        try suxExpect(
            SemVer.parseMacAssetVersion("MonitorSwitch-1.5.0-Windows-x64.zip") == nil,
            "旧版 Windows 压缩包不得被识别为 macOS 资产"
        )
    }

    check("UpdateChecker：混合 windows-v1.5.0 与 macos-v1.4.1 时精准跳过 Windows 包并挑选 macos-v1.4.1") {
        let json = """
        [
          {
            "tag_name": "windows-v1.5.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/windows-v1.5.0",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.5.0-Windows-x64-Setup.exe",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/windows-v1.5.0/MonitorSwitch-1.5.0-Windows-x64-Setup.exe"
              },
              {
                "name": "MonitorSwitch-1.5.0-Windows-x64.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/windows-v1.5.0/MonitorSwitch-1.5.0-Windows-x64.zip"
              }
            ]
          },
          {
            "tag_name": "macos-v1.4.1",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/macos-v1.4.1",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitchBLE-1.4.1.apk",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v1.4.1/MonitorSwitchBLE-1.4.1.apk"
              },
              {
                "name": "MonitorSwitch-1.4.1-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v1.4.1/MonitorSwitch-1.4.1-macOS.zip"
              }
            ]
          },
          {
            "tag_name": "macos-v1.4.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/macos-v1.4.0",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.4.0-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v1.4.0/MonitorSwitch-1.4.0-macOS.zip"
              }
            ]
          }
        ]
        """.data(using: .utf8)!

        let result = try UpdateChecker.resolveLatestMacRelease(from: json, currentVersion: "1.4.0")
        try suxExpectEqual(
            result,
            .available(
                version: "1.4.1",
                downloadURL: URL(string: "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v1.4.1/MonitorSwitch-1.4.1-macOS.zip")!,
                checksumURL: nil,
                assetName: "MonitorSwitch-1.4.1-macOS.zip",
                releasePageURL: URL(string: "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/macos-v1.4.1")!
            )
        )

        // 当前已是 1.4.1 时，即便存在 windows-v1.5.0 也应返回 upToDate
        let upToDate = try UpdateChecker.resolveLatestMacRelease(from: json, currentVersion: "v1.4.1")
        try suxExpectEqual(upToDate, .upToDate(current: "1.4.1"))
    }

    check("UpdateChecker：统一 v1.6.0 双端同发与 draft/prerelease/纯 Windows 未就绪构建过滤") {
        let json = """
        [
          {
            "tag_name": "macos-v2.0.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/macos-v2.0.0",
            "draft": true,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-2.0.0-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v2.0.0/MonitorSwitch-2.0.0-macOS.zip"
              }
            ]
          },
          {
            "tag_name": "v1.9.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/v1.9.0",
            "draft": false,
            "prerelease": true,
            "assets": [
              {
                "name": "MonitorSwitch-1.9.0-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.9.0/MonitorSwitch-1.9.0-macOS.zip"
              }
            ]
          },
          {
            "tag_name": "v1.7.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/v1.7.0",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.7.0-Windows-x64-Setup.exe",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.7.0/MonitorSwitch-1.7.0-Windows-x64-Setup.exe"
              },
              {
                "name": "MonitorSwitch-1.7.0-Windows-x64.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.7.0/MonitorSwitch-1.7.0-Windows-x64.zip"
              }
            ]
          },
          {
            "tag_name": "v1.6.0",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/v1.6.0",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.6.0-Windows-x64-Setup.exe",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.6.0/MonitorSwitch-1.6.0-Windows-x64-Setup.exe"
              },
              {
                "name": "MonitorSwitch-1.6.0-Windows-x64.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.6.0/MonitorSwitch-1.6.0-Windows-x64.zip"
              },
              {
                "name": "MonitorSwitch-1.6.0-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.6.0/MonitorSwitch-1.6.0-macOS.zip"
              },
              {
                "name": "MonitorSwitchBLE-1.6.0.apk",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.6.0/MonitorSwitchBLE-1.6.0.apk"
              }
            ]
          },
          {
            "tag_name": "windows-v1.6.5",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/windows-v1.6.5",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.6.5-Windows-x64-Setup.exe",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/windows-v1.6.5/MonitorSwitch-1.6.5-Windows-x64-Setup.exe"
              }
            ]
          },
          {
            "tag_name": "macos-v1.4.1",
            "html_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/macos-v1.4.1",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MonitorSwitch-1.4.1-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/macos-v1.4.1/MonitorSwitch-1.4.1-macOS.zip"
              }
            ]
          }
        ]
        """.data(using: .utf8)!

        let result = try UpdateChecker.resolveLatestMacRelease(from: json, currentVersion: "1.4.0")
        try suxExpectEqual(
            result,
            .available(
                version: "1.6.0",
                downloadURL: URL(string: "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/download/v1.6.0/MonitorSwitch-1.6.0-macOS.zip")!,
                checksumURL: nil,
                assetName: "MonitorSwitch-1.6.0-macOS.zip",
                releasePageURL: URL(string: "https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases/tag/v1.6.0")!
            )
        )

        // 新品牌 MiDisplay-2.0.0-macOS.zip 及 SHA256SUMS.txt 资产精准识别
        let midisplayJson = """
        [
          {
            "tag_name": "v2.0.0",
            "html_url": "https://github.com/mokeryes/MiDisplay/releases/tag/v2.0.0",
            "draft": false,
            "prerelease": false,
            "assets": [
              {
                "name": "MiDisplay-2.0.0-Windows-x64-Setup.exe",
                "browser_download_url": "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplay-2.0.0-Windows-x64-Setup.exe"
              },
              {
                "name": "MiDisplay-2.0.0-macOS.zip",
                "browser_download_url": "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplay-2.0.0-macOS.zip"
              },
              {
                "name": "MiDisplay-2.0.0-macOS-SHA256SUMS.txt",
                "browser_download_url": "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplay-2.0.0-macOS-SHA256SUMS.txt"
              },
              {
                "name": "MiDisplayBLE-2.0.0.apk",
                "browser_download_url": "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplayBLE-2.0.0.apk"
              }
            ]
          }
        ]
        """.data(using: .utf8)!
        let miResult = try UpdateChecker.resolveLatestMacRelease(from: midisplayJson, currentVersion: "1.6.0")
        try suxExpectEqual(
            miResult,
            .available(
                version: "2.0.0",
                downloadURL: URL(string: "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplay-2.0.0-macOS.zip")!,
                checksumURL: URL(string: "https://github.com/mokeryes/MiDisplay/releases/download/v2.0.0/MiDisplay-2.0.0-macOS-SHA256SUMS.txt")!,
                assetName: "MiDisplay-2.0.0-macOS.zip",
                releasePageURL: URL(string: "https://github.com/mokeryes/MiDisplay/releases/tag/v2.0.0")!
            )
        )
    }

    check("UpdateChecker：请求头、8 秒超时与异常输入校验") {
        let req = UpdateChecker.makeRequest(currentVersion: "2.0.0")
        try suxExpectEqual(
            req.url?.absoluteString,
            "https://api.github.com/repos/mokeryes/MiDisplay/releases?per_page=15"
        )
        try suxExpectEqual(req.timeoutInterval, 8.0)
        try suxExpectEqual(req.value(forHTTPHeaderField: "Accept"), "application/vnd.github+json")
        try suxExpectEqual(req.value(forHTTPHeaderField: "User-Agent"), "MiDisplay-macOS/2.0.0")

        let emptyList = "[]".data(using: .utf8)!
        try suxExpectEqual(
            try UpdateChecker.resolveLatestMacRelease(from: emptyList, currentVersion: "1.4.0"),
            .upToDate(current: "1.4.0")
        )

        do {
            _ = try UpdateChecker.resolveLatestMacRelease(from: Data("not json".utf8), currentVersion: "1.4.0")
            throw SystemUXAssertionFailure(description: "损坏 JSON 应抛出 invalidResponseJSON")
        } catch let err as UpdateCheckError {
            try suxExpectEqual(err, .invalidResponseJSON)
        }

        do {
            _ = try UpdateChecker.resolveLatestMacRelease(from: emptyList, currentVersion: "invalid")
            throw SystemUXAssertionFailure(description: "非法当前版本应抛出 invalidCurrentVersion")
        } catch let err as UpdateCheckError {
            try suxExpectEqual(err, .invalidCurrentVersion("invalid"))
        }
    }

    check("LaunchAtLogin：register / unregister 状态切换与 requiresApproval 审批引导") {
        let mock = MockLaunchAtLoginService(status: .notRegistered)
        try suxExpectEqual(LaunchAtLogin.currentStatus(service: mock), .notRegistered)
        try suxExpect(!LaunchAtLogin.currentStatus(service: mock).isEnabled, "初始未启用")

        // 开启自启 → register()
        try LaunchAtLogin.setEnabled(true, service: mock)
        try suxExpectEqual(mock.registerCallCount, 1)
        try suxExpectEqual(LaunchAtLogin.currentStatus(service: mock), .enabled)
        try suxExpect(LaunchAtLogin.currentStatus(service: mock).isEnabled, "注册后应为 enabled")

        // 重复开启幂等，不再重复调用 register()
        try LaunchAtLogin.setEnabled(true, service: mock)
        try suxExpectEqual(mock.registerCallCount, 1)

        // 关闭自启 → unregister()
        try LaunchAtLogin.setEnabled(false, service: mock)
        try suxExpectEqual(mock.unregisterCallCount, 1)
        try suxExpectEqual(LaunchAtLogin.currentStatus(service: mock), .notRegistered)

        // 用户在系统设置关闭过登录项时，register 后进入 requiresApproval 状态并可跳转登录项设置
        mock.nextStatusOnRegister = .requiresApproval
        try LaunchAtLogin.setEnabled(true, service: mock)
        try suxExpectEqual(LaunchAtLogin.currentStatus(service: mock), .requiresApproval)
        try suxExpect(LaunchAtLogin.currentStatus(service: mock).requiresApproval, "应标记需要用户在系统设置批准")
        LaunchAtLogin.openSystemSettingsLoginItems(service: mock)
        try suxExpectEqual(mock.openSettingsCallCount, 1)
    }

    check("BleProvisioner：parseBroadcastDetailed 兼容旧格式、双机复用已有 Token 与含冒号自定义 Token") {
        // 1. 旧格式仅返回 deviceId
        let legacy = BleProvisioner.parseBroadcastDetailed(#"Broadcast completed: result=-1, data="CB4E64FF""#)
        try suxExpect(legacy.accepted, "旧格式应判定为 accepted")
        try suxExpectEqual(legacy.deviceId, "CB4E64FF")
        try suxExpectEqual(legacy.effectiveToken, nil)
        let legacyCompat = BleProvisioner.parseBroadcast(#"Broadcast completed: result=-1, data="CB4E64FF""#)
        try suxExpect(legacyCompat.accepted, "parseBroadcast 兼容接口应判定为 accepted")
        try suxExpectEqual(legacyCompat.deviceId, "CB4E64FF")

        // 2. 新格式双机复用返回已有 Token
        let reused = BleProvisioner.parseBroadcastDetailed(#"Broadcast completed: result=-1, data="CB4E64FF:48291037""#)
        try suxExpect(reused.accepted, "新格式应判定为 accepted")
        try suxExpectEqual(reused.deviceId, "CB4E64FF")
        try suxExpectEqual(reused.effectiveToken, "48291037")

        // 3. 含冒号的自定义合法 Token 只按首个冒号切分且完整保留
        let withColons = BleProvisioner.parseBroadcastDetailed(#"Broadcast completed: result=-1, data="CB4E64FF:my:custom:tok""#)
        try suxExpect(withColons.accepted, "含冒号 Token 应判定为 accepted")
        try suxExpectEqual(withColons.deviceId, "CB4E64FF")
        try suxExpectEqual(withColons.effectiveToken, "my:custom:tok")
    }

    if failed > 0 {
        fputs("❌ SystemUXTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 SystemUX 单元测试通过")
    }
}
