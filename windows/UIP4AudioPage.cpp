#include "pch.h"
#include "UIP4AudioPage.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include "AudioRouterThumbnails.h"
#include "Config.h"
#include "LiquidGlass.h"
#include "UIBaseComponents.h"
#include "UIThemeWinAdapter.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;

namespace
{
    namespace P4A = UIP4AudioSettings;
    namespace TP = TrayProtocol;

    constexpr double kPi = 3.14159265358979323846;
    constexpr ULONGLONG kAudioDragThrottleMs = 33ULL;

    void AddCol(Grid const& grid, GridUnitType unit, double value)
    {
        ColumnDefinition def;
        def.Width(GridLength{ value, unit });
        grid.ColumnDefinitions().Append(def);
    }

    double EffectiveFontScale(UITheme::ThemeSnapshot const& snap) noexcept
    {
        return (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
            ? snap.environment.fontScale
            : 1.0;
    }

    // Stores weak element references + winrt::event_token revokers so every dynamically
    // registered pointer/size event is deterministically revoked on rebuild and destruction.
    struct EventTokenBag
    {
        std::vector<std::function<void()>> revokers;

        void Add(std::function<void()> revoker)
        {
            if (revoker) revokers.push_back(std::move(revoker));
        }

        void RevokeAll()
        {
            for (auto& fn : revokers)
            {
                try
                {
                    if (fn) fn();
                }
                catch (...) {}
            }
            revokers.clear();
        }

        ~EventTokenBag()
        {
            RevokeAll();
        }
    };

    void TrackPointerPressed(EventTokenBag& bag, UIElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.PointerPressed(tok);
        });
    }

    void TrackPointerMoved(EventTokenBag& bag, UIElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.PointerMoved(tok);
        });
    }

    void TrackPointerReleased(EventTokenBag& bag, UIElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.PointerReleased(tok);
        });
    }

    void TrackPointerCanceled(EventTokenBag& bag, UIElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.PointerCanceled(tok);
        });
    }

    void TrackPointerCaptureLost(EventTokenBag& bag, UIElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.PointerCaptureLost(tok);
        });
    }

    void TrackSizeChanged(EventTokenBag& bag, FrameworkElement const& el, winrt::event_token tok)
    {
        if (!tok.value) return;
        auto weak = winrt::make_weak(el);
        bag.Add([weak, tok] {
            if (auto strong = weak.get()) strong.SizeChanged(tok);
        });
    }

    wchar_t const* GlyphForOutputKind(int kind) noexcept
    {
        switch (kind)
        {
        case 1: return L"\uE7F6"; // Headphones
        case 2: return L"\uE7F4"; // Monitor
        case 3: return L"\uE770"; // Laptop / built-in
        default: return L"\uE767"; // Speaker
        }
    }

    std::string ViewModeToId(P4A::AudioViewMode mode)
    {
        switch (mode)
        {
        case P4A::AudioViewMode::Tape:   return "tape";
        case P4A::AudioViewMode::Matrix: return "matrix";
        case P4A::AudioViewMode::Dial:   return "dial";
        }
        return "tape";
    }

    P4A::AudioViewMode ParseViewModeId(std::string const& id) noexcept
    {
        if (id == "matrix") return P4A::AudioViewMode::Matrix;
        if (id == "dial")   return P4A::AudioViewMode::Dial;
        return P4A::AudioViewMode::Tape;
    }

    std::wstring BluetoothCalibrationLabel(P4A::BluetoothCalibrationState st)
    {
        switch (st)
        {
        case P4A::BluetoothCalibrationState::Idle:       return L"\u5F85\u6821\u51C6";
        case P4A::BluetoothCalibrationState::Measuring:  return L"\u6D4B\u91CF\u4E2D";
        case P4A::BluetoothCalibrationState::Calibrated: return L"\u5DF2\u6821\u51C6";
        case P4A::BluetoothCalibrationState::Failed:     return L"\u6821\u51C6\u5931\u8D25";
        }
        return {};
    }

    std::wstring SoloSyncModeLabel(P4A::SoloSyncMode mode)
    {
        switch (mode)
        {
        case P4A::SoloSyncMode::Off:        return L"\u9ED8\u8BA4";
        case P4A::SoloSyncMode::SoloOutput: return L"Solo";
        case P4A::SoloSyncMode::SyncGroup:  return L"Sync";
        }
        return {};
    }

    struct SuspendedOutputSummary
    {
        std::wstring key{};
        std::wstring reason{};
    };

    SuspendedOutputSummary CollectSuspendedOutputs(P4A::AudioStateView const& view)
    {
        SuspendedOutputSummary out{};
        std::wstring names;
        int count = 0;
        for (auto const& o : view.outputs)
        {
            if (!o.suspendedByDisconnect) continue;
            if (count > 0)
            {
                out.key += L"|";
                names += L"\u3001";
            }
            out.key += Util::Utf8ToWide(o.globalId);
            names += o.displayName.empty() ? Util::Utf8ToWide(o.globalId) : o.displayName;
            ++count;
        }
        if (count > 0)
        {
            out.reason = L"\u68C0\u6D4B\u5230\u8033\u673A\u65AD\u5F00\uFF08" + names
                + L"\uFF09\uFF0C\u5DF2\u81EA\u52A8\u9759\u97F3\u9632\u6B62\u5916\u653E\uFF08\u4EC5\u53EA\u8BFB\u63D0\u793A\uFF0C\u4E0D\u4F1A\u81EA\u52A8\u89E3\u9664\u9759\u97F3\uFF09\u3002";
        }
        return out;
    }
} // namespace

// =============================================================================
// UIP4AudioDeckView (Reusable Audio-01..Audio-06 + D14 Slot)
// =============================================================================

