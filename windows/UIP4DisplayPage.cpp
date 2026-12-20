#include "pch.h"
#include "UIP4DisplayPage.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include "Adb.h"
#include "BleClient.h"
#include "BleProtocol.h"
#include "Config.h"
#include "DdcProtocol.h"
#include "Device.h"
#include "LanScanner.h"
#include "SystemDisplay.h"
#include "UIP4AudioSettingsModel.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace
{
    namespace P4 = UIP4DisplayLayout;
    namespace TP = TrayProtocol;

    using UiDispatcherQueue = winrt::Microsoft::UI::Dispatching::DispatcherQueue;
    using UiDispatcherQueueTimer = winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer;
    using SteadyClock = std::chrono::steady_clock;

    enum class TextRole : int
    {
        Body = 0,
        Caption = 1,
        Emphasis = 2,
        Error = 3,
        Warning = 4
    };

    bool StartsWithW(std::wstring const& text, std::wstring_view prefix) noexcept
    {
        return std::wstring_view(text).starts_with(prefix);
    }

    std::wstring TierLabel(TP::DisplayControlTier tier)
    {
        switch (tier)
        {
        case TP::DisplayControlTier::Tier0BuiltinWmi:     return L"内置屏 WMI 亮度";
        case TP::DisplayControlTier::Tier1Smart:          return L"智能显示器（蓝牙 / ADB）";
        case TP::DisplayControlTier::Tier2Ddc:            return L"DDC/CI 硬件控制";
        case TP::DisplayControlTier::Tier3SoftwareGamma:  return L"软件 Gamma 调光";
        case TP::DisplayControlTier::Tier4AlphaOverlay:   return L"Alpha 遮罩调光";
        }
        return L"未知";
    }

    std::wstring ChannelLabel(TP::TransportChannel channel)
    {
        switch (channel)
        {
        case TP::TransportChannel::None:          return L"无活动通道";
        case TP::TransportChannel::Bluetooth:     return L"蓝牙";
        case TP::TransportChannel::Adb:           return L"无线 ADB";
        case TP::TransportChannel::Ddc:           return L"DDC/CI";
        case TP::TransportChannel::SoftwareGamma: return L"软件 Gamma";
        case TP::TransportChannel::BuiltinWmi:    return L"内置屏 WMI";
        case TP::TransportChannel::AlphaOverlay:  return L"Alpha 遮罩";
        }
        return L"未知";
    }

    std::wstring SupportLabel(P4::CapabilitySupport support)
    {
        switch (support)
        {
        case P4::CapabilitySupport::Supported:   return L"已支持";
        case P4::CapabilitySupport::Unsupported: return L"不支持";
        case P4::CapabilitySupport::Unknown:     return L"未知";
        }
        return L"未知";
    }

    std::wstring OffReasonText(P4::DisplayOffReason reason)
    {
        switch (reason)
        {
        case P4::DisplayOffReason::SoftDisconnected:
            return L"已软断开：显示器已从系统拓扑暂时移除，可随时恢复";
        case P4::DisplayOffReason::ZeroBrightness:
            return L"亮度为零或软熄屏：屏幕仍在拓扑内，唤醒或调高亮度即可";
        case P4::DisplayOffReason::InputSwitched:
            return L"输入已切走或被异机占用：本机暂不能控制该屏";
        case P4::DisplayOffReason::None:
            break;
        }
        return L"显示正常";
    }

    std::wstring BindingActionLabel(P4::BindingActionKind action)
    {
        switch (action)
        {
        case P4::BindingActionKind::Bind:     return L"绑定";
        case P4::BindingActionKind::Swap:     return L"互换";
        case P4::BindingActionKind::Transfer: return L"转移";
        case P4::BindingActionKind::Unbind:   return L"解除绑定";
        }
        return L"绑定";
    }

    std::wstring HostOsLabel(int hostOs)
    {
        if (hostOs == 1) return L"Mac";
        if (hostOs == 2) return L"Windows";
        return L"未占用";
    }

    std::wstring HexByte(unsigned value)
    {
        static constexpr wchar_t kDigits[] = L"0123456789ABCDEF";
        std::wstring out = L"0x";
        bool started = false;
        for (int shift = 12; shift >= 0; shift -= 4)
        {
            unsigned const nibble = (value >> static_cast<unsigned>(shift)) & 0xFu;
            if (nibble != 0 || started || shift <= 4)
            {
                started = true;
                out.push_back(kDigits[nibble]);
            }
        }
        return out;
    }

    // Owned UIBase widget handles for one rebuilt subtree (kept alive while rendered).
    struct Handles
    {
        std::vector<UIBase::Base02Button> buttons;
        std::vector<UIBase::Base03SettingsRow> rows;
        std::vector<UIBase::Base04ToggleControl> toggles;
        std::vector<UIBase::Base05OptionGroup> options;
        std::vector<UIBase::Base07EditField> fields;
        std::vector<UIBase::Base09StatusReadout> readouts;
        std::vector<UIBase::Base10InlineNotice> notices;
        std::vector<UIBase::Base11ProgressIndicator> progress;
        std::vector<UIBase::Base12ConfirmTrigger> confirms;

        void Clear()
        {
            buttons.clear();
            rows.clear();
            toggles.clear();
            options.clear();
            fields.clear();
            readouts.clear();
            notices.clear();
            progress.clear();
            confirms.clear();
        }
    };

    // One dynamically rebuilt section: host panel + signature + owned handles.
    struct DynSection
    {
        StackPanel host{ nullptr };
        std::wstring sig;
        Handles h;

        void Reset()
        {
            if (host) host.Children().Clear();
            h.Clear();
        }
    };

    struct AdbRuntime
    {
        enum class State : int { Unverified = 0, Connecting, Connected, Failed };
        State state{ State::Unverified };
        int latencyMs{ -1 };
        std::wstring message;
    };

    struct NoticeText
    {
        UIBase::Base10NoticeKind kind{ UIBase::Base10NoticeKind::Empty };
        std::wstring title;
        std::wstring reason;

        bool empty() const noexcept { return title.empty() && reason.empty(); }
        void clear() { title.clear(); reason.clear(); }
    };
}

struct UIP4DisplayPage::Impl
{
    // ------------------------------------------------------------------
    // Injected collaborators
    // ------------------------------------------------------------------
    TP::Snapshot const& state;
    UIP3ThemeRuntime& theme;
    UIP3Shell::ControlCenterNavState& nav;
    UIP3Shell::BrightnessFlowController& flow;
    UIP4DisplayPage::Callbacks cb;
    std::shared_ptr<bool> aliveFlag;
    StackPanel root{ nullptr };
    UiDispatcherQueue dq{ nullptr };

    // ------------------------------------------------------------------
    // Cached presentation state
    // ------------------------------------------------------------------
    UITransition::Summary summary{};
    uint64_t revision{ 0 };
    bool hasSummary{ false };
    bool refreshPending{ false };
    bool torndown{ false };
    std::wstring hotplugNoticeText;
    P4::DisplayAdjustmentProjection proj{};
    std::wstring monitorSigCache;

    // config / identity model (UI-process reads of Config + SystemDisplay)
    std::vector<Config::MonitorProfile> profiles;
    std::vector<SystemDisplay::DisplayInfo> displays;
    SystemDisplay::DisplayIdentityMapper::Mapping mapping{};
    bool modelDirty{ true };

    // ------------------------------------------------------------------
    // Static widgets (built once)
    // ------------------------------------------------------------------
    std::vector<std::pair<TextBlock, TextRole>> staticTexts;
    std::vector<UIBase::Base01Group> groups;

    UIBase::Base01Group groupSelector;
    UIBase::Base01Group groupAdjust;
    UIBase::Base01Group groupPicture;
    UIBase::Base01Group groupInput;
    UIBase::Base01Group groupRecovery;
    UIBase::Base01Group groupDirectory;
    UIBase::Base01Group groupBinding;
    UIBase::Base01Group groupAdb;
    UIBase::Base01Group groupBle;
    UIBase::Base01Group groupCaps;
    UIBase::Base01Group groupPorts;
    UIBase::Base01Group groupCompat;

    // Display-01 selector
    Border selectorHost{ nullptr };
    std::optional<UIBase::Base05OptionGroup> selector;
    std::optional<UIBase::Base10InlineNotice> selectorEmptyNotice;
    std::wstring lastSelectorSig;
    UIBase::Base09StatusReadout tierReadout;
    UIBase::Base09StatusReadout statusReadout;

    // Display-02 adjustments
    UIBase::Base06RangeSliderControl brightnessSlider;
    UIBase::Base06RangeSliderControl builtinSlider;
    UIBase::Base06RangeSliderControl contrastSlider;
    UIBase::Base06RangeSliderControl volumeSlider;
    StackPanel builtinCard{ nullptr };
    StackPanel contrastCard{ nullptr };
    StackPanel volumeCard{ nullptr };
    TextBlock brightnessLabel{ nullptr };
    TextBlock builtinLabel{ nullptr };
    Border brightnessNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> brightnessNotice;
    std::wstring lastBrightnessNoticeSig;
    std::optional<UIBase::Base02Button> muteButton;
    std::wstring contrastDragTarget;
    std::wstring volumeDragTarget;
    bool contrastDragging{ false };
    bool volumeDragging{ false };
    bool builtinDragging{ false };

    // Display-03 picture
    DynSection pictureDyn;

    // Display-04 input
    DynSection inputDyn;
    std::optional<UIBase::Base04ToggleControl> syncToggle;
    P4::SmartInputState smartInput;
    StackPanel syncRow{ nullptr };
    SteadyClock::time_point smartPendingSince{};
    bool syncTogglePending{ false };
    bool syncTogglePendingValue{ false };
    SteadyClock::time_point syncTogglePendingSince{};
    int pendingDdcPortIndex{ -1 };
    int syncTargetParam{ -1 };
    std::wstring lastInputSelectedId;

    // Display-05 recovery
    DynSection recoveryDyn;
    P4::DisplayPowerRecoveryState power;

    // Display-06 directory / binding
    UIBase::Base02Button identifyAllBtn;
    UIBase::Base02Button lanScanBtn;
    UIBase::Base02Button refreshBtn;
    UIBase::Base11ProgressIndicator lanProgress;
    StackPanel lanProgressHost{ nullptr };
    DynSection dirDyn;
    bool dirRebuildDeferred{ false };
    std::wstring renameKey;           // stableKey of the row being renamed (or "profile:<id>")
    std::wstring renameDraft;
    std::wstring deleteKey;           // same keying as renameKey
    std::wstring deleteTyped;
    UIBase::Base07EditField manualNameField;
    UIBase::Base07EditField manualIpField;
    UIBase::Base02Button manualAddBtn;
    std::wstring manualNameDraft;
    std::wstring manualIpDraft;
    bool lanScanning{ false };
    std::vector<std::string> unassignedIps;
    std::unordered_set<std::string> lanDiscovered;
    std::wstring lanMessage;
    DynSection bindDyn;
    std::wstring bindSourceKey;
    NoticeText bindNotice;

    // Display-07 / Display-08 connection
    std::string editProfileOverride;      // set from an offline directory row
    std::string draftsLoadedFor;
    bool draftsLoaded{ false };
    P4::AdbDraftValidator adbDraft;
    P4::BlePairingGuard bleGuard;
    std::unordered_map<std::string, AdbRuntime> adbRuntime;
    std::optional<UIBase::Base04ToggleControl> adbToggle;
    UIBase::Base07EditField adbField;
    UIBase::Base02Button adbSaveBtn;
    UIBase::Base02Button adbConnectBtn;
    UIBase::Base11ProgressIndicator adbProgress;
    UIBase::Base09StatusReadout adbReadout;
    Border adbNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> adbNotice;
    DynSection ipPoolDyn;

    std::optional<UIBase::Base04ToggleControl> bleToggle;
    UIBase::Base07EditField bleIdField;
    UIBase::Base07EditField bleAddrField;
    UIBase::Base07EditField bleTokenField;
    UIBase::Base02Button bleDeployBtn;
    UIBase::Base02Button bleSaveBtn;
    UIBase::Base02Button bleScanBtn;
    UIBase::Base11ProgressIndicator bleProgress;
    UIBase::Base09StatusReadout blePreview;
    Border bleNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> bleNotice;
    DynSection bleDevicesDyn;
    DynSection bleAuthDyn;
    std::unique_ptr<BleManager> bleScanner;
    bool bleScanning{ false };
    bool bleDeploying{ false };
    std::vector<BleProtocol::DiscoveredBleDevice> bleDevices;
    std::wstring bleScanStatus;
    std::wstring bleDeployDetail;
    std::wstring bleTokenDraft;
    std::wstring bleIdDraft;
    std::wstring bleAddrDraft;
    std::wstring lastAuthRepairSig;

    // Display-09 capabilities
    P4::CapabilityProbeState probeState;
    SteadyClock::time_point probeSince{};
    DynSection capsDyn;
    std::optional<UIBase::Base04ToggleControl> alphaToggle;
    UIBase::Base11ProgressIndicator probeProgress;
    UIBase::Base02Button reprobeBtn;
    StackPanel capsStaticHost{ nullptr };
    bool alphaTogglePending{ false };
    bool alphaTogglePendingValue{ false };
    SteadyClock::time_point alphaTogglePendingSince{};

    // Display-10 ports + safe port learning
    P4::SafePortLearningController safePort;
    bool portLearningSafePointHeld{ false };
    bool confirmDialogSafePointHeld{ false };

    void SyncDisplaySafePoints(bool forceClear = false)
    {
        bool const portActive = !forceClear && SafePortInFlight();
        if (portLearningSafePointHeld != portActive)
        {
            portLearningSafePointHeld = portActive;
            if (portActive) theme.BeginInteraction("display.port.learning");
            else theme.EndInteraction("display.port.learning");
        }
        bool const confirmActive = !forceClear && (!deleteKey.empty() || !bindSourceKey.empty());
        if (confirmDialogSafePointHeld != confirmActive)
        {
            confirmDialogSafePointHeld = confirmActive;
            if (confirmActive) theme.BeginInteraction("display.confirm.dialog");
            else theme.EndInteraction("display.confirm.dialog");
        }
    }
    UIBase::Base07EditField portLabelField;
    UIBase::Base07EditField portCodeField;
    UIBase::Base02Button portAddBtn;
    UIBase::Base02Button portTrialBtn;
    std::wstring portLabelDraft;
    std::wstring portCodeDraft;
    DynSection portListDyn;
    DynSection wizardDyn;
    NoticeText portNotice;
    Border portNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> portNoticeW;
    std::wstring wizardSig;
    UiDispatcherQueueTimer ticker{ nullptr };
    winrt::event_token tickToken{};

    // Display-11 compat report
    P4::CompatReportState compat;
    UIBase::Base02Button compatCopyBtn;
    UIBase::Base02Button compatExportBtn;
    UIBase::Base09StatusReadout compatReadout;
    SteadyClock::time_point compatSince{};
    std::wstring compatFeedbackBaseline;

    Impl(
        TP::Snapshot const& stateIn,
        UIP3ThemeRuntime& themeIn,
        UIP3Shell::ControlCenterNavState& navIn,
        UIP3Shell::BrightnessFlowController& flowIn,
        UIP4DisplayPage::Callbacks cbIn,
        std::shared_ptr<bool> aliveIn,
        StackPanel rootIn)
        : state(stateIn)
        , theme(themeIn)
        , nav(navIn)
        , flow(flowIn)
        , cb(std::move(cbIn))
        , aliveFlag(std::move(aliveIn))
        , root(std::move(rootIn))
    {
        try
        {
            dq = UiDispatcherQueue::GetForCurrentThread();
        }
        catch (...)
        {
            dq = nullptr;
        }
        BuildUi();
    }

    ~Impl()
    {
        torndown = true;
        try
        {
            safePort.CancelTrial();
            SyncDisplaySafePoints(true);
            if (ticker)
            {
                ticker.Stop();
                if (tickToken.value)
                {
                    ticker.Tick(tickToken);
                    tickToken = {};
                }
                ticker = nullptr;
            }
            if (bleScanner)
            {
                bleScanner->OnDiscoveryUpdate = nullptr;
                bleScanner->OnCentralStateChange = nullptr;
                bleScanner->StopDiscovery();
                bleScanner.reset();
            }
            ReleaseAllSliderCaptures();
        }
        catch (...)
        {
        }
    }

    // ------------------------------------------------------------------
    // Generic helpers
    // ------------------------------------------------------------------
    UITheme::ThemeSnapshot const& Snap() const { return theme.Snapshot(); }

    double FontScale() const
    {
        double const s = Snap().environment.fontScale;
        return (std::isfinite(s) && s > 0.0) ? s : 1.0;
    }

