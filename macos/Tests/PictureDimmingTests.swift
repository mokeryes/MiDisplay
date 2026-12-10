import Foundation

private struct PictureDimmingTestError: Error, CustomStringConvertible {
    let description: String
}

private func pdExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw PictureDimmingTestError(description: message)
    }
}

private func pdExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw PictureDimmingTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

func runPictureDimmingTests() {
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

    print("PictureMode & LocalDimming:")

    check("SDR 与 HDR 画面模式归组、HDR 信号池识别及目标写入值解析") {
        let standardSdr = [14, 69, 70, 71, 72, 73]
        let standardHdr = [18, 30, 31, 32, 33, 34]
        for raw in standardSdr {
            let state = PictureModeState(rawValue: raw)
            try pdExpectEqual(state.mode, .standard, "raw=\(raw)")
            try pdExpectEqual(state.isHdr, false, "raw=\(raw)")
        }
        for raw in standardHdr {
            let state = PictureModeState(rawValue: raw)
            try pdExpectEqual(state.mode, .standard, "raw=\(raw)")
            try pdExpectEqual(state.isHdr, true, "raw=\(raw)")
        }

        let gameSdr = [10, 64, 65, 66, 67, 68]
        let gameHdr = [16, 25, 26, 27, 28, 29, 13]
        for raw in gameSdr {
            let state = PictureModeState(rawValue: raw)
            try pdExpectEqual(state.mode, .game, "raw=\(raw)")
            try pdExpectEqual(state.isHdr, false, "raw=\(raw)")
        }
        for raw in gameHdr {
            let state = PictureModeState(rawValue: raw)
            try pdExpectEqual(state.mode, .game, "raw=\(raw)")
            try pdExpectEqual(state.isHdr, true, "raw=\(raw)")
        }

        try pdExpectEqual(PictureModeState(rawValue: 9), PictureModeState(rawValue: 9))
        try pdExpectEqual(PictureModeState(rawValue: 9).mode, .movie)
        try pdExpectEqual(PictureModeState(rawValue: 9).isHdr, false)
        try pdExpectEqual(PictureModeState(rawValue: 17).mode, .movie)
        try pdExpectEqual(PictureModeState(rawValue: 17).isHdr, true)

        // 其余 HDR 模式（如杜比/HDR Vivid 等）不强归入三大主模式，但仍准确识别处于 HDR 信号池
        for otherHdr in [4, 5, 6, 15, 19, 22, 35, 55, 59, 61, 76] {
            let state = PictureModeState(rawValue: otherHdr)
            try pdExpectEqual(state.mode, nil, "raw=\(otherHdr)")
            try pdExpectEqual(state.isHdr, true, "raw=\(otherHdr)")
        }

        // 其他 SDR 专业色域模式
        for otherSdr in [0, 1, 11, 50] {
            let state = PictureModeState(rawValue: otherSdr)
            try pdExpectEqual(state.mode, nil, "raw=\(otherSdr)")
            try pdExpectEqual(state.isHdr, false, "raw=\(otherSdr)")
        }

        // 目标 raw 写入值映射
        try pdExpectEqual(PictureMode.standard.targetRawValue(isHdr: false), 14)
        try pdExpectEqual(PictureMode.standard.targetRawValue(isHdr: true), 18)
        try pdExpectEqual(PictureMode.game.targetRawValue(isHdr: false), 10)
        try pdExpectEqual(PictureMode.game.targetRawValue(isHdr: true), 16)
        try pdExpectEqual(PictureMode.movie.targetRawValue(isHdr: false), 9)
        try pdExpectEqual(PictureMode.movie.targetRawValue(isHdr: true), 17)

        try pdExpectEqual(PictureMode.parseRaw(" 18 \n"), 18)
        try pdExpectEqual(PictureMode.parseRaw("null"), nil)
        try pdExpectEqual(PictureMode.parseRaw("-1"), nil)
    }

    check("精密控光 LocalDimmingLevel 范围校验、寄存器解析与折叠摘要文案") {
        try pdExpectEqual(LocalDimmingLevel(rawValue: 0)?.label, "关")
        try pdExpectEqual(LocalDimmingLevel(rawValue: 1)?.label, "低")
        try pdExpectEqual(LocalDimmingLevel(rawValue: 2)?.label, "中")
        try pdExpectEqual(LocalDimmingLevel(rawValue: 3)?.label, "高")
        try pdExpectEqual(LocalDimmingLevel(rawValue: -1), nil)
        try pdExpectEqual(LocalDimmingLevel(rawValue: 4), nil)

        try pdExpectEqual(LocalDimmingLevel.parse(" 0 \n"), .off)
        try pdExpectEqual(LocalDimmingLevel.parse("3"), .high)
        try pdExpectEqual(LocalDimmingLevel.parse("4"), nil)
        try pdExpectEqual(LocalDimmingLevel.parse("null"), nil)
        try pdExpectEqual(LocalDimmingLevel.parse(nil), nil)

        let sampleLog = "12-10 19:45:01.201  1000  1000 I System.out: RESULT: GET g_video__vid_local_dimming = 2\n"
        try pdExpectEqual(Mtk.parseRegisterValue(sampleLog), 2)
        try pdExpectEqual(Mtk.parseRegisterValue("no match"), nil)

        try pdExpectEqual(
            DevicePicture.summaryText(mode: .standard, isHdr: false, localDimming: .medium),
            "标准 · 控光中"
        )
        try pdExpectEqual(
            DevicePicture.summaryText(mode: .game, isHdr: true, localDimming: .high),
            "HDR 游戏 · 控光高"
        )
        try pdExpectEqual(
            DevicePicture.summaryText(mode: nil, isHdr: true, localDimming: .low),
            "HDR · 控光低"
        )
        try pdExpectEqual(
            DevicePicture.summaryText(mode: nil, isHdr: false, localDimming: nil),
            ""
        )
    }

    check("BLE 命令编码：PICMODE 与 DIMMING 合法值编码及越界拒绝") {
        let validCommands: [(BleProtocol.Command, String)] = [
            (.pictureMode(.standard, isHdr: false), "PICMODE 14\n"),
            (.pictureMode(.standard, isHdr: true), "PICMODE 18\n"),
            (.pictureMode(.game, isHdr: false), "PICMODE 10\n"),
            (.pictureMode(.game, isHdr: true), "PICMODE 16\n"),
            (.pictureMode(.movie, isHdr: false), "PICMODE 9\n"),
            (.pictureMode(.movie, isHdr: true), "PICMODE 17\n"),
            (.localDimming(.off), "DIMMING 0\n"),
            (.localDimming(.low), "DIMMING 1\n"),
            (.localDimming(.medium), "DIMMING 2\n"),
            (.localDimming(.high), "DIMMING 3\n"),
        ]
        for (cmd, expected) in validCommands {
            try pdExpectEqual(try cmd.encode(), Data(expected.utf8))
        }

        for invalid in [
            BleProtocol.Command.picmode(0),
            .picmode(-1),
            .picmode(99),
            .dimming(-1),
            .dimming(4),
            .dimming(100),
        ] {
            try pdExpect((try? invalid.encode()) == nil, "应拒绝非法命令: \(invalid)")
        }
    }

    check("BLE STATE 100% 向后兼容：旧版无 pic/ld 正常解析为 nil，新版完整解析并拦截越界值") {
        // 1. 旧版显示器 APK（无 pictureMode / localDimming 字段）
        let legacy = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29,"volume":30,"volumeMax":100,"muted":false,"backlight":70}"#.utf8
        ))
        try pdExpectEqual(legacy.source, 29)
        try pdExpectEqual(legacy.backlight, 70)
        try pdExpectEqual(legacy.pictureMode, nil)
        try pdExpectEqual(legacy.localDimming, nil)
        try pdExpectEqual(legacy.resolvedPictureMode, nil)
        try pdExpectEqual(legacy.isHdr, nil)
        try pdExpectEqual(legacy.resolvedLocalDimming, nil)

        // 2. 新版显示器 APK（携带 pictureMode 与 localDimming）
        let modern = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":30,"volume":20,"volumeMax":100,"muted":false,"backlight":85,"pictureMode":16,"localDimming":3}"#.utf8
        ))
        try pdExpectEqual(modern.pictureMode, 16)
        try pdExpectEqual(modern.resolvedPictureMode, .game)
        try pdExpectEqual(modern.isHdr, true)
        try pdExpectEqual(modern.localDimming, 3)
        try pdExpectEqual(modern.resolvedLocalDimming, .high)

        // 3. 兼容简写键 pic / ld
        let compact = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","pic":14,"ld":1}"#.utf8
        ))
        try pdExpectEqual(compact.pictureMode, 14)
        try pdExpectEqual(compact.resolvedPictureMode, .standard)
        try pdExpectEqual(compact.isHdr, false)
        try pdExpectEqual(compact.localDimming, 1)
        try pdExpectEqual(compact.resolvedLocalDimming, .low)

        // 4. 拦截越界的控光或负数画面模式
        for bad in [
            #"{"ok":true,"cmd":"STATE","localDimming":4}"#,
            #"{"ok":true,"cmd":"STATE","ld":-1}"#,
            #"{"ok":true,"cmd":"STATE","pictureMode":-1}"#,
        ] {
            try pdExpect((try? BleProtocol.Response.decode(Data(bad.utf8))) == nil, "应拒绝非法响应: \(bad)")
        }
    }

    check("旧版 BLE APK 返回未知命令错误时自动优雅回退在线无线 ADB（不误杀蓝牙主通道）") {
        let onlineAdb = TransportHealth(configured: true, online: true, latencyMs: 120)
        let offlineAdb = TransportHealth(configured: true, online: false, latencyMs: nil)

        let errUnknownCommand = try BleProtocol.Response.decode(Data(
            #"{"ok":false,"cmd":"PICMODE","err":"unknown_command"}"#.utf8
        ))
        let errUnknownCmd = try BleProtocol.Response.decode(Data(
            #"{"ok":false,"cmd":"DIMMING","err":"unknown_cmd"}"#.utf8
        ))
        try pdExpectEqual(
            TransportRouter.decideBleFallback(response: errUnknownCommand, adb: onlineAdb),
            .fallbackViaAdbKeepingBle
        )
        try pdExpectEqual(
            TransportRouter.decideBleFallback(response: errUnknownCmd, adb: onlineAdb),
            .fallbackViaAdbKeepingBle
        )
        try pdExpectEqual(
            TransportRouter.decideBleFallback(response: errUnknownCommand, adb: offlineAdb),
            .none
        )
        try pdExpectEqual(
            TransportRouter.decideBleFallback(response: nil, adb: onlineAdb),
            .failoverToAdb
        )

        let okDimming = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"DIMMING","localDimming":2}"#.utf8
        ))
        try pdExpectEqual(
            TransportRouter.decideBleFallback(response: okDimming, adb: onlineAdb),
            .none
        )
    }

    if failed > 0 {
        fputs("❌ PictureDimmingTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
}
