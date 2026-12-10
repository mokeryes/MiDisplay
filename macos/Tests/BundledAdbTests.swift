import Foundation

private struct BundledAdbAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func bundledExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw BundledAdbAssertionFailure(description: message)
    }
}

private func bundledExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw BundledAdbAssertionFailure(description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))")
    }
}

func runBundledAdbTests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        total += 1
        do {
            try body()
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("BundledAdb & BinaryResolution:")

    check("parseCommandVOutput：过滤 .zshrc 欢迎语与多余空行，从后往前提取真实绝对路径") {
        try bundledExpectEqual(
            Adb.parseCommandVOutput("/opt/homebrew/bin/adb\n"),
            "/opt/homebrew/bin/adb"
        )
        let noisyZshOutput = """
        Welcome to Darwin!
        [oh-my-zsh] Loaded custom theme from /Users/demo/.oh-my-zsh
        nvm is ready
          /Users/demo/Library/Android/sdk/platform-tools/adb  

        """
        try bundledExpectEqual(
            Adb.parseCommandVOutput(noisyZshOutput),
            "/Users/demo/Library/Android/sdk/platform-tools/adb"
        )
        try bundledExpectEqual(
            Adb.parseCommandVOutput("/Users/John Doe/Library/Android/sdk/platform-tools/adb"),
            "/Users/John Doe/Library/Android/sdk/platform-tools/adb"
        )
        try bundledExpectEqual(Adb.parseCommandVOutput(""), nil)
        try bundledExpectEqual(Adb.parseCommandVOutput("   \n\t  "), nil)
        try bundledExpectEqual(Adb.parseCommandVOutput("adb not found"), nil)
        try bundledExpectEqual(Adb.parseCommandVOutput("alias adb='adb -d'"), nil)
    }

    check("resolveBinaryPath：内置 Resources/adb 可执行时最高优先级命中且不触发 shell 回退") {
        var shellCalled = false
        let executables: Set<String> = [
            "/Applications/MonitorSwitch.app/Contents/Resources/adb",
            "/opt/homebrew/bin/adb",
        ]
        let resolved = Adb.resolveBinaryPath(
            bundledPath: "/Applications/MonitorSwitch.app/Contents/Resources/adb",
            candidates: ["/opt/homebrew/bin/adb", "/usr/local/bin/adb"],
            isExecutable: { executables.contains($0) },
            shellFallback: {
                shellCalled = true
                return "/custom/bin/adb"
            }
        )
        try bundledExpectEqual(resolved, "/Applications/MonitorSwitch.app/Contents/Resources/adb")
        try bundledExpect(!shellCalled, "命中内置 adb 时不应再拉起登录 shell")
    }

    check("resolveBinaryPath：内置缺失或不可执行时依次回退固定候选路径与 parseCommandVOutput") {
        let candidates = [
            "/opt/homebrew/bin/adb",
            "/usr/local/bin/adb",
            "/Users/demo/Library/Android/sdk/platform-tools/adb",
        ]

        // 1. 内置不可执行，命中候选列表第 2 项
        var shellCalled = false
        let hitSecond = Adb.resolveBinaryPath(
            bundledPath: "/Applications/MonitorSwitch.app/Contents/Resources/adb",
            candidates: candidates,
            isExecutable: { $0 == "/usr/local/bin/adb" || $0 == "/Users/demo/Library/Android/sdk/platform-tools/adb" },
            shellFallback: {
                shellCalled = true
                return nil
            }
        )
        try bundledExpectEqual(hitSecond, "/usr/local/bin/adb")
        try bundledExpect(!shellCalled, "命中固定候选路径时不应拉起登录 shell")

        // 2. 内置与固定候选均不可用，回退到带欢迎语干扰的 command -v 输出
        let hitShell = Adb.resolveBinaryPath(
            bundledPath: nil,
            candidates: candidates,
            isExecutable: { $0 == "/nix/store/android-tools/bin/adb" },
            shellFallback: { "Last login: Thu Dec 10\n/nix/store/android-tools/bin/adb\n" }
        )
        try bundledExpectEqual(hitShell, "/nix/store/android-tools/bin/adb")

        // 3. command -v 返回的路径不可执行或命令失败时返回 nil
        let notExec = Adb.resolveBinaryPath(
            bundledPath: nil,
            candidates: candidates,
            isExecutable: { _ in false },
            shellFallback: { "Welcome!\n/ghost/bin/adb\n" }
        )
        try bundledExpectEqual(notExec, nil)
    }

    check("真实文件权限校验：chmod 755 的内置 adb 可被优先选中，0644 不可执行文件自动跳过") {
        let fm = FileManager.default
        let tempDir = fm.temporaryDirectory.appendingPathComponent("MonitorSwitchBundledAdbTest-\(UUID().uuidString)")
        try fm.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tempDir) }

        let bundledFile = tempDir.appendingPathComponent("adb")
        let fallbackFile = tempDir.appendingPathComponent("fallback-adb")
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: bundledFile)
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: fallbackFile)
        try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: bundledFile.path)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: fallbackFile.path)

        // 0644 时应跳过 bundledFile 回退到 fallbackFile
        let beforeChmod = Adb.resolveBinaryPath(
            bundledPath: bundledFile.path,
            candidates: [fallbackFile.path],
            shellFallback: { nil }
        )
        try bundledExpectEqual(beforeChmod, fallbackFile.path)

        // chmod 755 后应优先命中 bundledFile
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: bundledFile.path)
        let afterChmod = Adb.resolveBinaryPath(
            bundledPath: bundledFile.path,
            candidates: [fallbackFile.path],
            shellFallback: { nil }
        )
        try bundledExpectEqual(afterChmod, bundledFile.path)
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 BundledAdb 单元测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 BundledAdb 测试失败\n", stderr)
        exit(1)
    }
}
