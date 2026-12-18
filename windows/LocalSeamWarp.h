#pragma once

// MiDisplay — 单机异构 PPI 物理毫米本地接缝重映射引擎（纯 C++20 头文件，零 Win32 依赖）
// 对齐 macOS `LocalSeamWarpEngine.swift`：
// 1. 异构 PPI 推荐判定（同主机相邻屏有效 PPI 差严格 > 5%）
// 2. 本机 `intraHost` 物理毫米接缝解析与线性映射（严格忽略跨机接缝，零 NaN/Inf）
// 3. 防回弹冷却窗（默认 100ms 可配置）+ 方向滞回（默认 12px 可配置），100% 杜绝边界弹跳死循环
// 4. Soft KVM 互斥门控（CrossedToPeer / ControlledByPeer 时 100% 静音让位，ArmedLocal 常驻激活态放行本机双屏接缝重映射）

#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace LocalSeamWarp
{
    inline constexpr double kMillimetersPerInch = 25.4;
    inline constexpr double kDefaultPpiRecommendationThreshold = 0.05;
    inline constexpr double kPpiThresholdEpsilon = 1e-9;

    struct Point2D
    {
        double x{ 0.0 };
        double y{ 0.0 };

        bool IsFinite() const noexcept
        {
            return std::isfinite(x) && std::isfinite(y);
        }

        bool operator==(Point2D const&) const = default;
    };

    struct LocalSeamWarpConfig
    {
        int64_t cooldownMs{ 100 };
        double hysteresisDistancePx{ 12.0 };
        double entryInsetPx{ 1.0 };
        double ppiRecommendationThreshold{ kDefaultPpiRecommendationThreshold };
        double seamTouchGapMaxMm{ PeerLayout::kSeamTouchGapMaxMm };
        double seamMinOverlapMm{ PeerLayout::kSeamMinOverlapMm };
        double minWarpDeltaPx{ 0.0 };

        bool operator==(LocalSeamWarpConfig const&) const = default;
    };

    inline double EffectivePpi(double pixels, double millimeters) noexcept
    {
        if (!std::isfinite(pixels) || !std::isfinite(millimeters) || pixels <= 0.0 || millimeters <= 0.0)
        {
            return 0.0;
        }
        double const ppi = pixels / (millimeters / kMillimetersPerInch);
        return std::isfinite(ppi) ? ppi : 0.0;
    }

    inline double RelativePpiDifference(double ppiA, double ppiB) noexcept
    {
        if (!std::isfinite(ppiA) || !std::isfinite(ppiB) || ppiA <= 0.0 || ppiB <= 0.0)
        {
            return 0.0;
        }
        double const denom = std::max(ppiA, ppiB);
        if (denom <= 0.0)
        {
            return 0.0;
        }
        double const diff = std::fabs(ppiA - ppiB) / denom;
        return std::isfinite(diff) ? diff : 0.0;
    }

    // Soft KVM 互斥门控：
    // - Locked / BlockedNoPeerDisplay / ArmedLocal 返回 false（Toggle 常驻激活态不静音本机多屏异构 PPI 接缝重映射）；
    // - CrossedToPeer / ControlledByPeer 返回 true（跨入或受控期间 100% 静音让位）。
    inline bool IsSuppressedBySoftKvm(SoftKvm::KvmState state) noexcept
    {
        return state == SoftKvm::KvmState::CrossedToPeer
            || state == SoftKvm::KvmState::ControlledByPeer;
    }

    struct LocalSeamDisplay
    {
        std::string hostId;
        std::string displayKey;
        double boundsX{ 0.0 };
        double boundsY{ 0.0 };
        double boundsW{ 0.0 };
        double boundsH{ 0.0 };
        double xMm{ 0.0 };
        double yMm{ 0.0 };
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        bool isActive{ true };

        std::string Id() const { return hostId + "#" + displayKey; }
        double MaxBoundsX() const noexcept { return boundsX + boundsW; }
        double MaxBoundsY() const noexcept { return boundsY + boundsH; }
        double MaxXMm() const noexcept { return xMm + widthMm; }
        double MaxYMm() const noexcept { return yMm + heightMm; }

        double EffectivePpiX() const noexcept
        {
            double const px = (boundsW > 0.0) ? boundsW : static_cast<double>(pixelWidth);
            return EffectivePpi(px, widthMm);
        }

        double EffectivePpiY() const noexcept
        {
            double const px = (boundsH > 0.0) ? boundsH : static_cast<double>(pixelHeight);
            return EffectivePpi(px, heightMm);
        }

        bool Contains(Point2D const& pt) const noexcept
        {
            if (boundsW <= 0.0 || boundsH <= 0.0 || !pt.IsFinite())
            {
                return false;
            }
            return pt.x >= boundsX && pt.x < MaxBoundsX()
                && pt.y >= boundsY && pt.y < MaxBoundsY();
        }

        bool ContainsInclusive(Point2D const& pt) const noexcept
        {
            if (boundsW <= 0.0 || boundsH <= 0.0 || !pt.IsFinite())
            {
                return false;
            }
            return pt.x >= boundsX && pt.x <= MaxBoundsX()
                && pt.y >= boundsY && pt.y <= MaxBoundsY();
        }

        double DepthFromEdge(PeerLayout::AdjacencyEdge edge, Point2D const& pt) const noexcept
        {
            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                return pt.x - boundsX;
            case PeerLayout::AdjacencyEdge::Right:
                return MaxBoundsX() - pt.x;
            case PeerLayout::AdjacencyEdge::Top:
                return pt.y - boundsY;
            case PeerLayout::AdjacencyEdge::Bottom:
                return MaxBoundsY() - pt.y;
            }
            return 0.0;
        }

        static LocalSeamDisplay FromPlacementAndDescriptor(
            PeerProtocol::UnifiedDisplayPlacement const& placement,
            PeerProtocol::PeerDisplayDescriptor const& desc)
        {
            LocalSeamDisplay d{};
            d.hostId = placement.hostId;
            d.displayKey = placement.displayKey;
            d.boundsX = desc.boundsX;
            d.boundsY = desc.boundsY;
            d.boundsW = (desc.boundsW > 0.0) ? desc.boundsW : placement.logicalW;
            d.boundsH = (desc.boundsH > 0.0) ? desc.boundsH : placement.logicalH;
            d.xMm = placement.xMm;
            d.yMm = placement.yMm;
            d.widthMm = (placement.widthMm > 0.0) ? placement.widthMm : desc.orientedWidthMm;
            d.heightMm = (placement.heightMm > 0.0) ? placement.heightMm : desc.orientedHeightMm;
            d.pixelWidth = desc.pixelWidth;
            d.pixelHeight = desc.pixelHeight;
            d.isActive = desc.isActive;
            return d;
        }

        static std::vector<LocalSeamDisplay> BuildLocalDisplays(
            PeerProtocol::UnifiedWorkspaceLayout const& layout,
            PeerProtocol::PeerHostTopology const& localTopology)
        {
            std::unordered_map<std::string, PeerProtocol::PeerDisplayDescriptor const*> descByKey;
            for (auto const& d : localTopology.displays)
            {
                if (d.isActive)
                {
                    descByKey[d.displayKey] = &d;
                }
            }
            std::vector<LocalSeamDisplay> result;
            std::set<std::string> seenKeys;
            for (auto const& p : layout.displays)
            {
                if (p.hostId != localTopology.hostId) continue;
                if (!seenKeys.insert(p.displayKey).second) continue;
                auto it = descByKey.find(p.displayKey);
                if (it == descByKey.end()) continue;
                result.push_back(FromPlacementAndDescriptor(p, *it->second));
            }
            return result;
        }

        bool operator==(LocalSeamDisplay const&) const = default;
    };

    struct LocalIntraHostSeam
    {
        std::string seamId;
        std::string hostId;
        PeerLayout::WorkspaceSeamAxis axis{ PeerLayout::WorkspaceSeamAxis::Vertical };
        std::string displayAKey;
        std::string displayBKey;
        PeerLayout::AdjacencyEdge edgeOnA{ PeerLayout::AdjacencyEdge::Right };
        PeerLayout::AdjacencyEdge edgeOnB{ PeerLayout::AdjacencyEdge::Left };
        double overlapStartMm{ 0.0 };
        double overlapEndMm{ 0.0 };
        double gapMm{ 0.0 };

        double OverlapLengthMm() const noexcept
        {
            return std::max(0.0, overlapEndMm - overlapStartMm);
        }

        std::optional<std::pair<PeerLayout::AdjacencyEdge, PeerLayout::AdjacencyEdge>> Edges(
            std::string_view sourceKey,
            std::string_view targetKey) const noexcept
        {
            if (displayAKey == sourceKey && displayBKey == targetKey)
            {
                return std::make_pair(edgeOnA, edgeOnB);
            }
            if (displayBKey == sourceKey && displayAKey == targetKey)
            {
                return std::make_pair(edgeOnB, edgeOnA);
            }
            return std::nullopt;
        }

        bool operator==(LocalIntraHostSeam const&) const = default;
    };

    struct LocalSeamWarpResult
    {
        std::string sourceDisplayKey;
        std::string targetDisplayKey;
        std::string seamId;
        PeerLayout::WorkspaceSeamAxis axis{ PeerLayout::WorkspaceSeamAxis::Vertical };
        PeerLayout::AdjacencyEdge sourceEdge{ PeerLayout::AdjacencyEdge::Right };
        PeerLayout::AdjacencyEdge targetEdge{ PeerLayout::AdjacencyEdge::Left };
        double mappedPhysicalMm{ 0.0 };
        Point2D warpedPoint{};
        Point2D originalPoint{};
        double deltaAlongSeamPx{ 0.0 };

        bool operator==(LocalSeamWarpResult const&) const = default;
    };

    struct LocalSeamHysteresisLatch
    {
        std::string seamId;
        std::string sourceDisplayKey;
        std::string targetDisplayKey;
        PeerLayout::AdjacencyEdge sourceExitEdge{ PeerLayout::AdjacencyEdge::Right };
        PeerLayout::AdjacencyEdge targetEntryEdge{ PeerLayout::AdjacencyEdge::Left };
        int64_t warpTimestampMs{ 0 };
        bool hasClearedHysteresis{ false };

        bool operator==(LocalSeamHysteresisLatch const&) const = default;
    };

    namespace Detail
    {
        inline char const* EdgeName(PeerLayout::AdjacencyEdge edge) noexcept
        {
            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left: return "left";
            case PeerLayout::AdjacencyEdge::Right: return "right";
            case PeerLayout::AdjacencyEdge::Top: return "top";
            case PeerLayout::AdjacencyEdge::Bottom: return "bottom";
            }
            return "right";
        }

        inline double Clamp(double v, double lo, double hi) noexcept
        {
            if (lo > hi) return lo;
            if (v < lo) return lo;
            if (v > hi) return hi;
            return v;
        }
    } // namespace Detail

    // 物理毫米坐标 uMm 线性映射到目标屏坐标：
    // dstCoord = dstOrigin + clamp((uMm - dstStartMm) / dstExtentMm, 0, 1) * dstExtent
    // 严禁产生 NaN / Inf（对 extentMm <= 0 等非法输入返回 std::nullopt）
    inline std::optional<double> MapPhysicalMmToTarget(
        double uMm,
        double targetOrigin,
        double targetExtent,
        double targetStartMm,
        double targetExtentMm) noexcept
    {
        if (!std::isfinite(uMm)
            || !std::isfinite(targetOrigin)
            || !std::isfinite(targetExtent)
            || !std::isfinite(targetStartMm)
            || !std::isfinite(targetExtentMm)
            || targetExtent <= 0.0
            || targetExtentMm <= 0.0)
        {
            return std::nullopt;
        }
        double const ratio = Detail::Clamp((uMm - targetStartMm) / targetExtentMm, 0.0, 1.0);
        double const mapped = targetOrigin + ratio * targetExtent;
        if (!std::isfinite(mapped))
        {
            return std::nullopt;
        }
        return mapped;
    }

    struct MappedAxisCoord
    {
        double mappedMm{ 0.0 };
        double targetCoord{ 0.0 };
    };

    inline std::optional<MappedAxisCoord> MapSourceCoordToTarget(
        double sourceCoord,
        double sourceOrigin,
        double sourceExtent,
        double sourceStartMm,
        double sourceExtentMm,
        double targetOrigin,
        double targetExtent,
        double targetStartMm,
        double targetExtentMm) noexcept
    {
        if (!std::isfinite(sourceCoord)
            || !std::isfinite(sourceOrigin)
            || !std::isfinite(sourceExtent)
            || !std::isfinite(sourceStartMm)
            || !std::isfinite(sourceExtentMm)
            || sourceExtent <= 0.0
            || sourceExtentMm <= 0.0)
        {
            return std::nullopt;
        }
        double const srcRatio = Detail::Clamp((sourceCoord - sourceOrigin) / sourceExtent, 0.0, 1.0);
        double const uMm = sourceStartMm + srcRatio * sourceExtentMm;
        if (!std::isfinite(uMm))
        {
            return std::nullopt;
        }
        auto const targetCoord = MapPhysicalMmToTarget(uMm, targetOrigin, targetExtent, targetStartMm, targetExtentMm);
        if (!targetCoord.has_value())
        {
            return std::nullopt;
        }
        return MappedAxisCoord{ uMm, *targetCoord };
    }

    // 仅解析同一主机（intraHost）的物理毫米相邻接缝，严禁干预跨机接缝
    inline std::vector<LocalIntraHostSeam> ResolveIntraHostSeams(
        std::vector<LocalSeamDisplay> const& displays,
        std::string_view localHostId = {},
        double touchGapMaxMm = PeerLayout::kSeamTouchGapMaxMm,
        double minOverlapMm = PeerLayout::kSeamMinOverlapMm)
    {
        std::set<std::string> seen;
        std::vector<LocalSeamDisplay> filtered;
        filtered.reserve(displays.size());

        for (auto const& d : displays)
        {
            if (!d.isActive
                || d.hostId.empty()
                || d.displayKey.empty()
                || !std::isfinite(d.widthMm) || !std::isfinite(d.heightMm)
                || d.widthMm <= 0.0 || d.heightMm <= 0.0
                || !std::isfinite(d.xMm) || !std::isfinite(d.yMm))
            {
                continue;
            }
            if (!localHostId.empty() && d.hostId != localHostId)
            {
                continue;
            }
            if (!seen.insert(d.Id()).second)
            {
                continue;
            }
            filtered.push_back(d);
        }

        if (filtered.size() < 2)
        {
            return {};
        }

        double const safeGapMax = (std::isfinite(touchGapMaxMm) && touchGapMaxMm >= 0.0)
            ? touchGapMaxMm : PeerLayout::kSeamTouchGapMaxMm;
        double const safeOverlapMin = (std::isfinite(minOverlapMm) && minOverlapMm >= 0.0)
            ? minOverlapMm : PeerLayout::kSeamMinOverlapMm;

        std::vector<LocalIntraHostSeam> seams;
        for (size_t i = 0; i + 1 < filtered.size(); ++i)
        {
            for (size_t j = i + 1; j < filtered.size(); ++j)
            {
                if (filtered[i].hostId != filtered[j].hostId)
                {
                    continue;
                }
                bool const firstIsI = filtered[i].displayKey <= filtered[j].displayKey;
                LocalSeamDisplay const& a = firstIsI ? filtered[i] : filtered[j];
                LocalSeamDisplay const& b = firstIsI ? filtered[j] : filtered[i];

                double const vOverlapStart = std::max(a.yMm, b.yMm);
                double const vOverlapEnd = std::min(a.MaxYMm(), b.MaxYMm());
                double const vOverlap = vOverlapEnd - vOverlapStart;

                double const hOverlapStart = std::max(a.xMm, b.xMm);
                double const hOverlapEnd = std::min(a.MaxXMm(), b.MaxXMm());
                double const hOverlap = hOverlapEnd - hOverlapStart;

                struct Candidate
                {
                    PeerLayout::WorkspaceSeamAxis axis;
                    PeerLayout::AdjacencyEdge edgeA;
                    PeerLayout::AdjacencyEdge edgeB;
                    double gapMm;
                    double overlapStartMm;
                    double overlapEndMm;
                };

                std::vector<Candidate> candidates;
                if (vOverlap >= safeOverlapMin)
                {
                    double const gapRight = std::fabs(b.xMm - a.MaxXMm());
                    if (gapRight <= safeGapMax)
                    {
                        candidates.push_back(Candidate{
                            PeerLayout::WorkspaceSeamAxis::Vertical,
                            PeerLayout::AdjacencyEdge::Right,
                            PeerLayout::AdjacencyEdge::Left,
                            gapRight, vOverlapStart, vOverlapEnd
                        });
                    }
                    double const gapLeft = std::fabs(a.xMm - b.MaxXMm());
                    if (gapLeft <= safeGapMax)
                    {
                        candidates.push_back(Candidate{
                            PeerLayout::WorkspaceSeamAxis::Vertical,
                            PeerLayout::AdjacencyEdge::Left,
                            PeerLayout::AdjacencyEdge::Right,
                            gapLeft, vOverlapStart, vOverlapEnd
                        });
                    }
                }
                if (hOverlap >= safeOverlapMin)
                {
                    double const gapBottom = std::fabs(b.yMm - a.MaxYMm());
                    if (gapBottom <= safeGapMax)
                    {
                        candidates.push_back(Candidate{
                            PeerLayout::WorkspaceSeamAxis::Horizontal,
                            PeerLayout::AdjacencyEdge::Bottom,
                            PeerLayout::AdjacencyEdge::Top,
                            gapBottom, hOverlapStart, hOverlapEnd
                        });
                    }
                    double const gapTop = std::fabs(a.yMm - b.MaxYMm());
                    if (gapTop <= safeGapMax)
                    {
                        candidates.push_back(Candidate{
                            PeerLayout::WorkspaceSeamAxis::Horizontal,
                            PeerLayout::AdjacencyEdge::Top,
                            PeerLayout::AdjacencyEdge::Bottom,
                            gapTop, hOverlapStart, hOverlapEnd
                        });
                    }
                }

                if (candidates.empty())
                {
                    continue;
                }

                auto bestIt = std::min_element(candidates.begin(), candidates.end(), [](Candidate const& lhs, Candidate const& rhs) {
                    if (std::fabs(lhs.gapMm - rhs.gapMm) > 1e-6)
                    {
                        return lhs.gapMm < rhs.gapMm;
                    }
                    return (lhs.overlapEndMm - lhs.overlapStartMm) > (rhs.overlapEndMm - rhs.overlapStartMm);
                });

                LocalIntraHostSeam seam{};
                seam.seamId = a.hostId + "#" + a.displayKey + ":" + Detail::EdgeName(bestIt->edgeA)
                    + "->" + b.hostId + "#" + b.displayKey + ":" + Detail::EdgeName(bestIt->edgeB);
                seam.hostId = a.hostId;
                seam.axis = bestIt->axis;
                seam.displayAKey = a.displayKey;
                seam.displayBKey = b.displayKey;
                seam.edgeOnA = bestIt->edgeA;
                seam.edgeOnB = bestIt->edgeB;
                seam.overlapStartMm = bestIt->overlapStartMm;
                seam.overlapEndMm = bestIt->overlapEndMm;
                seam.gapMm = bestIt->gapMm;
                seams.push_back(std::move(seam));
            }
        }

        std::sort(seams.begin(), seams.end(), [](LocalIntraHostSeam const& lhs, LocalIntraHostSeam const& rhs) {
            return lhs.seamId < rhs.seamId;
        });
        return seams;
    }

    // 异构 PPI 推荐判定：任意一对同主机相邻屏有效 PPI 差严格 > threshold（默认 5%）返回 true
    inline bool ShouldRecommendLocalSeamWarp(
        std::vector<LocalSeamDisplay> const& displays,
        std::string_view localHostId = {},
        double threshold = kDefaultPpiRecommendationThreshold,
        double touchGapMaxMm = PeerLayout::kSeamTouchGapMaxMm,
        double minOverlapMm = PeerLayout::kSeamMinOverlapMm)
    {
        auto const seams = ResolveIntraHostSeams(displays, localHostId, touchGapMaxMm, minOverlapMm);
        if (seams.empty())
        {
            return false;
        }

        std::unordered_map<std::string, LocalSeamDisplay const*> byId;
        for (auto const& d : displays)
        {
            if (d.isActive)
            {
                byId[d.Id()] = &d;
            }
        }

        double const safeThreshold = (std::isfinite(threshold) && threshold >= 0.0)
            ? threshold : kDefaultPpiRecommendationThreshold;
        for (auto const& seam : seams)
        {
            auto itA = byId.find(seam.hostId + "#" + seam.displayAKey);
            auto itB = byId.find(seam.hostId + "#" + seam.displayBKey);
            if (itA == byId.end() || itB == byId.end()) continue;

            double const diffX = RelativePpiDifference(itA->second->EffectivePpiX(), itB->second->EffectivePpiX());
            double const diffY = RelativePpiDifference(itA->second->EffectivePpiY(), itB->second->EffectivePpiY());
            if (std::max(diffX, diffY) > safeThreshold + kPpiThresholdEpsilon)
            {
                return true;
            }
        }
        return false;
    }

    inline bool ShouldRecommendLocalSeamWarp(
        std::vector<PeerProtocol::UnifiedDisplayPlacement> const& displays,
        std::string_view localHostId = {},
        double threshold = kDefaultPpiRecommendationThreshold)
    {
        std::vector<LocalSeamDisplay> converted;
        converted.reserve(displays.size());
        for (auto const& p : displays)
        {
            LocalSeamDisplay d{};
            d.hostId = p.hostId;
            d.displayKey = p.displayKey;
            d.boundsW = p.logicalW;
            d.boundsH = p.logicalH;
            d.xMm = p.xMm;
            d.yMm = p.yMm;
            d.widthMm = p.widthMm;
            d.heightMm = p.heightMm;
            d.isActive = true;
            converted.push_back(std::move(d));
        }
        return ShouldRecommendLocalSeamWarp(converted, localHostId, threshold);
    }

    inline bool ShouldRecommendLocalSeamWarp(
        std::vector<PeerProtocol::PeerDisplayDescriptor> const& displays,
        double threshold = kDefaultPpiRecommendationThreshold)
    {
        std::vector<PeerProtocol::PeerDisplayDescriptor const*> active;
        for (auto const& d : displays)
        {
            if (d.isActive) active.push_back(&d);
        }
        if (active.size() < 2)
        {
            return false;
        }

        double const safeThreshold = (std::isfinite(threshold) && threshold >= 0.0)
            ? threshold : kDefaultPpiRecommendationThreshold;
        constexpr double kOsTouchTolPx = 2.0;

        for (size_t i = 0; i + 1 < active.size(); ++i)
        {
            for (size_t j = i + 1; j < active.size(); ++j)
            {
                auto const& a = *active[i];
                auto const& b = *active[j];
                double const aW = (a.boundsW > 0.0) ? a.boundsW : static_cast<double>(a.pixelWidth);
                double const aH = (a.boundsH > 0.0) ? a.boundsH : static_cast<double>(a.pixelHeight);
                double const bW = (b.boundsW > 0.0) ? b.boundsW : static_cast<double>(b.pixelWidth);
                double const bH = (b.boundsH > 0.0) ? b.boundsH : static_cast<double>(b.pixelHeight);
                if (aW <= 0.0 || aH <= 0.0 || bW <= 0.0 || bH <= 0.0) continue;

                double const vOverlap = std::min(a.boundsY + aH, b.boundsY + bH) - std::max(a.boundsY, b.boundsY);
                double const hOverlap = std::min(a.boundsX + aW, b.boundsX + bW) - std::max(a.boundsX, b.boundsX);

                bool const verticallyAdj = vOverlap > 0.0 && (
                    std::fabs((a.boundsX + aW) - b.boundsX) <= kOsTouchTolPx ||
                    std::fabs((b.boundsX + bW) - a.boundsX) <= kOsTouchTolPx);
                bool const horizontallyAdj = hOverlap > 0.0 && (
                    std::fabs((a.boundsY + aH) - b.boundsY) <= kOsTouchTolPx ||
                    std::fabs((b.boundsY + bH) - a.boundsY) <= kOsTouchTolPx);
                if (!verticallyAdj && !horizontallyAdj) continue;

                double const ppiAX = EffectivePpi(aW, a.orientedWidthMm);
                double const ppiBX = EffectivePpi(bW, b.orientedWidthMm);
                double const ppiAY = EffectivePpi(aH, a.orientedHeightMm);
                double const ppiBY = EffectivePpi(bH, b.orientedHeightMm);
                if (std::max(RelativePpiDifference(ppiAX, ppiBX), RelativePpiDifference(ppiAY, ppiBY))
                    > safeThreshold + kPpiThresholdEpsilon)
                {
                    return true;
                }
            }
        }
        return false;
    }

    class LocalSeamWarpEngine
    {
    public:
        explicit LocalSeamWarpEngine(
            std::string localHostId = {},
            std::vector<LocalSeamDisplay> displays = {},
            LocalSeamWarpConfig config = {},
            bool isEnabled = true)
            : m_config(SanitizeConfig(config))
            , m_isEnabled(isEnabled)
            , m_localHostId(std::move(localHostId))
        {
            if (!displays.empty())
            {
                UpdateDisplays(displays, m_localHostId);
            }
        }

        LocalSeamWarpConfig const& Config() const noexcept { return m_config; }
        void SetConfig(LocalSeamWarpConfig config) noexcept { m_config = SanitizeConfig(config); }

        bool IsEnabled() const noexcept { return m_isEnabled; }
        void SetEnabled(bool enabled) noexcept { m_isEnabled = enabled; }

        std::string const& LocalHostId() const noexcept { return m_localHostId; }
        std::vector<LocalSeamDisplay> const& Displays() const noexcept { return m_displays; }
        std::vector<LocalIntraHostSeam> const& IntraHostSeams() const noexcept { return m_intraHostSeams; }
        std::optional<Point2D> const& LastPoint() const noexcept { return m_lastPoint; }
        std::optional<std::string> const& LastDisplayKey() const noexcept { return m_lastDisplayKey; }
        std::optional<LocalSeamHysteresisLatch> const& ActiveLatch() const noexcept { return m_activeLatch; }

        void UpdateDisplays(std::vector<LocalSeamDisplay> const& newDisplays, std::string localHostId)
        {
            m_localHostId = std::move(localHostId);
            m_displays.clear();
            std::set<std::string> validKeys;
            for (auto const& d : newDisplays)
            {
                if (!d.isActive) continue;
                if (!m_localHostId.empty() && d.hostId != m_localHostId) continue;
                m_displays.push_back(d);
                validKeys.insert(d.displayKey);
            }
            m_intraHostSeams = ResolveIntraHostSeams(
                m_displays,
                m_localHostId,
                m_config.seamTouchGapMaxMm,
                m_config.seamMinOverlapMm);

            if (m_lastDisplayKey.has_value() && !validKeys.contains(*m_lastDisplayKey))
            {
                ResetTracking();
            }
            else if (m_activeLatch.has_value()
                && (!validKeys.contains(m_activeLatch->sourceDisplayKey)
                    || !validKeys.contains(m_activeLatch->targetDisplayKey)))
            {
                m_activeLatch.reset();
            }
        }

        void UpdateLayout(
            PeerProtocol::UnifiedWorkspaceLayout const& layout,
            PeerProtocol::PeerHostTopology const& localTopology)
        {
            UpdateDisplays(LocalSeamDisplay::BuildLocalDisplays(layout, localTopology), localTopology.hostId);
        }

        void ResetTracking() noexcept
        {
            m_lastPoint.reset();
            m_lastDisplayKey.reset();
            m_activeLatch.reset();
        }

        std::optional<LocalSeamWarpResult> ProcessCursorMove(
            Point2D currentPoint,
            int64_t nowMs,
            SoftKvm::KvmState softKvmState,
            bool isHittingCrossDeviceSeam = false)
        {
            return ProcessCursorMove(
                currentPoint,
                nowMs,
                IsSuppressedBySoftKvm(softKvmState) || isHittingCrossDeviceSeam);
        }

        std::optional<LocalSeamWarpResult> ProcessCursorMove(
            Point2D currentPoint,
            int64_t nowMs,
            bool isSuppressedBySoftKvm)
        {
            // 1. Soft KVM 绝对互斥门控：静音让位并清空追踪基准，防止恢复 Locked 后拿旧坐标误跳
            if (isSuppressedBySoftKvm)
            {
                m_lastPoint.reset();
                m_lastDisplayKey.reset();
                return std::nullopt;
            }
            if (!m_isEnabled)
            {
                m_lastPoint.reset();
                m_lastDisplayKey.reset();
                return std::nullopt;
            }
            if (!currentPoint.IsFinite())
            {
                return std::nullopt;
            }

            LocalSeamDisplay const* currentDisplay = FindDisplayContaining(currentPoint);
            if (!currentDisplay)
            {
                return std::nullopt;
            }

            // 2. 更新方向滞回锁存
            UpdateHysteresisLatch(*currentDisplay, currentPoint);

            if (!m_lastPoint.has_value() || !m_lastDisplayKey.has_value())
            {
                m_lastPoint = currentPoint;
                m_lastDisplayKey = currentDisplay->displayKey;
                return std::nullopt;
            }

            if (*m_lastDisplayKey == currentDisplay->displayKey)
            {
                m_lastPoint = currentPoint;
                return std::nullopt;
            }

            // 3. 跨屏查找同主机 intraHost 接缝
            LocalSeamDisplay const* srcDisplay = FindDisplayByKey(*m_lastDisplayKey);
            if (!srcDisplay)
            {
                m_lastPoint = currentPoint;
                m_lastDisplayKey = currentDisplay->displayKey;
                return std::nullopt;
            }

            LocalIntraHostSeam const* matchedSeam = nullptr;
            PeerLayout::AdjacencyEdge sourceEdge{ PeerLayout::AdjacencyEdge::Right };
            PeerLayout::AdjacencyEdge targetEdge{ PeerLayout::AdjacencyEdge::Left };
            for (auto const& seam : m_intraHostSeams)
            {
                if (auto edges = seam.Edges(srcDisplay->displayKey, currentDisplay->displayKey))
                {
                    matchedSeam = &seam;
                    sourceEdge = edges->first;
                    targetEdge = edges->second;
                    break;
                }
            }
            if (!matchedSeam)
            {
                m_lastPoint = currentPoint;
                m_lastDisplayKey = currentDisplay->displayKey;
                return std::nullopt;
            }

            // 4. 防回弹冷却窗 + 方向滞回检查
            if (m_activeLatch.has_value())
            {
                int64_t const elapsedMs = (nowMs >= m_activeLatch->warpTimestampMs)
                    ? (nowMs - m_activeLatch->warpTimestampMs) : 0;
                bool const inCooldown = elapsedMs < m_config.cooldownMs;
                bool const isSameSeam = (m_activeLatch->seamId == matchedSeam->seamId);
                if (isSameSeam && (inCooldown || !m_activeLatch->hasClearedHysteresis))
                {
                    m_lastPoint = currentPoint;
                    m_lastDisplayKey = currentDisplay->displayKey;
                    return std::nullopt;
                }
            }

            // 5. 物理毫米线性重映射
            auto warped = ComputeWarpedPoint(
                *m_lastPoint,
                currentPoint,
                *srcDisplay,
                *currentDisplay,
                matchedSeam->axis,
                sourceEdge,
                targetEdge);
            if (!warped.has_value())
            {
                m_lastPoint = currentPoint;
                m_lastDisplayKey = currentDisplay->displayKey;
                return std::nullopt;
            }

            double const deltaAlongSeam = (matchedSeam->axis == PeerLayout::WorkspaceSeamAxis::Vertical)
                ? (warped->first.y - currentPoint.y)
                : (warped->first.x - currentPoint.x);

            if (std::fabs(deltaAlongSeam) < m_config.minWarpDeltaPx)
            {
                m_lastPoint = currentPoint;
                m_lastDisplayKey = currentDisplay->displayKey;
                return std::nullopt;
            }

            // 6. 开启防回弹冷却窗与方向滞回锁存
            double const entryDepth = currentDisplay->DepthFromEdge(targetEdge, warped->first);
            bool const alreadyCleared = (m_config.hysteresisDistancePx <= 0.0)
                || (entryDepth >= m_config.hysteresisDistancePx);

            m_activeLatch = LocalSeamHysteresisLatch{
                matchedSeam->seamId,
                srcDisplay->displayKey,
                currentDisplay->displayKey,
                sourceEdge,
                targetEdge,
                nowMs,
                alreadyCleared
            };
            m_lastPoint = warped->first;
            m_lastDisplayKey = currentDisplay->displayKey;

            LocalSeamWarpResult result{};
            result.sourceDisplayKey = srcDisplay->displayKey;
            result.targetDisplayKey = currentDisplay->displayKey;
            result.seamId = matchedSeam->seamId;
            result.axis = matchedSeam->axis;
            result.sourceEdge = sourceEdge;
            result.targetEdge = targetEdge;
            result.mappedPhysicalMm = warped->second;
            result.warpedPoint = warped->first;
            result.originalPoint = currentPoint;
            result.deltaAlongSeamPx = deltaAlongSeam;
            return result;
        }

        bool operator==(LocalSeamWarpEngine const&) const = default;

    private:
        static LocalSeamWarpConfig SanitizeConfig(LocalSeamWarpConfig cfg) noexcept
        {
            if (cfg.cooldownMs < 0) cfg.cooldownMs = 0;
            if (!std::isfinite(cfg.hysteresisDistancePx) || cfg.hysteresisDistancePx < 0.0) cfg.hysteresisDistancePx = 12.0;
            if (!std::isfinite(cfg.entryInsetPx) || cfg.entryInsetPx < 0.0) cfg.entryInsetPx = 1.0;
            if (!std::isfinite(cfg.ppiRecommendationThreshold) || cfg.ppiRecommendationThreshold < 0.0) cfg.ppiRecommendationThreshold = kDefaultPpiRecommendationThreshold;
            if (!std::isfinite(cfg.seamTouchGapMaxMm) || cfg.seamTouchGapMaxMm < 0.0) cfg.seamTouchGapMaxMm = PeerLayout::kSeamTouchGapMaxMm;
            if (!std::isfinite(cfg.seamMinOverlapMm) || cfg.seamMinOverlapMm < 0.0) cfg.seamMinOverlapMm = PeerLayout::kSeamMinOverlapMm;
            if (!std::isfinite(cfg.minWarpDeltaPx) || cfg.minWarpDeltaPx < 0.0) cfg.minWarpDeltaPx = 0.0;
            return cfg;
        }

        LocalSeamDisplay const* FindDisplayByKey(std::string_view key) const noexcept
        {
            for (auto const& d : m_displays)
            {
                if (d.displayKey == key) return &d;
            }
            return nullptr;
        }

        LocalSeamDisplay const* FindDisplayContaining(Point2D const& pt) const noexcept
        {
            for (auto const& d : m_displays)
            {
                if (d.Contains(pt)) return &d;
            }
            for (auto const& d : m_displays)
            {
                if (d.ContainsInclusive(pt)) return &d;
            }
            return nullptr;
        }

        void UpdateHysteresisLatch(LocalSeamDisplay const& display, Point2D const& pt) noexcept
        {
            if (!m_activeLatch.has_value()) return;
            if (display.displayKey == m_activeLatch->targetDisplayKey)
            {
                if (display.DepthFromEdge(m_activeLatch->targetEntryEdge, pt) >= m_config.hysteresisDistancePx)
                {
                    m_activeLatch->hasClearedHysteresis = true;
                }
            }
            else if (display.displayKey == m_activeLatch->sourceDisplayKey)
            {
                if (display.DepthFromEdge(m_activeLatch->sourceExitEdge, pt) >= m_config.hysteresisDistancePx)
                {
                    m_activeLatch->hasClearedHysteresis = true;
                }
            }
            else
            {
                m_activeLatch.reset();
            }
        }

        std::optional<std::pair<Point2D, double>> ComputeWarpedPoint(
            Point2D const& prevPoint,
            Point2D const& currentPoint,
            LocalSeamDisplay const& source,
            LocalSeamDisplay const& target,
            PeerLayout::WorkspaceSeamAxis axis,
            PeerLayout::AdjacencyEdge sourceEdge,
            PeerLayout::AdjacencyEdge targetEdge) const noexcept
        {
            double const inset = m_config.entryInsetPx;
            if (axis == PeerLayout::WorkspaceSeamAxis::Vertical)
            {
                double const edgeX = (sourceEdge == PeerLayout::AdjacencyEdge::Right)
                    ? source.MaxBoundsX() : source.boundsX;
                double const dx = currentPoint.x - prevPoint.x;
                double crossY = prevPoint.y;
                if (std::fabs(dx) > 1e-6)
                {
                    double const t = Detail::Clamp((edgeX - prevPoint.x) / dx, 0.0, 1.0);
                    crossY = prevPoint.y + t * (currentPoint.y - prevPoint.y);
                }

                auto mapped = MapSourceCoordToTarget(
                    crossY,
                    source.boundsY, source.boundsH, source.yMm, source.heightMm,
                    target.boundsY, target.boundsH, target.yMm, target.heightMm);
                if (!mapped.has_value()) return std::nullopt;

                double const safeInset = std::min(inset, target.boundsW * 0.25);
                double const minTargetX = target.boundsX + safeInset;
                double const maxTargetX = std::max(minTargetX, target.MaxBoundsX() - safeInset);
                double const preferredX = (targetEdge == PeerLayout::AdjacencyEdge::Left)
                    ? std::max(currentPoint.x, minTargetX)
                    : std::min(currentPoint.x, maxTargetX);
                double const clampedX = Detail::Clamp(preferredX, minTargetX, maxTargetX);
                double const maxValidY = (target.boundsH > 1.0) ? (target.MaxBoundsY() - 1.0) : target.MaxBoundsY();
                double const clampedY = Detail::Clamp(mapped->targetCoord, target.boundsY, maxValidY);
                if (!std::isfinite(clampedX) || !std::isfinite(clampedY)) return std::nullopt;
                return std::make_pair(Point2D{ clampedX, clampedY }, mapped->mappedMm);
            }
            else
            {
                double const edgeY = (sourceEdge == PeerLayout::AdjacencyEdge::Bottom)
                    ? source.MaxBoundsY() : source.boundsY;
                double const dy = currentPoint.y - prevPoint.y;
                double crossX = prevPoint.x;
                if (std::fabs(dy) > 1e-6)
                {
                    double const t = Detail::Clamp((edgeY - prevPoint.y) / dy, 0.0, 1.0);
                    crossX = prevPoint.x + t * (currentPoint.x - prevPoint.x);
                }

                auto mapped = MapSourceCoordToTarget(
                    crossX,
                    source.boundsX, source.boundsW, source.xMm, source.widthMm,
                    target.boundsX, target.boundsW, target.xMm, target.widthMm);
                if (!mapped.has_value()) return std::nullopt;

                double const safeInset = std::min(inset, target.boundsH * 0.25);
                double const minTargetY = target.boundsY + safeInset;
                double const maxTargetY = std::max(minTargetY, target.MaxBoundsY() - safeInset);
                double const preferredY = (targetEdge == PeerLayout::AdjacencyEdge::Top)
                    ? std::max(currentPoint.y, minTargetY)
                    : std::min(currentPoint.y, maxTargetY);
                double const maxValidX = (target.boundsW > 1.0) ? (target.MaxBoundsX() - 1.0) : target.MaxBoundsX();
                double const clampedX = Detail::Clamp(mapped->targetCoord, target.boundsX, maxValidX);
                double const clampedY = Detail::Clamp(preferredY, minTargetY, maxTargetY);
                if (!std::isfinite(clampedX) || !std::isfinite(clampedY)) return std::nullopt;
                return std::make_pair(Point2D{ clampedX, clampedY }, mapped->mappedMm);
            }
        }

        LocalSeamWarpConfig m_config{};
        bool m_isEnabled{ true };
        std::string m_localHostId;
        std::vector<LocalSeamDisplay> m_displays;
        std::vector<LocalIntraHostSeam> m_intraHostSeams;
        std::optional<Point2D> m_lastPoint;
        std::optional<std::string> m_lastDisplayKey;
        std::optional<LocalSeamHysteresisLatch> m_activeLatch;
    };
} // namespace LocalSeamWarp
