#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "midisplay_core.h"
#include "../LocalSeamWarp.h"
#include "../RustSynergyBridge.h"

static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent size mismatch");
static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent size mismatch");
static_assert(sizeof(MdRenderResult) == 12, "MdRenderResult size mismatch");
static_assert(sizeof(MdActiveAgentSessionSummary) == 152, "MdActiveAgentSessionSummary size mismatch");
static_assert(sizeof(MdCoreSnapshotHeader) == 32, "MdCoreSnapshotHeader size mismatch");
static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod size mismatch");
static_assert(MD_CORE_ABI_VERSION == 0x00010000u, "MD_CORE_ABI_VERSION mismatch");
static_assert(MD_ABI_VERSION == MD_CORE_ABI_VERSION, "MD_ABI_VERSION alias mismatch");
static_assert(MiDisplay::Synergy::kSelfInjectedMagic == 0x4D494453u, "MIDS magic mismatch");

namespace
{
    using namespace MiDisplay::Synergy;

    constexpr char const* kLocalUuid = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
    constexpr char const* kPeerUuid = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";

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

    std::optional<double> ExtractJsonNumberField(std::string const& json, std::string_view key)
    {
        std::string const needle = "\"" + std::string(key) + "\":";
        size_t pos = json.find(needle);
        if (pos == std::string::npos)
        {
            return std::nullopt;
        }
        pos += needle.size();
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
        char const* start = json.c_str() + pos;
        char* end = nullptr;
        double const v = std::strtod(start, &end);
        if (end == start)
        {
            return std::nullopt;
        }
        return v;
    }

