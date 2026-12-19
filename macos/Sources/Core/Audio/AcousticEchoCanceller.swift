import Darwin
import Foundation
import MiDisplayAEC3

// MARK: - Loudspeaker Reference Bus Mixer (§5.2)

/// 房间总外放参考流混音器（预分配缓冲，混音路径零堆分配）。
/// 仅汇总第 3 栏中处于开启态且非耳机（`!isPersonalHeadphone`）的外放设备权重流，支持同机与跨机参考流叠加。
public final class LoudspeakerReferenceMixer {
    public struct SourceDescriptor: Equatable, Sendable {
        public let sourceId: String
        public var weight: Float
        public var isPersonalHeadphone: Bool
        public var isActive: Bool

        public init(
            sourceId: String,
            weight: Float,
            isPersonalHeadphone: Bool,
            isActive: Bool = true
        ) {
            self.sourceId = sourceId
            self.weight = max(0.0, weight)
            self.isPersonalHeadphone = isPersonalHeadphone
            self.isActive = isActive
        }

        public var contributesToLoudspeakerReference: Bool {
            isActive && !isPersonalHeadphone && weight > 1e-6
        }
    }

    public let maxFrameCount: Int
    private let mixBuffer: UnsafeMutablePointer<Float>
    private let tempBuffer: UnsafeMutablePointer<Float>
    private var activeFrameCount: Int = 0
    private var hasContributedSamples: Bool = false

    private let lock = NSLock()
    private var descriptors: [String: SourceDescriptor] = [:]

    public init(maxFrameCount: Int = 4096) {
        let cap = max(480, maxFrameCount)
        self.maxFrameCount = cap
        self.mixBuffer = UnsafeMutablePointer<Float>.allocate(capacity: cap)
        self.mixBuffer.initialize(repeating: 0.0, count: cap)
        self.tempBuffer = UnsafeMutablePointer<Float>.allocate(capacity: cap * 2)
        self.tempBuffer.initialize(repeating: 0.0, count: cap * 2)
    }

    deinit {
        mixBuffer.deinitialize(count: maxFrameCount)
        mixBuffer.deallocate()
        tempBuffer.deinitialize(count: maxFrameCount * 2)
        tempBuffer.deallocate()
    }

    public func upsertSource(_ descriptor: SourceDescriptor) {
        lock.lock()
        descriptors[descriptor.sourceId] = descriptor
        lock.unlock()
    }

    public func removeSource(id sourceId: String) {
        lock.lock()
        descriptors.removeValue(forKey: sourceId)
        lock.unlock()
    }

    public func removeAllSources() {
        lock.lock()
        descriptors.removeAll()
        lock.unlock()
    }

    public var hasActiveLoudspeakerSource: Bool {
        lock.lock()
        defer { lock.unlock() }
        return descriptors.values.contains(where: \.contributesToLoudspeakerReference)
    }

    /// 计算当前所有非耳机外放设备对某一路音源的总权重系数（用于跨机参考流重构）。
    public func combinedLoudspeakerWeight() -> Float {
        lock.lock()
        defer { lock.unlock() }
        var sum: Float = 0.0
        for desc in descriptors.values where desc.contributesToLoudspeakerReference {
            sum += desc.weight
        }
        return min(2.0, sum)
    }

    /// 开始新一帧参考流累加（零堆分配）。
    public func beginFrame(frameCount: Int) {
        let count = max(0, min(maxFrameCount, frameCount))
        activeFrameCount = count
        hasContributedSamples = false
        if count > 0 {
            mixBuffer.update(repeating: 0.0, count: count)
        }
    }

    /// 将单路外放音频（立体声交织或单声道）按权重叠加到房间参考流。
    /// 若 `isPersonalHeadphone == true` 或 `weight <= 0`，直接忽略，不污染 AEC3 参考流。
    public func accumulate(
        _ interleavedStereoOrMono: UnsafePointer<Float>,
        frameCount: Int,
        channels: Int,
        weight: Float,
        isPersonalHeadphone: Bool = false
    ) {
        guard !isPersonalHeadphone, weight > 1e-6 else { return }
        let count = min(activeFrameCount, frameCount)
        guard count > 0 else { return }

        if channels >= 2 {
            let halfWeight = 0.5 * weight
            for i in 0..<count {
                let l = interleavedStereoOrMono[i * channels]
                let r = interleavedStereoOrMono[i * channels + 1]
                mixBuffer[i] += (l + r) * halfWeight
            }
        } else {
            for i in 0..<count {
                mixBuffer[i] += interleavedStereoOrMono[i] * weight
            }
        }
        hasContributedSamples = true
    }

