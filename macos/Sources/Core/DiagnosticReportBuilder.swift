import Foundation

// MARK: - 脱敏兼容性诊断报告构建器（严禁泄露 IP / 主机名 / 用户名 / 序列号 / 路径 / 个人蓝牙设备名）

/// 显示器控制层级（Tier 0 ~ Tier 4）
enum DiagnosticControlTier: String, Codable, CaseIterable, Equatable, Sendable {
    case tier0 = "Tier 0"
    case tier1 = "Tier 1"
    case tier2 = "Tier 2"
    case tier3 = "Tier 3"
    case tier4 = "Tier 4"

    var displayDescription: String {
        switch self {
        case .tier0: return "Tier 0 (Built-in / Native OS)"
        case .tier1: return "Tier 1 (Smart Monitor BLE/ADB)"
        case .tier2: return "Tier 2 (DDC/CI Hardware)"
        case .tier3: return "Tier 3 (Software Dimming)"
        case .tier4: return "Tier 4 (Unmanaged / Fallback)"
        }
    }

    static func from(backendKind: DisplayControlBackendKind?, isBuiltin: Bool) -> DiagnosticControlTier {
        if isBuiltin {
            return .tier0
        }
        guard let backendKind else {
            return .tier4
        }
        switch backendKind {
        case .smart: return .tier1
        case .ddc: return .tier2
        case .softwareGamma: return .tier3
        }
    }
}

/// 显示器 HDR / EDR 状态
enum DiagnosticHdrState: String, Codable, CaseIterable, Equatable, Sendable {
    case sdr = "SDR"
    case hdrActive = "HDR Active"
    case edrActive = "EDR Active"
    case unsupported = "Unsupported"
    case unknown = "Unknown"
}

/// 脱敏默认音频输出分类（仅输出传输/形态分类，绝不输出含个人姓名的原始设备名）
enum DiagnosticAudioOutputCategory: String, Codable, CaseIterable, Equatable, Sendable {
    case hdmiDp = "HDMI/DP"
    case bluetooth = "Bluetooth"
    case builtIn = "BuiltIn"
    case usb = "USB"
    case lineOut = "LineOut"
    case virtual = "Virtual"
    case unknown = "Unknown"

    /// 将操作系统音频传输类型或原始设备名归类为脱敏分类，彻底丢弃原始设备名
    static func classify(transportHint: String?, rawDeviceName: String? = nil) -> DiagnosticAudioOutputCategory {
        let combined = [transportHint ?? "", rawDeviceName ?? ""]
            .joined(separator: " ")
            .lowercased()

        if combined.contains("bluetooth")
            || combined.contains("airpods")
            || combined.range(of: #"\bble\b"#, options: .regularExpression) != nil
            || combined.contains("headset")
            || combined.contains("earbuds")
            || combined.contains("beats")
            || combined.contains("bt audio")
            || combined.contains("a2dp")
            || combined.contains("hfp") {
            return .bluetooth
        }
        if combined.contains("hdmi")
            || combined.contains("displayport")
            || combined.contains("dp audio")
            || combined.contains("thunderbolt")
            || combined.contains("monitor audio") {
            return .hdmiDp
        }
        if combined.contains("built-in")
            || combined.contains("builtin")
            || combined.contains("internal")
            || combined.contains("macbook")
            || combined.contains("imac")
            || combined.contains("speakers") && !combined.contains("usb") {
            return .builtIn
        }
        if combined.contains("usb") || combined.contains("dac") {
            return .usb
        }
        if combined.contains("line out")
            || combined.contains("3.5mm")
            || combined.contains("headphone")
            || combined.contains("aux") {
            return .lineOut
        }
        if combined.contains("virtual")
            || combined.contains("aggregate")
            || combined.contains("blackhole")
            || combined.contains("loopback") {
            return .virtual
        }
        return .unknown
    }
}

/// 隐私脱敏上下文（包含需主动剥离的本机主机名、用户名、显示器序列号与原始音频设备名）
struct DiagnosticSanitizationContext: Equatable, Sendable {
    var hostName: String?
    var userName: String?
    var fullUserName: String?
    var knownSerialNumbers: [String]
    var rawAudioDeviceNames: [String]

