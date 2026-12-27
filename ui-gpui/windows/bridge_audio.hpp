#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

// Hard host-slot invariant shared with ui-gpui/src/live/audio.rs:
// hosts[0] = Windows (bit 0 = 1u), hosts[1] = Mac / peer (bit 1 = 2u).
inline constexpr size_t kWindowsHostIndex = 0u;
inline constexpr size_t kMacHostIndex = 1u;
inline constexpr uint32_t kWindowsHostBit = 1u << kWindowsHostIndex;
inline constexpr uint32_t kMacHostBit = 1u << kMacHostIndex;
inline constexpr size_t kMaxAudioTracksPerList = 30u;
inline constexpr size_t kMaxAudioTrackNameCodePoints = 100u;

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
    std::optional<bool> local{};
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
    std::string hint{};
};

struct AudioStateDto
{
    std::array<std::optional<AudioTrackDto>, 2> hosts; // [0] = Windows, [1] = Mac / peer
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
    uint32_t micLevelPermille{ 0u };
    std::string micHint{};
};

// Pure C++20 host audio snapshot inputs (zero <windows.h> dependency).
struct AudioHostInput
{
    std::string hostId;
    std::string name;
    std::string osLabel;
    bool isLocal{ false };
    bool isWindows{ false };
    uint32_t volume{ 0u };
    bool muted{ false };
    bool receivesActiveMic{ false };
    std::string captureUnavailableHint;
};

struct AudioOutputInput
{
    std::string globalId;
    std::string displayName;
    std::string kind; // "headphones" | "displaySpeaker" | "builtInSpeaker" | "speaker"
    bool online{ false };
    uint32_t volume{ 0u };
    bool muted{ false };
    bool focused{ false };
    bool suspendedByDisconnect{ false };
    std::string hostShortName;
    std::vector<std::string> routedHostIds;
    std::vector<std::pair<std::string, uint32_t>> effectiveVolumeByHostId;
    std::optional<bool> local{};
};

struct AudioMicInput
{
    std::string globalId;
    std::string displayName;
    bool online{ false };
    std::string hostShortName;
    uint32_t volume{ 70u };
    bool muted{ false };
};

struct AudioSyncInput
{
    std::string backend;      // "rustSyncV3" | "legacy"
    std::string mode;         // "bypass" | "solo" | "sync"
    std::string codec;        // "pcm16" | "opus" | "idle"
    bool secure{ false };
    bool clockSynced{ false };
    int64_t clockOffsetUs{ 0 };
    int32_t syncErrorUs{ 0 };
    std::string calibration;  // "idle" | "running" | "ok:+12.4ms" | "failed"
    std::string hint{};
};

struct AudioHostSnapshot
{
    int routerViewMode{ 1 }; // 0 = Tape, 1 = Matrix, 2 = Dial (Tape -> Matrix lossless mapping)
    bool showInPanel{ true };
    bool autoSpeakerAec{ false };
    bool aecCurrentlyActive{ false };
    bool captureVolumeKeys{ false };
    bool volumeHookRunning{ false };
    std::string virtualMicDeviceName;
    std::string masterTitle;
    uint32_t masterVolume{ 0u };
    bool masterMuted{ false };
    std::string activeMicGlobalId;
    uint32_t micVolume{ 0u };
    bool micMuted{ false };
    std::vector<AudioHostInput> hosts;
    std::vector<AudioOutputInput> outputs;
    std::vector<AudioMicInput> inputs;
    std::optional<AudioSyncInput> sync;
    std::string focusedMicGlobalId{};
    uint32_t micLevelPermille{ 0u };
    std::string micHint{};
};

// Pure C++20 audio command sink decoupling AudioController from Win32 AudioMixerEngine / RustAudioSyncBridge.
struct IAudioBackend
{
    virtual ~IAudioBackend() = default;

