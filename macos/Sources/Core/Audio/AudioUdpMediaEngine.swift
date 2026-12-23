import Darwin
import Foundation
import MiDisplayCoreFFI

// A reference survives concurrent route refreshes until the last UDP operation ends.
public final class RustMediaSession: @unchecked Sendable {
    public static let prefix = "mda2-aead-v1:"
    public static let capability: String? = {
        var bytes = [UInt8](repeating: 0, count: 32)
        guard md_media_public_key(&bytes) == 0 else { return nil }
        return prefix + bytes.map { String(format: "%02x", $0) }.joined()
    }()
    public let publicHex: String
    public let local: Data
    public let remote: Data
    internal let handle: OpaquePointer

    public init?(local: Data, remote: Data, publicHex: String) {
        self.publicHex = publicHex
        guard local.count == 16, remote.count == 16 else { return nil }
        let created = local.withUnsafeBytes { a in remote.withUnsafeBytes { b in
            Array(publicHex.utf8).withUnsafeBufferPointer { key in
                md_media_create(a.bindMemory(to: UInt8.self).baseAddress,
                                b.bindMemory(to: UInt8.self).baseAddress, key.baseAddress, key.count)
            }
        }}
        guard let created else { return nil }
        self.local = local
        self.remote = remote
        self.handle = created
    }

    deinit { md_media_destroy(handle) }

    public func process(_ input: Data, sequence: UInt32) -> Data? {
        var packet = input
        let status = packet.withUnsafeMutableBytes { bytes in
            md_media_packet(handle, bytes.bindMemory(to: UInt8.self).baseAddress, bytes.count, sequence)
        }
        return status == 0 ? packet : nil
    }
}

// MARK: - UDP Media Engine Types & Errors (§6.2 - §6.3)

public enum AudioUdpMediaError: Error, Equatable, CustomStringConvertible, Sendable {
    case socketCreateFailed(Int32)
    case bindFailedAllPorts(basePort: UInt16, attempts: Int, lastErrno: Int32)
    case invalidSessionKey(Int)
    case invalidAddress(String)
    case notStarted

    public var description: String {
        switch self {
        case .socketCreateFailed(let err):
            return "UDP socket creation failed: errno=\(err)"
        case .bindFailedAllPorts(let basePort, let attempts, let err):
            return "failed to bind UDP ports \(basePort)..<\(Int(basePort) + attempts): errno=\(err)"
        case .invalidSessionKey(let count):
            return "invalid 128-bit session key byte count: \(count)"
        case .invalidAddress(let ip):
            return "invalid peer IP address: \(ip)"
        case .notStarted:
            return "AudioUdpMediaEngine is not started"
        }
    }
}

public struct AudioStreamKey: Hashable, Equatable, Sendable {
    public let sourceHostShortId: UInt32
    public let streamKind: AudioStreamKind

    public init(sourceHostShortId: UInt32, streamKind: AudioStreamKind) {
        self.sourceHostShortId = sourceHostShortId
        self.streamKind = streamKind
    }
}

public struct AudioUdpSubscriber: Equatable, Sendable {
    public let hostId: String
    public let ip: String
    public let port: UInt16
    public let sessionKey: Data
    public var wantSystemAudio: Bool
    public var wantActiveMic: Bool
    public var allowLegacySystemAudioFallback: Bool

    public init(
        hostId: String,
        ip: String,
        port: UInt16,
        sessionKey: Data,
        wantSystemAudio: Bool,
        wantActiveMic: Bool,
        allowLegacySystemAudioFallback: Bool = true
    ) {
        self.hostId = hostId
        self.ip = ip
        self.port = port
        self.sessionKey = sessionKey
        self.wantSystemAudio = wantSystemAudio
        self.wantActiveMic = wantActiveMic
        self.allowLegacySystemAudioFallback = allowLegacySystemAudioFallback
    }
}

public enum AudioMda2ReceiveDisposition: Equatable, Sendable {
    case accepted(deliverAudio: Bool)
    case authFailure
    case protocolError(status: Int32)

    public static func classify(status: Int32) -> AudioMda2ReceiveDisposition {
        if status >= 0 {
            return .accepted(deliverAudio: (status & 1) != 0)
        }
        if status == -7 {
            return .authFailure
        }
        return .protocolError(status: status)
    }
}

public struct AudioUdpPeerSession: Equatable, Sendable {
    public let hostId: String
    public let hostShortId: UInt32
    public let sessionKey: Data
    public let isWiredLink: Bool

    public init(
        hostId: String,
        hostShortId: UInt32,
        sessionKey: Data,
        isWiredLink: Bool = true
    ) {
        self.hostId = hostId
        self.hostShortId = hostShortId
        self.sessionKey = sessionKey
        self.isWiredLink = isWiredLink
    }
}

public struct AudioUdpEngineMetrics: Equatable, Sendable {
    public let packetsSent: UInt64
    public let bytesSent: UInt64
    public let heartbeatsSent: UInt64
    public let packetsReceived: UInt64
    public let heartbeatsReceived: UInt64
    public let droppedInvalidMagic: UInt64
    public let droppedUnknownPeer: UInt64
    public let droppedAuthFailures: UInt64
    public let droppedReplays: UInt64
    public let droppedProtocolErrors: UInt64
    public let txSendErrors: UInt64
    public let txMicPackets: UInt64
    public let rxMicPackets: UInt64

    public init(
        packetsSent: UInt64,
        bytesSent: UInt64,
        heartbeatsSent: UInt64,
        packetsReceived: UInt64,
        heartbeatsReceived: UInt64,
        droppedInvalidMagic: UInt64,
        droppedUnknownPeer: UInt64,
        droppedAuthFailures: UInt64,
        droppedReplays: UInt64,
        droppedProtocolErrors: UInt64 = 0,
        txSendErrors: UInt64 = 0,
        txMicPackets: UInt64 = 0,
        rxMicPackets: UInt64 = 0
    ) {
        self.packetsSent = packetsSent
        self.bytesSent = bytesSent
        self.heartbeatsSent = heartbeatsSent
        self.packetsReceived = packetsReceived
        self.heartbeatsReceived = heartbeatsReceived
        self.droppedInvalidMagic = droppedInvalidMagic
        self.droppedUnknownPeer = droppedUnknownPeer
        self.droppedAuthFailures = droppedAuthFailures
        self.droppedReplays = droppedReplays
        self.droppedProtocolErrors = droppedProtocolErrors
        self.txSendErrors = txSendErrors
        self.txMicPackets = txMicPackets
        self.rxMicPackets = rxMicPackets
    }
}

public struct AudioUdpTelemetrySnapshot: Equatable, Sendable {
    public let boundPort: UInt16
    public let txPackets: UInt64
    public let rxPackets: UInt64
    public let txMicPackets: UInt64
    public let rxMicPackets: UInt64
    public let txDtxHeartbeats: UInt64
    public let rxAuthDrops: UInt64
    public let rxUnknownPeerDrops: UInt64
    public let plcFrames: UInt64
    public let jitterMs: Double

    public init(
        boundPort: UInt16,
        txPackets: UInt64,
        rxPackets: UInt64,
        txDtxHeartbeats: UInt64,
        rxAuthDrops: UInt64,
        rxUnknownPeerDrops: UInt64,
        plcFrames: UInt64,
        jitterMs: Double,
        txMicPackets: UInt64 = 0,
        rxMicPackets: UInt64 = 0
    ) {
        self.boundPort = boundPort
        self.txPackets = txPackets
        self.rxPackets = rxPackets
        self.txMicPackets = txMicPackets
        self.rxMicPackets = rxMicPackets
        self.txDtxHeartbeats = txDtxHeartbeats
        self.rxAuthDrops = rxAuthDrops
        self.rxUnknownPeerDrops = rxUnknownPeerDrops
        self.plcFrames = plcFrames
        self.jitterMs = jitterMs
    }
}

// MARK: - Monotonic Microsecond Clock Helper

public enum AudioMonotonicClock {
    private static let timebase: mach_timebase_info_data_t = {
        var info = mach_timebase_info_data_t()
        mach_timebase_info(&info)
        if info.denom == 0 {
            info.numer = 1
            info.denom = 1
        }
        return info
    }()

    public static func nowMicros() -> UInt64 {
        let ticks = mach_continuous_time()
        let nanos = (ticks / UInt64(timebase.denom)) &* UInt64(timebase.numer)
            &+ ((ticks % UInt64(timebase.denom)) &* UInt64(timebase.numer)) / UInt64(timebase.denom)
        return nanos / 1_000
    }
}

// MARK: - Adaptive Jitter Buffer, Out-of-Order Reorderer, PLC & RFC 3550 Telemetry (§6.2)

/// 自适应抖动缓冲 + 乱序重排 + 丢包隐藏（PLC）+ RFC 3550 抖动与丢包千分比遥测。
/// - 有线链路（$J < 1.5\text{ ms}$）：目标水位 `10 ms`；
/// - 优质 Wi-Fi（$1.5 \le J < 6\text{ ms}$）：目标水位 `20–25 ms`；
/// - 拥塞 Wi-Fi（$J \ge 6\text{ ms}$）：动态爬升至 `35–60 ms`；
/// - 丢包隐藏（PLC）：连续丢包 1–3 包执行上一帧尾部汉宁窗衰减外推，>4 包平滑切静音。
public final class AudioAdaptiveJitterBuffer {
    public enum PopOutput: Equatable, Sendable {
        case audio(seq: UInt32, samples: [Float])
        case plc(seq: UInt32, consecutiveLoss: Int, samples: [Float])
        case dtxSilence(samples: [Float])
        case empty
    }

    private struct BufferedPacket {
        let seq: UInt32
        let isDtxHeartbeat: Bool
        let samples: [Float]
    }

    public static let maxReorderSlots: Int = 64
    public static let dtxWakeupFadeInFrames: Int = 96 // 2ms @ 48 kHz

    public let channels: Int
    public let frameSamples: Int
    public var isWiredLink: Bool

    public private(set) var targetLevelMs: Double
    public private(set) var jitterMs: Double = 0.0
    public private(set) var inDtxSilence: Bool = false
    public private(set) var lastHeartbeatUs: UInt64 = 0
    public private(set) var totalReceivedAudioPackets: UInt64 = 0
    public private(set) var totalLostAudioPackets: UInt64 = 0
    public private(set) var totalHeartbeatsReceived: UInt64 = 0
    public private(set) var consecutiveLostPackets: Int = 0

    private var replayWindow = AudioReplayWindow()
    private var reorderQueue: [UInt32: BufferedPacket] = [:]
    private var nextExpectedSeq: UInt32?
    private var lastValidFrame: [Float]
    private var needWakeupFadeIn: Bool = false

    // RFC 3550 interarrival jitter state
    private var lastArrivalUs: UInt64?
    private var lastSenderCaptureUs: UInt64?

