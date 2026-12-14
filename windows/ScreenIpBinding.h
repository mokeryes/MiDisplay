#pragma once

// 设置页屏幕 IP 胶囊拖拽绑定、扫描 IP 对账与蓝牙卡片二阶段解锁纯函数引擎。
// 1:1 对齐 macOS ScreenIpBindingEngine + SettingsView 原子交换/迁移规则，零 Win32 依赖。

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BleProtocol.h"
#include "SystemDisplay.h"

namespace ScreenIpBinding
{
    // 与 Config::MonitorProfile 字段 1:1 对齐的可绑定显示器配置模型
    struct BindableProfile
    {
        std::string id;
        std::wstring name{ L"Redmi G Pro 27U" };
        std::wstring linkedDisplayKey;
        bool adbEnabled{ false };
        std::string adbAddress;
        bool bleEnabled{ false };
        std::string bleDeviceId;
        std::string bleToken{ std::string(BleProtocol::kDefaultBleToken) };
        std::string bleAddress;
        // 当前是否正处于异机分屏临时软断开态（为 true 且未显式持久化 linkedDisplayKey 时阻止误劫持其他在线屏）
        bool isAutoSoftDisconnected{ false };

        std::optional<std::string> NormalizedAdbAddress() const
        {
            return BleProtocol::NormalizeAdbAddress(adbAddress);
        }

        bool HasValidAdb() const
        {
            return adbEnabled && NormalizedAdbAddress().has_value();
        }

        bool HasValidBle() const noexcept
        {
            return bleEnabled && BleProtocol::IsValidToken(bleToken);
        }

        // 与 macOS BluetoothConfig.hasPairedCredentials 对齐：
        // 只要持有有效非默认 Token，或已启用蓝牙，或已配对出 8 位短 ID / 蓝牙地址，即视为已配对凭据。
        bool HasPairedBleCredentials() const noexcept
        {
            auto trimmedToken = BleProtocol::Detail::TrimAscii(bleToken);
            if (!BleProtocol::IsValidToken(trimmedToken)) return false;
            if (trimmedToken != BleProtocol::kDefaultBleToken) return true;
            if (bleEnabled) return true;
            if (BleProtocol::NormalizeDeviceId(bleDeviceId).has_value()) return true;
            if (BleProtocol::ParseBluetoothAddress(bleAddress).has_value()) return true;
            return false;
        }

        bool operator==(BindableProfile const& other) const = default;
    };

    struct ReconcileResult
    {
        std::vector<BindableProfile> profiles;
        std::vector<std::string> unassignedIps;
        bool changed{ false };

        bool operator==(ReconcileResult const& other) const = default;
    };

    struct UnbindResult
    {
        ReconcileResult state;
        std::optional<std::string> unboundIp;
        bool removedEmptyProfile{ false };

        bool operator==(UnbindResult const& other) const = default;
    };

    namespace Detail
    {
        inline std::vector<SystemDisplay::MonitorIdentityEntry> ToIdentityEntries(
            std::vector<BindableProfile> const& profiles)
        {
            std::vector<SystemDisplay::MonitorIdentityEntry> entries;
            entries.reserve(profiles.size());
            for (auto const& p : profiles)
            {
                SystemDisplay::MonitorIdentityEntry e;
                e.monitorId = p.id;
                e.name = p.name;
                e.linkedDisplayKey = !p.linkedDisplayKey.empty()
                    ? p.linkedDisplayKey
                    : (p.isAutoSoftDisconnected
                        ? (L"__soft_disconnected__:" + std::wstring(p.id.begin(), p.id.end()))
                        : std::wstring{});
                e.isOnline = true;
                entries.push_back(std::move(e));
            }
            return entries;
        }

        inline SystemDisplay::DisplayInfo const* FindExternalDisplay(
            std::vector<SystemDisplay::DisplayInfo> const& displays,
            std::wstring const& screenKey) noexcept
        {
            if (screenKey.empty()) return nullptr;
            for (auto const& d : displays)
            {
                if (d.IsConfigurableSmartMonitor() && d.stableKey == screenKey)
                {
                    return &d;
                }
            }
            return nullptr;
        }