    /// 从预分配无锁环形缓冲区拉取指定帧数并按权重叠加（用于同机 AUHAL 镜像缓冲或跨机参考流）。
    @discardableResult
    public func accumulate(
        from ringBuffer: LockFreeAudioRingBuffer,
        frameCount: Int,
        weight: Float,
        isPersonalHeadphone: Bool = false
    ) -> Int {
        guard !isPersonalHeadphone, weight > 1e-6 else { return 0 }
        let count = min(activeFrameCount, min(frameCount, maxFrameCount))
        guard count > 0 else { return 0 }
        let readFrames = ringBuffer.read(into: tempBuffer, frameCount: count)
        guard readFrames > 0 else { return 0 }
        accumulate(
            tempBuffer,
            frameCount: readFrames,
            channels: ringBuffer.channels,
            weight: weight,
            isPersonalHeadphone: false
        )
        return readFrames
    }

    /// 完成本帧混音并软限幅至 `[-1.0, +1.0]`，返回只读单声道参考指针及有效帧数。
    public func finishFrame() -> (pointer: UnsafePointer<Float>, frameCount: Int, hasSignal: Bool) {
        let count = activeFrameCount
        if hasContributedSamples && count > 0 {
            for i in 0..<count {
                let v = mixBuffer[i]
                if v > 1.0 {
                    mixBuffer[i] = 1.0
                } else if v < -1.0 {
                    mixBuffer[i] = -1.0
                }
            }
        }
        return (UnsafePointer(mixBuffer), count, hasContributedSamples)
    }

    /// 便捷方法：直接将本帧合成后的房间总外放参考流喂入 `AcousticEchoCanceller`。
    public func finishAndFeed(into aec: AcousticEchoCanceller) {
        let (ptr, count, hasSignal) = finishFrame()
        guard count > 0, hasSignal else { return }
        aec.feedLoudspeakerRenderReference(ptr, frameCount: count, channels: 1)
    }
}

// MARK: - WebRTC AEC3 Lifecycle, 10ms Frame-Aligned FIFO & 15ms Crossfade Wrapper (§5 & §7.3)

/// 封装 `MiDisplayAEC3` (`MdAec3Handle`) 的完整生命周期：
/// - 懒加载初始化（纯耳机/旁路时 0 内存分配）；
/// - 停用 30s 自动释放底层 `MdAec3Handle`（严守 §7.3 内存预算）；
/// - 15ms（720 样本 @ 48kHz）余弦交叉淡入淡出（`engaged <-> bypassed` 切换零咔哒声）；
/// - 预分配 10ms（480 样本 @ 48kHz）定长帧对齐 FIFO（音频处理路径零堆分配）。
public final class AcousticEchoCanceller {
    public static let sampleRateHz: Int = 48_000
    public static let frameSizeSamples: Int = 480        // 10ms @ 48 kHz
    public static let crossfadeSamples: Int = 720        // 15ms @ 48 kHz
    public static let defaultIdleReleaseSeconds: TimeInterval = 30.0

    private enum ModeState {
        case bypassed
        case fadingIn
        case engaged
        case fadingOut
    }

    private let fifoCapacity: Int = 480 * 16 // 7680 samples (160ms preallocated)
    private let idleReleaseSeconds: TimeInterval
    private let nowProvider: () -> TimeInterval
    private let enableBackgroundIdleTimer: Bool

    private let lock = NSLock()
    private var handle: OpaquePointer?
    private var modeState: ModeState = .bypassed
    private var desiredEngaged: Bool = false
    private var crossfadeProgress: Int = 0
    private var streamDelayMs: Int = 0
    private var disengagedAt: TimeInterval?