    public var packetLossPermille: Int {
        let total = totalReceivedAudioPackets + totalLostAudioPackets
        guard total > 0 else { return 0 }
        let ratio = (Double(totalLostAudioPackets) * 1000.0) / Double(total)
        return max(0, min(1000, Int(ratio.rounded())))
    }

    public var bufferedPacketCount: Int {
        reorderQueue.count
    }

    public var reorderHoldDepth: Int {
        if isWiredLink && jitterMs < 1.5 {
            return 2
        } else if jitterMs < 6.0 {
            return 4
        } else {
            return 6
        }
    }

    public init(
        channels: Int,
        frameSamples: Int,
        isWiredLink: Bool = true
    ) {
        self.channels = max(1, min(2, channels))
        self.frameSamples = max(1, frameSamples)
        self.isWiredLink = isWiredLink
        self.targetLevelMs = isWiredLink ? 10.0 : 22.0
        self.lastValidFrame = Array(repeating: 0.0, count: self.frameSamples * self.channels)
    }

    public func reset() {
        replayWindow.reset()
        reorderQueue.removeAll()
        nextExpectedSeq = nil
        jitterMs = 0.0
        inDtxSilence = false
        needWakeupFadeIn = false
        lastHeartbeatUs = 0
        totalReceivedAudioPackets = 0
        totalLostAudioPackets = 0
        totalHeartbeatsReceived = 0
        consecutiveLostPackets = 0
        lastArrivalUs = nil
        lastSenderCaptureUs = nil
        targetLevelMs = isWiredLink ? 10.0 : 22.0
        for i in 0..<lastValidFrame.count {
            lastValidFrame[i] = 0.0
        }
    }

    /// 入队一帧已通过 `authTag64` 校验的媒体包，执行 512 包防重放、RFC 3550 抖动估算与乱序槽插入。
    /// 返回 `false` 表示该包为重放/过旧包已丢弃。
    @discardableResult
    public func push(
        header: AudioUdpFrameHeader,
        samples: [Float],
        arrivalMonotonicUs: UInt64 = AudioMonotonicClock.nowMicros()
    ) -> Bool {
        guard replayWindow.accept(seq: header.seq) else {
            return false
        }

        // Update RFC 3550 interarrival jitter for non-heartbeat audio packets
        if !header.isDtxHeartbeat {
            updateRfc3550Jitter(
                arrivalUs: arrivalMonotonicUs,
                captureUs: header.captureMonotonicUs
            )
            updateAdaptiveTargetLevel()
            totalReceivedAudioPackets &+= 1
        } else {
            totalHeartbeatsReceived &+= 1
            lastHeartbeatUs = arrivalMonotonicUs
        }

        if nextExpectedSeq == nil {
            nextExpectedSeq = header.seq
        }

        // Reject packets already consumed by playout cursor
        if let expected = nextExpectedSeq {
            let delta = Int32(bitPattern: header.seq &- expected)
            if delta < 0 {
                return true // Accepted by replay window, but arrived too late for playout
            }
            if delta > Int32(Self.maxReorderSlots) {
                // Large discontinuity / sender restart -> resync cursor cleanly
                reorderQueue.removeAll()
                nextExpectedSeq = header.seq
            }
        }

        reorderQueue[header.seq] = BufferedPacket(
            seq: header.seq,
            isDtxHeartbeat: header.isDtxHeartbeat,
            samples: samples
        )

        // Bound reorder map size defensively
        if reorderQueue.count > Self.maxReorderSlots, let expected = nextExpectedSeq {
            reorderQueue = reorderQueue.filter { seq, _ in
                let d = Int32(bitPattern: seq &- expected)
                return d >= 0 && d < Int32(Self.maxReorderSlots)
            }
        }
        return true
    }

    /// 弹出当前应当播放的下一有序帧（若发生丢包则执行 PLC 汉宁窗外推或平滑静音）。
    public func popNextFrame() -> PopOutput {
        guard let expected = nextExpectedSeq else {
            return .empty
        }

        if let pkt = reorderQueue.removeValue(forKey: expected) {
            nextExpectedSeq = expected &+ 1
            if pkt.isDtxHeartbeat {
                inDtxSilence = true
                needWakeupFadeIn = true
                consecutiveLostPackets = 0
                return .dtxSilence(samples: Array(repeating: 0.0, count: frameSamples * channels))
            }

            consecutiveLostPackets = 0
            inDtxSilence = false
            var outSamples = pkt.samples
            if outSamples.count != frameSamples * channels {
                outSamples = normalizedFrame(outSamples)
            }
            if needWakeupFadeIn {
                applyWakeupFadeIn(&outSamples)
                needWakeupFadeIn = false
            }
            lastValidFrame = outSamples
            return .audio(seq: pkt.seq, samples: outSamples)
        }

        if inDtxSilence {
            // In DTX silence, waiting for next wakeup packet or heartbeat without recording packet loss
            if let earliestFuture = earliestBufferedSeq(after: expected) {
                // Sender resumed after DTX silence (e.g., heartbeat seq skipped or new burst arrived)
                nextExpectedSeq = earliestFuture
                return popNextFrame()
            }
            return .dtxSilence(samples: Array(repeating: 0.0, count: frameSamples * channels))
        }

        // Expected packet is missing -> perform PLC
        nextExpectedSeq = expected &+ 1
        consecutiveLostPackets += 1
        totalLostAudioPackets &+= 1
        let concealed = generatePlcFrame(consecutiveLoss: consecutiveLostPackets)
        return .plc(seq: expected, consecutiveLoss: consecutiveLostPackets, samples: concealed)
    }

    /// 在实时接收循环中冲刷已就绪的连续有序帧（乱序窗口未满时保留等待重排，超深时自动触发 PLC 推进）。
    public func drainReadyFrames() -> [PopOutput] {
        guard var expected = nextExpectedSeq else { return [] }
        var outputs: [PopOutput] = []

        while true {
            if reorderQueue[expected] != nil {
                outputs.append(popNextFrame())
                guard let next = nextExpectedSeq else { break }
                expected = next
                continue
            }

            // If we have buffered future packets far enough ahead (>= reorderHoldDepth),
            // declare the missing packet(s) lost and conceal via PLC so playout never stalls.
            if let highestFuture = highestBufferedSeq(after: expected) {
                let span = Int(Int32(bitPattern: highestFuture &- expected))
                if span >= reorderHoldDepth {
                    outputs.append(popNextFrame())
                    guard let next = nextExpectedSeq else { break }
                    expected = next
                    continue
                }
            }
            break
        }
        return outputs
    }

    // MARK: Private RFC 3550 & PLC Algorithms

    private func updateRfc3550Jitter(arrivalUs: UInt64, captureUs: UInt64) {
        if let prevArrival = lastArrivalUs, let prevCapture = lastSenderCaptureUs {
            let arrivalDiffMs = Double(Int64(bitPattern: arrivalUs &- prevArrival)) / 1000.0
            let captureDiffMs = Double(Int64(bitPattern: captureUs &- prevCapture)) / 1000.0
            let transitDiff = abs(arrivalDiffMs - captureDiffMs)
            // Ignore pathological jump > 500ms (e.g. wakeup after long DTX pause)
            if transitDiff < 500.0 {
                jitterMs += (transitDiff - jitterMs) / 16.0
            }
        }
        lastArrivalUs = arrivalUs
        lastSenderCaptureUs = captureUs
    }

    private func updateAdaptiveTargetLevel() {
        let desired: Double
        if isWiredLink && jitterMs < 1.5 {
            desired = 10.0
        } else if jitterMs < 6.0 {
            let t = max(0.0, min(1.0, (jitterMs - 1.5) / 4.5))
            desired = 20.0 + t * 5.0 // 20..25ms
        } else {
            desired = min(60.0, 35.0 + (jitterMs - 6.0) * 2.5) // 35..60ms
        }

        // Fast climb on congestion, gentle decay on calm periods
        if desired > targetLevelMs {
            targetLevelMs = 0.7 * targetLevelMs + 0.3 * desired
        } else {
            targetLevelMs = 0.96 * targetLevelMs + 0.04 * desired
        }
    }

    /// 丢包隐藏（PLC）：
    /// - 1..3 包连续丢包：使用上一有效帧做汉宁窗半周期平滑衰减外推；
    /// - 4 包：极低尾音过渡归零；
    /// - >4 包：纯净 0.0 静音。
    private func generatePlcFrame(consecutiveLoss: Int) -> [Float] {
        let totalSamples = frameSamples * channels
        if consecutiveLoss > 4 {
            return Array(repeating: 0.0, count: totalSamples)
        }
        if consecutiveLoss == 4 {
            // Smooth final fade from residual to exact silence
            var out = Array(repeating: Float(0.0), count: totalSamples)
            let residualScale: Float = 0.12
            for f in 0..<frameSamples {
                let progress = Double(f + 1) / Double(frameSamples)
                let hann = Float(0.5 * (1.0 + cos(Double.pi * progress))) * residualScale
                let base = f * channels
                for c in 0..<channels {
                    out[base + c] = lastValidFrame[base + c] * hann
                }
            }
            return out
        }

        // Consecutive loss 1..3: Hann-windowed damped extrapolation
        var out = Array(repeating: Float(0.0), count: totalSamples)
        let startScale: Float
        let endScale: Float
        switch consecutiveLoss {
        case 1:
            startScale = 0.85
            endScale = 0.55
        case 2:
            startScale = 0.55
            endScale = 0.28
        default: // 3
            startScale = 0.28
            endScale = 0.12
        }

        for f in 0..<frameSamples {
            let progress = Double(f) / Double(max(1, frameSamples - 1))
            let hannBlend = Float(0.5 * (1.0 + cos(Double.pi * progress))) // 1 -> 0
            let gain = endScale + (startScale - endScale) * hannBlend
            let base = f * channels
            for c in 0..<channels {
                out[base + c] = lastValidFrame[base + c] * gain
            }
        }
        return out
    }

    private func applyWakeupFadeIn(_ samples: inout [Float]) {
        let fadeFrames = min(Self.dtxWakeupFadeInFrames, samples.count / channels)
        guard fadeFrames > 0 else { return }
        for f in 0..<fadeFrames {
            let progress = Double(f + 1) / Double(fadeFrames)
            let gain = Float(0.5 * (1.0 - cos(Double.pi * progress)))
            let base = f * channels
            for c in 0..<channels {
                samples[base + c] *= gain
            }
        }
    }

    private func normalizedFrame(_ samples: [Float]) -> [Float] {
        let expectedCount = frameSamples * channels
        if samples.count == expectedCount { return samples }
        var out = Array(repeating: Float(0.0), count: expectedCount)
        let copyCount = min(expectedCount, samples.count)
        for i in 0..<copyCount {
            out[i] = samples[i]
        }
        return out
    }