    init(
        hostName: String? = nil,
        userName: String? = nil,
        fullUserName: String? = nil,
        knownSerialNumbers: [String] = [],
        rawAudioDeviceNames: [String] = []
    ) {
        self.hostName = hostName
        self.userName = userName
        self.fullUserName = fullUserName
        self.knownSerialNumbers = knownSerialNumbers
        self.rawAudioDeviceNames = rawAudioDeviceNames
    }

    /// 采集当前运行环境的主机名与用户名用于主动脱敏（只用于剥离，永不写入报告）
    static var currentProcess: DiagnosticSanitizationContext {
        DiagnosticSanitizationContext(
            hostName: ProcessInfo.processInfo.hostName,
            userName: NSUserName(),
            fullUserName: NSFullUserName()
        )
    }
}

/// 单块显示器的脱敏兼容报告输入（严禁携带或渲染 EDID 序列号）
struct DiagnosticDisplayReportEntry: Codable, Equatable, Sendable {
    /// 3 字符 EDID 厂商代码（如 `DEL` / `GSM` / `XMI`）
    var edidVendorCode: String
    /// 显示器型号名（输出前会再次经过脱敏消毒）
    var modelName: String
    var resolutionWidth: Int
    var resolutionHeight: Int
    var physicalWidthMm: Double
    var physicalHeightMm: Double
    var controlTier: DiagnosticControlTier
    /// MCCS Capabilities 探测到的支持 VCP 列表（如 `[0x10, 0x12, 0x60, 0x62, 0x8D]`）
    var supportedVcpCodes: [UInt8]
    var hdrState: DiagnosticHdrState
    /// 可选：原始能力摘要补充说明（若传入会强制脱敏）
    var capabilitiesNote: String?

    init(
        edidVendorCode: String,
        modelName: String,
        resolutionWidth: Int,
        resolutionHeight: Int,
        physicalWidthMm: Double,
        physicalHeightMm: Double,
        controlTier: DiagnosticControlTier,
        supportedVcpCodes: [UInt8] = [],
        hdrState: DiagnosticHdrState = .unknown,
        capabilitiesNote: String? = nil
    ) {
        self.edidVendorCode = DiagnosticReportBuilder.normalizeEdidVendorCode(edidVendorCode)
        self.modelName = modelName
        self.resolutionWidth = max(0, resolutionWidth)
        self.resolutionHeight = max(0, resolutionHeight)
        self.physicalWidthMm = (physicalWidthMm.isFinite && physicalWidthMm > 0) ? physicalWidthMm : 0.0
        self.physicalHeightMm = (physicalHeightMm.isFinite && physicalHeightMm > 0) ? physicalHeightMm : 0.0
        self.controlTier = controlTier
        self.supportedVcpCodes = Array(Set(supportedVcpCodes)).sorted()
        self.hdrState = hdrState
        self.capabilitiesNote = capabilitiesNote
    }

    var formattedVcpList: String {
        guard !supportedVcpCodes.isEmpty else { return "None" }
        return supportedVcpCodes
            .sorted()
            .map { String(format: "0x%02X", $0) }
            .joined(separator: ", ")
    }
}

/// 脱敏诊断报告输入模型
struct DiagnosticReportInput: Codable, Equatable, Sendable {
    var appVersion: String
    var osPlatform: String
    var osVersion: String
    var displays: [DiagnosticDisplayReportEntry]
    var defaultAudioOutputCategory: DiagnosticAudioOutputCategory
    var audioRoutingPolicy: String
    var localSeamWarpEnabled: Bool
    var localSeamWarpRecommended: Bool?

