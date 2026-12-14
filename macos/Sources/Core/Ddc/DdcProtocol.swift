import Foundation

// MARK: - MCCS VCP 常量与 DDC/CI 1.1 协议编解码（纯逻辑，零硬件依赖，100% 可单测）

enum DdcVcpCode {
    /// 亮度 / 背光（Luminance，MCCS 0x10）
    static let luminance: UInt8 = 0x10
    /// 信号输入源选择（Input Source Select，MCCS 0x60）
    static let inputSource: UInt8 = 0x60
    /// 扬声器音量（Audio Speaker Volume，MCCS 0x62）
    static let audioVolume: UInt8 = 0x62
    /// 音频静音控制（Audio Mute，MCCS 0x8D：1=静音，2=取消静音）
    static let audioMute: UInt8 = 0x8D
}

enum DdcMuteCommandValue {
    static let mute: UInt16 = 0x0001
    static let unmute: UInt16 = 0x0002
}

enum DdcProtocolConstants {
    /// DDC/CI 7-bit I2C 从设备地址（写 0x6E / 读 0x6F）
    static let slaveAddress7Bit: UInt32 = 0x37
    /// I2C 写方向地址字节（0x37 << 1）
    static let hostWriteAddress: UInt8 = 0x6E
    /// 主机源地址 / IOAVService 子地址（0x51）
    static let hostSourceAddress: UInt8 = 0x51
    /// 应答校验和虚拟目标种子（VESA DDC/CI 1.1：0x50）
    static let replyChecksumSeed: UInt8 = 0x50

    static let opcodeGetVcp: UInt8 = 0x01
    static let opcodeGetVcpReply: UInt8 = 0x02
    static let opcodeSetVcp: UInt8 = 0x03
    static let opcodeCapabilitiesReply: UInt8 = 0xE3
    static let opcodeCapabilitiesRequest: UInt8 = 0xF3

    static let getVcpReplyByteCount: Int = 11
    static let capabilitiesReplyReadLength: Int = 40
}

struct DdcVcpReading: Equatable, Sendable {
    let vcpCode: UInt8
    let vcpType: UInt8
    let currentValue: UInt16
    let maxValue: UInt16

    var normalizedPercent: Int {
        DdcValueMapper.normalize(raw: Int(currentValue), maxValue: Int(maxValue))
    }
}

struct DdcCapabilitiesChunk: Equatable, Sendable {
    let offset: UInt16
    let bytes: [UInt8]

    var isEndOfStream: Bool { bytes.isEmpty }
}

enum DdcReplyParseError: Error, Equatable {
    case tooShort
    case invalidHeader
    case invalidLength
    case checksumMismatch(expected: UInt8, actual: UInt8)
    case unexpectedOpcode(UInt8)
    case unsupportedVcp(UInt8)
    case vcpCodeMismatch(expected: UInt8, actual: UInt8)
}

enum DdcPacket {
    /// 计算 Host -> Display 请求校验和：0x6E ^ 0x51 ^ payload[0] ^ ... ^ payload[n-1]
    /// 其中 `payload` 从 `length | 0x80` 开始（不含 0x6E 与 0x51，也不含末尾 checksum 字节）。
    static func requestChecksum(forPayload payloadWithoutChecksum: [UInt8]) -> UInt8 {
        var xor: UInt8 = DdcProtocolConstants.hostWriteAddress ^ DdcProtocolConstants.hostSourceAddress
        for byte in payloadWithoutChecksum {
            xor ^= byte
        }
        return xor
    }

    /// 计算 Display -> Host 应答校验和：0x50 ^ frame[0] ^ frame[1] ^ ... ^ frame[n-1]
    /// 其中 `frame` 从 0x6E 源地址开始、不含末尾 checksum 字节。
    static func replyChecksum(forFrameWithoutChecksum frame: ArraySlice<UInt8>) -> UInt8 {
        var xor: UInt8 = DdcProtocolConstants.replyChecksumSeed
        for byte in frame {
            xor ^= byte
        }
        return xor
    }

    static func replyChecksum(forFrameWithoutChecksum frame: [UInt8]) -> UInt8 {
        replyChecksum(forFrameWithoutChecksum: frame[...])
    }

    /// 校验完整应答帧（含末尾 checksum 字节）
    static func verifyReplyChecksum(_ frame: [UInt8]) -> Bool {
        guard frame.count >= 4 else { return false }
        let expected = replyChecksum(forFrameWithoutChecksum: frame[..<(frame.count - 1)])
        return expected == frame[frame.count - 1]
    }

