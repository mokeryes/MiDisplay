#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

inline constexpr double kArrangementSnapThresholdMm = 12.0;
inline constexpr double kArrangementOverlapEpsilonMm = 0.01;
inline constexpr size_t kMaxArrangementTiles = 32u;
inline constexpr size_t kMaxArrangementNameCodePoints = 64u;
inline constexpr double kMaxArrangementCoordMm = 1000000.0;
inline constexpr double kMaxArrangementExtentMm = 100000.0;
inline constexpr size_t kMaxTopologyMonitors = 32u;
inline constexpr size_t kMaxTopologyPortsPerMonitor = 8u;
inline constexpr size_t kMaxTopologyHosts = 4u;
inline constexpr size_t kMaxTopologyLabelCodePoints = 32u;
inline constexpr size_t kMaxTopologyPnpCodePoints = 16u;
inline constexpr uint32_t kTopologyUnwireHostValue = 0xFFFFu;

struct TopoPortDto
{
    uint32_t id{ 0u };
    std::string label;
    std::string kind{ "other" }; // "dp" | "hdmi" | "usbc" | "other"
    int32_t host{ -1 };          // -1 = unwired, 0 = Windows, 1 = Mac
    bool confirmed{ false };
    bool active{ false };
    bool detected{ false };
    bool canActivate{ false };

    bool operator==(const TopoPortDto&) const = default;
};

// Keep sub-millimetre coordinates exact across both host adapters. Tile handles
// are independent of topology handles. Never expose endpoint keys to the UI.
using DesktopFrameUm = std::array<int32_t, 4>;

template<typename Monitor, typename Placements>
inline std::optional<DesktopFrameUm> ResolveDesktopFrame(
    Monitor const& monitor, Placements const& placements)
{
    auto const active = std::find_if(monitor.ports.begin(), monitor.ports.end(),
        [](auto const& p) { return p.active; });
    std::optional<DesktopFrameUm> candidate;
    bool ambiguous = false;
    for (auto const& key : monitor.endpointKeys)
    {
        auto const it = placements.find(key);
        if (it == placements.end()) continue;
        auto const& d = it->second;
        if (!(std::abs(d.xMm) <= kMaxArrangementCoordMm && std::abs(d.yMm) <= kMaxArrangementCoordMm &&
            d.widthMm >= 0.001 && d.widthMm <= kMaxArrangementExtentMm &&
            d.heightMm >= 0.001 && d.heightMm <= kMaxArrangementExtentMm)) continue;
        auto um = [](double value) { return static_cast<int32_t>(std::round(value * 1000.)); };
        DesktopFrameUm const rect{um(d.xMm), um(d.yMm), um(d.widthMm), um(d.heightMm)};
        if (active != monitor.ports.end() && active->endpointKey == key) return rect;
        if (candidate && *candidate != rect) ambiguous = true;
        candidate = rect;
    }
    return ambiguous ? std::nullopt : candidate;
}

struct TopoMonitorDto
{
    uint32_t id{ 0u };
    std::string name;
    std::string pnp;
    uint32_t week{ 0u };
    uint32_t year{ 0u };
    uint32_t mmW{ 0u };
    uint32_t mmH{ 0u };
    uint32_t pxW{ 0u };
    uint32_t pxH{ 0u };
    bool portrait{ false };
    bool builtin{ false };
    bool merged{ false };
    bool needsActiveChoice{ false };
    uint32_t suspectGroup{ 0u };
    std::string suspectHint;
    std::vector<TopoPortDto> ports;
    uint32_t hz{ 0 };
    uint32_t displayKey{ 0 };
    bool off{ false };
    bool offline{ false };
    bool activeOnLocal{ false };
    std::string hardwareSwitchKind{ "none" }; // "none" | "smart" | "ddc" | "peerDdc"
    bool needsSmartPairing{ false };
    int32_t remoteLight{ -1 };
    std::optional<DesktopFrameUm> desktopUm;
    bool connectedLocally{ false };

    bool operator==(const TopoMonitorDto&) const = default;
};

struct TopoHostDto
{
    uint32_t id{ 0u }; // 0 = Windows, 1 = Mac
    std::string name;
    bool local{ false };
    bool online{ false };

    bool operator==(const TopoHostDto&) const = default;
};