    init(
        appVersion: String,
        osPlatform: String = "macOS",
        osVersion: String,
        displays: [DiagnosticDisplayReportEntry],
        defaultAudioOutputCategory: DiagnosticAudioOutputCategory,
        audioRoutingPolicy: String,
        localSeamWarpEnabled: Bool,
        localSeamWarpRecommended: Bool? = nil
    ) {
        self.appVersion = appVersion
        self.osPlatform = osPlatform
        self.osVersion = osVersion
        self.displays = displays
        self.defaultAudioOutputCategory = defaultAudioOutputCategory
        self.audioRoutingPolicy = audioRoutingPolicy
        self.localSeamWarpEnabled = localSeamWarpEnabled
        self.localSeamWarpRecommended = localSeamWarpRecommended
    }
}

/// 已完成全字段隐私脱敏的诊断报告产物（结构化 + Markdown）
struct SanitizedDiagnosticReport: Equatable, Sendable {
    let appVersion: String
    let osSummary: String
    let displays: [DiagnosticDisplayReportEntry]
    let defaultAudioOutputCategory: DiagnosticAudioOutputCategory
    let audioRoutingPolicy: String
    let localSeamWarpEnabled: Bool
    let localSeamWarpRecommended: Bool?
    let markdown: String
}

/// 双端统一的脱敏兼容报告构建器
enum DiagnosticReportBuilder {
    static let redactedIpToken = "[REDACTED_IP]"
    static let redactedHostToken = "[REDACTED_HOST]"
    static let redactedUserToken = "[REDACTED_USER]"
    static let redactedSerialToken = "[REDACTED_SERIAL]"
    static let redactedPathToken = "[REDACTED_PATH]"
    static let redactedDeviceToken = "[REDACTED_DEVICE]"

    // MARK: - EDID 厂商码归一化

    /// 归一化 3 字符 EDID PNP 厂商码（支持直接传 `"DEL"`、`"XMI27B3"`，无效返回 `"UNK"`）
    static func normalizeEdidVendorCode(_ raw: String) -> String {
        let letters = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .uppercased()
            .prefix(3)
        guard letters.count == 3, letters.allSatisfy({ $0 >= "A" && $0 <= "Z" }) else {
            return "UNK"
        }
        return String(letters)
    }

    static func edidVendorCode(fromVendorId vendorId: UInt32) -> String {
        if let code = DdcEdidVendor.decodePnpCode(vendorId: vendorId) {
            return normalizeEdidVendorCode(code)
        }
        return "UNK"
    }

    // MARK: - 文本隐私消毒（IPv4/IPv6 / 主机名 / 用户名 / 序列号 / 路径 / 个人蓝牙设备名）