    /// 构造 IOAVServiceWriteI2C 载荷（dataAddress = 0x51）：`[0x80|len, body..., checksum]`
    static func buildRequestPayload(body: [UInt8]) -> [UInt8] {
        var payload: [UInt8] = [0x80 | UInt8(body.count & 0x7F)]
        payload.append(contentsOf: body)
        payload.append(requestChecksum(forPayload: payload))
        return payload
    }

    /// 构造带 0x51 子地址前缀的完整 I2C 发送缓冲区（用于 Intel `IOI2CSendRequest` 等原始发送路径）
    static func buildFullI2CWriteBuffer(body: [UInt8]) -> [UInt8] {
        [DdcProtocolConstants.hostSourceAddress] + buildRequestPayload(body: body)
    }

    /// 构造 GetVCP (0x01) 请求载荷：`[0x82, 0x01, vcpCode, checksum]`
    static func buildGetVcp(code: UInt8) -> [UInt8] {
        buildRequestPayload(body: [DdcProtocolConstants.opcodeGetVcp, code])
    }

    /// 构造 SetVCP (0x03) 请求载荷：`[0x84, 0x03, vcpCode, highByte, lowByte, checksum]`
    static func buildSetVcp(code: UInt8, value: UInt16) -> [UInt8] {
        let high = UInt8((value >> 8) & 0xFF)
        let low = UInt8(value & 0xFF)
        return buildRequestPayload(body: [DdcProtocolConstants.opcodeSetVcp, code, high, low])
    }

    /// 构造 CapabilitiesRequest (0xF3) 请求载荷：`[0x83, 0xF3, offsetHigh, offsetLow, checksum]`
    static func buildCapabilitiesRequest(offset: UInt16) -> [UInt8] {
        let high = UInt8((offset >> 8) & 0xFF)
        let low = UInt8(offset & 0xFF)
        return buildRequestPayload(body: [DdcProtocolConstants.opcodeCapabilitiesRequest, high, low])
    }

    /// 解析 GetVCP Reply (0x02)：`[0x6E, 0x88, 0x02, result, vcp, type, maxH, maxL, curH, curL, checksum]`
    static func parseGetVcpReply(
        _ rawBytes: [UInt8],
        expectedVcpCode: UInt8? = nil
    ) -> Result<DdcVcpReading, DdcReplyParseError> {
        guard rawBytes.count >= DdcProtocolConstants.getVcpReplyByteCount else {
            return .failure(.tooShort)
        }
        guard rawBytes[0] == DdcProtocolConstants.hostWriteAddress else {
            return .failure(.invalidHeader)
        }
        guard (rawBytes[1] & 0x80) != 0 else {
            return .failure(.invalidLength)
        }
        let bodyLength = Int(rawBytes[1] & 0x7F)
        guard bodyLength == 8 else {
            return .failure(.invalidLength)
        }
        let totalLength = bodyLength + 3 // 0x6E + len + body(8) + checksum = 11
        guard rawBytes.count >= totalLength else {
            return .failure(.tooShort)
        }

        let expectedChecksum = replyChecksum(forFrameWithoutChecksum: rawBytes[..<(totalLength - 1)])
        let actualChecksum = rawBytes[totalLength - 1]
        guard expectedChecksum == actualChecksum else {
            return .failure(.checksumMismatch(expected: expectedChecksum, actual: actualChecksum))
        }

        let opcode = rawBytes[2]
        guard opcode == DdcProtocolConstants.opcodeGetVcpReply else {
            return .failure(.unexpectedOpcode(opcode))
        }

        let resultCode = rawBytes[3]
        let vcpCode = rawBytes[4]
        if resultCode != 0x00 {
            return .failure(.unsupportedVcp(vcpCode))
        }
        if let expectedVcpCode, vcpCode != expectedVcpCode {
            return .failure(.vcpCodeMismatch(expected: expectedVcpCode, actual: vcpCode))
        }

        let vcpType = rawBytes[5]
        let maxValue = (UInt16(rawBytes[6]) << 8) | UInt16(rawBytes[7])
        let currentValue = (UInt16(rawBytes[8]) << 8) | UInt16(rawBytes[9])
        return .success(DdcVcpReading(
            vcpCode: vcpCode,
            vcpType: vcpType,
            currentValue: currentValue,
            maxValue: maxValue
        ))
    }