struct TopologyStateDto
{
    std::vector<TopoMonitorDto> monitors;
    std::vector<TopoHostDto> hosts;
    uint32_t suspectCount{ 0u };
    uint32_t undoMergeId{ 0u };

    bool operator==(const TopologyStateDto&) const = default;
};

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
    std::optional<TopologyStateDto> topology;
};

// Floating-point millimeter placement used for G7 geometry, snapping, overlap rejection, and undo.
struct LayoutPlacementMm
{
    std::string id;
    std::string hostId;
    std::string name;
    uint32_t host{ 0u }; // 0 = Windows, 1 = Mac
    double xMm{ 0.0 };
    double yMm{ 0.0 };
    double widthMm{ 1.0 };
    double heightMm{ 1.0 };

    double MaxX() const noexcept { return xMm + widthMm; }
    double MaxY() const noexcept { return yMm + heightMm; }
    double MidX() const noexcept { return xMm + widthMm * 0.5; }
    double MidY() const noexcept { return yMm + heightMm * 0.5; }

    bool operator==(const LayoutPlacementMm&) const = default;
};

enum class TopologyActivateResult : uint8_t
{
    Ok = 0,
    SwitchUnavailable,
    Protected,
    Denied,
};

struct IArrangementHost
{
    virtual ~IArrangementHost() = default;

    virtual std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const& labels) = 0;
    virtual bool SetLocalSeamWarp(bool enabled) = 0;
    virtual bool StartCalibration() = 0;
    virtual bool FinishCalibration() = 0;
    virtual bool CancelCalibration() = 0;
    virtual bool IsPeerConnected() const = 0;
    virtual std::string LocalHostId() const = 0;
    virtual bool CanStartCalibration() const = 0;
    virtual bool IsCalibrationActive() const = 0;
    virtual bool IsCalibrationInitiator() const = 0;
    virtual bool ApplyAndCommitLayout(
        const std::vector<LayoutPlacementMm>& nextLayout,
        bool applyLocalSystem,
        bool broadcastToPeer) = 0;

    // Physical Topology commands (CONTRACT.md §4): default false so legacy mock hosts remain compatible.
    virtual bool TopologyMerge(uint32_t key, uint32_t value)
    {
        (void)key;
        (void)value;
        return false;
    }
    virtual bool TopologySplit(uint32_t monitorId)
    {
        (void)monitorId;
        return false;
    }
    virtual bool TopologySeparate(uint32_t suspectGroupId)
    {
        (void)suspectGroupId;
        return false;
    }
    virtual bool TopologyWire(uint32_t portId, uint32_t hostValue)
    {
        (void)portId;
        (void)hostValue;
        return false;
    }
    virtual bool TopologyActivate(uint32_t portId, bool& outProtected)
    {
        (void)portId;
        outProtected = false;
        return false;
    }
    virtual TopologyActivateResult TopologyActivateEx(uint32_t portId, uint32_t mode)
    {
        (void)mode;
        bool isProtected = false;
        if (TopologyActivate(portId, isProtected))
        {
            return TopologyActivateResult::Ok;
        }
        return isProtected ? TopologyActivateResult::Protected : TopologyActivateResult::Denied;
    }
    virtual bool TopologyLight(uint32_t monitorId, uint32_t value)
    {
        (void)monitorId;
        (void)value;
        return false;
    }
    virtual bool TopologyPortLabel(uint32_t portId, uint32_t presetCode, std::string_view customText)
    {
        (void)portId;
        (void)presetCode;
        (void)customText;
        return false;
    }
    virtual bool TopologyPortAdd(uint32_t monitorId, uint32_t presetCode)
    {
        (void)monitorId;
        (void)presetCode;
        return false;
    }
    virtual bool TopologyPortRemove(uint32_t portId)
    {
        (void)portId;
        return false;
    }
};

namespace detail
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

inline bool PlacementListMatchesForHost(
    const std::vector<LayoutPlacementMm>& lhs,
    const std::vector<LayoutPlacementMm>& rhs,
    std::string_view hostId)
{
    size_t j = 0u;
    for (size_t i = 0u; i < lhs.size(); ++i)
    {
        if (lhs[i].hostId != hostId)
        {
            continue;
        }
        while (j < rhs.size() && rhs[j].hostId != hostId)
        {
            ++j;
        }
        if (j >= rhs.size() || !(lhs[i] == rhs[j]))
        {
            return false;
        }
        ++j;
    }
    while (j < rhs.size() && rhs[j].hostId != hostId)
    {
        ++j;
    }
    return j == rhs.size();
}

} // namespace detail

