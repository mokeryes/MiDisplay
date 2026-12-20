#pragma once

// Pure C++20 header-only P3 shell state machine for MiDisplay (Windows & cross-platform test host).
// ZERO <windows.h> and ZERO WinRT header dependencies.
// Mirrors macOS UIP3ShellModel.swift 1:1 and compiles cleanly under both:
//   - MSVC:  /std:c++20 /EHsc /permissive- /utf-8 /W4
//   - Clang: -std=c++20 -Wall -Wextra -Werror

#include "UIThemeEngine.h"
#include "UITransition.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace UIP3Shell
{
    // =========================================================================
    // 1. QuickTab (Shell-03 primary tabs: Screen / Synergy / Audio)
    // =========================================================================

    enum class QuickTab : uint8_t
    {
        Screen = 0,
        Synergy = 1,
        Audio = 2
    };

    inline constexpr std::array<QuickTab, 3> kAllQuickTabs = {
        QuickTab::Screen,
        QuickTab::Synergy,
        QuickTab::Audio
    };

    inline constexpr std::wstring_view QuickTabId(QuickTab tab) noexcept
    {
        switch (tab)
        {
        case QuickTab::Screen:  return L"screen";
        case QuickTab::Synergy: return L"synergy";
        case QuickTab::Audio:   return L"audio";
        }
        return L"screen";
    }

    inline constexpr std::wstring_view QuickTabTitle(QuickTab tab) noexcept
    {
        switch (tab)
        {
        case QuickTab::Screen:  return L"\u5C4F\u5E55"; // 屏幕
        case QuickTab::Synergy: return L"\u534F\u540C"; // 协同
        case QuickTab::Audio:   return L"\u97F3\u9891"; // 音频
        }
        return L"\u5C4F\u5E55";
    }

    // =========================================================================
    // 2. StatusIconKind & ResolveStatusIcon (Shell-01 / E03)
    //    Priority: active transfer > paused transfer > active KVM > displays
    // =========================================================================

    enum class StatusIconKind : uint8_t
    {
        Offline = 0,
        Online = 1,
        KvmLocked = 2,
        KvmActive = 3,
        TransferPaused = 4,
        TransferActive = 5
    };

    struct StatusIconInput
    {
        int activeTransferCount{0};
        int pausedTransferCount{0};
        bool kvmActive{false};
        bool kvmLocked{false};
        int onlineDisplayCount{0};
        bool peerConnected{false};
    };

    inline constexpr StatusIconKind ResolveStatusIcon(StatusIconInput const& input) noexcept
    {
        if (input.activeTransferCount > 0) return StatusIconKind::TransferActive;
        if (input.pausedTransferCount > 0) return StatusIconKind::TransferPaused;
        if (input.kvmActive)
        {
            return input.kvmLocked ? StatusIconKind::KvmLocked : StatusIconKind::KvmActive;
        }
        if (input.onlineDisplayCount > 0 || input.peerConnected) return StatusIconKind::Online;
        return StatusIconKind::Offline;
    }

    inline StatusIconKind ResolveStatusIcon(TrayProtocol::Snapshot const& snap) noexcept
    {
        StatusIconInput input{};
        int const tCount = (std::max)(0, (std::min)(snap.transferCount, TrayProtocol::MaxTransferSlots));
        if (tCount > 0)
        {
            for (int i = 0; i < tCount; ++i)
            {
                int const phase = snap.transfers[i].phase;
                if (phase == 1) ++input.activeTransferCount;
                else if (phase == 5) ++input.pausedTransferCount;
            }
        }
        else
        {
            if (snap.transferPhase == 1) input.activeTransferCount = 1;
            else if (snap.transferPhase == 5) input.pausedTransferCount = 1;
        }

        input.kvmLocked = snap.kvmEnabled && (snap.kvmCursorLockedOnPeer || snap.kvmState == 1);
        input.kvmActive = snap.kvmEnabled && (snap.kvmCrossingActive || input.kvmLocked || snap.kvmState == 2 || snap.kvmState == 3);

        int const mCount = (std::max)(0, (std::min)(snap.monitorCount, TrayProtocol::MaxMonitors));
        for (int i = 0; i < mCount; ++i)
        {
            auto const& tab = snap.monitors[i];
            if (tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected)
            {
                ++input.onlineDisplayCount;
            }
        }
        if (snap.hasBuiltinDisplay)
        {
            bool builtinOnline = true;
            int const pCount = (std::max)(0, (std::min)(snap.physicalDisplayCount, TrayProtocol::MaxMonitors));
            for (int i = 0; i < pCount; ++i)
            {
                if (snap.physicalDisplays[i].isBuiltin)
                {
                    builtinOnline = !snap.physicalDisplays[i].isSoftDisconnected;
                    break;
                }
            }
            if (builtinOnline) ++input.onlineDisplayCount;
        }
        input.peerConnected = snap.peerControlConnected;
        return ResolveStatusIcon(input);
    }

    // =========================================================================
    // 3. QuickPanelSession, EmptyDisplayGuidance & OfflineReason
    //    (Shell-02 / Shell-03 / E01 / E05 / E06 / E09)
    // =========================================================================

    enum class OfflineReason : uint8_t
    {
        None = 0,
        SoftDisconnected,
        BrightnessScreenOff,
        SwitchedToPeerHost,
        PeerOccupiedAutoYield,
        Unknown
    };

    enum class EmptyDisplayGuidanceKind : uint8_t
    {
        None = 0,
        BuiltinOnly,
        AllOfflineRecoverable,
        NoDisplaysConfigured
    };

    struct EmptyDisplayGuidance
    {
        EmptyDisplayGuidanceKind kind{EmptyDisplayGuidanceKind::None};
        OfflineReason primaryReason{OfflineReason::None};
        bool canAdjustBuiltin{false};
        bool canRestoreSoftDisconnected{false};
        bool canRelayPullBack{false};
        bool canOpenDisplaySettings{true};
        bool canRefresh{true};

        constexpr bool operator==(EmptyDisplayGuidance const&) const noexcept = default;
    };

    inline EmptyDisplayGuidance ResolveEmptyDisplayGuidance(
        UITransition::Summary const& summary,
        OfflineReason offlineHint = OfflineReason::None,
        bool hasSoftDisconnected = false,
        bool canRelayPullBack = false) noexcept
    {
        int onlineExternalCount = 0;
        int onlineBuiltinCount = 0;
        bool anySleeping = false;

        for (auto const& screen : summary.screens)
        {
            if (screen.sleeping) anySleeping = true;
            if (!screen.online) continue;
            if (screen.id.starts_with(L"builtin:"))
            {
                ++onlineBuiltinCount;
            }
            else if (!screen.id.empty())
            {
                ++onlineExternalCount;
            }
        }

        EmptyDisplayGuidance guidance{};
        guidance.canAdjustBuiltin = (onlineBuiltinCount > 0);
        guidance.canRestoreSoftDisconnected = hasSoftDisconnected;
        guidance.canRelayPullBack = canRelayPullBack;
        guidance.canOpenDisplaySettings = true;
        guidance.canRefresh = true;

        if (onlineExternalCount > 0)
        {
            guidance.kind = EmptyDisplayGuidanceKind::None;
            guidance.primaryReason = OfflineReason::None;
            return guidance;
        }
        if (onlineBuiltinCount > 0)
        {
            guidance.kind = EmptyDisplayGuidanceKind::BuiltinOnly;
            guidance.primaryReason = offlineHint;
            return guidance;
        }
        if (hasSoftDisconnected || canRelayPullBack || anySleeping || offlineHint != OfflineReason::None)
        {
            guidance.kind = EmptyDisplayGuidanceKind::AllOfflineRecoverable;
            if (offlineHint != OfflineReason::None)
            {
                guidance.primaryReason = offlineHint;
            }
            else if (hasSoftDisconnected)
            {
                guidance.primaryReason = OfflineReason::SoftDisconnected;
            }
            else if (canRelayPullBack)
            {
                guidance.primaryReason = OfflineReason::SwitchedToPeerHost;
            }
            else
            {
                guidance.primaryReason = OfflineReason::BrightnessScreenOff;
            }
            return guidance;
        }

        guidance.kind = EmptyDisplayGuidanceKind::NoDisplaysConfigured;
        guidance.primaryReason = summary.screens.empty() ? OfflineReason::None : OfflineReason::Unknown;
        return guidance;
    }

    class QuickPanelSession
    {
    public:
        // Idempotent open: returns true ONLY on closed -> open transition (zero duplicate commands).
        bool Open() noexcept
        {
            if (isOpen_) return false;
            isOpen_ = true;
            if (!hasEverOpened_)
            {
                hasEverOpened_ = true;
                activeTab_ = QuickTab::Screen;
                rememberedTab_ = QuickTab::Screen;
            }
            else
            {
                activeTab_ = rememberedTab_;
            }
            ++openTransitions_;
            return true;
        }

        // Open explicitly to a specific tab (or switch tab if already open).
        // Returns true if visibility or active tab changed.
        bool OpenTab(QuickTab tab) noexcept
        {
            bool changed = false;
            if (!isOpen_)
            {
                isOpen_ = true;
                hasEverOpened_ = true;
                ++openTransitions_;
                changed = true;
            }
            if (activeTab_ != tab || rememberedTab_ != tab)
            {
                activeTab_ = tab;
                rememberedTab_ = tab;
                changed = true;
            }
            return changed;
        }

        bool Close() noexcept
        {
            if (!isOpen_) return false;
            isOpen_ = false;
            return true;
        }

        bool Toggle() noexcept
        {
            return isOpen_ ? Close() : Open();
        }

        bool SelectTab(QuickTab tab) noexcept
        {
            if (activeTab_ == tab && rememberedTab_ == tab) return false;
            activeTab_ = tab;
            rememberedTab_ = tab;
            return true;
        }

        void SetRefreshing(bool refreshing) noexcept { refreshing_ = refreshing; }

        constexpr bool IsOpen() const noexcept { return isOpen_; }
        constexpr bool HasEverOpened() const noexcept { return hasEverOpened_; }
        constexpr QuickTab ActiveTab() const noexcept { return activeTab_; }
        constexpr QuickTab RememberedTab() const noexcept { return rememberedTab_; }
        constexpr bool IsRefreshing() const noexcept { return refreshing_; }
        constexpr uint64_t OpenTransitions() const noexcept { return openTransitions_; }

        EmptyDisplayGuidance EvaluateGuidance(
            UITransition::Summary const& summary,
            OfflineReason offlineHint = OfflineReason::None,
            bool hasSoftDisconnected = false,
            bool canRelayPullBack = false) const noexcept
        {
            return ResolveEmptyDisplayGuidance(summary, offlineHint, hasSoftDisconnected, canRelayPullBack);
        }

    private:
        bool isOpen_{false};
        bool hasEverOpened_{false};
        QuickTab activeTab_{QuickTab::Screen};
        QuickTab rememberedTab_{QuickTab::Screen};
        bool refreshing_{false};
        uint64_t openTransitions_{0};
    };

    // =========================================================================
    // 4. ModuleVisibilityPrefs & BuildContextMenuSections (Shell-04 / E07 / E10)
    //    Exact order: Module visibility -> KVM & Calibration -> Refresh, Control Center, Quit
    // =========================================================================

    struct ModuleVisibilityPrefs
    {
        bool showPictureControls{true};
        bool showDisplayCard{true};
        bool showAudioMixer{true};

        constexpr bool operator==(ModuleVisibilityPrefs const&) const noexcept = default;
    };

    enum class ContextMenuSectionKind : uint8_t
    {
        ModuleVisibility = 0,
        KvmAndCalibration = 1,
        AppActions = 2
    };

    enum class ContextMenuActionId : uint8_t
    {
        TogglePictureControls = 0,
        ToggleDisplayCard,
        ToggleAudioMixer,
        ToggleKvmCrossing,
        ToggleKvmCursorLock,
        StartOrFinishCalibration,
        OpenSynergySettings,
        Refresh,
        OpenControlCenter,
        Quit
    };

    struct ContextMenuItem
    {
        ContextMenuActionId action{};
        std::wstring label;
        bool checked{false};
        bool enabled{true};

        bool operator==(ContextMenuItem const&) const = default;
    };

    struct ContextMenuSection
    {
        ContextMenuSectionKind kind{};
        std::vector<ContextMenuItem> items;

        bool operator==(ContextMenuSection const&) const = default;
    };

    struct ContextMenuContext
    {
        ModuleVisibilityPrefs visibility{};
        bool peerConnected{false};
        bool kvmEnabled{false};
        bool kvmCrossingActive{false};
        bool kvmCursorLocked{false};
        bool kvmEmergencyReclaimed{false};
        bool calibrationActive{false};
        int totalActiveDisplays{0};
        bool isQuitting{false};
    };

    inline std::vector<ContextMenuSection> BuildContextMenuSections(ContextMenuContext const& ctx)
    {
        bool const interactive = !ctx.isQuitting;
        std::vector<ContextMenuSection> sections;
        sections.reserve(3);

        // Section 1: Module visibility (E07)
        ContextMenuSection visibilitySection{ContextMenuSectionKind::ModuleVisibility, {}};
        visibilitySection.items.push_back(ContextMenuItem{
            ContextMenuActionId::TogglePictureControls,
            L"\u663E\u793A\u753B\u9762\u4E0E\u63A7\u5149", // 显示画面与控光
            ctx.visibility.showPictureControls,
            interactive
        });
        visibilitySection.items.push_back(ContextMenuItem{
            ContextMenuActionId::ToggleDisplayCard,
            L"\u663E\u793A\u7269\u7406\u5C4F\u5E55\u5361\u7247", // 显示物理屏幕卡片
            ctx.visibility.showDisplayCard,
            interactive
        });
        visibilitySection.items.push_back(ContextMenuItem{
            ContextMenuActionId::ToggleAudioMixer,
            L"\u663E\u793A\u97F3\u9891\u6DF7\u97F3\u5361", // 显示音频混音卡
            ctx.visibility.showAudioMixer,
            interactive
        });
        sections.push_back(std::move(visibilitySection));

        // Section 2: KVM & Calibration
        ContextMenuSection kvmCalSection{ContextMenuSectionKind::KvmAndCalibration, {}};
        bool const kvmSessionReady = interactive && ctx.peerConnected && ctx.kvmEnabled;
        kvmCalSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::ToggleKvmCrossing,
            ctx.kvmEmergencyReclaimed
                ? std::wstring(L"\u6062\u590D\u8DE8\u5C4F\u952E\u9F20")       // 恢复跨屏键鼠
                : std::wstring(L"\u5F00\u542F\u8DE8\u5C4F\u952E\u9F20"),      // 开启跨屏键鼠
            ctx.kvmCrossingActive && !ctx.kvmEmergencyReclaimed,
            kvmSessionReady
        });
        // G03: Cursor lock is only available when KVM crossing session is actively enabled.
        kvmCalSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::ToggleKvmCursorLock,
            L"\u9501\u5B9A\u5149\u6807\u5728\u5F53\u524D\u5C4F\u5E55", // 锁定光标在当前屏幕
            ctx.kvmCursorLocked,
            kvmSessionReady && ctx.kvmCrossingActive && !ctx.kvmEmergencyReclaimed
        });
        kvmCalSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::StartOrFinishCalibration,
            ctx.calibrationActive
                ? std::wstring(L"\u5B8C\u6210\u5B9E\u5C4F\u6821\u51C6")       // 完成实屏校准
                : std::wstring(L"\u5F00\u59CB\u5B9E\u5C4F\u6821\u51C6"),      // 开始实屏校准
            ctx.calibrationActive,
            interactive && (ctx.calibrationActive || ctx.totalActiveDisplays >= 2)
        });
        kvmCalSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::OpenSynergySettings,
            L"\u591A\u673A\u534F\u540C\u8BBE\u7F6E", // 多机协同设置
            false,
            interactive
        });
        sections.push_back(std::move(kvmCalSection));

        // Section 3: Refresh, Control Center, Quit (E10)
        ContextMenuSection appSection{ContextMenuSectionKind::AppActions, {}};
        appSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::Refresh,
            L"\u5237\u65B0\u72B6\u6001", // 刷新状态
            false,
            interactive
        });
        appSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::OpenControlCenter,
            L"\u6253\u5F00\u63A7\u5236\u4E2D\u5FC3", // 打开控制中心
            false,
            interactive
        });
        appSection.items.push_back(ContextMenuItem{
            ContextMenuActionId::Quit,
            L"\u9000\u51FA MiDisplay", // 退出 MiDisplay
            false,
            interactive
        });
        sections.push_back(std::move(appSection));

        return sections;
    }

    // =========================================================================
    // 5. ControlCenterNavState (Shell-05 / E08)
    //    Full 15-target catalog across 7 groups
    // =========================================================================

    enum class NavGroup : uint8_t
    {
        Overview = 0,
        Displays = 1,
        Synergy = 2,
        Audio = 3,
        Appearance = 4,
        General = 5,
        About = 6
    };

    inline constexpr size_t kNavGroupCount = 7;
    inline constexpr size_t kNavTargetCount = 15;

    inline constexpr std::array<NavGroup, kNavGroupCount> kAllNavGroups = {
        NavGroup::Overview,
        NavGroup::Displays,
        NavGroup::Synergy,
        NavGroup::Audio,
        NavGroup::Appearance,
        NavGroup::General,
        NavGroup::About
    };

    inline constexpr std::wstring_view NavGroupTitle(NavGroup group) noexcept
    {
        switch (group)
        {
        case NavGroup::Overview:   return L"\u684C\u9762\u6982\u89C8"; // 桌面概览
        case NavGroup::Displays:   return L"\u5C4F\u5E55\u7BA1\u7406"; // 屏幕管理
        case NavGroup::Synergy:    return L"\u591A\u673A\u534F\u540C"; // 多机协同
        case NavGroup::Audio:      return L"\u97F3\u9891\u534F\u540C"; // 音频协同
        case NavGroup::Appearance: return L"\u5916\u89C2\u4E0E\u4E3B\u9898"; // 外观与主题
        case NavGroup::General:    return L"\u901A\u7528\u8BBE\u7F6E"; // 通用设置
        case NavGroup::About:      return L"\u5173\u4E8E";             // 关于
        }
        return L"\u684C\u9762\u6982\u89C8";
    }

    struct NavCatalogItem
    {
        UITransition::Page page;
        NavGroup group;
        std::wstring_view id;
        std::wstring_view title;
    };

    inline constexpr std::array<NavCatalogItem, kNavTargetCount> kControlCenterCatalog = {{
        {UITransition::Page::Home,        NavGroup::Overview,   L"home",        L"\u684C\u9762\u6982\u89C8"},       // 桌面概览
        {UITransition::Page::Display,     NavGroup::Displays,   L"display",     L"\u663E\u793A\u5668\u63A7\u5236"}, // 显示器控制
        {UITransition::Page::Layout,      NavGroup::Displays,   L"layout",      L"\u6392\u5217\u4E0E\u6821\u51C6"}, // 排列与校准
        {UITransition::Page::Peer,        NavGroup::Synergy,    L"peer",        L"\u8BBE\u5907\u4E0E\u8FDE\u63A5"}, // 设备与连接
        {UITransition::Page::Kvm,         NavGroup::Synergy,    L"kvm",         L"\u952E\u9F20\u5171\u4EAB"},       // 键鼠共享
        {UITransition::Page::Clip,        NavGroup::Synergy,    L"clip",        L"\u526A\u8D34\u677F\u5171\u4EAB"}, // 剪贴板共享
        {UITransition::Page::Files,       NavGroup::Synergy,    L"files",       L"\u6587\u4EF6\u4F20\u8F93"},       // 文件传输
        {UITransition::Page::Audio,       NavGroup::Audio,      L"audio",       L"\u97F3\u9891\u8DEF\u7531"},       // 音频路由
        {UITransition::Page::IO,          NavGroup::Audio,      L"io",          L"\u8F93\u5165\u4E0E\u8F93\u51FA"}, // 输入与输出
        {UITransition::Page::Theme,       NavGroup::Appearance, L"theme",       L"\u5916\u89C2\u4E0E\u4E3B\u9898"}, // 外观与主题
        {UITransition::Page::Startup,     NavGroup::General,    L"startup",     L"\u542F\u52A8\u4E0E\u884C\u4E3A"}, // 启动与行为
        {UITransition::Page::Keys,        NavGroup::General,    L"keys",        L"\u5FEB\u6377\u952E"},             // 快捷键
        {UITransition::Page::Permissions, NavGroup::General,    L"permissions", L"\u7CFB\u7EDF\u6743\u9650"},       // 系统权限
        {UITransition::Page::Updates,     NavGroup::About,      L"updates",     L"\u8F6F\u4EF6\u66F4\u65B0"},       // 软件更新
        {UITransition::Page::Logs,        NavGroup::About,      L"logs",        L"\u8BCA\u65AD\u4E0E\u65E5\u5FD7"}  // 诊断与日志
    }};

    inline constexpr NavCatalogItem const* FindNavCatalogItem(UITransition::Page page) noexcept
    {
        for (auto const& item : kControlCenterCatalog)
        {
            if (item.page == page) return &item;
        }
        return nullptr;
    }

    inline constexpr NavGroup GroupForPage(UITransition::Page page) noexcept
    {
        if (auto const* item = FindNavCatalogItem(page)) return item->group;
        return NavGroup::Overview;
    }

    inline std::vector<NavCatalogItem> PagesInGroup(NavGroup group)
    {
        std::vector<NavCatalogItem> result;
        for (auto const& item : kControlCenterCatalog)
        {
            if (item.group == group) result.push_back(item);
        }
        return result;
    }

    inline constexpr UITransition::Page DefaultPageForLegacyPane(UITransition::Pane pane) noexcept
    {
        switch (pane)
        {
        case UITransition::Pane::Monitors: return UITransition::Page::Display;
        case UITransition::Pane::Synergy:  return UITransition::Page::Peer;
        case UITransition::Pane::Audio:    return UITransition::Page::IO;
        case UITransition::Pane::General:  return UITransition::Page::Startup;
        }
        return UITransition::Page::Home;
    }

    struct ReturnSource
    {
        UITransition::Route route{};
        std::wstring originTag{};
        bool operator==(ReturnSource const&) const = default;
    };

    class ControlCenterNavState
    {
    public:
        static bool IsValidPage(UITransition::Page page) noexcept
        {
            return FindNavCatalogItem(page) != nullptr;
        }

        // P4c migration gate: all 15 targets (Batches 0..7) are gated solely by policy & installed handlers.
        static bool IsMigrated(
            UITransition::Page page,
            UITransition::Policy const& policy,
            unsigned installed) noexcept
        {
            auto const idx = static_cast<size_t>(page);
            if (idx >= UITransition::Batches.size()) return false;
            return policy.Permits(page, installed);
        }

        static bool IsMigratedInP3(
            UITransition::Page page,
            UITransition::Policy const& policy,
            unsigned installed) noexcept
        {
            return IsMigrated(page, policy, installed);
        }

        static constexpr UITransition::Pane LegacyFallbackPane(UITransition::Page page) noexcept
        {
            return UITransition::Legacy(page);
        }

        // L09: Jump from Peer / Synergy context to Layout while preserving source for Return-to-Source.
        UITransition::Route OpenLayoutFromPeer(
            UITransition::Summary const& summary,
            std::wstring peerHostId = {},
            std::wstring layoutDisplayObject = {})
        {
            UITransition::Route sourceRoute{UITransition::Page::Peer};
            if (!peerHostId.empty())
            {
                sourceRoute.object = std::move(peerHostId);
            }
            else if (currentRoute_.page == UITransition::Page::Peer)
            {
                sourceRoute = currentRoute_;
            }
            return OpenExplicit(
                UITransition::Route{UITransition::Page::Layout, std::move(layoutDisplayObject)},
                summary,
                ReturnSource{std::move(sourceRoute), L"peer-synergy"});
        }

        // First normal open lands on Home; subsequent normal opens restore last remembered valid page.
        UITransition::Route OpenNormal(UITransition::Summary const& summary)
        {
            isOpen_ = true;
            missingTargetNotice_.clear();
            returnSource_.reset();
            if (!hasOpenedBefore_)
            {
                hasOpenedBefore_ = true;
                lastValidPage_ = UITransition::Page::Home;
            }
            if (!IsValidPage(lastValidPage_))
            {
                lastValidPage_ = UITransition::Page::Home;
            }
            currentRoute_ = ResolveRoute(UITransition::Route{lastValidPage_}, summary, false);
            return currentRoute_;
        }

        // Explicit route takes priority over remembered page; optionally records source for return.
        UITransition::Route OpenExplicit(
            UITransition::Route const& route,
            UITransition::Summary const& summary,
            std::optional<ReturnSource> source = std::nullopt)
        {
            UITransition::Route previous = currentRoute_;
            bool const wasOpen = isOpen_;
            isOpen_ = true;
            hasOpenedBefore_ = true;

            if (source.has_value())
            {
                returnSource_ = std::move(source);
            }
            else if (wasOpen && previous != route)
            {
                returnSource_ = ReturnSource{previous, L"control-center"};
            }

            UITransition::Route safeRoute = IsValidPage(route.page) ? route : UITransition::Route{UITransition::Page::Home};
            currentRoute_ = ResolveRoute(safeRoute, summary, true);
            lastValidPage_ = currentRoute_.page;
            return currentRoute_;
        }

        UITransition::Route SelectSidebarPage(UITransition::Page page, UITransition::Summary const& summary)
        {
            if (!IsValidPage(page)) return currentRoute_;
            isOpen_ = true;
            hasOpenedBefore_ = true;
            returnSource_.reset();
            missingTargetNotice_.clear();
            currentRoute_ = ResolveRoute(UITransition::Route{page}, summary, false);
            lastValidPage_ = currentRoute_.page;
            return currentRoute_;
        }

        // Reconcile current route against an updated summary (e.g. display unplugged while viewing its detail).
        bool ReconcileSummary(UITransition::Summary const& summary)
        {
            if (!NeedsDisplayTargetValidation(currentRoute_.page) || currentRoute_.object.empty())
            {
                return false;
            }
            if (summary.Target(currentRoute_.object) != nullptr)
            {
                return false;
            }
            std::wstring lostId = currentRoute_.object;
            currentRoute_ = UITransition::Route{currentRoute_.page};
            missingTargetNotice_ = FormatMissingTargetNotice(lostId);
            return true;
        }

        // Return to recorded source, re-validating its target in the current summary.
        std::optional<UITransition::Route> ReturnToSource(UITransition::Summary const& summary)
        {
            if (!returnSource_.has_value()) return std::nullopt;
            UITransition::Route target = returnSource_->route;
            returnSource_.reset();
            if (!IsValidPage(target.page)) target = UITransition::Route{UITransition::Page::Home};
            currentRoute_ = ResolveRoute(target, summary, true);
            lastValidPage_ = currentRoute_.page;
            return currentRoute_;
        }

        void Close() noexcept { isOpen_ = false; }
        void ClearMissingTargetNotice() { missingTargetNotice_.clear(); }

        bool IsOpen() const noexcept { return isOpen_; }
        bool HasOpenedBefore() const noexcept { return hasOpenedBefore_; }
        UITransition::Route const& CurrentRoute() const noexcept { return currentRoute_; }
        UITransition::Page LastValidPage() const noexcept { return lastValidPage_; }
        std::optional<ReturnSource> const& Source() const noexcept { return returnSource_; }
        bool CanReturnToSource() const noexcept { return returnSource_.has_value(); }
        std::wstring const& MissingTargetNotice() const noexcept { return missingTargetNotice_; }

    private:
        static bool NeedsDisplayTargetValidation(UITransition::Page page) noexcept
        {
            return page == UITransition::Page::Display || page == UITransition::Page::Layout;
        }

        static std::wstring FormatMissingTargetNotice(std::wstring const& missingId)
        {
            return L"\u76EE\u6807\u5BF9\u8C61\u5DF2\u4E0D\u53EF\u7528\uFF0C\u5DF2\u8FD4\u56DE\u5217\u8868 (" + missingId + L")";
        }

        UITransition::Route ResolveRoute(
            UITransition::Route const& route,
            UITransition::Summary const& summary,
            bool emitNoticeOnMissing)
        {
            missingTargetNotice_.clear();
            if (NeedsDisplayTargetValidation(route.page) &&
                !route.object.empty() &&
                summary.Target(route.object) == nullptr)
            {
                if (emitNoticeOnMissing)
                {
                    missingTargetNotice_ = FormatMissingTargetNotice(route.object);
                }
                return UITransition::Route{route.page};
            }
            return route;
        }

        bool isOpen_{false};
        bool hasOpenedBefore_{false};
        UITransition::Route currentRoute_{UITransition::Page::Home};
        UITransition::Page lastValidPage_{UITransition::Page::Home};
        std::optional<ReturnSource> returnSource_{};
        std::wstring missingTargetNotice_{};
    };

    // =========================================================================
    // 6. DesktopOverviewProjection & OverviewNavigationIntent (Shell-06)
    //    Strictly read-only projection: zero write/mutation/device methods.
    // =========================================================================

    enum class OverviewElementKind : uint8_t
    {
        Display = 0,
        Seam = 1,
        Host = 2,
        AudioPath = 3,
        Transfer = 4
    };

    struct OverviewNavigationIntent
    {
        OverviewElementKind element{OverviewElementKind::Display};
        UITransition::Route route{UITransition::Page::Home};

        bool operator==(OverviewNavigationIntent const&) const = default;

        static OverviewNavigationIntent ForDisplay(std::wstring displayId)
        {
            return {OverviewElementKind::Display, UITransition::Route{UITransition::Page::Display, std::move(displayId)}};
        }

        static OverviewNavigationIntent ForSeam()
        {
            return {OverviewElementKind::Seam, UITransition::Route{UITransition::Page::Layout}};
        }

        static OverviewNavigationIntent ForHost(std::wstring hostId = {})
        {
            return {OverviewElementKind::Host, UITransition::Route{UITransition::Page::Peer, std::move(hostId)}};
        }

        static OverviewNavigationIntent ForAudioPath()
        {
            return {OverviewElementKind::AudioPath, UITransition::Route{UITransition::Page::Audio}};
        }

        static OverviewNavigationIntent ForTransfer(std::wstring transferId = {})
        {
            return {OverviewElementKind::Transfer, UITransition::Route{UITransition::Page::Files, std::move(transferId)}};
        }
    };

    struct OverviewScreenCard
    {
        std::wstring id;
        std::wstring name;
        bool online{false};
        bool sleeping{false};
        std::optional<int> brightness;
        bool isSelected{false};

        bool operator==(OverviewScreenCard const&) const = default;
    };

    struct DesktopOverviewProjection
    {
        std::vector<OverviewScreenCard> screens;
        std::wstring selectedScreenId;
        bool peerConnected{false};
        int activeTransferCount{0};
        int pausedTransferCount{0};
        int audioOutputCount{0};
        bool isSingleMachine{true};
        bool hasOfflineDisplays{false};
        bool isUnconfigured{false};

        bool operator==(DesktopOverviewProjection const&) const = default;

        static DesktopOverviewProjection FromSummary(
            UITransition::Summary const& summary,
            int activeTransfers = -1,
            int pausedTransfers = 0)
        {
            DesktopOverviewProjection proj{};
            proj.selectedScreenId = summary.selected;
            proj.peerConnected = summary.connected;
            proj.isSingleMachine = !summary.connected;
            proj.activeTransferCount = (activeTransfers >= 0) ? activeTransfers : (std::max)(0, summary.transfers);
            proj.pausedTransferCount = (std::max)(0, pausedTransfers);
            proj.audioOutputCount = (std::max)(0, summary.outputs);
            proj.screens.reserve(summary.screens.size());

            bool anyOnline = false;
            for (auto const& s : summary.screens)
            {
                if (s.online) anyOnline = true;
                else proj.hasOfflineDisplays = true;

                proj.screens.push_back(OverviewScreenCard{
                    s.id,
                    s.name,
                    s.online,
                    s.sleeping,
                    s.brightness,
                    !s.id.empty() && s.id == summary.selected
                });
            }
            proj.isUnconfigured = summary.screens.empty() && !summary.connected && !anyOnline;
            return proj;
        }

        static DesktopOverviewProjection FromSnapshot(TrayProtocol::Snapshot const& snap)
        {
            auto summary = UITransition::Project(snap);
            int active = 0;
            int paused = 0;
            int const tCount = (std::max)(0, (std::min)(snap.transferCount, TrayProtocol::MaxTransferSlots));
            for (int i = 0; i < tCount; ++i)
            {
                if (snap.transfers[i].phase == 1) ++active;
                else if (snap.transfers[i].phase == 5) ++paused;
            }
            return FromSummary(summary, active, paused);
        }

        // Read-only intent builders only; zero mutation or device-write methods exist on this type.
        OverviewNavigationIntent OpenDisplayIntent(std::wstring const& displayId) const
        {
            for (auto const& s : screens)
            {
                if (!s.id.empty() && s.id == displayId)
                {
                    return OverviewNavigationIntent::ForDisplay(s.id);
                }
            }
            return OverviewNavigationIntent::ForDisplay({});
        }

        OverviewNavigationIntent OpenSeamIntent() const { return OverviewNavigationIntent::ForSeam(); }
        OverviewNavigationIntent OpenHostIntent(std::wstring hostId = {}) const { return OverviewNavigationIntent::ForHost(std::move(hostId)); }
        OverviewNavigationIntent OpenAudioIntent() const { return OverviewNavigationIntent::ForAudioPath(); }
        OverviewNavigationIntent OpenTransferIntent(std::wstring transferId = {}) const { return OverviewNavigationIntent::ForTransfer(std::move(transferId)); }
    };

    // =========================================================================
    // 7. ThemeCenterSkeletonState & ResolvePreviewOverride (Shell-07)
    //    P5: liveSwitchingEnabled unlocked on P5 handshake (unless readOnlyLocked);
    //        registryWritePermitted is ALWAYS false in UI (TrayHost owns persistence).
    // =========================================================================

    inline constexpr std::wstring_view kThemeLiquidGlass = L"liquid-glass";
    inline constexpr std::wstring_view kThemeHybridNeumorphism = L"hybrid-neumorphism";
    inline constexpr std::wstring_view kDeferredApplyMessage = L"\u5F53\u524D\u64CD\u4F5C\u7ED3\u675F\u540E\u5E94\u7528"; // 当前操作结束后应用

    enum class ThemeItemStatus : uint8_t
    {
        Available = 0,
        Applied,
        Preparing,
        WaitingSafePoint,
        Unavailable,
        Failed
    };

    struct ThemePreviewState
    {
        bool isOpen{false};
        std::wstring themeId{kThemeLiquidGlass};
        std::wstring displayName{};
        std::wstring version{L"1.0.0"};
        UITheme::ResolvedMode mode{UITheme::ResolvedMode::Light};

        bool operator==(ThemePreviewState const&) const = default;
    };

    struct ThemePreviewOverride
    {
        std::wstring themeId{kThemeLiquidGlass};
        UITheme::AppearanceMode appearance{UITheme::AppearanceMode::System};
        bool isPreviewInjected{false};

        bool operator==(ThemePreviewOverride const&) const = default;
    };

    inline std::optional<std::wstring> ParseKnownThemeId(std::wstring_view raw)
    {
        if (raw == kThemeLiquidGlass) return std::wstring(kThemeLiquidGlass);
        if (raw == kThemeHybridNeumorphism) return std::wstring(kThemeHybridNeumorphism);
        return std::nullopt;
    }

    inline std::wstring DefaultDisplayNameForTheme(std::wstring_view themeId)
    {
        if (themeId == kThemeLiquidGlass) return L"\u6DB2\u6001\u73BB\u7483"; // 液态玻璃
        if (themeId == kThemeHybridNeumorphism) return L"\u6DF7\u5408\u65B0\u62DF\u6001"; // 混合新拟态
        return std::wstring(themeId);
    }

    inline std::optional<UITheme::AppearanceMode> ParseKnownAppearance(std::wstring_view raw) noexcept
    {
        if (raw == L"system") return UITheme::AppearanceMode::System;
        if (raw == L"light")  return UITheme::AppearanceMode::Light;
        if (raw == L"dark")   return UITheme::AppearanceMode::Dark;
        return std::nullopt;
    }

    inline ThemePreviewOverride ResolvePreviewOverride(
        std::wstring_view themeIdEnv,
        std::wstring_view appearanceEnv,
        UITransition::Policy const& policy)
    {
        ThemePreviewOverride result{};
        if (!policy.enabled)
        {
            return result;
        }

        if (auto parsedTheme = ParseKnownThemeId(themeIdEnv))
        {
            result.themeId = std::move(*parsedTheme);
            result.isPreviewInjected = true;
        }
        else if (policy.candidate)
        {
            result.themeId = std::wstring(kThemeHybridNeumorphism);
            result.isPreviewInjected = true;
        }

        if (auto parsedAppearance = ParseKnownAppearance(appearanceEnv))
        {
            result.appearance = *parsedAppearance;
            result.isPreviewInjected = true;
        }

        return result;
    }

    struct ThemeCenterSkeletonState
    {
        // Live theme switching is enabled ONLY after P5 protocol handshake and when not read-only locked.
        // UI NEVER writes the registry directly (registryWritePermitted stays false; TrayHost owns writes).
        bool liveSwitchingEnabled{false};
        bool registryWritePermitted{false};
        std::wstring activeThemeId{kThemeLiquidGlass};
        UITheme::AppearanceMode activeAppearance{UITheme::AppearanceMode::System};
        std::wstring previewThemeId{kThemeLiquidGlass};
        UITheme::AppearanceMode previewAppearance{UITheme::AppearanceMode::System};
        bool isPreviewInjected{false};
        ModuleVisibilityPrefs moduleVisibility{};
        std::array<std::wstring_view, 2> availableThemeIds{kThemeLiquidGlass, kThemeHybridNeumorphism};

        // P5 Shell-07 live theme center state
        ThemePreviewState previewState{};
        std::wstring pendingThemeId{};
        std::optional<UITheme::AppearanceMode> pendingAppearance{};
        bool isPreparing{false};
        bool isWaitingSafePoint{false};
        bool canCancelPending{false};
        std::wstring deferredMessage{};
        std::wstring lastError{};
        std::wstring retryThemeId{};
        std::wstring startupFallbackNotice{};
        bool canRestoreDefault{true};
        uint64_t announcementSequence{0};
        std::wstring announcementText{};
        uint64_t lastConfirmedSequence{0};

        static ThemeCenterSkeletonState Create(
            ThemePreviewOverride const& preview,
            ModuleVisibilityPrefs const& visibility = {},
            bool protocolSupportsLiveTheme = false,
            bool readOnlyLocked = false)
        {
            ThemeCenterSkeletonState state{};
            state.liveSwitchingEnabled = protocolSupportsLiveTheme && !readOnlyLocked;
            state.registryWritePermitted = false;
            state.activeThemeId = preview.themeId;
            state.activeAppearance = preview.appearance;
            state.previewThemeId = preview.themeId;
            state.previewAppearance = preview.appearance;
            state.previewState = ThemePreviewState{
                false,
                preview.themeId,
                DefaultDisplayNameForTheme(preview.themeId),
                L"1.0.0",
                UITheme::ResolvedMode::Light
            };
            state.isPreviewInjected = preview.isPreviewInjected;
            state.moduleVisibility = visibility;
            state.RefreshCanRestoreDefault();
            return state;
        }

        void RefreshCanRestoreDefault() noexcept
        {
            canRestoreDefault = !startupFallbackNotice.empty()
                || activeThemeId != kThemeLiquidGlass
                || activeAppearance != UITheme::AppearanceMode::System;
        }

        void SetStartupFallbackNotice(std::wstring notice)
        {
            startupFallbackNotice = std::move(notice);
            RefreshCanRestoreDefault();
        }

        void SetLiveSwitchingHandshake(bool protocolSupported, bool readOnlyLocked = false) noexcept
        {
            liveSwitchingEnabled = protocolSupported && !readOnlyLocked;
            registryWritePermitted = false;
        }

        // In-memory preview only (never writes to registry / config).
        bool SetPreviewTheme(std::wstring_view themeId)
        {
            auto parsed = ParseKnownThemeId(themeId);
            if (!parsed) return false;
            previewThemeId = *parsed;
            previewState.themeId = *parsed;
            previewState.displayName = DefaultDisplayNameForTheme(*parsed);
            return true;
        }

        void SetPreviewAppearance(UITheme::AppearanceMode mode) noexcept
        {
            previewAppearance = mode;
            if (mode == UITheme::AppearanceMode::Dark)
            {
                previewState.mode = UITheme::ResolvedMode::Dark;
            }
            else if (mode == UITheme::AppearanceMode::Light)
            {
                previewState.mode = UITheme::ResolvedMode::Light;
            }
        }

        bool OpenPreview(
            std::wstring_view themeId,
            UITheme::ResolvedMode mode = UITheme::ResolvedMode::Light,
            std::wstring displayName = {},
            std::wstring version = L"1.0.0")
        {
            auto parsed = ParseKnownThemeId(themeId);
            if (!parsed) return false;
            previewThemeId = *parsed;
            previewState.isOpen = true;
            previewState.themeId = *parsed;
            previewState.displayName = displayName.empty() ? DefaultDisplayNameForTheme(*parsed) : std::move(displayName);
            previewState.version = version.empty() ? L"1.0.0" : std::move(version);
            previewState.mode = mode;
            return true;
        }

        void SetPreviewMode(UITheme::ResolvedMode mode) noexcept
        {
            previewState.mode = mode;
        }

        void ClosePreview()
        {
            previewState.isOpen = false;
            previewThemeId = activeThemeId;
            previewAppearance = activeAppearance;
            previewState.themeId = activeThemeId;
            previewState.displayName = DefaultDisplayNameForTheme(activeThemeId);
        }

        void CancelPreview()
        {
            ClosePreview();
        }

        // Legacy 0-arg compatibility check (always false when liveSwitchingEnabled is false).
        bool RequestApplyTheme() const noexcept
        {
            return liveSwitchingEnabled && previewThemeId != activeThemeId;
        }

        // P5 live apply request: no extra confirmation dialog; clicking identical active theme+mode is a no-op.
        // Never performs direct registry writes (registryWritePermitted remains false).
        bool RequestApplyTheme(
            std::wstring_view themeId,
            std::optional<UITheme::AppearanceMode> appearance = std::nullopt)
        {
            if (!liveSwitchingEnabled) return false;
            auto parsed = ParseKnownThemeId(themeId);
            if (!parsed) return false;

            UITheme::AppearanceMode const targetAppearance = appearance.value_or(activeAppearance);
            bool const isIdenticalActive = (*parsed == activeThemeId && targetAppearance == activeAppearance);
            bool const allowFallbackRestore = !startupFallbackNotice.empty()
                && *parsed == kThemeLiquidGlass
                && targetAppearance == UITheme::AppearanceMode::System;
            if (!isPreparing && !isWaitingSafePoint && isIdenticalActive && !allowFallbackRestore)
            {
                return false; // No-op when selecting already-active identical theme + appearance
            }

            pendingThemeId = *parsed;
            pendingAppearance = targetAppearance;
            isPreparing = true;
            isWaitingSafePoint = false;
            canCancelPending = true;
            deferredMessage.clear();
            lastError.clear();
            retryThemeId.clear();
            return true;
        }

        bool RequestApplyFromPreview()
        {
            if (!previewState.isOpen) return false;
            // Preserves user's current activeAppearance (THEME.md §7).
            bool accepted = RequestApplyTheme(previewState.themeId, activeAppearance);
            if (accepted)
            {
                previewState.isOpen = false;
            }
            return accepted;
        }

        bool RequestRestoreDefault()
        {
            RefreshCanRestoreDefault();
            if (!liveSwitchingEnabled || !canRestoreDefault) return false;
            return RequestApplyTheme(kThemeLiquidGlass, UITheme::AppearanceMode::System);
        }

        void MarkWaitingSafePoint()
        {
            if (!isPreparing && pendingThemeId.empty()) return;
            isWaitingSafePoint = true;
            canCancelPending = true;
            deferredMessage = std::wstring(kDeferredApplyMessage);
        }

        // Only announces once per confirmed & persisted switch sequence (TH12).
        void OnSwitchConfirmed(
            uint64_t sequence,
            std::wstring_view themeId,
            UITheme::AppearanceMode appearance,
            bool persisted)
        {
            activeThemeId = std::wstring(themeId);
            activeAppearance = appearance;
            pendingThemeId.clear();
            pendingAppearance.reset();
            isPreparing = false;
            isWaitingSafePoint = false;
            canCancelPending = false;
            deferredMessage.clear();
            lastError.clear();
            retryThemeId.clear();

            if (!previewState.isOpen)
            {
                previewThemeId = activeThemeId;
                previewAppearance = activeAppearance;
                previewState.themeId = activeThemeId;
                previewState.displayName = DefaultDisplayNameForTheme(activeThemeId);
            }

            if (persisted)
            {
                startupFallbackNotice.clear();
            }
            RefreshCanRestoreDefault();

            if (persisted && sequence > lastConfirmedSequence)
            {
                lastConfirmedSequence = sequence;
                ++announcementSequence;
                announcementText = L"\u5DF2\u5E94\u7528\u4E3B\u9898\uFF1A" + DefaultDisplayNameForTheme(activeThemeId);
            }
        }

        // Sync authoritative state from host without spurious "applied" announcements.
        void OnAuthoritativeSync(
            uint64_t sequence,
            std::wstring_view themeId,
            UITheme::AppearanceMode appearance,
            bool liveAllowed,
            bool readOnlyLocked = false)
        {
            liveSwitchingEnabled = liveAllowed && !readOnlyLocked;
            registryWritePermitted = false;
            activeThemeId = std::wstring(themeId);
            activeAppearance = appearance;
            if (sequence > lastConfirmedSequence)
            {
                lastConfirmedSequence = sequence;
            }
            pendingThemeId.clear();
            pendingAppearance.reset();
            isPreparing = false;
            isWaitingSafePoint = false;
            canCancelPending = false;
            deferredMessage.clear();
            if (!previewState.isOpen)
            {
                previewThemeId = activeThemeId;
                previewAppearance = activeAppearance;
                previewState.themeId = activeThemeId;
                previewState.displayName = DefaultDisplayNameForTheme(activeThemeId);
            }
            RefreshCanRestoreDefault();
        }

        // Cancellation clears pending state and NEVER emits an "applied" announcement (TH12).
        bool CancelPendingSwitch()
        {
            if (!canCancelPending && !isPreparing && !isWaitingSafePoint && pendingThemeId.empty())
            {
                return false;
            }
            pendingThemeId.clear();
            pendingAppearance.reset();
            isPreparing = false;
            isWaitingSafePoint = false;
            canCancelPending = false;
            deferredMessage.clear();
            return true;
        }

        // Failure keeps active intact, records retryable target & error message, and NEVER announces applied.
        void OnSwitchFailed(std::wstring_view failedThemeId, std::wstring errorText)
        {
            pendingThemeId.clear();
            pendingAppearance.reset();
            isPreparing = false;
            isWaitingSafePoint = false;
            canCancelPending = false;
            deferredMessage.clear();
            lastError = std::move(errorText);
            retryThemeId = std::wstring(failedThemeId);
        }

        bool RetryLastFailed()
        {
            if (!liveSwitchingEnabled || retryThemeId.empty()) return false;
            std::wstring target = retryThemeId;
            return RequestApplyTheme(target, activeAppearance);
        }

        ThemeItemStatus StatusForTheme(std::wstring_view themeId) const noexcept
        {
            if (themeId != kThemeLiquidGlass && themeId != kThemeHybridNeumorphism)
            {
                return ThemeItemStatus::Unavailable;
            }
            if (isWaitingSafePoint && pendingThemeId == themeId)
            {
                return ThemeItemStatus::WaitingSafePoint;
            }
            if (isPreparing && pendingThemeId == themeId)
            {
                return ThemeItemStatus::Preparing;
            }
            if (!lastError.empty() && retryThemeId == themeId)
            {
                return ThemeItemStatus::Failed;
            }
            if (activeThemeId == themeId)
            {
                return ThemeItemStatus::Applied;
            }
            return ThemeItemStatus::Available;
        }
    };

    // =========================================================================
    // 8. BrightnessFlowController
    //    (Display-01 + Display-02 + Base-06 + COMPONENTS.md §4.2 Hotplug Identity Lock)
    // =========================================================================

    enum class DragEndReason : uint8_t
    {
        None = 0,
        PointerReleased,
        KeyboardCommitted,
        CaptureLost,
        Cancelled,
        TargetUnavailable,
        TargetReplaced
    };

    struct BrightnessWriteCommand
    {
        std::wstring targetId;
        int value{0};
        uint64_t revision{0};
        bool isPreview{false};

        bool operator==(BrightnessWriteCommand const&) const = default;
    };

    class BrightnessFlowController
    {
    public:
        static UITheme::RangeAvailability ResolveAvailability(
            std::wstring const& targetId,
            UITransition::Summary const& summary) noexcept
        {
            auto const* screen = summary.Target(targetId);
            if (!screen || !screen->online || screen->sleeping)
            {
                return UITheme::RangeAvailability::Unsupported;
            }
            if (!screen->brightness.has_value())
            {
                return UITheme::RangeAvailability::Unknown;
            }
            return UITheme::RangeAvailability::Available;
        }

        bool BeginDrag(
            std::wstring const& targetId,
            UITransition::Summary const& summary,
            uint64_t revision)
        {
            auto const* screen = summary.Target(targetId);
            if (!screen || !screen->online || screen->sleeping || !screen->brightness.has_value() ||
                summary.selected != screen->id)
            {
                return false;
            }

            dragging_ = true;
            activeTargetId_ = screen->id;
            lockedTargetId_ = screen->id;
            lockedRevision_ = revision;
            currentRevision_ = revision;
            minValue_ = UITransition::MinimumBrightness(screen->id);
            maxValue_ = 100;
            availability_ = UITheme::RangeAvailability::Available;
            confirmedValue_ = *screen->brightness;
            draftValue_ = *screen->brightness;
            lastEndReason_ = DragEndReason::None;
            return true;
        }

        std::optional<BrightnessWriteCommand> Preview(int value, UITransition::Summary const& summary)
        {
            if (!dragging_ || !lockedTargetId_.has_value()) return std::nullopt;

            auto const* screen = summary.Target(*lockedTargetId_);
            if (!screen)
            {
                CancelDrag(DragEndReason::TargetReplaced);
                return std::nullopt;
            }
            if (!screen->online || screen->sleeping || !screen->brightness.has_value() ||
                summary.selected != screen->id)
            {
                CancelDrag(DragEndReason::TargetUnavailable);
                return std::nullopt;
            }

            int const clamped = Clamp(value);
            draftValue_ = clamped;
            return BrightnessWriteCommand{*lockedTargetId_, clamped, currentRevision_, true};
        }

        // Returns true if an active drag lock was interrupted/cancelled due to unplug,
        // offline, sleeping, selection mismatch, or same-name replacement.
        bool HandleSummaryUpdate(UITransition::Summary const& newSummary, uint64_t revision)
        {
            currentRevision_ = revision;

            if (dragging_ && lockedTargetId_.has_value())
            {
                auto const* screen = newSummary.Target(*lockedTargetId_);
                if (!screen)
                {
                    // Target ID disappeared (even if another display with identical name took its slot).
                    dragging_ = false;
                    lockedTargetId_.reset();
                    draftValue_.reset();
                    lastEndReason_ = DragEndReason::TargetReplaced;
                    availability_ = UITheme::RangeAvailability::Unsupported;
                    confirmedValue_.reset();
                    return true;
                }
                if (!screen->online || screen->sleeping || !screen->brightness.has_value() ||
                    newSummary.selected != screen->id)
                {
                    dragging_ = false;
                    lockedTargetId_.reset();
                    draftValue_.reset();
                    lastEndReason_ = DragEndReason::TargetUnavailable;
                    availability_ = (!screen->online || screen->sleeping)
                        ? UITheme::RangeAvailability::Unsupported
                        : UITheme::RangeAvailability::Unknown;
                    confirmedValue_ = screen->brightness;
                    return true;
                }

                // Target remains valid & locked: keep draftValue_ untouched (ignore readback jitter).
                confirmedValue_ = *screen->brightness;
                return false;
            }

            // Idle sync (including rediscovery of previously unplugged display -> reload fresh snapshot value).
            std::wstring const syncId = !newSummary.selected.empty() ? newSummary.selected : activeTargetId_;
            auto const* screen = newSummary.Target(syncId);
            if (!screen)
            {
                activeTargetId_ = newSummary.selected;
                availability_ = UITheme::RangeAvailability::Unsupported;
                confirmedValue_.reset();
                draftValue_.reset();
                return false;
            }

            activeTargetId_ = screen->id;
            minValue_ = UITransition::MinimumBrightness(screen->id);
            maxValue_ = 100;
            draftValue_.reset();

            if (!screen->online || screen->sleeping)
            {
                availability_ = UITheme::RangeAvailability::Unsupported;
                confirmedValue_ = screen->brightness;
            }
            else if (!screen->brightness.has_value())
            {
                availability_ = UITheme::RangeAvailability::Unknown;
                confirmedValue_.reset();
            }
            else
            {
                availability_ = UITheme::RangeAvailability::Available;
                confirmedValue_ = *screen->brightness;
            }
            return false;
        }

        std::optional<BrightnessWriteCommand> Commit(
            int value,
            DragEndReason reason,
            UITransition::Summary const& summary)
        {
            if (!dragging_ || !lockedTargetId_.has_value()) return std::nullopt;

            std::wstring const targetId = *lockedTargetId_;
            dragging_ = false;
            lockedTargetId_.reset();
            draftValue_.reset();
            lastEndReason_ = reason;

            if (reason != DragEndReason::PointerReleased && reason != DragEndReason::KeyboardCommitted)
            {
                if (reason == DragEndReason::TargetReplaced || reason == DragEndReason::TargetUnavailable)
                {
                    availability_ = UITheme::RangeAvailability::Unsupported;
                    confirmedValue_.reset();
                }
                return std::nullopt;
            }

            auto const* screen = summary.Target(targetId);
            if (!screen)
            {
                lastEndReason_ = DragEndReason::TargetReplaced;
                availability_ = UITheme::RangeAvailability::Unsupported;
                confirmedValue_.reset();
                return std::nullopt;
            }
            if (!screen->online || screen->sleeping || !screen->brightness.has_value() ||
                summary.selected != screen->id)
            {
                lastEndReason_ = DragEndReason::TargetUnavailable;
                availability_ = (!screen->online || screen->sleeping)
                    ? UITheme::RangeAvailability::Unsupported
                    : UITheme::RangeAvailability::Unknown;
                confirmedValue_ = screen->brightness;
                return std::nullopt;
            }

            int const clamped = Clamp(value);
            return BrightnessWriteCommand{targetId, clamped, currentRevision_, false};
        }

        bool CancelDrag(DragEndReason reason) noexcept
        {
            if (!dragging_) return false;
            dragging_ = false;
            lockedTargetId_.reset();
            draftValue_.reset();
            lastEndReason_ = reason;
            if (reason == DragEndReason::TargetReplaced || reason == DragEndReason::TargetUnavailable)
            {
                availability_ = UITheme::RangeAvailability::Unsupported;
                confirmedValue_.reset();
            }
            return true;
        }

        bool ShouldIgnoreReadback(std::wstring_view id) const noexcept
        {
            return dragging_ && lockedTargetId_.has_value() && *lockedTargetId_ == id;
        }

        std::optional<int> DisplayValue() const noexcept
        {
            if (availability_ == UITheme::RangeAvailability::Unsupported) return std::nullopt;
            if (dragging_ && draftValue_.has_value()) return draftValue_;
            if (availability_ == UITheme::RangeAvailability::Unknown) return std::nullopt;
            return confirmedValue_;
        }

        constexpr UITheme::RangeAvailability Availability() const noexcept { return availability_; }
        std::optional<int> ConfirmedValue() const noexcept { return confirmedValue_; }
        std::optional<int> DraftValue() const noexcept { return draftValue_; }
        std::optional<std::wstring> const& LockedTargetId() const noexcept { return lockedTargetId_; }
        std::wstring const& ActiveTargetId() const noexcept { return activeTargetId_; }
        constexpr bool IsDragging() const noexcept { return dragging_; }
        constexpr DragEndReason LastEndReason() const noexcept { return lastEndReason_; }
        constexpr int MinValue() const noexcept { return minValue_; }
        constexpr int MaxValue() const noexcept { return maxValue_; }
        constexpr uint64_t LockedRevision() const noexcept { return lockedRevision_; }
        constexpr uint64_t CurrentRevision() const noexcept { return currentRevision_; }

        // Standard slider wheel step (COMPONENTS.md §4.3): normal 2, Shift 1.
        static constexpr int WheelStep(bool shiftHeld) noexcept
        {
            return shiftHeld ? 1 : 2;
        }

    private:
        int Clamp(int value) const noexcept
        {
            return (std::max)(minValue_, (std::min)(maxValue_, value));
        }

        std::wstring activeTargetId_{};
        std::optional<std::wstring> lockedTargetId_{};
        uint64_t lockedRevision_{0};
        uint64_t currentRevision_{0};
        UITheme::RangeAvailability availability_{UITheme::RangeAvailability::Unknown};
        int minValue_{1};
        int maxValue_{100};
        std::optional<int> confirmedValue_{};
        std::optional<int> draftValue_{};
        bool dragging_{false};
        DragEndReason lastEndReason_{DragEndReason::None};
    };

    // =========================================================================
    // 9. EscPriorityResolver (INTERACTION.md §3.2)
    // =========================================================================

    enum class EscPlatform : uint8_t
    {
        Windows = 0,
        MacOS = 1
    };

    enum class EscAction : uint8_t
    {
        None = 0,
        ExitCalibrationKeepCommitted,  // Priority 1
        DeferToNativePopupOrIme,       // Priority 2
        CancelHotkeyRecording,         // Priority 3
        CancelInAppTransientOperation, // Priority 4 (in-app confirm, drag, inline edit)
        CloseThemePreview,             // Priority 5 (Shell-07 isolated preview)
        CancelPendingThemeSwitch,      // Priority 6 (Shell-07 pending theme switch)
        DismissQuickPanelOrContextMenu,// Priority 7
        HideControlCenter              // Priority 8 (Windows only; never quits app)
    };

    struct EscContext
    {
        bool calibrationActive{false};
        bool systemDialogOrMenuOrImeActive{false};
        bool hotkeyRecordingActive{false};
        bool inAppTransientActive{false}; // in-app confirm, drag, or inline edit
        bool quickPanelOrContextMenuOpen{false};
        bool controlCenterOpen{false};
        EscPlatform platform{EscPlatform::Windows};
        bool hasOpenThemePreview{false};
        bool hasPendingThemeSwitch{false};
    };

    struct EscPriorityResolver
    {
        static constexpr EscAction Resolve(EscContext const& ctx) noexcept
        {
            if (ctx.calibrationActive)             return EscAction::ExitCalibrationKeepCommitted;
            if (ctx.systemDialogOrMenuOrImeActive) return EscAction::DeferToNativePopupOrIme;
            if (ctx.hotkeyRecordingActive)         return EscAction::CancelHotkeyRecording;
            if (ctx.inAppTransientActive)          return EscAction::CancelInAppTransientOperation;
            if (ctx.hasOpenThemePreview)           return EscAction::CloseThemePreview;
            if (ctx.hasPendingThemeSwitch)         return EscAction::CancelPendingThemeSwitch;
            if (ctx.quickPanelOrContextMenuOpen)   return EscAction::DismissQuickPanelOrContextMenu;
            if (ctx.controlCenterOpen && ctx.platform == EscPlatform::Windows)
            {
                return EscAction::HideControlCenter;
            }
            return EscAction::None;
        }
    };
} // namespace UIP3Shell
