import Foundation

private struct SilentVolumeOsdTestError: Error, CustomStringConvertible {
    let description: String
}

private func svoExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw SilentVolumeOsdTestError(description: message)
    }
}

private func svoExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SilentVolumeOsdTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runSilentVolumeOsdTests() {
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

    print("SilentVolumeOsd:")

    check("Config.showMonitorVolumeOsd 默认值为 false，且持久化读写准确") {
        let suite = "com.midisplay.app.test.silentVolumeOsd.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SilentVolumeOsdTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        try svoExpectEqual(Config.showMonitorVolumeOsdKey, "MiDisplay.showMonitorVolumeOsd")
        try svoExpectEqual(Config.showMonitorVolumeOsd(in: defaults), false, "未配置时应默认关闭显示器自带音量条")

        Config.setShowMonitorVolumeOsd(true, in: defaults)
        try svoExpectEqual(Config.showMonitorVolumeOsd(in: defaults), true, "写入 true 后应读回 true")
        try svoExpectEqual(defaults.object(forKey: Config.showMonitorVolumeOsdKey) as? Bool, true)

        Config.setShowMonitorVolumeOsd(false, in: defaults)
        try svoExpectEqual(Config.showMonitorVolumeOsd(in: defaults), false, "写回 false 后应读回 false")
    }

    check("BleProtocol.Command 音量与静音编码：默认静默字节级向后兼容，showOsd=true 附加 1 并拦截越界") {
        // showOsd = false（默认与显式）：与旧版协议字节级 100% 一致
        try svoExpectEqual(try BleProtocol.Command.volume(40).encode(), Data("VOLUME 40\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.volume(40, showOsd: false).encode(), Data("VOLUME 40\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.volume(0, showOsd: false).encode(), Data("VOLUME 0\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.volume(100, showOsd: false).encode(), Data("VOLUME 100\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.mute.encode(), Data("MUTE\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.mute().encode(), Data("MUTE\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.mute(showOsd: false).encode(), Data("MUTE\n".utf8))

        // showOsd = true：携带可选参数 "1"
        try svoExpectEqual(try BleProtocol.Command.volume(40, showOsd: true).encode(), Data("VOLUME 40 1\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.volume(0, showOsd: true).encode(), Data("VOLUME 0 1\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.volume(100, showOsd: true).encode(), Data("VOLUME 100 1\n".utf8))
        try svoExpectEqual(try BleProtocol.Command.mute(showOsd: true).encode(), Data("MUTE 1\n".utf8))

        // 越界音量无论 showOsd 真假均被拦截
        for invalid in [
            BleProtocol.Command.volume(-1),
            .volume(-1, showOsd: true),
            .volume(101),
            .volume(101, showOsd: true),
        ] {
            try svoExpect((try? invalid.encode()) == nil, "越界音量命令应被拒绝: \(invalid)")
        }

        // 旧版 APK 返回 invalid_argument 错误码常量对齐
        let legacyErr = try BleProtocol.Response.decode(Data(
            #"{"ok":false,"cmd":"VOLUME","err":"invalid_argument"}"#.utf8
        ))
        try svoExpectEqual(legacyErr.ok, false)
        try svoExpectEqual(legacyErr.err, BleProtocol.invalidArgumentError)
    }

    if failed > 0 {
        fputs("❌ SilentVolumeOsdTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 SilentVolumeOsd 单元测试通过")
}
