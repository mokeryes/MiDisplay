import Darwin
import Foundation

// MARK: - 1. Lock-Free SPSC Audio Ring Buffer (RT-Safe, Zero Allocation, Zero Locks)

/// Single-Producer Single-Consumer lock-free ring buffer for interleaved Float32 audio frames.
/// Capacity is rounded up to a power of two at initialization; read/write paths perform zero allocations and zero locks.
public final class LockFreeAudioRingBuffer {
    public let frameCapacity: Int
    public let channels: Int
    public let sampleRate: Double

    private let frameMask: Int
    private let storage: UnsafeMutablePointer<Float>
    private let writeCursor: UnsafeMutablePointer<UInt64>
    private let readCursor: UnsafeMutablePointer<UInt64>

    public init(requestedFrameCapacity: Int, channels: Int, sampleRate: Double = 48_000.0) {
        let clampedChannels = max(1, min(2, channels))
        let cap = Self.nextPowerOfTwo(max(64, requestedFrameCapacity))
        self.frameCapacity = cap
        self.frameMask = cap - 1
        self.channels = clampedChannels
        self.sampleRate = max(8_000.0, sampleRate)

        let totalFloats = cap * clampedChannels
        self.storage = UnsafeMutablePointer<Float>.allocate(capacity: totalFloats)
        self.storage.initialize(repeating: 0.0, count: totalFloats)

        self.writeCursor = UnsafeMutablePointer<UInt64>.allocate(capacity: 1)
        self.writeCursor.initialize(to: 0)

        self.readCursor = UnsafeMutablePointer<UInt64>.allocate(capacity: 1)
        self.readCursor.initialize(to: 0)
    }

    deinit {
        storage.deinitialize(count: frameCapacity * channels)
        storage.deallocate()
        writeCursor.deinitialize(count: 1)
        writeCursor.deallocate()
        readCursor.deinitialize(count: 1)
        readCursor.deallocate()
    }

    public var availableToReadFrames: Int {
        let w = loadAcquire(writeCursor)
        let r = loadAcquire(readCursor)
        return Int(w &- r)
    }

    public var availableToWriteFrames: Int {
        frameCapacity - availableToReadFrames
    }

    public var levelMs: Double {
        Double(availableToReadFrames) * 1000.0 / sampleRate
    }

    /// 线程安全只读当前写入游标（单调递增），供控制面记录“槽位复用时刻的分界游标”，
    /// 让 RT 消费线程仅排空该时刻之前的旧帧而不碰 `writeCursor`。
    public var currentWriteCursor: UInt64 {
        loadAcquire(writeCursor)
    }

    /// Consumer-only RT-safe 排空早于 `targetWriteCursor` 的旧帧（不修改 `writeCursor`，严守 SPSC 单写者不变式）。
    public func advanceReadCursorAtLeast(to targetWriteCursor: UInt64) {
        let r = readCursor.pointee
        if Int64(bitPattern: targetWriteCursor &- r) > 0 {
            let w = loadAcquire(writeCursor)
            let clamped = Int64(bitPattern: targetWriteCursor &- w) > 0 ? w : targetWriteCursor
            storeRelease(readCursor, value: clamped)
        }
    }

    public func reset() {
        storeRelease(readCursor, value: 0)
        storeRelease(writeCursor, value: 0)
    }

    /// Producer-only RT-safe write of `frameCount` interleaved frames. Returns frames actually written.
    @discardableResult
    public func write(from src: UnsafePointer<Float>, frameCount: Int) -> Int {
        guard frameCount > 0 else { return 0 }
        let w = writeCursor.pointee
        let r = loadAcquire(readCursor)
        let used = Int(w &- r)
        let free = frameCapacity - used
        let toWrite = min(frameCount, free)
        guard toWrite > 0 else { return 0 }

        let startFrame = Int(w) & frameMask
        let firstChunk = min(toWrite, frameCapacity - startFrame)
        let secondChunk = toWrite - firstChunk

        let ch = channels
        let dstFirst = storage.advanced(by: startFrame * ch)
        dstFirst.update(from: src, count: firstChunk * ch)

        if secondChunk > 0 {
            let srcSecond = src.advanced(by: firstChunk * ch)
            storage.update(from: srcSecond, count: secondChunk * ch)
        }

        storeRelease(writeCursor, value: w &+ UInt64(toWrite))
        return toWrite
    }

