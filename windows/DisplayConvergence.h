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
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "PeerProtocol.h"
#include "PhysicalTopology.h"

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
        };

        inline Rect RectOf(PeerProtocol::UnifiedDisplayPlacement const& d) noexcept
        {
            return Rect{ d.xMm, d.yMm, d.widthMm, d.heightMm };
        }
    } // namespace Detail

    // 逐个本机活跃屏判定夹心；返回 key（规范化 displayKey）→ 轴。
    inline std::unordered_map<std::string, CrossHostSandwichAxes> DetectCrossHostSandwichPerDisplay(
        std::unordered_set<std::string> const& activeLocalKeys,
        std::string const& localHostId,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        PeerProtocol::UnifiedWorkspaceLayout const& currentLayout,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology)
    {
        std::unordered_map<std::string, CrossHostSandwichAxes> out;
        auto const activeNorm = Detail::NormalizeSet(activeLocalKeys);

        for (auto const& local : currentLayout.displays)
        {
            if (local.hostId != localHostId) continue;
            std::string const normKey = NormalizeKey(local.displayKey);
            if (activeNorm.find(normKey) == activeNorm.end()) continue;

            Detail::Rect lr = Detail::RectOf(local);
            if (!(lr.w > 0.0 && lr.h > 0.0))
            {
                auto it = canonicalOrigins.find(PeerProtocol::MakeRememberedDisplayOriginKey(local.hostId, local.displayKey));
                if (it == canonicalOrigins.end()) continue;
                lr = Detail::Rect{ it->second.xMm, it->second.yMm, it->second.widthMm, it->second.heightMm };
                if (!(lr.w > 0.0 && lr.h > 0.0)) continue;
            }

            PeerProtocol::PhysicalMergedGroup const* ownGroup = nullptr;
            if (physicalTopology != nullptr)
            {
                ownGroup = PhysicalTopology::FindMergedGroupContaining(
                    *physicalTopology, PhysicalTopology::MakeEndpointKey(local.hostId, local.displayKey));
            }

            bool left = false, right = false, above = false, below = false;
            for (auto const& other : currentLayout.displays)
            {
                if (other.hostId == localHostId) continue;
                if (ownGroup != nullptr)
                {
                    auto ep = PhysicalTopology::MakeEndpointKey(other.hostId, other.displayKey);
                    if (std::find(ownGroup->endpointKeys.begin(), ownGroup->endpointKeys.end(), ep)
                        != ownGroup->endpointKeys.end())
                    {
                        continue; // 同一物理显示器的另一主机端点，不是邻居
                    }
                }
                Detail::Rect const rr = Detail::RectOf(other);
                if (!(rr.w > 0.0 && rr.h > 0.0)) continue;
                double const vOverlap = std::min(lr.Bottom(), rr.Bottom()) - std::max(lr.y, rr.y);
                double const hOverlap = std::min(lr.Right(), rr.Right()) - std::max(lr.x, rr.x);
                if (vOverlap > kSandwichMinBandOverlapMm)
                {
                    if (std::fabs(lr.x - rr.Right()) <= kSandwichTouchGapMm) left = true;
                    if (std::fabs(rr.x - lr.Right()) <= kSandwichTouchGapMm) right = true;
                }
                if (hOverlap > kSandwichMinBandOverlapMm)
                {
                    if (std::fabs(lr.y - rr.Bottom()) <= kSandwichTouchGapMm) above = true;
                    if (std::fabs(rr.y - lr.Bottom()) <= kSandwichTouchGapMm) below = true;
                }
            }
            out[normKey] = CrossHostSandwichAxes{ left && right, above && below };
        }
        return out;
    }

    // 聚合：任一本机活跃屏在某轴上被异主机屏夹住，则该轴视为夹心。
    inline CrossHostSandwichAxes DetectCrossHostSandwich(
        std::unordered_set<std::string> const& activeLocalKeys,
        std::string const& localHostId,
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const& canonicalOrigins,
        PeerProtocol::UnifiedWorkspaceLayout const& currentLayout,
        PeerProtocol::PhysicalTopologyConfig const* physicalTopology = nullptr)
    {
        CrossHostSandwichAxes agg;
        for (auto const& [k, axes] : DetectCrossHostSandwichPerDisplay(
                 activeLocalKeys, localHostId, canonicalOrigins, currentLayout, physicalTopology))
        {
            (void)k;
            agg.xSandwiched = agg.xSandwiched || axes.xSandwiched;
            agg.ySandwiched = agg.ySandwiched || axes.ySandwiched;
        }
        return agg;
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
        int64_t stampMs)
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

        PeerProtocol::RecordAuthoritativeDisplayConstants(canonicalOrigins, staged, physicalTopology, stampMs);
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
        std::unordered_set<std::string> const& pendingHardwareSwitchGroupIds = {})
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
                    if (activePort != nullptr)
                    {
                        if (activePort->endpointKey.has_value())
                        {
                            auto parsed = PhysicalTopology::ParseEndpointKey(*activePort->endpointKey);
                            isTarget = parsed && parsed->first == localHostId
                                && NormalizeKey(parsed->second) == NormalizeKey(key);
                        }
                        else
                        {
                            isTarget = (localKeys.size() == 1u);
                        }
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
            auto const* activePort = Detail::ActivePort(g);
            bool const hardwareCommitted = !topology.manualAttributionOnly
                && activePort != nullptr && activePort->confirmed;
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

    // 本机“应当处于活跃”的 displayKey（规范化）：当前活跃且未被异机认领的屏 + 待上线的屏。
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
        return out;
    }

    // —— HPD 对账防死循环退避器 ——
    // 每个 key 连续失败后指数退避：backoffMs = min(1500 * 2^(fail-1), 15000)；成功或拓扑版本变化即清零；
    // 同一拓扑版本内连续失败达到上限（缺省 4 次）后停止重试，直至版本变化 / 成功。
    class HpdReconnectBackoffTracker
    {
    public:
        static constexpr int64_t kBaseBackoffMs = 1500;
        static constexpr int64_t kMaxBackoffMs = 15000;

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

        // 观测当前拓扑版本；版本变化则清空全部失败记录。返回是否发生了重置。
        bool ObserveTopologyRevision(uint64_t revision)
        {
            if (m_hasRevision && m_revision == revision) return false;
            bool const hadState = !m_entries.empty();
            m_hasRevision = true;
            m_revision = revision;
            m_entries.clear();
            return hadState;
        }

        bool ShouldAttempt(std::string const& key, int64_t nowMs) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            if (it == m_entries.end()) return true;
            if (it->second.failures >= m_maxFailures) return false;
            return nowMs >= it->second.nextAllowedMs;
        }

        void RecordFailure(std::string const& key, int64_t nowMs)
        {
            auto& e = m_entries[NormalizeKey(key)];
            if (e.failures < m_maxFailures) ++e.failures;
            e.nextAllowedMs = nowMs + BackoffMsForFailures(e.failures);
        }

        void RecordSuccess(std::string const& key)
        {
            m_entries.erase(NormalizeKey(key));
        }

        int FailureCount(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            return it == m_entries.end() ? 0 : it->second.failures;
        }

        int64_t NextAllowedMs(std::string const& key) const
        {
            auto it = m_entries.find(NormalizeKey(key));
            return it == m_entries.end() ? 0 : it->second.nextAllowedMs;
        }

        bool IsExhausted(std::string const& key) const
        {
            return FailureCount(key) >= m_maxFailures;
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
            int64_t nextAllowedMs{ 0 };
        };
        int m_maxFailures;
        bool m_hasRevision{ false };
        uint64_t m_revision{ 0 };
        std::unordered_map<std::string, Entry> m_entries;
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
        std::unordered_set<std::string> const& pendingHardwareSwitchGroupIds = {})
    {
        SimulatedReconcileTrace trace;
        trace.initialPlan = ComputeLevelTriggeredDesiredDisplays(
            topology, localHostId, localTopo, peerTopo, canonicalOrigins, pendingHardwareSwitchGroupIds);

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
            topology, localHostId, localTopo, peerTopo, canonicalOrigins, pendingHardwareSwitchGroupIds);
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