    void AppendBe16(std::vector<uint8_t>& buf, uint16_t v)
    {
        buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void AppendBe32(std::vector<uint8_t>& buf, uint32_t v)
    {
        buf.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void AppendBe64(std::vector<uint8_t>& buf, uint64_t v)
    {
        AppendBe32(buf, static_cast<uint32_t>((v >> 32u) & 0xFFFFFFFFu));
        AppendBe32(buf, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }

    std::vector<uint8_t> EncodeKvmKeyBatch(uint32_t sessionId, uint16_t hidUsage, bool isDown)
    {
        std::vector<uint8_t> buf;
        buf.reserve(20u);
        AppendBe32(buf, sessionId);
        AppendBe16(buf, 1u); // event count
        AppendBe16(buf, 0u); // flags
        buf.push_back(5u);   // KvmInputEventKind::Key
        buf.push_back(isDown ? 1u : 0u);
        AppendBe16(buf, hidUsage);
        AppendBe32(buf, 0u);
        AppendBe32(buf, 0u);
        return buf;
    }

    std::vector<uint8_t> EncodeMdk1MouseRel(
        uint32_t sessionId,
        uint32_t sourceShortId,
        uint32_t seq,
        int64_t unifiedTsUs,
        int32_t dx,
        int32_t dy,
        uint8_t buttonsMask)
    {
        std::vector<uint8_t> buf;
        buf.reserve(34u);
        buf.push_back('M');
        buf.push_back('D');
        buf.push_back('K');
        buf.push_back('1');
        AppendBe32(buf, sessionId);
        AppendBe32(buf, sourceShortId);
        AppendBe32(buf, seq);
        AppendBe64(buf, static_cast<uint64_t>(unifiedTsUs));
        AppendBe32(buf, static_cast<uint32_t>(dx));
        AppendBe32(buf, static_cast<uint32_t>(dy));
        buf.push_back(buttonsMask);
        buf.push_back(0u);
        return buf;
    }

    bool ApproxEqual(double a, double b, double tol = 1e-6) noexcept
    {
        return std::fabs(a - b) <= tol;
    }

    // -------------------------------------------------------------------------
    // 1. KvmEngineBackend Toggle, Env Parsing & UUID Canonicalization
    // -------------------------------------------------------------------------
    void TestKvmBackendToggleEnvAndCanonicalUuid()
    {
        Require(ParseKvmEngineBackendValue("legacy") == KvmEngineBackend::Legacy, "legacy -> Legacy");
        Require(ParseKvmEngineBackendValue("  V2 \t\n") == KvmEngineBackend::Legacy, "V2 -> Legacy");
        Require(ParseKvmEngineBackendValue("0") == KvmEngineBackend::Legacy, "0 -> Legacy");
        Require(ParseKvmEngineBackendValue("false") == KvmEngineBackend::Legacy, "false -> Legacy");
        Require(ParseKvmEngineBackendValue("off") == KvmEngineBackend::Legacy, "off -> Legacy");

        Require(ParseKvmEngineBackendValue("rust") == KvmEngineBackend::RustCoreV3, "rust -> RustCoreV3");
        Require(ParseKvmEngineBackendValue("RUST_CORE_V3") == KvmEngineBackend::RustCoreV3, "RUST_CORE_V3 -> RustCoreV3");
        Require(ParseKvmEngineBackendValue("v3") == KvmEngineBackend::RustCoreV3, "v3 -> RustCoreV3");
        Require(ParseKvmEngineBackendValue("1") == KvmEngineBackend::RustCoreV3, "1 -> RustCoreV3");
        Require(ParseKvmEngineBackendValue("true") == KvmEngineBackend::RustCoreV3, "true -> RustCoreV3");
        Require(ParseKvmEngineBackendValue("on") == KvmEngineBackend::RustCoreV3, "on -> RustCoreV3");

        Require(!ParseKvmEngineBackendValue("").has_value(), "empty -> nullopt");
        Require(!ParseKvmEngineBackendValue("bogus").has_value(), "invalid -> nullopt");

        Require(ResolveKvmEngineBackend() == KvmEngineBackend::RustCoreV3,
            "default backend must be RustCoreV3");
        Require(ResolveKvmEngineBackend(false) == KvmEngineBackend::Legacy,
            "persistedV3Enabled=false must resolve to Legacy");
        Require(ResolveKvmEngineBackend(true, "legacy") == KvmEngineBackend::Legacy,
            "env override legacy must win over persisted=true");
        Require(ResolveKvmEngineBackend(false, "rust_core_v3") == KvmEngineBackend::RustCoreV3,
            "env override rust_core_v3 must win over persisted=false");
        Require(ResolveKvmEngineBackend(false, "invalid") == KvmEngineBackend::Legacy,
            "invalid env override must fall back to persisted preference");

        SetEnvVar("MIDISPLAY_KVM_BACKEND", nullptr);
        Require(ResolveKvmEngineBackendFromEnv() == KvmEngineBackend::RustCoreV3,
            "unset MIDISPLAY_KVM_BACKEND must default to RustCoreV3");
        SetEnvVar("MIDISPLAY_KVM_BACKEND", "legacy");
        Require(ResolveKvmEngineBackendFromEnv(true) == KvmEngineBackend::Legacy,
            "MIDISPLAY_KVM_BACKEND=legacy must select Legacy");
        SetEnvVar("MIDISPLAY_KVM_BACKEND", "v3");
        Require(ResolveKvmEngineBackendFromEnv(false) == KvmEngineBackend::RustCoreV3,
            "MIDISPLAY_KVM_BACKEND=v3 must select RustCoreV3");
        SetEnvVar("MIDISPLAY_KVM_BACKEND", nullptr);

        // UUID canonicalization
        Require(CanonicalizeHostId(kLocalUuid) == kLocalUuid, "valid lowercase UUID unchanged");
        Require(CanonicalizeHostId("3F2B8C1E-5A7D-4E90-9B3C-6D1F0A2E4B58") == kLocalUuid,
            "uppercase UUID lowercased");
        std::string const legacyCanon1 = CanonicalizeHostId("A1B2C3D4");
        std::string const legacyCanon2 = CanonicalizeHostId("A1B2C3D4");
        Require(IsValidUuidFormat(legacyCanon1) && legacyCanon1 == legacyCanon2,
            "legacy 8-hex hostId must deterministically map to valid lowercase UUID");
        Require(IsValidUuidFormat(CanonicalizeHostId("")),
            "empty hostId must fall back to valid lowercase UUID");
        Require(HostOsKindFromTag("macos") == kHostOsMacOs, "macos mapping");
        Require(HostOsKindFromTag("Windows") == kHostOsWindows, "windows mapping");
        Require(HostOsKindFromTag("linux") == kHostOsLinux, "linux mapping");
        Require(HostOsKindFromTag("ohos") == kHostOsOhos, "ohos mapping");
    }

    // -------------------------------------------------------------------------
    // 2. Null Safety & Move Semantics (Heap CallbackContext Stability)
    // -------------------------------------------------------------------------
    void TestNullSafetyAndMoveSemantics()
    {
        RustSynergyBridge uninit;
        Require(!uninit.IsInitialized(), "default bridge must be uninitialized");
        Require(!uninit.SetEngineV3Enabled(true), "uninit SetEngineV3Enabled");
        Require(!uninit.SetPoolMode(kPoolModePooledOpen), "uninit SetPoolMode");
        Require(!uninit.RegisterPeer(kPeerUuid, kHostOsMacOs), "uninit RegisterPeer");
        Require(!uninit.UnregisterPeer(kPeerUuid), "uninit UnregisterPeer");
        Require(!uninit.UpdatePeerRtt(kPeerUuid, 1000u, true), "uninit UpdatePeerRtt");
        Require(!uninit.Tick(0, 0), "uninit Tick");
        MdCoreSnapshotPod pod{};
        Require(!uninit.ReadSnapshotPod(pod), "uninit ReadSnapshotPod");
        std::vector<MdInjectEvent> events;
        Require(!uninit.PopInjectBatch(events), "uninit PopInjectBatch");
        std::string out;
        Require(!uninit.DisplayCommandJson("{\"cmd\":\"summary\"}", out), "uninit DisplayCommandJson");
        Require(!uninit.HidMapLookupJson("{\"from\":\"windows_vk\",\"vk\":65}", out), "uninit HidMapLookupJson");
        Require(!uninit.ExportAuditJsonl(out), "uninit ExportAuditJsonl");
        uint32_t validCount = 99u;
        Require(!uninit.VerifyAuditJsonl("", validCount) && validCount == 0u, "uninit VerifyAuditJsonl");
        MdLocalHidEvent dummyEv{};
        Require(uninit.OnLocalHidEvent(dummyEv) == MD_HOOK_PASS_THROUGH, "uninit OnLocalHidEvent");
        Require(uninit.SubmitAgentInput(1u, 1u, dummyEv, 0) == MD_ERR_NOT_INITIALIZED, "uninit SubmitAgentInput");

        std::atomic<int> ddcCalls{ 0 };
        RustSynergyBridge src;
        src.SetDdcExecuteCallback([&](std::string_view key, uint8_t vcp, uint16_t val, std::string&) {
            if (key == "WIN-1" && vcp == 0x60u && val == 0x0Fu)
            {
                ++ddcCalls;
                return true;
            }
            return false;
        });
        Require(src.Initialize("ABCD1234", "Win-Move", "windows"), "Initialize with legacy hostId failed");
        Require(IsValidUuidFormat(src.LocalHostId()), "LocalHostId must be canonical UUID");

        RustSynergyBridge moved(std::move(src));
        Require(!src.IsInitialized() && moved.IsInitialized(), "move must transfer handle cleanly");

        std::string resp;
        std::string const ddcReq =
            R"({"cmd":"ddc_relay","op":"execute_local","display_key":"WIN-1","vcp_code":96,"value":15})";
        Require(moved.DisplayCommandJson(ddcReq, resp), "DisplayCommandJson execute_local after move failed");
        Require(resp.find("\"ok\":true") != std::string::npos, "execute_local must succeed after move");
        Require(ddcCalls.load() == 1, "CallbackContext must stay valid after std::move");
    }

    // -------------------------------------------------------------------------
    // 3. M3 LocalSeamWarp Parity vs windows/LocalSeamWarp.h
    // -------------------------------------------------------------------------
    void TestM3LocalSeamWarpParityWithLegacyHeader()
    {
        // Two adjacent local displays with heterogeneous PPI (> 5% diff):
        // Display A: 27" 4K scaled 1920x1080 logical (597 x 336 mm -> ~81.7 PPI) at bounds [0,0,1920,1080], mm [0,0,597,336]
        // Display B: 14" 2.8K scaled 1440x900 logical (302 x 189 mm -> ~121.1 PPI) at bounds [1920,0,1440,900], mm [597,50,302,189]
        LocalSeamWarp::LocalSeamDisplay dispA{};
        dispA.hostId = kLocalUuid;
        dispA.displayKey = "WIN-A";
        dispA.boundsX = 0.0; dispA.boundsY = 0.0; dispA.boundsW = 1920.0; dispA.boundsH = 1080.0;
        dispA.xMm = 0.0; dispA.yMm = 0.0; dispA.widthMm = 597.0; dispA.heightMm = 336.0;
        dispA.pixelWidth = 3840; dispA.pixelHeight = 2160; dispA.isActive = true;

        LocalSeamWarp::LocalSeamDisplay dispB{};
        dispB.hostId = kLocalUuid;
        dispB.displayKey = "WIN-B";
        dispB.boundsX = 1920.0; dispB.boundsY = 0.0; dispB.boundsW = 1440.0; dispB.boundsH = 900.0;
        dispB.xMm = 597.0; dispB.yMm = 50.0; dispB.widthMm = 302.0; dispB.heightMm = 189.0;
        dispB.pixelWidth = 2880; dispB.pixelHeight = 1800; dispB.isActive = true;

        LocalSeamWarp::LocalSeamWarpEngine legacyEngine(kLocalUuid, { dispA, dispB });
        Require(LocalSeamWarp::ShouldRecommendLocalSeamWarp({ dispA, dispB }, kLocalUuid),
            "Legacy engine must recommend local warp for heterogeneous PPI");

        RustSynergyBridge bridge;
        Require(bridge.Initialize(kLocalUuid, "Win-M3", "windows"), "Initialize failed");

        std::string const topoReq = std::string(R"({"cmd":"apply_topology","layout":{"layout_revision":1,"origin_host_id":")")
            + kLocalUuid
            + R"(","updated_at_ms":1000,"nodes":[)"
            + R"({"host_id":")" + kLocalUuid + R"(","display_key":"WIN-A","edid_pnp_id":[68,69,76],"edid_serial":101,"width_mm":597.0,"height_mm":336.0,"x_mm":0.0,"y_mm":0.0,"bounds_os":{"x":0.0,"y":0.0,"width":1920.0,"height":1080.0},"pixel_size":[3840,2160],"rotation_deg":0,"anchored_vcp60":null,"is_active":true},)"
            + R"({"host_id":")" + kLocalUuid + R"(","display_key":"WIN-B","edid_pnp_id":[65,80,80],"edid_serial":202,"width_mm":302.0,"height_mm":189.0,"x_mm":597.0,"y_mm":50.0,"bounds_os":{"x":1920.0,"y":0.0,"width":1440.0,"height":900.0},"pixel_size":[2880,1800],"rotation_deg":0,"anchored_vcp60":null,"is_active":true}]}})";

        std::string resp;
        Require(bridge.DisplayCommandJson(topoReq, resp), "apply_topology failed");
        Require(resp.find("\"recommended_local_warp\":true") != std::string::npos,
            "Rust topology must recommend local warp for heterogeneous PPI");

        // Seed cursor inside display A near right seam (1910, 540).
        auto const legacySeed = legacyEngine.ProcessCursorMove({ 1910.0, 540.0 }, 1000, false);
        Require(!legacySeed.has_value(), "Legacy seed must not warp");
        Require(bridge.DisplayCommandJson(
            R"({"cmd":"local_seam_warp","point":{"x":1910.0,"y":540.0},"now_ms":1000})",
            resp), "Rust seed failed");
        Require(resp.find("\"warp\":null") != std::string::npos, "Rust seed must not warp");

        // Cross into display B at (1925, 540) -> compare warped point & mapped mm!
        auto const legacyWarp = legacyEngine.ProcessCursorMove({ 1925.0, 540.0 }, 1010, false);
        Require(legacyWarp.has_value(), "Legacy warp expected on A->B seam cross");
        Require(bridge.DisplayCommandJson(
            R"({"cmd":"local_seam_warp","point":{"x":1925.0,"y":540.0},"now_ms":1010})",
            resp), "Rust cross failed");
        Require(resp.find("\"warp\":{") != std::string::npos, "Rust warp expected on A->B seam cross");

        auto rustX = ExtractJsonNumberField(resp, "x");
        auto rustY = ExtractJsonNumberField(resp, "y");
        auto rustMm = ExtractJsonNumberField(resp, "mapped_physical_mm");
        Require(rustX.has_value() && rustY.has_value() && rustMm.has_value(),
            "Rust warp response missing coordinates");
        // Verify exact mathematical parity with windows/LocalSeamWarp.h!
        Require(ApproxEqual(*rustMm, legacyWarp->mappedPhysicalMm, 1e-4),
            "mapped_physical_mm parity mismatch between Rust and LocalSeamWarp.h");
        // Note: ExtractJsonNumberField finds first "x" (inside warped_point), check both warped X and Y!
        Require(ApproxEqual(*rustX, legacyWarp->warpedPoint.x, 1e-4),
            "warped X parity mismatch between Rust and LocalSeamWarp.h");
        Require(ApproxEqual(*rustY, legacyWarp->warpedPoint.y, 1e-4),
            "warped Y parity mismatch between Rust and LocalSeamWarp.h");

        // Anti-bounce cooldown (within 100 ms, jumping back to A at (1910, 540) must NOT warp).
        auto const legacyBounce = legacyEngine.ProcessCursorMove({ 1910.0, 540.0 }, 1040, false);
        Require(!legacyBounce.has_value(), "Legacy cooldown must block immediate bounce");
        Require(bridge.DisplayCommandJson(
            R"({"cmd":"local_seam_warp","point":{"x":1910.0,"y":540.0},"now_ms":1040})",
            resp), "Rust bounce check failed");
        Require(resp.find("\"warp\":null") != std::string::npos,
            "Rust cooldown must block immediate bounce");

        // Soft KVM suppression gate (crossed_to_peer = true) must always yield warp:null.
        Require(bridge.DisplayCommandJson(
            R"({"cmd":"local_seam_warp","point":{"x":1925.0,"y":540.0},"now_ms":5000,"gate":{"crossed_to_peer":true,"controlled_by_peer":false,"hitting_cross_device_seam":false}})",
            resp), "Rust suppression check failed");
        Require(resp.find("\"warp\":null") != std::string::npos,
            "Soft KVM suppression gate must yield warp:null");
    }

    // -------------------------------------------------------------------------
    // 4. M4 OffHostDisconnect (900ms / Clamshell / 15s), PortHostEval & DDC Relay
    // -------------------------------------------------------------------------
    void TestM4OffHostPortHostAndDdcRelayVTable()
    {
        RustSynergyBridge bridge;
        int ddcHitCount = 0;
        std::string lastDdcKey;
        uint8_t lastDdcVcp = 0u;
        uint16_t lastDdcVal = 0u;
        bool failNextDdc = false;

        bridge.SetDdcExecuteCallback([&](std::string_view key, uint8_t vcp, uint16_t val, std::string& err) {
            ++ddcHitCount;
            lastDdcKey = std::string(key);
            lastDdcVcp = vcp;
            lastDdcVal = val;
            if (failNextDdc)
            {
                err = "i2c_nack";
                return false;
            }
            return true;
        });
        Require(bridge.Initialize(kLocalUuid, "Win-M4", "windows"), "Initialize failed");

        std::string resp;

        // 4a. OffHostEval — 900 ms debounce with builtin + external display (safe to disconnect external).
        std::string const offHostDual =
            R"({"cmd":"off_host_eval","feature_enabled":true,"is_topology_rebuild_active":false,"current_displays":[{"display_id":1,"is_active":true,"is_physical":true,"is_builtin":true},{"display_id":2,"is_active":true,"is_physical":true,"is_builtin":false}],"monitors":[{"monitor_id":"mon-1","linked_display_id":2,"is_online":true,"current_source":23,"pending_local_switch_target":null,"locked_local_port":29,"pinned_local_port":null,"peer_confirmed_active_on_peer":true}],"now_ms":)";

        Require(bridge.DisplayCommandJson(offHostDual + "1000}", resp), "off_host_eval t=1000 failed");
        Require(resp.find("\"actions\":[]") != std::string::npos, "t=1000 must start debounce with no disconnect");
        Require(bridge.DisplayCommandJson(offHostDual + "1899}", resp), "off_host_eval t=1899 failed");
        Require(resp.find("\"actions\":[]") != std::string::npos, "t=1899 (<900ms) must not disconnect yet");
        Require(bridge.DisplayCommandJson(offHostDual + "1900}", resp), "off_host_eval t=1900 failed");
        Require(resp.find("\"Disconnect\"") != std::string::npos, "t=1900 (900ms) must emit Disconnect");

        // 4b. OffHostEval — 15 s offline safety escape restores auto-disconnected display.
        std::string const offHostOfflineBase =
            R"({"cmd":"off_host_eval","feature_enabled":true,"is_topology_rebuild_active":false,"current_displays":[{"display_id":1,"is_active":true,"is_physical":true,"is_builtin":true}],"monitors":[{"monitor_id":"mon-1","linked_display_id":2,"is_online":false,"current_source":null,"pending_local_switch_target":null,"locked_local_port":29,"pinned_local_port":29,"peer_confirmed_active_on_peer":false}],"now_ms":)";
        Require(bridge.DisplayCommandJson(offHostOfflineBase + "2000}", resp), "off_host_eval offline start failed");
        Require(resp.find("\"actions\":[]") != std::string::npos, "offline t=2000 must not escape yet");
        Require(bridge.DisplayCommandJson(offHostOfflineBase + "16999}", resp), "off_host_eval offline t=16999 failed");
        Require(resp.find("\"actions\":[]") != std::string::npos, "offline t=16999 (<15s) must not escape yet");
        Require(bridge.DisplayCommandJson(offHostOfflineBase + "17000}", resp), "off_host_eval offline t=17000 failed");
        Require(resp.find("\"Reconnect\"") != std::string::npos
                && resp.find("offline_safety_timeout") != std::string::npos,
            "offline t=17000 (15s) must emit Reconnect(offline_safety_timeout)");

        // 4c. OffHostEval — Clamshell anti-headless guard: only 1 active physical external display must NEVER disconnect.
        std::string const offHostClamshell =
            R"({"cmd":"off_host_eval","feature_enabled":true,"is_topology_rebuild_active":false,"current_displays":[{"display_id":2,"is_active":true,"is_physical":true,"is_builtin":false}],"monitors":[{"monitor_id":"mon-2","linked_display_id":2,"is_online":true,"current_source":23,"pending_local_switch_target":null,"locked_local_port":29,"pinned_local_port":null,"peer_confirmed_active_on_peer":true}],"now_ms":)";
        Require(bridge.DisplayCommandJson(offHostClamshell + "20000}", resp), "clamshell t=20000 failed");
        Require(bridge.DisplayCommandJson(offHostClamshell + "25000}", resp), "clamshell t=25000 failed");
        Require(resp.find("\"Disconnect\"") == std::string::npos,
            "clamshell single active physical display must NEVER auto-disconnect");

        // 4d. PortHostEval — Choice-B sticky port attribution claims unoccupied port.
        std::string const portHostReq =
            R"({"cmd":"port_host_eval","monitor_id":"mon-1","local_host_id":"WIN12345","local_os":"win","linked_transport":{"Connected":"dp"},"current_source":29,"locked_local_port":null,"raw_leases":[],"plugged_ports":[23,29],"supported_ports":[23,24,29],"allow_dp_to_hdmi_fallback":false})";
        Require(bridge.DisplayCommandJson(portHostReq, resp), "port_host_eval failed");
        Require(resp.find("\"locked_local_port\":29") != std::string::npos
                && resp.find("\"kind\":\"claim\"") != std::string::npos,
            "port_host_eval must lock port 29 and emit claim action");

        // 4e. DdcRelay HandleIncoming invokes C++ MdShellVTable.ddc_execute callback (success + error).
        std::string const relayReq = std::string(
            R"({"cmd":"ddc_relay","op":"handle_incoming","request":{"request_id":7,"pnp_id":"DEL","serial_number":12345,"target_display_key":"DEL-MAIN","vcp_code":96,"target_value":17,"timeout_ms":2500},"local_monitors":[{"host_id":")")
            + kLocalUuid
            + R"(","display_key":"DEL-MAIN","display_name":"Dell U2723QE","pnp_id":"DEL","serial_number":12345,"is_active":true,"supports_ddc_input":true,"is_smart_monitor":false,"anchored_vcp60":15}],"elapsed_ms":12})";
        Require(bridge.DisplayCommandJson(relayReq, resp), "ddc_relay handle_incoming failed");
        Require(resp.find("\"ok\":true") != std::string::npos
                && resp.find("\"matched_display_key\":\"DEL-MAIN\"") != std::string::npos
                && ddcHitCount == 1
                && lastDdcKey == "DEL-MAIN"
                && lastDdcVcp == 0x60u
                && lastDdcVal == 17u,
            "ddc_relay handle_incoming must fire MdShellVTable.ddc_execute and return ok:true");