    // Preallocated fixed-size FIFOs (zero heap allocation in render/capture hot paths)
    private let renderFifo: UnsafeMutablePointer<Float>
    private var renderFifoCount: Int = 0

    private let captureInFifo: UnsafeMutablePointer<Float>
    private var captureInFifoCount: Int = 0

    private let captureOutFifo: UnsafeMutablePointer<Float>
    private var captureOutFifoCount: Int = 0

    private let workFrame: UnsafeMutablePointer<Float>
    private let dryScratch: UnsafeMutablePointer<Float>
    private let wetScratch: UnsafeMutablePointer<Float>
    private let scratchCapacity: Int = 4096

    private var idleTimer: DispatchSourceTimer?
    private let timerQueue = DispatchQueue(label: "com.midisplay.aec3-idle-reaper", qos: .utility)

    public var isEngaged: Bool {
        lock.lock()
        defer { lock.unlock() }
        return desiredEngaged
    }

    /// 当前是否已分配底层 `MdAec3Handle`（用于单测验证懒初始化与 30s 停用自动释放）。
    public var hasAllocatedEngine: Bool {
        lock.lock()
        defer { lock.unlock() }
        return handle != nil
    }

    public init(
        idleReleaseSeconds: TimeInterval = AcousticEchoCanceller.defaultIdleReleaseSeconds,
        enableBackgroundIdleTimer: Bool = true,
        nowProvider: @escaping () -> TimeInterval = {
            Double(DispatchTime.now().uptimeNanoseconds) / 1_000_000_000.0
        }
    ) {
        self.idleReleaseSeconds = max(0.01, idleReleaseSeconds)
        self.enableBackgroundIdleTimer = enableBackgroundIdleTimer
        self.nowProvider = nowProvider

        self.renderFifo = UnsafeMutablePointer<Float>.allocate(capacity: fifoCapacity)
        self.renderFifo.initialize(repeating: 0.0, count: fifoCapacity)

        self.captureInFifo = UnsafeMutablePointer<Float>.allocate(capacity: fifoCapacity)
        self.captureInFifo.initialize(repeating: 0.0, count: fifoCapacity)

        self.captureOutFifo = UnsafeMutablePointer<Float>.allocate(capacity: fifoCapacity)
        self.captureOutFifo.initialize(repeating: 0.0, count: fifoCapacity)

        self.workFrame = UnsafeMutablePointer<Float>.allocate(capacity: Self.frameSizeSamples)
        self.workFrame.initialize(repeating: 0.0, count: Self.frameSizeSamples)

        self.dryScratch = UnsafeMutablePointer<Float>.allocate(capacity: scratchCapacity)
        self.dryScratch.initialize(repeating: 0.0, count: scratchCapacity)

        self.wetScratch = UnsafeMutablePointer<Float>.allocate(capacity: scratchCapacity)
        self.wetScratch.initialize(repeating: 0.0, count: scratchCapacity)
    }

    deinit {
        cancelIdleTimerLocked()
        if let h = handle {
            md_aec3_destroy(h)
            handle = nil
        }
        renderFifo.deinitialize(count: fifoCapacity)
        renderFifo.deallocate()
        captureInFifo.deinitialize(count: fifoCapacity)
        captureInFifo.deallocate()
        captureOutFifo.deinitialize(count: fifoCapacity)
        captureOutFifo.deallocate()
        workFrame.deinitialize(count: Self.frameSizeSamples)
        workFrame.deallocate()
        dryScratch.deinitialize(count: scratchCapacity)
        dryScratch.deallocate()
        wetScratch.deinitialize(count: scratchCapacity)
        wetScratch.deallocate()
    }

