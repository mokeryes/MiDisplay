#pragma once

// MiDisplay Peer Link 物理毫米坐标映射、重叠边缝计算、RTT 滞回选路与跨主机 DDC 物理屏匹配引擎。
// 100% 便携式 C++20，零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC v143) 直接编译和单元测试。

#include "PeerProtocol.h"
#include "PhysicalTopology.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace PeerLayout
{
    // =========================================================================
    // 1. RTT 滞回端点选路器（Wire Contract Section 1.3）
    // =========================================================================

    inline constexpr double kDirectLinkLocalBonusUs = 500.0;
    inline constexpr double kWiredLanBonusUs = 200.0;
    inline constexpr double kHysteresisMarginUs = 300.0;
    inline constexpr int kMinHealthyProbesForUpgrade = 2;
    inline constexpr uint64_t kEndpointStaleTimeoutMs = 6500;

    // 严格介质分级：wired + link-local (Tier 0) > wired LAN (Tier 1) > wifi / unknown (Tier 2)。
    // 高一级的健康端点绝对优于低一级，RTT 仅在同级内部比较。
    inline int EndpointMediumTier(bool isWired, bool isLinkLocal) noexcept
    {
        if (isWired) return isLinkLocal ? 0 : 1;
        return 2;
    }

    // 纯函数：是否允许把“当前活跃连接”切换为“候选连接”。
    // 铁律：活跃连接健康时绝不降级（有线 -> Wi-Fi、有线直连 -> 有线局域网均禁止），
    // 仅允许 Wi-Fi -> 有线、有线局域网 -> 有线直连升轨，或同级内候选明显更优（滞回 kHysteresisMarginUs）。
    // 活跃连接已不健康（断开 / 心跳超时）时允许任何候选接管（拔线后快速回退无线）。
    inline bool ShouldSwitchActiveConnection(
        bool activeIsWired,
        bool activeIsLinkLocal,
        bool candidateIsWired,
        bool candidateIsLinkLocal,
        bool activeHealthy = true,
        double activeCostUs = 0.0,
        double candidateCostUs = 0.0) noexcept
    {
        if (!activeHealthy) return true;
        int const activeTier = EndpointMediumTier(activeIsWired, activeIsLinkLocal);
        int const candidateTier = EndpointMediumTier(candidateIsWired, candidateIsLinkLocal);
        if (candidateTier < activeTier) return true;
        if (candidateTier > activeTier) return false;
        return candidateCostUs + kHysteresisMarginUs < activeCostUs;
    }

    inline double ComputeEndpointCostUs(double ewmaRttUs, bool isLinkLocal, bool isWiredHint) noexcept
    {
        double cost = ewmaRttUs;
        if (isLinkLocal && isWiredHint)
        {
            cost -= kDirectLinkLocalBonusUs;
        }
        else if (isWiredHint)
        {
            cost -= kWiredLanBonusUs;
        }
        return cost;
    }

    struct CandidateEndpoint
    {
        std::string ip;
        uint16_t ctrlPort{ PeerProtocol::kTcpControlPort };
        uint16_t bulkPort{ PeerProtocol::kTcpBulkPort };
        bool isLinkLocal{ false };
        bool isWiredHint{ false };
        double ewmaRttUs{ 10000.0 };
        bool hasRttSample{ false };
        int consecutiveHealthyProbes{ 0 };
        uint64_t lastSeenMs{ 0 };
        uint64_t lastPongMs{ 0 };
        bool failed{ false };

        double EffectiveCostUs() const noexcept
        {
            return ComputeEndpointCostUs(ewmaRttUs, isLinkLocal, isWiredHint);
        }

        int MediumTier() const noexcept
        {
            return EndpointMediumTier(isWiredHint, isLinkLocal);
        }
    };

    class EndpointSelector
    {
    public:
        void UpsertBeacon(
            std::string const& ip,
            uint16_t ctrlPort,
            uint16_t bulkPort,
            bool isLinkLocal,
            bool isWiredHint,
            uint64_t nowMs,
            bool fromBeacon = true)
        {
            auto& ep = m_endpoints[ip];
            bool const existed = !ep.ip.empty();
            if (!existed)
            {
                ep.ip = ip;
                ep.ewmaRttUs = isLinkLocal ? 400.0 : (isWiredHint ? 1200.0 : 4000.0);
            }
            ep.ctrlPort = ctrlPort;
            ep.bulkPort = bulkPort;
            if (fromBeacon || !existed)
            {
                ep.isLinkLocal = isLinkLocal;
                ep.isWiredHint = isWiredHint;
            }
            else
            {
                // 非 beacon（TCP 扫描 / 握手回调）无法判断介质，仅允许“升级”为有线/直连，
                // 绝不把已被 beacon 确认的 isWiredHint / isLinkLocal 抹回 false。
                ep.isLinkLocal = ep.isLinkLocal || isLinkLocal;
                ep.isWiredHint = ep.isWiredHint || isWiredHint;
            }
            ep.lastSeenMs = nowMs;
            ep.failed = false;
        }

        void RecordRttSample(std::string const& ip, double rttUs, uint64_t nowMs)
        {
            auto it = m_endpoints.find(ip);
            if (it == m_endpoints.end())
            {
                return;
            }
            auto& ep = it->second;
            double clamped = std::max(10.0, rttUs);
            if (!ep.hasRttSample)
            {
                ep.ewmaRttUs = clamped;
                ep.hasRttSample = true;
            }
            else
            {
                ep.ewmaRttUs = 0.7 * ep.ewmaRttUs + 0.3 * clamped;
            }
            ep.consecutiveHealthyProbes += 1;
            ep.lastSeenMs = nowMs;
            ep.lastPongMs = nowMs;
            ep.failed = false;
        }

        void MarkEndpointFailed(std::string const& ip)
        {
            auto it = m_endpoints.find(ip);
            if (it != m_endpoints.end())
            {
                it->second.failed = true;
                it->second.consecutiveHealthyProbes = 0;
            }
            if (m_activeIp == ip)
            {
                m_activeIp.clear();
            }
        }

        void Clear()
        {
            m_endpoints.clear();
            m_activeIp.clear();
        }

        std::optional<CandidateEndpoint> ActiveEndpoint() const
        {
            if (m_activeIp.empty()) return std::nullopt;
            auto it = m_endpoints.find(m_activeIp);
            if (it == m_endpoints.end()) return std::nullopt;
            return it->second;
        }

        std::vector<CandidateEndpoint> AllEndpoints() const
        {
            std::vector<CandidateEndpoint> out;
            out.reserve(m_endpoints.size());
            for (auto const& [_, ep] : m_endpoints)
            {
                out.push_back(ep);
            }
            return out;
        }

        // 执行滞回选路决策；若活跃端点发生变化返回新选中的端点，否则返回当前活跃端点。
        std::optional<CandidateEndpoint> SelectBest(uint64_t nowMs, bool* outSwitched = nullptr)
        {
            if (outSwitched) *outSwitched = false;

            auto isAlive = [nowMs](CandidateEndpoint const& ep) noexcept {
                if (ep.failed) return false;
                if (nowMs < ep.lastSeenMs) return true;
                return (nowMs - ep.lastSeenMs) <= kEndpointStaleTimeoutMs;
            };

            CandidateEndpoint const* current = nullptr;
            if (!m_activeIp.empty())
            {
                auto it = m_endpoints.find(m_activeIp);
                if (it != m_endpoints.end() && isAlive(it->second))
                {
                    current = &it->second;
                }
                else
                {
                    m_activeIp.clear();
                }
            }

            // 若当前无可用活跃端点，立即挑选代价最低的存活端点（瞬间故障切换）
            if (!current)
            {
                CandidateEndpoint const* best = nullptr;
                for (auto const& [_, ep] : m_endpoints)
                {
                    if (!isAlive(ep)) continue;
                    if (!best || ep.MediumTier() < best->MediumTier()
                        || (ep.MediumTier() == best->MediumTier() && ep.EffectiveCostUs() < best->EffectiveCostUs())
                        || (ep.MediumTier() == best->MediumTier() && ep.EffectiveCostUs() == best->EffectiveCostUs() && ep.ip < best->ip))
                    {
                        best = &ep;
                    }
                }
                if (best)
                {
                    m_activeIp = best->ip;
                    if (outSwitched) *outSwitched = true;
                    return *best;
                }
                return std::nullopt;
            }

            // 已有健康活跃端点：仅当候选连续健康 >= 2 次且（介质层级更高 或 同级内 candidateCost + 300 < activeCost）时升级切换
            double activeCost = current->EffectiveCostUs();
            CandidateEndpoint const* bestUpgrade = nullptr;
            for (auto const& [_, ep] : m_endpoints)
            {
                if (ep.ip == current->ip || !isAlive(ep)) continue;
                if (ep.consecutiveHealthyProbes < kMinHealthyProbesForUpgrade) continue;
                double candCost = ep.EffectiveCostUs();
                // 严格介质分级：健康活跃端点绝不降级到更低介质层级
                if (ShouldSwitchActiveConnection(
                        current->isWiredHint, current->isLinkLocal,
                        ep.isWiredHint, ep.isLinkLocal,
                        true, activeCost, candCost))
                {
                    if (!bestUpgrade
                        || ep.MediumTier() < bestUpgrade->MediumTier()
                        || (ep.MediumTier() == bestUpgrade->MediumTier() && candCost < bestUpgrade->EffectiveCostUs()))
                    {
                        bestUpgrade = &ep;
                    }
                }
            }

            if (bestUpgrade)
            {
                m_activeIp = bestUpgrade->ip;
                if (outSwitched) *outSwitched = true;
                return *bestUpgrade;
            }
            return *current;
        }

    private:
        std::unordered_map<std::string, CandidateEndpoint> m_endpoints;
        std::string m_activeIp;
    };

    // =========================================================================
    // 2. 物理毫米 (mm) 坐标映射、重叠边缝与多主机布局冲突解决（Section 3.2）
    // =========================================================================

    enum class AdjacencyEdge : int
    {
        Right = 0,
        Left = 1,
        Top = 2,
        Bottom = 3,
    };

    inline std::string EdgeToString(AdjacencyEdge edge)
    {
        switch (edge)
        {
        case AdjacencyEdge::Right: return "right";
        case AdjacencyEdge::Left: return "left";
        case AdjacencyEdge::Top: return "top";
        case AdjacencyEdge::Bottom: return "bottom";
        }
        return "right";
    }

    inline AdjacencyEdge ParseEdge(std::string_view text) noexcept
    {
        if (text == "left") return AdjacencyEdge::Left;
        if (text == "top") return AdjacencyEdge::Top;
        if (text == "bottom") return AdjacencyEdge::Bottom;
        return AdjacencyEdge::Right;
    }

    inline AdjacencyEdge OppositeEdge(AdjacencyEdge edge) noexcept
    {
        switch (edge)
        {
        case AdjacencyEdge::Right: return AdjacencyEdge::Left;
        case AdjacencyEdge::Left: return AdjacencyEdge::Right;
        case AdjacencyEdge::Top: return AdjacencyEdge::Bottom;
        case AdjacencyEdge::Bottom: return AdjacencyEdge::Top;
        }
        return AdjacencyEdge::Left;
    }

    // 计算首次配对的默认物理邻接（peer 位于 anchor 右侧，按毫米垂直居中对齐）
    inline PeerProtocol::SharedPeerLayout MakeDefaultLayout(
        std::string const& anchorHostId,
        PeerProtocol::PeerDisplayDescriptor const& anchorDisplay,
        std::string const& peerHostId,
        PeerProtocol::PeerDisplayDescriptor const& peerDisplay,
        int64_t nowMs)
    {
        PeerProtocol::SharedPeerLayout layout{};
        layout.revision = 0;
        layout.updatedByHostId = anchorHostId;
        layout.updatedAtMs = nowMs;
        layout.adjacency.anchorHostId = anchorHostId;
        layout.adjacency.anchorDisplayKey = anchorDisplay.displayKey;
        layout.adjacency.peerHostId = peerHostId;
        layout.adjacency.peerDisplayKey = peerDisplay.displayKey;
        layout.adjacency.edgeOnAnchor = "right";
        double anchorH = anchorDisplay.orientedHeightMm > 0.0 ? anchorDisplay.orientedHeightMm : 336.0;
        double peerH = peerDisplay.orientedHeightMm > 0.0 ? peerDisplay.orientedHeightMm : 336.0;
        layout.adjacency.offsetMm = (anchorH - peerH) * 0.5;
        return layout;
    }

    // 冲突仲裁：revision 高者胜；相同则 updatedAtMs 高者胜；再相同则 updatedByHostId 字典序大者胜
    inline bool IsRemoteLayoutNewer(
        PeerProtocol::SharedPeerLayout const& local,
        PeerProtocol::SharedPeerLayout const& remote) noexcept
    {
        if (remote.revision != local.revision)
        {
            return remote.revision > local.revision;
        }
        if (remote.updatedAtMs != local.updatedAtMs)
        {
            return remote.updatedAtMs > local.updatedAtMs;
        }
        return remote.updatedByHostId > local.updatedByHostId;
    }

    inline PeerProtocol::SharedPeerLayout ResolveLayoutConflict(
        PeerProtocol::SharedPeerLayout const& local,
        PeerProtocol::SharedPeerLayout const& remote)
    {
        return IsRemoteLayoutNewer(local, remote) ? remote : local;
    }

    struct MappedCursorPoint
    {
        double x{ 0.0 };
        double y{ 0.0 };
        double normalizedEdgeRatio{ 0.0 }; // [0, 1]
        bool insideOverlapSeam{ false };
    };

    inline double SafeMmExtent(double mm, double boundsPx, double dpiScale = 1.0) noexcept
    {
        if (mm > 0.0 && std::isfinite(mm)) return mm;
        double const safeScale = (std::isfinite(dpiScale) && dpiScale > 1.0) ? dpiScale : 1.0;
        return (boundsPx > 0.0 ? boundsPx : 1080.0) / (96.0 * safeScale) * 25.4;
    }

    // 根据 PeerDisplayDescriptor 的 boundsW/pixelWidth/scaleFactor 判断 bounds 是否为物理像素，
    // 避免 Windows Per-Monitor DPI 下无 EDID 4K 150%/200% 屏回退为 40 寸巨屏，同时不对 macOS Retina 点坐标重复除。
    inline double EffectiveBoundsDpiScale(PeerProtocol::PeerDisplayDescriptor const& d) noexcept
    {
        if (!std::isfinite(d.scaleFactor) || d.scaleFactor <= 1.0) return 1.0;
        if (d.boundsW > 0.0 && d.pixelWidth > 0)
        {
            double const ratio = static_cast<double>(d.pixelWidth) / d.boundsW;
            if (ratio > 1.1)
            {
                return std::max(1.0, d.scaleFactor / ratio);
            }
        }
        return d.scaleFactor;
    }

    inline double ClampLogicalCoord(double value, double origin, double span) noexcept
    {
        double maxVal = origin + std::max(0.0, span - 1.0);
        return std::clamp(value, origin, maxVal);
    }

    // Anchor -> Peer 物理毫米精确跨屏坐标映射（Wire Contract Section 3.2）
    inline MappedCursorPoint MapAnchorToPeer(
        PeerProtocol::PeerDisplayDescriptor const& anchor,
        PeerProtocol::PeerDisplayDescriptor const& peer,
        AdjacencyEdge edgeOnAnchor,
        double offsetMm,
        double anchorX,
        double anchorY) noexcept
    {
        MappedCursorPoint out{};
        bool verticalSeam = (edgeOnAnchor == AdjacencyEdge::Right || edgeOnAnchor == AdjacencyEdge::Left);

        if (verticalSeam)
        {
            double anchorSpan = std::max(1.0, anchor.boundsH);
            double peerSpan = std::max(1.0, peer.boundsH);
            double anchorMm = SafeMmExtent(anchor.orientedHeightMm, anchorSpan, EffectiveBoundsDpiScale(anchor));
            double peerMm = SafeMmExtent(peer.orientedHeightMm, peerSpan, EffectiveBoundsDpiScale(peer));

            double t = std::clamp((anchorY - anchor.boundsY) / anchorSpan, 0.0, 1.0);
            double pMm = t * anchorMm;
            double qMm = pMm - offsetMm;
            out.insideOverlapSeam = (qMm >= 0.0 && qMm <= peerMm);
            double u = std::clamp(qMm / peerMm, 0.0, 1.0);
            out.normalizedEdgeRatio = u;
            out.y = ClampLogicalCoord(peer.boundsY + u * peerSpan, peer.boundsY, peerSpan);

            if (edgeOnAnchor == AdjacencyEdge::Right)
            {
                out.x = ClampLogicalCoord(peer.boundsX + 1.0, peer.boundsX, std::max(1.0, peer.boundsW));
            }
            else
            {
                out.x = ClampLogicalCoord(peer.boundsX + peer.boundsW - 1.0, peer.boundsX, std::max(1.0, peer.boundsW));
            }
        }
        else
        {
            double anchorSpan = std::max(1.0, anchor.boundsW);
            double peerSpan = std::max(1.0, peer.boundsW);
            double anchorMm = SafeMmExtent(anchor.orientedWidthMm, anchorSpan, EffectiveBoundsDpiScale(anchor));
            double peerMm = SafeMmExtent(peer.orientedWidthMm, peerSpan, EffectiveBoundsDpiScale(peer));

            double t = std::clamp((anchorX - anchor.boundsX) / anchorSpan, 0.0, 1.0);
            double pMm = t * anchorMm;
            double qMm = pMm - offsetMm;
            out.insideOverlapSeam = (qMm >= 0.0 && qMm <= peerMm);
            double u = std::clamp(qMm / peerMm, 0.0, 1.0);
            out.normalizedEdgeRatio = u;
            out.x = ClampLogicalCoord(peer.boundsX + u * peerSpan, peer.boundsX, peerSpan);

            if (edgeOnAnchor == AdjacencyEdge::Bottom)
            {
                out.y = ClampLogicalCoord(peer.boundsY + 1.0, peer.boundsY, std::max(1.0, peer.boundsH));
            }
            else
            {
                out.y = ClampLogicalCoord(peer.boundsY + peer.boundsH - 1.0, peer.boundsY, std::max(1.0, peer.boundsH));
            }
        }
        return out;
    }

    // Peer -> Anchor 逆向对称物理毫米坐标映射（p_mm = q_mm + offsetMm）
    inline MappedCursorPoint MapPeerToAnchor(
        PeerProtocol::PeerDisplayDescriptor const& anchor,
        PeerProtocol::PeerDisplayDescriptor const& peer,
        AdjacencyEdge edgeOnAnchor,
        double offsetMm,
        double peerX,
        double peerY) noexcept
    {
        MappedCursorPoint out{};
        bool verticalSeam = (edgeOnAnchor == AdjacencyEdge::Right || edgeOnAnchor == AdjacencyEdge::Left);

        if (verticalSeam)
        {
            double anchorSpan = std::max(1.0, anchor.boundsH);
            double peerSpan = std::max(1.0, peer.boundsH);
            double anchorMm = SafeMmExtent(anchor.orientedHeightMm, anchorSpan, EffectiveBoundsDpiScale(anchor));
            double peerMm = SafeMmExtent(peer.orientedHeightMm, peerSpan, EffectiveBoundsDpiScale(peer));

            double u = std::clamp((peerY - peer.boundsY) / peerSpan, 0.0, 1.0);
            double qMm = u * peerMm;
            double pMm = qMm + offsetMm;
            out.insideOverlapSeam = (pMm >= 0.0 && pMm <= anchorMm);
            double t = std::clamp(pMm / anchorMm, 0.0, 1.0);
            out.normalizedEdgeRatio = t;
            out.y = ClampLogicalCoord(anchor.boundsY + t * anchorSpan, anchor.boundsY, anchorSpan);

            if (edgeOnAnchor == AdjacencyEdge::Right)
            {
                out.x = ClampLogicalCoord(anchor.boundsX + anchor.boundsW - 1.0, anchor.boundsX, std::max(1.0, anchor.boundsW));
            }
            else
            {
                out.x = ClampLogicalCoord(anchor.boundsX + 1.0, anchor.boundsX, std::max(1.0, anchor.boundsW));
            }
        }
        else
        {
            double anchorSpan = std::max(1.0, anchor.boundsW);
            double peerSpan = std::max(1.0, peer.boundsW);
            double anchorMm = SafeMmExtent(anchor.orientedWidthMm, anchorSpan, EffectiveBoundsDpiScale(anchor));
            double peerMm = SafeMmExtent(peer.orientedWidthMm, peerSpan, EffectiveBoundsDpiScale(peer));

            double u = std::clamp((peerX - peer.boundsX) / peerSpan, 0.0, 1.0);
            double qMm = u * peerMm;
            double pMm = qMm + offsetMm;
            out.insideOverlapSeam = (pMm >= 0.0 && pMm <= anchorMm);
            double t = std::clamp(pMm / anchorMm, 0.0, 1.0);
            out.normalizedEdgeRatio = t;
            out.x = ClampLogicalCoord(anchor.boundsX + t * anchorSpan, anchor.boundsX, anchorSpan);

            if (edgeOnAnchor == AdjacencyEdge::Bottom)
            {
                out.y = ClampLogicalCoord(anchor.boundsY + anchor.boundsH - 1.0, anchor.boundsY, std::max(1.0, anchor.boundsH));
            }
            else
            {
                out.y = ClampLogicalCoord(anchor.boundsY + 1.0, anchor.boundsY, std::max(1.0, anchor.boundsH));
            }
        }
        return out;
    }

    struct OverlapSeam
    {
        bool hasOverlap{ false };
        double overlapMm{ 0.0 };
        double anchorStartMm{ 0.0 };
        double anchorEndMm{ 0.0 };
        double peerStartMm{ 0.0 };
        double peerEndMm{ 0.0 };
        double anchorStartLogical{ 0.0 };
        double anchorEndLogical{ 0.0 };
        double peerStartLogical{ 0.0 };
        double peerEndLogical{ 0.0 };
    };

    // 计算两块屏幕在物理毫米空间中的有效公共边缝（供设置页 Jade #1A9E6F 绿线与 Phase 4 引导轨使用）
    inline OverlapSeam ComputeOverlapSeam(
        PeerProtocol::PeerDisplayDescriptor const& anchor,
        PeerProtocol::PeerDisplayDescriptor const& peer,
        AdjacencyEdge edgeOnAnchor,
        double offsetMm) noexcept
    {
        OverlapSeam seam{};
        bool verticalSeam = (edgeOnAnchor == AdjacencyEdge::Right || edgeOnAnchor == AdjacencyEdge::Left);
        double anchorOrigin = verticalSeam ? anchor.boundsY : anchor.boundsX;
        double anchorSpan = std::max(1.0, verticalSeam ? anchor.boundsH : anchor.boundsW);
        double peerOrigin = verticalSeam ? peer.boundsY : peer.boundsX;
        double peerSpan = std::max(1.0, verticalSeam ? peer.boundsH : peer.boundsW);
        double anchorMm = SafeMmExtent(
            verticalSeam ? anchor.orientedHeightMm : anchor.orientedWidthMm,
            anchorSpan,
            EffectiveBoundsDpiScale(anchor));
        double peerMm = SafeMmExtent(
            verticalSeam ? peer.orientedHeightMm : peer.orientedWidthMm,
            peerSpan,
            EffectiveBoundsDpiScale(peer));

        double startMm = std::max(0.0, offsetMm);
        double endMm = std::min(anchorMm, offsetMm + peerMm);
        if (endMm <= startMm)
        {
            return seam;
        }

        seam.hasOverlap = true;
        seam.overlapMm = endMm - startMm;
        seam.anchorStartMm = startMm;
        seam.anchorEndMm = endMm;
        seam.peerStartMm = startMm - offsetMm;
        seam.peerEndMm = endMm - offsetMm;

        seam.anchorStartLogical = anchorOrigin + (seam.anchorStartMm / anchorMm) * anchorSpan;
        seam.anchorEndLogical = anchorOrigin + (seam.anchorEndMm / anchorMm) * anchorSpan;
        seam.peerStartLogical = peerOrigin + (seam.peerStartMm / peerMm) * peerSpan;
        seam.peerEndLogical = peerOrigin + (seam.peerEndMm / peerMm) * peerSpan;
        return seam;
    }

    // =========================================================================
    // 3. 跨主机共享物理显示器 DDC 匹配引擎（Section 3.3）
    // =========================================================================

    inline std::string NormalizePnpId(std::string_view raw)
    {
        std::string out;
        out.reserve(raw.size());
        for (char ch : raw)
        {
            if (ch >= 'a' && ch <= 'z') out.push_back(static_cast<char>(ch - 'a' + 'A'));
            else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) out.push_back(ch);
        }
        return out;
    }

    struct CrossHostMonitorMatch
    {
        size_t localIndex{ 0 };
        size_t peerIndex{ 0 };
        bool exactSerialMatch{ false };

        bool operator==(CrossHostMonitorMatch const&) const = default;
    };

    inline std::vector<CrossHostMonitorMatch> MatchCrossHostMonitors(
        std::vector<PeerProtocol::PeerDisplayDescriptor> const& localDisplays,
        std::vector<PeerProtocol::PeerDisplayDescriptor> const& peerDisplays)
    {
        std::vector<CrossHostMonitorMatch> matches;
        std::vector<bool> localUsed(localDisplays.size(), false);
        std::vector<bool> peerUsed(peerDisplays.size(), false);

        // Pass 1: 精确匹配 (7 位 PnP ID + 非零 EDID 序列号)
        for (size_t li = 0; li < localDisplays.size(); ++li)
        {
            std::string lpnp = NormalizePnpId(localDisplays[li].pnpId);
            if (lpnp.size() != 7 || localDisplays[li].serialNumber == 0) continue;
            for (size_t pi = 0; pi < peerDisplays.size(); ++pi)
            {
                if (peerUsed[pi]) continue;
                std::string ppnp = NormalizePnpId(peerDisplays[pi].pnpId);
                if (ppnp == lpnp && peerDisplays[pi].serialNumber != 0
                    && peerDisplays[pi].serialNumber == localDisplays[li].serialNumber)
                {
                    matches.push_back(CrossHostMonitorMatch{ li, pi, true });
                    localUsed[li] = true;
                    peerUsed[pi] = true;
                    break;
                }
            }
        }

        // Pass 2: 同 7 位 PnP ID 唯一回退匹配（双方该 PnP 剩余各仅 1 台，或一侧 serialNumber == 0）
        std::unordered_map<std::string, std::vector<size_t>> localByPnp;
        std::unordered_map<std::string, std::vector<size_t>> peerByPnp;
        for (size_t li = 0; li < localDisplays.size(); ++li)
        {
            if (localUsed[li]) continue;
            std::string pnp = NormalizePnpId(localDisplays[li].pnpId);
            if (pnp.size() == 7) localByPnp[pnp].push_back(li);
        }
        for (size_t pi = 0; pi < peerDisplays.size(); ++pi)
        {
            if (peerUsed[pi]) continue;
            std::string pnp = NormalizePnpId(peerDisplays[pi].pnpId);
            if (pnp.size() == 7) peerByPnp[pnp].push_back(pi);
        }

        for (auto const& [pnp, lIndices] : localByPnp)
        {
            auto pit = peerByPnp.find(pnp);
            if (pit == peerByPnp.end()) continue;
            auto const& pIndices = pit->second;
            if (lIndices.size() == 1 && pIndices.size() == 1)
            {
                auto const& ld = localDisplays[lIndices[0]];
                auto const& pd = peerDisplays[pIndices[0]];
                // 若双方都有非零且不同的序列号，则明确是两台同型号不同物理机，拒绝误配
                if (ld.serialNumber != 0 && pd.serialNumber != 0 && ld.serialNumber != pd.serialNumber)
                {
                    continue;
                }
                matches.push_back(CrossHostMonitorMatch{ lIndices[0], pIndices[0], false });
                localUsed[lIndices[0]] = true;
                peerUsed[pIndices[0]] = true;
            }
        }

        return matches;
    }

    // 收到远端 DdcRelayRequest 时定位本地目标活跃显示器
    inline std::optional<size_t> FindMatchingDisplayForDdcRelay(
        std::vector<PeerProtocol::PeerDisplayDescriptor> const& localDisplays,
        PeerProtocol::DdcRelayRequest const& req)
    {
        if (!req.targetDisplayKey.empty())
        {
            for (size_t i = 0; i < localDisplays.size(); ++i)
            {
                if (localDisplays[i].isActive && localDisplays[i].displayKey == req.targetDisplayKey)
                {
                    return i;
                }
            }
        }

        std::string reqPnp = NormalizePnpId(req.pnpId);
        if (reqPnp.size() != 7)
        {
            return std::nullopt;
        }

        // 优先精确匹配 (pnpId + serialNumber)
        if (req.serialNumber != 0)
        {
            for (size_t i = 0; i < localDisplays.size(); ++i)
            {
                if (!localDisplays[i].isActive) continue;
                if (NormalizePnpId(localDisplays[i].pnpId) == reqPnp
                    && localDisplays[i].serialNumber == req.serialNumber)
                {
                    return i;
                }
            }
        }

        // 唯一 PnP ID 回退匹配
        std::vector<size_t> candidates;
        for (size_t i = 0; i < localDisplays.size(); ++i)
        {
            if (!localDisplays[i].isActive) continue;
            if (NormalizePnpId(localDisplays[i].pnpId) != reqPnp) continue;
            if (req.serialNumber != 0 && localDisplays[i].serialNumber != 0
                && localDisplays[i].serialNumber != req.serialNumber)
            {
                continue;
            }
            candidates.push_back(i);
        }
        if (candidates.size() == 1)
        {
            return candidates[0];
        }
        return std::nullopt;
    }

    // =========================================================================
    // 4. Synergy v2: 网络时钟校准、UnifiedWorkspaceLayout LWW、OS 投影与多屏边缝
    // =========================================================================

    inline constexpr double kSeamTouchGapMaxMm = 15.0;
    inline constexpr double kSeamMinOverlapMm = 20.0;
    inline constexpr double kOsAdjacentGapPx = 8.0;

    // Section 2.4: peerMinusLocalOffsetMs = t2 - (t1 + t3) / 2
    inline int64_t EstimatePeerMinusLocalOffsetMs(
        int64_t t1LocalSentMs,
        int64_t t2PeerRecvMs,
        int64_t t3LocalRecvMs) noexcept
    {
        double midLocal = (static_cast<double>(t1LocalSentMs) + static_cast<double>(t3LocalRecvMs)) * 0.5;
        return static_cast<int64_t>(std::llround(static_cast<double>(t2PeerRecvMs) - midLocal));
    }

    inline int64_t ComputeCanonicalTimestampMs(
        int64_t localEpochMs,
        int64_t clockBiasMs,
        int64_t currentLayoutUpdatedAtMs) noexcept
    {
        return std::max(localEpochMs + clockBiasMs, currentLayoutUpdatedAtMs + 1);
    }

    inline int CompareAsciiLower(std::string_view a, std::string_view b) noexcept
    {
        size_t const n = (std::min)(a.size(), b.size());
        for (size_t i = 0; i < n; ++i)
        {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
        return 0;
    }

    class CanonicalClock
    {
    public:
        void RecordSample(int64_t t1LocalSentMs, int64_t t2PeerRecvMs, int64_t t3LocalRecvMs) noexcept
        {
            if (t1LocalSentMs <= 0 || t2PeerRecvMs <= 0 || t3LocalRecvMs < t1LocalSentMs)
            {
                return;
            }
            int64_t sample = EstimatePeerMinusLocalOffsetMs(t1LocalSentMs, t2PeerRecvMs, t3LocalRecvMs);
            if (!m_hasSample)
            {
                m_peerMinusLocalOffsetMs = sample;
                m_hasSample = true;
            }
            else
            {
                m_peerMinusLocalOffsetMs = static_cast<int64_t>(
                    std::llround(0.5 * static_cast<double>(m_peerMinusLocalOffsetMs)
                        + 0.5 * static_cast<double>(sample)));
            }
        }

        int64_t PeerMinusLocalOffsetMs() const noexcept { return m_peerMinusLocalOffsetMs; }
        bool HasSample() const noexcept { return m_hasSample; }

        int64_t ClockBiasMs(
            std::string_view localHostId,
            std::string_view peerHostId,
            bool connected) noexcept
        {
            if (connected && !localHostId.empty() && !peerHostId.empty())
            {
                int const cmp = CompareAsciiLower(localHostId, peerHostId);
                if (cmp != 0)
                {
                    if (cmp < 0)
                    {
                        m_lastBiasMs = 0;
                    }
                    else
                    {
                        m_lastBiasMs = m_hasSample ? m_peerMinusLocalOffsetMs : m_lastBiasMs;
                    }
                }
            }
            return m_lastBiasMs;
        }

        int64_t CanonicalNowMs(
            int64_t localEpochMs,
            std::string_view localHostId,
            std::string_view peerHostId,
            bool connected,
            int64_t currentLayoutUpdatedAtMs) noexcept
        {
            int64_t bias = ClockBiasMs(localHostId, peerHostId, connected);
            return ComputeCanonicalTimestampMs(localEpochMs, bias, currentLayoutUpdatedAtMs);
        }

        void ResetSample() noexcept
        {
            m_hasSample = false;
            m_peerMinusLocalOffsetMs = 0;
        }

    private:
        bool m_hasSample{ false };
        int64_t m_peerMinusLocalOffsetMs{ 0 };
        int64_t m_lastBiasMs{ 0 };
    };

    // Section 3.2: 严格最新时间戳获胜 (Strict Latest-updatedAtMs-Wins)
    inline bool IsRemoteUnifiedLayoutNewer(
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& local,
        PeerProtocol::UnifiedWorkspaceLayout const& remote) noexcept
    {
        if (!local.has_value() || local->displays.empty())
        {
            return true;
        }
        if (remote.updatedAtMs != local->updatedAtMs)
        {
            return remote.updatedAtMs > local->updatedAtMs;
        }
        return remote.updatedByHostId >= local->updatedByHostId;
    }

    inline PeerProtocol::UnifiedWorkspaceLayout ResolveUnifiedLayoutConflict(
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& local,
        PeerProtocol::UnifiedWorkspaceLayout const& remote)
    {
        return IsRemoteUnifiedLayoutNewer(local, remote) ? remote : *local;
    }

    namespace UnifiedDetail
    {
        inline bool SamePhysicalMonitor(
            std::string_view pnpA,
            uint32_t serialA,
            std::string_view pnpB,
            uint32_t serialB)
        {
            if (serialA == 0 || serialB == 0 || serialA != serialB) return false;
            std::string na = NormalizePnpId(pnpA);
            std::string nb = NormalizePnpId(pnpB);
            return !na.empty() && na == nb;
        }

        inline bool SamePhysicalMonitor(
            std::string_view smartIdA,
            std::string_view pnpA,
            uint32_t serialA,
            std::string_view smartIdB,
            std::string_view pnpB,
            uint32_t serialB)
        {
            auto sa = BleProtocol::NormalizeDeviceId(smartIdA);
            auto sb = BleProtocol::NormalizeDeviceId(smartIdB);
            if (sa.has_value() && sb.has_value() && *sa == *sb)
            {
                return true;
            }
            return SamePhysicalMonitor(pnpA, serialA, pnpB, serialB);
        }

        inline PeerProtocol::UnifiedDisplayPlacement MakePlacementFromDescriptor(
            PeerProtocol::PeerHostTopology const& topo,
            PeerProtocol::PeerDisplayDescriptor const& d,
            double xMm,
            double yMm)
        {
            PeerProtocol::UnifiedDisplayPlacement p{};
            p.hostId = topo.hostId;
            p.hostOs = PeerProtocol::NormalizeOsTag(topo.os);
            p.hostName = topo.hostName;
            p.displayKey = d.displayKey;
            p.pnpId = d.pnpId;
            p.serialNumber = d.serialNumber;
            p.smartMonitorId = BleProtocol::NormalizeDeviceId(d.smartMonitorId).value_or("");
            p.name = d.name;
            p.isBuiltin = d.isBuiltin;
            p.isPrimary = d.isPrimary;
            p.rotationDegrees = d.rotationDegrees;
            double logicalW = d.boundsW > 0.0 ? d.boundsW : static_cast<double>(std::max(1, d.pixelWidth));
            double logicalH = d.boundsH > 0.0 ? d.boundsH : static_cast<double>(std::max(1, d.pixelHeight));
            double dpiScale = EffectiveBoundsDpiScale(d);
            p.logicalW = logicalW;
            p.logicalH = logicalH;
            p.widthMm = SafeMmExtent(d.orientedWidthMm, logicalW, dpiScale);
            p.heightMm = SafeMmExtent(d.orientedHeightMm, logicalH, dpiScale);
            p.xMm = xMm;
            p.yMm = yMm;
            return p;
        }

        inline double Round1(double v) noexcept
        {
            double r = std::round(v * 10.0) / 10.0;
            return (r == 0.0) ? 0.0 : r;
        }

        struct ShiftMm
        {
            double dx{ 0.0 };
            double dy{ 0.0 };
        };

        template <typename FindExistingFn>
        inline std::optional<ShiftMm> ComputeSurvivingReferenceShift(
            std::vector<PeerProtocol::UnifiedDisplayPlacement> const& rawPlacements,
            FindExistingFn const& findExisting)
        {
            PeerProtocol::UnifiedDisplayPlacement const* ref = nullptr;
            PeerProtocol::UnifiedDisplayPlacement const* prevRef = nullptr;

            // 1. 优先选主屏且在 existing 中存活的屏幕
            for (auto const& p : rawPlacements)
            {
                if (!p.isPrimary) continue;
                if (auto const* prev = findExisting(p.hostId, p.displayKey))
                {
                    ref = &p;
                    prevRef = prev;
                    break;
                }
            }
            // 2. 否则选 rawPlacements 中第一个在 existing 中存活的屏幕
            if (!ref)
            {
                for (auto const& p : rawPlacements)
                {
                    if (auto const* prev = findExisting(p.hostId, p.displayKey))
                    {
                        ref = &p;
                        prevRef = prev;
                        break;
                    }
                }
            }

            if (!ref || !prevRef)
            {
                return std::nullopt;
            }
            return ShiftMm{ prevRef->xMm - ref->xMm, prevRef->yMm - ref->yMm };
        }

        inline void ApplyShiftRounded(
            std::vector<PeerProtocol::UnifiedDisplayPlacement>& placements,
            double shiftX,
            double shiftY) noexcept
        {
            for (auto& p : placements)
            {
                p.xMm = Round1(p.xMm + shiftX);
                p.yMm = Round1(p.yMm + shiftY);
            }
        }

        inline bool RectsOverlapByMoreThan(
            PeerProtocol::UnifiedDisplayPlacement const& a,
            PeerProtocol::UnifiedDisplayPlacement const& b,
            double marginMm) noexcept
        {
            double ox = std::min(a.RightMm(), b.RightMm()) - std::max(a.xMm, b.xMm);
            double oy = std::min(a.BottomMm(), b.BottomMm()) - std::max(a.yMm, b.yMm);
            return ox > marginMm && oy > marginMm;
        }

        inline void PushPeerOutOfLocalOverlap(
            PeerProtocol::UnifiedDisplayPlacement& peerRect,
            PeerProtocol::UnifiedDisplayPlacement const& localRect) noexcept
        {
            // 计算向四个方向推离 localRect 的最小平移距离
            double pushRight = localRect.RightMm() - peerRect.xMm;
            double pushLeft = (localRect.xMm - peerRect.widthMm) - peerRect.xMm;
            double pushBottom = localRect.BottomMm() - peerRect.yMm;
            double pushTop = (localRect.yMm - peerRect.heightMm) - peerRect.yMm;

            double bestAbs = std::fabs(pushRight);
            int dir = 0;
            if (std::fabs(pushLeft) < bestAbs) { bestAbs = std::fabs(pushLeft); dir = 1; }
            if (std::fabs(pushBottom) < bestAbs) { bestAbs = std::fabs(pushBottom); dir = 2; }
            if (std::fabs(pushTop) < bestAbs) { bestAbs = std::fabs(pushTop); dir = 3; }

            if (dir == 0) peerRect.xMm += pushRight;
            else if (dir == 1) peerRect.xMm += pushLeft;
            else if (dir == 2) peerRect.yMm += pushBottom;
            else peerRect.yMm += pushTop;
        }
    } // namespace UnifiedDetail

    // Section 3.3: 将单个主机的所有活跃屏幕通过边缝保真 BFS 转换为物理毫米 (mm) 坐标
    inline std::vector<PeerProtocol::UnifiedDisplayPlacement> ConvertHostTopologyToMmPlacements(
        PeerProtocol::PeerHostTopology const& topo,
        double anchorPrimaryXMm = 0.0,
        double anchorPrimaryYMm = 0.0)
    {
        std::vector<PeerProtocol::PeerDisplayDescriptor const*> active;
        for (auto const& d : topo.displays)
        {
            if (d.isActive && !PeerProtocol::IsInvalidDisplayKey(d.displayKey))
            {
                active.push_back(&d);
            }
        }
        if (active.empty()) return {};

        // 选取主屏索引
        size_t primaryIdx = 0;
        bool foundPrimary = false;
        for (size_t i = 0; i < active.size(); ++i)
        {
            if (active[i]->isPrimary)
            {
                primaryIdx = i;
                foundPrimary = true;
                break;
            }
        }
        if (!foundPrimary)
        {
            for (size_t i = 0; i < active.size(); ++i)
            {
                if (std::fabs(active[i]->boundsX) < 1.0 && std::fabs(active[i]->boundsY) < 1.0)
                {
                    primaryIdx = i;
                    break;
                }
            }
        }

        std::vector<bool> placedFlag(active.size(), false);
        std::vector<PeerProtocol::UnifiedDisplayPlacement> placed;
        std::vector<PeerProtocol::PeerDisplayDescriptor const*> placedDesc;
        placed.reserve(active.size());
        placedDesc.reserve(active.size());

        placedFlag[primaryIdx] = true;
        placed.push_back(UnifiedDetail::MakePlacementFromDescriptor(
            topo, *active[primaryIdx], anchorPrimaryXMm, anchorPrimaryYMm));
        placedDesc.push_back(active[primaryIdx]);

        // BFS 优先按 OS bounds 相邻边 (gap <= 8 px/pt) 展开
        bool progress = true;
        while (progress && placed.size() < active.size())
        {
            progress = false;
            for (size_t i = 0; i < active.size(); ++i)
            {
                if (placedFlag[i]) continue;
                auto const& D = *active[i];
                double dW = D.boundsW > 0.0 ? D.boundsW : static_cast<double>(std::max(1, D.pixelWidth));
                double dH = D.boundsH > 0.0 ? D.boundsH : static_cast<double>(std::max(1, D.pixelHeight));
                double dDpiScale = EffectiveBoundsDpiScale(D);
                double dWidthMm = SafeMmExtent(D.orientedWidthMm, dW, dDpiScale);
                double dHeightMm = SafeMmExtent(D.orientedHeightMm, dH, dDpiScale);

                for (size_t pi = 0; pi < placed.size(); ++pi)
                {
                    auto const& A = *placedDesc[pi];
                    auto const& Ap = placed[pi];
                    double aW = std::max(1.0, A.boundsW > 0.0 ? A.boundsW : static_cast<double>(std::max(1, A.pixelWidth)));
                    double aH = std::max(1.0, A.boundsH > 0.0 ? A.boundsH : static_cast<double>(std::max(1, A.pixelHeight)));

                    double vOverlap = std::min(A.boundsY + aH, D.boundsY + dH) - std::max(A.boundsY, D.boundsY);
                    double hOverlap = std::min(A.boundsX + aW, D.boundsX + dW) - std::max(A.boundsX, D.boundsX);

                    bool matched = false;
                    double xMm = 0.0;
                    double yMm = 0.0;

                    if (std::fabs(D.boundsX - (A.boundsX + aW)) <= kOsAdjacentGapPx && vOverlap > -kOsAdjacentGapPx)
                    {
                        // Right of A：按 OS 垂直重叠中点通过 A 换算物理 yRefMm，再用 D 自身高度反推 yMm（跨 PPI 零漂移）
                        double const ovStartOs = std::max(A.boundsY, D.boundsY);
                        double const ovEndOs = std::min(A.boundsY + aH, D.boundsY + dH);
                        double const yRefOs = (ovEndOs >= ovStartOs)
                            ? 0.5 * (ovStartOs + ovEndOs)
                            : std::clamp(D.boundsY + dH * 0.5, A.boundsY, A.boundsY + aH);
                        double const yRefMm = Ap.yMm + ((yRefOs - A.boundsY) / aH) * Ap.heightMm;
                        xMm = Ap.xMm + Ap.widthMm;
                        yMm = yRefMm - ((yRefOs - D.boundsY) / dH) * dHeightMm;
                        matched = true;
                    }
                    else if (std::fabs((D.boundsX + dW) - A.boundsX) <= kOsAdjacentGapPx && vOverlap > -kOsAdjacentGapPx)
                    {
                        // Left of A：跨 PPI 重叠中点反推
                        double const ovStartOs = std::max(A.boundsY, D.boundsY);
                        double const ovEndOs = std::min(A.boundsY + aH, D.boundsY + dH);
                        double const yRefOs = (ovEndOs >= ovStartOs)
                            ? 0.5 * (ovStartOs + ovEndOs)
                            : std::clamp(D.boundsY + dH * 0.5, A.boundsY, A.boundsY + aH);
                        double const yRefMm = Ap.yMm + ((yRefOs - A.boundsY) / aH) * Ap.heightMm;
                        xMm = Ap.xMm - dWidthMm;
                        yMm = yRefMm - ((yRefOs - D.boundsY) / dH) * dHeightMm;
                        matched = true;
                    }
                    else if (std::fabs(D.boundsY - (A.boundsY + aH)) <= kOsAdjacentGapPx && hOverlap > -kOsAdjacentGapPx)
                    {
                        // Bottom of A：按 OS 水平重叠中点通过 A 换算物理 xRefMm，再用 D 自身宽度反推 xMm
                        double const ovStartOs = std::max(A.boundsX, D.boundsX);
                        double const ovEndOs = std::min(A.boundsX + aW, D.boundsX + dW);
                        double const xRefOs = (ovEndOs >= ovStartOs)
                            ? 0.5 * (ovStartOs + ovEndOs)
                            : std::clamp(D.boundsX + dW * 0.5, A.boundsX, A.boundsX + aW);
                        double const xRefMm = Ap.xMm + ((xRefOs - A.boundsX) / aW) * Ap.widthMm;
                        yMm = Ap.yMm + Ap.heightMm;
                        xMm = xRefMm - ((xRefOs - D.boundsX) / dW) * dWidthMm;
                        matched = true;
                    }
                    else if (std::fabs((D.boundsY + dH) - A.boundsY) <= kOsAdjacentGapPx && hOverlap > -kOsAdjacentGapPx)
                    {
                        // Top of A：跨 PPI 重叠中点反推
                        double const ovStartOs = std::max(A.boundsX, D.boundsX);
                        double const ovEndOs = std::min(A.boundsX + aW, D.boundsX + dW);
                        double const xRefOs = (ovEndOs >= ovStartOs)
                            ? 0.5 * (ovStartOs + ovEndOs)
                            : std::clamp(D.boundsX + dW * 0.5, A.boundsX, A.boundsX + aW);
                        double const xRefMm = Ap.xMm + ((xRefOs - A.boundsX) / aW) * Ap.widthMm;
                        yMm = Ap.yMm - dHeightMm;
                        xMm = xRefMm - ((xRefOs - D.boundsX) / dW) * dWidthMm;
                        matched = true;
                    }

                    if (matched)
                    {
                        placedFlag[i] = true;
                        placed.push_back(UnifiedDetail::MakePlacementFromDescriptor(topo, D, xMm, yMm));
                        placedDesc.push_back(&D);
                        progress = true;
                        break;
                    }
                }
            }
        }

        // 回退：非紧贴孤立屏按主屏 mm/px 比例换算偏移
        auto const& Pdesc = *placedDesc[0];
        auto const& P = placed[0];
        double pW = std::max(1.0, Pdesc.boundsW > 0.0 ? Pdesc.boundsW : static_cast<double>(std::max(1, Pdesc.pixelWidth)));
        double mmPerUnit = P.widthMm / pW;
        for (size_t i = 0; i < active.size(); ++i)
        {
            if (placedFlag[i]) continue;
            auto const& D = *active[i];
            double xMm = P.xMm + (D.boundsX - Pdesc.boundsX) * mmPerUnit;
            double yMm = P.yMm + (D.boundsY - Pdesc.boundsY) * mmPerUnit;
            placed.push_back(UnifiedDetail::MakePlacementFromDescriptor(topo, D, xMm, yMm));
        }

        return placed;
    }

    // 跨主机共享物理显示器去重（尊重权威 physicalTopology.mergedGroups 与 activePortId，以及 splitPairs 拆分声明）
    inline void DeduplicateSharedPeerDisplays(
        std::vector<PeerProtocol::UnifiedDisplayPlacement>& localPlacements,
        std::vector<PeerProtocol::UnifiedDisplayPlacement>& peerPlacements,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology = nullptr)
    {
        if (localPlacements.empty() || peerPlacements.empty())
        {
            return;
        }
        std::unordered_set<size_t> droppedLocals;
        std::unordered_set<size_t> droppedPeers;

        for (size_t pi = 0; pi < peerPlacements.size(); ++pi)
        {
            auto const& peerDisp = peerPlacements[pi];
            std::string const peerEp = PhysicalTopology::MakeEndpointKey(peerDisp.hostId, peerDisp.displayKey);
            for (size_t li = 0; li < localPlacements.size(); ++li)
            {
                if (droppedLocals.contains(li)) continue;
                auto const& localDisp = localPlacements[li];
                std::string const localEp = PhysicalTopology::MakeEndpointKey(localDisp.hostId, localDisp.displayKey);

                if (physicalTopology != nullptr)
                {
                    if (auto const* mergedGroup = PhysicalTopology::FindMergedGroupContainingBoth(*physicalTopology, localEp, peerEp))
                    {
                        if (!mergedGroup->activePortId.has_value() || mergedGroup->activePortId->empty())
                        {
                            break;
                        }
                        PeerProtocol::PhysicalPortEntry const* activePort = nullptr;
                        for (auto const& port : mergedGroup->ports)
                        {
                            if (port.portId == *mergedGroup->activePortId)
                            {
                                activePort = &port;
                                break;
                            }
                        }
                        if (activePort != nullptr)
                        {
                            bool const hasEpKey = activePort->endpointKey.has_value() && !activePort->endpointKey->empty();
                            bool const hasHostId = activePort->hostId.has_value() && !activePort->hostId->empty();
                            bool const peerIsPreferredActive = hasEpKey
                                ? (*activePort->endpointKey == peerEp)
                                : (hasHostId && *activePort->hostId == peerDisp.hostId);
                            bool const localIsPreferredActive = hasEpKey
                                ? (*activePort->endpointKey == localEp)
                                : (hasHostId && *activePort->hostId == localDisp.hostId);
                            if (peerIsPreferredActive)
                            {
                                droppedLocals.insert(li);
                            }
                            else if (localIsPreferredActive)
                            {
                                droppedPeers.insert(pi);
                            }
                        }
                        break;
                    }
                }

                if (UnifiedDetail::SamePhysicalMonitor(
                        localDisp.smartMonitorId, localDisp.pnpId, localDisp.serialNumber,
                        peerDisp.smartMonitorId, peerDisp.pnpId, peerDisp.serialNumber))
                {
                    if (physicalTopology != nullptr && PhysicalTopology::ContainsSplitPair(*physicalTopology, localEp, peerEp))
                    {
                        continue;
                    }
                    droppedPeers.insert(pi);
                    break;
                }
            }
        }

        if (!droppedLocals.empty())
        {
            std::vector<PeerProtocol::UnifiedDisplayPlacement> kept;
            kept.reserve(localPlacements.size() - droppedLocals.size());
            for (size_t i = 0; i < localPlacements.size(); ++i)
            {
                if (!droppedLocals.contains(i)) kept.push_back(std::move(localPlacements[i]));
            }
            localPlacements = std::move(kept);
        }
        if (!droppedPeers.empty())
        {
            std::vector<PeerProtocol::UnifiedDisplayPlacement> kept;
            kept.reserve(peerPlacements.size() - droppedPeers.size());
            for (size_t i = 0; i < peerPlacements.size(); ++i)
            {
                if (!droppedPeers.contains(i)) kept.push_back(std::move(peerPlacements[i]));
            }
            peerPlacements = std::move(kept);
        }
    }

    // Section 3.2 & 3.3: 合成或合并多主机 UnifiedWorkspaceLayout
    // - refreshLocalPositionsFromOs == true: 本地 OS 显示设置变更，用 BFS 重新生成本地屏幕坐标，保留对端屏幕并在重叠时推离
    // - refreshLocalPositionsFromOs == false: 连接/重连时保留已有坐标，仅补全缺失主机/屏幕并按活跃占用去重共享外接屏
    inline PeerProtocol::UnifiedWorkspaceLayout SynthesizeOrMergeUnifiedLayout(
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& existing,
        PeerProtocol::PeerHostTopology const& localTopo,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopo,
        int64_t canonicalNowMs,
        bool refreshLocalPositionsFromOs,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const* rememberedOrigins = nullptr,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology = nullptr)
    {
        PeerProtocol::PhysicalTopologyConfig const* effectivePhysicalTopology = nullptr;
        if (physicalTopology != nullptr && !physicalTopology->IsEmpty())
        {
            effectivePhysicalTopology = physicalTopology;
        }
        else if (existing.has_value() && existing->physicalTopology.has_value() && !existing->physicalTopology->IsEmpty())
        {
            effectivePhysicalTopology = &(*existing->physicalTopology);
        }

        PeerProtocol::UnifiedWorkspaceLayout out{};
        out.v = PeerProtocol::kProtocolVersion;
        out.updatedAtMs = canonicalNowMs;
        out.updatedByHostId = localTopo.hostId;
        out.applyToSystem = false;
        if (effectivePhysicalTopology != nullptr)
        {
            out.physicalTopology = *effectivePhysicalTopology;
        }

        auto findExisting = [&](std::string const& hostId, std::string const& displayKey)
            -> PeerProtocol::UnifiedDisplayPlacement const* {
            if (!existing) return nullptr;
            for (auto const& d : existing->displays)
            {
                if (d.hostId == hostId && d.displayKey == displayKey)
                {
                    return &d;
                }
            }
            return nullptr;
        };

        auto findRemembered = [&](std::string const& hostId, std::string const& displayKey)
            -> PeerProtocol::UnifiedDisplayOriginMm const* {
            if (!rememberedOrigins || rememberedOrigins->empty()) return nullptr;
            auto it = rememberedOrigins->find(PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey));
            if (it == rememberedOrigins->end()) return nullptr;
            if (!std::isfinite(it->second.xMm) || !std::isfinite(it->second.yMm)) return nullptr;
            return &it->second;
        };

        constexpr double kSiblingRelocationThresholdMm = PeerProtocol::kSiblingRelocationThresholdMm;

        struct LiveSiblingCandidate
        {
            PeerProtocol::UnifiedDisplayOriginMm origin{};
            bool sameOrientation{ false };
            bool hasCenter{ false };
            double centerX{ 0.0 };
            double centerY{ 0.0 };
        };

        auto findLiveSiblingOrigin = [&](std::string const& hostId, std::string const& displayKey,
                                         double widthMm, double heightMm)
            -> std::optional<LiveSiblingCandidate> {
            if (effectivePhysicalTopology == nullptr || !existing.has_value()) return std::nullopt;
            auto const epKey = PhysicalTopology::MakeEndpointKey(hostId, displayKey);
            auto const* group = PhysicalTopology::FindMergedGroupContaining(*effectivePhysicalTopology, epKey);
            if (group == nullptr) return std::nullopt;
            bool const wantSizeValid = std::isfinite(widthMm) && std::isfinite(heightMm)
                && widthMm > 0.0 && heightMm > 0.0;
            bool const wantLandscape = (widthMm >= heightMm);
            // 同朝向有尺寸兄弟优先；其次异朝向有尺寸兄弟（按物理中心对齐）；最后无尺寸兄弟（永不假装同朝向）。
            std::optional<LiveSiblingCandidate> fallbackWithSize;
            std::optional<LiveSiblingCandidate> fallbackSizeless;
            for (auto const& ep : group->endpointKeys)
            {
                auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                if (!parsed) continue;
                if (parsed->first == hostId && parsed->second == displayKey) continue;
                if (auto const* sib = findExisting(parsed->first, parsed->second))
                {
                    bool const sibHasSize = std::isfinite(sib->widthMm) && std::isfinite(sib->heightMm)
                        && sib->widthMm > 0.0 && sib->heightMm > 0.0;
                    LiveSiblingCandidate cand{};
                    cand.origin = PeerProtocol::UnifiedDisplayOriginMm{ sib->xMm, sib->yMm };
                    if (sibHasSize)
                    {
                        bool const sibLandscape = (sib->widthMm >= sib->heightMm);
                        cand.sameOrientation = wantSizeValid && (sibLandscape == wantLandscape);
                        cand.hasCenter = true;
                        cand.centerX = sib->xMm + sib->widthMm * 0.5;
                        cand.centerY = sib->yMm + sib->heightMm * 0.5;
                        if (wantSizeValid)
                        {
                            cand.origin.xMm = UnifiedDetail::Round1(sib->xMm + (sib->widthMm - widthMm) * 0.5);
                            cand.origin.yMm = UnifiedDetail::Round1(sib->yMm + (sib->heightMm - heightMm) * 0.5);
                        }
                        if (cand.sameOrientation) return cand;
                        if (!fallbackWithSize.has_value()) fallbackWithSize = cand;
                    }
                    else
                    {
                        cand.sameOrientation = false;
                        cand.hasCenter = false;
                        if (!fallbackSizeless.has_value()) fallbackSizeless = cand;
                    }
                }
            }
            if (fallbackWithSize.has_value()) return fallbackWithSize;
            return fallbackSizeless;
        };

        struct RememberedSiblingCandidate
        {
            PeerProtocol::UnifiedDisplayOriginMm origin{};
            int64_t updatedAtMs{ 0 };
            bool sameOrientation{ false };
            bool hasCenter{ false };
            double centerX{ 0.0 };
            double centerY{ 0.0 };
        };

        auto findRememberedSiblingOrigin = [&](std::string const& hostId, std::string const& displayKey,
                                               double itemWidthMm, double itemHeightMm)
            -> std::optional<RememberedSiblingCandidate> {
            if (effectivePhysicalTopology == nullptr || !rememberedOrigins || rememberedOrigins->empty())
                return std::nullopt;
            auto const epKey = PhysicalTopology::MakeEndpointKey(hostId, displayKey);
            auto const* group = PhysicalTopology::FindMergedGroupContaining(*effectivePhysicalTopology, epKey);
            if (group == nullptr) return std::nullopt;
            bool const wantSizeValid = std::isfinite(itemWidthMm) && std::isfinite(itemHeightMm)
                && itemWidthMm > 0.0 && itemHeightMm > 0.0;
            bool const wantLandscape = (itemWidthMm >= itemHeightMm);
            std::optional<RememberedSiblingCandidate> bestSame;
            std::optional<RememberedSiblingCandidate> bestCrossWithSize;
            std::optional<RememberedSiblingCandidate> bestSizeless;
            for (auto const& ep : group->endpointKeys)
            {
                auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                if (!parsed) continue;
                if (parsed->first == hostId && parsed->second == displayKey) continue;
                auto const* rem = findRemembered(parsed->first, parsed->second);
                if (rem == nullptr) continue;

                bool const hasSize = std::isfinite(rem->widthMm) && std::isfinite(rem->heightMm)
                    && rem->widthMm > 0.0 && rem->heightMm > 0.0;
                bool sameOrientation = false;
                bool hasCenter = false;
                double centerX = 0.0;
                double centerY = 0.0;
                PeerProtocol::UnifiedDisplayOriginMm resolved = *rem;
                if (hasSize)
                {
                    bool const sibLandscape = (rem->widthMm >= rem->heightMm);
                    sameOrientation = wantSizeValid && (sibLandscape == wantLandscape);
                    hasCenter = true;
                    centerX = rem->xMm + rem->widthMm * 0.5;
                    centerY = rem->yMm + rem->heightMm * 0.5;
                    if (wantSizeValid)
                    {
                        resolved.xMm = UnifiedDetail::Round1(rem->xMm + (rem->widthMm - itemWidthMm) * 0.5);
                        resolved.yMm = UnifiedDetail::Round1(rem->yMm + (rem->heightMm - itemHeightMm) * 0.5);
                    }
                }
                int64_t const stamp = rem->updatedAtMs > 0 ? rem->updatedAtMs : 0;
                auto& slot = sameOrientation
                    ? bestSame
                    : (hasSize ? bestCrossWithSize : bestSizeless);
                if (!slot.has_value() || stamp > slot->updatedAtMs)
                {
                    slot = RememberedSiblingCandidate{ resolved, stamp, sameOrientation, hasCenter, centerX, centerY };
                }
            }
            if (bestSame.has_value()) return bestSame;
            if (bestCrossWithSize.has_value()) return bestCrossWithSize;
            return bestSizeless;
        };

        auto resolveReturningOrigin = [&](PeerProtocol::UnifiedDisplayPlacement const& p)
            -> std::optional<PeerProtocol::UnifiedDisplayOriginMm> {
            auto const* ownRem = findRemembered(p.hostId, p.displayKey);
            auto const liveSib = findLiveSiblingOrigin(p.hostId, p.displayKey, p.widthMm, p.heightMm);
            auto const remSib = findRememberedSiblingOrigin(p.hostId, p.displayKey, p.widthMm, p.heightMm);
            bool const wantSizeValid = std::isfinite(p.widthMm) && std::isfinite(p.heightMm)
                && p.widthMm > 0.0 && p.heightMm > 0.0;
            bool const wantLandscape = (p.widthMm >= p.heightMm);
            bool const ownHasSize = (ownRem != nullptr)
                && std::isfinite(ownRem->widthMm) && std::isfinite(ownRem->heightMm)
                && ownRem->widthMm > 0.0 && ownRem->heightMm > 0.0;
            double const ownCenterX = ownHasSize ? (ownRem->xMm + ownRem->widthMm * 0.5) : 0.0;
            double const ownCenterY = ownHasSize ? (ownRem->yMm + ownRem->heightMm * 0.5) : 0.0;
            bool ownOrientationMismatched = false;
            if (ownRem != nullptr)
            {
                if (ownRem->rotationDegrees >= 0)
                {
                    int const canonRot = PeerProtocol::NormalizeRotationDegrees(ownRem->rotationDegrees);
                    bool const canonPortrait = (canonRot == 90 || canonRot == 270);
                    int const normItemRot = PeerProtocol::NormalizeRotationDegrees(p.rotationDegrees);
                    bool const itemPortrait = (normItemRot == 90 || normItemRot == 270)
                        || (wantSizeValid && p.heightMm > p.widthMm);
                    if (canonPortrait != itemPortrait)
                    {
                        ownOrientationMismatched = true;
                    }
                }
                if (ownHasSize && wantSizeValid && ((ownRem->widthMm >= ownRem->heightMm) != wantLandscape))
                {
                    ownOrientationMismatched = true;
                }
            }

            auto isDisplacedFromOwn = [&](PeerProtocol::UnifiedDisplayOriginMm const& origin,
                                            bool sameOrientation,
                                            bool hasCenter,
                                            double centerX,
                                            double centerY) -> bool {
                if (ownRem == nullptr) return false;
                if (sameOrientation)
                {
                    return std::fabs(origin.xMm - ownRem->xMm) > kSiblingRelocationThresholdMm
                        || std::fabs(origin.yMm - ownRem->yMm) > kSiblingRelocationThresholdMm;
                }
                if (ownHasSize && hasCenter)
                {
                    return std::fabs(centerX - ownCenterX) > kSiblingRelocationThresholdMm
                        || std::fabs(centerY - ownCenterY) > kSiblingRelocationThresholdMm;
                }
                return false;
            };

            if (ownRem != nullptr)
            {
                if (liveSib.has_value())
                {
                    bool const displaced = isDisplacedFromOwn(
                        liveSib->origin, liveSib->sameOrientation,
                        liveSib->hasCenter, liveSib->centerX, liveSib->centerY);
                    if ((liveSib->sameOrientation && (ownOrientationMismatched || displaced)) || displaced)
                    {
                        return liveSib->origin;
                    }
                }
                int64_t const ownStamp = ownRem->updatedAtMs > 0 ? ownRem->updatedAtMs : 0;
                if (remSib.has_value() && remSib->updatedAtMs > ownStamp && remSib->updatedAtMs > 0)
                {
                    bool const displaced = isDisplacedFromOwn(
                        remSib->origin, remSib->sameOrientation,
                        remSib->hasCenter, remSib->centerX, remSib->centerY);
                    if ((remSib->sameOrientation && (ownOrientationMismatched || displaced)) || displaced)
                    {
                        return remSib->origin;
                    }
                }
                if (ownOrientationMismatched)
                {
                    if (ownHasSize && wantSizeValid)
                    {
                        // 瞬时错误朝向：无状态锚定在自身规范槽位的物理中心，而非左上角或较旧/无尺寸兄弟。
                        PeerProtocol::UnifiedDisplayOriginMm centered = *ownRem;
                        centered.xMm = UnifiedDetail::Round1(ownRem->xMm + (ownRem->widthMm - p.widthMm) * 0.5);
                        centered.yMm = UnifiedDetail::Round1(ownRem->yMm + (ownRem->heightMm - p.heightMm) * 0.5);
                        return centered;
                    }
                }
                PeerProtocol::UnifiedDisplayOriginMm anchored = *ownRem;
                anchored.xMm = UnifiedDetail::Round1(ownRem->xMm);
                anchored.yMm = UnifiedDetail::Round1(ownRem->yMm);
                return anchored;
            }
            if (liveSib.has_value())
            {
                return liveSib->origin;
            }
            if (remSib.has_value())
            {
                return remSib->origin;
            }
            return std::nullopt;
        };

        // 仅当 rememberedOrigins 中存在权威记录（自身或合并组兄弟）时才无状态解析，消除 existing 状态棘轮。
        auto resolveAuthoritativeOrigin = [&](PeerProtocol::UnifiedDisplayPlacement const& p)
            -> std::optional<PeerProtocol::UnifiedDisplayOriginMm> {
            auto const* ownRem = findRemembered(p.hostId, p.displayKey);
            auto const remSib = findRememberedSiblingOrigin(p.hostId, p.displayKey, p.widthMm, p.heightMm);
            if (ownRem == nullptr && !remSib.has_value())
            {
                return std::nullopt;
            }
            return resolveReturningOrigin(p);
        };

        // 无权威记忆记录的存活屏回退沿用既有坐标；若朝向翻转，按物理中心对齐并保留 0.1 mm 精度。
        auto anchorToExisting = [](PeerProtocol::UnifiedDisplayPlacement& p,
                                   PeerProtocol::UnifiedDisplayPlacement const& prev) {
            p.xMm = prev.xMm;
            p.yMm = prev.yMm;
            bool const sizesValid = std::isfinite(prev.widthMm) && std::isfinite(prev.heightMm)
                && std::isfinite(p.widthMm) && std::isfinite(p.heightMm)
                && prev.widthMm > 0.0 && prev.heightMm > 0.0 && p.widthMm > 0.0 && p.heightMm > 0.0;
            if (sizesValid && ((prev.widthMm >= prev.heightMm) != (p.widthMm >= p.heightMm)))
            {
                p.xMm = UnifiedDetail::Round1(prev.xMm + (prev.widthMm - p.widthMm) * 0.5);
                p.yMm = UnifiedDetail::Round1(prev.yMm + (prev.heightMm - p.heightMm) * 0.5);
            }
        };

        auto computeRememberedShift = [&](std::vector<PeerProtocol::UnifiedDisplayPlacement> const& rawPlacements)
            -> std::optional<UnifiedDetail::ShiftMm> {
            PeerProtocol::UnifiedDisplayPlacement const* ref = nullptr;
            std::optional<PeerProtocol::UnifiedDisplayOriginMm> remRef;
            for (auto const& p : rawPlacements)
            {
                if (!p.isPrimary) continue;
                if (auto rem = resolveReturningOrigin(p))
                {
                    ref = &p;
                    remRef = rem;
                    break;
                }
            }
            if (!ref)
            {
                for (auto const& p : rawPlacements)
                {
                    if (auto rem = resolveReturningOrigin(p))
                    {
                        ref = &p;
                        remRef = rem;
                        break;
                    }
                }
            }
            if (!ref || !remRef) return std::nullopt;
            return UnifiedDetail::ShiftMm{ remRef->xMm - ref->xMm, remRef->yMm - ref->yMm };
        };

        // 1. 构造本地活跃屏幕集合（按存活参考屏整体平移对齐，避免主屏离线再回归退化回 (0, 0)）
        std::vector<PeerProtocol::UnifiedDisplayPlacement> localPlacements;
        auto rawLocals = ConvertHostTopologyToMmPlacements(localTopo, 0.0, 0.0);
        auto localRefShift = UnifiedDetail::ComputeSurvivingReferenceShift(rawLocals, findExisting);
        bool localRestoredFromRemembered = false;

        double localShiftX = 0.0;
        double localShiftY = 0.0;
        if (localRefShift.has_value())
        {
            localShiftX = localRefShift->dx;
            localShiftY = localRefShift->dy;
        }
        else if (auto remShift = computeRememberedShift(rawLocals); remShift.has_value())
        {
            // 本机集群从 0 屏恢复：优先恢复至 rememberedOrigins / 合并组兄弟记忆坐标
            localShiftX = remShift->dx;
            localShiftY = remShift->dy;
            localRestoredFromRemembered = true;
        }
        else if (existing)
        {
            // 兼容兜底：本地集群无一存活屏且无记忆坐标时，回退至 existing 中任意旧的本地屏原点
            for (auto const& d : existing->displays)
            {
                if (d.hostId == localTopo.hostId)
                {
                    localShiftX = d.xMm;
                    localShiftY = d.yMm;
                    break;
                }
            }
        }
        UnifiedDetail::ApplyShiftRounded(rawLocals, localShiftX, localShiftY);

        std::vector<bool> isNewLocal(rawLocals.size(), false);
        std::unordered_set<std::string> newLocalDisplayKeys;
        std::unordered_set<std::string> calibratedLocalDisplayKeys;
        if (refreshLocalPositionsFromOs || !existing || existing->displays.empty())
        {
            localPlacements = std::move(rawLocals);
        }
        else if (!localRefShift.has_value())
        {
            // 本机集群从 0 屏恢复：逐屏优先按 rememberedOrigins / 合并组兄弟恢复精确校准坐标
            localPlacements.reserve(rawLocals.size());
            for (size_t i = 0; i < rawLocals.size(); ++i)
            {
                auto p = std::move(rawLocals[i]);
                if (auto restored = resolveReturningOrigin(p))
                {
                    p.xMm = restored->xMm;
                    p.yMm = restored->yMm;
                    calibratedLocalDisplayKeys.insert(p.displayKey);
                }
                isNewLocal[i] = true;
                newLocalDisplayKeys.insert(p.displayKey);
                localPlacements.push_back(std::move(p));
            }
        }
        else
        {
            // 增量合并模式：存活本地屏保留既有坐标；回归本地屏优先恢复 rememberedOrigins / 合并组兄弟坐标，
            // 仅对从未记录过的全新屏采用平移对齐后的 OS 相对坐标，杜绝切源时被 OS 临时坐标污染。
            localPlacements.reserve(rawLocals.size());
            for (size_t i = 0; i < rawLocals.size(); ++i)
            {
                auto p = std::move(rawLocals[i]);
                if (auto const* prev = findExisting(p.hostId, p.displayKey))
                {
                    if (auto auth = resolveAuthoritativeOrigin(p))
                    {
                        p.xMm = auth->xMm;
                        p.yMm = auth->yMm;
                    }
                    else
                    {
                        anchorToExisting(p, *prev);
                    }
                    calibratedLocalDisplayKeys.insert(p.displayKey);
                }
                else
                {
                    if (auto restored = resolveReturningOrigin(p))
                    {
                        p.xMm = restored->xMm;
                        p.yMm = restored->yMm;
                        calibratedLocalDisplayKeys.insert(p.displayKey);
                    }
                    isNewLocal[i] = true;
                    newLocalDisplayKeys.insert(p.displayKey);
                }
                localPlacements.push_back(std::move(p));
            }

            // 若新增/回归本地屏与既有存活屏或先前已落位的新增屏发生内部重叠，仅推离“真正全新、从未记录”的屏；
            // 已锚定到规范槽位（记忆 / 合并组兄弟）的屏永不被踢出（含 EDID 偏差与瞬时错误旋转）。
            for (size_t i = 0; i < localPlacements.size(); ++i)
            {
                if (!isNewLocal[i]) continue;
                auto& cand = localPlacements[i];
                if (calibratedLocalDisplayKeys.contains(cand.displayKey)) continue;
                double const margin = 1.0;
                for (int iter = 0; iter < 16; ++iter)
                {
                    bool overlapped = false;
                    for (size_t j = 0; j < localPlacements.size(); ++j)
                    {
                        if (j == i) continue;
                        if (isNewLocal[j] && j > i) continue;
                        if (UnifiedDetail::RectsOverlapByMoreThan(cand, localPlacements[j], margin))
                        {
                            UnifiedDetail::PushPeerOutOfLocalOverlap(cand, localPlacements[j]);
                            overlapped = true;
                            break;
                        }
                    }
                    if (!overlapped) break;
                }
            }
        }

        // 2. 构造对端活跃屏幕集合（含权威物理拓扑合并组与双输入共享显示器去重）
        std::vector<PeerProtocol::UnifiedDisplayPlacement> peerPlacements;

        if (peerTopo.has_value())
        {
            auto rawPeers = ConvertHostTopologyToMmPlacements(*peerTopo, 0.0, 0.0);
            DeduplicateSharedPeerDisplays(localPlacements, rawPeers, effectivePhysicalTopology);

            auto peerRefShift = UnifiedDetail::ComputeSurvivingReferenceShift(rawPeers, findExisting);
            if (peerRefShift.has_value())
            {
                // 有存活对端屏：保留存活屏坐标；回归对端屏优先按 rememberedOrigins / 合并组兄弟恢复，
                // 避免对端切回瞬间的临时 OS bounds 覆盖已校准布局。
                UnifiedDetail::ApplyShiftRounded(rawPeers, peerRefShift->dx, peerRefShift->dy);

                std::vector<bool> isNewPeer(rawPeers.size(), false);
                std::vector<bool> peerFromCalibrated(rawPeers.size(), false);
                peerPlacements.reserve(rawPeers.size());
                for (size_t i = 0; i < rawPeers.size(); ++i)
                {
                    auto p = std::move(rawPeers[i]);
                    if (auto const* prev = findExisting(p.hostId, p.displayKey))
                    {
                        if (auto auth = resolveAuthoritativeOrigin(p))
                        {
                            p.xMm = auth->xMm;
                            p.yMm = auth->yMm;
                        }
                        else
                        {
                            anchorToExisting(p, *prev);
                        }
                        peerFromCalibrated[i] = true;
                    }
                    else
                    {
                        if (auto restored = resolveReturningOrigin(p))
                        {
                            p.xMm = restored->xMm;
                            p.yMm = restored->yMm;
                            peerFromCalibrated[i] = true;
                        }
                        isNewPeer[i] = true;
                    }
                    peerPlacements.push_back(std::move(p));
                }

                // 若回归/新增对端屏与本地屏或其他已落位对端屏发生实质重叠，仅推离该回归/新增对端屏
                for (size_t i = 0; i < peerPlacements.size(); ++i)
                {
                    if (!isNewPeer[i]) continue;
                    if (peerFromCalibrated[i]) continue; // 规范槽位锚定屏永不外推
                    auto& cand = peerPlacements[i];
                    double const margin = 1.0;
                    for (int iter = 0; iter < 16; ++iter)
                    {
                        bool overlapped = false;
                        for (auto const& lr : localPlacements)
                        {
                            if (UnifiedDetail::RectsOverlapByMoreThan(cand, lr, margin))
                            {
                                UnifiedDetail::PushPeerOutOfLocalOverlap(cand, lr);
                                overlapped = true;
                                break;
                            }
                        }
                        if (overlapped) continue;
                        for (size_t j = 0; j < peerPlacements.size(); ++j)
                        {
                            if (j == i) continue;
                            if (isNewPeer[j] && j > i) continue;
                            if (UnifiedDetail::RectsOverlapByMoreThan(cand, peerPlacements[j], margin))
                            {
                                UnifiedDetail::PushPeerOutOfLocalOverlap(cand, peerPlacements[j]);
                                overlapped = true;
                                break;
                            }
                        }
                        if (!overlapped) break;
                    }
                }
            }
            else if (!rawPeers.empty())
            {
                if (auto peerRemShift = computeRememberedShift(rawPeers); peerRemShift.has_value())
                {
                    // 对端集群从 0 屏恢复：逐屏优先按 rememberedOrigins / 合并组兄弟恢复并容忍跨 OS EDID 尺寸差异
                    UnifiedDetail::ApplyShiftRounded(rawPeers, peerRemShift->dx, peerRemShift->dy);
                    std::vector<bool> peerFromCalibrated(rawPeers.size(), false);
                    peerPlacements.reserve(rawPeers.size());
                    for (size_t i = 0; i < rawPeers.size(); ++i)
                    {
                        auto p = std::move(rawPeers[i]);
                        if (auto restored = resolveReturningOrigin(p))
                        {
                            p.xMm = restored->xMm;
                            p.yMm = restored->yMm;
                            peerFromCalibrated[i] = true;
                        }
                        peerPlacements.push_back(std::move(p));
                    }
                    for (size_t i = 0; i < peerPlacements.size(); ++i)
                    {
                        if (peerFromCalibrated[i]) continue; // 规范槽位锚定屏永不外推
                        auto& cand = peerPlacements[i];
                        double const margin = 1.0;
                        for (int iter = 0; iter < 16; ++iter)
                        {
                            bool overlapped = false;
                            for (auto const& lr : localPlacements)
                            {
                                if (UnifiedDetail::RectsOverlapByMoreThan(cand, lr, margin))
                                {
                                    UnifiedDetail::PushPeerOutOfLocalOverlap(cand, lr);
                                    overlapped = true;
                                    break;
                                }
                            }
                            if (overlapped) continue;
                            for (size_t j = 0; j < i; ++j)
                            {
                                if (UnifiedDetail::RectsOverlapByMoreThan(cand, peerPlacements[j], margin))
                                {
                                    UnifiedDetail::PushPeerOutOfLocalOverlap(cand, peerPlacements[j]);
                                    overlapped = true;
                                    break;
                                }
                            }
                            if (!overlapped) break;
                        }
                    }
                }
                else
                {
                    // 无任何存活对端屏且无记忆坐标（对端首次接入）：将整组对端集群紧贴本地外接包围盒右侧并按物理毫米垂直居中
                    double existRight = 0.0;
                    double existMinY = 0.0;
                    double existMaxY = 0.0;
                    bool hasExist = false;
                    auto includeBox = [&](PeerProtocol::UnifiedDisplayPlacement const& r) {
                        if (!hasExist)
                        {
                            existRight = r.RightMm();
                            existMinY = r.yMm;
                            existMaxY = r.BottomMm();
                            hasExist = true;
                        }
                        else
                        {
                            existRight = std::max(existRight, r.RightMm());
                            existMinY = std::min(existMinY, r.yMm);
                            existMaxY = std::max(existMaxY, r.BottomMm());
                        }
                    };
                    for (auto const& r : localPlacements) includeBox(r);

                    double missMinX = rawPeers.front().xMm;
                    double missMinY = rawPeers.front().yMm;
                    double missMaxY = rawPeers.front().BottomMm();
                    for (auto const& r : rawPeers)
                    {
                        missMinX = std::min(missMinX, r.xMm);
                        missMinY = std::min(missMinY, r.yMm);
                        missMaxY = std::max(missMaxY, r.BottomMm());
                    }

                    double shiftX = hasExist ? (existRight - missMinX) : 0.0;
                    double shiftY = hasExist
                        ? (((existMinY + existMaxY) * 0.5) - ((missMinY + missMaxY) * 0.5))
                        : 0.0;

                    for (auto& r : rawPeers)
                    {
                        r.xMm += shiftX;
                        r.yMm += shiftY;
                        peerPlacements.push_back(std::move(r));
                    }
                }
            }
        }
        else if (existing)
        {
            // 对端当前离线：保留已有对端屏幕记录（按权威物理拓扑合并组 / SmartMonitorId / PnP+Serial 去重）
            for (auto const& d : existing->displays)
            {
                if (d.hostId == localTopo.hostId) continue;
                peerPlacements.push_back(d);
            }
            DeduplicateSharedPeerDisplays(localPlacements, peerPlacements, effectivePhysicalTopology);
        }

        // 3. 若本机集群刚从 rememberedOrigins 恢复且与既有对端屏发生实质重叠，向外推离恢复的本机屏
        if (localRestoredFromRemembered && !peerPlacements.empty())
        {
            for (auto& lr : localPlacements)
            {
                if (calibratedLocalDisplayKeys.contains(lr.displayKey)) continue; // 规范槽位锚定屏永不外推
                double const margin = 1.0;
                for (int iter = 0; iter < 16; ++iter)
                {
                    bool overlapped = false;
                    for (auto const& pr : peerPlacements)
                    {
                        if (UnifiedDetail::RectsOverlapByMoreThan(lr, pr, margin))
                        {
                            UnifiedDetail::PushPeerOutOfLocalOverlap(lr, pr);
                            overlapped = true;
                            break;
                        }
                    }
                    if (!overlapped) break;
                }
            }
        }
        // 3b. 非 OS 主动重排（refreshLocalPositionsFromOs == false）时，若新增/回归本机屏与既有对端屏实质重叠，
        //     仅向外推离该新增/回归本机屏，确保既有对端校准坐标与既有本机存活屏坐标完全不动。
        else if (!refreshLocalPositionsFromOs && !peerPlacements.empty())
        {
            for (size_t i = 0; i < localPlacements.size(); ++i)
            {
                if (!newLocalDisplayKeys.contains(localPlacements[i].displayKey)) continue;
                if (calibratedLocalDisplayKeys.contains(localPlacements[i].displayKey)) continue; // 规范槽位锚定屏永不外推
                auto& cand = localPlacements[i];
                double const margin = 1.0;
                for (int iter = 0; iter < 16; ++iter)
                {
                    bool overlapped = false;
                    for (auto const& pr : peerPlacements)
                    {
                        if (UnifiedDetail::RectsOverlapByMoreThan(cand, pr, margin))
                        {
                            UnifiedDetail::PushPeerOutOfLocalOverlap(cand, pr);
                            overlapped = true;
                            break;
                        }
                    }
                    if (overlapped) continue;
                    for (size_t j = 0; j < localPlacements.size(); ++j)
                    {
                        if (j == i) continue;
                        if (newLocalDisplayKeys.contains(localPlacements[j].displayKey) && j > i) continue;
                        if (UnifiedDetail::RectsOverlapByMoreThan(cand, localPlacements[j], margin))
                        {
                            UnifiedDetail::PushPeerOutOfLocalOverlap(cand, localPlacements[j]);
                            overlapped = true;
                            break;
                        }
                    }
                    if (!overlapped) break;
                }
            }
        }
        // 4. 若因本地 OS 显示设置变化导致对端屏幕与本地屏幕重叠 (> 1 mm)，向外推离对端屏幕
        else if (refreshLocalPositionsFromOs)
        {
            for (auto& pr : peerPlacements)
            {
                // 已有规范常量记录的对端屏（自身记录或合并组兄弟）永不外推。
                if (resolveReturningOrigin(pr).has_value()) continue;
                for (int iter = 0; iter < 16; ++iter)
                {
                    bool overlapped = false;
                    for (auto const& lr : localPlacements)
                    {
                        if (UnifiedDetail::RectsOverlapByMoreThan(pr, lr, 1.0))
                        {
                            UnifiedDetail::PushPeerOutOfLocalOverlap(pr, lr);
                            overlapped = true;
                            break;
                        }
                    }
                    if (!overlapped) break;
                }
            }
        }

        out.displays.reserve(localPlacements.size() + peerPlacements.size());
        for (auto& p : localPlacements) out.displays.push_back(std::move(p));
        for (auto& p : peerPlacements) out.displays.push_back(std::move(p));
        return out;
    }

    // Section 3.4: Per-OS Filtered Gap-Closing Contiguous Projection
    struct OsDisplayTarget
    {
        std::string displayKey;
        std::string pnpId;
        uint32_t serialNumber{ 0 };
        int osW{ 0 };
        int osH{ 0 };
        bool isPrimary{ false };
    };

    struct ProjectedOsOrigin
    {
        std::string displayKey;
        int osX{ 0 };
        int osY{ 0 };
        int osW{ 0 };
        int osH{ 0 };

        bool operator==(ProjectedOsOrigin const&) const = default;
    };

    inline std::vector<ProjectedOsOrigin> ProjectHostDisplaysToOsOrigins(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::string_view localHostId,
        std::vector<OsDisplayTarget> const& activeLocalDisplays)
    {
        struct MatchedNode
        {
            OsDisplayTarget target;
            PeerProtocol::UnifiedDisplayPlacement mm;
            int osX{ 0 };
            int osY{ 0 };
        };

        // Step 1: 严格过滤仅保留 hostId == localHostId 且匹配本机活跃显示器的条目（彻底忽略对端 OS 屏幕）
        std::vector<MatchedNode> matched;
        std::vector<bool> usedLayout(layout.displays.size(), false);

        for (auto const& local : activeLocalDisplays)
        {
            if (local.displayKey.empty() || local.osW <= 0 || local.osH <= 0) continue;
            std::optional<size_t> foundIdx;
            // 优先 displayKey 精确匹配
            for (size_t i = 0; i < layout.displays.size(); ++i)
            {
                if (usedLayout[i]) continue;
                auto const& e = layout.displays[i];
                if (e.hostId != localHostId) continue;
                if (e.displayKey == local.displayKey)
                {
                    foundIdx = i;
                    break;
                }
            }
            // 回退 pnpId + 非零 serialNumber 匹配
            if (!foundIdx && !local.pnpId.empty() && local.serialNumber != 0)
            {
                for (size_t i = 0; i < layout.displays.size(); ++i)
                {
                    if (usedLayout[i]) continue;
                    auto const& e = layout.displays[i];
                    if (e.hostId != localHostId) continue;
                    if (UnifiedDetail::SamePhysicalMonitor(local.pnpId, local.serialNumber, e.pnpId, e.serialNumber))
                    {
                        foundIdx = i;
                        break;
                    }
                }
            }
            if (foundIdx)
            {
                usedLayout[*foundIdx] = true;
                matched.push_back(MatchedNode{ local, layout.displays[*foundIdx], 0, 0 });
            }
        }

        // Step 2: <= 1 块本机屏无需重排
        if (matched.empty()) return {};
        if (matched.size() == 1)
        {
            return { ProjectedOsOrigin{ matched[0].target.displayKey, 0, 0, matched[0].target.osW, matched[0].target.osH } };
        }

        // Step 3: 多屏闭隙连续投影（自动消除夹在中间的跨系统屏幕缝隙）
        size_t primaryIdx = 0;
        for (size_t i = 0; i < matched.size(); ++i)
        {
            if (matched[i].target.isPrimary || matched[i].mm.isPrimary)
            {
                primaryIdx = i;
                break;
            }
        }

        std::vector<MatchedNode> placed;
        std::vector<MatchedNode> remaining;
        placed.reserve(matched.size());
        remaining.reserve(matched.size() - 1);

        matched[primaryIdx].osX = 0;
        matched[primaryIdx].osY = 0;
        placed.push_back(matched[primaryIdx]);
        for (size_t i = 0; i < matched.size(); ++i)
        {
            if (i != primaryIdx) remaining.push_back(matched[i]);
        }

        auto rectDistanceMm = [](
            PeerProtocol::UnifiedDisplayPlacement const& a,
            PeerProtocol::UnifiedDisplayPlacement const& b) noexcept -> std::pair<double, double> {
            double gx = std::max({ 0.0, b.xMm - a.RightMm(), a.xMm - b.RightMm() });
            double gy = std::max({ 0.0, b.yMm - a.BottomMm(), a.yMm - b.BottomMm() });
            double rectDist = std::hypot(gx, gy);
            double centerDist = std::hypot(b.MidXMm() - a.MidXMm(), b.MidYMm() - a.MidYMm());
            return { rectDist, centerDist };
        };

        auto intersectsAny = [&](int x, int y, int w, int h) -> MatchedNode const* {
            for (auto const& b : placed)
            {
                if (x < b.osX + b.target.osW && x + w > b.osX
                    && y < b.osY + b.target.osH && y + h > b.osY)
                {
                    return &b;
                }
            }
            return nullptr;
        };

        while (!remaining.empty())
        {
            size_t bestRem = 0;
            size_t bestPl = 0;
            auto bestPair = rectDistanceMm(placed[0].mm, remaining[0].mm);
            for (size_t ri = 0; ri < remaining.size(); ++ri)
            {
                for (size_t pi = 0; pi < placed.size(); ++pi)
                {
                    auto d = rectDistanceMm(placed[pi].mm, remaining[ri].mm);
                    if (d.first + 1e-6 < bestPair.first
                        || (std::fabs(d.first - bestPair.first) <= 1e-6 && d.second < bestPair.second))
                    {
                        bestPair = d;
                        bestRem = ri;
                        bestPl = pi;
                    }
                }
            }

            MatchedNode D = remaining[bestRem];
            MatchedNode const& A = placed[bestPl];

            double dxNorm = (D.mm.MidXMm() - A.mm.MidXMm()) / std::max(1.0, (A.mm.widthMm + D.mm.widthMm) * 0.5);
            double dyNorm = (D.mm.MidYMm() - A.mm.MidYMm()) / std::max(1.0, (A.mm.heightMm + D.mm.heightMm) * 0.5);

            AdjacencyEdge dir = AdjacencyEdge::Right;
            int osX = 0;
            int osY = 0;

            if (std::fabs(dxNorm) >= std::fabs(dyNorm))
            {
                if (dxNorm >= 0.0)
                {
                    dir = AdjacencyEdge::Right;
                    osX = A.osX + A.target.osW;
                }
                else
                {
                    dir = AdjacencyEdge::Left;
                    osX = A.osX - D.target.osW;
                }
                double const ovStartMm = std::max(A.mm.yMm, D.mm.yMm);
                double const ovEndMm = std::min(A.mm.BottomMm(), D.mm.BottomMm());
                double const yRefMm = (ovEndMm >= ovStartMm)
                    ? 0.5 * (ovStartMm + ovEndMm)
                    : std::clamp(D.mm.MidYMm(), A.mm.yMm, A.mm.BottomMm());
                double const yRefOs = static_cast<double>(A.osY)
                    + ((yRefMm - A.mm.yMm) / std::max(A.mm.heightMm, 1.0)) * static_cast<double>(A.target.osH);
                int const rawY = static_cast<int>(std::llround(
                    yRefOs - ((yRefMm - D.mm.yMm) / std::max(D.mm.heightMm, 1.0)) * static_cast<double>(D.target.osH)));
                int minOverlapY = std::min(64, std::min(A.target.osH, D.target.osH) / 2);
                int loY = A.osY - D.target.osH + minOverlapY;
                int hiY = A.osY + A.target.osH - minOverlapY;
                osY = (loY <= hiY) ? std::clamp(rawY, loY, hiY) : rawY;
            }
            else
            {
                if (dyNorm >= 0.0)
                {
                    dir = AdjacencyEdge::Bottom;
                    osY = A.osY + A.target.osH;
                }
                else
                {
                    dir = AdjacencyEdge::Top;
                    osY = A.osY - D.target.osH;
                }
                double const ovStartMm = std::max(A.mm.xMm, D.mm.xMm);
                double const ovEndMm = std::min(A.mm.RightMm(), D.mm.RightMm());
                double const xRefMm = (ovEndMm >= ovStartMm)
                    ? 0.5 * (ovStartMm + ovEndMm)
                    : std::clamp(D.mm.MidXMm(), A.mm.xMm, A.mm.RightMm());
                double const xRefOs = static_cast<double>(A.osX)
                    + ((xRefMm - A.mm.xMm) / std::max(A.mm.widthMm, 1.0)) * static_cast<double>(A.target.osW);
                int const rawX = static_cast<int>(std::llround(
                    xRefOs - ((xRefMm - D.mm.xMm) / std::max(D.mm.widthMm, 1.0)) * static_cast<double>(D.target.osW)));
                int minOverlapX = std::min(64, std::min(A.target.osW, D.target.osW) / 2);
                int loX = A.osX - D.target.osW + minOverlapX;
                int hiX = A.osX + A.target.osW - minOverlapX;
                osX = (loX <= hiX) ? std::clamp(rawX, loX, hiX) : rawX;
            }

            // Collision Push: 若与已放置同系统屏严格相交，沿主方向推至其外缘
            for (size_t guard = 0; guard < placed.size() * 2 + 4; ++guard)
            {
                MatchedNode const* hit = intersectsAny(osX, osY, D.target.osW, D.target.osH);
                if (!hit) break;
                switch (dir)
                {
                case AdjacencyEdge::Right:  osX = hit->osX + hit->target.osW; break;
                case AdjacencyEdge::Left:   osX = hit->osX - D.target.osW; break;
                case AdjacencyEdge::Bottom: osY = hit->osY + hit->target.osH; break;
                case AdjacencyEdge::Top:    osY = hit->osY - D.target.osH; break;
                }
            }

            D.osX = osX;
            D.osY = osY;
            placed.push_back(std::move(D));
            remaining.erase(remaining.begin() + static_cast<ptrdiff_t>(bestRem));
        }

        std::vector<ProjectedOsOrigin> result;
        result.reserve(placed.size());
        for (auto const& n : placed)
        {
            result.push_back(ProjectedOsOrigin{ n.target.displayKey, n.osX, n.osY, n.target.osW, n.target.osH });
        }
        return result;
    }

    // Section 3.5: 解析 UnifiedWorkspaceLayout 中全部跨主机相切边缝（gap <= 15mm, overlap >= 20mm）
    struct UnifiedCrossHostSeam
    {
        std::string localDisplayKey;
        std::string peerDisplayKey;
        AdjacencyEdge localExitEdge{ AdjacencyEdge::Right };
        double offsetMm{ 0.0 };
        double overlapMm{ 0.0 };
        double gapMm{ 0.0 };
        PeerProtocol::UnifiedDisplayPlacement localPlacement{};
        PeerProtocol::UnifiedDisplayPlacement peerPlacement{};
    };

    inline std::vector<UnifiedCrossHostSeam> ResolveUnifiedCrossHostSeams(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::string_view localHostId)
    {
        std::vector<UnifiedCrossHostSeam> seams;
        if (localHostId.empty() || layout.displays.size() < 2) return seams;

        for (auto const& L : layout.displays)
        {
            if (L.hostId != localHostId) continue;
            for (auto const& R : layout.displays)
            {
                if (R.hostId == localHostId || R.hostId.empty()) continue;

                double vOverlap = std::min(L.BottomMm(), R.BottomMm()) - std::max(L.yMm, R.yMm);
                double hOverlap = std::min(L.RightMm(), R.RightMm()) - std::max(L.xMm, R.xMm);

                // Right edge of L touching Left edge of R
                double gapRight = std::fabs(R.xMm - L.RightMm());
                if (gapRight <= kSeamTouchGapMaxMm && vOverlap >= kSeamMinOverlapMm)
                {
                    seams.push_back(UnifiedCrossHostSeam{
                        L.displayKey, R.displayKey, AdjacencyEdge::Right,
                        R.yMm - L.yMm, vOverlap, gapRight, L, R
                    });
                }

                // Left edge of L touching Right edge of R
                double gapLeft = std::fabs(R.RightMm() - L.xMm);
                if (gapLeft <= kSeamTouchGapMaxMm && vOverlap >= kSeamMinOverlapMm)
                {
                    seams.push_back(UnifiedCrossHostSeam{
                        L.displayKey, R.displayKey, AdjacencyEdge::Left,
                        R.yMm - L.yMm, vOverlap, gapLeft, L, R
                    });
                }

                // Bottom edge of L touching Top edge of R
                double gapBottom = std::fabs(R.yMm - L.BottomMm());
                if (gapBottom <= kSeamTouchGapMaxMm && hOverlap >= kSeamMinOverlapMm)
                {
                    seams.push_back(UnifiedCrossHostSeam{
                        L.displayKey, R.displayKey, AdjacencyEdge::Bottom,
                        R.xMm - L.xMm, hOverlap, gapBottom, L, R
                    });
                }

                // Top edge of L touching Bottom edge of R
                double gapTop = std::fabs(R.BottomMm() - L.yMm);
                if (gapTop <= kSeamTouchGapMaxMm && hOverlap >= kSeamMinOverlapMm)
                {
                    seams.push_back(UnifiedCrossHostSeam{
                        L.displayKey, R.displayKey, AdjacencyEdge::Top,
                        R.xMm - L.xMm, hOverlap, gapTop, L, R
                    });
                }
            }
        }
        return seams;
    }

    // =========================================================================
    // 5. 全接缝与红光晕补集几何引擎（实屏校准方案 #1，与 macOS PeerLayoutEngine 1:1 对齐）
    // =========================================================================

    enum class WorkspaceSeamKind : int
    {
        IntraHost = 0,
        CrossHost = 1,
    };

    enum class WorkspaceSeamAxis : int
    {
        Vertical = 0,
        Horizontal = 1,
    };

    struct WorkspaceSeamDescriptor
    {
        std::string seamId;
        WorkspaceSeamKind kind{ WorkspaceSeamKind::CrossHost };
        WorkspaceSeamAxis axis{ WorkspaceSeamAxis::Vertical };
        std::string anchorHostId;
        std::string anchorDisplayKey;
        std::string targetHostId;
        std::string targetDisplayKey;
        AdjacencyEdge anchorEdge{ AdjacencyEdge::Right };
        AdjacencyEdge targetEdge{ AdjacencyEdge::Left };
        double anchorStartLogical{ 0.0 };
        double anchorEndLogical{ 0.0 };
        double targetStartLogical{ 0.0 };
        double targetEndLogical{ 0.0 };
        double overlapStartMm{ 0.0 };
        double overlapEndMm{ 0.0 };
        double offsetMm{ 0.0 };

        double OverlapLengthMm() const noexcept
        {
            return std::max(0.0, overlapEndMm - overlapStartMm);
        }

        bool operator==(WorkspaceSeamDescriptor const&) const = default;
    };

    struct DisplayEdgeSegment
    {
        double startLogical{ 0.0 };
        double endLogical{ 0.0 };
        bool isBlueSeam{ false };
        std::optional<std::string> seamId;

        bool operator==(DisplayEdgeSegment const&) const = default;
    };

    struct DisplayBorderLayout
    {
        std::string hostId;
        std::string displayKey;
        std::vector<DisplayEdgeSegment> left;
        std::vector<DisplayEdgeSegment> right;
        std::vector<DisplayEdgeSegment> top;
        std::vector<DisplayEdgeSegment> bottom;

        std::vector<DisplayEdgeSegment> const& SegmentsFor(AdjacencyEdge edge) const noexcept
        {
            switch (edge)
            {
            case AdjacencyEdge::Left: return left;
            case AdjacencyEdge::Right: return right;
            case AdjacencyEdge::Top: return top;
            case AdjacencyEdge::Bottom: return bottom;
            }
            return right;
        }

        bool operator==(DisplayBorderLayout const&) const = default;
    };

    struct WorkspaceSeamResolution
    {
        std::vector<WorkspaceSeamDescriptor> seams;
        std::vector<DisplayBorderLayout> borders;

        DisplayBorderLayout const* FindBorder(std::string_view hostId, std::string_view displayKey) const noexcept
        {
            for (auto const& b : borders)
            {
                if (b.hostId == hostId && b.displayKey == displayKey)
                {
                    return &b;
                }
            }
            return nullptr;
        }

        bool operator==(WorkspaceSeamResolution const&) const = default;
    };

    struct Point2D
    {
        double x{ 0.0 };
        double y{ 0.0 };

        bool operator==(Point2D const&) const = default;
    };

    // 将 moving 集合中与 fixed 重叠 > 1mm 的屏幕沿最小距离方向推离（与 macOS pushOverlappingDisplaysOutward 1:1 对齐）
    inline std::vector<PeerProtocol::UnifiedDisplayPlacement> PushOverlappingDisplaysOutward(
        std::vector<PeerProtocol::UnifiedDisplayPlacement> const& moving,
        std::vector<PeerProtocol::UnifiedDisplayPlacement> const& fixed)
    {
        if (fixed.empty()) return moving;
        std::vector<PeerProtocol::UnifiedDisplayPlacement> placed = fixed;
        std::vector<PeerProtocol::UnifiedDisplayPlacement> out;
        out.reserve(moving.size());

        for (auto const& item : moving)
        {
            auto current = item;
            size_t const maxIters = placed.size() * 3 + 4;
            for (size_t iter = 0; iter < maxIters; ++iter)
            {
                PeerProtocol::UnifiedDisplayPlacement const* blocker = nullptr;
                for (auto const& b : placed)
                {
                    if (UnifiedDetail::RectsOverlapByMoreThan(current, b, 1.0))
                    {
                        blocker = &b;
                        break;
                    }
                }
                if (!blocker) break;

                double candRightX = blocker->RightMm();
                double candLeftX = blocker->xMm - current.widthMm;
                double candBottomY = blocker->BottomMm();
                double candTopY = blocker->yMm - current.heightMm;

                double distRight = std::fabs(candRightX - current.xMm);
                double distLeft = std::fabs(candLeftX - current.xMm);
                double distBottom = std::fabs(candBottomY - current.yMm);
                double distTop = std::fabs(candTopY - current.yMm);

                double bestDist = distRight;
                int bestDir = 0;
                if (distLeft < bestDist) { bestDist = distLeft; bestDir = 1; }
                if (distBottom < bestDist) { bestDist = distBottom; bestDir = 2; }
                if (distTop < bestDist) { bestDist = distTop; bestDir = 3; }

                if (bestDir == 0) current.xMm = UnifiedDetail::Round1(candRightX);
                else if (bestDir == 1) current.xMm = UnifiedDetail::Round1(candLeftX);
                else if (bestDir == 2) current.yMm = UnifiedDetail::Round1(candBottomY);
                else current.yMm = UnifiedDetail::Round1(candTopY);
            }
            out.push_back(current);
            placed.push_back(std::move(current));
        }
        return out;
    }

    // 同时解析同机相邻屏接缝 (IntraHost) + 跨机相邻屏接缝 (CrossHost)（gap <= 15mm, overlap >= 20mm），
    // 并为每块活跃屏的 4 条边输出 [0, spanLogical] 无重叠无死区红/蓝补集切片。
    inline WorkspaceSeamResolution ResolveAllWorkspaceSeams(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::optional<PeerProtocol::PeerHostTopology> const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology)
    {
        struct ResolvedDisplayNode
        {
            PeerProtocol::UnifiedDisplayPlacement placement;
            double logicalW{ 1.0 };
            double logicalH{ 1.0 };
        };

        std::unordered_map<std::string, std::unordered_map<std::string, PeerProtocol::PeerDisplayDescriptor const*>> topoByHost;
        auto registerTopo = [&](std::optional<PeerProtocol::PeerHostTopology> const& topoOpt) {
            if (!topoOpt.has_value()) return;
            auto& hostMap = topoByHost[topoOpt->hostId];
            for (auto const& d : topoOpt->displays)
            {
                hostMap[d.displayKey] = &d;
            }
        };
        registerTopo(localTopology);
        registerTopo(peerTopology);

        std::unordered_map<std::string, bool> seenIds;
        std::vector<ResolvedDisplayNode> nodes;
        nodes.reserve(layout.displays.size());

        for (auto const& p : layout.displays)
        {
            if (p.hostId.empty() || p.displayKey.empty()) continue;
            std::string uid = p.hostId + "#" + p.displayKey;
            if (!seenIds.emplace(uid, true).second) continue;

            auto hostIt = topoByHost.find(p.hostId);
            if (hostIt != topoByHost.end())
            {
                auto dispIt = hostIt->second.find(p.displayKey);
                if (dispIt == hostIt->second.end() || !dispIt->second->isActive)
                {
                    continue;
                }
                auto const& desc = *dispIt->second;
                double lw = desc.boundsW > 0.0 ? desc.boundsW : std::max(p.logicalW, 1.0);
                double lh = desc.boundsH > 0.0 ? desc.boundsH : std::max(p.logicalH, 1.0);
                nodes.push_back(ResolvedDisplayNode{ p, lw, lh });
            }
            else
            {
                nodes.push_back(ResolvedDisplayNode{ p, std::max(p.logicalW, 1.0), std::max(p.logicalH, 1.0) });
            }
        }

        auto isCanonicalFirst = [](
            PeerProtocol::UnifiedDisplayPlacement const& a,
            PeerProtocol::UnifiedDisplayPlacement const& b) noexcept -> bool {
            if (a.hostId != b.hostId) return a.hostId < b.hostId;
            if (a.isPrimary != b.isPrimary) return a.isPrimary;
            return a.displayKey < b.displayKey;
        };

        WorkspaceSeamResolution result{};
        if (nodes.size() >= 2)
        {
            for (size_t i = 0; i + 1 < nodes.size(); ++i)
            {
                for (size_t j = i + 1; j < nodes.size(); ++j)
                {
                    bool firstIsI = isCanonicalFirst(nodes[i].placement, nodes[j].placement);
                    auto const& anchorNode = firstIsI ? nodes[i] : nodes[j];
                    auto const& targetNode = firstIsI ? nodes[j] : nodes[i];
                    auto const& a = anchorNode.placement;
                    auto const& b = targetNode.placement;

                    double vOverlapStart = std::max(a.yMm, b.yMm);
                    double vOverlapEnd = std::min(a.BottomMm(), b.BottomMm());
                    double vOverlap = vOverlapEnd - vOverlapStart;

                    double hOverlapStart = std::max(a.xMm, b.xMm);
                    double hOverlapEnd = std::min(a.RightMm(), b.RightMm());
                    double hOverlap = hOverlapEnd - hOverlapStart;

                    struct EdgeCandidate
                    {
                        WorkspaceSeamAxis axis{ WorkspaceSeamAxis::Vertical };
                        AdjacencyEdge anchorEdge{ AdjacencyEdge::Right };
                        AdjacencyEdge targetEdge{ AdjacencyEdge::Left };
                        double gapMm{ 0.0 };
                        double overlapStartMm{ 0.0 };
                        double overlapEndMm{ 0.0 };
                        double offsetMm{ 0.0 };
                    };

                    std::vector<EdgeCandidate> candidates;
                    if (vOverlap >= kSeamMinOverlapMm)
                    {
                        double gapRight = std::fabs(b.xMm - a.RightMm());
                        if (gapRight <= kSeamTouchGapMaxMm)
                        {
                            candidates.push_back(EdgeCandidate{
                                WorkspaceSeamAxis::Vertical, AdjacencyEdge::Right, AdjacencyEdge::Left,
                                gapRight, vOverlapStart, vOverlapEnd, b.yMm - a.yMm
                            });
                        }
                        double gapLeft = std::fabs(a.xMm - b.RightMm());
                        if (gapLeft <= kSeamTouchGapMaxMm)
                        {
                            candidates.push_back(EdgeCandidate{
                                WorkspaceSeamAxis::Vertical, AdjacencyEdge::Left, AdjacencyEdge::Right,
                                gapLeft, vOverlapStart, vOverlapEnd, b.yMm - a.yMm
                            });
                        }
                    }
                    if (hOverlap >= kSeamMinOverlapMm)
                    {
                        double gapBottom = std::fabs(b.yMm - a.BottomMm());
                        if (gapBottom <= kSeamTouchGapMaxMm)
                        {
                            candidates.push_back(EdgeCandidate{
                                WorkspaceSeamAxis::Horizontal, AdjacencyEdge::Bottom, AdjacencyEdge::Top,
                                gapBottom, hOverlapStart, hOverlapEnd, b.xMm - a.xMm
                            });
                        }
                        double gapTop = std::fabs(a.yMm - b.BottomMm());
                        if (gapTop <= kSeamTouchGapMaxMm)
                        {
                            candidates.push_back(EdgeCandidate{
                                WorkspaceSeamAxis::Horizontal, AdjacencyEdge::Top, AdjacencyEdge::Bottom,
                                gapTop, hOverlapStart, hOverlapEnd, b.xMm - a.xMm
                            });
                        }
                    }

                    if (candidates.empty()) continue;

                    auto bestIt = std::min_element(candidates.begin(), candidates.end(), [](EdgeCandidate const& lhs, EdgeCandidate const& rhs) {
                        if (std::fabs(lhs.gapMm - rhs.gapMm) > 1e-6)
                        {
                            return lhs.gapMm < rhs.gapMm;
                        }
                        return (lhs.overlapEndMm - lhs.overlapStartMm) > (rhs.overlapEndMm - rhs.overlapStartMm);
                    });
                    auto const& best = *bestIt;

                    bool isVertical = (best.axis == WorkspaceSeamAxis::Vertical);
                    double anchorOriginMm = isVertical ? a.yMm : a.xMm;
                    double anchorExtentMm = std::max(isVertical ? a.heightMm : a.widthMm, 1.0);
                    double anchorSpanLogical = isVertical ? anchorNode.logicalH : anchorNode.logicalW;

                    double targetOriginMm = isVertical ? b.yMm : b.xMm;
                    double targetExtentMm = std::max(isVertical ? b.heightMm : b.widthMm, 1.0);
                    double targetSpanLogical = isVertical ? targetNode.logicalH : targetNode.logicalW;

                    double aStartRatio = std::clamp((best.overlapStartMm - anchorOriginMm) / anchorExtentMm, 0.0, 1.0);
                    double aEndRatio = std::clamp((best.overlapEndMm - anchorOriginMm) / anchorExtentMm, 0.0, 1.0);
                    double tStartRatio = std::clamp((best.overlapStartMm - targetOriginMm) / targetExtentMm, 0.0, 1.0);
                    double tEndRatio = std::clamp((best.overlapEndMm - targetOriginMm) / targetExtentMm, 0.0, 1.0);

                    WorkspaceSeamDescriptor desc{};
                    desc.seamId = a.hostId + "#" + a.displayKey + ":" + EdgeToString(best.anchorEdge)
                        + "->" + b.hostId + "#" + b.displayKey + ":" + EdgeToString(best.targetEdge);
                    desc.kind = (a.hostId == b.hostId) ? WorkspaceSeamKind::IntraHost : WorkspaceSeamKind::CrossHost;
                    desc.axis = best.axis;
                    desc.anchorHostId = a.hostId;
                    desc.anchorDisplayKey = a.displayKey;
                    desc.targetHostId = b.hostId;
                    desc.targetDisplayKey = b.displayKey;
                    desc.anchorEdge = best.anchorEdge;
                    desc.targetEdge = best.targetEdge;
                    desc.anchorStartLogical = aStartRatio * anchorSpanLogical;
                    desc.anchorEndLogical = aEndRatio * anchorSpanLogical;
                    desc.targetStartLogical = tStartRatio * targetSpanLogical;
                    desc.targetEndLogical = tEndRatio * targetSpanLogical;
                    desc.overlapStartMm = best.overlapStartMm;
                    desc.overlapEndMm = best.overlapEndMm;
                    desc.offsetMm = best.offsetMm;
                    result.seams.push_back(std::move(desc));
                }
            }
        }

        std::sort(result.seams.begin(), result.seams.end(), [](WorkspaceSeamDescriptor const& lhs, WorkspaceSeamDescriptor const& rhs) {
            return lhs.seamId < rhs.seamId;
        });

        auto buildEdgeSegments = [&](
            std::string const& hostId,
            std::string const& displayKey,
            AdjacencyEdge edge,
            double spanLogical) -> std::vector<DisplayEdgeSegment> {
            double safeSpan = std::max(spanLogical, 0.0);
            if (safeSpan <= 0.0) return {};

            struct BlueInterval
            {
                double start{ 0.0 };
                double end{ 0.0 };
                std::string seamId;
            };
            std::vector<BlueInterval> blues;
            for (auto const& seam : result.seams)
            {
                if (seam.anchorHostId == hostId && seam.anchorDisplayKey == displayKey && seam.anchorEdge == edge)
                {
                    double s = std::clamp(seam.anchorStartLogical, 0.0, safeSpan);
                    double e = std::clamp(seam.anchorEndLogical, 0.0, safeSpan);
                    if (e - s > 1e-6) blues.push_back(BlueInterval{ s, e, seam.seamId });
                }
                if (seam.targetHostId == hostId && seam.targetDisplayKey == displayKey && seam.targetEdge == edge)
                {
                    double s = std::clamp(seam.targetStartLogical, 0.0, safeSpan);
                    double e = std::clamp(seam.targetEndLogical, 0.0, safeSpan);
                    if (e - s > 1e-6) blues.push_back(BlueInterval{ s, e, seam.seamId });
                }
            }

            std::sort(blues.begin(), blues.end(), [](BlueInterval const& lhs, BlueInterval const& rhs) {
                if (std::fabs(lhs.start - rhs.start) > 1e-6) return lhs.start < rhs.start;
                if (std::fabs(lhs.end - rhs.end) > 1e-6) return lhs.end < rhs.end;
                return lhs.seamId < rhs.seamId;
            });

            std::vector<DisplayEdgeSegment> segments;
            double cursor = 0.0;
            for (auto const& b : blues)
            {
                double s = std::max(b.start, cursor);
                if (b.end <= s + 1e-6) continue;
                if (s > cursor + 1e-6)
                {
                    segments.push_back(DisplayEdgeSegment{ cursor, s, false, std::nullopt });
                }
                segments.push_back(DisplayEdgeSegment{ s, b.end, true, b.seamId });
                cursor = b.end;
            }
            if (safeSpan - cursor > 1e-6 || segments.empty())
            {
                segments.push_back(DisplayEdgeSegment{ cursor, safeSpan, false, std::nullopt });
            }

            for (size_t idx = 0; idx < segments.size(); ++idx)
            {
                segments[idx].startLogical = (idx == 0) ? 0.0 : segments[idx - 1].endLogical;
                if (idx + 1 == segments.size())
                {
                    segments[idx].endLogical = safeSpan;
                }
            }
            return segments;
        };

        result.borders.reserve(nodes.size());
        for (auto const& node : nodes)
        {
            DisplayBorderLayout border{};
            border.hostId = node.placement.hostId;
            border.displayKey = node.placement.displayKey;
            border.left = buildEdgeSegments(border.hostId, border.displayKey, AdjacencyEdge::Left, node.logicalH);
            border.right = buildEdgeSegments(border.hostId, border.displayKey, AdjacencyEdge::Right, node.logicalH);
            border.top = buildEdgeSegments(border.hostId, border.displayKey, AdjacencyEdge::Top, node.logicalW);
            border.bottom = buildEdgeSegments(border.hostId, border.displayKey, AdjacencyEdge::Bottom, node.logicalW);
            result.borders.push_back(std::move(border));
        }

        return result;
    }

    struct SeamFixedMovingResolution
    {
        bool valid{ false };
        size_t rootIdx{ 0 };
        size_t fixedIdx{ 0 };
        size_t movingIdx{ 0 };
        bool fixedIsA{ true };
        std::vector<size_t> movingSubtree;
    };

    // 单根锚点屏 + 蓝缝连通图割点隔离：决定被拖接缝的固定侧/移动侧及下游刚体平移子树
    inline SeamFixedMovingResolution ResolveSeamFixedAndMovingSubtree(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        WorkspaceSeamDescriptor const& seam,
        std::string_view anchorHostId,
        std::vector<WorkspaceSeamDescriptor> const* preResolvedSeams = nullptr)
    {
        SeamFixedMovingResolution out{};
        size_t const n = layout.displays.size();
        auto findDisplayIndex = [&](std::string_view hostId, std::string_view displayKey) -> std::optional<size_t> {
            for (size_t i = 0; i < n; ++i)
            {
                if (layout.displays[i].hostId == hostId && layout.displays[i].displayKey == displayKey)
                {
                    return i;
                }
            }
            return std::nullopt;
        };

        auto const anchorIdx = findDisplayIndex(seam.anchorHostId, seam.anchorDisplayKey);
        auto const targetIdx = findDisplayIndex(seam.targetHostId, seam.targetDisplayKey);
        if (!anchorIdx || !targetIdx || *anchorIdx == *targetIdx)
        {
            return out;
        }

        // 1. 构建全量活跃蓝缝无向邻接表（去重，且保证被拖缝一定存在）
        std::vector<std::vector<size_t>> adj(n);
        auto addEdge = [&](size_t u, size_t v) {
            if (u == v || u >= n || v >= n) return;
            if (std::find(adj[u].begin(), adj[u].end(), v) == adj[u].end())
            {
                adj[u].push_back(v);
            }
            if (std::find(adj[v].begin(), adj[v].end(), u) == adj[v].end())
            {
                adj[v].push_back(u);
            }
        };

        WorkspaceSeamResolution localResolution;
        std::vector<WorkspaceSeamDescriptor> const* seamsPtr = preResolvedSeams;
        if (!seamsPtr)
        {
            localResolution = ResolveAllWorkspaceSeams(layout, std::nullopt, std::nullopt);
            seamsPtr = &localResolution.seams;
        }
        for (auto const& s : *seamsPtr)
        {
            auto const u = findDisplayIndex(s.anchorHostId, s.anchorDisplayKey);
            auto const v = findDisplayIndex(s.targetHostId, s.targetDisplayKey);
            if (u && v)
            {
                addEdge(*u, *v);
            }
        }
        addEdge(*anchorIdx, *targetIdx);

        // 2. 选定唯一全局根锚点屏 rootIdx
        auto selectGlobalPrimary = [&]() -> size_t {
            std::optional<size_t> best;
            for (size_t i = 0; i < n; ++i)
            {
                auto const& d = layout.displays[i];
                if (!d.isPrimary) continue;
                if (!best)
                {
                    best = i;
                    continue;
                }
                auto const& b = layout.displays[*best];
                if (d.hostId < b.hostId || (d.hostId == b.hostId && d.displayKey < b.displayKey))
                {
                    best = i;
                }
            }
            return best.value_or(0);
        };

        size_t rootIdx = 0;
        if (!anchorHostId.empty())
        {
            std::optional<size_t> anchorPrimary;
            std::optional<size_t> anchorAny;
            for (size_t i = 0; i < n; ++i)
            {
                auto const& d = layout.displays[i];
                if (d.hostId != anchorHostId) continue;
                if (!anchorAny || d.displayKey < layout.displays[*anchorAny].displayKey)
                {
                    anchorAny = i;
                }
                if (d.isPrimary && (!anchorPrimary || d.displayKey < layout.displays[*anchorPrimary].displayKey))
                {
                    anchorPrimary = i;
                }
            }
            if (anchorPrimary)
            {
                rootIdx = *anchorPrimary;
            }
            else if (anchorAny)
            {
                rootIdx = *anchorAny;
            }
            else
            {
                rootIdx = selectGlobalPrimary();
            }
        }
        else
        {
            rootIdx = selectGlobalPrimary();
        }

        // 3. 从 rootIdx 做无权 BFS 求最短跳数，确定 (fixedIdx, movingIdx)
        constexpr size_t kUnreachable = (std::numeric_limits<size_t>::max)();
        std::vector<size_t> hopDist(n, kUnreachable);
        {
            std::queue<size_t> q;
            hopDist[rootIdx] = 0;
            q.push(rootIdx);
            while (!q.empty())
            {
                size_t const u = q.front();
                q.pop();
                for (size_t const v : adj[u])
                {
                    if (hopDist[v] == kUnreachable)
                    {
                        hopDist[v] = hopDist[u] + 1;
                        q.push(v);
                    }
                }
            }
        }

        auto const& dispA = layout.displays[*anchorIdx];
        auto const& dispB = layout.displays[*targetIdx];
        bool fixedIsA = true;
        if (hopDist[*anchorIdx] != hopDist[*targetIdx])
        {
            fixedIsA = (hopDist[*anchorIdx] < hopDist[*targetIdx]);
        }
        else
        {
            auto const& rootDisp = layout.displays[rootIdx];
            double const rootCx = rootDisp.xMm + rootDisp.widthMm * 0.5;
            double const rootCy = rootDisp.yMm + rootDisp.heightMm * 0.5;
            double const distA = std::hypot((dispA.xMm + dispA.widthMm * 0.5) - rootCx,
                                            (dispA.yMm + dispA.heightMm * 0.5) - rootCy);
            double const distB = std::hypot((dispB.xMm + dispB.widthMm * 0.5) - rootCx,
                                            (dispB.yMm + dispB.heightMm * 0.5) - rootCy);
            if (std::fabs(distA - distB) > 1e-6)
            {
                fixedIsA = (distA < distB);
            }
            else if (!anchorHostId.empty() && ((dispA.hostId == anchorHostId) != (dispB.hostId == anchorHostId)))
            {
                fixedIsA = (dispA.hostId == anchorHostId);
            }
            else if (dispA.isPrimary != dispB.isPrimary)
            {
                fixedIsA = dispA.isPrimary;
            }
            else
            {
                fixedIsA = true;
            }
        }

        size_t const fixedIdx = fixedIsA ? *anchorIdx : *targetIdx;
        size_t const movingIdx = fixedIsA ? *targetIdx : *anchorIdx;

        // 4. 割点隔离计算下游刚体平移子树 movingSubtree
        std::vector<bool> anchored(n, false);
        {
            std::queue<size_t> q;
            if (rootIdx != movingIdx)
            {
                anchored[rootIdx] = true;
                q.push(rootIdx);
            }
            if (!anchored[fixedIdx])
            {
                anchored[fixedIdx] = true;
                q.push(fixedIdx);
            }
            while (!q.empty())
            {
                size_t const u = q.front();
                q.pop();
                for (size_t const v : adj[u])
                {
                    if (v == movingIdx) continue;
                    if (!anchored[v])
                    {
                        anchored[v] = true;
                        q.push(v);
                    }
                }
            }
        }

        std::vector<bool> inSubtree(n, false);
        std::vector<size_t> movingSubtree;
        {
            std::queue<size_t> q;
            inSubtree[movingIdx] = true;
            q.push(movingIdx);
            while (!q.empty())
            {
                size_t const u = q.front();
                q.pop();
                movingSubtree.push_back(u);
                for (size_t const v : adj[u])
                {
                    if (anchored[v] || inSubtree[v]) continue;
                    inSubtree[v] = true;
                    q.push(v);
                }
            }
        }

        out.valid = true;
        out.rootIdx = rootIdx;
        out.fixedIdx = fixedIdx;
        out.movingIdx = movingIdx;
        out.fixedIsA = fixedIsA;
        out.movingSubtree = std::move(movingSubtree);
        return out;
    }

    inline bool ResolveSeamFixedIsA(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        WorkspaceSeamDescriptor const& seam,
        std::string_view anchorHostId)
    {
        auto const res = ResolveSeamFixedAndMovingSubtree(layout, seam, anchorHostId);
        return res.valid ? res.fixedIsA : true;
    }

    // 沿接缝切向（竖缝改 yMm、横缝改 xMm）平移目标屏及其下游连通子树，固定靠近唯一根锚点屏 (rootIdx) 一侧，并推离重叠屏
    inline PeerProtocol::UnifiedWorkspaceLayout ApplySeamTangentDelta(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        std::string_view seamId,
        double deltaMm,
        std::string_view anchorHostId)
    {
        if (!std::isfinite(deltaMm) || std::fabs(deltaMm) <= 1e-9) return layout;
        auto resolution = ResolveAllWorkspaceSeams(layout, std::nullopt, std::nullopt);
        WorkspaceSeamDescriptor const* matchedSeam = nullptr;
        for (auto const& s : resolution.seams)
        {
            if (s.seamId == seamId)
            {
                matchedSeam = &s;
                break;
            }
        }
        if (!matchedSeam) return layout;

        auto const fm = ResolveSeamFixedAndMovingSubtree(layout, *matchedSeam, anchorHostId, &resolution.seams);
        if (!fm.valid) return layout;

        size_t const fixedIdx = fm.fixedIdx;
        size_t const movingIdx = fm.movingIdx;

        auto fixedDisp = layout.displays[fixedIdx];
        auto movedDisp = layout.displays[movingIdx];

        if (matchedSeam->axis == WorkspaceSeamAxis::Vertical)
        {
            double nextY = movedDisp.yMm + deltaMm;
            double minY = fixedDisp.yMm - movedDisp.heightMm + kSeamMinOverlapMm;
            double maxY = fixedDisp.BottomMm() - kSeamMinOverlapMm;
            if (minY <= maxY) nextY = std::clamp(nextY, minY, maxY);
            movedDisp.yMm = UnifiedDetail::Round1(nextY);
        }
        else
        {
            double nextX = movedDisp.xMm + deltaMm;
            double minX = fixedDisp.xMm - movedDisp.widthMm + kSeamMinOverlapMm;
            double maxX = fixedDisp.RightMm() - kSeamMinOverlapMm;
            if (minX <= maxX) nextX = std::clamp(nextX, minX, maxX);
            movedDisp.xMm = UnifiedDetail::Round1(nextX);
        }

        double const dxMm = movedDisp.xMm - layout.displays[movingIdx].xMm;
        double const dyMm = movedDisp.yMm - layout.displays[movingIdx].yMm;

        auto nextLayout = layout;
        nextLayout.displays[fixedIdx] = fixedDisp;
        nextLayout.displays[movingIdx] = movedDisp;

        std::vector<bool> inSubtree(layout.displays.size(), false);
        for (size_t const idx : fm.movingSubtree)
        {
            if (idx < inSubtree.size()) inSubtree[idx] = true;
        }

        std::vector<PeerProtocol::UnifiedDisplayPlacement> fixedObstacles;
        fixedObstacles.reserve(fm.movingSubtree.size() + 1);
        fixedObstacles.push_back(fixedDisp);
        fixedObstacles.push_back(movedDisp);

        std::vector<size_t> otherIndices;
        std::vector<PeerProtocol::UnifiedDisplayPlacement> others;
        for (size_t i = 0; i < layout.displays.size(); ++i)
        {
            if (i == fixedIdx || i == movingIdx) continue;
            if (inSubtree[i])
            {
                // 蓝缝连通图下游子树刚体平移，保持下游既有相对排列不被撕裂
                auto rigidDisp = layout.displays[i];
                rigidDisp.xMm = UnifiedDetail::Round1(rigidDisp.xMm + dxMm);
                rigidDisp.yMm = UnifiedDetail::Round1(rigidDisp.yMm + dyMm);
                nextLayout.displays[i] = rigidDisp;
                fixedObstacles.push_back(rigidDisp);
                continue;
            }
            otherIndices.push_back(i);
            others.push_back(layout.displays[i]);
        }

        if (!others.empty())
        {
            auto pushedOthers = PushOverlappingDisplaysOutward(others, fixedObstacles);
            for (size_t k = 0; k < otherIndices.size(); ++k)
            {
                nextLayout.displays[otherIndices[k]] = pushedOthers[k];
            }
        }
        return nextLayout;
    }

    // 逻辑坐标（OS 全局点/像素）-> 全局物理毫米坐标投影（与 MapAnchorToPeer 严格零误差同构）
    inline Point2D LogicalPointToPhysicalMm(
        PeerProtocol::PeerDisplayDescriptor const& display,
        PeerProtocol::UnifiedDisplayPlacement const& placement,
        Point2D point) noexcept
    {
        double boundsW = std::max(display.boundsW, 1.0);
        double boundsH = std::max(display.boundsH, 1.0);
        double dpiScale = EffectiveBoundsDpiScale(display);
        double widthMm = placement.widthMm > 0.0 ? placement.widthMm : SafeMmExtent(display.orientedWidthMm, boundsW, dpiScale);
        double heightMm = placement.heightMm > 0.0 ? placement.heightMm : SafeMmExtent(display.orientedHeightMm, boundsH, dpiScale);

        double tx = std::clamp((point.x - display.boundsX) / boundsW, 0.0, 1.0);
        double ty = std::clamp((point.y - display.boundsY) / boundsH, 0.0, 1.0);
        return Point2D{
            placement.xMm + tx * widthMm,
            placement.yMm + ty * heightMm,
        };
    }

    // 全局物理毫米坐标 -> 逻辑坐标（OS 全局点/像素）逆投影（与 MapAnchorToPeer 严格零误差同构）
    inline Point2D PhysicalMmToLogicalPoint(
        PeerProtocol::PeerDisplayDescriptor const& display,
        PeerProtocol::UnifiedDisplayPlacement const& placement,
        Point2D pointMm) noexcept
    {
        double boundsW = std::max(display.boundsW, 1.0);
        double boundsH = std::max(display.boundsH, 1.0);
        double dpiScale = EffectiveBoundsDpiScale(display);
        double widthMm = placement.widthMm > 0.0 ? placement.widthMm : SafeMmExtent(display.orientedWidthMm, boundsW, dpiScale);
        double heightMm = placement.heightMm > 0.0 ? placement.heightMm : SafeMmExtent(display.orientedHeightMm, boundsH, dpiScale);

        double ux = std::clamp((pointMm.x - placement.xMm) / widthMm, 0.0, 1.0);
        double uy = std::clamp((pointMm.y - placement.yMm) / heightMm, 0.0, 1.0);
        return Point2D{
            ClampLogicalCoord(display.boundsX + ux * boundsW, display.boundsX, boundsW),
            ClampLogicalCoord(display.boundsY + uy * boundsH, display.boundsY, boundsH),
        };
    }

    // =========================================================================
    // 6. 解绑保留本机校准、画布元数据回填与同构画布光缝分类（P0 v2.8.0）
    // =========================================================================

    // 本地/远端解除配对时：仅剥离对端主机屏幕与 rememberedOrigins 残留键，
    // 100% 保留本机多屏已校准的物理毫米 (xMm, yMm, widthMm, heightMm) 坐标与本机记忆原点。
    inline std::optional<PeerProtocol::UnifiedWorkspaceLayout> StripRemotePeerDisplaysOnUnpair(
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& existing,
        std::string_view localHostId,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm>& rememberedOrigins,
        int64_t nowMs)
    {
        std::string const localPrefix = localHostId.empty()
            ? std::string{}
            : (std::string(localHostId) + "#");
        for (auto it = rememberedOrigins.begin(); it != rememberedOrigins.end();)
        {
            if (localPrefix.empty() || it->first.rfind(localPrefix, 0) != 0)
            {
                it = rememberedOrigins.erase(it);
            }
            else
            {
                ++it;
            }
        }

        if (!existing.has_value() || localHostId.empty())
        {
            return std::nullopt;
        }

        PeerProtocol::UnifiedWorkspaceLayout out{};
        out.v = PeerProtocol::kProtocolVersion;
        out.updatedAtMs = nowMs;
        out.updatedByHostId = std::string(localHostId);
        out.applyToSystem = false;
        out.displays.reserve(existing->displays.size());
        for (auto const& d : existing->displays)
        {
            if (d.hostId == localHostId)
            {
                out.displays.push_back(d);
            }
        }
        if (out.displays.empty())
        {
            return std::nullopt;
        }
        return out;
    }

    // 画布拖拽提交经由 TrayProtocol::UnifiedDisplayItem（不含 smartMonitorId 等扩展字段），
    // 在覆盖 unifiedLayout 前按 (hostId, displayKey) 从既有布局回填保留元数据。
    inline void BackfillDisplayMetadataFromExisting(
        std::vector<PeerProtocol::UnifiedDisplayPlacement>& editedDisplays,
        PeerProtocol::UnifiedWorkspaceLayout const& existing)
    {
        for (auto& dst : editedDisplays)
        {
            for (auto const& src : existing.displays)
            {
                if (src.hostId == dst.hostId && src.displayKey == dst.displayKey)
                {
                    if (dst.smartMonitorId.empty() && !src.smartMonitorId.empty())
                    {
                        dst.smartMonitorId = src.smartMonitorId;
                    }
                    if (dst.pnpId.empty() && !src.pnpId.empty())
                    {
                        dst.pnpId = src.pnpId;
                    }
                    if (dst.serialNumber == 0 && src.serialNumber != 0)
                    {
                        dst.serialNumber = src.serialNumber;
                    }
                    if (dst.hostName.empty() && !src.hostName.empty())
                    {
                        dst.hostName = src.hostName;
                    }
                    if (dst.name.empty() && !src.name.empty())
                    {
                        dst.name = src.name;
                    }
                    break;
                }
            }
        }
    }

    // 画布光缝归类（严禁比较 hostOs，确保 Win↔Win / Mac↔Mac 同构双机仍正确识别跨机光缝）
    enum class CanvasSeamKind
    {
        None = 0,
        IntraHost = 1,
        CrossHost = 2,
    };

    inline CanvasSeamKind ClassifyCanvasSeamKind(
        std::string_view hostIdA,
        bool isLocalA,
        std::string_view hostIdB,
        bool isLocalB) noexcept
    {
        if (!hostIdA.empty() && !hostIdB.empty())
        {
            return (hostIdA != hostIdB) ? CanvasSeamKind::CrossHost : CanvasSeamKind::IntraHost;
        }
        return (isLocalA != isLocalB) ? CanvasSeamKind::CrossHost : CanvasSeamKind::IntraHost;
    }
} // namespace PeerLayout
