#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

#include "midisplay_core.h"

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
}

int main()
{
    try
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

        std::cout << "Rust core smoke tests passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