    /// 切换 AEC3 介入/旁路态，施加 15ms（720 样本）平滑交叉淡入淡出防咔哒声。
    public func setEngaged(_ engaged: Bool) {
        lock.lock()
        defer { lock.unlock() }

        guard engaged != desiredEngaged else { return }
        desiredEngaged = engaged

        if engaged {
            disengagedAt = nil
            cancelIdleTimerLocked()
            ensureHandleCreatedLocked()

            switch modeState {
            case .bypassed:
                clearFifosLocked()
                crossfadeProgress = 0
                modeState = .fadingIn
            case .fadingOut:
                // Reverse smoothly from current wet/dry blend point
                crossfadeProgress = max(0, Self.crossfadeSamples - crossfadeProgress)
                modeState = .fadingIn
            case .fadingIn, .engaged:
                break
            }
        } else {
            disengagedAt = nowProvider()
            switch modeState {
            case .engaged:
                crossfadeProgress = 0
                modeState = .fadingOut
            case .fadingIn:
                // Reverse smoothly from current blend point
                crossfadeProgress = max(0, Self.crossfadeSamples - crossfadeProgress)
                modeState = .fadingOut
            case .bypassed, .fadingOut:
                break
            }
            if enableBackgroundIdleTimer {
                scheduleIdleTimerLocked()
            }
        }
    }

    /// 设置外部已知声卡/网络延迟提示（ms，范围 0...500）。
    public func setStreamDelayMs(_ delayMs: Int) {
        let clamped = max(0, min(500, delayMs))
        lock.lock()
        streamDelayMs = clamped
        if let h = handle {
            md_aec3_set_stream_delay_ms(h, Int32(clamped))
        }
        lock.unlock()
    }

    /// 重置内部自适应滤波权重与帧对齐 FIFO（不销毁已分配句柄）。
    public func reset() {
        lock.lock()
        clearFifosLocked()
        if let h = handle {
            md_aec3_reset(h)
            md_aec3_set_stream_delay_ms(h, Int32(streamDelayMs))
        }
        lock.unlock()
    }

    /// 查询当前 AEC3 估计回声路径延迟（ms）与回声损耗增强 ERLE（dB）。
    public func metrics() -> (delayMs: Int, erleDb: Float) {
        lock.lock()
        defer { lock.unlock() }
        guard let h = handle else {
            return (0, 0.0)
        }
        var delay: Int32 = 0
        var erle: Float = 0.0
        md_aec3_get_metrics(h, &delay, &erle)
        return (Int(delay), erle)
    }

