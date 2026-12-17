#include "ClipboardAndFileSync.h"
#include "ClipboardSyncProtocol.h"
#include "TransferCapsuleHud.h"
#include "PeerProtocol.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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

        // 自写守卫校验（序列号与内容哈希双重抑制）
        sm.RecordSelfWrite(42u, "abc123");
        EXPECT_TRUE(sm.IsSelfWrite(42u, "other"));
        EXPECT_TRUE(sm.IsSelfWrite(43u, "abc123"));
        EXPECT_TRUE(!sm.IsSelfWrite(43u, "different"));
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
} // namespace

int main()
{
    std::cout << "Clipboard & Unlimited File Sync (Windows Portable Suite):\n";
    RunTest("0x20..0x2A Wire Enums & JSON/Binary Codec Round-Trip", TestWireEnumsAndCodecs);
    RunTest("Last-Copy-Wins Clock Arbitration, Self-Write Guard & Index Invalidation", TestLastCopyWinsAndInvalidation);
    RunTest("Clipboard Blob Multi-Chunk Reassembly & SHA-256 Verification", TestClipboardBlobReassembly);
    RunTest("Path Traversal Rejection, Windows Sanitizer & .DS_Store Filter", TestPathSanitizationAndTraversal);
    RunTest("End-to-End FS Streaming, Symlink Guard, Rollback, Space Precheck & Name(1)", TestEndToEndFilesystemStreaming);
    RunTest("EWMA Speed/ETA Smoothing & Persistent Transfer Capsule State Machine", TestEwmaAndCapsuleStateMachine);
    RunTest("0x2B/0x2C Cross-Device Drag Payloads & 10-Category DragFileIconKind Coverage", TestDragSessionPayloadsAndIconKinds);
    RunTest("Isolated DragFileTokenSlot (30s TTL) & Zero Clipboard Pollution", TestIsolatedDragFileTokenSlotAndZeroClipboardPollution);
    RunTest("Fallback-Default 6.0s Amber Capsule Notice & Path Summary", TestFallbackDefaultCapsuleNoticeAndPathSummary);

    std::cout << "\n结果: " << g_passed << "/" << (g_passed + g_failed) << " 通过\n";
    return g_failed == 0 ? 0 : 1;
}
