#pragma once

// MiDisplay Display Constants Convergence Engine（跨平台纯 C++20 头文件，零 Win32 依赖）。
//
// 本头文件只做“决策”，不触碰任何系统 API，因此可以在 macOS 上直接编译并回归；
// Windows 端 AppState（Wave 2）仅负责把真实 OS / CCD 事实喂进来，并执行这里算出的计划。
//
// 模块：
//   B1. 结构性活跃集写入闸门           DisplayWriteGateState / EvaluateOsDisplayChange
//   B2. 跨主机夹心检测 + 保轴稳态更新   DetectCrossHostSandwich / ApplyStationaryOsChangeWithSandwichGuard
//   D.  电平触发期望集 + HPD 对账       ComputeLevelTriggeredDesiredDisplays / HpdReconnectBackoffTracker /
//                                      ComputePostReconnectDisconnectKeys
//   C.  OS 投影就绪判定                 EvaluateOsProjectionReadiness
//   S.  多步仿真辅助                    SimulateReconcilePass（0 屏占位 → 单屏切回 → HPD 幽灵复活闭环）

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "PeerProtocol.h"
#include "PhysicalTopology.h"
#include "SystemDisplay.h"

namespace DisplayConvergence
{
    // =========================================================================
    // 0. 通用工具
    // =========================================================================