    void StyleText(TextBlock const& tb, TextRole role) const
    {
        if (!tb) return;
        auto const& snap = Snap();
        switch (role)
        {
        case TextRole::Body:
            UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeBody, FontScale());
            tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            break;
        case TextRole::Caption:
            UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, FontScale());
            tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            break;
        case TextRole::Emphasis:
            UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeBody, FontScale());
            tb.FontWeight(UIThemeWin::ToFontWeight(600));
            tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            break;
        case TextRole::Error:
            UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, FontScale());
            tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.errorText")));
            break;
        case TextRole::Warning:
            UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, FontScale());
            tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.warningText")));
            break;
        }
    }

    // Creates a themed wrapping text block. staticText == true registers it for ApplyThemeVisuals().
    TextBlock MakeText(std::wstring const& text, TextRole role, bool staticText)
    {
        TextBlock tb;
        tb.Text(winrt::hstring(text));
        tb.TextWrapping(TextWrapping::Wrap);
        StyleText(tb, role);
        if (staticText) staticTexts.emplace_back(tb, role);
        return tb;
    }

    StackPanel MakeVStack(double spacing)
    {
        StackPanel sp;
        sp.Orientation(Orientation::Vertical);
        sp.Spacing(spacing);
        return sp;
    }

    StackPanel MakeHStack(double spacing)
    {
        StackPanel sp;
        sp.Orientation(Orientation::Horizontal);
        sp.Spacing(spacing);
        return sp;
    }

    UIBase::Base02Button MakeBtn(
        std::wstring const& label,
        UIBase::Base02Variant variant,
        std::function<void()> onClick,
        bool enabled = true,
        double minHeight = 30.0)
    {
        UIBase::Base02ButtonOptions o{};
        o.label = label;
        o.variant = variant;
        o.enabled = enabled;
        o.minHeight = minHeight;
        o.accessibleName = label;
        o.onClick = std::move(onClick);
        return UIBase::CreateBase02ActionButton(Snap(), std::move(o));
    }

    UIBase::Base07EditField MakeField(
        std::wstring const& label,
        std::wstring const& initial,
        std::wstring const& placeholder,
        std::wstring const& helper,
        bool isPassword,
        bool monospace,
        std::function<void(std::wstring const&)> onChanged,
        std::function<void(std::wstring const&)> onCommit,
        std::function<void()> onCancel)
    {
        UIBase::Base07EditFieldOptions o{};
        o.label = label;
        o.initialText = initial;
        o.placeholder = placeholder;
        o.helperText = helper;
        o.isPassword = isPassword;
        o.monospace = monospace;
        o.accessibleName = label;
        o.onTextChanged = std::move(onChanged);
        o.onCommit = std::move(onCommit);
        o.onCancel = std::move(onCancel);
        return UIBase::CreateBase07EditField(Snap(), std::move(o));
    }

    UIBase::Base10InlineNotice MakeNotice(
        UIBase::Base10NoticeKind kind,
        std::wstring const& title,
        std::wstring const& reason,
        std::wstring const& actionLabel = {},
        std::function<void()> onAction = {})
    {
        UIBase::Base10NoticeOptions o{};
        o.kind = kind;
        o.title = title;
        o.reason = reason;
        o.actionLabel = actionLabel;
        o.onAction = std::move(onAction);
        return UIBase::CreateBase10InlineNotice(Snap(), std::move(o));
    }

    UIBase::Base09StatusReadout MakeReadout(std::wstring const& label)
    {
        UIBase::Base09ReadoutOptions o{};
        o.label = label;
        o.value = L"—";
        return UIBase::CreateBase09StatusReadout(Snap(), std::move(o));
    }

    UIBase::Base09StatusReadout MakeReadoutValue(
        std::wstring const& label,
        std::wstring const& value,
        std::wstring const& reason,
        UIBase::Base09Credibility credibility,
        UITheme::SemanticTone tone)
    {
        UIBase::Base09ReadoutOptions o{};
        o.label = label;
        o.value = value;
        o.reason = reason;
        o.credibility = credibility;
        o.tone = tone;
        return UIBase::CreateBase09StatusReadout(Snap(), std::move(o));
    }

    UIBase::Base11ProgressIndicator MakeProgress(std::wstring const& label)
    {
        UIBase::Base11ProgressOptions o{};
        o.stage = UIBase::Base11Stage::Indeterminate;
        o.label = label;
        return UIBase::CreateBase11ProgressIndicator(Snap(), std::move(o));
    }

    UIBase::Base01Group MakeGroup(
        StackPanel const& body,
        std::wstring const& title,
        std::wstring const& subtitle)
    {
        UIBase::Base01GroupOptions o{};
        o.title = title;
        o.subtitle = subtitle;
        o.accessibleName = title;
        o.emptyText = L"暂无内容";
        UIBase::Base01Group g = UIBase::CreateBase01Group(Snap(), body, std::move(o));
        root.Children().Append(g.Root());
        groups.push_back(g);
        return g;
    }

    // Wraps a horizontal button strip so narrow windows scroll instead of clipping.
    ScrollViewer MakeStrip(UIElement const& strip)
    {
        ScrollViewer sv;
        sv.HorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
        sv.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
        sv.HorizontalScrollMode(ScrollMode::Auto);
        sv.VerticalScrollMode(ScrollMode::Disabled);
        sv.Content(strip);
        return sv;
    }

    void Defer(std::function<void()> fn)
    {
        if (!dq)
        {
            refreshPending = false;
            return;
        }
        if (!fn) return;
        if (!dq.TryEnqueue([fn = std::move(fn)]() { fn(); }))
        {
            refreshPending = false;
        }
    }

    void ScheduleRefresh()
    {
        if (refreshPending || torndown) return;
        refreshPending = true;
        Defer([this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            refreshPending = false;
            if (hasSummary) RefreshAll(false);
        });
    }

    void PostCommand(TP::Command command, int value)
    {
        if (cb.postCommand) cb.postCommand(command, value);
    }

    template <class R>
    void RunAsync(std::function<R()> work, std::function<void(R const&)> done)
    {
        if (!dq || !work || !done) return;
        UiDispatcherQueue queue = dq;
        std::thread([queue, work = std::move(work), done = std::move(done)]() {
            R result{};
            try
            {
                result = work();
            }
            catch (...)
            {
            }
            queue.TryEnqueue([done, result = std::move(result)]() { done(result); });
        }).detach();
    }

    bool IsFocusWithin(UIElement const& host) const
    {
        if (!host) return false;
        auto xamlRoot = host.XamlRoot();
        if (!xamlRoot) return false;
        auto focused = FocusManager::GetFocusedElement(xamlRoot);
        if (!focused) return false;
        winrt::Windows::Foundation::IInspectable const hostObj = host;
        auto current = focused.try_as<DependencyObject>();
        int guard = 0;
        while (current && guard < 256)
        {
            winrt::Windows::Foundation::IInspectable const currentObj = current;
            if (currentObj == hostObj) return true;
            current = winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetParent(current);
            ++guard;
        }
        return false;
    }

    // ------------------------------------------------------------------
    // Snapshot-derived helpers
    // ------------------------------------------------------------------
    int MonitorCount() const
    {
        return std::clamp(state.monitorCount, 0, TP::MaxMonitors);
    }

    TP::MonitorTabItem const* SelectedTab() const
    {
        int const idx = state.selectedMonitor;
        if (idx < 0 || idx >= MonitorCount()) return nullptr;
        return &state.monitors[idx];
    }

    std::wstring TabStableId(TP::MonitorTabItem const& tab) const
    {
        return P4::Detail::MakeStableIdFromMonitorTab(tab);
    }

    int MonitorIndexForStableId(std::wstring const& stableId) const
    {
        if (stableId.empty()) return -1;
        for (int i = 0; i < MonitorCount(); ++i)
        {
            if (TabStableId(state.monitors[i]) == stableId) return i;
        }
        return -1;
    }

    int BuiltinPhysicalIndex() const
    {
        int const count = std::clamp(state.physicalDisplayCount, 0, TP::MaxMonitors);
        for (int p = 0; p < count; ++p)
        {
            if (state.physicalDisplays[p].isBuiltin) return p;
        }
        return -1;
    }

    // Identify addressing mirrors the legacy pane: monitor index, or 100 + physical index for the built-in panel.
    int IdentifyAddress(std::wstring const& stableId) const
    {
        if (StartsWithW(stableId, L"builtin:"))
        {
            int const p = BuiltinPhysicalIndex();
            return p >= 0 ? 100 + p : -1;
        }
        return MonitorIndexForStableId(stableId);
    }

    std::wstring SelectedId() const { return summary.selected; }

    bool SelectedIsSmart() const { return StartsWithW(summary.selected, L"smart:"); }
    bool SelectedIsExternal() const { return StartsWithW(summary.selected, L"external:"); }
    bool SelectedIsBuiltin() const { return StartsWithW(summary.selected, L"builtin:"); }

    std::wstring ActiveScreenDisplayName() const
    {
        if (auto const* selected = summary.Target(summary.selected))
        {
            return selected->name.empty() ? L"显示器" : selected->name;
        }
        return L"显示器";
    }

    std::wstring MonitorSignature() const
    {
        std::wstring sig;
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            sig += TabStableId(tab);
            sig += L":";
            sig += UITransition::Text(tab.name);
            sig += tab.online ? L":1" : L":0";
            sig += tab.isAutoSoftDisconnected ? L"a" : L"-";
            sig += tab.isManualSoftDisconnected ? L"m" : L"-";
            sig += L"|";
        }
        sig += L"P" + std::to_wstring(std::clamp(state.physicalDisplayCount, 0, TP::MaxMonitors));
        for (int p = 0; p < std::clamp(state.physicalDisplayCount, 0, TP::MaxMonitors); ++p)
        {
            sig += L"," + UITransition::Text(state.physicalDisplays[p].stableKey);
        }
        return sig;
    }

    std::wstring ProfilesSignature() const
    {
        std::wstring sig;
        for (auto const& p : profiles)
        {
            sig += Util::Utf8ToWide(p.id) + L"=" + p.name + L"@" + p.adbAddress
                + (p.adbEnabled ? L"+" : L"-") + (p.bleEnabled ? L"+" : L"-")
                + L"#" + p.linkedDisplayKey + (p.manualDisplayOverride ? L"!" : L".") + L";";
        }
        return sig;
    }

    // ------------------------------------------------------------------
    // Config model (profiles + physical displays + identity mapping)
    // ------------------------------------------------------------------
    std::vector<SystemDisplay::MonitorIdentityEntry> BuildIdentityEntries() const
    {
        std::vector<SystemDisplay::MonitorIdentityEntry> entries;
        entries.reserve(profiles.size());
        for (auto const& p : profiles)
        {
            SystemDisplay::MonitorIdentityEntry e;
            e.monitorId = p.id;
            e.name = p.name;
            e.isOnline = true;
            e.manualDisplayOverride = p.manualDisplayOverride;
            e.linkedDisplayKey = p.linkedDisplayKey;
            if (e.linkedDisplayKey.empty())
            {
                for (int i = 0; i < MonitorCount(); ++i)
                {
                    auto const& tab = state.monitors[i];
                    if (tab.backend == TP::DisplayBackend::Smart && tab.isAutoSoftDisconnected &&
                        P4::Detail::AsciiToWide(tab.id, std::size(tab.id)) == Util::Utf8ToWide(p.id))
                    {
                        e.linkedDisplayKey = L"__soft_disconnected__:" + Util::Utf8ToWide(p.id);
                        break;
                    }
                }
            }
            entries.push_back(std::move(e));
        }
        return entries;
    }

    void ReloadModel()
    {
        try
        {
            profiles = Config::LoadMonitors();
        }
        catch (...)
        {
            profiles.clear();
        }
        try
        {
            displays = SystemDisplay::EnumerateActiveDisplays();
            std::stable_sort(displays.begin(), displays.end(), SystemDisplay::CompareAllDisplayOrder);
            SystemDisplay::PopulateSpatialTags(displays);
            mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, BuildIdentityEntries());
        }
        catch (...)
        {
            displays.clear();
            mapping = {};
        }
        modelDirty = false;
    }

    void EnsureModel()
    {
        if (modelDirty) ReloadModel();
    }

    Config::MonitorProfile* FindProfile(std::string const& id)
    {
        if (id.empty()) return nullptr;
        for (auto& p : profiles)
        {
            if (p.id == id) return &p;
        }
        return nullptr;
    }

    // Persists the full profile list (legacy: Config::SaveMonitors then OnSaved == notifyDeviceChanged).
    bool SaveProfiles(std::vector<Config::MonitorProfile> const& list)
    {
        bool const ok = Config::SaveMonitors(list);
        if (ok)
        {
            profiles = list;
            modelDirty = true;
            if (cb.notifyDeviceChanged) cb.notifyDeviceChanged();
        }
        return ok;
    }

    std::string SelectedProfileId() const
    {
        if (!SelectedIsSmart()) return {};
        return Util::WideToUtf8(summary.selected.substr(6));
    }

    std::string ResolveEditProfileId()
    {
        if (!editProfileOverride.empty() && FindProfile(editProfileOverride)) return editProfileOverride;
        std::string const sel = SelectedProfileId();
        if (!sel.empty() && FindProfile(sel)) return sel;
        return {};
    }

    std::wstring SecretTokenOf(std::string const& profileId)
    {
        std::wstring token = bleTokenDraft;
        if (token.empty())
        {
            if (auto* prof = FindProfile(profileId)) token = Util::Utf8ToWide(prof->bleToken);
        }
        return token;
    }

    // Every user-visible message that may originate from BLE provisioning runs through here.
    std::wstring SafeMessage(std::wstring const& raw, std::string const& profileId)
    {
        std::wstring out = P4::BlePairingGuard::RedactSensitiveToken(raw, bleTokenDraft);
        if (auto* prof = FindProfile(profileId))
        {
            if (prof->bleToken != std::string(BleProtocol::kDefaultBleToken))
            {
                out = P4::BlePairingGuard::RedactSensitiveToken(out, Util::Utf8ToWide(prof->bleToken));
            }
        }
        return out;
    }

    // ------------------------------------------------------------------
    // Forward declarations of the large builders (defined below in the class body)
    // ------------------------------------------------------------------
    void BuildUi();
    void RefreshAll(bool force);
    void ReleaseAllSliderCaptures();

    // ==================================================================
    // Display-01 · selector + status badges
    // ==================================================================
    void BuildSelectorGroup()
    {
        StackPanel body = MakeVStack(10.0);
        selectorHost = Border();
        body.Children().Append(selectorHost);

        tierReadout = MakeReadout(L"控制档位 / 通道");
        statusReadout = MakeReadout(L"在线状态");
        StackPanel badges = MakeHStack(24.0);
        badges.Children().Append(tierReadout.Root());
        badges.Children().Append(statusReadout.Root());
        body.Children().Append(badges);

        groupSelector = MakeGroup(body, L"显示器选择", L"按稳定屏幕身份锁定当前操作对象，不使用列表序号");
    }

    std::wstring SelectorSignature() const
    {
        std::wstring sig = summary.selected;
        for (auto const& s : summary.screens)
        {
            sig += L"|" + s.id + L":" + s.name + L":" + (s.online ? L"1" : L"0");
        }
        return sig;
    }

    void UpdateSelector(bool force)
    {
        auto const& snap = Snap();
        bool const suspendedByMissingNotice = !nav.MissingTargetNotice().empty();
        std::wstring const sig = SelectorSignature()
            + L"|" + (suspendedByMissingNotice ? L"1" : L"0")
            + L"|" + std::to_wstring(snap.sequence);

        if (force || sig != lastSelectorSig)
        {
            lastSelectorSig = sig;
            UIBase::Base05OptionGroupOptions opts{};
            opts.selectionMode = UIBase::Base05SelectionMode::Single;
            opts.accessibleName = L"控制中心显示器选择";
            for (auto const& s : summary.screens)
            {
                if (s.id.empty()) continue;
                UIBase::Base05OptionItem item{};
                item.id = Util::WideToUtf8(s.id);
                item.label = s.name.empty() ? L"显示器" : s.name;
                item.enabled = true;
                item.accessibleName = item.label + (s.online ? L"，在线" : L"，离线");
                opts.items.push_back(std::move(item));
            }
            if (!suspendedByMissingNotice && !summary.selected.empty())
            {
                opts.selectedIds = { Util::WideToUtf8(summary.selected) };
            }
            opts.onSelectionRequested = [this, alive = aliveFlag](std::string const& utf8Id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired) return;
                std::wstring const targetId = Util::Utf8ToWide(utf8Id);
                if (targetId.empty()) return;
                hotplugNoticeText.clear();
                if (!nav.MissingTargetNotice().empty())
                {
                    nav.ClearMissingTargetNotice();
                    if (cb.refreshToolbar) cb.refreshToolbar();
                    if (selector) selector->SetSelectedIds({ utf8Id });
                    SyncBrightnessSlider(true);
                    RefreshBrightnessNotice();
                }
                if (cb.dispatchUI)
                {
                    cb.dispatchUI({
                        UITransition::Kind::SelectScreen,
                        { UITransition::Page::Display, targetId }
                    });
                }
            };

            bool const empty = opts.items.empty();
            selector.reset();
            selectorEmptyNotice.reset();
            if (empty)
            {
                selectorEmptyNotice = MakeNotice(
                    UIBase::Base10NoticeKind::Empty,
                    L"未检测到显示器",
                    L"连接显示器后即可在此按稳定身份调节亮度。");
                selectorHost.Child(selectorEmptyNotice->Root());
            }
            else
            {
                selector = UIBase::CreateBase05OptionGroup(snap, std::move(opts));
                selectorHost.Child(MakeStrip(selector->Root()));
            }
        }
        else if (selector)
        {
            if (suspendedByMissingNotice || summary.selected.empty())
            {
                selector->SetSelectedIds({});
            }
            else
            {
                selector->SetSelectedIds({ Util::WideToUtf8(summary.selected) });
            }
        }

        UpdateSelectorReadouts();
    }

    void UpdateSelectorReadouts()
    {
        auto const* tab = SelectedTab();
        bool const hasSelected = tab != nullptr && !summary.selected.empty() && nav.MissingTargetNotice().empty();
        if (!hasSelected)
        {
            tierReadout.Update(L"—", L"", UIBase::Base09Credibility::Unknown, L"未选择显示器");
            statusReadout.Update(L"—", L"", UIBase::Base09Credibility::Unknown);
            return;
        }

        std::wstring reason = L"通道：" + ChannelLabel(state.activeChannel);
        if (state.activeLatencyMs > 0)
        {
            reason += L" · " + std::to_wstring(state.activeLatencyMs) + L" ms";
        }
        tierReadout.Update(TierLabel(state.selectedTier), L"", UIBase::Base09Credibility::Normal, reason);

        UITheme::SemanticTone tone = UITheme::SemanticTone::Positive;
        std::wstring text = L"在线";
        if (tab->isAutoSoftDisconnected)
        {
            text = L"异机占用";
            tone = UITheme::SemanticTone::Warning;
        }
        else if (tab->isManualSoftDisconnected)
        {
            text = L"已软断开";
            tone = UITheme::SemanticTone::Warning;
        }
        else if (!tab->online)
        {
            text = L"离线";
            tone = UITheme::SemanticTone::Error;
        }
        else if (state.isScreenOff)
        {
            text = L"已熄屏";
            tone = UITheme::SemanticTone::Warning;
        }
        statusReadout.Update(text, L"", UIBase::Base09Credibility::Normal, L"", tone);
    }

    // ==================================================================
    // Display-02 · adjustments (brightness / built-in / contrast / volume)
    // ==================================================================
    void BuildBrightnessSlider()
    {
        auto const& snap = Snap();
        brightnessSlider = UIBase::Base06RangeSliderControl(snap, 1.0, 100.0, 1.0, L"%", false);
        brightnessSlider.SetWheelEnabled(true);
        brightnessSlider.SetAccessibleName(L"显示器，亮度");
        brightnessSlider.SyncUnknown(false);

        UIBase::Base06Callbacks sliderCbs{};
        sliderCbs.onBegin = [this, alive = aliveFlag](double /*value*/) {
            if (!alive || !*alive) return;
            std::wstring const targetId = summary.selected;
            if (targetId.empty()) return;
            if (flow.BeginDrag(targetId, summary, revision))
            {
                hotplugNoticeText.clear();
                theme.BeginInteraction();
                if (!targetId.starts_with(L"builtin:"))
                {
                    PostCommand(TP::Command::BeginBacklightDrag, 0);
                }
                RefreshBrightnessNotice();
            }
        };
        sliderCbs.onPreview = [this, alive = aliveFlag](double value) {
            if (!alive || !*alive) return;
            int const intVal = static_cast<int>(std::lround(value));
            auto const cmd = flow.Preview(intVal, summary);
            if (cmd.has_value())
            {
                if (cb.previewBrightness)
                {
                    cb.previewBrightness(cmd->targetId, cmd->value);
                }
            }
            else if (!flow.IsDragging())
            {
                theme.EndInteraction();
                if (flow.LastEndReason() == UIP3Shell::DragEndReason::TargetReplaced ||
                    flow.LastEndReason() == UIP3Shell::DragEndReason::TargetUnavailable)
                {
                    hotplugNoticeText = L"目标显示器在拖动期间已断开或变更，操作已安全取消。";
                }
                SyncBrightnessSlider(true);
                RefreshBrightnessNotice();
            }
        };
        sliderCbs.onCommit = [this, alive = aliveFlag](double value, UIBase::Base06CommitReason reason) {
            if (!alive || !*alive) return;
            int const intVal = static_cast<int>(std::lround(value));
            if (reason == UIBase::Base06CommitReason::Keyboard ||
                reason == UIBase::Base06CommitReason::Wheel)
            {
                bool const wasDragging = flow.IsDragging();
                std::wstring const targetId = summary.selected;
                if (!wasDragging)
                {
                    if (!flow.BeginDrag(targetId, summary, revision))
                    {
                        SyncBrightnessSlider(true);
                        return;
                    }
                }
                auto const cmd = flow.Commit(intVal, UIP3Shell::DragEndReason::KeyboardCommitted, summary);
                if (wasDragging) theme.EndInteraction();
                if (cmd.has_value() && cb.dispatchUI)
                {
                    cb.dispatchUI({
                        UITransition::Kind::Brightness,
                        { UITransition::Page::Display, cmd->targetId },
                        cmd->value
                    });
                }
                SyncBrightnessSlider(false);
                return;
            }

            theme.EndInteraction();
            UIP3Shell::DragEndReason const flowReason =
                (reason == UIBase::Base06CommitReason::DragEnd)
                    ? UIP3Shell::DragEndReason::PointerReleased
                    : (reason == UIBase::Base06CommitReason::CaptureLost
                        ? UIP3Shell::DragEndReason::CaptureLost
                        : UIP3Shell::DragEndReason::Cancelled);
            auto const cmd = flow.Commit(intVal, flowReason, summary);
            if (cmd.has_value() && cb.dispatchUI)
            {
                cb.dispatchUI({
                    UITransition::Kind::Brightness,
                    { UITransition::Page::Display, cmd->targetId },
                    cmd->value
                });
            }
            else if (flow.LastEndReason() == UIP3Shell::DragEndReason::TargetReplaced ||
                     flow.LastEndReason() == UIP3Shell::DragEndReason::TargetUnavailable)
            {
                hotplugNoticeText = L"目标显示器在拖动期间已变更，未执行误写入。";
            }
            SyncBrightnessSlider(false);
            RefreshBrightnessNotice();
        };
        sliderCbs.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason reason) {
            if (!alive || !*alive) return;
            theme.EndInteraction();
            flow.CancelDrag(
                reason == UIBase::Base06CommitReason::CaptureLost
                    ? UIP3Shell::DragEndReason::CaptureLost
                    : UIP3Shell::DragEndReason::Cancelled);
            SyncBrightnessSlider(true);
        };
        brightnessSlider.SetCallbacks(std::move(sliderCbs));
    }

    std::wstring BuiltinSummaryId() const
    {
        for (auto const& s : summary.screens)
        {
            if (StartsWithW(s.id, L"builtin:")) return s.id;
        }
        return {};
    }

    bool BuiltinWritable() const
    {
        if (!proj.builtin.supported) return false;
        for (auto const& s : summary.screens)
        {
            if (StartsWithW(s.id, L"builtin:")) return s.online && !s.sleeping;
        }
        return false;
    }

    void BuildBuiltinSlider()
    {
        auto const& snap = Snap();
        builtinSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
        builtinSlider.SetWheelEnabled(true);
        builtinSlider.SetAccessibleName(L"内置屏，亮度");
        builtinSlider.SyncUnknown(false);

        UIBase::Base06Callbacks c{};
        c.onBegin = [this, alive = aliveFlag](double /*value*/) {
            if (!alive || !*alive) return;
            if (!BuiltinWritable()) return;
            builtinDragging = true;
            theme.BeginInteraction();
        };
        c.onPreview = [this, alive = aliveFlag](double value) {
            if (!alive || !*alive) return;
            if (!builtinDragging || !BuiltinWritable()) return;
            std::wstring const id = BuiltinSummaryId();
            if (id.empty() || !cb.previewBrightness) return;
            int const v = std::clamp(static_cast<int>(std::lround(value)), 0, 100);
            cb.previewBrightness(id, v);
        };
        c.onCommit = [this, alive = aliveFlag](double value, UIBase::Base06CommitReason /*reason*/) {
            if (!alive || !*alive) return;
            if (builtinDragging)
            {
                builtinDragging = false;
                theme.EndInteraction();
            }
            if (!BuiltinWritable())
            {
                SyncBuiltinSlider();
                return;
            }
            int const v = std::clamp(static_cast<int>(std::lround(value)), 0, 100);
            PostCommand(TP::Command::SetBuiltinBrightness, v);
            SyncBuiltinSlider();
        };
        c.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason /*reason*/) {
            if (!alive || !*alive) return;
            if (builtinDragging)
            {
                builtinDragging = false;
                theme.EndInteraction();
            }
            SyncBuiltinSlider();
        };
        builtinSlider.SetCallbacks(std::move(c));
    }

    void BuildContrastSlider()
    {
        auto const& snap = Snap();
        contrastSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
        contrastSlider.SetWheelEnabled(true);
        contrastSlider.SetAccessibleName(L"显示器，对比度");
        contrastSlider.SyncUnknown(false);

        UIBase::Base06Callbacks c{};
        c.onBegin = [this, alive = aliveFlag](double /*value*/) {
            if (!alive || !*alive) return;
            if (!proj.contrast.visible() || summary.selected.empty()) return;
            contrastDragging = true;
            contrastDragTarget = summary.selected;
            theme.BeginInteraction();
            PostCommand(TP::Command::BeginContrastDrag, 0);
        };
        c.onPreview = [this, alive = aliveFlag](double value) {
            if (!alive || !*alive) return;
            if (!contrastDragging) return;
            if (summary.selected != contrastDragTarget || !proj.contrast.visible())
            {
                CancelContrastDrag();
                return;
            }
            auto const clamped = proj.contrast.ClampWrite(static_cast<int>(std::lround(value)));
            if (clamped.has_value()) PostCommand(TP::Command::SetContrast, *clamped);
        };
        c.onCommit = [this, alive = aliveFlag](double value, UIBase::Base06CommitReason reason) {
            if (!alive || !*alive) return;
            bool const keyboardLike = (reason == UIBase::Base06CommitReason::Keyboard ||
                                       reason == UIBase::Base06CommitReason::Wheel);
            if (!proj.contrast.visible() || summary.selected.empty())
            {
                CancelContrastDrag();
                return;
            }
            if (!contrastDragging)
            {
                if (!keyboardLike)
                {
                    SyncContrastSlider();
                    return;
                }
                contrastDragTarget = summary.selected;
                PostCommand(TP::Command::BeginContrastDrag, 0);
            }
            else if (summary.selected != contrastDragTarget)
            {
                CancelContrastDrag();
                return;
            }
            auto const clamped = proj.contrast.ClampWrite(static_cast<int>(std::lround(value)));
            if (clamped.has_value()) PostCommand(TP::Command::SetContrast, *clamped);
            if (contrastDragging)
            {
                contrastDragging = false;
                theme.EndInteraction();
            }
            contrastDragTarget.clear();
            SyncContrastSlider();
        };
        c.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason /*reason*/) {
            if (!alive || !*alive) return;
            CancelContrastDrag();
        };
        contrastSlider.SetCallbacks(std::move(c));
    }

    void BuildVolumeSlider()
    {
        auto const& snap = Snap();
        volumeSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"", false);
        volumeSlider.SetWheelEnabled(true);
        volumeSlider.SetAccessibleName(L"显示器，音量");
        volumeSlider.SyncUnknown(false);

        UIBase::Base06Callbacks c{};
        c.onBegin = [this, alive = aliveFlag](double /*value*/) {
            if (!alive || !*alive) return;
            if (!proj.volume.supported || summary.selected.empty()) return;
            volumeDragging = true;
            volumeDragTarget = summary.selected;
            theme.BeginInteraction();
            PostCommand(TP::Command::BeginVolumeDrag, 0);
        };
        c.onPreview = [this, alive = aliveFlag](double value) {
            if (!alive || !*alive) return;
            if (!volumeDragging) return;
            if (summary.selected != volumeDragTarget || !proj.volume.supported)
            {
                CancelVolumeDrag();
                return;
            }
            int const v = std::clamp(static_cast<int>(std::lround(value)), 0, (std::max)(1, proj.volume.maxValue));
            PostCommand(TP::Command::SetVolume, v);
        };
        c.onCommit = [this, alive = aliveFlag](double value, UIBase::Base06CommitReason reason) {
            if (!alive || !*alive) return;
            bool const keyboardLike = (reason == UIBase::Base06CommitReason::Keyboard ||
                                       reason == UIBase::Base06CommitReason::Wheel);
            if (!proj.volume.supported || summary.selected.empty())
            {
                CancelVolumeDrag();
                return;
            }
            if (!volumeDragging)
            {
                if (!keyboardLike)
                {
                    SyncVolumeSlider();
                    return;
                }
                volumeDragTarget = summary.selected;
                PostCommand(TP::Command::BeginVolumeDrag, 0);
            }
            else if (summary.selected != volumeDragTarget)
            {
                CancelVolumeDrag();
                return;
            }
            int const v = std::clamp(static_cast<int>(std::lround(value)), 0, (std::max)(1, proj.volume.maxValue));
            PostCommand(TP::Command::SetVolume, v);
            if (volumeDragging)
            {
                volumeDragging = false;
                theme.EndInteraction();
            }
            volumeDragTarget.clear();
            SyncVolumeSlider();
        };
        c.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason /*reason*/) {
            if (!alive || !*alive) return;
            CancelVolumeDrag();
        };
        volumeSlider.SetCallbacks(std::move(c));
    }

    void CancelContrastDrag()
    {
        if (contrastDragging) theme.EndInteraction();
        contrastDragging = false;
        contrastDragTarget.clear();
        SyncContrastSlider();
    }

    void CancelVolumeDrag()
    {
        if (volumeDragging) theme.EndInteraction();
        volumeDragging = false;
        volumeDragTarget.clear();
        SyncVolumeSlider();
    }

    void BuildAdjustGroup()
    {
        StackPanel body = MakeVStack(12.0);

        brightnessLabel = MakeText(L"亮度", TextRole::Emphasis, true);
        body.Children().Append(brightnessLabel);
        BuildBrightnessSlider();
        body.Children().Append(brightnessSlider.Root());

        brightnessNoticeHost = Border();
        brightnessNoticeHost.Visibility(Visibility::Collapsed);
        body.Children().Append(brightnessNoticeHost);

        builtinCard = MakeVStack(6.0);
        builtinLabel = MakeText(L"内置屏亮度（WMI，0–100）", TextRole::Emphasis, true);
        builtinCard.Children().Append(builtinLabel);
        BuildBuiltinSlider();
        builtinCard.Children().Append(builtinSlider.Root());
        builtinCard.Visibility(Visibility::Collapsed);
        body.Children().Append(builtinCard);

        contrastCard = MakeVStack(6.0);
        contrastCard.Children().Append(MakeText(L"对比度（硬件 VCP 0x12）", TextRole::Emphasis, true));
        BuildContrastSlider();
        contrastCard.Children().Append(contrastSlider.Root());
        contrastCard.Visibility(Visibility::Collapsed);
        body.Children().Append(contrastCard);

        volumeCard = MakeVStack(6.0);
        volumeCard.Children().Append(MakeText(
            std::wstring(UIP4AudioSettings::AudioVolumeKindLabel(UIP4AudioSettings::AudioVolumeKind::MonitorHardwareDdc)),
            TextRole::Emphasis, true));
        BuildVolumeSlider();
        volumeCard.Children().Append(volumeSlider.Root());
        muteButton = MakeBtn(L"静音", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            if (!proj.volume.supported) return;
            PostCommand(TP::Command::ToggleMute, 0);
        });
        volumeCard.Children().Append(muteButton->Root());
        volumeCard.Visibility(Visibility::Collapsed);
        body.Children().Append(volumeCard);

        groupAdjust = MakeGroup(
            body,
            L"屏幕调节",
            L"亮度与快捷面板共享稳定身份锁；对比度与音量按真实能力显隐，未知读数不假冒 0%");
    }

    void SyncBrightnessSlider(bool forceResetDrag)
    {
        if (!nav.MissingTargetNotice().empty())
        {
            brightnessSlider.SetAccessibleName(L"显示器，亮度");
            brightnessSlider.SetBounds(1.0, 100.0, 1.0, L"%");
            brightnessSlider.SyncUnsupported();
            return;
        }

        auto const* selected = summary.Target(summary.selected);
        brightnessSlider.SetAccessibleName(ActiveScreenDisplayName() + L"，亮度");
        if (brightnessLabel)
        {
            brightnessLabel.Text(SelectedIsBuiltin() ? L"内置屏亮度" : L"亮度");
        }

        if (!selected)
        {
            brightnessSlider.SetBounds(1.0, 100.0, 1.0, L"%");
            brightnessSlider.SyncUnsupported();
            return;
        }

        int const minVal = UITransition::MinimumBrightness(selected->id);
        brightnessSlider.SetBounds(static_cast<double>(minVal), 100.0, 1.0, L"%");

        if (!forceResetDrag && flow.IsDragging() && flow.ShouldIgnoreReadback(selected->id))
        {
            return;
        }

        auto const avail = UIP3Shell::BrightnessFlowController::ResolveAvailability(selected->id, summary);
        switch (avail)
        {
        case UITheme::RangeAvailability::Unsupported:
            brightnessSlider.SyncUnsupported();
            break;
        case UITheme::RangeAvailability::Unknown:
            brightnessSlider.SyncUnknown(false);
            break;
        case UITheme::RangeAvailability::Available:
            if (selected->brightness.has_value())
            {
                if (forceResetDrag)
                {
                    brightnessSlider.SyncValue(static_cast<double>(*selected->brightness), false, false, false);
                }
                brightnessSlider.SyncValue(static_cast<double>(*selected->brightness), true, false, false);
            }
            else
            {
                brightnessSlider.SyncUnknown(false);
            }
            break;
        }
    }

    void RefreshBrightnessNotice()
    {
        if (!brightnessNoticeHost) return;
        auto const& snap = Snap();
        auto const* selected = summary.Target(summary.selected);

        std::wstring sig;
        NoticeText n;
        bool show = false;

        if (!hotplugNoticeText.empty())
        {
            show = true;
            n.kind = UIBase::Base10NoticeKind::Recoverable;
            n.title = L"亮度拖动已中断";
            n.reason = hotplugNoticeText;
            sig = L"hotplug|" + hotplugNoticeText;
        }
        else if (selected && !selected->online)
        {
            show = true;
            n.kind = UIBase::Base10NoticeKind::Offline;
            n.title = L"当前显示器离线";
            n.reason = L"显示器暂不可达，请检查连接或刷新状态。";
            sig = L"offline|" + selected->id;
        }
        else if (selected && selected->sleeping)
        {
            show = true;
            n.kind = UIBase::Base10NoticeKind::Offline;
            n.title = L"当前显示器已熄屏";
            n.reason = L"屏幕处于软熄屏状态，唤醒后可继续调节亮度。";
            sig = L"sleep|" + selected->id;
        }
        else if (selected && !selected->brightness.has_value())
        {
            show = true;
            n.kind = UIBase::Base10NoticeKind::Empty;
            n.title = L"亮度读数未知";
            n.reason = L"尚未获取到硬件亮度值（不假冒 0%），请稍候或刷新。";
            sig = L"unknown|" + selected->id;
        }

        sig += L"|" + std::to_wstring(snap.sequence);
        if (sig == lastBrightnessNoticeSig) return;
        lastBrightnessNoticeSig = sig;

        if (!show)
        {
            brightnessNotice.reset();
            brightnessNoticeHost.Child(nullptr);
            brightnessNoticeHost.Visibility(Visibility::Collapsed);
            return;
        }
        brightnessNotice = MakeNotice(n.kind, n.title, n.reason);
        brightnessNoticeHost.Child(brightnessNotice->Root());
        brightnessNoticeHost.Visibility(Visibility::Visible);
    }

    void SyncBuiltinSlider()
    {
        bool const show = proj.builtin.supported && !SelectedIsBuiltin();
        if (builtinCard) builtinCard.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (!show)
        {
            builtinSlider.SyncUnsupported();
            return;
        }
        if (!proj.builtin.showInQuickPanel)
        {
            builtinSlider.SyncUnsupported();
            return;
        }
        if (builtinDragging) return;
        if (proj.builtin.value.has_value())
        {
            builtinSlider.SyncValue(static_cast<double>(*proj.builtin.value), BuiltinWritable(), false, false);
        }
        else
        {
            builtinSlider.SyncUnknown(false);
        }
    }

    void SyncContrastSlider()
    {
        bool const show = proj.contrast.visible() && nav.MissingTargetNotice().empty();
        if (contrastCard) contrastCard.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (!show)
        {
            contrastSlider.SyncUnsupported();
            return;
        }
        if (contrastDragging) return;
        contrastSlider.SetAccessibleName(ActiveScreenDisplayName() + L"，对比度");
        bool const writable = proj.externalBrightness.online && !proj.externalBrightness.sleeping;
        if (proj.contrast.value.has_value())
        {
            contrastSlider.SyncValue(static_cast<double>(*proj.contrast.value), writable, false, false);
        }
        else
        {
            contrastSlider.SyncUnknown(writable);
        }
    }

    void SyncVolumeSlider()
    {
        bool const show = UIP4AudioSettings::AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(
            state.showAudioMixerInPanel, proj.volume.supported)
            && nav.MissingTargetNotice().empty();
        if (volumeCard) volumeCard.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (!show)
        {
            volumeSlider.SyncUnsupported();
            return;
        }
        if (muteButton)
        {
            muteButton->SetLabel(proj.volume.muted ? L"取消静音" : L"静音");
            muteButton->SetEnabled(true);
        }
        if (volumeDragging) return;
        volumeSlider.SetBounds(0.0, static_cast<double>((std::max)(1, proj.volume.maxValue)), 1.0, L"");
        volumeSlider.SetAccessibleName(
            ActiveScreenDisplayName() + L"，"
            + std::wstring(UIP4AudioSettings::AudioVolumeKindLabel(UIP4AudioSettings::AudioVolumeKind::MonitorHardwareDdc)));
        volumeSlider.SyncValue(static_cast<double>(proj.volume.value), true, false, false);
    }

    void UpdateAdjust()
    {
        SyncBrightnessSlider(false);
        RefreshBrightnessNotice();
        SyncBuiltinSlider();
        SyncContrastSlider();
        SyncVolumeSlider();
    }

    void ReleaseAllSliderCapturesImpl()
    {
        brightnessSlider.SyncUnsupported();
        builtinSlider.SyncUnsupported();
        contrastSlider.SyncUnsupported();
        volumeSlider.SyncUnsupported();
    }

    // ==================================================================
    // Display-03 · picture mode + local dimming (Smart displays only)
    // ==================================================================
    void BuildPictureGroup()
    {
        StackPanel body = MakeVStack(10.0);
        pictureDyn.host = MakeVStack(10.0);
        body.Children().Append(pictureDyn.host);
        groupPicture = MakeGroup(body, L"画面模式与精密控光", L"仅智能显示器可用；普通 DDC / 软件调光屏不会收到专有命令");
    }

    void UpdatePicture(bool force)
    {
        bool const visible = proj.picture.visible() && nav.MissingTargetNotice().empty();
        groupPicture.Root().Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
        if (!visible)
        {
            pictureDyn.sig.clear();
            pictureDyn.Reset();
            return;
        }

        std::wstring const sig = std::wstring(proj.picture.pictureModeEditable() ? L"E" : L"R")
            + (proj.picture.hdrBadgeVisible() ? L"H" : L"-")
            + (proj.picture.online ? L"1" : L"0")
            + L"|" + summary.selected + L"|" + std::to_wstring(Snap().sequence);

        if (force || sig != pictureDyn.sig)
        {
            pictureDyn.sig = sig;
            pictureDyn.Reset();
            auto const& snap = Snap();
            bool const editable = proj.picture.pictureModeEditable();

            if (proj.picture.hdrBadgeVisible())
            {
                pictureDyn.h.readouts.push_back(MakeReadoutValue(
                    L"HDR", L"已开启", L"HDR 激活期间画面模式与精密控光暂不可调",
                    UIBase::Base09Credibility::Normal, UITheme::SemanticTone::Warning));
                pictureDyn.host.Children().Append(pictureDyn.h.readouts.back().Root());
            }
            else if (!proj.picture.online)
            {
                pictureDyn.h.notices.push_back(MakeNotice(
                    UIBase::Base10NoticeKind::Offline, L"显示器离线", L"离线时画面模式与精密控光暂不可调。"));
                pictureDyn.host.Children().Append(pictureDyn.h.notices.back().Root());
            }

            pictureDyn.host.Children().Append(MakeText(L"画面模式", TextRole::Emphasis, false));
            {
                UIBase::Base05OptionGroupOptions o{};
                o.selectionMode = UIBase::Base05SelectionMode::Single;
                o.accessibleName = L"画面模式";
                static constexpr wchar_t const* kModes[] = { L"标准", L"游戏", L"电影" };
                for (int i = 0; i < 3; ++i)
                {
                    UIBase::Base05OptionItem item{};
                    item.id = std::to_string(i);
                    item.label = kModes[i];
                    item.enabled = editable;
                    item.accessibleName = std::wstring(L"画面模式：") + kModes[i];
                    o.items.push_back(std::move(item));
                }
                if (proj.picture.pictureMode >= 0) o.selectedIds = { std::to_string(proj.picture.pictureMode) };
                o.onSelectionRequested = [this, alive = aliveFlag](std::string const& id, bool desired) {
                    if (!alive || !*alive) return;
                    if (!desired || !proj.picture.pictureModeEditable()) return;
                    PostCommand(TP::Command::SetPictureMode, std::atoi(id.c_str()));
                };
                pictureDyn.h.options.push_back(UIBase::CreateBase05OptionGroup(snap, std::move(o)));
                pictureDyn.host.Children().Append(MakeStrip(pictureDyn.h.options.back().Root()));
            }

            pictureDyn.host.Children().Append(MakeText(L"精密控光", TextRole::Emphasis, false));
            {
                UIBase::Base05OptionGroupOptions o{};
                o.selectionMode = UIBase::Base05SelectionMode::Single;
                o.accessibleName = L"精密控光级别";
                static constexpr wchar_t const* kLevels[] = { L"关", L"低", L"中", L"高" };
                for (int i = 0; i < 4; ++i)
                {
                    UIBase::Base05OptionItem item{};
                    item.id = std::to_string(i);
                    item.label = kLevels[i];
                    item.enabled = proj.picture.localDimmingEditable();
                    item.accessibleName = std::wstring(L"精密控光：") + kLevels[i];
                    o.items.push_back(std::move(item));
                }
                if (proj.picture.localDimming >= 0) o.selectedIds = { std::to_string(proj.picture.localDimming) };
                o.onSelectionRequested = [this, alive = aliveFlag](std::string const& id, bool desired) {
                    if (!alive || !*alive) return;
                    if (!desired || !proj.picture.localDimmingEditable()) return;
                    PostCommand(TP::Command::SetLocalDimming, std::atoi(id.c_str()));
                };
                pictureDyn.h.options.push_back(UIBase::CreateBase05OptionGroup(snap, std::move(o)));
                pictureDyn.host.Children().Append(MakeStrip(pictureDyn.h.options.back().Root()));
            }

            if (!proj.picture.summary.empty())
            {
                pictureDyn.host.Children().Append(MakeText(proj.picture.summary, TextRole::Caption, false));
            }
        }
        else if (pictureDyn.h.options.size() >= 2)
        {
            pictureDyn.h.options[0].SetSelectedIds(
                proj.picture.pictureMode >= 0
                    ? std::vector<std::string>{ std::to_string(proj.picture.pictureMode) }
                    : std::vector<std::string>{});
            pictureDyn.h.options[1].SetSelectedIds(
                proj.picture.localDimming >= 0
                    ? std::vector<std::string>{ std::to_string(proj.picture.localDimming) }
                    : std::vector<std::string>{});
        }
    }

    // ==================================================================
    // Display-04 · input source selector (Smart ports / generic DDC ports / sync)
    // ==================================================================
    void BuildInputGroup()
    {
        StackPanel body = MakeVStack(10.0);
        inputDyn.host = MakeVStack(10.0);
        body.Children().Append(inputDyn.host);

        syncToggle = UIBase::Base04ToggleControl(Snap(), false, false);
        syncToggle->SetAccessibleName(L"多屏同步切换输入源");
        syncToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            syncTogglePending = true;
            syncTogglePendingValue = desired;
            syncTogglePendingSince = SteadyClock::now();
            if (syncToggle) syncToggle->SetConfirmedValue(state.syncInputSwitch, true, true, false);
            PostCommand(TP::Command::SetSyncInputSwitch, desired ? 1 : 0);
            EnsureTicker();
        });

        syncRow = MakeHStack(10.0);
        syncRow.Children().Append(syncToggle->Root());
        syncRow.Children().Append(MakeText(L"开启后，普通切源会同时作用于所有已确认的在线显示器", TextRole::Caption, true));

        groupInput = MakeGroup(body, L"输入源切换", L"智能屏按端口切换；普通 DDC 屏仅作用于当前选中的这一块屏幕");
    }

    bool TabSwitchOnline(TP::MonitorTabItem const& tab) const
    {
        return tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected;
    }

    bool TabSupportsInputSwitch(TP::MonitorTabItem const& tab) const
    {
        if (tab.backend == TP::DisplayBackend::Smart) return tab.supportedInputsMask != 0;
        return tab.supportsDdcInput;
    }

    P4::SyncSwitchPlan BuildSyncPlan(int targetCode) const
    {
        std::vector<P4::SyncScreenTarget> candidates;
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            P4::SyncScreenTarget t{};
            t.stableKey = TabStableId(tab);
            t.displayName = UITransition::Text(tab.name);
            t.online = TabSwitchOnline(tab);
            t.supportsInputSwitch = TabSupportsInputSwitch(tab);
            candidates.push_back(std::move(t));
        }
        return P4::SyncSwitchPlan::Build(candidates, targetCode);
    }

    std::wstring InputSignature() const
    {
        std::wstring sig = summary.selected + L"|" + std::to_wstring(static_cast<int>(state.selectedBackend))
            + L"|" + std::to_wstring(static_cast<int>(state.supportedInputsMask))
            + L"|" + std::to_wstring(state.source)
            + L"|" + std::to_wstring(state.ddcInputCount)
            + L"|" + (state.canRelayPullBackToLocal ? L"R" : L"-") + UITransition::Text(state.relayPullBackMonitorName)
            + L"|" + (state.selectedSupportsInput ? L"I" : L"-")
            + L"|" + std::to_wstring(smartInput.pendingTargetSource.value_or(-1))
            + L"|" + std::to_wstring(syncTargetParam)
            + L"|" + std::to_wstring(Snap().sequence);
        if (auto const* tab = SelectedTab()) sig += TabSwitchOnline(*tab) ? L"|on" : L"|off";
        for (int p = 0; p < 4; ++p) sig += L"," + std::to_wstring(state.portHostOs[p]);
        int const n = std::clamp(state.ddcInputCount, 0, TP::MaxDdcInputs);
        for (int i = 0; i < n; ++i)
        {
            auto const& it = state.ddcInputs[i];
            sig += L";" + std::to_wstring(it.code) + L":" + std::to_wstring(it.vcpOpcode)
                + (it.isCustom ? L"c" : L"-") + (it.isLocalAnchored ? L"l" : L"-") + (it.isPeerAnchored ? L"p" : L"-")
                + UITransition::Text(it.label);
        }
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            sig += L"#" + std::to_wstring(TabSwitchOnline(tab) ? 1 : 0) + std::to_wstring(TabSupportsInputSwitch(tab) ? 1 : 0);
        }
        return sig;
    }

    void UpdateInputState()
    {
        smartInput.currentSource = state.source;
        if (lastInputSelectedId != summary.selected)
        {
            lastInputSelectedId = summary.selected;
            smartInput.CancelOrFailSwitch();
            syncTargetParam = -1;
        }
        if (smartInput.isSwitching())
        {
            if (state.source == *smartInput.pendingTargetSource)
            {
                smartInput.ConfirmSwitch(state.source);
            }
            else if (SteadyClock::now() - smartPendingSince > std::chrono::seconds(8))
            {
                smartInput.CancelOrFailSwitch();
            }
        }
        if (syncTogglePending)
        {
            if (state.syncInputSwitch == syncTogglePendingValue ||
                SteadyClock::now() - syncTogglePendingSince > std::chrono::seconds(4))
            {
                syncTogglePending = false;
            }
        }
    }

    void UpdateInput(bool force)
    {
        UpdateInputState();
        std::wstring const sig = InputSignature();
        if (!force && sig == inputDyn.sig)
        {
            if (syncToggle)
            {
                bool const shown = syncTogglePending ? syncTogglePendingValue : state.syncInputSwitch;
                auto const plan = BuildSyncPlan(0);
                syncToggle->SetConfirmedValue(shown, plan.eligible || state.syncInputSwitch, syncTogglePending, false);
            }
            return;
        }
        inputDyn.sig = sig;
        RebuildInput();
    }

    void RebuildInput()
    {
        inputDyn.Reset();
        auto const& snap = Snap();
        StackPanel host = inputDyn.host;

        auto const* tab = SelectedTab();
        if (!tab || !nav.MissingTargetNotice().empty() || summary.selected.empty())
        {
            inputDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Empty, L"未选择显示器", L"请先在上方选择一块显示器。"));
            host.Children().Append(inputDyn.h.notices.back().Root());
            return;
        }
        if (SelectedIsBuiltin())
        {
            inputDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Restricted, L"内置屏不支持输入源切换", L"内置屏由系统直接驱动，没有可切换的外部输入端口。"));
            host.Children().Append(inputDyn.h.notices.back().Root());
            return;
        }

        bool const online = TabSwitchOnline(*tab);
        bool const isSmart = SelectedIsSmart() && tab->backend == TP::DisplayBackend::Smart;
        std::wstring const targetId = summary.selected;
        std::vector<std::pair<int, std::wstring>> syncChoices; // command param -> label

        if (isSmart)
        {
            uint8_t const mask = state.supportedInputsMask != 0 ? state.supportedInputsMask : static_cast<uint8_t>(0x07);
            StackPanel strip = MakeHStack(8.0);
            for (size_t idx = 0; idx < 4 && idx < kSourceCount; ++idx)
            {
                if ((mask & (1u << idx)) == 0) continue;
                int const sourceId = kSourceItems[idx].id;
                std::wstring label = kSourceItems[idx].name;
                bool const isCurrent = (state.source == sourceId);
                bool const isPending = smartInput.pendingTargetSource.has_value() && *smartInput.pendingTargetSource == sourceId;
                label += L" · " + HostOsLabel(state.portHostOs[idx]);
                if (isPending) label += L" · 切换中…";
                else if (isCurrent) label += L" · 当前";
                syncChoices.emplace_back(sourceId, kSourceItems[idx].name);

                UIBase::Base02ButtonOptions o{};
                o.label = label;
                o.variant = UIBase::Base02Variant::Outlined;
                o.enabled = online && state.selectedSupportsInput && !smartInput.isSwitching();
                o.selected = isCurrent;
                o.busy = isPending;
                o.minHeight = 32.0;
                o.accessibleName = std::wstring(kSourceItems[idx].name) + L"端口";
                o.onClick = [this, alive = aliveFlag, sourceId, targetId]() {
                    if (!alive || !*alive) return;
                    if (summary.selected != targetId) return;
                    if (smartInput.isSwitching()) return;
                    smartInput.BeginSwitch(sourceId);
                    smartPendingSince = SteadyClock::now();
                    PostCommand(TP::Command::SwitchSource, sourceId);
                    EnsureTicker();
                    ScheduleRefresh();
                };
                inputDyn.h.buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(o)));
                strip.Children().Append(inputDyn.h.buttons.back().Root());
            }
            host.Children().Append(MakeStrip(strip));
            host.Children().Append(MakeText(
                L"每个端口显示当前占用该端口的主机系统；切换结果以显示器回报为准（切换中不会假定成功）。",
                TextRole::Caption, false));
        }
        else if (state.selectedSupportsInput && state.ddcInputCount > 0)
        {
            int const n = std::clamp(state.ddcInputCount, 0, TP::MaxDdcInputs);
            bool anyOneWay = false;
            for (int i = 0; i < n; ++i)
            {
                auto const& item = state.ddcInputs[i];
                P4::DdcPortSpec spec{};
                spec.label = UITransition::Text(item.label);
                spec.vcpOpcode = item.vcpOpcode;
                spec.code = item.code;
                spec.isCustom = item.isCustom;
                spec.isLocalAnchored = item.isLocalAnchored;
                spec.isPeerAnchored = item.isPeerAnchored;
                if (spec.label.empty()) spec.label = L"输入 " + HexByte(spec.code);

                std::wstring badge;
                if (spec.isLocalAnchored) badge += L" · 本机锚定";
                if (spec.showPeerRelayBadge()) badge += L" · 对端锚定";
                if (spec.isCustom) badge += L" · 自定义";
                int const param = spec.EncodeCommandParam();
                syncChoices.emplace_back(param, spec.label);

                if (spec.isOneWayWarning() && online)
                {
                    anyOneWay = true;
                    UIBase::Base12ConfirmOptions c{};
                    c.title = L"";
                    c.impactDescription =
                        L"单向切换：切到「" + spec.label + L"」后，本机无法再把这块屏幕切回，需在该端口对应的主机或显示器按键上切回。仅作用于当前选中的这一块屏幕。";
                    c.triggerLabel = spec.label + badge;
                    c.confirmLabel = L"确认切换";
                    c.cancelLabel = L"取消";
                    c.isDestructive = false;
                    c.requireInlineConfirm = true;
                    c.accessibleName = L"切换到" + spec.label;
                    c.onConfirmed = [this, alive = aliveFlag, param, targetId]() {
                        if (!alive || !*alive) return;
                        if (summary.selected != targetId) return;
                        PostCommand(TP::Command::SwitchDdcInput, param);
                    };
                    inputDyn.h.confirms.push_back(UIBase::CreateBase12ConfirmTrigger(snap, std::move(c)));
                    host.Children().Append(inputDyn.h.confirms.back().Root());
                }
                else
                {
                    UIBase::Base02ButtonOptions o{};
                    o.label = spec.label + badge + (spec.isOneWayWarning() ? std::wstring() : std::wstring(L" · 本机端口"));
                    o.variant = UIBase::Base02Variant::Outlined;
                    o.enabled = online;
                    o.selected = !spec.isOneWayWarning();
                    o.minHeight = 32.0;
                    o.accessibleName = spec.label;
                    o.onClick = [this, alive = aliveFlag, param, targetId]() {
                        if (!alive || !*alive) return;
                        if (summary.selected != targetId) return;
                        PostCommand(TP::Command::SwitchDdcInput, param);
                    };
                    inputDyn.h.buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(o)));
                    host.Children().Append(inputDyn.h.buttons.back().Root());
                }
            }
            if (anyOneWay)
            {
                host.Children().Append(MakeText(
                    L"提示：切到非本机锚定端口属于单向切换，本机之后无法再把该屏切回。",
                    TextRole::Warning, false));
            }
        }
        else
        {
            inputDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Restricted,
                L"未探测到输入源切换能力",
                L"该显示器没有可用的 DDC/CI 输入源列表；可在下方「能力与调光详情」重新探测，或在「自定义端口」中添加。"));
            host.Children().Append(inputDyn.h.notices.back().Root());
        }

        if (state.canRelayPullBackToLocal)
        {
            std::wstring const relayName = UITransition::Text(state.relayPullBackMonitorName);
            UIBase::Base02ButtonOptions o{};
            o.label = L"从对端拉回本机";
            o.variant = UIBase::Base02Variant::Prominent;
            o.minHeight = 32.0;
            o.accessibleName = L"从对端拉回本机";
            o.onClick = [this, alive = aliveFlag, targetId]() {
                if (!alive || !*alive) return;
                if (summary.selected != targetId) return;
                PostCommand(TP::Command::PeerDdcRelayBack, -1);
            };
            inputDyn.h.buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(o)));
            host.Children().Append(MakeText(
                L"对端占用中" + (relayName.empty() ? std::wstring() : (L"：" + relayName)) + L"，可经由对端中继把输入切回本机。",
                TextRole::Caption, false));
            host.Children().Append(inputDyn.h.buttons.back().Root());
        }

        // ---- multi-screen sync ----
        auto const plan = BuildSyncPlan(0);
        if (!syncToggle) return;
        host.Children().Append(MakeText(L"多屏同步切换", TextRole::Emphasis, false));
        bool const shownValue = syncTogglePending ? syncTogglePendingValue : state.syncInputSwitch;
        syncToggle->SetConfirmedValue(shownValue, plan.eligible || state.syncInputSwitch, syncTogglePending, false);
        host.Children().Append(syncRow);

        if (!plan.eligible)
        {
            host.Children().Append(MakeText(
                L"全屏同步切换不可用：需要至少 2 块在线且支持切源的显示器。", TextRole::Caption, false));
            inputDyn.h.buttons.push_back(MakeBtn(L"全屏同步切换", UIBase::Base02Variant::Outlined, {}, false));
            host.Children().Append(inputDyn.h.buttons.back().Root());
        }
        else if (!syncChoices.empty())
        {
            bool known = false;
            for (auto const& c : syncChoices)
            {
                if (c.first == syncTargetParam) known = true;
            }
            if (!known) syncTargetParam = syncChoices.front().first;

            UIBase::Base05OptionGroupOptions o{};
            o.selectionMode = UIBase::Base05SelectionMode::Single;
            o.accessibleName = L"全屏同步切换目标端口";
            std::wstring targetLabel;
            for (auto const& c : syncChoices)
            {
                UIBase::Base05OptionItem item{};
                item.id = std::to_string(c.first);
                item.label = c.second;
                item.enabled = true;
                item.accessibleName = L"同步切换目标：" + c.second;
                o.items.push_back(std::move(item));
                if (c.first == syncTargetParam) targetLabel = c.second;
            }
            o.selectedIds = { std::to_string(syncTargetParam) };
            o.onSelectionRequested = [this, alive = aliveFlag](std::string const& id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired) return;
                syncTargetParam = std::atoi(id.c_str());
                ScheduleRefresh();
            };
            inputDyn.h.options.push_back(UIBase::CreateBase05OptionGroup(snap, std::move(o)));
            host.Children().Append(MakeStrip(inputDyn.h.options.back().Root()));

            UIBase::Base12ConfirmOptions c{};
            c.title = L"全屏同步切换";
            c.impactDescription = L"将同时把 " + std::to_wstring(plan.confirmedTargetKeys.size())
                + L" 块在线显示器的输入切到「" + targetLabel + L"」。切走后本机可能暂时失去这些屏幕的信号。";
            c.triggerLabel = L"全屏同步切换…";
            c.confirmLabel = L"确认同步切换";
            c.cancelLabel = L"取消";
            c.isDestructive = false;
            c.requireInlineConfirm = true;
            c.accessibleName = L"全屏同步切换";
            int const param = syncTargetParam;
            c.onConfirmed = [this, alive = aliveFlag, param]() {
                if (!alive || !*alive) return;
                PostCommand(TP::Command::SwitchAllDisplaysInput, param);
            };
            inputDyn.h.confirms.push_back(UIBase::CreateBase12ConfirmTrigger(snap, std::move(c)));
            host.Children().Append(inputDyn.h.confirms.back().Root());
        }
    }

    // ==================================================================
    // Display-05 · recovery + CCD soft-disconnect (no topology rebuild on Windows)
    // ==================================================================
    void BuildRecoveryGroup()
    {
        StackPanel body = MakeVStack(10.0);
        recoveryDyn.host = MakeVStack(8.0);
        body.Children().Append(recoveryDyn.host);
        groupRecovery = MakeGroup(body, L"屏幕恢复与软断开", L"区分软断开、熄屏与输入切走；始终保留至少一块活动屏幕");
    }

    P4::DisplayOffReason OffReasonForTab(int index) const
    {
        auto const& tab = state.monitors[index];
        if (tab.isManualSoftDisconnected) return P4::DisplayOffReason::SoftDisconnected;
        if (tab.isAutoSoftDisconnected) return P4::DisplayOffReason::InputSwitched;
        if (tab.online && index == state.selectedMonitor && state.isScreenOff) return P4::DisplayOffReason::ZeroBrightness;
        return P4::DisplayOffReason::None;
    }

    std::wstring RecoverySignature() const
    {
        std::wstring sig = std::to_wstring(state.selectedMonitor) + (state.isScreenOff ? L"S" : L"-")
            + (state.selectedCanSoftDisconnect ? L"C" : L"-") + (state.canSwapDisplayBindings ? L"W" : L"-")
            + L"|" + std::to_wstring(Snap().sequence);
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            sig += L"|" + TabStableId(tab) + L":" + UITransition::Text(tab.name)
                + std::to_wstring(static_cast<int>(OffReasonForTab(i)))
                + (tab.online ? L"1" : L"0");
        }
        if (state.hasBuiltinDisplay)
        {
            int const p = BuiltinPhysicalIndex();
            sig += L"|B" + std::to_wstring(p) + ((p >= 0 && state.physicalDisplays[p].isSoftDisconnected) ? L"1" : L"0");
        }
        return sig;
    }

    void UpdateRecovery(bool force)
    {
        std::wstring const sig = RecoverySignature();
        if (!force && sig == recoveryDyn.sig) return;
        recoveryDyn.sig = sig;
        RebuildRecovery();
    }

    void RebuildRecovery()
    {
        recoveryDyn.Reset();
        auto const& snap = Snap();
        StackPanel host = recoveryDyn.host;

        std::vector<std::wstring> activeKeys;
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            if (TabSwitchOnline(tab))
            {
                std::wstring const key = TabStableId(tab);
                if (!key.empty()) activeKeys.push_back(key);
            }
        }
        int const builtinPhys = state.hasBuiltinDisplay ? BuiltinPhysicalIndex() : -1;
        std::wstring builtinKey;
        if (builtinPhys >= 0)
        {
            std::wstring const raw = UITransition::Text(state.physicalDisplays[builtinPhys].stableKey);
            builtinKey = L"builtin:" + raw;
            if (!state.physicalDisplays[builtinPhys].isSoftDisconnected && !raw.empty()) activeKeys.push_back(builtinKey);
        }

        if (MonitorCount() == 0 && builtinPhys < 0)
        {
            recoveryDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Empty, L"没有可管理的屏幕", L"连接显示器后可在此软断开或恢复。"));
            host.Children().Append(recoveryDyn.h.notices.back().Root());
            return;
        }

        if (activeKeys.size() <= 1)
        {
            recoveryDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Restricted,
                L"最后一块活动屏幕已受保护",
                L"至少需要保留一块活动屏幕，因此无法再对它执行软断开；已软断开的屏幕仍可随时恢复。"));
            host.Children().Append(recoveryDyn.h.notices.back().Root());
        }

        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            std::wstring const key = TabStableId(tab);
            std::wstring const name = UITransition::Text(tab.name).empty() ? L"显示器" : UITransition::Text(tab.name);
            P4::DisplayOffReason const reason = OffReasonForTab(i);
            if (!key.empty()) power.SetOffReason(key, reason);

            UIBase::Base03RowOptions row{};
            row.title = name;
            row.summary = OffReasonText(reason);
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.iconGlyph = L"\uE7F4";
            row.showSeparator = true;
            row.accessibleName = name + L"，" + OffReasonText(reason);

            if (tab.isManualSoftDisconnected)
            {
                auto btn = MakeBtn(L"恢复显示", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag, i, key]() {
                    if (!alive || !*alive) return;
                    PostCommand(TP::Command::ToggleDisplaySoftDisconnect, i);
                    power.RestoreScreen(key);
                });
                recoveryDyn.h.buttons.push_back(btn);
                row.trailingControl = recoveryDyn.h.buttons.back().Root();
            }
            else if (TabSwitchOnline(tab))
            {
                bool canSoft = P4::DisplayPowerRecoveryState::CanSoftDisconnect(key, activeKeys);
                if (i == state.selectedMonitor && !state.selectedCanSoftDisconnect) canSoft = false;
                auto btn = MakeBtn(L"软断开", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, i, key, activeKeys]() {
                    if (!alive || !*alive) return;
                    if (!P4::DisplayPowerRecoveryState::CanSoftDisconnect(key, activeKeys)) return;
                    if (power.ApplySoftDisconnect(key, activeKeys))
                    {
                        PostCommand(TP::Command::ToggleDisplaySoftDisconnect, i);
                    }
                }, canSoft);
                recoveryDyn.h.buttons.push_back(btn);
                row.trailingControl = recoveryDyn.h.buttons.back().Root();
            }
            recoveryDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            host.Children().Append(recoveryDyn.h.rows.back().Root());
        }

        if (builtinPhys >= 0)
        {
            bool const soft = state.physicalDisplays[builtinPhys].isSoftDisconnected;
            std::wstring const name = UITransition::Text(state.builtinDisplayName).empty()
                ? std::wstring(L"内置显示器") : UITransition::Text(state.builtinDisplayName);
            P4::DisplayOffReason const reason = soft ? P4::DisplayOffReason::SoftDisconnected : P4::DisplayOffReason::None;
            power.SetOffReason(builtinKey, reason);
            UIBase::Base03RowOptions row{};
            row.title = name;
            row.summary = OffReasonText(reason);
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.iconGlyph = L"\uE7F8";
            row.accessibleName = name + L"，" + OffReasonText(reason);
            bool const canSoft = soft || P4::DisplayPowerRecoveryState::CanSoftDisconnect(builtinKey, activeKeys);
            int const addr = 100 + builtinPhys;
            auto btn = MakeBtn(soft ? L"恢复显示" : L"软断开",
                soft ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined,
                [this, alive = aliveFlag, addr, soft, builtinKey, activeKeys]() {
                    if (!alive || !*alive) return;
                    if (soft)
                    {
                        power.RestoreScreen(builtinKey);
                        PostCommand(TP::Command::ToggleDisplaySoftDisconnect, addr);
                    }
                    else if (power.ApplySoftDisconnect(builtinKey, activeKeys))
                    {
                        PostCommand(TP::Command::ToggleDisplaySoftDisconnect, addr);
                    }
                }, canSoft);
            recoveryDyn.h.buttons.push_back(btn);
            row.trailingControl = recoveryDyn.h.buttons.back().Root();
            recoveryDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            host.Children().Append(recoveryDyn.h.rows.back().Root());
        }

        auto const pending = power.PendingExitCleanupKeys();
        if (!pending.empty())
        {
            host.Children().Append(MakeText(
                L"已软断开 " + std::to_wstring(pending.size()) + L" 块屏幕：退出或异常崩溃时，应用会自动恢复它们。",
                TextRole::Caption, false));
        }

        if (state.canSwapDisplayBindings)
        {
            host.Children().Append(MakeText(
                L"互换两块屏幕与配置的对应关系只改变「哪份配置属于哪块屏」，不会改动排列坐标。",
                TextRole::Caption, false));
            recoveryDyn.h.buttons.push_back(MakeBtn(L"互换屏幕对应", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                PostCommand(TP::Command::SwapDisplayBindings, 0);
            }));
            host.Children().Append(recoveryDyn.h.buttons.back().Root());
        }
    }

    // ==================================================================
    // Display-01/06 · directory (live + historical profiles), manual add, LAN scan
    // ==================================================================
    bool IsTextInputFocusedWithin(UIElement const& host) const
    {
        if (!host) return false;
        auto xamlRoot = host.XamlRoot();
        if (!xamlRoot) return false;
        auto focused = FocusManager::GetFocusedElement(xamlRoot);
        if (!focused) return false;
        if (!focused.try_as<TextBox>() && !focused.try_as<PasswordBox>()) return false;
        winrt::Windows::Foundation::IInspectable const hostObj = host;
        auto current = focused.try_as<DependencyObject>();
        int guard = 0;
        while (current && guard < 256)
        {
            winrt::Windows::Foundation::IInspectable const currentObj = current;
            if (currentObj == hostObj) return true;
            current = winrt::Microsoft::UI::Xaml::Media::VisualTreeHelper::GetParent(current);
            ++guard;
        }
        return false;
    }

    void BuildDirectoryGroup()
    {
        StackPanel body = MakeVStack(10.0);

        identifyAllBtn = MakeBtn(L"全部识别", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            PostCommand(TP::Command::IdentifyMonitor, -1);
        });
        lanScanBtn = MakeBtn(L"局域网扫描", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            StartLanScan();
        });
        refreshBtn = MakeBtn(L"刷新状态", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            PostCommand(TP::Command::Refresh, 0);
            modelDirty = true;
            dirDyn.sig.clear();
            bindDyn.sig.clear();
            ScheduleRefresh();
        });
        StackPanel strip = MakeHStack(8.0);
        strip.Children().Append(identifyAllBtn.Root());
        strip.Children().Append(lanScanBtn.Root());
        strip.Children().Append(refreshBtn.Root());
        body.Children().Append(MakeStrip(strip));

        lanProgress = MakeProgress(L"局域网扫描");
        lanProgressHost = MakeVStack(4.0);
        lanProgressHost.Children().Append(lanProgress.Root());
        lanProgressHost.Visibility(Visibility::Collapsed);
        body.Children().Append(lanProgressHost);

        dirDyn.host = MakeVStack(6.0);
        body.Children().Append(dirDyn.host);

        body.Children().Append(MakeText(L"手动添加显示器", TextRole::Emphasis, true));
        manualNameField = MakeField(
            L"配置名称", L"", L"例如：书房 27 寸", L"保存在本机配置中，可随时重命名", false, false,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                manualNameDraft = t;
            },
            {}, {});
        manualIpField = MakeField(
            L"无线 ADB 地址（可选）", L"", L"192.168.3.160 或 192.168.3.160:5555", L"仅为草稿，点击「添加显示器」后才会写入配置", false, true,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                manualIpDraft = t;
            },
            {}, {});
        manualAddBtn = MakeBtn(L"添加显示器", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            AddManualProfile();
        });
        body.Children().Append(manualNameField.Root());
        body.Children().Append(manualIpField.Root());
        body.Children().Append(manualAddBtn.Root());

        groupDirectory = MakeGroup(
            body, L"显示器目录与配置",
            L"当前屏幕、内置屏（只读）与历史配置；离线配置不会被自动删除");
    }

    void AddManualProfile()
    {
        std::wstring const name = Util::Trim(manualNameDraft);
        if (name.empty())
        {
            manualNameField.SetError(L"请输入配置名称");
            return;
        }
        if (name.size() > 39)
        {
            manualNameField.SetError(L"名称过长（最多 39 个字符）");
            return;
        }
        manualNameField.SetError(L"");

        std::wstring ipNormalized;
        if (!Util::Trim(manualIpDraft).empty())
        {
            auto const v = P4::AdbDraftValidator::Validate(manualIpDraft);
            if (!v.valid)
            {
                manualIpField.SetError(v.message);
                return;
            }
            auto const norm = Config::Normalize(v.normalized);
            if (!norm.has_value())
            {
                manualIpField.SetError(L"请输入有效的 IPv4 地址");
                return;
            }
            ipNormalized = *norm;
        }
        manualIpField.SetError(L"");

        auto list = Config::LoadMonitors();
        Config::MonitorProfile prof;
        prof.id = Config::GenerateId();
        prof.name = name;
        if (!ipNormalized.empty())
        {
            prof.adbEnabled = true;
            prof.adbAddress = ipNormalized;
        }
        list.push_back(std::move(prof));
        if (SaveProfiles(list))
        {
            manualNameDraft.clear();
            manualIpDraft.clear();
            manualNameField.SetText(L"");
            manualIpField.SetText(L"");
            dirDyn.sig.clear();
            dirForce = true;
            ScheduleRefresh();
        }
        else
        {
            manualNameField.SetError(L"保存失败，请稍后重试");
        }
    }

    bool dirForce{ false };
    std::optional<UIBase::Base07EditField> renameField;

    static std::string ProfileIdFromKey(std::wstring const& key)
    {
        if (StartsWithW(key, L"smart:")) return Util::WideToUtf8(key.substr(6));
        if (StartsWithW(key, L"profile:")) return Util::WideToUtf8(key.substr(8));
        return {};
    }

    std::wstring DirectorySignature() const
    {
        std::wstring sig = L"R:" + renameKey + L"|D:" + deleteKey + L"|" + std::to_wstring(Snap().sequence) + L"|";
        auto const items = P4::BuildDisplayIdentityList(state);
        for (auto const& it : items)
        {
            sig += it.stableKey + L"~" + it.displayName + L"~" + std::to_wstring(static_cast<int>(it.kind))
                + (it.isOnline ? L"1" : L"0") + (it.isSleeping ? L"z" : L"-") + (it.isPrimary ? L"p" : L"-") + L";";
        }
        sig += L"#" + ProfilesSignature();
        return sig;
    }

    void UpdateDirectory(bool force)
    {
        std::wstring const sig = DirectorySignature();
        bool const bypass = force || dirForce;
        if (!bypass && sig == dirDyn.sig) return;
        if (!bypass && IsTextInputFocusedWithin(dirDyn.host))
        {
            dirRebuildDeferred = true;
            return;
        }
        dirForce = false;
        dirRebuildDeferred = false;
        dirDyn.sig = sig;
        RebuildDirectory();
    }

    UIBase::Base02Button MakeRowButton(
        std::wstring const& label,
        UIBase::Base02Variant variant,
        std::function<void()> onClick,
        bool enabled = true)
    {
        UIBase::Base02ButtonOptions o{};
        o.label = label;
        o.variant = variant;
        o.enabled = enabled;
        o.minHeight = 28.0;
        o.accessibleName = label;
        o.onClick = std::move(onClick);
        return UIBase::CreateBase02ActionButton(Snap(), std::move(o));
    }

    void RebuildDirectory()
    {
        dirDyn.Reset();
        renameField.reset();
        StackPanel host = dirDyn.host;

        auto const items = P4::BuildDisplayIdentityList(state);
        std::unordered_set<std::string> liveSmartIds;
        for (auto const& item : items)
        {
            if (StartsWithW(item.stableKey, L"smart:")) liveSmartIds.insert(ProfileIdFromKey(item.stableKey));
        }
        for (auto const& item : items)
        {
            AppendLiveRow(item);
        }
        for (auto const& prof : profiles)
        {
            if (!liveSmartIds.contains(prof.id)) AppendOfflineRow(prof);
        }
        if (host.Children().Size() == 0)
        {
            dirDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Empty, L"没有显示器或配置", L"连接显示器、扫描局域网或在下方手动添加。"));
            host.Children().Append(dirDyn.h.notices.back().Root());
        }
    }

    void AppendRenameEditor(StackPanel const& strip, std::wstring const& key)
    {
        renameField = MakeField(
            L"配置名称", renameDraft, L"输入新的配置名称", L"", false, false,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                renameDraft = t;
            },
            [this, alive = aliveFlag, key](std::wstring const& t) {
                if (!alive || !*alive) return;
                renameDraft = t;
                CommitRename(key);
            },
            [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                CancelRename();
            });
        strip.Children().Append(renameField->Root());
        dirDyn.h.buttons.push_back(MakeRowButton(L"保存", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag, key]() {
            if (!alive || !*alive) return;
            CommitRename(key);
        }));
        strip.Children().Append(dirDyn.h.buttons.back().Root());
        dirDyn.h.buttons.push_back(MakeRowButton(L"取消", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            CancelRename();
        }));
        strip.Children().Append(dirDyn.h.buttons.back().Root());
    }

    void AppendDeleteCard(StackPanel const& host, std::wstring const& key, std::wstring const& configName)
    {
        auto const& snap = Snap();
        StackPanel card = MakeVStack(8.0);
        card.Margin(UIThemeWin::ToThickness(14.0, 2.0, 0.0, 8.0));
        card.Children().Append(MakeText(
            L"删除配置「" + configName + L"」不可撤销。请输入完整的配置名称以启用确认。", TextRole::Warning, false));

        UIBase::Base12ConfirmOptions c{};
        c.title = L"删除配置";
        c.impactDescription = L"将从本机配置中移除「" + configName + L"」的名称、无线 ADB 与蓝牙配对信息，不影响显示器本身。";
        c.triggerLabel = L"删除配置…";
        c.confirmLabel = L"确认删除";
        c.cancelLabel = L"取消";
        c.isDestructive = true;
        c.requireInlineConfirm = true;
        c.accessibleName = L"删除配置 " + configName;
        std::string const profileId = ProfileIdFromKey(key);
        c.onConfirmed = [this, alive = aliveFlag, profileId, configName]() {
            if (!alive || !*alive) return;
            if (Util::Trim(deleteTyped) != configName) return;
            RemoveProfileById(profileId);
        };
        c.onCancelled = [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            CancelDelete();
        };
        dirDyn.h.confirms.push_back(UIBase::CreateBase12ConfirmTrigger(snap, std::move(c)));
        StackPanel confirmRoot = dirDyn.h.confirms.back().Root();
        confirmRoot.Visibility(Util::Trim(deleteTyped) == configName ? Visibility::Visible : Visibility::Collapsed);

        dirDyn.h.fields.push_back(MakeField(
            L"输入配置名称以确认", deleteTyped, configName, L"", false, false,
            [this, alive = aliveFlag, confirmRoot, configName](std::wstring const& t) {
                if (!alive || !*alive) return;
                deleteTyped = t;
                confirmRoot.Visibility(Util::Trim(t) == configName ? Visibility::Visible : Visibility::Collapsed);
            },
            {},
            [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                CancelDelete();
            }));
        card.Children().Append(dirDyn.h.fields.back().Root());
        card.Children().Append(confirmRoot);

        dirDyn.h.buttons.push_back(MakeRowButton(L"取消删除", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            CancelDelete();
        }));
        card.Children().Append(dirDyn.h.buttons.back().Root());
        host.Children().Append(card);
    }

    void AppendLiveRow(P4::DisplayIdentityItem const& item)
    {
        auto const& snap = Snap();
        StackPanel host = dirDyn.host;
        std::wstring const name = item.displayName.empty() ? std::wstring(L"显示器") : item.displayName;
        std::wstring summaryText = item.subtitle;
        if (item.isPrimary) summaryText += L" · 主屏";
        if (item.isSleeping) summaryText += L" · 已熄屏";
        if (item.kind == P4::DisplayIdentityKind::PeerOccupied) summaryText += L"（只读）";

        bool const isSmartRow = StartsWithW(item.stableKey, L"smart:");
        std::string const profileId = ProfileIdFromKey(item.stableKey);
        std::wstring const key = item.stableKey;
        bool const readOnly = item.isReadOnlyInSettings;

        UIBase::Base03RowOptions row{};
        row.title = name;
        row.summary = summaryText;
        row.iconGlyph = L"\uE7F4";
        row.mode = UIBase::Base03Mode::ReadOnly;
        row.showSeparator = true;
        row.accessibleName = name + L"，" + summaryText;

        StackPanel strip = MakeHStack(6.0);
        bool const renaming = isSmartRow && !renameKey.empty() && renameKey == key;
        if (renaming)
        {
            AppendRenameEditor(strip, key);
        }
        else
        {
            if (item.kind != P4::DisplayIdentityKind::PeerOccupied)
            {
                int const address = IdentifyAddress(key);
                dirDyn.h.buttons.push_back(MakeRowButton(L"识别", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, address]() {
                    if (!alive || !*alive) return;
                    if (address >= 0) PostCommand(TP::Command::IdentifyMonitor, address);
                }, address >= 0));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
            }
            if (!readOnly)
            {
                dirDyn.h.buttons.push_back(MakeRowButton(L"重新连接", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
                    if (!alive || !*alive) return;
                    PostCommand(TP::Command::Refresh, 0);
                }));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
            }
            if (isSmartRow && !readOnly)
            {
                dirDyn.h.buttons.push_back(MakeRowButton(L"重命名", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, key, name]() {
                    if (!alive || !*alive) return;
                    renameKey = key;
                    renameDraft = name;
                    deleteKey.clear();
                    dirForce = true;
                    ScheduleRefresh();
                }));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
                dirDyn.h.buttons.push_back(MakeRowButton(L"配置连接", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, profileId]() {
                    if (!alive || !*alive) return;
                    editProfileOverride = profileId;
                    draftsLoaded = false;
                    ScheduleRefresh();
                }));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
                dirDyn.h.buttons.push_back(MakeRowButton(L"绑定…", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, profileId]() {
                    if (!alive || !*alive) return;
                    BeginBindingFromProfile(profileId);
                }));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
                dirDyn.h.buttons.push_back(MakeRowButton(L"删除", UIBase::Base02Variant::Destructive, [this, alive = aliveFlag, key]() {
                    if (!alive || !*alive) return;
                    deleteKey = key;
                    deleteTyped.clear();
                    renameKey.clear();
                    dirForce = true;
                    ScheduleRefresh();
                }));
                strip.Children().Append(dirDyn.h.buttons.back().Root());
            }
        }
        row.trailingControl = MakeStrip(strip);
        dirDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
        host.Children().Append(dirDyn.h.rows.back().Root());

        if (isSmartRow && !deleteKey.empty() && deleteKey == key)
        {
            std::wstring configName = name;
            if (auto* prof = FindProfile(profileId)) configName = Util::Trim(prof->name);
            AppendDeleteCard(host, key, configName);
        }
    }

    void AppendOfflineRow(Config::MonitorProfile const& prof)
    {
        auto const& snap = Snap();
        StackPanel host = dirDyn.host;
        std::wstring const key = L"profile:" + Util::Utf8ToWide(prof.id);
        std::wstring const name = prof.name.empty() ? std::wstring(L"未命名配置") : prof.name;
        std::wstring summaryText = L"历史配置 · 当前无对应屏幕（保留，不会自动删除）";
        if (!prof.adbAddress.empty()) summaryText += L" · ADB " + prof.adbAddress;

        UIBase::Base03RowOptions row{};
        row.title = name;
        row.summary = summaryText;
        row.iconGlyph = L"\uE7F4";
        row.mode = UIBase::Base03Mode::ReadOnly;
        row.showSeparator = true;
        row.accessibleName = name + L"，" + summaryText;

        StackPanel strip = MakeHStack(6.0);
        std::string const profileId = prof.id;
        if (!renameKey.empty() && renameKey == key)
        {
            AppendRenameEditor(strip, key);
        }
        else
        {
            dirDyn.h.buttons.push_back(MakeRowButton(L"重命名", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, key, name]() {
                if (!alive || !*alive) return;
                renameKey = key;
                renameDraft = name;
                deleteKey.clear();
                dirForce = true;
                ScheduleRefresh();
            }));
            strip.Children().Append(dirDyn.h.buttons.back().Root());
            dirDyn.h.buttons.push_back(MakeRowButton(L"配置连接", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, profileId]() {
                if (!alive || !*alive) return;
                editProfileOverride = profileId;
                draftsLoaded = false;
                ScheduleRefresh();
            }));
            strip.Children().Append(dirDyn.h.buttons.back().Root());
            dirDyn.h.buttons.push_back(MakeRowButton(L"删除", UIBase::Base02Variant::Destructive, [this, alive = aliveFlag, key]() {
                if (!alive || !*alive) return;
                deleteKey = key;
                deleteTyped.clear();
                renameKey.clear();
                dirForce = true;
                ScheduleRefresh();
            }));
            strip.Children().Append(dirDyn.h.buttons.back().Root());
        }
        row.trailingControl = MakeStrip(strip);
        dirDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
        host.Children().Append(dirDyn.h.rows.back().Root());

        if (!deleteKey.empty() && deleteKey == key)
        {
            AppendDeleteCard(host, key, Util::Trim(prof.name));
        }
    }

    void CancelRename()
    {
        renameKey.clear();
        renameDraft.clear();
        dirForce = true;
        ScheduleRefresh();
    }

    void CancelDelete()
    {
        deleteKey.clear();
        deleteTyped.clear();
        dirForce = true;
        ScheduleRefresh();
    }

    void CommitRename(std::wstring const& key)
    {
        std::wstring const name = Util::Trim(renameDraft);
        if (name.empty())
        {
            if (renameField) renameField->SetError(L"名称不能为空");
            return;
        }
        if (name.size() > 39)
        {
            if (renameField) renameField->SetError(L"名称过长（最多 39 个字符）");
            return;
        }
        std::string const id = ProfileIdFromKey(key);
        auto list = Config::LoadMonitors();
        bool found = false;
        bool changed = false;
        for (auto& p : list)
        {
            if (p.id != id) continue;
            found = true;
            if (p.name != name)
            {
                p.name = name;
                changed = true;
            }
            break;
        }
        if (!found)
        {
            if (renameField) renameField->SetError(L"未找到该配置，可能已被删除");
            return;
        }
        if (changed && !SaveProfiles(list))
        {
            if (renameField) renameField->SetError(L"保存失败，请稍后重试");
            return;
        }
        renameKey.clear();
        renameDraft.clear();
        dirForce = true;
        ScheduleRefresh();
    }

    void RemoveProfileById(std::string const& id)
    {
        auto list = Config::LoadMonitors();
        auto const before = list.size();
        list.erase(
            std::remove_if(list.begin(), list.end(), [&id](Config::MonitorProfile const& p) { return p.id == id; }),
            list.end());
        if (list.size() == before)
        {
            CancelDelete();
            return;
        }
        if (SaveProfiles(list))
        {
            auto const selectedId = Config::SelectedMonitorId();
            if (selectedId.has_value() && *selectedId == id)
            {
                Config::SetSelectedMonitorId(std::nullopt);
            }
            if (editProfileOverride == id) editProfileOverride.clear();
            draftsLoaded = false;
            if (bindSourceKey.size() > 0) bindSourceKey.clear();
        }
        deleteKey.clear();
        deleteTyped.clear();
        dirForce = true;
        ScheduleRefresh();
    }

    // ---- LAN scan (D16) ----
    void UpdateLanProgress()
    {
        if (!lanProgressHost) return;
        bool const show = lanScanning || !lanMessage.empty();
        lanProgressHost.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        lanProgress.Update(
            lanScanning ? UIBase::Base11Stage::Indeterminate : UIBase::Base11Stage::Completed,
            std::nullopt, std::nullopt, lanMessage);
        lanScanBtn.SetBusy(lanScanning);
        lanScanBtn.SetEnabled(!lanScanning);
    }

    void StartLanScan()
    {
        if (lanScanning) return;
        lanScanning = true;
        lanMessage = L"正在扫描局域网 TCP 5555 并读取已连接的 adb 设备…";
        UpdateLanProgress();
        RunAsync<std::vector<std::string>>(
            []() {
                std::vector<std::string> out;
                std::unordered_set<std::string> seen;
                auto pushWide = [&out, &seen](std::wstring const& raw) {
                    auto norm = BleProtocol::NormalizeAdbAddress(Util::WideToUtf8(raw));
                    if (norm && seen.insert(*norm).second) out.push_back(*norm);
                };
                for (auto const& addr : Adb::ConnectedDevices()) pushWide(addr);
                for (auto const& addr : LanScanner::ScanAdbMonitors()) pushWide(addr);
                return out;
            },
            [this, alive = aliveFlag](std::vector<std::string> const& found) {
                if (!alive || !*alive) return;
                lanScanning = false;
                if (modelDirty || profiles.empty()) profiles = Config::LoadMonitors();
                std::unordered_set<std::string> assigned;
                for (auto const& p : profiles)
                {
                    auto norm = BleProtocol::NormalizeAdbAddress(Util::WideToUtf8(p.adbAddress));
                    if (norm) assigned.insert(*norm);
                }
                unassignedIps.clear();
                for (auto const& ip : found)
                {
                    if (!assigned.contains(ip)) unassignedIps.push_back(ip);
                }
                lanMessage = L"扫描完成：发现 " + std::to_wstring(found.size()) + L" 个地址，其中 "
                    + std::to_wstring(unassignedIps.size()) + L" 个尚未分配给任何配置";
                UpdateLanProgress();
                ipPoolDyn.sig.clear();
                ScheduleRefresh();
            });
    }

    // ==================================================================
    // Display-06 · binding / transfer / swap / unbind (config <-> physical screen)
    // ==================================================================
    void BuildBindingGroup()
    {
        StackPanel body = MakeVStack(10.0);
        body.Children().Append(MakeText(
            L"这里调整的是「哪份配置属于哪块物理屏幕」，与「排列」页的屏幕位置、坐标和校准完全无关；互换绑定不会移动任何屏幕。",
            TextRole::Caption, true));
        StackPanel linkRow = MakeHStack(8.0);
        UIBase::Base02Button openLayout = MakeBtn(L"前往排列与校准", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            if (cb.openLayoutPage) cb.openLayoutPage();
        });
        staticButtons.push_back(openLayout);
        linkRow.Children().Append(openLayout.Root());
        body.Children().Append(linkRow);
        bindDyn.host = MakeVStack(6.0);
        body.Children().Append(bindDyn.host);
        groupBinding = MakeGroup(body, L"配置与屏幕绑定", L"点击选择来源，再点击目标屏幕；也可用键盘选项列表完成绑定");
    }

    std::vector<UIBase::Base02Button> staticButtons;

    std::wstring ProfileNameById(std::wstring const& wideId)
    {
        std::string const id = Util::WideToUtf8(wideId);
        if (auto* p = FindProfile(id)) return p->name.empty() ? std::wstring(L"未命名配置") : p->name;
        return L"未知配置";
    }

    std::vector<P4::BindingEndpoint> BuildEndpoints()
    {
        EnsureModel();
        std::vector<P4::BindingEndpoint> eps;
        for (auto const& d : displays)
        {
            P4::BindingEndpoint ep;
            if (d.isBuiltin)
            {
                ep.kind = P4::BindingTargetKind::Builtin;
                ep.stableKey = d.stableKey.empty() ? (L"builtin:" + d.gdiDeviceName) : d.stableKey;
            }
            else if (d.IsConfigurableSmartMonitor())
            {
                ep.kind = P4::BindingTargetKind::ExternalSmart;
                ep.stableKey = d.stableKey;
            }
            else
            {
                continue; // generic DDC / gamma screens have no config profile to bind
            }
            auto it = mapping.monitorIdByDisplayKey.find(d.stableKey);
            if (it != mapping.monitorIdByDisplayKey.end() && !d.isBuiltin)
            {
                ep.isBound = true;
                ep.boundConfigId = Util::Utf8ToWide(it->second);
            }
            std::wstring title = d.friendlyName.empty() ? std::wstring(L"显示器") : d.friendlyName;
            if (!d.spatialTag.empty()) title = d.spatialTag + L" · " + title;
            if (d.isBuiltin) title += L"（内置，只读）";
            else if (ep.isBound) title += L"（配置：" + ProfileNameById(ep.boundConfigId) + L"）";
            else title += L"（未绑定配置）";
            ep.displayName = title;
            eps.push_back(std::move(ep));
        }
        for (int i = 0; i < MonitorCount(); ++i)
        {
            auto const& tab = state.monitors[i];
            if (!tab.isAutoSoftDisconnected) continue;
            P4::BindingEndpoint ep;
            ep.kind = P4::BindingTargetKind::PeerOccupied;
            ep.stableKey = L"peer:" + TabStableId(tab);
            ep.displayName = UITransition::Text(tab.name) + L"（异机占用，只读）";
            ep.isBound = true;
            ep.boundConfigId = TabStableId(tab);
            eps.push_back(std::move(ep));
        }
        return eps;
    }

    P4::BindingEndpoint const* FindEndpoint(std::vector<P4::BindingEndpoint> const& eps, std::wstring const& key) const
    {
        for (auto const& e : eps)
        {
            if (e.stableKey == key) return &e;
        }
        return nullptr;
    }

    void BeginBindingFromProfile(std::string const& profileId)
    {
        EnsureModel();
        std::wstring const wid = Util::Utf8ToWide(profileId);
        for (auto const& kv : mapping.monitorIdByDisplayKey)
        {
            if (kv.second == profileId)
            {
                bindSourceKey = kv.first;
                bindNotice.clear();
                bindDyn.sig.clear();
                ScheduleRefresh();
                return;
            }
        }
        bindNotice.kind = UIBase::Base10NoticeKind::Recoverable;
        bindNotice.title = L"该配置当前没有对应的物理屏幕";
        bindNotice.reason = L"请先连接对应显示器，或在下方选择一块未绑定的屏幕作为来源。";
        (void)wid;
        bindDyn.sig.clear();
        ScheduleRefresh();
    }

    void SetBindNotice(UIBase::Base10NoticeKind kind, std::wstring title, std::wstring reason)
    {
        bindNotice.kind = kind;
        bindNotice.title = std::move(title);
        bindNotice.reason = std::move(reason);
        bindDyn.sig.clear();
        ScheduleRefresh();
    }

    bool PersistBindingResult(P4::BindingSwapResult const& res)
    {
        auto list = Config::LoadMonitors();
        bool changed = false;
        P4::BindingEndpoint const* pair[2] = { &res.first, &res.second };
        for (auto const* ep : pair)
        {
            if (!ep->isBound) continue;
            std::string const pid = Util::WideToUtf8(ep->boundConfigId);
            for (auto& p : list)
            {
                if (p.id != pid) continue;
                if (p.linkedDisplayKey != ep->stableKey || !p.manualDisplayOverride)
                {
                    p.linkedDisplayKey = ep->stableKey;
                    p.manualDisplayOverride = true;
                    changed = true;
                }
            }
        }
        if (!changed) return true;
        return SaveProfiles(list);
    }

    void ApplyBinding(std::wstring const& sourceKey, std::wstring const& targetKey)
    {
        auto const eps = BuildEndpoints();
        auto const* src = FindEndpoint(eps, sourceKey);
        auto const* dst = FindEndpoint(eps, targetKey);
        if (!src || !dst)
        {
            SetBindNotice(UIBase::Base10NoticeKind::Recoverable, L"屏幕已变化", L"来源或目标屏幕已不存在，请重新选择。");
            bindSourceKey.clear();
            return;
        }
        auto const check = P4::BindingTransferValidator::Validate(*src, *dst);
        if (!check.allowed)
        {
            SetBindNotice(UIBase::Base10NoticeKind::Restricted, L"无法绑定", check.message);
            return;
        }
        if (!src->isBound && !dst->isBound)
        {
            SetBindNotice(UIBase::Base10NoticeKind::Empty, L"没有可转移的配置", L"两块屏幕当前都没有绑定配置。");
            return;
        }
        auto const result = P4::BindingTransferValidator::ApplyConfigBindingSwap(*src, *dst);
        if (!result.applied)
        {
            SetBindNotice(UIBase::Base10NoticeKind::Restricted, L"无法绑定", check.message);
            return;
        }
        if (!PersistBindingResult(result))
        {
            SetBindNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"配置未能写入，请稍后重试。");
            return;
        }
        bindSourceKey.clear();
        SetBindNotice(UIBase::Base10NoticeKind::Empty, BindingActionLabel(check.action) + L"完成",
            check.message + L"。屏幕的物理位置与排列坐标保持不变。");
        dirDyn.sig.clear();
    }

    void UnbindEndpoint(std::wstring const& key)
    {
        auto const eps = BuildEndpoints();
        auto const* ep = FindEndpoint(eps, key);
        if (!ep || ep->IsReadOnly())
        {
            SetBindNotice(UIBase::Base10NoticeKind::Restricted, L"无法解除绑定",
                ep ? L"内置屏与异机占用屏为只读，不支持绑定变更。" : L"屏幕已不存在。");
            return;
        }
        if (!ep->isBound)
        {
            SetBindNotice(UIBase::Base10NoticeKind::Empty, L"该屏幕没有绑定配置", L"无需解除绑定。");
            return;
        }
        auto list = Config::LoadMonitors();
        std::string const pid = Util::WideToUtf8(ep->boundConfigId);
        bool changed = false;
        for (auto& p : list)
        {
            if (p.id != pid) continue;
            p.linkedDisplayKey.clear();
            p.manualDisplayOverride = false;
            changed = true;
        }
        if (changed && !SaveProfiles(list))
        {
            SetBindNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"配置未能写入，请稍后重试。");
            return;
        }
        bindSourceKey.clear();
        SetBindNotice(UIBase::Base10NoticeKind::Empty, L"已解除绑定",
            L"该配置恢复为自动匹配屏幕；屏幕的物理位置与排列坐标保持不变。");
        dirDyn.sig.clear();
    }

    void UpdateBinding(bool force)
    {
        auto const eps = BuildEndpoints();
        std::wstring sig = L"S:" + bindSourceKey + L"|N:" + bindNotice.title + bindNotice.reason
            + L"|" + std::to_wstring(Snap().sequence) + L"|" + ProfilesSignature() + L"|";
        for (auto const& e : eps)
        {
            sig += e.stableKey + L"=" + e.boundConfigId + (e.isBound ? L"1" : L"0") + L";";
        }
        if (!force && sig == bindDyn.sig) return;
        bindDyn.sig = sig;
        RebuildBinding(eps);
    }

    void RebuildBinding(std::vector<P4::BindingEndpoint> const& eps)
    {
        bindDyn.Reset();
        auto const& snap = Snap();
        StackPanel host = bindDyn.host;

        if (!bindNotice.empty())
        {
            bindDyn.h.notices.push_back(MakeNotice(bindNotice.kind, bindNotice.title, bindNotice.reason));
            host.Children().Append(bindDyn.h.notices.back().Root());
        }

        P4::BindingEndpoint const* source = bindSourceKey.empty() ? nullptr : FindEndpoint(eps, bindSourceKey);
        if (!bindSourceKey.empty() && !source)
        {
            bindSourceKey.clear();
        }

        if (eps.empty())
        {
            bindDyn.h.notices.push_back(MakeNotice(
                UIBase::Base10NoticeKind::Empty, L"没有可绑定的屏幕", L"连接智能显示器后可在此调整配置与屏幕的对应关系。"));
            host.Children().Append(bindDyn.h.notices.back().Root());
            return;
        }

        if (source)
        {
            host.Children().Append(MakeText(
                L"已选择来源：" + source->displayName + L"。请选择目标屏幕，或使用下方键盘选项列表。", TextRole::Emphasis, false));
        }

        for (auto const& ep : eps)
        {
            UIBase::Base03RowOptions row{};
            row.title = ep.displayName;
            row.iconGlyph = L"\uE7F4";
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.showSeparator = true;
            row.accessibleName = ep.displayName;
            StackPanel strip = MakeHStack(6.0);
            std::wstring const key = ep.stableKey;

            if (ep.IsReadOnly())
            {
                row.summary = ep.kind == P4::BindingTargetKind::Builtin
                    ? L"内置屏只读，不支持绑定转移"
                    : L"异机占用屏只读，不支持绑定转移";
            }
            else if (!source)
            {
                row.summary = ep.isBound ? L"已绑定配置" : L"未绑定配置";
                bindDyn.h.buttons.push_back(MakeRowButton(L"选为来源", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, key]() {
                    if (!alive || !*alive) return;
                    bindSourceKey = key;
                    bindNotice.clear();
                    bindDyn.sig.clear();
                    ScheduleRefresh();
                }));
                strip.Children().Append(bindDyn.h.buttons.back().Root());
                if (ep.isBound)
                {
                    bindDyn.h.buttons.push_back(MakeRowButton(L"解除绑定", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag, key]() {
                        if (!alive || !*alive) return;
                        UnbindEndpoint(key);
                    }));
                    strip.Children().Append(bindDyn.h.buttons.back().Root());
                }
            }
            else if (ep.stableKey == source->stableKey)
            {
                row.summary = L"当前来源";
                bindDyn.h.buttons.push_back(MakeRowButton(L"取消选择", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
                    if (!alive || !*alive) return;
                    bindSourceKey.clear();
                    bindNotice.clear();
                    bindDyn.sig.clear();
                    ScheduleRefresh();
                }));
                strip.Children().Append(bindDyn.h.buttons.back().Root());
            }
            else
            {
                auto const check = P4::BindingTransferValidator::Validate(*source, ep);
                row.summary = check.message;
                std::wstring const srcKey = source->stableKey;
                bindDyn.h.buttons.push_back(MakeRowButton(
                    check.allowed ? BindingActionLabel(check.action) + L"到此屏" : std::wstring(L"不可用"),
                    check.allowed ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined,
                    [this, alive = aliveFlag, srcKey, key]() {
                        if (!alive || !*alive) return;
                        ApplyBinding(srcKey, key);
                    },
                    check.allowed));
                strip.Children().Append(bindDyn.h.buttons.back().Root());
            }
            row.trailingControl = MakeStrip(strip);
            bindDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            host.Children().Append(bindDyn.h.rows.back().Root());
        }

        if (source)
        {
            // Keyboard-accessible equivalent of the click flow (D17).
            auto const options = P4::BindingTransferValidator::BuildKeyboardOptions(*source, eps);
            host.Children().Append(MakeText(L"绑定到…（键盘选项）", TextRole::Emphasis, false));
            UIBase::Base05OptionGroupOptions o{};
            o.selectionMode = UIBase::Base05SelectionMode::Single;
            o.accessibleName = L"绑定到目标屏幕";
            for (auto const& opt : options)
            {
                UIBase::Base05OptionItem item{};
                item.id = Util::WideToUtf8(opt.targetStableKey);
                std::wstring label = opt.label + L" · " + BindingActionLabel(opt.action);
                if (!opt.enabled)
                {
                    auto const* target = FindEndpoint(eps, opt.targetStableKey);
                    label += L"（不可用";
                    if (target) label += L"：" + P4::BindingTransferValidator::Validate(*source, *target).message;
                    label += L"）";
                }
                item.label = label;
                item.enabled = opt.enabled;
                item.accessibleName = label;
                o.items.push_back(std::move(item));
            }
            std::wstring const srcKey = source->stableKey;
            o.onSelectionRequested = [this, alive = aliveFlag, srcKey](std::string const& id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired) return;
                ApplyBinding(srcKey, Util::Utf8ToWide(id));
            };
            bindDyn.h.options.push_back(UIBase::CreateBase05OptionGroup(snap, std::move(o)));
            host.Children().Append(MakeStrip(bindDyn.h.options.back().Root()));
        }
    }

    // ==================================================================
    // Display-07 · wireless ADB (draft -> commit only on Save / Connect)
    // ==================================================================
    Border adbProgressHost{ nullptr };
    Border bleProgressHost{ nullptr };
    StackPanel bleScanListHost{ nullptr };
    TextBlock bleScanStatusText{ nullptr };
    TextBlock bleDeployHint{ nullptr };
    TextBlock adbHint{ nullptr };
    SteadyClock::time_point repairClickedAt{};

    void BuildAdbGroup()
    {
        StackPanel body = MakeVStack(10.0);

        adbToggle = UIBase::Base04ToggleControl(Snap(), false, false);
        adbToggle->SetAccessibleName(L"启用无线 ADB");
        adbToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            OnAdbToggleRequested(desired);
        });
        StackPanel toggleRow = MakeHStack(10.0);
        toggleRow.Children().Append(adbToggle->Root());
        toggleRow.Children().Append(MakeText(L"启用无线 ADB 通道", TextRole::Body, true));
        body.Children().Append(toggleRow);

        adbField = MakeField(
            L"显示器 IP 地址（可含端口）", L"", L"192.168.3.160 或 192.168.3.160:5555",
            L"仅为草稿：点击「保存」或「连接并测速」后才会写入配置；缺省端口为 5555", false, true,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                adbDraft.SetDraft(t);
                if (Util::Trim(t).empty())
                {
                    adbField.SetError(L"");
                }
                else
                {
                    auto const v = adbDraft.ValidateDraft();
                    adbField.SetError(v.valid ? std::wstring() : v.message);
                }
            },
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                adbDraft.SetDraft(t);
                SaveAdb(false);
            },
            [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                adbDraft.DiscardDraft();
                adbField.SetText(adbDraft.DraftText());
                adbField.SetError(L"");
            });
        body.Children().Append(adbField.Root());

        adbSaveBtn = MakeBtn(L"保存", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            SaveAdb(false);
        });
        adbConnectBtn = MakeBtn(L"连接并测速", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            SaveAdb(true);
        });
        StackPanel btnRow = MakeHStack(8.0);
        btnRow.Children().Append(adbSaveBtn.Root());
        btnRow.Children().Append(adbConnectBtn.Root());
        body.Children().Append(MakeStrip(btnRow));

        adbProgress = MakeProgress(L"连接与测速");
        adbProgressHost = Border();
        adbProgressHost.Child(adbProgress.Root());
        adbProgressHost.Visibility(Visibility::Collapsed);
        body.Children().Append(adbProgressHost);

        adbReadout = MakeReadout(L"连接状态");
        body.Children().Append(adbReadout.Root());

        adbNoticeHost = Border();
        adbNoticeHost.Visibility(Visibility::Collapsed);
        body.Children().Append(adbNoticeHost);

        body.Children().Append(MakeText(L"局域网扫描发现的未分配地址", TextRole::Emphasis, true));
        ipPoolDyn.host = MakeVStack(6.0);
        body.Children().Append(ipPoolDyn.host);

        groupAdb = MakeGroup(body, L"无线 ADB（Display-07）", L"局域网内通过 ADB 连接显示器；地址与端口在保存前仅作草稿");
    }

    void ShowAdbNotice(UIBase::Base10NoticeKind kind, std::wstring const& title, std::wstring const& reason)
    {
        adbNotice = MakeNotice(kind, title, reason);
        adbNoticeHost.Child(adbNotice->Root());
        adbNoticeHost.Visibility(Visibility::Visible);
    }

    void ClearAdbNotice()
    {
        adbNotice.reset();
        if (adbNoticeHost)
        {
            adbNoticeHost.Child(nullptr);
            adbNoticeHost.Visibility(Visibility::Collapsed);
        }
    }

    void OnAdbToggleRequested(bool desired)
    {
        std::string const pid = ResolveEditProfileId();
        auto list = Config::LoadMonitors();
        Config::MonitorProfile* prof = nullptr;
        for (auto& p : list)
        {
            if (p.id == pid) prof = &p;
        }
        if (!prof)
        {
            ShowAdbNotice(UIBase::Base10NoticeKind::Recoverable, L"未找到配置", L"请先选择一块智能显示器或历史配置。");
            return;
        }
        if (desired && !adbDraft.Committed().has_value())
        {
            adbField.SetError(L"请先填写并保存有效的地址");
            ShowAdbNotice(UIBase::Base10NoticeKind::Recoverable, L"无法启用无线 ADB", L"请先填写并保存有效的显示器 IP 地址。");
            if (adbToggle) adbToggle->SetConfirmedValue(prof->adbEnabled, true, false, false);
            return;
        }
        ClearAdbNotice();
        prof->adbEnabled = desired;
        if (desired && adbDraft.Committed().has_value())
        {
            auto const norm = Config::Normalize(adbDraft.Committed()->Format());
            if (norm.has_value()) prof->adbAddress = *norm;
        }
        SaveProfiles(list);
        dirDyn.sig.clear();
        ScheduleRefresh();
    }

    void SaveAdb(bool probe)
    {
        std::string const pid = ResolveEditProfileId();
        if (pid.empty())
        {
            ShowAdbNotice(UIBase::Base10NoticeKind::Recoverable, L"未选择配置", L"请先选择一块智能显示器或历史配置。");
            return;
        }
        auto const v = adbDraft.CommitDraft();
        if (!v.valid)
        {
            adbField.SetError(v.message);
            return;
        }
        adbField.SetError(L"");
        adbField.SetText(adbDraft.DraftText());
        auto const norm = Config::Normalize(v.normalized);
        if (!norm.has_value())
        {
            adbField.SetError(L"请输入有效的显示器 IPv4 地址（例如 192.168.3.160:5555）");
            return;
        }

        auto list = Config::LoadMonitors();
        bool found = false;
        for (auto& p : list)
        {
            if (p.id != pid) continue;
            p.adbEnabled = true;
            p.adbAddress = *norm;
            found = true;
        }
        if (!found)
        {
            ShowAdbNotice(UIBase::Base10NoticeKind::Recoverable, L"未找到配置", L"该配置可能已被删除。");
            return;
        }
        if (!SaveProfiles(list))
        {
            ShowAdbNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"配置未能写入，请稍后重试。");
            return;
        }
        ClearAdbNotice();
        std::string const ipUtf8 = Util::WideToUtf8(*norm);
        unassignedIps.erase(std::remove(unassignedIps.begin(), unassignedIps.end(), ipUtf8), unassignedIps.end());
        ipPoolDyn.sig.clear();
        dirDyn.sig.clear();

        if (probe)
        {
            StartAdbProbe(pid, *norm);
        }
        else
        {
            auto& rt = adbRuntime[pid];
            rt.state = AdbRuntime::State::Unverified;
            rt.latencyMs = -1;
            rt.message = L"已保存，尚未测速";
        }
        ScheduleRefresh();
    }

    void StartAdbProbe(std::string const& pid, std::wstring const& address)
    {
        auto& rt = adbRuntime[pid];
        rt.state = AdbRuntime::State::Connecting;
        rt.latencyMs = -1;
        rt.message = L"正在连接并测速…";
        UpdateAdbWidgets();
        RunAsync<Adb::ProbeResult>(
            [address]() { return Adb::Probe(address); },
            [this, alive = aliveFlag, pid](Adb::ProbeResult const& probeResult) {
                if (!alive || !*alive) return;
                auto& r = adbRuntime[pid];
                if (probeResult.online)
                {
                    r.state = AdbRuntime::State::Connected;
                    r.latencyMs = probeResult.latencyMs.value_or(0);
                    r.message = r.latencyMs > 0
                        ? (L"已连接 · " + std::to_wstring(r.latencyMs) + L" ms")
                        : std::wstring(L"已连接");
                }
                else
                {
                    r.state = AdbRuntime::State::Failed;
                    r.latencyMs = -1;
                    r.message = probeResult.errorDetail.empty()
                        ? std::wstring(L"无法连接到显示器无线 ADB，请确认网络与端口 5555")
                        : probeResult.errorDetail;
                }
                UpdateAdbWidgets();
            });
    }

    void UpdateAdbWidgets()
    {
        std::string const pid = ResolveEditProfileId();
        if (pid.empty() || !adbProgressHost) return;
        auto const it = adbRuntime.find(pid);
        AdbRuntime rt;
        if (it != adbRuntime.end()) rt = it->second;

        // The tray-side channel flag is authoritative for "connected" once it reports online.
        if (rt.state != AdbRuntime::State::Connecting)
        {
            for (int i = 0; i < MonitorCount(); ++i)
            {
                auto const& tab = state.monitors[i];
                if (tab.backend == TP::DisplayBackend::Smart && tab.adbOnline &&
                    P4::Detail::AsciiToWide(tab.id, std::size(tab.id)) == Util::Utf8ToWide(pid))
                {
                    rt.state = AdbRuntime::State::Connected;
                    if (rt.message.empty()) rt.message = L"通道在线";
                    break;
                }
            }
        }

        bool const connecting = rt.state == AdbRuntime::State::Connecting;
        adbProgressHost.Visibility(connecting ? Visibility::Visible : Visibility::Collapsed);
        if (connecting) adbProgress.Update(UIBase::Base11Stage::Indeterminate, std::nullopt, std::nullopt, rt.message);

        std::wstring value = L"未验证";
        UIBase::Base09Credibility cred = UIBase::Base09Credibility::Unknown;
        UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;
        switch (rt.state)
        {
        case AdbRuntime::State::Connected:
            value = L"已连接";
            cred = UIBase::Base09Credibility::Normal;
            tone = UITheme::SemanticTone::Positive;
            break;
        case AdbRuntime::State::Connecting:
            value = L"连接中";
            cred = UIBase::Base09Credibility::Stale;
            break;
        case AdbRuntime::State::Failed:
            value = L"连接失败";
            cred = UIBase::Base09Credibility::Error;
            tone = UITheme::SemanticTone::Error;
            break;
        case AdbRuntime::State::Unverified:
            break;
        }
        adbReadout.Update(
            value,
            rt.latencyMs > 0 ? std::wstring(L"ms") : std::wstring(),
            cred,
            rt.message,
            tone);
        if (rt.latencyMs > 0)
        {
            adbReadout.Update(std::to_wstring(rt.latencyMs), L"ms", cred, value + L" · " + rt.message, tone);
        }
        adbSaveBtn.SetEnabled(!connecting);
        adbConnectBtn.SetEnabled(!connecting);
        adbConnectBtn.SetBusy(connecting);
    }

    void UpdateIpPool(bool force)
    {
        std::string const pid = ResolveEditProfileId();
        std::wstring sig = Util::Utf8ToWide(pid) + L"|" + std::to_wstring(Snap().sequence);
        for (auto const& ip : unassignedIps) sig += L"," + Util::Utf8ToWide(ip);
        if (!force && sig == ipPoolDyn.sig) return;
        ipPoolDyn.sig = sig;
        ipPoolDyn.Reset();
        auto const& snap = Snap();
        if (unassignedIps.empty())
        {
            ipPoolDyn.host.Children().Append(MakeText(
                lanMessage.empty() ? L"尚未扫描。点击上方「局域网扫描」查找未分配的显示器地址。"
                                   : L"没有未分配的地址。",
                TextRole::Caption, false));
            return;
        }
        for (auto const& ip : unassignedIps)
        {
            std::wstring const wip = Util::Utf8ToWide(ip);
            UIBase::Base03RowOptions row{};
            row.title = wip;
            row.summary = L"未分配给任何配置";
            row.iconGlyph = L"\uE839";
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.showSeparator = true;
            ipPoolDyn.h.buttons.push_back(MakeRowButton(
                L"填入地址", UIBase::Base02Variant::Outlined,
                [this, alive = aliveFlag, wip]() {
                    if (!alive || !*alive) return;
                    adbDraft.SetDraft(wip);
                    adbField.SetText(wip);
                    auto const v = adbDraft.ValidateDraft();
                    adbField.SetError(v.valid ? std::wstring() : v.message);
                },
                !pid.empty()));
            row.trailingControl = ipPoolDyn.h.buttons.back().Root();
            ipPoolDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            ipPoolDyn.host.Children().Append(ipPoolDyn.h.rows.back().Root());
        }
    }

    // ==================================================================
    // Display-08 · Bluetooth pairing (auto deploy via ADB / manual / scan / auth repair)
    // ==================================================================
    void BuildBleGroup()
    {
        StackPanel body = MakeVStack(10.0);

        bleToggle = UIBase::Base04ToggleControl(Snap(), false, false);
        bleToggle->SetAccessibleName(L"启用蓝牙（BLE）");
        bleToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            OnBleToggleRequested(desired);
        });
        StackPanel toggleRow = MakeHStack(10.0);
        toggleRow.Children().Append(bleToggle->Root());
        toggleRow.Children().Append(MakeText(L"启用蓝牙（BLE）通道", TextRole::Body, true));
        body.Children().Append(toggleRow);

        blePreview = MakeReadout(L"已保存的配对信息（已脱敏）");
        body.Children().Append(blePreview.Root());

        bleAuthDyn.host = MakeVStack(6.0);
        body.Children().Append(bleAuthDyn.host);

        bleDeployHint = MakeText(
            L"自动部署：通过已保存的无线 ADB 地址，在显示器端安装蓝牙服务并写入配对 Token（一次性，不可撤销）。",
            TextRole::Caption, true);
        body.Children().Append(bleDeployHint);
        bleDeployBtn = MakeBtn(L"通过 ADB 自动部署", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            StartBleDeploy();
        });
        body.Children().Append(bleDeployBtn.Root());

        bleProgress = MakeProgress(L"蓝牙自动部署");
        bleProgressHost = Border();
        bleProgressHost.Child(bleProgress.Root());
        bleProgressHost.Visibility(Visibility::Collapsed);
        body.Children().Append(bleProgressHost);

        body.Children().Append(MakeText(L"手动配对", TextRole::Emphasis, true));
        bleIdField = MakeField(
            L"设备短 ID（8 位十六进制，可留空自动匹配）", L"", L"A3F9-1C02", L"", false, true,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                bleIdDraft = t;
                bleIdField.SetError(L"");
            },
            {}, {});
        bleAddrField = MakeField(
            L"蓝牙地址（可由扫描回填）", L"", L"AA:BB:CC:DD:EE:FF", L"", false, true,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                bleAddrDraft = t;
                bleAddrField.SetError(L"");
            },
            {}, {});
        bleTokenField = MakeField(
            L"配对 Token（留空则保持已保存值）", L"", L"输入后不会再显示", L"Token 仅用于配对，不会显示、记录或写入提示信息", true, false,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                bleTokenDraft = t;
                bleTokenField.SetError(L"");
            },
            {}, {});
        body.Children().Append(bleIdField.Root());
        body.Children().Append(bleAddrField.Root());
        body.Children().Append(bleTokenField.Root());

        bleSaveBtn = MakeBtn(L"保存配对信息", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            SaveBleManual();
        });
        bleScanBtn = MakeBtn(L"扫描附近蓝牙", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            ToggleBleScan();
        });
        StackPanel btnRow = MakeHStack(8.0);
        btnRow.Children().Append(bleSaveBtn.Root());
        btnRow.Children().Append(bleScanBtn.Root());
        body.Children().Append(MakeStrip(btnRow));

        bleScanStatusText = MakeText(L"", TextRole::Caption, true);
        bleScanStatusText.Visibility(Visibility::Collapsed);
        body.Children().Append(bleScanStatusText);
        bleDevicesDyn.host = MakeVStack(6.0);
        body.Children().Append(bleDevicesDyn.host);

        bleNoticeHost = Border();
        bleNoticeHost.Visibility(Visibility::Collapsed);
        body.Children().Append(bleNoticeHost);

        groupBle = MakeGroup(body, L"蓝牙配对（Display-08）", L"凭据只交给配对处理器；界面与日志始终脱敏");
    }

    void ShowBleNotice(UIBase::Base10NoticeKind kind, std::wstring const& title, std::wstring const& reason)
    {
        bleNotice = MakeNotice(kind, title, reason);
        bleNoticeHost.Child(bleNotice->Root());
        bleNoticeHost.Visibility(Visibility::Visible);
    }

    void ClearBleNotice()
    {
        bleNotice.reset();
        if (bleNoticeHost)
        {
            bleNoticeHost.Child(nullptr);
            bleNoticeHost.Visibility(Visibility::Collapsed);
        }
    }

    static bool IsPairedProfile(Config::MonitorProfile const& p)
    {
        if (!BleProtocol::IsValidToken(p.bleToken)) return false;
        if (p.bleToken != std::string(BleProtocol::kDefaultBleToken)) return true;
        if (BleProtocol::NormalizeDeviceId(p.bleDeviceId).has_value()) return true;
        if (BleProtocol::ParseBluetoothAddress(p.bleAddress).has_value()) return true;
        return false;
    }

    void OnBleToggleRequested(bool desired)
    {
        std::string const pid = ResolveEditProfileId();
        auto list = Config::LoadMonitors();
        Config::MonitorProfile* prof = nullptr;
        for (auto& p : list)
        {
            if (p.id == pid) prof = &p;
        }
        if (!prof)
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"未找到配置", L"请先选择一块智能显示器或历史配置。");
            return;
        }
        if (desired && !IsPairedProfile(*prof))
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"尚未配对",
                L"请先使用「通过 ADB 自动部署」，或手动保存设备 ID / Token 后再启用蓝牙。");
            if (bleToggle) bleToggle->SetConfirmedValue(prof->bleEnabled, true, false, false);
            return;
        }
        ClearBleNotice();
        prof->bleEnabled = desired;
        SaveProfiles(list);
        dirDyn.sig.clear();
        ScheduleRefresh();
    }

    void StartBleDeploy()
    {
        std::string const pid = ResolveEditProfileId();
        auto* prof = FindProfile(pid);
        if (!prof)
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"未找到配置", L"请先选择一块智能显示器或历史配置。");
            return;
        }
        bool const addressOk = adbDraft.Committed().has_value()
            && !adbDraft.HasUncommittedChanges()
            && adbDraft.ValidateDraft().valid;
        auto const begin = bleGuard.BeginAutoDeploy(adbDraft.Committed(), addressOk);
        if (!begin.accepted)
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"无法自动部署", begin.banner);
            return;
        }
        ClearBleNotice();
        std::wstring const committedText = adbDraft.Committed()->Format();
        auto const norm = Config::Normalize(committedText);
        std::wstring const addr = norm.value_or(committedText);
        std::string existingToken = prof->bleToken;
        bleDeploying = true;
        bleDeployDetail = begin.banner;
        UpdateBleWidgets();

        auto onStep = std::function<void(std::wstring const&)>(
            [this, alive = aliveFlag, pid](std::wstring const& step) {
                if (!alive || !*alive) return;
                if (!bleDeploying) return;
                bleDeployDetail = SafeMessage(step, pid);
                UpdateBleWidgets();
            });
        UiDispatcherQueue queue = dq;
        RunAsync<BleProvisioner::ProvisionOutcome>(
            [queue, addr, existingToken, onStep]() {
                return BleProvisioner::ProvisionViaAdb(
                    addr, existingToken,
                    [queue, onStep](std::wstring const& step) {
                        queue.TryEnqueue([onStep, step]() { onStep(step); });
                    });
            },
            [this, alive = aliveFlag, pid, addr](BleProvisioner::ProvisionOutcome const& outcome) {
                if (!alive || !*alive) return;
                OnBleDeployFinished(pid, addr, outcome);
            });
    }

    void OnBleDeployFinished(std::string const& pid, std::wstring const& addr, BleProvisioner::ProvisionOutcome const& outcome)
    {
        bleDeploying = false;
        std::wstring const outcomeToken = Util::Utf8ToWide(outcome.token);
        std::wstring message = SafeMessage(outcome.errorMessage, pid);
        message = P4::BlePairingGuard::RedactSensitiveToken(message, outcomeToken);

        if (!outcome.ok)
        {
            bleGuard.CompleteAutoDeploy(false, message, outcomeToken);
            bleDeployDetail = message.empty()
                ? std::wstring(L"蓝牙一键配置失败，请检查无线 ADB 连接后重试")
                : message;
            UpdateBleWidgets();
            return;
        }

        auto list = Config::LoadMonitors();
        for (auto& p : list)
        {
            if (p.id != pid) continue;
            p.bleEnabled = true;
            p.bleToken = outcome.token;
            if (!outcome.deviceId.empty()) p.bleDeviceId = outcome.deviceId;
            p.adbAddress = addr;
        }
        std::wstring successText = outcome.deviceId.empty()
            ? std::wstring(L"已完成（现可随时关闭无线 ADB 独立断网使用）")
            : (L"已完成（设备 ID：" + Util::Utf8ToWide(BleProtocol::FormatDeviceId(outcome.deviceId)) + L"）");
        bleGuard.CompleteAutoDeploy(true, successText, outcomeToken);
        bleDeployDetail = bleGuard.DeployBanner();
        if (!SaveProfiles(list))
        {
            bleDeployDetail = L"部署已完成，但配置未能写入，请稍后重试保存。";
        }
        bleTokenDraft.clear();
        bleTokenField.SetText(L"");
        if (!outcome.deviceId.empty())
        {
            bleIdDraft = Util::Utf8ToWide(BleProtocol::FormatDeviceId(outcome.deviceId));
            bleIdField.SetText(bleIdDraft);
        }
        dirDyn.sig.clear();
        UpdateBleWidgets();
        ScheduleRefresh();
    }

    void SaveBleManual()
    {
        std::string const pid = ResolveEditProfileId();
        auto list = Config::LoadMonitors();
        Config::MonitorProfile* prof = nullptr;
        for (auto& p : list)
        {
            if (p.id == pid) prof = &p;
        }
        if (!prof)
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"未找到配置", L"请先选择一块智能显示器或历史配置。");
            return;
        }

        std::string newToken = prof->bleToken;
        std::wstring const tokenWide = Util::Trim(bleTokenDraft);
        if (!tokenWide.empty())
        {
            std::string const tokenUtf8 = Util::WideToUtf8(tokenWide);
            if (!BleProtocol::IsValidToken(tokenUtf8))
            {
                bleTokenField.SetError(L"请输入有效的配对 Token（非空、不超过 113 字节且无控制字符）");
                return;
            }
            newToken = tokenUtf8;
        }
        if (!BleProtocol::IsValidToken(newToken))
        {
            bleTokenField.SetError(L"请输入有效的配对 Token");
            return;
        }

        std::string normalizedId;
        std::string const rawId = Util::WideToUtf8(Util::Trim(bleIdDraft));
        if (!rawId.empty())
        {
            auto const parsed = BleProtocol::NormalizeDeviceId(rawId);
            if (!parsed.has_value())
            {
                bleIdField.SetError(L"设备短 ID 需为 8 位十六进制（如 A3F9-1C02），或留空自动匹配");
                return;
            }
            normalizedId = *parsed;
        }

        std::string normalizedAddr;
        std::string const rawAddr = Util::WideToUtf8(Util::Trim(bleAddrDraft));
        if (!rawAddr.empty())
        {
            auto const parsed = BleProtocol::ParseBluetoothAddress(rawAddr);
            if (!parsed.has_value())
            {
                bleAddrField.SetError(L"蓝牙地址格式应为 AA:BB:CC:DD:EE:FF");
                return;
            }
            normalizedAddr = BleProtocol::FormatBluetoothAddress(*parsed);
        }

        prof->bleToken = newToken;
        prof->bleDeviceId = normalizedId;
        prof->bleAddress = normalizedAddr;
        prof->bleEnabled = true;
        if (!SaveProfiles(list))
        {
            ShowBleNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"配置未能写入，请稍后重试。");
            return;
        }
        ClearBleNotice();
        StopBleScan();
        bleTokenDraft.clear();
        bleTokenField.SetText(L"");
        bleScanStatus = L"已保存配对信息（Token 不会显示）";
        dirDyn.sig.clear();
        UpdateBleWidgets();
        ScheduleRefresh();
    }

    void StopBleScan()
    {
        bleScanning = false;
        if (bleScanner) bleScanner->StopDiscovery();
    }

    void ToggleBleScan()
    {
        if (bleScanning)
        {
            StopBleScan();
            bleScanStatus = L"蓝牙扫描已停止";
            UpdateBleWidgets();
            return;
        }
        if (!bleScanner)
        {
            bleScanner = std::make_unique<BleManager>();
            auto onDevices = std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const&)>(
                [this, alive = aliveFlag](std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
                    if (!alive || !*alive) return;
                    bleDevices = devices;
                    bleDevicesDyn.sig.clear();
                    ScheduleRefresh();
                });
            auto onState = std::function<void(BleStatus)>(
                [this, alive = aliveFlag](BleStatus status) {
                    if (!alive || !*alive) return;
                    bleScanStatus = status == BleStatus::Scanning
                        ? std::wstring(L"正在搜索附近开启 MiDisplay BLE 的显示器…")
                        : std::wstring(BleStatusLabel(status));
                    UpdateBleWidgets();
                });
            UiDispatcherQueue queue = dq;
            bleScanner->OnDiscoveryUpdate = [queue, onDevices](std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
                auto copy = devices;
                queue.TryEnqueue([onDevices, copy = std::move(copy)]() { onDevices(copy); });
            };
            bleScanner->OnCentralStateChange = [queue, onState](BleStatus status) {
                queue.TryEnqueue([onState, status]() { onState(status); });
            };
        }
        bleScanning = true;
        bleDevices.clear();
        bleScanStatus = L"正在搜索附近开启 MiDisplay BLE 的显示器…";
        bleScanner->StartDiscovery();
        UpdateBleWidgets();
    }

    void UpdateBleWidgets()
    {
        if (!bleProgressHost) return;
        auto const phase = bleGuard.Phase();
        bool const showProgress = bleDeploying || phase == P4::DeployPhase::Succeeded || phase == P4::DeployPhase::Failed;
        bleProgressHost.Visibility(showProgress ? Visibility::Visible : Visibility::Collapsed);
        if (showProgress)
        {
            UIBase::Base11Stage stage = UIBase::Base11Stage::Indeterminate;
            if (!bleDeploying)
            {
                stage = phase == P4::DeployPhase::Succeeded ? UIBase::Base11Stage::Completed : UIBase::Base11Stage::Failed;
            }
            bleProgress.Update(stage, std::nullopt, std::nullopt, bleDeployDetail);
        }
        bleDeployBtn.SetBusy(bleDeploying);
        bleDeployBtn.SetEnabled(!bleDeploying);
        bleScanBtn.SetLabel(bleScanning ? L"停止扫描" : L"扫描附近蓝牙");
        if (bleScanStatusText)
        {
            bleScanStatusText.Text(winrt::hstring(bleScanStatus));
            bleScanStatusText.Visibility(bleScanStatus.empty() ? Visibility::Collapsed : Visibility::Visible);
        }
    }

    void UpdateBleDevices(bool force)
    {
        std::wstring sig = std::to_wstring(Snap().sequence) + L"|";
        for (auto const& d : bleDevices)
        {
            sig += Util::Utf8ToWide(d.AddressString()) + L":" + std::to_wstring(d.rssi) + L";";
        }
        if (!force && sig == bleDevicesDyn.sig) return;
        bleDevicesDyn.sig = sig;
        bleDevicesDyn.Reset();
        auto const& snap = Snap();
        if (bleDevices.empty()) return;
        bleDevicesDyn.host.Children().Append(MakeText(
            L"发现 " + std::to_wstring(bleDevices.size()) + L" 台设备，点击「使用」回填设备 ID 与地址：", TextRole::Caption, false));
        for (auto const& dev : bleDevices)
        {
            std::wstring label = Util::Utf8ToWide(dev.DisplayName());
            if (dev.deviceId.has_value())
            {
                label += L" · ID " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(*dev.deviceId));
            }
            std::wstring const addrText = Util::Utf8ToWide(dev.AddressString());
            label += L" · " + addrText + L" · " + std::to_wstring(dev.rssi) + L" dBm";

            UIBase::Base03RowOptions row{};
            row.title = label;
            row.iconGlyph = L"\uE702";
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.showSeparator = true;
            std::wstring const idText = dev.deviceId.has_value()
                ? Util::Utf8ToWide(BleProtocol::FormatDeviceId(*dev.deviceId))
                : std::wstring();
            bleDevicesDyn.h.buttons.push_back(MakeRowButton(L"使用", UIBase::Base02Variant::Outlined,
                [this, alive = aliveFlag, idText, addrText]() {
                    if (!alive || !*alive) return;
                    bleIdDraft = idText;
                    bleAddrDraft = addrText;
                    bleIdField.SetText(idText);
                    bleAddrField.SetText(addrText);
                    bleScanStatus = L"已选择 " + addrText + L"，请核对配对 Token 后点击「保存配对信息」";
                    UpdateBleWidgets();
                }));
            row.trailingControl = bleDevicesDyn.h.buttons.back().Root();
            bleDevicesDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            bleDevicesDyn.host.Children().Append(bleDevicesDyn.h.rows.back().Root());
        }
    }

    // D21: affected screen shows a recoverable banner with one-tap synchronized repair.
    void UpdateBleAuth(std::string const& pid, bool force)
    {
        bool const affected = state.bleAuthFailed && SelectedIsSmart() && !pid.empty() && pid == SelectedProfileId();
        std::wstring const key = summary.selected;
        std::wstring const rawMsg = UITransition::Text(state.bleRepairMessage);
        std::wstring const msg = SafeMessage(rawMsg, pid);

        if (state.bleAuthFailed && !key.empty())
        {
            if (!bleGuard.HasAuthFailure() || bleGuard.AuthFailureTargetKey() != key ||
                bleGuard.CanRepairViaAdb() != state.canRepairBleViaAdb)
            {
                bleGuard.ReportAuthFailure(key, state.canRepairBleViaAdb, rawMsg, SecretTokenOf(pid));
            }
            if (bleGuard.IsRepairing() && !state.bleRepairing &&
                SteadyClock::now() - repairClickedAt > std::chrono::seconds(3))
            {
                bleGuard.CompleteAuthRepair(key, false, rawMsg, SecretTokenOf(pid));
            }
        }
        else if (bleGuard.HasAuthFailure())
        {
            std::wstring const staleKey = bleGuard.AuthFailureTargetKey();
            bleGuard.CompleteAuthRepair(staleKey, true);
        }

        std::wstring const sig = std::wstring(affected ? L"A" : L"-") + (state.canRepairBleViaAdb ? L"R" : L"-")
            + (state.bleRepairing ? L"P" : L"-") + L"|" + msg + L"|" + key + L"|" + std::to_wstring(Snap().sequence);
        if (!force && sig == bleAuthDyn.sig) return;
        bleAuthDyn.sig = sig;
        bleAuthDyn.Reset();
        if (!affected) return;

        std::wstring reason = msg.empty()
            ? std::wstring(L"配对 Token 与显示器端不一致，蓝牙通道已被显示器拒绝。")
            : msg;
        if (state.bleRepairing) reason += L"（正在通过 ADB 同步修复…）";
        else if (!state.canRepairBleViaAdb) reason += L"（需要先保存有效的无线 ADB 地址才能自动修复）";
        bool const canAct = state.canRepairBleViaAdb && !state.bleRepairing;
        bleAuthDyn.h.notices.push_back(MakeNotice(
            UIBase::Base10NoticeKind::Recoverable,
            L"蓝牙鉴权失败",
            reason,
            canAct ? std::wstring(L"同步修复") : std::wstring(),
            canAct ? std::function<void()>([this, alive = aliveFlag, key]() {
                if (!alive || !*alive) return;
                if (summary.selected != key) return;
                if (!bleGuard.BeginAuthRepair(key)) return;
                repairClickedAt = SteadyClock::now();
                PostCommand(TP::Command::RepairBleAuth, 0);
                bleAuthDyn.sig.clear();
                ScheduleRefresh();
            }) : std::function<void()>()));
        bleAuthDyn.host.Children().Append(bleAuthDyn.h.notices.back().Root());
    }

    // ------------------------------------------------------------------
    // Connection group orchestration (drafts persist until Save/Connect/Cancel)
    // ------------------------------------------------------------------
    void LoadDraftsFor(std::string const& pid)
    {
        auto* p = FindProfile(pid);
        adbDraft = P4::AdbDraftValidator{};
        std::wstring const addr = p ? p->adbAddress : std::wstring();
        adbDraft.SetDraft(addr);
        if (!addr.empty()) adbDraft.CommitDraft();
        adbField.SetText(adbDraft.DraftText());
        adbField.SetError(L"");

        bleIdDraft = (p && !p->bleDeviceId.empty())
            ? Util::Utf8ToWide(BleProtocol::FormatDeviceId(p->bleDeviceId))
            : std::wstring();
        bleAddrDraft = p ? Util::Utf8ToWide(p->bleAddress) : std::wstring();
        bleTokenDraft.clear();
        bleIdField.SetText(bleIdDraft);
        bleAddrField.SetText(bleAddrDraft);
        bleTokenField.SetText(L"");
        bleIdField.SetError(L"");
        bleAddrField.SetError(L"");
        bleTokenField.SetError(L"");
        ClearAdbNotice();
        ClearBleNotice();
        draftsLoadedFor = pid;
        draftsLoaded = true;
    }

    void UpdateConnection(bool force)
    {
        std::string const pid = ResolveEditProfileId();
        bool const have = !pid.empty();
        std::wstring const emptyText = L"请先选择一块智能显示器，或在目录中点击历史配置的「配置连接」。";
        groupAdb.SetEmpty(!have, emptyText);
        groupBle.SetEmpty(!have, emptyText);
        if (!have)
        {
            draftsLoaded = false;
            return;
        }
        if (!draftsLoaded || draftsLoadedFor != pid) LoadDraftsFor(pid);

        auto* p = FindProfile(pid);
        if (!p) return;
        if (adbToggle) adbToggle->SetConfirmedValue(p->adbEnabled, true, false, false);
        if (bleToggle) bleToggle->SetConfirmedValue(p->bleEnabled, true, false, false);

        std::string const tokenFlag = (p->bleToken == std::string(BleProtocol::kDefaultBleToken)) ? std::string() : p->bleToken;
        std::wstring const idText = p->bleDeviceId.empty()
            ? std::wstring(L"未配对")
            : Util::Utf8ToWide(BleProtocol::FormatDeviceId(p->bleDeviceId));
        std::wstring const preview = P4::BlePairingGuard::FormatSafePreview(
            idText, Util::Utf8ToWide(p->bleAddress), Util::Utf8ToWide(tokenFlag));
        blePreview.Update(
            IsPairedProfile(*p) ? L"已配对" : L"未配对", L"",
            IsPairedProfile(*p) ? UIBase::Base09Credibility::Normal : UIBase::Base09Credibility::Unknown,
            preview,
            IsPairedProfile(*p) ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral);

        UpdateAdbWidgets();
        UpdateIpPool(force);
        UpdateBleWidgets();
        UpdateBleDevices(force);
        UpdateBleAuth(pid, force);
    }

    // ==================================================================
    // Display-09 · capabilities, forced Alpha overlay, HDR badge
    // ==================================================================
    Border probeProgressHost{ nullptr };
    TextBlock alphaHint{ nullptr };

    void BuildCapsGroup()
    {
        StackPanel body = MakeVStack(10.0);

        reprobeBtn = MakeBtn(L"重新探测", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            OnReprobe();
        });
        body.Children().Append(reprobeBtn.Root());

        probeProgress = MakeProgress(L"正在探测显示器能力（保留上次已知结果）");
        probeProgressHost = Border();
        probeProgressHost.Child(probeProgress.Root());
        probeProgressHost.Visibility(Visibility::Collapsed);
        body.Children().Append(probeProgressHost);

        capsDyn.host = MakeVStack(6.0);
        body.Children().Append(capsDyn.host);

        body.Children().Append(MakeText(L"强制 Alpha 遮罩调光", TextRole::Emphasis, true));
        alphaToggle = UIBase::Base04ToggleControl(Snap(), false, false);
        alphaToggle->SetAccessibleName(L"强制 Alpha 遮罩调光");
        alphaToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            alphaTogglePending = true;
            alphaTogglePendingValue = desired;
            alphaTogglePendingSince = SteadyClock::now();
            if (alphaToggle) alphaToggle->SetConfirmedValue(state.selectedForceAlphaOverlay, true, true, false);
            PostCommand(TP::Command::SetForceAlphaOverlay, desired ? 1 : 0);
            EnsureTicker();
        });
        StackPanel toggleRow = MakeHStack(10.0);
        toggleRow.Children().Append(alphaToggle->Root());
        alphaHint = MakeText(
            L"HDR 激活或 DisplayLink 扩展坞无法使用硬件 / Gamma 调光时，启用零闪烁点击穿透黑色遮罩（Tier 4）",
            TextRole::Caption, true);
        toggleRow.Children().Append(alphaHint);
        body.Children().Append(toggleRow);

        groupCaps = MakeGroup(body, L"能力与调光详情（Display-09）", L"三态能力：未知不会显示为已支持；探测期间保留上次已知结果");
    }

    TP::PhysicalDisplaySlot const* SelectedPhysicalSlot() const
    {
        auto const* tab = SelectedTab();
        if (!tab) return nullptr;
        std::wstring const key = UITransition::Text(tab->stableKey);
        if (key.empty()) return nullptr;
        int const count = std::clamp(state.physicalDisplayCount, 0, TP::MaxMonitors);
        for (int p = 0; p < count; ++p)
        {
            if (UITransition::Text(state.physicalDisplays[p].stableKey) == key) return &state.physicalDisplays[p];
        }
        return nullptr;
    }

    P4::CapabilitySet DeriveCapabilities() const
    {
        using CS = P4::CapabilitySupport;
        P4::CapabilitySet c{};
        auto const* tab = SelectedTab();
        if (!tab) return c;
        bool const smart = SelectedIsSmart();
        auto const* slot = SelectedPhysicalSlot();
        bool const probed = slot ? slot->ddcProbed : false;

        switch (state.backlightAvailability)
        {
        case TP::BacklightAvailability::Known:
            c.brightness = CS::Supported;
            c.brightnessReadback = state.selectedDdcBlindWrite ? CS::Unsupported : CS::Supported;
            break;
        case TP::BacklightAvailability::Unsupported:
            c.brightness = CS::Unsupported;
            c.brightnessReadback = CS::Unsupported;
            break;
        case TP::BacklightAvailability::Unknown:
        case TP::BacklightAvailability::Unspecified:
            c.brightness = (state.backlightAvailability == TP::BacklightAvailability::Unspecified && state.backlight > 0 && tab->online)
                ? CS::Supported : CS::Unknown;
            c.brightnessReadback = CS::Unknown;
            break;
        }
        if (smart) c.contrast = CS::Unsupported;
        else c.contrast = state.selectedSupportsContrast ? CS::Supported : (probed ? CS::Unsupported : CS::Unknown);
        if (state.selectedSupportsVolume) c.volume = CS::Supported;
        else c.volume = (smart || probed) ? CS::Unsupported : CS::Unknown;
        if (state.selectedSupportsInput) c.inputSwitch = CS::Supported;
        else c.inputSwitch = (smart || probed) ? CS::Unsupported : CS::Unknown;
        c.pictureMode = smart ? CS::Supported : CS::Unsupported;
        c.localDimming = smart ? CS::Supported : CS::Unsupported;
        return c;
    }

    std::wstring SoftwareDimmingReason() const
    {
        if (state.selectedForceAlphaOverlay) return L"已手动强制 Alpha 遮罩调光（Tier 4）";
        if (state.selectedTier == TP::DisplayControlTier::Tier4AlphaOverlay)
        {
            return L"硬件与 Gamma 调光不可用（例如 HDR 激活），已自动降级为 Alpha 遮罩";
        }
        if (state.selectedTier == TP::DisplayControlTier::Tier3SoftwareGamma)
        {
            return L"显示器不支持 DDC/CI 亮度，使用软件 Gamma 调光";
        }
        return {};
    }

    void OnReprobe()
    {
        std::wstring const key = summary.selected;
        if (key.empty() || !SelectedIsExternal()) return;
        probeState.BeginProbe(key);
        probeSince = SteadyClock::now();
        PostCommand(TP::Command::ReprobeDdc, state.selectedMonitor >= 0 ? state.selectedMonitor : -1);
        EnsureTicker();
        ScheduleRefresh();
    }

    void UpdateCaps(bool force)
    {
        std::wstring const key = summary.selected;
        bool const hdr = state.isHdr || state.selectedHdrActive;
        std::wstring const reason = SoftwareDimmingReason();
        P4::CapabilitySet const caps = DeriveCapabilities();

        if (!key.empty())
        {
            probeState.SetSelectedDisplay(key, state.selectedTier, caps, state.selectedForceAlphaOverlay, hdr, reason);
            if (probeState.IsProbing())
            {
                if (SteadyClock::now() - probeSince >= std::chrono::seconds(3))
                {
                    probeState.CompleteProbe(key, state.selectedTier, caps, state.selectedDdcBlindWrite, hdr,
                        state.selectedForceAlphaOverlay, reason);
                }
            }
            else
            {
                probeState.CompleteProbe(key, state.selectedTier, caps, state.selectedDdcBlindWrite, hdr,
                    state.selectedForceAlphaOverlay, reason);
            }
            probeState.SyncFromQuickPanelOrDetail(state.selectedForceAlphaOverlay, hdr, reason);
        }

        bool const haveSelection = !key.empty() && nav.MissingTargetNotice().empty();
        groupCaps.SetEmpty(!haveSelection, L"请先选择一块显示器。");
        if (!haveSelection) return;

        bool const probing = probeState.IsProbing();
        probeProgressHost.Visibility(probing ? Visibility::Visible : Visibility::Collapsed);
        if (probing) probeProgress.Update(UIBase::Base11Stage::Indeterminate, std::nullopt, std::nullopt, L"已有结果保持显示，探测完成后更新");
        reprobeBtn.SetEnabled(SelectedIsExternal() && !probing);
        reprobeBtn.SetBusy(probing);

        auto const& eff = probeState.EffectiveCapabilities();
        std::wstring sig = std::to_wstring(probing ? 1 : 0) + L"|" + key + L"|" + std::to_wstring(Snap().sequence) + L"|"
            + (hdr ? L"H" : L"-") + reason;
        P4::CapabilitySupport const all[] = {
            eff.brightness, eff.brightnessReadback, eff.contrast, eff.volume, eff.inputSwitch, eff.pictureMode, eff.localDimming };
        for (auto const v : all) sig += std::to_wstring(static_cast<int>(v));
        if (force || sig != capsDyn.sig)
        {
            capsDyn.sig = sig;
            capsDyn.Reset();
            struct Row { wchar_t const* label; P4::CapabilitySupport value; };
            Row const rows[] = {
                { L"亮度调节", eff.brightness },
                { L"亮度读回", eff.brightnessReadback },
                { L"对比度", eff.contrast },
                { L"显示器音量", eff.volume },
                { L"输入源切换", eff.inputSwitch },
                { L"画面模式", eff.pictureMode },
                { L"精密控光", eff.localDimming },
            };
            for (auto const& r : rows)
            {
                UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;
                UIBase::Base09Credibility cred = UIBase::Base09Credibility::Normal;
                if (r.value == P4::CapabilitySupport::Supported) tone = UITheme::SemanticTone::Positive;
                if (r.value == P4::CapabilitySupport::Unknown) cred = UIBase::Base09Credibility::Unknown;
                capsDyn.h.readouts.push_back(MakeReadoutValue(
                    r.label, SupportLabel(r.value),
                    r.value == P4::CapabilitySupport::Unknown ? std::wstring(L"尚未探测，不会显示为已支持") : std::wstring(),
                    cred, tone));
                capsDyn.host.Children().Append(capsDyn.h.readouts.back().Root());
            }
            capsDyn.h.readouts.push_back(MakeReadoutValue(
                L"HDR", hdr ? L"已开启" : L"未开启",
                hdr ? std::wstring(L"与快捷面板同步；HDR 下硬件 / Gamma 调光可能受限") : std::wstring(),
                UIBase::Base09Credibility::Normal,
                hdr ? UITheme::SemanticTone::Warning : UITheme::SemanticTone::Neutral));
            capsDyn.host.Children().Append(capsDyn.h.readouts.back().Root());
            std::wstring const dimReason = probeState.SoftwareDimmingReason();
            if (!dimReason.empty())
            {
                capsDyn.host.Children().Append(MakeText(L"软件调光原因：" + dimReason, TextRole::Caption, false));
            }
        }

        if (alphaTogglePending)
        {
            if (state.selectedForceAlphaOverlay == alphaTogglePendingValue ||
                SteadyClock::now() - alphaTogglePendingSince > std::chrono::seconds(4))
            {
                alphaTogglePending = false;
            }
        }
        auto const* tab = SelectedTab();
        bool const alphaEnabled = SelectedIsExternal() && tab && TabSwitchOnline(*tab);
        if (alphaToggle)
        {
            alphaToggle->SetConfirmedValue(
                alphaTogglePending ? alphaTogglePendingValue : state.selectedForceAlphaOverlay,
                alphaEnabled, alphaTogglePending, false);
        }
    }

    // ==================================================================
    // Display-10 · custom ports + safe port learning (G01 hard rules)
    // ==================================================================
    void BuildPortsGroup()
    {
        StackPanel body = MakeVStack(10.0);
        body.Children().Append(MakeText(
            L"端口码支持 0x1B、27、0x0F01，或带专有 VCP 的 0xF4:0x0090（默认 VCP 0x60，值为 8 / 16 位）；名称最多 23 个字符。",
            TextRole::Caption, true));

        portLabelField = MakeField(
            L"端口名称", L"", L"例如：MacBook / USB-C", L"", false, false,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                portLabelDraft = t;
                portLabelField.SetError(L"");
            },
            {}, {});
        portCodeField = MakeField(
            L"端口码", L"", L"0x1B 或 0xF4:0x0090", L"", false, true,
            [this, alive = aliveFlag](std::wstring const& t) {
                if (!alive || !*alive) return;
                portCodeDraft = t;
                portCodeField.SetError(L"");
            },
            {}, {});
        body.Children().Append(portLabelField.Root());
        body.Children().Append(portCodeField.Root());

        portAddBtn = MakeBtn(L"添加端口", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            AddPortFromEditor();
        });
        portTrialBtn = MakeBtn(L"安全试切…", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            StartTrialFromEditor();
        });
        StackPanel btnRow = MakeHStack(8.0);
        btnRow.Children().Append(portAddBtn.Root());
        btnRow.Children().Append(portTrialBtn.Root());
        body.Children().Append(MakeStrip(btnRow));

        portNoticeHost = Border();
        portNoticeHost.Visibility(Visibility::Collapsed);
        body.Children().Append(portNoticeHost);

        wizardDyn.host = MakeVStack(8.0);
        body.Children().Append(wizardDyn.host);

        body.Children().Append(MakeText(L"已保存的自定义端口", TextRole::Emphasis, true));
        portListDyn.host = MakeVStack(6.0);
        body.Children().Append(portListDyn.host);

        groupPorts = MakeGroup(body, L"自定义端口与安全试切（Display-10）", L"试切只作用于单块屏幕，且需要单独确认保存；取消或超时不再发送任何指令");
    }

    void SetPortNotice(UIBase::Base10NoticeKind kind, std::wstring const& title, std::wstring const& reason)
    {
        portNotice.kind = kind;
        portNotice.title = title;
        portNotice.reason = reason;
        portNoticeW = MakeNotice(kind, title, reason);
        portNoticeHost.Child(portNoticeW->Root());
        portNoticeHost.Visibility(Visibility::Visible);
    }

    void ClearPortNotice()
    {
        portNotice.clear();
        portNoticeW.reset();
        if (portNoticeHost)
        {
            portNoticeHost.Child(nullptr);
            portNoticeHost.Visibility(Visibility::Collapsed);
        }
    }

    std::wstring SelectedExternalKey() const
    {
        if (!SelectedIsExternal()) return {};
        return summary.selected.substr(9);
    }

    uint16_t AnchoredCodeFor(std::wstring const& externalId) const
    {
        uint16_t anchored = 0;
        if (externalId == summary.selected && state.selectedAnchoredInputCode != 0)
        {
            anchored = state.selectedAnchoredInputCode;
        }
        if (anchored == 0 && StartsWithW(externalId, L"external:"))
        {
            std::wstring const key = externalId.substr(9);
            try
            {
                auto const pref = Config::LoadExternalDisplayPref(
                    key, SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key));
                anchored = pref.anchoredLocalInputCode.value_or(0);
            }
            catch (...)
            {
            }
        }
        return anchored;
    }

    bool ParsePortEditor(std::wstring& labelOut, DdcProtocol::DdcInputPortSpec& specOut, bool setErrors)
    {
        std::string const rawCode = Util::WideToUtf8(Util::Trim(portCodeDraft));
        auto const parsed = DdcProtocol::ParseInputPortSpecString(rawCode);
        if (!parsed.has_value())
        {
            if (setErrors) portCodeField.SetError(L"请输入有效的端口码（如 0x1B、27、0x0F01 或 0xF4:0x0090）");
            return false;
        }
        std::wstring label = Util::Trim(portLabelDraft);
        if (label.empty())
        {
            label = DdcProtocol::StandardMccsInputLabel(*parsed, SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(SelectedExternalKey()));
        }
        auto const validation = P4::SafePortLearningController::ValidatePortSpec(label, parsed->vcpOpcode, parsed->value);
        if (!validation.valid)
        {
            if (setErrors) portLabelField.SetError(validation.message);
            return false;
        }
        labelOut = validation.normalizedLabel;
        specOut = *parsed;
        return true;
    }

    bool PersistCustomPort(std::wstring const& externalId, std::wstring const& label, DdcProtocol::DdcInputPortSpec const& spec)
    {
        if (!StartsWithW(externalId, L"external:")) return false;
        std::wstring const key = externalId.substr(9);
        std::wstring const edid = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key);
        auto updated = Config::LoadExternalDisplayPref(key, edid);
        bool replaced = false;
        for (auto& existing : updated.customInputPorts)
        {
            if (existing.Spec() == spec)
            {
                existing.labelUtf8 = Util::WideToUtf8(label);
                replaced = true;
                break;
            }
        }
        if (!replaced)
        {
            updated.customInputPorts.push_back(DdcProtocol::CustomInputPort::FromSpec(spec, Util::WideToUtf8(label)));
        }
        bool const ok = Config::UpsertExternalDisplayPref(updated);
        PostCommand(TP::Command::ReloadExternalDisplayPrefs, 0);
        portListDyn.sig.clear();
        return ok;
    }

    void AddPortFromEditor()
    {
        if (!SelectedIsExternal())
        {
            SetPortNotice(UIBase::Base10NoticeKind::Restricted, L"请先选择普通外接显示器", L"自定义端口只适用于 DDC/CI 外接屏。");
            return;
        }
        std::wstring label;
        DdcProtocol::DdcInputPortSpec spec{};
        if (!ParsePortEditor(label, spec, true)) return;
        uint16_t const anchored = AnchoredCodeFor(summary.selected);
        if (anchored != 0 && P4::SafePortLearningController::MatchesPort(spec.vcpOpcode, spec.value, 0x60, anchored))
        {
            portCodeField.SetError(L"该端口是本机锚定端口，已受保护，无需重复添加");
            return;
        }
        if (!PersistCustomPort(summary.selected, label, spec))
        {
            SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"端口未能写入配置，请稍后重试。");
            return;
        }
        portLabelDraft.clear();
        portCodeDraft.clear();
        portLabelField.SetText(L"");
        portCodeField.SetText(L"");
        SetPortNotice(UIBase::Base10NoticeKind::Empty, L"已添加端口", L"「" + label + L"」已保存，可在输入源列表中使用。");
        ScheduleRefresh();
    }

    void StartTrialFromEditor()
    {
        std::wstring label;
        DdcProtocol::DdcInputPortSpec spec{};
        if (!ParsePortEditor(label, spec, true)) return;
        BeginTrial(label, spec);
    }

    void BeginTrial(std::wstring const& label, DdcProtocol::DdcInputPortSpec const& spec)
    {
        if (!SelectedIsExternal())
        {
            SetPortNotice(UIBase::Base10NoticeKind::Restricted, L"请先选择普通外接显示器", L"安全试切只适用于 DDC/CI 外接屏，且仅作用于所选的这一块屏幕。");
            return;
        }
        uint16_t const anchored = AnchoredCodeFor(summary.selected);
        auto const r = safePort.RequestTrial(summary.selected, label, spec.vcpOpcode, spec.value, true, 0x60, anchored);
        if (!r.accepted)
        {
            SetPortNotice(UIBase::Base10NoticeKind::Restricted, L"无法开始试切", r.message.empty() ? std::wstring(L"请求被拒绝") : r.message);
            return;
        }
        ClearPortNotice();
        SyncDisplaySafePoints();
        wizardSig.clear();
        ScheduleRefresh();
    }

    void CancelWizard(std::wstring const& note)
    {
        safePort.CancelTrial();   // Cancel == zero hardware commands.
        safePort.Reset();
        SyncDisplaySafePoints();
        wizardSig.clear();
        if (!note.empty()) SetPortNotice(UIBase::Base10NoticeKind::Empty, L"试切已取消", note);
        ScheduleRefresh();
    }

    bool IsTrialTargetAvailable(std::wstring const& stableId) const
    {
        if (!StartsWithW(stableId, L"external:")) return false;
        auto const* screen = summary.Target(stableId);
        if (!screen || !screen->online) return false;
        int matches = 0;
        int matchedIdx = -1;
        for (int i = 0; i < MonitorCount(); ++i)
        {
            if (TabStableId(state.monitors[i]) == stableId)
            {
                matchedIdx = i;
                ++matches;
            }
        }
        if (matches != 1) return false;
        auto const& tab = state.monitors[matchedIdx];
        if (tab.backend != TP::DisplayBackend::Ddc) return false;
        if (!TabSwitchOnline(tab)) return false;
        if (!tab.supportsDdcInput) return false;
        if (summary.selected == stableId && !state.selectedSupportsInput) return false;
        return true;
    }

    void ConfirmRisk()
    {
        auto const& active = safePort.ActiveBinding();
        if (!active.has_value()) return;
        P4::SafePortLearningController::TrialBinding const b = *active;
        if (!IsTrialTargetAvailable(b.screenStableKey))
        {
            safePort.CancelBeforeConfirm();
            safePort.Reset();
            SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"无法执行试切",
                L"目标显示器当前不可用或不支持 DDC 切源，已中止试切。");
            wizardSig.clear();
            ScheduleRefresh();
            return;
        }
        auto const r = safePort.ConfirmRiskAndStartTrial(b.requestId, b.screenStableKey, b.vcpOpcode, b.code, true);
        if (!r.accepted) return;
        if (r.emitsHardwareCommand)
        {
            // The ONLY hardware emission of the whole wizard: single-screen, target-ID bound (never index / sync).
            bool const sent = cb.switchDdcInputByTarget
                && cb.switchDdcInputByTarget(b.screenStableKey, b.vcpOpcode, b.code, b.requestId);
            if (!sent)
            {
                safePort.CancelTrial();
                safePort.Reset();
                SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"试切指令未能送达", L"与托盘的连接不可用，未对显示器执行任何操作。");
            }
            else
            {
                safePort.MarkTrialReadyToSave(b.requestId);
                EnsureTicker();
            }
        }
        wizardSig.clear();
        ScheduleRefresh();
    }

    void ConfirmSave()
    {
        auto const& active = safePort.ActiveBinding();
        if (!active.has_value()) return;
        P4::SafePortLearningController::TrialBinding const b = *active;
        auto const r = safePort.ConfirmAndSave(b.requestId, b.screenStableKey, b.vcpOpcode, b.code);
        if (!r.accepted) return;
        DdcProtocol::DdcInputPortSpec spec{};
        spec.vcpOpcode = b.vcpOpcode;
        spec.value = b.code;
        bool const ok = PersistCustomPort(b.screenStableKey, b.label, spec);
        safePort.Reset();
        SyncDisplaySafePoints();
        wizardSig.clear();
        if (ok)
        {
            SetPortNotice(UIBase::Base10NoticeKind::Empty, L"端口已保存", L"「" + b.label + L"」已加入该屏幕的自定义端口。");
        }
        else
        {
            SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"保存失败", L"端口未能写入配置，请稍后重试。");
        }
        ScheduleRefresh();
    }

    bool SafePortInFlight() const
    {
        auto const ph = safePort.Phase();
        return ph == P4::SafePortLearningController::TrialPhase::AwaitingSingleScreenRiskConfirm
            || ph == P4::SafePortLearningController::TrialPhase::TrialActive
            || ph == P4::SafePortLearningController::TrialPhase::AwaitingExplicitSave;
    }

    void HandleTopology()
    {
        if (!SafePortInFlight()) return;
        std::vector<std::wstring> live;
        for (auto const& s : summary.screens)
        {
            if (StartsWithW(s.id, L"external:")) live.push_back(s.id);
        }
        auto const r = safePort.HandleTopologyChange(live);
        if (!r.message.empty())
        {
            SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"试切已中止", r.message);
            wizardSig.clear();
        }
    }

    void UpdateWizard()
    {
        auto const ph = safePort.Phase();
        auto const& binding = safePort.ActiveBinding();
        std::wstring sig = std::to_wstring(static_cast<int>(ph));
        if (binding.has_value()) sig += L"|" + std::to_wstring(binding->requestId) + binding->label;
        sig += L"|" + std::to_wstring(Snap().sequence);

        bool const trial = ph == P4::SafePortLearningController::TrialPhase::TrialActive
            || ph == P4::SafePortLearningController::TrialPhase::AwaitingExplicitSave;
        if (sig == wizardSig)
        {
            if (trial && !wizardDyn.h.progress.empty())
            {
                int const total = (std::max)(1, safePort.DefaultTimeoutSeconds());
                wizardDyn.h.progress[0].Update(
                    UIBase::Base11Stage::Determinate,
                    static_cast<double>(safePort.RemainingSeconds()),
                    static_cast<double>(total),
                    L"剩余 " + std::to_wstring(safePort.RemainingSeconds()) + L" 秒；超时将自动取消且不再发送任何指令");
            }
            return;
        }
        wizardSig = sig;
        wizardDyn.Reset();
        auto const& snap = Snap();
        StackPanel host = wizardDyn.host;

        if (!binding.has_value() || !(SafePortInFlight()))
        {
            return;
        }
        std::wstring screenName = L"所选显示器";
        if (auto const* s = summary.Target(binding->screenStableKey)) screenName = s->name.empty() ? screenName : s->name;
        DdcProtocol::DdcInputPortSpec const spec{ binding->vcpOpcode, binding->code };
        std::wstring const portText = L"「" + binding->label + L"」（" + spec.FormatCodeWide() + L"）";

        if (ph == P4::SafePortLearningController::TrialPhase::AwaitingSingleScreenRiskConfirm)
        {
            host.Children().Append(MakeText(
                L"步骤 1 / 3 · 单屏风险确认：将只向「" + screenName + L"」发送一次切源指令，试切端口 " + portText
                + L"。不会触发多屏同步切换；切走后本机可能暂时失去该屏信号。",
                TextRole::Warning, false));
            UIBase::Base12ConfirmOptions c{};
            c.title = L"单屏风险确认";
            c.impactDescription = L"仅对「" + screenName + L"」执行一次切源，其他屏幕不受影响。随后进入倒计时，请在时限内确认；取消不会发送任何指令。";
            c.triggerLabel = L"确认风险并开始试切…";
            c.confirmLabel = L"确认试切";
            c.cancelLabel = L"取消试切";
            c.isDestructive = false;
            c.requireInlineConfirm = true;
            c.accessibleName = L"单屏试切风险确认";
            c.onConfirmed = [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                ConfirmRisk();
            };
            c.onCancelled = [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                CancelWizard(L"未发送任何指令。");
            };
            wizardDyn.h.confirms.push_back(UIBase::CreateBase12ConfirmTrigger(snap, std::move(c)));
            host.Children().Append(wizardDyn.h.confirms.back().Root());
            wizardDyn.h.buttons.push_back(MakeBtn(L"取消", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                CancelWizard(L"未发送任何指令。");
            }));
            host.Children().Append(wizardDyn.h.buttons.back().Root());
        }
        else
        {
            host.Children().Append(MakeText(
                L"步骤 2 / 3 · 试切中：已向「" + screenName + L"」发送一次切源指令（" + portText
                + L"）。若该屏已切到目标端口，请点击「确认并保存」；超时或取消都不会再发送任何指令。",
                TextRole::Body, false));
            int const total = (std::max)(1, safePort.DefaultTimeoutSeconds());
            wizardDyn.h.progress.push_back(MakeProgress(L"试切倒计时"));
            wizardDyn.h.progress.back().Update(
                UIBase::Base11Stage::Determinate,
                static_cast<double>(safePort.RemainingSeconds()),
                static_cast<double>(total),
                L"剩余 " + std::to_wstring(safePort.RemainingSeconds()) + L" 秒；超时将自动取消且不再发送任何指令");
            host.Children().Append(wizardDyn.h.progress.back().Root());
            StackPanel row = MakeHStack(8.0);
            wizardDyn.h.buttons.push_back(MakeBtn(L"确认并保存", UIBase::Base02Variant::Prominent, [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                ConfirmSave();
            }));
            row.Children().Append(wizardDyn.h.buttons.back().Root());
            wizardDyn.h.buttons.push_back(MakeBtn(L"取消", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
                if (!alive || !*alive) return;
                CancelWizard(L"已取消，未再发送任何指令。");
            }));
            row.Children().Append(wizardDyn.h.buttons.back().Root());
            host.Children().Append(row);
        }
    }

    void UpdatePorts(bool force)
    {
        bool const applicable = SelectedIsExternal() && nav.MissingTargetNotice().empty();
        groupPorts.SetEmpty(!applicable && !SafePortInFlight(), L"仅普通外接显示器（DDC/CI）支持自定义输入端口，请先选择一块外接屏。");
        portAddBtn.SetEnabled(applicable);
        portTrialBtn.SetEnabled(applicable && !SafePortInFlight());
        UpdateWizard();

        if (!applicable)
        {
            portListDyn.sig.clear();
            portListDyn.Reset();
            return;
        }
        std::wstring const key = SelectedExternalKey();
        std::wstring const edid = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key);
        std::wstring sig = summary.selected + L"|" + std::to_wstring(state.selectedAnchoredInputCode)
            + L"|" + std::to_wstring(Snap().sequence) + (SafePortInFlight() ? L"|F" : L"|-");
        int const n = std::clamp(state.ddcInputCount, 0, TP::MaxDdcInputs);
        for (int i = 0; i < n; ++i)
        {
            sig += L";" + std::to_wstring(state.ddcInputs[i].code) + UITransition::Text(state.ddcInputs[i].label)
                + (state.ddcInputs[i].isCustom ? L"c" : L"-");
        }
        if (!force && sig == portListDyn.sig) return;
        portListDyn.sig = sig;
        portListDyn.Reset();
        auto const& snap = Snap();

        DdcProtocol::ExternalDisplayPref pref;
        try
        {
            pref = Config::LoadExternalDisplayPref(key, edid);
        }
        catch (...)
        {
        }
        uint16_t const anchored = AnchoredCodeFor(summary.selected);
        if (anchored != 0)
        {
            portListDyn.h.readouts.push_back(MakeReadoutValue(
                L"本机锚定端口", HexByte(anchored),
                L"受保护：不可试切、不可删除；切走后需在目标端口所在的主机上切回",
                UIBase::Base09Credibility::Normal, UITheme::SemanticTone::Neutral));
            portListDyn.host.Children().Append(portListDyn.h.readouts.back().Root());
        }
        if (pref.customInputPorts.empty())
        {
            portListDyn.host.Children().Append(MakeText(L"暂无自定义端口。", TextRole::Caption, false));
            return;
        }
        for (auto const& cp : pref.customInputPorts)
        {
            P4::DdcPortSpec port{};
            port.label = Util::Utf8ToWide(cp.labelUtf8);
            port.vcpOpcode = cp.vcpOpcode;
            port.code = cp.code;
            port.isCustom = true;
            port.isLocalAnchored = anchored != 0 && P4::SafePortLearningController::MatchesPort(cp.vcpOpcode, cp.code, 0x60, anchored);

            DdcProtocol::DdcInputPortSpec const spec = cp.Spec();
            UIBase::Base03RowOptions row{};
            row.title = port.label.empty() ? std::wstring(L"未命名端口") : port.label;
            row.summary = L"VCP " + HexByte(port.vcpOpcode) + L" · 值 " + HexByte(port.code)
                + (port.isLocalAnchored ? L" · 本机锚定（受保护）" : L"");
            row.iconGlyph = L"\uE7F4";
            row.mode = UIBase::Base03Mode::ReadOnly;
            row.showSeparator = true;

            StackPanel strip = MakeHStack(6.0);
            std::wstring const labelCopy = port.label;
            portListDyn.h.buttons.push_back(MakeRowButton(L"试切…", UIBase::Base02Variant::Outlined,
                [this, alive = aliveFlag, labelCopy, spec]() {
                    if (!alive || !*alive) return;
                    BeginTrial(labelCopy, spec);
                },
                !port.isLocalAnchored && !SafePortInFlight()));
            strip.Children().Append(portListDyn.h.buttons.back().Root());

            bool const removable = P4::SafePortLearningController::CanRemovePort(port, 0x60, anchored);
            portListDyn.h.buttons.push_back(MakeRowButton(L"删除", UIBase::Base02Variant::Destructive,
                [this, alive = aliveFlag, spec, key, edid]() {
                    if (!alive || !*alive) return;
                    RemoveCustomPort(key, edid, spec);
                },
                removable));
            strip.Children().Append(portListDyn.h.buttons.back().Root());

            row.trailingControl = MakeStrip(strip);
            portListDyn.h.rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(row)));
            portListDyn.host.Children().Append(portListDyn.h.rows.back().Root());
        }
    }

    void RemoveCustomPort(std::wstring const& key, std::wstring const& edid, DdcProtocol::DdcInputPortSpec const& spec)
    {
        auto updated = Config::LoadExternalDisplayPref(key, edid);
        updated.customInputPorts.erase(
            std::remove_if(updated.customInputPorts.begin(), updated.customInputPorts.end(),
                [&spec](DdcProtocol::CustomInputPort const& item) { return item.Spec() == spec; }),
            updated.customInputPorts.end());
        Config::UpsertExternalDisplayPref(updated);
        PostCommand(TP::Command::ReloadExternalDisplayPrefs, 0);
        portListDyn.sig.clear();
        ScheduleRefresh();
    }

    // ==================================================================
    // Display-11 · compatibility report (separate from diagnostics & logs)
    // ==================================================================
    void BuildCompatGroup()
    {
        StackPanel body = MakeVStack(10.0);
        body.Children().Append(MakeText(
            L"生成脱敏后的兼容性报告，便于反馈显示器与系统兼容问题；与「诊断与日志」是两项独立功能。",
            TextRole::Caption, true));
        compatCopyBtn = MakeBtn(L"复制", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            StartCompatExport(P4::ExportMode::Clipboard);
        });
        compatExportBtn = MakeBtn(L"导出 Markdown", UIBase::Base02Variant::Outlined, [this, alive = aliveFlag]() {
            if (!alive || !*alive) return;
            StartCompatExport(P4::ExportMode::MarkdownFile);
        });
        StackPanel btnRow = MakeHStack(8.0);
        btnRow.Children().Append(compatCopyBtn.Root());
        btnRow.Children().Append(compatExportBtn.Root());
        body.Children().Append(MakeStrip(btnRow));
        compatReadout = MakeReadout(L"报告状态");
        body.Children().Append(compatReadout.Root());
        groupCompat = MakeGroup(
            body, std::wstring(P4::kCompatReportLabel), L"报告内容已脱敏，不含配对 Token 与凭据");
    }

    void StartCompatExport(P4::ExportMode mode)
    {
        if (!compat.BeginExport(mode)) return;
        compatFeedbackBaseline = UITransition::Text(state.diagnosticFeedback);
        compatSince = SteadyClock::now();
        PostCommand(TP::Command::CopyDiagnosticReport, mode == P4::ExportMode::MarkdownFile ? 1 : 0);
        EnsureTicker();
        UpdateCompat();
    }

    void UpdateCompat()
    {
        auto const now = SteadyClock::now();
        using ES = P4::ExportStatus;
        if (compat.Status() == ES::Generating)
        {
            std::wstring const fb = UITransition::Text(state.diagnosticFeedback);
            if (!fb.empty() && fb != compatFeedbackBaseline)
            {
                std::wstring const safe = P4::BlePairingGuard::RedactSensitiveToken(fb);
                if (fb.find(L"失败") != std::wstring::npos) compat.CompleteFailure(safe);
                else compat.CompleteSuccess(safe);
                compatSince = now;
            }
            else if (now - compatSince > std::chrono::seconds(6))
            {
                compat.Cancel();
                compatSince = now;
            }
        }
        else if (compat.Status() != ES::Idle && now - compatSince > std::chrono::seconds(8))
        {
            compat.Reset();
        }

        std::wstring value = L"空闲";
        std::wstring reason;
        UIBase::Base09Credibility cred = UIBase::Base09Credibility::Normal;
        UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;
        switch (compat.Status())
        {
        case ES::Idle:
            reason = L"点击上方按钮生成报告";
            break;
        case ES::Generating:
            value = L"生成中";
            cred = UIBase::Base09Credibility::Stale;
            reason = compat.ActiveMode() == P4::ExportMode::MarkdownFile ? L"正在导出 Markdown…" : L"正在复制到剪贴板…";
            break;
        case ES::Succeeded:
            value = L"成功";
            tone = UITheme::SemanticTone::Positive;
            reason = compat.Message();
            break;
        case ES::Failed:
            value = L"失败";
            cred = UIBase::Base09Credibility::Error;
            tone = UITheme::SemanticTone::Error;
            reason = compat.Message();
            break;
        case ES::Canceled:
            value = L"未确认";
            cred = UIBase::Base09Credibility::Unknown;
            reason = L"未收到状态回执，请检查剪贴板或下载目录";
            break;
        }
        compatReadout.Update(value, L"", cred, reason, tone);
        bool const busy = compat.Status() == ES::Generating;
        compatCopyBtn.SetEnabled(!busy);
        compatExportBtn.SetEnabled(!busy);
        compatCopyBtn.SetBusy(busy && compat.ActiveMode() == P4::ExportMode::Clipboard);
        compatExportBtn.SetBusy(busy && compat.ActiveMode() == P4::ExportMode::MarkdownFile);
    }

    // ==================================================================
    // Ticker (single 1 Hz timer for wizard countdown + pending / timeout states)
    // ==================================================================
    bool NeedTicker() const
    {
        return SafePortInFlight()
            || probeState.IsProbing()
            || smartInput.isSwitching()
            || syncTogglePending
            || alphaTogglePending
            || compat.Status() != P4::ExportStatus::Idle;
    }

    void EnsureTicker()
    {
        if (torndown || !dq) return;
        if (!ticker)
        {
            ticker = dq.CreateTimer();
            ticker.Interval(std::chrono::seconds(1));
            ticker.IsRepeating(true);
            tickToken = ticker.Tick([this, alive = aliveFlag](auto const&, auto const&) {
                if (!alive || !*alive) return;
                OnTick();
            });
        }
        if (!ticker.IsRunning()) ticker.Start();
    }

    void OnTick()
    {
        if (SafePortInFlight())
        {
            auto const ph = safePort.Phase();
            if (ph == P4::SafePortLearningController::TrialPhase::TrialActive ||
                ph == P4::SafePortLearningController::TrialPhase::AwaitingExplicitSave)
            {
                auto const r = safePort.Tick(1);
                if (r.abortReason == P4::SafePortLearningController::AbortReason::TimeoutExpired)
                {
                    SetPortNotice(UIBase::Base10NoticeKind::Recoverable, L"试切已超时取消",
                        L"超时后不会再发送任何指令；如需重试请重新开始。");
                    safePort.Reset();
                    wizardSig.clear();
                }
            }
        }
        SyncDisplaySafePoints();
        if (hasSummary) RefreshAll(false);
        if (!NeedTicker() && ticker) ticker.Stop();
    }

    // ==================================================================
    // Page lifecycle
    // ==================================================================
    std::wstring prevSelectedForDrags;

    void Present(UITransition::Summary const& s, uint64_t rev, bool force, bool dragInterrupted)
    {
        summary = s;
        revision = rev;
        hasSummary = true;
        if (dragInterrupted)
        {
            hotplugNoticeText = L"目标显示器在拖动期间已断开或切换，操作已安全取消。";
        }
        RefreshAll(force || dragInterrupted);
        SyncDisplaySafePoints();
        if (dragInterrupted)
        {
            theme.EndInteraction();
            SyncBrightnessSlider(true);
            RefreshBrightnessNotice();
        }
    }

    bool HasActiveInteraction() const
    {
        return flow.IsDragging() || contrastDragging || volumeDragging || builtinDragging
            || SafePortInFlight()
            || !renameKey.empty() || !deleteKey.empty() || !bindSourceKey.empty();
    }

    void CancelTransient()
    {
        if (flow.IsDragging())
        {
            flow.CancelDrag(UIP3Shell::DragEndReason::Cancelled);
            theme.EndInteraction();
        }
        bool const hadOther = contrastDragging || volumeDragging || builtinDragging;
        contrastDragging = false;
        volumeDragging = false;
        builtinDragging = false;
        contrastDragTarget.clear();
        volumeDragTarget.clear();
        if (hadOther) theme.EndInteraction();

        ReleaseAllSliderCapturesImpl();

        if (SafePortInFlight())
        {
            safePort.CancelTrial();   // zero hardware commands on cancel
            safePort.Reset();
            wizardSig.clear();
        }
        renameKey.clear();
        deleteKey.clear();
        bindSourceKey.clear();
        SyncDisplaySafePoints();
        dirDyn.sig.clear();
        bindDyn.sig.clear();
        dirForce = true;
        if (hasSummary)
        {
            SyncBrightnessSlider(true);
            SyncBuiltinSlider();
            SyncContrastSlider();
            SyncVolumeSlider();
            ScheduleRefresh();
        }
    }

    void ApplyTheme()
    {
        auto const& snap = Snap();
        for (auto& g : groups) g.ApplySnapshot(snap);
        for (auto& entry : staticTexts) StyleText(entry.first, entry.second);

        brightnessSlider.ApplySnapshot(snap);
        builtinSlider.ApplySnapshot(snap);
        contrastSlider.ApplySnapshot(snap);
        volumeSlider.ApplySnapshot(snap);
        if (muteButton) muteButton->ApplySnapshot(snap);
        if (syncToggle) syncToggle->ApplySnapshot(snap);
        if (adbToggle) adbToggle->ApplySnapshot(snap);
        if (bleToggle) bleToggle->ApplySnapshot(snap);
        if (alphaToggle) alphaToggle->ApplySnapshot(snap);

        tierReadout.ApplySnapshot(snap);
        statusReadout.ApplySnapshot(snap);
        identifyAllBtn.ApplySnapshot(snap);
        lanScanBtn.ApplySnapshot(snap);
        refreshBtn.ApplySnapshot(snap);
        lanProgress.ApplySnapshot(snap);
        manualNameField.ApplySnapshot(snap);
        manualIpField.ApplySnapshot(snap);
        manualAddBtn.ApplySnapshot(snap);
        for (auto& b : staticButtons) b.ApplySnapshot(snap);
        adbField.ApplySnapshot(snap);
        adbSaveBtn.ApplySnapshot(snap);
        adbConnectBtn.ApplySnapshot(snap);
        adbProgress.ApplySnapshot(snap);
        adbReadout.ApplySnapshot(snap);
        if (adbNotice) adbNotice->ApplySnapshot(snap);
        bleIdField.ApplySnapshot(snap);
        bleAddrField.ApplySnapshot(snap);
        bleTokenField.ApplySnapshot(snap);
        bleDeployBtn.ApplySnapshot(snap);
        bleSaveBtn.ApplySnapshot(snap);
        bleScanBtn.ApplySnapshot(snap);
        bleProgress.ApplySnapshot(snap);
        blePreview.ApplySnapshot(snap);
        if (bleNotice) bleNotice->ApplySnapshot(snap);
        reprobeBtn.ApplySnapshot(snap);
        probeProgress.ApplySnapshot(snap);
        portLabelField.ApplySnapshot(snap);
        portCodeField.ApplySnapshot(snap);
        portAddBtn.ApplySnapshot(snap);
        portTrialBtn.ApplySnapshot(snap);
        if (portNoticeW) portNoticeW->ApplySnapshot(snap);
        compatCopyBtn.ApplySnapshot(snap);
        compatExportBtn.ApplySnapshot(snap);
        compatReadout.ApplySnapshot(snap);

        // Dynamic sections are rebuilt with the new snapshot on the next refresh.
        lastSelectorSig.clear();
        lastBrightnessNoticeSig.clear();
        pictureDyn.sig.clear();
        inputDyn.sig.clear();
        recoveryDyn.sig.clear();
        dirDyn.sig.clear();
        bindDyn.sig.clear();
        ipPoolDyn.sig.clear();
        bleDevicesDyn.sig.clear();
        bleAuthDyn.sig.clear();
        capsDyn.sig.clear();
        portListDyn.sig.clear();
        wizardSig.clear();
        if (hasSummary) RefreshAll(true);
    }
};

