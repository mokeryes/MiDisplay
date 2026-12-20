#include "RustAudioSyncBridge.h"
#include "RustKvmBatch.h"
#include "RustClipboardFileBridge.h"
#include "ClipboardSyncProtocol.h"
#include <array>
#include <iostream>
#include <memory>
#include <mach/mach_time.h>

int main(int argc, char** argv)
{
    if (argc != 2) return 1;
    auto peer = AudioMixer::MediaPeerPublicHex({argv[1]});
    std::array<uint8_t, 32> key{};
    if (md_media_public_key(key.data()) != 0) return 2;
    std::array<uint8_t, 16> a{}, b{};
    a.fill(1);
    b.fill(2);
    std::unique_ptr<MdMediaSession, decltype(&md_media_destroy)> media(
        md_media_create(b.data(), a.data(), reinterpret_cast<uint8_t const*>(peer.data()), peer.size()),
        md_media_destroy);
    if (!media) return 3;
    std::cout.write(reinterpret_cast<char const*>(key.data()), key.size()).flush();
    std::array<uint8_t, 1000> packet{};
    if (!std::cin.read(reinterpret_cast<char*>(packet.data()), packet.size())) return 4;
    auto copy = packet;
    if (md_media_packet(media.get(), packet.data(), packet.size(), 0) != 0 ||
        md_media_packet(media.get(), copy.data(), copy.size(), 0) == 0 ||
        !std::all_of(packet.begin() + 40, packet.end(), [](auto x) { return x == 42; })) return 5;
    packet[40] = 93;
    auto seq = md_media_next_sequence();
    if (!seq || md_media_packet(media.get(), packet.data(), packet.size(), seq) != 0) return 6;
    std::cout.write(reinterpret_cast<char const*>(packet.data()), packet.size()).flush();

    // A second media session exercises M2 with an independent +80s boot offset.
    a.fill(3);
    b.fill(4);
    media.reset(md_media_create(b.data(), a.data(), reinterpret_cast<uint8_t const*>(peer.data()), peer.size()));
    std::unique_ptr<MdMediaClock, decltype(&md_media_clock_destroy)> clock(
        md_media_clock_create(reinterpret_cast<uint8_t const*>("bbbbbbbb-0000-0000-0000-000000000000"), 2, 1),
        md_media_clock_destroy);
    auto now = []() -> int64_t {
        mach_timebase_info_data_t timebase{};
        mach_timebase_info(&timebase);
        return static_cast<int64_t>(mach_continuous_time() * static_cast<double>(timebase.numer)
            / timebase.denom / 1000.0) + 80000000;
    };
    auto sendAudio = [&]() {
        auto frame = packet;
        PeerProtocol::WriteBe32(frame.data()+8, 2);
        PeerProtocol::WriteBeInt64(frame.data()+16, now());
        PeerProtocol::WriteBe32(frame.data()+24, 30000);
        if (md_media_packet(media.get(), frame.data(), frame.size(), md_media_next_sequence())) return false;
        std::cout.write(reinterpret_cast<char const*>(frame.data()), frame.size()).flush();
        return true;
    };
    if (!clock || !media || !sendAudio()) return 7;
    std::array<uint8_t, 100> clockRequest{}, response{};
    if (!std::cin.read(reinterpret_cast<char*>(clockRequest.data()), clockRequest.size())) return 8;
    auto replay = clockRequest;
    if (md_media_receive(clock.get(),media.get(),clockRequest.data(),clockRequest.size(),now(),response.data()) != 2) return 9;
    if (md_media_receive(clock.get(),media.get(),replay.data(),replay.size(),now(),clockRequest.data()) >= 0) return 10;
    std::cout.write(reinterpret_cast<char const*>(response.data()), response.size()).flush();
    if (!sendAudio()) return 19;

    std::array<uint8_t, 44> input{};
    if (!std::cin.read(reinterpret_cast<char*>(input.data()), input.size())) return 11;
    auto batch = SoftKvm::DecodeNativeBatchWithRust(input.data(), input.size());
    if (!batch || !batch->SwapCmdCtrl() || !batch->HasTimingTrailer() || batch->events.size() != 1 ||
        batch->events[0].eventKind != SoftKvm::InputEventKind::KeyEvent ||
        batch->timingTrailer->relOffsetUs[0] != 51) return 12;
    batch->events[0].argU8 = 0;
    auto keyUp = SoftKvm::EncodeKvmInputBatch(*batch);
    if (!keyUp) return 13;
    std::cout.write(reinterpret_cast<char const*>(keyUp->data()), keyUp->size()).flush();

    std::string request;
    if (!std::getline(std::cin, request)) return 7;
    auto pull = ClipboardSync::ParseFilePullRequest(request);
    if (!pull || pull->fileChunkVersion != 3) return 8;
    ClipboardSync::FileStreamManifestPayload manifest{};
    manifest.transferId = pull->transferId;
    manifest.fileChunkVersion = 3;
    std::cout << ClipboardSync::SerializeFileStreamManifest(manifest) << std::endl;
    std::vector<uint8_t> wire(std::istreambuf_iterator<char>(std::cin), {}), raw, reply;
    using ClipboardAndFileSync::TransformRustFileChunk;
    if (!TransformRustFileChunk(wire, true, raw) || raw.size() != 262148 || raw[3] != 7) return 9;
    raw[4] = 88;
    if (!TransformRustFileChunk(raw, false, reply)) return 10;
    std::cout.write(reinterpret_cast<char const*>(reply.data()), reply.size());
    return 0;
}