inline bool ValidatePlacements(const std::vector<LayoutPlacementMm>& list) noexcept
{
    if (list.size() > kMaxArrangementTiles)
    {
        return false;
    }
    for (const auto& p : list)
    {
        if (!std::isfinite(p.xMm) || !std::isfinite(p.yMm) ||
            !std::isfinite(p.widthMm) || !std::isfinite(p.heightMm))
        {
            return false;
        }
        if (std::abs(p.xMm) > kMaxArrangementCoordMm ||
            std::abs(p.yMm) > kMaxArrangementCoordMm ||
            p.widthMm < 0.0 || p.widthMm > kMaxArrangementExtentMm ||
            p.heightMm < 0.0 || p.heightMm > kMaxArrangementExtentMm)
        {
            return false;
        }
    }
    return true;
}

// Applies (dxMm, dyMm) to list[index] with 12.0 mm edge/centerline snapping against all neighbors.
// Rejects without mutating list if any neighbor overlaps by > overlapEpsilonMm on both axes.
inline bool TryMovePlacementWithSnap(
    std::vector<LayoutPlacementMm>& list,
    size_t index,
    double dxMm,
    double dyMm,
    double snapThresholdMm = kArrangementSnapThresholdMm,
    double overlapEpsilonMm = kArrangementOverlapEpsilonMm) noexcept
{
    if (index >= list.size() ||
        !std::isfinite(dxMm) || !std::isfinite(dyMm) ||
        !std::isfinite(snapThresholdMm) || !std::isfinite(overlapEpsilonMm) ||
        snapThresholdMm < 0.0 || overlapEpsilonMm < 0.0 ||
        !ValidatePlacements(list))
    {
        return false;
    }

    LayoutPlacementMm d = list[index];
    d.xMm += dxMm;
    d.yMm += dyMm;
    if (!std::isfinite(d.xMm) || !std::isfinite(d.yMm))
    {
        return false;
    }

    double bestDx = snapThresholdMm;
    double bestDy = snapThresholdMm;
    double snappedX = d.xMm;
    double snappedY = d.yMm;

    for (size_t i = 0u; i < list.size(); ++i)
    {
        if (i == index)
        {
            continue;
        }
        const auto& n = list[i];
        const double xCandidates[5] = {
            n.MaxX(),
            n.xMm - d.widthMm,
            n.xMm,
            n.MaxX() - d.widthMm,
            n.MidX() - d.widthMm * 0.5,
        };
        for (double target : xCandidates)
        {
            const double dist = std::abs(target - d.xMm);
            if (dist < bestDx)
            {
                bestDx = dist;
                snappedX = target;
            }
        }

        const double yCandidates[5] = {
            n.MaxY(),
            n.yMm - d.heightMm,
            n.yMm,
            n.MaxY() - d.heightMm,
            n.MidY() - d.heightMm * 0.5,
        };
        for (double target : yCandidates)
        {
            const double dist = std::abs(target - d.yMm);
            if (dist < bestDy)
            {
                bestDy = dist;
                snappedY = target;
            }
        }
    }

    d.xMm = snappedX;
    d.yMm = snappedY;
    if (!std::isfinite(d.xMm) || !std::isfinite(d.yMm) ||
        std::abs(d.xMm) > kMaxArrangementCoordMm ||
        std::abs(d.yMm) > kMaxArrangementCoordMm)
    {
        return false;
    }

    for (size_t i = 0u; i < list.size(); ++i)
    {
        if (i == index)
        {
            continue;
        }
        const auto& n = list[i];
        const double overlapX = (std::min)(d.MaxX(), n.MaxX()) - (std::max)(d.xMm, n.xMm);
        const double overlapY = (std::min)(d.MaxY(), n.MaxY()) - (std::max)(d.yMm, n.yMm);
        if (overlapX > overlapEpsilonMm && overlapY > overlapEpsilonMm)
        {
            return false;
        }
    }

    list[index] = d;
    return true;
}