    virtual bool SetDialMode(bool dial) = 0;
    virtual bool SetAutoSpeakerAec(bool enabled) = 0;
    virtual bool SetCaptureVolumeKeys(bool enabled) = 0;
    virtual bool SetShowAudioMixerInPanel(bool visible) = 0;
    virtual bool RescanAudioDevices() = 0;
    virtual bool StartAcousticChirpCalibration(std::optional<std::string> outputGlobalId) = 0;
    virtual bool DisconnectAllOutputRoutes(std::string const& outputGlobalId) = 0;
    virtual bool ToggleMasterMute() = 0;
    virtual bool FocusOutput(std::string const& outputGlobalId) = 0;
    virtual bool FocusMic(std::string const& micGlobalId)
    {
        (void)micGlobalId;
        return true;
    }
    virtual bool SelectActiveMic(std::string const& micGlobalId) = 0;
    virtual bool ToggleOutputHostRoute(std::string const& outputGlobalId, std::string const& hostId) = 0;
    virtual bool EnableOutputHostRoute(
        std::string const& outputGlobalId,
        std::string const& hostId,
        bool unmuteHostIfMuted) = 0;
    virtual bool ToggleMicReceiver(std::string const& micGlobalId, std::string const& hostId) = 0;
    virtual bool SetHostVolume(std::string const& hostId, uint32_t volume) = 0;
    virtual bool ToggleHostMute(std::string const& hostId) = 0;
    virtual bool SetOutputVolume(std::string const& outputGlobalId, uint32_t volume) = 0;
    virtual bool ToggleOutputMute(std::string const& outputGlobalId) = 0;
    virtual bool SetActiveMicVolume(std::string const& micGlobalId, uint32_t volume) = 0;
    virtual bool ToggleActiveMicMute(std::string const& micGlobalId) = 0;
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

namespace audio_detail
{

inline std::string TruncateUtf8CodePoints(std::string_view src, size_t maxCodePoints)
{
    std::string out;
    out.reserve((std::min)(src.size(), maxCodePoints * 4u));
    size_t i = 0u;
    size_t count = 0u;
    const size_t n = src.size();
    while (i < n && count < maxCodePoints)
    {
        unsigned char const b0 = static_cast<unsigned char>(src[i]);
        size_t seqLen = 1u;
        if (b0 < 0x80u)
        {
            seqLen = 1u;
        }
        else if ((b0 & 0xE0u) == 0xC0u && i + 1u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            uint32_t const cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp >= 0x80u)
            {
                seqLen = 2u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF0u) == 0xE0u && i + 2u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            uint32_t const cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu))
            {
                seqLen = 3u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF8u) == 0xF0u && i + 3u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 3u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            unsigned char const b3 = static_cast<unsigned char>(src[i + 3u]);
            uint32_t const cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu)
            {
                seqLen = 4u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else
        {
            out.append("\xEF\xBF\xBD");
            ++i;
            ++count;
            continue;
        }
        out.append(src.data() + i, seqLen);
        i += seqLen;
        ++count;
    }
    return out;
}

inline std::string MapOutputKindIcon(std::string_view kind)
{
    if (kind == "headphones")
    {
        return "ear";
    }
    if (kind == "displaySpeaker")
    {
        return "monitor";
    }
    if (kind == "builtInSpeaker")
    {
        return "laptop";
    }
    return "speaker";
}

inline uint32_t LookupEffectiveVolume(
    const std::vector<std::pair<std::string, uint32_t>>& entries,
    std::string_view hostId) noexcept
{
    for (const auto& [entryHostId, vol] : entries)
    {
        if (entryHostId == hostId)
        {
            return (std::min)(vol, 100u);
        }
    }
    return 0u;
}

inline bool ContainsHostId(const std::vector<std::string>& routedHostIds, std::string_view hostId) noexcept
{
    for (const auto& id : routedHostIds)
    {
        if (id == hostId)
        {
            return true;
        }
    }
    return false;
}

} // namespace audio_detail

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
    if (t.local.has_value())
    {
        w.KeyBool("local", *t.local);
    }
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
    w.KeyFixedPermille("micLevel", state.micLevelPermille);
    w.KeyString("micHint", state.micHint);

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
        w.KeyString("hint", s.hint);
        w.EndObject();
    }

    w.EndObject();
    return state.outputs.size() > kMaxAudioTracksPerList || state.inputs.size() > kMaxAudioTracksPerList;
}