// ----------------------------------------------------------------------
// Out-of-class definitions of the large Impl members declared above.
// ----------------------------------------------------------------------
void UIP4DisplayPage::Impl::BuildUi()
{
    root.Orientation(Orientation::Vertical);
    root.Spacing(14.0);

    BuildSelectorGroup();     // Display-01
    BuildAdjustGroup();       // Display-02
    BuildPictureGroup();      // Display-03
    BuildInputGroup();        // Display-04
    BuildRecoveryGroup();     // Display-05
    BuildDirectoryGroup();    // Display-06 (directory)
    BuildBindingGroup();      // Display-06 (binding)
    BuildAdbGroup();          // Display-07
    BuildBleGroup();          // Display-08
    BuildCapsGroup();         // Display-09
    BuildPortsGroup();        // Display-10
    BuildCompatGroup();       // Display-11
}

void UIP4DisplayPage::Impl::ReleaseAllSliderCaptures()
{
    ReleaseAllSliderCapturesImpl();
}

void UIP4DisplayPage::Impl::RefreshAll(bool force)
{
    if (!hasSummary || torndown) return;

    // Adjustment projection (audio-mixer rule is owned by the Quick Panel; picture module toggle does not hide
    // the Control Center controls).
    auto fresh = P4::DisplayAdjustmentProjection::FromSnapshot(state, false, true);
    bool const switched = fresh.selectedStableKey != proj.selectedStableKey;
    proj = std::move(fresh);
    proj.OnDisplaySwitched(proj.selectedStableKey);

    if (prevSelectedForDrags != summary.selected)
    {
        prevSelectedForDrags = summary.selected;
        if (contrastDragging) CancelContrastDrag();
        if (volumeDragging) CancelVolumeDrag();
        if (builtinDragging)
        {
            builtinDragging = false;
            theme.EndInteraction();
        }
    }
    (void)switched;

    std::wstring const msig = MonitorSignature();
    if (force || msig != monitorSigCache)
    {
        monitorSigCache = msig;
        modelDirty = true;
    }
    if (modelDirty) ReloadModel();

    HandleTopology();
    UpdateSelector(force);
    UpdateAdjust();
    UpdatePicture(force);
    UpdateInput(force);
    UpdateRecovery(force);
    UpdateDirectory(force);
    UpdateLanProgress();
    UpdateBinding(force);
    UpdateConnection(force);
    UpdateCaps(force);
    UpdatePorts(force);
    UpdateCompat();
    SyncDisplaySafePoints();

    if (NeedTicker()) EnsureTicker();
}

// ======================================================================
// UIP4DisplayPage (public surface)
// ======================================================================
UIP4DisplayPage::UIP4DisplayPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    UIP3Shell::ControlCenterNavState& navState,
    UIP3Shell::BrightnessFlowController& brightnessFlow,
    Callbacks callbacks)
{
    m_root = StackPanel();
    m_impl = std::make_unique<Impl>(
        state, themeRuntime, navState, brightnessFlow, std::move(callbacks), m_alive, m_root);
}

UIP4DisplayPage::~UIP4DisplayPage()
{
    if (m_alive) *m_alive = false;
    try
    {
        m_impl.reset();
    }
    catch (...)
    {
    }
    m_root = nullptr;
}

void UIP4DisplayPage::Present(
    UITransition::Summary const& summary,
    uint64_t revision,
    bool force,
    bool dragInterrupted)
{
    if (m_impl) m_impl->Present(summary, revision, force, dragInterrupted);
}

void UIP4DisplayPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

void UIP4DisplayPage::CancelTransientInteractions()
{
    if (m_impl) m_impl->CancelTransient();
}

bool UIP4DisplayPage::HasActiveInteraction() const
{
    return m_impl && m_impl->HasActiveInteraction();
}