        inline std::optional<size_t> FindProfileIndexForScreen(
            std::wstring const& screenKey,
            std::vector<SystemDisplay::DisplayInfo> const& displays,
            std::vector<BindableProfile> const& profiles)
        {
            if (!FindExternalDisplay(displays, screenKey)) return std::nullopt;
            auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, ToIdentityEntries(profiles));
            auto it = mapping.monitorIdByDisplayKey.find(screenKey);
            if (it == mapping.monitorIdByDisplayKey.end()) return std::nullopt;

            for (size_t i = 0; i < profiles.size(); ++i)
            {
                if (profiles[i].id == it->second)
                {
                    return i;
                }
            }
            return std::nullopt;
        }

        inline std::string NextGeneratedId(
            std::vector<BindableProfile> const& profiles,
            std::function<std::string()> const& idGenerator)
        {
            auto exists = [&](std::string const& candidate) {
                for (auto const& p : profiles)
                {
                    if (p.id == candidate) return true;
                }
                return false;
            };

            if (idGenerator)
            {
                std::string generated = idGenerator();
                if (!generated.empty() && !exists(generated))
                {
                    return generated;
                }
            }

            for (size_t seq = 1; ; ++seq)
            {
                std::string candidate = "monitor-" + std::to_string(seq);
                if (!exists(candidate))
                {
                    return candidate;
                }
            }
        }

        inline std::string NormalizeOrTrimIp(std::string_view raw)
        {
            if (auto normalized = BleProtocol::NormalizeAdbAddress(raw))
            {
                return *normalized;
            }
            return std::string(BleProtocol::Detail::TrimAscii(raw));
        }