    @discardableResult
    public func write(interleavedSamples samples: [Float]) -> Int {
        let frames = samples.count / channels
        guard frames > 0 else { return 0 }
        return samples.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return 0 }
            return write(from: base, frameCount: frames)
        }
    }

    /// Consumer-only RT-safe read of `frameCount` interleaved frames. Returns frames actually read.
    @discardableResult
    public func read(into dst: UnsafeMutablePointer<Float>, frameCount: Int) -> Int {
        guard frameCount > 0 else { return 0 }
        let r = readCursor.pointee
        let w = loadAcquire(writeCursor)
        let available = Int(w &- r)
        let toRead = min(frameCount, available)
        guard toRead > 0 else { return 0 }

        let startFrame = Int(r) & frameMask
        let firstChunk = min(toRead, frameCapacity - startFrame)
        let secondChunk = toRead - firstChunk

        let ch = channels
        let srcFirst = storage.advanced(by: startFrame * ch)
        dst.update(from: srcFirst, count: firstChunk * ch)

        if secondChunk > 0 {
            let dstSecond = dst.advanced(by: firstChunk * ch)
            dstSecond.update(from: storage, count: secondChunk * ch)
        }

        storeRelease(readCursor, value: r &+ UInt64(toRead))
        return toRead
    }

    /// Consumer-only RT-safe single-frame pop into `(ch0, ch1)`. Returns `false` if empty.
    @inline(__always)
    public func popFrame(_ out0: inout Float, _ out1: inout Float) -> Bool {
        let r = readCursor.pointee
        let w = loadAcquire(writeCursor)
        guard w != r else { return false }
        let idx = (Int(r) & frameMask) * channels
        out0 = storage[idx]
        out1 = (channels == 2) ? storage[idx + 1] : out0
        storeRelease(readCursor, value: r &+ 1)
        return true
    }

    @inline(__always)
    private func loadAcquire(_ ptr: UnsafeMutablePointer<UInt64>) -> UInt64 {
        let v = ptr.pointee
        OSMemoryBarrier()
        return v
    }

    @inline(__always)
    private func storeRelease(_ ptr: UnsafeMutablePointer<UInt64>, value: UInt64) {
        OSMemoryBarrier()
        ptr.pointee = value
    }

    private static func nextPowerOfTwo(_ n: Int) -> Int {
        var v = 1
        while v < n {
            v <<= 1
        }
        return v
    }
}

// MARK: - 2. PI-ASRC Adaptive Clock Drift Resampler (§6.3.1)

/// Proportional-Integral Adaptive Sample Rate Converter with 4-point Cubic Hermite interpolation
/// and double-precision phase accumulator. Zero heap allocations in `process(...)`.
public final class PiAsrcResampler {
    public static let defaultEmaTauSeconds: Double = 2.0
    public static let defaultKp: Double = 1.5e-5
    public static let defaultKi: Double = 2.0e-7
    public static let defaultMaxRatioDeviation: Double = 0.0015 // ±1500 ppm
    public static let defaultMaxSlewPpmPerSec: Double = 50.0    // 50 ppm/s

    public let channels: Int
    public let sampleRate: Double
    public var targetLevelMs: Double
    public let emaTauSeconds: Double
    public let kp: Double
    public let ki: Double
    public let maxRatioDeviation: Double
    public let maxSlewPpmPerSec: Double

    public private(set) var levelEmaMs: Double
    public private(set) var currentRatio: Double = 1.0
    public var ratioPpm: Double { (currentRatio - 1.0) * 1_000_000.0 }
    public private(set) var underrunCount: UInt64 = 0

    private var emaInitialized: Bool = false
    private var integralError: Double = 0.0
    private var phase: Double = 0.0
    private var primed: Bool = false

    // 4-point history per channel: h0 = x[n-1], h1 = x[n], h2 = x[n+1], h3 = x[n+2]
    private var h0L: Float = 0, h1L: Float = 0, h2L: Float = 0, h3L: Float = 0
    private var h0R: Float = 0, h1R: Float = 0, h2R: Float = 0, h3R: Float = 0