    /// 对任意自由文本执行严格隐私脱敏，剥离或掩码 IP、主机名、用户名、序列号、本地路径与个人蓝牙设备名
    static func sanitize(
        _ text: String,
        context: DiagnosticSanitizationContext = .currentProcess
    ) -> String {
        guard !text.isEmpty else { return "" }
        var output = text

        // 1. 先剥离本地文件路径（Unix / macOS / Windows 盘符 / UNC 路径；必须在用户名替换前执行，避免 [REDACTED_USER] 截断路径匹配；严禁误伤 HDMI/DP、DDC/CI 等斜杠缩写）
        output = replaceRegex(
            in: output,
            pattern: #"(?:(?<=^)|(?<=[\s(\["'=,;:]))(?:[A-Za-z]:[\\/][^\s"'`<>|)\],;]+|\\\\[A-Za-z0-9._-]+\\[^\s"'`<>|)\],;]+|~\/[^\s"'`<>|)\],;]+|\/(?:Users|home|private|var|Volumes|Library|Applications|tmp|opt|etc|mnt|root)\/[^\s"'`<>|)\],;]*)"#,
            replacement: redactedPathToken
        )

        // 2. 剥离上下文显式声明的敏感实体（原始音频设备名、已知序列号、主机名、用户名）
        for rawAudio in context.rawAudioDeviceNames {
            output = replaceCaseInsensitiveLiteral(in: output, target: rawAudio, replacement: redactedDeviceToken, minLength: 2)
        }
        for serial in context.knownSerialNumbers {
            output = replaceCaseInsensitiveLiteral(in: output, target: serial, replacement: redactedSerialToken, minLength: 3)
        }
        if let host = context.hostName?.trimmingCharacters(in: .whitespacesAndNewlines), !host.isEmpty {
            output = replaceCaseInsensitiveLiteral(in: output, target: host, replacement: redactedHostToken, minLength: 2)
            if host.lowercased().hasSuffix(".local") {
                let shortHost = String(host.dropLast(6))
                output = replaceCaseInsensitiveLiteral(in: output, target: shortHost, replacement: redactedHostToken, minLength: 2)
            }
        }
        if let fullUser = context.fullUserName?.trimmingCharacters(in: .whitespacesAndNewlines), !fullUser.isEmpty {
            output = replaceCaseInsensitiveLiteral(in: output, target: fullUser, replacement: redactedUserToken, minLength: 2)
        }
        if let user = context.userName?.trimmingCharacters(in: .whitespacesAndNewlines), !user.isEmpty {
            output = replaceCaseInsensitiveLiteral(in: output, target: user, replacement: redactedUserToken, minLength: 2)
        }

        // 3. 剥离 IPv4-mapped IPv6（如 ::ffff:192.168.1.5）与标准 IPv6（含带方括号端口与 %iface scope）
        output = replaceRegex(
            in: output,
            pattern: #"\[(?:[0-9A-Fa-f]{0,4}:){2,7}(?:[0-9A-Fa-f]{0,4}|\d{1,3}(?:\.\d{1,3}){3})(?:%[A-Za-z0-9_.-]+)?\](?::\d{1,5})?"#,
            replacement: redactedIpToken
        )
        output = replaceRegex(
            in: output,
            pattern: #"(?<![0-9A-Za-z:])(?:[0-9A-Fa-f]{0,4}:){2,6}\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}(?:%[A-Za-z0-9_.-]+)?(?![0-9A-Za-z]|\.\d)"#,
            replacement: redactedIpToken
        )
        output = replaceRegex(
            in: output,
            pattern: #"(?<![0-9A-Za-z:])(?:(?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}|(?:[0-9A-Fa-f]{1,4}:){1,7}:|(?:[0-9A-Fa-f]{1,4}:){1,6}:[0-9A-Fa-f]{1,4}|(?:[0-9A-Fa-f]{1,4}:){1,5}(?::[0-9A-Fa-f]{1,4}){1,2}|(?:[0-9A-Fa-f]{1,4}:){1,4}(?::[0-9A-Fa-f]{1,4}){1,3}|(?:[0-9A-Fa-f]{1,4}:){1,3}(?::[0-9A-Fa-f]{1,4}){1,4}|(?:[0-9A-Fa-f]{1,4}:){1,2}(?::[0-9A-Fa-f]{1,4}){1,5}|[0-9A-Fa-f]{1,4}:(?::[0-9A-Fa-f]{1,4}){1,6}|:(?::[0-9A-Fa-f]{1,4}){1,7}|::)(?:%[A-Za-z0-9_.-]+)?(?![0-9A-Za-z:])"#,
            replacement: redactedIpToken
        )

        // 4. 剥离 IPv4（严格校验每段 0..255，避免误伤 Windows 版本号如 10.0.26100.1742）
        output = redactIpv4Addresses(in: output)

        // 5. 剥离序列号模式（显式 serial / Serial Number / S/N 字段与 EDID key 第三段 VVVV:PPPP:SSSSSSSS）
        output = replaceRegex(
            in: output,
            pattern: #"\b([0-9A-Fa-f]{4}:[0-9A-Fa-f]{4}):[0-9A-Fa-f]{6,12}\b"#,
            replacement: "$1:\(redactedSerialToken)"
        )
        output = replaceRegex(
            in: output,
            pattern: #"(?i)\b(?:edidSerialNumber|serialNumber|serial[\s_-]+number|serial[\s_-]?no\.?|serial|s/n|sn)\s*[:=#]?\s*[A-Za-z0-9][A-Za-z0-9._-]{3,31}\b"#,
            replacement: "serial=\(redactedSerialToken)"
        )

        // 6. 剥离含个人名称的蓝牙/耳机设备名（如 "Zhang's AirPods Pro"、"张三的 AirPods"、"Alex’s Headphones"）
        output = replaceRegex(
            in: output,
            pattern: #"(?i)(?:[\p{L}\p{N}_.-]{1,32}(?:\s+[\p{L}\p{N}_.-]{1,20})?\s*(?:['’]s|的)\s*(?:AirPods(?:\s+(?:Pro|Max|\d+))?|Headphones?|Earbuds?|Buds(?:\s+\w+)?|Beats(?:\s+\w+)?|Speaker(?:s)?|Headset|WH-[0-9A-Za-z]+|WF-[0-9A-Za-z]+|QC[0-9]+|FreeBuds(?:\s+\w+)?|MacBook(?:\s+\w+)?))"#,
            replacement: redactedDeviceToken
        )

        return output
    }

