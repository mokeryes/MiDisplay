import CryptoKit
import Foundation

// MARK: - MDA1 32-Byte UDP Audio Media Frame Wire Codec (§6.2 - §6.3.2)

public enum AudioStreamKind: UInt8, Codable, Equatable, Hashable, Sendable {
    case hostSystemAudio = 0x01
    case globalActiveMic = 0x02
}

public enum AudioCodecKind: UInt8, Codable, Equatable, Hashable, Sendable {
    case pcm16Le48k = 0
    case opus48k = 1
    case pcm24Reserved = 2
}

public enum AudioMediaWireError: Error, Equatable, CustomStringConvertible, Sendable {
    case invalidLength(Int)
    case invalidMagic
    case unsupportedVersion(UInt8)
    case invalidChannelCount(UInt8)
    case invalidStreamKind(UInt8)
    case invalidCodec(UInt8)
    case invalidSessionKey(Int)
    case authenticationFailed
    case payloadSizeMismatch(expected: Int, actual: Int)

    public var description: String {
        switch self {
        case .invalidLength(let len):
            return "invalid MDA1 datagram length: \(len)"
        case .invalidMagic:
            return "invalid MDA1 magic bytes"
        case .unsupportedVersion(let ver):
            return "unsupported MDA1 version: \(ver)"
        case .invalidChannelCount(let ch):
            return "invalid MDA1 channel count: \(ch)"
        case .invalidStreamKind(let kind):
            return "invalid MDA1 streamKind: 0x\(String(format: "%02x", kind))"
        case .invalidCodec(let cdc):
            return "invalid MDA1 codec: \(cdc)"
        case .invalidSessionKey(let len):
            return "invalid 128-bit sessionKey length: \(len)"
        case .authenticationFailed:
            return "MDA1 authTag64 verification failed"
        case .payloadSizeMismatch(let expected, let actual):
            return "MDA1 payload size mismatch: expected \(expected), got \(actual)"
        }
    }
}

public struct AudioUdpFrameHeader: Equatable, Sendable {
    public static let byteCount: Int = 32
    public static let authenticatedPrefixBytes: Int = 24
    public static let currentVersion: UInt8 = 1
    public static let magicBytes: [UInt8] = [0x4D, 0x44, 0x41, 0x31] // "MDA1"
    public static let maxNoFragmentMtuPayloadBytes: Int = 1280

    public var version: UInt8
    public var isDtxHeartbeat: Bool
    public var isEncrypted: Bool
    public var channels: UInt8              // 1 or 2
    public var codec: AudioCodecKind
    public var streamKind: AudioStreamKind
    public var frameSamples: UInt16
    public var sourceHostShortId: UInt32
    public var seq: UInt32
    public var captureMonotonicUs: UInt64
    public var authTag64: UInt64

    public var versionFlags: UInt8 {
        ((version & 0x03) << 6)
            | ((isDtxHeartbeat ? UInt8(1) : UInt8(0)) << 5)
            | ((isEncrypted ? UInt8(1) : UInt8(0)) << 4)
            | ((channels & 0x03) << 2)
            | (codec.rawValue & 0x03)
    }

    public init(
        version: UInt8 = AudioUdpFrameHeader.currentVersion,
        isDtxHeartbeat: Bool = false,
        isEncrypted: Bool = false,
        channels: UInt8,
        codec: AudioCodecKind = .pcm16Le48k,
        streamKind: AudioStreamKind,
        frameSamples: UInt16,
        sourceHostShortId: UInt32,
        seq: UInt32,
        captureMonotonicUs: UInt64,
        authTag64: UInt64 = 0
    ) {
        self.version = version
        self.isDtxHeartbeat = isDtxHeartbeat
        self.isEncrypted = isEncrypted
        self.channels = channels
        self.codec = codec
        self.streamKind = streamKind
        self.frameSamples = frameSamples
        self.sourceHostShortId = sourceHostShortId
        self.seq = seq
        self.captureMonotonicUs = captureMonotonicUs
        self.authTag64 = authTag64
    }

    /// Encodes the 24-byte unauthenticated header prefix (Header[0..23], Big-Endian).
    public func encodePrefix24() throws -> Data {
        guard version == Self.currentVersion else {
            throw AudioMediaWireError.unsupportedVersion(version)
        }
        guard channels == 1 || channels == 2 else {
            throw AudioMediaWireError.invalidChannelCount(channels)
        }
        var out = Data()
        out.reserveCapacity(Self.authenticatedPrefixBytes)
        out.append(contentsOf: Self.magicBytes)
        out.append(versionFlags)
        out.append(streamKind.rawValue)
        appendBE16(frameSamples, to: &out)
        appendBE32(sourceHostShortId, to: &out)
        appendBE32(seq, to: &out)
        appendBE64(captureMonotonicUs, to: &out)
        return out
    }

