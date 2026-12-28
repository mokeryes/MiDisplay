#include "ClipboardAndFileSync.h"
#include "ClipboardSyncProtocol.h"
#include "TransferCapsuleHud.h"
#include "TrayProtocol.h"
#include "PeerProtocol.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    void Fail(char const* expr, int line)
    {
        std::cerr << "  FAIL (line " << line << "): " << expr << "\n";
        ++g_failed;
    }

#define EXPECT_TRUE(cond) do { if (!(cond)) { Fail(#cond, __LINE__); return; } } while (0)
#define EXPECT_EQ(a, b) do { if (!((a) == (b))) { Fail(#a " == " #b, __LINE__); return; } } while (0)
#define EXPECT_NEAR(a, b, eps) do { if (std::fabs((a) - (b)) > (eps)) { Fail(#a " ~= " #b, __LINE__); return; } } while (0)

    void RunTest(char const* name, void (*fn)())
    {
        int beforeFail = g_failed;
        fn();
        if (g_failed == beforeFail)
        {
            ++g_passed;
            std::cout << "  ✓ " << name << "\n";
        }
        else
        {
            std::cout << "  ✗ " << name << "\n";
        }
    }

    struct ScopedTempDir
    {
        std::filesystem::path path;

        explicit ScopedTempDir(std::string const& tag)
        {
            path = std::filesystem::temp_directory_path()
                / ("midisplay_w3_test_" + tag + "_" + ClipboardSync::GenerateRandomHex(4));
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
        }

        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    void WriteFileBytes(std::filesystem::path const& path, std::vector<uint8_t> const& data)
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!data.empty())
        {
            f.write(reinterpret_cast<char const*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
    }

    void WriteFileString(std::filesystem::path const& path, std::string_view text)
    {
        std::vector<uint8_t> bytes(text.begin(), text.end());
        WriteFileBytes(path, bytes);
    }

    std::vector<uint8_t> ReadFileBytes(std::filesystem::path const& path)
    {
        std::ifstream f(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    // 1. Wire Contract 0x20..0x2A 字节枚举对齐与全量 JSON/二进制编解码往返
    void TestWireEnumsAndCodecs()
    {
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::ClipboardText), 0x20u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::ClipboardBlobStart), 0x21u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::ClipboardBlobChunk), 0x22u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::ClipboardBlobEnd), 0x23u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::RemoteFileIndex), 0x24u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FilePullRequest), 0x25u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FileStreamManifest), 0x26u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FileTreeEntry), 0x27u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FileChunkData), 0x28u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FileStreamEnd), 0x29u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::FileTransferControl), 0x2Au);

        // 0x20 ClipboardText
        ClipboardSync::ClipboardTextPayload textPkt{ 12, "host-win-01", "你好 MiDisplay\nLine 2 \"quoted\"" };
        auto textParsed = ClipboardSync::ParseClipboardText(ClipboardSync::SerializeClipboardText(textPkt));
        EXPECT_TRUE(textParsed.has_value());
        EXPECT_EQ(*textParsed, textPkt);

        // 0x21 / 0x23 ClipboardBlobStart & End
        ClipboardSync::ClipboardBlobStartPayload blobStart{
            13, "host-mac-01", "image/png", 482910,
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        };
        auto blobStartParsed = ClipboardSync::ParseClipboardBlobStart(ClipboardSync::SerializeClipboardBlobStart(blobStart));
        EXPECT_TRUE(blobStartParsed.has_value());
        EXPECT_EQ(*blobStartParsed, blobStart);

        ClipboardSync::ClipboardBlobEndPayload blobEnd{ 13, true };
        auto blobEndParsed = ClipboardSync::ParseClipboardBlobEnd(ClipboardSync::SerializeClipboardBlobEnd(blobEnd));
        EXPECT_TRUE(blobEndParsed.has_value());
        EXPECT_EQ(*blobEndParsed, blobEnd);

        // 0x24 RemoteFileIndex
        ClipboardSync::RemoteFileIndexPayload idx{};
        idx.clock = 14;
        idx.originHostId = "host-mac-01";
        idx.cleared = false;
        idx.token = ClipboardSync::GenerateCapabilityToken();
        idx.itemCount = 2;
        idx.hasDirectories = true;
        idx.knownBytes = 4194304;
        idx.items = {
            { "Architecture.pdf", false, 4194304 },
            { "DatasetFolder", true, 0 }
        };
        auto idxParsed = ClipboardSync::ParseRemoteFileIndex(ClipboardSync::SerializeRemoteFileIndex(idx));
        EXPECT_TRUE(idxParsed.has_value());
        EXPECT_EQ(*idxParsed, idx);

        // 0x25 FilePullRequest
        ClipboardSync::FilePullRequestPayload pull{ "tr-7c9e6679", idx.token, 101, "windows" };
        auto pullParsed = ClipboardSync::ParseFilePullRequest(ClipboardSync::SerializeFilePullRequest(pull));
        EXPECT_TRUE(pullParsed.has_value());
        EXPECT_EQ(*pullParsed, pull);

        // 0x26 FileStreamManifest
        ClipboardSync::FileStreamManifestPayload mf{ "tr-7c9e6679", true, "", true, 48, 1073741824ULL };
        auto mfParsed = ClipboardSync::ParseFileStreamManifest(ClipboardSync::SerializeFileStreamManifest(mf));
        EXPECT_TRUE(mfParsed.has_value());
        EXPECT_EQ(*mfParsed, mf);

        // 0x27 FileTreeEntry
        ClipboardSync::FileTreeEntryPayload te{ "tr-7c9e6679", 7, "dir", "DatasetFolder/EmptySubDir", 0, 0755, 1765756900000LL };
        auto teParsed = ClipboardSync::ParseFileTreeEntry(ClipboardSync::SerializeFileTreeEntry(te));
        EXPECT_TRUE(teParsed.has_value());
        EXPECT_EQ(*teParsed, te);

        // 0x28 FileChunkData binary layout [4B uint32_be entryId][raw bytes]
        uint8_t const sample[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x42 };
        auto frame = ClipboardSync::EncodeFileChunkData(0x01020304u, sample, sizeof(sample));
        EXPECT_EQ(frame.size(), 9u);
        EXPECT_EQ(frame[0], 0x01u);
        EXPECT_EQ(frame[1], 0x02u);
        EXPECT_EQ(frame[2], 0x03u);
        EXPECT_EQ(frame[3], 0x04u);
        uint32_t decEntryId = 0;
        uint8_t const* decPtr = nullptr;
        size_t decLen = 0;
        EXPECT_TRUE(ClipboardSync::DecodeFileChunkData(frame.data(), frame.size(), decEntryId, decPtr, decLen));
        EXPECT_EQ(decEntryId, 0x01020304u);
        EXPECT_EQ(decLen, sizeof(sample));
        EXPECT_EQ(decPtr[4], 0x42u);

        // 0x29 FileStreamEnd
        ClipboardSync::FileStreamEndPayload fend{
            "tr-7c9e6679", "file", 2, true,
            "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03",
            4194304, 1
        };
        auto fendParsed = ClipboardSync::ParseFileStreamEnd(ClipboardSync::SerializeFileStreamEnd(fend));
        EXPECT_TRUE(fendParsed.has_value());
        EXPECT_EQ(*fendParsed, fend);

        // 0x2A FileTransferControl
        ClipboardSync::FileTransferControlPayload ctrl{ "tr-7c9e6679", "progress", "", 524288, 4194304 };
        auto ctrlParsed = ClipboardSync::ParseFileTransferControl(ClipboardSync::SerializeFileTransferControl(ctrl));
        EXPECT_TRUE(ctrlParsed.has_value());
        EXPECT_EQ(*ctrlParsed, ctrl);
    }

    // 2. Last-Copy-Wins 时钟仲裁、自写抑制守卫、能力令牌与 RemoteFileIndex 瞬时失效
    void TestClockRestartAndReconnect()
    {
        using ClipboardSync::ClipboardStateMachine;
        ClipboardStateMachine survivor("mac"), restarted("win");
        for (int i = 0; i < 7; ++i) survivor.OnLocalCopyText();
        PeerProtocol::PeerHostTopology hello{};
        hello.hostId = "mac";
        auto legacy = PeerProtocol::ParsePeerHostTopology(PeerProtocol::SerializePeerHostTopology(hello));
        EXPECT_TRUE(legacy && legacy->clipboardClock == 0);
        hello.clipboardClock = survivor.ClockWatermark();
        auto parsed = PeerProtocol::ParsePeerHostTopology(PeerProtocol::SerializePeerHostTopology(hello));
        EXPECT_TRUE(parsed && parsed->clipboardClock == 7);
        restarted.ObserveClock(parsed->clipboardClock);
        EXPECT_EQ(restarted.CurrentClock(), 0u);
        EXPECT_EQ(restarted.ActiveKind(), ClipboardSync::ClipboardStateKind::None);
        EXPECT_TRUE(survivor.OnRemoteText({restarted.OnLocalCopyText(), "win", "first"}));
        EXPECT_TRUE(restarted.OnRemoteText({survivor.OnLocalCopyText(), "mac", "reply"}));

        // A higher hello after reconnect and a delayed old hello must not roll back.
        survivor.ObserveClock(1800000000000ULL);
        survivor.OnLocalCopyBlob();
        restarted.ObserveClock(survivor.ClockWatermark());
        restarted.ObserveClock(1);
        restarted.ObserveClock(UINT64_MAX);
        EXPECT_EQ(restarted.OnLocalCopyText(), 1800000000002ULL);
        EXPECT_TRUE(survivor.OnRemoteText({restarted.CurrentClock(), "win", "重连"}));
        EXPECT_TRUE(!survivor.OnRemoteText({8, "win", "stale"}));
        EXPECT_TRUE(restarted.OnRemoteText({survivor.OnLocalCopyText(), "mac", "return"}));

        ClipboardStateMachine first("new");
        first.ObserveClock(90);
        EXPECT_TRUE(first.OnRemoteText({90, "mac", "already in flight"}));
        EXPECT_TRUE(!first.OnRemoteText({90, "mac", "duplicate"}));
        EXPECT_EQ(first.OnLocalCopyBlob(), 91u);
    }

    void TestClipboardClockWireValidation()
    {
        using namespace ClipboardSync;
        // Reject the entire payload on a malformed clock. Never reinterpret it as legacy zero.
        for (std::string value : { "-1", "1.0", "1e0", "1.5", "true", "null", "\"42\"", "[]", "{}",
                                   "9007199254740992", "9223372036854775807", "18446744073709551615" })
        {
            auto prefix = R"({"clock":)" + value;
            EXPECT_TRUE(!ParseClipboardClock(prefix + "}"));
            EXPECT_TRUE(!ParseClipboardText(prefix + R"(,"originHostId":"mac","text":"x"})"));
            EXPECT_TRUE(!ParseClipboardBlobStart(prefix + R"(,"originHostId":"mac","mime":"image/png","totalBytes":1,"sha256":")"
                                                 + std::string(64, 'a') + R"("})"));
            EXPECT_TRUE(!ParseClipboardBlobEnd(prefix + R"(,"ok":true})"));
            EXPECT_TRUE(!ParseRemoteFileIndex(prefix + R"(,"originHostId":"mac","cleared":true})"));
            auto hello = PeerProtocol::ParsePeerHostTopology(R"({"hostId":"mac","clipboardClock":)" + value
                + R"(,"clipboardClockRequest":)" + value + R"(,"clipboardClockReply":)" + value + "}");
            EXPECT_TRUE(hello && !hello->hasClipboardClock && hello->clipboardClock == 0);
            EXPECT_TRUE(!hello->clipboardClockRequest && !hello->clipboardClockReply);
        }
        EXPECT_TRUE(!ParseClipboardBlobEnd(R"({"ok":true})"));
        EXPECT_TRUE(!ParseClipboardText(R"({"clock":01,"originHostId":"mac","text":"x"})"));
        EXPECT_TRUE(!ParseClipboardText(R"({"clock":-01,"originHostId":"mac","text":"x"})"));
        for (uint64_t clock : { 0ULL, 9007199254740991ULL })
        {
            EXPECT_EQ(ParseClipboardClock(SerializeClipboardText({clock, "mac", "x"})), clock);
            auto text = ParseClipboardText(SerializeClipboardText({clock, "mac", "x"}));
            auto blob = ParseClipboardBlobStart(SerializeClipboardBlobStart(
                {clock, "mac", "image/png", 1, std::string(64, 'a')}));
            auto end = ParseClipboardBlobEnd(SerializeClipboardBlobEnd({clock, true}));
            RemoteFileIndexPayload index{};
            index.clock = clock;
            index.originHostId = "mac";
            auto files = ParseRemoteFileIndex(SerializeRemoteFileIndex(index));
            EXPECT_TRUE(text && text->clock == clock && blob && blob->clock == clock);
            EXPECT_TRUE(end && end->clock == clock && files && files->clock == clock);
        }
        auto zero = PeerProtocol::ParsePeerHostTopology(
            R"({"hostId":"mac","clipboardClock":0,"clipboardClockRequest":0,"clipboardClockReply":0})");
        EXPECT_TRUE(zero && zero->hasClipboardClock && !zero->clipboardClockRequest && !zero->clipboardClockReply);
        EXPECT_TRUE(SerializeClipboardText({UINT64_MAX, "win", "x"}).empty());
        EXPECT_TRUE(SerializeClipboardBlobStart({UINT64_MAX, "win", "image/png", 1, std::string(64, 'a')}).empty());
        EXPECT_TRUE(SerializeClipboardBlobEnd({UINT64_MAX, true}).empty());
        RemoteFileIndexPayload badIndex{};
        badIndex.clock = UINT64_MAX;
        EXPECT_TRUE(SerializeRemoteFileIndex(badIndex).empty());
        PeerProtocol::PeerHostTopology badHello{};
        badHello.hostId = "win";
        badHello.clipboardClock = badHello.clipboardClockRequest = badHello.clipboardClockReply = UINT64_MAX;
        EXPECT_EQ(PeerProtocol::SerializePeerHostTopology(badHello).find("clipboardClock"), std::string::npos);
    }

    void TestClipboardClockStateValidation()
    {
        using namespace ClipboardSync;
        ClipboardStateMachine sm("win");
        EXPECT_EQ(sm.OnLocalCopyFiles("file", { "sample.txt" }), 1u);
        for (uint64_t invalid : { (1ULL << 42) + 2, 9007199254740991ULL, 18446744073709551615ULL })
        {
            EXPECT_TRUE(!sm.ObserveClock(invalid));
            EXPECT_TRUE(!sm.ShouldAcceptRemote(invalid, "mac"));
            EXPECT_TRUE(!sm.OnRemoteText({invalid, "mac", "x"}));
            EXPECT_TRUE(!sm.OnRemoteBlob({invalid, "mac", "image/png", 1, std::string(64, 'a')}));
            RemoteFileIndexPayload index{};
            index.clock = invalid;
            index.originHostId = "mac";
            EXPECT_TRUE(!sm.OnRemoteFileIndex(index));
            EXPECT_EQ(sm.ClockWatermark(), 1u);
            EXPECT_TRUE(sm.ValidatePullToken("file"));
        }
        EXPECT_TRUE(sm.ObserveClock((1ULL << 42) + 1));
        EXPECT_EQ(sm.OnLocalCopyBlob(), (1ULL << 42) + 2);
        EXPECT_EQ(sm.OnLocalCopyText(), (1ULL << 42) + 3);

        // Repeated plausible increments must never overflow the JSON-safe range.
        for (uint64_t step = 2; step < 2048; ++step)
            EXPECT_TRUE(sm.ObserveClock(step << 42));
        EXPECT_TRUE(sm.ObserveClock(9007199254740990ULL));
        EXPECT_EQ(sm.OnLocalCopyText(), 9007199254740991ULL);
        EXPECT_EQ(sm.OnLocalCopyBlob(), 0u);
        EXPECT_EQ(sm.OnLocalCopyFiles("fresh", { "test" }), 0u);
        EXPECT_EQ(sm.OnLocalCopyText(), 0u);
        EXPECT_EQ(sm.CurrentClock(), 9007199254740991ULL);
        EXPECT_EQ(sm.ActiveKind(), ClipboardStateKind::LocalText);
        EXPECT_TRUE(!sm.ValidatePullToken("fresh"));
    }

    void TestClipboardClockHandshake()
    {
        ClipboardSync::ClipboardStateMachine win("win"), mac("mac");
        ClipboardSync::ClipboardClockHandshake gate;
        auto receiveHello = [&](PeerProtocol::PeerHostTopology const& hello) {
            return hello.hasClipboardClock && win.ObserveClock(hello.clipboardClock)
                && gate.AcceptReply(hello.clipboardClockReply);
        };
        auto wire = [](PeerProtocol::PeerHostTopology const& hello) {
            return PeerProtocol::ParsePeerHostTopology(PeerProtocol::SerializePeerHostTopology(hello));
        };
        EXPECT_TRUE(!gate.Ready() && !gate.AcceptReply(0) && !gate.AllowLegacy());
        gate.Begin(0);
        PeerProtocol::PeerHostTopology hello{};
        hello.hostId = "mac";
        auto legacy = wire(hello);
        EXPECT_TRUE(legacy && !legacy->hasClipboardClock && !receiveHello(*legacy));
        EXPECT_TRUE(gate.AllowLegacy() && gate.Ready() && !gate.AllowLegacy());

        // Re-enable after the peer made copies during the disabled interval.
        gate.Begin(1);
        EXPECT_TRUE(!gate.Ready() && gate.RequestId() == 1);
        EXPECT_TRUE(mac.ObserveClock(1700000000123ULL));
        hello.clipboardClock = mac.OnLocalCopyBlob();
        auto stale = wire(hello);
        EXPECT_TRUE(stale && !receiveHello(*stale) && !gate.Ready());
        gate.Reset();
        EXPECT_TRUE(!gate.Ready() && !gate.AcceptReply(1));
        gate.Begin(9007199254740991ULL);
        PeerProtocol::PeerHostTopology request{};
        request.hostId = "win";
        request.clipboardClockRequest = gate.RequestId();
        auto parsed = wire(request);
        EXPECT_TRUE(parsed && parsed->clipboardClockRequest == 9007199254740991ULL && !parsed->clipboardClockReply);

        hello.clipboardClockReply = 1; // late reply from the previous generation
        auto late = wire(hello);
        EXPECT_TRUE(late && !receiveHello(*late) && !gate.Ready());
        hello.clipboardClockReply = parsed->clipboardClockRequest;
        hello.clipboardClock = 0;
        auto missing = wire(hello);
        EXPECT_TRUE(missing && !receiveHello(*missing) && !gate.Ready());
        hello.clipboardClock = 9007199254740991ULL;
        auto implausible = wire(hello);
        EXPECT_TRUE(implausible && !receiveHello(*implausible) && !gate.Ready());
        hello.clipboardClock = mac.OnLocalCopyText();
        auto reply = wire(hello);
        EXPECT_TRUE(reply && !reply->clipboardClockRequest && receiveHello(*reply));
        EXPECT_TRUE(gate.Ready() && !receiveHello(*reply) && !gate.AllowLegacy());
        EXPECT_EQ(win.CurrentClock(), 0u);
        EXPECT_TRUE(mac.OnRemoteText({win.OnLocalCopyText(), "win", "pending"}));
        EXPECT_TRUE(!win.OnRemoteText({hello.clipboardClock, "mac", "late copy"}));

        gate.Begin(0);
        EXPECT_TRUE(!gate.Ready() && receiveHello(*stale) && gate.Ready());
        EXPECT_EQ(win.ClockWatermark(), mac.ClockWatermark());
        // A simultaneous copy is resolved identically on both peers.
        auto w = win.OnLocalCopyText(), m = mac.OnLocalCopyText();
        EXPECT_EQ(w, m);
        EXPECT_TRUE(mac.OnRemoteText({w, "win", "winner"}));
        EXPECT_TRUE(!win.OnRemoteText({m, "mac", "loser"}));
        EXPECT_EQ(win.CurrentOriginHostId(), mac.CurrentOriginHostId());
    }

    void TestClipboardDisabledObservation()
    {
        using namespace ClipboardSync;
        ClipboardStateMachine win("win"), mac("mac");
        ClipboardClockHandshake gate;
        auto text = SerializeClipboardText({mac.OnLocalCopyText(), "mac", "disabled"});
        RemoteFileIndexPayload files{};
        files.clock = mac.OnLocalCopyFiles("token", { "sample.txt" });
        files.originHostId = "mac";
        files.token = "token";
        files.itemCount = 1;
        ClipboardBlobStartPayload image{mac.OnLocalCopyBlob(), "mac", "image/png", 1, Sha256Hex("x")};
        for (auto const& packet : {text, SerializeRemoteFileIndex(files), SerializeClipboardBlobStart(image)})
        {
            auto clock = ParseClipboardClock(packet);
            EXPECT_TRUE(clock && win.ObserveClock(*clock));
            EXPECT_EQ(win.CurrentClock(), 0u);
            EXPECT_EQ(win.ActiveKind(), ClipboardStateKind::None);
            EXPECT_TRUE(!win.IsRemoteFileIndexArmed() && !gate.Ready());
        }
        EXPECT_EQ(win.ClockWatermark(), 3u);
        gate.Begin(4);
        EXPECT_TRUE(!gate.AcceptReply(3) && !gate.Ready());
        EXPECT_TRUE(gate.AllowLegacy());
        auto first = win.OnLocalCopyText();
        EXPECT_EQ(first, 4u);
        EXPECT_TRUE(mac.OnRemoteText({first, "win", "new"}));
        EXPECT_TRUE(!win.OnRemoteBlob(image));
        EXPECT_TRUE(!win.OnRemoteFileIndex(files) && !win.IsRemoteFileIndexArmed());
        EXPECT_EQ(win.ActiveKind(), ClipboardStateKind::LocalText);
    }

    void TestLastCopyWinsAndInvalidation()
    {
        ClipboardSync::ClipboardStateMachine sm("host-b");

        // 本机首次复制文本 -> clock = 1
        EXPECT_EQ(sm.OnLocalCopyText(), 1u);
        EXPECT_EQ(sm.ActiveKind(), ClipboardSync::ClipboardStateKind::LocalText);
        EXPECT_TRUE(!sm.IsRemoteFileIndexArmed());

        // 同 clock=1，对端 host-a < host-b -> 拒绝
        ClipboardSync::ClipboardTextPayload staleTie{ 1, "host-a", "lose tie" };
        EXPECT_TRUE(!sm.OnRemoteText(staleTie));
        EXPECT_EQ(sm.CurrentOriginHostId(), "host-b");

        // 同 clock=1，对端 host-z > host-b -> 胜出
        ClipboardSync::ClipboardTextPayload winTie{ 1, "host-z", "win tie" };
        EXPECT_TRUE(sm.OnRemoteText(winTie));
        EXPECT_EQ(sm.CurrentOriginHostId(), "host-z");

        // 对端发来 clock=5 的 RemoteFileIndex -> 进入 armed 状态
        ClipboardSync::RemoteFileIndexPayload remoteIdx{};
        remoteIdx.clock = 5;
        remoteIdx.originHostId = "host-z";
        remoteIdx.cleared = false;
        remoteIdx.token = ClipboardSync::GenerateCapabilityToken();
        remoteIdx.itemCount = 1;
        remoteIdx.knownBytes = 12345;
        remoteIdx.items.push_back({ "Deck.pptx", false, 12345 });
        EXPECT_TRUE(sm.OnRemoteFileIndex(remoteIdx));
        EXPECT_TRUE(sm.IsRemoteFileIndexArmed());

        // 过时 clock=4 的文本无法覆盖
        ClipboardSync::ClipboardTextPayload oldText{ 4, "host-z", "old" };
        EXPECT_TRUE(!sm.OnRemoteText(oldText));
        EXPECT_TRUE(sm.IsRemoteFileIndexArmed());

        // 本机新复制文本 -> clock 跳升至 max(5,5)+1 = 6，且 RemoteFileIndex 瞬间失效
        EXPECT_EQ(sm.OnLocalCopyText(), 6u);
        EXPECT_TRUE(!sm.IsRemoteFileIndexArmed());

        // 再次武装 RemoteFileIndex (clock=7)，随后收到 cleared=true (clock=8) -> 失效
        remoteIdx.clock = 7;
        EXPECT_TRUE(sm.OnRemoteFileIndex(remoteIdx));
        EXPECT_TRUE(sm.IsRemoteFileIndexArmed());

        ClipboardSync::RemoteFileIndexPayload clearIdx{};
        clearIdx.clock = 8;
        clearIdx.originHostId = "host-z";
        clearIdx.cleared = true;
        EXPECT_TRUE(sm.OnRemoteFileIndex(clearIdx));
        EXPECT_TRUE(!sm.IsRemoteFileIndexArmed());

        // 本机文件令牌授权可重复拉取，直到下一次复制覆盖
        std::string tok = ClipboardSync::GenerateCapabilityToken();
        EXPECT_EQ(sm.OnLocalCopyFiles(tok, { std::filesystem::path("demo.bin") }), 9u);
        EXPECT_TRUE(sm.ValidatePullToken(tok).has_value());
        EXPECT_TRUE(sm.ValidatePullToken(tok).has_value()); // 可多次粘贴
        EXPECT_TRUE(!sm.ValidatePullToken("deadbeef").has_value());
        sm.OnLocalCopyBlob();
        EXPECT_TRUE(!sm.ValidatePullToken(tok).has_value());

        // 相同内容在新序列中是用户重新复制。
        sm.RecordSelfWrite(42u);
        EXPECT_TRUE(sm.IsSelfWrite(42u));
        EXPECT_TRUE(!sm.IsSelfWrite(43u));
        sm.RecordSelfWrite(0u);
        EXPECT_TRUE(!sm.IsSelfWrite(0u));
        EXPECT_TRUE(sm.OnRemoteText({20, "mac", "same text"}));
        sm.RecordSelfWrite(123u);
        ClipboardSync::ClipboardStateMachine peer("mac");
        peer.ObserveClock(sm.CurrentClock());
        EXPECT_TRUE(!sm.IsSelfWrite(124u));
        EXPECT_TRUE(peer.OnRemoteText({sm.OnLocalCopyText(), "host-b", "same text"}));
    }

    // 3. 剪贴板二进制 Blob 流重组与 SHA-256 校验
    void TestClipboardBlobReassembly()
    {
        std::vector<uint8_t> pngData(300000);
        for (size_t i = 0; i < pngData.size(); ++i)
        {
            pngData[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
        }
        std::string sha = ClipboardSync::Sha256Hex(pngData.data(), pngData.size());

        ClipboardSync::ClipboardBlobReceiver rx;
        ClipboardSync::ClipboardBlobStartPayload start{ 20, "mac-1", "image/png", pngData.size(), sha };
        EXPECT_TRUE(rx.Start(9, start));
        EXPECT_TRUE(rx.AppendChunk(9, pngData.data(), 262144));
        EXPECT_TRUE(rx.AppendChunk(9, pngData.data() + 262144, pngData.size() - 262144));
        auto done = rx.Finish(9, { 20, true });
        EXPECT_TRUE(done.has_value());
        EXPECT_EQ(done->bytes, pngData);

        // 篡改单字节必须校验失败
        EXPECT_TRUE(rx.Start(10, start));
        auto corrupted = pngData;
        corrupted[100] ^= 0x01;
        EXPECT_TRUE(rx.AppendChunk(10, corrupted.data(), corrupted.size()));
        EXPECT_TRUE(!rx.Finish(10, { 20, true }).has_value());

        EXPECT_TRUE(rx.Start(11, start));
        EXPECT_TRUE(rx.AppendChunk(11, pngData.data(), pngData.size()));
        EXPECT_TRUE(!rx.Finish(11, { 21, true }));
        EXPECT_TRUE(!rx.Active());
        EXPECT_TRUE(rx.Start(12, start));
        EXPECT_TRUE(rx.AppendChunk(12, pngData.data(), 512));
        rx.Reset(11);
        EXPECT_TRUE(rx.Active());
        rx.Reset(12); // malformed end for this stream
        EXPECT_TRUE(!rx.Active() && !rx.Finish(12, { 20, true }));
        EXPECT_TRUE(rx.Start(13, start));
        EXPECT_TRUE(rx.AppendChunk(13, pngData.data(), pngData.size()));
        rx.Reset(); // disable or reconnect before end
        EXPECT_TRUE(!rx.AppendChunk(13, pngData.data(), 1));
        EXPECT_TRUE(!rx.Finish(13, { 20, true }));
        EXPECT_TRUE(rx.Start(14, start));
        EXPECT_TRUE(rx.AppendChunk(14, pngData.data(), 1));
        EXPECT_TRUE(!rx.AppendChunk(14, pngData.data(), SIZE_MAX));
        EXPECT_TRUE(!rx.Active());
        start.clock = UINT64_MAX;
        EXPECT_TRUE(!rx.Start(12, start));
    }

    // 4. 路径穿越拒绝 + Windows 非法字符/保留设备名清洗 + .DS_Store 过滤
    void TestPathSanitizationAndTraversal()
    {
        // 严拒穿越、绝对路径、盘符、反斜杠、空段
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("/etc/passwd").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("\\Windows\\System32").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("C:evil.txt").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("C:/evil.txt").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("..").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("../secret.txt").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("a/../../b").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("a/./b").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("a//b").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("a/b/").has_value());
        EXPECT_TRUE(!ClipboardSync::ValidateAndSanitizeRelPath("a\\..\\b").has_value());

        // Windows 非法字符、控制字符、尾随空格/点号清洗
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("a<b>c:d\"e|f?g*h"), "a_b_c_d_e_f_g_h");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("hello\x01\x1Fworld"), "hello__world");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("trailing. . "), "trailing");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("...   "), "_");

        // Windows 保留设备名（含带扩展名）加前缀 "_"
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("CON"), "_CON");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("nul.txt"), "_nul.txt");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("COM1.log"), "_COM1.log");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("lpt9"), "_lpt9");
        EXPECT_EQ(ClipboardSync::SanitizeWindowsComponent("console.txt"), "console.txt");

        // .DS_Store 过滤
        EXPECT_TRUE(ClipboardSync::ShouldSkipForTargetOs(".DS_Store", "windows"));
        EXPECT_TRUE(!ClipboardSync::ShouldSkipForTargetOs(".DS_Store", "macos"));
        EXPECT_TRUE(!ClipboardSync::ShouldSkipForTargetOs("README.md", "windows"));
    }

    // 5. 端到端真实文件系统流式传输：多文件 + 嵌套空目录 + 符号链接防环/防越界 + 原子暂存 + 损坏回滚 + Name (1) 永不覆盖
    void TestEndToEndFilesystemStreaming()
    {
        ScopedTempDir srcRoot("src");
        ScopedTempDir outsideRoot("outside");
        ScopedTempDir dstRoot("dst");

        // 构造源目录树：
        // - TopFile.bin (300 KB，跨越 256 KB 分块边界)
        // - DatasetFolder/
        //     - EmptySubDir/
        //     - Nested/
        //         - zero.txt (0 bytes)
        //         - bad:name?.txt (仅在 POSIX 上允许冒号/问号，由接收端清洗为 bad_name_.txt)
        //         - .DS_Store (targetOs="windows" 时自动跳过)
        //     - loop_to_root -> DatasetFolder (符号链接环路，必须拦截！)
        //     - escape_link -> outsideRoot/secret.txt (指向拷贝根外，必须拦截！)
        std::vector<uint8_t> bigPayload(300 * 1024 + 137);
        for (size_t i = 0; i < bigPayload.size(); ++i)
        {
            bigPayload[i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
        }
        auto topFile = srcRoot.path / "TopFile.bin";
        WriteFileBytes(topFile, bigPayload);

        auto datasetDir = srcRoot.path / "DatasetFolder";
        std::filesystem::create_directories(datasetDir / "EmptySubDir");
        std::filesystem::create_directories(datasetDir / "Nested");
        WriteFileString(datasetDir / "Nested" / "zero.txt", "");
        WriteFileString(datasetDir / "Nested" / "hello.txt", "Cross-Host Streaming OK!");
        WriteFileString(datasetDir / "Nested" / ".DS_Store", "finder-junk");
        WriteFileString(outsideRoot.path / "secret.txt", "MUST_NOT_LEAK");

#ifndef _WIN32
        WriteFileString(datasetDir / "Nested" / "bad:name?.txt", "sanitized-content");
        std::error_code symEc;
        std::filesystem::create_directory_symlink(datasetDir, datasetDir / "loop_to_root", symEc);
        std::filesystem::create_symlink(outsideRoot.path / "secret.txt", datasetDir / "escape_link", symEc);
#endif

        // 5a. 快速顶层索引构建（不扫描子目录，knownBytes 只含顶层文件）
        std::string token = ClipboardSync::GenerateCapabilityToken();
        std::vector<std::filesystem::path> topPaths = { topFile, datasetDir };
        auto index = ClipboardSync::BuildRemoteFileIndex(topPaths, 1, "mac-host", token);
        EXPECT_EQ(index.itemCount, 2);
        EXPECT_TRUE(index.hasDirectories);
        EXPECT_EQ(index.knownBytes, bigPayload.size());

        // 5b. 完整流式发送 -> 接收落盘
        std::string transferId = "tr-e2e001";
        ClipboardSync::FileTransferReceiver receiver(transferId, dstRoot.path, /*sanitizeForWindows=*/true);

        bool sawInitialNotFinalManifest = false;
        bool sawFinalManifest = false;
        int chunkFrameCount = 0;

        auto sendRes = ClipboardSync::StreamFilesToPeer(
            transferId,
            topPaths,
            "windows",
            [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& payload) -> bool {
                std::string_view sv(reinterpret_cast<char const*>(payload.data()), payload.size());
                switch (type)
                {
                case PeerProtocol::PeerMessageType::FileStreamManifest:
                {
                    auto mf = ClipboardSync::ParseFileStreamManifest(sv);
                    if (!mf) return false;
                    if (!mf->manifestFinal) sawInitialNotFinalManifest = true;
                    else sawFinalManifest = true;
                    return receiver.OnManifest(*mf);
                }
                case PeerProtocol::PeerMessageType::FileTreeEntry:
                {
                    auto te = ClipboardSync::ParseFileTreeEntry(sv);
                    return te && receiver.OnTreeEntry(*te);
                }
                case PeerProtocol::PeerMessageType::FileChunkData:
                    ++chunkFrameCount;
                    return receiver.OnChunkData(payload.data(), payload.size());
                case PeerProtocol::PeerMessageType::FileStreamEnd:
                {
                    auto se = ClipboardSync::ParseFileStreamEnd(sv);
                    return se && receiver.OnStreamEnd(*se);
                }
                default:
                    return false;
                }
            });

        EXPECT_TRUE(sendRes.ok);
        EXPECT_TRUE(sawInitialNotFinalManifest);
        EXPECT_TRUE(sawFinalManifest);
        EXPECT_TRUE(chunkFrameCount >= 2); // 300KB 文件至少分 2 块
        EXPECT_TRUE(receiver.IsCompleted());
        EXPECT_EQ(receiver.FinalizedPaths().size(), 2u);

        // 校验落盘内容完整、空目录保留、非法字符已清洗、.DS_Store 与越界/环路符号链接均未落盘
        EXPECT_EQ(ReadFileBytes(dstRoot.path / "TopFile.bin"), bigPayload);
        EXPECT_TRUE(std::filesystem::is_directory(dstRoot.path / "DatasetFolder" / "EmptySubDir"));
        EXPECT_TRUE(std::filesystem::is_regular_file(dstRoot.path / "DatasetFolder" / "Nested" / "zero.txt"));
        EXPECT_EQ(std::filesystem::file_size(dstRoot.path / "DatasetFolder" / "Nested" / "zero.txt"), 0u);
        EXPECT_EQ(
            std::string(
                reinterpret_cast<char const*>(ReadFileBytes(dstRoot.path / "DatasetFolder" / "Nested" / "hello.txt").data()),
                ReadFileBytes(dstRoot.path / "DatasetFolder" / "Nested" / "hello.txt").size()),
            "Cross-Host Streaming OK!");
        EXPECT_TRUE(!std::filesystem::exists(dstRoot.path / "DatasetFolder" / "Nested" / ".DS_Store"));
        EXPECT_TRUE(!std::filesystem::exists(dstRoot.path / "DatasetFolder" / "loop_to_root"));
        EXPECT_TRUE(!std::filesystem::exists(dstRoot.path / "DatasetFolder" / "escape_link"));
#ifndef _WIN32
        EXPECT_TRUE(std::filesystem::is_regular_file(dstRoot.path / "DatasetFolder" / "Nested" / "bad_name_.txt"));
#endif

        // 确认没有任何残留 .midisplay-part 文件
        for (auto const& de : std::filesystem::directory_iterator(dstRoot.path))
        {
            auto name = ClipboardSync::FsPathToUtf8(de.path().filename());
            EXPECT_TRUE(name.find(".midisplay-part") == std::string::npos);
        }

        // 5c. 再次向同一目标目录粘贴相同文件和文件夹 -> 永不覆盖，自动生成 TopFile (1).bin 与 DatasetFolder (1)
        std::string transferId2 = "tr-e2e002";
        ClipboardSync::FileTransferReceiver receiver2(transferId2, dstRoot.path, true);
        auto sendRes2 = ClipboardSync::StreamFilesToPeer(
            transferId2,
            topPaths,
            "windows",
            [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& payload) -> bool {
                std::string_view sv(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (type == PeerProtocol::PeerMessageType::FileStreamManifest)
                    return receiver2.OnManifest(*ClipboardSync::ParseFileStreamManifest(sv));
                if (type == PeerProtocol::PeerMessageType::FileTreeEntry)
                    return receiver2.OnTreeEntry(*ClipboardSync::ParseFileTreeEntry(sv));
                if (type == PeerProtocol::PeerMessageType::FileChunkData)
                    return receiver2.OnChunkData(payload.data(), payload.size());
                if (type == PeerProtocol::PeerMessageType::FileStreamEnd)
                    return receiver2.OnStreamEnd(*ClipboardSync::ParseFileStreamEnd(sv));
                return false;
            });
        EXPECT_TRUE(sendRes2.ok);
        EXPECT_TRUE(receiver2.IsCompleted());
        EXPECT_TRUE(std::filesystem::is_regular_file(dstRoot.path / "TopFile (1).bin"));
        EXPECT_TRUE(std::filesystem::is_directory(dstRoot.path / "DatasetFolder (1)"));
        EXPECT_EQ(ReadFileBytes(dstRoot.path / "TopFile (1).bin"), bigPayload);

        // 5d. 损坏分块校验失败回滚：确保 .midisplay-part 自动清除且绝不污染目标目录
        ScopedTempDir corruptDst("corrupt_dst");
        std::string transferId3 = "tr-corrupt";
        ClipboardSync::FileTransferReceiver badRx(transferId3, corruptDst.path, true);
        bool tampered = false;
        ClipboardSync::StreamFilesToPeer(
            transferId3,
            { topFile },
            "windows",
            [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& payload) -> bool {
                std::string_view sv(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (type == PeerProtocol::PeerMessageType::FileStreamManifest)
                    return badRx.OnManifest(*ClipboardSync::ParseFileStreamManifest(sv));
                if (type == PeerProtocol::PeerMessageType::FileTreeEntry)
                    return badRx.OnTreeEntry(*ClipboardSync::ParseFileTreeEntry(sv));
                if (type == PeerProtocol::PeerMessageType::FileChunkData)
                {
                    auto copy = payload;
                    if (!tampered && copy.size() > 10)
                    {
                        copy[10] ^= 0xFFu;
                        tampered = true;
                    }
                    return badRx.OnChunkData(copy.data(), copy.size());
                }
                if (type == PeerProtocol::PeerMessageType::FileStreamEnd)
                    return badRx.OnStreamEnd(*ClipboardSync::ParseFileStreamEnd(sv));
                return false;
            });
        EXPECT_TRUE(badRx.IsAborted());
        EXPECT_EQ(badRx.ErrorReason(), "sha256_mismatch");
        EXPECT_TRUE(!badRx.IsCompleted());
        EXPECT_TRUE(std::filesystem::is_empty(corruptDst.path));

        // 5e. 剩余磁盘空间不足预检（totalBytes + 16MB 安全余量）
        ScopedTempDir lowSpaceDst("low_space");
        ClipboardSync::FileTransferReceiver lowSpaceRx(
            "tr-lowspace",
            lowSpaceDst.path,
            true,
            [](std::filesystem::path const&) -> std::optional<uint64_t> {
                return 10ULL * 1024ULL * 1024ULL; // 仅剩 10 MB < 1 MB + 16 MB 安全余量
            });
        ClipboardSync::FileStreamManifestPayload bigMf{ "tr-lowspace", true, "", true, 1, 1024ULL * 1024ULL };
        EXPECT_TRUE(!lowSpaceRx.OnManifest(bigMf));
        EXPECT_EQ(lowSpaceRx.ErrorReason(), "insufficient_space");
    }

    // 6. EWMA 速率/ETA 平滑与全程常驻胶囊状态机（0ms 立即展示、永不自动收起、小文件 1s / 普通文件 3s）
    void TestEwmaAndCapsuleStateMachine()
    {
        ClipboardSync::TransferProgressTracker tracker;
        tracker.Begin(
            "tr-ui01",
            ClipboardSync::TransferDirection::Receiving,
            "Archive.zip",
            ClipboardSync::PasteTargetKind::Explorer,
            "/tmp/dest",
            /*nowMs=*/1000,
            /*initialTotalFiles=*/1,
            /*initialTotalBytes=*/100ULL * 1024ULL * 1024ULL, // 100 MB
            /*manifestFinal=*/true);

        // 1. Begin 后 t=0 立即显示，不折叠
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);

        // EWMA 速率与 ETA 验证（t=1200ms：10 MB / 0.2s = 50 MB/s）
        tracker.Update(1200, 10ULL * 1024ULL * 1024ULL, 100ULL * 1024ULL * 1024ULL, 0, 1, true);
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);
        EXPECT_EQ(tracker.Snapshot().percent, 10);
        EXPECT_NEAR(tracker.Snapshot().ewmaBytesPerSec, 50.0 * 1024.0 * 1024.0, 1024.0);
        EXPECT_EQ(tracker.Snapshot().etaSeconds, 2);

        // 2. 传输持续 5 秒、30 秒、120 秒后依然全程常驻可见、永不自动隐藏或折叠
        tracker.Update(6000, 30ULL * 1024ULL * 1024ULL, 100ULL * 1024ULL * 1024ULL, 0, 1, true);
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);

        tracker.TickCapsuleVisibility(31000);
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);

        tracker.Update(121000, 95ULL * 1024ULL * 1024ULL, 100ULL * 1024ULL * 1024ULL, 0, 1, true);
        tracker.TickCapsuleVisibility(121500);
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);

        // 3. Running 状态下调用 DismissTerminalCapsule 返回 false 且绝不隐藏进度
        EXPECT_TRUE(!tracker.DismissTerminalCapsule());
        EXPECT_EQ(static_cast<int>(tracker.Snapshot().phase), static_cast<int>(ClipboardSync::TransferPhase::Running));
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);

        // 4. 普通/大文件（>= 250ms）完成：返回 false、保持可见、完成停留 3000ms
        bool normalUnder250 = tracker.MarkCompleted(122000, "/tmp/dest/Archive.zip");
        EXPECT_TRUE(!normalUnder250);
        EXPECT_TRUE(!tracker.Snapshot().completedUnder250ms);
        EXPECT_TRUE(tracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!tracker.Snapshot().capsuleCollapsed);
        EXPECT_EQ(tracker.Snapshot().percent, 100);
        EXPECT_EQ(tracker.Snapshot().CompleteBannerHoldMs(), ClipboardSync::kCompleteBannerHoldMs);
        EXPECT_EQ(tracker.Snapshot().CompleteBannerHoldMs(), 3000ULL);

        // 6a. Completed 终态调用 DismissTerminalCapsule 返回 true 并重置为 Idle + capsuleVisible == false
        EXPECT_TRUE(tracker.DismissTerminalCapsule());
        EXPECT_EQ(static_cast<int>(tracker.Snapshot().phase), static_cast<int>(ClipboardSync::TransferPhase::Idle));
        EXPECT_TRUE(!tracker.Snapshot().capsuleVisible);

        // 5. 极速小文件（< 250ms）：Begin 即刻显示，MarkCompleted 返回 true 且仍保持可见、停留 1000ms
        ClipboardSync::TransferProgressTracker fastTracker;
        fastTracker.Begin(
            "tr-fast",
            ClipboardSync::TransferDirection::Receiving,
            "note.png",
            ClipboardSync::PasteTargetKind::OtherApp,
            "/tmp/dest",
            /*nowMs=*/2000,
            1, 4096, true);
        EXPECT_TRUE(fastTracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!fastTracker.Snapshot().capsuleCollapsed);

        bool under250 = fastTracker.MarkCompleted(2120, "/tmp/dest/note.png");
        EXPECT_TRUE(under250);
        EXPECT_TRUE(fastTracker.Snapshot().completedUnder250ms);
        EXPECT_TRUE(fastTracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(!fastTracker.Snapshot().capsuleCollapsed);
        EXPECT_EQ(fastTracker.Snapshot().percent, 100);
        EXPECT_EQ(fastTracker.Snapshot().CompleteBannerHoldMs(), ClipboardSync::kFastCompleteBannerHoldMs);
        EXPECT_EQ(fastTracker.Snapshot().CompleteBannerHoldMs(), 1000ULL);

        // 6b. Failed 终态调用 DismissTerminalCapsule 返回 true 并重置为 Idle + capsuleVisible == false
        ClipboardSync::TransferProgressTracker failTracker;
        failTracker.Begin(
            "tr-fail",
            ClipboardSync::TransferDirection::Sending,
            "broken.bin",
            ClipboardSync::PasteTargetKind::OtherApp,
            "",
            /*nowMs=*/3000,
            1, 8192, true);
        EXPECT_TRUE(failTracker.Snapshot().capsuleVisible);
        failTracker.MarkFailed(3500, "network_error");
        EXPECT_EQ(static_cast<int>(failTracker.Snapshot().phase), static_cast<int>(ClipboardSync::TransferPhase::Failed));
        EXPECT_TRUE(failTracker.Snapshot().capsuleVisible);
        EXPECT_TRUE(failTracker.DismissTerminalCapsule());
        EXPECT_EQ(static_cast<int>(failTracker.Snapshot().phase), static_cast<int>(ClipboardSync::TransferPhase::Idle));
        EXPECT_TRUE(!failTracker.Snapshot().capsuleVisible);
    }

    // 7. 0x2B/0x2C 跨设备拖拽往返编解码与 DragFileIconKind 10 类全覆盖
    void TestDragSessionPayloadsAndIconKinds()
    {
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::DragSessionSync), 0x2Bu);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::DragDropCommit), 0x2Cu);

        // 10 类统一图标全覆盖与字符串映射双向一致
        struct KindCase { ClipboardSync::DragFileIconKind kind; char const* raw; };
        KindCase allKinds[] = {
            { ClipboardSync::DragFileIconKind::Folder, "folder" },
            { ClipboardSync::DragFileIconKind::Multi, "multi" },
            { ClipboardSync::DragFileIconKind::Image, "image" },
            { ClipboardSync::DragFileIconKind::Video, "video" },
            { ClipboardSync::DragFileIconKind::Audio, "audio" },
            { ClipboardSync::DragFileIconKind::Archive, "archive" },
            { ClipboardSync::DragFileIconKind::Pdf, "pdf" },
            { ClipboardSync::DragFileIconKind::Doc, "doc" },
            { ClipboardSync::DragFileIconKind::Code, "code" },
            { ClipboardSync::DragFileIconKind::Generic, "generic" },
        };
        for (auto const& c : allKinds)
        {
            EXPECT_EQ(ClipboardSync::DragFileIconKindToString(c.kind), std::string(c.raw));
            EXPECT_EQ(ClipboardSync::ParseDragFileIconKind(c.raw), c.kind);
        }
        EXPECT_EQ(ClipboardSync::ParseDragFileIconKind("unknown_future_kind"), ClipboardSync::DragFileIconKind::Generic);

        using Item = ClipboardSync::RemoteFileTopEntry;
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "ProjectDir", true, 0 } }), ClipboardSync::DragFileIconKind::Folder);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "a.png", false, 100 }, Item{ "ProjectDir", true, 0 } }), ClipboardSync::DragFileIconKind::Multi);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "Photo.PNG", false, 512 } }), ClipboardSync::DragFileIconKind::Image);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "clip.mp4", false, 1024 } }), ClipboardSync::DragFileIconKind::Video);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "track.FLAC", false, 2048 } }), ClipboardSync::DragFileIconKind::Audio);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "bundle.tar.gz", false, 4096 } }), ClipboardSync::DragFileIconKind::Archive);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "Manual.PDF", false, 8192 } }), ClipboardSync::DragFileIconKind::Pdf);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "Notes.docx", false, 512 } }), ClipboardSync::DragFileIconKind::Doc);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "App.swift", false, 256 } }), ClipboardSync::DragFileIconKind::Code);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "main.ts", false, 256 } }), ClipboardSync::DragFileIconKind::Code);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "firmware.bin", false, 999 } }), ClipboardSync::DragFileIconKind::Generic);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ ".gitignore", false, 12 } }), ClipboardSync::DragFileIconKind::Generic);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({ Item{ "Makefile", false, 40 } }), ClipboardSync::DragFileIconKind::Generic);
        EXPECT_EQ(ClipboardSync::ResolveDragFileIconKind({}), ClipboardSync::DragFileIconKind::Generic);

        // 0x2B DragSessionSync round-trip ("enter" & "cancel")
        ClipboardSync::DragSessionSyncPayload enter{};
        enter.dragId = "drag-a1b2c3d4";
        enter.kvmSessionId = 42u;
        enter.action = "enter";
        enter.originHostId = "mac-1";
        enter.token = "drag-cap-token-0123456789abcdef";
        enter.items = { Item{ "Design.pdf", false, 20480 }, Item{ "Assets", true, 0 } };
        enter.iconKind = ClipboardSync::ResolveDragFileIconKind(enter.items);
        enter.itemCount = 2;
        enter.hasDirectories = true;
        enter.knownBytes = 20480;
        EXPECT_EQ(enter.iconKind, ClipboardSync::DragFileIconKind::Multi);

        auto enterJson = ClipboardSync::SerializeDragSessionSync(enter);
        auto enterParsed = ClipboardSync::ParseDragSessionSync(enterJson);
        EXPECT_TRUE(enterParsed.has_value());
        EXPECT_TRUE(*enterParsed == enter);

        ClipboardSync::DragSessionSyncPayload cancel{};
        cancel.dragId = "drag-a1b2c3d4";
        cancel.kvmSessionId = 42u;
        cancel.action = "cancel";
        cancel.originHostId = "mac-1";
        cancel.iconKind = ClipboardSync::DragFileIconKind::Generic;
        auto cancelParsed = ClipboardSync::ParseDragSessionSync(ClipboardSync::SerializeDragSessionSync(cancel));
        EXPECT_TRUE(cancelParsed.has_value());
        EXPECT_TRUE(*cancelParsed == cancel);

        // 0x2B DragSessionSync round-trip ("resume_source" & "commit_source_cancel", token/items 可空)
        ClipboardSync::DragSessionSyncPayload resumeSrc{};
        resumeSrc.dragId = "drag-rev-001";
        resumeSrc.kvmSessionId = 99u;
        resumeSrc.action = "resume_source";
        resumeSrc.originHostId = "mac-ctrl";
        auto resumeParsed = ClipboardSync::ParseDragSessionSync(ClipboardSync::SerializeDragSessionSync(resumeSrc));
        EXPECT_TRUE(resumeParsed.has_value());
        EXPECT_TRUE(*resumeParsed == resumeSrc);
        auto resumeMinimal = ClipboardSync::ParseDragSessionSync(
            R"({"dragId":"drag-rev-001","kvmSessionId":99,"action":"resume_source"})");
        EXPECT_TRUE(resumeMinimal.has_value());
        EXPECT_EQ(resumeMinimal->action, std::string("resume_source"));
        EXPECT_TRUE(resumeMinimal->token.empty());
        EXPECT_TRUE(resumeMinimal->items.empty());

        ClipboardSync::DragSessionSyncPayload commitSrcCancel{};
        commitSrcCancel.dragId = "drag-rev-002";
        commitSrcCancel.kvmSessionId = 100u;
        commitSrcCancel.action = "commit_source_cancel";
        commitSrcCancel.originHostId = "mac-ctrl";
        auto commitSrcParsed = ClipboardSync::ParseDragSessionSync(ClipboardSync::SerializeDragSessionSync(commitSrcCancel));
        EXPECT_TRUE(commitSrcParsed.has_value());
        EXPECT_TRUE(*commitSrcParsed == commitSrcCancel);
        auto commitMinimal = ClipboardSync::ParseDragSessionSync(
            R"({"dragId":"drag-rev-002","kvmSessionId":100,"action":"commit_source_cancel"})");
        EXPECT_TRUE(commitMinimal.has_value());
        EXPECT_EQ(commitMinimal->action, std::string("commit_source_cancel"));
        EXPECT_TRUE(commitMinimal->token.empty());
        EXPECT_TRUE(commitMinimal->items.empty());

        // 非法 action 拒绝
        EXPECT_TRUE(!ClipboardSync::ParseDragSessionSync(R"({"dragId":"d1","kvmSessionId":1,"action":"drop"})").has_value());
        EXPECT_TRUE(!ClipboardSync::ParseDragSessionSync(R"({"dragId":"","kvmSessionId":1,"action":"resume_source"})").has_value());

        // 0x2C DragDropCommit round-trip
        ClipboardSync::DragDropCommitPayload commit{ "drag-a1b2c3d4", 42u };
        auto commitParsed = ClipboardSync::ParseDragDropCommit(ClipboardSync::SerializeDragDropCommit(commit));
        EXPECT_TRUE(commitParsed.has_value());
        EXPECT_TRUE(*commitParsed == commit);
        EXPECT_TRUE(!ClipboardSync::ParseDragDropCommit(R"({"dragId":"","kvmSessionId":42})").has_value());
    }

    void TestInboundDragTermination()
    {
        using ClipboardAndFileSync::TakeMatchingInboundDrag;
        ClipboardSync::DragSessionSyncPayload current{};
        current.dragId = "B";
        current.kvmSessionId = 42;
        current.action = "enter";
        current.token = "token-B";
        std::optional<ClipboardSync::DragSessionSyncPayload> pending = current;
        EXPECT_TRUE(!TakeMatchingInboundDrag(pending, "A", 42));
        EXPECT_TRUE(!TakeMatchingInboundDrag(pending, "B", 41));
        EXPECT_TRUE(!TakeMatchingInboundDrag(pending, "", 42));
        EXPECT_TRUE(pending && *pending == current);
        auto matched = TakeMatchingInboundDrag(pending, "B", 42);
        EXPECT_TRUE(matched && *matched == current && !pending);
        EXPECT_TRUE(!TakeMatchingInboundDrag(pending, "B", 42));
        pending = current;
        EXPECT_TRUE(TakeMatchingInboundDrag(pending, "B", 0));
        pending = current;
        pending->kvmSessionId = 0;
        EXPECT_TRUE(TakeMatchingInboundDrag(pending, "B", 42));
    }

    void TestIsolatedDragFileTokenSlotAndZeroClipboardPollution()
    {
        // 1) 常规剪贴板状态机先武装一个 Ctrl+V RemoteFileIndex，同时记录本机复制文件令牌
        ClipboardSync::ClipboardStateMachine clipSm;
        clipSm.SetLocalHostId("win-source");

        std::vector<std::filesystem::path> clipPaths = { std::filesystem::path("/tmp/clip_existing.txt") };
        uint64_t clipClock = clipSm.OnLocalCopyFiles("clip-tok-1", clipPaths);
        EXPECT_TRUE(clipClock >= 1);
        EXPECT_TRUE(clipSm.ValidatePullToken("clip-tok-1").has_value());

        // 2) 独立 DragFileTokenSlot 签发 30s 拖拽令牌，完全不干扰剪贴板状态机
        ClipboardAndFileSync::DragFileTokenSlot dragSlot;
        std::vector<std::filesystem::path> dragPaths = { std::filesystem::path("/tmp/dragged_deck.pdf") };
        uint64_t const t0 = 10000;
        dragSlot.Authorize("drag-tok-abc", "drag-id-1", dragPaths, t0);

        EXPECT_TRUE(dragSlot.HasValidToken(t0));
        EXPECT_EQ(dragSlot.ActiveDragId(), std::string("drag-id-1"));
        EXPECT_EQ(dragSlot.ActiveToken(), std::string("drag-tok-abc"));

        // 查常规剪贴板槽仍命中旧 Ctrl+V 令牌，未被拖拽覆盖
        auto clipHit = clipSm.ValidatePullToken("clip-tok-1");
        EXPECT_TRUE(clipHit.has_value());
        EXPECT_EQ(clipHit->size(), static_cast<size_t>(1));
        EXPECT_TRUE(!clipSm.ValidatePullToken("drag-tok-abc").has_value());

        // 查独立拖拽槽在 30s 内命中，30001ms 过期失效
        auto dragHit0 = dragSlot.Validate("drag-tok-abc", t0);
        EXPECT_TRUE(dragHit0.has_value());
        EXPECT_EQ(dragHit0->front(), dragPaths.front());
        auto dragHitEdge = dragSlot.Validate("drag-tok-abc", t0 + ClipboardAndFileSync::kDragFileTokenTtlMs);
        EXPECT_TRUE(dragHitEdge.has_value());
        auto dragExpired = dragSlot.Validate("drag-tok-abc", t0 + ClipboardAndFileSync::kDragFileTokenTtlMs + 1);
        EXPECT_TRUE(!dragExpired.has_value());
        EXPECT_TRUE(!dragSlot.HasValidToken(t0 + ClipboardAndFileSync::kDragFileTokenTtlMs + 1));

        // 错误令牌与不匹配 dragId 吊销不影响有效槽位
        EXPECT_TRUE(!dragSlot.Validate("wrong-tok", t0).has_value());
        dragSlot.Revoke("other-drag-id");
        EXPECT_TRUE(dragSlot.HasValidToken(t0));

        // 匹配 dragId 吊销立即生效，且不影响常规剪贴板槽
        dragSlot.Revoke("drag-id-1");
        EXPECT_TRUE(!dragSlot.HasValidToken(t0));
        EXPECT_TRUE(!dragSlot.Validate("drag-tok-abc", t0).has_value());
        EXPECT_TRUE(clipSm.ValidatePullToken("clip-tok-1").has_value());
    }

    void TestFallbackDefaultCapsuleNoticeAndPathSummary()
    {
        EXPECT_EQ(ClipboardAndFileSync::kFallbackDefaultBannerHoldMs, static_cast<uint64_t>(6000));

        TransferHud::CapsuleModel m{};
        m.visible = true;
        m.direction = TransferHud::Direction::Receiving;
        m.phase = TransferHud::Phase::Completed;
        m.destDir = L"C:\\Users\\moker\\Downloads\\MiDisplay";
        EXPECT_TRUE(!TransferHud::IsFallbackDefaultNoticeModel(m));

        // 方式 1：显式布尔标记
        m.fallbackDefaultNotice = true;
        EXPECT_TRUE(TransferHud::IsFallbackDefaultNoticeModel(m));

        // 方式 2：经 TrayProtocol::Snapshot transferError 哨兵透传（Completed + Receiving）
        m.fallbackDefaultNotice = false;
        m.errorMessage = TransferHud::kFallbackNoticeMarker;
        EXPECT_TRUE(TransferHud::IsFallbackDefaultNoticeModel(m));

        // 发送方向或非完成态绝不误判为回退提示
        m.direction = TransferHud::Direction::Sending;
        EXPECT_TRUE(!TransferHud::IsFallbackDefaultNoticeModel(m));
        m.direction = TransferHud::Direction::Receiving;
        m.phase = TransferHud::Phase::Running;
        EXPECT_TRUE(!TransferHud::IsFallbackDefaultNoticeModel(m));

        // 路径摘要格式化
        EXPECT_EQ(TransferHud::FormatFallbackPathSummaryW(L"", 30), std::wstring(L"默认目录"));
        EXPECT_EQ(TransferHud::FormatFallbackPathSummaryW(L"D:\\Inbox", 30), std::wstring(L"D:\\Inbox"));
        std::wstring longPath = L"C:\\Users\\Administrator\\Documents\\Downloads\\MiDisplay";
        std::wstring summary = TransferHud::FormatFallbackPathSummaryW(longPath, 26);
        EXPECT_TRUE(summary.size() <= 26);
        EXPECT_TRUE(summary.find(L"Downloads\\MiDisplay") != std::wstring::npos);
    }

    // 10. 0x2A pause/resume 编解码往返与 TransferPhase::Paused == 5 状态枚举辅助函数校验
    void TestPauseResumeControlCodecAndPhaseEnum()
    {
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Idle), 0);
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Running), 1);
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Completed), 2);
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Failed), 3);
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Cancelled), 4);
        EXPECT_EQ(static_cast<int>(ClipboardSync::TransferPhase::Paused), 5);

        EXPECT_TRUE(!ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Idle));
        EXPECT_TRUE(ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Running));
        EXPECT_TRUE(ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Paused));
        EXPECT_TRUE(!ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Completed));
        EXPECT_TRUE(!ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Failed));
        EXPECT_TRUE(!ClipboardSync::IsOngoing(ClipboardSync::TransferPhase::Cancelled));

        EXPECT_TRUE(ClipboardSync::IsRunning(ClipboardSync::TransferPhase::Running));
        EXPECT_TRUE(!ClipboardSync::IsRunning(ClipboardSync::TransferPhase::Paused));
        EXPECT_TRUE(ClipboardSync::IsPaused(ClipboardSync::TransferPhase::Paused));
        EXPECT_TRUE(!ClipboardSync::IsPaused(ClipboardSync::TransferPhase::Running));

        EXPECT_TRUE(!ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Idle));
        EXPECT_TRUE(!ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Running));
        EXPECT_TRUE(!ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Paused));
        EXPECT_TRUE(ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Completed));
        EXPECT_TRUE(ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Failed));
        EXPECT_TRUE(ClipboardSync::IsTerminal(ClipboardSync::TransferPhase::Cancelled));

        // 0x2A pause round-trip
        ClipboardSync::FileTransferControlPayload pausePkt{
            "tr-pause-01", "pause", "user_paused", 1048576ULL, 10485760ULL
        };
        auto pauseJson = ClipboardSync::SerializeFileTransferControl(pausePkt);
        auto pauseParsed = ClipboardSync::ParseFileTransferControl(pauseJson);
        EXPECT_TRUE(pauseParsed.has_value());
        EXPECT_EQ(*pauseParsed, pausePkt);

        // 0x2A resume round-trip
        ClipboardSync::FileTransferControlPayload resumePkt{
            "tr-pause-01", "resume", "user_resumed", 1048576ULL, 10485760ULL
        };
        auto resumeJson = ClipboardSync::SerializeFileTransferControl(resumePkt);
        auto resumeParsed = ClipboardSync::ParseFileTransferControl(resumeJson);
        EXPECT_TRUE(resumeParsed.has_value());
        EXPECT_EQ(*resumeParsed, resumePkt);

        // 非法 action 拒绝
        EXPECT_TRUE(!ClipboardSync::ParseFileTransferControl(
            R"({"transferId":"tr-1","action":"hold","reason":"","bytesDone":0,"totalBytes":0})").has_value());
        EXPECT_TRUE(!ClipboardSync::ParseFileTransferControl(
            R"({"transferId":"","action":"pause","reason":"user_paused","bytesDone":0,"totalBytes":0})").has_value());
    }

    // 11. BulkFrameScheduler Priority(P0>P1>P2) + DRR + 64KB/256KB 动态切片 + 2 帧额度 + PurgeStream
    void TestBulkFrameSchedulerPriorityDrrAndPurge()
    {
        ClipboardSync::BulkFrameScheduler sched(2);

        auto makeChunk = [](uint16_t sid, uint32_t entryId, size_t dataLen, uint8_t fill) {
            std::vector<uint8_t> raw(dataLen, fill);
            ClipboardSync::BulkFrame f{};
            f.msgType = PeerProtocol::PeerMessageType::FileChunkData;
            f.streamId = sid;
            f.priority = ClipboardSync::BulkPriority::Auto;
            f.payload = ClipboardSync::EncodeFileChunkData(entryId, raw.data(), raw.size());
            return f;
        };

        auto makeManifest = [](uint16_t sid, std::string const& tid, bool mfFinal, uint64_t totalBytes) {
            ClipboardSync::FileStreamManifestPayload mf{ tid, true, "", mfFinal, 1, totalBytes };
            std::string json = ClipboardSync::SerializeFileStreamManifest(mf);
            ClipboardSync::BulkFrame f{};
            f.msgType = PeerProtocol::PeerMessageType::FileStreamManifest;
            f.streamId = sid;
            f.priority = ClipboardSync::BulkPriority::Auto;
            f.payload.assign(json.begin(), json.end());
            return f;
        };

        // 11a. 大文件流（stream 10, 100MB）：先推进越过 2MB 突发窗口进入 P2
        EXPECT_TRUE(sched.Enqueue(makeManifest(10, "tr-big1", true, 100ULL * 1024ULL * 1024ULL)));
        EXPECT_TRUE(sched.ShouldUseSmallChunks()); // P0 队列非空 -> 64KB
        auto d0 = sched.TryDequeue();
        EXPECT_TRUE(d0.has_value());
        EXPECT_EQ(d0->priority, ClipboardSync::BulkPriority::P0);

        for (int i = 0; i < 8; ++i)
        {
            // 8 * 256KB = 2MB 突发窗口，全部应自动归为 P1
            EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, ClipboardSync::kChunkSizeBytes, static_cast<uint8_t>(i))));
            auto f = sched.TryDequeue();
            EXPECT_TRUE(f.has_value());
            EXPECT_EQ(f->priority, ClipboardSync::BulkPriority::P1);
        }

        // 第 9 块起超过 2MB，单流 P2 且 P0/P1 空 -> 应归为 P2 且 ShouldUseSmallChunks() == false (256KB)
        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0xA1)));
        EXPECT_TRUE(!sched.ShouldUseSmallChunks());

        // 11b. 此时并发加入小文件流（stream 20, 4MB <= 32MB）和剪贴板大块（stream 30, P0）
        // 验证：ShouldUseSmallChunks() 变 true；出队顺序严格 P0 -> P1 -> P2
        ClipboardSync::BulkFrame clipBlob{};
        clipBlob.msgType = PeerProtocol::PeerMessageType::ClipboardBlobChunk;
        clipBlob.streamId = 30;
        clipBlob.priority = ClipboardSync::BulkPriority::Auto;
        clipBlob.payload.assign(4096, 0xCC);

        EXPECT_TRUE(sched.Enqueue(makeManifest(20, "tr-small", true, 4ULL * 1024ULL * 1024ULL)));
        EXPECT_TRUE(sched.Enqueue(clipBlob));
        EXPECT_TRUE(sched.ShouldUseSmallChunks());

        // 两个 P0（stream 20 manifest 与 stream 30 blob）必须严格抢占 stream 10 的 P2
        auto p0a = sched.TryDequeue();
        auto p0b = sched.TryDequeue();
        EXPECT_TRUE(p0a.has_value() && p0b.has_value());
        EXPECT_EQ(p0a->priority, ClipboardSync::BulkPriority::P0);
        EXPECT_EQ(p0b->priority, ClipboardSync::BulkPriority::P0);

        // stream 20 小文件分片（P1）抢占 stream 10 大文件分片（P2）
        EXPECT_TRUE(sched.Enqueue(makeChunk(20, 1, 64 * 1024, 0xB1)));
        auto p1 = sched.TryDequeue();
        EXPECT_TRUE(p1.has_value());
        EXPECT_EQ(p1->streamId, static_cast<uint16_t>(20));
        EXPECT_EQ(p1->priority, ClipboardSync::BulkPriority::P1);

        // 然后才轮到 stream 10 的 P2
        auto p2 = sched.TryDequeue();
        EXPECT_TRUE(p2.has_value());
        EXPECT_EQ(p2->streamId, static_cast<uint16_t>(10));
        EXPECT_EQ(p2->priority, ClipboardSync::BulkPriority::P2);

        // 11c. 同流严格 FIFO 保序验证：stream 10 先入 0x28(P2) 再入 0x29(P0)，0x29 绝不可超车 0x28
        ClipboardSync::FileStreamEndPayload fend{ "tr-big1", "file", 1, true, "", 64 * 1024, 1 };
        std::string fendJson = ClipboardSync::SerializeFileStreamEnd(fend);
        ClipboardSync::BulkFrame endFrame{};
        endFrame.msgType = PeerProtocol::PeerMessageType::FileStreamEnd;
        endFrame.streamId = 10;
        endFrame.priority = ClipboardSync::BulkPriority::Auto;
        endFrame.payload.assign(fendJson.begin(), fendJson.end());

        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0xA2)));
        EXPECT_TRUE(sched.Enqueue(endFrame));
        auto firstOf10 = sched.TryDequeue();
        auto secondOf10 = sched.TryDequeue();
        EXPECT_TRUE(firstOf10.has_value() && secondOf10.has_value());
        EXPECT_EQ(firstOf10->msgType, PeerProtocol::PeerMessageType::FileChunkData);
        EXPECT_EQ(secondOf10->msgType, PeerProtocol::PeerMessageType::FileStreamEnd);

        // 11d. 双路 P2 大文件流 DRR 公平交替验证（stream 10 与 stream 11）
        sched.RemoveStream(20);
        sched.RemoveStream(30);
        sched.SetStreamMetadata(11, true, 100ULL * 1024ULL * 1024ULL);
        for (int i = 0; i < 8; ++i)
        {
            EXPECT_TRUE(sched.Enqueue(makeChunk(11, 1, ClipboardSync::kChunkSizeBytes, 0xD0)));
            (void)sched.TryDequeue();
        }
        // 此时 stream 10 与 stream 11 均处于 P2
        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x10)));
        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x11)));
        EXPECT_TRUE(sched.Enqueue(makeChunk(11, 1, 64 * 1024, 0x20)));
        EXPECT_TRUE(sched.Enqueue(makeChunk(11, 1, 64 * 1024, 0x21)));

        std::vector<uint16_t> drrSeq;
        for (int i = 0; i < 4; ++i)
        {
            auto f = sched.TryDequeue();
            EXPECT_TRUE(f.has_value());
            EXPECT_EQ(f->priority, ClipboardSync::BulkPriority::P2);
            drrSeq.push_back(f->streamId);
        }
        EXPECT_EQ(drrSeq.size(), 4u);
        EXPECT_TRUE(drrSeq[0] != drrSeq[1]);
        EXPECT_TRUE(drrSeq[1] != drrSeq[2]);
        EXPECT_TRUE(drrSeq[2] != drrSeq[3]);

        // 11e. 单流 2 帧背压阻塞 + PurgeStream 瞬时清空并唤醒阻塞 Enqueue 返回 false
        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x31)));
        EXPECT_TRUE(sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x32)));
        EXPECT_EQ(sched.QueuedCountForStream(10), 2u);

        std::atomic<bool> thirdStarted{ false };
        std::atomic<bool> thirdReturned{ false };
        std::atomic<bool> thirdResult{ true };
        std::thread blockedProducer([&]() {
            thirdStarted.store(true, std::memory_order_release);
            bool ok = sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x33));
            thirdResult.store(ok, std::memory_order_release);
            thirdReturned.store(true, std::memory_order_release);
        });
        while (!thirdStarted.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        EXPECT_TRUE(!thirdReturned.load(std::memory_order_acquire)); // 必须被 2 帧额度背压阻塞

        auto purged = sched.PurgeStream(10, /*rejectFutureUntilUnblocked=*/true);
        blockedProducer.join();

        EXPECT_EQ(purged.size(), 2u);
        EXPECT_EQ(purged[0].payload[4], 0x31u);
        EXPECT_EQ(purged[1].payload[4], 0x32u);
        EXPECT_TRUE(thirdReturned.load(std::memory_order_acquire));
        EXPECT_TRUE(!thirdResult.load(std::memory_order_acquire));
        EXPECT_EQ(sched.QueuedCountForStream(10), 0u);

        // 拒绝阻塞中的 stream 10 新帧，但不影响 stream 11
        EXPECT_TRUE(!sched.Enqueue(makeChunk(10, 1, 64 * 1024, 0x34)));
        EXPECT_TRUE(sched.Enqueue(makeChunk(11, 1, 64 * 1024, 0x44)));
        auto f11 = sched.TryDequeue();
        EXPECT_TRUE(f11.has_value());
        EXPECT_EQ(f11->streamId, static_cast<uint16_t>(11));

        // Unblock 后 stream 10 可无损恢复入队
        sched.UnblockStream(10);
        EXPECT_TRUE(sched.Enqueue(std::move(purged[0])));
        EXPECT_EQ(sched.QueuedCountForStream(10), 1u);
    }

    void TestRustTransferTerminals()
    {
        ClipboardAndFileSync::MultiTransferTracker mt;
        EXPECT_TRUE(mt.Begin("ack", ClipboardSync::TransferDirection::Sending, "Test",
            ClipboardSync::PasteTargetKind::OtherApp, "", 1, 1, 200, true));
        EXPECT_TRUE(!mt.AcceptsAck("ack", 200, 200));
        EXPECT_TRUE(!mt.MarkCompleted("ack", 2));
        EXPECT_TRUE(mt.MarkSendStreamEndSent("ack", 3, 200, 1));
        EXPECT_TRUE(!mt.AcceptsAck("ack", 199, 200));
        EXPECT_TRUE(!mt.AcceptsAck("ack", 201, 201));
        EXPECT_TRUE(mt.AcceptsAck("ack", 200, 200));
        EXPECT_TRUE(mt.Pause("ack", 10));
        EXPECT_TRUE(mt.Tick(30000).ackTimeoutSends.empty());
        EXPECT_TRUE(mt.Resume("ack", 30000));
        EXPECT_TRUE(mt.Tick(44999).ackTimeoutSends.empty());
        EXPECT_EQ(mt.Tick(45000).ackTimeoutSends.size(), 1u);
        EXPECT_EQ(mt.FindSnapshot("ack")->phase, ClipboardSync::TransferPhase::Failed);
        EXPECT_TRUE(!mt.AcceptsAck("ack", 200, 200));
        EXPECT_TRUE(!mt.MarkCompleted("ack", 45001));

        ScopedTempDir dst("rust_totals");
        ClipboardSync::FileTransferReceiver rx("bad", dst.path, true);
        EXPECT_TRUE(rx.OnManifest({ "bad", true, "", true, 1, 30 }));
        EXPECT_TRUE(!rx.OnStreamEnd({ "bad", "transfer", 0, true, "", 30, 1 }));
        EXPECT_TRUE(rx.IsAborted() && !rx.IsCompleted());
        EXPECT_TRUE(!md_transfer_accept_chunk(UINT64_MAX, 1, UINT64_MAX));
    }

    // 12. 多槽 MultiTransferTracker：独立 slotId、单调 seq、4 活跃+暂停豁免+8 总上限、墓碑防复活、W1 全中止
    void TestMultiTransferTrackerTombstoneAndConcurrency()
    {
        ClipboardAndFileSync::MultiTransferTracker mt;
        uint64_t t = 10000;

        // 4 路活跃发送均可启动，slotId 单调非零
        std::vector<uint32_t> sendSlots;
        for (int i = 1; i <= 4; ++i)
        {
            uint32_t sid = mt.Begin(
                "send-" + std::to_string(i),
                ClipboardSync::TransferDirection::Sending,
                "Big" + std::to_string(i) + ".iso",
                ClipboardSync::PasteTargetKind::OtherApp,
                "",
                t, 1, 100ULL * 1024ULL * 1024ULL, true);
            EXPECT_TRUE(sid > 0);
            if (!sendSlots.empty()) EXPECT_TRUE(sid > sendSlots.back());
            sendSlots.push_back(sid);
        }
        EXPECT_EQ(mt.ActiveSendCount(), 4u);
        EXPECT_TRUE(!mt.CanStartSend());

        // 第 5 路活跃发送被拒绝
        EXPECT_EQ(mt.Begin("send-5", ClipboardSync::TransferDirection::Sending, "Extra.iso",
            ClipboardSync::PasteTargetKind::OtherApp, "", t, 1, 1024, true), 0u);

        // 暂停 send-1 后，暂停态不占活跃并发额度 -> ActiveSendCount 降为 3，允许启动 send-5！
        EXPECT_TRUE(mt.Pause("send-1", t + 100));
        EXPECT_EQ(mt.ActiveSendCount(), 3u);
        EXPECT_EQ(mt.OngoingCount(), 4u);
        auto pausedSnap = mt.FindSnapshot("send-1");
        EXPECT_TRUE(pausedSnap.has_value());
        EXPECT_EQ(pausedSnap->phase, ClipboardSync::TransferPhase::Paused);
        EXPECT_NEAR(pausedSnap->ewmaBytesPerSec, 0.0, 0.001);
        uint64_t seqAfterPause = pausedSnap->sequence;
        EXPECT_TRUE(seqAfterPause >= 2u);

        uint32_t send5Slot = mt.Begin("send-5", ClipboardSync::TransferDirection::Sending, "Big5.iso",
            ClipboardSync::PasteTargetKind::OtherApp, "", t + 150, 1, 1024, true);
        EXPECT_TRUE(send5Slot > sendSlots.back());
        EXPECT_EQ(mt.ActiveSendCount(), 4u);
        EXPECT_EQ(mt.OngoingCount(), 5u);

        // 并发启动 3 路接收 -> 总未终结达到 8（上限），第 9 路被拒
        for (int i = 1; i <= 3; ++i)
        {
            uint32_t rid = mt.Begin(
                "recv-" + std::to_string(i),
                ClipboardSync::TransferDirection::Receiving,
                "File" + std::to_string(i) + ".zip",
                ClipboardSync::PasteTargetKind::Desktop,
                "/tmp",
                t + 200, 1, 2048, true);
            EXPECT_TRUE(rid > 0);
        }
        EXPECT_EQ(mt.OngoingCount(), 8u);
        EXPECT_TRUE(!mt.CanStartReceive());
        EXPECT_EQ(mt.Begin("recv-4", ClipboardSync::TransferDirection::Receiving, "Overflow.zip",
            ClipboardSync::PasteTargetKind::Desktop, "/tmp", t + 210, 1, 2048, true), 0u);

        // 取消 send-2 -> 进入终态墓碑表（TTL 60s），任何迟到的 Running/Pause/Complete 更新一律丢弃防复活
        EXPECT_TRUE(mt.MarkCancelled("send-2", t + 300));
        EXPECT_TRUE(mt.IsTombstoned("send-2", t + 300));
        EXPECT_TRUE(!mt.FindSnapshot("send-2").has_value());
        EXPECT_TRUE(!mt.Update("send-2", t + 350, 500, 1000, 0, 1, true));
        EXPECT_TRUE(!mt.Pause("send-2", t + 360));
        EXPECT_TRUE(!mt.Resume("send-2", t + 370));
        EXPECT_TRUE(!mt.MarkCompleted("send-2", t + 380));
        EXPECT_TRUE(!mt.FindSnapshot("send-2").has_value());
        // 60s 内同 transferId 也不允许复活
        EXPECT_EQ(mt.Begin("send-2", ClipboardSync::TransferDirection::Sending, "Zombie.iso",
            ClipboardSync::PasteTargetKind::OtherApp, "", t + 5000, 1, 100, true), 0u);

        // 单调递增 sequence 验证
        EXPECT_TRUE(mt.Update("send-3", t + 400, 4096, 100ULL * 1024ULL * 1024ULL, 0, 1, true));
        auto s3a = mt.FindSnapshot("send-3");
        EXPECT_TRUE(mt.Update("send-3", t + 500, 8192, 100ULL * 1024ULL * 1024ULL, 0, 1, true));
        auto s3b = mt.FindSnapshot("send-3");
        EXPECT_TRUE(s3a.has_value() && s3b.has_value());
        EXPECT_TRUE(s3b->sequence > s3a->sequence);

        // W1: FailAllOngoing 同时中止 Running 与 Paused 的全部会话并写入墓碑
        auto failedIds = mt.FailAllOngoing(t + 600, "传输通道已断开");
        EXPECT_EQ(failedIds.size(), 7u);
        EXPECT_EQ(mt.OngoingCount(), 0u);
        auto pausedNowFailed = mt.FindSnapshot("send-1");
        EXPECT_TRUE(pausedNowFailed.has_value());
        EXPECT_EQ(pausedNowFailed->phase, ClipboardSync::TransferPhase::Failed);
        EXPECT_EQ(pausedNowFailed->errorMessage, std::string("传输通道已断开"));
    }

    // 13. 暂停在途分片无损吸收 + 并发小文件抢占完成 + 零重传续传 SHA-256 100% 匹配 + 取消已暂停任务不发 0x29(ok=false)
    void TestPauseInFlightAbsorptionZeroLossResumeAndCancelNoStreamEnd()
    {
        ScopedTempDir srcDir("pause_src");
        ScopedTempDir dstDir("pause_dst");

        // 构造 1 MB 大文件与 96 KB 小文件
        std::vector<uint8_t> largeData(1024 * 1024 + 333);
        for (size_t i = 0; i < largeData.size(); ++i)
        {
            largeData[i] = static_cast<uint8_t>((i * 29u + 11u) & 0xFFu);
        }
        std::vector<uint8_t> smallData(96 * 1024 + 17);
        for (size_t i = 0; i < smallData.size(); ++i)
        {
            smallData[i] = static_cast<uint8_t>((i * 13u + 5u) & 0xFFu);
        }
        auto largePath = srcDir.path / "LargeMovie.bin";
        auto smallPath = srcDir.path / "QuickNote.bin";
        WriteFileBytes(largePath, largeData);
        WriteFileBytes(smallPath, smallData);

        std::string const expectedLargeSha = ClipboardSync::Sha256Hex(largeData.data(), largeData.size());
        std::string const expectedSmallSha = ClipboardSync::Sha256Hex(smallData.data(), smallData.size());

        ClipboardSync::BulkFrameScheduler sched(2);
        std::mutex renameMutex;
        ClipboardSync::FileTransferReceiver largeRx("tr-large", dstDir.path, true, nullptr, &renameMutex);
        ClipboardSync::FileTransferReceiver smallRx("tr-small", dstDir.path, true, nullptr, &renameMutex);
        ClipboardAndFileSync::MultiTransferTracker recvTracker;

        uint64_t t = 50000;
        EXPECT_TRUE(recvTracker.Begin("tr-large", ClipboardSync::TransferDirection::Receiving, "LargeMovie.bin",
            ClipboardSync::PasteTargetKind::OtherApp, ClipboardSync::FsPathToUtf8(dstDir.path), t, 1, largeData.size(), true) > 0);

        std::atomic<bool> largePaused{ false };
        std::atomic<bool> largeCancelled{ false };
        std::mutex pauseMtx;
        std::condition_variable pauseCv;
        std::deque<ClipboardSync::BulkFrame> purgedOnPause;
        std::atomic<int> largeChunksEmitted{ 0 };

        // 后台大文件发送线程（64KB 切片，使用 BulkFrameScheduler）
        ClipboardSync::FileSendResult largeRes{};
        std::thread largeSender([&]() {
            ClipboardSync::StreamFilesOptions opts{};
            opts.cancelFlag = &largeCancelled;
            opts.pauseCheck = [&]() { return largePaused.load(std::memory_order_acquire); };
            opts.waitWhilePaused = [&]() -> bool {
                std::unique_lock<std::mutex> ul(pauseMtx);
                pauseCv.wait(ul, [&]() {
                    return !largePaused.load(std::memory_order_acquire)
                        || largeCancelled.load(std::memory_order_acquire);
                });
                return !largeCancelled.load(std::memory_order_acquire);
            };
            opts.chunkSizeProvider = []() -> size_t { return ClipboardSync::kSmallChunkSizeBytes; };

            largeRes = ClipboardSync::StreamFilesToPeer(
                "tr-large",
                { largePath },
                "windows",
                [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& data) -> bool {
                    // 先补发上次暂停时从调度器 Purge 出的未发帧
                    for (;;)
                    {
                        std::optional<ClipboardSync::BulkFrame> pending;
                        {
                            std::lock_guard<std::mutex> lk(pauseMtx);
                            if (!purgedOnPause.empty())
                            {
                                pending = std::move(purgedOnPause.front());
                                purgedOnPause.pop_front();
                            }
                        }
                        if (!pending.has_value()) break;
                        if (!sched.Enqueue(std::move(*pending)))
                        {
                            if (largePaused.load(std::memory_order_acquire) && !largeCancelled.load(std::memory_order_acquire))
                            {
                                std::lock_guard<std::mutex> lk(pauseMtx);
                                purgedOnPause.push_front(std::move(*pending));
                            }
                            return false;
                        }
                    }

                    ClipboardSync::BulkFrame f{ type, 100, ClipboardSync::BulkPriority::Auto, data };
                    bool ok = sched.Enqueue(std::move(f));
                    if (ok && type == PeerProtocol::PeerMessageType::FileChunkData)
                    {
                        largeChunksEmitted.fetch_add(1, std::memory_order_release);
                    }
                    return ok;
                },
                opts);
        });

        auto deliverToReceiver = [&](ClipboardSync::BulkFrame const& f, ClipboardSync::FileTransferReceiver& rx, std::string const& tid, uint64_t ts) -> bool {
            std::string_view sv(reinterpret_cast<char const*>(f.payload.data()), f.payload.size());
            switch (f.msgType)
            {
            case PeerProtocol::PeerMessageType::FileStreamManifest:
            {
                auto mf = ClipboardSync::ParseFileStreamManifest(sv);
                if (!mf || !rx.OnManifest(*mf)) return false;
                recvTracker.MarkManifestReceived(tid, ts, rx.BytesDone(), rx.TotalBytes(), rx.FilesDone(), rx.TotalFiles(), rx.ManifestFinal());
                return true;
            }
            case PeerProtocol::PeerMessageType::FileTreeEntry:
            {
                auto te = ClipboardSync::ParseFileTreeEntry(sv);
                return te && rx.OnTreeEntry(*te);
            }
            case PeerProtocol::PeerMessageType::FileChunkData:
            {
                if (!rx.OnChunkData(f.payload.data(), f.payload.size())) return false;
                recvTracker.Update(tid, ts, rx.BytesDone(), rx.TotalBytes(), rx.FilesDone(), rx.TotalFiles(), rx.ManifestFinal());
                return true;
            }
            case PeerProtocol::PeerMessageType::FileStreamEnd:
            {
                auto se = ClipboardSync::ParseFileStreamEnd(sv);
                if (!se || !rx.OnStreamEnd(*se)) return false;
                if (se->scope == "transfer" && rx.IsCompleted())
                {
                    recvTracker.MarkCompleted(tid, ts);
                }
                return true;
            }
            default:
                return false;
            }
        };

        // 先消费大文件的 Manifest + TreeEntry + 3 个分片，再留 1 个“在途分片”在通道里
        int largeChunksDelivered = 0;
        std::optional<ClipboardSync::BulkFrame> inFlightChunk;
        while (largeChunksDelivered < 3)
        {
            auto f = sched.Dequeue();
            EXPECT_TRUE(f.has_value());
            EXPECT_TRUE(deliverToReceiver(*f, largeRx, "tr-large", t + 100));
            if (f->msgType == PeerProtocol::PeerMessageType::FileChunkData)
            {
                ++largeChunksDelivered;
            }
        }
        // 取走 1 个已在途的分片（尚未送达接收端），然后立刻暂停大文件！
        inFlightChunk = sched.Dequeue();
        EXPECT_TRUE(inFlightChunk.has_value());

        // 暂停大文件：发送端 PurgeStream + 接收端切 Paused
        largePaused.store(true, std::memory_order_release);
        auto purged = sched.PurgeStream(100, /*rejectFutureUntilUnblocked=*/true);
        {
            std::lock_guard<std::mutex> lk(pauseMtx);
            for (auto& pf : purged) purgedOnPause.push_back(std::move(pf));
        }
        EXPECT_TRUE(recvTracker.Pause("tr-large", t + 200));

        // 验证：暂停期间在途分片到达 -> 照常写入 .midisplay-part 并累加 SHA-256，绝不把状态改回 Running，速度仍为 0
        uint64_t bytesBeforeInFlight = largeRx.BytesDone();
        EXPECT_TRUE(deliverToReceiver(*inFlightChunk, largeRx, "tr-large", t + 250));
        EXPECT_TRUE(largeRx.BytesDone() > bytesBeforeInFlight);
        auto pausedSnap = recvTracker.FindSnapshot("tr-large");
        EXPECT_TRUE(pausedSnap.has_value());
        EXPECT_EQ(pausedSnap->phase, ClipboardSync::TransferPhase::Paused);
        EXPECT_EQ(pausedSnap->bytesDone, largeRx.BytesDone());
        EXPECT_NEAR(pausedSnap->ewmaBytesPerSec, 0.0, 0.001);

        // 此时大文件暂停着，并发发送并完整接收小文件 QuickNote.bin
        EXPECT_TRUE(recvTracker.Begin("tr-small", ClipboardSync::TransferDirection::Receiving, "QuickNote.bin",
            ClipboardSync::PasteTargetKind::OtherApp, ClipboardSync::FsPathToUtf8(dstDir.path), t + 300, 1, smallData.size(), true) > 0);
        ClipboardSync::FileSendResult smallRes{};
        std::thread smallSender([&]() {
            smallRes = ClipboardSync::StreamFilesToPeer(
                "tr-small",
                { smallPath },
                "windows",
                [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& data) -> bool {
                    return sched.Enqueue(ClipboardSync::BulkFrame{ type, 200, ClipboardSync::BulkPriority::Auto, data });
                });
        });
        while (!smallRx.IsCompleted())
        {
            auto f = sched.Dequeue();
            EXPECT_TRUE(f.has_value());
            EXPECT_EQ(f->streamId, static_cast<uint16_t>(200)); // 暂停的大文件 0 占用链路
            EXPECT_TRUE(deliverToReceiver(*f, smallRx, "tr-small", t + 350));
        }
        smallSender.join();
        EXPECT_TRUE(smallRes.ok);
        EXPECT_TRUE(smallRx.IsCompleted());
        auto smallBytes = ReadFileBytes(dstDir.path / "QuickNote.bin");
        EXPECT_EQ(ClipboardSync::Sha256Hex(smallBytes.data(), smallBytes.size()), expectedSmallSha);

        // 恢复大文件无损续传至结束
        EXPECT_TRUE(recvTracker.Resume("tr-large", t + 500));
        sched.UnblockStream(100);
        {
            std::lock_guard<std::mutex> lk(pauseMtx);
            largePaused.store(false, std::memory_order_release);
        }
        pauseCv.notify_all();

        while (!largeRx.IsCompleted())
        {
            auto f = sched.Dequeue();
            EXPECT_TRUE(f.has_value());
            EXPECT_EQ(f->streamId, static_cast<uint16_t>(100));
            EXPECT_TRUE(deliverToReceiver(*f, largeRx, "tr-large", t + 600));
        }
        largeSender.join();

        EXPECT_TRUE(largeRes.ok);
        EXPECT_TRUE(largeRx.IsCompleted());
        auto receivedLargeBytes = ReadFileBytes(dstDir.path / "LargeMovie.bin");
        EXPECT_EQ(receivedLargeBytes.size(), largeData.size());
        EXPECT_EQ(ClipboardSync::Sha256Hex(receivedLargeBytes.data(), receivedLargeBytes.size()), expectedLargeSha);

        // 13b. 取消已暂停任务：即时唤醒、清理 .midisplay-part，且严禁发送 0x29 FileStreamEnd(ok=false)（W3）
        ScopedTempDir cancelDst("cancel_paused_dst");
        ClipboardSync::FileTransferReceiver cancelRx("tr-cancel-paused", cancelDst.path, true);
        std::atomic<bool> cPaused{ false };
        std::atomic<bool> cCancelled{ false };
        std::mutex cMtx;
        std::condition_variable cCv;
        std::atomic<bool> sawStreamEndOnCancel{ false };
        std::atomic<int> cChunks{ 0 };

        ClipboardSync::FileSendResult cancelRes{};
        std::thread cancelSender([&]() {
            ClipboardSync::StreamFilesOptions opts{};
            opts.cancelFlag = &cCancelled;
            opts.pauseCheck = [&]() { return cPaused.load(std::memory_order_acquire); };
            opts.waitWhilePaused = [&]() -> bool {
                std::unique_lock<std::mutex> ul(cMtx);
                cCv.wait(ul, [&]() {
                    return !cPaused.load(std::memory_order_acquire)
                        || cCancelled.load(std::memory_order_acquire);
                });
                return !cCancelled.load(std::memory_order_acquire);
            };
            opts.chunkSizeProvider = []() -> size_t { return ClipboardSync::kSmallChunkSizeBytes; };

            cancelRes = ClipboardSync::StreamFilesToPeer(
                "tr-cancel-paused",
                { largePath },
                "windows",
                [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& data) -> bool {
                    std::string_view sv(reinterpret_cast<char const*>(data.data()), data.size());
                    if (type == PeerProtocol::PeerMessageType::FileStreamEnd)
                    {
                        auto se = ClipboardSync::ParseFileStreamEnd(sv);
                        if (se && se->scope == "transfer" && !se->ok)
                        {
                            sawStreamEndOnCancel.store(true, std::memory_order_release);
                        }
                        return true;
                    }
                    if (type == PeerProtocol::PeerMessageType::FileStreamManifest)
                    {
                        auto mf = ClipboardSync::ParseFileStreamManifest(sv);
                        return mf && cancelRx.OnManifest(*mf);
                    }
                    if (type == PeerProtocol::PeerMessageType::FileTreeEntry)
                    {
                        auto te = ClipboardSync::ParseFileTreeEntry(sv);
                        return te && cancelRx.OnTreeEntry(*te);
                    }
                    if (type == PeerProtocol::PeerMessageType::FileChunkData)
                    {
                        bool ok = cancelRx.OnChunkData(data.data(), data.size());
                        if (cChunks.fetch_add(1, std::memory_order_acq_rel) == 1)
                        {
                            cPaused.store(true, std::memory_order_release);
                        }
                        return ok;
                    }
                    return true;
                },
                opts);
        });

        // 等待进入暂停态
        while (!cPaused.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));

        // 在暂停态直接取消
        {
            std::lock_guard<std::mutex> lk(cMtx);
            cCancelled.store(true, std::memory_order_release);
        }
        cCv.notify_all();
        cancelSender.join();

        cancelRx.AbortAndCleanup("user_cancelled");
        EXPECT_TRUE(cancelRes.cancelled);
        EXPECT_TRUE(!cancelRes.ok);
        EXPECT_TRUE(!sawStreamEndOnCancel.load(std::memory_order_acquire)); // W3 铁律
        EXPECT_TRUE(std::filesystem::is_empty(cancelDst.path));            // .midisplay-part 已彻底清除
    }

    // 14. 16 槽多 Token TTL 表（10 分钟）与 W1/W2 看门狗超时测试（Paused 豁免 20s 停滞超时）
    void TestFileTokenTableAndWatchdogTimeouts()
    {
        // 14a. 16 槽多 Token 表：复制纯文本/图片只清待粘贴剪贴板索引，不破坏文件与拖拽 Token
        ClipboardSync::ClipboardStateMachine clipSm("win-host");
        ClipboardAndFileSync::FileTokenTable tokenTable;
        uint64_t t0 = 100000;

        std::vector<std::filesystem::path> filePaths = { std::filesystem::path("/tmp/Deck.pptx") };
        std::vector<std::filesystem::path> dragPaths = { std::filesystem::path("/tmp/Archive.tar.gz") };
        clipSm.OnLocalCopyFiles("clip-tok-01", filePaths);
        tokenTable.Authorize("clip-tok-01", filePaths, t0, ClipboardAndFileSync::FileTokenKind::Clipboard);
        tokenTable.Authorize("drag-tok-01", dragPaths, t0, ClipboardAndFileSync::FileTokenKind::Drag, "drag-1");

        // 复制纯文本与图片：clipSm 清空剪贴板文件状态，但 tokenTable 仍保留两个有效 Token
        clipSm.OnLocalCopyText();
        clipSm.OnLocalCopyBlob();
        EXPECT_TRUE(!clipSm.ValidatePullToken("clip-tok-01").has_value());
        auto hitClip = tokenTable.Validate("clip-tok-01", t0 + 60000);
        auto hitDrag = tokenTable.Validate("drag-tok-01", t0 + 60000);
        EXPECT_TRUE(hitClip.has_value() && hitClip->front() == filePaths.front());
        EXPECT_TRUE(hitDrag.has_value() && hitDrag->front() == dragPaths.front());

        // 10 分钟边界测试
        EXPECT_TRUE(tokenTable.Validate("clip-tok-01", t0 + ClipboardSync::kFileTokenTtlMs).has_value());
        EXPECT_TRUE(!tokenTable.Validate("clip-tok-01", t0 + ClipboardSync::kFileTokenTtlMs + 1).has_value());

        // 16 槽上限淘汰最老项
        ClipboardAndFileSync::FileTokenTable capTable;
        for (int i = 1; i <= 18; ++i)
        {
            capTable.Authorize(
                "tok-" + std::to_string(i),
                { std::filesystem::path("/tmp/f" + std::to_string(i)) },
                t0 + static_cast<uint64_t>(i));
        }
        EXPECT_EQ(capTable.Size(t0 + 100), ClipboardAndFileSync::FileTokenTable::kMaxSlots);
        EXPECT_TRUE(!capTable.Validate("tok-1", t0 + 100).has_value());
        EXPECT_TRUE(!capTable.Validate("tok-2", t0 + 100).has_value());
        EXPECT_TRUE(capTable.Validate("tok-3", t0 + 100).has_value());
        EXPECT_TRUE(capTable.Validate("tok-18", t0 + 100).has_value());

        // 14b. W2: 8s Manifest 超时测试
        ClipboardAndFileSync::MultiTransferTracker mt;
        EXPECT_TRUE(mt.Begin("recv-no-mf", ClipboardSync::TransferDirection::Receiving, "Wait.bin",
            ClipboardSync::PasteTargetKind::OtherApp, "/tmp", 1000, 1, 1024, true) > 0);

        auto tickBefore8s = mt.Tick(8999);
        EXPECT_TRUE(tickBefore8s.manifestTimeoutReceives.empty());
        EXPECT_EQ(mt.FindSnapshot("recv-no-mf")->phase, ClipboardSync::TransferPhase::Running);

        auto tickAt8s = mt.Tick(9000);
        EXPECT_EQ(tickAt8s.manifestTimeoutReceives.size(), 1u);
        EXPECT_EQ(tickAt8s.manifestTimeoutReceives[0], std::string("recv-no-mf"));
        EXPECT_EQ(mt.FindSnapshot("recv-no-mf")->phase, ClipboardSync::TransferPhase::Failed);
        EXPECT_TRUE(mt.IsTombstoned("recv-no-mf", 9000));

        // 14c. W1: Active 20s 停滞超时 + Paused 态完全豁免测试
        EXPECT_TRUE(mt.Begin("recv-stall", ClipboardSync::TransferDirection::Receiving, "Movie.mkv",
            ClipboardSync::PasteTargetKind::OtherApp, "/tmp", 10000, 1, 100ULL * 1024ULL * 1024ULL, true) > 0);
        EXPECT_TRUE(mt.MarkManifestReceived("recv-stall", 10500, 0, 100ULL * 1024ULL * 1024ULL, 0, 1, true));

        // t=15000 暂停，保持暂停 90 秒（远超 20s 阈值）绝不触发停滞超时！
        EXPECT_TRUE(mt.Pause("recv-stall", 15000));
        auto tickWhilePaused = mt.Tick(105000);
        EXPECT_TRUE(tickWhilePaused.stallTimeoutReceives.empty());
        EXPECT_TRUE(tickWhilePaused.manifestTimeoutReceives.empty());
        EXPECT_EQ(mt.FindSnapshot("recv-stall")->phase, ClipboardSync::TransferPhase::Paused);

        // t=105000 恢复（重置停滞计时器）：t=124999 仍 Running，t=125000 (+20s) 精确触发停滞超时！
        EXPECT_TRUE(mt.Resume("recv-stall", 105000));
        auto tickBefore20s = mt.Tick(124999);
        EXPECT_TRUE(tickBefore20s.stallTimeoutReceives.empty());
        EXPECT_EQ(mt.FindSnapshot("recv-stall")->phase, ClipboardSync::TransferPhase::Running);

        auto tickAt20s = mt.Tick(125000);
        EXPECT_EQ(tickAt20s.stallTimeoutReceives.size(), 1u);
        EXPECT_EQ(tickAt20s.stallTimeoutReceives[0], std::string("recv-stall"));
        EXPECT_EQ(mt.FindSnapshot("recv-stall")->phase, ClipboardSync::TransferPhase::Failed);
    }

    // 15. TrayProtocol::TransferSlotItem POD 契约、多槽数组与 Pause/Resume 命令闭区间校验
    void TestTrayProtocolMultiTransferPodAndCommandRange()
    {
        static_assert(std::is_trivially_copyable_v<TrayProtocol::TransferSlotItem>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::Snapshot>);

        EXPECT_EQ(TrayProtocol::MaxTransferSlots, 8);
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::Refresh) < static_cast<UINT>(TrayProtocol::Command::PauseFileTransfer));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::PauseFileTransfer) < static_cast<UINT>(TrayProtocol::Command::Exit));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::Refresh) < static_cast<UINT>(TrayProtocol::Command::ResumeFileTransfer));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::ResumeFileTransfer) < static_cast<UINT>(TrayProtocol::Command::Exit));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::CancelFileTransfer) < static_cast<UINT>(TrayProtocol::Command::Exit));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::DismissTransferCapsule) < static_cast<UINT>(TrayProtocol::Command::Exit));

        TrayProtocol::Snapshot src{};
        EXPECT_EQ(src.transferCount, 0);
        EXPECT_EQ(std::size(src.transfers), static_cast<size_t>(8));
        EXPECT_EQ(src.transfers[0].slotId, 0u);
        EXPECT_EQ(src.transfers[0].etaSeconds, -1);

        src.transferCount = 3;
        src.transfers[0].slotId = 11;
        src.transfers[0].direction = 2;
        src.transfers[0].phase = 1;
        src.transfers[0].manifestFinal = true;
        src.transfers[0].capsuleVisible = true;
        src.transfers[0].percent = 45;
        src.transfers[0].bytesDone = 4500;
        src.transfers[0].totalBytes = 10000;
        src.transfers[0].bytesPerSec = 1048576.0;
        src.transfers[0].etaSeconds = 5;

        src.transfers[1].slotId = 12;
        src.transfers[1].direction = 1;
        src.transfers[1].phase = 5; // Paused
        src.transfers[1].manifestFinal = true;
        src.transfers[1].capsuleVisible = true;
        src.transfers[1].percent = 60;

        src.transfers[2].slotId = 13;
        src.transfers[2].direction = 2;
        src.transfers[2].phase = 2; // Completed
        src.transfers[2].isDropFallback = true;
        src.transfers[2].capsuleVisible = true;

        TrayProtocol::Snapshot dst{};
        std::memcpy(&dst, &src, sizeof(TrayProtocol::Snapshot));
        EXPECT_EQ(dst.transferCount, 3);
        EXPECT_EQ(dst.transfers[0].slotId, 11u);
        EXPECT_EQ(dst.transfers[0].phase, 1);
        EXPECT_EQ(dst.transfers[0].percent, 45);
        EXPECT_EQ(dst.transfers[1].slotId, 12u);
        EXPECT_EQ(dst.transfers[1].phase, 5);
        EXPECT_EQ(dst.transfers[2].slotId, 13u);
        EXPECT_TRUE(dst.transfers[2].isDropFallback);
    }

    // 16. TransferCapsuleHud 多行堆叠布局、Paused(5) 与非重叠按钮命中几何单测
    void TestTransferCapsuleStackLayoutAndHitGeometry()
    {
        EXPECT_EQ(static_cast<int>(TransferHud::Phase::Paused), 5);

        auto makeItem = [](uint32_t slotId, TransferHud::Direction dir, TransferHud::Phase phase, bool visible = true) {
            TransferHud::CapsuleModel m{};
            m.visible = visible;
            m.slotId = slotId;
            m.direction = dir;
            m.phase = phase;
            m.manifestFinal = true;
            m.percent = 50;
            m.headline = L"Sample.bin";
            return m;
        };

        // 16a. 空态 / 不可见 / Idle / Cancelled 均不展示
        auto emptyLayout = TransferHud::ComputeStackLayout({
            makeItem(1, TransferHud::Direction::Receiving, TransferHud::Phase::Idle, true),
            makeItem(2, TransferHud::Direction::Sending, TransferHud::Phase::Cancelled, true),
            makeItem(3, TransferHud::Direction::Receiving, TransferHud::Phase::Running, false),
        }, 1.0);
        EXPECT_EQ(emptyLayout.visibleCount, 0);
        EXPECT_EQ(emptyLayout.totalCount, 0);
        EXPECT_NEAR(emptyLayout.bodyWidthDip, 0.0f, 0.01f);
        EXPECT_NEAR(emptyLayout.bodyHeightDip, 0.0f, 0.01f);
        EXPECT_TRUE(emptyLayout.rows.empty());

        // 16b. 1 项保持 352x64 DIP，双圆钮不重叠且位于行内，DPI 缩放正确
        auto oneLayout = TransferHud::ComputeStackLayout({
            makeItem(10, TransferHud::Direction::Receiving, TransferHud::Phase::Running)
        }, 1.5);
        EXPECT_EQ(oneLayout.totalCount, 1);
        EXPECT_EQ(oneLayout.visibleCount, 1);
        EXPECT_EQ(oneLayout.overflowCount, 0);
        EXPECT_NEAR(oneLayout.bodyWidthDip, 352.0f, 0.01f);
        EXPECT_NEAR(oneLayout.bodyHeightDip, 64.0f, 0.01f);
        EXPECT_TRUE(oneLayout.overflowFooterRect.Empty());
        EXPECT_EQ(oneLayout.rows.size(), 1u);
        EXPECT_EQ(oneLayout.rows[0].slotId, 10u);
        EXPECT_TRUE(!oneLayout.rows[0].pauseResumeBtnRect.Empty());
        EXPECT_TRUE(!oneLayout.rows[0].cancelOrDismissBtnRect.Empty());
        EXPECT_TRUE(oneLayout.rows[0].actionBtnRect.Empty());
        EXPECT_TRUE(oneLayout.rows[0].pauseResumeBtnRect.right < oneLayout.rows[0].cancelOrDismissBtnRect.left);
        EXPECT_TRUE(oneLayout.rows[0].rowRect.Contains(
            (oneLayout.rows[0].pauseResumeBtnRect.left + oneLayout.rows[0].pauseResumeBtnRect.right) * 0.5f,
            (oneLayout.rows[0].pauseResumeBtnRect.top + oneLayout.rows[0].pauseResumeBtnRect.bottom) * 0.5f));
        EXPECT_TRUE(oneLayout.rows[0].rowRect.Contains(
            (oneLayout.rows[0].cancelOrDismissBtnRect.left + oneLayout.rows[0].cancelOrDismissBtnRect.right) * 0.5f,
            (oneLayout.rows[0].cancelOrDismissBtnRect.top + oneLayout.rows[0].cancelOrDismissBtnRect.bottom) * 0.5f));
        EXPECT_EQ(oneLayout.pixelWidth, static_cast<int>(std::lround(static_cast<double>(oneLayout.windowWidthDip) * 1.5)));
        EXPECT_EQ(oneLayout.pixelHeight, static_cast<int>(std::lround(static_cast<double>(oneLayout.windowHeightDip) * 1.5)));

        // 16c. 2 项堆叠（352x128 DIP），优先级排序 Paused > Completed，Completed 接收态有非重叠 actionBtnRect
        auto compRecv = makeItem(21, TransferHud::Direction::Receiving, TransferHud::Phase::Completed);
        compRecv.isDropFallback = true;
        auto pausedSend = makeItem(22, TransferHud::Direction::Sending, TransferHud::Phase::Paused);
        auto twoLayout = TransferHud::ComputeStackLayout({ compRecv, pausedSend }, 1.0);
        EXPECT_EQ(twoLayout.visibleCount, 2);
        EXPECT_EQ(twoLayout.overflowCount, 0);
        EXPECT_NEAR(twoLayout.bodyWidthDip, 352.0f, 0.01f);
        EXPECT_NEAR(twoLayout.bodyHeightDip, 128.0f, 0.01f);
        EXPECT_EQ(twoLayout.rows[0].slotId, 22u);
        EXPECT_EQ(twoLayout.rows[0].phase, TransferHud::Phase::Paused);
        EXPECT_TRUE(!twoLayout.rows[0].pauseResumeBtnRect.Empty());
        EXPECT_EQ(twoLayout.rows[1].slotId, 21u);
        EXPECT_EQ(twoLayout.rows[1].phase, TransferHud::Phase::Completed);
        EXPECT_TRUE(twoLayout.rows[1].isDropFallback);
        EXPECT_TRUE(twoLayout.rows[1].pauseResumeBtnRect.Empty());
        EXPECT_TRUE(!twoLayout.rows[1].actionBtnRect.Empty());
        EXPECT_TRUE(twoLayout.rows[1].actionBtnRect.right < twoLayout.rows[1].cancelOrDismissBtnRect.left);
        EXPECT_NEAR(twoLayout.rows[0].rowRect.bottom, twoLayout.rows[1].rowRect.top, 0.01f);

        // 16d. 3 项堆叠（352x192 DIP），优先级 Running > Failed > Completed，无溢出栏
        auto threeLayout = TransferHud::ComputeStackLayout({
            makeItem(31, TransferHud::Direction::Sending, TransferHud::Phase::Completed),
            makeItem(32, TransferHud::Direction::Receiving, TransferHud::Phase::Failed),
            makeItem(33, TransferHud::Direction::Receiving, TransferHud::Phase::Running),
        }, 1.0);
        EXPECT_EQ(threeLayout.visibleCount, 3);
        EXPECT_EQ(threeLayout.overflowCount, 0);
        EXPECT_NEAR(threeLayout.bodyHeightDip, 192.0f, 0.01f);
        EXPECT_TRUE(threeLayout.overflowFooterRect.Empty());
        EXPECT_EQ(threeLayout.rows[0].slotId, 33u); // Running
        EXPECT_EQ(threeLayout.rows[1].slotId, 32u); // Failed
        EXPECT_EQ(threeLayout.rows[2].slotId, 31u); // Completed
        EXPECT_TRUE(threeLayout.rows[1].pauseResumeBtnRect.Empty());
        EXPECT_TRUE(threeLayout.rows[1].actionBtnRect.Empty());
        EXPECT_TRUE(!threeLayout.rows[1].cancelOrDismissBtnRect.Empty());
        // Completed Sending 无本地目录，actionBtnRect 应为空
        EXPECT_TRUE(threeLayout.rows[2].actionBtnRect.Empty());

        // 16e. 5 项溢出（>3 项）：最多显示 3 行 + 24 DIP 溢出汇总栏（总高 216 DIP）
        auto fiveLayout = TransferHud::ComputeStackLayout({
            makeItem(41, TransferHud::Direction::Receiving, TransferHud::Phase::Completed),
            makeItem(42, TransferHud::Direction::Sending, TransferHud::Phase::Paused),
            makeItem(43, TransferHud::Direction::Receiving, TransferHud::Phase::Running),
            makeItem(44, TransferHud::Direction::Sending, TransferHud::Phase::Running),
            makeItem(45, TransferHud::Direction::Receiving, TransferHud::Phase::Failed),
        }, 1.0);
        EXPECT_EQ(fiveLayout.totalCount, 5);
        EXPECT_EQ(fiveLayout.visibleCount, 3);
        EXPECT_EQ(fiveLayout.overflowCount, 2);
        EXPECT_NEAR(fiveLayout.bodyWidthDip, 352.0f, 0.01f);
        EXPECT_NEAR(fiveLayout.bodyHeightDip, 216.0f, 0.01f);
        EXPECT_EQ(fiveLayout.rows[0].slotId, 43u); // Running #1
        EXPECT_EQ(fiveLayout.rows[1].slotId, 44u); // Running #2
        EXPECT_EQ(fiveLayout.rows[2].slotId, 42u); // Paused #1
        EXPECT_TRUE(!fiveLayout.overflowFooterRect.Empty());
        EXPECT_NEAR(fiveLayout.overflowFooterRect.Height(), 24.0f, 0.01f);
        EXPECT_NEAR(fiveLayout.overflowFooterRect.top, fiveLayout.rows[2].rowRect.bottom, 0.01f);
        EXPECT_NEAR(fiveLayout.overflowFooterRect.bottom, fiveLayout.bodyRect.bottom, 0.01f);
    }

    // 17. P1-2 回归：RemoveStream 排空后再删除（绝不截尾丢弃尾帧），且取消路径先 PurgeStream 再 RemoveStream 立即清空
    void TestBulkSchedulerRemoveStreamDrainsBeforeErase()
    {
        ClipboardSync::BulkFrameScheduler sched(2);

        auto makeEndFrame = [](uint16_t sid, std::string const& scope, uint32_t entryId) {
            ClipboardSync::FileStreamEndPayload p{ "tr-tail", scope, entryId, true, "", 1024, 1 };
            std::string json = ClipboardSync::SerializeFileStreamEnd(p);
            ClipboardSync::BulkFrame f{};
            f.msgType = PeerProtocol::PeerMessageType::FileStreamEnd;
            f.streamId = sid;
            f.priority = ClipboardSync::BulkPriority::Auto;
            f.payload.assign(json.begin(), json.end());
            return f;
        };

        // 17a. 流 100 队列内有 2 帧（0x29 file + 0x29 transfer），此时调用 RemoveStream(100) 绝不可截尾
        EXPECT_TRUE(sched.Enqueue(makeEndFrame(100, "file", 1)));
        EXPECT_TRUE(sched.Enqueue(makeEndFrame(100, "transfer", 0)));
        EXPECT_EQ(sched.QueuedCountForStream(100), 2u);

        sched.RemoveStream(100);
        // 仍保留 2 帧待排空
        EXPECT_EQ(sched.QueuedCountForStream(100), 2u);

        auto f1 = sched.Dequeue();
        EXPECT_TRUE(f1.has_value());
        EXPECT_EQ(f1->streamId, static_cast<uint16_t>(100));
        auto end1 = ClipboardSync::ParseFileStreamEnd(
            std::string_view(reinterpret_cast<char const*>(f1->payload.data()), f1->payload.size()));
        EXPECT_TRUE(end1.has_value());
        EXPECT_EQ(end1->scope, std::string("file"));
        EXPECT_EQ(sched.QueuedCountForStream(100), 1u);

        auto f2 = sched.Dequeue();
        EXPECT_TRUE(f2.has_value());
        EXPECT_EQ(f2->streamId, static_cast<uint16_t>(100));
        auto end2 = ClipboardSync::ParseFileStreamEnd(
            std::string_view(reinterpret_cast<char const*>(f2->payload.data()), f2->payload.size()));
        EXPECT_TRUE(end2.has_value());
        EXPECT_EQ(end2->scope, std::string("transfer"));

        // 2 帧排空后流被自动清理，TotalQueuedFrames == 0 且 TryDequeue 为空
        EXPECT_EQ(sched.QueuedCountForStream(100), 0u);
        EXPECT_EQ(sched.TotalQueuedFrames(), 0u);
        EXPECT_TRUE(!sched.TryDequeue().has_value());

        // 同 streamId 后续可安全复用且不会因旧标记被误删
        EXPECT_TRUE(sched.Enqueue(makeEndFrame(100, "file", 2)));
        EXPECT_EQ(sched.QueuedCountForStream(100), 1u);
        auto reused = sched.TryDequeue();
        EXPECT_TRUE(reused.has_value());
        EXPECT_EQ(reused->streamId, static_cast<uint16_t>(100));

        // 17b. 取消路径：先 PurgeStream(sid, true) 再 RemoveStream(sid) 立即清空且流被立即删除
        EXPECT_TRUE(sched.Enqueue(makeEndFrame(101, "file", 1)));
        EXPECT_TRUE(sched.Enqueue(makeEndFrame(101, "transfer", 0)));
        EXPECT_EQ(sched.QueuedCountForStream(101), 2u);

        auto purged = sched.PurgeStream(101, /*rejectFutureUntilUnblocked=*/true);
        EXPECT_EQ(purged.size(), 2u);
        sched.RemoveStream(101);
        EXPECT_EQ(sched.QueuedCountForStream(101), 0u);
        EXPECT_EQ(sched.TotalQueuedFrames(), 0u);
        EXPECT_TRUE(!sched.TryDequeue().has_value());
    }

    // 18. P2-3 回归：FlushAndFailWaiters 封禁活跃文件流避免通道瞬断产生字节缺口，UnblockStream / ResetForRestart 后恢复
    void TestBulkSchedulerFlushBlocksActiveFileStreams()
    {
        ClipboardSync::BulkFrameScheduler sched(2);

        auto makeChunk = [](uint16_t sid, uint8_t fill) {
            ClipboardSync::BulkFrame f{};
            f.msgType = PeerProtocol::PeerMessageType::FileChunkData;
            f.streamId = sid;
            f.priority = ClipboardSync::BulkPriority::Auto;
            f.payload.resize(4 + 1024, fill);
            return f;
        };

        // 活跃文件流 102 入队一帧
        sched.SetStreamMetadata(102, true, 10ULL * 1024ULL * 1024ULL);
        EXPECT_TRUE(sched.Enqueue(makeChunk(102, 0x11)));
        EXPECT_EQ(sched.QueuedCountForStream(102), 1u);

        // 通道断线触发 FlushAndFailWaiters：队列清空且活跃文件流 102 被封禁
        sched.FlushAndFailWaiters();
        EXPECT_EQ(sched.TotalQueuedFrames(), 0u);
        EXPECT_TRUE(!sched.Enqueue(makeChunk(102, 0x22)));

        // UnblockStream 后恢复可入队
        sched.UnblockStream(102);
        EXPECT_TRUE(sched.Enqueue(makeChunk(102, 0x33)));
        EXPECT_EQ(sched.QueuedCountForStream(102), 1u);

        // 再次 FlushAndFailWaiters 封禁，验证 ResetForRestart 后恢复正常
        sched.FlushAndFailWaiters();
        EXPECT_TRUE(!sched.Enqueue(makeChunk(102, 0x44)));
        sched.ResetForRestart();
        EXPECT_TRUE(sched.Enqueue(makeChunk(102, 0x55)));
        auto popped = sched.TryDequeue();
        EXPECT_TRUE(popped.has_value());
        EXPECT_EQ(popped->streamId, static_cast<uint16_t>(102));
        EXPECT_EQ(popped->payload[4], 0x55u);
    }

    // 19. P2-6 回归：Manifest 未到达前暂停超过 8s 后恢复，不误判 Manifest 超时，直到恢复满 8s 后才超时
    void TestMultiTransferTrackerResumeBeforeManifestResetsCreatedAt()
    {
        ClipboardAndFileSync::MultiTransferTracker mt;
        uint64_t const t0 = 100000;

        // 开始接收，manifestReceived = false, createdAtMs = t0
        uint32_t slotId = mt.Begin(
            "tr-pre-manifest-pause",
            ClipboardSync::TransferDirection::Receiving,
            "Pending.zip",
            ClipboardSync::PasteTargetKind::Desktop,
            "/tmp",
            t0,
            1,
            0,
            false);
        EXPECT_TRUE(slotId > 0);

        // t0 + 1s 暂停
        EXPECT_TRUE(mt.Pause("tr-pre-manifest-pause", t0 + 1000));

        // 暂停期间超过 8s（t0 + 12s）不应触发超时
        auto tickPaused = mt.Tick(t0 + 12000);
        EXPECT_TRUE(tickPaused.manifestTimeoutReceives.empty());

        // t0 + 15s 恢复：此时应刷新 createdAtMs = t0 + 15000
        EXPECT_TRUE(mt.Resume("tr-pre-manifest-pause", t0 + 15000));

        // t0 + 16s（恢复仅 1s，但距初始 t0 已 16s）绝不可误判 Manifest 超时
        auto tickAfterResume = mt.Tick(t0 + 16000);
        EXPECT_TRUE(tickAfterResume.manifestTimeoutReceives.empty());
        auto snapOk = mt.FindSnapshot("tr-pre-manifest-pause");
        EXPECT_TRUE(snapOk.has_value());
        EXPECT_EQ(snapOk->phase, ClipboardSync::TransferPhase::Running);

        // t0 + 24s（距恢复已 9s >= 8s）才应触发 Manifest 超时
        auto tickTimedOut = mt.Tick(t0 + 24000);
        EXPECT_EQ(tickTimedOut.manifestTimeoutReceives.size(), 1u);
        EXPECT_EQ(tickTimedOut.manifestTimeoutReceives[0], std::string("tr-pre-manifest-pause"));
        auto snapFailed = mt.FindSnapshot("tr-pre-manifest-pause");
        EXPECT_TRUE(snapFailed.has_value());
        EXPECT_EQ(snapFailed->phase, ClipboardSync::TransferPhase::Failed);
    }

    // 20. FileTransferReceiver 防子目录清洗撞名、大小写撞名、同批顶层撞名与文件/目录撞名静默覆盖
    void TestReceiverSubdirAndTopLevelCollisionSafety()
    {
        ScopedTempDir dst("rx_collision");
        std::string const tid = "tr-col-001";
        ClipboardSync::FileTransferReceiver rx(tid, dst.path, /*sanitizeForWindows=*/true);

        ClipboardSync::FileStreamManifestPayload mf{ tid, true, "", true, 10, 84 };
        EXPECT_TRUE(rx.OnManifest(mf));

        auto feedFile = [&](uint32_t entryId, std::string const& relPath, std::string const& content) {
            std::vector<uint8_t> bytes(content.begin(), content.end());
            ClipboardSync::FileTreeEntryPayload te{ tid, entryId, "file", relPath, bytes.size(), 0644, 0 };
            EXPECT_TRUE(rx.OnTreeEntry(te));
            auto chunk = ClipboardSync::EncodeFileChunkData(entryId, bytes.data(), bytes.size());
            EXPECT_TRUE(rx.OnChunkData(chunk.data(), chunk.size()));
            ClipboardSync::FileStreamEndPayload fe{
                tid, "file", entryId, true, ClipboardSync::Sha256Hex(bytes.data(), bytes.size()), bytes.size(), 1
            };
            EXPECT_TRUE(rx.OnStreamEnd(fe));
        };

        auto feedDir = [&](uint32_t entryId, std::string const& relPath) {
            ClipboardSync::FileTreeEntryPayload te{ tid, entryId, "dir", relPath, 0, 0755, 0 };
            EXPECT_TRUE(rx.OnTreeEntry(te));
        };

        // 1) 同批顶层大小写撞名：Report.txt vs report.txt
        feedFile(1, "Report.txt", "TOP_A");
        feedFile(2, "report.txt", "TOP_B");

        // 2) 同批顶层文件与目录撞名：Docs (file) vs docs (dir) + docs/inside.txt
        feedFile(3, "Docs", "DOCS_FILE");
        feedDir(4, "docs");
        feedFile(5, "docs/inside.txt", "DOCS_DIR_FILE");

        // 3) 子目录清洗后撞名（a:1.txt + a?1.txt）+ 大小写撞名（ReadMe.md + readme.md）
        feedDir(6, "Project");
        feedFile(7, "Project/a:1.txt", "COLON_1");
        feedFile(8, "Project/a?1.txt", "QUEST_1");
        feedFile(9, "Project/ReadMe.md", "README_MIXED");
        feedFile(10, "Project/readme.md", "README_LOWER");

        // 4) 兄弟子目录清洗后撞名：Project/dir:a/x.txt + Project/dir?a/y.txt
        feedDir(11, "Project/dir:a");
        feedFile(12, "Project/dir:a/x.txt", "DIR_A_X");
        feedDir(13, "Project/dir?a");
        feedFile(14, "Project/dir?a/y.txt", "DIR_B_Y");

        ClipboardSync::FileStreamEndPayload tend{ tid, "transfer", 0, true, "", 84, 10 };
        EXPECT_TRUE(rx.OnStreamEnd(tend));
        EXPECT_TRUE(rx.IsCompleted());
        EXPECT_EQ(rx.FilesDone(), 10);
        EXPECT_TRUE(rx.CollisionRenameCount() >= 5);

        auto readText = [](std::filesystem::path const& p) {
            auto bytes = ReadFileBytes(p);
            return std::string(reinterpret_cast<char const*>(bytes.data()), bytes.size());
        };

        EXPECT_EQ(readText(dst.path / "Report.txt"), "TOP_A");
        EXPECT_EQ(readText(dst.path / "report (1).txt"), "TOP_B");
        EXPECT_EQ(readText(dst.path / "Docs"), "DOCS_FILE");
        EXPECT_EQ(readText(dst.path / "docs (1)" / "inside.txt"), "DOCS_DIR_FILE");
        EXPECT_EQ(readText(dst.path / "Project" / "a_1.txt"), "COLON_1");
        EXPECT_EQ(readText(dst.path / "Project" / "a_1 (1).txt"), "QUEST_1");
        EXPECT_EQ(readText(dst.path / "Project" / "ReadMe.md"), "README_MIXED");
        EXPECT_EQ(readText(dst.path / "Project" / "readme (1).md"), "README_LOWER");
        EXPECT_EQ(readText(dst.path / "Project" / "dir_a" / "x.txt"), "DIR_A_X");
        EXPECT_EQ(readText(dst.path / "Project" / "dir_a (1)" / "y.txt"), "DIR_B_Y");
    }

    // 21. 脱敏 [XFER] 扩展名统计、速率格式化与 FileTransferReceiver 回调日志零文件名泄露
    void TestXferLogPrivacyAndExtensionStats()
    {
        EXPECT_EQ(ClipboardSync::ExtractSafeExtension("SecretFolder/Salary2026.PDF"), ".pdf");
        EXPECT_EQ(ClipboardSync::ExtractSafeExtension("README"), "(none)");
        EXPECT_EQ(ClipboardSync::ExtractSafeExtension("a.verylongextensionname"), "(other)");

        std::unordered_map<std::string, int> counts{ { ".json", 15 }, { ".ts", 120 }, { ".md", 15 } };
        EXPECT_EQ(ClipboardSync::FormatTopExtensions(counts), ".ts:120,.json:15,.md:15");
        EXPECT_EQ(ClipboardSync::FormatTransferMbps(1048576ULL * 20ULL, 2000ULL), "10.00");

        ScopedTempDir src("xfer_log_src");
        ScopedTempDir dst("xfer_log_dst");
        auto secretDir = src.path / "ConfidentialClientDir";
        WriteFileString(secretDir / "SecretPayroll2026.pdf", "PDF_DATA");
        WriteFileString(secretDir / "PrivateKeyNotes.ts", "TS_DATA");

        std::vector<std::string> rxLogs;
        std::string const tid = "tr-xferlog01";
        ClipboardSync::FileTransferReceiver rx(
            tid,
            dst.path,
            /*sanitizeForWindows=*/true,
            nullptr,
            nullptr,
            [&](std::string const& line) { rxLogs.push_back(line); });

        auto sendRes = ClipboardSync::StreamFilesToPeer(
            tid,
            { secretDir },
            "windows",
            [&](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& payload) -> bool {
                std::string_view sv(reinterpret_cast<char const*>(payload.data()), payload.size());
                switch (type)
                {
                case PeerProtocol::PeerMessageType::FileStreamManifest:
                {
                    auto mf = ClipboardSync::ParseFileStreamManifest(sv);
                    return mf && rx.OnManifest(*mf);
                }
                case PeerProtocol::PeerMessageType::FileTreeEntry:
                {
                    auto te = ClipboardSync::ParseFileTreeEntry(sv);
                    return te && rx.OnTreeEntry(*te);
                }
                case PeerProtocol::PeerMessageType::FileChunkData:
                    return rx.OnChunkData(payload.data(), payload.size());
                case PeerProtocol::PeerMessageType::FileStreamEnd:
                {
                    auto se = ClipboardSync::ParseFileStreamEnd(sv);
                    return se && rx.OnStreamEnd(*se);
                }
                default:
                    return false;
                }
            });

        EXPECT_TRUE(sendRes.ok);
        EXPECT_EQ(sendRes.filesSent, 2);
        EXPECT_EQ(sendRes.dirsSent, 1);
        EXPECT_EQ(sendRes.topExts, ".pdf:1,.ts:1");
        EXPECT_TRUE(rx.IsCompleted());
        EXPECT_EQ(rx.DirsDone(), 1);
        EXPECT_EQ(rx.TopExtensionsSummary(), ".pdf:1,.ts:1");

        // 验证接收端失败回调日志脱敏（严禁含敏感文件名）
        ScopedTempDir dstBad("xfer_log_bad");
        std::vector<std::string> badLogs;
        ClipboardSync::FileTransferReceiver badRx(
            "tr-bad01",
            dstBad.path,
            true,
            nullptr,
            nullptr,
            [&](std::string const& line) { badLogs.push_back(line); });
        EXPECT_TRUE(!badRx.OnTreeEntry({ "tr-bad01", 1, "file", "../SuperSecretFile.pdf", 10, 0644, 0 }));
        EXPECT_TRUE(!badLogs.empty());
        EXPECT_TRUE(badLogs[0].find("[XFER #tr-bad01] fail dir=rx reason=invalid_rel_path") != std::string::npos);
        EXPECT_TRUE(badLogs[0].find("SuperSecretFile") == std::string::npos);
    }

    // 22. M8: 落盘零覆盖原子提交（并发抢注撞名有界重试最多 16 次、其他错误立即中止、文件/目录原生零覆盖）
    void TestAtomicRenameNoOverwriteCollisionRetryAndBounds()
    {
        auto readText = [](std::filesystem::path const& p) {
            auto bytes = ReadFileBytes(p);
            return std::string(reinterpret_cast<char const*>(bytes.data()), bytes.size());
        };

        // 1) 模拟提交窗口内第三方进程连续两次抢注同名文件：前两次报 TargetAlreadyExists 并落盘抢注文件，第 3 次成功落盘 report (2).txt
        {
            ScopedTempDir dir("m8_race_retry");
            auto staging = dir.path / ".midisplay-part-race";
            WriteFileString(staging, "STAGED_NEW_DATA");

            int callCount = 0;
            int retryCount = -1;
            std::vector<std::string> triedNames;
            auto committed = ClipboardSync::CommitStagedRootNoOverwriteWithRetry(
                staging,
                dir.path,
                "report.txt",
                /*isDir=*/false,
                [&](std::filesystem::path const& src, std::filesystem::path const& dst) -> ClipboardSync::AtomicRenameAttemptResult {
                    ++callCount;
                    triedNames.push_back(ClipboardSync::FsPathToUtf8(dst.filename()));
                    if (callCount == 1)
                    {
                        WriteFileString(dst, "RACER_0");
                        return ClipboardSync::AtomicRenameAttemptResult::TargetAlreadyExists;
                    }
                    if (callCount == 2)
                    {
                        WriteFileString(dst, "RACER_1");
                        return ClipboardSync::AtomicRenameAttemptResult::TargetAlreadyExists;
                    }
                    return ClipboardSync::TryAtomicRenameNoOverwrite(src, dst);
                },
                &retryCount,
                ClipboardSync::kMaxAtomicRenameCollisionRetries);

            EXPECT_TRUE(committed.has_value());
            EXPECT_EQ(callCount, 3);
            EXPECT_EQ(retryCount, 2);
            EXPECT_EQ(triedNames.size(), 3u);
            EXPECT_EQ(triedNames[0], "report.txt");
            EXPECT_EQ(triedNames[1], "report (1).txt");
            EXPECT_EQ(triedNames[2], "report (2).txt");
            EXPECT_EQ(*committed, dir.path / "report (2).txt");
            EXPECT_EQ(readText(dir.path / "report.txt"), "RACER_0");
            EXPECT_EQ(readText(dir.path / "report (1).txt"), "RACER_1");
            EXPECT_EQ(readText(dir.path / "report (2).txt"), "STAGED_NEW_DATA");
            EXPECT_TRUE(!std::filesystem::exists(staging));
        }

        // 2) 持续撞名时严格受 16 次上界约束，绝不死循环
        {
            ScopedTempDir dir("m8_bounded_16");
            auto staging = dir.path / ".midisplay-part-cap";
            WriteFileString(staging, "KEEP_STAGED");

            int callCount = 0;
            int retryCount = -1;
            auto committed = ClipboardSync::CommitStagedRootNoOverwriteWithRetry(
                staging,
                dir.path,
                "busy.txt",
                /*isDir=*/false,
                [&](std::filesystem::path const&, std::filesystem::path const& dst) {
                    ++callCount;
                    WriteFileString(dst, "OCCUPIED_" + std::to_string(callCount));
                    return ClipboardSync::AtomicRenameAttemptResult::TargetAlreadyExists;
                },
                &retryCount,
                ClipboardSync::kMaxAtomicRenameCollisionRetries);

            EXPECT_TRUE(!committed.has_value());
            EXPECT_EQ(callCount, 16);
            EXPECT_EQ(retryCount, 16);
            EXPECT_TRUE(std::filesystem::exists(staging));
        }

        // 3) 非撞名错误（如权限/IO 失败）立刻中止，不做冗余重试
        {
            ScopedTempDir dir("m8_fail_fast");
            auto staging = dir.path / ".midisplay-part-io";
            WriteFileString(staging, "IO_ERR");

            int callCount = 0;
            int retryCount = -1;
            auto committed = ClipboardSync::CommitStagedRootNoOverwriteWithRetry(
                staging,
                dir.path,
                "io.txt",
                /*isDir=*/false,
                [&](std::filesystem::path const&, std::filesystem::path const&) {
                    ++callCount;
                    return ClipboardSync::AtomicRenameAttemptResult::FailedOther;
                },
                &retryCount,
                ClipboardSync::kMaxAtomicRenameCollisionRetries);

            EXPECT_TRUE(!committed.has_value());
            EXPECT_EQ(callCount, 1);
            EXPECT_EQ(retryCount, 0);
        }

        // 4) 平台原生 TryAtomicRenameNoOverwrite 拒绝覆盖已存在文件与目录
        {
            ScopedTempDir dir("m8_native_no_overwrite");
            auto existingFile = dir.path / "keep.txt";
            auto stagedFile = dir.path / ".staged-file";
            WriteFileString(existingFile, "ORIGINAL_FILE");
            WriteFileString(stagedFile, "NEW_FILE");

            auto fileRes = ClipboardSync::TryAtomicRenameNoOverwrite(stagedFile, existingFile);
            EXPECT_EQ(static_cast<int>(fileRes), static_cast<int>(ClipboardSync::AtomicRenameAttemptResult::TargetAlreadyExists));
            EXPECT_EQ(readText(existingFile), "ORIGINAL_FILE");
            EXPECT_TRUE(std::filesystem::exists(stagedFile));

            auto freshFile = dir.path / "keep (1).txt";
            auto okFileRes = ClipboardSync::TryAtomicRenameNoOverwrite(stagedFile, freshFile);
            EXPECT_EQ(static_cast<int>(okFileRes), static_cast<int>(ClipboardSync::AtomicRenameAttemptResult::Succeeded));
            EXPECT_EQ(readText(freshFile), "NEW_FILE");

            auto existingDir = dir.path / "Folder";
            auto stagedDir = dir.path / ".staged-dir";
            WriteFileString(existingDir / "orig.txt", "ORIG_DIR");
            WriteFileString(stagedDir / "new.txt", "NEW_DIR");

            auto dirRes = ClipboardSync::TryAtomicRenameNoOverwrite(stagedDir, existingDir);
            EXPECT_EQ(static_cast<int>(dirRes), static_cast<int>(ClipboardSync::AtomicRenameAttemptResult::TargetAlreadyExists));
            EXPECT_EQ(readText(existingDir / "orig.txt"), "ORIG_DIR");
            EXPECT_TRUE(std::filesystem::exists(stagedDir / "new.txt"));

            auto freshDir = dir.path / "Folder (1)";
            auto okDirRes = ClipboardSync::TryAtomicRenameNoOverwrite(stagedDir, freshDir);
            EXPECT_EQ(static_cast<int>(okDirRes), static_cast<int>(ClipboardSync::AtomicRenameAttemptResult::Succeeded));
            EXPECT_EQ(readText(freshDir / "new.txt"), "NEW_DIR");
        }
    }

    void TestLargeClipboardPreview()
    {
        ClipboardAndFileSync::ClipboardHistoryStore store;
        store.SyncOwner("peer", true);
        auto const generation = store.Generation();
        auto const limit = ClipboardAndFileSync::kMaxClipboardHistoryPayloadBytes;
        std::string bytes(95, 'a');
        bytes += "中";
        bytes.resize(limit + 1, 'x');
        EXPECT_EQ(store.RecordLargePreview("text/plain", std::string_view(bytes).substr(0, limit), "peer", 1), 0u);
        EXPECT_EQ(store.RecordLargePreview("unknown", bytes, "peer", 1), 0u);
        auto const text = store.RecordLargePreview("text/plain", bytes, "", 1, true, generation);
        auto const image = store.RecordLargePreview("image/png", bytes, "peer", 2);
        EXPECT_TRUE(text && image && !store.FindPayload(text) && !store.FindPayload(image));
        EXPECT_TRUE(store.SetThumbnail(image, "AQID") && !store.SetThumbnail(text, "AQID"));
        auto const rows = store.Summaries();
        EXPECT_EQ(rows.size(), 2u);
        EXPECT_TRUE(rows[0].previewOnly && rows[0].isImage && !rows[0].local);
        EXPECT_EQ(rows[0].kind, "image");
        EXPECT_EQ(rows[0].thumbnail, "AQID");
        EXPECT_TRUE(rows[1].previewOnly && !rows[1].isImage && rows[1].local);
        EXPECT_EQ(rows[1].kind, "text");
        EXPECT_EQ(rows[1].textPreview, std::string(95, 'a'));
        store.Clear();
        EXPECT_TRUE(!store.SetThumbnail(image, "AQID"));
        EXPECT_EQ(store.RecordLargePreview("image/png", bytes, "", 3, true, generation), 0u);
        store.SyncOwner("peer", false);
        EXPECT_EQ(store.RecordLargePreview("text/plain", bytes, "peer", 4), 0u);
        EXPECT_TRUE(store.Summaries().empty());
        store.SyncOwner("peer", true);
        auto const small = store.RecordText("copyable", "peer", "", 5);
        EXPECT_TRUE(small && !store.Summaries().front().previewOnly && store.FindPayload(small));
    }

    void TestReceivedFilePreviewBinding()
    {
        ClipboardAndFileSync::ClipboardHistoryStore store;
        store.SyncOwner("peer", true);
        ClipboardSync::RemoteFileIndexPayload file{};
        file.originHostId = "peer";
        file.clock = 20;
        file.token = "first";
        file.itemCount = 1;
        file.items = {{"photo.png", false, 10}};
        auto const first = store.RecordFiles(file, false, 100);
        auto const preview = store.BindFilePreview(file, 7, 8);
        EXPECT_EQ(preview.id, first);
        EXPECT_TRUE(preview.Matches(7, 8));
        EXPECT_TRUE(!preview.Matches(9, 8) && !preview.Matches(7, 9));
        EXPECT_TRUE(!store.BindFilePreview(file, 7, 0).Matches(7, 0));
        auto const original = file;
        file.originHostId = "different";
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);
        file.originHostId = "peer";
        file.clock++;
        file.token = "second";
        auto const second = store.RecordFiles(file, false, 100);
        EXPECT_EQ(store.BindFilePreview(original, 7, 8).id, 0u);
        EXPECT_TRUE(store.SetThumbnail(preview.id, "AQID"));
        auto const entries = store.Summaries();
        EXPECT_EQ(entries[0].id, second);
        EXPECT_TRUE(entries[0].thumbnail.empty() && entries[0].armed);
        EXPECT_EQ(entries[1].thumbnail, "AQID");
        EXPECT_TRUE(!store.FindPayload(first).has_value());
        store.Disarm();
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);

        file.clock++;
        file.items[0].name = "movie.MOV";
        auto const video = store.RecordFiles(file, false, 101);
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, video);
        store.Clear();
        EXPECT_TRUE(!store.SetThumbnail(video, "AQID"));
        file.itemCount = 2;
        store.RecordFiles(file, false, 102);
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);
        file.itemCount = 1;
        file.hasDirectories = true;
        store.RecordFiles(file, false, 103);
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);
        file.hasDirectories = false;
        store.RecordFiles(file, true, 104);
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);
        file.items[0].name = "notes.txt";
        store.RecordFiles(file, false, 105);
        EXPECT_EQ(store.BindFilePreview(file, 7, 8).id, 0u);
    }

    void TestSharedClipboardHistory()
    {
        ClipboardAndFileSync::ClipboardHistoryStore store;
        store.SyncOwner("peer", true);
        auto const generation = store.Generation();
        auto const localText = store.RecordText("local", "windows", "mpc", 100u, true);
        auto const remoteImage = store.RecordImagePng({1, 2}, "peer", "Mac", 101u);
        EXPECT_TRUE(localText && remoteImage);
        EXPECT_TRUE(store.SetThumbnail(remoteImage, "AQID"));
        EXPECT_TRUE(!store.SetThumbnail(remoteImage, std::string(4097, 'a')));
        EXPECT_TRUE(!store.SetThumbnail(localText, "AQID"));
        ClipboardSync::RemoteFileIndexPayload index{};
        index.itemCount = 1;
        index.originHostId = "peer";
        index.token = "capability";
        index.items = {{R"(C:\private\demo.MOV)", false, 1}};
        auto const movie = store.RecordFiles(index, false, 102u);
        EXPECT_TRUE(movie != 0 && !store.FindPayload(movie).has_value());
        auto entries = store.Summaries();
        EXPECT_EQ(entries.size(), 3u);
        EXPECT_TRUE(entries[0].armed && !entries[0].local && !entries[0].isImage);
        auto const pendingSend = store.Generation();
        store.CancelPendingSend();
        EXPECT_EQ(store.RecordText("superseded", "", "", 99u, true, pendingSend), 0u);
        EXPECT_TRUE(store.Summaries()[0].armed);
        EXPECT_EQ(entries[0].kind, "video");
        EXPECT_EQ(entries[0].textPreview, "demo.MOV");
        EXPECT_EQ(entries[1].thumbnail, "AQID");
        EXPECT_TRUE(entries[1].isImage && !entries[1].local);
        EXPECT_TRUE(entries[2].local);
        EXPECT_EQ(entries[2].peerName, "mpc");
        EXPECT_EQ(pendingSend, generation);
        store.Disarm();
        EXPECT_TRUE(!store.Summaries()[0].armed);
        index.originHostId = "windows";
        index.items[0] = {"demo.png", false, 1};
        auto const file = store.RecordFiles(index, true, 103u);
        EXPECT_TRUE(!store.FindPayload(file).has_value());
        EXPECT_TRUE(store.SetThumbnail(file, "AQID"));
        entries = store.Summaries();
        EXPECT_EQ(entries[0].kind, "image");
        EXPECT_TRUE(!entries[0].isImage && entries[0].local && !entries[0].armed);
        index.items[0].isDir = true;
        store.RecordFiles(index, true, 104u);
        EXPECT_EQ(store.Summaries()[0].kind, "folder");
        index.itemCount = 3;
        store.RecordFiles(index, true, 105u);
        EXPECT_EQ(store.Summaries()[0].kind, "bundle");
        EXPECT_EQ(store.Summaries().size(), 6u);
        auto const beforeClear = store.Generation();
        store.Clear();
        EXPECT_TRUE(!store.SetThumbnail(file, "AQID"));
        EXPECT_EQ(store.RecordText("late", "", "", 106u, true, beforeClear), 0u);
        auto const current = store.Generation();
        store.SyncOwner("new", true);
        EXPECT_EQ(store.RecordImagePng({1}, "", "", 107u, true, current), 0u);
        store.SyncOwner("new", false);
        EXPECT_EQ(store.RecordFiles(index, true, 108u), 0u);
        EXPECT_TRUE(store.Summaries().empty());
        store.SyncOwner("new", true);
        EXPECT_TRUE(store.RecordText("first", "", "", 109u, true) != 0u);
    }

    // 23. Wave 2: ClipboardHistoryStore 最近 10 条环形缓冲、2 MiB 上限、UTF-8 安全截断、owner/开关清空与 FindPayload 往返
    void TestClipboardHistoryStore()
    {
        auto isValidUtf8 = [](std::string_view s) {
            size_t i = 0u;
            while (i < s.size())
            {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (c < 0x80u)
                {
                    ++i;
                }
                else if ((c & 0xE0u) == 0xC0u)
                {
                    if (c < 0xC2u || s.size() - i < 2u) return false;
                    if ((static_cast<unsigned char>(s[i + 1u]) & 0xC0u) != 0x80u) return false;
                    i += 2u;
                }
                else if ((c & 0xF0u) == 0xE0u)
                {
                    if (s.size() - i < 3u) return false;
                    unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
                    unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
                    if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
                    if ((c == 0xE0u && b1 < 0xA0u) || (c == 0xEDu && b1 >= 0xA0u)) return false;
                    i += 3u;
                }
                else if ((c & 0xF8u) == 0xF0u)
                {
                    if (c > 0xF4u || s.size() - i < 4u) return false;
                    unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
                    unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
                    unsigned char b3 = static_cast<unsigned char>(s[i + 3u]);
                    if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
                    if ((c == 0xF0u && b1 < 0x90u) || (c == 0xF4u && b1 >= 0x90u)) return false;
                    i += 4u;
                }
                else
                {
                    return false;
                }
            }
            return true;
        };

        ClipboardAndFileSync::ClipboardHistoryStore store;

        // 空载荷与超过 2 MiB 的载荷必须被拒绝且返回 0
        EXPECT_EQ(store.RecordText("", "peer-a", "MacBook", 100u), 0u);
        EXPECT_EQ(store.RecordImagePng({}, "peer-a", "MacBook", 100u), 0u);
        std::string oversizedText(ClipboardAndFileSync::kMaxClipboardHistoryPayloadBytes + 1u, 'x');
        std::vector<uint8_t> oversizedPng(ClipboardAndFileSync::kMaxClipboardHistoryPayloadBytes + 1u, 0xABu);
        EXPECT_EQ(store.RecordText(oversizedText, "peer-a", "MacBook", 100u), 0u);
        EXPECT_EQ(store.RecordImagePng(oversizedPng, "peer-a", "MacBook", 100u), 0u);
        EXPECT_TRUE(store.Summaries().empty());

        // 恰好 2 MiB 的载荷允许入队
        std::string exactText(ClipboardAndFileSync::kMaxClipboardHistoryPayloadBytes, 'z');
        uint32_t exactId = store.RecordText(exactText, "peer-a", "MacBook", 101u);
        EXPECT_TRUE(exactId != 0u);
        auto exactPayload = store.FindPayload(exactId);
        EXPECT_TRUE(exactPayload.has_value());
        EXPECT_TRUE(!exactPayload->isImage);
        EXPECT_EQ(exactPayload->utf8Text.size(), ClipboardAndFileSync::kMaxClipboardHistoryPayloadBytes);

        // 超限载荷不得破坏已有历史或切换 owner
        EXPECT_EQ(store.RecordText(oversizedText, "peer-b", "OtherMac", 102u), 0u);
        EXPECT_EQ(store.Summaries().size(), 1u);
        EXPECT_EQ(store.Summaries()[0].id, exactId);

        // 换行规范化 + ASCII 与多字节中文/Emoji UTF-8 边界安全截断
        std::string multiline = "line1\r\nline2\nline3\rline4";
        uint32_t multiId = store.RecordText(multiline, "peer-a", "MacBook", 103u);
        EXPECT_TRUE(multiId > exactId);
        auto multiSummaries = store.Summaries();
        EXPECT_EQ(multiSummaries[0].textPreview, "line1 line2 line3 line4");
        EXPECT_EQ(multiSummaries[0].peerName, "MacBook");
        EXPECT_EQ(multiSummaries[0].receivedEpochSec, 103u);
        auto multiPayload = store.FindPayload(multiId);
        EXPECT_TRUE(multiPayload.has_value());
        EXPECT_EQ(multiPayload->utf8Text, multiline); // 原始载荷保留换行

        std::string longAscii(130u, 'A');
        uint32_t asciiId = store.RecordText(longAscii, "peer-a", "MacBook", 104u);
        EXPECT_EQ(store.Summaries()[0].textPreview.size(), 96u);
        EXPECT_EQ(store.FindPayload(asciiId)->utf8Text.size(), 130u);

        std::string zhChar = "\xE4\xBD\xA0"; // "你" (3 bytes)
        std::string longZh = "a"; // 1 byte + 32 * 3 bytes = 97 bytes
        for (int i = 0; i < 40; ++i) longZh += zhChar;
        uint32_t zhId = store.RecordText(longZh, "peer-a", "MacBook", 105u);
        auto zhPreview = store.Summaries()[0].textPreview;
        EXPECT_TRUE(isValidUtf8(zhPreview));
        EXPECT_EQ(zhPreview.size(), 94u); // 1 + 31 * 3 = 94，绝不腰斩第 32 个汉字
        EXPECT_EQ(store.FindPayload(zhId)->utf8Text, longZh);

        std::string emoji = "\xF0\x9F\x98\x80"; // 4-byte UTF-8
        std::string longEmoji(94u, 'x');
        longEmoji += emoji; // 98 bytes -> 必须停在 94 bytes
        store.RecordText(longEmoji, "peer-a", "MacBook", 106u);
        auto emojiPreview = store.Summaries()[0].textPreview;
        EXPECT_TRUE(isValidUtf8(emojiPreview));
        EXPECT_EQ(emojiPreview.size(), 94u);

        // 含非法游离字节的输入也不会输出损坏 UTF-8
        std::string malformed = std::string("ok") + char(0xE4) + char(0xB8) + "end";
        store.RecordText(malformed, "peer-a", "MacBook", 107u);
        auto malformedPreview = store.Summaries()[0].textPreview;
        EXPECT_TRUE(isValidUtf8(malformedPreview));
        EXPECT_EQ(malformedPreview, "okend");

        // 图片 PNG 写入：摘要 preview 固定为 "图片"，FindPayload 可完整往返
        std::vector<uint8_t> png = { 0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x42u };
        uint32_t imgId = store.RecordImagePng(png, "peer-a", "MacBook", 108u);
        EXPECT_TRUE(imgId != 0u);
        auto imgSummary = store.Summaries()[0];
        EXPECT_TRUE(imgSummary.isImage);
        EXPECT_EQ(imgSummary.textPreview, "\xE5\x9B\xBE\xE7\x89\x87");
        auto imgPayload = store.FindPayload(imgId);
        EXPECT_TRUE(imgPayload.has_value());
        EXPECT_TRUE(imgPayload->isImage);
        EXPECT_EQ(imgPayload->pngBytes, png);
        EXPECT_TRUE(!store.FindPayload(0u).has_value());

        // 10 条 FIFO 上限（最新在前，最老条目被淘汰）
        store.Clear();
        EXPECT_TRUE(store.Summaries().empty());
        std::vector<uint32_t> ids;
        for (uint32_t i = 0; i < 12u; ++i)
        {
            uint32_t id = store.RecordText("item-" + std::to_string(i), "peer-a", "MacBook", 200u + i);
            EXPECT_TRUE(id != 0u);
            if (!ids.empty()) EXPECT_TRUE(id > ids.back());
            ids.push_back(id);
        }
        auto capped = store.Summaries();
        EXPECT_EQ(capped.size(), ClipboardAndFileSync::kMaxClipboardHistoryEntries);
        EXPECT_EQ(capped.front().textPreview, "item-11");
        EXPECT_EQ(capped.back().textPreview, "item-2");
        EXPECT_TRUE(!store.FindPayload(ids[0]).has_value());
        EXPECT_TRUE(!store.FindPayload(ids[1]).has_value());
        EXPECT_TRUE(store.FindPayload(ids[2]).has_value());

        // 同 owner 且 syncEnabled=true 时保留历史；owner 变更或 syncEnabled=false 时立即清空
        store.SyncOwner("peer-a", true);
        EXPECT_EQ(store.Summaries().size(), 10u);

        store.SyncOwner("peer-b", true);
        EXPECT_TRUE(store.Summaries().empty());

        uint32_t bId = store.RecordText("from-b", "peer-b", "MacMini", 300u);
        EXPECT_TRUE(bId != 0u);
        EXPECT_EQ(store.Summaries().size(), 1u);

        // 直接以不同 peerHostId 写入新条目时自动清掉旧 owner 历史
        uint32_t cId = store.RecordText("from-c", "peer-c", "MacStudio", 301u);
        EXPECT_TRUE(cId > bId);
        EXPECT_EQ(store.Summaries().size(), 1u);
        EXPECT_EQ(store.Summaries()[0].id, cId);
        EXPECT_TRUE(!store.FindPayload(bId).has_value());

        // syncEnabled=false 立即清空
        store.SyncOwner("peer-c", false);
        EXPECT_TRUE(store.Summaries().empty());
        EXPECT_TRUE(!store.FindPayload(cId).has_value());

        // Portable Manager stub 也可安全查询/同步/清空历史
        ClipboardAndFileSync::Manager mgr;
        EXPECT_TRUE(mgr.GetClipboardHistorySummaries().empty());
        EXPECT_TRUE(!mgr.CopyClipboardHistoryEntry(1u));
        mgr.SyncClipboardHistoryOwner("peer-a", true);
        mgr.ClearClipboardHistory();
    }
} // namespace

