import Foundation
import MiDisplayCoreFFI

// Use separate processes to exercise independent Rust key material and both native adapters.
let peer = Process()
let input = Pipe(), output = Pipe()
peer.executableURL = URL(fileURLWithPath: CommandLine.arguments[1])
peer.arguments = [RustMediaSession.capability!]
peer.standardInput = input
peer.standardOutput = output
try peer.run()
let writer = input.fileHandleForWriting, reader = output.fileHandleForReading
let hex = reader.readData(ofLength: 32).map { String(format: "%02x", $0) }.joined()
let media = RustMediaSession(local: Data(repeating: 1, count: 16), remote: Data(repeating: 2, count: 16), publicHex: hex)!
var packet = Data([77,68,65,50,0x98,0,0,240,0,0,0,1])
packet.append(Data(repeating: 0, count: 28))
packet.append(Data(repeating: 42, count: 960))
let sealed = media.process(packet, sequence: md_media_next_sequence())!
precondition(sealed.suffix(960) != packet.suffix(960))
writer.write(sealed)
let response = reader.readData(ofLength: 1000)
precondition(media.process(response, sequence: 0)?[40] == 93)
precondition(media.process(response, sequence: 0) == nil)

func checkClock() {
    var a = [UInt8](repeating: 3, count: 16), b = [UInt8](repeating: 4, count: 16)
    let handle = md_media_create(&a, &b, Array(hex.utf8), 64)!
    let clock = md_media_clock_create(Array("aaaaaaaa-0000-0000-0000-000000000000".utf8), 1, 0)!
    defer { md_media_clock_destroy(clock); md_media_destroy(handle) }
    var out = [UInt8](repeating: 0, count: 100)
    func receive(_ count: Int, _ flags: Int32) -> [UInt8] {
        var frame = Array(reader.readData(ofLength: count))
        precondition(frame.count == count)
        let arrival = Int64(AudioMonotonicClock.nowMicros())
        precondition(md_media_receive(clock, handle, &frame, count, arrival, &out) == flags)
        return frame
    }
    precondition(receive(1000, 3)[24..<28].allSatisfy { $0 == 0 })
    writer.write(Data(out))
    _ = receive(100, 0)
    let aligned = receive(1000, 1)
    let mapped = aligned[16..<24].reduce(Int64(0)) { ($0 << 8) | Int64($1) }
    precondition(abs(mapped - Int64(AudioMonotonicClock.nowMicros())) < 100_000)
    precondition(Array(aligned[24..<28]) == [0,0,117,48])
}
checkClock()

let timing = KvmInputTimingTrailer(baseUnifiedTsUs: 1000, leaseStartUnifiedTsUs: 900,
                                   firstSourceSeq: 41, relOffsetUs: [51])
let down = KvmInputBatch(sessionId: 42, flags: [.swapCmdCtrl],
                         events: [.key(hidUsage: 4, isDown: true)], timingTrailer: timing)
writer.write(try KvmInputBatchCodec.encode(down))
let up = RustNativeKvmBatch.decode(reader.readData(ofLength: 44))
precondition(up == KvmInputBatch(sessionId: 42, flags: [.swapCmdCtrl],
                                 events: [.key(hidUsage: 4, isDown: false)], timingTrailer: timing))

let request = FilePullRequestPayload(transferId: "interop", token: "test", streamId: 3, targetOs: "macos", fileChunkVersion: 3)
writer.write(try JSONEncoder().encode(request) + Data([10]))
var line = Data()
while true {
    let byte = reader.readData(ofLength: 1)
    precondition(!byte.isEmpty && line.count < 4096)
    if byte.first == 10 { break }
    line.append(byte)
}
let manifest = try JSONDecoder().decode(FileStreamManifestPayload.self, from: line)
precondition(manifest.transferId == request.transferId && manifest.fileChunkVersion == 3)
var frame = FileChunkCodec.encode(entryId: 7, data: Data(repeating: 71, count: 262144))
let wire = RustFileChunk.transform(frame, decode: false)!
precondition(wire.count < frame.count)
writer.write(wire)
try writer.close()
var reply = reader.readDataToEndOfFile()
peer.waitUntilExit()
precondition(peer.terminationStatus == 0)
frame[4] = 88
precondition(RustFileChunk.transform(reply, decode: true) == frame)
reply[10] ^= 1
precondition(RustFileChunk.transform(reply, decode: true) == nil)
print("Swift ↔ C++ media, M2 clock (+80s), replay rejection, timed KVM, transfer negotiation and verified file chunks passed")