    public init(
        channels: Int = 2,
        sampleRate: Double = 48_000.0,
        targetLevelMs: Double = 10.0,
        emaTauSeconds: Double = PiAsrcResampler.defaultEmaTauSeconds,
        kp: Double = PiAsrcResampler.defaultKp,
        ki: Double = PiAsrcResampler.defaultKi,
        maxRatioDeviation: Double = PiAsrcResampler.defaultMaxRatioDeviation,
        maxSlewPpmPerSec: Double = PiAsrcResampler.defaultMaxSlewPpmPerSec
    ) {
        self.channels = max(1, min(2, channels))
        self.sampleRate = max(8_000.0, sampleRate)
        self.targetLevelMs = max(2.0, targetLevelMs)
        self.emaTauSeconds = max(0.1, emaTauSeconds)
        self.kp = kp
        self.ki = ki
        self.maxRatioDeviation = max(1e-5, maxRatioDeviation)
        self.maxSlewPpmPerSec = max(1.0, maxSlewPpmPerSec)
        self.levelEmaMs = targetLevelMs
    }

    public func reset() {
        levelEmaMs = targetLevelMs
        emaInitialized = false
        integralError = 0.0
        currentRatio = 1.0
        phase = 0.0
        primed = false
        underrunCount = 0
        h0L = 0; h1L = 0; h2L = 0; h3L = 0
        h0R = 0; h1R = 0; h2R = 0; h3R = 0
    }

    /// Updates the PI controller from the observed ring buffer level (in ms) over elapsed period `dtSeconds`.
    /// Set `freezeIntegrator = true` during DTX silence to hold the converged clock offset without windup.
    @discardableResult
    public func updateControl(
        observedLevelMs: Double,
        dtSeconds: Double,
        freezeIntegrator: Bool = false
    ) -> Double {
        let dt = max(1e-4, dtSeconds)
        if !emaInitialized {
            levelEmaMs = observedLevelMs
            emaInitialized = true
        } else {
            let alpha = 1.0 - exp(-dt / emaTauSeconds)
            levelEmaMs = (1.0 - alpha) * levelEmaMs + alpha * observedLevelMs
        }

        if freezeIntegrator {
            return currentRatio
        }

        let errMs = levelEmaMs - targetLevelMs
        // Scale integral by dt / 0.2s (5 Hz effective integration rate) to satisfy Routh-Hurwitz
        // stability with tau=2.0s EMA while preserving fast convergence and zero windup.
        let integratedStep = errMs * (dt * 5.0)
        let candidateIntegral = integralError + integratedStep
        let maxIntegral = ki > 0 ? (maxRatioDeviation / ki) : 0.0
        integralError = max(-maxIntegral, min(maxIntegral, candidateIntegral))

        let rawDelta = kp * errMs + ki * integralError
        let clampedDelta = max(-maxRatioDeviation, min(maxRatioDeviation, rawDelta))
        let targetRatio = 1.0 + clampedDelta

        let maxSlew = (maxSlewPpmPerSec * 1e-6) * dt
        let step = max(-maxSlew, min(maxSlew, targetRatio - currentRatio))
        currentRatio = max(1.0 - maxRatioDeviation, min(1.0 + maxRatioDeviation, currentRatio + step))
        return currentRatio
    }

