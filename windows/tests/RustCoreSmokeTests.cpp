#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "midisplay_core.h"
#include "../RustAudioSyncBridge.h"

#if (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L) || (__cplusplus >= 202002L)
#define MIDISPLAY_SMOKE_HAS_CPP20 1
#include "../AudioMixerProtocol.h"
#else
#define MIDISPLAY_SMOKE_HAS_CPP20 0
#endif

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
    void Require(bool condition, char const* message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    struct CallbackState
    {
        uint32_t count = 0;
        uint64_t lastGeneration = 0;
    };

    struct RuntimeGuard
    {
        MdCoreRuntime* handle = nullptr;

        ~RuntimeGuard()
        {
            if (handle != nullptr)
            {
                md_core_destroy(handle);
            }
        }
    };

    extern "C" void OnSnapshotChanged(void* userData, uint64_t newGeneration)
    {
        auto* state = static_cast<CallbackState*>(userData);
        if (state != nullptr)
        {
            ++state->count;
            state->lastGeneration = newGeneration;
        }
    }

    extern "C" int64_t DeterministicClockCb(void* userData)
    {
        auto const* clk = static_cast<std::atomic<int64_t> const*>(userData);
        return (clk != nullptr) ? clk->load(std::memory_order_seq_cst) : 0;
    }

    // FNV-1a 32-bit HostShortId matching core-rs HostId::short_id() and AudioMixer::DeriveHostShortId().
    uint32_t ComputeHostShortId(std::string const& hostId) noexcept
    {
        uint32_t hash = 2166136261u;
        for (unsigned char ch : hostId)
        {
            hash ^= static_cast<uint32_t>(ch);
            hash *= 16777619u;
        }
        return (hash == 0u) ? 1u : hash;
    }

    bool FindFirstAudibleUs(std::vector<float> const& interleavedLr, int64_t dacUs, float threshold, int64_t& outUs)
    {
        for (size_t i = 0; i < interleavedLr.size(); ++i)
        {
            if (std::fabs(interleavedLr[i]) > threshold)
            {
                int64_t const frameIdx = static_cast<int64_t>(i / 2u);
                outUs = dacUs + (frameIdx * 1000000LL) / 48000LL;
                return true;
            }
        }
        return false;
    }

    void TestLegacyAbiSmoke()
    {
        // 1. Verify frozen C ABI version.
        Require(md_core_abi_version() == MD_CORE_ABI_VERSION, "md_core_abi_version mismatch");

        // 2. Verify mismatched ABI version is rejected cleanly.
        MdCoreConfig badCfg{};
        badCfg.abi_version = MD_CORE_ABI_VERSION + 1u;
        badCfg.host_id_utf8 = "8b2f1a24-6c5b-4b4e-9a3d-6e9d1c0b7a51";
        badCfg.host_name_utf8 = "Windows-Smoke";
        badCfg.os_tag_utf8 = "windows";
        badCfg.agent_auth_level = MD_AGENT_AUTH_OFF;

        MdCoreCallbacks emptyCbs{};
        MdCoreRuntime* badHandle = nullptr;
        Require(md_core_create(&badCfg, emptyCbs, &badHandle) == MD_ERR_INVALID_ARG,
            "Invalid ABI version must return MD_ERR_INVALID_ARG");
        Require(badHandle == nullptr, "Invalid md_core_create must leave handle null");

        // 3. Create runtime with valid config and snapshot callback.
        MdCoreConfig cfg{};
        cfg.abi_version = MD_CORE_ABI_VERSION;
        cfg.host_id_utf8 = "8b2f1a24-6c5b-4b4e-9a3d-6e9d1c0b7a51";
        cfg.host_name_utf8 = "Windows-Smoke";
        cfg.os_tag_utf8 = "windows";
        cfg.data_dir_utf8 = nullptr;
        cfg.capability_flags = 0;
        cfg.discovery_udp_port = 0;
        cfg.control_tcp_port = 0;
        cfg.bulk_tcp_port = 0;
        cfg.media_udp_port = 0;
        cfg.agent_auth_level = MD_AGENT_AUTH_OFF;

        CallbackState cbState{};
        MdCoreCallbacks cbs{};
        cbs.user_data = &cbState;
        cbs.on_snapshot_changed = &OnSnapshotChanged;

        RuntimeGuard guard{};
        Require(md_core_create(&cfg, cbs, &guard.handle) == MD_OK, "md_core_create failed");
        Require(guard.handle != nullptr, "md_core_create returned null handle");
        Require(cbState.count == 1 && cbState.lastGeneration == 1,
            "Expected initial snapshot callback for generation 1");

        // 4. Verify initial POD snapshot.
        MdCoreSnapshotPod pod{};
        Require(md_core_read_snapshot_pod(guard.handle, &pod) == MD_OK,
            "md_core_read_snapshot_pod failed");
        Require(pod.header.generation == 1, "Initial snapshot generation must be 1");
        Require(pod.active_agent_session.auth_level == MD_AGENT_AUTH_OFF,
            "Initial agent auth_level must be MD_AGENT_AUTH_OFF");

        // 5. Verify full JSON snapshot (since_gen = 0) and slice cleanup.
        MdByteSlice slice{};
        Require(md_core_read_snapshot_json(guard.handle, 0, &slice) == MD_OK,
            "md_core_read_snapshot_json(0) failed");
        Require(slice.ptr != nullptr && slice.len > 0, "Expected non-empty JSON snapshot");

        std::string json(reinterpret_cast<char const*>(slice.ptr), slice.len);
        md_core_free_slice(slice);

        Require(json.find("\"schema_version\":1") != std::string::npos,
            "Snapshot JSON missing schema_version:1");
        Require(json.find("\"os_tag\":\"windows\"") != std::string::npos,
            "Snapshot JSON missing os_tag:windows");
        Require(json.find("\"peers\"") != std::string::npos, "Snapshot JSON missing peers");
        Require(json.find("\"audio\"") != std::string::npos, "Snapshot JSON missing audio");
        Require(json.find("\"active_agent_session\"") != std::string::npos,
            "Snapshot JSON missing active_agent_session");

        // 6. Verify incremental JSON query (since_gen = 1) returns empty slice.
        MdByteSlice unchanged{};
        Require(md_core_read_snapshot_json(guard.handle, 1, &unchanged) == MD_OK,
            "md_core_read_snapshot_json(1) failed");
        Require(unchanged.ptr == nullptr && unchanged.len == 0,
            "Unchanged JSON snapshot query must return null/zero slice");

        // 7. Dispatch intents: local UI NOOP_PING advances generation; AI agent is denied.
        MdIntent localPing{};
        localPing.kind = MD_INTENT_NOOP_PING;
        localPing.flags = MD_INTENT_ORIGIN_LOCAL_UI;
        Require(md_core_dispatch_intent(guard.handle, &localPing) == MD_OK,
            "Local UI MD_INTENT_NOOP_PING failed");

        MdCoreSnapshotPod podAfterPing{};
        Require(md_core_read_snapshot_pod(guard.handle, &podAfterPing) == MD_OK,
            "md_core_read_snapshot_pod after ping failed");
        Require(podAfterPing.header.generation == 2,
            "Expected generation 2 after MD_INTENT_NOOP_PING");
        Require(cbState.count == 2 && cbState.lastGeneration == 2,
            "Expected snapshot callback for generation 2");

        MdIntent agentPing{};
        agentPing.kind = MD_INTENT_NOOP_PING;
        agentPing.flags = MD_INTENT_ORIGIN_AI_AGENT;
        Require(md_core_dispatch_intent(guard.handle, &agentPing) == MD_ERR_PERMISSION_DENIED,
            "AI Agent intent must return MD_ERR_PERMISSION_DENIED when auth_level is OFF");

        // 8. Graceful shutdown and destruction (including nullptr safety).
        Require(md_core_shutdown(guard.handle) == MD_OK, "md_core_shutdown failed");
        md_core_destroy(guard.handle);
        guard.handle = nullptr;
        md_core_destroy(nullptr);
    }

    void TestRustAudioSyncBridgeZeroEchoLoop()
    {
        using AudioMixer::RustAudioSyncBridge;
        using AudioMixer::RustRtCaptureContext;
        using AudioMixer::RustRtRenderContext;

        Require(RustAudioSyncBridge::IsBundledAec3Enabled(),
            "Expected bundled-aec3 feature to be enabled in midisplay_core");

        std::string const hostA = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        std::string const hostB = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";
        int64_t const t0 = 20000000LL;

        std::atomic<int64_t> clkA{ t0 };
        std::atomic<int64_t> clkB{ t0 };

        MdCoreCallbacks cbsA{};
        cbsA.user_data = &clkA;
        cbsA.now_mono_us_override = &DeterministicClockCb;

        MdCoreCallbacks cbsB{};
        cbsB.user_data = &clkB;
        cbsB.now_mono_us_override = &DeterministicClockCb;

        RustAudioSyncBridge bridgeAInit;
        Require(bridgeAInit.Create(hostA, "Win-A", "windows", 0u, {}, 0u, 0u, 0u, 0u, cbsA) == MD_OK,
            "bridgeA Create failed");
        // Verify RAII move semantics.
        RustAudioSyncBridge bridgeA(std::move(bridgeAInit));
        Require(!bridgeAInit.IsValid() && bridgeA.IsValid(), "RustAudioSyncBridge move failed");

        RustAudioSyncBridge bridgeB;
        Require(bridgeB.Create(hostB, "Mac-B", "macos", 0u, {}, 0u, 0u, 0u, 0u, cbsB) == MD_OK,
            "bridgeB Create failed");

        RustRtCaptureContext capCtxA{};
        RustRtRenderContext renCtxA{};
        renCtxA.endpointSlot = 1u;
        RustRtRenderContext renCtxB{};
        renCtxB.endpointSlot = 0u;

        Require(bridgeA.RegisterLocalEndpoint(0u, true, 48000u, 2u, 0u, "win::loopback", &capCtxA.ring, nullptr) == MD_OK,
            "Register capture endpoint A failed");
        Require(capCtxA.ring != nullptr, "Capture ring pointer must be non-null");

        Require(bridgeA.RegisterLocalEndpoint(1u, false, 48000u, 2u, 12500u, "win::spk", nullptr, &renCtxA.ctx) == MD_OK,
            "Register render endpoint A failed");
        Require(renCtxA.ctx != nullptr, "Render context A must be non-null");

        Require(bridgeB.RegisterLocalEndpoint(0u, false, 48000u, 2u, 14200u, "mac::spk", nullptr, &renCtxB.ctx) == MD_OK,
            "Register render endpoint B failed");
        Require(renCtxB.ctx != nullptr, "Render context B must be non-null");

        Require(bridgeA.UpdateEndpointLatency(1u, 12500u) == MD_OK, "UpdateEndpointLatency A failed");
        Require(bridgeB.SetEndpointUserOffsetMs(0u, 8.8) == MD_OK, "SetEndpointUserOffsetMs B failed");
        Require(bridgeA.SetSyncGroup(2u, 45000u, false) == MD_OK, "SetSyncGroup A failed");

        MdCoreSnapshotPod podA{};
        Require(bridgeA.ReadSnapshotPod(&podA) == MD_OK, "ReadSnapshotPod A failed");
        Require(podA.header.audio_sync_group_active == 1u, "Sync group must be active");

        // Capture -> PumpLocalCapture -> IngestRemotePacket -> RenderMixRt zero-echo loop.
        std::vector<std::vector<uint8_t>> packets;
        packets.reserve(24u);
        for (int64_t blk = 0; blk < 24; ++blk)
        {
            int64_t const now = t0 + blk * 5000LL;
            clkA.store(now + 5000LL, std::memory_order_seq_cst);
            float const sampleVal = (blk == 0) ? 0.75f : 0.25f;
            std::vector<float> pcm(240u * 2u, sampleVal);
            uint32_t const pushed = RustAudioSyncBridge::PushSysCaptureRt(capCtxA.ring, pcm.data(), 240u, now);
            Require(pushed == 240u, "PushSysCaptureRt must push all 240 frames");

            std::vector<uint8_t> pktBuf(4096u, 0u);
            size_t pktLen = 0u;
            Require(bridgeA.PumpLocalCapture(0u, 1u, pktBuf.data(), pktBuf.size(), &pktLen) == MD_OK,
                "PumpLocalCapture failed");
            Require(pktLen == 1000u, "Expected 1000-byte MDA2 packet for 240 stereo frames");
            Require(std::memcmp(pktBuf.data(), "MDA2", 4u) == 0, "Expected MDA2 magic");
            pktBuf.resize(pktLen);
            packets.push_back(std::move(pktBuf));
        }

        for (size_t i = 0; i < packets.size(); ++i)
        {
            int64_t const now = t0 + static_cast<int64_t>(i) * 5000LL + 8000LL;
            clkB.store(now, std::memory_order_seq_cst);
            Require(bridgeB.IngestRemotePacket(0u, packets[i].data(), packets[i].size(), now) == MD_OK,
                "IngestRemotePacket failed");
        }

        int64_t const dac0 = t0 + 20000LL;
        bool hasLoc = false;
        bool hasRem = false;
        int64_t locUs = 0;
        int64_t remUs = 0;
        uint8_t syncActiveFlag = 0u;
        std::vector<float> outBuf(240u * 2u, 0.0f);

        for (int64_t step = 0; step < 60; ++step)
        {
            int64_t const dac = dac0 + step * 5000LL;
            MdRenderResult const ra = RustAudioSyncBridge::RenderMixRt(renCtxA.ctx, renCtxA.endpointSlot, outBuf.data(), 240u, dac);
            Require(ra.frames_written == 240u, "RenderMixRt A frames_written mismatch");
            syncActiveFlag = ra.sync_mode_active;
            if (!hasLoc)
            {
                hasLoc = FindFirstAudibleUs(outBuf, dac, 0.1f, locUs);
            }
            for (float s : outBuf)
            {
                Require(std::isfinite(s) && std::fabs(s) <= 1.0f, "Render A sample out of range");
            }

            MdRenderResult const rb = RustAudioSyncBridge::RenderMixRt(renCtxB.ctx, renCtxB.endpointSlot, outBuf.data(), 240u, dac);
            Require(rb.frames_written == 240u, "RenderMixRt B frames_written mismatch");
            if (!hasRem)
            {
                hasRem = FindFirstAudibleUs(outBuf, dac, 0.1f, remUs);
            }
            for (float s : outBuf)
            {
                Require(std::isfinite(s) && std::fabs(s) <= 1.0f, "Render B sample out of range");
            }
        }

        Require(hasLoc && hasRem, "Both local and remote speakers must become audible");
        Require(syncActiveFlag == 1u, "Sync mode must be active on local speaker");
        int64_t const remAcousticUs = remUs + 8800LL; // compensate L_cal = 8.8ms
        Require(std::llabs(locUs - remAcousticUs) <= 5000LL,
            "Local and remote acoustic onset must align within 5ms");
    }

    void TestCascadedRouteGainAndAntiDoubleAttenuation()
    {
        using AudioMixer::RustAudioSyncBridge;

        std::string const hostA = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        uint32_t const shortA = ComputeHostShortId(hostA);
        int64_t const t0 = 5000000LL;

        auto measurePeak = [&](bool hwVolControlled) -> float {
            std::atomic<int64_t> clk{ t0 };
            MdCoreCallbacks cbs{};
            cbs.user_data = &clk;
            cbs.now_mono_us_override = &DeterministicClockCb;

            RustAudioSyncBridge bridge;
            Require(bridge.Create(hostA, "Gain-Test", "windows", 0u, {}, 0u, 0u, 0u, 0u, cbs) == MD_OK,
                "Gain test Create failed");

            const MdAudioCaptureRing* cap = nullptr;
            const MdAudioRenderContext* ctx = nullptr;
            Require(bridge.RegisterLocalEndpoint(0u, true, 48000u, 2u, 0u, "cap", &cap, nullptr) == MD_OK,
                "Register cap failed");
            Require(bridge.RegisterLocalEndpoint(1u, false, 48000u, 2u, 0u, "ren", nullptr, &ctx) == MD_OK,
                "Register ren failed");
            Require(bridge.SetRouteGain(shortA, 1u, 50u, false, 50u, false, hwVolControlled) == MD_OK,
                "SetRouteGain failed");
            Require(bridge.SetSyncGroup(2u, 10000u, false) == MD_OK, "SetSyncGroup failed");

            std::vector<float> samples(240u * 2u, 0.8f);
            for (int64_t blk = 0; blk < 40; ++blk)
            {
                int64_t const now = t0 + blk * 5000LL;
                clk.store(now + 5000LL, std::memory_order_seq_cst);
                Require(RustAudioSyncBridge::PushSysCaptureRt(cap, samples.data(), 240u, now) == 240u,
                    "Gain test push failed");
                size_t len = 0u;
                Require(bridge.PumpLocalCapture(0u, 1u, nullptr, 0u, &len) == MD_OK,
                    "Gain test pump failed");
            }

            std::vector<float> out(240u * 2u, 0.0f);
            float peak = 0.0f;
            for (int64_t step = 0; step < 40; ++step)
            {
                (void)RustAudioSyncBridge::RenderMixRt(ctx, 1u, out.data(), 240u, t0 + 20000LL + step * 5000LL);
                if (step > 15)
                {
                    for (float s : out)
                    {
                        peak = std::max(peak, std::fabs(s));
                    }
                }
            }
            return peak;
        };

        // Pure software: 0.8 * (50% * 50%) = 0.20
        float const swPeak = measurePeak(false);
        Require(std::fabs(swPeak - 0.20f) < 0.025f, "Cascaded software route gain mismatch");

        // Hardware volume controlled: digital bus applies host 50% only -> 0.8 * 50% = 0.40
        float const hwPeak = measurePeak(true);
        Require(std::fabs(hwPeak - 0.40f) < 0.025f, "Hardware-controlled anti-double-attenuation gain mismatch");
    }

    void TestClockMdc1ChirpAndMda1HmacParity()
    {
        using AudioMixer::RustAudioSyncBridge;

        std::string const hostA = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        int64_t const t0 = 1000000LL;
        std::atomic<int64_t> clk{ t0 };
        MdCoreCallbacks cbs{};
        cbs.user_data = &clk;
        cbs.now_mono_us_override = &DeterministicClockCb;

        RustAudioSyncBridge bridge;
        Require(bridge.Create(hostA, "Clock-Cal-Test", "windows", 0u, {}, 0u, 0u, 0u, 0u, cbs) == MD_OK,
            "Clock/cal bridge Create failed");

        const MdAudioRenderContext* ctx = nullptr;
        Require(bridge.RegisterLocalEndpoint(0u, false, 48000u, 2u, 10000u, "win::spk", nullptr, &ctx) == MD_OK,
            "Register render slot failed");

        // 1. M2 Unified Clock + FeedClockProbe + MDC1 probe encoding.
        int64_t uniUs = 0;
        uint32_t uncUs = 0u;
        Require(bridge.NowUnifiedUs(&uniUs, &uncUs) == MD_OK, "NowUnifiedUs failed");
        Require(std::llabs(uniUs - t0) <= 1000000LL, "Unified clock out of range");
        Require(uncUs >= 250u && uncUs <= 4000u, "Clock uncertainty out of expected bounds");

        MdCoreSnapshotPod podBefore{};
        Require(bridge.ReadSnapshotPod(&podBefore) == MD_OK, "ReadSnapshotPod before probe failed");
        Require(bridge.FeedClockProbe(t0 - 1000LL, t0, t0 + 10LL, t0 + 1010LL, t0 + 1010LL) == MD_OK,
            "FeedClockProbe failed");
        MdCoreSnapshotPod podAfter{};
        Require(bridge.ReadSnapshotPod(&podAfter) == MD_OK, "ReadSnapshotPod after probe failed");
        Require(podAfter.header.generation > podBefore.header.generation,
            "FeedClockProbe must advance snapshot generation");

        std::array<uint8_t, 32> key{};
        key.fill(0x2Au);
        std::array<uint8_t, 37> pingA{};
        std::array<uint8_t, 37> pingB{};
        std::array<uint8_t, 37> pongA{};
        Require(bridge.EncodeMdc1Probe(101u, 1000LL, 0LL, 0LL, key.data(), key.size(), pingA.data()) == MD_OK,
            "EncodeMdc1Probe PING A failed");
        Require(bridge.EncodeMdc1Probe(202u, 1000LL, 0LL, 0LL, key.data(), key.size(), pingB.data()) == MD_OK,
            "EncodeMdc1Probe PING B failed");
        Require(bridge.EncodeMdc1Probe(101u, 1000LL, 1500LL, 1510LL, key.data(), key.size(), pongA.data()) == MD_OK,
            "EncodeMdc1Probe PONG A failed");

        Require(std::memcmp(pingA.data(), "MDC1", 4u) == 0, "MDC1 magic mismatch");
        Require(pingA[4] == 0x00u, "Expected MDC1 PING kind");
        Require(pongA[4] == 0x01u, "Expected MDC1 PONG kind");
        Require(std::memcmp(pingA.data() + 29, pingB.data() + 29, 8u) != 0,
            "MDC1 HMAC tag must bind destination host short id");

        // 2. Acoustic Log-Chirp calibration closed loop (10 ms synthetic acoustic delay).
        int32_t delayUs = 0;
        float snrDb = 0.0f;
        Require(bridge.PollCalibrationResult(&delayUs, &snrDb) == -1,
            "Poll before StartChirpCalibration must return -1");
        Require(bridge.StartChirpCalibration(0u) == MD_OK, "StartChirpCalibration failed");
        Require(bridge.PollCalibrationResult(&delayUs, &snrDb) == 0,
            "Poll right after StartChirpCalibration must return 0");

        std::vector<float> emitted;
        emitted.reserve(200u * 240u);
        std::vector<float> out(240u * 2u, 0.0f);
        for (int64_t step = 0; step < 200; ++step)
        {
            (void)RustAudioSyncBridge::RenderMixRt(ctx, 0u, out.data(), 240u, t0 + step * 5000LL);
            for (size_t f = 0; f < 240u; ++f)
            {
                emitted.push_back(out[f * 2u]);
            }
        }
        bool hasChirpEnergy = false;
        for (float s : emitted)
        {
            if (std::fabs(s) > 0.1f)
            {
                hasChirpEnergy = true;
                break;
            }
        }
        Require(hasChirpEnergy, "Chirp probe must emit audible energy on RenderMixRt");

        constexpr size_t kDelaySamples = 480u; // 10 ms @ 48 kHz
        std::vector<float> recorded(emitted.size(), 0.0f);
        for (size_t i = kDelaySamples; i < recorded.size(); ++i)
        {
            recorded[i] = emitted[i - kDelaySamples] * 0.5f;
        }
        int32_t calRc = 0;
        for (size_t off = 0, chunkIdx = 0; off < recorded.size(); off += 480u, ++chunkIdx)
        {
            uint32_t const n = static_cast<uint32_t>(std::min<size_t>(480u, recorded.size() - off));
            Require(bridge.FeedCalibrationCapture(
                recorded.data() + off,
                n,
                t0 + static_cast<int64_t>(chunkIdx) * 10000LL) == MD_OK,
                "FeedCalibrationCapture failed");
            calRc = bridge.PollCalibrationResult(&delayUs, &snrDb);
            if (calRc != 0)
            {
                break;
            }
        }
        Require(calRc == 1, "Chirp calibration must succeed");
        Require(std::abs(delayUs - 10000) <= 300, "Chirp calibration delay accuracy out of tolerance");
        Require(snrDb >= 8.0f, "Chirp calibration SNR too low");

        // 3. MDA1 HMAC-SHA256 Tag64 parity against Golden Hex Vectors 1 & 2 (and EncodeUdpFrame in C++20).
        std::array<uint8_t, 16> const sessionKey = {
            0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u,
            0x88u, 0x99u, 0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu, 0xffu
        };

        // Golden Vector 1 (48B frame: 24B header prefix + 8B tag + 16B PCM payload)
        std::array<uint8_t, 24> const hdr1 = {
            0x4du, 0x44u, 0x41u, 0x31u, 0x48u, 0x01u, 0x00u, 0x04u,
            0x12u, 0x34u, 0x56u, 0x78u, 0x00u, 0x00u, 0x00u, 0x2au,
            0x00u, 0x00u, 0x01u, 0x8eu, 0x1au, 0x2bu, 0x3cu, 0x4du
        };
        std::array<uint8_t, 16> const payload1 = {
            0x00u, 0x00u, 0xffu, 0x7fu, 0x00u, 0x80u, 0x39u, 0x30u,
            0xc7u, 0xcfu, 0xe8u, 0x03u, 0x18u, 0xfcu, 0x2au, 0x00u
        };
        std::array<uint8_t, 8> const expectedTag1 = {
            0xfdu, 0x07u, 0x42u, 0x25u, 0xdfu, 0x6fu, 0xd9u, 0xdau
        };
        std::array<uint8_t, 8> tag1{};
        Require(RustAudioSyncBridge::ComputeLegacyMda1Tag64(
            sessionKey.data(), sessionKey.size(),
            hdr1.data(), payload1.data(), payload1.size(), tag1.data()) == MD_OK,
            "ComputeLegacyMda1Tag64 vector 1 failed");
        Require(tag1 == expectedTag1, "MDA1 Tag64 vector 1 mismatch");

        // Golden Vector 2 (32B DTX heartbeat: 24B header prefix + 8B tag + 0B payload)
        std::array<uint8_t, 24> const hdr2 = {
            0x4du, 0x44u, 0x41u, 0x31u, 0x64u, 0x02u, 0x01u, 0xe0u,
            0x89u, 0xabu, 0xcdu, 0xefu, 0x00u, 0x00u, 0x03u, 0xe9u,
            0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0xf5u, 0xe1u, 0x00u
        };
        std::array<uint8_t, 8> const expectedTag2 = {
            0x8cu, 0xd3u, 0xa2u, 0x02u, 0xb2u, 0x75u, 0xd3u, 0x8eu
        };
        std::array<uint8_t, 8> tag2{};
        Require(RustAudioSyncBridge::ComputeLegacyMda1Tag64(
            sessionKey.data(), sessionKey.size(),
            hdr2.data(), nullptr, 0u, tag2.data()) == MD_OK,
            "ComputeLegacyMda1Tag64 vector 2 failed");
        Require(tag2 == expectedTag2, "MDA1 Tag64 vector 2 mismatch");

#if MIDISPLAY_SMOKE_HAS_CPP20
        // Direct byte-for-byte parity against AudioMixer::EncodeUdpFrame (C++20 builds).
        AudioMixer::AudioUdpFrameHeader h5ms{};
        h5ms.version = 1u;
        h5ms.isDtxHeartbeat = false;
        h5ms.isEncrypted = false;
        h5ms.channels = 2u;
        h5ms.codec = AudioMixer::AudioCodecKind::Pcm16Le48k;
        h5ms.streamKind = AudioMixer::AudioStreamKind::HostSystemAudio;
        h5ms.frameSamples = 240u;
        h5ms.sourceHostShortId = 0xCAFEBABEu;
        h5ms.seq = 777u;
        h5ms.captureMonotonicUs = 0x0000000012345678ULL;

        std::vector<float> stereo5ms(240u * 2u, 0.25f);
        auto payload5ms = AudioMixer::FloatToPcm16Le(stereo5ms.data(), stereo5ms.size());
        auto wire5ms = AudioMixer::EncodeUdpFrame(h5ms, payload5ms.data(), payload5ms.size(), sessionKey);
        Require(wire5ms.size() == 992u, "Expected 992B 5ms MDA1 frame");

        std::array<uint8_t, 8> rustTag5ms{};
        Require(RustAudioSyncBridge::ComputeLegacyMda1Tag64(
            sessionKey.data(), sessionKey.size(),
            wire5ms.data(),
            wire5ms.data() + AudioMixer::kUdpHeaderBytes,
            payload5ms.size(),
            rustTag5ms.data()) == MD_OK,
            "ComputeLegacyMda1Tag64 5ms frame failed");
        Require(std::memcmp(rustTag5ms.data(), wire5ms.data() + 24, 8u) == 0,
            "Rust MDA1 Tag64 must match AudioMixer::EncodeUdpFrame byte-for-byte");
#endif
    }
}

int main()
{
    try
    {
        TestLegacyAbiSmoke();
        TestRustAudioSyncBridgeZeroEchoLoop();
        TestCascadedRouteGainAndAntiDoubleAttenuation();
        TestClockMdc1ChirpAndMda1HmacParity();

        std::cout << "Rust core smoke tests passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