// Projects Win32-free AudioHostSnapshot into GPUI AudioStateDto (enforcing Windows=slot 0 / Mac=slot 1
// and globally unique non-zero track IDs) and dispatches all 13 audio.* commands with Audio.swift parity.
class AudioController
{
public:
    AudioStateDto BuildState(const AudioHostSnapshot& in, StableIdTable& ids)
    {
        ResetLookupMaps();
        activeMicGlobalId_ = in.activeMicGlobalId;

        AudioStateDto dto{};
        dto.dial = (in.routerViewMode == 2);
        dto.visible = in.showInPanel;
        dto.aec = in.autoSpeakerAec;
        dto.processing = in.aecCurrentlyActive;
        dto.keys = in.captureVolumeKeys;
        dto.tap = in.captureVolumeKeys && in.volumeHookRunning;
        dto.bridge = in.virtualMicDeviceName;

        dto.master.id = 0u;
        dto.master.name = in.masterTitle;
        dto.master.icon = "sound";
        dto.master.volume = (std::min)(in.masterVolume, 100u);
        dto.master.muted = in.masterMuted;
        dto.master.bits = 0u;
        dto.master.active = false;

        // Hard host-slot invariant: hosts[0] = local Windows host, hosts[1] = peer (Mac or remote Windows).
        std::array<const AudioHostInput*, 2> slotHosts{ nullptr, nullptr };
        std::optional<size_t> winIdx;
        std::optional<size_t> peerIdx;
        for (size_t i = 0u; i < in.hosts.size(); ++i)
        {
            const auto& h = in.hosts[i];
            if (h.hostId.empty())
            {
                continue;
            }
            if (!winIdx.has_value() && h.isLocal && h.isWindows)
            {
                winIdx = i;
            }
            else if (!peerIdx.has_value() && !h.isLocal)
            {
                peerIdx = i;
            }
        }
        // Keep a lone non-Windows host in hosts[kMacHostIndex] instead of mis-slotting it at index 0.
        if (!peerIdx.has_value())
        {
            for (size_t i = 0u; i < in.hosts.size(); ++i)
            {
                if (in.hosts[i].hostId.empty() || (winIdx.has_value() && *winIdx == i))
                {
                    continue;
                }
                if (!in.hosts[i].isWindows)
                {
                    peerIdx = i;
                    break;
                }
            }
        }
        if (winIdx.has_value())
        {
            slotHosts[kWindowsHostIndex] = &in.hosts[*winIdx];
        }
        if (peerIdx.has_value())
        {
            slotHosts[kMacHostIndex] = &in.hosts[*peerIdx];
        }

        std::unordered_set<uint32_t> usedTrackIds;
        std::unordered_set<std::string> usedHostIds;
        uint32_t micReceiversBits = 0u;
        for (size_t i = 0u; i < 2u; ++i)
        {
            const AudioHostInput* h = slotHosts[i];
            if (!h)
            {
                continue;
            }
            if (!usedHostIds.insert(h->hostId).second)
            {
                slotHosts[i] = nullptr;
                continue;
            }
            uint32_t const trackId = ids.Intern("audio:h:" + h->hostId);
            if (trackId == 0u || !usedTrackIds.insert(trackId).second)
            {
                slotHosts[i] = nullptr;
                continue;
            }
            uint32_t const slotBit = 1u << i;
            if (h->receivesActiveMic)
            {
                micReceiversBits |= slotBit;
            }

            AudioTrackDto track{};
            track.id = trackId;
            track.stableKey = "h/" + h->hostId;
            track.name = h->name;
            track.icon = (i == kWindowsHostIndex) ? "win" : (h->isWindows ? "win" : "mac");
            track.volume = (std::min)(h->volume, 100u);
            track.muted = h->muted;
            track.bits = 0u;
            track.active = false;
            track.hint = !h->captureUnavailableHint.empty() ? h->captureUnavailableHint : h->osLabel;
            dto.hosts[i] = std::move(track);

            hostById_.emplace(trackId, CachedHost{ h->hostId, slotBit, h->muted, h->receivesActiveMic });
        }

        std::unordered_set<std::string> usedOutputIds;
        for (const auto& o : in.outputs)
        {
            if (dto.outputs.size() >= kMaxAudioTracksPerList)
            {
                break;
            }
            if (!o.online || o.globalId.empty() || !usedOutputIds.insert(o.globalId).second)
            {
                continue;
            }
            uint32_t const trackId = ids.Intern("audio:o:" + o.globalId);
            if (trackId == 0u || !usedTrackIds.insert(trackId).second)
            {
                continue;
            }

            AudioTrackDto track{};
            track.id = trackId;
            track.stableKey = "o/" + o.globalId;
            track.name = audio_detail::TruncateUtf8CodePoints(o.displayName, kMaxAudioTrackNameCodePoints);
            track.icon = audio_detail::MapOutputKindIcon(o.kind);
            track.volume = (std::min)(o.volume, 100u);
            track.muted = o.muted;
            track.active = o.focused;
            track.local = o.local;
            track.hint = (o.suspendedByDisconnect && o.kind == "headphones")
                ? "耳机断连保护"
                : o.hostShortName;

            CachedOutput cached{};
            cached.globalId = o.globalId;
            track.effective.reserve(2u);
            for (size_t i = 0u; i < 2u; ++i)
            {
                const AudioHostInput* h = slotHosts[i];
                if (h && audio_detail::ContainsHostId(o.routedHostIds, h->hostId))
                {
                    track.bits |= (1u << i);
                    cached.routedHostIds.insert(h->hostId);
                }
                track.effective.push_back(
                    h ? audio_detail::LookupEffectiveVolume(o.effectiveVolumeByHostId, h->hostId) : 0u);
            }
            cached.bits = track.bits;

            dto.outputs.push_back(std::move(track));
            outputById_.emplace(trackId, std::move(cached));
        }

        std::unordered_set<std::string> usedMicIds;
        std::optional<size_t> focusedMicIdx;
        std::optional<size_t> activeRoutingMicIdx;
        for (const auto& m : in.inputs)
        {
            if (dto.inputs.size() >= kMaxAudioTracksPerList)
            {
                break;
            }
            if (!m.online || m.globalId.empty() || !usedMicIds.insert(m.globalId).second)
            {
                continue;
            }
            uint32_t const trackId = ids.Intern("audio:m:" + m.globalId);
            if (trackId == 0u || !usedTrackIds.insert(trackId).second)
            {
                continue;
            }

            size_t const idx = dto.inputs.size();
            bool const isActiveRouting = (!in.activeMicGlobalId.empty() && m.globalId == in.activeMicGlobalId);
            if (!in.focusedMicGlobalId.empty() && m.globalId == in.focusedMicGlobalId)
            {
                focusedMicIdx = idx;
            }
            if (isActiveRouting)
            {
                activeRoutingMicIdx = idx;
            }

            AudioTrackDto track{};
            track.id = trackId;
            track.stableKey = "m/" + m.globalId;
            track.name = audio_detail::TruncateUtf8CodePoints(m.displayName, kMaxAudioTrackNameCodePoints);
            track.icon = "mic";
            track.volume = (std::min)(m.volume, 100u);
            track.muted = m.muted;
            track.bits = isActiveRouting ? micReceiversBits : 0u;
            track.active = false;
            track.hint = m.hostShortName;

            dto.inputs.push_back(std::move(track));
            micById_.emplace(trackId, m.globalId);
        }

        if (!dto.inputs.empty())
        {
            size_t const resolvedFocusIdx = focusedMicIdx.has_value()
                ? *focusedMicIdx
                : (activeRoutingMicIdx.has_value() ? *activeRoutingMicIdx : 0u);
            dto.inputs[resolvedFocusIdx].active = true;
        }

        bool hasActiveUnmutedMic = false;
        for (const auto& t : dto.inputs)
        {
            if (t.bits > 0u && !t.muted)
            {
                hasActiveUnmutedMic = true;
                break;
            }
        }
        dto.micLevelPermille = hasActiveUnmutedMic ? (std::min)(in.micLevelPermille, 1000u) : 0u;
        dto.micHint = in.micHint;

        if (in.sync.has_value())
        {
            const auto& s = *in.sync;
            dto.sync = AudioSyncTelemetryDto{
                s.backend,
                s.mode,
                s.codec,
                s.secure,
                s.clockSynced,
                s.clockOffsetUs,
                s.syncErrorUs,
                s.calibration,
                s.hint,
            };
        }

        return dto;
    }

