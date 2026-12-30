import Foundation

func runGameMouseTraceTests() {
    do {
        try checkGameMouseTrace()
        print("GameMouseTrace tests passed")
    } catch {
        fatalError("GameMouseTrace tests failed: \(error)")
    }
}

private func checkGameMouseTrace() throws {
    typealias Trace = GameMouseTrace
    // Python struct.pack('<4sHHIIIIiiQqqII', ...), including signed deltas.
    let sample = Trace.Sample(stage: .queued, flags: 3, session: 42, seq: 65537, dx: -2, dy: 3,
                              monoUs: 123456789, auxUs: 456, epsilonUs: 300, tapID: 99)
    var bytes = Data()
    sample.encode(into: &bytes)
    let hex = bytes.map { String(format: "%02x", $0) }.joined()
    precondition(hex == "4d475431020003002a000000010001000100010001000000feffffff03000000" +
                         "15cd5b070000000015cd5b0700000000c8010000000000002c01000063000000")

    for bad in ["", "-1", "+20", "020", "10", "9", "20 ", "20\n30", "20\n\n", "２０", "99999999999999999999"] {
        precondition(Trace.expiration(Data(bad.utf8), now: 10) == nil)
    }
    for good in ["20", "20\n", "20\r\n"] {
        precondition(Trace.expiration(Data(good.utf8), now: 10) == 20)
    }
    let time = Trace.TapTime(monoUs: 3_000_000, uptimeNs: 1_000_000_000, generation: 1)
    precondition(time.eventMonoUs(850_000_000) == 2_850_000)
    precondition(time.eventMonoUs(0) == 0 && time.eventMonoUs(1_000_000_001) == 0)

    let fm = FileManager.default
    let dir = fm.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
    try fm.createDirectory(at: dir, withIntermediateDirectories: true)
    defer { try? fm.removeItem(at: dir) }
    let command = dir.appendingPathComponent("active.txt")
    func output(_ id: Int) -> URL { dir.appendingPathComponent("mac-\(id).mgt") }
    func read(_ id: Int) throws -> [[UInt8]] {
        let data = try Data(contentsOf: output(id))
        precondition(data.count % 64 == 0)
        return stride(from: 0, to: data.count, by: 64).map { Array(data[$0..<($0 + 64)]) }
    }
    func number(_ row: [UInt8], _ offset: Int, _ size: Int = 4) -> UInt64 {
        var n: UInt64 = 0
        for i in 0..<size { n |= UInt64(row[offset + i]) << (8 * i) }
        return n
    }
    let trace = Trace(directory: dir)
    trace.pollOnce(now: 10)
    precondition(!trace.isActive && trace.tapTime() == nil)
    try Data("20\n".utf8).write(to: command)
    trace.pollOnce(now: 11)
    precondition(trace.isActive)
    let oldTime = trace.tapTime()!
    trace.pollOnce(now: 12) // a repeated poll must not restart the run
    var clock = PeerClockSync()
    let move = KvmInputEvent.mouseMove(dx: -2, dy: 3)
    let button = KvmInputEvent.mouseButton(.right, isDown: true)
    let key = KvmInputEvent.key(hidUsage: 123, isDown: true)
    let wheel = KvmInputEvent.mouseWheel(dx: 5, dy: -6, isContinuous: false)
    let firstTap = trace.capture(move, session: 42, time: time, eventNs: 850_000_000, clock: clock)
    precondition(firstTap != nil)
    precondition(trace.capture(key, session: 42, time: time, eventNs: 850_000_000, clock: clock) == nil)
    precondition(trace.enqueue(KvmInputBatch(sessionId: 42, events: [key, wheel]),
                               clock: clock, buildStartUs: 15, direct: nil) == nil)
    precondition(clock.recordPong(t1MonoUs: 100, t2MonoUs: 500, t3MonoUs: 600, t4MonoUs: 800))
    let clickTap = trace.capture(button, session: 42, time: time, eventNs: 860_000_000, clock: clock)
    // Preserve positions in the actual batch, including skipped keys and wheel,
    // wraparound, and a coalesced move beside a directly emitted click.
    let batch = KvmInputBatch(sessionId: 42, events: [key, move, wheel, button],
                              timingTrailer: KvmInputTimingTrailer(baseUnifiedTsUs: 1, firstSourceSeq: UInt32.max,
                                                                   relOffsetUs: [0, 1, 2, 3]))
    let original = try KvmInputBatchCodec.encode(batch)
    let delivery = trace.enqueue(batch, clock: clock, buildStartUs: 17, direct: clickTap)!
    delivery.willSend()
    delivery.didSend(durationUs: 18, success: false)
    let after = try KvmInputBatchCodec.encode(batch)
    precondition(original == after)
    let legacy = KvmInputBatch(sessionId: 42, events: [move])
    let v1 = trace.enqueue(legacy, clock: PeerClockSync(), buildStartUs: 18, direct: firstTap)!
    v1.willSend()
    v1.didSend(durationUs: 20, success: true)
    trace.pollOnce(now: 20)
    precondition(!trace.isActive)
    let rows = try read(20)
    precondition(rows.map { $0[4] } == [90, 1, 1, 2, 2, 3, 3, 4, 4, 2, 3, 4, 91])
    precondition(number(rows[1], 48, 8) == 2_850_000 && number(rows[1], 40, 8) == 0)
    precondition(rows[2][6] == 26 && number(rows[2], 24) == 2 && number(rows[2], 28) == 0)
    precondition(number(rows[2], 56) == 300 && number(rows[2], 40, 8) == 3_000_000)
    for i in [3, 5, 7] {
        precondition(number(rows[i], 12) == 0 && rows[i][6] & 1 == 1)
        precondition(number(rows[i], 60) == 0)
        precondition(number(rows[i+1], 12) == 2 && number(rows[i+1], 16) == 2)
        precondition(number(rows[i+1], 60) == number(rows[2], 60))
    }
    precondition(number(rows[3], 48, 8) == 17 && rows[7][6] == 7 && rows[8][6] == 31)
    precondition(rows[9][6] == 0 && number(rows[9], 60) == number(rows[1], 60))
    precondition(number(rows[11], 48, 8) == 20)

    // Restart, append, change IDs mid-send, then remove active.txt.
    trace.pollOnce(now: 12)
    let old = trace.enqueue(legacy, clock: clock, buildStartUs: 20, direct: firstTap)!
    try Data("30".utf8).write(to: command)
    trace.pollOnce(now: 13)
    old.willSend()
    old.didSend(durationUs: 4, success: true)
    precondition(trace.capture(move, session: 42, time: oldTime, eventNs: 850_000_000, clock: clock) == nil)
    try fm.removeItem(at: command)
    trace.pollOnce(now: 14)
    let appended = try read(20)
    precondition(appended.prefix(rows.count).elementsEqual(rows))
    precondition(appended.suffix(3).map { $0[4] } == [90, 2, 91])
    precondition(number(appended[rows.count + 1], 60) == 0)
    let second = try read(30)
    precondition(second.map { $0[4] } == [90, 91])
    trace.stopMonitoring()

    let tiny = Trace(directory: dir, capacity: 1)
    try Data("40".utf8).write(to: command)
    tiny.pollOnce(now: 15)
    let full = tiny.enqueue(legacy, clock: clock, buildStartUs: 22, direct: nil)!
    precondition(tiny.enqueue(legacy, clock: clock, buildStartUs: 23, direct: nil) == nil)
    full.willSend()
    full.didSend(durationUs: 2, success: true)
    tiny.stopMonitoring()
    let overflow = try read(40)
    precondition(overflow.map { $0[4] } == [90, 2, 92, 91] && number(overflow[2], 20) == 5)

    try Data([1]).write(to: output(50))
    try Data("50".utf8).write(to: command)
    tiny.pollOnce(now: 16)
    let malformed = try Data(contentsOf: output(50))
    precondition(!tiny.isActive && malformed == Data([1]))
}