    /// 解析 Capabilities Reply (0xE3)：`[0x6E, 0x80|len, 0xE3, offH, offL, data..., checksum]`
    static func parseCapabilitiesReply(_ rawBytes: [UInt8]) -> Result<DdcCapabilitiesChunk, DdcReplyParseError> {
        guard rawBytes.count >= 6 else {
            return .failure(.tooShort)
        }
        guard rawBytes[0] == DdcProtocolConstants.hostWriteAddress else {
            return .failure(.invalidHeader)
        }
        guard (rawBytes[1] & 0x80) != 0 else {
            return .failure(.invalidLength)
        }
        let bodyLength = Int(rawBytes[1] & 0x7F)
        guard bodyLength >= 3 else {
            return .failure(.invalidLength)
        }
        let totalLength = bodyLength + 3
        guard rawBytes.count >= totalLength else {
            return .failure(.tooShort)
        }

        let expectedChecksum = replyChecksum(forFrameWithoutChecksum: rawBytes[..<(totalLength - 1)])
        let actualChecksum = rawBytes[totalLength - 1]
        guard expectedChecksum == actualChecksum else {
            return .failure(.checksumMismatch(expected: expectedChecksum, actual: actualChecksum))
        }

        let opcode = rawBytes[2]
        guard opcode == DdcProtocolConstants.opcodeCapabilitiesReply else {
            return .failure(.unexpectedOpcode(opcode))
        }

        let offset = (UInt16(rawBytes[3]) << 8) | UInt16(rawBytes[4])
        let dataEnd = 2 + bodyLength
        let chunkBytes = dataEnd > 5 ? Array(rawBytes[5..<dataEnd]) : []
        return .success(DdcCapabilitiesChunk(offset: offset, bytes: chunkBytes))
    }
}

// MARK: - 数值归一化（0..100 <-> 0..maxValue，兼容 255 / 60 / 100 等非标准上限）

enum DdcValueMapper {
    /// 将显示器上报的原始 VCP 值（`0...maxValue`）等比映射为 UI 百分比（`0...100`）
    static func normalize(raw: Int, maxValue: Int) -> Int {
        guard maxValue > 0 else {
            return min(max(raw, 0), 100)
        }
        let clampedRaw = min(max(raw, 0), maxValue)
        if maxValue == 100 {
            return clampedRaw
        }
        let scaled = (Double(clampedRaw) * 100.0 / Double(maxValue)).rounded()
        return min(max(Int(scaled), 0), 100)
    }

    /// 将 UI 百分比（`0...100`）等比映射为显示器硬件 VCP 原始值（`0...maxValue`）
    static func denormalize(percent: Int, maxValue: Int) -> UInt16 {
        let clampedPercent = min(max(percent, 0), 100)
        let effectiveMax = maxValue > 0 ? min(maxValue, Int(UInt16.max)) : 100
        if effectiveMax == 100 {
            return UInt16(clampedPercent)
        }
        let scaled = (Double(clampedPercent) * Double(effectiveMax) / 100.0).rounded()
        return UInt16(min(max(Int(scaled), 0), effectiveMax))
    }
}

// MARK: - 音频静音回退策略（支持 VCP 0x8D 原生静音及不支持时的音量归零软件模拟）

struct DdcAudioMuteState: Equatable, Sendable {
    var supportsMuteVcp: Bool
    var isMuted: Bool
    var lastVolumePercent: Int
    var preMuteVolumePercent: Int

    init(
        supportsMuteVcp: Bool = false,
        isMuted: Bool = false,
        lastVolumePercent: Int = 50,
        preMuteVolumePercent: Int = 50
    ) {
        self.supportsMuteVcp = supportsMuteVcp
        self.isMuted = isMuted
        self.lastVolumePercent = min(max(lastVolumePercent, 0), 100)
        self.preMuteVolumePercent = min(max(preMuteVolumePercent, 1), 100)
    }

    enum ToggleCommand: Equatable, Sendable {
        case writeMuteVcp(UInt16, nextMuted: Bool)
        case writeVolumePercent(Int, nextMuted: Bool)
    }

    mutating func updateObservedVolume(_ percent: Int) {
        let clamped = min(max(percent, 0), 100)
        lastVolumePercent = clamped
        if clamped > 0 {
            preMuteVolumePercent = clamped
            if !supportsMuteVcp {
                isMuted = false
            }
        }
    }