    /// Resamples `outputFrameCount` frames from `ringBuffer` into `dst` (interleaved Float32),
    /// updating PI control once per call. RT-safe (zero allocation).
    public func process(
        from ringBuffer: LockFreeAudioRingBuffer,
        into dst: UnsafeMutablePointer<Float>,
        outputFrameCount: Int,
        freezeIntegrator: Bool = false
    ) {
        guard outputFrameCount > 0 else { return }
        let dt = Double(outputFrameCount) / sampleRate

        if !primed {
            var s0L: Float = 0, s0R: Float = 0
            if ringBuffer.popFrame(&s0L, &s0R) {
                h0L = s0L; h1L = s0L; h2L = s0L; h3L = s0L
                h0R = s0R; h1R = s0R; h2R = s0R; h3R = s0R
                var nextL: Float = 0, nextR: Float = 0
                if ringBuffer.popFrame(&nextL, &nextR) {
                    h2L = nextL; h3L = nextL
                    h2R = nextR; h3R = nextR
                }
                if ringBuffer.popFrame(&nextL, &nextR) {
                    h3L = nextL
                    h3R = nextR
                }
                primed = true
            } else {
                underrunCount &+= 1
                dst.update(repeating: 0.0, count: outputFrameCount * channels)
                _ = updateControl(
                    observedLevelMs: ringBuffer.levelMs,
                    dtSeconds: dt,
                    freezeIntegrator: freezeIntegrator
                )
                return
            }
        }

        let ch = channels
        let ratio = currentRatio
        var hadUnderrun = false

        for frame in 0..<outputFrameCount {
            let t = Float(phase)
            let outL = Self.cubicHermite(y0: h0L, y1: h1L, y2: h2L, y3: h3L, t: t)
            if ch == 2 {
                let outR = Self.cubicHermite(y0: h0R, y1: h1R, y2: h2R, y3: h3R, t: t)
                dst[frame * 2] = outL
                dst[frame * 2 + 1] = outR
            } else {
                dst[frame] = outL
            }

            phase += ratio
            while phase >= 1.0 {
                phase -= 1.0
                var inL: Float = 0
                var inR: Float = 0
                if ringBuffer.popFrame(&inL, &inR) {
                    h0L = h1L; h1L = h2L; h2L = h3L; h3L = inL
                    h0R = h1R; h1R = h2R; h2R = h3R; h3R = inR
                } else {
                    // Hold last sample softly on transient underrun rather than hard zero pop
                    h0L = h1L; h1L = h2L; h2L = h3L; h3L *= 0.95
                    h0R = h1R; h1R = h2R; h2R = h3R; h3R *= 0.95
                    hadUnderrun = true
                }
            }
        }

        if hadUnderrun {
            underrunCount &+= 1
        }

        _ = updateControl(
            observedLevelMs: ringBuffer.levelMs,
            dtSeconds: dt,
            freezeIntegrator: freezeIntegrator
        )
    }

    @inline(__always)
    public static func cubicHermite(y0: Float, y1: Float, y2: Float, y3: Float, t: Float) -> Float {
        let c0 = y1
        let c1 = 0.5 * (y2 - y0)
        let c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3
        let c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2)
        return ((c3 * t + c2) * t + c1) * t + c0
    }
}

// MARK: - 3. 5ms Linear Gain Ramp (Anti-Zipper Noise, §3.1)

public struct LinearGainRamp: Equatable, Sendable {
    public static let defaultRampFrames: Int = 240 // 5ms @ 48 kHz

    public private(set) var currentGain: Float
    public private(set) var targetGain: Float
    private var stepPerFrame: Float = 0.0
    private var remainingFrames: Int = 0
    public let defaultRampFrames: Int

    public var isRamping: Bool { remainingFrames > 0 }

    public init(initialGain: Float = 1.0, defaultRampFrames: Int = LinearGainRamp.defaultRampFrames) {
        self.currentGain = initialGain
        self.targetGain = initialGain
        self.defaultRampFrames = max(1, defaultRampFrames)
    }

    public mutating func setImmediate(_ gain: Float) {
        currentGain = gain
        targetGain = gain
        stepPerFrame = 0.0
        remainingFrames = 0
    }

    public mutating func setTarget(_ gain: Float, rampFrames: Int? = nil) {
        let frames = max(1, rampFrames ?? defaultRampFrames)
        targetGain = gain
        if abs(targetGain - currentGain) < 1e-7 {
            currentGain = targetGain
            stepPerFrame = 0.0
            remainingFrames = 0
            return
        }
        stepPerFrame = (targetGain - currentGain) / Float(frames)
        remainingFrames = frames
    }

    @inline(__always)
    public mutating func nextGain() -> Float {
        if remainingFrames > 0 {
            currentGain += stepPerFrame
            remainingFrames -= 1
            if remainingFrames == 0 {
                currentGain = targetGain
                stepPerFrame = 0.0
            }
        }
        return currentGain
    }