    private func earliestBufferedSeq(after base: UInt32) -> UInt32? {
        var best: UInt32?
        var bestDelta: Int32 = Int32.max
        for seq in reorderQueue.keys {
            let d = Int32(bitPattern: seq &- base)
            if d >= 0 && d < bestDelta {
                bestDelta = d
                best = seq
            }
        }
        return best
    }

    private func highestBufferedSeq(after base: UInt32) -> UInt32? {
        var best: UInt32?
        var bestDelta: Int32 = -1
        for seq in reorderQueue.keys {
            let d = Int32(bitPattern: seq &- base)
            if d >= 0 && d > bestDelta {
                bestDelta = d
                best = seq
            }
        }
        return best
    }
}

// MARK: - AudioUdpMediaEngine (Dual-Stack UDP 49530 + DTX + Subscription Gating + Receive Pipeline)

/// 独立跨机音频媒体面 UDP 引擎（§6.2–§6.3）：
/// - 双栈 POSIX UDP Socket（默认 `49530`，冲突自动顺延最多 16 个端口，`NET_SERVICE_TYPE_VO` + `IPTOS_LOWDELAY`）；
/// - 发送端按需订阅门控（无订阅者 0 字节发送）、立体声 5ms（240 样本 = 992B < 1280B MTU）/ 麦克风 10ms（480 样本 = 992B）、DTX 静音停发与 1000ms 32B 心跳；
/// - 接收端 `.userInteractive` 高优先级接收循环：校验 `MDA1` + 常量时间 `authTag64` + 512 包防重放 + 自适应抖动缓冲与 PLC → 写入每流 `LockFreeAudioRingBuffer`。
public final class AudioUdpMediaEngine {
    public static let defaultPort: UInt16 = PeerWireConstants.udpAudioMediaPort // 49530
    public static let maxPortProbeAttempts: Int = 16
    public static let systemAudioFrameSamples: Int = 240  // 5ms @ 48 kHz, 2ch => 992B
    public static let micAudioFrameSamples: Int = 480     // 10ms @ 48 kHz, 1ch => 992B
    public static let maxDatagramBytes: Int = 2048

    private final class ReceiveStreamState {
        let key: AudioStreamKey
        let jitterBuffer: AudioAdaptiveJitterBuffer
        var attachedRings: [ObjectIdentifier: LockFreeAudioRingBuffer]
        var primaryRingBuffer: LockFreeAudioRingBuffer?

        init(key: AudioStreamKey, isWiredLink: Bool, initialRing: LockFreeAudioRingBuffer? = nil) {
            self.key = key
            let channels = (key.streamKind == .hostSystemAudio) ? 2 : 1
            let frameSamples = (key.streamKind == .hostSystemAudio)
                ? AudioUdpMediaEngine.systemAudioFrameSamples
                : AudioUdpMediaEngine.micAudioFrameSamples
            self.jitterBuffer = AudioAdaptiveJitterBuffer(
                channels: channels,
                frameSamples: frameSamples,
                isWiredLink: isWiredLink
            )
            if let initialRing {
                self.attachedRings = [ObjectIdentifier(initialRing): initialRing]
                self.primaryRingBuffer = initialRing
            } else {
                self.attachedRings = [:]
                self.primaryRingBuffer = nil
            }
        }
    }

    public let localHostId: String
    public let localHostShortId: UInt32

    private let lock = NSLock()
    private var socketFd: Int32 = -1
    private var wakePipeReadFd: Int32 = -1
    private var wakePipeWriteFd: Int32 = -1
    private var isDualStackIPv6: Bool = false
    private var _boundPort: UInt16 = 0
    private var _isRunning: Bool = false

    private var receiveThread: Thread?
    private let stopFlag: UnsafeMutablePointer<Int32>

    // Sender state
    private var subscribers: [String: AudioUdpSubscriber] = [:]
    private var systemAudioSeq: UInt32 = 0
    private var micAudioSeq: UInt32 = 0
    private var systemDtx = AudioDtxDetector(
        silenceHoldFrames: 100,       // 500ms @ 5ms/frame
        fadeOutFrames: 3,
        heartbeatIntervalFrames: 200  // 1000ms @ 5ms/frame
    )
    private var micDtx = AudioDtxDetector(
        silenceHoldFrames: 50,        // 500ms @ 10ms/frame
        fadeOutFrames: 3,
        heartbeatIntervalFrames: 100  // 1000ms @ 10ms/frame
    )

    // Receiver state
    private var clockPeers = Set<String>()
    private var secureMedia: [String: RustMediaSession] = [:]
    private var secureSystemMediaRequiredButFailed = Set<String>()
    private var peerUdpEndpoints: [String: (ip: String, port: UInt16)] = [:]
    private var firstProbeLoggedPeers = Set<String>()
    private let probeLogThrottler = AudioLogThrottler()
    private var peersByShortId: [UInt32: AudioUdpPeerSession] = [:]
    private var receiveStreams: [AudioStreamKey: ReceiveStreamState] = [:]

    // Telemetry counters
    private var packetsSent: UInt64 = 0
    private var bytesSent: UInt64 = 0
    private var heartbeatsSent: UInt64 = 0
    private var packetsReceived: UInt64 = 0
    private var heartbeatsReceived: UInt64 = 0
    private var txMicPackets: UInt64 = 0
    private var rxMicPackets: UInt64 = 0
    private var droppedInvalidMagic: UInt64 = 0
    private var droppedUnknownPeer: UInt64 = 0
    private var droppedAuthFailures: UInt64 = 0
    private var droppedReplays: UInt64 = 0
    private var droppedProtocolErrors: UInt64 = 0
    private var plcFrames: UInt64 = 0
    private var _txSendErrors: UInt64 = 0
    private var firstSysTxLogged: Bool = false
    private var firstMicTxLogged: Bool = false
    private var firstSysRxLogged: Bool = false
    private var firstMicRxLogged: Bool = false

    // Optional observer callbacks (off RT audio callback thread)
    private var _onHeartbeatReceived: ((AudioStreamKey, UInt32) -> Void)?
    private var _onFrameDecoded: ((AudioStreamKey, UInt32, Int) -> Void)?
    private var _onMicFrameDecoded: ((AudioStreamKey, [Float]) -> Void)?
    private var _onVerifiedDatagramReceived: ((_ datagram: Data, _ sourceHostShortId: UInt32, _ streamKind: AudioStreamKind, _ arrivalMonotonicUs: Int64) -> Void)?
    private var _onRawMda2DatagramReceived: ((_ datagram: Data, _ sourceHostShortId: UInt32, _ arrivalMonotonicUs: Int64) -> Void)?
    private var _onUnknownPeerDatagram: ((_ sourceHostShortId: UInt32) -> Void)?

    public var txSendErrors: UInt64 {
        lock.lock()
        defer { lock.unlock() }
        return _txSendErrors
    }

    public var boundPort: UInt16 {
        lock.lock()
        defer { lock.unlock() }
        return _boundPort
    }

    public var isRunning: Bool {
        lock.lock()
        defer { lock.unlock() }
        return _isRunning
    }

    /// 线程安全只读属性：是否已与对端协商并激活 `mda2-aead-v1` 安全媒体会话。
    public var hasActiveSecureMedia: Bool {
        lock.lock()
        defer { lock.unlock() }
        return !secureMedia.isEmpty
    }

    public func hasActiveSecureMedia(forHostId hostId: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return secureMedia[hostId] != nil
    }

    /// 规范化 Darwin/KAME 内嵌到 `fe80::/10` 地址 `addr[2..3]` 的 IPv6 link-local scope ID：
    /// 提取大端 scope ID 至 `sin6_scope_id`（若原为 0）并将 `addr[2..3]` 清零，确保 `sendto` 不因内嵌 scope 失败。
    public static func normalizeKameIPv6Scope(in addr6: inout sockaddr_in6) {
        let (cleanAddr, embeddedScope) = LanScanner.clearEmbeddedIPv6Scope(in: addr6.sin6_addr)
        if embeddedScope != 0 {
            addr6.sin6_addr = cleanAddr
            if addr6.sin6_scope_id == 0 {
                addr6.sin6_scope_id = embeddedScope
            }
        }
    }

    public static func normalizeKameIPv6Scope(in storage: inout sockaddr_storage) {
        guard storage.ss_family == sa_family_t(AF_INET6) else { return }
        withUnsafeMutablePointer(to: &storage) { storagePtr in
            storagePtr.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { sin6Ptr in
                normalizeKameIPv6Scope(in: &sin6Ptr.pointee)
            }
        }
    }