    mutating func toggleMute() -> ToggleCommand {
        let targetMuted = !isMuted
        isMuted = targetMuted
        if supportsMuteVcp {
            return .writeMuteVcp(
                targetMuted ? DdcMuteCommandValue.mute : DdcMuteCommandValue.unmute,
                nextMuted: targetMuted
            )
        }
        if targetMuted {
            if lastVolumePercent > 0 {
                preMuteVolumePercent = lastVolumePercent
            }
            lastVolumePercent = 0
            return .writeVolumePercent(0, nextMuted: true)
        } else {
            let restored = max(1, preMuteVolumePercent)
            lastVolumePercent = restored
            return .writeVolumePercent(restored, nextMuted: false)
        }
    }
}

// MARK: - Capabilities 多分片重组与 MCCS 能力串解析

struct DdcCapabilitiesAssembler: Equatable, Sendable {
    static let defaultMaxBytes = 4096

    let maxBytes: Int
    private var buffer: [UInt8] = []
    private(set) var isComplete: Bool = false

    init(maxBytes: Int = defaultMaxBytes) {
        self.maxBytes = max(64, maxBytes)
    }

    var nextOffset: UInt16 {
        UInt16(min(buffer.count, Int(UInt16.max)))
    }

    /// 追加单个 Capabilities 响应分片；返回 `true` 表示需要继续拉取下一片，`false` 表示已结束或达到上限。
    @discardableResult
    mutating func append(_ chunk: DdcCapabilitiesChunk) -> Bool {
        guard !isComplete else { return false }
        if chunk.isEndOfStream {
            isComplete = true
            return false
        }
        let start = Int(chunk.offset)
        if start > maxBytes {
            isComplete = true
            return false
        }
        let end = min(start + chunk.bytes.count, maxBytes)
        if end > buffer.count {
            buffer.append(contentsOf: repeatElement(0, count: end - buffer.count))
        }
        for i in 0..<(end - start) {
            buffer[start + i] = chunk.bytes[i]
        }
        if end >= maxBytes {
            isComplete = true
            return false
        }
        return true
    }

    var assembledString: String {
        // 截断末尾可能的 NUL 填充字节
        var trimmed = buffer
        while trimmed.last == 0 {
            trimmed.removeLast()
        }
        return String(bytes: trimmed, encoding: .ascii)
            ?? String(decoding: trimmed, as: UTF8.self)
    }
}

struct DdcParsedCapabilities: Equatable, Sendable {
    let rawString: String
    let modelName: String?
    let supportedVcpCodes: Set<UInt8>
    let inputSourceCodes: [UInt16]
}

enum DdcCapabilitiesParser {
    /// 解析 MCCS Capabilities 文本，例如：
    /// `(prot(monitor)type(lcd)model(U2723QE)vcp(02 04 10 12 60(0F 10 11 12 1B) 62 8D))`
    static func parse(_ capabilities: String) -> DdcParsedCapabilities {
        let model = extractFirstSection(named: "model", in: capabilities)?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let normalizedModel = (model?.isEmpty == true) ? nil : model

        guard let vcpBody = extractFirstSection(named: "vcp", in: capabilities) else {
            return DdcParsedCapabilities(
                rawString: capabilities,
                modelName: normalizedModel,
                supportedVcpCodes: [],
                inputSourceCodes: []
            )
        }

        var supported = Set<UInt8>()
        var inputCodes: [UInt16] = []
        var seenInputs = Set<UInt16>()

        let chars = Array(vcpBody)
        var i = 0
        var lastCode: UInt8?

        while i < chars.count {
            let ch = chars[i]
            if ch.isWhitespace {
                i += 1
                continue
            }
            if ch == "(" {
                // 嵌套参数值列表，如 60(0F 11 12 1B)
                let start = i + 1
                var depth = 1
                var j = start
                while j < chars.count && depth > 0 {
                    if chars[j] == "(" { depth += 1 }
                    else if chars[j] == ")" { depth -= 1 }
                    j += 1
                }
                let innerEnd = depth == 0 ? j - 1 : j
                if lastCode == DdcVcpCode.inputSource && innerEnd > start {
                    let inner = String(chars[start..<innerEnd])
                    for token in inner.split(whereSeparator: { $0.isWhitespace || $0 == "," }) {
                        if let parsed = UInt16(token, radix: 16), seenInputs.insert(parsed).inserted {
                            inputCodes.append(parsed)
                        }
                    }
                }
                i = j
                continue
            }
            if ch == ")" {
                i += 1
                continue
            }

            // 读取顶层十六进制 VCP 代码 token
            let start = i
            while i < chars.count && !chars[i].isWhitespace && chars[i] != "(" && chars[i] != ")" {
                i += 1
            }
            let token = String(chars[start..<i])
            if let code = UInt8(token, radix: 16) {
                supported.insert(code)
                lastCode = code
            } else {
                lastCode = nil
            }
        }

        return DdcParsedCapabilities(
            rawString: capabilities,
            modelName: normalizedModel,
            supportedVcpCodes: supported,
            inputSourceCodes: inputCodes
        )
    }