// Atomically commits a full batch of integer-mm target coordinates with topological 12.0 mm
// edge/centerline snapping and full overlap validation. Does not mutate list on failure.
inline bool TryCommitPlacementsWithSnap(
    std::vector<LayoutPlacementMm>& list,
    const std::vector<uint32_t>& tileIds,
    const std::vector<LayoutMoveEntry>& moves,
    double snapThresholdMm = kArrangementSnapThresholdMm,
    double overlapEpsilonMm = kArrangementOverlapEpsilonMm)
{
    if (list.empty() || list.size() > kMaxArrangementTiles ||
        tileIds.size() != list.size() || moves.size() != list.size() ||
        !std::isfinite(snapThresholdMm) || !std::isfinite(overlapEpsilonMm) ||
        snapThresholdMm < 0.0 || overlapEpsilonMm < 0.0 ||
        !ValidatePlacements(list))
    {
        return false;
    }

    std::vector<LayoutPlacementMm> next = list;
    std::vector<bool> covered(list.size(), false);

    for (const auto& move : moves)
    {
        if (move.id == 0u ||
            std::abs(static_cast<double>(move.x)) > kMaxArrangementCoordMm ||
            std::abs(static_cast<double>(move.y)) > kMaxArrangementCoordMm)
        {
            return false;
        }
        size_t matchIndex = list.size();
        for (size_t i = 0u; i < tileIds.size(); ++i)
        {
            if (tileIds[i] == move.id)
            {
                if (matchIndex != list.size())
                {
                    return false; // Duplicate tile ID in tileIds.
                }
                matchIndex = i;
            }
        }
        if (matchIndex == list.size() || covered[matchIndex])
        {
            return false;
        }
        covered[matchIndex] = true;

        if (static_cast<int64_t>(std::llround(next[matchIndex].xMm)) == static_cast<int64_t>(move.x) &&
            static_cast<int64_t>(std::llround(next[matchIndex].yMm)) == static_cast<int64_t>(move.y))
        {
            // Preserve exact original fractional (xMm, yMm).
        }
        else
        {
            next[matchIndex].xMm = static_cast<double>(move.x);
            next[matchIndex].yMm = static_cast<double>(move.y);
        }
    }

    for (bool ok : covered)
    {
        if (!ok)
        {
            return false;
        }
    }

    std::vector<size_t> order(next.size());
    for (size_t i = 0u; i < next.size(); ++i)
    {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (next[a].xMm != next[b].xMm) return next[a].xMm < next[b].xMm;
        if (next[a].yMm != next[b].yMm) return next[a].yMm < next[b].yMm;
        return a < b;
    });

    std::vector<size_t> fixed;
    fixed.reserve(order.size());
    for (size_t idx : order)
    {
        if (!fixed.empty())
        {
            const auto& d = next[idx];
            const double origX = d.xMm;
            const double origY = d.yMm;
            double bestDx = snapThresholdMm;
            double bestDy = snapThresholdMm;
            double snappedX = origX;
            double snappedY = origY;

            for (size_t f : fixed)
            {
                const auto& n = next[f];
                const double xCandidates[5] = {
                    n.MaxX(),
                    n.xMm - d.widthMm,
                    n.xMm,
                    n.MaxX() - d.widthMm,
                    n.MidX() - d.widthMm * 0.5,
                };
                for (double target : xCandidates)
                {
                    const double dist = std::abs(target - origX);
                    if (dist < bestDx)
                    {
                        bestDx = dist;
                        snappedX = target;
                    }
                }

                const double yCandidates[5] = {
                    n.MaxY(),
                    n.yMm - d.heightMm,
                    n.yMm,
                    n.MaxY() - d.heightMm,
                    n.MidY() - d.heightMm * 0.5,
                };
                for (double target : yCandidates)
                {
                    const double dist = std::abs(target - origY);
                    if (dist < bestDy)
                    {
                        bestDy = dist;
                        snappedY = target;
                    }
                }
            }

            auto overlapsFixed = [&](double x, double y) -> bool {
                const double maxX = x + d.widthMm;
                const double maxY = y + d.heightMm;
                for (size_t f : fixed)
                {
                    const auto& n = next[f];
                    const double overlapX = (std::min)(maxX, n.MaxX()) - (std::max)(x, n.xMm);
                    const double overlapY = (std::min)(maxY, n.MaxY()) - (std::max)(y, n.yMm);
                    if (overlapX > overlapEpsilonMm && overlapY > overlapEpsilonMm)
                    {
                        return true;
                    }
                }
                return false;
            };

            double chosenX = snappedX;
            double chosenY = snappedY;
            if (overlapsFixed(snappedX, snappedY))
            {
                if (!overlapsFixed(snappedX, origY))
                {
                    chosenX = snappedX;
                    chosenY = origY;
                }
                else if (!overlapsFixed(origX, snappedY))
                {
                    chosenX = origX;
                    chosenY = snappedY;
                }
            }

            next[idx].xMm = chosenX;
            next[idx].yMm = chosenY;
        }
        fixed.push_back(idx);
    }

    if (!ValidatePlacements(next))
    {
        return false;
    }

    for (size_t i = 0u; i < next.size(); ++i)
    {
        for (size_t j = i + 1u; j < next.size(); ++j)
        {
            const auto& a = next[i];
            const auto& b = next[j];
            const double overlapX = (std::min)(a.MaxX(), b.MaxX()) - (std::max)(a.xMm, b.xMm);
            const double overlapY = (std::min)(a.MaxY(), b.MaxY()) - (std::max)(a.yMm, b.yMm);
            if (overlapX > overlapEpsilonMm && overlapY > overlapEpsilonMm)
            {
                return false;
            }
        }
    }

    list = std::move(next);
    return true;
}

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
    const size_t limit = (std::min)(state.tiles.size(), kMaxArrangementTiles);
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
        w.KeyString("name", detail::TruncateUtf8CodePoints(t.name, kMaxArrangementNameCodePoints));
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

    bool truncated = state.tiles.size() > kMaxArrangementTiles;
    if (state.topology.has_value())
    {
        const auto& topo = *state.topology;
        w.Key("topology");
        w.BeginObject();

        w.Key("monitors");
        w.BeginArray();
        const size_t monLimit = (std::min)(topo.monitors.size(), kMaxTopologyMonitors);
        if (topo.monitors.size() > kMaxTopologyMonitors)
        {
            truncated = true;
        }
        std::unordered_set<uint32_t> usedMonIds;
        std::unordered_set<uint32_t> usedPortIds;
        uint32_t nextFallbackMonId = 1u;
        uint32_t nextFallbackPortId = 1001u;

        for (size_t i = 0u; i < monLimit; ++i)
        {
            const auto& m = topo.monitors[i];
            uint32_t monId = m.id;
            if (monId == 0u || usedMonIds.contains(monId))
            {
                while (nextFallbackMonId == 0u || usedMonIds.contains(nextFallbackMonId))
                {
                    ++nextFallbackMonId;
                }
                monId = nextFallbackMonId++;
            }
            usedMonIds.insert(monId);

            w.BeginObject();
            w.KeyUint("id", monId);
            w.KeyString("name", detail::TruncateUtf8CodePoints(m.name, kMaxArrangementNameCodePoints));
            w.KeyString("pnp", detail::TruncateUtf8CodePoints(m.pnp, kMaxTopologyPnpCodePoints));
            w.KeyUint("week", (m.week >= 1u && m.week <= 54u) ? m.week : 0u);
            w.KeyUint("year", (m.year >= 1990u && m.year <= 2245u) ? m.year : 0u);
            w.KeyUint("mmW", m.mmW);
            w.KeyUint("mmH", m.mmH);
            w.KeyUint("pxW", m.pxW);
            w.KeyUint("pxH", m.pxH);
            w.KeyBool("portrait", m.portrait);
            w.KeyBool("builtin", m.builtin);
            w.KeyBool("merged", m.merged);
            w.KeyBool("needsActiveChoice", m.needsActiveChoice);
            w.KeyUint("suspectGroup", m.suspectGroup);
            w.KeyString("suspectHint", detail::TruncateUtf8CodePoints(m.suspectHint, kMaxArrangementNameCodePoints));
            w.KeyUint("hz", m.hz);
            w.KeyUint("displayKey", m.displayKey);
            w.KeyBool("off", m.off);
            w.KeyBool("offline", m.offline);
            w.KeyBool("activeOnLocal", m.activeOnLocal);
            w.KeyBool("connectedLocally", m.connectedLocally);
            std::string_view const normSwitchKind =
                (m.hardwareSwitchKind == "smart" || m.hardwareSwitchKind == "ddc" ||
                 m.hardwareSwitchKind == "peerDdc" || m.hardwareSwitchKind == "none")
                    ? std::string_view(m.hardwareSwitchKind)
                    : std::string_view("none");
            w.KeyString("hardwareSwitchKind", normSwitchKind);
            w.KeyBool("needsSmartPairing", m.needsSmartPairing);
            w.KeyInt("remoteLight", m.remoteLight < 0 ? -1 : std::clamp(m.remoteLight, 0, 100));
            if (m.desktopUm)
            {
                w.Key("desktopUm");
                w.BeginArray();
                for (auto const v : *m.desktopUm) w.Int(v);
                w.EndArray();
            }

            w.Key("ports");
            w.BeginArray();
            const size_t portLimit = (std::min)(m.ports.size(), kMaxTopologyPortsPerMonitor);
            if (m.ports.size() > kMaxTopologyPortsPerMonitor)
            {
                truncated = true;
            }
            for (size_t j = 0u; j < portLimit; ++j)
            {
                const auto& p = m.ports[j];
                uint32_t portId = p.id;
                if (portId == 0u || usedPortIds.contains(portId))
                {
                    while (nextFallbackPortId == 0u || usedPortIds.contains(nextFallbackPortId))
                    {
                        ++nextFallbackPortId;
                    }
                    portId = nextFallbackPortId++;
                }
                usedPortIds.insert(portId);

                std::string_view const normKind =
                    (p.kind == "dp" || p.kind == "hdmi" || p.kind == "usbc" || p.kind == "other")
                        ? std::string_view(p.kind)
                        : std::string_view("other");

                w.BeginObject();
                w.KeyUint("id", portId);
                w.KeyString("label", detail::TruncateUtf8CodePoints(p.label, kMaxTopologyLabelCodePoints));
                w.KeyString("kind", normKind);
                w.KeyInt("host", std::clamp<int32_t>(p.host, -1, 1));
                w.KeyBool("confirmed", p.confirmed);
                w.KeyBool("active", p.active);
                w.KeyBool("detected", p.detected);
                w.KeyBool("canActivate", p.canActivate);
                w.EndObject();
            }
            w.EndArray();
            w.EndObject();
        }
        w.EndArray();

        w.Key("hosts");
        w.BeginArray();
        const size_t hostLimit = (std::min)(topo.hosts.size(), kMaxTopologyHosts);
        if (topo.hosts.size() > kMaxTopologyHosts)
        {
            truncated = true;
        }
        std::unordered_set<uint32_t> usedHostIds;
        for (size_t i = 0u; i < hostLimit; ++i)
        {
            const auto& h = topo.hosts[i];
            if (h.id > 1u || !usedHostIds.insert(h.id).second)
            {
                continue;
            }
            w.BeginObject();
            w.KeyUint("id", h.id);
            w.KeyString("name", detail::TruncateUtf8CodePoints(h.name, kMaxArrangementNameCodePoints));
            w.KeyBool("local", h.local);
            w.KeyBool("online", h.online);
            w.EndObject();
        }
        w.EndArray();

        w.KeyUint("suspectCount", topo.suspectCount);
        w.KeyUint("undoMergeId", topo.undoMergeId);
        w.EndObject();
    }

    w.EndObject();
    return truncated;
}