    // displayKey 规范化：ASCII 小写。OS 枚举（GDI / CCD / EDID 路径）对大小写并不稳定。
    inline std::string NormalizeKey(std::string_view raw)
    {
        std::string out;
        out.reserve(raw.size());
        for (char ch : raw)
        {
            out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        return out;
    }

    namespace Detail
    {
        inline std::unordered_set<std::string> NormalizeSet(std::unordered_set<std::string> const& in)
        {
            std::unordered_set<std::string> out;
            out.reserve(in.size());
            for (auto const& k : in) out.insert(NormalizeKey(k));
            return out;
        }

        inline PeerProtocol::PeerDisplayDescriptor const* FindDisplayByKey(
            PeerProtocol::PeerHostTopology const& topo,
            std::string_view key)
        {
            std::string const norm = NormalizeKey(key);
            for (auto const& d : topo.displays)
            {
                if (!d.displayKey.empty() && NormalizeKey(d.displayKey) == norm) return &d;
            }
            return nullptr;
        }

        // 合并组当前活动端口所属主机；无法解析时返回 nullopt。
        inline std::optional<std::string> ActivePortHostId(PeerProtocol::PhysicalMergedGroup const& g)
        {
            if (!g.activePortId.has_value() || g.activePortId->empty()) return std::nullopt;
            for (auto const& p : g.ports)
            {
                if (p.portId == *g.activePortId && p.hostId.has_value() && !p.hostId->empty())
                {
                    return *p.hostId;
                }
            }
            return std::nullopt;
        }

        inline PeerProtocol::PhysicalPortEntry const* ActivePort(PeerProtocol::PhysicalMergedGroup const& g)
        {
            if (!g.activePortId.has_value() || g.activePortId->empty()) return nullptr;
            for (auto const& p : g.ports)
            {
                if (p.portId == *g.activePortId) return &p;
            }
            return nullptr;
        }

        inline std::vector<std::string> LocalEndpointDisplayKeys(
            PeerProtocol::PhysicalMergedGroup const& g,
            std::string const& hostId)
        {
            std::vector<std::string> out;
            for (auto const& ep : g.endpointKeys)
            {
                auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                if (parsed && parsed->first == hostId) out.push_back(parsed->second);
            }
            return out;
        }

        inline bool GroupIsExplicitlySplit(
            PeerProtocol::PhysicalTopologyConfig const& topology,
            PeerProtocol::PhysicalMergedGroup const& g)
        {
            if (topology.splitPairs.empty()) return false;
            for (size_t i = 0; i < g.endpointKeys.size(); ++i)
            {
                for (size_t j = i + 1; j < g.endpointKeys.size(); ++j)
                {
                    if (PhysicalTopology::ContainsSplitPair(topology, g.endpointKeys[i], g.endpointKeys[j]))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        inline bool VectorContains(std::vector<std::string> const& v, std::string_view s)
        {
            return std::find(v.begin(), v.end(), s) != v.end();
        }
    } // namespace Detail

    // =========================================================================
    // 1. 结构性活跃集写入闸门（与计时器无关：活跃集增减 100% 禁止写物理常量）
    // =========================================================================

    enum class OsDisplayChangeGateAction
    {
        InitialBaseline,     // 首次观测：仅建立基线
        ActiveSetChanged,    // 活跃屏增减（HPD / 软断开 / 软重连 / 唤醒）：禁止写常量
        SuppressedWindow,    // 活跃集不变但处于程序自身操作抑制窗口：忽略
        AllowStationaryOsEdit // 活跃集不变且窗口外：视为用户在系统设置里的稳态编辑，允许写常量
    };

    struct DisplayWriteGateState
    {
        bool hasInitialized{ false };
        std::unordered_set<std::string> lastStableActiveDisplayKeys;      // 规范化（小写）
        std::unordered_map<std::string, int> lastStableRotations;         // key = 规范化 displayKey
    };

    struct OsDisplayChangeGateResult
    {
        OsDisplayChangeGateAction action{ OsDisplayChangeGateAction::InitialBaseline };
        std::vector<std::string> addedKeys;
        std::vector<std::string> removedKeys;
        std::vector<std::string> rotationChangedKeys;

        bool AllowsConstantWrite() const noexcept
        {
            return action == OsDisplayChangeGateAction::AllowStationaryOsEdit;
        }
    };

    // observedActiveRotations：当前活跃屏 displayKey → 旋转角（任意整数，内部归一化）。
    // suppressionWindowActive：调用方的“程序自身刚操作过显示配置”抑制窗口是否仍有效。
    inline OsDisplayChangeGateResult EvaluateOsDisplayChange(
        DisplayWriteGateState& state,
        std::unordered_map<std::string, int> const& observedActiveRotations,
        bool suppressionWindowActive)
    {
        OsDisplayChangeGateResult result;
        std::unordered_set<std::string> observedKeys;
        std::unordered_map<std::string, int> observedRot;
        for (auto const& [rawKey, rot] : observedActiveRotations)
        {
            if (rawKey.empty()) continue;
            std::string const k = NormalizeKey(rawKey);
            observedKeys.insert(k);
            observedRot[k] = PeerProtocol::NormalizeRotationDegrees(rot);
        }

        if (!state.hasInitialized)
        {
            state.hasInitialized = true;
            state.lastStableActiveDisplayKeys = std::move(observedKeys);
            state.lastStableRotations = std::move(observedRot);
            result.action = OsDisplayChangeGateAction::InitialBaseline;
            return result;
        }

        for (auto const& k : observedKeys)
        {
            if (state.lastStableActiveDisplayKeys.find(k) == state.lastStableActiveDisplayKeys.end())
            {
                result.addedKeys.push_back(k);
            }
        }
        for (auto const& k : state.lastStableActiveDisplayKeys)
        {
            if (observedKeys.find(k) == observedKeys.end()) result.removedKeys.push_back(k);
        }
        std::sort(result.addedKeys.begin(), result.addedKeys.end());
        std::sort(result.removedKeys.begin(), result.removedKeys.end());

        for (auto const& k : observedKeys)
        {
            auto prev = state.lastStableRotations.find(k);
            auto cur = observedRot.find(k);
            if (prev != state.lastStableRotations.end() && cur != observedRot.end()
                && prev->second != cur->second)
            {
                result.rotationChangedKeys.push_back(k);
            }
        }
        std::sort(result.rotationChangedKeys.begin(), result.rotationChangedKeys.end());

        if (!result.addedKeys.empty() || !result.removedKeys.empty())
        {
            // 活跃集变化：更新基线但绝不放行写入；与计时器无关。
            result.action = OsDisplayChangeGateAction::ActiveSetChanged;
            state.lastStableActiveDisplayKeys = std::move(observedKeys);
            state.lastStableRotations = std::move(observedRot);
            return result;
        }

        if (suppressionWindowActive)
        {
            // 抑制窗口内的变化属于程序自身操作的余波，基线保持不动。
            result.action = OsDisplayChangeGateAction::SuppressedWindow;
            result.rotationChangedKeys.clear();
            return result;
        }

        result.action = OsDisplayChangeGateAction::AllowStationaryOsEdit;
        state.lastStableRotations = std::move(observedRot);
        return result;
    }

    // =========================================================================
    // 2. 跨主机夹心检测 + 保轴稳态更新
    // =========================================================================

    struct CrossHostSandwichAxes
    {
        bool xSandwiched{ false };
        bool ySandwiched{ false };

        bool operator==(CrossHostSandwichAxes const&) const = default;
    };

    inline constexpr double kSandwichTouchGapMm = 15.0;   // 相邻判定的最大缝隙/重叠
    inline constexpr double kSandwichMinBandOverlapMm = 20.0; // 垂直带内最小重叠

    namespace Detail
    {
        struct Rect
        {
            double x{ 0.0 };
            double y{ 0.0 };
            double w{ 0.0 };
            double h{ 0.0 };
            double Right() const noexcept { return x + w; }
            double Bottom() const noexcept { return y + h; }
            double MidX() const noexcept { return x + w * 0.5; }
            double MidY() const noexcept { return y + h * 0.5; }
        };

        inline Rect RectOf(PeerProtocol::UnifiedDisplayPlacement const& d) noexcept
        {
            return Rect{ d.xMm, d.yMm, d.widthMm, d.heightMm };
        }

        inline PeerProtocol::PhysicalMergedGroup const* FindMergedGroupForEndpointCaseInsensitive(
            PeerProtocol::PhysicalTopologyConfig const& topology,
            std::string const& hostId,
            std::string_view displayKey)
        {
            std::string const normKey = NormalizeKey(displayKey);
            for (auto const& g : topology.mergedGroups)
            {
                for (auto const& ep : g.endpointKeys)
                {
                    if (auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                        parsed && parsed->first == hostId && NormalizeKey(parsed->second) == normKey)
                    {
                        return &g;
                    }
                }
                for (auto const& p : g.ports)
                {
                    if (!p.endpointKey.has_value()) continue;
                    if (auto parsed = PhysicalTopology::ParseEndpointKey(*p.endpointKey);
                        parsed && parsed->first == hostId && NormalizeKey(parsed->second) == normKey)
                    {
                        return &g;
                    }
                }
            }
            return nullptr;
        }
    } // namespace Detail

    // 跨主机夹心检测（与 macOS DisplayConvergenceEvaluator.detectCrossHostSandwich 严格对称：local–peer–local）：
    // 判断是否存在两块当前活跃的本机显示器 (A, B) 与一块非本机/对端拥有的物理显示器 M，
    // 在权威物理毫米坐标系中 M 水平或垂直夹在 A 与 B 之间（且另一轴重叠 >= 20mm）。
    inline CrossHostSandwichAxes DetectCrossHostSandwich(
        std::unordered_set<std::string> const& activeLocalKeys,
        std::string const& localHostId,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        PeerProtocol::UnifiedWorkspaceLayout const& currentLayout,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology = nullptr)
    {
        CrossHostSandwichAxes agg;
        if (activeLocalKeys.size() < 2u || localHostId.empty())
        {
            return agg;
        }

        PeerProtocol::PhysicalTopologyConfig const* effectiveTopology = nullptr;
        if (physicalTopology != nullptr && !physicalTopology->IsEmpty())
        {
            effectiveTopology = physicalTopology;
        }
        else if (currentLayout.physicalTopology.has_value() && !currentLayout.physicalTopology->IsEmpty())
        {
            effectiveTopology = &(*currentLayout.physicalTopology);
        }

        auto findOrigin = [&](std::string const& hostId, std::string const& displayKey)
            -> PeerProtocol::UnifiedDisplayOriginMm const*
        {
            std::string const exactKey = PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey);
            if (auto it = canonicalOrigins.find(exactKey); it != canonicalOrigins.end())
            {
                return &it->second;
            }
            std::string const wanted = NormalizeKey(exactKey);
            for (auto const& [k, v] : canonicalOrigins)
            {
                if (NormalizeKey(k) == wanted) return &v;
            }
            return nullptr;
        };

        auto findLayoutDisplay = [&](std::string const& hostId, std::string const& displayKey)
            -> PeerProtocol::UnifiedDisplayPlacement const*
        {
            std::string const normKey = NormalizeKey(displayKey);
            for (auto const& d : currentLayout.displays)
            {
                if (d.hostId == hostId && NormalizeKey(d.displayKey) == normKey)
                {
                    return &d;
                }
            }
            return nullptr;
        };

        auto makeRect = [&](std::string const& hostId, std::string const& displayKey) -> std::optional<Detail::Rect> {
            auto const* rec = findOrigin(hostId, displayKey);
            auto const* disp = findLayoutDisplay(hostId, displayKey);

            double x = 0.0, y = 0.0;
            bool hasPos = false;
            if (rec != nullptr && std::isfinite(rec->xMm) && std::isfinite(rec->yMm))
            {
                x = rec->xMm;
                y = rec->yMm;
                hasPos = true;
            }
            else if (disp != nullptr && std::isfinite(disp->xMm) && std::isfinite(disp->yMm))
            {
                x = disp->xMm;
                y = disp->yMm;
                hasPos = true;
            }
            if (!hasPos) return std::nullopt;

            double w = 0.0, h = 0.0;
            if (rec != nullptr && std::isfinite(rec->widthMm) && rec->widthMm > 0.0)
            {
                w = rec->widthMm;
            }
            else if (disp != nullptr && std::isfinite(disp->widthMm) && disp->widthMm > 0.0)
            {
                w = disp->widthMm;
            }
            if (rec != nullptr && std::isfinite(rec->heightMm) && rec->heightMm > 0.0)
            {
                h = rec->heightMm;
            }
            else if (disp != nullptr && std::isfinite(disp->heightMm) && disp->heightMm > 0.0)
            {
                h = disp->heightMm;
            }
            if (!(w > 0.0 && h > 0.0)) return std::nullopt;
            return Detail::Rect{ x, y, w, h };
        };

        std::vector<Detail::Rect> localRects;
        localRects.reserve(activeLocalKeys.size());
        std::unordered_set<std::string> activeLocalGroupIds;
        std::unordered_set<std::string> seenLocalKeys;
        for (auto const& displayKey : activeLocalKeys)
        {
            if (displayKey.empty()) continue;
            std::string const normKey = NormalizeKey(displayKey);
            if (!seenLocalKeys.insert(normKey).second) continue;
            if (auto r = makeRect(localHostId, displayKey))
            {
                localRects.push_back(*r);
            }
            if (effectiveTopology != nullptr)
            {
                if (auto const* grp = Detail::FindMergedGroupForEndpointCaseInsensitive(
                        *effectiveTopology, localHostId, displayKey))
                {
                    activeLocalGroupIds.insert(grp->groupId);
                }
            }
        }
        if (localRects.size() < 2u) return agg;

        std::vector<Detail::Rect> offHostRects;
        std::unordered_set<std::string> seenOffHostKeys;

        // 1) mergedGroups 中当前非本机活跃的共享物理屏
        if (effectiveTopology != nullptr)
        {
            for (auto const& g : effectiveTopology->mergedGroups)
            {
                if (activeLocalGroupIds.find(g.groupId) != activeLocalGroupIds.end()) continue;
                auto const ownerHost = Detail::ActivePortHostId(g);
                bool const explicitlyLocal = ownerHost.has_value() && *ownerHost == localHostId;
                bool const explicitlyPeer = ownerHost.has_value() && *ownerHost != localHostId;

                std::vector<std::pair<std::string, std::string>> peerIds;
                std::vector<std::pair<std::string, std::string>> localIds;
                auto collectEp = [&](std::string const& ep) {
                    if (auto parsed = PhysicalTopology::ParseEndpointKey(ep))
                    {
                        if (parsed->first == localHostId) localIds.emplace_back(parsed->first, parsed->second);
                        else peerIds.emplace_back(parsed->first, parsed->second);
                    }
                };
                for (auto const& ep : g.endpointKeys) collectEp(ep);
                for (auto const& p : g.ports)
                {
                    if (p.endpointKey.has_value()) collectEp(*p.endpointKey);
                }
                if (!(explicitlyPeer || (!explicitlyLocal && !peerIds.empty()))) continue;

                std::optional<Detail::Rect> chosen;
                for (auto const& [hId, dKey] : peerIds)
                {
                    if (auto r = makeRect(hId, dKey))
                    {
                        chosen = r;
                        break;
                    }
                }
                if (!chosen.has_value())
                {
                    for (auto const& [hId, dKey] : localIds)
                    {
                        if (auto r = makeRect(hId, dKey))
                        {
                            chosen = r;
                            break;
                        }
                    }
                }
                if (chosen.has_value() && seenOffHostKeys.insert("grp:" + g.groupId).second)
                {
                    offHostRects.push_back(*chosen);
                }
            }
        }

        // 2) 当前布局中归属对端且未在本机活跃的屏幕（跳过与本机活跃屏共享 mergedGroup 的兄弟端点）
        for (auto const& disp : currentLayout.displays)
        {
            if (disp.hostId == localHostId) continue;
            if (effectiveTopology != nullptr)
            {
                if (auto const* grp = Detail::FindMergedGroupForEndpointCaseInsensitive(
                        *effectiveTopology, disp.hostId, disp.displayKey))
                {
                    if (activeLocalGroupIds.find(grp->groupId) != activeLocalGroupIds.end()) continue;
                    if (!seenOffHostKeys.insert("grp:" + grp->groupId).second) continue;
                }
                else
                {
                    std::string const k = NormalizeKey(
                        PeerProtocol::MakeRememberedDisplayOriginKey(disp.hostId, disp.displayKey));
                    if (!seenOffHostKeys.insert(k).second) continue;
                }
            }
            else
            {
                std::string const k = NormalizeKey(
                    PeerProtocol::MakeRememberedDisplayOriginKey(disp.hostId, disp.displayKey));
                if (!seenOffHostKeys.insert(k).second) continue;
            }
            if (auto r = makeRect(disp.hostId, disp.displayKey))
            {
                offHostRects.push_back(*r);
            }
        }

        if (offHostRects.empty()) return agg;

        for (size_t i = 0; i + 1 < localRects.size(); ++i)
        {
            for (size_t j = i + 1; j < localRects.size(); ++j)
            {
                auto const& a = localRects[i];
                auto const& b = localRects[j];

                auto const& left = (a.MidX() <= b.MidX()) ? a : b;
                auto const& right = (a.MidX() <= b.MidX()) ? b : a;
                auto const& top = (a.MidY() <= b.MidY()) ? a : b;
                auto const& bottom = (a.MidY() <= b.MidY()) ? b : a;

                double const spanMinY = std::min(a.y, b.y);
                double const spanMaxY = std::max(a.Bottom(), b.Bottom());
                double const spanMinX = std::min(a.x, b.x);
                double const spanMaxX = std::max(a.Right(), b.Right());

                for (auto const& m : offHostRects)
                {
                    if (!agg.xSandwiched)
                    {
                        double const vOverlap = std::min(m.Bottom(), spanMaxY) - std::max(m.y, spanMinY);
                        bool const sitsHorizontallyBetween =
                            (right.x - left.Right() > kSandwichTouchGapMm)
                            && (m.x < right.x)
                            && (m.Right() > left.Right())
                            && (m.MidX() > left.Right() - kSandwichTouchGapMm)
                            && (m.MidX() < right.x + kSandwichTouchGapMm);
                        if (sitsHorizontallyBetween && vOverlap >= kSandwichMinBandOverlapMm)
                        {
                            agg.xSandwiched = true;
                        }
                    }

                    if (!agg.ySandwiched)
                    {
                        double const hOverlap = std::min(m.Right(), spanMaxX) - std::max(m.x, spanMinX);
                        bool const sitsVerticallyBetween =
                            (bottom.y - top.Bottom() > kSandwichTouchGapMm)
                            && (m.y < bottom.y)
                            && (m.Bottom() > top.Bottom())
                            && (m.MidY() > top.Bottom() - kSandwichTouchGapMm)
                            && (m.MidY() < bottom.y + kSandwichTouchGapMm);
                        if (sitsVerticallyBetween && hOverlap >= kSandwichMinBandOverlapMm)
                        {
                            agg.ySandwiched = true;
                        }
                    }

                    if (agg.xSandwiched && agg.ySandwiched)
                    {
                        return agg;
                    }
                }
            }
        }

        return agg;
    }

    // 逐个本机活跃屏返回跨主机夹心冻结轴（与 Swift 一致：任一活跃屏对被异机屏夹心时，该轴冻结所有活跃本机屏）。
    inline std::unordered_map<std::string, CrossHostSandwichAxes> DetectCrossHostSandwichPerDisplay(
        std::unordered_set<std::string> const& activeLocalKeys,
        std::string const& localHostId,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        PeerProtocol::UnifiedWorkspaceLayout const& currentLayout,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology)
    {
        std::unordered_map<std::string, CrossHostSandwichAxes> out;
        auto const agg = DetectCrossHostSandwich(
            activeLocalKeys, localHostId, canonicalOrigins, currentLayout, physicalTopology);
        for (auto const& rawKey : activeLocalKeys)
        {
            if (rawKey.empty()) continue;
            out[NormalizeKey(rawKey)] = agg;
        }
        return out;
    }

    struct StationaryOsChangeResult
    {
        bool changed{ false };
        std::vector<std::string> updatedKeys;                     // "hostId#displayKey"
        std::unordered_map<std::string, CrossHostSandwichAxes> frozenAxesByKey; // 规范化 displayKey → 冻结轴
    };

    // 稳态系统设置编辑 → 写回规范常量（仅在闸门返回 AllowStationaryOsEdit 时调用）。
    // observedLocalPlacements：本机活跃屏已对齐到统一毫米坐标系的新观测（含朝向后的 width/height 与旋转）。
    //   - 非夹心：更新 (xMm, yMm)、朝向宽高、旋转，并把合并组兄弟中心对齐同步（永不抹除，兄弟保留自身尺寸/旋转）。
    //   - x 夹心：冻结规范 xMm，仅应用观测到的垂直 ΔyMm（相对规范槽位）与旋转/朝向宽高。
    //   - y 夹心：冻结规范 yMm，仅应用观测到的水平 ΔxMm 与旋转/朝向宽高。
    inline StationaryOsChangeResult ApplyStationaryOsChangeWithSandwichGuard(
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm>& canonicalOrigins,
        std::string const& localHostId,
        std::vector<PeerProtocol::UnifiedDisplayPlacement> const& observedLocalPlacements,
        PeerProtocol::UnifiedWorkspaceLayout const& currentLayout,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology,
        int64_t stampMs,
        std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> const* modeHints = nullptr)
    {
        StationaryOsChangeResult result;
        std::unordered_set<std::string> activeKeys;
        for (auto const& p : observedLocalPlacements)
        {
            if (p.hostId == localHostId) activeKeys.insert(p.displayKey);
        }
        auto const axesByKey = DetectCrossHostSandwichPerDisplay(
            activeKeys, localHostId, canonicalOrigins, currentLayout, physicalTopology);

        PeerProtocol::UnifiedWorkspaceLayout staged{};
        staged.v = PeerProtocol::kProtocolVersion;
        staged.updatedAtMs = stampMs;
        staged.updatedByHostId = localHostId;
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> before = canonicalOrigins;

        for (auto const& obs : observedLocalPlacements)
        {
            if (obs.hostId != localHostId || obs.displayKey.empty()) continue;
            if (!std::isfinite(obs.xMm) || !std::isfinite(obs.yMm)) continue;
            auto p = obs;
            p.rotationDegrees = PeerProtocol::NormalizeRotationDegrees(obs.rotationDegrees);
            std::string const normKey = NormalizeKey(obs.displayKey);
            CrossHostSandwichAxes axes{};
            if (auto it = axesByKey.find(normKey); it != axesByKey.end()) axes = it->second;

            auto canon = canonicalOrigins.find(PeerProtocol::MakeRememberedDisplayOriginKey(obs.hostId, obs.displayKey));
            if (canon != canonicalOrigins.end())
            {
                if (axes.xSandwiched) p.xMm = canon->second.xMm; // 冻结 x：仅保留 ΔY
                if (axes.ySandwiched) p.yMm = canon->second.yMm; // 冻结 y：仅保留 ΔX
            }
            else
            {
                axes = CrossHostSandwichAxes{}; // 无规范记录可冻结：按首次播种处理
            }
            result.frozenAxesByKey[normKey] = axes;
            staged.displays.push_back(std::move(p));
        }
        if (staged.displays.empty()) return result;

        PeerProtocol::RecordAuthoritativeDisplayConstants(canonicalOrigins, staged, physicalTopology, stampMs, modeHints);
        for (auto const& [k, v] : canonicalOrigins)
        {
            auto it = before.find(k);
            if (it == before.end() || !(it->second == v))
            {
                result.updatedKeys.push_back(k);
            }
        }
        std::sort(result.updatedKeys.begin(), result.updatedKeys.end());
        result.changed = !result.updatedKeys.empty();
        return result;
    }

    // =========================================================================
    // 2b. Windows 严格托管：纯模式选择 / 精选枚举 / 模式 + 旋转失配对账（macOS Clang 可直接单测）
    // =========================================================================

    struct DisplayModeCandidate
    {
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int refreshRateHz{ 0 };
        bool interlaced{ false };
        int bitsPerPel{ 32 };
    };

    struct DisplayModeSelectionResult
    {
        // 已按目标旋转奇偶定向的像素宽高（可直接写入 DEVMODE.dmPelsWidth / dmPelsHeight）。
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int refreshRateHz{ 0 };
        bool matchedTargetResolution{ false };
        bool matchedTargetRefreshRate{ false };

        bool operator==(DisplayModeSelectionResult const&) const = default;
    };

    namespace Detail
    {
        inline bool IsUsableModeCandidate(DisplayModeCandidate const& c) noexcept
        {
            return !c.interlaced && c.bitsPerPel >= 32 && c.pixelWidth > 0 && c.pixelHeight > 0 && c.refreshRateHz > 0;
        }

        inline int AbsInt(int v) noexcept { return v < 0 ? -v : v; }
    } // namespace Detail

    // 选择最佳 Windows 桌面模式。
    //  - 过滤隔行 / < 32bpp / 非法尺寸 / 非正刷新率；候选与目标统一按 targetRotationDegrees 奇偶定向（枚举朝向无关）。
    //  - 优先精确 (W, H)：targetRefreshRateHz > 0 时取 ±1 Hz 内最接近者，否则（或该 Hz 在当前端口 / 线材不可用）取该分辨率最高刷新率。
    //  - (W, H) 不存在（如双模显示器已切换）：回退原生 / 最大像素面积 + 最高刷新率。
    inline std::optional<DisplayModeSelectionResult> SelectBestWindowsDisplayMode(
        std::vector<DisplayModeCandidate> const& candidates,
        int targetRotationDegrees,
        int targetPixelWidth,
        int targetPixelHeight,
        int targetRefreshRateHz)
    {
        struct Oriented { int w; int h; int hz; };
        std::vector<Oriented> usable;
        usable.reserve(candidates.size());
        for (auto const& c : candidates)
        {
            if (!Detail::IsUsableModeCandidate(c)) continue;
            auto const [w, h] = PeerProtocol::AlignDimensionsToRotation(c.pixelWidth, c.pixelHeight, targetRotationDegrees);
            usable.push_back({ w, h, c.refreshRateHz });
        }
        if (usable.empty()) return std::nullopt;

        auto const [tw, th] = PeerProtocol::AlignDimensionsToRotation(targetPixelWidth, targetPixelHeight, targetRotationDegrees);
        if (tw > 0 && th > 0)
        {
            int bestHz = -1;
            int highestHz = -1;
            bool within = false;
            bool any = false;
            for (auto const& m : usable)
            {
                if (m.w != tw || m.h != th) continue;
                any = true;
                highestHz = std::max(highestHz, m.hz);
                if (targetRefreshRateHz > 0 && Detail::AbsInt(m.hz - targetRefreshRateHz) <= 1)
                {
                    // ±1 Hz 内取最接近者；距离相同取更高刷新率
                    if (!within
                        || Detail::AbsInt(m.hz - targetRefreshRateHz) < Detail::AbsInt(bestHz - targetRefreshRateHz)
                        || (Detail::AbsInt(m.hz - targetRefreshRateHz) == Detail::AbsInt(bestHz - targetRefreshRateHz) && m.hz > bestHz))
                    {
                        bestHz = m.hz;
                    }
                    within = true;
                }
            }
            if (any)
            {
                DisplayModeSelectionResult r;
                r.pixelWidth = tw;
                r.pixelHeight = th;
                r.matchedTargetResolution = true;
                r.matchedTargetRefreshRate = within;
                r.refreshRateHz = within ? bestHz : highestHz;
                return r;
            }
        }

        // 回退：原生 / 最大像素面积（同面积取更宽者），再取该分辨率最高刷新率。
        Oriented best = usable.front();
        for (auto const& m : usable)
        {
            long long const area = static_cast<long long>(m.w) * m.h;
            long long const bestArea = static_cast<long long>(best.w) * best.h;
            if (area > bestArea || (area == bestArea && m.w > best.w)) best = m;
        }
        int hz = 0;
        for (auto const& m : usable)
        {
            if (m.w == best.w && m.h == best.h) hz = std::max(hz, m.hz);
        }
        DisplayModeSelectionResult r;
        r.pixelWidth = best.w;
        r.pixelHeight = best.h;
        r.refreshRateHz = hz;
        return r;
    }

    inline constexpr size_t kMaxCuratedDisplayModes = 24;
    inline constexpr size_t kMaxCuratedRatesPerMode = 16;

    inline uint32_t PackDisplayModeId(int w, int h, bool hidpi = false) noexcept
    {
        return ((static_cast<uint32_t>(w) & 0x7FFFu) << 16) | ((static_cast<uint32_t>(h) & 0x7FFFu) << 1) | (hidpi ? 1u : 0u);
    }

    // 把桌面模式去重为精选分辨率桶：面积降序（同面积宽者在前），每桶刷新率降序去重；
    // 始终保留当前活动模式（即使被上限挤出或枚举中缺失）；Windows 下 hidpi 恒为 false。
    inline std::vector<SystemDisplay::DisplayModeOption> CurateDisplayModeOptions(
        std::vector<DisplayModeCandidate> const& candidates,
        int currentW,
        int currentH,
        int currentHz,
        size_t maxModes = kMaxCuratedDisplayModes,
        size_t maxRatesPerMode = kMaxCuratedRatesPerMode)
    {
        if (maxModes == 0) maxModes = 1;
        if (maxRatesPerMode == 0) maxRatesPerMode = 1;

        std::vector<SystemDisplay::DisplayModeOption> out;
        auto findBucket = [&out](int w, int h) -> SystemDisplay::DisplayModeOption* {
            for (auto& m : out)
            {
                if (m.w == static_cast<uint32_t>(w) && m.h == static_cast<uint32_t>(h)) return &m;
            }
            return nullptr;
        };
        auto addRate = [](SystemDisplay::DisplayModeOption& m, int hz) {
            if (hz <= 0 || hz > 0xFFFF) return;
            auto const r = static_cast<uint16_t>(hz);
            if (std::find(m.rates.begin(), m.rates.end(), r) == m.rates.end()) m.rates.push_back(r);
        };
        auto addBucket = [&](int w, int h) -> SystemDisplay::DisplayModeOption& {
            SystemDisplay::DisplayModeOption m;
            m.w = m.pxW = static_cast<uint32_t>(w);
            m.h = m.pxH = static_cast<uint32_t>(h);
            m.hidpi = false;
            m.id = PackDisplayModeId(w, h, false);
            out.push_back(std::move(m));
            return out.back();
        };

        for (auto const& c : candidates)
        {
            if (!Detail::IsUsableModeCandidate(c)) continue;
            auto* bucket = findBucket(c.pixelWidth, c.pixelHeight);
            if (bucket == nullptr) bucket = &addBucket(c.pixelWidth, c.pixelHeight);
            addRate(*bucket, c.refreshRateHz);
        }

        bool const haveCurrent = currentW > 0 && currentH > 0;
        if (haveCurrent)
        {
            auto* cur = findBucket(currentW, currentH);
            if (cur == nullptr) cur = &addBucket(currentW, currentH);
            addRate(*cur, currentHz);
            cur->active = true;
        }

        for (auto& m : out)
        {
            std::sort(m.rates.begin(), m.rates.end(), std::greater<uint16_t>());
            if (m.rates.size() > maxRatesPerMode)
            {
                m.rates.resize(maxRatesPerMode);
                if (m.active && currentHz > 0 && currentHz <= 0xFFFF
                    && std::find(m.rates.begin(), m.rates.end(), static_cast<uint16_t>(currentHz)) == m.rates.end())
                {
                    m.rates.back() = static_cast<uint16_t>(currentHz);
                    std::sort(m.rates.begin(), m.rates.end(), std::greater<uint16_t>());
                }
            }
        }

        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            uint64_t const aa = static_cast<uint64_t>(a.w) * a.h;
            uint64_t const ba = static_cast<uint64_t>(b.w) * b.h;
            if (aa != ba) return aa > ba;
            if (a.w != b.w) return a.w > b.w;
            return a.h > b.h;
        });
        if (out.size() > maxModes)
        {
            auto activeIt = std::find_if(out.begin(), out.end(), [](auto const& m) { return m.active; });
            bool const activeCut = activeIt != out.end()
                && static_cast<size_t>(std::distance(out.begin(), activeIt)) >= maxModes;
            SystemDisplay::DisplayModeOption keep;
            if (activeCut) keep = *activeIt;
            out.resize(maxModes);
            if (activeCut)
            {
                out.back() = std::move(keep);
            }
        }
        return out;
    }

    // 活跃显示器与规范托管（旋转 / 像素分辨率 / 刷新率）的失配；activeCount >= 1 即生效（单屏同样托管）。
    struct DisplayModeAndRotationMismatch
    {
        std::string displayKey;
        int targetRotationDegrees{ -1 };
        int targetPixelWidth{ 0 };
        int targetPixelHeight{ 0 };
        int targetRefreshRateHz{ 0 };
        bool rotationDiffers{ false };
        bool modeDiffers{ false };
        bool refreshRateDiffers{ false };

        bool operator==(DisplayModeAndRotationMismatch const&) const = default;
    };

    inline PeerProtocol::UnifiedDisplayOriginMm const* FindCanonicalOriginNormalized(
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        std::string const& hostId,
        std::string const& displayKey)
    {
        auto it = canonicalOrigins.find(PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey));
        if (it != canonicalOrigins.end()) return &it->second;
        std::string const wanted = NormalizeKey(PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey));
        for (auto const& [k, v] : canonicalOrigins)
        {
            if (NormalizeKey(k) == wanted) return &v;
        }
        return nullptr;
    }

    inline std::vector<DisplayModeAndRotationMismatch> ComputeCanonicalModeAndRotationMismatches(
        std::string const& localHostId,
        PeerProtocol::PeerHostTopology const& localTopo,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins)
    {
        std::vector<DisplayModeAndRotationMismatch> out;
        for (auto const& d : localTopo.displays)
        {
            if (!d.isActive || d.displayKey.empty()) continue;
            auto const* canon = FindCanonicalOriginNormalized(canonicalOrigins, localHostId, d.displayKey);
            if (canon == nullptr) continue;

            int const observedRot = PeerProtocol::NormalizeRotationDegrees(d.rotationDegrees);
            int const expectedRot = canon->rotationDegrees >= 0
                ? PeerProtocol::NormalizeRotationDegrees(canon->rotationDegrees) : -1;
            int const targetRot = expectedRot >= 0 ? expectedRot : observedRot;

            DisplayModeAndRotationMismatch m;
            m.displayKey = d.displayKey;
            m.targetRotationDegrees = targetRot;
            m.rotationDiffers = expectedRot >= 0 && expectedRot != observedRot;

            auto const [obsW, obsH] = PeerProtocol::AlignDimensionsToRotation(d.pixelWidth, d.pixelHeight, targetRot);
            m.targetPixelWidth = obsW;
            m.targetPixelHeight = obsH;
            if (Detail::IsUsableModeCandidate({ canon->pixelWidth, canon->pixelHeight, 1, false, 32 }))
            {
                auto const [expW, expH] = PeerProtocol::AlignDimensionsToRotation(canon->pixelWidth, canon->pixelHeight, targetRot);
                m.targetPixelWidth = expW;
                m.targetPixelHeight = expH;
                m.modeDiffers = d.pixelWidth > 0 && d.pixelHeight > 0 && (expW != obsW || expH != obsH);
            }

            m.targetRefreshRateHz = d.refreshRateHz;
            if (canon->refreshRateHz > 0)
            {
                m.targetRefreshRateHz = canon->refreshRateHz;
                m.refreshRateDiffers = d.refreshRateHz > 0 && Detail::AbsInt(d.refreshRateHz - canon->refreshRateHz) > 1;
            }

            if (m.rotationDiffers || m.modeDiffers || m.refreshRateDiffers) out.push_back(std::move(m));
        }
        return out;
    }

    // =========================================================================
    // 3. 电平触发期望集 + HPD 对账
    // =========================================================================

    struct RotationMismatch
    {
        std::string displayKey;
        int observedRotation{ 0 };
        int expectedRotation{ 0 };

        bool operator==(RotationMismatch const&) const = default;
    };

    struct LevelTriggeredReconcilePlan
    {
        // 本机应当上线（活动端口指向本机）但当前未激活的 displayKey。
        std::vector<std::string> desiredReconnectKeys;
        // 本机在 mergedGroups 中所有活动端口指向本机的端点 displayKey（规范化），含尚未枚举完成的唤醒中屏幕。
        std::unordered_set<std::string> desiredLocalOwnerKeys;
        // 本机当前仍激活、但已被异机合法认领（活动端口指向对端）的 displayKey：应再次软断开（HPD 幽灵复活）。
        std::vector<std::string> nonDesiredOffHostKeys;
        // 所有活动端口指向对端的本机 displayKey（规范化），传入 CCD SoftReconnect / EnsureTargetActive 作为排除集。
        std::unordered_set<std::string> excludedOffHostKeys;
        // 规范常量中记录的期望旋转角（0/90/180/270），key = 本机 displayKey 原样。
        std::unordered_map<std::string, int> expectedRotationByKey;
        // 活跃但旋转角与规范常量不一致的本机屏。
        std::vector<RotationMismatch> rotationMismatches;
        // 触发本计划的物理拓扑版本，供退避器识别“拓扑已变”。
        uint64_t topologyRevision{ 0 };

        bool IsEmpty() const noexcept
        {
            return desiredReconnectKeys.empty() && nonDesiredOffHostKeys.empty() && rotationMismatches.empty();
        }
    };

    inline std::optional<int> LookupExpectedRotation(
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        std::string const& hostId,
        std::string const& displayKey)
    {
        auto it = canonicalOrigins.find(PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey));
        if (it == canonicalOrigins.end())
        {
            std::string const wanted = NormalizeKey(PeerProtocol::MakeRememberedDisplayOriginKey(hostId, displayKey));
            for (auto cit = canonicalOrigins.begin(); cit != canonicalOrigins.end(); ++cit)
            {
                if (NormalizeKey(cit->first) == wanted)
                {
                    it = cit;
                    break;
                }
            }
        }
        if (it == canonicalOrigins.end() || it->second.rotationDegrees < 0) return std::nullopt;
        return PeerProtocol::NormalizeRotationDegrees(it->second.rotationDegrees);
    }

    inline LevelTriggeredReconcilePlan ComputeLevelTriggeredDesiredDisplays(
        PeerProtocol::PhysicalTopologyConfig const& topology,
        std::string const& localHostId,
        PeerProtocol::PeerHostTopology const& localTopo,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopo,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        std::unordered_set<std::string> const& pendingHardwareSwitchGroupIds = {},
        std::unordered_set<std::string> const& confirmedSwitchedGroupIds = {})
    {
        LevelTriggeredReconcilePlan plan;
        plan.topologyRevision = topology.revision;
        std::unordered_set<std::string> seenReconnect;
        std::unordered_set<std::string> seenDisconnect;

        for (auto const& g : topology.mergedGroups)
        {
            auto const ownerHost = Detail::ActivePortHostId(g);
            if (!ownerHost.has_value()) continue;
            auto localKeys = Detail::LocalEndpointDisplayKeys(g, localHostId);
            for (auto const& port : g.ports)
            {
                if (port.endpointKey.has_value())
                {
                    if (auto parsed = PhysicalTopology::ParseEndpointKey(*port.endpointKey);
                        parsed && parsed->first == localHostId && !Detail::VectorContains(localKeys, parsed->second))
                    {
                        // 端口声明的本机端点即使不在 endpointKeys 中也要计入
                        localKeys.push_back(parsed->second);
                    }
                }
            }
            if (localKeys.empty()) continue;

            if (*ownerHost == localHostId)
            {
                auto const* activePort = Detail::ActivePort(g);
                for (auto const& key : localKeys)
                {
                    bool isTarget = true;
                    bool isDesiredOwner = true;
                    if (activePort != nullptr && activePort->endpointKey.has_value())
                    {
                        auto parsed = PhysicalTopology::ParseEndpointKey(*activePort->endpointKey);
                        isTarget = parsed && parsed->first == localHostId
                            && NormalizeKey(parsed->second) == NormalizeKey(key);
                        isDesiredOwner = isTarget;
                    }
                    else if (activePort != nullptr)
                    {
                        isTarget = (localKeys.size() == 1u);
                        isDesiredOwner = true;
                    }
                    if (isDesiredOwner)
                    {
                        plan.desiredLocalOwnerKeys.insert(NormalizeKey(key));
                    }
                    if (!isTarget) continue;
                    auto const* disp = Detail::FindDisplayByKey(localTopo, key);
                    if (disp != nullptr && !disp->isActive && seenReconnect.insert(NormalizeKey(key)).second)
                    {
                        plan.desiredReconnectKeys.push_back(disp->displayKey);
                    }
                }
                continue;
            }

            // 活动端口指向对端：本机这些端点全部加入排除集
            for (auto const& key : localKeys) plan.excludedOffHostKeys.insert(NormalizeKey(key));

            if (topology.manualAttributionOnly) continue;
            if (Detail::GroupIsExplicitlySplit(topology, g)) continue;
            if (pendingHardwareSwitchGroupIds.find(g.groupId) != pendingHardwareSwitchGroupIds.end()) continue;

            bool peerConfirms = false;
            if (peerTopo.has_value())
            {
                for (auto const& ep : g.endpointKeys)
                {
                    auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                    if (!parsed || parsed->first == localHostId) continue;
                    auto const* pd = Detail::FindDisplayByKey(*peerTopo, parsed->second);
                    if (pd != nullptr && pd->isActive)
                    {
                        peerConfirms = true;
                        break;
                    }
                }
            }
            bool const hardwareCommitted = confirmedSwitchedGroupIds.find(g.groupId) != confirmedSwitchedGroupIds.end();
            if (!peerConfirms && !hardwareCommitted) continue;

            for (auto const& key : localKeys)
            {
                auto const* disp = Detail::FindDisplayByKey(localTopo, key);
                if (disp != nullptr && disp->isActive && seenDisconnect.insert(NormalizeKey(key)).second)
                {
                    plan.nonDesiredOffHostKeys.push_back(disp->displayKey);
                }
            }
        }

        // 期望旋转：本机所有已枚举屏 + 合并组本机端点
        auto considerRotation = [&](std::string const& key) {
            if (plan.expectedRotationByKey.find(key) != plan.expectedRotationByKey.end()) return;
            if (auto rot = LookupExpectedRotation(canonicalOrigins, localHostId, key))
            {
                plan.expectedRotationByKey[key] = *rot;
            }
        };
        for (auto const& d : localTopo.displays)
        {
            if (!d.displayKey.empty()) considerRotation(d.displayKey);
        }
        for (auto const& g : topology.mergedGroups)
        {
            for (auto const& key : Detail::LocalEndpointDisplayKeys(g, localHostId))
            {
                // 与 localTopo 中已有 key 大小写不同的端点，沿用 localTopo 的原样 key
                if (auto const* disp = Detail::FindDisplayByKey(localTopo, key)) considerRotation(disp->displayKey);
                else considerRotation(key);
            }
        }

        for (auto const& d : localTopo.displays)
        {
            if (!d.isActive || d.displayKey.empty()) continue;
            auto it = plan.expectedRotationByKey.find(d.displayKey);
            if (it == plan.expectedRotationByKey.end()) continue;
            int const observed = PeerProtocol::NormalizeRotationDegrees(d.rotationDegrees);
            if (observed != it->second)
            {
                plan.rotationMismatches.push_back(RotationMismatch{ d.displayKey, observed, it->second });
            }
        }
        return plan;
    }

    // 本机“应当处于活跃”的 displayKey（规范化）：当前活跃且未被异机认领的屏 + 待上线的屏 + 活动端口指向本机的合并组端点（含唤醒中未枚举屏）。
    inline std::unordered_set<std::string> ComputeDesiredLocalActiveKeys(
        LevelTriggeredReconcilePlan const& plan,
        PeerProtocol::PeerHostTopology const& localTopo)
    {
        std::unordered_set<std::string> out;
        for (auto const& d : localTopo.displays)
        {
            if (d.displayKey.empty() || !d.isActive) continue;
            std::string const k = NormalizeKey(d.displayKey);
            if (plan.excludedOffHostKeys.find(k) != plan.excludedOffHostKeys.end()) continue;
            out.insert(k);
        }
        for (auto const& k : plan.desiredReconnectKeys) out.insert(NormalizeKey(k));
        for (auto const& k : plan.desiredLocalOwnerKeys) out.insert(NormalizeKey(k));
        return out;
    }

    // —— HPD 对账防死循环退避器 ——
    // 每个 key 连续失败或快速 HPD 断开→复活循环后指数退避：backoffMs = min(1500 * 2^(strikes-1), 15000)；
    // 同一拓扑版本内连续失败或快速复活达到上限（缺省 4 次）后停止重试，直至拓扑版本变化或干净断开 >= 30s。
    class HpdReconnectBackoffTracker
    {
    public:
        static constexpr int64_t kBaseBackoffMs = 1500;
        static constexpr int64_t kMaxBackoffMs = 15000;
        static constexpr int64_t kRapidResurrectionWindowMs = 8000;
        static constexpr int64_t kCleanDisconnectResetMs = 30000;

        explicit HpdReconnectBackoffTracker(int maxConsecutiveFailures = 4) noexcept
            : m_maxFailures(maxConsecutiveFailures < 1 ? 1 : maxConsecutiveFailures)
        {
        }

        static int64_t BackoffMsForFailures(int failures) noexcept
        {
            if (failures <= 0) return 0;
            int64_t ms = kBaseBackoffMs;
            for (int i = 1; i < failures && ms < kMaxBackoffMs; ++i) ms *= 2;
            return ms < kMaxBackoffMs ? ms : kMaxBackoffMs;
        }

        // 观测当前拓扑版本；仅当版本实际变化时清空全部失败与复活记录。返回是否发生了重置。
        bool ObserveTopologyRevision(uint64_t revision)
        {
            if (m_hasRevision && m_revision == revision) return false;
            bool const hadState = !m_entries.empty();
            m_hasRevision = true;
            m_revision = revision;
            m_entries.clear();
            return hadState;
        }

        bool CanAttempt(std::string const& key, uint64_t revision, int64_t nowMs)
        {
            ObserveTopologyRevision(revision);
            return ShouldAttempt(key, nowMs);
        }

        bool ShouldAttempt(std::string const& key, int64_t nowMs) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            if (it == m_entries.end()) return true;
            auto& e = it->second;
            if (e.failures >= m_maxFailures || e.resurrectionStrikes >= m_maxFailures) return false;
            if (e.hasLastSuccessDisconnect && !e.resurrectionStrikeAccounted && nowMs >= e.lastSuccessDisconnectMs)
            {
                int64_t const elapsed = nowMs - e.lastSuccessDisconnectMs;
                if (elapsed >= kCleanDisconnectResetMs)
                {
                    e.resurrectionStrikes = 0;
                    e.failures = 0;
                    e.nextAllowedMs = 0;
                    e.hasLastSuccessDisconnect = false;
                    return true;
                }
                if (elapsed < kRapidResurrectionWindowMs)
                {
                    e.resurrectionStrikeAccounted = true;
                    if (e.resurrectionStrikes < m_maxFailures)
                    {
                        ++e.resurrectionStrikes;
                    }
                    e.nextAllowedMs = nowMs + BackoffMsForFailures(e.resurrectionStrikes);
                    if (e.resurrectionStrikes >= m_maxFailures) return false;
                }
            }
            if (e.failures >= m_maxFailures || e.resurrectionStrikes >= m_maxFailures) return false;
            return nowMs >= e.nextAllowedMs;
        }

        void RecordFailure(std::string const& key, int64_t nowMs)
        {
            auto& e = m_entries[NormalizeKey(key)];
            if (e.failures < m_maxFailures) ++e.failures;
            int const effectiveStrikes = std::max(e.failures, e.resurrectionStrikes);
            e.nextAllowedMs = nowMs + BackoffMsForFailures(effectiveStrikes);
        }

        // 显式清空单键退避状态（兼容无时间戳旧调用）。
        void RecordSuccess(std::string const& key)
        {
            m_entries.erase(NormalizeKey(key));
        }

        // 记录一次成功软断开：保留条目并记录时间戳，用于识别 8s 内的快速 HPD 幽灵复活循环。
        void RecordSuccess(std::string const& key, int64_t nowMs)
        {
            auto& e = m_entries[NormalizeKey(key)];
            if (e.hasLastSuccessDisconnect && nowMs >= e.lastSuccessDisconnectMs
                && (nowMs - e.lastSuccessDisconnectMs) >= kCleanDisconnectResetMs)
            {
                e.resurrectionStrikes = 0;
            }
            e.failures = 0;
            e.nextAllowedMs = 0;
            e.lastSuccessDisconnectMs = nowMs;
            e.hasLastSuccessDisconnect = true;
            e.resurrectionStrikeAccounted = false;
        }

        void RecordSuccess(std::string const& key, uint64_t revision, int64_t nowMs)
        {
            ObserveTopologyRevision(revision);
            RecordSuccess(key, nowMs);
        }

        int FailureCount(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            return it == m_entries.end() ? 0 : it->second.failures;
        }

        int ResurrectionCount(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            return it == m_entries.end() ? 0 : it->second.resurrectionStrikes;
        }

        int64_t NextAllowedMs(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            return it == m_entries.end() ? 0 : it->second.nextAllowedMs;
        }

        bool IsExhausted(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            if (it == m_entries.end()) return false;
            return it->second.failures >= m_maxFailures
                || it->second.resurrectionStrikes >= m_maxFailures;
        }

        // 过滤出此刻允许尝试的 key（保持输入顺序）。
        std::vector<std::string> FilterAttemptable(std::vector<std::string> const& keys, int64_t nowMs) const
        {
            std::vector<std::string> out;
            for (auto const& k : keys)
            {
                if (ShouldAttempt(k, nowMs)) out.push_back(k);
            }
            return out;
        }

    private:
        struct Entry
        {
            int failures{ 0 };
            int resurrectionStrikes{ 0 };
            int64_t nextAllowedMs{ 0 };
            int64_t lastSuccessDisconnectMs{ 0 };
            bool hasLastSuccessDisconnect{ false };
            bool resurrectionStrikeAccounted{ false };
        };
        int m_maxFailures;
        bool m_hasRevision{ false };
        uint64_t m_revision{ 0 };
        mutable std::unordered_map<std::string, Entry> m_entries;
    };

    // 反无头保护：重连成功后（本机活跃屏已刷新为 refreshedActiveLocalCount 个），
    // 仅当活跃屏 >= 2 才允许断开占位屏，且无论如何至少保留 1 个活跃屏。
    inline std::vector<std::string> ComputePostReconnectDisconnectKeys(
        LevelTriggeredReconcilePlan const& plan,
        int refreshedActiveLocalCount)
    {
        std::vector<std::string> out;
        if (refreshedActiveLocalCount < 2) return out;
        size_t const budget = static_cast<size_t>(refreshedActiveLocalCount - 1);
        std::unordered_set<std::string> desired;
        for (auto const& k : plan.desiredReconnectKeys) desired.insert(NormalizeKey(k));
        for (auto const& k : plan.nonDesiredOffHostKeys)
        {
            if (out.size() >= budget) break;
            if (desired.find(NormalizeKey(k)) != desired.end()) continue;
            out.push_back(k);
        }
        return out;
    }

    // =========================================================================
    // 4. OS 投影就绪判定
    // =========================================================================

    enum class OsProjectionReadinessAction
    {
        DeferPendingMissing, // 期望上线的本机屏尚未全部出现且未超时：推迟投影
        ReadyToProject       // 全部到位或已超时：可以投影
    };

    struct OsProjectionReadiness
    {
        OsProjectionReadinessAction action{ OsProjectionReadinessAction::ReadyToProject };
        std::vector<std::string> missingKeys; // 规范化、已排序
        bool isSandwiched{ false };
        bool timedOut{ false };
    };

    inline constexpr int64_t kOsProjectionMaxWaitMs = 1800;

    inline OsProjectionReadiness EvaluateOsProjectionReadiness(
        std::unordered_set<std::string> const& desiredLocalActiveKeys,
        std::unordered_set<std::string> const& observedLocalActiveKeys,
        int64_t elapsedMs,
        int64_t maxWaitMs = kOsProjectionMaxWaitMs,
        bool isSandwiched = false)
    {
        OsProjectionReadiness r;
        r.isSandwiched = isSandwiched;
        auto const observed = Detail::NormalizeSet(observedLocalActiveKeys);
        for (auto const& k : desiredLocalActiveKeys)
        {
            std::string const n = NormalizeKey(k);
            if (observed.find(n) == observed.end()) r.missingKeys.push_back(n);
        }
        std::sort(r.missingKeys.begin(), r.missingKeys.end());
        r.missingKeys.erase(std::unique(r.missingKeys.begin(), r.missingKeys.end()), r.missingKeys.end());
        if (!r.missingKeys.empty() && elapsedMs < maxWaitMs)
        {
            r.action = OsProjectionReadinessAction::DeferPendingMissing;
            return r;
        }
        r.timedOut = !r.missingKeys.empty();
        r.action = OsProjectionReadinessAction::ReadyToProject;
        return r;
    }

    // =========================================================================
    // 5. 多步仿真辅助（供回归测试复现 0 屏占位 → 单屏切回 → HPD 幽灵复活闭环）
    // =========================================================================

    struct SimulatedReconcileTrace
    {
        LevelTriggeredReconcilePlan initialPlan;
        std::vector<std::string> reconnected;          // 本轮软重连的 key
        std::vector<RotationMismatch> correctedRotations; // 重连后纠正的旋转
        std::vector<std::string> postDisconnected;     // 重连后软断开的占位/幽灵屏
        int refreshedActiveLocalCount{ 0 };
    };

    // transientRotationOnReconnect：重连后 OS 瞬时上报的错误旋转（-1 = 不模拟，直接用期望旋转）。
    // 仿真只修改 localTopo（isActive / rotationDegrees），不触碰 canonicalOrigins。
    inline SimulatedReconcileTrace SimulateReconcilePass(
        PeerProtocol::PhysicalTopologyConfig const& topology,
        std::string const& localHostId,
        PeerProtocol::PeerHostTopology& localTopo,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopo,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        int transientRotationOnReconnect = -1,
        std::unordered_set<std::string> const& pendingHardwareSwitchGroupIds = {},
        std::unordered_set<std::string> const& confirmedSwitchedGroupIds = {})
    {
        SimulatedReconcileTrace trace;
        trace.initialPlan = ComputeLevelTriggeredDesiredDisplays(
            topology, localHostId, localTopo, peerTopo, canonicalOrigins,
            pendingHardwareSwitchGroupIds, confirmedSwitchedGroupIds);

        // 1) 软重连：把期望上线的屏置为活跃（可模拟 Windows 瞬时错误旋转）。
        for (auto const& key : trace.initialPlan.desiredReconnectKeys)
        {
            for (auto& d : localTopo.displays)
            {
                if (NormalizeKey(d.displayKey) != NormalizeKey(key)) continue;
                d.isActive = true;
                auto exp = trace.initialPlan.expectedRotationByKey.find(d.displayKey);
                d.rotationDegrees = transientRotationOnReconnect >= 0
                    ? transientRotationOnReconnect
                    : (exp != trace.initialPlan.expectedRotationByKey.end() ? exp->second : d.rotationDegrees);
                trace.reconnected.push_back(d.displayKey);
            }
        }
        localTopo.activeDisplayCount = 0;
        for (auto const& d : localTopo.displays) if (d.isActive) ++localTopo.activeDisplayCount;
        trace.refreshedActiveLocalCount = localTopo.activeDisplayCount;

        // 2) 电平触发复核：旋转纠正 + 反无头断开。
        auto refreshed = ComputeLevelTriggeredDesiredDisplays(
            topology, localHostId, localTopo, peerTopo, canonicalOrigins,
            pendingHardwareSwitchGroupIds, confirmedSwitchedGroupIds);
        for (auto const& m : refreshed.rotationMismatches)
        {
            for (auto& d : localTopo.displays)
            {
                if (d.displayKey == m.displayKey) d.rotationDegrees = m.expectedRotation;
            }
            trace.correctedRotations.push_back(m);
        }
        trace.postDisconnected = ComputePostReconnectDisconnectKeys(refreshed, trace.refreshedActiveLocalCount);
        for (auto const& key : trace.postDisconnected)
        {
            for (auto& d : localTopo.displays)
            {
                if (NormalizeKey(d.displayKey) == NormalizeKey(key)) d.isActive = false;
            }
        }
        localTopo.activeDisplayCount = 0;
        for (auto const& d : localTopo.displays) if (d.isActive) ++localTopo.activeDisplayCount;
        return trace;
    }
} // namespace DisplayConvergence