    /// 括号深度感知提取 `name(...)` 内部正文（大小写不敏感）
    static func extractFirstSection(named name: String, in text: String) -> String? {
        let lowerName = name.lowercased()
        let chars = Array(text)
        let target = Array(lowerName)
        guard !target.isEmpty, chars.count > target.count + 1 else { return nil }

        var i = 0
        while i + target.count < chars.count {
            let isBoundary: Bool
            if i == 0 {
                isBoundary = true
            } else {
                let prev = chars[i - 1]
                isBoundary = !prev.isLetter && !prev.isNumber
            }
            if isBoundary {
                var matched = true
                for k in 0..<target.count {
                    if Character(chars[i + k].lowercased()) != target[k] {
                        matched = false
                        break
                    }
                }
                if matched && chars[i + target.count] == "(" {
                    let bodyStart = i + target.count + 1
                    var depth = 1
                    var j = bodyStart
                    while j < chars.count && depth > 0 {
                        if chars[j] == "(" { depth += 1 }
                        else if chars[j] == ")" { depth -= 1 }
                        j += 1
                    }
                    let bodyEnd = depth == 0 ? j - 1 : j
                    return String(chars[bodyStart..<bodyEnd])
                }
            }
            i += 1
        }
        return nil
    }
}

// MARK: - EDID 品牌输入源预设目录、自定义端口与本地端口自动锚定

struct DdcCustomInputPort: Codable, Equatable, Identifiable, Sendable {
    var code: UInt16
    var label: String

    var id: UInt16 { code }

    var hexCodeString: String {
        if code <= 0xFF {
            return String(format: "0x%02X", code)
        }
        return String(format: "0x%04X", code)
    }

    /// 解析用户输入的 VCP 0x60 端口码（支持 `0x1B`、`1B`、`0x0F` 或十进制 `27`）
    static func parseCode(_ raw: String) -> UInt16? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let lower = trimmed.lowercased()
        if lower.hasPrefix("0x") {
            return UInt16(lower.dropFirst(2), radix: 16)
        }
        // 包含 A-F 十六进制字母时按十六进制解析
        let hasHexLetter = lower.unicodeScalars.contains { ($0.value >= 97 && $0.value <= 102) }
        if hasHexLetter {
            return UInt16(lower, radix: 16)
        }
        return UInt16(trimmed, radix: 10)
    }
}

struct DdcInputSourceOption: Identifiable, Equatable, Sendable {
    let code: UInt16
    let label: String
    let isAnchoredLocal: Bool
    let isCustom: Bool

    var id: UInt16 { code }

    var hexCodeString: String {
        if code <= 0xFF {
            return String(format: "0x%02X", code)
        }
        return String(format: "0x%04X", code)
    }
}

enum DdcEdidVendor: String, Equatable, Sendable {
    case dell = "DEL"
    case lg = "GSM"
    case asus = "ACI"
    case asusAlt = "AUS"
    case aoc = "AOC"
    case benq = "BNQ"
    case samsung = "SAM"
    case xiaomi = "XMI"
    case viewSonic = "VSC"
    case hp = "HWP"
    case lenovo = "LEN"
    case acer = "ACR"
    case msi = "MSI"
    case gigabyte = "GBT"
    case generic = "GEN"

