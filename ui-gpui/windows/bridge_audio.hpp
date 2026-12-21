#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace MiDisplay::GpuiIpc
{

// M2 skeleton for G6 cross-device audio router and rust-core sync telemetry.
// TODO(M3-Win Wave 3): Populate full AudioMixerEngine + RustAudioSyncBridge telemetry projection.

// Hard host-slot invariant shared with ui-gpui/src/live/audio.rs:
// hosts[0] = Windows (bit 0 = 1u), hosts[1] = Mac (bit 1 = 2u).
inline constexpr size_t kWindowsHostIndex = 0u;
inline constexpr size_t kMacHostIndex = 1u;
inline constexpr uint32_t kWindowsHostBit = 1u << kWindowsHostIndex;
inline constexpr uint32_t kMacHostBit = 1u << kMacHostIndex;
inline constexpr size_t kMaxAudioTracksPerList = 30u;

struct AudioTrackDto
{
    uint32_t id{ 0u };
    std::string stableKey;
    std::string name;
    std::string icon;
    uint32_t volume{ 0u };
    bool muted{ false };
    uint32_t bits{ 0u }; // bitmask of kWindowsHostBit | kMacHostBit (0..3)
    bool active{ false };
    std::vector<uint32_t> effective;
    std::string hint;
};

struct AudioSyncTelemetryDto
{
    std::string backend;      // "rustSyncV3" | "legacy"
    std::string mode;         // "bypass" | "solo" | "sync"
    std::string codec;        // "pcm16" | "opus" | "idle"
    bool secure{ false };
    bool clockSynced{ false };
    int64_t clockOffsetUs{ 0 };
    int32_t syncErrorUs{ 0 };
    std::string calibration;  // "idle" | "running" | "ok:+12.4ms" | "failed"
};

struct AudioStateDto
{
    std::array<std::optional<AudioTrackDto>, 2> hosts; // [0] = Windows, [1] = Mac
    std::vector<AudioTrackDto> outputs;
    std::vector<AudioTrackDto> inputs;
    bool dial{ false };
    bool visible{ true };
    bool aec{ false };
    bool processing{ false };
    bool keys{ false };
    bool tap{ false };
    std::string bridge;
    AudioTrackDto master;
    std::optional<AudioSyncTelemetryDto> sync;
};

// Mirrors ui-gpui/src/live/audio.rs Mixer::valid() invariant:
// every host/output/input Track.id must be non-zero and globally unique; bits <= 3; volume <= 100.
inline bool ValidateAudioTrackUniqueness(const AudioStateDto& state)
{
    if (state.outputs.size() > kMaxAudioTracksPerList || state.inputs.size() > kMaxAudioTracksPerList)
    {
        return false;
    }
    std::unordered_set<uint32_t> ids;
    auto check = [&ids](const AudioTrackDto& t) -> bool {
        return t.id != 0u && ids.insert(t.id).second && t.bits <= (kWindowsHostBit | kMacHostBit) && t.volume <= 100u;
    };
    for (const auto& h : state.hosts)
    {
        if (h.has_value() && !check(*h))
        {
            return false;
        }
    }
    for (const auto& o : state.outputs)
    {
        if (!check(o))
        {
            return false;
        }
    }
    for (const auto& in : state.inputs)
    {
        if (!check(in))
        {
            return false;
        }
    }
    return true;
}

namespace detail
{

inline void WriteAudioTrack(JsonWriter& w, const AudioTrackDto& t, uint32_t resolvedId)
{
    w.BeginObject();
    w.KeyUint("id", resolvedId);
    w.KeyString("name", t.name);
    w.KeyString("icon", t.icon);
    w.KeyUint("volume", (std::min)(t.volume, 100u));
    w.KeyBool("muted", t.muted);
    w.KeyUint("bits", t.bits & (kWindowsHostBit | kMacHostBit));
    w.KeyBool("active", t.active);
    w.Key("effective");
    w.BeginArray();
    for (uint32_t v : t.effective)
    {
        w.Uint(v);
    }
    w.EndArray();
    w.KeyString("hint", t.hint);
    w.EndObject();
}

} // namespace detail

inline bool SerializeAudioSection(
    JsonWriter& w,
    const AudioStateDto& state,
    StableIdTable* idTable = nullptr)
{
    auto resolveId = [idTable](const AudioTrackDto& t, uint32_t fallbackId) -> uint32_t {
        if (t.id != 0u) return t.id;
        if (idTable && !t.stableKey.empty())
        {
            uint32_t const interned = idTable->Intern("audio:" + t.stableKey);
            if (interned != 0u) return interned;
        }
        return fallbackId;
    };

    w.BeginObject();
    w.Key("hosts");
    w.BeginArray();
    for (size_t i = 0; i < 2u; ++i)
    {
        if (state.hosts[i].has_value())
        {
            detail::WriteAudioTrack(w, *state.hosts[i], resolveId(*state.hosts[i], static_cast<uint32_t>(i + 1u)));
        }
        else
        {
            w.Null();
        }
    }
    w.EndArray();

    w.Key("outputs");
    w.BeginArray();
    const size_t outLimit = (std::min)(state.outputs.size(), kMaxAudioTracksPerList);
    for (size_t i = 0; i < outLimit; ++i)
    {
        detail::WriteAudioTrack(w, state.outputs[i], resolveId(state.outputs[i], 100u + static_cast<uint32_t>(i)));
    }
    w.EndArray();

    w.Key("inputs");
    w.BeginArray();
    const size_t inLimit = (std::min)(state.inputs.size(), kMaxAudioTracksPerList);
    for (size_t i = 0; i < inLimit; ++i)
    {
        detail::WriteAudioTrack(w, state.inputs[i], resolveId(state.inputs[i], 200u + static_cast<uint32_t>(i)));
    }
    w.EndArray();

    w.KeyBool("dial", state.dial);
    w.KeyBool("visible", state.visible);
    w.KeyBool("aec", state.aec);
    w.KeyBool("processing", state.processing);
    w.KeyBool("keys", state.keys);
    w.KeyBool("tap", state.tap);
    w.KeyString("bridge", state.bridge);

    w.Key("master");
    detail::WriteAudioTrack(w, state.master, state.master.id);

    if (state.sync.has_value())
    {
        const auto& s = *state.sync;
        w.Key("sync");
        w.BeginObject();
        w.KeyString("backend", s.backend);
        w.KeyString("mode", s.mode);
        w.KeyString("codec", s.codec);
        w.KeyBool("secure", s.secure);
        w.KeyBool("clockSynced", s.clockSynced);
        w.KeyInt("clockOffsetUs", s.clockOffsetUs);
        w.KeyInt("syncErrorUs", s.syncErrorUs);
        w.KeyString("calibration", s.calibration);
        w.EndObject();
    }

    w.EndObject();
    return state.outputs.size() > kMaxAudioTracksPerList || state.inputs.size() > kMaxAudioTracksPerList;
}

class AudioBridge
{
public:
    static bool IsAudioCommand(std::string_view op) noexcept
    {
        return op.rfind("audio.", 0) == 0;
    }

    bool TryDispatchAudioCommand(const CommandJson& cmd, IHostBackend& backend) const
    {
        if (!IsAudioCommand(cmd.op))
        {
            return false;
        }
        // TODO(M3-Win Wave 3): Route audio.* commands to AppState AudioMixerEngine / RustAudioSyncBridge.
        return backend.DispatchAudioCommand(cmd);
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindSection(
        const AudioStateDto& state,
        StableIdTable* idTable = nullptr) const
    {
        return [&state, idTable](JsonWriter& w, SnapshotTrimLevel) {
            return SerializeAudioSection(w, state, idTable);
        };
    }
};

} // namespace MiDisplay::GpuiIpc
