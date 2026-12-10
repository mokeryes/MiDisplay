import Foundation

// MARK: - MTK 寄存器通道（背光等真正生效的硬件写入）

enum Mtk {
    static let cacheDir = "/data/data/mitv.service/cache"
    static let jarPath = cacheDir + "/MtkDirectTool.jar"

    /// 部署内嵌的 MtkDirectTool.jar（Mimonitor_Toolbox，MIT）：
    /// 先 push 到 /sdcard，再借 TvService 系统权限复制进 mitv.service 私有目录
    static func deployJar(address: String) -> Bool {
        guard let local = Bundle.main.url(forResource: "MtkDirectTool", withExtension: "jar")?.path,
              Adb.push(local, "/sdcard/MtkDirectTool.jar", address: address) else { return false }
        Adb.tvServiceRun(["cp", "/sdcard/MtkDirectTool.jar", jarPath], address: address)
        return true
    }

    /// 寄存器直写背光（真正让屏幕变化的一步）
    @discardableResult
    static func setBacklight(_ value: Int, address: String) -> String? {
        Adb.tvServiceRun([
            "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
            "MtkDirectTool", "set", "g_disp__disp_back_light", "\(value)", "3",
        ], address: address)
    }

    /// 寄存器直写精密控光档位（0..3，第三个参数 update 固定传 3）
    @discardableResult
    static func setLocalDimming(_ value: Int, address: String) -> String? {
        Adb.tvServiceRun([
            "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
            "MtkDirectTool", "set", "g_video__vid_local_dimming", "\(value)", "3",
        ], address: address)
    }

    /// 解析 logcat 中 MtkDirectTool 输出（格式：RESULT: GET key = value）
    static func parseRegisterValue(_ log: String) -> Int? {
        guard let range = log.range(of: "= ") else { return nil }
        return Int(log[range.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines))
    }

    /// 经 logcat 读取指定 MTK 寄存器当前整数值
    static func readRegister(_ key: String, address: String) -> Int? {
        _ = Adb.shell("logcat -c", address: address)
        Adb.tvServiceRun([
            "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
            "MtkDirectTool", "get", key,
        ], address: address)
        for wait in [0.35, 0.65] {
            Thread.sleep(forTimeInterval: wait)
            let log = Adb.shell("logcat -d | grep 'GET \(key)' | tail -1", address: address) ?? ""
            if let value = parseRegisterValue(log) {
                return value
            }
        }
        return nil
    }

    /// 经 logcat 读背光寄存器当前值
    static func readBacklight(address: String) -> Int? {
        readRegister("g_disp__disp_back_light", address: address)
    }

    /// 刷新画质管线，让寄存器改动立即生效
    static func refreshPQ(address: String) {
        _ = Adb.shell("am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7", address: address)
    }
}

// MARK: - 画面模式与 MiniLED 精密控光（Redmi G Pro 27U 2025/2026 实测映射）

enum LocalDimmingLevel: Int, CaseIterable, Codable, Equatable, Identifiable {
    case off = 0
    case low = 1
    case medium = 2
    case high = 3

    var id: Int { rawValue }

    var label: String {
        switch self {
        case .off: return "关"
        case .low: return "低"
        case .medium: return "中"
        case .high: return "高"
        }
    }

    var summaryLabel: String {
        "控光\(label)"
    }

    static func parse(_ raw: String?) -> LocalDimmingLevel? {
        guard let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines),
              let value = Int(trimmed) else { return nil }
        return LocalDimmingLevel(rawValue: value)
    }
}

enum PictureMode: String, CaseIterable, Codable, Equatable, Identifiable {
    case standard
    case game
    case movie

    var id: String { rawValue }

    var label: String {
        switch self {
        case .standard: return "标准"
        case .game: return "游戏"
        case .movie: return "电影"
        }
    }