    /// 检查是否已停用超过 `idleReleaseSeconds`（默认 30s），若是则释放 `MdAec3Handle` 回收内存。
    @discardableResult
    public func checkIdleRelease(now: TimeInterval? = nil) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return checkIdleReleaseLocked(now: now ?? nowProvider())
    }

    /// 喂入外放参考流（支持任意帧长与单声道/立体声交织 Float32），内部零分配按 10ms（480 样本）对齐调用 `md_aec3_analyze_render`。
    public func feedLoudspeakerRenderReference(
        _ interleavedStereoOrMono: UnsafePointer<Float>,
        frameCount: Int,
        channels: Int
    ) {
        guard frameCount > 0, channels > 0 else { return }

        lock.lock()
        defer { lock.unlock() }

        guard modeState != .bypassed, let h = handle else {
            _ = checkIdleReleaseLocked(now: nowProvider())
            return
        }

        var offset = 0
        while offset < frameCount {
            let space = fifoCapacity - renderFifoCount
            if space == 0 {
                // Drop oldest 10ms frame if producer ran far ahead without capture draining
                let drop = Self.frameSizeSamples
                let remain = renderFifoCount - drop
                if remain > 0 {
                    memmove(renderFifo, renderFifo.advanced(by: drop), remain * MemoryLayout<Float>.size)
                }
                renderFifoCount = max(0, remain)
                continue
            }

            let chunk = min(frameCount - offset, space)
            if channels >= 2 {
                for i in 0..<chunk {
                    let base = (offset + i) * channels
                    renderFifo[renderFifoCount + i] = 0.5 * (
                        interleavedStereoOrMono[base] + interleavedStereoOrMono[base + 1]
                    )
                }
            } else {
                renderFifo.advanced(by: renderFifoCount)
                    .update(from: interleavedStereoOrMono.advanced(by: offset), count: chunk)
            }
            renderFifoCount += chunk
            offset += chunk

            while renderFifoCount >= Self.frameSizeSamples {
                md_aec3_analyze_render(h, renderFifo)
                let remain = renderFifoCount - Self.frameSizeSamples
                if remain > 0 {
                    memmove(
                        renderFifo,
                        renderFifo.advanced(by: Self.frameSizeSamples),
                        remain * MemoryLayout<Float>.size
                    )
                }
                renderFifoCount = remain
            }
        }
    }

    /// 原地处理单声道麦克风采集流（支持任意帧长，如 240/256/480/512）：
    /// - 旁路态（`.bypassed`）：100% 恒等原声透传（0 改动、0 延迟、0 CPU）；
    /// - 切换期（`.fadingIn` / `.fadingOut`）：15ms（720 样本）平滑交叉淡入淡出，无爆音阶跃；
    /// - 激活态（`.engaged`）：经 10ms 帧对齐 FIFO 调用 `md_aec3_process_capture`。
    public func processMicrophoneCapture(
        _ monoBuffer: UnsafeMutablePointer<Float>,
        frameCount: Int,
        isSaturated: Bool = false
    ) {
        guard frameCount > 0 else { return }

        lock.lock()
        defer { lock.unlock() }

        if modeState == .bypassed {
            _ = checkIdleReleaseLocked(now: nowProvider())
            return
        }

        ensureHandleCreatedLocked()
        guard let h = handle else { return }

        var offset = 0
        while offset < frameCount {
            let chunk = min(frameCount - offset, scratchCapacity)
            let slicePtr = monoBuffer.advanced(by: offset)

            if modeState == .bypassed {
                // Transitioned to bypassed mid-buffer: remaining samples stay untouched identity passthrough
                break
            }

            if modeState == .engaged {
                processWetChunkLocked(
                    handle: h,
                    input: slicePtr,
                    output: slicePtr,
                    count: chunk,
                    isSaturated: isSaturated
                )
            } else {
                // Save dry samples before wet processing for smooth crossfade
                dryScratch.update(from: slicePtr, count: chunk)
                processWetChunkLocked(
                    handle: h,
                    input: dryScratch,
                    output: wetScratch,
                    count: chunk,
                    isSaturated: isSaturated
                )

                for i in 0..<chunk {
                    switch modeState {
                    case .fadingIn:
                        let t = Float(crossfadeProgress) / Float(Self.crossfadeSamples)
                        let alpha = 0.5 * (1.0 - cosf(Float.pi * t))
                        slicePtr[i] = dryScratch[i] * (1.0 - alpha) + wetScratch[i] * alpha
                        crossfadeProgress += 1
                        if crossfadeProgress >= Self.crossfadeSamples {
                            modeState = .engaged
                            crossfadeProgress = Self.crossfadeSamples
                        }
                    case .fadingOut:
                        let t = Float(crossfadeProgress) / Float(Self.crossfadeSamples)
                        let alpha = 0.5 * (1.0 - cosf(Float.pi * t))
                        // alpha: 0 -> 1 blends wet -> dry
                        slicePtr[i] = wetScratch[i] * (1.0 - alpha) + dryScratch[i] * alpha
                        crossfadeProgress += 1
                        if crossfadeProgress >= Self.crossfadeSamples {
                            modeState = .bypassed
                            crossfadeProgress = 0
                            disengagedAt = nowProvider()
                        }
                    case .engaged:
                        slicePtr[i] = wetScratch[i]
                    case .bypassed:
                        slicePtr[i] = dryScratch[i]
                    }
                }
            }

            offset += chunk
        }
    }

    // MARK: Private Helpers (Lock Held)

    private func processWetChunkLocked(
        handle h: OpaquePointer,
        input: UnsafePointer<Float>,
        output: UnsafeMutablePointer<Float>,
        count: Int,
        isSaturated: Bool
    ) {
        // Fast zero-extra-latency path when already aligned to 10ms (480 samples)
        if captureInFifoCount == 0 && captureOutFifoCount == 0 && (count % Self.frameSizeSamples == 0) {
            var pos = 0
            while pos < count {
                workFrame.update(from: input.advanced(by: pos), count: Self.frameSizeSamples)
                md_aec3_process_capture(h, workFrame, isSaturated ? 1 : 0)
                output.advanced(by: pos).update(from: workFrame, count: Self.frameSizeSamples)
                pos += Self.frameSizeSamples
            }
            return
        }

        // General arbitrary frame-length path using preallocated 10ms alignment FIFOs
        var inPos = 0
        var outPos = 0
        while inPos < count {
            let space = fifoCapacity - captureInFifoCount
            let toCopy = min(count - inPos, space)
            if toCopy > 0 {
                captureInFifo.advanced(by: captureInFifoCount)
                    .update(from: input.advanced(by: inPos), count: toCopy)
                captureInFifoCount += toCopy
                inPos += toCopy
            }

            while captureInFifoCount >= Self.frameSizeSamples {
                workFrame.update(from: captureInFifo, count: Self.frameSizeSamples)
                let remainIn = captureInFifoCount - Self.frameSizeSamples
                if remainIn > 0 {
                    memmove(
                        captureInFifo,
                        captureInFifo.advanced(by: Self.frameSizeSamples),
                        remainIn * MemoryLayout<Float>.size
                    )
                }
                captureInFifoCount = remainIn

                md_aec3_process_capture(h, workFrame, isSaturated ? 1 : 0)

                if captureOutFifoCount + Self.frameSizeSamples > fifoCapacity {
                    let drop = (captureOutFifoCount + Self.frameSizeSamples) - fifoCapacity
                    let keep = max(0, captureOutFifoCount - drop)
                    if keep > 0 {
                        memmove(captureOutFifo, captureOutFifo.advanced(by: drop), keep * MemoryLayout<Float>.size)
                    }
                    captureOutFifoCount = keep
                }
                captureOutFifo.advanced(by: captureOutFifoCount)
                    .update(from: workFrame, count: Self.frameSizeSamples)
                captureOutFifoCount += Self.frameSizeSamples
            }

            let need = count - outPos
            if need > 0 && captureOutFifoCount > 0 {
                let take = min(need, captureOutFifoCount)
                output.advanced(by: outPos).update(from: captureOutFifo, count: take)
                let remainOut = captureOutFifoCount - take
                if remainOut > 0 {
                    memmove(captureOutFifo, captureOutFifo.advanced(by: take), remainOut * MemoryLayout<Float>.size)
                }
                captureOutFifoCount = remainOut
                outPos += take
            }
        }

        // Initial sub-480 priming call before the first complete 10ms block finishes:
        // zero-fill the leading priming gap cleanly (no allocation, no garbage).
        if outPos < count {
            output.advanced(by: outPos).update(repeating: 0.0, count: count - outPos)
        }
    }

    private func ensureHandleCreatedLocked() {
        guard handle == nil else { return }
        if let created = md_aec3_create(Int32(Self.sampleRateHz), 1, 1) {
            handle = created
            md_aec3_set_stream_delay_ms(created, Int32(streamDelayMs))
        }
    }

    private func clearFifosLocked() {
        renderFifoCount = 0
        captureInFifoCount = 0
        captureOutFifoCount = 0
    }

    private func checkIdleReleaseLocked(now: TimeInterval) -> Bool {
        guard !desiredEngaged, modeState == .bypassed, let since = disengagedAt else {
            return false
        }
        guard (now - since) >= idleReleaseSeconds else {
            return false
        }
        if let h = handle {
            md_aec3_destroy(h)
            handle = nil
        }
        clearFifosLocked()
        disengagedAt = nil
        cancelIdleTimerLocked()
        return true
    }

    private func scheduleIdleTimerLocked() {
        cancelIdleTimerLocked()
        let timer = DispatchSource.makeTimerSource(queue: timerQueue)
        let delayMs = max(50, Int((idleReleaseSeconds * 1000.0).rounded()))
        timer.schedule(deadline: .now() + .milliseconds(delayMs), leeway: .milliseconds(250))
        timer.setEventHandler { [weak self] in
            _ = self?.checkIdleRelease()
        }
        timer.resume()
        idleTimer = timer
    }

    private func cancelIdleTimerLocked() {
        if let timer = idleTimer {
            timer.setEventHandler {}
            timer.cancel()
            idleTimer = nil
        }
    }
}
