#pragma once

// 跨平台异机分屏自动软断开拓扑与 0ms 即时重连策略状态机。
// 零 <windows.h> 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC) 上直接编译和单元测试。

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BleProtocol.h"
#include "PortHostSync.h"
#include "SystemDisplay.h"

namespace OffHostDisconnect
{
    // 断开防抖（900ms）：防止用户在显示器 OSD 轮切端口时频繁闪烁重排 Windows DWM 桌面
    inline constexpr uint64_t kDisconnectDebounceMs = 900;
    // 离线安全逃生阀（15s）：已自动软断开的显示器若连续离线满 15s，自动恢复重连避免蓝牙/网络掉线困死屏幕
    inline constexpr uint64_t kOfflineEscapeHatchMs = 15000;
    // 物理线缆真拔线宽限期（4s）：容忍显示器切源瞬间 HPD 脉冲导致的短暂 targetAvailable=FALSE
    inline constexpr uint64_t kUnplugGracePeriodMs = 4000;
    // DP 口从异机切回本机后的物理拔线宽限期（12s）：容忍慢速 DP Link Training 与 HPD 重新握手
    inline constexpr uint64_t kDpReturnUnplugGraceMs = 12000;
    // HPD 切源握手重连阶梯重试偏移（相对首次 0ms 重连触发时刻：+600ms / +1400ms / +2600ms）
    inline constexpr std::array<uint64_t, 3> kReconnectRetryDelaysMs = { 600, 1400, 2600 };
    // 三轮快速 HPD 重试后若显示器仍在慢速 DP Link Training，按低频兜底重试
    inline constexpr uint64_t kPostRetrySlowIntervalMs = 2500;
    // 慢速兜底重试上限（12 次 ≈ 30s），达限后自动停止定时唤醒避免无限空转与日志刷屏
    inline constexpr uint32_t kMaxSlowReconnectAttempts = 12;

    namespace Detail
    {
        inline std::wstring NormalizeDisplayKey(std::wstring_view raw)
        {
            auto trimmed = SystemDisplay::Detail::TrimWide(raw);
            std::wstring out;
            out.reserve(trimmed.size());
            for (wchar_t ch : trimmed)
            {
                out.push_back(SystemDisplay::Detail::ToAsciiUpper(ch));
            }
            return out;
        }

        inline bool DisplayKeysEqual(std::wstring_view a, std::wstring_view b)
        {
            return NormalizeDisplayKey(a) == NormalizeDisplayKey(b);
        }
    } // namespace Detail

    enum class HostOwnership
    {
        Unknown = 0,
        OnLocalHost = 1,
        OnOtherHost = 2,
    };

    enum class ActionKind
    {
        Reconnect = 0,
        Disconnect = 1,
        DropPhysicalUnplug = 2,
    };

    enum class TargetAvailability
    {
        Available = 0,
        Unavailable = 1,
        QueryFailed = 2,
    };

    enum class ReconnectReason
    {
        None = 0,
        ReturnedToLocalHost = 1,
        FeatureDisabled = 2,
        OfflineSafetyTimeout = 3,
        DetachedTargetTakeover = 4,
        DetachedTargetUserSwitch = 5,
    };

    inline char const* ReconnectReasonName(ReconnectReason reason) noexcept
    {
        switch (reason)
        {
        case ReconnectReason::ReturnedToLocalHost:
            return "returned_to_local_host";
        case ReconnectReason::FeatureDisabled:
            return "feature_disabled";
        case ReconnectReason::OfflineSafetyTimeout:
            return "offline_safety_timeout";
        case ReconnectReason::DetachedTargetTakeover:
            return "detached_target_takeover";
        case ReconnectReason::DetachedTargetUserSwitch:
            return "detached_target_user_switch";
        case ReconnectReason::None:
        default:
            return "none";
        }
    }