    static let standardRawValues: Set<Int> = [14, 69, 70, 71, 72, 73, 18, 30, 31, 32, 33, 34]
    static let gameRawValues: Set<Int> = [10, 64, 65, 66, 67, 68, 16, 25, 26, 27, 28, 29, 13]
    static let movieRawValues: Set<Int> = [9, 17]
    static let hdrRawValues: Set<Int> = [
        4, 5, 6, 13, 15, 16, 17, 18, 19, 22,
        25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
        55, 59, 61, 76,
    ]
    static let validTargetRawValues: Set<Int> = [14, 18, 10, 16, 9, 17]

    static func from(rawValue: Int) -> PictureMode? {
        if standardRawValues.contains(rawValue) { return .standard }
        if gameRawValues.contains(rawValue) { return .game }
        if movieRawValues.contains(rawValue) { return .movie }
        return nil
    }

    static func isHdr(rawValue: Int) -> Bool {
        hdrRawValues.contains(rawValue)
    }

    static func isValidTargetRawValue(_ rawValue: Int) -> Bool {
        validTargetRawValues.contains(rawValue)
    }

    func targetRawValue(isHdr: Bool) -> Int {
        switch self {
        case .standard: return isHdr ? 18 : 14
        case .game: return isHdr ? 16 : 10
        case .movie: return isHdr ? 17 : 9
        }
    }

    static func parseRaw(_ text: String?) -> Int? {
        guard let trimmed = text?.trimmingCharacters(in: .whitespacesAndNewlines),
              let value = Int(trimmed),
              (0...999).contains(value) else { return nil }
        return value
    }
}

struct PictureModeState: Equatable {
    let rawValue: Int
    let mode: PictureMode?
    let isHdr: Bool

    init(rawValue: Int) {
        self.rawValue = rawValue
        self.mode = PictureMode.from(rawValue: rawValue)
        self.isHdr = PictureMode.isHdr(rawValue: rawValue)
    }
}

enum DevicePicture {
    /// 读取精密控光档位：优先 MtkDirectTool 寄存器，失败则回退 settings get global picture_local_dimming
    static func readLocalDimming(address: String, preferMtk: Bool = true) -> LocalDimmingLevel? {
        if preferMtk,
           let regValue = Mtk.readRegister("g_video__vid_local_dimming", address: address),
           let level = LocalDimmingLevel(rawValue: regValue) {
            return level
        }
        return LocalDimmingLevel.parse(
            Adb.shell("settings get global picture_local_dimming", address: address)
        )
    }

    /// 写入精密控光四步序列：MTK 寄存器 → picture_local_dimming → tv_picture_video_local_dimming → PQ 广播
    static func setLocalDimming(_ level: LocalDimmingLevel, address: String) {
        let raw = level.rawValue
        Mtk.setLocalDimming(raw, address: address)
        _ = Adb.shell("settings put global picture_local_dimming \(raw)", address: address)
        _ = Adb.shell("settings put global tv_picture_video_local_dimming \(raw)", address: address)
        Mtk.refreshPQ(address: address)
    }

    /// 读取画面模式与当前 HDR 信号池归属：优先 settings get global picture_mode，失败回退 MtkDirectTool
    static func readPictureMode(address: String, allowMtkFallback: Bool = true) -> PictureModeState? {
        if let raw = PictureMode.parseRaw(Adb.shell("settings get global picture_mode", address: address)) {
            return PictureModeState(rawValue: raw)
        }
        if allowMtkFallback,
           let regValue = Mtk.readRegister("g_video__picture_mode", address: address),
           (0...999).contains(regValue) {
            return PictureModeState(rawValue: regValue)
        }
        return nil
    }

    /// 按当前 SDR/HDR 状态写入目标画面模式，返回实际写入的 raw 值
    @discardableResult
    static func setPictureMode(_ mode: PictureMode, isHdr: Bool, address: String) -> Int {
        let target = mode.targetRawValue(isHdr: isHdr)
        _ = Adb.shell("settings put global picture_mode \(target)", address: address)
        return target
    }