    // MARK: - 报告构建

    /// 构建结构化且完全脱敏的兼容性诊断报告（含可直接复制到 GitHub Issue 的 Markdown 文本）
    static func buildReport(
        from input: DiagnosticReportInput,
        context: DiagnosticSanitizationContext = .currentProcess
    ) -> SanitizedDiagnosticReport {
        let safeAppVersion = sanitizeField(input.appVersion, fallback: "Unknown", context: context)
        let safePlatform = sanitizeField(input.osPlatform, fallback: "Unknown", context: context)
        let safeOsVersion = sanitizeField(input.osVersion, fallback: "Unknown", context: context)
        let osSummary: String
        if safeOsVersion.lowercased().hasPrefix(safePlatform.lowercased()) {
            osSummary = safeOsVersion
        } else {
            osSummary = "\(safePlatform) \(safeOsVersion)"
        }

        let safeAudioPolicy = sanitizeField(input.audioRoutingPolicy, fallback: "Default", context: context)

        let sanitizedDisplays: [DiagnosticDisplayReportEntry] = input.displays.map { display in
            let safeVendor = normalizeEdidVendorCode(display.edidVendorCode)
            let safeModel = sanitizeField(display.modelName, fallback: "Unknown Display", context: context)
            let safeNote = display.capabilitiesNote.map { sanitize($0, context: context) }
            return DiagnosticDisplayReportEntry(
                edidVendorCode: safeVendor,
                modelName: safeModel,
                resolutionWidth: display.resolutionWidth,
                resolutionHeight: display.resolutionHeight,
                physicalWidthMm: display.physicalWidthMm,
                physicalHeightMm: display.physicalHeightMm,
                controlTier: display.controlTier,
                supportedVcpCodes: display.supportedVcpCodes,
                hdrState: display.hdrState,
                capabilitiesNote: safeNote
            )
        }

        var lines: [String] = []
        lines.append("### MiDisplay Sanitized Compatibility Report")
        lines.append("")
        lines.append("- **App Version**: `\(safeAppVersion)`")
        lines.append("- **OS**: `\(osSummary)`")
        lines.append("- **Default Audio Output Category**: `\(input.defaultAudioOutputCategory.rawValue)`")
        lines.append("- **Audio Routing Policy**: `\(safeAudioPolicy)`")
        if let recommended = input.localSeamWarpRecommended {
            lines.append("- **Local Seam Warp**: `\(input.localSeamWarpEnabled ? "Enabled" : "Disabled")` (Recommended: `\(recommended ? "Yes" : "No")`)")
        } else {
            lines.append("- **Local Seam Warp**: `\(input.localSeamWarpEnabled ? "Enabled" : "Disabled")`")
        }
        lines.append("")
        lines.append("#### Displays (\(sanitizedDisplays.count))")
        if sanitizedDisplays.isEmpty {
            lines.append("- None detected")
        } else {
            lines.append("| # | EDID Vendor | Model | Resolution | Physical Size | Control Tier | MCCS Capabilities (VCP) | HDR/EDR |")
            lines.append("|---|---|---|---|---|---|---|---|")
            for (idx, d) in sanitizedDisplays.enumerated() {
                let resStr = (d.resolutionWidth > 0 && d.resolutionHeight > 0)
                    ? "\(d.resolutionWidth)x\(d.resolutionHeight)"
                    : "Unknown"
                let sizeStr = (d.physicalWidthMm > 0 && d.physicalHeightMm > 0)
                    ? "\(Int(d.physicalWidthMm.rounded()))x\(Int(d.physicalHeightMm.rounded())) mm"
                    : "Unknown"
                let vcpSummary: String
                if let note = d.capabilitiesNote, !note.isEmpty {
                    vcpSummary = "\(d.formattedVcpList) (\(note))"
                } else {
                    vcpSummary = d.formattedVcpList
                }
                let escapedModel = escapeMarkdownTableCell(d.modelName)
                let escapedVcp = escapeMarkdownTableCell(vcpSummary)
                lines.append("| \(idx + 1) | `\(d.edidVendorCode)` | \(escapedModel) | \(resStr) | \(sizeStr) | \(d.controlTier.displayDescription) | `\(escapedVcp)` | \(d.hdrState.rawValue) |")
            }
        }

        // 终局二次全量消毒兜底（纵深防御）
        let markdown = sanitize(lines.joined(separator: "\n"), context: context)

        return SanitizedDiagnosticReport(
            appVersion: safeAppVersion,
            osSummary: osSummary,
            displays: sanitizedDisplays,
            defaultAudioOutputCategory: input.defaultAudioOutputCategory,
            audioRoutingPolicy: safeAudioPolicy,
            localSeamWarpEnabled: input.localSeamWarpEnabled,
            localSeamWarpRecommended: input.localSeamWarpRecommended,
            markdown: markdown
        )
    }