struct UIP4AudioDeckView::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    std::string windowId;
    bool compactMode{ false };
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    // Persistent structural hosts
    Border recoveryHost{ nullptr };
    Border protectionHost{ nullptr };
    Border summaryHost{ nullptr };
    Border modeSelectorHost{ nullptr };
    Border routerBodyHost{ nullptr };
    Border compactMicHost{ nullptr };
    Border d14Host{ nullptr };

    // Persistent master summary controls (kept alive so dragging master slider never breaks!)
    std::unique_ptr<UIBase::Base01Group> masterGroup;
    UIBase::Base06RangeSliderControl masterSlider;
    std::unique_ptr<UIBase::Base02Button> masterMuteBtn;
    std::unique_ptr<UIBase::Base02Button> expandToggleBtn;
    std::unique_ptr<UIBase::Base04ToggleControl> showInPanelToggle;
    std::optional<UIBase::Base03SettingsRow> showInPanelRow;
    std::optional<UIBase::Base09StatusReadout> masterReadout;
    std::optional<UIBase::Base09StatusReadout> primaryIoReadout;
    Border quickOutputStripHost{ nullptr };
    std::unique_ptr<UIBase::Base05OptionGroup> quickOutputStrip;
    std::unique_ptr<UIBase::Base05OptionGroup> viewModeSelector;
    TextBlock masterSliderCaption{ nullptr };
    TextBlock quickOutputsCaption{ nullptr };

    // Compact-mode Audio-07 collapsible microphone section (QuickPanel Audio Tab)
    std::unique_ptr<UIBase::Base01Group> compactMicGroup;
    std::unique_ptr<UIBase::Base02Button> compactMicMuteBtn;
    UIBase::Base06RangeSliderControl compactMicGainSlider;
    TextBlock compactMicGainCaption{ nullptr };
    Border compactMicDynamicHost{ nullptr };
    P4A::AudioMicDispatchPolicy compactMicPolicy{};
    bool compactMicGainDragging{ false };
    bool hasLocalCompactMicExpanded{ false };
    bool localCompactMicExpanded{ true };
    bool lastSnapCompactMicExpanded{ false };
    std::string compactActiveMicId{};
    ULONGLONG lastCompactMicPreviewTick{ 0 };
    std::vector<UIBase::Base02Button> compactMicButtons;
    std::vector<UIBase::Base10InlineNotice> compactMicNotices;
    std::vector<TextBlock> compactMicTexts;
    std::wstring lastCompactMicSig;

    // A15 headphone disconnect anti-speaker-blast guard (shown in compact summary)
    P4A::HeadphoneProtectionGuard protectionGuard{};
    std::wstring lastSuspendedDevicesKey{};
    std::optional<UIBase::Base10InlineNotice> protectionNotice;
    std::wstring lastProtectionSig;

    // Local interaction / gesture state
    bool masterDragging{ false };
    ULONGLONG lastPreviewTick{ 0 };
    P4A::AudioMixerGestureMachine activeTileGesture{};
    bool deferRebuild{ false };
    bool pendingRebuild{ false };
    bool hasLocalViewMode{ false };
    P4A::AudioViewMode localViewMode{ P4A::AudioViewMode::Tape };
    bool hasLocalExpanded{ false };
    bool localExpanded{ true };
    bool lastSnapExpanded{ false };
    std::string tapeEditingOutputId{};
    // G10: per-(windowId, outputEndpointId, part) dial state
    std::unordered_map<std::string, int> dialDraftVolumeByKey;
    std::string activeDialKey{};
    bool dialDragging{ false };
    double dialPressX{ 0.0 };
    double dialPressY{ 0.0 };
    double dialLastAngleDeg{ 0.0 };
    double dialAccumDeg{ 0.0 };
    int dialStartVolume{ 0 };
    int dialCurrentVolume{ 0 };
    bool dialCrossedThreshold{ false };
    uint32_t dialPointerId{ 0 };

    // Dynamic widgets & token revokers
    EventTokenBag dynamicTokens;
    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base05OptionGroup> optionGroups;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::vector<TextBlock> texts;

    std::wstring lastQuickStripSig;
    std::wstring lastDynamicSig;
    uint64_t lastThemeSeq{ 0 };

    Impl(
        TP::Snapshot const& s,
        UIP3ThemeRuntime& tr,
        std::string winId,
        bool compact,
        Callbacks cbs,
        std::shared_ptr<bool> alive)
        : state(s)
        , themeRuntime(tr)
        , windowId(winId.empty() ? std::string("control-center") : std::move(winId))
        , compactMode(compact)
        , callbacks(std::move(cbs))
        , aliveFlag(std::move(alive))
    {}

    ~Impl()
    {
        CancelAllInteractions();
        dynamicTokens.RevokeAll();
    }

    void EmitAudio(TP::AudioMixerCommandPayload const& payload)
    {
        if (callbacks.sendAudioCommand)
        {
            callbacks.sendAudioCommand(payload);
        }
    }

    void EmitOptionalAudio(std::optional<TP::AudioMixerCommandPayload> const& payload)
    {
        if (payload.has_value())
        {
            EmitAudio(*payload);
        }
    }

    bool IsInteracting() const noexcept
    {
        return masterDragging
            || compactMicGainDragging
            || deferRebuild
            || activeTileGesture.ShouldDeferDestructiveRebuild()
            || dialDragging;
    }

    void CancelAllInteractions()
    {
        bool wasInteracting = IsInteracting();
        if (masterDragging)
        {
            masterDragging = false;
            masterSlider.SyncValue(0.0, false, false, false);
        }
        if (compactMicGainDragging)
        {
            compactMicGainDragging = false;
            compactMicGainSlider.SyncValue(0.0, false, false, false);
        }
        if (activeTileGesture.CurrentPhase() != P4A::AudioMixerGestureMachine::Phase::Idle)
        {
            (void)activeTileGesture.Cancel();
        }
        dialDragging = false;
        dialCrossedThreshold = false;
        dialAccumDeg = 0.0;
        dialPointerId = 0;
        activeDialKey.clear();
        deferRebuild = false;
        protectionGuard.OnPageSwitched();
        if (wasInteracting)
        {
            themeRuntime.EndInteraction();
        }
        if (pendingRebuild)
        {
            pendingRebuild = false;
        }
    }

    void FlushPendingRebuildIfIdle()
    {
        if (!IsInteracting() && pendingRebuild)
        {
            pendingRebuild = false;
            Present(true);
        }
    }

    P4A::AudioViewMode EffectiveViewMode(P4A::AudioStateView const& view) const noexcept
    {
        return hasLocalViewMode ? localViewMode : view.viewMode;
    }

    bool EffectiveExpanded(P4A::AudioStateView const& view) const noexcept
    {
        if (!compactMode) return true;
        return hasLocalExpanded ? localExpanded : view.audioRouterExpanded;
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();
        double const scale = EffectiveFontScale(snap);

        recoveryHost = Border();
        recoveryHost.Visibility(Visibility::Collapsed);
        root.Children().Append(recoveryHost);

        protectionHost = Border();
        protectionHost.Visibility(Visibility::Collapsed);
        root.Children().Append(protectionHost);

        // =====================================================================
        // Audio-01: Persistent Master Output Summary + Quick Outputs Strip
        // =====================================================================
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            Grid ioGrid;
            AddCol(ioGrid, GridUnitType::Star, 1.0);
            AddCol(ioGrid, GridUnitType::Star, 1.0);
            ioGrid.ColumnSpacing(10.0);

            UIBase::Base09ReadoutOptions mOpts{};
            mOpts.label = std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MasterOutput));
            mOpts.value = L"0";
            mOpts.unit = L"%";
            masterReadout = UIBase::CreateBase09StatusReadout(snap, std::move(mOpts));
            Grid::SetColumn(masterReadout->Root(), 0);
            ioGrid.Children().Append(masterReadout->Root());

            UIBase::Base09ReadoutOptions ioOpts{};
            ioOpts.label = L"\u4E3B\u8F93\u51FA / \u9EA6\u514B\u98CE";
            ioOpts.value = L"\u2014";
            primaryIoReadout = UIBase::CreateBase09StatusReadout(snap, std::move(ioOpts));
            Grid::SetColumn(primaryIoReadout->Root(), 1);
            ioGrid.Children().Append(primaryIoReadout->Root());
            body.Children().Append(ioGrid);

            masterSliderCaption = TextBlock();
            masterSliderCaption.Text(winrt::hstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MasterOutput)));
            UIThemeWin::ApplyFontSpec(masterSliderCaption, snap.tokens.typeCaption, scale);
            masterSliderCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            body.Children().Append(masterSliderCaption);

            // Master output volume slider: scroll wheel strictly disabled!
            Grid sliderRow;
            AddCol(sliderRow, GridUnitType::Auto, 0.0);
            AddCol(sliderRow, GridUnitType::Star, 1.0);
            sliderRow.ColumnSpacing(8.0);

            UIBase::Base02ButtonOptions muteOpts{};
            muteOpts.label = L"\u9759\u97F3";
            muteOpts.leadingGlyph = L"\uE767";
            muteOpts.variant = UIBase::Base02Variant::Outlined;
            muteOpts.minHeight = 30.0;
            muteOpts.accessibleName = L"\u5207\u6362\u4E3B\u8F93\u51FA\u9759\u97F3";
            muteOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                EmitAudio(P4A::MakeToggleMasterOutputMuteCommand());
            };
            masterMuteBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(muteOpts)));
            Grid::SetColumn(masterMuteBtn->Root(), 0);
            sliderRow.Children().Append(masterMuteBtn->Root());

            masterSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
            masterSlider.SetWheelEnabled(false); // Scroll wheel MUST NOT adjust master audio volume
            masterSlider.SetAccessibleName(std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MasterOutput)));

            UIBase::Base06Callbacks mSliderCbs{};
            mSliderCbs.onBegin = [this, alive = aliveFlag](double) {
                if (!alive || !*alive) return;
                masterDragging = true;
                deferRebuild = true;
                themeRuntime.BeginInteraction();
                TP::AudioMixerCommandPayload beginPayload{};
                beginPayload.op = TP::AudioUiOp::BeginMasterOutputDrag;
                EmitAudio(beginPayload);
            };
            mSliderCbs.onPreview = [this, alive = aliveFlag](double val) {
                if (!alive || !*alive) return;
                ULONGLONG const now = ::GetTickCount64();
                if (now - lastPreviewTick < kAudioDragThrottleMs) return;
                lastPreviewTick = now;
                EmitAudio(P4A::MakeSetMasterOutputVolumeCommand(static_cast<int>(std::lround(val)), true));
            };
            mSliderCbs.onCommit = [this, alive = aliveFlag](double val, UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = masterDragging;
                masterDragging = false;
                deferRebuild = false;
                if (was) themeRuntime.EndInteraction();
                EmitAudio(P4A::MakeSetMasterOutputVolumeCommand(static_cast<int>(std::lround(val)), false));
                FlushPendingRebuildIfIdle();
            };
            mSliderCbs.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = masterDragging;
                masterDragging = false;
                deferRebuild = false;
                if (was) themeRuntime.EndInteraction();
                FlushPendingRebuildIfIdle();
            };
            masterSlider.SetCallbacks(std::move(mSliderCbs));
            Grid::SetColumn(masterSlider.Root(), 1);
            sliderRow.Children().Append(masterSlider.Root());
            body.Children().Append(sliderRow);

            // Online outputs quick-select strip
            quickOutputsCaption = TextBlock();
            quickOutputsCaption.Text(L"\u5728\u7EBF\u8F93\u51FA\u8BBE\u5907\uFF08\u6309\u7A33\u5B9A\u8EAB\u4EFD\u9009\u4E2D\uFF09");
            UIThemeWin::ApplyFontSpec(quickOutputsCaption, snap.tokens.typeCaption, scale);
            quickOutputsCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            body.Children().Append(quickOutputsCaption);

            quickOutputStripHost = Border();
            body.Children().Append(quickOutputStripHost);

            // Controls bar: Expand/Collapse (compact) OR Tray Card Visibility switch (Control Center)
            if (compactMode)
            {
                UIBase::Base02ButtonOptions expOpts{};
                expOpts.label = L"\u5C55\u5F00\u8DEF\u7531\u5DE5\u4F5C\u53F0";
                expOpts.leadingGlyph = L"\uE70D";
                expOpts.variant = UIBase::Base02Variant::Outlined;
                expOpts.minHeight = 30.0;
                expOpts.accessibleName = L"\u5C55\u5F00\u6216\u6298\u53E0\u97F3\u9891\u8DEF\u7531\u5DE5\u4F5C\u53F0";
                expOpts.onClick = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    bool const next = !(hasLocalExpanded ? localExpanded : state.audioRouterExpanded);
                    hasLocalExpanded = true;
                    localExpanded = next;
                    Config::SetAudioRouterExpanded(next);
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::SetAudioRouterExpanded, next ? 1 : 0);
                    }
                    Present(true);
                    if (callbacks.onLayoutChanged) callbacks.onLayoutChanged();
                };
                expandToggleBtn = std::make_unique<UIBase::Base02Button>(
                    UIBase::CreateBase02ActionButton(snap, std::move(expOpts)));
                body.Children().Append(expandToggleBtn->Root());
            }
            else
            {
                // A01: Tray visibility switch (hiding never stops audio & restores D05 hardware volume)
                showInPanelToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, state.showAudioMixerInPanel, false);
                showInPanelToggle->SetAccessibleName(L"\u5728\u6258\u76D8\u5FEB\u6377\u9762\u677F\u663E\u793A\u97F3\u9891\u6DF7\u97F3\u5361");
                showInPanelToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                    if (!alive || !*alive) return;
                    Config::SetShowAudioMixerInPanel(desired);
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::SetShowAudioMixer, desired ? 1 : 0);
                    }
                });

                UIBase::Base03RowOptions showRowOpts{};
                showRowOpts.title = L"\u5728\u6258\u76D8\u5FEB\u6377\u9762\u677F\u663E\u793A\u97F3\u9891\u5361\u7247";
                showRowOpts.summary = L"\u9690\u85CF\u4E0D\u505C\u6B62\u97F3\u9891\u670D\u52A1\uFF0C\u5E76\u5728\u5C4F\u5E55\u9875\u6062\u590D\u663E\u793A\u5668\u786C\u4EF6\u97F3\u91CF\u6ED1\u6746 (D05)";
                showRowOpts.iconGlyph = L"\uE767";
                showRowOpts.mode = UIBase::Base03Mode::ReadOnly;
                showRowOpts.trailingControl = showInPanelToggle->Root();
                showInPanelRow = UIBase::CreateBase03SettingsRow(snap, std::move(showRowOpts));
                body.Children().Append(showInPanelRow->Root());
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u6DF7\u97F3\u5668\u6458\u8981";
            grpOpts.subtitle = L"\u4E3B\u8F93\u51FA\u97F3\u91CF\u6ED1\u6746\u7981\u7528\u6EDA\u8F6E\uFF0C\u540C\u540D\u8BBE\u5907\u81EA\u52A8\u6807\u6CE8\u5F52\u5C5E\u4E3B\u673A";
            masterGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            summaryHost = Border();
            summaryHost.Child(masterGroup->Root());
            root.Children().Append(summaryHost);
        }

        // =====================================================================
        // Audio-02: Persistent 3-Way Route View Selector (Tape / Matrix / Dial)
        // =====================================================================
        {
            UIBase::Base05OptionGroupOptions vmOpts{};
            vmOpts.selectionMode = UIBase::Base05SelectionMode::Single;
            vmOpts.accessibleName = L"\u97F3\u9891\u8DEF\u7531\u89C6\u56FE\u6A21\u5F0F";
            vmOpts.items = {
                { "tape",   L"\u573A\u666F\u78C1\u5E26", true, L"\u573A\u666F\u78C1\u5E26\u89C6\u56FE" },
                { "matrix", L"\u89E6\u70B9\u77E9\u9635", true, L"\u89E6\u70B9\u77E9\u9635\u89C6\u56FE" },
                { "dial",   L"\u76D1\u542C\u8F6C\u76D8", true, L"\u76D1\u542C\u8F6C\u76D8\u89C6\u56FE" }
            };
            vmOpts.selectedIds = { ViewModeToId(P4A::FromProtocolViewMode(state.audioViewMode)) };
            vmOpts.onSelectionRequested = [this, alive = aliveFlag](std::string const& id, bool desired) {
                if (!alive || !*alive || !desired) return;
                auto const nextMode = ParseViewModeId(id);
                auto const currentView = P4A::ProjectAudioSnapshot(state);
                // Plan switch: strictly zero volume / mute / routing mutations!
                auto const plan = P4A::ViewModeSwitchPlan::Plan(
                    EffectiveViewMode(currentView), nextMode, currentView.focusedOutputId);
                hasLocalViewMode = true;
                localViewMode = plan.toMode;
                tapeEditingOutputId.clear();
                int const protoVal = static_cast<int>(P4A::ToProtocolViewMode(plan.toMode));
                Config::SetAudioRouterViewMode(protoVal);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetAudioRouterViewMode, protoVal);
                }
                Present(true);
                if (callbacks.onLayoutChanged) callbacks.onLayoutChanged();
            };
            viewModeSelector = std::make_unique<UIBase::Base05OptionGroup>(
                UIBase::CreateBase05OptionGroup(snap, std::move(vmOpts)));
            modeSelectorHost = Border();
            modeSelectorHost.Child(viewModeSelector->Root());
            root.Children().Append(modeSelectorHost);
        }

        routerBodyHost = Border();
        root.Children().Append(routerBodyHost);

        if (compactMode)
        {
            localCompactMicExpanded = state.audioMicExpanded;
            lastSnapCompactMicExpanded = state.audioMicExpanded;

            UIBase::Base02ButtonOptions micMuteOpts{};
            micMuteOpts.label = L"\u9759\u97F3";
            micMuteOpts.leadingGlyph = L"\uE720";
            micMuteOpts.variant = UIBase::Base02Variant::Outlined;
            micMuteOpts.minHeight = 28.0;
            micMuteOpts.accessibleName = L"\u5207\u6362\u9EA6\u514B\u98CE\u9759\u97F3";
            micMuteOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (!compactActiveMicId.empty())
                {
                    EmitOptionalAudio(P4A::MakeToggleMicMuteCommand(compactActiveMicId));
                }
            };
            compactMicMuteBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(micMuteOpts)));

            StackPanel micBody;
            micBody.Orientation(Orientation::Vertical);
            micBody.Spacing(8.0);

            compactMicGainCaption = TextBlock();
            compactMicGainCaption.Text(winrt::hstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MicrophoneGain)));
            UIThemeWin::ApplyFontSpec(compactMicGainCaption, snap.tokens.typeCaption, scale);
            compactMicGainCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            micBody.Children().Append(compactMicGainCaption);

            compactMicGainSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
            compactMicGainSlider.SetWheelEnabled(false); // Scroll wheel strictly disabled on mic gain
            compactMicGainSlider.SetAccessibleName(std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MicrophoneGain)));
            UIBase::Base06Callbacks micSliderCbs{};
            micSliderCbs.onBegin = [this, alive = aliveFlag](double) {
                if (!alive || !*alive) return;
                compactMicGainDragging = true;
                deferRebuild = true;
                themeRuntime.BeginInteraction();
            };
            micSliderCbs.onPreview = [this, alive = aliveFlag](double val) {
                if (!alive || !*alive || compactActiveMicId.empty()) return;
                ULONGLONG const now = ::GetTickCount64();
                if (now - lastCompactMicPreviewTick < kAudioDragThrottleMs) return;
                lastCompactMicPreviewTick = now;
                EmitOptionalAudio(P4A::MakeSetMicVolumeCommand(
                    compactActiveMicId, static_cast<int>(std::lround(val)), true));
            };
            micSliderCbs.onCommit = [this, alive = aliveFlag](double val, UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = compactMicGainDragging;
                compactMicGainDragging = false;
                deferRebuild = false;
                if (was) themeRuntime.EndInteraction();
                if (!compactActiveMicId.empty())
                {
                    EmitOptionalAudio(P4A::MakeSetMicVolumeCommand(
                        compactActiveMicId, static_cast<int>(std::lround(val)), false));
                }
                FlushPendingRebuildIfIdle();
            };
            micSliderCbs.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = compactMicGainDragging;
                compactMicGainDragging = false;
                deferRebuild = false;
                if (was) themeRuntime.EndInteraction();
                FlushPendingRebuildIfIdle();
            };
            compactMicGainSlider.SetCallbacks(std::move(micSliderCbs));
            micBody.Children().Append(compactMicGainSlider.Root());

            compactMicDynamicHost = Border();
            micBody.Children().Append(compactMicDynamicHost);

            UIBase::Base01GroupOptions micGrpOpts{};
            micGrpOpts.title = L"\u9EA6\u514B\u98CE\u8F93\u5165\u4E0E\u5206\u53D1";
            micGrpOpts.subtitle = L"\u70B9\u51FB\u6807\u9898\u5C55\u5F00/\u6298\u53E0\uFF1B\u53F3\u4FA7\u9759\u97F3\u94AE\u4EC5\u5207\u6362\u9759\u97F3";
            micGrpOpts.collapsible = true;
            micGrpOpts.initiallyExpanded = state.audioMicExpanded;
            micGrpOpts.trailingAction = compactMicMuteBtn->Root();
            micGrpOpts.onExpandedChanged = [this, alive = aliveFlag](bool nextExpanded) {
                if (!alive || !*alive) return;
                hasLocalCompactMicExpanded = true;
                localCompactMicExpanded = nextExpanded;
                Config::SetAudioMicExpanded(nextExpanded);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetAudioMicExpanded, nextExpanded ? 1 : 0);
                }
                if (callbacks.onLayoutChanged) callbacks.onLayoutChanged();
            };
            compactMicGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, micBody, std::move(micGrpOpts)));

            compactMicHost = Border();
            compactMicHost.Child(compactMicGroup->Root());
            compactMicHost.Visibility(Visibility::Collapsed);
            root.Children().Append(compactMicHost);
        }

        d14Host = Border();
        d14Host.Visibility(Visibility::Collapsed);
        root.Children().Append(d14Host);
    }

    // Audio-03: Tactile monochrome mixer tile backed by UIP4AudioSettings::AudioMixerGestureMachine
    // - 4 DIP horizontal drag threshold (<4 DIP release -> ToggleMute; >=4 DIP -> volume drag only)
    // - Dragging back to start after crossing 4 DIP NEVER emits ToggleMute
    // - PointerCanceled / PointerCaptureLost NEVER emits ToggleMute
    // - Scroll wheel NEVER changes volume
    Border CreateAudio03MixerTile(
        UITheme::ThemeSnapshot const& snap,
        P4A::AudioVolumeKind kind,
        std::string const& targetId,
        std::wstring const& title,
        std::wstring const& subCaption,
        int volume,
        bool muted,
        bool enabled,
        wchar_t const* glyph,
        std::optional<int> readOnlyEffectiveLevel = std::nullopt)
    {
        double const scale = EffectiveFontScale(snap);
        int const clampedVol = std::clamp(volume, 0, 100);
        auto const tileBg = snap.tokens.Color("color.tile");
        auto const fillColor = muted
            ? snap.tokens.Color("color.line").WithAlpha(0x38)
            : snap.tokens.Color("color.ink").WithAlpha(snap.effectiveMode == UITheme::ResolvedMode::Dark ? 0x2E : 0x1E);

        Border outer;
        outer.CornerRadius(UIThemeWin::ToCornerRadius(10.0));
        outer.Background(UIThemeWin::ToBrush(tileBg));
        outer.BorderBrush(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
        outer.BorderThickness(UIThemeWin::ToThickness(1.0));
        outer.MinHeight(54.0);
        outer.Opacity(enabled ? 1.0 : 0.48);

        std::wstring const kindLabel(P4A::AudioVolumeKindLabel(kind));
        std::wstring const a11y = title + L"\uFF0C" + kindLabel + L"\uFF0C"
            + (muted ? L"\u5DF2\u9759\u97F3" : (std::to_wstring(clampedVol) + L"%"));
        Automation::AutomationProperties::SetName(outer, winrt::hstring(a11y));

        Grid layered;

        // Horizontal proportional fill bar
        Border fillBar;
        fillBar.HorizontalAlignment(HorizontalAlignment::Left);
        fillBar.VerticalAlignment(VerticalAlignment::Stretch);
        fillBar.CornerRadius(UIThemeWin::ToCornerRadius(9.0));
        fillBar.Background(UIThemeWin::ToBrush(fillColor));
        fillBar.IsHitTestVisible(false);
        layered.Children().Append(fillBar);

        // Foreground content
        Grid content;
        content.Padding(UIThemeWin::ToThickness(10.0, 8.0, 10.0, 8.0));
        content.ColumnSpacing(8.0);
        content.IsHitTestVisible(false);
        AddCol(content, GridUnitType::Auto, 0.0);
        AddCol(content, GridUnitType::Star, 1.0);
        AddCol(content, GridUnitType::Auto, 0.0);

        FontIcon icon;
        icon.FontFamily(LiquidGlass::IconFontFamily());
        icon.Glyph(winrt::hstring(muted ? L"\uE74F" : glyph));
        icon.FontSize(14.0);
        icon.Foreground(UIThemeWin::ToBrush(muted ? snap.tokens.Color("color.secondary") : snap.tokens.Color("color.ink")));
        icon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(icon, 0);
        content.Children().Append(icon);

        StackPanel labelCol;
        labelCol.Orientation(Orientation::Vertical);
        labelCol.Spacing(2.0);
        labelCol.VerticalAlignment(VerticalAlignment::Center);

        TextBlock titleTb;
        titleTb.Text(winrt::hstring(title));
        titleTb.MaxLines(1);
        titleTb.TextTrimming(TextTrimming::CharacterEllipsis);
        UIThemeWin::ApplyFontSpec(titleTb, snap.tokens.typeBody, scale);
        titleTb.FontWeight(UIThemeWin::ToFontWeight(600));
        titleTb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
        labelCol.Children().Append(titleTb);

        std::wstring detail = kindLabel;
        if (!subCaption.empty()) detail += L" \u00B7 " + subCaption;
        if (readOnlyEffectiveLevel.has_value())
        {
            detail += L" \u00B7 " + std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::EffectiveOutputLevelReadOnly))
                + L" " + std::to_wstring(std::clamp(*readOnlyEffectiveLevel, 0, 100)) + L"%";
        }
        TextBlock subTb;
        subTb.Text(winrt::hstring(detail));
        subTb.MaxLines(1);
        subTb.TextTrimming(TextTrimming::CharacterEllipsis);
        UIThemeWin::ApplyFontSpec(subTb, snap.tokens.typeCaption, scale);
        subTb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        labelCol.Children().Append(subTb);
        Grid::SetColumn(labelCol, 1);
        content.Children().Append(labelCol);

        TextBlock valTb;
        valTb.Text(winrt::hstring(muted ? L"\u9759\u97F3" : (std::to_wstring(clampedVol) + L"%")));
        valTb.VerticalAlignment(VerticalAlignment::Center);
        UIThemeWin::ApplyFontSpec(valTb, snap.tokens.typeCaption, scale);
        valTb.FontWeight(UIThemeWin::ToFontWeight(600));
        LiquidGlass::SetTabularDigits(valTb);
        valTb.Foreground(UIThemeWin::ToBrush(muted ? snap.tokens.Color("color.secondary") : snap.tokens.Color("color.ink")));
        Grid::SetColumn(valTb, 2);
        content.Children().Append(valTb);

        layered.Children().Append(content);
        outer.Child(layered);

        struct TileVisualState
        {
            double width{ 160.0 };
            int displayVolume{ 0 };
            bool isMuted{ false };
        };
        auto tileSt = std::make_shared<TileVisualState>();
        tileSt->displayVolume = clampedVol;
        tileSt->isMuted = muted;

        auto weakOuter = winrt::make_weak(outer);
        auto weakFill = winrt::make_weak(fillBar);
        auto weakVal = winrt::make_weak(valTb);

        auto updateBarVisual = [tileSt, weakFill, weakVal]() {
            if (auto f = weakFill.get())
            {
                double const pct = static_cast<double>(std::clamp(tileSt->displayVolume, 0, 100)) / 100.0;
                f.Width((std::max)(0.0, tileSt->width * pct));
            }
            if (auto v = weakVal.get())
            {
                v.Text(winrt::hstring(tileSt->isMuted ? L"\u9759\u97F3" : (std::to_wstring(tileSt->displayVolume) + L"%")));
            }
        };

        auto sizeTok = outer.SizeChanged([alive = aliveFlag, tileSt, updateBarVisual](auto const&, SizeChangedEventArgs const& args) {
            if (!alive || !*alive) return;
            tileSt->width = (std::max)(1.0, static_cast<double>(args.NewSize().Width));
            updateBarVisual();
        });
        TrackSizeChanged(dynamicTokens, outer, sizeTok);

        if (!enabled || !P4A::IsWritable(kind) || targetId.empty())
        {
            return outer;
        }

        auto emitVol = [this, alive = aliveFlag, kind, targetId](int nextVal, bool preview) {
            if (!alive || !*alive) return;
            if (kind == P4A::AudioVolumeKind::HostSourceRatio)
            {
                EmitOptionalAudio(P4A::MakeSetHostVolumeCommand(targetId, nextVal, preview));
            }
            else if (kind == P4A::AudioVolumeKind::OutputDeviceVolume)
            {
                EmitOptionalAudio(P4A::MakeSetOutputVolumeCommand(targetId, nextVal, preview));
            }
            else if (kind == P4A::AudioVolumeKind::MicrophoneGain)
            {
                EmitOptionalAudio(P4A::MakeSetMicVolumeCommand(targetId, nextVal, preview));
            }
        };

        auto emitMute = [this, alive = aliveFlag, kind, targetId]() {
            if (!alive || !*alive) return;
            if (kind == P4A::AudioVolumeKind::HostSourceRatio)
            {
                EmitOptionalAudio(P4A::MakeToggleHostMuteCommand(targetId));
            }
            else if (kind == P4A::AudioVolumeKind::OutputDeviceVolume)
            {
                EmitOptionalAudio(P4A::MakeToggleOutputMuteCommand(targetId));
            }
            else if (kind == P4A::AudioVolumeKind::MicrophoneGain)
            {
                EmitOptionalAudio(P4A::MakeToggleMicMuteCommand(targetId));
            }
        };

        auto pressTok = outer.PointerPressed([this, alive = aliveFlag, weakOuter, targetId, tileSt](
                                                 auto const&, PointerRoutedEventArgs const& args) {
            if (!alive || !*alive) return;
            auto strong = weakOuter.get();
            if (!strong) return;
            auto pt = args.GetCurrentPoint(strong);
            auto props = pt.Properties();
            if (props.IsRightButtonPressed() || props.IsMiddleButtonPressed()) return;

            if (activeTileGesture.Begin(
                    args.Pointer().PointerId(),
                    targetId,
                    static_cast<double>(pt.Position().X),
                    static_cast<double>(pt.Position().Y),
                    tileSt->displayVolume))
            {
                deferRebuild = true;
                themeRuntime.BeginInteraction();
                strong.CapturePointer(args.Pointer());
                args.Handled(true);
            }
        });
        TrackPointerPressed(dynamicTokens, outer, pressTok);

        auto moveTok = outer.PointerMoved([this, alive = aliveFlag, weakOuter, targetId, tileSt, updateBarVisual, emitVol](
                                              auto const&, PointerRoutedEventArgs const& args) {
            if (!alive || !*alive) return;
            if (activeTileGesture.TargetId() != targetId) return;
            auto strong = weakOuter.get();
            if (!strong) return;
            auto pt = args.GetCurrentPoint(strong);
            double const trackW = (std::max)(40.0, tileSt->width);
            auto const out = activeTileGesture.Move(
                args.Pointer().PointerId(),
                static_cast<double>(pt.Position().X),
                static_cast<double>(pt.Position().Y),
                trackW);
            if (out == P4A::AudioMixerGestureMachine::Outcome::StartedDrag ||
                out == P4A::AudioMixerGestureMachine::Outcome::UpdatedDrag)
            {
                tileSt->displayVolume = activeTileGesture.CurrentVolume();
                tileSt->isMuted = false;
                updateBarVisual();
                ULONGLONG const now = ::GetTickCount64();
                if (now - lastPreviewTick >= kAudioDragThrottleMs)
                {
                    lastPreviewTick = now;
                    emitVol(tileSt->displayVolume, true);
                }
                args.Handled(true);
            }
        });
        TrackPointerMoved(dynamicTokens, outer, moveTok);

        auto relTok = outer.PointerReleased([this, alive = aliveFlag, weakOuter, targetId, tileSt, emitVol, emitMute](
                                                auto const&, PointerRoutedEventArgs const& args) {
            if (!alive || !*alive) return;
            if (activeTileGesture.TargetId() != targetId) return;
            auto strong = weakOuter.get();
            bool const inside = strong && UIBase::Detail::IsPointerInside(args, strong);
            int const finalVol = activeTileGesture.CurrentVolume();
            auto const out = activeTileGesture.Release(args.Pointer().PointerId());
            if (out == P4A::AudioMixerGestureMachine::Outcome::None) return;
            deferRebuild = false;
            themeRuntime.EndInteraction();
            if (strong)
            {
                strong.ReleasePointerCapture(args.Pointer());
            }
            if (out == P4A::AudioMixerGestureMachine::Outcome::ToggleMute)
            {
                if (inside)
                {
                    emitMute();
                }
            }
            else if (out == P4A::AudioMixerGestureMachine::Outcome::EndedDrag)
            {
                tileSt->displayVolume = finalVol;
                emitVol(finalVol, false);
            }
            args.Handled(true);
            FlushPendingRebuildIfIdle();
        });
        TrackPointerReleased(dynamicTokens, outer, relTok);

        auto cancelHandler = [this, alive = aliveFlag, weakOuter, targetId](auto const&, PointerRoutedEventArgs const& args) {
            if (!alive || !*alive) return;
            if (activeTileGesture.TargetId() != targetId) return;
            // Cancel / CaptureLost MUST NEVER emit ToggleMute!
            (void)activeTileGesture.OnCaptureLost();
            deferRebuild = false;
            themeRuntime.EndInteraction();
            if (auto strong = weakOuter.get())
            {
                strong.ReleasePointerCapture(args.Pointer());
            }
            FlushPendingRebuildIfIdle();
        };
        TrackPointerCanceled(dynamicTokens, outer, outer.PointerCanceled(cancelHandler));
        TrackPointerCaptureLost(dynamicTokens, outer, outer.PointerCaptureLost(cancelHandler));

        return outer;
    }

    // Audio-04: Scene Tape View (A05)
    UIElement BuildTapeView(UITheme::ThemeSnapshot const& snap, P4A::AudioStateView const& view)
    {
        double const scale = EffectiveFontScale(snap);
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        // 1. Host Source Ratio tiles (A08)
        if (!view.hosts.empty())
        {
            TextBlock hCap;
            hCap.Text(winrt::hstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::HostSourceRatio)));
            UIThemeWin::ApplyFontSpec(hCap, snap.tokens.typeCaption, scale);
            hCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            texts.push_back(hCap);
            body.Children().Append(hCap);

            for (auto const& h : view.hosts)
            {
                std::wstring title = !h.shortName.empty() ? h.shortName : h.name;
                if (title.empty()) title = Util::Utf8ToWide(h.hostId);
                std::wstring sub = h.isLocal ? L"\u672C\u673A" : h.osLabel;
                if (!h.online) sub += L" \u00B7 \u79BB\u7EBF";
                body.Children().Append(CreateAudio03MixerTile(
                    snap, P4A::AudioVolumeKind::HostSourceRatio, h.hostId, title, sub,
                    h.volume, h.muted, h.online, L"\uE770"));
            }
        }

        // 2. Cassette visual OR flipped per-output routing editor
        auto const* editingOut = tapeEditingOutputId.empty() ? nullptr : view.FindOutput(tapeEditingOutputId);
        if (editingOut != nullptr)
        {
            StackPanel editPanel;
            editPanel.Orientation(Orientation::Vertical);
            editPanel.Spacing(8.0);

            TextBlock hdr;
            hdr.Text(winrt::hstring(L"\u7F16\u8F91\u8F93\u51FA\u63A5\u5165\uFF1A" + editingOut->displayName));
            UIThemeWin::ApplyFontSpec(hdr, snap.tokens.typeBody, scale);
            hdr.FontWeight(UIThemeWin::ToFontWeight(600));
            hdr.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            texts.push_back(hdr);
            editPanel.Children().Append(hdr);

            std::string const outId = editingOut->globalId;
            for (auto const& h : view.hosts)
            {
                bool const routed = view.IsRouteActive(P4A::AudioRouteIdentity{ h.hostId, outId });
                std::wstring hName = !h.shortName.empty() ? h.shortName : h.name;
                if (hName.empty()) hName = Util::Utf8ToWide(h.hostId);

                UIBase::Base02ButtonOptions routeBtn{};
                routeBtn.label = hName + (routed ? L" \u00B7 \u5DF2\u63A5\u5165" : L" \u00B7 \u672A\u63A5\u5165");
                routeBtn.leadingGlyph = routed ? L"\uE73E" : L"\uE710";
                routeBtn.variant = routed ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                routeBtn.selected = routed;
                routeBtn.minHeight = 32.0;
                routeBtn.accessibleName = hName + L" \u2192 " + editingOut->displayName;
                std::string const hId = h.hostId;
                bool const nextEnabled = !routed;
                routeBtn.onClick = [this, alive = aliveFlag, hId, outId, nextEnabled] {
                    if (!alive || !*alive) return;
                    EmitOptionalAudio(P4A::MakeSetOutputHostRouteCommand(
                        P4A::AudioRouteIdentity{ hId, outId }, nextEnabled));
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(routeBtn)));
                editPanel.Children().Append(buttons.back().Root());
            }

            StackPanel footBtns;
            footBtns.Orientation(Orientation::Horizontal);
            footBtns.Spacing(8.0);

            UIBase::Base02ButtonOptions discBtn{};
            discBtn.label = L"\u65AD\u5F00\u5168\u90E8\u97F3\u6E90";
            discBtn.variant = UIBase::Base02Variant::Destructive;
            discBtn.minHeight = 30.0;
            discBtn.accessibleName = L"\u65AD\u5F00\u8BE5\u8F93\u51FA\u5168\u90E8\u97F3\u6E90";
            discBtn.onClick = [this, alive = aliveFlag, outId] {
                if (!alive || !*alive) return;
                EmitOptionalAudio(P4A::MakeDisconnectAllOutputRoutesCommand(outId));
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(discBtn)));
            footBtns.Children().Append(buttons.back().Root());

            // "完成" ONLY exits local edit state without rewriting any routes!
            UIBase::Base02ButtonOptions doneBtn{};
            doneBtn.label = L"\u5B8C\u6210";
            doneBtn.variant = UIBase::Base02Variant::Standard;
            doneBtn.minHeight = 30.0;
            doneBtn.accessibleName = L"\u5B8C\u6210\u8DEF\u7531\u7F16\u8F91";
            doneBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                tapeEditingOutputId.clear();
                Present(true);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(doneBtn)));
            footBtns.Children().Append(buttons.back().Root());

            editPanel.Children().Append(footBtns);

            Border editCard;
            editCard.CornerRadius(UIThemeWin::ToCornerRadius(12.0));
            editCard.Padding(UIThemeWin::ToThickness(12.0));
            editCard.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.tile")));
            editCard.BorderBrush(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
            editCard.BorderThickness(UIThemeWin::ToThickness(1.0));
            editCard.Child(editPanel);
            body.Children().Append(editCard);
        }
        else
        {
            int activeOutputs = 0;
            for (auto const& o : view.outputs)
            {
                if (o.online && !o.suspendedByDisconnect && !o.muted && !o.routedHostIds.empty())
                {
                    ++activeOutputs;
                }
            }
            auto cassette = AudioRouterThumbnails::BuildCassetteCanvas(activeOutputs, themeRuntime.Palette());
            if (cassette.root)
            {
                cassette.root.MaxHeight(compactMode ? 120.0 : 148.0);
                body.Children().Append(cassette.root);
            }
        }

        // 3. Output Device Volume tiles (A09) + per-output flip button
        if (!view.outputs.empty())
        {
            TextBlock oCap;
            oCap.Text(winrt::hstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::OutputDeviceVolume)));
            UIThemeWin::ApplyFontSpec(oCap, snap.tokens.typeCaption, scale);
            oCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            texts.push_back(oCap);
            body.Children().Append(oCap);

            for (auto const& o : view.outputs)
            {
                Grid outRow;
                AddCol(outRow, GridUnitType::Star, 1.0);
                AddCol(outRow, GridUnitType::Auto, 0.0);
                outRow.ColumnSpacing(8.0);

                std::wstring sub = std::to_wstring(o.routedHostIds.size()) + L" \u8DEF\u97F3\u6E90";
                if (o.suspendedByDisconnect) sub = L"\u8033\u673A\u65AD\u5F00 \u00B7 \u5DF2\u9759\u97F3\u4FDD\u62A4";
                else if (!o.online) sub = L"\u79BB\u7EBF";
                auto tile = CreateAudio03MixerTile(
                    snap, P4A::AudioVolumeKind::OutputDeviceVolume, o.globalId, o.displayName, sub,
                    o.volume, o.muted, o.online && !o.suspendedByDisconnect,
                    GlyphForOutputKind(o.kind), o.effectiveOutputLevelReadOnly);
                Grid::SetColumn(tile, 0);
                outRow.Children().Append(tile);

                bool const isEditingThis = (tapeEditingOutputId == o.globalId);
                UIBase::Base02ButtonOptions flipBtn{};
                flipBtn.label = isEditingThis ? L"\u5B8C\u6210" : L"\u8FDE\u7EBF";
                flipBtn.variant = isEditingThis ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                flipBtn.minHeight = 32.0;
                flipBtn.accessibleName = L"\u7F16\u8F91 " + o.displayName + L" \u63A5\u5165\u97F3\u6E90";
                std::string const outId = o.globalId;
                flipBtn.onClick = [this, alive = aliveFlag, outId, isEditingThis] {
                    if (!alive || !*alive) return;
                    tapeEditingOutputId = isEditingThis ? std::string{} : outId;
                    Present(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(flipBtn)));
                Grid::SetColumn(buttons.back().Root(), 1);
                outRow.Children().Append(buttons.back().Root());

                body.Children().Append(outRow);
            }
        }

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u573A\u666F\u78C1\u5E26\u8DEF\u7531";
        grpOpts.subtitle = L"\u6A2A\u62D6\u8C03\u97F3\uFF08\u22654 DIP\uFF09\u3001\u8F7B\u70B9\u9759\u97F3\uFF0C\u70B9\u51FB\u300C\u8FDE\u7EBF\u300D\u7FFB\u9762\u7F16\u8F91\u8F93\u51FA\u63A5\u5165";
        groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        return groups.back().Root();
    }

    // Audio-05: Contact Matrix View (A06) — strictly keyed by (hostId, outputEndpointId)
    UIElement BuildMatrixView(UITheme::ThemeSnapshot const& snap, P4A::AudioStateView const& view)
    {
        double const scale = EffectiveFontScale(snap);
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(8.0);

        if (view.hosts.empty() || view.outputs.empty())
        {
            UIBase::Base10NoticeOptions emptyOpts{};
            emptyOpts.kind = UIBase::Base10NoticeKind::Empty;
            emptyOpts.title = L"\u6682\u65E0\u53EF\u7528\u97F3\u9891\u77E9\u9635\u8282\u70B9";
            emptyOpts.reason = L"\u8BF7\u786E\u8BA4\u672C\u673A\u6216\u534F\u540C\u4E3B\u673A\u5DF2\u53D1\u73B0\u53EF\u7528\u8F93\u51FA\u8BBE\u5907\u3002";
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(emptyOpts)));
            body.Children().Append(notices.back().Root());
        }
        else
        {
            // Header row: [Output label] | Host 1 | Host 2 | ...
            Grid hdrRow;
            hdrRow.ColumnSpacing(6.0);
            AddCol(hdrRow, GridUnitType::Star, 1.5);
            for (size_t hi = 0; hi < view.hosts.size(); ++hi)
            {
                AddCol(hdrRow, GridUnitType::Star, 1.0);
            }

            TextBlock corner;
            corner.Text(L"\u8F93\u51FA \\ \u4E3B\u673A");
            UIThemeWin::ApplyFontSpec(corner, snap.tokens.typeCaption, scale);
            corner.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            corner.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(corner, 0);
            texts.push_back(corner);
            hdrRow.Children().Append(corner);

            for (size_t hi = 0; hi < view.hosts.size(); ++hi)
            {
                auto const& h = view.hosts[hi];
                std::wstring hName = !h.shortName.empty() ? h.shortName : h.name;
                if (hName.empty()) hName = Util::Utf8ToWide(h.hostId);
                auto hTile = CreateAudio03MixerTile(
                    snap, P4A::AudioVolumeKind::HostSourceRatio, h.hostId, hName, L"",
                    h.volume, h.muted, h.online, L"\uE770");
                Grid::SetColumn(hTile, static_cast<int>(hi + 1));
                hdrRow.Children().Append(hTile);
            }
            body.Children().Append(hdrRow);

            // Output rows × Host columns
            for (auto const& o : view.outputs)
            {
                Grid matRow;
                matRow.ColumnSpacing(6.0);
                AddCol(matRow, GridUnitType::Star, 1.5);
                for (size_t hi = 0; hi < view.hosts.size(); ++hi)
                {
                    AddCol(matRow, GridUnitType::Star, 1.0);
                }

                auto oTile = CreateAudio03MixerTile(
                    snap, P4A::AudioVolumeKind::OutputDeviceVolume, o.globalId, o.displayName,
                    L"", o.volume, o.muted, o.online && !o.suspendedByDisconnect,
                    GlyphForOutputKind(o.kind), o.effectiveOutputLevelReadOnly);
                Grid::SetColumn(oTile, 0);
                matRow.Children().Append(oTile);

                for (size_t hi = 0; hi < view.hosts.size(); ++hi)
                {
                    auto const& h = view.hosts[hi];
                    P4A::AudioRouteIdentity const routeId{ h.hostId, o.globalId };
                    auto const* cellPtr = view.FindMatrixCell(routeId);
                    P4A::MatrixCellState const cellState = cellPtr
                        ? cellPtr->state
                        : P4A::MatrixCellState::Disconnected;
                    std::wstring const a11y = cellPtr
                        ? cellPtr->accessibilityLabel
                        : (o.displayName + L"\uFF1A" + std::wstring(P4A::MatrixCellStateLabel(cellState)));

                    UIBase::Base02ButtonOptions cellBtn{};
                    switch (cellState)
                    {
                    case P4A::MatrixCellState::Connected:
                        cellBtn.label = L"\u5DF2\u63A5\u901A";
                        cellBtn.leadingGlyph = L"\uE73E";
                        cellBtn.variant = UIBase::Base02Variant::Prominent;
                        cellBtn.selected = true;
                        break;
                    case P4A::MatrixCellState::ConnectedMuted:
                        cellBtn.label = L"\u5DF2\u9759\u97F3";
                        cellBtn.leadingGlyph = L"\uE74F";
                        cellBtn.variant = UIBase::Base02Variant::Standard;
                        cellBtn.selected = true;
                        break;
                    case P4A::MatrixCellState::Pending:
                        cellBtn.label = L"\u5F85\u786E\u8BA4";
                        cellBtn.variant = UIBase::Base02Variant::Outlined;
                        cellBtn.busy = true;
                        break;
                    case P4A::MatrixCellState::Disconnected:
                    default:
                        cellBtn.label = L"\u672A\u8FDE\u63A5";
                        cellBtn.variant = UIBase::Base02Variant::Outlined;
                        break;
                    }
                    cellBtn.minHeight = 36.0;
                    cellBtn.accessibleName = a11y;
                    cellBtn.tooltip = a11y;
                    cellBtn.onClick = [this, alive = aliveFlag, routeId] {
                        if (!alive || !*alive) return;
                        // Strictly dispatch by stable (hostId, outputEndpointId)
                        EmitOptionalAudio(P4A::MakeToggleOutputHostRouteCommand(routeId));
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(cellBtn)));
                    Grid::SetColumn(buttons.back().Root(), static_cast<int>(hi + 1));
                    matRow.Children().Append(buttons.back().Root());
                }

                body.Children().Append(matRow);
            }
        }

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u89E6\u70B9\u77E9\u9635\u8DEF\u7531";
        grpOpts.subtitle = L"\u4E25\u683C\u6309\uFF08\u4E3B\u673A ID\uFF0C\u8F93\u51FA\u8BBE\u5907 ID\uFF09\u5B9A\u5411\u5207\u6362\uFF0C\u533A\u5206\u672A\u8FDE\u63A5 / \u5DF2\u63A5\u901A / \u5DF2\u9759\u97F3 / \u5F85\u786E\u8BA4\u56DB\u6001";
        groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        return groups.back().Root();
    }

    // Audio-06: Monitor Dial View (A07 / G10)
    UIElement BuildDialView(UITheme::ThemeSnapshot const& snap, P4A::AudioStateView const& view)
    {
        double const scale = EffectiveFontScale(snap);
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        auto const* focused = view.focusedOutputId.empty() ? nullptr : view.FindOutput(view.focusedOutputId);
        if (!focused && !view.outputs.empty()) focused = &view.outputs.front();

        if (!focused)
        {
            UIBase::Base10NoticeOptions emptyOpts{};
            emptyOpts.kind = UIBase::Base10NoticeKind::Empty;
            emptyOpts.title = L"\u6682\u65E0\u53EF\u76D1\u542C\u7684\u8F93\u51FA\u8BBE\u5907";
            emptyOpts.reason = L"\u8FDE\u63A5\u97F3\u9891\u8F93\u51FA\u8BBE\u5907\u540E\u5373\u53EF\u4F7F\u7528\u76D1\u542C\u8F6C\u76D8\u5FAE\u8C03\u3002";
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(emptyOpts)));
            body.Children().Append(notices.back().Root());
        }
        else
        {
            // 1. Scrollable focus output selector
            ScrollViewer dockScroll;
            dockScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
            dockScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
            StackPanel dockRow;
            dockRow.Orientation(Orientation::Horizontal);
            dockRow.Spacing(6.0);
            for (auto const& o : view.outputs)
            {
                bool const isSel = (o.globalId == focused->globalId);
                UIBase::Base02ButtonOptions pill{};
                pill.label = o.displayName;
                pill.leadingGlyph = GlyphForOutputKind(o.kind);
                pill.variant = isSel ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                pill.selected = isSel;
                pill.minHeight = 28.0;
                pill.accessibleName = L"\u805A\u7126\u8F93\u51FA\u8BBE\u5907 " + o.displayName;
                std::string const outId = o.globalId;
                pill.onClick = [this, alive = aliveFlag, outId] {
                    if (!alive || !*alive) return;
                    EmitOptionalAudio(P4A::MakeSelectFocusedOutputCommand(outId));
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(pill)));
                dockRow.Children().Append(buttons.back().Root());
            }
            dockScroll.Content(dockRow);
            body.Children().Append(dockScroll);

            // 2. Dial control keyed by DialInstanceKey(windowId, outputEndpointId, "knob")
            P4A::DialInstanceKey const dialId{ windowId, focused->globalId, "knob" };
            std::string const canonKey = dialId.CanonicalKey();
            int const displayVol = (dialDragging && activeDialKey == canonKey)
                ? dialCurrentVolume
                : focused->volume;

            Grid dialRow;
            AddCol(dialRow, GridUnitType::Star, 1.0);
            AddCol(dialRow, GridUnitType::Auto, 0.0);
            AddCol(dialRow, GridUnitType::Star, 1.0);
            dialRow.ColumnSpacing(10.0);

            // -1% fine step button
            std::string const outId = focused->globalId;
            int const currentVolForStep = focused->volume;
            bool const outOnline = focused->online && !focused->suspendedByDisconnect;
            UIBase::Base02ButtonOptions decBtn{};
            decBtn.label = L"-1%";
            decBtn.variant = UIBase::Base02Variant::Outlined;
            decBtn.enabled = outOnline;
            decBtn.minHeight = 32.0;
            decBtn.accessibleName = focused->displayName + L" \u97F3\u91CF\u51CF\u5C11 1%";
            decBtn.onClick = [this, alive = aliveFlag, outId, currentVolForStep] {
                if (!alive || !*alive) return;
                EmitOptionalAudio(P4A::MakeSetOutputVolumeCommand(
                    outId, P4A::StepDialVolume(currentVolForStep, -1), false));
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(decBtn)));
            buttons.back().Root().HorizontalAlignment(HorizontalAlignment::Right);
            buttons.back().Root().VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(buttons.back().Root(), 0);
            dialRow.Children().Append(buttons.back().Root());

            // Center circular knob + 71-tick ring
            Grid dialStage;
            dialStage.Width(168.0);
            dialStage.Height(168.0);
            dialStage.HorizontalAlignment(HorizontalAlignment::Center);
            dialStage.VerticalAlignment(VerticalAlignment::Center);
            dialStage.Children().Append(AudioRouterThumbnails::BuildDialTicksCanvas(
                displayVol, focused->muted, themeRuntime.Palette()));

            Border knob;
            knob.Width(104.0);
            knob.Height(104.0);
            knob.CornerRadius(UIThemeWin::ToCornerRadius(52.0));
            knob.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.surface")));
            knob.BorderBrush(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
            knob.BorderThickness(UIThemeWin::ToThickness(1.5));
            knob.HorizontalAlignment(HorizontalAlignment::Center);
            knob.VerticalAlignment(VerticalAlignment::Center);
            Automation::AutomationProperties::SetName(
                knob,
                winrt::hstring(focused->displayName + L" \u76D1\u542C\u8F6C\u76D8\uFF0C\u5F53\u524D "
                    + (focused->muted ? L"\u5DF2\u9759\u97F3" : (std::to_wstring(displayVol) + L"%"))));

            StackPanel knobInner;
            knobInner.Orientation(Orientation::Vertical);
            knobInner.Spacing(2.0);
            knobInner.HorizontalAlignment(HorizontalAlignment::Center);
            knobInner.VerticalAlignment(VerticalAlignment::Center);
            knobInner.IsHitTestVisible(false);

            TextBlock dialValTb;
            dialValTb.Text(winrt::hstring(focused->muted ? L"\u9759\u97F3" : (std::to_wstring(displayVol) + L"%")));
            dialValTb.HorizontalAlignment(HorizontalAlignment::Center);
            UIThemeWin::ApplyFontSpec(dialValTb, snap.tokens.typeSection, scale);
            LiquidGlass::SetTabularDigits(dialValTb);
            dialValTb.Foreground(UIThemeWin::ToBrush(
                focused->muted ? snap.tokens.Color("color.secondary") : snap.tokens.Color("color.ink")));
            knobInner.Children().Append(dialValTb);

            TextBlock dialHintTb;
            dialHintTb.Text(L"\u65CB\u8F6C\u8C03\u97F3 / \u8F7B\u70B9\u9759\u97F3");
            dialHintTb.HorizontalAlignment(HorizontalAlignment::Center);
            UIThemeWin::ApplyFontSpec(dialHintTb, snap.tokens.typeCaption, scale);
            dialHintTb.FontSize((std::max)(10.0, 10.5 * scale));
            dialHintTb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            knobInner.Children().Append(dialHintTb);
            knob.Child(knobInner);

            // Pointer polar rotation drag (scroll wheel strictly disabled; rotation never triggers mute!)
            auto weakKnob = winrt::make_weak(knob);
            auto weakDialVal = winrt::make_weak(dialValTb);

            if (outOnline)
            {
                auto pTok = knob.PointerPressed([this, alive = aliveFlag, weakKnob, canonKey, displayVol](
                                                    auto const&, PointerRoutedEventArgs const& args) {
                    if (!alive || !*alive) return;
                    auto strong = weakKnob.get();
                    if (!strong) return;
                    auto pt = args.GetCurrentPoint(strong);
                    auto props = pt.Properties();
                    if (props.IsRightButtonPressed() || props.IsMiddleButtonPressed()) return;

                    dialDragging = true;
                    dialCrossedThreshold = false;
                    activeDialKey = canonKey;
                    dialPointerId = args.Pointer().PointerId();
                    dialPressX = static_cast<double>(pt.Position().X);
                    dialPressY = static_cast<double>(pt.Position().Y);
                    double const dx = dialPressX - 52.0;
                    double const dy = dialPressY - 52.0;
                    dialLastAngleDeg = std::atan2(dy, dx) * (180.0 / kPi);
                    dialAccumDeg = 0.0;
                    dialStartVolume = displayVol;
                    dialCurrentVolume = displayVol;
                    deferRebuild = true;
                    themeRuntime.BeginInteraction();
                    strong.CapturePointer(args.Pointer());
                    args.Handled(true);
                });
                TrackPointerPressed(dynamicTokens, knob, pTok);

                auto mTok = knob.PointerMoved([this, alive = aliveFlag, weakKnob, weakDialVal, canonKey, outId](
                                                  auto const&, PointerRoutedEventArgs const& args) {
                    if (!alive || !*alive) return;
                    if (!dialDragging || activeDialKey != canonKey || args.Pointer().PointerId() != dialPointerId) return;
                    auto strong = weakKnob.get();
                    if (!strong) return;
                    auto pt = args.GetCurrentPoint(strong);
                    double const x = static_cast<double>(pt.Position().X);
                    double const y = static_cast<double>(pt.Position().Y);
                    double const angleDeg = std::atan2(y - 52.0, x - 52.0) * (180.0 / kPi);
                    double stepDeg = angleDeg - dialLastAngleDeg;
                    while (stepDeg > 180.0) stepDeg -= 360.0;
                    while (stepDeg < -180.0) stepDeg += 360.0;
                    dialLastAngleDeg = angleDeg;
                    double const dist = std::hypot(x - dialPressX, y - dialPressY);
                    if (!dialCrossedThreshold && dist < P4A::kHorizontalDragThresholdDip)
                    {
                        return;
                    }
                    dialCrossedThreshold = true;
                    dialAccumDeg += stepDeg;
                    int const deltaVol = static_cast<int>(std::lround(dialAccumDeg / 2.8));
                    int const nextVol = P4A::StepDialVolume(dialStartVolume, deltaVol);
                    dialCurrentVolume = nextVol;
                    dialDraftVolumeByKey[canonKey] = nextVol;
                    if (auto v = weakDialVal.get())
                    {
                        v.Text(winrt::hstring(std::to_wstring(nextVol) + L"%"));
                    }
                    ULONGLONG const now = ::GetTickCount64();
                    if (now - lastPreviewTick >= kAudioDragThrottleMs)
                    {
                        lastPreviewTick = now;
                        EmitOptionalAudio(P4A::MakeSetOutputVolumeCommand(outId, nextVol, true));
                    }
                    args.Handled(true);
                });
                TrackPointerMoved(dynamicTokens, knob, mTok);

                auto rTok = knob.PointerReleased([this, alive = aliveFlag, weakKnob, canonKey, outId](
                                                     auto const&, PointerRoutedEventArgs const& args) {
                    if (!alive || !*alive) return;
                    if (!dialDragging || activeDialKey != canonKey || args.Pointer().PointerId() != dialPointerId) return;
                    auto strong = weakKnob.get();
                    bool const inside = strong && UIBase::Detail::IsPointerInside(args, strong);
                    bool const rotated = dialCrossedThreshold;
                    int const finalVol = dialCurrentVolume;
                    dialDragging = false;
                    dialCrossedThreshold = false;
                    dialAccumDeg = 0.0;
                    dialPointerId = 0;
                    activeDialKey.clear();
                    deferRebuild = false;
                    themeRuntime.EndInteraction();
                    if (strong)
                    {
                        strong.ReleasePointerCapture(args.Pointer());
                    }
                    if (rotated)
                    {
                        // Rotation release NEVER triggers mute!
                        EmitOptionalAudio(P4A::MakeSetOutputVolumeCommand(outId, finalVol, false));
                    }
                    else if (inside)
                    {
                        EmitOptionalAudio(P4A::MakeToggleOutputMuteCommand(outId));
                    }
                    args.Handled(true);
                    FlushPendingRebuildIfIdle();
                });
                TrackPointerReleased(dynamicTokens, knob, rTok);

                auto cHandler = [this, alive = aliveFlag, weakKnob, canonKey](auto const&, PointerRoutedEventArgs const& args) {
                    if (!alive || !*alive) return;
                    if (!dialDragging || activeDialKey != canonKey) return;
                    dialDragging = false;
                    dialCrossedThreshold = false;
                    dialAccumDeg = 0.0;
                    dialPointerId = 0;
                    activeDialKey.clear();
                    deferRebuild = false;
                    themeRuntime.EndInteraction();
                    if (auto strong = weakKnob.get())
                    {
                        strong.ReleasePointerCapture(args.Pointer());
                    }
                    FlushPendingRebuildIfIdle();
                };
                TrackPointerCanceled(dynamicTokens, knob, knob.PointerCanceled(cHandler));
                TrackPointerCaptureLost(dynamicTokens, knob, knob.PointerCaptureLost(cHandler));
            }

            dialStage.Children().Append(knob);
            Grid::SetColumn(dialStage, 1);
            dialRow.Children().Append(dialStage);

            // +1% fine step button
            UIBase::Base02ButtonOptions incBtn{};
            incBtn.label = L"+1%";
            incBtn.variant = UIBase::Base02Variant::Outlined;
            incBtn.enabled = outOnline;
            incBtn.minHeight = 32.0;
            incBtn.accessibleName = focused->displayName + L" \u97F3\u91CF\u589E\u52A0 1%";
            incBtn.onClick = [this, alive = aliveFlag, outId, currentVolForStep] {
                if (!alive || !*alive) return;
                EmitOptionalAudio(P4A::MakeSetOutputVolumeCommand(
                    outId, P4A::StepDialVolume(currentVolForStep, +1), false));
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(incBtn)));
            buttons.back().Root().HorizontalAlignment(HorizontalAlignment::Left);
            buttons.back().Root().VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(buttons.back().Root(), 2);
            dialRow.Children().Append(buttons.back().Root());

            body.Children().Append(dialRow);

            // Read-only effective output level
            UIBase::Base09ReadoutOptions effOpts{};
            effOpts.label = std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::EffectiveOutputLevelReadOnly));
            effOpts.value = std::to_wstring(focused->effectiveOutputLevelReadOnly);
            effOpts.unit = L"%";
            effOpts.tone = focused->effectiveOutputLevelReadOnly > 0
                ? UITheme::SemanticTone::Positive
                : UITheme::SemanticTone::Neutral;
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(effOpts)));
            body.Children().Append(readouts.back().Root());

            // Quick host route toggles for the focused output
            if (!view.hosts.empty())
            {
                StackPanel routeRow;
                routeRow.Orientation(Orientation::Horizontal);
                routeRow.Spacing(6.0);
                for (auto const& h : view.hosts)
                {
                    P4A::AudioRouteIdentity const rid{ h.hostId, focused->globalId };
                    bool const routed = view.IsRouteActive(rid);
                    std::wstring hName = !h.shortName.empty() ? h.shortName : h.name;
                    if (hName.empty()) hName = Util::Utf8ToWide(h.hostId);

                    UIBase::Base02ButtonOptions rBtn{};
                    rBtn.label = hName;
                    rBtn.leadingGlyph = routed ? L"\uE73E" : L"\uE710";
                    rBtn.variant = routed ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                    rBtn.selected = routed;
                    rBtn.minHeight = 30.0;
                    rBtn.accessibleName = hName + L" \u63A5\u5165 " + focused->displayName;
                    rBtn.onClick = [this, alive = aliveFlag, rid] {
                        if (!alive || !*alive) return;
                        EmitOptionalAudio(P4A::MakeToggleOutputHostRouteCommand(rid));
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(rBtn)));
                    routeRow.Children().Append(buttons.back().Root());
                }
                body.Children().Append(routeRow);
            }
        }

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u76D1\u542C\u8F6C\u76D8\uFF08\u72EC\u7ACB\u5B9E\u4F8B\uFF09";
        grpOpts.subtitle = L"\u5706\u5468\u65CB\u8F6C\u8C03\u97F3\u4E0D\u8BEF\u89E6\u9759\u97F3\u3001\u7981\u7528\u6EDA\u8F6E\u3001\u652F\u6301 \u00B11% \u6B65\u8FDB\u5FAE\u8C03";
        groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        return groups.back().Root();
    }

    // D14 forward-looking slot: hidden when all optional fields are std::nullopt!
    void RebuildD14Slot(UITheme::ThemeSnapshot const& snap, P4A::AudioD14SyncSlot const& slot)
    {
        d14Host.Child(nullptr);
        if (!slot.HasVisibleMetadata())
        {
            d14Host.Visibility(Visibility::Collapsed);
            return;
        }
        StackPanel body;
        body.Orientation(Orientation::Horizontal);
        body.Spacing(12.0);

        if (slot.latencyOffsetMs.has_value())
        {
            UIBase::Base09ReadoutOptions ro{};
            ro.label = L"\u5EF6\u8FDF\u5FAE\u8C03";
            ro.value = std::to_wstring(*slot.latencyOffsetMs);
            ro.unit = L"ms";
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            body.Children().Append(readouts.back().Root());
        }
        if (slot.btCalibration.has_value())
        {
            UIBase::Base09ReadoutOptions ro{};
            ro.label = L"\u84DD\u7259\u6821\u51C6";
            ro.value = BluetoothCalibrationLabel(*slot.btCalibration);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            body.Children().Append(readouts.back().Root());
        }
        if (slot.syncMode.has_value())
        {
            UIBase::Base09ReadoutOptions ro{};
            ro.label = L"\u540C\u6B65\u6A21\u5F0F";
            ro.value = SoloSyncModeLabel(*slot.syncMode);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            body.Children().Append(readouts.back().Root());
        }
        UIBase::Base01GroupOptions grp{};
        grp.title = L"\u5EF6\u8FDF\u4E0E\u540C\u6B65\uFF08D14\uFF09";
        groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grp)));
        d14Host.Child(groups.back().Root());
        d14Host.Visibility(Visibility::Visible);
    }

    void SyncCompactProtectionBanner(
        UITheme::ThemeSnapshot const& snap,
        P4A::AudioStateView const& view,
        bool force)
    {
        if (!compactMode || !protectionHost) return;
        auto const suspended = CollectSuspendedOutputs(view);
        if (!suspended.key.empty() && suspended.key != lastSuspendedDevicesKey)
        {
            lastSuspendedDevicesKey = suspended.key;
            protectionGuard.Activate(suspended.reason);
        }
        else if (suspended.key.empty())
        {
            lastSuspendedDevicesKey.clear();
        }
        protectionGuard.OnRedraw();

        std::wstring const sig = (protectionGuard.IsActive() ? L"1|" : L"0|")
            + protectionGuard.Reason() + L"|" + std::to_wstring(snap.sequence);
        if (!force && sig == lastProtectionSig) return;
        lastProtectionSig = sig;

        protectionHost.Child(nullptr);
        protectionNotice.reset();
        if (!protectionGuard.IsActive())
        {
            protectionHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions pOpts{};
        pOpts.kind = UIBase::Base10NoticeKind::Restricted;
        pOpts.title = L"\u8033\u673A\u65AD\u5F00\u9632\u5916\u653E\u4FDD\u62A4\u5DF2\u89E6\u53D1";
        pOpts.reason = protectionGuard.Reason();
        pOpts.actionLabel = L"\u6211\u5DF2\u786E\u8BA4";
        pOpts.onAction = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            protectionGuard.DismissAfterUserConfirm();
            lastProtectionSig.clear();
            Present(true);
            if (callbacks.onLayoutChanged) callbacks.onLayoutChanged();
        };
        protectionNotice = UIBase::CreateBase10InlineNotice(snap, std::move(pOpts));
        protectionHost.Child(protectionNotice->Root());
        protectionHost.Visibility(Visibility::Visible);
    }

    void SyncCompactMicSection(
        UITheme::ThemeSnapshot const& snap,
        P4A::AudioStateView const& view,
        bool showSection,
        bool force)
    {
        if (!compactMode || !compactMicHost) return;
        compactMicHost.Visibility(showSection ? Visibility::Visible : Visibility::Collapsed);
        if (!showSection) return;

        if (lastSnapCompactMicExpanded != view.audioMicExpanded)
        {
            lastSnapCompactMicExpanded = view.audioMicExpanded;
            hasLocalCompactMicExpanded = false;
        }
        if (compactMicGroup && !hasLocalCompactMicExpanded)
        {
            compactMicGroup->SetExpanded(view.audioMicExpanded);
        }

        // Sync hostId-bound receiver authorization policy (G03: offline hosts stop sending, never auto-reassign)
        for (auto const& h : view.hosts)
        {
            compactMicPolicy.SetReceiverAuthorized(h.hostId, h.receivesActiveMic);
        }
        compactMicPolicy.ReconcileFromSnapshot(state, /*requireVirtualMicSink=*/false);

        auto const* activeMic = view.FindMic(view.activeMicId);
        compactActiveMicId = activeMic ? activeMic->globalId : std::string{};

        if (compactMicMuteBtn)
        {
            compactMicMuteBtn->SetEnabled(activeMic != nullptr && activeMic->online);
            compactMicMuteBtn->SetSelected(activeMic != nullptr && activeMic->muted);
            compactMicMuteBtn->SetLabel(
                (activeMic && activeMic->muted) ? L"\u53D6\u6D88\u9759\u97F3" : L"\u9759\u97F3");
        }
        if (!compactMicGainDragging)
        {
            if (activeMic && activeMic->online)
            {
                compactMicGainSlider.SyncValue(static_cast<double>(activeMic->volume), true, false, false);
            }
            else
            {
                compactMicGainSlider.SyncUnknown(false);
            }
        }

        std::wstring mSig = std::to_wstring(snap.sequence) + L"|" + Util::Utf8ToWide(view.activeMicId)
            + L"|" + Util::Utf8ToWide(view.capturingMicId);
        for (auto const& m : view.mics)
        {
            mSig += L"|M:" + Util::Utf8ToWide(m.globalId) + L":" + m.displayName
                + (m.isSelected ? L"s" : L"-") + (m.isActivelyCapturing ? L"c" : L"-")
                + (m.muted ? L"m" : L"u") + (m.online ? L"1" : L"0");
        }
        for (auto const& h : view.hosts)
        {
            mSig += L"|H:" + Util::Utf8ToWide(h.hostId) + L":" + h.shortName
                + (h.receivesActiveMic ? L"r" : L"-") + (h.online ? L"1" : L"0");
        }
        if (!force && mSig == lastCompactMicSig) return;
        lastCompactMicSig = mSig;

        compactMicDynamicHost.Child(nullptr);
        compactMicButtons.clear();
        compactMicNotices.clear();
        compactMicTexts.clear();

        double const scale = EffectiveFontScale(snap);
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(8.0);

        TextBlock micCap;
        micCap.Text(L"\u8F93\u5165\u9EA6\u514B\u98CE\uFF08\u5355\u9009\uFF09");
        UIThemeWin::ApplyFontSpec(micCap, snap.tokens.typeCaption, scale);
        micCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        compactMicTexts.push_back(micCap);
        body.Children().Append(micCap);

        if (view.mics.empty())
        {
            UIBase::Base10NoticeOptions noMic{};
            noMic.kind = UIBase::Base10NoticeKind::Empty;
            noMic.title = L"\u672A\u68C0\u6D4B\u5230\u53EF\u7528\u9EA6\u514B\u98CE";
            noMic.reason = L"\u63A5\u5165\u9EA6\u514B\u98CE\u540E\u5C06\u81EA\u52A8\u51FA\u73B0\u5728\u6B64\u5217\u8868\u4E2D\u3002";
            compactMicNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(noMic)));
            body.Children().Append(compactMicNotices.back().Root());
        }
        else
        {
            for (auto const& m : view.mics)
            {
                std::wstring badge = L"\u672A\u9009\u4E2D";
                if (m.isActivelyCapturing) badge = L"\u5B9E\u9645\u91C7\u96C6\u4E2D";
                else if (m.isSelected && m.muted) badge = L"\u5DF2\u9009\u4E2D\uFF08\u5DF2\u9759\u97F3\uFF09";
                else if (m.isSelected && !m.online) badge = L"\u5DF2\u9009\u4E2D\uFF08\u79BB\u7EBF\uFF09";
                else if (m.isSelected) badge = L"\u5DF2\u9009\u4E2D";

                UIBase::Base02ButtonOptions mBtn{};
                mBtn.label = m.displayName + L" \u00B7 " + badge;
                mBtn.leadingGlyph = m.muted ? L"\uF781" : L"\uE720";
                mBtn.variant = m.isSelected ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                mBtn.selected = m.isSelected;
                mBtn.enabled = m.online;
                mBtn.minHeight = 30.0;
                mBtn.accessibleName = m.displayName + L"\uFF0C" + badge;
                std::string const micId = m.globalId;
                mBtn.onClick = [this, alive = aliveFlag, micId] {
                    if (!alive || !*alive) return;
                    EmitOptionalAudio(P4A::MakeSelectActiveMicCommand(micId));
                };
                compactMicButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(mBtn)));
                body.Children().Append(compactMicButtons.back().Root());
            }
        }

        if (!view.hosts.empty())
        {
            TextBlock recCap;
            recCap.Text(L"\u63A5\u6536\u4E3B\u673A\uFF08\u6309\u7A33\u5B9A hostId \u591A\u9009\uFF0C\u6389\u7EBF\u4E0D\u81EA\u52A8\u6539\u6D3E\uFF09");
            UIThemeWin::ApplyFontSpec(recCap, snap.tokens.typeCaption, scale);
            recCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            compactMicTexts.push_back(recCap);
            body.Children().Append(recCap);

            for (auto const& h : view.hosts)
            {
                std::wstring hName = !h.shortName.empty() ? h.shortName : h.name;
                if (hName.empty()) hName = Util::Utf8ToWide(h.hostId);
                bool const authorized = h.receivesActiveMic;
                bool const sendingNow = compactMicPolicy.CanSendToHost(h.hostId);
                std::wstring status;
                if (sendingNow) status = L"\u6B63\u5728\u53D1\u9001";
                else if (authorized && !h.online) status = L"\u79BB\u7EBF\uFF08\u5DF2\u505C\u6B62\u53D1\u9001\uFF09";
                else if (authorized) status = L"\u5DF2\u6388\u6743\uFF08\u5F85\u91C7\u96C6\uFF09";
                else status = L"\u672A\u63A5\u6536";

                UIBase::Base02ButtonOptions hBtn{};
                hBtn.label = hName + L" \u00B7 " + status;
                hBtn.leadingGlyph = authorized ? L"\uE73E" : L"\uE710";
                hBtn.variant = authorized ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                hBtn.selected = authorized;
                hBtn.minHeight = 30.0;
                hBtn.accessibleName = hName + L"\uFF0C" + status;
                std::string const hId = h.hostId;
                hBtn.onClick = [this, alive = aliveFlag, hId] {
                    if (!alive || !*alive) return;
                    EmitOptionalAudio(P4A::MakeToggleMicReceiverCommand(hId));
                };
                compactMicButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(hBtn)));
                body.Children().Append(compactMicButtons.back().Root());
            }
        }

        compactMicDynamicHost.Child(body);
    }

    void Present(bool force)
    {
        if (IsInteracting())
        {
            pendingRebuild = true;
            return;
        }

        auto const& snap = themeRuntime.Snapshot();
        auto const view = P4A::ProjectAudioSnapshot(state);

        if (lastSnapExpanded != view.audioRouterExpanded)
        {
            lastSnapExpanded = view.audioRouterExpanded;
            hasLocalExpanded = false;
        }
        if (hasLocalViewMode && localViewMode == view.viewMode)
        {
            hasLocalViewMode = false;
        }

        auto const tabState = P4A::AudioDeckVisibilityPolicy::ResolveQuickAudioTabState(state);
        bool const hiddenInQuick = compactMode && (tabState == P4A::QuickAudioTabState::HiddenCardRecovery);

        SyncCompactProtectionBanner(snap, view, force);

        if (summaryHost) summaryHost.Visibility(hiddenInQuick ? Visibility::Collapsed : Visibility::Visible);

        bool const expanded = EffectiveExpanded(view);
        if (modeSelectorHost)
        {
            modeSelectorHost.Visibility((!hiddenInQuick && expanded) ? Visibility::Visible : Visibility::Collapsed);
        }
        if (routerBodyHost)
        {
            routerBodyHost.Visibility((!hiddenInQuick && expanded) ? Visibility::Visible : Visibility::Collapsed);
        }
        SyncCompactMicSection(snap, view, !hiddenInQuick && expanded, force);

        // Sync persistent Audio-01 controls
        if (!hiddenInQuick)
        {
            if (masterReadout)
            {
                std::wstring reason = view.hasOnlineOutput
                    ? (view.masterMuted ? L"\u5DF2\u9759\u97F3" : L"\u5728\u7EBF")
                    : L"\u65E0\u5728\u7EBF\u8F93\u51FA";
                masterReadout->Update(
                    view.hasOnlineOutput ? std::to_wstring(view.masterVolume) : L"\u2014",
                    view.hasOnlineOutput ? L"%" : L"",
                    view.hasOnlineOutput ? UIBase::Base09Credibility::Normal : UIBase::Base09Credibility::Unknown,
                    reason,
                    (view.hasOnlineOutput && !view.masterMuted)
                        ? UITheme::SemanticTone::Positive
                        : UITheme::SemanticTone::Neutral);
            }
            if (primaryIoReadout)
            {
                auto const* focOut = view.FindOutput(view.focusedOutputId);
                auto const* actMic = view.FindMic(view.activeMicId);
                std::wstring outName = focOut ? focOut->displayName : UITransition::Text(state.audioOutputName);
                if (outName.empty()) outName = L"\u7CFB\u7EDF\u9ED8\u8BA4\u8F93\u51FA";
                std::wstring micNote = actMic
                    ? (L"\u9EA6\u514B\u98CE\uFF1A" + actMic->displayName)
                    : L"\u672A\u9009\u62E9\u9EA6\u514B\u98CE";
                primaryIoReadout->Update(
                    outName, L"", UIBase::Base09Credibility::Normal, micNote,
                    view.hasOnlineOutput ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral);
            }
            if (masterMuteBtn)
            {
                masterMuteBtn->SetLabel(view.masterMuted ? L"\u53D6\u6D88\u9759\u97F3" : L"\u9759\u97F3");
                masterMuteBtn->SetSelected(view.masterMuted);
                masterMuteBtn->SetEnabled(view.hasOnlineOutput);
            }
            if (!masterDragging)
            {
                if (view.hasOnlineOutput)
                {
                    masterSlider.SyncValue(static_cast<double>(view.masterVolume), true, false, false);
                }
                else
                {
                    masterSlider.SyncUnknown(false);
                }
            }
            if (expandToggleBtn)
            {
                expandToggleBtn->SetLabel(expanded ? L"\u6298\u53E0\u8DEF\u7531\u5DE5\u4F5C\u53F0" : L"\u5C55\u5F00\u8DEF\u7531\u5DE5\u4F5C\u53F0");
            }
            if (showInPanelToggle)
            {
                showInPanelToggle->SetConfirmedValue(view.showAudioMixerInPanel, true);
            }
            if (viewModeSelector)
            {
                viewModeSelector->SetSelectedIds({ ViewModeToId(EffectiveViewMode(view)) });
            }

            // Rebuild quick output strip ONLY when output list/focus/theme changes
            std::wstring qSig = std::to_wstring(snap.sequence) + L"|" + Util::Utf8ToWide(view.focusedOutputId);
            for (auto const& o : view.outputs)
            {
                qSig += L"#" + Util::Utf8ToWide(o.globalId) + L":" + o.displayName + L":" + (o.online ? L"1" : L"0");
            }
            if (force || qSig != lastQuickStripSig)
            {
                lastQuickStripSig = qSig;
                UIBase::Base05OptionGroupOptions qOpts{};
                qOpts.selectionMode = UIBase::Base05SelectionMode::Single;
                qOpts.accessibleName = L"\u5728\u7EBF\u8F93\u51FA\u8BBE\u5907\u5FEB\u6377\u5217\u8868";
                for (auto const& o : view.outputs)
                {
                    if (!o.online || o.suspendedByDisconnect) continue;
                    qOpts.items.push_back({ o.globalId, o.displayName, true, o.displayName });
                }
                if (!view.focusedOutputId.empty())
                {
                    qOpts.selectedIds = { view.focusedOutputId };
                }
                qOpts.onSelectionRequested = [this, alive = aliveFlag](std::string const& outId, bool desired) {
                    if (!alive || !*alive || !desired) return;
                    EmitOptionalAudio(P4A::MakeSelectFocusedOutputCommand(outId));
                };
                if (qOpts.items.empty())
                {
                    quickOutputStrip.reset();
                    TextBlock emptyTxt;
                    emptyTxt.Text(L"\u6682\u65E0\u5728\u7EBF\u8F93\u51FA\u8BBE\u5907");
                    UIThemeWin::ApplyFontSpec(emptyTxt, snap.tokens.typeCaption, EffectiveFontScale(snap));
                    emptyTxt.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                    quickOutputStripHost.Child(emptyTxt);
                }
                else
                {
                    quickOutputStrip = std::make_unique<UIBase::Base05OptionGroup>(
                        UIBase::CreateBase05OptionGroup(snap, std::move(qOpts)));
                    quickOutputStripHost.Child(quickOutputStrip->Root());
                }
            }
        }

        // Dynamic section signature
        auto const mode = EffectiveViewMode(view);
        std::wstring dSig = std::to_wstring(snap.sequence)
            + L"|" + (hiddenInQuick ? L"H" : L"V")
            + L"|" + (expanded ? L"E" : L"C")
            + L"|" + std::to_wstring(static_cast<int>(mode))
            + L"|" + Util::Utf8ToWide(tapeEditingOutputId)
            + L"|" + Util::Utf8ToWide(view.focusedOutputId);
        for (auto const& h : view.hosts)
        {
            dSig += L"|H:" + Util::Utf8ToWide(h.hostId) + L":" + std::to_wstring(h.volume)
                + (h.muted ? L"m" : L"u") + (h.online ? L"1" : L"0");
        }
        for (auto const& o : view.outputs)
        {
            dSig += L"|O:" + Util::Utf8ToWide(o.globalId) + L":" + o.displayName
                + L":" + std::to_wstring(o.volume) + (o.muted ? L"m" : L"u")
                + (o.online ? L"1" : L"0") + (o.suspendedByDisconnect ? L"S" : L"-")
                + L":" + std::to_wstring(o.routedHostIds.size());
            for (auto const& rh : o.routedHostIds) dSig += L"," + Util::Utf8ToWide(rh);
        }

        if (!force && dSig == lastDynamicSig) return;
        lastDynamicSig = dSig;

        // Revoke all dynamic pointer/size tokens before clearing children
        dynamicTokens.RevokeAll();
        recoveryHost.Child(nullptr);
        routerBodyHost.Child(nullptr);
        d14Host.Child(nullptr);
        groups.clear();
        buttons.clear();
        rows.clear();
        optionGroups.clear();
        readouts.clear();
        notices.clear();
        texts.clear();

        if (hiddenInQuick)
        {
            StackPanel recBody;
            recBody.Orientation(Orientation::Vertical);
            recBody.Spacing(10.0);

            UIBase::Base10NoticeOptions note{};
            note.kind = UIBase::Base10NoticeKind::Empty;
            note.title = L"\u97F3\u9891\u6DF7\u97F3\u5361\u5DF2\u5728\u6258\u76D8\u9690\u85CF";
            note.reason = L"\u9690\u85CF\u4E0D\u4F1A\u505C\u6B62\u97F3\u9891\u8DEF\u7531\uFF0C\u5E76\u5DF2\u5728\u300C\u5C4F\u5E55\u300D\u9875\u6062\u590D\u663E\u793A\u5668\u786C\u4EF6\u97F3\u91CF\u6ED1\u6746 (D05)\u3002";
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(note)));
            recBody.Children().Append(notices.back().Root());

            StackPanel btnRow;
            btnRow.Orientation(Orientation::Horizontal);
            btnRow.Spacing(8.0);

            UIBase::Base02ButtonOptions restoreBtn{};
            restoreBtn.label = L"\u91CD\u65B0\u663E\u793A\u97F3\u9891\u5361\u7247";
            restoreBtn.variant = UIBase::Base02Variant::Prominent;
            restoreBtn.minHeight = 32.0;
            restoreBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                Config::SetShowAudioMixerInPanel(true);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetShowAudioMixer, 1);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(restoreBtn)));
            btnRow.Children().Append(buttons.back().Root());

            UIBase::Base02ButtonOptions openCcBtn{};
            openCcBtn.label = L"\u6253\u5F00\u97F3\u9891\u8BBE\u7F6E";
            openCcBtn.variant = UIBase::Base02Variant::Outlined;
            openCcBtn.minHeight = 32.0;
            openCcBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Audio);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(openCcBtn)));
            btnRow.Children().Append(buttons.back().Root());
            recBody.Children().Append(btnRow);

            UIBase::Base01GroupOptions recGrp{};
            recGrp.title = L"\u97F3\u9891\u6DF7\u97F3\u5361";
            groups.push_back(UIBase::CreateBase01Group(snap, recBody, std::move(recGrp)));
            recoveryHost.Child(groups.back().Root());
            recoveryHost.Visibility(Visibility::Visible);
            return;
        }

        recoveryHost.Visibility(Visibility::Collapsed);

        if (expanded)
        {
            switch (mode)
            {
            case P4A::AudioViewMode::Tape:
                routerBodyHost.Child(BuildTapeView(snap, view));
                break;
            case P4A::AudioViewMode::Matrix:
                routerBodyHost.Child(BuildMatrixView(snap, view));
                break;
            case P4A::AudioViewMode::Dial:
                routerBodyHost.Child(BuildDialView(snap, view));
                break;
            }
        }

        if (compactMode)
        {
            // Quick links to Control Center Audio & IO pages
            StackPanel linkRow;
            linkRow.Orientation(Orientation::Horizontal);
            linkRow.Spacing(6.0);
            linkRow.Margin(UIThemeWin::ToThickness(0.0, 6.0, 0.0, 0.0));

            UIBase::Base02ButtonOptions routeJump{};
            routeJump.label = L"\u97F3\u9891\u8DEF\u7531";
            routeJump.variant = UIBase::Base02Variant::Outlined;
            routeJump.minHeight = 28.0;
            routeJump.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Audio);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(routeJump)));
            linkRow.Children().Append(buttons.back().Root());

            UIBase::Base02ButtonOptions ioJump{};
            ioJump.label = L"\u9EA6\u514B\u98CE\u4E0E\u504F\u597D";
            ioJump.variant = UIBase::Base02Variant::Outlined;
            ioJump.minHeight = 28.0;
            ioJump.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::IO);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(ioJump)));
            linkRow.Children().Append(buttons.back().Root());

            if (routerBodyHost.Child())
            {
                StackPanel wrap;
                wrap.Orientation(Orientation::Vertical);
                wrap.Spacing(8.0);
                auto existing = routerBodyHost.Child();
                routerBodyHost.Child(nullptr);
                wrap.Children().Append(existing);
                wrap.Children().Append(linkRow);
                routerBodyHost.Child(wrap);
            }
            else
            {
                routerBodyHost.Child(linkRow);
                routerBodyHost.Visibility(Visibility::Visible);
            }
        }

        RebuildD14Slot(snap, view.d14SyncSlot);
    }

    void ApplyTheme()
    {
        protectionGuard.OnThemeChanged();
        if (IsInteracting())
        {
            pendingRebuild = true;
            return;
        }
        auto const& snap = themeRuntime.Snapshot();
        double const scale = EffectiveFontScale(snap);
        lastThemeSeq = snap.sequence;
        if (masterGroup) masterGroup->ApplySnapshot(snap);
        masterSlider.ApplySnapshot(snap);
        if (masterMuteBtn) masterMuteBtn->ApplySnapshot(snap);
        if (expandToggleBtn) expandToggleBtn->ApplySnapshot(snap);
        if (showInPanelToggle) showInPanelToggle->ApplySnapshot(snap);
        if (showInPanelRow) showInPanelRow->ApplySnapshot(snap);
        if (masterReadout) masterReadout->ApplySnapshot(snap);
        if (primaryIoReadout) primaryIoReadout->ApplySnapshot(snap);
        if (quickOutputStrip) quickOutputStrip->ApplySnapshot(snap);
        if (viewModeSelector) viewModeSelector->ApplySnapshot(snap);
        if (compactMicGroup) compactMicGroup->ApplySnapshot(snap);
        if (compactMicMuteBtn) compactMicMuteBtn->ApplySnapshot(snap);
        if (compactMode) compactMicGainSlider.ApplySnapshot(snap);
        if (compactMicGainCaption)
        {
            UIThemeWin::ApplyFontSpec(compactMicGainCaption, snap.tokens.typeCaption, scale);
            compactMicGainCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        }
        if (masterSliderCaption)
        {
            UIThemeWin::ApplyFontSpec(masterSliderCaption, snap.tokens.typeCaption, scale);
            masterSliderCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        }
        if (quickOutputsCaption)
        {
            UIThemeWin::ApplyFontSpec(quickOutputsCaption, snap.tokens.typeCaption, scale);
            quickOutputsCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        }
        lastProtectionSig.clear();
        Present(true);
    }
};