    struct MonitorEvaluationInput
    {
        std::string monitorId;
        bool isOnline{ false };
        bool hasPhysicalDisplay{ false };
        std::wstring physicalDisplayKey;
        bool isAutoSoftDisconnected{ false };
        std::wstring pinnedDisplayKey;
        std::optional<int> lockedLocalPort;
        std::optional<int> pinnedLocalPort;
        std::optional<int> currentSource;
        std::optional<int> pendingLocalSwitchTarget;
        // 仅当 isAutoSoftDisconnected == true 时有意义（来自 CcdSoftDisconnectManager::IsTargetPhysicallyAvailable）
        bool targetPhysicallyAvailable{ true };
        // 对端通过实时 PeerLink 拓扑确认正在使用该物理显示器（isActive == true 且 smartMonitorId 匹配）
        bool peerConfirmedActiveOnPeer{ false };
        // 三态物理可用性（未设时兼容旧单测，按 targetPhysicallyAvailable 映射为 Available / Unavailable）
        std::optional<TargetAvailability> targetAvailability;
        // 孤儿非活动物理在线屏（来自 QueryInactiveAvailableDisplays + linkedDisplayKey 精确匹配）
        bool hasInactiveAvailableDisplay{ false };
        std::wstring inactiveAvailableDisplayKey;
        bool inactiveDisplayActiveInDatabase{ false };
        // 本机已知/推测的传输协议族（Dp / Hdmi / Unknown），用于 DP 口异机 HPD 保护与双 HDMI 显式点击门禁
        SystemDisplay::DisplayTransportFamily localTransportFamily{ SystemDisplay::DisplayTransportFamily::Unknown };
        // 系统休眠挂起中或处于唤醒保护窗口（如 8s kWakeTopologyFreezeMs）时，冻结拔线计时避免误杀
        bool systemSuspended{ false };
        bool inWakeGraceWindow{ false };
        // 孤儿非活动物理屏本地端口可信判定（由 AppState 经 ResolveTrustedInactiveLocalPort 显式填充；
        // nullopt 兼容既有单测：有 EffectiveLocalPort 视为 true，无 EffectiveLocalPort 时仅单一物理口 Dp 可放行）
        std::optional<bool> inactiveLocalPortTrusted;
        // 待切目标端口已被其他主机占用（PeerLink 声明 / BLE 租约 / 原始 portHosts），禁止触发本机孤儿屏唤醒
        bool pendingSwitchOwnedByOtherHost{ false };
    };

    inline TargetAvailability ResolveTargetAvailability(MonitorEvaluationInput const& in) noexcept
    {
        if (in.targetAvailability.has_value())
        {
            return *in.targetAvailability;
        }
        return in.targetPhysicallyAvailable ? TargetAvailability::Available : TargetAvailability::Unavailable;
    }

    inline bool MatchesTransportOrUnknown(int source, SystemDisplay::DisplayTransportFamily family) noexcept
    {
        return PortHostSync::MatchesTransportFamily(source, family);
    }

    struct PlannedAction
    {
        ActionKind kind{ ActionKind::Reconnect };
        std::string monitorId;
        std::wstring displayKey;
        std::optional<int> localPort;
        ReconnectReason reconnectReason{ ReconnectReason::None };

        bool operator==(PlannedAction const& other) const = default;
    };

    // 解析本机已知的物理输入端口（lockedLocalPort 优先，已软断开期间回退 pinnedLocalPort；未知或非法端口返回 nullopt）
    inline std::optional<int> EffectiveLocalPort(MonitorEvaluationInput const& in) noexcept
    {
        if (in.lockedLocalPort.has_value() && BleProtocol::IsValidSourceId(*in.lockedLocalPort))
        {
            return in.lockedLocalPort;
        }
        if (in.pinnedLocalPort.has_value() && BleProtocol::IsValidSourceId(*in.pinnedLocalPort))
        {
            return in.pinnedLocalPort;
        }
        return std::nullopt;
    }

    // 解析当前有效输入源（本机发起切源在途期间优先采用 pendingLocalSwitchTarget，实现 0ms 乐观预重连）
    inline std::optional<int> EffectiveSource(MonitorEvaluationInput const& in) noexcept
    {
        return in.pendingLocalSwitchTarget.has_value() ? in.pendingLocalSwitchTarget : in.currentSource;
    }

    // 严格归属分类：仅在同时明确知晓本机端口与合法当前源时才判定 OnLocalHost / OnOtherHost，其余一律 Unknown（Fail-Open）
    inline HostOwnership ClassifyOwnership(MonitorEvaluationInput const& in) noexcept
    {
        auto localPort = EffectiveLocalPort(in);
        auto source = EffectiveSource(in);
        if (!localPort.has_value() || !source.has_value() || !BleProtocol::IsValidSourceId(*source))
        {
            return HostOwnership::Unknown;
        }
        return (*source == *localPort) ? HostOwnership::OnLocalHost : HostOwnership::OnOtherHost;
    }

    // 判定智能显示器当前是否真实可见于本机（拆分 OS 防无头保活与 Peer 真实可见活跃）：
    // - 在线且明确判定当前输入源归属异机 (OnOtherHost) -> false；
    // - 离线但对端通过实时 PeerLink 确认正在使用该物理屏 (peerConfirmedActiveOnPeer == true) -> false；
    // - 其余情况（离线且无对端佐证、端口未知 Unknown、切回本机中 pendingLocalSwitchTarget == localPort、OnLocalHost）一律 fail-open 返回 true。
    inline bool IsDisplayVisiblyOnLocalHost(MonitorEvaluationInput const& in) noexcept
    {
        if (in.isOnline)
        {
            return ClassifyOwnership(in) != HostOwnership::OnOtherHost;
        }
        if (in.peerConfirmedActiveOnPeer)
        {
            return false;
        }
        return true;
    }