    public mutating func apply(
        to buffer: UnsafeMutablePointer<Float>,
        frameCount: Int,
        channels: Int
    ) {
        guard frameCount > 0, channels > 0 else { return }
        if remainingFrames == 0 {
            let g = currentGain
            if g == 1.0 { return }
            let count = frameCount * channels
            if g == 0.0 {
                buffer.update(repeating: 0.0, count: count)
                return
            }
            for i in 0..<count {
                buffer[i] *= g
            }
            return
        }

        for f in 0..<frameCount {
            let g = nextGain()
            let base = f * channels
            for c in 0..<channels {
                buffer[base + c] *= g
            }
        }
    }

    public mutating func apply(to samples: inout [Float], channels: Int) {
        let ch = max(1, channels)
        let frames = samples.count / ch
        guard frames > 0 else { return }
        samples.withUnsafeMutableBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            apply(to: base, frameCount: frames, channels: ch)
        }
    }
}

// MARK: - 4. Soft-Knee Envelope Limiter (§3.2)

/// Zero-latency peak-envelope soft-knee limiter.
/// - Threshold T = 0.891 (-1.0 dBFS): exact 1.0 identity passthrough when envelope & peak <= T.
/// - Ceiling C = 0.989 (-0.1 dBFS): smooth C^inf tanh compression ensures |y| <= 0.989 with no derivative jump.
public struct SoftKneeLimiter: Equatable, Sendable {
    public static let defaultThreshold: Float = 0.891
    public static let defaultCeiling: Float = 0.989
    public static let defaultAttackMs: Double = 0.5
    public static let defaultReleaseMs: Double = 50.0

    public let threshold: Float
    public let ceiling: Float
    public let attackCoeff: Float
    public let releaseCoeff: Float
    public private(set) var envelope: Float = 0.0

    public init(
        sampleRate: Double = 48_000.0,
        threshold: Float = SoftKneeLimiter.defaultThreshold,
        ceiling: Float = SoftKneeLimiter.defaultCeiling,
        attackMs: Double = SoftKneeLimiter.defaultAttackMs,
        releaseMs: Double = SoftKneeLimiter.defaultReleaseMs
    ) {
        let fs = max(8_000.0, sampleRate)
        self.threshold = threshold
        self.ceiling = max(threshold + 0.001, ceiling)
        self.attackCoeff = Float(1.0 - exp(-1.0 / max(1e-6, attackMs * 0.001 * fs)))
        self.releaseCoeff = Float(1.0 - exp(-1.0 / max(1e-6, releaseMs * 0.001 * fs)))
    }

    public mutating func reset() {
        envelope = 0.0
    }

    /// Processes interleaved Float32 audio frames in-place. RT-safe (zero allocation).
    public mutating func process(
        buffer: UnsafeMutablePointer<Float>,
        frameCount: Int,
        channels: Int
    ) {
        guard frameCount > 0, channels > 0 else { return }
        let t = threshold
        let c = ceiling
        let headroom = c - t
        let invHeadroom = 1.0 / headroom

        for f in 0..<frameCount {
            let base = f * channels
            var peak: Float = 0.0
            for ch in 0..<channels {
                let a = abs(buffer[base + ch])
                if a > peak { peak = a }
            }

            if peak > envelope {
                envelope += attackCoeff * (peak - envelope)
            } else {
                envelope += releaseCoeff * (peak - envelope)
            }

            // Strictly <= T: 1.0 identity passthrough with zero nonlinear distortion
            if envelope <= t && peak <= t {
                continue
            }

            let envGain: Float
            if envelope > t {
                let compressed = t + headroom * tanhf((envelope - t) * invHeadroom)
                envGain = compressed / envelope
            } else {
                envGain = 1.0
            }

            for ch in 0..<channels {
                var y = buffer[base + ch] * envGain
                let ay = abs(y)
                if ay > t {
                    let sign: Float = y >= 0.0 ? 1.0 : -1.0
                    y = sign * (t + headroom * tanhf((ay - t) * invHeadroom))
                }
                buffer[base + ch] = y
            }
        }
    }

    public mutating func process(samples: inout [Float], channels: Int) {
        let ch = max(1, channels)
        let frames = samples.count / ch
        guard frames > 0 else { return }
        samples.withUnsafeMutableBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            process(buffer: base, frameCount: frames, channels: ch)
        }
    }
}