    /// 解码 CoreGraphics `CGDisplayVendorNumber` 16 位 PNP ID 为 3 字母厂商码（如 `0x10AC` -> `"DEL"`）
    static func decodePnpCode(vendorId: UInt32) -> String? {
        let eisa = UInt16(vendorId & 0xFFFF)
        guard eisa != 0 else { return nil }
        let c1 = (eisa >> 10) & 0x1F
        let c2 = (eisa >> 5) & 0x1F
        let c3 = eisa & 0x1F
        guard (1...26).contains(c1), (1...26).contains(c2), (1...26).contains(c3) else {
            return nil
        }
        let scalars = [c1, c2, c3].compactMap { UnicodeScalar(Int($0) + 64) }
        guard scalars.count == 3 else { return nil }
        return String(String.UnicodeScalarView(scalars))
    }

    static func from(vendorId: UInt32) -> DdcEdidVendor {
        guard let code = decodePnpCode(vendorId: vendorId) else { return .generic }
        return DdcEdidVendor(rawValue: code) ?? .generic
    }
}

enum DdcInputPresetCatalog {
    /// 标准 MCCS VCP 0x60 端口代码默认标签（按品牌覆盖差异化 USB-C 映射）
    static func defaultLabel(for code: UInt16, vendorId: UInt32 = 0) -> String {
        let vendor = DdcEdidVendor.from(vendorId: vendorId)
        switch code {
        case 0x01: return "VGA 1"
        case 0x02: return "VGA 2"
        case 0x03: return "DVI 1"
        case 0x04: return "DVI 2"
        case 0x0F: return "DP 1"
        case 0x10: return "DP 2"
        case 0x11: return "HDMI 1"
        case 0x12: return "HDMI 2"
        case 0x13: return "HDMI 3"
        case 0x14: return "HDMI 4"
        case 0x19:
            return (vendor == .benq || vendor == .lg) ? "USB-C" : "USB-C / DP"
        case 0x1A:
            return "USB-C 2"
        case 0x1B:
            return "USB-C"
        case 0xD0, 0xD1:
            return vendor == .lg ? "USB-C" : String(format: "输入 0x%02X", code)
        default:
            if code <= 0xFF {
                return String(format: "输入 0x%02X", code)
            }
            return String(format: "输入 0x%04X", code)
        }
    }

    /// 品牌级 VCP 0x60 候选输入源预设（当显示器不返回 Capabilities `60(...)` 时自动兜底）
    static func vendorPresets(for vendorId: UInt32) -> [DdcCustomInputPort] {
        let vendor = DdcEdidVendor.from(vendorId: vendorId)
        switch vendor {
        case .dell:
            return [
                DdcCustomInputPort(code: 0x0F, label: "DP 1"),
                DdcCustomInputPort(code: 0x11, label: "HDMI 1"),
                DdcCustomInputPort(code: 0x12, label: "HDMI 2"),
                DdcCustomInputPort(code: 0x1B, label: "USB-C"),
            ]
        case .lg:
            return [
                DdcCustomInputPort(code: 0x0F, label: "DP 1"),
                DdcCustomInputPort(code: 0x11, label: "HDMI 1"),
                DdcCustomInputPort(code: 0x12, label: "HDMI 2"),
                DdcCustomInputPort(code: 0x1B, label: "USB-C"),
            ]
        case .benq:
            return [
                DdcCustomInputPort(code: 0x0F, label: "DP 1"),
                DdcCustomInputPort(code: 0x11, label: "HDMI 1"),
                DdcCustomInputPort(code: 0x12, label: "HDMI 2"),
                DdcCustomInputPort(code: 0x19, label: "USB-C"),
            ]
        case .asus, .asusAlt, .aoc, .samsung, .xiaomi, .viewSonic, .msi, .gigabyte:
            return [
                DdcCustomInputPort(code: 0x0F, label: "DP 1"),
                DdcCustomInputPort(code: 0x10, label: "DP 2"),
                DdcCustomInputPort(code: 0x11, label: "HDMI 1"),
                DdcCustomInputPort(code: 0x12, label: "HDMI 2"),
                DdcCustomInputPort(code: 0x1B, label: "USB-C"),
            ]
        case .hp, .lenovo, .acer, .generic:
            return [
                DdcCustomInputPort(code: 0x0F, label: "DP 1"),
                DdcCustomInputPort(code: 0x11, label: "HDMI 1"),
                DdcCustomInputPort(code: 0x12, label: "HDMI 2"),
                DdcCustomInputPort(code: 0x1B, label: "USB-C"),
            ]
        }
    }