    /// Encodes full 32-byte header including `authTag64`.
    public func encode32() throws -> Data {
        var out = try encodePrefix24()
        out.reserveCapacity(Self.byteCount)
        appendBE64(authTag64, to: &out)
        return out
    }

    /// Decodes a 32-byte header without verifying `authTag64`.
    public static func decode32(_ data: Data) throws -> AudioUdpFrameHeader {
        guard data.count >= byteCount else {
            throw AudioMediaWireError.invalidLength(data.count)
        }
        let s = data.startIndex
        guard data[s] == magicBytes[0],
              data[data.index(s, offsetBy: 1)] == magicBytes[1],
              data[data.index(s, offsetBy: 2)] == magicBytes[2],
              data[data.index(s, offsetBy: 3)] == magicBytes[3] else {
            throw AudioMediaWireError.invalidMagic
        }

        let vf = data[data.index(s, offsetBy: 4)]
        let ver = (vf >> 6) & 0x03
        guard ver == currentVersion else {
            throw AudioMediaWireError.unsupportedVersion(ver)
        }
        let isDtx = ((vf >> 5) & 0x01) != 0
        let isEnc = ((vf >> 4) & 0x01) != 0
        let ch = (vf >> 2) & 0x03
        guard ch == 1 || ch == 2 else {
            throw AudioMediaWireError.invalidChannelCount(ch)
        }
        let cdcRaw = vf & 0x03
        guard let codec = AudioCodecKind(rawValue: cdcRaw) else {
            throw AudioMediaWireError.invalidCodec(cdcRaw)
        }

        let kindRaw = data[data.index(s, offsetBy: 5)]
        guard let streamKind = AudioStreamKind(rawValue: kindRaw) else {
            throw AudioMediaWireError.invalidStreamKind(kindRaw)
        }

        let frameSamples = readBE16(data, offset: 6)
        let sourceHostShortId = readBE32(data, offset: 8)
        let seq = readBE32(data, offset: 12)
        let captureMonotonicUs = readBE64(data, offset: 16)
        let authTag64 = readBE64(data, offset: 24)

        return AudioUdpFrameHeader(
            version: ver,
            isDtxHeartbeat: isDtx,
            isEncrypted: isEnc,
            channels: ch,
            codec: codec,
            streamKind: streamKind,
            frameSamples: frameSamples,
            sourceHostShortId: sourceHostShortId,
            seq: seq,
            captureMonotonicUs: captureMonotonicUs,
            authTag64: authTag64
        )
    }
}

public enum AudioMediaWireCodec {
    public static let sessionKeyByteCount: Int = 16

    /// Computes truncated 64-bit big-endian HMAC-SHA256 over `Header[0..23] || Payload`.
    public static func computeAuthTag64(
        headerPrefix24: Data,
        payload: Data,
        sessionKey: Data
    ) throws -> UInt64 {
        guard headerPrefix24.count == AudioUdpFrameHeader.authenticatedPrefixBytes else {
            throw AudioMediaWireError.invalidLength(headerPrefix24.count)
        }
        guard sessionKey.count == sessionKeyByteCount else {
            throw AudioMediaWireError.invalidSessionKey(sessionKey.count)
        }
        let key = SymmetricKey(data: sessionKey)
        var hmac = HMAC<SHA256>(key: key)
        hmac.update(data: headerPrefix24)
        if !payload.isEmpty {
            hmac.update(data: payload)
        }
        let mac = Data(hmac.finalize())
        return readBE64(mac, offset: 0)
    }

    /// Constant-time 64-bit tag equality check.
    public static func constantTimeEqual(_ lhs: UInt64, _ rhs: UInt64) -> Bool {
        var diff: UInt64 = lhs ^ rhs
        diff |= diff >> 32
        diff |= diff >> 16
        diff |= diff >> 8
        diff |= diff >> 4
        diff |= diff >> 2
        diff |= diff >> 1
        return (diff & 1) == 0
    }