    class Coordinator
    {
    public:
        // 单轮状态对账与动作规划：
        // 1. 严格保证所有 Reconnect / DropPhysicalUnplug 排在 Disconnect 之前（双屏对调时先恢复切回本机的屏幕，绝不出现 0 屏真空）；
        // 2. Headless / 最后一块可见屏守卫：仅当 activeDisplays 中存在至少 1 块不属于自身、且未处于 OnOtherHost 的活跃物理屏时才允许断开；
        // 3. 断开走 900ms 防抖并在到期时二次复核全部条件；重连 0ms 立即执行并附带 +600/+1400/+2600ms HPD 阶梯重试；
        // 4. 已软断开屏幕连续离线 >= 15s 自动触发安全重连逃生阀。
        std::vector<PlannedAction> Evaluate(
            uint64_t nowMs,
            bool featureEnabled,
            std::vector<SystemDisplay::DisplayInfo> const& activeDisplays,
            std::vector<MonitorEvaluationInput> const& monitors)
        {
            std::unordered_set<std::string> seenMonitorIds;
            seenMonitorIds.reserve(monitors.size());
            for (auto const& m : monitors)
            {
                if (!m.monitorId.empty())
                {
                    seenMonitorIds.insert(m.monitorId);
                }
            }
            for (auto it = m_trackers.begin(); it != m_trackers.end();)
            {
                if (!seenMonitorIds.contains(it->first))
                {
                    it = m_trackers.erase(it);
                }
                else
                {
                    ++it;
                }
            }

            // 收集当前真实不可见于本机（在线且明确切至异机 OnOtherHost，或离线但对端实时佐证在用）的活跃物理屏 key
            // （供最后一块可见屏守卫与对端佐证逃生阀抑制排除非本机可见屏）
            std::unordered_set<std::wstring> onOtherHostDisplayKeys;
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || m.isAutoSoftDisconnected) continue;
                if (!m.hasPhysicalDisplay || m.physicalDisplayKey.empty()) continue;
                if (!IsDisplayVisiblyOnLocalHost(m))
                {
                    auto normKey = Detail::NormalizeDisplayKey(m.physicalDisplayKey);
                    if (!normKey.empty())
                    {
                        onOtherHostDisplayKeys.insert(std::move(normKey));
                    }
                }
            }

            std::vector<PlannedAction> reconnectActions;
            std::vector<PlannedAction> disconnectActions;