UIP4AudioDeckView::UIP4AudioDeckView(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    std::string windowId,
    bool compactMode,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(windowId), compactMode, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(12.0);
    m_impl->BuildRoot(m_root);
}

UIP4AudioDeckView::~UIP4AudioDeckView()
{
    if (m_alive) *m_alive = false;
}

void UIP4AudioDeckView::Present(bool force)
{
    if (m_impl) m_impl->Present(force);
}

void UIP4AudioDeckView::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

bool UIP4AudioDeckView::HasActiveInteraction() const
{
    return m_impl && m_impl->IsInteracting();
}

void UIP4AudioDeckView::CancelActiveInteractions()
{
    if (m_impl) m_impl->CancelAllInteractions();
}

// =============================================================================
// UIP4AudioRoutePage (Control Center Page::Audio)
// =============================================================================

struct UIP4AudioRoutePage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    std::unique_ptr<UIP4AudioDeckView> deck;
    Border protectionHost{ nullptr };
    Border ioNavHost{ nullptr };
    P4A::HeadphoneProtectionGuard protectionGuard{};
    std::wstring lastSuspendedDevicesKey{};

    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base10InlineNotice> notices;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    bool SyncProtectionFromSnapshot()
    {
        auto const view = P4A::ProjectAudioSnapshot(state);
        auto const suspended = CollectSuspendedOutputs(view);
        if (!suspended.key.empty() && suspended.key != lastSuspendedDevicesKey)
        {
            lastSuspendedDevicesKey = suspended.key;
            protectionGuard.Activate(suspended.reason);
            return true;
        }
        if (suspended.key.empty())
        {
            lastSuspendedDevicesKey.clear();
        }
        return false;
    }

    void BuildRoot(StackPanel const& root)
    {
        UIP4AudioDeckView::Callbacks dCbs{};
        dCbs.sendAudioCommand = callbacks.sendAudioCommand;
        dCbs.postCommand = callbacks.postCommand;
        dCbs.openPage = callbacks.openPage;
        deck = std::make_unique<UIP4AudioDeckView>(
            state, themeRuntime, "control-center", /*compactMode=*/false, std::move(dCbs));
        root.Children().Append(deck->Root());

        protectionHost = Border();
        protectionHost.Visibility(Visibility::Collapsed);
        root.Children().Append(protectionHost);

        ioNavHost = Border();
        root.Children().Append(ioNavHost);
        RebuildFooter();
    }

    void RebuildFooter()
    {
        auto const& snap = themeRuntime.Snapshot();
        protectionHost.Child(nullptr);
        ioNavHost.Child(nullptr);
        groups.clear();
        rows.clear();
        notices.clear();

        // A15: Headphone disconnect anti-speaker-blast protection readout
        // Page switches / redraws / theme changes NEVER disarm protectionGuard!
        if (protectionGuard.IsActive())
        {
            UIBase::Base10NoticeOptions pOpts{};
            pOpts.kind = UIBase::Base10NoticeKind::Restricted;
            pOpts.title = L"\u8033\u673A\u65AD\u5F00\u9632\u5916\u653E\u4FDD\u62A4\u5DF2\u89E6\u53D1";
            pOpts.reason = protectionGuard.Reason();
            pOpts.actionLabel = L"\u6211\u5DF2\u786E\u8BA4";
            pOpts.onAction = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                protectionGuard.DismissAfterUserConfirm();
                RebuildFooter();
            };
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(pOpts)));
            protectionHost.Child(notices.back().Root());
            protectionHost.Visibility(Visibility::Visible);
        }
        else
        {
            protectionHost.Visibility(Visibility::Collapsed);
        }

        UIBase::Base03RowOptions ioRow{};
        ioRow.title = L"\u8F93\u5165\u4E0E\u8F93\u51FA\u504F\u597D";
        ioRow.summary = L"\u7BA1\u7406\u9EA6\u514B\u98CE\u8F93\u5165\u4E0E\u5206\u53D1\u3001\u81EA\u52A8\u56DE\u58F0\u6D88\u9664 (AEC)\u3001\u865A\u62DF\u9EA6\u514B\u98CE\u4E0E\u97F3\u91CF\u952E\u63A5\u7BA1";
        ioRow.iconGlyph = L"\uE720";
        ioRow.mode = UIBase::Base03Mode::Navigable;
        ioRow.showChevron = true;
        ioRow.onActivate = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (callbacks.openPage) callbacks.openPage(UITransition::Page::IO);
        };
        rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(ioRow)));

        UIBase::Base01GroupOptions navGrp{};
        navGrp.title = L"\u8F93\u5165\u4E0E\u504F\u597D\u8BBE\u7F6E";
        groups.push_back(UIBase::CreateBase01Group(snap, rows.back().Root(), std::move(navGrp)));
        ioNavHost.Child(groups.back().Root());
    }
};