    public static func encode(
        header: AudioUdpFrameHeader,
        payload: Data,
        sessionKey: Data
    ) throws -> Data {
        if header.isDtxHeartbeat && !payload.isEmpty {
            throw AudioMediaWireError.payloadSizeMismatch(expected: 0, actual: payload.count)
        }
        if !header.isDtxHeartbeat && header.codec == .pcm16Le48k {
            let expected = Int(header.frameSamples) * Int(header.channels) * 2
            guard payload.count == expected else {
                throw AudioMediaWireError.payloadSizeMismatch(expected: expected, actual: payload.count)
            }
        }
        let prefix24 = try header.encodePrefix24()
        let tag64 = try computeAuthTag64(headerPrefix24: prefix24, payload: payload, sessionKey: sessionKey)
        var out = Data()
        out.reserveCapacity(AudioUdpFrameHeader.byteCount + payload.count)
        out.append(prefix24)
        appendBE64(tag64, to: &out)
        if !payload.isEmpty {
            out.append(payload)
        }
        return out
    }

    public static func encodePcm16(
        header: AudioUdpFrameHeader,
        samples: [Int16],
        sessionKey: Data
    ) throws -> Data {
        var payload = Data()
        payload.reserveCapacity(samples.count * 2)
        for sample in samples {
            var le = sample.littleEndian
            withUnsafeBytes(of: &le) { payload.append(contentsOf: $0) }
        }
        return try encode(header: header, payload: payload, sessionKey: sessionKey)
    }

    public static func encodeFloat32AsPcm16(
        header: AudioUdpFrameHeader,
        samples: [Float],
        sessionKey: Data
    ) throws -> Data {
        let pcm16 = float32ToInt16(samples)
        return try encodePcm16(header: header, samples: pcm16, sessionKey: sessionKey)
    }

    public static func decode(
        _ datagram: Data,
        sessionKey: Data
    ) throws -> (header: AudioUdpFrameHeader, payload: Data) {
        guard datagram.count >= AudioUdpFrameHeader.byteCount else {
            throw AudioMediaWireError.invalidLength(datagram.count)
        }
        let header = try AudioUdpFrameHeader.decode32(datagram)
        let s = datagram.startIndex
        let prefixEnd = datagram.index(s, offsetBy: AudioUdpFrameHeader.authenticatedPrefixBytes)
        let payloadStart = datagram.index(s, offsetBy: AudioUdpFrameHeader.byteCount)
        let prefix24 = Data(datagram[s..<prefixEnd])
        let payload = Data(datagram[payloadStart..<datagram.endIndex])

        let expectedTag = try computeAuthTag64(
            headerPrefix24: prefix24,
            payload: payload,
            sessionKey: sessionKey
        )
        guard constantTimeEqual(header.authTag64, expectedTag) else {
            throw AudioMediaWireError.authenticationFailed
        }

        if header.isDtxHeartbeat {
            guard payload.isEmpty else {
                throw AudioMediaWireError.payloadSizeMismatch(expected: 0, actual: payload.count)
            }
        } else if header.codec == .pcm16Le48k {
            let expected = Int(header.frameSamples) * Int(header.channels) * 2
            guard payload.count == expected else {
                throw AudioMediaWireError.payloadSizeMismatch(expected: expected, actual: payload.count)
            }
        }

        return (header, payload)
    }

    public static func decodePcm16Samples(from payload: Data) throws -> [Int16] {
        guard payload.count % 2 == 0 else {
            throw AudioMediaWireError.invalidLength(payload.count)
        }
        let count = payload.count / 2
        var samples: [Int16] = []
        samples.reserveCapacity(count)
        payload.withUnsafeBytes { raw in
            for i in 0..<count {
                let lo = UInt16(raw[i * 2])
                let hi = UInt16(raw[i * 2 + 1])
                samples.append(Int16(bitPattern: lo | (hi << 8)))
            }
        }
        return samples
    }

    public static func decodeFloat32Samples(from payload: Data) throws -> [Float] {
        let pcm16 = try decodePcm16Samples(from: payload)
        return int16ToFloat32(pcm16)
    }

    public static func float32ToInt16(_ samples: [Float]) -> [Int16] {
        var out: [Int16] = []
        out.reserveCapacity(samples.count)
        for s in samples {
            if s <= -1.0 {
                out.append(Int16.min)
            } else if s >= 1.0 {
                out.append(Int16.max)
            } else {
                let scaled = (s * 32767.0).rounded()
                out.append(Int16(max(-32768.0, min(32767.0, scaled))))
            }
        }
        return out
    }