    public var onHeartbeatReceived: ((AudioStreamKey, UInt32) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onHeartbeatReceived
        }
        set {
            lock.lock()
            _onHeartbeatReceived = newValue
            lock.unlock()
        }
    }

    public var onFrameDecoded: ((AudioStreamKey, UInt32, Int) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onFrameDecoded
        }
        set {
            lock.lock()
            _onFrameDecoded = newValue
            lock.unlock()
        }
    }

    public var onMicFrameDecoded: ((AudioStreamKey, [Float]) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onMicFrameDecoded
        }
        set {
            lock.lock()
            _onMicFrameDecoded = newValue
            lock.unlock()
        }
    }

    /// 非 RT 回调：已通过 HMAC 校验的 legacy `MDA1` 数据报（供 Rust `ingestRemotePacket` 消费）。
    public var onVerifiedDatagramReceived: ((_ datagram: Data, _ sourceHostShortId: UInt32, _ streamKind: AudioStreamKind, _ arrivalMonotonicUs: Int64) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onVerifiedDatagramReceived
        }
        set {
            lock.lock()
            _onVerifiedDatagramReceived = newValue
            lock.unlock()
        }
    }

    /// 非 RT 回调：接收到的 `MDA2` 同步音频数据报（供 Rust `ingestRemotePacket` 消费）。
    public var onRawMda2DatagramReceived: ((_ datagram: Data, _ sourceHostShortId: UInt32, _ arrivalMonotonicUs: Int64) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onRawMda2DatagramReceived
        }
        set {
            lock.lock()
            _onRawMda2DatagramReceived = newValue
            lock.unlock()
        }
    }

    /// 非 RT 回调：收到未登记对端 `sourceHostShortId` 的音频 UDP 包时触发，用于上层自愈补发 `0x40` 握手。
    public var onUnknownPeerDatagram: ((_ sourceHostShortId: UInt32) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onUnknownPeerDatagram
        }
        set {
            lock.lock()
            _onUnknownPeerDatagram = newValue
            lock.unlock()
        }
    }

    public init(localHostId: String, localHostShortId: UInt32? = nil) {
        self.localHostId = localHostId
        self.localHostShortId = localHostShortId ?? AudioHostShortId.derive(from: localHostId)
        self.stopFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
        self.stopFlag.initialize(to: 0)
    }

    deinit {
        stop()
        stopFlag.deinitialize(count: 1)
        stopFlag.deallocate()
    }

    // MARK: Socket Lifecycle

    /// 绑定双栈 UDP Socket（优先 `preferredPort`，若被占自动顺延最多 16 个端口）并启动高优先级接收线程。
    @discardableResult
    public func start(preferredPort: UInt16 = AudioUdpMediaEngine.defaultPort) throws -> UInt16 {
        let startNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        if _isRunning {
            let port = _boundPort
            lock.unlock()
            return port
        }
        lock.unlock()

        let fd: Int32
        let actualPort: UInt16
        let dualStack: Bool
        do {
            (fd, actualPort, dualStack) = try bindDualStackUdpSocket(
                preferredPort: preferredPort,
                maxAttempts: Self.maxPortProbeAttempts
            )
        } catch {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.error("udpEngine start failed preferredPort=\(preferredPort) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
            throw error
        }

        var pipeFds: [Int32] = [-1, -1]
        if Darwin.pipe(&pipeFds) == 0 {
            for pfd in pipeFds {
                let fl = Darwin.fcntl(pfd, F_GETFL, 0)
                if fl >= 0 { _ = Darwin.fcntl(pfd, F_SETFL, fl | O_NONBLOCK) }
                let fdFlags = Darwin.fcntl(pfd, F_GETFD, 0)
                if fdFlags >= 0 { _ = Darwin.fcntl(pfd, F_SETFD, fdFlags | FD_CLOEXEC) }
            }
        }

        lock.lock()
        socketFd = fd
        wakePipeReadFd = pipeFds[0]
        wakePipeWriteFd = pipeFds[1]
        _boundPort = actualPort
        isDualStackIPv6 = dualStack
        _isRunning = true
        firstSysTxLogged = false
        firstMicTxLogged = false
        firstSysRxLogged = false
        firstMicRxLogged = false
        stopFlag.pointee = 0
        OSMemoryBarrier()

        let wakeReadFd = pipeFds[0]
        let thread = Thread { [weak self] in
            self?.receiveLoop(fd: fd, wakeReadFd: wakeReadFd)
        }
        thread.name = "com.midisplay.audio-udp-rx.\(actualPort)"
        thread.qualityOfService = .userInteractive
        receiveThread = thread
        lock.unlock()

        thread.start()
        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
        AudioDiagnosticsLog.info("udpEngine start ok port=\(actualPort) dualStack=\(dualStack) elapsed=\(ms)ms")
        return actualPort
    }

    public func stop() {
        let startNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        guard _isRunning || socketFd >= 0 || wakePipeReadFd >= 0 || wakePipeWriteFd >= 0 else {
            lock.unlock()
            return
        }
        _isRunning = false
        stopFlag.pointee = 1
        OSMemoryBarrier()
        let fd = socketFd
        socketFd = -1
        let wakeRead = wakePipeReadFd
        let wakeWrite = wakePipeWriteFd
        wakePipeReadFd = -1
        wakePipeWriteFd = -1
        let prevPort = _boundPort
        _boundPort = 0
        let thread = receiveThread
        receiveThread = nil
        lock.unlock()

        if wakeWrite >= 0 {
            var wakeByte: UInt8 = 1
            _ = Darwin.write(wakeWrite, &wakeByte, 1)
        }

        if fd >= 0 {
            Darwin.shutdown(fd, SHUT_RDWR)
            Darwin.close(fd)
        }

        if let thread {
            let deadline = Date().addingTimeInterval(0.3)
            while !thread.isFinished && Date() < deadline {
                usleep(2_000)
            }
        }

        if wakeWrite >= 0 {
            Darwin.close(wakeWrite)
        }
        if wakeRead >= 0 {
            Darwin.close(wakeRead)
        }
        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
        AudioDiagnosticsLog.info("udpEngine stop ok prevPort=\(prevPort) elapsed=\(ms)ms")
    }

    // MARK: Peer & Subscription Management

    public func upsertSubscriber(_ subscriber: AudioUdpSubscriber) throws {
        guard subscriber.sessionKey.count == AudioMediaWireCodec.sessionKeyByteCount else {
            throw AudioUdpMediaError.invalidSessionKey(subscriber.sessionKey.count)
        }
        lock.lock()
        subscribers[subscriber.hostId] = subscriber
        lock.unlock()
    }

    public func removeSubscriber(hostId: String) {
        lock.lock()
        subscribers.removeValue(forKey: hostId)
        lock.unlock()
    }

    public func updatePeerUdpEndpoint(hostId: String, ip: String, port: UInt16) {
        let trimmedIp = ip.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !hostId.isEmpty, !trimmedIp.isEmpty, port > 0 else { return }
        lock.lock()
        peerUdpEndpoints[hostId] = (ip: trimmedIp, port: port)
        lock.unlock()
    }

    public func registerPeerSession(
        _ session: AudioUdpPeerSession,
        secureLocalKey: Data? = nil,
        peerPublicHex: String? = nil,
        syncClock: Bool = false,
        peerIp: String? = nil,
        peerPort: UInt16? = nil
    ) throws {
        guard session.sessionKey.count == AudioMediaWireCodec.sessionKeyByteCount else {
            throw AudioUdpMediaError.invalidSessionKey(session.sessionKey.count)
        }
        let trimmedPeerIp = peerIp?.trimmingCharacters(in: .whitespacesAndNewlines)
        var secureInitFailed = false
        lock.lock()
        if let local = secureLocalKey, let publicHex = peerPublicHex {
            let existing = secureMedia[session.hostId]
            if existing?.local != local || existing?.remote != session.sessionKey || existing?.publicHex != publicHex {
                if let media = RustMediaSession(local: local, remote: session.sessionKey, publicHex: publicHex) {
                    secureMedia[session.hostId] = media
                    secureSystemMediaRequiredButFailed.remove(session.hostId)
                } else {
                    secureMedia.removeValue(forKey: session.hostId)
                    secureSystemMediaRequiredButFailed.insert(session.hostId)
                    secureInitFailed = true
                }
            } else {
                secureSystemMediaRequiredButFailed.remove(session.hostId)
            }
        } else {
            secureMedia.removeValue(forKey: session.hostId)
            secureSystemMediaRequiredButFailed.remove(session.hostId)
        }
        if syncClock { clockPeers.insert(session.hostId) } else { clockPeers.remove(session.hostId) }
        if let trimmedPeerIp, !trimmedPeerIp.isEmpty, let peerPort, peerPort > 0 {
            peerUdpEndpoints[session.hostId] = (ip: trimmedPeerIp, port: peerPort)
        }
        peersByShortId[session.hostShortId] = session
        for (key, state) in receiveStreams where key.sourceHostShortId == session.hostShortId {
            state.jitterBuffer.isWiredLink = session.isWiredLink
        }
        lock.unlock()
        if secureInitFailed {
            AudioDiagnosticsLog.throttledWarn(key: "udp::secureMediaInitFailed::\(session.hostId)") { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return String(
                    format: "udpEngine secure media init failed hostId=%@ shortId=0x%08X; keeping MDA1 mic, blocking system audio%@",
                    session.hostId, session.hostShortId, suffix
                )
            }
        }
    }

    public func unregisterPeerSession(hostShortId: UInt32) {
        var removedHostId: String?
        lock.lock()
        if let old = peersByShortId.removeValue(forKey: hostShortId) {
            removedHostId = old.hostId
            secureMedia.removeValue(forKey: old.hostId)
            secureSystemMediaRequiredButFailed.remove(old.hostId)
            clockPeers.remove(old.hostId)
            peerUdpEndpoints.removeValue(forKey: old.hostId)
            firstProbeLoggedPeers.remove(old.hostId)
        }
        receiveStreams = receiveStreams.filter { $0.key.sourceHostShortId != hostShortId }
        lock.unlock()
        if let removedHostId {
            probeLogThrottler.reset(key: "probe::\(removedHostId)")
        }
    }

    /// 为某远端音频流添加一个无锁接收环形缓冲区（支持多 Sink / AEC3 参考流并发扇出）。
    @discardableResult
    public func addReceiveRingBuffer(
        _ ringBuffer: LockFreeAudioRingBuffer,
        for key: AudioStreamKey
    ) -> LockFreeAudioRingBuffer {
        lock.lock()
        defer { lock.unlock() }
        let id = ObjectIdentifier(ringBuffer)
        if let existing = receiveStreams[key] {
            existing.attachedRings[id] = ringBuffer
            if existing.primaryRingBuffer == nil {
                existing.primaryRingBuffer = ringBuffer
            }
            return ringBuffer
        }
        let wired = peersByShortId[key.sourceHostShortId]?.isWiredLink ?? true
        let state = ReceiveStreamState(key: key, isWiredLink: wired, initialRing: ringBuffer)
        receiveStreams[key] = state
        return ringBuffer
    }

    /// 移除指定远端音频流上的某个已挂载接收环形缓冲区（销毁 Sink / 退出 AEC3 时防泄漏）。
    public func removeReceiveRingBuffer(
        _ ringBuffer: LockFreeAudioRingBuffer,
        for key: AudioStreamKey
    ) {
        lock.lock()
        defer { lock.unlock() }
        guard let existing = receiveStreams[key] else { return }
        let id = ObjectIdentifier(ringBuffer)
        existing.attachedRings.removeValue(forKey: id)
        if let primary = existing.primaryRingBuffer, ObjectIdentifier(primary) == id {
            existing.primaryRingBuffer = existing.attachedRings.values.first
        }
    }

    /// 从所有远端音频流中移除指定接收环形缓冲区。
    public func removeReceiveRingBuffer(_ ringBuffer: LockFreeAudioRingBuffer) {
        lock.lock()
        defer { lock.unlock() }
        let id = ObjectIdentifier(ringBuffer)
        for state in receiveStreams.values {
            state.attachedRings.removeValue(forKey: id)
            if let primary = state.primaryRingBuffer, ObjectIdentifier(primary) == id {
                state.primaryRingBuffer = state.attachedRings.values.first
            }
        }
    }

    /// 绑定或获取某远端音频流的无锁接收环形缓冲区（向后兼容入口，等价于 `addReceiveRingBuffer`）。
    @discardableResult
    public func attachReceiveRingBuffer(
        _ ringBuffer: LockFreeAudioRingBuffer,
        for key: AudioStreamKey
    ) -> LockFreeAudioRingBuffer {
        addReceiveRingBuffer(ringBuffer, for: key)
    }

    public func receiveRingBuffer(for key: AudioStreamKey) -> LockFreeAudioRingBuffer {
        lock.lock()
        defer { lock.unlock() }
        if let existing = receiveStreams[key] {
            if let primary = existing.primaryRingBuffer {
                return primary
            }
            if let anyRing = existing.attachedRings.values.first {
                existing.primaryRingBuffer = anyRing
                return anyRing
            }
            let channels = (key.streamKind == .hostSystemAudio) ? 2 : 1
            let ring = LockFreeAudioRingBuffer(requestedFrameCapacity: 8192, channels: channels, sampleRate: 48_000.0)
            existing.attachedRings[ObjectIdentifier(ring)] = ring
            existing.primaryRingBuffer = ring
            return ring
        }
        let channels = (key.streamKind == .hostSystemAudio) ? 2 : 1
        let ring = LockFreeAudioRingBuffer(requestedFrameCapacity: 8192, channels: channels, sampleRate: 48_000.0)
        let wired = peersByShortId[key.sourceHostShortId]?.isWiredLink ?? true
        receiveStreams[key] = ReceiveStreamState(key: key, isWiredLink: wired, initialRing: ring)
        return ring
    }

    public func resetDtxDetectors() {
        lock.lock()
        systemDtx.reset()
        micDtx.reset()
        lock.unlock()
    }

    // MARK: Sender Path (Subscription-Gated + MTU-Safe 992B Frames + DTX)

    /// 发送 5ms（240 样本）立体声系统音源帧。若当前无任何订阅者开启 `wantSystemAudio`，直接返回 0（0 字节发送）。
    @discardableResult
    public func sendSystemAudioFrame(
        interleavedStereo240: [Float],
        captureMonotonicUs: UInt64 = AudioMonotonicClock.nowMicros()
    ) -> Int {
        guard interleavedStereo240.count == Self.systemAudioFrameSamples * 2 else {
            return 0
        }
        return sendFrameInternal(
            streamKind: .hostSystemAudio,
            channels: 2,
            frameSamples: Self.systemAudioFrameSamples,
            samples: interleavedStereo240,
            captureMonotonicUs: captureMonotonicUs
        )
    }

    /// 发送 10ms（480 样本）单声道麦克风帧。若当前无任何订阅者开启 `wantActiveMic`，直接返回 0（0 字节发送）。
    @discardableResult
    public func sendActiveMicFrame(
        mono480: [Float],
        captureMonotonicUs: UInt64 = AudioMonotonicClock.nowMicros()
    ) -> Int {
        guard mono480.count == Self.micAudioFrameSamples else {
            return 0
        }
        return sendFrameInternal(
            streamKind: .globalActiveMic,
            channels: 1,
            frameSamples: Self.micAudioFrameSamples,
            samples: mono480,
            captureMonotonicUs: captureMonotonicUs
        )
    }

    /// 构造已加密鉴权的 100 字节 `MDA2 0xfe` 主动探针/NAT 打洞数据报（无锁线程安全，独立 0xfe 序号域）。
    public static func makeSignedMediaProbe(
        session: RustMediaSession,
        localHostId: String,
        localHostShortId: UInt32,
        osTier: UInt8 = 0
    ) -> Data? {
        let canonicalId = RustAudioSyncRuntime.canonicalizeHostId(localHostId)
        let idBytes = Array(canonicalId.utf8)
        guard idBytes.count == 36, localHostShortId != 0, osTier <= 3 else {
            return nil
        }
        var out = Data(count: 100)
        let rc: Int32 = idBytes.withUnsafeBufferPointer { idBuf in
            out.withUnsafeMutableBytes { outRaw in
                guard let outBase = outRaw.bindMemory(to: UInt8.self).baseAddress else { return -1 }
                return md_media_make_probe(session.handle, idBuf.baseAddress, localHostShortId, osTier, outBase)
            }
        }
        return rc == 0 ? out : nil
    }

    /// 向指定安全对端发送一枚 `MDA2 0xfe` 主动打洞探针（复用已绑定 49530 Socket，锁外构包与发包）。
    @discardableResult
    public func sendMediaProbe(toHostId hostId: String) -> Bool {
        let fd: Int32
        let dualStack: Bool
        let media: RustMediaSession
        let target: (ip: String, port: UInt16)
        let host = localHostId
        let shortId = localHostShortId

        lock.lock()
        guard _isRunning, socketFd >= 0,
              let resolvedMedia = secureMedia[hostId],
              let resolvedTarget = peerUdpEndpoints[hostId] ?? subscribers[hostId].map({ (ip: $0.ip, port: $0.port) }) else {
            lock.unlock()
            return false
        }
        fd = socketFd
        dualStack = isDualStackIPv6
        media = resolvedMedia
        target = resolvedTarget
        lock.unlock()

        guard let probeData = Self.makeSignedMediaProbe(
            session: media,
            localHostId: host,
            localHostShortId: shortId,
            osTier: 0
        ) else {
            return false
        }

        let ok = sendBytes(fd: fd, dualStackIPv6: dualStack, data: probeData, ip: target.ip, port: target.port)
        if ok {
            logProbeSent(hostId: hostId, ip: target.ip, port: target.port)
        }
        return ok
    }

    /// 向当前全部具备安全会话与有效 UDP 端点的对端各发送一枚 `MDA2 0xfe` 保活/打洞探针，返回成功发送枚数。
    @discardableResult
    public func sendMediaProbesToAllSecurePeers() -> Int {
        let fd: Int32
        let dualStack: Bool
        let host = localHostId
        let shortId = localHostShortId
        var targets: [(hostId: String, media: RustMediaSession, ip: String, port: UInt16)] = []

        lock.lock()
        guard _isRunning, socketFd >= 0 else {
            lock.unlock()
            return 0
        }
        fd = socketFd
        dualStack = isDualStackIPv6
        targets.reserveCapacity(secureMedia.count)
        for (hostId, media) in secureMedia {
            if let ep = peerUdpEndpoints[hostId] {
                targets.append((hostId: hostId, media: media, ip: ep.ip, port: ep.port))
            } else if let sub = subscribers[hostId] {
                targets.append((hostId: hostId, media: media, ip: sub.ip, port: sub.port))
            }
        }
        lock.unlock()

        var sentCount = 0
        for item in targets {
            guard let probeData = Self.makeSignedMediaProbe(
                session: item.media,
                localHostId: host,
                localHostShortId: shortId,
                osTier: 0
            ) else {
                continue
            }
            if sendBytes(fd: fd, dualStackIPv6: dualStack, data: probeData, ip: item.ip, port: item.port) {
                sentCount += 1
                logProbeSent(hostId: item.hostId, ip: item.ip, port: item.port)
            }
        }
        return sentCount
    }

    private func logProbeSent(hostId: String, ip: String, port: UInt16) {
        lock.lock()
        let isFirst = firstProbeLoggedPeers.insert(hostId).inserted
        lock.unlock()
        if isFirst {
            AudioDiagnosticsLog.info("udpEngine sent initial 0xfe media probe hostId=\(hostId) target=\(ip):\(port)")
            _ = probeLogThrottler.evaluate(key: "probe::\(hostId)", minInterval: 60.0)
        } else {
            let decision = probeLogThrottler.evaluate(key: "probe::\(hostId)", minInterval: 60.0)
            if decision.shouldEmit {
                let suffix = decision.suppressedCount > 0 ? " (suppressed \(decision.suppressedCount) repeats)" : ""
                AudioDiagnosticsLog.info("udpEngine sent 0xfe media probe hostId=\(hostId) target=\(ip):\(port)\(suffix)")
            }
        }
    }

    /// 非 M2 路径打开 MDA2 数据报：验签成功后对 `0xfe` 探针返回 `0`（安静吸收，不交付音频），对音频包返回 `1`。
    internal static func openNonM2MediaPacket(media: RustMediaSession, datagram: inout Data) -> Int32 {
        datagram.withUnsafeMutableBytes { bytes -> Int32 in
            let ptr = bytes.bindMemory(to: UInt8.self).baseAddress
            let rc = md_media_packet(media.handle, ptr, bytes.count, 0)
            if rc == 0 && bytes.count >= 6 && bytes[5] == 0xFE {
                return 0
            }
            return rc == 0 ? 1 : rc
        }
    }

    /// 向指定目标发送原始 UDP 数据报（仅用于测试或自定义探测）。
    @discardableResult
    public func sendRawDatagram(_ data: Data, toIp ip: String, port: UInt16) -> Bool {
        lock.lock()
        let fd = socketFd
        let dualStack = isDualStackIPv6
        lock.unlock()
        guard fd >= 0 else { return false }
        return sendBytes(fd: fd, dualStackIPv6: dualStack, data: data, ip: ip, port: port)
    }

    var needsLegacySystemAudio: Bool {
        lock.lock()
        defer { lock.unlock() }
        return subscribers.values.contains {
            $0.wantSystemAudio
                && $0.allowLegacySystemAudioFallback
                && secureMedia[$0.hostId] == nil
                && !secureSystemMediaRequiredButFailed.contains($0.hostId)
        }
    }

    /// 向当前订阅了系统音频的远端节点发送 `MDA2` 数据报（零订阅时 0 字节发送）。
    @discardableResult
    public func sendSystemMda2Datagrams(_ datagrams: [Data]) -> Int {
        guard !datagrams.isEmpty else { return 0 }
        lock.lock()
        let fd = socketFd
        let dualStack = isDualStackIPv6
        guard _isRunning, fd >= 0 else {
            lock.unlock()
            return 0
        }
        let targets = subscribers.values.compactMap { sub -> (AudioUdpSubscriber, RustMediaSession)? in
            guard sub.wantSystemAudio, let media = secureMedia[sub.hostId] else { return nil }
            return (sub, media)
        }
        lock.unlock()
        guard !targets.isEmpty else { return 0 }

        var sentCount = 0
        var dtxSentCount = 0
        var sentBytesTotal: UInt64 = 0
        for datagram in datagrams where datagram.count >= 40 {
            let seq = md_media_next_sequence()
            guard seq != 0 else { break }
            let isDtx = ((datagram[4] >> 5) & 0x01) != 0
            // Hello uses the native short ID, while the capture runtime hashes a canonical UUID.
            var wire = datagram
            withUnsafeBytes(of: localHostShortId.bigEndian) { wire.replaceSubrange(8..<12, with: $0) }
            for (sub, media) in targets {
                guard let sealed = media.process(wire, sequence: seq) else { continue }
                if sendBytes(fd: fd, dualStackIPv6: dualStack, data: sealed, ip: sub.ip, port: sub.port) {
                    sentCount += 1
                    if isDtx {
                        dtxSentCount += 1
                    }
                    sentBytesTotal &+= UInt64(datagram.count)
                }
            }
        }
        if sentCount > 0 {
            lock.lock()
            packetsSent &+= UInt64(sentCount)
            if dtxSentCount > 0 {
                heartbeatsSent &+= UInt64(dtxSentCount)
            }
            bytesSent &+= sentBytesTotal
            lock.unlock()
        }
        return sentCount
    }

    private func sendFrameInternal(
        streamKind: AudioStreamKind,
        channels: UInt8,
        frameSamples: Int,
        samples: [Float],
        captureMonotonicUs: UInt64
    ) -> Int {
        let fd: Int32
        let dualStack: Bool
        let targets: [AudioUdpSubscriber]
        let action: AudioDtxAction
        let seq: UInt32

        lock.lock()
        fd = socketFd
        dualStack = isDualStackIPv6
        guard _isRunning, fd >= 0 else {
            lock.unlock()
            return 0
        }

        targets = subscribers.values.filter { sub in
            switch streamKind {
            case .hostSystemAudio:
                return sub.wantSystemAudio
                    && sub.allowLegacySystemAudioFallback
                    && secureMedia[sub.hostId] == nil
                    && !secureSystemMediaRequiredButFailed.contains(sub.hostId)
            case .globalActiveMic:
                return sub.wantActiveMic
            }
        }
        // Strict on-demand subscription gating: 0 bytes sent when no active subscriber
        guard !targets.isEmpty else {
            lock.unlock()
            return 0
        }

        if streamKind == .hostSystemAudio {
            action = systemDtx.processFrame(samples: samples)
        } else {
            action = micDtx.processFrame(samples: samples)
        }

        if action == .suppress {
            lock.unlock()
            return 0
        }

        if streamKind == .hostSystemAudio {
            systemAudioSeq &+= 1
            seq = systemAudioSeq
        } else {
            micAudioSeq &+= 1
            seq = micAudioSeq
        }
        lock.unlock()

        var payloadSamples = samples
        var isHeartbeat = false
        switch action {
        case .sendAudio:
            break
        case .sendFadeOut(let idx, let total):
            AudioDtxDetector.applyCosineFadeOut(
                samples: &payloadSamples,
                channels: Int(channels),
                frameIndex: idx,
                totalFadeFrames: total
            )
        case .sendHeartbeat:
            isHeartbeat = true
        case .suppress:
            return 0
        }

        let header = AudioUdpFrameHeader(
            version: AudioUdpFrameHeader.currentVersion,
            isDtxHeartbeat: isHeartbeat,
            isEncrypted: false,
            channels: channels,
            codec: .pcm16Le48k,
            streamKind: streamKind,
            frameSamples: UInt16(frameSamples),
            sourceHostShortId: localHostShortId,
            seq: seq,
            captureMonotonicUs: captureMonotonicUs
        )

        var sentDatagrams = 0
        var sentBytesTotal: UInt64 = 0
        var firstTxPeerId: String?
        for sub in targets {
            let datagram: Data
            do {
                if isHeartbeat {
                    datagram = try AudioMediaWireCodec.encode(
                        header: header,
                        payload: Data(),
                        sessionKey: sub.sessionKey
                    )
                } else {
                    datagram = try AudioMediaWireCodec.encodeFloat32AsPcm16(
                        header: header,
                        samples: payloadSamples,
                        sessionKey: sub.sessionKey
                    )
                }
            } catch {
                continue
            }

            if sendBytes(fd: fd, dualStackIPv6: dualStack, data: datagram, ip: sub.ip, port: sub.port) {
                sentDatagrams += 1
                sentBytesTotal &+= UInt64(datagram.count)
                if firstTxPeerId == nil {
                    firstTxPeerId = sub.hostId
                }
            }
        }

        if sentDatagrams > 0 {
            var shouldLogFirstTx = false
            lock.lock()
            packetsSent &+= UInt64(sentDatagrams)
            bytesSent &+= sentBytesTotal
            if streamKind == .globalActiveMic {
                txMicPackets &+= UInt64(sentDatagrams)
            }
            if isHeartbeat {
                heartbeatsSent &+= UInt64(sentDatagrams)
            } else {
                switch streamKind {
                case .hostSystemAudio:
                    if !firstSysTxLogged {
                        firstSysTxLogged = true
                        shouldLogFirstTx = true
                    }
                case .globalActiveMic:
                    if !firstMicTxLogged {
                        firstMicTxLogged = true
                        shouldLogFirstTx = true
                    }
                }
            }
            lock.unlock()
            if shouldLogFirstTx {
                AudioDiagnosticsLog.info(
                    "udp first TX peer=\(firstTxPeerId ?? "unknown") stream=\(streamKind) seq=\(seq) frames=\(frameSamples)"
                )
            }
        }
        return sentDatagrams
    }

    // MARK: Telemetry & Diagnostics (§6.1 0x46)

    public func metricsSnapshot() -> AudioUdpEngineMetrics {
        lock.lock()
        defer { lock.unlock() }
        return AudioUdpEngineMetrics(
            packetsSent: packetsSent,
            bytesSent: bytesSent,
            heartbeatsSent: heartbeatsSent,
            packetsReceived: packetsReceived,
            heartbeatsReceived: heartbeatsReceived,
            droppedInvalidMagic: droppedInvalidMagic,
            droppedUnknownPeer: droppedUnknownPeer,
            droppedAuthFailures: droppedAuthFailures,
            droppedReplays: droppedReplays,
            droppedProtocolErrors: droppedProtocolErrors,
            txSendErrors: _txSendErrors,
            txMicPackets: txMicPackets,
            rxMicPackets: rxMicPackets
        )
    }

    public func telemetrySnapshot() -> AudioUdpTelemetrySnapshot {
        lock.lock()
        defer { lock.unlock() }
        let maxJitterMs = receiveStreams.values.map { $0.jitterBuffer.jitterMs }.max() ?? 0.0
        return AudioUdpTelemetrySnapshot(
            boundPort: _boundPort,
            txPackets: packetsSent,
            rxPackets: packetsReceived,
            txDtxHeartbeats: heartbeatsSent,
            rxAuthDrops: droppedAuthFailures,
            rxUnknownPeerDrops: droppedUnknownPeer,
            plcFrames: plcFrames,
            jitterMs: maxJitterMs,
            txMicPackets: txMicPackets,
            rxMicPackets: rxMicPackets
        )
    }

    public func makeDiagnosticStats(
        for key: AudioStreamKey? = nil,
        asrcRatioPpm: Double = 0.0,
        aecDelayMs: Int = 0,
        aecErleDb: Double = 0.0
    ) -> AudioDiagnosticStatsPacket {
        lock.lock()
        defer { lock.unlock() }

        let targetStream: ReceiveStreamState?
        if let key {
            targetStream = receiveStreams[key]
        } else {
            targetStream = receiveStreams.values.first
        }

        let ringLevelMs = targetStream?.primaryRingBuffer?.levelMs
            ?? targetStream?.attachedRings.values.first?.levelMs
            ?? 0.0

        return AudioDiagnosticStatsPacket(
            hostId: localHostId,
            jitterMs: targetStream?.jitterBuffer.jitterMs ?? 0.0,
            packetLossPermille: targetStream?.jitterBuffer.packetLossPermille ?? 0,
            asrcRatioPpm: asrcRatioPpm,
            ringLevelMs: ringLevelMs,
            aecDelayMs: aecDelayMs,
            aecErleDb: aecErleDb
        )
    }

    // MARK: High-Priority Receive Loop

    private func cleanupAfterAbnormalReceiveLoopExit(exitingFd: Int32, exitingWakeReadFd: Int32) {
        var fdToClose: Int32 = -1
        var wakeReadToClose: Int32 = -1
        var wakeWriteToClose: Int32 = -1

        lock.lock()
        if socketFd == exitingFd {
            _isRunning = false
            _boundPort = 0
            stopFlag.pointee = 1
            OSMemoryBarrier()
            fdToClose = socketFd
            socketFd = -1
            if wakePipeReadFd == exitingWakeReadFd {
                wakeReadToClose = wakePipeReadFd
                wakePipeReadFd = -1
                wakeWriteToClose = wakePipeWriteFd
                wakePipeWriteFd = -1
            }
            if receiveThread === Thread.current {
                receiveThread = nil
            }
        }
        lock.unlock()

        if fdToClose >= 0 {
            Darwin.shutdown(fdToClose, SHUT_RDWR)
            Darwin.close(fdToClose)
        }
        if wakeWriteToClose >= 0 {
            Darwin.close(wakeWriteToClose)
        }
        if wakeReadToClose >= 0 {
            Darwin.close(wakeReadToClose)
        }
    }

    private func receiveLoop(fd: Int32, wakeReadFd: Int32) {
        let id = RustAudioSyncRuntime.canonicalizeHostId(localHostId)
        let clock = Array(id.utf8).withUnsafeBufferPointer {
            md_media_clock_create($0.baseAddress, localHostShortId, 0)
        }
        var abnormalExit = false
        defer {
            md_media_clock_destroy(clock)
            if abnormalExit {
                cleanupAfterAbnormalReceiveLoopExit(exitingFd: fd, exitingWakeReadFd: wakeReadFd)
            }
        }
        var recvBuf = [UInt8](repeating: 0, count: Self.maxDatagramBytes)
        var wakeDrainBuf = [UInt8](repeating: 0, count: 64)
        var pfds: [pollfd] = wakeReadFd >= 0
            ? [
                pollfd(fd: fd, events: Int16(POLLIN), revents: 0),
                pollfd(fd: wakeReadFd, events: Int16(POLLIN), revents: 0),
            ]
            : [pollfd(fd: fd, events: Int16(POLLIN), revents: 0)]
        let timeoutMs: Int32 = wakeReadFd >= 0 ? -1 : 15

        while true {
            OSMemoryBarrier()
            if stopFlag.pointee != 0 {
                break
            }

            pfds[0].revents = 0
            if pfds.count > 1 {
                pfds[1].revents = 0
            }
            let pollRc = Darwin.poll(&pfds, nfds_t(pfds.count), timeoutMs)
            if pollRc <= 0 {
                if pollRc < 0 && errno != EINTR {
                    let pollErr = errno
                    OSMemoryBarrier()
                    if stopFlag.pointee == 0 {
                        let errDesc = String(cString: strerror(pollErr))
                        AudioDiagnosticsLog.warn(
                            "udpEngine receiveLoop poll failed errno=\(pollErr)(\(errDesc)); tearing down for self-heal"
                        )
                        abnormalExit = true
                    }
                    break
                }
                continue
            }
            if pfds.count > 1 && (pfds[1].revents & Int16(POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0 {
                if (pfds[1].revents & Int16(POLLIN)) != 0 {
                    while Darwin.read(wakeReadFd, &wakeDrainBuf, wakeDrainBuf.count) > 0 {}
                }
                OSMemoryBarrier()
                if stopFlag.pointee != 0 {
                    break
                }
            }
            if (pfds[0].revents & Int16(POLLNVAL | POLLERR | POLLHUP)) != 0 {
                OSMemoryBarrier()
                if stopFlag.pointee == 0 {
                    var sockErr: Int32 = 0
                    var sockErrLen = socklen_t(MemoryLayout<Int32>.size)
                    _ = Darwin.getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &sockErrLen)
                    let errDesc = sockErr != 0 ? String(cString: strerror(sockErr)) : "none"
                    AudioDiagnosticsLog.warn(
                        "udpEngine receiveLoop socket poll error revents=0x\(String(UInt16(bitPattern: pfds[0].revents), radix: 16)) so_error=\(sockErr)(\(errDesc)); tearing down for self-heal"
                    )
                    abnormalExit = true
                }
                break
            }
            guard (pfds[0].revents & Int16(POLLIN)) != 0 else { continue }

            while true {
                OSMemoryBarrier()
                if stopFlag.pointee != 0 {
                    return
                }
                var srcAddr = sockaddr_storage()
                var addrLen = socklen_t(MemoryLayout<sockaddr_storage>.size)
                let bytesRead = recvBuf.withUnsafeMutableBytes { rawBuf -> ssize_t in
                    guard let base = rawBuf.baseAddress else { return -1 }
                    return withUnsafeMutablePointer(to: &srcAddr) { saPtr in
                        saPtr.withMemoryRebound(to: sockaddr.self, capacity: 1) { rebound in
                            Darwin.recvfrom(fd, base, rawBuf.count, 0, rebound, &addrLen)
                        }
                    }
                }
                if bytesRead <= 0 {
                    break
                }

                let datagram = Data(recvBuf[0..<Int(bytesRead)])
                handleIncomingDatagram(datagram, arrivalUs: AudioMonotonicClock.nowMicros(), clock: clock) { buffer in
                    var replyAddr = srcAddr
                    Self.normalizeKameIPv6Scope(in: &replyAddr)
                    let sent = withUnsafePointer(to: &replyAddr) { address in
                        address.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                            Darwin.sendto(fd, buffer.baseAddress, buffer.count, 0, $0, addrLen)
                        }
                    }
                    if sent < 0 {
                        let err = errno
                        let errDesc = String(cString: strerror(err))
                        AudioDiagnosticsLog.throttledWarn(
                            key: "udp::rx::clockReplySendto::\(err)",
                            minInterval: 15.0
                        ) { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return "udpEngine M2 clock reply sendto failed errno=\(err)(\(errDesc)) bytes=\(buffer.count)\(suffix)"
                        }
                    }
                }
            }
        }
    }

    private func handleIncomingDatagram(_ datagram: Data, arrivalUs: UInt64, clock: OpaquePointer?,
                                        reply: (UnsafeMutableBufferPointer<UInt8>) -> Void) {
        guard datagram.count >= AudioUdpFrameHeader.byteCount else {
            lock.lock()
            droppedInvalidMagic &+= 1
            lock.unlock()
            return
        }

        // Fast magic check before full decode/HMAC: support MDA2 pass-through to Rust engine
        if datagram.count >= 40,
           datagram[0] == 0x4D,
           datagram[1] == 0x44,
           datagram[2] == 0x41,
           datagram[3] == 0x32 {
            let sourceShortId = (UInt32(datagram[8]) << 24)
                | (UInt32(datagram[9]) << 16)
                | (UInt32(datagram[10]) << 8)
                | UInt32(datagram[11])
            lock.lock()
            let knownPeer = peersByShortId[sourceShortId]
            let mda2Cb = _onRawMda2DatagramReceived
            let unknownCb = _onUnknownPeerDatagram
            let syncClock = knownPeer.map { clockPeers.contains($0.hostId) } ?? false
            let media = knownPeer.flatMap { secureMedia[$0.hostId] }
            if knownPeer == nil {
                droppedUnknownPeer &+= 1
            } else if media == nil {
                droppedAuthFailures &+= 1
            }
            lock.unlock()
            guard let knownPeer else {
                unknownCb?(sourceShortId)
                return
            }
            guard let media else { return }
            var plain = datagram
            let status: Int32
            if !syncClock {
                status = Self.openNonM2MediaPacket(media: media, datagram: &plain)
            } else {
                status = plain.withUnsafeMutableBytes { bytes -> Int32 in
                    let ptr = bytes.bindMemory(to: UInt8.self).baseAddress
                    return withUnsafeTemporaryAllocation(of: UInt8.self, capacity: 100) { buffer in
                        let result = md_media_receive(clock, media.handle, ptr, bytes.count, Int64(arrivalUs), buffer.baseAddress)
                        if result >= 0 && result & 2 != 0 { reply(buffer) }
                        return result
                    }
                }
            }
            switch AudioMda2ReceiveDisposition.classify(status: status) {
            case .accepted(let deliverAudio):
                guard deliverAudio, let mda2Cb else { return }
                lock.lock()
                packetsReceived &+= 1
                lock.unlock()
                mda2Cb(plain, sourceShortId, Int64(arrivalUs))
            case .authFailure:
                lock.lock()
                droppedAuthFailures &+= 1
                let count = droppedAuthFailures
                lock.unlock()
                AudioDiagnosticsLog.throttledWarn(
                    key: "udp::drop::mda2AuthFailed::\(knownPeer.hostId)",
                    minInterval: 15.0
                ) { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return String(
                        format: "udpEngine MDA2 auth_failed hostId=%@ shortId=0x%08X totalAuthDrops=%llu%@",
                        knownPeer.hostId, sourceShortId, count, suffix
                    )
                }
            case .protocolError(let errStatus):
                lock.lock()
                droppedProtocolErrors &+= 1
                let count = droppedProtocolErrors
                lock.unlock()
                AudioDiagnosticsLog.throttledWarn(
                    key: "udp::drop::mda2ProtocolErr::\(knownPeer.hostId)::\(errStatus)",
                    minInterval: 15.0
                ) { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return String(
                        format: "udpEngine MDA2 protocol/decode error hostId=%@ shortId=0x%08X status=%d totalProtocolErrors=%llu%@",
                        knownPeer.hostId, sourceShortId, errStatus, count, suffix
                    )
                }
            }
            return
        }

        guard datagram[0] == AudioUdpFrameHeader.magicBytes[0],
              datagram[1] == AudioUdpFrameHeader.magicBytes[1],
              datagram[2] == AudioUdpFrameHeader.magicBytes[2],
              datagram[3] == AudioUdpFrameHeader.magicBytes[3] else {
            lock.lock()
            droppedInvalidMagic &+= 1
            lock.unlock()
            return
        }

        let quickHeader: AudioUdpFrameHeader
        do {
            quickHeader = try AudioUdpFrameHeader.decode32(datagram)
        } catch {
            lock.lock()
            droppedInvalidMagic &+= 1
            lock.unlock()
            return
        }

        lock.lock()
        let peer = peersByShortId[quickHeader.sourceHostShortId]
        if let peer,
           quickHeader.streamKind == .hostSystemAudio,
           (secureMedia[peer.hostId] != nil || secureSystemMediaRequiredButFailed.contains(peer.hostId)) {
            droppedAuthFailures &+= 1
            lock.unlock()
            return
        }
        lock.unlock()

        guard let peer else {
            lock.lock()
            droppedUnknownPeer &+= 1
            let count = droppedUnknownPeer
            let unknownCb = _onUnknownPeerDatagram
            lock.unlock()
            AudioDiagnosticsLog.throttledWarn(
                key: "udp::drop::unknownPeer::\(quickHeader.sourceHostShortId)",
                minInterval: 15.0
            ) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return String(
                    format: "udpEngine dropped datagram from unknown peer shortId=0x%08X totalUnknownDrops=%llu%@",
                    quickHeader.sourceHostShortId, count, suffix
                )
            }
            unknownCb?(quickHeader.sourceHostShortId)
            return
        }

        let verifiedHeader: AudioUdpFrameHeader
        let payload: Data
        do {
            let decoded = try AudioMediaWireCodec.decode(datagram, sessionKey: peer.sessionKey)
            verifiedHeader = decoded.header
            payload = decoded.payload
        } catch {
            lock.lock()
            droppedAuthFailures &+= 1
            let count = droppedAuthFailures
            lock.unlock()
            AudioDiagnosticsLog.throttledWarn(
                key: "udp::drop::authFailure::\(peer.hostId)",
                minInterval: 15.0
            ) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return String(
                    format: "udpEngine dropped datagram auth/HMAC failed hostId=%@ shortId=0x%08X totalAuthDrops=%llu err=%@%@",
                    peer.hostId, quickHeader.sourceHostShortId, count, AudioHalStatusFormatter.describeError(error), suffix
                )
            }
            return
        }

        let floatSamples: [Float]
        if verifiedHeader.isDtxHeartbeat {
            floatSamples = []
        } else {
            do {
                floatSamples = try AudioMediaWireCodec.decodeFloat32Samples(from: payload)
            } catch {
                lock.lock()
                droppedInvalidMagic &+= 1
                lock.unlock()
                return
            }
        }

        let key = AudioStreamKey(
            sourceHostShortId: verifiedHeader.sourceHostShortId,
            streamKind: verifiedHeader.streamKind
        )

        var readyFrames: [AudioAdaptiveJitterBuffer.PopOutput] = []
        var targetRings: [LockFreeAudioRingBuffer] = []
        var streamChannels = 1
        var heartbeatCb: ((AudioStreamKey, UInt32) -> Void)?
        var decodedCb: ((AudioStreamKey, UInt32, Int) -> Void)?
        var micDecodedCb: ((AudioStreamKey, [Float]) -> Void)?
        var verifiedDatagramCb: ((Data, UInt32, AudioStreamKind, Int64) -> Void)?

        lock.lock()
        verifiedDatagramCb = _onVerifiedDatagramReceived
        let streamState: ReceiveStreamState
        if let existing = receiveStreams[key] {
            streamState = existing
        } else {
            streamState = ReceiveStreamState(key: key, isWiredLink: peer.isWiredLink, initialRing: nil)
            receiveStreams[key] = streamState
        }

        let accepted = streamState.jitterBuffer.push(
            header: verifiedHeader,
            samples: floatSamples,
            arrivalMonotonicUs: arrivalUs
        )
        if !accepted {
            droppedReplays &+= 1
            lock.unlock()
            return
        }

        var shouldLogFirstRx = false
        packetsReceived &+= 1
        if verifiedHeader.streamKind == .globalActiveMic {
            rxMicPackets &+= 1
        }
        if verifiedHeader.isDtxHeartbeat {
            heartbeatsReceived &+= 1
        } else {
            switch verifiedHeader.streamKind {
            case .hostSystemAudio:
                if !firstSysRxLogged {
                    firstSysRxLogged = true
                    shouldLogFirstRx = true
                }
            case .globalActiveMic:
                if !firstMicRxLogged {
                    firstMicRxLogged = true
                    shouldLogFirstRx = true
                }
            }
        }

        readyFrames = streamState.jitterBuffer.drainReadyFrames()
        for item in readyFrames {
            if case .plc = item {
                plcFrames &+= 1
            }
        }
        targetRings = Array(streamState.attachedRings.values)
        streamChannels = max(1, streamState.jitterBuffer.channels)
        heartbeatCb = _onHeartbeatReceived
        decodedCb = _onFrameDecoded
        micDecodedCb = _onMicFrameDecoded
        lock.unlock()

        verifiedDatagramCb?(datagram, verifiedHeader.sourceHostShortId, verifiedHeader.streamKind, Int64(arrivalUs))

        for item in readyFrames {
            switch item {
            case .audio(let seq, let samples):
                for ring in targetRings {
                    _ = ring.write(interleavedSamples: samples)
                }
                decodedCb?(key, seq, samples.count / streamChannels)
                if key.streamKind == .globalActiveMic {
                    micDecodedCb?(key, samples)
                }
            case .plc(let seq, _, let samples):
                for ring in targetRings {
                    _ = ring.write(interleavedSamples: samples)
                }
                decodedCb?(key, seq, samples.count / streamChannels)
                if key.streamKind == .globalActiveMic {
                    micDecodedCb?(key, samples)
                }
            case .dtxSilence:
                heartbeatCb?(key, verifiedHeader.seq)
                if key.streamKind == .globalActiveMic {
                    micDecodedCb?(key, [])
                }
            case .empty:
                break
            }
        }

        if shouldLogFirstRx {
            AudioDiagnosticsLog.info(
                "udp first RX peer=\(peer.hostId) stream=\(verifiedHeader.streamKind) seq=\(verifiedHeader.seq) frames=\(verifiedHeader.frameSamples)"
            )
        }
    }

    // MARK: POSIX Dual-Stack Socket Helpers

    private func bindDualStackUdpSocket(
        preferredPort: UInt16,
        maxAttempts: Int
    ) throws -> (fd: Int32, port: UInt16, dualStackIPv6: Bool) {
        let attempts = max(1, maxAttempts)
        var lastErrno: Int32 = EADDRINUSE

        for offset in 0..<attempts {
            let portInt = Int(preferredPort) + offset
            guard portInt <= Int(UInt16.max) else { break }
            let candidatePort = UInt16(portInt)

            // Prefer dual-stack IPv6 (IPV6_V6ONLY = 0) so one socket serves both IPv4 & IPv6
            if let fd6 = tryBindSingleSocket(port: candidatePort, ipv6DualStack: true, lastErrno: &lastErrno) {
                return (fd6, candidatePort, true)
            }
            if lastErrno != EADDRINUSE {
                // Fallback to IPv4-only if IPv6 stack is unavailable
                if let fd4 = tryBindSingleSocket(port: candidatePort, ipv6DualStack: false, lastErrno: &lastErrno) {
                    return (fd4, candidatePort, false)
                }
            }
        }

        throw AudioUdpMediaError.bindFailedAllPorts(
            basePort: preferredPort,
            attempts: attempts,
            lastErrno: lastErrno
        )
    }

    private func tryBindSingleSocket(
        port: UInt16,
        ipv6DualStack: Bool,
        lastErrno: inout Int32
    ) -> Int32? {
        let family = ipv6DualStack ? AF_INET6 : AF_INET
        let fd = Darwin.socket(family, SOCK_DGRAM, 0)
        guard fd >= 0 else {
            lastErrno = errno
            return nil
        }

        var one: Int32 = 1
        var zero: Int32 = 0
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        var bufSize: Int32 = 256 * 1024
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))

        // Low-latency voice QoS (§6.2)
        var serviceType: Int32 = NET_SERVICE_TYPE_VO
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &serviceType, socklen_t(MemoryLayout<Int32>.size))

        var tos: Int32 = IPTOS_LOWDELAY
        if ipv6DualStack {
            if Darwin.setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, socklen_t(MemoryLayout<Int32>.size)) != 0 {
                let err = errno
                AudioDiagnosticsLog.warn(
                    "udpEngine setsockopt(IPV6_V6ONLY=0) failed port=\(port) errno=\(err)(\(String(cString: strerror(err))))"
                )
            }
            _ = Darwin.setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, socklen_t(MemoryLayout<Int32>.size))
        } else {
            _ = Darwin.setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, socklen_t(MemoryLayout<Int32>.size))
        }

        let flags = Darwin.fcntl(fd, F_GETFL, 0)
        if flags >= 0 {
            _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK)
        }

        let bindRc: Int32
        if ipv6DualStack {
            var addr6 = sockaddr_in6()
            addr6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
            addr6.sin6_family = sa_family_t(AF_INET6)
            addr6.sin6_port = port.bigEndian
            addr6.sin6_addr = in6addr_any
            bindRc = withUnsafePointer(to: &addr6) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        } else {
            var addr4 = sockaddr_in()
            addr4.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            addr4.sin_family = sa_family_t(AF_INET)
            addr4.sin_port = port.bigEndian
            addr4.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)
            bindRc = withUnsafePointer(to: &addr4) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }

        if bindRc != 0 {
            lastErrno = errno
            Darwin.close(fd)
            return nil
        }
        return fd
    }

    private func recordTxSendError() -> UInt64 {
        lock.lock()
        _txSendErrors &+= 1
        let total = _txSendErrors
        lock.unlock()
        return total
    }

    private func sendBytes(
        fd: Int32,
        dualStackIPv6: Bool,
        data: Data,
        ip: String,
        port: UInt16
    ) -> Bool {
        // Parse optional IPv6 zone suffix (e.g., "fe80::1%en0")
        let trimmed = ip.trimmingCharacters(in: .whitespacesAndNewlines)
        let parts = trimmed.split(separator: "%", maxSplits: 1, omittingEmptySubsequences: false)
        let bareIp = String(parts[0])
        let scopeName = parts.count > 1 ? String(parts[1]) : nil

        // Try IPv4 first
        var ipv4Addr = in_addr()
        let isV4 = bareIp.withCString { cstr in
            Darwin.inet_pton(AF_INET, cstr, &ipv4Addr) == 1
        }

        if isV4 {
            if dualStackIPv6 {
                // Convert IPv4 a.b.c.d -> IPv4-mapped IPv6 ::ffff:a.b.c.d
                var addr6 = sockaddr_in6()
                addr6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
                addr6.sin6_family = sa_family_t(AF_INET6)
                addr6.sin6_port = port.bigEndian

                var mapped = in6_addr()
                let v4Net = ipv4Addr.s_addr
                withUnsafeMutableBytes(of: &mapped) { dst in
                    dst[10] = 0xFF
                    dst[11] = 0xFF
                    withUnsafeBytes(of: v4Net) { src in
                        dst[12] = src[0]
                        dst[13] = src[1]
                        dst[14] = src[2]
                        dst[15] = src[3]
                    }
                }
                addr6.sin6_addr = mapped

                return sendDatagramWithDiagnostics(fd: fd, data: data, ip: trimmed, port: port) { base, count in
                    withUnsafePointer(to: &addr6) { ptr in
                        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                            Darwin.sendto(fd, base, count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
                        }
                    }
                }
            } else {
                var addr4 = sockaddr_in()
                addr4.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                addr4.sin_family = sa_family_t(AF_INET)
                addr4.sin_port = port.bigEndian
                addr4.sin_addr = ipv4Addr

                return sendDatagramWithDiagnostics(fd: fd, data: data, ip: trimmed, port: port) { base, count in
                    withUnsafePointer(to: &addr4) { ptr in
                        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                            Darwin.sendto(fd, base, count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                        }
                    }
                }
            }
        }

        // IPv6 destination
        guard dualStackIPv6 else {
            let totalErrors = recordTxSendError()
            AudioDiagnosticsLog.throttledWarn(
                key: "udp::tx::ipv6Unsupported",
                minInterval: 15.0
            ) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return "udp sendto rejected IPv6 target on IPv4-only socket ip=\(trimmed) port=\(port) totalTxErrors=\(totalErrors)\(suffix)"
            }
            return false
        }
        var ipv6Addr = in6_addr()
        let isV6 = bareIp.withCString { cstr in
            Darwin.inet_pton(AF_INET6, cstr, &ipv6Addr) == 1
        }
        guard isV6 else {
            let totalErrors = recordTxSendError()
            AudioDiagnosticsLog.throttledWarn(
                key: "udp::tx::invalidAddress",
                minInterval: 15.0
            ) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return "udp sendto rejected invalid target ip=\(trimmed) port=\(port) totalTxErrors=\(totalErrors)\(suffix)"
            }
            return false
        }

        var addr6 = sockaddr_in6()
        addr6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        addr6.sin6_family = sa_family_t(AF_INET6)
        addr6.sin6_port = port.bigEndian
        addr6.sin6_addr = ipv6Addr
        if let scopeName, !scopeName.isEmpty {
            if let numeric = UInt32(scopeName) {
                addr6.sin6_scope_id = numeric
            } else {
                let resolvedIndex = Darwin.if_nametoindex(scopeName)
                if resolvedIndex == 0 {
                    let totalErrors = recordTxSendError()
                    AudioDiagnosticsLog.throttledWarn(
                        key: "udp::tx::invalidScope::\(scopeName)",
                        minInterval: 15.0
                    ) { suppressed in
                        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                        return "udp sendto failed: unknown IPv6 scope interface '\(scopeName)' ip=\(trimmed) port=\(port) totalTxErrors=\(totalErrors)\(suffix)"
                    }
                    return false
                }
                addr6.sin6_scope_id = resolvedIndex
            }
        }

        // Strict fe80::/10 Link-Local scope guard: never call sendto with sin6_scope_id == 0
        let isLinkLocalV6 = (addr6.sin6_addr.__u6_addr.__u6_addr8.0 == 0xFE)
            && ((addr6.sin6_addr.__u6_addr.__u6_addr8.1 & 0xC0) == 0x80)
        if isLinkLocalV6 && addr6.sin6_scope_id == 0 {
            let totalErrors = recordTxSendError()
            AudioDiagnosticsLog.throttledWarn(
                key: "udp::tx::missingScope",
                minInterval: 15.0
            ) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return "udp sendto rejected IPv6 link-local target without scope_id ip=\(trimmed) port=\(port) totalTxErrors=\(totalErrors)\(suffix)"
            }
            return false
        }

        return sendDatagramWithDiagnostics(fd: fd, data: data, ip: trimmed, port: port) { base, count in
            withUnsafePointer(to: &addr6) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.sendto(fd, base, count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        }
    }

    private func sendDatagramWithDiagnostics(
        fd: Int32,
        data: Data,
        ip: String,
        port: UInt16,
        sendAction: (UnsafeRawPointer, Int) -> ssize_t
    ) -> Bool {
        data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return false }
            let sent = sendAction(base, rawBuf.count)
            if sent < 0 {
                let err = errno
                let totalErrors = recordTxSendError()
                let errDesc = String(cString: strerror(err))
                AudioDiagnosticsLog.throttledWarn(
                    key: "udp::tx::sendto::\(err)",
                    minInterval: 15.0
                ) { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "udp sendto failed ip=\(ip) port=\(port) errno=\(err)(\(errDesc)) totalTxErrors=\(totalErrors)\(suffix)"
                }
                return false
            }
            return sent == rawBuf.count
        }
    }
}