int main()
{
    std::cout << "Clipboard & Unlimited File Sync (Windows Portable Suite):\n";
    RunTest("0x20..0x2A Wire Enums & JSON/Binary Codec Round-Trip", TestWireEnumsAndCodecs);
    RunTest("Clipboard clock restart, topology round-trip and reconnect", TestClockRestartAndReconnect);
    RunTest("Strict clipboard clock JSON for text, blob start/end, files and hello", TestClipboardClockWireValidation);
    RunTest("Invalid clocks preserve local state and leave increment headroom", TestClipboardClockStateValidation);
    RunTest("Clock handshake rejects late replies and preserves legacy and concurrent copies", TestClipboardClockHandshake);
    RunTest("Disabled text, files and image only advance the next copy floor", TestClipboardDisabledObservation);
    RunTest("Last-Copy-Wins Clock Arbitration, Self-Write Guard & Index Invalidation", TestLastCopyWinsAndInvalidation);
    RunTest("Clipboard Blob Multi-Chunk Reassembly & SHA-256 Verification", TestClipboardBlobReassembly);
    RunTest("Path Traversal Rejection, Windows Sanitizer & .DS_Store Filter", TestPathSanitizationAndTraversal);
    RunTest("End-to-End FS Streaming, Symlink Guard, Rollback, Space Precheck & Name(1)", TestEndToEndFilesystemStreaming);
    RunTest("EWMA Speed/ETA Smoothing & Persistent Transfer Capsule State Machine", TestEwmaAndCapsuleStateMachine);
    RunTest("0x2B/0x2C Cross-Device Drag Payloads & 10-Category DragFileIconKind Coverage", TestDragSessionPayloadsAndIconKinds);
    RunTest("Stale cancel/drop keeps the current drag intact and matching termination is single-use", TestInboundDragTermination);
    RunTest("Isolated DragFileTokenSlot (30s TTL) & Zero Clipboard Pollution", TestIsolatedDragFileTokenSlotAndZeroClipboardPollution);
    RunTest("Fallback-Default 6.0s Amber Capsule Notice & Path Summary", TestFallbackDefaultCapsuleNoticeAndPathSummary);
    RunTest("0x2A Pause/Resume Codec Round-Trip & TransferPhase::Paused(5) Helpers", TestPauseResumeControlCodecAndPhaseEnum);
    RunTest("BulkFrameScheduler P0/P1/P2 + DRR + 64KB/256KB + 2-Frame Quota + PurgeStream", TestBulkFrameSchedulerPriorityDrrAndPurge);
    RunTest("Rust transfer ACK, pause deadline, terminal and size guards", TestRustTransferTerminals);
    RunTest("MultiTransferTracker Concurrency(4/8), Paused Quota Exemption & Tombstone Guard", TestMultiTransferTrackerTombstoneAndConcurrency);
    RunTest("Paused In-Flight Chunk Absorption, Zero-Loss Resume SHA-256 & W3 Cancel", TestPauseInFlightAbsorptionZeroLossResumeAndCancelNoStreamEnd);
    RunTest("16-Slot FileTokenTable (10min TTL) & W1/W2 Watchdog Timeouts (Paused Exempt)", TestFileTokenTableAndWatchdogTimeouts);
    RunTest("TrayProtocol TransferSlotItem POD Contract & Pause/Resume Command Range", TestTrayProtocolMultiTransferPodAndCommandRange);
    RunTest("TransferCapsuleHud Multi-Row Stack Layout, Paused(5) & Non-Overlapping Hit Rects", TestTransferCapsuleStackLayoutAndHitGeometry);
    RunTest("BulkFrameScheduler RemoveStream Drains Tail Frames Before Erase & Cancel Purge", TestBulkSchedulerRemoveStreamDrainsBeforeErase);
    RunTest("BulkFrameScheduler FlushAndFailWaiters Blocks Active File Streams Until Unblock/Reset", TestBulkSchedulerFlushBlocksActiveFileStreams);
    RunTest("MultiTransferTracker Resume Before Manifest Resets createdAtMs (No False 8s Timeout)", TestMultiTransferTrackerResumeBeforeManifestResetsCreatedAt);
    RunTest("FileTransferReceiver Subdir/Case-Folded/Top-Level Collision Safety (No Overwrite)", TestReceiverSubdirAndTopLevelCollisionSafety);
    RunTest("Desensitized [XFER] Extension Stats, Rate Format & Zero-Filename-Leak Logs", TestXferLogPrivacyAndExtensionStats);
    RunTest("M8: Atomic No-Overwrite Rename Collision Bounded Retry (16x) & Native Guard", TestAtomicRenameNoOverwriteCollisionRetryAndBounds);
    RunTest("Large clipboard preview: no retained payload, UTF-8 summary and stale work", TestLargeClipboardPreview);
    RunTest("Received media preview: unique copy, session, same name and stale completion", TestReceivedFilePreviewBinding);
    RunTest("Shared history: origin, display-only files, previews and stale work", TestSharedClipboardHistory);
    RunTest("Wave 2: ClipboardHistoryStore 10-Entry Ring, 2 MiB Cap, UTF-8 Truncation & Owner Clear", TestClipboardHistoryStore);

    std::cout << "\n结果: " << g_passed << "/" << (g_passed + g_failed) << " 通过\n";
    return g_failed == 0 ? 0 : 1;
}
