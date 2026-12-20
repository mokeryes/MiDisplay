#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "midisplay_core.h"
#include "../RustClipboardFileBridge.h"

static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent size mismatch");
static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent size mismatch");
static_assert(sizeof(MdRenderResult) == 12, "MdRenderResult size mismatch");
static_assert(sizeof(MdActiveAgentSessionSummary) == 152, "MdActiveAgentSessionSummary size mismatch");
static_assert(sizeof(MdCoreSnapshotHeader) == 32, "MdCoreSnapshotHeader size mismatch");
static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod size mismatch");
static_assert(MD_CORE_ABI_VERSION == 0x00010000u, "MD_CORE_ABI_VERSION mismatch");
static_assert(MD_ABI_VERSION == MD_CORE_ABI_VERSION, "MD_ABI_VERSION alias mismatch");

namespace
{
    using ClipboardAndFileSync::MdByteSliceGuard;
    using ClipboardAndFileSync::NegotiatedTransferProtocol;
    using ClipboardAndFileSync::ParseTransferEngineBackendValue;
    using ClipboardAndFileSync::ResolveTransferEngineBackendFromEnv;
    using ClipboardAndFileSync::RustClipboardFileBridge;
    using ClipboardAndFileSync::TransferEngineBackend;
    using ClipboardAndFileSync::kCapClipboardTextImage;
    using ClipboardAndFileSync::kCapCrossScreenDrag;
    using ClipboardAndFileSync::kCapFilePullStream;

    int g_passed = 0;