    public static func int16ToFloat32(_ samples: [Int16]) -> [Float] {
        var out: [Float] = []
        out.reserveCapacity(samples.count)
        for s in samples {
            if s < 0 {
                out.append(Float(s) / 32768.0)
            } else {
                out.append(Float(s) / 32767.0)
            }
        }
        return out
    }
}

// MARK: - Anti-Replay 512-Packet Sliding Window (§6.2)

public struct AudioReplayWindow: Equatable, Sendable {
    public static let windowSize: Int = 512
    private static let wordCount: Int = 8 // 8 * 64 = 512 bits

    private var initialized: Bool = false
    private(set) public var highestSeq: UInt32 = 0
    private var bitmap: [UInt64] = Array(repeating: 0, count: wordCount)

    public init() {}

    public mutating func reset() {
        initialized = false
        highestSeq = 0
        for i in 0..<Self.wordCount {
            bitmap[i] = 0
        }
    }

    /// Returns `true` if `seq` is fresh and accepted; `false` if duplicate or older than window.
    public mutating func accept(seq: UInt32) -> Bool {
        if !initialized {
            initialized = true
            highestSeq = seq
            setBit(0)
            return true
        }

        let diff = Int32(bitPattern: seq &- highestSeq)
        if diff > 0 {
            shiftLeft(by: Int(diff))
            highestSeq = seq
            setBit(0)
            return true
        }

        let age = Int(-diff)
        guard age < Self.windowSize else {
            return false
        }
        if isBitSet(age) {
            return false
        }
        setBit(age)
        return true
    }

    private func isBitSet(_ age: Int) -> Bool {
        let word = age >> 6
        let bit = age & 63
        return (bitmap[word] & (UInt64(1) << bit)) != 0
    }

    private mutating func setBit(_ age: Int) {
        let word = age >> 6
        let bit = age & 63
        bitmap[word] |= (UInt64(1) << bit)
    }

    private mutating func shiftLeft(by shift: Int) {
        if shift >= Self.windowSize {
            for i in 0..<Self.wordCount {
                bitmap[i] = 0
            }
            return
        }
        let wordShift = shift >> 6
        let bitShift = shift & 63
        for i in stride(from: Self.wordCount - 1, through: 0, by: -1) {
            let srcIdx = i - wordShift
            if srcIdx < 0 {
                bitmap[i] = 0
            } else if bitShift == 0 {
                bitmap[i] = bitmap[srcIdx]
            } else {
                let high = bitmap[srcIdx] << bitShift
                let low: UInt64 = (srcIdx - 1 >= 0) ? (bitmap[srcIdx - 1] >> (64 - bitShift)) : 0
                bitmap[i] = high | low
            }
        }
    }
}

// MARK: - Discontinuous Transmission (DTX) Silence Detector (§6.3.2)

public enum AudioDtxState: Equatable, Sendable {
    case active
    case fadingOut(frameIndex: Int)
    case silence
}

public enum AudioDtxAction: Equatable, Sendable {
    case sendAudio
    case sendFadeOut(frameIndex: Int, totalFadeFrames: Int)
    case sendHeartbeat
    case suppress
}

public struct AudioDtxDetector: Equatable, Sendable {
    /// -65 dBFS linear RMS threshold = 10^(-65/20) ≈ 0.0005623413
    public static let defaultSilenceThresholdRms: Float = powf(10.0, -65.0 / 20.0)
    public static let defaultSilenceHoldFrames: Int = 100   // 100 * 5ms = 500ms
    public static let defaultFadeOutFrames: Int = 3         // 3 cosine fade-out tail frames
    public static let defaultHeartbeatIntervalFrames: Int = 200 // 200 * 5ms = 1000ms

    public let silenceThresholdRms: Float
    public let silenceHoldFrames: Int
    public let fadeOutFrames: Int
    public let heartbeatIntervalFrames: Int

    public private(set) var state: AudioDtxState = .active
    public private(set) var consecutiveSilentFrames: Int = 0
    public private(set) var silenceFrameCounter: Int = 0

    public init(
        silenceThresholdRms: Float = AudioDtxDetector.defaultSilenceThresholdRms,
        silenceHoldFrames: Int = AudioDtxDetector.defaultSilenceHoldFrames,
        fadeOutFrames: Int = AudioDtxDetector.defaultFadeOutFrames,
        heartbeatIntervalFrames: Int = AudioDtxDetector.defaultHeartbeatIntervalFrames
    ) {
        self.silenceThresholdRms = silenceThresholdRms
        self.silenceHoldFrames = max(1, silenceHoldFrames)
        self.fadeOutFrames = max(1, fadeOutFrames)
        self.heartbeatIntervalFrames = max(1, heartbeatIntervalFrames)
    }

