#pragma once

// MiDisplay Peer Link 物理毫米坐标映射、重叠边缝计算、RTT 滞回选路与跨主机 DDC 物理屏匹配引擎。
// 100% 便携式 C++20，零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC v143) 直接编译和单元测试。

#include "PeerProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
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
    inline constexpr uint64_t kEndpointStaleTimeoutMs = 2500;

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
            uint64_t nowMs)
        {
            auto& ep = m_endpoints[ip];
            if (ep.ip.empty())
            {
                ep.ip = ip;
                ep.ewmaRttUs = isLinkLocal ? 400.0 : (isWiredHint ? 1200.0 : 4000.0);
            }
            ep.ctrlPort = ctrlPort;
            ep.bulkPort = bulkPort;
            ep.isLinkLocal = isLinkLocal;
            ep.isWiredHint = isWiredHint;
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
                    if (!best || ep.EffectiveCostUs() < best->EffectiveCostUs()
                        || (ep.EffectiveCostUs() == best->EffectiveCostUs() && ep.ip < best->ip))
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

            // 已有健康活跃端点：仅当候选连续健康 >= 2 次且 candidateCost + 300 < activeCost 时升级切换
            double activeCost = current->EffectiveCostUs();
            CandidateEndpoint const* bestUpgrade = nullptr;
            for (auto const& [_, ep] : m_endpoints)
            {
                if (ep.ip == current->ip || !isAlive(ep)) continue;
                if (ep.consecutiveHealthyProbes < kMinHealthyProbesForUpgrade) continue;
                double candCost = ep.EffectiveCostUs();
                if (candCost + kHysteresisMarginUs < activeCost)
                {
                    if (!bestUpgrade || candCost < bestUpgrade->EffectiveCostUs())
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

    inline double SafeMmExtent(double mm, double boundsPx) noexcept
    {
        if (mm > 0.0 && std::isfinite(mm)) return mm;
        return (boundsPx > 0.0 ? boundsPx : 1080.0) / 96.0 * 25.4;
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
            double anchorMm = SafeMmExtent(anchor.orientedHeightMm, anchorSpan);
            double peerMm = SafeMmExtent(peer.orientedHeightMm, peerSpan);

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
            double anchorMm = SafeMmExtent(anchor.orientedWidthMm, anchorSpan);
            double peerMm = SafeMmExtent(peer.orientedWidthMm, peerSpan);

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
            double anchorMm = SafeMmExtent(anchor.orientedHeightMm, anchorSpan);
            double peerMm = SafeMmExtent(peer.orientedHeightMm, peerSpan);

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
            double anchorMm = SafeMmExtent(anchor.orientedWidthMm, anchorSpan);
            double peerMm = SafeMmExtent(peer.orientedWidthMm, peerSpan);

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
        double anchorMm = SafeMmExtent(verticalSeam ? anchor.orientedHeightMm : anchor.orientedWidthMm, anchorSpan);
        double peerMm = SafeMmExtent(verticalSeam ? peer.orientedHeightMm : peer.orientedWidthMm, peerSpan);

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
} // namespace PeerLayout