    void Require(bool condition, char const* message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    void RunTest(char const* name, void (*fn)())
    {
        fn();
        ++g_passed;
        std::cout << "  [PASS] " << name << "\n";
    }

    std::string ExtractJsonStringField(std::string const& json, std::string_view key)
    {
        std::string const needle = "\"" + std::string(key) + "\":\"";
        size_t pos = json.find(needle);
        if (pos == std::string::npos)
        {
            return {};
        }
        pos += needle.size();
        std::string out;
        while (pos < json.size())
        {
            char ch = json[pos++];
            if (ch == '\\' && pos < json.size())
            {
                char esc = json[pos++];
                if (esc == '"' || esc == '\\' || esc == '/') out.push_back(esc);
                else if (esc == 'n') out.push_back('\n');
                else if (esc == 'r') out.push_back('\r');
                else if (esc == 't') out.push_back('\t');
                else out.push_back(esc);
                continue;
            }
            if (ch == '"') break;
            out.push_back(ch);
        }
        return out;
    }

    void SetEnvVar(char const* name, char const* value)
    {
#ifdef _WIN32
        _putenv_s(name, value ? value : "");
#else
        if (value != nullptr)
        {
            setenv(name, value, 1);
        }
        else
        {
            unsetenv(name);
        }
#endif
    }

    struct ScopedTempDir
    {
        std::filesystem::path path;

        explicit ScopedTempDir(std::string const& tag)
        {
            auto const nowUs = RustClipboardFileBridge::CurrentMonotonicUs();
            path = std::filesystem::temp_directory_path()
                / ("midisplay_win_bridge_test_" + tag + "_" + std::to_string(nowUs));
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            std::filesystem::create_directories(path, ec);
        }

        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    void WriteTextFile(std::filesystem::path const& path, std::string_view content)
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::string ReadTextFile(std::filesystem::path const& path)
    {
        std::ifstream f(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    void TestGrayscaleToggleAndEnvParsing()
    {
        Require(ParseTransferEngineBackendValue("") == TransferEngineBackend::RustCoreV3,
            "Empty value must default to RustCoreV3");
        Require(ParseTransferEngineBackendValue("unknown") == TransferEngineBackend::RustCoreV3,
            "Unknown value must fall back to RustCoreV3");
        Require(ParseTransferEngineBackendValue("legacy") == TransferEngineBackend::Legacy,
            "legacy must select Legacy");
        Require(ParseTransferEngineBackendValue("  LEGACY \n") == TransferEngineBackend::Legacy,
            "Case-insensitive trimmed LEGACY must select Legacy");
        Require(ParseTransferEngineBackendValue("v2") == TransferEngineBackend::Legacy,
            "v2 must select Legacy");
        Require(ParseTransferEngineBackendValue("0") == TransferEngineBackend::Legacy,
            "0 must select Legacy");
        Require(ParseTransferEngineBackendValue("rust_core_v3") == TransferEngineBackend::RustCoreV3,
            "rust_core_v3 must select RustCoreV3");
        Require(ParseTransferEngineBackendValue("v3") == TransferEngineBackend::RustCoreV3,
            "v3 must select RustCoreV3");
        Require(ParseTransferEngineBackendValue("1") == TransferEngineBackend::RustCoreV3,
            "1 must select RustCoreV3");

        SetEnvVar("MIDISPLAY_TRANSFER_ENGINE", nullptr);
        Require(ResolveTransferEngineBackendFromEnv() == TransferEngineBackend::RustCoreV3,
            "Unset env must default to RustCoreV3");
        SetEnvVar("MIDISPLAY_TRANSFER_ENGINE", "legacy");
        Require(ResolveTransferEngineBackendFromEnv() == TransferEngineBackend::Legacy,
            "MIDISPLAY_TRANSFER_ENGINE=legacy must select Legacy");
        SetEnvVar("MIDISPLAY_TRANSFER_ENGINE", nullptr);
    }

    void TestProtocolNegotiationAndNullSafety()
    {
        RustClipboardFileBridge uninit;
        Require(!uninit.IsInitialized(), "Default bridge must not be initialized");
        Require(uninit.NegotiateProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::Unknown,
            "Uninitialized NegotiateProtocol must return Unknown");
        Require(!uninit.IsTransferEngineV3Enabled(), "Uninitialized V3 flag must be false");
        Require(!uninit.SetTransferEngineV3Enabled(true), "Uninitialized SetTransferEngineV3Enabled must fail");
        Require(!uninit.SetClipboardSyncEnabled(true), "Uninitialized SetClipboardSyncEnabled must fail");
        Require(!uninit.ClearRemoteFileIndex(), "Uninitialized ClearRemoteFileIndex must fail");
        Require(!uninit.DequeueDrrBulk().has_value(), "Uninitialized DequeueDrrBulk must return nullopt");
        Require(!uninit.ReadSnapshotPod().has_value(), "Uninitialized ReadSnapshotPod must return nullopt");

        MdByteSliceGuard emptySlice;
        Require(emptySlice.Empty() && !emptySlice.HasValue(), "Default MdByteSliceGuard must be empty");
        MdByteSliceGuard movedSlice(std::move(emptySlice));
        Require(movedSlice.Empty(), "Moved empty guard must stay empty");

        RustClipboardFileBridge bridge;
        Require(bridge.Initialize("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "Win-Bridge", "windows", true),
            "Initialize(v3=true) failed");
        Require(bridge.IsInitialized(), "Bridge must report initialized");
        Require(bridge.IsTransferEngineV3Enabled(), "V3 must be enabled initially");
        Require(bridge.NegotiateProtocol(kCapClipboardTextImage | kCapFilePullStream | kCapCrossScreenDrag)
                == NegotiatedTransferProtocol::V3RustBlake3Lz4,
            "Peer with kCapFilePullStream must negotiate V3RustBlake3Lz4");
        Require(bridge.NegotiateProtocol(kCapClipboardTextImage)
                == NegotiatedTransferProtocol::V2Legacy,
            "Peer without kCapFilePullStream must downgrade to V2Legacy");

        Require(bridge.SetTransferEngineV3Enabled(false), "Disable V3 failed");
        Require(!bridge.IsTransferEngineV3Enabled(), "V3 must report disabled");
        Require(bridge.NegotiateProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::V2Legacy,
            "Local V3 disabled must downgrade to V2Legacy");

        Require(bridge.SetTransferEngineV3Enabled(true), "Re-enable V3 failed");
        Require(bridge.NegotiateProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::V3RustBlake3Lz4,
            "Re-enabled V3 must negotiate V3RustBlake3Lz4");

        // Verify move semantics transfer ownership cleanly.
        RustClipboardFileBridge movedBridge(std::move(bridge));
        Require(!bridge.IsInitialized() && movedBridge.IsInitialized(), "Bridge move semantics failed");

        // Initialize with v3Enabled=false directly.
        RustClipboardFileBridge legacyInit;
        Require(legacyInit.Initialize("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", "Win-Legacy", "windows", false),
            "Initialize(v3=false) failed");
        Require(!legacyInit.IsTransferEngineV3Enabled(), "v3Enabled=false must leave V3 disabled");
        Require(legacyInit.NegotiateProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::V2Legacy,
            "v3Enabled=false must negotiate V2Legacy");
    }

    void TestClipboardFourLayerAntiLoopAndFileIndexInvariant()
    {
        RustClipboardFileBridge bridge;
        Require(bridge.Initialize("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "Win-Clip", "windows", true),
            "Initialize failed");
        int64_t t = 1000000LL;

        // Layer 1: Windows privacy filter (ExcludeClipboardContentFromMonitorProcessing)
        auto priv1 = bridge.ObserveLocalText(
            "s3cr3t-password",
            { "CF_UNICODETEXT", "ExcludeClipboardContentFromMonitorProcessing" },
            std::nullopt,
            1u,
            t);
        Require(priv1.has_value(), "ObserveLocalText(ExcludeClipboardContentFromMonitorProcessing) failed");
        Require(ExtractJsonStringField(*priv1, "decision") == "ignore_privacy",
            "ExcludeClipboardContentFromMonitorProcessing must return ignore_privacy");

        // Layer 1: Windows CanIncludeInClipboardHistory = false
        auto priv2 = bridge.ObserveLocalText(
            "another-secret",
            { "CF_UNICODETEXT" },
            false,
            2u,
            t + 100);
        Require(priv2.has_value(), "ObserveLocalText(history_allowed=false) failed");
        Require(ExtractJsonStringField(*priv2, "decision") == "ignore_privacy",
            "history_allowed=false must return ignore_privacy");

        // Layer 2 & 3: Remote text ingest arms self-write echo guard; immediate echo is ignored once.
        std::string const remoteText = "line1\n\"quoted\"\\path\t\x07ok";
        auto ingest = bridge.IngestRemoteText(
            "a91c07d4-22be-4f6a-8d35-70e1b4c9f263",
            10u,
            remoteText,
            42u,
            t + 200);
        Require(ingest.has_value(), "IngestRemoteText failed");
        Require(ExtractJsonStringField(*ingest, "action") == "apply_text",
            "Expected apply_text for fresh remote text");
        Require(ingest->find("\"triggers_file_receive\":false") != std::string::npos,
            "Remote text ingest must never trigger file receive");

        auto echo = bridge.ObserveLocalText(remoteText, { "CF_UNICODETEXT" }, true, 42u, t + 300);
        Require(echo.has_value(), "ObserveLocalText echo check failed");
        Require(ExtractJsonStringField(*echo, "decision") == "ignore_echo",
            "Immediate echo of remote text must return ignore_echo");

        // Layer 3: Stale LWW logical clock rejected.
        auto stale = bridge.IngestRemoteText(
            "a91c07d4-22be-4f6a-8d35-70e1b4c9f263",
            5u,
            "stale-payload",
            43u,
            t + 400);
        Require(stale.has_value(), "IngestRemoteText stale check failed");
        Require(ExtractJsonStringField(*stale, "action") == "ignored_stale",
            "Stale logical clock must return ignored_stale");
        Require(stale->find("\"triggers_file_receive\":false") != std::string::npos,
            "Stale ingest must never trigger file receive");

        // Layer 4: File index arm -> remote_file_armed == 1, ClearRemoteFileIndex() -> 0, triggers_file_receive == false.
        std::string const fileIndexReq =
            R"({"kind":"file_index","origin_host_id":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","logical_clock":12,"token_hex":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef","item_count":2,"total_known_bytes":4096,"items":[{"name":"a.pdf","size_bytes":2048,"is_dir":false},{"name":"folder","size_bytes":null,"is_dir":true}],"issued_mono_us":1000500,"expires_mono_us":601000500})";
        auto armed = bridge.IngestRemoteClipboardJson(fileIndexReq, t + 500);
        Require(armed.has_value(), "IngestRemoteClipboardJson(file_index) failed");
        Require(ExtractJsonStringField(*armed, "action") == "armed_remote_file_index",
            "Expected armed_remote_file_index");
        Require(armed->find("\"triggers_file_receive\":false") != std::string::npos,
            "Arming remote file index must never trigger file receive");

        auto podArmed = bridge.ReadSnapshotPod();
        Require(podArmed.has_value() && podArmed->remote_file_armed == 1u,
            "Snapshot POD remote_file_armed must be 1 after arming");
        Require(podArmed->remote_file_item_count == 2u,
            "Snapshot POD remote_file_item_count must be 2");

        Require(bridge.ClearRemoteFileIndex(), "ClearRemoteFileIndex failed");
        auto podCleared = bridge.ReadSnapshotPod();
        Require(podCleared.has_value() && podCleared->remote_file_armed == 0u,
            "Snapshot POD remote_file_armed must be 0 after ClearRemoteFileIndex");

        // Local file copy issues 64-hex pull token validatable in constant time.
        std::string const localFilesReq =
            R"({"formats":["CF_HDROP"],"change_count":50,"payload":{"kind":"files","items":[{"name":"doc.txt","size_bytes":128,"is_dir":false}],"source_paths":["C:\\Temp\\doc.txt"]}})";
        auto fileDecision = bridge.ObserveLocalClipboardJson(localFilesReq, t + 600);
        Require(fileDecision.has_value(), "ObserveLocalClipboardJson(files) failed");
        Require(ExtractJsonStringField(*fileDecision, "decision") == "send_file_index",
            "Expected send_file_index decision");
        std::string const tokenHex = ExtractJsonStringField(*fileDecision, "token_hex");
        Require(tokenHex.size() == 64u, "Expected 64-hex file pull token");
        auto validToken = bridge.ValidateFileToken(tokenHex, t + 700);
        Require(validToken.has_value() && validToken->find("doc.txt") != std::string::npos,
            "ValidateFileToken must return authorized metadata");
        Require(!bridge.ValidateFileToken("deadbeef", t + 700).has_value(),
            "Invalid file token must return nullopt");

        // Disable clipboard sync via MdIntent 0x0400 clears armed index without pulling.
        Require(bridge.IngestRemoteClipboardJson(
            R"({"kind":"file_index","origin_host_id":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","logical_clock":20,"token_hex":"abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789","item_count":1,"total_known_bytes":128,"items":[{"name":"x.bin","size_bytes":128,"is_dir":false}],"issued_mono_us":1000800,"expires_mono_us":601000800})",
            t + 800).has_value(), "Re-arm remote file index failed");
        Require(bridge.ReadSnapshotPod()->remote_file_armed == 1u, "Expected remote_file_armed == 1");
        Require(bridge.SetClipboardSyncEnabled(false), "SetClipboardSyncEnabled(false) failed");
        auto podDisabled = bridge.ReadSnapshotPod();
        Require(podDisabled.has_value() && podDisabled->clipboard_sync_enabled == 0u,
            "Expected clipboard_sync_enabled == 0");
        Require(podDisabled->remote_file_armed == 0u,
            "Disabling clipboard sync must clear remote_file_armed");
        Require(bridge.SetClipboardSyncEnabled(true), "SetClipboardSyncEnabled(true) failed");
        Require(bridge.ReadSnapshotPod()->clipboard_sync_enabled == 1u,
            "Expected clipboard_sync_enabled == 1");
    }

    void TestFourQuadrantDragOneShotToken()
    {
        RustClipboardFileBridge bridge;
        Require(bridge.Initialize("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "Win-Drag", "windows", true),
            "Initialize failed");
        int64_t const t = 5000000LL;

        // Arm a remote file index first to prove drag authorization never pollutes clipboard state.
        auto arm = bridge.IngestRemoteClipboardJson(
            R"({"kind":"file_index","origin_host_id":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","logical_clock":3,"token_hex":"1111111111111111111111111111111111111111111111111111111111111111","item_count":1,"total_known_bytes":99,"items":[{"name":"clip.txt","size_bytes":99,"is_dir":false}],"issued_mono_us":5000000,"expires_mono_us":605000000})",
            t);
        Require(arm.has_value(), "Arm clipboard file index failed");
        Require(bridge.ReadSnapshotPod()->remote_file_armed == 1u, "Clipboard index must be armed");

        // Win -> Mac drag authorization.
        std::string const dragReq =
            R"({"session_id":77,"target_host_id":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","target_os":"macos","items":[{"name":"slide.key","size_bytes":4096,"is_dir":false}],"source_paths":["C:\\Docs\\slide.key"]})";
        auto auth = bridge.AuthorizeOutboundDragJson(dragReq, t + 100);
        Require(auth.has_value(), "AuthorizeOutboundDragJson failed");
        Require(ExtractJsonStringField(*auth, "direction") == "WinToMac",
            "Expected WinToMac drag direction");
        std::string const dragToken = ExtractJsonStringField(*auth, "drag_token_hex");
        Require(dragToken.size() == 64u, "Expected 64-hex drag token");

        // Zero clipboard pollution check.
        auto podAfterDrag = bridge.ReadSnapshotPod();
        Require(podAfterDrag.has_value() && podAfterDrag->remote_file_armed == 1u
                && podAfterDrag->remote_file_item_count == 1u,
            "Drag authorization must not pollute clipboard remote_file_armed state");

        // One-shot consume succeeds once, replay fails.
        auto consumed = bridge.ValidateAndConsumeDragToken(dragToken, t + 200);
        Require(consumed.has_value() && consumed->find("slide.key") != std::string::npos,
            "First ValidateAndConsumeDragToken must succeed");
        Require(!bridge.ValidateAndConsumeDragToken(dragToken, t + 201).has_value(),
            "Replay of consumed drag token must fail");

        // Verify Mac -> Win direction override and explicit RevokeDrag.
        std::string const revReq =
            R"({"session_id":88,"target_host_id":"3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58","source_os":"macos","target_os":"windows","items":[{"name":"shot.png","size_bytes":2048,"is_dir":false}],"source_paths":["/tmp/shot.png"]})";
        auto auth2 = bridge.AuthorizeOutboundDragJson(revReq, t + 300);
        Require(auth2.has_value() && ExtractJsonStringField(*auth2, "direction") == "MacToWin",
            "Expected MacToWin drag direction");
        std::string const dragToken2 = ExtractJsonStringField(*auth2, "drag_token_hex");
        Require(bridge.RevokeDrag("88"), "RevokeDrag(88) failed");
        Require(!bridge.ValidateAndConsumeDragToken(dragToken2, t + 301).has_value(),
            "Revoked drag token must fail validation");
    }

    void TestDrrPreemptionCancelAndTransferSummaries()
    {
        RustClipboardFileBridge bridge;
        Require(bridge.Initialize("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "Win-Drr", "windows", true),
            "Initialize failed");

        Require(bridge.UpsertTransferSummary(1001u, 3u, 512u, 4096u), "Upsert transfer 1001 failed");
        Require(bridge.UpsertTransferSummary(1002u, 1u, 0u, 2048u), "Upsert transfer 1002 failed");
        Require(bridge.ReadSnapshotPod()->header.active_transfer_count == 2u,
            "Expected active_transfer_count == 2");

        // Enqueue P2 (flow 1001), P1 (flow 1002), P0 (flow 9001).
        std::vector<uint8_t> const p2(64u, 0xAAu);
        std::vector<uint8_t> const p1(32u, 0xBBu);
        std::vector<uint8_t> const p0(16u, 0xCCu);
        Require(bridge.EnqueueDrrBulk(2u, 1001u, p2), "Enqueue P2 failed");
        Require(bridge.EnqueueDrrBulk(1u, 1002u, p1), "Enqueue P1 failed");
        Require(bridge.EnqueueDrrBulk(0u, 9001u, p0), "Enqueue P0 failed");
        Require(!bridge.EnqueueDrrBulk(9u, 1u, p0), "Invalid priority 9 must fail");

        // P0 must preempt P1 and P2.
        auto first = bridge.DequeueDrrBulk();
        Require(first.has_value() && first->priority == 0u && first->flowId == 9001u && first->data == p0,
            "Expected P0 flow 9001 to dequeue first");

        // Cancel transfer 1001 via MdIntent 0x0401 -> removes summary AND cancels DRR flow 1001.
        Require(bridge.CancelTransfer(1001u), "CancelTransfer(1001) failed");
        Require(bridge.ReadSnapshotPod()->header.active_transfer_count == 1u,
            "Expected active_transfer_count == 1 after CancelTransfer(1001)");

        auto second = bridge.DequeueDrrBulk();
        Require(second.has_value() && second->priority == 1u && second->flowId == 1002u && second->data == p1,
            "Expected P1 flow 1002 next (flow 1001 cancelled)");

        Require(!bridge.DequeueDrrBulk().has_value(), "DRR queue must now be empty");

        // Explicit CancelDrrFlow + empty payload enqueue/dequeue check.
        Require(bridge.EnqueueDrrBulk(2u, 5555u, p2), "Enqueue flow 5555 failed");
        Require(bridge.CancelDrrFlow(5555u), "CancelDrrFlow(5555) failed");
        Require(!bridge.DequeueDrrBulk().has_value(), "Flow 5555 must be removed after CancelDrrFlow");

        Require(bridge.EnqueueDrrBulk(0u, 7777u, nullptr, 0u), "Zero-len enqueue failed");
        auto emptyFrame = bridge.DequeueDrrBulk();
        Require(emptyFrame.has_value() && emptyFrame->flowId == 7777u && emptyFrame->data.empty(),
            "Zero-len DRR frame must round-trip cleanly");

        Require(bridge.RemoveTransferSummary(1002u), "RemoveTransferSummary(1002) failed");
        Require(bridge.ReadSnapshotPod()->header.active_transfer_count == 0u,
            "Expected active_transfer_count == 0 after removal");
    }

    void TestPathSanitizerAndAtomicFourFileCollision()
    {
        auto ok1 = RustClipboardFileBridge::SanitizeRelativePath("folder/doc.txt");
        Require(ok1.has_value() && *ok1 == "folder/doc.txt", "Expected folder/doc.txt accepted");
        auto ok2 = RustClipboardFileBridge::SanitizeRelativePath("docs\\sub\\report.txt");
        Require(ok2.has_value() && *ok2 == "docs/sub/report.txt",
            "Expected backslash relative path normalized to forward slashes");

        std::string const embeddedNul("a\0b.txt", 7u);
        std::vector<std::string_view> const badPaths{
            "../evil",
            "a/../../etc/passwd",
            "C:\\Windows\\foo",
            "CON.txt",
            "NUL",
            "subdir/nul",
            embeddedNul,
            "/etc/passwd",
            "\\\\server\\share\\file.txt",
            "normal.txt:ads",
            "trailing.",
            "trailing ",
            "CONIN$",
            "COM0.log",
            "invoice\xE2\x80\xAE" "fdp.exe",
            "",
        };
        for (std::string_view bad : badPaths)
        {
            Require(!RustClipboardFileBridge::SanitizeRelativePath(bad).has_value(),
                "SanitizeRelativePath must reject forbidden path");
        }

        // UTF-8 CJK relative path passes through cleanly.
        auto utf8Ok = RustClipboardFileBridge::SanitizeRelativePath("\xE6\x96\x87\xE6\xA1\xA3/\xE6\xB5\x8B\xE8\xAF\x95.txt");
        Require(utf8Ok.has_value() && *utf8Ok == "\xE6\x96\x87\xE6\xA1\xA3/\xE6\xB5\x8B\xE8\xAF\x95.txt",
            "SanitizeRelativePath should preserve valid UTF-8 CJK relative path");

        // Atomic 4-file collision handling: a.txt, a (1).txt, a (2).txt, a (3).txt.
        ScopedTempDir tmp("collision");
        std::string const destDir = tmp.path.string();
        std::vector<std::string> committedNames;
        for (int i = 0; i < 4; ++i)
        {
            auto const staging = tmp.path / (".staging_" + std::to_string(i) + ".midisplay-part");
            std::string const body = "payload-" + std::to_string(i);
            WriteTextFile(staging, body);

            auto committed = RustClipboardFileBridge::CommitStagingNoOverwrite(
                staging.string(),
                destDir,
                "a.txt");
            Require(committed.has_value(), "CommitStagingNoOverwrite failed");
            std::filesystem::path const committedPath(*committed);
            Require(ReadTextFile(committedPath) == body, "Committed file content mismatch");
            Require(!std::filesystem::exists(staging), "Staging file must be moved away");
            committedNames.push_back(committedPath.filename().string());
        }

        Require(committedNames.size() == 4u, "Expected 4 committed files");
        Require(committedNames[0] == "a.txt", "First collision name must be a.txt");
        Require(committedNames[1] == "a (1).txt", "Second collision name must be a (1).txt");
        Require(committedNames[2] == "a (2).txt", "Third collision name must be a (2).txt");
        Require(committedNames[3] == "a (3).txt", "Fourth collision name must be a (3).txt");
    }
} // namespace

int main()
{
    try
    {
        std::cout << "Running RustClipboardFileBridgeTests...\n";
        RunTest("GrayscaleToggleAndEnvParsing", &TestGrayscaleToggleAndEnvParsing);
        RunTest("ProtocolNegotiationAndNullSafety", &TestProtocolNegotiationAndNullSafety);
        RunTest("ClipboardFourLayerAntiLoopAndFileIndexInvariant", &TestClipboardFourLayerAntiLoopAndFileIndexInvariant);
        RunTest("FourQuadrantDragOneShotToken", &TestFourQuadrantDragOneShotToken);
        RunTest("DrrPreemptionCancelAndTransferSummaries", &TestDrrPreemptionCancelAndTransferSummaries);
        RunTest("PathSanitizerAndAtomicFourFileCollision", &TestPathSanitizerAndAtomicFourFileCollision);
        std::cout << "All " << g_passed << " RustClipboardFileBridgeTests passed.\n";
        return 0;
    }
    catch (std::exception const& ex)
    {
        std::cerr << "TEST FAILED: " << ex.what() << "\n";
        return 1;
    }
}