    /// 生成折叠卡片右侧摘要文案（如 "标准 · 控光中" 或 "HDR 游戏 · 控光高"）
    static func summaryText(mode: PictureMode?, isHdr: Bool, localDimming: LocalDimmingLevel?) -> String {
        var parts: [String] = []
        if let mode {
            parts.append(isHdr ? "HDR \(mode.label)" : mode.label)
        } else if isHdr {
            parts.append("HDR")
        }
        if let localDimming {
            parts.append(localDimming.summaryLabel)
        }
        return parts.joined(separator: " · ")
    }
}

// MARK: - 音量直写通道（与小爱同学同一条 AudioManager 路径，瞬时一步到位）

enum VolDirect {
    static let jarPath = Mtk.cacheDir + "/VolDirectTool.jar"

    /// 部署自研直写工具：同样走 push + TvService cp
    static func deployJar(address: String) -> Bool {
        guard let local = Bundle.main.url(forResource: "VolDirectTool", withExtension: "jar")?.path,
              Adb.push(local, "/sdcard/VolDirectTool.jar", address: address) else { return false }
        Adb.tvServiceRun(["cp", "/sdcard/VolDirectTool.jar", jarPath], address: address)
        return true
    }

    /// 直写音量（STREAM_MUSIC）；默认静默不弹出显示器 OSD，showOsd 为 true 时同步弹出；返回 nil 表示 adb 层失败
    @discardableResult
    static func set(_ value: Int, showOsd: Bool = false, address: String) -> String? {
        Adb.tvServiceRun([
            "CLASSPATH=\(jarPath)", "/system/bin/app_process", Mtk.cacheDir,
            "VolDirectTool", "set", "3", "\(value)", showOsd ? "1" : "0",
        ], address: address)
    }

    /// 切换静音（STREAM_MUSIC）；优先走 VolDirectTool mute（支持静默无 OSD），失败再回退 KEYCODE_VOLUME_MUTE
    @discardableResult
    static func toggleMute(showOsd: Bool = false, address: String) -> Bool {
        if let output = Adb.tvServiceRun([
            "CLASSPATH=\(jarPath)", "/system/bin/app_process", Mtk.cacheDir,
            "VolDirectTool", "mute", showOsd ? "1" : "0",
        ], address: address), output.contains("Parcel") {
            return true
        }
        return Adb.exec(["shell", "input keyevent KEYCODE_VOLUME_MUTE"], address: address)?.code == 0
    }
}

// MARK: - 设备音量解析与回退步进

enum DeviceVolume {
    /// 解析 "[V] volume is 18 in range [0..100]"
    static func parse(_ output: String) -> (value: Int, max: Int)? {
        let regex = try? NSRegularExpression(pattern: "volume is (\\d+) in range \\[0\\.\\.(\\d+)\\]")
        guard
            let match = regex?.firstMatch(in: output, range: NSRange(output.startIndex..., in: output)),
            let valueRange = Range(match.range(at: 1), in: output),
            let maxRange = Range(match.range(at: 2), in: output)
        else { return nil }
        return (Int(output[valueRange]) ?? 0, Int(output[maxRange]) ?? 100)
    }

    static func query(address: String) -> (value: Int, max: Int)? {
        guard let output = Adb.shell("cmd media_session volume --stream 3 --get", address: address) else { return nil }
        return parse(output)
    }

    /// 回退通道：一次 adb shell 连发 |step| 个音量 keyevent（24=VOLUME_UP, 25=VOLUME_DOWN）
    static func stepByKeyEvent(_ step: Int, address: String) {
        guard step != 0 else { return }
        let keycode = step > 0 ? "24" : "25"
        let repeats = Array(repeating: keycode, count: min(abs(step), 200)).joined(separator: " ")
        _ = Adb.exec(["shell", "input keyevent \(repeats)"], address: address, timeout: 15)
    }
}
