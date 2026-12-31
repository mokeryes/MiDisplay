import Darwin
import Foundation
import os.lock

/// Local MGT1 diagnostics only. No fields here are sent to the peer.
/// Mac is the reference clock for a Mac/Windows pair.
final class GameMouseTrace: @unchecked Sendable {
    enum Stage: UInt16 {
        case tap = 1, queued = 2, sending = 3, sent = 4
        case start = 90, stop = 91, lost = 92
    }

    private enum Flag {
        static let sequence: UInt16 = 1
        static let synced: UInt16 = 2
        static let failed: UInt16 = 4
        static let button: UInt16 = 8
        static let down: UInt16 = 16
        static let rawMove: UInt16 = 32
    }

    struct Sample: Sendable {
        var stage: Stage
        var flags: UInt16 = 0
        var session: UInt32 = 0
        var seq: UInt32 = 0
        var count: UInt32 = 1
        var dx: Int32 = 0
        var dy: Int32 = 0
        var monoUs: Int64
        var auxUs: Int64 = 0
        var epsilonUs: UInt32 = 0
        var tapID: UInt32 = 0

        // Explicit fields, no Swift struct padding or host byte order on disk.
        func encode(into data: inout Data) {
            func put<T: FixedWidthInteger>(_ value: T) {
                withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) }
            }
            put(UInt32(0x3154474d)) // MGT1
            put(stage.rawValue)
            put(flags)
            put(session)
            put(seq)
            put(seq)
            put(count)
            put(dx)
            put(dy)
            put(UInt64(clamping: monoUs))
            put(flags & Flag.synced != 0 ? monoUs : Int64(0))
            put(auxUs)
            put(epsilonUs)
            put(tapID)
        }

        static func mouse(_ event: KvmInputEvent, session: UInt32, monoUs: Int64,
                          clock: PeerClockSync, seq: UInt32? = nil,
                          rawUnscaledMouseDelta: Bool = false) -> Sample? {
            var sample = Sample(stage: .tap, session: session, monoUs: monoUs)
            switch event.kind {
            case .mouseMoveRelative:
                sample.dx = event.valX
                sample.dy = event.valY
                if rawUnscaledMouseDelta {
                    sample.flags |= Flag.rawMove
                }
            case .mouseButton:
                sample.flags = Flag.button | (event.isMouseButtonDown ? Flag.down : 0)
                sample.dx = Int32(event.code)
            default:
                return nil
            }
            if let seq {
                sample.flags |= Flag.sequence
                sample.seq = seq
            }
            if clock.isSynchronized {
                sample.flags |= Flag.synced
                sample.epsilonUs = UInt32(clamping: clock.epsilonUs)
            }
            return sample
        }
    }

    struct TapTime {
        let monoUs: Int64
        let uptimeNs: UInt64
        let generation: UInt64

        // The input protocol bounds backdating to 50 ms. Keep the full delay here,
        // including a main-thread stall, without changing the protocol timestamp.
        func eventMonoUs(_ normalizedEventNs: UInt64) -> Int64 {
            guard normalizedEventNs > 0, normalizedEventNs <= uptimeNs else { return 0 }
            return max(0, monoUs - Int64((uptimeNs - normalizedEventNs) / 1_000))
        }
    }

    struct Tap {
        fileprivate let generation: UInt64
        fileprivate let id: UInt32
        fileprivate let session: UInt32
        fileprivate let event: KvmInputEvent
    }

    // Retain only mouse records on the existing send queue. The sender never
    // retains a keyboard event or an unfiltered batch for tracing.
    struct Delivery: Sendable {
        fileprivate let owner: GameMouseTrace
        fileprivate let generation: UInt64
        fileprivate let samples: [Sample]

        func willSend() {
            owner.record(self, stage: .sending, at: PeerClockSync.monotonicNowUs())
        }

        func didSend(durationUs: Int64, success: Bool) {
            owner.record(self, stage: .sent, at: PeerClockSync.monotonicNowUs(), auxUs: durationUs, failed: !success)
        }
    }

    private let directory: URL
    private let capacity: Int
    private let lockPtr: UnsafeMutablePointer<os_unfair_lock>
    // Producers only hold lock for scalar updates and appending to preallocated
    // storage. Never serialize, perform I/O, or dispatch a block per sample here.
    private var enabled = false
    private var generation: UInt64 = 0
    private var nextTap: UInt32 = 0
    private var pending: [Sample] = []
    private var dropped: UInt32 = 0
    private var inFlight = 0

    private let writer = DispatchQueue(label: "com.midisplay.game-mouse.trace", qos: .utility)
    // Writer queue only.
    private var pollTimer: DispatchSourceTimer?
    private var flushTimer: DispatchSourceTimer?
    private var runID: Int64?
    private var output: FileHandle?
    private var spare: [Sample] = []

    init(directory: URL = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Logs/MiDisplay/GameMouse"), capacity: Int = 4096) {
        self.directory = directory
        self.capacity = max(1, capacity)
        let ptr = UnsafeMutablePointer<os_unfair_lock>.allocate(capacity: 1)
        ptr.initialize(to: os_unfair_lock())
        self.lockPtr = ptr
    }

    deinit {
        lockPtr.deinitialize(count: 1)
        lockPtr.deallocate()
    }

    @inline(__always)
    private func withLock<R>(_ body: () -> R) -> R {
        os_unfair_lock_lock(lockPtr)
        defer { os_unfair_lock_unlock(lockPtr) }
        return body()
    }

    var isActive: Bool {
        withLock { enabled }
    }

    func tapTime() -> TapTime? {
        let (active, currentGen) = withLock { (enabled, generation) }
        guard active else { return nil }
        return TapTime(monoUs: PeerClockSync.monotonicNowUs(), uptimeNs: DispatchTime.now().uptimeNanoseconds,
                       generation: currentGen)
    }

    func capture(_ event: KvmInputEvent, session: UInt32, time: TapTime,
                 eventNs: UInt64, clock: PeerClockSync,
                 rawUnscaledMouseDelta: Bool = false) -> Tap? {
        guard var sample = Sample.mouse(event, session: session, monoUs: time.monoUs,
                                        clock: clock, rawUnscaledMouseDelta: rawUnscaledMouseDelta) else { return nil }
        sample.auxUs = time.eventMonoUs(eventNs)
        return withLock {
            guard enabled, time.generation == generation else { return nil }
            sample.tapID = nextTap == UInt32.max ? 1 : nextTap + 1
            guard append(sample) else { return nil }
            nextTap = sample.tapID
            return Tap(generation: generation, id: nextTap, session: session, event: event)
        }
    }

    func enqueue(_ batch: KvmInputBatch, clock: PeerClockSync, buildStartUs: Int64,
                 direct: Tap? = nil, directByIndex: [Tap?]? = nil) -> Delivery? {
        var samples: [Sample] = []
        var matchedGenerations: [UInt64?] = []
        samples.reserveCapacity(batch.events.count)
        matchedGenerations.reserveCapacity(batch.events.count)
        var remainingDirect = direct
        let rawMove = batch.flags.contains(.rawUnscaledMouseDelta)
        for (index, event) in batch.events.enumerated() {
            guard var sample = Sample.mouse(event, session: batch.sessionId, monoUs: 0,
                                            clock: clock, seq: batch.timingTrailer?.eventSourceSeq(at: index),
                                            rawUnscaledMouseDelta: rawMove) else { continue }
            sample.stage = .queued
            sample.auxUs = buildStartUs
            var matchedGen: UInt64?
            if let directByIndex, index < directByIndex.count {
                if let indexedTap = directByIndex[index],
                   indexedTap.session == batch.sessionId,
                   indexedTap.event == event {
                    sample.tapID = indexedTap.id
                    matchedGen = indexedTap.generation
                }
            } else if let candidate = remainingDirect,
                      candidate.session == batch.sessionId,
                      candidate.event == event {
                sample.tapID = candidate.id
                matchedGen = candidate.generation
                remainingDirect = nil
            }
            samples.append(sample)
            matchedGenerations.append(matchedGen)
        }
        guard !samples.isEmpty else { return nil }
        let now = PeerClockSync.monotonicNowUs()
        return withLock {
            guard enabled else { return nil }
            // A blocked TCP send must not cause unbounded trace allocations.
            guard inFlight + samples.count <= capacity else {
                dropped &+= UInt32(clamping: samples.count * 3)
                return nil
            }
            inFlight += samples.count
            for i in samples.indices {
                samples[i].monoUs = now
                if let gen = matchedGenerations[i], gen != generation {
                    samples[i].tapID = 0
                }
                append(samples[i])
            }
            return Delivery(owner: self, generation: generation, samples: samples)
        }
    }

    private func record(_ delivery: Delivery, stage: Stage, at monoUs: Int64,
                        auxUs: Int64 = 0, failed: Bool = false) {
        withLock {
            if stage == .sent { inFlight -= delivery.samples.count }
            guard enabled, delivery.generation == generation else { return }
            for var sample in delivery.samples {
                sample.stage = stage
                sample.monoUs = monoUs
                sample.auxUs = auxUs
                if failed { sample.flags |= Flag.failed }
                append(sample)
            }
        }
    }

    @discardableResult
    private func append(_ sample: Sample) -> Bool {
        guard pending.count < capacity else {
            dropped &+= 1
            return false
        }
        pending.append(sample)
        return true
    }

    func startMonitoring() {
        writer.async { [weak self] in
            guard let self, self.pollTimer == nil else { return }
            let timer = DispatchSource.makeTimerSource(queue: self.writer)
            timer.schedule(deadline: .now(), repeating: .seconds(1), leeway: .milliseconds(50))
            timer.setEventHandler { [weak self] in self?.poll(now: Int64(Date().timeIntervalSince1970)) }
            self.pollTimer = timer
            timer.resume()
        }
    }

    func stopMonitoring() {
        writer.sync {
            pollTimer?.cancel()
            pollTimer = nil
            closeRun()
        }
    }

    static func expiration(_ data: Data, now: Int64) -> Int64? {
        guard data.count <= 21 else { return nil }
        var line = data[...]
        if line.last == 10 {
            line = line.dropLast()
            if line.last == 13 { line = line.dropLast() }
        }
        guard !line.isEmpty, line.first != 48, line.allSatisfy({ (48...57).contains($0) }),
              let expiry = Int64(String(decoding: line, as: UTF8.self)), expiry > now else { return nil }
        return expiry
    }

    private func readCommand(now: Int64) -> Int64? {
        let path = directory.appendingPathComponent("active.txt").path
        let fd = Darwin.open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)
        guard fd >= 0 else { return nil }
        defer { Darwin.close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG,
              st.st_size > 0, st.st_size <= 21 else { return nil }
        var data = Data(count: Int(st.st_size))
        let n = data.withUnsafeMutableBytes { (bytes: UnsafeMutableRawBufferPointer) in
            Darwin.read(fd, bytes.baseAddress!, bytes.count)
        }
        guard n == data.count else { return nil }
        return Self.expiration(data, now: now)
    }

    // Synchronous entry for deterministic tests without a timer or sleeps.
    func pollOnce(now: Int64) { writer.sync { poll(now: now) } }

    private func poll(now: Int64) {
        let requested = readCommand(now: now)
        guard requested != runID else { return }
        closeRun()
        guard let requested else { return }
        let path = directory.appendingPathComponent("mac-\(requested).mgt").path
        let fd = Darwin.open(path, O_WRONLY | O_CLOEXEC | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK, mode_t(0o600))
        guard fd >= 0 else { return }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG, st.st_size % 64 == 0 else {
            Darwin.close(fd)
            return
        }
        output = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        runID = requested
        spare.reserveCapacity(capacity + 2)
        let startMonoUs = PeerClockSync.monotonicNowUs()
        withLock {
            pending.removeAll(keepingCapacity: true)
            pending.reserveCapacity(capacity + 2)
            dropped = 0
            pending.append(Sample(stage: .start, monoUs: startMonoUs))
        }
        flush()
        guard runID != nil else { return }
        withLock {
            generation &+= 1
            // Appending after an app restart must not reuse IDs from this file.
            nextTap = UInt32(clamping: st.st_size / 64)
            enabled = true
        }
        guard pollTimer != nil else { return }
        let timer = DispatchSource.makeTimerSource(queue: writer)
        timer.schedule(deadline: .now() + .milliseconds(100), repeating: .milliseconds(100), leeway: .milliseconds(20))
        timer.setEventHandler { [weak self] in self?.flush() }
        flushTimer = timer
        timer.resume()
    }

    private func flush(stopping: Bool = false) {
        guard let output else { return }
        let lost: UInt32 = withLock {
            if stopping { enabled = false }
            swap(&pending, &spare)
            let count = dropped
            dropped = 0
            return count
        }
        if lost > 0 {
            spare.append(Sample(stage: .lost, count: lost, monoUs: PeerClockSync.monotonicNowUs()))
        }
        if stopping { spare.append(Sample(stage: .stop, monoUs: PeerClockSync.monotonicNowUs())) }
        guard !spare.isEmpty else { return }
        var data = Data(capacity: spare.count * 64)
        for sample in spare { sample.encode(into: &data) }
        spare.removeAll(keepingCapacity: true)
        do {
            try output.write(contentsOf: data)
        } catch {
            // No retries on the input path or appending beyond a partial record.
            withLock {
                enabled = false
                dropped = 0
                pending.removeAll(keepingCapacity: true)
            }
            detachOutput()
        }
    }

    private func closeRun() {
        flush(stopping: true)
        detachOutput()
    }

    private func detachOutput() {
        flushTimer?.cancel()
        flushTimer = nil
        try? output?.close()
        output = nil
        runID = nil
    }
}