            // ================================================================
            // 阶段 1：优先评估所有已自动软断开显示器的重连与真拔线释放（始终先于断开执行）
            // ================================================================
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || !m.isAutoSoftDisconnected)
                {
                    continue;
                }

                auto& tracker = m_trackers[m.monitorId];
                tracker.otherHostSinceMs.reset();
                tracker.waitingOnTopologyForDisconnect = false;

                if (m.systemSuspended)
                {
                    tracker.suspendedFrozen = true;
                    tracker.unplugSinceMs.reset();
                    tracker.unplugDropFired = false;
                    continue;
                }
                tracker.suspendedFrozen = false;

                std::wstring const targetKey = !m.pinnedDisplayKey.empty()
                    ? m.pinnedDisplayKey
                    : m.physicalDisplayKey;
                auto const localPort = EffectiveLocalPort(m);
                auto const ownership = ClassifyOwnership(m);
                auto const avail = ResolveTargetAvailability(m);
                bool const physAvailForRetry = (avail == TargetAvailability::Available);
                bool const slowRetryOnly = (avail == TargetAvailability::QueryFailed);

                // 1a. 功能开关被关闭：无条件立即重连恢复；若线缆真拔线且不在休眠/唤醒保护窗内，宽限期后收敛释放 pin
                if (!featureEnabled)
                {
                    tracker.offlineSinceMs.reset();
                    tracker.offlineEscapeSuppressedByPeer = false;
                    if (avail == TargetAvailability::QueryFailed || m.inWakeGraceWindow)
                    {
                        tracker.unplugSinceMs.reset();
                        tracker.unplugDropFired = false;
                        tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                    }
                    else if (avail == TargetAvailability::Unavailable)
                    {
                        bool const isDpTransport = (m.localTransportFamily == SystemDisplay::DisplayTransportFamily::Dp);
                        uint64_t const graceMs = isDpTransport ? kDpReturnUnplugGraceMs : kUnplugGracePeriodMs;
                        tracker.activeUnplugGraceMs = graceMs;
                        if (!tracker.unplugSinceMs.has_value())
                        {
                            tracker.unplugSinceMs = nowMs;
                        }
                        if (!tracker.unplugDropFired
                            && nowMs >= *tracker.unplugSinceMs
                            && (nowMs - *tracker.unplugSinceMs) >= graceMs)
                        {
                            tracker.unplugDropFired = true;
                            ResetReconnectState(tracker, !physAvailForRetry);
                            if (!targetKey.empty())
                            {
                                reconnectActions.push_back(PlannedAction{
                                    ActionKind::DropPhysicalUnplug,
                                    m.monitorId,
                                    targetKey,
                                    localPort,
                                    ReconnectReason::None
                                });
                            }
                            continue;
                        }
                    }
                    else
                    {
                        tracker.unplugSinceMs.reset();
                        tracker.unplugDropFired = false;
                        tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                    }

                    if (!tracker.unplugDropFired)
                    {
                        PrepareReconnectForInput(tracker, m, avail);
                        if (ShouldEmitReconnectAttempt(tracker, nowMs, physAvailForRetry, slowRetryOnly) && !targetKey.empty())
                        {
                            reconnectActions.push_back(PlannedAction{
                                ActionKind::Reconnect,
                                m.monitorId,
                                targetKey,
                                localPort,
                                ReconnectReason::FeatureDisabled
                            });
                        }
                    }
                    continue;
                }

                // 1b. 软断开期间检测物理线缆真拔线（三态可用性 + 唤醒保护 + DP 口异机 HPD 掉电豁免与 12s 切回宽限）
                if (avail == TargetAvailability::QueryFailed || m.inWakeGraceWindow)
                {
                    tracker.unplugSinceMs.reset();
                    tracker.unplugDropFired = false;
                    tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                }
                else if (avail == TargetAvailability::Unavailable)
                {
                    bool const isDpTransport = (m.localTransportFamily == SystemDisplay::DisplayTransportFamily::Dp);
                    bool const confirmedOnOtherHost =
                        m.peerConfirmedActiveOnPeer || (m.isOnline && ownership == HostOwnership::OnOtherHost);
                    if (isDpTransport && confirmedOnOtherHost)
                    {
                        // DP 口在异机使用时显示器关闭本机 HPD 属正常现象：清空拔线计时并维持软断开账本
                        tracker.unplugSinceMs.reset();
                        tracker.unplugDropFired = false;
                        tracker.activeUnplugGraceMs = kDpReturnUnplugGraceMs;
                    }
                    else
                    {
                        uint64_t const graceMs = isDpTransport ? kDpReturnUnplugGraceMs : kUnplugGracePeriodMs;
                        tracker.activeUnplugGraceMs = graceMs;
                        if (!tracker.unplugSinceMs.has_value())
                        {
                            tracker.unplugSinceMs = nowMs;
                        }
                        if (!tracker.unplugDropFired
                            && nowMs >= *tracker.unplugSinceMs
                            && (nowMs - *tracker.unplugSinceMs) >= graceMs)
                        {
                            tracker.unplugDropFired = true;
                            tracker.offlineEscapeSuppressedByPeer = false;
                            ResetReconnectState(tracker, !physAvailForRetry);
                            if (!targetKey.empty())
                            {
                                reconnectActions.push_back(PlannedAction{
                                    ActionKind::DropPhysicalUnplug,
                                    m.monitorId,
                                    targetKey,
                                    localPort,
                                    ReconnectReason::None
                                });
                            }
                            continue;
                        }
                    }
                }
                else
                {
                    tracker.unplugSinceMs.reset();
                    tracker.unplugDropFired = false;
                    tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                }

                // 判断本机当前是否仍有至少 1 块其他可见活跃物理屏（activeDisplays 中 key != targetKey 且不在 onOtherHostDisplayKeys）
                std::wstring const normTargetKey = Detail::NormalizeDisplayKey(targetKey);
                bool hasOtherVisibleActiveDisplay = false;
                for (auto const& disp : activeDisplays)
                {
                    std::wstring normOtherKey = Detail::NormalizeDisplayKey(disp.stableKey);
                    if (normOtherKey.empty() || normOtherKey == normTargetKey) continue;
                    if (onOtherHostDisplayKeys.contains(normOtherKey)) continue;
                    hasOtherVisibleActiveDisplay = true;
                    break;
                }

                // 1c. 离线计时（用于 15s 离线安全重连逃生阀；对端实时 PeerLink 确认在用且本机仍有其他可见活跃屏时暂缓触发）
                bool offlineTimedOut = false;
                tracker.offlineEscapeSuppressedByPeer = false;
                if (!m.isOnline)
                {
                    if (!tracker.offlineSinceMs.has_value())
                    {
                        tracker.offlineSinceMs = nowMs;
                    }
                    if (m.peerConfirmedActiveOnPeer && hasOtherVisibleActiveDisplay)
                    {
                        tracker.offlineEscapeSuppressedByPeer = true;
                    }
                    else if (nowMs >= *tracker.offlineSinceMs
                        && (nowMs - *tracker.offlineSinceMs) >= kOfflineEscapeHatchMs)
                    {
                        offlineTimedOut = true;
                    }
                }
                else
                {
                    tracker.offlineSinceMs.reset();
                }

                // 1d. 判定是否应恢复重连：本机发起切回 / 远端切回本机端口 / 离线满 15s 逃生阀
                ReconnectReason reason = ReconnectReason::None;
                bool const localReturnKnown =
                    (m.isOnline || m.pendingLocalSwitchTarget.has_value())
                    && (ownership == HostOwnership::OnLocalHost);
                if (localReturnKnown)
                {
                    reason = ReconnectReason::ReturnedToLocalHost;
                }
                else if (offlineTimedOut)
                {
                    reason = ReconnectReason::OfflineSafetyTimeout;
                }

                if (reason == ReconnectReason::None)
                {
                    ResetReconnectState(tracker, !physAvailForRetry);
                    continue;
                }

                PrepareReconnectForInput(tracker, m, avail);
                if (ShouldEmitReconnectAttempt(tracker, nowMs, physAvailForRetry, slowRetryOnly) && !targetKey.empty())
                {
                    reconnectActions.push_back(PlannedAction{
                        ActionKind::Reconnect,
                        m.monitorId,
                        targetKey,
                        localPort,
                        reason
                    });
                }
            }

            // ================================================================
            // 阶段 1e：孤儿非活动物理屏受控定向唤醒（严格排在阶段 2 Disconnect 之前）
            // ================================================================
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty()
                    || m.isAutoSoftDisconnected
                    || m.hasPhysicalDisplay
                    || !m.hasInactiveAvailableDisplay
                    || m.inactiveAvailableDisplayKey.empty())
                {
                    continue;
                }

                auto& tracker = m_trackers[m.monitorId];
                if (m.systemSuspended)
                {
                    tracker.suspendedFrozen = true;
                    tracker.unplugSinceMs.reset();
                    tracker.unplugDropFired = false;
                    continue;
                }
                tracker.suspendedFrozen = false;

                tracker.otherHostSinceMs.reset();
                tracker.waitingOnTopologyForDisconnect = false;
                tracker.unplugSinceMs.reset();
                tracker.unplugDropFired = false;
                tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                tracker.offlineSinceMs.reset();
                tracker.offlineEscapeSuppressedByPeer = false;

                auto const localPort = EffectiveLocalPort(m);
                auto const ownership = ClassifyOwnership(m);
                auto const avail = ResolveTargetAvailability(m);
                bool const physAvailForRetry = (avail == TargetAvailability::Available);
                bool const slowRetryOnly = (avail == TargetAvailability::QueryFailed);

                ReconnectReason reason = ReconnectReason::None;
                bool userExplicitSwitch = false;
                if (!m.pendingSwitchOwnedByOtherHost
                    && m.pendingLocalSwitchTarget.has_value()
                    && BleProtocol::IsValidSourceId(*m.pendingLocalSwitchTarget))
                {
                    if (localPort.has_value())
                    {
                        bool const portTrusted = m.inactiveLocalPortTrusted.value_or(true);
                        userExplicitSwitch = portTrusted && (*m.pendingLocalSwitchTarget == *localPort);
                    }
                    else if (m.localTransportFamily != SystemDisplay::DisplayTransportFamily::Unknown)
                    {
                        bool const allowByTrust = m.inactiveLocalPortTrusted.has_value()
                            ? *m.inactiveLocalPortTrusted
                            : (m.localTransportFamily == SystemDisplay::DisplayTransportFamily::Dp);
                        if (allowByTrust)
                        {
                            userExplicitSwitch = MatchesTransportOrUnknown(*m.pendingLocalSwitchTarget, m.localTransportFamily);
                        }
                    }
                }

                if (userExplicitSwitch)
                {
                    reason = ReconnectReason::DetachedTargetUserSwitch;
                }
                else if (localPort.has_value()
                    && m.inactiveLocalPortTrusted.value_or(true)
                    && m.isOnline
                    && (ownership == HostOwnership::OnLocalHost)
                    && m.inactiveDisplayActiveInDatabase
                    && !m.inWakeGraceWindow)
                {
                    reason = ReconnectReason::DetachedTargetTakeover;
                }

                if (reason == ReconnectReason::None)
                {
                    ResetReconnectState(tracker, !physAvailForRetry);
                    continue;
                }

                PrepareReconnectForInput(tracker, m, avail);
                if (ShouldEmitReconnectAttempt(tracker, nowMs, physAvailForRetry, slowRetryOnly))
                {
                    reconnectActions.push_back(PlannedAction{
                        ActionKind::Reconnect,
                        m.monitorId,
                        m.inactiveAvailableDisplayKey,
                        localPort,
                        reason
                    });
                }
            }

            // ================================================================
            // 阶段 2：评估活跃显示器的防抖软断开（排在全部重连动作之后）
            // ================================================================
            std::unordered_set<std::wstring> disconnectedThisBatchKeys;
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || m.isAutoSoftDisconnected)
                {
                    continue;
                }
                if (!m.hasPhysicalDisplay && m.hasInactiveAvailableDisplay && !m.inactiveAvailableDisplayKey.empty())
                {
                    // 已由 Stage 1e 管理，保留其重连阶梯重试状态
                    continue;
                }

                auto& tracker = m_trackers[m.monitorId];
                if (m.systemSuspended)
                {
                    tracker.suspendedFrozen = true;
                    tracker.unplugSinceMs.reset();
                    tracker.unplugDropFired = false;
                    continue;
                }
                tracker.suspendedFrozen = false;

                tracker.offlineSinceMs.reset();
                tracker.offlineEscapeSuppressedByPeer = false;
                tracker.unplugSinceMs.reset();
                tracker.unplugDropFired = false;
                tracker.activeUnplugGraceMs = kUnplugGracePeriodMs;
                ResetReconnectState(tracker, false);

                auto const localPort = EffectiveLocalPort(m);
                auto const ownership = ClassifyOwnership(m);
                bool const eligibleForOtherHost =
                    featureEnabled
                    && m.isOnline
                    && m.hasPhysicalDisplay
                    && !m.physicalDisplayKey.empty()
                    && localPort.has_value()
                    && (ownership == HostOwnership::OnOtherHost);

                if (!eligibleForOtherHost)
                {
                    tracker.otherHostSinceMs.reset();
                    tracker.waitingOnTopologyForDisconnect = false;
                    continue;
                }

                if (!tracker.otherHostSinceMs.has_value())
                {
                    tracker.otherHostSinceMs = nowMs;
                    tracker.waitingOnTopologyForDisconnect = false;
                }

                // 900ms 断开防抖尚未到期
                if (nowMs < *tracker.otherHostSinceMs
                    || (nowMs - *tracker.otherHostSinceMs) < kDisconnectDebounceMs)
                {
                    tracker.waitingOnTopologyForDisconnect = false;
                    continue;
                }

                // 防抖已到期：二次复核 Headless / 最后一块可见屏守卫
                std::wstring const normSelfKey = Detail::NormalizeDisplayKey(m.physicalDisplayKey);
                bool hasRemainingVisibleDisplay = false;
                for (auto const& disp : activeDisplays)
                {
                    std::wstring normOtherKey = Detail::NormalizeDisplayKey(disp.stableKey);
                    if (normOtherKey.empty() || normOtherKey == normSelfKey) continue;
                    if (disconnectedThisBatchKeys.contains(normOtherKey)) continue;
                    if (onOtherHostDisplayKeys.contains(normOtherKey)) continue;
                    hasRemainingVisibleDisplay = true;
                    break;
                }

                if (!hasRemainingVisibleDisplay)
                {
                    // 当前无其他非异机活跃屏幕（例如合盖双外接同时切往 Mac，或双屏互换中另一台屏幕尚在 HPD 重连握手）：
                    // 保持 otherHostSinceMs 已满足状态并暂停定时器轮询，一旦另一台屏幕重连进 activeDisplays 即可无缝断开。
                    tracker.waitingOnTopologyForDisconnect = true;
                    continue;
                }

                tracker.waitingOnTopologyForDisconnect = false;
                disconnectedThisBatchKeys.insert(normSelfKey);
                // 若底层 CCD SoftDisconnect 瞬时失败，重置锚点使下次在 900ms 后温和重试，避免 0ms 紧循环
                tracker.otherHostSinceMs = nowMs;

                disconnectActions.push_back(PlannedAction{
                    ActionKind::Disconnect,
                    m.monitorId,
                    m.physicalDisplayKey,
                    localPort,
                    ReconnectReason::None
                });
            }

            std::vector<PlannedAction> ordered;
            ordered.reserve(reconnectActions.size() + disconnectActions.size());
            for (auto& act : reconnectActions) ordered.push_back(std::move(act));
            for (auto& act : disconnectActions) ordered.push_back(std::move(act));
            return ordered;
        }

        // 计算距离下一次需要唤醒状态机（防抖到期 / HPD 阶梯重试 / 4s 拔线宽限 / 15s 离线逃生阀）的毫秒数；无需定时唤醒时返回 nullopt
        std::optional<uint64_t> NextWakeupDelayMs(uint64_t nowMs) const noexcept
        {
            std::optional<uint64_t> earliestDueMs;
            auto considerDue = [&](uint64_t dueMs) noexcept {
                if (!earliestDueMs.has_value() || dueMs < *earliestDueMs)
                {
                    earliestDueMs = dueMs;
                }
            };

            for (auto const& [id, tracker] : m_trackers)
            {
                (void)id;
                if (tracker.suspendedFrozen)
                {
                    continue;
                }
                if (tracker.otherHostSinceMs.has_value() && !tracker.waitingOnTopologyForDisconnect)
                {
                    considerDue(*tracker.otherHostSinceMs + kDisconnectDebounceMs);
                }

                if (tracker.reconnectStartedAtMs.has_value())
                {
                    if (!tracker.reconnectSlowOnly && tracker.nextRetryIndex < kReconnectRetryDelaysMs.size())
                    {
                        considerDue(*tracker.reconnectStartedAtMs + kReconnectRetryDelaysMs[tracker.nextRetryIndex]);
                    }
                    else if (tracker.slowRetryCount < kMaxSlowReconnectAttempts)
                    {
                        uint64_t base = tracker.lastReconnectAttemptAtMs.value_or(*tracker.reconnectStartedAtMs);
                        considerDue(base + kPostRetrySlowIntervalMs);
                    }
                }

                if (tracker.offlineSinceMs.has_value()
                    && !tracker.offlineEscapeSuppressedByPeer
                    && !tracker.reconnectStartedAtMs.has_value())
                {
                    considerDue(*tracker.offlineSinceMs + kOfflineEscapeHatchMs);
                }

                if (tracker.unplugSinceMs.has_value() && !tracker.unplugDropFired)
                {
                    considerDue(*tracker.unplugSinceMs + tracker.activeUnplugGraceMs);
                }
            }

            if (!earliestDueMs.has_value())
            {
                return std::nullopt;
            }
            return (*earliestDueMs > nowMs) ? (*earliestDueMs - nowMs) : 0;
        }

        void NotifyReconnectSucceeded(std::string const& monitorId) noexcept
        {
            auto it = m_trackers.find(monitorId);
            if (it == m_trackers.end()) return;
            it->second.offlineSinceMs.reset();
            it->second.offlineEscapeSuppressedByPeer = false;
            it->second.unplugSinceMs.reset();
            it->second.unplugDropFired = false;
            it->second.activeUnplugGraceMs = kUnplugGracePeriodMs;
            ResetReconnectState(it->second, false);
        }

        void NotifyDisconnectSucceeded(std::string const& monitorId) noexcept
        {
            auto it = m_trackers.find(monitorId);
            if (it == m_trackers.end()) return;
            it->second.otherHostSinceMs.reset();
            it->second.waitingOnTopologyForDisconnect = false;
        }

        void Reset() noexcept
        {
            m_trackers.clear();
        }

    private:
        struct PerMonitorTracker
        {
            std::optional<uint64_t> otherHostSinceMs;
            bool waitingOnTopologyForDisconnect{ false };

            std::optional<uint64_t> offlineSinceMs;
            bool offlineEscapeSuppressedByPeer{ false };
            std::optional<uint64_t> unplugSinceMs;
            bool unplugDropFired{ false };
            uint64_t activeUnplugGraceMs{ kUnplugGracePeriodMs };

            std::optional<uint64_t> reconnectStartedAtMs;
            std::optional<uint64_t> lastReconnectAttemptAtMs;
            size_t nextRetryIndex{ 0 };
            uint32_t slowRetryCount{ 0 };
            bool reconnectSlowOnly{ false };
            bool wasTargetUnavailable{ false };
            bool suspendedFrozen{ false };
            std::optional<int> lastReconnectCurrentSource;
            std::optional<int> lastReconnectPendingTarget;
            TargetAvailability lastReconnectAvailability{ TargetAvailability::Available };
        };

        static void ResetReconnectState(PerMonitorTracker& tracker, bool targetUnavailable) noexcept
        {
            tracker.reconnectStartedAtMs.reset();
            tracker.lastReconnectAttemptAtMs.reset();
            tracker.nextRetryIndex = 0;
            tracker.slowRetryCount = 0;
            tracker.reconnectSlowOnly = false;
            tracker.wasTargetUnavailable = targetUnavailable;
            tracker.lastReconnectCurrentSource.reset();
            tracker.lastReconnectPendingTarget.reset();
            tracker.lastReconnectAvailability = TargetAvailability::Available;
        }

        static void PrepareReconnectForInput(
            PerMonitorTracker& tracker,
            MonitorEvaluationInput const& m,
            TargetAvailability avail) noexcept
        {
            if (tracker.reconnectStartedAtMs.has_value())
            {
                bool const sourceChanged = (m.currentSource != tracker.lastReconnectCurrentSource);
                bool const pendingChanged = (m.pendingLocalSwitchTarget != tracker.lastReconnectPendingTarget);
                bool const availRecovered =
                    (tracker.lastReconnectAvailability != TargetAvailability::Available)
                    && (avail == TargetAvailability::Available);
                if (sourceChanged || pendingChanged || availRecovered)
                {
                    bool const wasExhausted = (tracker.slowRetryCount >= kMaxSlowReconnectAttempts)
                        && (tracker.reconnectSlowOnly || tracker.nextRetryIndex >= kReconnectRetryDelaysMs.size());
                    tracker.slowRetryCount = 0;
                    if (wasExhausted)
                    {
                        tracker.reconnectStartedAtMs.reset();
                        tracker.lastReconnectAttemptAtMs.reset();
                        tracker.nextRetryIndex = 0;
                    }
                }
            }
            tracker.lastReconnectCurrentSource = m.currentSource;
            tracker.lastReconnectPendingTarget = m.pendingLocalSwitchTarget;
            tracker.lastReconnectAvailability = avail;
        }

        static bool ShouldEmitReconnectAttempt(
            PerMonitorTracker& tracker,
            uint64_t nowMs,
            bool targetPhysicallyAvailable,
            bool slowRetryOnly = false) noexcept
        {
            bool const hpdRecoveredEdge = !slowRetryOnly && tracker.wasTargetUnavailable && targetPhysicallyAvailable;
            tracker.wasTargetUnavailable = !targetPhysicallyAvailable;
            tracker.reconnectSlowOnly = slowRetryOnly;

            if (!tracker.reconnectStartedAtMs.has_value())
            {
                // 首次重连：0ms 立即执行
                tracker.reconnectStartedAtMs = nowMs;
                tracker.lastReconnectAttemptAtMs = nowMs;
                tracker.nextRetryIndex = 0;
                tracker.slowRetryCount = 0;
                return true;
            }

            if (slowRetryOnly)
            {
                if (tracker.slowRetryCount >= kMaxSlowReconnectAttempts)
                {
                    return false;
                }
                uint64_t const base = tracker.lastReconnectAttemptAtMs.value_or(*tracker.reconnectStartedAtMs);
                if (nowMs >= base + kPostRetrySlowIntervalMs)
                {
                    ++tracker.slowRetryCount;
                    tracker.lastReconnectAttemptAtMs = nowMs;
                    return true;
                }
                return false;
            }

            if (hpdRecoveredEdge)
            {
                // HPD 从脉冲低电平重新拉高：立即尝试重连，同时保持阶梯索引单调前进
                while (tracker.nextRetryIndex < kReconnectRetryDelaysMs.size()
                    && nowMs >= (*tracker.reconnectStartedAtMs + kReconnectRetryDelaysMs[tracker.nextRetryIndex]))
                {
                    ++tracker.nextRetryIndex;
                }
                tracker.lastReconnectAttemptAtMs = nowMs;
                return true;
            }

            if (tracker.nextRetryIndex < kReconnectRetryDelaysMs.size())
            {
                uint64_t const dueMs = *tracker.reconnectStartedAtMs + kReconnectRetryDelaysMs[tracker.nextRetryIndex];
                if (nowMs >= dueMs)
                {
                    ++tracker.nextRetryIndex;
                    tracker.lastReconnectAttemptAtMs = nowMs;
                    return true;
                }
                return false;
            }

            if (tracker.slowRetryCount >= kMaxSlowReconnectAttempts)
            {
                return false;
            }
            uint64_t const base = tracker.lastReconnectAttemptAtMs.value_or(*tracker.reconnectStartedAtMs);
            if (nowMs >= base + kPostRetrySlowIntervalMs)
            {
                ++tracker.slowRetryCount;
                tracker.lastReconnectAttemptAtMs = nowMs;
                return true;
            }
            return false;
        }

        std::unordered_map<std::string, PerMonitorTracker> m_trackers;
    };
} // namespace OffHostDisconnect