UIP4AudioRoutePage::UIP4AudioRoutePage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4AudioRoutePage::~UIP4AudioRoutePage()
{
    if (m_alive) *m_alive = false;
}

void UIP4AudioRoutePage::Present(bool force)
{
    if (!m_impl) return;
    bool const protectionChanged = m_impl->SyncProtectionFromSnapshot();
    m_impl->protectionGuard.OnRedraw();
    if (m_impl->deck) m_impl->deck->Present(force);
    if (protectionChanged || force) m_impl->RebuildFooter();
}

void UIP4AudioRoutePage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->protectionGuard.OnThemeChanged();
    if (m_impl->deck) m_impl->deck->ApplyThemeVisuals();
    m_impl->RebuildFooter();
}

bool UIP4AudioRoutePage::HasActiveInteraction() const
{
    return m_impl && m_impl->deck && m_impl->deck->HasActiveInteraction();
}

void UIP4AudioRoutePage::CancelActiveInteractions()
{
    if (!m_impl) return;
    m_impl->protectionGuard.OnPageSwitched();
    if (m_impl->deck) m_impl->deck->CancelActiveInteractions();
}

// =============================================================================
// UIP4AudioIOPage (Control Center Page::IO: Audio-07 + Audio-08)
// =============================================================================

struct UIP4AudioIOPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    // Persistent Audio-07 Mic Gain + Audio-08 Prefs
    Border protectionHost{ nullptr };
    Border micCardHost{ nullptr };
    Border prefsCardHost{ nullptr };
    Border routeNavHost{ nullptr };

    P4A::HeadphoneProtectionGuard protectionGuard{};
    std::wstring lastSuspendedDevicesKey{};
    std::optional<UIBase::Base10InlineNotice> protectionNotice;
    std::wstring lastProtectionSig;

    std::unique_ptr<UIBase::Base01Group> micGroup;
    std::unique_ptr<UIBase::Base02Button> micMuteTrailingBtn;
    UIBase::Base06RangeSliderControl micGainSlider;
    TextBlock micGainCaption{ nullptr };
    Border micDynamicHost{ nullptr };

    std::unique_ptr<UIBase::Base01Group> prefsGroup;
    std::unique_ptr<UIBase::Base04ToggleControl> aecToggle;
    std::optional<UIBase::Base09StatusReadout> aecLiveReadout;
    std::optional<UIBase::Base09StatusReadout> vmicReadout;
    std::unique_ptr<UIBase::Base02Button> vmicGetDriverBtn;
    std::unique_ptr<UIBase::Base02Button> vmicRescanBtn;
    std::unique_ptr<UIBase::Base04ToggleControl> volKeyToggle;
    Border volKeyErrorHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> volKeyErrorNotice;
    std::vector<UIBase::Base03SettingsRow> persistentPrefRows;

    // Model state
    P4A::AudioMicDispatchPolicy micPolicy{};
    P4A::VolumeKeyTakeoverState volKeyState{};
    bool virtualMicChecked{ false };
    bool micGainDragging{ false };
    bool localMicExpanded{ true };
    bool hasLocalMicExpanded{ false };
    std::string activeMicIdForGain{};
    ULONGLONG lastMicPreviewTick{ 0 };

    // Dynamic widgets
    std::vector<UIBase::Base01Group> dynGroups;
    std::vector<UIBase::Base02Button> dynButtons;
    std::vector<UIBase::Base03SettingsRow> dynRows;
    std::vector<UIBase::Base09StatusReadout> dynReadouts;
    std::vector<UIBase::Base10InlineNotice> dynNotices;
    std::vector<TextBlock> dynTexts;
    std::wstring lastMicSig;
    std::wstring lastVolErrSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {
        bool const captured = Config::EffectiveCaptureVolumeKeys();
        volKeyState.ApplyConfirmed(captured);
        localMicExpanded = s.audioMicExpanded;
    }

    ~Impl()
    {
        CancelActiveInteractions();
    }

    bool HasActiveInteraction() const noexcept
    {
        return micGainDragging;
    }

    void CancelActiveInteractions()
    {
        protectionGuard.OnPageSwitched();
        if (!micGainDragging) return;
        micGainDragging = false;
        micGainSlider.SyncValue(0.0, false, false, false);
        themeRuntime.EndInteraction();
        Sync(false);
    }

    void RefreshProtectionBanner(P4A::AudioStateView const& view, bool force)
    {
        if (!protectionHost) return;
        auto const& snap = themeRuntime.Snapshot();
        auto const suspended = CollectSuspendedOutputs(view);
        if (!suspended.key.empty() && suspended.key != lastSuspendedDevicesKey)
        {
            lastSuspendedDevicesKey = suspended.key;
            protectionGuard.Activate(suspended.reason);
        }
        else if (suspended.key.empty())
        {
            lastSuspendedDevicesKey.clear();
        }
        protectionGuard.OnRedraw();

        std::wstring const sig = (protectionGuard.IsActive() ? L"1|" : L"0|")
            + protectionGuard.Reason() + L"|" + std::to_wstring(snap.sequence);
        if (!force && sig == lastProtectionSig) return;
        lastProtectionSig = sig;

        protectionHost.Child(nullptr);
        protectionNotice.reset();
        if (!protectionGuard.IsActive())
        {
            protectionHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions pOpts{};
        pOpts.kind = UIBase::Base10NoticeKind::Restricted;
        pOpts.title = L"\u8033\u673A\u65AD\u5F00\u9632\u5916\u653E\u4FDD\u62A4\u5DF2\u89E6\u53D1";
        pOpts.reason = protectionGuard.Reason();
        pOpts.actionLabel = L"\u6211\u5DF2\u786E\u8BA4";
        pOpts.onAction = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            protectionGuard.DismissAfterUserConfirm();
            lastProtectionSig.clear();
            Sync(true);
        };
        protectionNotice = UIBase::CreateBase10InlineNotice(snap, std::move(pOpts));
        protectionHost.Child(protectionNotice->Root());
        protectionHost.Visibility(Visibility::Visible);
    }

    void EmitOptionalAudio(std::optional<TP::AudioMixerCommandPayload> const& payload)
    {
        if (payload.has_value() && callbacks.sendAudioCommand)
        {
            callbacks.sendAudioCommand(*payload);
        }
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();
        double const scale = EffectiveFontScale(snap);

        protectionHost = Border();
        protectionHost.Visibility(Visibility::Collapsed);
        root.Children().Append(protectionHost);

        // =====================================================================
        // Audio-07: Microphone Input & Receiver Distribution (A10 / A11 / G03)
        // Header click toggles expand; independent trailing Mute button ONLY toggles mute!
        // =====================================================================
        {
            UIBase::Base02ButtonOptions muteOpts{};
            muteOpts.label = L"\u9759\u97F3\u9EA6\u514B\u98CE";
            muteOpts.leadingGlyph = L"\uE720";
            muteOpts.variant = UIBase::Base02Variant::Outlined;
            muteOpts.minHeight = 30.0;
            muteOpts.accessibleName = L"\u5207\u6362\u6FC0\u6D3B\u9EA6\u514B\u98CE\u9759\u97F3";
            muteOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (!activeMicIdForGain.empty())
                {
                    EmitOptionalAudio(P4A::MakeToggleMicMuteCommand(activeMicIdForGain));
                }
            };
            micMuteTrailingBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(muteOpts)));

            StackPanel micBody;
            micBody.Orientation(Orientation::Vertical);
            micBody.Spacing(10.0);

            micGainCaption = TextBlock();
            micGainCaption.Text(winrt::hstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MicrophoneGain)));
            UIThemeWin::ApplyFontSpec(micGainCaption, snap.tokens.typeCaption, scale);
            micGainCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            micBody.Children().Append(micGainCaption);

            micGainSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
            micGainSlider.SetWheelEnabled(false); // Scroll wheel strictly disabled
            micGainSlider.SetAccessibleName(std::wstring(P4A::AudioVolumeKindLabel(P4A::AudioVolumeKind::MicrophoneGain)));
            UIBase::Base06Callbacks gCbs{};
            gCbs.onBegin = [this, alive = aliveFlag](double) {
                if (!alive || !*alive) return;
                micGainDragging = true;
                themeRuntime.BeginInteraction();
            };
            gCbs.onPreview = [this, alive = aliveFlag](double val) {
                if (!alive || !*alive || activeMicIdForGain.empty()) return;
                ULONGLONG const now = ::GetTickCount64();
                if (now - lastMicPreviewTick < kAudioDragThrottleMs) return;
                lastMicPreviewTick = now;
                EmitOptionalAudio(P4A::MakeSetMicVolumeCommand(
                    activeMicIdForGain, static_cast<int>(std::lround(val)), true));
            };
            gCbs.onCommit = [this, alive = aliveFlag](double val, UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = micGainDragging;
                micGainDragging = false;
                if (was) themeRuntime.EndInteraction();
                if (!activeMicIdForGain.empty())
                {
                    EmitOptionalAudio(P4A::MakeSetMicVolumeCommand(
                        activeMicIdForGain, static_cast<int>(std::lround(val)), false));
                }
            };
            gCbs.onCancel = [this, alive = aliveFlag](UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                bool const was = micGainDragging;
                micGainDragging = false;
                if (was) themeRuntime.EndInteraction();
            };
            micGainSlider.SetCallbacks(std::move(gCbs));
            micBody.Children().Append(micGainSlider.Root());

            micDynamicHost = Border();
            micBody.Children().Append(micDynamicHost);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u9EA6\u514B\u98CE\u8F93\u5165\u4E0E\u5206\u53D1";
            grpOpts.subtitle = L"\u70B9\u51FB\u6807\u9898\u5C55\u5F00/\u6298\u53E0\uFF1B\u53F3\u4FA7\u9759\u97F3\u94AE\u4EC5\u5207\u6362\u9759\u97F3\uFF1B\u63A5\u6536\u4E3B\u673A\u6309\u7A33\u5B9A hostId \u7ED1\u5B9A";
            grpOpts.collapsible = true;
            grpOpts.initiallyExpanded = state.audioMicExpanded;
            grpOpts.trailingAction = micMuteTrailingBtn->Root();
            grpOpts.onExpandedChanged = [this, alive = aliveFlag](bool expanded) {
                if (!alive || !*alive) return;
                hasLocalMicExpanded = true;
                localMicExpanded = expanded;
                Config::SetAudioMicExpanded(expanded);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetAudioMicExpanded, expanded ? 1 : 0);
                }
            };
            micGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, micBody, std::move(grpOpts)));

            micCardHost = Border();
            micCardHost.Child(micGroup->Root());
            root.Children().Append(micCardHost);
        }

        // =====================================================================
        // Audio-08: Preferences & Detection (A12 AEC / A13 VMic / A14 Volume Keys)
        // =====================================================================
        {
            StackPanel prefBody;
            prefBody.Orientation(Orientation::Vertical);
            prefBody.Spacing(10.0);

            // A12: Auto Speaker AEC (preference toggle vs live active readout)
            aecToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, state.autoSpeakerAecEnabled, false);
            aecToggle->SetAccessibleName(L"\u5916\u653E\u65F6\u81EA\u52A8\u56DE\u58F0\u6D88\u9664");
            aecToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                if (!alive || !*alive) return;
                Config::SetAutoSpeakerAecEnabled(desired);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetAutoSpeakerAec, desired ? 1 : 0);
                }
            });

            UIBase::Base03RowOptions aecRow{};
            aecRow.title = L"\u81EA\u52A8\u56DE\u58F0\u6D88\u9664 (AEC)";
            aecRow.summary = L"\u5F00\u5173\u4E3A\u7528\u6237\u504F\u597D\uFF0C\u4E0B\u65B9\u72EC\u7ACB\u663E\u793A\u5B9E\u65F6\u751F\u6548\u72B6\u6001";
            aecRow.iconGlyph = L"\uE995";
            aecRow.mode = UIBase::Base03Mode::ReadOnly;
            aecRow.showSeparator = false;
            aecRow.trailingControl = aecToggle->Root();
            persistentPrefRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(aecRow)));
            prefBody.Children().Append(persistentPrefRows.back().Root());

            UIBase::Base09ReadoutOptions aecRo{};
            aecRo.label = L"AEC \u5B9E\u65F6\u72B6\u6001";
            aecRo.value = L"\u5F85\u673A";
            aecLiveReadout = UIBase::CreateBase09StatusReadout(snap, std::move(aecRo));
            prefBody.Children().Append(aecLiveReadout->Root());

            // A13: Virtual Microphone 3-state (Unchecked / Missing / Ready)
            StackPanel vmicRowPanel;
            vmicRowPanel.Orientation(Orientation::Vertical);
            vmicRowPanel.Spacing(8.0);

            UIBase::Base09ReadoutOptions vmRo{};
            vmRo.label = L"\u865A\u62DF\u9EA6\u514B\u98CE\u9A71\u52A8";
            vmRo.value = L"\u672A\u68C0\u6D4B";
            vmicReadout = UIBase::CreateBase09StatusReadout(snap, std::move(vmRo));
            vmicRowPanel.Children().Append(vmicReadout->Root());

            StackPanel vmicBtns;
            vmicBtns.Orientation(Orientation::Horizontal);
            vmicBtns.Spacing(8.0);

            UIBase::Base02ButtonOptions getBtn{};
            getBtn.label = L"\u83B7\u53D6\u9A71\u52A8";
            getBtn.leadingGlyph = L"\uE8A7";
            getBtn.variant = UIBase::Base02Variant::Outlined;
            getBtn.minHeight = 30.0;
            getBtn.accessibleName = L"\u6253\u5F00 VB-Cable \u865A\u62DF\u9EA6\u514B\u98CE\u5B98\u65B9\u6307\u5F15";
            getBtn.onClick = [alive = aliveFlag] {
                if (!alive || !*alive) return;
                // Strictly opens official driver guidance URL; NEVER marks state Ready locally!
                ::ShellExecuteW(nullptr, L"open", L"https://vb-audio.com/Cable/", nullptr, nullptr, SW_SHOWNORMAL);
            };
            vmicGetDriverBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(getBtn)));
            vmicBtns.Children().Append(vmicGetDriverBtn->Root());

            UIBase::Base02ButtonOptions scanBtn{};
            scanBtn.label = L"\u91CD\u65B0\u68C0\u6D4B";
            scanBtn.leadingGlyph = L"\uE72C";
            scanBtn.variant = UIBase::Base02Variant::Standard;
            scanBtn.minHeight = 30.0;
            scanBtn.accessibleName = L"\u91CD\u65B0\u68C0\u6D4B\u672C\u673A\u865A\u62DF\u9EA6\u514B\u98CE\u9A71\u52A8";
            scanBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                virtualMicChecked = true;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::RescanVirtualMic, 0);
                }
                Sync(true);
            };
            vmicRescanBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(scanBtn)));
            vmicBtns.Children().Append(vmicRescanBtn->Root());
            vmicRowPanel.Children().Append(vmicBtns);
            prefBody.Children().Append(vmicRowPanel);

            // A14 (Windows): Volume key takeover with failure rollback
            volKeyToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, volKeyState.ShowsActiveTakeover(), false);
            volKeyToggle->SetAccessibleName(L"\u63A5\u7BA1\u952E\u76D8\u97F3\u91CF\u952E");
            volKeyToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                if (!alive || !*alive) return;
                bool const previousActual = volKeyState.actualTakenOver;
                volKeyState.RequestSet(desired);
                bool const ipcApplied = !callbacks.setCaptureVolumeKeys || callbacks.setCaptureVolumeKeys(desired);
                bool const saved = ipcApplied && Config::SetCaptureVolumeKeys(desired);
                if (saved)
                {
                    volKeyState.ApplyConfirmed(desired);
                    if (volKeyToggle) volKeyToggle->SetConfirmedValue(desired, true, false, false);
                }
                else
                {
                    if (ipcApplied && callbacks.setCaptureVolumeKeys)
                    {
                        callbacks.setCaptureVolumeKeys(previousActual);
                    }
                    volKeyState.ApplyFailure(
                        previousActual,
                        L"\u65E0\u6CD5\u542F\u7528\u6216\u4FDD\u5B58\u97F3\u91CF\u952E\u63A5\u7BA1\uFF0C\u5DF2\u56DE\u843D\u81F3\u5B9E\u9645\u72B6\u6001\u3002");
                    if (volKeyToggle) volKeyToggle->SetConfirmedValue(previousActual, true, false, true);
                }
                RefreshVolKeyError();
            });

            UIBase::Base03RowOptions vkRow{};
            vkRow.title = L"\u63A5\u7BA1\u952E\u76D8\u97F3\u91CF\u952E (Windows)";
            vkRow.summary = L"\u7EDF\u4E00\u8C03\u8282\u5DF2\u63A5\u5165\u97F3\u6E90\u7684\u8F93\u51FA\u8BBE\u5907\uFF1B\u5931\u8D25\u65F6\u81EA\u52A8\u56DE\u843D\u771F\u5B9E\u72B6\u6001";
            vkRow.iconGlyph = L"\uE767";
            vkRow.mode = UIBase::Base03Mode::ReadOnly;
            vkRow.trailingControl = volKeyToggle->Root();
            persistentPrefRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(vkRow)));
            prefBody.Children().Append(persistentPrefRows.back().Root());

            volKeyErrorHost = Border();
            volKeyErrorHost.Visibility(Visibility::Collapsed);
            prefBody.Children().Append(volKeyErrorHost);

            UIBase::Base01GroupOptions prefGrpOpts{};
            prefGrpOpts.title = L"\u97F3\u9891\u504F\u597D\u4E0E\u9A71\u52A8\u68C0\u6D4B";
            prefsGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, prefBody, std::move(prefGrpOpts)));

            prefsCardHost = Border();
            prefsCardHost.Child(prefsGroup->Root());
            root.Children().Append(prefsCardHost);
        }

        routeNavHost = Border();
        root.Children().Append(routeNavHost);
    }

    void RefreshVolKeyError()
    {
        auto const& snap = themeRuntime.Snapshot();
        std::wstring const sig = (volKeyState.lastOperationFailed ? L"1|" : L"0|")
            + volKeyState.errorMessage + L"|" + std::to_wstring(snap.sequence);
        if (sig == lastVolErrSig) return;
        lastVolErrSig = sig;
        volKeyErrorHost.Child(nullptr);
        volKeyErrorNotice.reset();
        if (!volKeyState.lastOperationFailed)
        {
            volKeyErrorHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions opts{};
        opts.kind = UIBase::Base10NoticeKind::Recoverable;
        opts.title = L"\u97F3\u91CF\u952E\u63A5\u7BA1\u672A\u751F\u6548";
        opts.reason = volKeyState.errorMessage;
        volKeyErrorNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
        volKeyErrorHost.Child(volKeyErrorNotice->Root());
        volKeyErrorHost.Visibility(Visibility::Visible);
    }

    void Sync(bool force)
    {
        auto const& snap = themeRuntime.Snapshot();
        auto const view = P4A::ProjectAudioSnapshot(state, virtualMicChecked, volKeyState);
        RefreshProtectionBanner(view, force);

        // Sync micPolicy authorized receivers from authoritative snapshot hostIds
        for (auto const& h : view.hosts)
        {
            micPolicy.SetReceiverAuthorized(h.hostId, h.receivesActiveMic);
        }
        micPolicy.ReconcileFromSnapshot(state, /*requireVirtualMicSink=*/false);

        auto const* activeMic = view.FindMic(view.activeMicId);
        activeMicIdForGain = activeMic ? activeMic->globalId : std::string{};

        if (micMuteTrailingBtn)
        {
            micMuteTrailingBtn->SetEnabled(activeMic != nullptr && activeMic->online);
            micMuteTrailingBtn->SetSelected(activeMic != nullptr && activeMic->muted);
            micMuteTrailingBtn->SetLabel(
                (activeMic && activeMic->muted) ? L"\u53D6\u6D88\u9EA6\u514B\u98CE\u9759\u97F3" : L"\u9759\u97F3\u9EA6\u514B\u98CE");
        }
        if (micGroup && !hasLocalMicExpanded)
        {
            micGroup->SetExpanded(view.audioMicExpanded);
        }
        if (!micGainDragging)
        {
            if (activeMic && activeMic->online)
            {
                micGainSlider.SyncValue(static_cast<double>(activeMic->volume), true, false, false);
            }
            else
            {
                micGainSlider.SyncUnknown(false);
            }
        }

        // Audio-08 live readouts
        if (aecToggle) aecToggle->SetConfirmedValue(view.autoSpeakerAecEnabled, true);
        if (aecLiveReadout)
        {
            std::wstring val = L"\u5DF2\u5173\u95ED";
            std::wstring reason = L"\u5DF2\u5173\u95ED\u81EA\u52A8\u56DE\u58F0\u6D88\u9664\u504F\u597D";
            UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;
            if (view.autoSpeakerAecEnabled)
            {
                if (view.aecCurrentlyActive)
                {
                    val = L"\u8FD0\u884C\u4E2D";
                    reason = L"\u68C0\u6D4B\u5230\u5916\u653E\u4E14\u9EA6\u514B\u98CE\u91C7\u96C6\u4E2D\uFF0CAEC \u5B9E\u65F6\u751F\u6548";
                    tone = UITheme::SemanticTone::Positive;
                }
                else
                {
                    val = L"\u5F85\u673A";
                    reason = L"\u504F\u597D\u5DF2\u5F00\u542F\uFF0C\u5916\u653E\u626C\u58F0\u5668\u65F6\u81EA\u52A8\u6FC0\u6D3B";
                }
            }
            aecLiveReadout->Update(val, L"", UIBase::Base09Credibility::Normal, reason, tone);
        }

        if (vmicReadout)
        {
            switch (view.virtualMicState)
            {
            case P4A::VirtualMicDriverState::Ready:
                vmicReadout->Update(
                    view.virtualMicName + L" \u5DF2\u5C31\u7EEA", L"",
                    UIBase::Base09Credibility::Normal,
                    L"\u53EF\u63A5\u6536\u5BF9\u7AEF\u4E3B\u673A\u5206\u53D1\u7684\u9EA6\u514B\u98CE\u97F3\u9891\u6D41",
                    UITheme::SemanticTone::Positive);
                break;
            case P4A::VirtualMicDriverState::Missing:
                vmicReadout->Update(
                    L"\u672A\u68C0\u6D4B\u5230\u9A71\u52A8", L"",
                    UIBase::Base09Credibility::Normal,
                    L"\u8BF7\u5B89\u88C5 VB-Cable \u540E\u70B9\u51FB\u300C\u91CD\u65B0\u68C0\u6D4B\u300D",
                    UITheme::SemanticTone::Warning);
                break;
            case P4A::VirtualMicDriverState::Unchecked:
            default:
                vmicReadout->Update(
                    L"\u672A\u68C0\u6D4B", L"",
                    UIBase::Base09Credibility::Unknown,
                    L"\u70B9\u51FB\u300C\u91CD\u65B0\u68C0\u6D4B\u300D\u626B\u63CF\u672C\u673A\u865A\u62DF\u9EA6\u514B\u98CE\u9A71\u52A8",
                    UITheme::SemanticTone::Neutral);
                break;
            }
        }
        if (vmicGetDriverBtn)
        {
            vmicGetDriverBtn->Root().Visibility(
                view.virtualMicState == P4A::VirtualMicDriverState::Ready
                    ? Visibility::Collapsed
                    : Visibility::Visible);
        }
        if (volKeyToggle && !volKeyState.lastOperationFailed)
        {
            bool const actual = Config::EffectiveCaptureVolumeKeys();
            volKeyState.ApplyConfirmed(actual);
            volKeyToggle->SetConfirmedValue(actual, true, false, false);
        }
        RefreshVolKeyError();

        // Dynamic mic selection list + receiver hosts list
        std::wstring sig = std::to_wstring(snap.sequence) + L"|" + Util::Utf8ToWide(view.activeMicId)
            + L"|" + Util::Utf8ToWide(view.capturingMicId);
        for (auto const& m : view.mics)
        {
            sig += L"|M:" + Util::Utf8ToWide(m.globalId) + L":" + m.displayName
                + (m.isSelected ? L"s" : L"-") + (m.isActivelyCapturing ? L"c" : L"-")
                + (m.muted ? L"m" : L"u") + (m.online ? L"1" : L"0");
        }
        for (auto const& h : view.hosts)
        {
            sig += L"|H:" + Util::Utf8ToWide(h.hostId) + L":" + h.shortName
                + (h.receivesActiveMic ? L"r" : L"-") + (h.online ? L"1" : L"0")
                + (h.hasVirtualMicSink ? L"v" : L"-");
        }
        if (!force && sig == lastMicSig) return;
        lastMicSig = sig;

        micDynamicHost.Child(nullptr);
        routeNavHost.Child(nullptr);
        dynGroups.clear();
        dynButtons.clear();
        dynRows.clear();
        dynReadouts.clear();
        dynNotices.clear();
        dynTexts.clear();

        double const scale = EffectiveFontScale(snap);
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        // Input mic list (single-select, distinguishing Selected vs Actively Capturing)
        TextBlock micCap;
        micCap.Text(L"\u8F93\u5165\u9EA6\u514B\u98CE\uFF08\u5355\u9009\uFF09");
        UIThemeWin::ApplyFontSpec(micCap, snap.tokens.typeCaption, scale);
        micCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        dynTexts.push_back(micCap);
        body.Children().Append(micCap);

        if (view.mics.empty())
        {
            UIBase::Base10NoticeOptions noMic{};
            noMic.kind = UIBase::Base10NoticeKind::Empty;
            noMic.title = L"\u672A\u68C0\u6D4B\u5230\u53EF\u7528\u9EA6\u514B\u98CE";
            noMic.reason = L"\u63A5\u5165\u9EA6\u514B\u98CE\u540E\u5C06\u81EA\u52A8\u51FA\u73B0\u5728\u6B64\u5217\u8868\u4E2D\u3002";
            dynNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(noMic)));
            body.Children().Append(dynNotices.back().Root());
        }
        else
        {
            for (auto const& m : view.mics)
            {
                std::wstring badge = L"\u672A\u9009\u4E2D";
                if (m.isActivelyCapturing) badge = L"\u5B9E\u9645\u91C7\u96C6\u4E2D";
                else if (m.isSelected && m.muted) badge = L"\u5DF2\u9009\u4E2D\uFF08\u5DF2\u9759\u97F3\uFF09";
                else if (m.isSelected && !m.online) badge = L"\u5DF2\u9009\u4E2D\uFF08\u79BB\u7EBF\uFF09";
                else if (m.isSelected) badge = L"\u5DF2\u9009\u4E2D";

                UIBase::Base02ButtonOptions mBtn{};
                mBtn.label = m.displayName + L" \u00B7 " + badge;
                mBtn.leadingGlyph = m.muted ? L"\uF781" : L"\uE720";
                mBtn.variant = m.isSelected ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
                mBtn.selected = m.isSelected;
                mBtn.enabled = m.online;
                mBtn.minHeight = 32.0;
                mBtn.accessibleName = m.displayName + L"\uFF0C" + badge;
                std::string const micId = m.globalId;
                mBtn.onClick = [this, alive = aliveFlag, micId] {
                    if (!alive || !*alive) return;
                    EmitOptionalAudio(P4A::MakeSelectActiveMicCommand(micId));
                };
                dynButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(mBtn)));
                body.Children().Append(dynButtons.back().Root());
            }
        }

        // Receiver hosts (multi-select strictly bound to hostId; G03 offline hosts stop sending)
        TextBlock recCap;
        recCap.Text(L"\u9EA6\u514B\u98CE\u63A5\u6536\u4E3B\u673A\uFF08\u591A\u9009\uFF0C\u6309\u7A33\u5B9A hostId \u5206\u53D1\uFF09");
        UIThemeWin::ApplyFontSpec(recCap, snap.tokens.typeCaption, scale);
        recCap.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        dynTexts.push_back(recCap);
        body.Children().Append(recCap);

        for (auto const& h : view.hosts)
        {
            std::wstring hName = !h.shortName.empty() ? h.shortName : h.name;
            if (hName.empty()) hName = Util::Utf8ToWide(h.hostId);
            bool const authorized = h.receivesActiveMic;
            bool const sendingNow = micPolicy.CanSendToHost(h.hostId);
            std::wstring status;
            if (sendingNow) status = L"\u6B63\u5728\u53D1\u9001";
            else if (authorized && !h.online) status = L"\u79BB\u7EBF\uFF08\u5DF2\u505C\u6B62\u53D1\u9001\uFF09";
            else if (authorized) status = L"\u5DF2\u6388\u6743\uFF08\u5F85\u91C7\u96C6\uFF09";
            else status = L"\u672A\u63A5\u6536";

            UIBase::Base02ButtonOptions hBtn{};
            hBtn.label = hName + L" \u00B7 " + status;
            hBtn.leadingGlyph = authorized ? L"\uE73E" : L"\uE710";
            hBtn.variant = authorized ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
            hBtn.selected = authorized;
            hBtn.minHeight = 32.0;
            hBtn.accessibleName = hName + L"\uFF0C" + status;
            std::string const hId = h.hostId;
            hBtn.onClick = [this, alive = aliveFlag, hId] {
                if (!alive || !*alive) return;
                EmitOptionalAudio(P4A::MakeToggleMicReceiverCommand(hId));
            };
            dynButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(hBtn)));
            body.Children().Append(dynButtons.back().Root());
        }

        micDynamicHost.Child(body);

        // Quick link back to Page::Audio
        UIBase::Base03RowOptions navRow{};
        navRow.title = L"\u97F3\u9891\u8DEF\u7531\u5DE5\u4F5C\u53F0";
        navRow.summary = L"\u5207\u6362\u573A\u666F\u78C1\u5E26 / \u89E6\u70B9\u77E9\u9635 / \u76D1\u542C\u8F6C\u76D8\u4E0E\u8C03\u8282\u591A\u673A\u8F93\u51FA\u8DEF\u7531";
        navRow.iconGlyph = L"\uE767";
        navRow.mode = UIBase::Base03Mode::Navigable;
        navRow.showChevron = true;
        navRow.onActivate = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (callbacks.openPage) callbacks.openPage(UITransition::Page::Audio);
        };
        dynRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(navRow)));

        UIBase::Base01GroupOptions navGrp{};
        navGrp.title = L"\u8DEF\u7531\u5DE5\u4F5C\u53F0";
        dynGroups.push_back(UIBase::CreateBase01Group(snap, dynRows.back().Root(), std::move(navGrp)));
        routeNavHost.Child(dynGroups.back().Root());
    }

    void ApplyTheme()
    {
        protectionGuard.OnThemeChanged();
        auto const& snap = themeRuntime.Snapshot();
        double const scale = EffectiveFontScale(snap);
        if (micGroup) micGroup->ApplySnapshot(snap);
        if (micMuteTrailingBtn) micMuteTrailingBtn->ApplySnapshot(snap);
        micGainSlider.ApplySnapshot(snap);
        if (micGainCaption)
        {
            UIThemeWin::ApplyFontSpec(micGainCaption, snap.tokens.typeCaption, scale);
            micGainCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        }
        if (prefsGroup) prefsGroup->ApplySnapshot(snap);
        if (aecToggle) aecToggle->ApplySnapshot(snap);
        if (aecLiveReadout) aecLiveReadout->ApplySnapshot(snap);
        if (vmicReadout) vmicReadout->ApplySnapshot(snap);
        if (vmicGetDriverBtn) vmicGetDriverBtn->ApplySnapshot(snap);
        if (vmicRescanBtn) vmicRescanBtn->ApplySnapshot(snap);
        if (volKeyToggle) volKeyToggle->ApplySnapshot(snap);
        for (auto& r : persistentPrefRows) r.ApplySnapshot(snap);
        RefreshVolKeyError();
        lastProtectionSig.clear();
        Sync(true);
    }
};

UIP4AudioIOPage::UIP4AudioIOPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4AudioIOPage::~UIP4AudioIOPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4AudioIOPage::Present(bool force)
{
    if (m_impl) m_impl->Sync(force);
}

void UIP4AudioIOPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

bool UIP4AudioIOPage::HasActiveInteraction() const
{
    return m_impl && m_impl->HasActiveInteraction();
}

void UIP4AudioIOPage::CancelActiveInteractions()
{
    if (m_impl) m_impl->CancelActiveInteractions();
}
