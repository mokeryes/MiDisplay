#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

// M2 skeleton for G7 display arrangement.
// TODO(M3-Win Wave 1): Populate 12.0 mm edge/centerline snapping, overlap rejection ("layoutDenied"),
// and single-step undo stack in ArrangementBridge.

inline constexpr double kArrangementSnapThresholdMm = 12.0;

struct LayoutTileDto
{
    uint32_t id{ 0u };
    std::string stableKey;
    std::string name;
    uint32_t host{ 0u }; // 0 = Windows, 1 = Mac
    int32_t x{ 0 };
    int32_t y{ 0 };
    int32_t w{ 1 };
    int32_t h{ 1 };
};

struct ArrangementStateDto
{
    std::vector<LayoutTileDto> tiles;
    bool warp{ false };
    bool recommended{ false };
    bool active{ false };
    bool initiator{ false };
    bool available{ false };
    bool undo{ false };
};

inline std::pair<int16_t, int16_t> UnpackLayoutMoveDelta(uint32_t packed) noexcept
{
    int16_t const dx = static_cast<int16_t>((packed >> 16) & 0xFFFFu);
    int16_t const dy = static_cast<int16_t>(packed & 0xFFFFu);
    return { dx, dy };
}

inline bool SerializeArrangementSection(
    JsonWriter& w,
    const ArrangementStateDto& state,
    StableIdTable* idTable = nullptr)
{
    w.BeginObject();
    w.Key("tiles");
    w.BeginArray();
    const size_t limit = (std::min)(state.tiles.size(), size_t(32u));
    for (size_t i = 0; i < limit; ++i)
    {
        const auto& t = state.tiles[i];
        uint32_t id = t.id;
        if (id == 0u && idTable && !t.stableKey.empty())
        {
            id = idTable->Intern("tile:" + t.stableKey);
        }
        if (id == 0u)
        {
            id = static_cast<uint32_t>(i + 1u);
        }
        w.BeginObject();
        w.KeyUint("id", id);
        w.KeyString("name", t.name);
        w.KeyUint("host", (std::min)(t.host, 1u));
        w.KeyInt("x", std::clamp(t.x, -1000000, 1000000));
        w.KeyInt("y", std::clamp(t.y, -1000000, 1000000));
        w.KeyInt("w", std::clamp(t.w, 1, 100000));
        w.KeyInt("h", std::clamp(t.h, 1, 100000));
        w.EndObject();
    }
    w.EndArray();
    w.KeyBool("warp", state.warp);
    w.KeyBool("recommended", state.recommended);
    w.KeyBool("active", state.active);
    w.KeyBool("initiator", state.initiator);
    w.KeyBool("available", state.available);
    w.KeyBool("undo", state.undo);
    w.EndObject();
    return state.tiles.size() > 32u;
}

class ArrangementBridge
{
public:
    static bool IsArrangementCommand(std::string_view op) noexcept
    {
        return op.rfind("layout.", 0) == 0;
    }

    bool TryDispatchArrangementCommand(const CommandJson& cmd, IHostBackend& backend) const
    {
        if (!IsArrangementCommand(cmd.op))
        {
            return false;
        }
        // TODO(M3-Win Wave 1): Enforce 12mm snap, overlap check ("layoutDenied"), and undo stack before commit.
        return backend.DispatchArrangementCommand(cmd);
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindSection(
        const ArrangementStateDto& state,
        StableIdTable* idTable = nullptr) const
    {
        return [&state, idTable](JsonWriter& w, SnapshotTrimLevel) {
            return SerializeArrangementSection(w, state, idTable);
        };
    }
};

} // namespace MiDisplay::GpuiIpc