    std::string HandleCommand(const CommandJson& cmd, IAudioBackend& backend)
    {
        if (cmd.op == "audio.dial")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetDialMode(cmd.value == 1u) ? "ok" : "denied";
        }
        if (cmd.op == "audio.aec")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetAutoSpeakerAec(cmd.value == 1u) ? "ok" : "denied";
        }
        if (cmd.op == "audio.keys")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetCaptureVolumeKeys(cmd.value == 1u) ? "ok" : "denied";
        }
        if (cmd.op == "audio.show")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetShowAudioMixerInPanel(cmd.value == 1u) ? "ok" : "denied";
        }
        if (cmd.op == "audio.rescan")
        {
            if (cmd.value != 0u) return "denied";
            return backend.RescanAudioDevices() ? "ok" : "denied";
        }
        if (cmd.op == "audio.calibrate")
        {
            if (cmd.value != 0u) return "denied";
            if (cmd.key == 0u)
            {
                return backend.StartAcousticChirpCalibration(std::nullopt) ? "ok" : "denied";
            }
            auto outIt = outputById_.find(cmd.key);
            if (outIt == outputById_.end())
            {
                return "denied";
            }
            return backend.StartAcousticChirpCalibration(outIt->second.globalId) ? "ok" : "denied";
        }
        if (cmd.op == "audio.disconnect")
        {
            auto outIt = outputById_.find(cmd.key);
            if (outIt == outputById_.end() || outIt->second.bits == 0u)
            {
                return "denied";
            }
            if (!backend.DisconnectAllOutputRoutes(outIt->second.globalId))
            {
                return "denied";
            }
            outIt->second.bits = 0u;
            outIt->second.routedHostIds.clear();
            return "ok";
        }
        if (cmd.op == "audio.master")
        {
            return backend.ToggleMasterMute() ? "ok" : "denied";
        }
        if (cmd.op == "audio.focus")
        {
            if (auto outIt = outputById_.find(cmd.key); outIt != outputById_.end())
            {
                return backend.FocusOutput(outIt->second.globalId) ? "ok" : "denied";
            }
            if (auto micIt = micById_.find(cmd.key); micIt != micById_.end())
            {
                return backend.FocusMic(micIt->second) ? "ok" : "denied";
            }
            return "denied";
        }
        if (cmd.op == "audio.route" || cmd.op == "audio.enable")
        {
            auto hostIt = hostById_.find(cmd.value);
            if (hostIt == hostById_.end())
            {
                return "denied";
            }
            CachedHost& host = hostIt->second;
            if (auto outIt = outputById_.find(cmd.key); outIt != outputById_.end())
            {
                CachedOutput& out = outIt->second;
                if (cmd.op == "audio.enable")
                {
                    bool const unmuteHostIfMuted = host.muted;
                    if (!backend.EnableOutputHostRoute(out.globalId, host.hostId, unmuteHostIfMuted))
                    {
                        return "denied";
                    }
                    (void)backend.FocusOutput(out.globalId);
                    if (unmuteHostIfMuted)
                    {
                        host.muted = false;
                    }
                    out.bits |= host.slotBit;
                    out.routedHostIds.insert(host.hostId);
                    return "ok";
                }
                if (!backend.ToggleOutputHostRoute(out.globalId, host.hostId))
                {
                    return "denied";
                }
                (void)backend.FocusOutput(out.globalId);
                if ((out.bits & host.slotBit) != 0u)
                {
                    out.bits &= ~host.slotBit;
                    out.routedHostIds.erase(host.hostId);
                }
                else
                {
                    out.bits |= host.slotBit;
                    out.routedHostIds.insert(host.hostId);
                }
                return "ok";
            }
            if (auto micIt = micById_.find(cmd.key); micIt != micById_.end())
            {
                if (!backend.ToggleMicReceiver(micIt->second, host.hostId))
                {
                    return "denied";
                }
                host.receivesActiveMic = !host.receivesActiveMic;
                return "ok";
            }
            return "denied";
        }
        if (cmd.op == "audio.volume" || cmd.op == "audio.mute")
        {
            if (cmd.value > 100u)
            {
                return "denied";
            }
            bool const isMute = (cmd.op == "audio.mute");
            if (auto hostIt = hostById_.find(cmd.key); hostIt != hostById_.end())
            {
                CachedHost& host = hostIt->second;
                if (isMute)
                {
                    if (!backend.ToggleHostMute(host.hostId))
                    {
                        return "denied";
                    }
                    host.muted = !host.muted;
                    return "ok";
                }
                return backend.SetHostVolume(host.hostId, cmd.value) ? "ok" : "denied";
            }
            if (auto outIt = outputById_.find(cmd.key); outIt != outputById_.end())
            {
                if (isMute)
                {
                    return backend.ToggleOutputMute(outIt->second.globalId) ? "ok" : "denied";
                }
                return backend.SetOutputVolume(outIt->second.globalId, cmd.value) ? "ok" : "denied";
            }
            if (auto micIt = micById_.find(cmd.key); micIt != micById_.end())
            {
                if (isMute)
                {
                    return backend.ToggleActiveMicMute(micIt->second) ? "ok" : "denied";
                }
                return backend.SetActiveMicVolume(micIt->second, cmd.value) ? "ok" : "denied";
            }
            return "denied";
        }
        return "denied";
    }

    const std::string& ActiveMicGlobalId() const noexcept { return activeMicGlobalId_; }

    void Reset()
    {
        ResetLookupMaps();
        activeMicGlobalId_.clear();
    }

private:
    struct CachedHost
    {
        std::string hostId;
        uint32_t slotBit{ 0u };
        bool muted{ false };
        bool receivesActiveMic{ false };
    };

    struct CachedOutput
    {
        std::string globalId;
        uint32_t bits{ 0u };
        std::unordered_set<std::string> routedHostIds;
    };

    void ResetLookupMaps()
    {
        hostById_.clear();
        outputById_.clear();
        micById_.clear();
    }

    std::unordered_map<uint32_t, CachedHost> hostById_;
    std::unordered_map<uint32_t, CachedOutput> outputById_;
    std::unordered_map<uint32_t, std::string> micById_;
    std::string activeMicGlobalId_;
};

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