class ArrangementController
{
public:
    ArrangementStateDto SyncFromHost(
        const std::vector<LayoutPlacementMm>& incoming,
        bool warp,
        bool recommended,
        bool calibrationActive,
        bool calibrationInitiator,
        bool calibrationAvailable,
        std::optional<TopologyStateDto> topology = std::nullopt)
    {
        const bool valid = ValidatePlacements(incoming);
        const std::vector<LayoutPlacementMm> empty;
        const auto& list = valid ? incoming : empty;

        if (placements_ != list)
        {
            placements_ = list;
            tileIds_.clear();
            tileIds_.reserve(list.size());
            for (size_t i = 0u; i < list.size(); ++i)
            {
                tileIds_.push_back(AllocateTileId());
            }
            if (!undoAfter_.has_value() || *undoAfter_ != list)
            {
                undoBefore_.reset();
                undoAfter_.reset();
            }
        }

        ArrangementStateDto dto{};
        dto.tiles.reserve(placements_.size());
        for (size_t i = 0u; i < placements_.size() && i < kMaxArrangementTiles; ++i)
        {
            const auto& p = placements_[i];
            LayoutTileDto tile{};
            tile.id = (i < tileIds_.size() && tileIds_[i] != 0u)
                ? tileIds_[i]
                : static_cast<uint32_t>(i + 1u);
            tile.stableKey = p.id;
            tile.name = detail::TruncateUtf8CodePoints(p.name, kMaxArrangementNameCodePoints);
            tile.host = (std::min)(p.host, 1u);
            tile.x = std::clamp(static_cast<int32_t>(std::llround(p.xMm)), -1000000, 1000000);
            tile.y = std::clamp(static_cast<int32_t>(std::llround(p.yMm)), -1000000, 1000000);
            tile.w = std::clamp((std::max)(1, static_cast<int32_t>(std::llround(p.widthMm))), 1, 100000);
            tile.h = std::clamp((std::max)(1, static_cast<int32_t>(std::llround(p.heightMm))), 1, 100000);
            dto.tiles.push_back(std::move(tile));
        }

        dto.warp = warp;
        dto.recommended = recommended;
        dto.active = calibrationActive;
        dto.initiator = calibrationInitiator;
        dto.available = valid && calibrationAvailable;
        dto.undo = undoBefore_.has_value();
        dto.topology = std::move(topology);
        return dto;
    }