        failNextDdc = true;
        Require(bridge.DisplayCommandJson(relayReq, resp), "ddc_relay handle_incoming error path failed");
        Require(resp.find("\"ok\":false") != std::string::npos
                && resp.find("bus_write_failed") != std::string::npos
                && ddcHitCount == 2
                && bridge.LastDdcError() == "i2c_nack",
            "ddc_relay failure must surface bus_write_failed and record LastDdcError");
    }

    // -------------------------------------------------------------------------
    // 5. M5 KVM: RegisterPeer, MIDS, RemoteBatch/MDK1, 3xEsc Sweep & HID Map
    // -------------------------------------------------------------------------
    void TestM5KvmPeerMidsThreeEscAndHidMap()
    {
        RustSynergyBridge bridge;
        std::atomic<int> injectReadyCount{ 0 };
        bridge.SetInjectReadyCallback([&]() { ++injectReadyCount; });
        Require(bridge.Initialize(kLocalUuid, "Win-M5", "windows"), "Initialize failed");

        Require(bridge.RegisterPeer(kPeerUuid, kHostOsMacOs), "RegisterPeer failed");
        Require(bridge.UpdatePeerRtt(kPeerUuid, 800u, true, 0u), "UpdatePeerRtt failed");
        Require(bridge.SetPollingRateHz(1000u), "SetPollingRateHz(1000) failed");
        Require(bridge.SetPoolMode(kPoolModePooledOpen), "SetPoolMode(PooledOpen) failed");
        Require(bridge.FocusHost(kLocalUuid), "FocusHost(local) failed");

        MdCoreSnapshotPod pod{};
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod failed");
        Require(pod.header.kvm_pool_mode == kPoolModePooledOpen, "Expected PooledOpen mode");
        Require(pod.header.min_peer_rtt_us == 800, "Expected min_peer_rtt_us == 800");
        Require(pod.header.kvm_polling_rate_hz == 1000u, "Expected kvm_polling_rate_hz == 1000");

        // Self-injected "MIDS" event MUST return MD_HOOK_PASS_THROUGH unconditionally.
        MdLocalHidEvent midsEv{};
        midsEv.kind = kLocalHidKindKeyDown;
        midsEv.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
        midsEv.hid_usage = 0x29u; // Esc
        midsEv.flags = kSelfInjectedMagic;
        midsEv.host_mono_us = 100000;
        Require(bridge.OnLocalHidEvent(midsEv) == MD_HOOK_PASS_THROUGH,
            "MIDS-tagged self-injected event must pass through");

        // Also test kLocalHidFlagSelfInjected bit.
        midsEv.flags = kLocalHidFlagSelfInjected;
        Require(bridge.OnLocalHidEvent(midsEv) == MD_HOOK_PASS_THROUGH,
            "kLocalHidFlagSelfInjected event must pass through");

        // Ingest remote 0x32 key-down ('A' = 0x04) and 34-byte MDK1 mouse delta.
        auto const keyDownBatch = EncodeKvmKeyBatch(1u, 0x04u, true);
        Require(bridge.IngestRemoteBatch(kPeerUuid, keyDownBatch.data(), keyDownBatch.size(), 150000),
            "IngestRemoteBatch(keyDown A) failed");
        auto const mdk1 = EncodeMdk1MouseRel(1u, 42u, 1u, 151000, 12, -5, 0u);
        Require(bridge.IngestMdk1(kPeerUuid, mdk1.data(), mdk1.size(), 151000),
            "IngestMdk1 failed");
        Require(injectReadyCount.load() >= 1, "on_inject_ready must fire after remote input");

        std::vector<MdInjectEvent> drained;
        Require(bridge.PopInjectBatch(drained, 64u) && !drained.empty(),
            "PopInjectBatch must return ingested remote events");
        bool sawKeyDownA = false;
        bool sawMouseRel = false;
        for (auto const& ev : drained)
        {
            if (ev.kind == kInjectKindKeyHid && ev.hid_usage == 0x04u && ev.param1 == 1) sawKeyDownA = true;
            if (ev.kind == kInjectKindMoveRel && ev.param1 == 12 && ev.param2 == -5) sawMouseRel = true;
        }
        Require(sawKeyDownA, "Expected injected KeyDown A from remote batch");
        Require(sawMouseRel, "Expected injected MoveRel(12,-5) from MDK1");

        // Trigger 3xEsc within 800 ms -> emergency reclaim to Locked + on_inject_ready + sweep key-up for A!
        // First, holding physical Esc (auto-repeat flagged with kLocalHidFlagKeyRepeat) MUST NEVER trigger reclaim.
        Require(kLocalHidFlagKeyRepeat == (1u << 3), "kLocalHidFlagKeyRepeat must match core-rs bit (1u << 3)");
        for (int r = 0; r < 5; ++r)
        {
            MdLocalHidEvent escRepeat{};
            escRepeat.kind = kLocalHidKindKeyDown;
            escRepeat.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
            escRepeat.hid_usage = 0x29u;
            escRepeat.flags = (r == 0) ? 0u : kLocalHidFlagKeyRepeat;
            escRepeat.host_mono_us = 180000 + static_cast<int64_t>(r) * 30000;
            (void)bridge.OnLocalHidEvent(escRepeat);
        }
        {
            MdLocalHidEvent escRelease{};
            escRelease.kind = kLocalHidKindKeyUp;
            escRelease.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
            escRelease.hid_usage = 0x29u;
            escRelease.flags = 0u;
            escRelease.host_mono_us = 195000;
            (void)bridge.OnLocalHidEvent(escRelease);
        }
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod after held-Esc repeats failed");
        Require(pod.header.kvm_pool_mode == kPoolModePooledOpen,
            "Held-Esc auto-repeat events with kLocalHidFlagKeyRepeat must NOT trigger 3xEsc reclaim");

        int const beforeEscReady = injectReadyCount.load();
        for (int i = 0; i < 3; ++i)
        {
            MdLocalHidEvent escDown{};
            escDown.kind = kLocalHidKindKeyDown;
            escDown.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
            escDown.hid_usage = 0x29u; // USB HID Escape
            escDown.flags = 0u;
            escDown.host_mono_us = 200000 + static_cast<int64_t>(i) * 150000;
            MdHookDisposition const disp = bridge.OnLocalHidEvent(escDown);
            if (i < 2)
            {
                // Co-active remote keyboard buffers taps 1-2 in UnifiedKeyMergeQueue (Swallow or PassThrough).
                Require(disp == MD_HOOK_PASS_THROUGH || disp == MD_HOOK_SWALLOW,
                    "Unexpected disposition on Esc tap 1-2");
            }
            else
            {
                // Tap 3 triggers hard-coded 3xEsc emergency reclaim before merge queue.
                Require(disp == MD_HOOK_PASS_THROUGH,
                    "Esc tap 3 emergency reclaim must pass through");
            }

            MdLocalHidEvent escUp = escDown;
            escUp.kind = kLocalHidKindKeyUp;
            escUp.host_mono_us += 20000;
            (void)bridge.OnLocalHidEvent(escUp);
        }

        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod after 3xEsc failed");
        Require(pod.header.kvm_pool_mode == kPoolModeLocked,
            "3xEsc within 800 ms must reclaim KVM pool mode to Locked");
        Require(injectReadyCount.load() > beforeEscReady,
            "on_inject_ready must fire on 3xEsc key-up sweep");
        Require(bridge.PopInjectBatch(drained, 64u) && !drained.empty(),
            "PopInjectBatch must return 3xEsc swept key-up events");
        bool sawSweptUpA = false;
        for (auto const& ev : drained)
        {
            if (ev.kind == kInjectKindKeyHid && ev.hid_usage == 0x04u && ev.param1 == 0) sawSweptUpA = true;
        }
        Require(sawSweptUpA, "3xEsc must emit synthetic KeyUp for peer-held 'A'");

        // 4-OS HID Map Windows VK / scancode round-trip (regular 'A' + extended VK_RIGHT).
        std::string hidJson;
        Require(bridge.HidMapLookupJson(R"({"from":"windows_vk","vk":65})", hidJson),
            "HidMapLookupJson(VK_A) failed");
        Require(hidJson.find("\"found\":true") != std::string::npos
                && hidJson.find("\"hid_usage\":4") != std::string::npos
                && hidJson.find("\"scancode\":30") != std::string::npos
                && hidJson.find("\"extended\":false") != std::string::npos,
            "VK_A must map to HID 0x04 / scancode 0x1E");

        Require(bridge.HidMapLookupJson(R"({"from":"windows_scancode","scancode":30,"extended":false})", hidJson),
            "HidMapLookupJson(scancode 0x1E) failed");
        Require(hidJson.find("\"hid_usage\":4") != std::string::npos
                && hidJson.find("\"vk\":65") != std::string::npos,
            "scancode 0x1E must round-trip back to HID 0x04 / VK_A");

        Require(bridge.HidMapLookupJson(R"({"from":"windows_vk","vk":39})", hidJson),
            "HidMapLookupJson(VK_RIGHT) failed");
        Require(hidJson.find("\"found\":true") != std::string::npos
                && hidJson.find("\"hid_usage\":79") != std::string::npos
                && hidJson.find("\"extended\":true") != std::string::npos,
            "VK_RIGHT must map to HID 0x4F with extended=true");

        Require(bridge.Tick(1000000, 1000000), "Tick failed");
        Require(bridge.UnregisterPeer(kPeerUuid), "UnregisterPeer failed");
        Require(bridge.SetEngineV3Enabled(false), "SetEngineV3Enabled(false) failed");
        Require(bridge.SetEngineV3Enabled(true), "SetEngineV3Enabled(true) failed");
    }

    // -------------------------------------------------------------------------
    // 6. Phase 5 AI Agent Gate, Preemption, Winlogon Boundary & Audit Chain
    // -------------------------------------------------------------------------
    void TestPhase5AgentGateAndAuditChain()
    {
        RustSynergyBridge bridge;
        Require(bridge.Initialize(kLocalUuid, "Win-Agent", "windows"), "Initialize failed");

        // Factory default MUST be Off (0) / Idle (0).
        MdCoreSnapshotPod pod{};
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod failed");
        Require(pod.active_agent_session.auth_level == static_cast<uint8_t>(MD_AGENT_AUTH_OFF),
            "Factory default AgentAuthLevel must be Off");
        Require(pod.active_agent_session.state == static_cast<uint8_t>(MD_AGENT_IDLE),
            "Factory default AgentSessionState must be Idle");

        std::string const leasePayload = std::string(
            R"({"lease_id":99,"actor_short_id":7,"agent_id":"test-agent","agent_name":"TestAgent","source_host_id":")")
            + kPeerUuid
            + R"(","target_host_id":")" + kLocalUuid
            + R"(","target_display_key":"WIN-MAIN","interactive":true})";

        // Remote peer escalation MUST be rejected even with USER_CONFIRMED bit.
        Require(bridge.DispatchIntent(
                    MD_INTENT_AGENT_SET_AUTH_LEVEL,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_REMOTE_PEER) | MD_INTENT_FLAG_USER_CONFIRMED,
                    leasePayload,
                    static_cast<int64_t>(MD_AGENT_AUTH_INTERACTIVE)) == MD_ERR_PERMISSION_DENIED,
            "Remote peer escalation must be rejected");

        // Local UI without USER_CONFIRMED MUST be rejected.
        Require(bridge.DispatchIntent(
                    MD_INTENT_AGENT_SET_AUTH_LEVEL,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
                    {},
                    static_cast<int64_t>(MD_AGENT_AUTH_INTERACTIVE)) == MD_ERR_PERMISSION_DENIED,
            "Unconfirmed local escalation must be rejected");

        // Local confirmed Interactive grant + active lease succeeds.
        Require(bridge.DispatchIntent(
                    MD_INTENT_AGENT_SET_AUTH_LEVEL,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI) | MD_INTENT_FLAG_USER_CONFIRMED,
                    leasePayload,
                    static_cast<int64_t>(MD_AGENT_AUTH_INTERACTIVE)) == MD_OK,
            "Local confirmed Interactive grant must succeed");
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod after grant failed");
        Require(pod.active_agent_session.auth_level == static_cast<uint8_t>(MD_AGENT_AUTH_INTERACTIVE)
                && pod.active_agent_session.state == static_cast<uint8_t>(MD_AGENT_ACTIVE),
            "Agent session must be Active after local confirmed grant");

        int64_t const t0 = NowHostMonoUs();
        MdLocalHidEvent agentA{};
        agentA.kind = kLocalHidKindKeyDown;
        agentA.actor_kind = static_cast<uint8_t>(MD_ACTOR_AI_AGENT);
        agentA.hid_usage = 0x04u; // 'A'
        agentA.host_mono_us = t0;
        Require(bridge.SubmitAgentInput(99u, 7u, agentA, t0) == MD_OK,
            "SubmitAgentInput during active lease must succeed");

        std::vector<MdInjectEvent> events;
        Require(bridge.PopInjectBatch(events, 32u) && events.size() == 1u
                && events[0].actor_kind == static_cast<uint8_t>(MD_ACTOR_AI_AGENT)
                && events[0].actor_id_short == 7u
                && events[0].hid_usage == 0x04u
                && events[0].param1 == 1,
            "Expected injected Agent KeyDown A");

        // Human preemption (physical LShift down) -> PausedByHuman + sweeps ONLY Agent's 'A'.
        MdLocalHidEvent humanShift{};
        humanShift.kind = kLocalHidKindKeyDown;
        humanShift.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
        humanShift.hid_usage = 0xE1u; // LShift
        humanShift.host_mono_us = t0 + 1000;
        Require(bridge.OnLocalHidEvent(humanShift) == MD_HOOK_PASS_THROUGH,
            "Human Shift must pass through");
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod after preemption failed");
        Require(pod.active_agent_session.state == static_cast<uint8_t>(MD_AGENT_PAUSED_BY_HUMAN),
            "Human physical input must transition Agent session to PausedByHuman");
        Require(bridge.PopInjectBatch(events, 32u) && events.size() == 1u
                && events[0].hid_usage == 0x04u
                && events[0].param1 == 0
                && events[0].actor_id_short == 7u,
            "Human preemption must sweep ONLY Agent's held 'A' key");

        // Agent input while paused MUST be denied.
        Require(bridge.SubmitAgentInput(99u, 7u, agentA, t0 + 2000) == MD_ERR_PERMISSION_DENIED,
            "Agent input while PausedByHuman must be denied");

        // Local confirmed resume + hold 'B' -> NotifySensitiveBoundary(Winlogon) -> AwaitingConfirm + sweep!
        Require(bridge.DispatchIntent(
                    MD_INTENT_AGENT_RESUME_SESSION,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI) | MD_INTENT_FLAG_USER_CONFIRMED,
                    {}) == MD_OK,
            "Local confirmed resume must succeed");
        MdLocalHidEvent agentB = agentA;
        agentB.hid_usage = 0x05u; // 'B'
        agentB.host_mono_us = t0 + 3000;
        Require(bridge.SubmitAgentInput(99u, 7u, agentB, t0 + 3000) == MD_OK,
            "SubmitAgentInput(B) after resume must succeed");
        Require(bridge.PopInjectBatch(events, 32u) && events.size() == 1u && events[0].hid_usage == 0x05u,
            "Expected injected Agent KeyDown B");

        Require(bridge.NotifySensitiveBoundary(kBoundaryWinlogon, "winlogon_desktop", t0 + 4000),
            "NotifySensitiveBoundary(Winlogon) failed");
        Require(bridge.ReadSnapshotPod(pod), "ReadSnapshotPod after Winlogon failed");
        Require(pod.active_agent_session.state == static_cast<uint8_t>(MD_AGENT_AWAITING_CONFIRM),
            "Winlogon boundary must suspend Agent session to AwaitingConfirm");
        Require(bridge.PopInjectBatch(events, 32u) && events.size() == 1u
                && events[0].hid_usage == 0x05u
                && events[0].param1 == 0
                && events[0].actor_id_short == 7u,
            "Winlogon boundary must sweep Agent's held 'B' key");

        // Export & verify Keyed-BLAKE3 hash-chained audit JSONL.
        std::string jsonl;
        Require(bridge.ExportAuditJsonl(jsonl) && !jsonl.empty(), "ExportAuditJsonl failed");
        uint32_t validCount = 0u;
        Require(bridge.VerifyAuditJsonl(jsonl, validCount) && validCount >= 4u,
            "VerifyAuditJsonl must validate untampered audit log");

        // Tamper one character -> MUST fail verification and reset count to 0.
        std::string tampered = jsonl;
        size_t const tamperPos = tampered.find("winlogon");
        Require(tamperPos != std::string::npos, "Expected winlogon entry in audit JSONL");
        tampered[tamperPos] = 'X';
        uint32_t tamperedCount = 99u;
        Require(!bridge.VerifyAuditJsonl(tampered, tamperedCount) && tamperedCount == 0u,
            "VerifyAuditJsonl must reject tampered audit JSONL");
    }

    // -------------------------------------------------------------------------
    // 7. P0-1 Re-Entrant Shutdown Inside onSnapshotChanged Callback
    // -------------------------------------------------------------------------
    void TestReentrantShutdownInSnapshotCallback()
    {
        std::atomic<int> callbackHits{ 0 };
        std::atomic<bool> reentered{ false };
        RustSynergyBridge bridge;
        bridge.SetSnapshotChangedCallback([&](uint64_t) {
            ++callbackHits;
            if (!reentered.exchange(true))
            {
                bridge.Shutdown();
            }
        });
        Require(bridge.Initialize(kLocalUuid, "Win-Reentrant", "windows"), "Initialize failed");
        Require(bridge.IsInitialized(), "Bridge must be initialized before Shutdown");

        // md_core_shutdown synchronously fires on_snapshot_changed; re-entering Shutdown()
        // must see a detached null m_handle and avoid double-free / UAF.
        bridge.Shutdown();
        Require(!bridge.IsInitialized(), "Bridge must be uninitialized after Shutdown");
        Require(callbackHits.load() >= 1, "onSnapshotChanged must have fired during md_core_shutdown");

        // Calling Shutdown again must remain an idempotent no-op.
        bridge.Shutdown();
        Require(!bridge.IsInitialized(), "Repeated Shutdown must be safe");

        // Also verify re-entrant Shutdown triggered by Initialize() teardown of a live handle.
        reentered.store(false);
        int const hitsBeforeReinit = callbackHits.load();
        Require(bridge.Initialize(kLocalUuid, "Win-Reentrant-2", "windows"), "Second Initialize failed");
        Require(bridge.Initialize(kPeerUuid, "Win-Reentrant-3", "windows"), "Re-Initialize over live handle failed");
        Require(bridge.IsInitialized(), "Bridge must hold new handle after re-Initialize");
        Require(bridge.LocalHostId() == kPeerUuid, "Re-Initialize must update LocalHostId");
        Require(callbackHits.load() > hitsBeforeReinit,
            "onSnapshotChanged must have fired when re-Initialize tore down prior handle");
    }
} // namespace

int main()
{
    try
    {
        std::cout << "Running RustSynergyBridgeTests...\n";
        RunTest("KvmBackendToggleEnvAndCanonicalUuid", &TestKvmBackendToggleEnvAndCanonicalUuid);
        RunTest("NullSafetyAndMoveSemantics", &TestNullSafetyAndMoveSemantics);
        RunTest("M3LocalSeamWarpParityWithLegacyHeader", &TestM3LocalSeamWarpParityWithLegacyHeader);
        RunTest("M4OffHostPortHostAndDdcRelayVTable", &TestM4OffHostPortHostAndDdcRelayVTable);
        RunTest("M5KvmPeerMidsThreeEscAndHidMap", &TestM5KvmPeerMidsThreeEscAndHidMap);
        RunTest("Phase5AgentGateAndAuditChain", &TestPhase5AgentGateAndAuditChain);
        RunTest("ReentrantShutdownInSnapshotCallback", &TestReentrantShutdownInSnapshotCallback);
        std::cout << "All " << g_passed << " RustSynergyBridgeTests passed.\n";
        return 0;
    }
    catch (std::exception const& ex)
    {
        std::cerr << "TEST FAILED: " << ex.what() << "\n";
        return 1;
    }
}