    public mutating func reset() {
        state = .active
        consecutiveSilentFrames = 0
        silenceFrameCounter = 0
    }

    public static func computeRms(_ samples: [Float]) -> Float {
        guard !samples.isEmpty else { return 0.0 }
        var sumSq: Double = 0.0
        for s in samples {
            let d = Double(s)
            sumSq += d * d
        }
        return Float(sqrt(sumSq / Double(samples.count)))
    }

    /// Evaluates one audio frame (5ms) by its interleaved Float32 samples.
    public mutating func processFrame(samples: [Float]) -> AudioDtxAction {
        let rms = Self.computeRms(samples)
        return processFrame(rms: rms)
    }

    /// Evaluates one audio frame (5ms) by precomputed linear RMS.
    public mutating func processFrame(rms: Float) -> AudioDtxAction {
        let isSilent = rms < silenceThresholdRms

        if !isSilent {
            // Immediate wakeup on any active audio
            state = .active
            consecutiveSilentFrames = 0
            silenceFrameCounter = 0
            return .sendAudio
        }

        switch state {
        case .active:
            consecutiveSilentFrames += 1
            if consecutiveSilentFrames >= silenceHoldFrames {
                if fadeOutFrames > 1 {
                    state = .fadingOut(frameIndex: 1)
                } else {
                    state = .silence
                    silenceFrameCounter = 0
                }
                return .sendFadeOut(frameIndex: 0, totalFadeFrames: fadeOutFrames)
            }
            return .sendAudio

        case .fadingOut(let idx):
            let nextIdx = idx + 1
            if nextIdx >= fadeOutFrames {
                state = .silence
                silenceFrameCounter = 0
            } else {
                state = .fadingOut(frameIndex: nextIdx)
            }
            return .sendFadeOut(frameIndex: idx, totalFadeFrames: fadeOutFrames)

        case .silence:
            silenceFrameCounter += 1
            if silenceFrameCounter >= heartbeatIntervalFrames {
                silenceFrameCounter = 0
                return .sendHeartbeat
            }
            return .suppress
        }
    }

    /// Applies half-cosine fade-out envelope across `samples` for fade tail frame `frameIndex` of `totalFadeFrames`.
    public static func applyCosineFadeOut(
        samples: inout [Float],
        channels: Int,
        frameIndex: Int,
        totalFadeFrames: Int
    ) {
        let ch = max(1, channels)
        let framesPerPacket = samples.count / ch
        guard framesPerPacket > 0, totalFadeFrames > 0 else { return }
        let totalSamples = Double(framesPerPacket * totalFadeFrames)
        let baseSample = Double(frameIndex * framesPerPacket)
        for f in 0..<framesPerPacket {
            let progress = min(1.0, max(0.0, (baseSample + Double(f) + 1.0) / totalSamples))
            let gain = Float(0.5 * (1.0 + cos(Double.pi * progress)))
            let base = f * ch
            for c in 0..<ch {
                samples[base + c] *= gain
            }
        }
    }
}

// MARK: - Private Big-Endian Helpers

private func appendBE16(_ value: UInt16, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func appendBE32(_ value: UInt32, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func appendBE64(_ value: UInt64, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func readBE16(_ data: Data, offset: Int) -> UInt16 {
    let i0 = data.index(data.startIndex, offsetBy: offset)
    let i1 = data.index(after: i0)
    return (UInt16(data[i0]) << 8) | UInt16(data[i1])
}

private func readBE32(_ data: Data, offset: Int) -> UInt32 {
    let i0 = data.index(data.startIndex, offsetBy: offset)
    let i1 = data.index(after: i0)
    let i2 = data.index(after: i1)
    let i3 = data.index(after: i2)
    return (UInt32(data[i0]) << 24)
        | (UInt32(data[i1]) << 16)
        | (UInt32(data[i2]) << 8)
        | UInt32(data[i3])
}

private func readBE64(_ data: Data, offset: Int) -> UInt64 {
    let hi = UInt64(readBE32(data, offset: offset))
    let lo = UInt64(readBE32(data, offset: offset + 4))
    return (hi << 32) | lo
}