    /// 融合 MCCS Capabilities `60(...)`、EDID 品牌预设、本机锚定端口及用户自定义覆盖，输出去重且保序的输入源选项列表。
    static func resolveInputOptions(
        vendorId: UInt32,
        capabilityInputCodes: [UInt16],
        anchoredLocalCode: UInt16?,
        transportFamily: DisplayTransportFamily?,
        customPorts: [DdcCustomInputPort],
        hiddenPresetCodes: Set<UInt16> = []
    ) -> [DdcInputSourceOption] {
        let customByCode = Dictionary(uniqueKeysWithValues: customPorts.map { ($0.code, $0) })

        var baseCodes: [UInt16]
        if !capabilityInputCodes.isEmpty {
            baseCodes = capabilityInputCodes
        } else {
            baseCodes = vendorPresets(for: vendorId).map(\.code)
        }

        var ordered: [DdcInputSourceOption] = []
        var seen = Set<UInt16>()

        func appendOption(code: UInt16, isCustom: Bool, fallbackLabel: String? = nil) {
            guard seen.insert(code).inserted else { return }
            let customLabel = customByCode[code]?.label.trimmingCharacters(in: .whitespacesAndNewlines)
            let resolvedLabel: String
            if let customLabel, !customLabel.isEmpty {
                resolvedLabel = customLabel
            } else if let fallbackLabel, !fallbackLabel.isEmpty {
                resolvedLabel = fallbackLabel
            } else {
                resolvedLabel = defaultLabel(for: code, vendorId: vendorId)
            }
            ordered.append(
                DdcInputSourceOption(
                    code: code,
                    label: resolvedLabel,
                    isAnchoredLocal: anchoredLocalCode == code,
                    isCustom: isCustom || customByCode[code] != nil
                )
            )
        }

        for code in baseCodes where !hiddenPresetCodes.contains(code) {
            appendOption(code: code, isCustom: false)
        }

        // 确保本机实测锚定端口始终可见
        if let anchoredLocalCode, anchoredLocalCode != 0, !seen.contains(anchoredLocalCode) {
            let hintLabel: String?
            if defaultLabel(for: anchoredLocalCode, vendorId: vendorId).hasPrefix("输入 ") {
                switch transportFamily {
                case .dp: hintLabel = String(format: "DP (0x%02X)", anchoredLocalCode)
                case .hdmi: hintLabel = String(format: "HDMI (0x%02X)", anchoredLocalCode)
                case nil: hintLabel = nil
                }
            } else {
                hintLabel = nil
            }
            appendOption(code: anchoredLocalCode, isCustom: false, fallbackLabel: hintLabel)
        }

        // 追加用户额外自定义的非预设端口
        for custom in customPorts where !seen.contains(custom.code) {
            appendOption(code: custom.code, isCustom: true, fallbackLabel: custom.label)
        }

        return ordered
    }
}

// MARK: - 本地端口自动锚定与跨端 EDID 标识（供 Phase 2 Peer Link 双向切源中继读取）

struct DdcLocalPortAnchor: Codable, Equatable, Sendable {
    /// 跨端稳定 EDID 显示器键（`vendorId:productId:serial`，如 `10AC:41F2:00001234`）
    let edidDisplayKey: String
    /// 本机 Mac 活跃驱动该屏时，通过 GetVCP(0x60) 实测记录的本机输入口代码
    let anchoredLocalInputCode: UInt16?
    /// 物理视频链路族提示（HDMI / DP）
    let transportFamily: DisplayTransportFamily?

    static func build(
        vendorId: UInt32,
        modelId: UInt32,
        serialNumber: UInt32,
        observedVcp60: UInt16?,
        previouslyAnchoredCode: UInt16?,
        transportFamily: DisplayTransportFamily?
    ) -> DdcLocalPortAnchor {
        let key = String(format: "%04X:%04X:%08X", vendorId & 0xFFFF, modelId & 0xFFFF, serialNumber)
        let anchored: UInt16?
        if let observedVcp60, observedVcp60 != 0 {
            // 部分显示器在 VCP 0x60 高字节附带标志位（如 0x010F），低字节为实际 MCCS 端口码
            let normalized = (observedVcp60 > 0xFF && (observedVcp60 & 0xFF) != 0)
                ? (observedVcp60 & 0xFF)
                : observedVcp60
            anchored = normalized
        } else {
            anchored = previouslyAnchoredCode
        }
        return DdcLocalPortAnchor(
            edidDisplayKey: key,
            anchoredLocalInputCode: anchored,
            transportFamily: transportFamily
        )
    }
}