    // MARK: - 内部正则与字符处理辅助

    private static func sanitizeField(
        _ raw: String,
        fallback: String,
        context: DiagnosticSanitizationContext
    ) -> String {
        let cleaned = sanitize(raw, context: context)
            .replacingOccurrences(of: "\r", with: " ")
            .replacingOccurrences(of: "\n", with: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return cleaned.isEmpty ? fallback : cleaned
    }

    private static func escapeMarkdownTableCell(_ text: String) -> String {
        text.replacingOccurrences(of: "|", with: "/")
    }

    private static func replaceCaseInsensitiveLiteral(
        in text: String,
        target: String,
        replacement: String,
        minLength: Int
    ) -> String {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.count >= minLength else { return text }
        let escaped = NSRegularExpression.escapedPattern(for: trimmed)
        return replaceRegex(in: text, pattern: "(?i)\(escaped)", replacement: replacement)
    }

    private static func replaceRegex(in text: String, pattern: String, replacement: String) -> String {
        guard let regex = try? NSRegularExpression(pattern: pattern, options: []) else {
            return text
        }
        let range = NSRange(text.startIndex..., in: text)
        return regex.stringByReplacingMatches(in: text, options: [], range: range, withTemplate: replacement)
    }

    private static func redactIpv4Addresses(in text: String) -> String {
        guard let regex = try? NSRegularExpression(
            pattern: #"(?<![0-9A-Za-z.])(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?::\d{1,5})?(?![0-9A-Za-z]|\.\d)"#,
            options: []
        ) else {
            return text
        }
        let nsText = text as NSString
        let matches = regex.matches(in: text, options: [], range: NSRange(location: 0, length: nsText.length))
        guard !matches.isEmpty else { return text }

        let mutable = NSMutableString(string: text)
        for match in matches.reversed() {
            var allValidOctets = true
            for idx in 1...4 {
                let octetStr = nsText.substring(with: match.range(at: idx))
                guard let val = Int(octetStr), (0...255).contains(val) else {
                    allValidOctets = false
                    break
                }
            }
            if allValidOctets {
                mutable.replaceCharacters(in: match.range, with: redactedIpToken)
            }
        }
        return mutable as String
    }
}
