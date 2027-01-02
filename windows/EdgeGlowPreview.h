#pragma once

#include "SoftKvmProtocol.h"

namespace SoftKvm::Glow
{
    // 0x36: version, intensity, source edge, reserved, BE16 position,
    // two UTF-8 byte counts and the source/target display keys. Position is
    // measured along the actual overlap so hosts need not share a DPI or origin.
    inline constexpr size_t kHeaderBytes = 8;
    inline constexpr size_t kMaxBytes = kHeaderBytes + 2 * 255;
    inline constexpr float kPeerIntensity = 0.57f;
    inline constexpr uint64_t kRefreshMs = 150;
    inline constexpr uint64_t kExpiryMs = 450;
    inline constexpr uint64_t kSendIntervalMs = 17;

    inline std::vector<uint8_t> Encode(EdgeGlowEvaluation const& sample,
        std::vector<ResolvedCrossingGeometry> const& seams)
    {
        if (!sample.visible || !(sample.alpha > 0.001f)) return { 1, 0, 0, 0, 0, 0, 0, 0 };
        if (sample.seamIndex >= seams.size() || !std::isfinite(sample.alpha)) return {};
        auto const& g = seams[sample.seamIndex];
        auto const& src = g.localDisplay.displayKey;
        auto const& dst = g.peerDisplay.displayKey;
        if (!g.valid || src.empty() || dst.empty() || src.size() > 255 || dst.size() > 255
            || src.find('\0') != std::string::npos || dst.find('\0') != std::string::npos) return {};
        double const span = sample.seam.seamEndLogical - sample.seam.seamStartLogical;
        if (!(span > 0.0) || !std::isfinite(span) || !std::isfinite(sample.centerLogical)) return {};
        double const t = (sample.centerLogical - sample.seam.seamStartLogical) / span;
        auto const pos = static_cast<uint16_t>(std::lround(std::clamp(t, 0.0, 1.0) * 65535.0));
        std::vector<uint8_t> result(kHeaderBytes + src.size() + dst.size());
        result[0] = 1;
        result[1] = static_cast<uint8_t>(std::clamp(std::lround(sample.alpha * 255.0), 1L, 255L));
        result[2] = static_cast<uint8_t>(g.localExitEdge);
        result[4] = static_cast<uint8_t>(pos >> 8);
        result[5] = static_cast<uint8_t>(pos);
        result[6] = static_cast<uint8_t>(src.size());
        result[7] = static_cast<uint8_t>(dst.size());
        auto it = std::copy(src.begin(), src.end(), result.begin() + kHeaderBytes);
        std::copy(dst.begin(), dst.end(), it);
        return result;
    }

    inline std::optional<EdgeGlowEvaluation> Decode(std::vector<uint8_t> const& data,
        std::vector<ResolvedCrossingGeometry> const& seams)
    {
        if (data.size() < kHeaderBytes || data[0] != 1 || data[2] > 3 || data[3] != 0
            || data.size() != kHeaderBytes + data[6] + data[7]) return std::nullopt;
        if (data[1] == 0)
        {
            if (data.size() != kHeaderBytes || data[2] || data[4] || data[5]) return std::nullopt;
            return EdgeGlowEvaluation{};
        }
        if (!data[6] || !data[7]) return std::nullopt;
        std::string_view const src(reinterpret_cast<char const*>(data.data() + kHeaderBytes), data[6]);
        std::string_view const dst(src.data() + src.size(), data[7]);
        if (src.find('\0') != std::string_view::npos || dst.find('\0') != std::string_view::npos) return std::nullopt;
        auto const edge = PeerLayout::OppositeEdge(static_cast<PeerLayout::AdjacencyEdge>(data[2]));
        for (size_t i = 0; i < seams.size(); ++i)
        {
            auto const& g = seams[i];
            if (!g.valid || g.localExitEdge != edge || g.localDisplay.displayKey != dst
                || g.peerDisplay.displayKey != src) continue;
            EdgeGlowEvaluation out{};
            out.seam = PortalSeamFor(g);
            double const span = out.seam.seamEndLogical - out.seam.seamStartLogical;
            if (!(span > 0.0) || !std::isfinite(span)) return std::nullopt;
            out.centerLogical = out.seam.seamStartLogical + span * (((data[4] << 8) | data[5]) / 65535.0);
            out.visible = true;
            out.alpha = data[1] * (kPeerIntensity / 255.0f);
            out.seamId = MakeCrossingSeamId(g);
            out.seamIndex = i;
            return out;
        }
        return std::nullopt;
    }

    // An arrival is normally only 6 DIP from the seam. Ignore movement
    // continuing into the screen, but re-arm on an intentional reversal.
    struct Landing
    {
        std::string seamId;
        double furthest{};

        bool Suppress(EdgeGlowEvaluation const& next)
        {
            if (seamId.empty()) return false;
            if (!next.visible || next.seamId != seamId
                || next.perpendicularDistance >= kEdgeGlowEnterDistanceLogical
                || next.perpendicularDistance <= furthest - 2.0)
            {
                seamId.clear();
                return false;
            }
            furthest = (std::max)(furthest, next.perpendicularDistance);
            return true;
        }
    };

    enum class Mode { Off, Local, Peer };
    inline Mode CurrentMode(SoftKvmStateMachine const& sm, bool calibration) noexcept
    {
        if (calibration || sm.CalibrationFreeCross() || !sm.IsPeerConnected()
            || sm.CurrentPoolMode() != PoolMode::PooledOpen) return Mode::Off;
        if (sm.State() == KvmState::PooledRemoteFocus) return Mode::Peer;
        if (sm.State() == KvmState::PooledLocalFocus) return Mode::Local;
        return Mode::Off;
    }
}