    std::string HandleCommand(const CommandJson& cmd, IArrangementHost& host)
    {
        if (cmd.op == "layout.identify")
        {
            return host.IdentifyAllScreens(cmd.identify);
        }
        if (cmd.op == "layout.warp")
        {
            return (cmd.value <= 1u && host.SetLocalSeamWarp(cmd.value == 1u)) ? "ok" : "denied";
        }
        if (cmd.op == "layout.start")
        {
            if (host.IsCalibrationActive() || !host.CanStartCalibration())
            {
                return "denied";
            }
            return host.StartCalibration() ? "ok" : "denied";
        }
        if (cmd.op == "layout.finish")
        {
            if (!host.IsCalibrationActive() || !host.IsCalibrationInitiator())
            {
                return "denied";
            }
            return host.FinishCalibration() ? "ok" : "denied";
        }
        if (cmd.op == "layout.cancel")
        {
            if (!host.IsCalibrationActive() || !host.IsCalibrationInitiator())
            {
                return "denied";
            }
            return host.CancelCalibration() ? "ok" : "denied";
        }
        if (cmd.op == "layout.move")
        {
            if (host.IsCalibrationActive())
            {
                return "layoutDenied";
            }
            auto it = std::find(tileIds_.begin(), tileIds_.end(), cmd.key);
            if (it == tileIds_.end())
            {
                return "layoutDenied";
            }
            const size_t index = static_cast<size_t>(std::distance(tileIds_.begin(), it));
            if (index >= placements_.size())
            {
                return "layoutDenied";
            }
            const auto [dx, dy] = UnpackLayoutMoveDelta(cmd.value);
            std::vector<LayoutPlacementMm> next = placements_;
            if (!TryMovePlacementWithSnap(
                    next,
                    index,
                    static_cast<double>(dx),
                    static_cast<double>(dy),
                    kArrangementSnapThresholdMm,
                    kArrangementOverlapEpsilonMm))
            {
                return "layoutDenied";
            }
            return CommitLayoutChange(std::move(next), /*isUndo=*/false, host);
        }
        if (cmd.op == "layout.commit")
        {
            if (host.IsCalibrationActive())
            {
                return "layoutDenied";
            }
            std::vector<LayoutPlacementMm> next = placements_;
            if (!TryCommitPlacementsWithSnap(
                    next,
                    tileIds_,
                    cmd.moves,
                    kArrangementSnapThresholdMm,
                    kArrangementOverlapEpsilonMm))
            {
                return "layoutDenied";
            }
            return CommitLayoutChange(std::move(next), /*isUndo=*/false, host);
        }
        if (cmd.op == "layout.undo")
        {
            if (host.IsCalibrationActive() ||
                !undoBefore_.has_value() ||
                !undoAfter_.has_value() ||
                *undoAfter_ != placements_)
            {
                return "layoutDenied";
            }
            std::vector<LayoutPlacementMm> next = *undoBefore_;
            return CommitLayoutChange(std::move(next), /*isUndo=*/true, host);
        }
        if (cmd.op == "layout.topo.merge")
        {
            if (cmd.key == 0u)
            {
                return "layoutDenied";
            }
            return host.TopologyMerge(cmd.key, cmd.value) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.split")
        {
            if (cmd.key == 0u)
            {
                return "layoutDenied";
            }
            return host.TopologySplit(cmd.key) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.separate")
        {
            if (cmd.key == 0u)
            {
                return "layoutDenied";
            }
            return host.TopologySeparate(cmd.key) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.wire")
        {
            if (cmd.key == 0u || (cmd.value > 1u && cmd.value != kTopologyUnwireHostValue))
            {
                return "layoutDenied";
            }
            return host.TopologyWire(cmd.key, cmd.value) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.activate")
        {
            if (cmd.key == 0u || (cmd.value != 1u && cmd.value != 2u))
            {
                return "layoutDenied";
            }
            switch (host.TopologyActivateEx(cmd.key, cmd.value))
            {
            case TopologyActivateResult::Ok:
                return "ok";
            case TopologyActivateResult::SwitchUnavailable:
                return "switchUnavailable";
            case TopologyActivateResult::Protected:
                return "protected";
            case TopologyActivateResult::Denied:
            default:
                return "layoutDenied";
            }
        }
        if (cmd.op == "layout.topo.light")
        {
            if (cmd.key == 0u || cmd.value > 100u)
            {
                return "denied";
            }
            return host.TopologyLight(cmd.key, cmd.value) ? "ok" : "denied";
        }
        if (cmd.op == "layout.topo.portLabel")
        {
            if (cmd.key == 0u || cmd.value > 7u)
            {
                return "layoutDenied";
            }
            if (cmd.value == 0u && cmd.text.empty())
            {
                return "layoutDenied";
            }
            return host.TopologyPortLabel(cmd.key, cmd.value, cmd.text) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.portAdd")
        {
            if (cmd.key == 0u || cmd.value < 1u || cmd.value > 3u)
            {
                return "layoutDenied";
            }
            return host.TopologyPortAdd(cmd.key, cmd.value) ? "ok" : "layoutDenied";
        }
        if (cmd.op == "layout.topo.portRemove")
        {
            if (cmd.key == 0u)
            {
                return "layoutDenied";
            }
            return host.TopologyPortRemove(cmd.key) ? "ok" : "layoutDenied";
        }
        return "denied";
    }

    const std::vector<LayoutPlacementMm>& Placements() const noexcept { return placements_; }
    const std::vector<uint32_t>& TileIds() const noexcept { return tileIds_; }
    bool CanUndo() const noexcept
    {
        return undoBefore_.has_value() && undoAfter_.has_value() && *undoAfter_ == placements_;
    }

    void Reset()
    {
        placements_.clear();
        tileIds_.clear();
        undoBefore_.reset();
        undoAfter_.reset();
        nextTileId_ = 1u;
    }

private:
    uint32_t AllocateTileId() noexcept
    {
        if (nextTileId_ == 0u)
        {
            nextTileId_ = 1u;
        }
        return nextTileId_++;
    }

    std::string CommitLayoutChange(
        std::vector<LayoutPlacementMm> next,
        bool isUndo,
        IArrangementHost& host)
    {
        if (next == placements_)
        {
            return "ok";
        }
        const std::string localHostId = host.LocalHostId();
        size_t localCount = 0u;
        for (const auto& p : next)
        {
            if (p.hostId == localHostId)
            {
                ++localCount;
            }
        }
        const bool peerConnected = host.IsPeerConnected();
        if (localCount != next.size() && !peerConnected)
        {
            return "layoutDenied";
        }
        const bool localDisplaysChanged =
            !detail::PlacementListMatchesForHost(placements_, next, localHostId);
        const bool applyLocalSystem = (localCount > 1u && localDisplaysChanged);
        if (!host.ApplyAndCommitLayout(next, applyLocalSystem, peerConnected))
        {
            return "layoutDenied";
        }
        if (isUndo)
        {
            undoBefore_.reset();
        }
        else
        {
            undoBefore_ = placements_;
        }
        undoAfter_ = next;
        placements_ = std::move(next);
        return "ok";
    }

    std::vector<LayoutPlacementMm> placements_;
    std::vector<uint32_t> tileIds_;
    std::optional<std::vector<LayoutPlacementMm>> undoBefore_;
    std::optional<std::vector<LayoutPlacementMm>> undoAfter_;
    uint32_t nextTileId_{ 1u };
};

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