        inline bool ContainsIp(std::vector<std::string> const& ips, std::string const& normalizedIp)
        {
            for (auto const& item : ips)
            {
                if (NormalizeOrTrimIp(item) == normalizedIp) return true;
            }
            return false;
        }
    } // namespace Detail

    // 查找当前映射到指定外接屏幕的 BindableProfile
    inline std::optional<BindableProfile> FindProfileForScreen(
        std::wstring const& screenKey,
        std::vector<SystemDisplay::DisplayInfo> const& displays,
        std::vector<BindableProfile> const& profiles)
    {
        auto idx = Detail::FindProfileIndexForScreen(screenKey, displays, profiles);
        if (!idx) return std::nullopt;
        return profiles[*idx];
    }

    // 蓝牙卡片二阶段解锁规则：
    // - 当无线 ADB 已开启且连通时解锁；
    // - 或蓝牙已持有有效配对凭据（非默认有效 Token、或已启用有效 Token、或已配对 8 位短 ID）时解锁；
    // 一旦配好蓝牙，即使后续关闭无线 ADB 开关，蓝牙卡片依然保持解锁可用。
    inline bool IsBluetoothCardUnlocked(
        bool adbEnabledAndConnected,
        bool bleEnabled,
        std::string_view bleDeviceId,
        std::string_view bleToken) noexcept
    {
        if (adbEnabledAndConnected) return true;

        auto trimmedToken = BleProtocol::Detail::TrimAscii(bleToken);
        if (!BleProtocol::IsValidToken(trimmedToken)) return false;

        if (trimmedToken != BleProtocol::kDefaultBleToken) return true;
        if (bleEnabled) return true;
        if (BleProtocol::NormalizeDeviceId(bleDeviceId).has_value()) return true;
        return false;
    }

    inline bool IsBluetoothCardUnlocked(
        BindableProfile const& profile,
        bool adbConnected) noexcept
    {
        return adbConnected || profile.HasValidBle() || profile.HasPairedBleCredentials();
    }

    // 将扫描发现的 IP 与物理智能外接屏及现有配置对账：
    // - 已绑定到任意现有配置（含离线/无线在线配置）或位于 reservedIps 的 IP 绝不丢入待分配池；
    // - 普通非智能外接屏（!isSmartMonitor）与内置屏一律排除在可分配槽位之外；
    // - 未分配的新 IP（且未被用户显式解绑）按空闲智能外接屏自动关联（开启 adbEnabled = true）；
    // - 超出空闲智能外接屏数量或曾被用户显式解绑的 IP 归入 unassignedIps 待分配池。
    inline ReconcileResult ReconcileDiscoveredIps(
        std::vector<std::string> const& discoveredIps,
        std::vector<SystemDisplay::DisplayInfo> const& displays,
        std::vector<BindableProfile> const& existingProfiles,
        std::vector<std::string> const& existingUnassignedIps = {},
        std::unordered_set<std::string> const& explicitlyUnboundIps = {},
        std::function<std::string()> idGenerator = nullptr,
        std::unordered_set<std::string> const& reservedIps = {})
    {
        std::vector<BindableProfile> nextProfiles = existingProfiles;
        std::unordered_set<std::string> assignedIps;
        for (auto const& p : nextProfiles)
        {
            if (auto normalized = BleProtocol::NormalizeAdbAddress(p.adbAddress))
            {
                assignedIps.insert(*normalized);
            }
        }
        for (auto const& raw : reservedIps)
        {
            std::string norm = Detail::NormalizeOrTrimIp(raw);
            if (!norm.empty()) assignedIps.insert(std::move(norm));
        }

        std::unordered_set<std::string> normalizedUnbound;
        for (auto const& raw : explicitlyUnboundIps)
        {
            std::string norm = Detail::NormalizeOrTrimIp(raw);
            if (!norm.empty()) normalizedUnbound.insert(std::move(norm));
        }

        std::vector<std::string> nextUnassigned;
        std::unordered_set<std::string> seenUnassigned;
        for (auto const& raw : existingUnassignedIps)
        {
            std::string norm = Detail::NormalizeOrTrimIp(raw);
            if (norm.empty() || assignedIps.contains(norm)) continue;
            if (seenUnassigned.insert(norm).second)
            {
                nextUnassigned.push_back(std::move(norm));
            }
        }

        bool changed = (nextUnassigned != existingUnassignedIps);

        std::vector<std::string> normalizedDiscovered;
        std::unordered_set<std::string> seenDiscovered;
        for (auto const& raw : discoveredIps)
        {
            auto norm = BleProtocol::NormalizeAdbAddress(raw);
            if (!norm) continue;
            if (seenDiscovered.insert(*norm).second)
            {
                normalizedDiscovered.push_back(std::move(*norm));
            }
        }

        std::vector<SystemDisplay::DisplayInfo const*> externalDisplays;
        for (auto const& d : displays)
        {
            if (d.IsConfigurableSmartMonitor())
            {
                externalDisplays.push_back(&d);
            }
        }

        for (auto const& ip : normalizedDiscovered)
        {
            if (assignedIps.contains(ip) || seenUnassigned.contains(ip)) continue;

            if (normalizedUnbound.contains(ip))
            {
                nextUnassigned.push_back(ip);
                seenUnassigned.insert(ip);
                changed = true;
                continue;
            }

            // 查找第一块尚无有效 ADB IP 的外接物理屏
            bool assignedToScreen = false;
            auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, Detail::ToIdentityEntries(nextProfiles));
            for (auto const* d : externalDisplays)
            {
                auto it = mapping.monitorIdByDisplayKey.find(d->stableKey);
                if (it != mapping.monitorIdByDisplayKey.end())
                {
                    auto profIt = std::find_if(nextProfiles.begin(), nextProfiles.end(), [&](BindableProfile const& p) {
                        return p.id == it->second;
                    });
                    if (profIt != nextProfiles.end() && Detail::NormalizeOrTrimIp(profIt->adbAddress).empty())
                    {
                        profIt->linkedDisplayKey = d->stableKey;
                        profIt->adbAddress = ip;
                        profIt->adbEnabled = true;
                        assignedIps.insert(ip);
                        changed = true;
                        assignedToScreen = true;
                        break;
                    }
                }
                else
                {
                    BindableProfile created;
                    created.id = Detail::NextGeneratedId(nextProfiles, idGenerator);
                    created.name = d->friendlyName.empty() ? std::wstring(L"Redmi G Pro 27U") : d->friendlyName;
                    created.linkedDisplayKey = d->stableKey;
                    created.adbEnabled = true;
                    created.adbAddress = ip;
                    nextProfiles.push_back(std::move(created));
                    assignedIps.insert(ip);
                    changed = true;
                    assignedToScreen = true;
                    break;
                }
            }

            if (!assignedToScreen)
            {
                nextUnassigned.push_back(ip);
                seenUnassigned.insert(ip);
                changed = true;
            }
        }

        return ReconcileResult{ std::move(nextProfiles), std::move(nextUnassigned), changed };
    }

    // 将待分配池中的 IP 拖入/绑定到指定外接屏幕：
    // - 自动创建或更新该屏幕关联的 BindableProfile，开启 adbEnabled = true；
    // - 若目标屏幕原有不同 IP，原 IP 自动退回 unassignedIps 待分配池；
    // - 拖入内置屏或非法 IP 将被安全忽略。
    inline ReconcileResult BindIpToScreen(
        std::wstring const& screenKey,
        std::string_view rawIp,
        std::vector<SystemDisplay::DisplayInfo> const& displays,
        std::vector<BindableProfile> const& existingProfiles,
        std::vector<std::string> const& existingUnassignedIps = {},
        std::function<std::string()> idGenerator = nullptr)
    {
        auto const* targetDisplay = Detail::FindExternalDisplay(displays, screenKey);
        auto normalizedIp = BleProtocol::NormalizeAdbAddress(rawIp);
        if (!targetDisplay || !normalizedIp)
        {
            return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
        }

        std::vector<BindableProfile> nextProfiles = existingProfiles;
        std::vector<std::string> nextUnassigned;
        nextUnassigned.reserve(existingUnassignedIps.size() + 1);
        for (auto const& item : existingUnassignedIps)
        {
            if (Detail::NormalizeOrTrimIp(item) != *normalizedIp)
            {
                nextUnassigned.push_back(item);
            }
        }

        auto targetIdx = Detail::FindProfileIndexForScreen(screenKey, displays, nextProfiles);
        if (targetIdx)
        {
            auto& target = nextProfiles[*targetIdx];
            std::string existingTargetIp = Detail::NormalizeOrTrimIp(target.adbAddress);

            if (existingTargetIp == *normalizedIp
                && target.adbEnabled
                && target.linkedDisplayKey == screenKey
                && nextUnassigned == existingUnassignedIps)
            {
                return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
            }

            if (!existingTargetIp.empty()
                && existingTargetIp != *normalizedIp
                && !Detail::ContainsIp(nextUnassigned, existingTargetIp))
            {
                nextUnassigned.push_back(existingTargetIp);
            }

            target.linkedDisplayKey = screenKey;
            target.adbAddress = *normalizedIp;
            target.adbEnabled = true;
        }
        else
        {
            BindableProfile created;
            created.id = Detail::NextGeneratedId(nextProfiles, idGenerator);
            created.name = targetDisplay->friendlyName.empty()
                ? std::wstring(L"Redmi G Pro 27U")
                : targetDisplay->friendlyName;
            created.linkedDisplayKey = screenKey;
            created.adbEnabled = true;
            created.adbAddress = *normalizedIp;
            nextProfiles.push_back(std::move(created));
        }

        return ReconcileResult{ std::move(nextProfiles), std::move(nextUnassigned), true };
    }

    // 屏幕 A 拖拽 IP 胶囊到屏幕 B：
    // - 原子交换或迁移两块外接屏幕绑定的完整 BindableProfile（ADB 地址 + BLE deviceId / token / bleAddress 整体跟着走，绝不拆散）；
    // - 若目标屏幕 B 已有绑定配置则原子互换两者 linkedDisplayKey；若 B 为空屏幕则将 A 的配置整体迁移至 B；
    // - 同屏拖放、内置屏参与或源屏幕无配置时忽略并返回 changed = false。
    inline ReconcileResult MoveOrSwapScreenBinding(
        std::wstring const& fromScreenKey,
        std::wstring const& toScreenKey,
        std::vector<SystemDisplay::DisplayInfo> const& displays,
        std::vector<BindableProfile> const& existingProfiles,
        std::vector<std::string> const& existingUnassignedIps = {})
    {
        if (fromScreenKey.empty() || toScreenKey.empty() || fromScreenKey == toScreenKey)
        {
            return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
        }
        if (!Detail::FindExternalDisplay(displays, fromScreenKey)
            || !Detail::FindExternalDisplay(displays, toScreenKey))
        {
            return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
        }

        auto fromIdx = Detail::FindProfileIndexForScreen(fromScreenKey, displays, existingProfiles);
        if (!fromIdx)
        {
            return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
        }

        auto const& fromProfile = existingProfiles[*fromIdx];
        bool fromHasContent = !Detail::NormalizeOrTrimIp(fromProfile.adbAddress).empty()
            || fromProfile.HasPairedBleCredentials();
        if (!fromHasContent)
        {
            return ReconcileResult{ existingProfiles, existingUnassignedIps, false };
        }

        std::vector<BindableProfile> nextProfiles = existingProfiles;
        auto toIdx = Detail::FindProfileIndexForScreen(toScreenKey, displays, nextProfiles);
        if (toIdx && *toIdx != *fromIdx)
        {
            // 原子互换两台显示器的完整配置绑定
            nextProfiles[*fromIdx].linkedDisplayKey = toScreenKey;
            nextProfiles[*toIdx].linkedDisplayKey = fromScreenKey;
        }
        else
        {
            // 整体迁移源屏幕配置（ADB + BLE 凭据）至目标空屏幕
            nextProfiles[*fromIdx].linkedDisplayKey = toScreenKey;
        }

        return ReconcileResult{ std::move(nextProfiles), existingUnassignedIps, true };
    }

    // 解绑指定外接屏幕的无线 ADB IP：
    // - 将原 IP 退回 unassignedIps 待分配池；
    // - 关闭该配置的 adbEnabled 并清空 adbAddress；
    // - 若该配置也未配对/启用蓝牙，则清理空壳配置并置 removedEmptyProfile = true；
    // - 若该配置已配对蓝牙，则保留配置继续支持蓝牙控制。
    inline UnbindResult UnbindScreenIp(
        std::wstring const& screenKey,
        std::vector<SystemDisplay::DisplayInfo> const& displays,
        std::vector<BindableProfile> const& existingProfiles,
        std::vector<std::string> const& existingUnassignedIps = {})
    {
        auto unchanged = [&]() {
            return UnbindResult{
                ReconcileResult{ existingProfiles, existingUnassignedIps, false },
                std::nullopt,
                false
            };
        };

        if (!Detail::FindExternalDisplay(displays, screenKey))
        {
            return unchanged();
        }

        auto idx = Detail::FindProfileIndexForScreen(screenKey, displays, existingProfiles);
        if (!idx)
        {
            return unchanged();
        }

        std::string rawIp = Detail::NormalizeOrTrimIp(existingProfiles[*idx].adbAddress);
        if (rawIp.empty())
        {
            return unchanged();
        }

        std::vector<BindableProfile> nextProfiles = existingProfiles;
        std::vector<std::string> nextUnassigned = existingUnassignedIps;
        if (!Detail::ContainsIp(nextUnassigned, rawIp))
        {
            nextUnassigned.push_back(rawIp);
        }

        nextProfiles[*idx].adbAddress.clear();
        nextProfiles[*idx].adbEnabled = false;
        nextProfiles[*idx].linkedDisplayKey = screenKey;

        bool removedEmpty = false;
        if (!nextProfiles[*idx].HasPairedBleCredentials() && !nextProfiles[*idx].bleEnabled)
        {
            nextProfiles.erase(nextProfiles.begin() + static_cast<std::ptrdiff_t>(*idx));
            removedEmpty = true;
        }

        return UnbindResult{
            ReconcileResult{ std::move(nextProfiles), std::move(nextUnassigned), true },
            rawIp,
            removedEmpty
        };
    }
} // namespace ScreenIpBinding
