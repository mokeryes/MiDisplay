#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MiDisplay::GpuiIpc
{

// M2 skeleton for G8 preferences, Windows brightness hotkeys, and rust-core engine diagnostics.
// TODO(M3-Win Wave 3): Populate full Config/UpdateChecker/AppLogger/MdCoreSnapshotPod projection.

struct PreferenceTargetDto
{
    uint32_t id{ 0u };
    std::string label;
};

struct PreferenceLevelDto
{
    std::string label;
    uint32_t value{ 0u };
    bool volume{ false };
    bool muted{ false };
};

struct PreferenceBannerDto
{
    uint32_t kind{ 0u };
    std::string title;
    std::string detail;
    uint32_t page{ 0u };
    uint32_t screen{ 0u };
};

struct EngineDiagnosticsDto
{
    std::string abiVersion;       // e.g. "1.0 (0x00010000)"
    std::string audioBackend;     // "rustSyncV3" | "legacy"
    std::string kvmBackend;       // "rustCoreV3" | "legacy"
    std::string transferBackend;  // "rustCoreV3" | "legacy"
    std::string transferProtocol; // "v3-blake3-lz4" | "v2-legacy"
    uint32_t kvmPollingHz{ 0u };
    int32_t peerRttUs{ -1 };
};

struct PreferencesStateDto
{
    bool login{ false };
    bool dock{ false };
    bool brightness{ false };
    bool debug{ false };
    bool hud{ true };
    bool files{ true };
    bool devices{ true };
    bool approval{ false };
    std::string loginError;
    bool access{ false };
    bool bluetooth{ false };
    std::string network;
    bool tap{ false };
    std::string version;
    std::string update;
    std::string action;
    std::string size;
    std::string feedback;
    std::vector<PreferenceTargetDto> targets;
    uint32_t selected{ 0u };
    std::string brightnessUpKey;
    std::string brightnessDownKey;
    std::optional<PreferenceLevelDto> level;
    std::optional<PreferenceBannerDto> banner;
    std::optional<EngineDiagnosticsDto> engine;
};

inline bool SerializePreferencesSection(JsonWriter& w, const PreferencesStateDto& p)
{
    w.BeginObject();
    w.KeyBool("login", p.login);
    w.KeyBool("dock", p.dock);
    w.KeyBool("brightness", p.brightness);
    w.KeyBool("debug", p.debug);
    w.KeyBool("hud", p.hud);
    w.KeyBool("files", p.files);
    w.KeyBool("devices", p.devices);
    w.KeyBool("approval", p.approval);
    w.KeyString("loginError", p.loginError);
    w.KeyBool("access", p.access);
    w.KeyBool("bluetooth", p.bluetooth);
    w.KeyString("network", p.network);
    w.KeyBool("tap", p.tap);
    w.KeyString("version", p.version);
    w.KeyString("update", p.update);
    w.KeyString("action", p.action);
    w.KeyString("size", p.size);
    w.KeyString("feedback", p.feedback);

    w.Key("targets");
    w.BeginArray();
    for (const auto& t : p.targets)
    {
        w.BeginObject();
        w.KeyUint("id", t.id);
        w.KeyString("label", t.label);
        w.EndObject();
    }
    w.EndArray();

    w.KeyUint("selected", p.selected);
    w.KeyString("brightnessUpKey", p.brightnessUpKey);
    w.KeyString("brightnessDownKey", p.brightnessDownKey);

    if (p.level.has_value())
    {
        w.Key("level");
        w.BeginObject();
        w.KeyString("label", p.level->label);
        w.KeyUint("value", p.level->value);
        w.KeyBool("volume", p.level->volume);
        w.KeyBool("muted", p.level->muted);
        w.EndObject();
    }

    if (p.banner.has_value())
    {
        w.Key("banner");
        w.BeginObject();
        w.KeyUint("kind", p.banner->kind);
        w.KeyString("title", p.banner->title);
        w.KeyString("detail", p.banner->detail);
        w.KeyUint("page", p.banner->page);
        w.KeyUint("screen", p.banner->screen);
        w.EndObject();
    }

    if (p.engine.has_value())
    {
        const auto& e = *p.engine;
        w.Key("engine");
        w.BeginObject();
        w.KeyString("abiVersion", e.abiVersion);
        w.KeyString("audioBackend", e.audioBackend);
        w.KeyString("kvmBackend", e.kvmBackend);
        w.KeyString("transferBackend", e.transferBackend);
        w.KeyString("transferProtocol", e.transferProtocol);
        w.KeyUint("kvmPollingHz", e.kvmPollingHz);
        w.KeyInt("peerRttUs", e.peerRttUs);
        w.EndObject();
    }

    w.EndObject();
    return false;
}

class PreferencesBridge
{
public:
    static bool IsPreferencesCommand(std::string_view op) noexcept
    {
        return op.rfind("pref.", 0) == 0;
    }

    bool TryDispatchPreferencesCommand(const CommandJson& cmd, IHostBackend& backend) const
    {
        if (!IsPreferencesCommand(cmd.op))
        {
            return false;
        }
        // TODO(M3-Win Wave 3): Route pref.* commands (startup, brightness hotkeys, logs, updates).
        return backend.DispatchPreferencesCommand(cmd);
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindSection(const PreferencesStateDto& state) const
    {
        return [&state](JsonWriter& w, SnapshotTrimLevel) {
            return SerializePreferencesSection(w, state);
        };
    }
};

} // namespace MiDisplay::GpuiIpc
