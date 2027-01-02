#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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
        Require(RustAudioSyncBridge::IsBundledOpusEnabled(),
            "Expected bundled-opus feature to be enabled in midisplay_core");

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

    void TestMultiLocalSpeakerFanoutAndZeroFalseUnderrun()
    {
        using AudioMixer::RustAudioSyncBridge;

        std::string const hostA = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        uint32_t const shortA = ComputeHostShortId(hostA);
        int64_t const t0 = 5000000LL;
        std::atomic<int64_t> clk{ t0 };
        MdCoreCallbacks cbs{};
        cbs.user_data = &clk;
        cbs.now_mono_us_override = &DeterministicClockCb;

        RustAudioSyncBridge bridge;
        Require(bridge.Create(hostA, "Win-Fanout-Test", "windows", 0u, {}, 0u, 0u, 0u, 0u, cbs) == MD_OK,
            "Fanout test Create failed");

        const MdAudioCaptureRing* cap = nullptr;
        const MdAudioRenderContext* ctx1 = nullptr;
        const MdAudioRenderContext* ctx2 = nullptr;
        Require(bridge.RegisterLocalEndpoint(0u, true, 48000u, 2u, 0u, "cap", &cap, nullptr) == MD_OK,
            "Fanout register cap failed");
        Require(bridge.RegisterLocalEndpoint(1u, false, 48000u, 2u, 10000u, "spk1", nullptr, &ctx1) == MD_OK,
            "Fanout register spk1 failed");
        Require(bridge.RegisterLocalEndpoint(2u, false, 48000u, 2u, 16000u, "spk2", nullptr, &ctx2) == MD_OK,
            "Fanout register spk2 failed");
        Require(bridge.SetRouteGain(shortA, 1u, 100u, false, 100u, false, false) == MD_OK,
            "Fanout SetRouteGain spk1 failed");
        Require(bridge.SetRouteGain(shortA, 2u, 100u, false, 100u, false, false) == MD_OK,
            "Fanout SetRouteGain spk2 failed");

        uint32_t const mask = (1u << 1u) | (1u << 2u);
        std::vector<float> out1(240u * 2u, 0.0f);
        std::vector<float> out2(240u * 2u, 0.0f);
        float peak1 = 0.0f;
        float peak2 = 0.0f;

        for (int64_t blk = 0; blk < 20; ++blk)
        {
            int64_t const now = t0 + blk * 5000LL;
            clk.store(now, std::memory_order_seq_cst);
            std::vector<float> pcm(240u * 2u, blk >= 2 ? 0.5f : 0.0f);
            Require(RustAudioSyncBridge::PushSysCaptureRt(cap, pcm.data(), 240u, now) == 240u,
                "Fanout push failed");
            size_t len = 0u;
            Require(bridge.PumpLocalCaptureFanout(0u, mask, nullptr, 0u, &len) == MD_OK,
                "Fanout pump failed");
            MdRenderResult const r1 = RustAudioSyncBridge::RenderMixRt(ctx1, 1u, out1.data(), 240u, now + 10000LL);
            MdRenderResult const r2 = RustAudioSyncBridge::RenderMixRt(ctx2, 2u, out2.data(), 240u, now + 16000LL);
            Require(r1.underrun_occurred == 0u, "Fanout spk1 unexpected underrun");
            Require(r2.underrun_occurred == 0u, "Fanout spk2 unexpected underrun");
            for (float s : out1) peak1 = std::max(peak1, std::fabs(s));
            for (float s : out2) peak2 = std::max(peak2, std::fabs(s));
        }
        Require(peak1 > 0.25f, "Fanout spk1 silent");
        Require(peak2 > 0.25f, "Fanout spk2 silent");

        // Unroute / mute local host on spk1 -> after fade-out, ZERO false underruns over 30 empty blocks.
        Require(bridge.SetRouteGain(shortA, 1u, 100u, true, 100u, false, false) == MD_OK,
            "Fanout mute spk1 failed");
        for (int64_t blk = 20; blk < 50; ++blk)
        {
            int64_t const now = t0 + blk * 5000LL;
            clk.store(now, std::memory_order_seq_cst);
            MdRenderResult const r1 = RustAudioSyncBridge::RenderMixRt(ctx1, 1u, out1.data(), 240u, now + 10000LL);
            Require(r1.underrun_occurred == 0u, "Muted spk1 reported false underrun");
        }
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

    struct ScopedEnvVar
    {
        std::string name;
        bool hadPrev = false;
        std::string prevValue;

        explicit ScopedEnvVar(char const* varName)
            : name(varName)
        {
#ifdef _WIN32
            char buf[256]{};
            DWORD const len = ::GetEnvironmentVariableA(name.c_str(), buf, static_cast<DWORD>(sizeof(buf)));
            if (len > 0u && len < sizeof(buf))
            {
                hadPrev = true;
                prevValue.assign(buf, static_cast<size_t>(len));
            }
#else
            if (char const* cur = std::getenv(name.c_str()))
            {
                hadPrev = true;
                prevValue = cur;
            }
#endif
        }

        void Set(char const* value) const
        {
#ifdef _WIN32
            ::SetEnvironmentVariableA(name.c_str(), value);
#else
            if (value == nullptr)
            {
                ::unsetenv(name.c_str());
            }
            else
            {
                ::setenv(name.c_str(), value, 1);
            }
#endif
        }

        ~ScopedEnvVar()
        {
            Set(hadPrev ? prevValue.c_str() : nullptr);
        }
    };

    uint64_t ReadSnapshotCapabilityFlags(MdCoreRuntime const* handle)
    {
        MdByteSlice slice{};
        Require(md_core_read_snapshot_json(handle, 0u, &slice) == MD_OK,
            "md_core_read_snapshot_json(0) failed while reading capability_flags");
        Require(slice.ptr != nullptr && slice.len > 0u,
            "Expected non-empty snapshot JSON for capability_flags");

        std::string json(reinterpret_cast<char const*>(slice.ptr), slice.len);
        md_core_free_slice(slice);

        std::string const key = "\"capability_flags\":";
        size_t const pos = json.find(key);
        Require(pos != std::string::npos, "Snapshot JSON missing capability_flags");

        size_t start = pos + key.size();
        while (start < json.size() && (json[start] == ' ' || json[start] == '\t'))
        {
            ++start;
        }
        size_t end = start;
        while (end < json.size() && json[end] >= '0' && json[end] <= '9')
        {
            ++end;
        }
        Require(end > start, "Invalid capability_flags value in snapshot JSON");
        return std::stoull(json.substr(start, end - start));
    }

    void TestOpusFallbackCapabilityAndRedundantRecovery()
    {
        using AudioMixer::kCapAudioCodecOpus;
        using AudioMixer::ParseAudioOpusFallbackEnabledValue;
        using AudioMixer::ResolveAudioOpusFallbackEnabled;
        using AudioMixer::RustAudioSyncBridge;

        static_assert(kCapAudioCodecOpus == (1ull << 8), "kCapAudioCodecOpus must equal Bit 8 (256)");
        Require(RustAudioSyncBridge::IsBundledOpusEnabled(),
            "Expected bundled-opus feature to be enabled in midisplay_core");

        // 1. Verify default-true and env/string disable parsing for AudioOpusFallbackEnabled.
        Require(ParseAudioOpusFallbackEnabledValue("", true), "Empty value must keep fallback true");
        Require(ParseAudioOpusFallbackEnabledValue("unknown", true), "Unknown value must keep fallback true");
        Require(!ParseAudioOpusFallbackEnabledValue("0", true), "'0' must disable Opus fallback");
        Require(!ParseAudioOpusFallbackEnabledValue("false", true), "'false' must disable Opus fallback");
        Require(!ParseAudioOpusFallbackEnabledValue("  OFF\t", true), "'OFF' must disable Opus fallback");
        Require(ParseAudioOpusFallbackEnabledValue("1", false), "'1' must enable Opus fallback");
        Require(ParseAudioOpusFallbackEnabledValue("True", false), "'True' must enable Opus fallback");
        Require(ParseAudioOpusFallbackEnabledValue("on", false), "'on' must enable Opus fallback");

        {
            ScopedEnvVar envGuard("MIDISPLAY_AUDIO_OPUS_FALLBACK");
            envGuard.Set(nullptr);
            Require(ResolveAudioOpusFallbackEnabled(), "Unset MIDISPLAY_AUDIO_OPUS_FALLBACK must default to true");
            envGuard.Set("0");
            Require(!ResolveAudioOpusFallbackEnabled(), "MIDISPLAY_AUDIO_OPUS_FALLBACK=0 must return false");
            envGuard.Set("false");
            Require(!ResolveAudioOpusFallbackEnabled(), "MIDISPLAY_AUDIO_OPUS_FALLBACK=false must return false");
            envGuard.Set("off");
            Require(!ResolveAudioOpusFallbackEnabled(), "MIDISPLAY_AUDIO_OPUS_FALLBACK=off must return false");
            envGuard.Set("1");
            Require(ResolveAudioOpusFallbackEnabled(), "MIDISPLAY_AUDIO_OPUS_FALLBACK=1 must return true");
        }

        // Uninitialized bridge methods must return MD_ERR_NOT_INITIALIZED and zero out counts.
        {
            RustAudioSyncBridge empty;
            size_t cnt = 99u;
            size_t total = 99u;
            Require(empty.SetOpusFallbackEnabled(false) == MD_ERR_NOT_INITIALIZED,
                "SetOpusFallbackEnabled on null bridge must return MD_ERR_NOT_INITIALIZED");
            Require(empty.ReportPeerNetFeedback(0u, true, 30u, 5000u, 0LL) == MD_ERR_NOT_INITIALIZED,
                "ReportPeerNetFeedback on null bridge must return MD_ERR_NOT_INITIALIZED");
            Require(empty.PumpLocalCapturePackets(0u, 0u, nullptr, 0u, nullptr, 0u, &cnt, &total) == MD_ERR_NOT_INITIALIZED,
                "PumpLocalCapturePackets on null bridge must return MD_ERR_NOT_INITIALIZED");
            Require(cnt == 0u && total == 0u,
                "PumpLocalCapturePackets on null bridge must zero output counters");
        }

        // 2. Verify Bit 8 (256) in snapshot JSON tracks SetOpusFallbackEnabled(false/true).
        std::string const hostA = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        std::string const hostB = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";
        int64_t const t0 = 30000000LL;
        std::atomic<int64_t> clkA{ t0 };
        std::atomic<int64_t> clkB{ t0 };

        MdCoreCallbacks cbsA{};
        cbsA.user_data = &clkA;
        cbsA.now_mono_us_override = &DeterministicClockCb;

        MdCoreCallbacks cbsB{};
        cbsB.user_data = &clkB;
        cbsB.now_mono_us_override = &DeterministicClockCb;

        RustAudioSyncBridge bridgeA;
        RustAudioSyncBridge bridgeB;
        Require(bridgeA.Create(hostA, "Win-Opus-A", "windows", 0u, {}, 0u, 0u, 0u, 0u, cbsA) == MD_OK,
            "bridgeA Create failed in Opus test");
        Require(bridgeB.Create(hostB, "Mac-Opus-B", "macos", 0u, {}, 0u, 0u, 0u, 0u, cbsB) == MD_OK,
            "bridgeB Create failed in Opus test");

        const MdAudioCaptureRing* capA = nullptr;
        const MdAudioRenderContext* renCtxB = nullptr;
        Require(bridgeA.RegisterLocalEndpoint(0u, true, 48000u, 2u, 0u, "win::loopback", &capA, nullptr) == MD_OK,
            "Register capture endpoint A failed in Opus test");
        Require(bridgeA.RegisterLocalEndpoint(1u, false, 48000u, 2u, 10000u, "win::spk", nullptr, nullptr) == MD_OK,
            "Register render endpoint A failed in Opus test");
        Require(bridgeB.RegisterLocalEndpoint(0u, false, 48000u, 2u, 10000u, "mac::spk", nullptr, &renCtxB) == MD_OK,
            "Register render endpoint B failed in Opus test");

        uint64_t const capsDefault = ReadSnapshotCapabilityFlags(bridgeA.RawHandle());
        Require((capsDefault & kCapAudioCodecOpus) != 0u,
            "Default snapshot capability_flags must set Bit 8 (CAP_AUDIO_CODEC_OPUS)");

        Require(bridgeA.SetOpusFallbackEnabled(false) == MD_OK, "SetOpusFallbackEnabled(false) failed");
        uint64_t const capsDisabled = ReadSnapshotCapabilityFlags(bridgeA.RawHandle());
        Require((capsDisabled & kCapAudioCodecOpus) == 0u,
            "capability_flags Bit 8 must clear after SetOpusFallbackEnabled(false)");

        Require(bridgeA.SetOpusFallbackEnabled(true) == MD_OK, "SetOpusFallbackEnabled(true) failed");
        uint64_t const capsRestored = ReadSnapshotCapabilityFlags(bridgeA.RawHandle());
        Require((capsRestored & kCapAudioCodecOpus) != 0u,
            "capability_flags Bit 8 must restore after SetOpusFallbackEnabled(true)");

        // 3. End-to-end 3 s of 3% loss -> Opus 5ms CELT -> variable-length REDUNDANT_PREV (<270 B) -> single-loss recovery.
        Require(bridgeA.SetSyncGroup(2u, 30000u, false) == MD_OK, "SetSyncGroup A failed in Opus test");

        constexpr double kPi = 3.14159265358979323846;
        size_t sampleIdx = 0u;
        auto nextSine5ms = [&]() -> std::vector<float> {
            std::vector<float> s(240u * 2u, 0.0f);
            for (size_t f = 0; f < 240u; ++f)
            {
                double const phase = 2.0 * kPi * 440.0 * static_cast<double>(sampleIdx) / 48000.0;
                float const v = static_cast<float>(0.5 * std::sin(phase));
                s[f * 2u] = v;
                s[f * 2u + 1u] = v;
                ++sampleIdx;
            }
            return s;
        };

        // Warm up 2 PCM16LE packets through batch pump.
        for (int64_t blk = 0; blk < 2; ++blk)
        {
            int64_t const now = t0 + blk * 5000LL;
            clkA.store(now + 5000LL, std::memory_order_seq_cst);
            auto const pcm = nextSine5ms();
            Require(RustAudioSyncBridge::PushSysCaptureRt(capA, pcm.data(), 240u, now) == 240u,
                "Warm-up PushSysCaptureRt failed in Opus test");
        }
        std::vector<uint8_t> pktBuf(8192u, 0u);
        std::array<uint16_t, 8> pktLens{};
        size_t pktCount = 0u;
        size_t totalBytes = 0u;
        Require(bridgeA.PumpLocalCapturePackets(
            0u, 1u, pktBuf.data(), pktBuf.size(), pktLens.data(), pktLens.size(), &pktCount, &totalBytes) == MD_OK,
            "Warm-up PumpLocalCapturePackets failed");
        Require(pktCount == 2u && totalBytes == 2000u && pktLens[0] == 1000u && pktLens[1] == 1000u,
            "Expected 2 warm-up 1000B PCM16LE packets");
        for (size_t i = 0; i < 2u; ++i)
        {
            int64_t const now = t0 + static_cast<int64_t>(i) * 5000LL + 8000LL;
            clkB.store(now, std::memory_order_seq_cst);
            Require(bridgeB.IngestRemotePacket(0u, pktBuf.data() + i * 1000u, 1000u, now) == MD_OK,
                "Warm-up IngestRemotePacket failed");
        }

        // Feed continuous 3 s of 3.0% packet loss (lossPermille=30, jitter below threshold to test loss trigger).
        uint8_t activeCodec = 99u;
        Require(bridgeA.ReportPeerNetFeedback(0u, true, 30u, 5000u, t0 + 1000000LL, &activeCodec) == MD_OK,
            "Initial ReportPeerNetFeedback failed");
        Require(activeCodec == 0u, "Codec must remain PCM16LE before 3 s hold elapses");
        Require(bridgeA.ReportPeerNetFeedback(0u, true, 30u, 5000u, t0 + 4000000LL, &activeCodec) == MD_OK,
            "Post-3s ReportPeerNetFeedback failed");
        Require(activeCodec == 1u, "Codec must switch to Opus 5ms CELT (1) after 3 s of 3% loss");

        // Push 5 stereo 5 ms blocks and batch-pump Opus + REDUNDANT_PREV packets.
        for (int64_t blk = 2; blk < 7; ++blk)
        {
            int64_t const now = t0 + blk * 5000LL;
            clkA.store(now + 5000LL, std::memory_order_seq_cst);
            auto const pcm = nextSine5ms();
            Require(RustAudioSyncBridge::PushSysCaptureRt(capA, pcm.data(), 240u, now) == 240u,
                "Opus PushSysCaptureRt failed");
        }
        Require(bridgeA.PumpLocalCapturePackets(
            0u, 1u, pktBuf.data(), pktBuf.size(), pktLens.data(), pktLens.size(), &pktCount, &totalBytes) == MD_OK,
            "Opus PumpLocalCapturePackets failed");
        Require(pktCount == 5u, "Expected 5 Opus MDA2 packets from batch pump");

        std::vector<std::vector<uint8_t>> opusPackets;
        opusPackets.reserve(pktCount);
        size_t offset = 0u;
        for (size_t i = 0; i < pktCount; ++i)
        {
            size_t const len = static_cast<size_t>(pktLens[i]);
            Require(len > 42u && len < 270u, "Opus REDUNDANT_PREV packet length must be in (42, 270) bytes");
            Require(offset + len <= pktBuf.size(), "Packet offset exceeds output buffer");
            std::vector<uint8_t> pkt(pktBuf.begin() + static_cast<ptrdiff_t>(offset),
                pktBuf.begin() + static_cast<ptrdiff_t>(offset + len));
            Require(std::memcmp(pkt.data(), "MDA2", 4u) == 0, "Expected MDA2 magic on Opus packet");
            Require((pkt[4] & 0x03u) == 1u, "Expected codec_id == Opus (1) in MDA2 header");
            Require((pkt[30] & 0x04u) != 0u, "Expected SYNC_FLAG_REDUNDANT_PREV bit set on Opus packet");
            offset += len;
            opusPackets.push_back(std::move(pkt));
        }
        Require(offset == totalBytes, "Sum of packet lengths must equal outTotalBytes");

        // Verify ForEachMda2Datagram handles a variable-length single Opus datagram cleanly (P2-3).
        size_t parsedOpusLen = 0u;
        size_t const parsedOpusCount = RustAudioSyncBridge::ForEachMda2Datagram(
            opusPackets[0].data(),
            opusPackets[0].size(),
            [&](const uint8_t* /*p*/, size_t len) { parsedOpusLen = len; });
        Require(parsedOpusCount == 1u && parsedOpusLen == opusPackets[0].size(),
            "ForEachMda2Datagram must extract variable-length Opus datagram verbatim");

        // Drop packet #2 deliberately and ingest #0, #1, #3, #4 into bridgeB.
        for (size_t i = 0; i < opusPackets.size(); ++i)
        {
            if (i == 2u)
            {
                continue;
            }
            int64_t const now = t0 + static_cast<int64_t>(i + 2u) * 5000LL + 8000LL;
            clkB.store(now, std::memory_order_seq_cst);
            Require(bridgeB.IngestRemotePacket(0u, opusPackets[i].data(), opusPackets[i].size(), now) == MD_OK,
                "IngestRemotePacket failed during single-loss Opus recovery");
        }

        // Render on B and verify clean audible audio without NaN/clipping.
        std::vector<float> out(240u * 2u, 0.0f);
        float peak = 0.0f;
        for (int64_t step = 0; step < 40; ++step)
        {
            int64_t const dac = t0 + 20000LL + step * 5000LL;
            MdRenderResult const r = RustAudioSyncBridge::RenderMixRt(renCtxB, 0u, out.data(), 240u, dac);
            Require(r.frames_written == 240u, "RenderMixRt frames_written mismatch in Opus recovery test");
            for (float s : out)
            {
                Require(std::isfinite(s) && std::fabs(s) <= 1.0f, "Opus recovered render sample out of range");
                peak = std::max(peak, std::fabs(s));
            }
        }
        Require(peak > 0.1f, "Expected audible Opus playback on B after single-packet loss recovery");
    }

    extern "C" int32_t SmokeControlRpcDispatch(
        void* /*userData*/,
        uint8_t channel,
        uint8_t effectiveActor,
        uint32_t /*intentFlags*/,
        uint32_t /*peerPid*/,
        char const* methodUtf8,
        uint8_t const* /*paramsPtr*/,
        size_t /*paramsLen*/,
        MdByteSlice* outResp)
    {
        if (methodUtf8 != nullptr && std::strcmp(methodUtf8, "daemon.status") == 0)
        {
            std::string const body = std::string("{\"mode\":\"headless\",\"channel\":")
                + std::to_string(channel) + ",\"actor\":" + std::to_string(effectiveActor) + "}";
            MdStatus const st = md_control_alloc_slice(
                reinterpret_cast<uint8_t const*>(body.data()), body.size(), outResp);
            return st == MD_OK ? 0 : -32603;
        }
        return -32601;
    }

    void TestControlPlaneAbiSmoke()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path const tempDir = fs::temp_directory_path(ec)
            / ("midisplay-control-smoke-" + std::to_string(reinterpret_cast<uintptr_t>(&ec)));
        fs::remove_all(tempDir, ec);
        fs::create_directories(tempDir, ec);
        std::string const dirUtf8 = tempDir.string();

        MdControlHostConfig cfg{};
        cfg.abi_version = MD_CORE_ABI_VERSION;
        cfg.config_dir_override_utf8 = dirUtf8.c_str();
        cfg.engine_version_utf8 = "2.5.0-smoke";
        cfg.host_id_utf8 = "A1B2C3D4";
        cfg.headless_mode = 1u;
        cfg.enable_file_watcher = 0u;
        cfg.on_rpc_dispatch = &SmokeControlRpcDispatch;

        MdControlHost* host = nullptr;
        Require(md_control_create(&cfg, &host) == MD_OK && host != nullptr, "md_control_create failed");
        struct HostGuard {
            MdControlHost* h;
            fs::path dir;
            ~HostGuard() {
                if (h) { (void)md_control_stop_ipc(h); md_control_destroy(h); }
                std::error_code e; fs::remove_all(dir, e);
            }
        } guard{ host, tempDir };

        // 1. Verify isolated paths
        MdByteSlice pathsSlice{};
        Require(md_control_get_paths_json(host, &pathsSlice) == MD_OK && pathsSlice.ptr != nullptr,
            "md_control_get_paths_json failed");
        std::string const pathsJson(reinterpret_cast<char const*>(pathsSlice.ptr), pathsSlice.len);
        md_core_free_slice(pathsSlice);
        Require(pathsJson.find("\"isolated\":true") != std::string::npos, "Expected isolated=true paths");

        // 2. Verify legacy Windows Registry migration via C ABI (DPAPI secrets.json on Windows)
        std::string const legacyJson =
            R"({"schema_version":1,"source":"windows_registry","registry":{"SelectedMonitorId":"mon-1","SyncInputSwitch":true,"Monitors":[{"id":"mon-1","name":"Smoke27U","adb":{"enabled":true,"address":"127.0.0.1:1"},"ble":{"enabled":true,"device_id":"A3F91C02","peripheral_id":"AA:BB:CC:DD:EE:FF","has_token":true}}]},"secrets":{"ble_tokens":{"mon-1":"SMOKE-BLE-SECRET-123"}}})";
        MdByteSlice migSlice{};
        Require(md_control_config_migrate_legacy_json(
            host, "windows_registry",
            reinterpret_cast<uint8_t const*>(legacyJson.data()), legacyJson.size(),
            0u, 0u, &migSlice) == MD_OK, "md_control_config_migrate_legacy_json failed");
        md_core_free_slice(migSlice);

        // 3. Verify BLE token stored in secrets.json and NOT echoed in config_get_json
        MdByteSlice cfgSlice{};
        Require(md_control_config_get_json(host, nullptr, &cfgSlice) == MD_OK, "md_control_config_get_json failed");
        std::string const cfgJson(reinterpret_cast<char const*>(cfgSlice.ptr), cfgSlice.len);
        md_core_free_slice(cfgSlice);
        Require(cfgJson.find("SMOKE-BLE-SECRET-123") == std::string::npos, "config_get_json must never leak BLE token");
        Require(cfgJson.find("127.0.0.1:1") != std::string::npos, "Migrated ADB loopback address present in config.toml");

        MdByteSlice tokSlice{};
        Require(md_control_secrets_get_ble_token(host, "mon-1", &tokSlice) == MD_OK, "md_control_secrets_get_ble_token failed");
        std::string const tok(reinterpret_cast<char const*>(tokSlice.ptr), tokSlice.len);
        md_core_free_slice(tokSlice);
        Require(tok == "SMOKE-BLE-SECRET-123", "BLE token roundtrip through secrets.json failed");

        // 4. Verify dual-channel IPC start + event broadcast + clean stop
        Require(md_control_start_ipc(host) == MD_OK, "md_control_start_ipc failed");
        std::string const payload = R"({"display_id":"disp:smoke","brightness":60})";
        uint64_t seq = 0u;
        Require(md_control_broadcast_event(
            host, "display", "display.brightness_changed", 0u,
            reinterpret_cast<uint8_t const*>(payload.data()), payload.size(), &seq) == MD_OK && seq >= 1u,
            "md_control_broadcast_event failed");
        Require(md_control_config_flush(host) == MD_OK, "md_control_config_flush failed");
        Require(md_control_stop_ipc(host) == MD_OK, "md_control_stop_ipc failed");
    }
}

int main()
{
    try
    {
        TestLegacyAbiSmoke();
        TestRustAudioSyncBridgeZeroEchoLoop();
        TestCascadedRouteGainAndAntiDoubleAttenuation();
        TestMultiLocalSpeakerFanoutAndZeroFalseUnderrun();
        TestClockMdc1ChirpAndMda1HmacParity();
        TestOpusFallbackCapabilityAndRedundantRecovery();
        TestControlPlaneAbiSmoke();

        std::cout << "Rust core smoke tests passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
