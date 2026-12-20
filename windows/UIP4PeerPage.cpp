#include "pch.h"
#include "UIP4PeerPage.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "UIBaseComponents.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace
{
    namespace P4 = UIP4LinkKvmTransfer;
    namespace TP = TrayProtocol;

    int64_t SteadyNowMs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void AddCol(Grid const& grid, GridUnitType unit, double value)
    {
        ColumnDefinition def;
        def.Width(GridLength{ value, unit });
        grid.ColumnDefinitions().Append(def);
    }

    std::wstring FormatOsLabel(std::wstring const& os)
    {
        if (os.empty()) return L"\u672A\u77E5\u7CFB\u7EDF"; // 未知系统
        if (P4::Detail::ContainsCaseInsensitive(os, L"mac") ||
            P4::Detail::ContainsCaseInsensitive(os, L"darwin"))
        {
            return L"macOS";
        }
        if (P4::Detail::ContainsCaseInsensitive(os, L"win"))
        {
            return L"Windows";
        }
        return os;
    }

    std::wstring PeerStateLabel(P4::PeerNodeState state)
    {
        switch (state)
        {
        case P4::PeerNodeState::Connected:      return L"\u5DF2\u8FDE\u63A5";     // 已连接
        case P4::PeerNodeState::Connecting:     return L"\u8FDE\u63A5\u4E2D";     // 连接中
        case P4::PeerNodeState::Reconnecting:   return L"\u91CD\u8FDE\u4E2D";     // 重连中
        case P4::PeerNodeState::Offline:        return L"\u5DF2\u79BB\u7EBF";     // 已离线
        case P4::PeerNodeState::Discovered:     return L"\u5C40\u57DF\u7F51\u53D1\u73B0"; // 局域网发现
        case P4::PeerNodeState::TrustedHistory: return L"\u5386\u53F2\u4FE1\u4EFB"; // 历史信任
        }
        return L"\u672A\u8FDE\u63A5";
    }

    UITheme::SemanticTone PeerStateTone(P4::PeerNodeState state) noexcept
    {
        switch (state)
        {
        case P4::PeerNodeState::Connected:    return UITheme::SemanticTone::Positive;
        case P4::PeerNodeState::Connecting:
        case P4::PeerNodeState::Reconnecting: return UITheme::SemanticTone::Warning;
        case P4::PeerNodeState::Offline:
        case P4::PeerNodeState::Discovered:
        case P4::PeerNodeState::TrustedHistory:
        default:                              return UITheme::SemanticTone::Neutral;
        }
    }

    std::wstring YieldStateLabel(P4::DisplayYieldState state)
    {
        switch (state)
        {
        case P4::DisplayYieldState::ActiveLocal:           return L"\u672C\u673A\u663E\u793A";     // 本机显示
        case P4::DisplayYieldState::PeerOccupiedAutoYield: return L"\u5F02\u673A\u5360\u7528\u907F\u8BA9"; // 异机占用避让
        case P4::DisplayYieldState::ManualSoftDisconnect:  return L"\u624B\u52A8\u8F6F\u65AD\u5F00"; // 手动软断开
        case P4::DisplayYieldState::BrightnessZero:        return L"\u4EAE\u5EA6\u5F52\u96F6\u7184\u5C4F"; // 亮度归零熄屏
        }
        return L"\u672A\u77E5";
    }

    UITheme::SemanticTone YieldStateTone(P4::DisplayYieldState state) noexcept
    {
        switch (state)
        {
        case P4::DisplayYieldState::ActiveLocal:           return UITheme::SemanticTone::Positive;
        case P4::DisplayYieldState::PeerOccupiedAutoYield:
        case P4::DisplayYieldState::ManualSoftDisconnect:
        case P4::DisplayYieldState::BrightnessZero:        return UITheme::SemanticTone::Warning;
        }
        return UITheme::SemanticTone::Neutral;
    }

    enum class ActiveConfirmKind : uint8_t
    {
        None = 0,
        UnpairActive,
        RemoveTrustedSlot
    };

    bool RelayMessageIndicatesFailure(std::wstring const& msg) noexcept
    {
        if (msg.empty()) return false;
        static constexpr std::wstring_view kFailKeywords[] = {
            L"\u5931\u8D25",       // 失败
            L"\u8D85\u65F6",       // 超时
            L"\u4E0D\u53EF\u8FBE", // 不可达
            L"\u9519\u8BEF",       // 错误
            L"\u65E0\u6CD5",       // 无法
            L"\u672A\u627E\u5230", // 未找到
            L"fail",
            L"error",
            L"timeout",
        };
        for (auto kw : kFailKeywords)
        {
            if (P4::Detail::ContainsCaseInsensitive(msg, kw)) return true;
        }
        return false;
    }
} // namespace

struct UIP4PeerPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    // Section hosts
    Border trustBannerHost{ nullptr };
    Border activePeerHost{ nullptr };
    Border trustedHistoryHost{ nullptr };
    Border discoveryHost{ nullptr };
    Border firewallHost{ nullptr };
    Border sharedDisplayHost{ nullptr };

    // Persistent manual connect controls (never rebuilt while user types)
    std::unique_ptr<UIBase::Base01Group> manualGroup;
    std::unique_ptr<UIBase::Base07EditField> manualIpField;
    std::unique_ptr<UIBase::Base02Button> manualConnectBtn;
    std::unique_ptr<UIBase::Base02Button> scanBtn;
    StackPanel discoveredListHost{ nullptr };
    TextBlock manualStatusText{ nullptr };
    P4::ManualConnectValidator manualValidator{};
    std::wstring manualFeedback;

    // Inbound trust request tracking (N02)
    P4::PendingTrustRequestModel pendingTrust{};
    std::wstring trackedPendingHostId;
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer trustExpiryTimer{ nullptr };
    winrt::event_token trustExpiryTimerToken{};

    // Confirmation state (PeerUnpair & RemoveTrustedSlot)
    ActiveConfirmKind confirmKind{ ActiveConfirmKind::None };
    int confirmSlotIndex{ -1 };
    P4::PeerConfirmPrompt confirmPrompt{};
    bool confirmSafePointHeld{ false };

    void SyncConfirmSafePoint()
    {
        bool const active = (confirmKind != ActiveConfirmKind::None);
        if (confirmSafePointHeld == active) return;
        confirmSafePointHeld = active;
        if (active)
        {
            themeRuntime.BeginInteraction("peer.confirm.dialog");
        }
        else
        {
            themeRuntime.EndInteraction("peer.confirm.dialog");
        }
    }
    std::wstring switchNoticeText;

    // Firewall / Relay transient feedback flags
    bool wasFirewallBusy{ false };
    bool firewallActionFailed{ false };
    bool isPullingBack{ false };
    bool pullBackFailed{ false };

    // Owned widgets for dynamically rebuilt sections (keep weak_ptr handlers alive)
    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::vector<TextBlock> extraTexts;

    std::wstring lastTrustSig;
    std::wstring lastActiveSig;
    std::wstring lastHistorySig;
    std::wstring lastDiscoveredSig;
    std::wstring lastFirewallSig;
    std::wstring lastRelaySig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    void CommitManualConnect()
    {
        auto committed = manualValidator.Commit();
        if (!committed.has_value())
        {
            auto const& lastVal = manualValidator.LastValidation();
            std::wstring err = lastVal.has_value()
                ? lastVal->errorMessage
                : std::wstring(L"\u5730\u5740\u683C\u5F0F\u65E0\u6548");
            if (manualIpField) manualIpField->SetError(err);
            manualFeedback.clear();
            UpdateManualStatusText();
            return;
        }
        if (manualIpField) manualIpField->SetError(L"");
        std::wstring fullHost = committed->normalizedHost;
        if (!committed->scopeId.empty())
        {
            fullHost += L"%" + committed->scopeId;
        }
        std::string const hostUtf8 = Util::WideToUtf8(fullHost);
        bool sent = false;
        if (callbacks.connectPeerIp)
        {
            sent = callbacks.connectPeerIp(hostUtf8, committed->port);
        }
        manualFeedback = sent
            ? (L"\u5DF2\u53D1\u8D77\u8FDE\u63A5\u8BF7\u6C42\uFF1A" + fullHost + L":" + std::to_wstring(committed->port))
            : std::wstring(L"\u672A\u80FD\u6295\u9012\u8FDE\u63A5\u8BF7\u6C42\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002");
        UpdateManualStatusText();
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();

        trustBannerHost = Border();
        trustBannerHost.Visibility(Visibility::Collapsed);
        root.Children().Append(trustBannerHost);

        activePeerHost = Border();
        root.Children().Append(activePeerHost);

        trustedHistoryHost = Border();
        root.Children().Append(trustedHistoryHost);

        // Persistent Discovery & Manual IPv4/IPv6 card (N01 / Peer-01)
        StackPanel discoveryBody;
        discoveryBody.Orientation(Orientation::Vertical);
        discoveryBody.Spacing(10.0);

        UIBase::Base02ButtonOptions scanOpts{};
        scanOpts.label = L"\u626B\u63CF\u5C40\u57DF\u7F51\u8BBE\u5907"; // 扫描局域网设备
        scanOpts.leadingGlyph = L"\uE72C";
        scanOpts.variant = UIBase::Base02Variant::Outlined;
        scanOpts.minHeight = 32.0;
        scanOpts.accessibleName = L"\u4E3B\u52A8\u626B\u63CF\u5C40\u57DF\u7F51\u534F\u540C\u4E3B\u673A";
        scanOpts.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (callbacks.postCommand)
            {
                callbacks.postCommand(TP::Command::PeerScanNow, 0);
            }
        };
        scanBtn = std::make_unique<UIBase::Base02Button>(
            UIBase::CreateBase02ActionButton(snap, std::move(scanOpts)));

        discoveredListHost = StackPanel();
        discoveredListHost.Orientation(Orientation::Vertical);
        discoveredListHost.Spacing(6.0);
        discoveryBody.Children().Append(discoveredListHost);

        // Manual IPv4 / IPv6 input row
        Grid manualRow;
        AddCol(manualRow, GridUnitType::Star, 1.0);
        AddCol(manualRow, GridUnitType::Auto, 0.0);
        manualRow.ColumnSpacing(8.0);

        UIBase::Base07EditFieldOptions ipOpts{};
        ipOpts.label = L"\u624B\u52A8\u8F93\u5165 IPv4 / IPv6 \u5730\u5740"; // 手动输入 IPv4 / IPv6 地址
        ipOpts.placeholder = L"\u4F8B\u5982 192.168.1.25 \u6216 [fe80::1%eth0]:49528";
        ipOpts.helperText = L"\u652F\u6301 IPv4\u3001IPv6\u3001\u53EF\u9009 :port \u4E0E %scope\uFF0C\u9ED8\u8BA4\u7AEF\u53E3 49528";
        ipOpts.monospace = true;
        ipOpts.accessibleName = L"\u624B\u52A8\u8FDE\u63A5\u5BF9\u7AEF IP \u5730\u5740";
        ipOpts.onTextChanged = [this, alive = aliveFlag](std::wstring const& text) {
            if (!alive || !*alive) return;
            manualValidator.SetDraft(text);
            if (manualIpField) manualIpField->SetError(L"");
        };
        ipOpts.onCommit = [this, alive = aliveFlag](std::wstring const& text) {
            if (!alive || !*alive) return;
            manualValidator.SetDraft(text);
            CommitManualConnect();
        };
        manualIpField = std::make_unique<UIBase::Base07EditField>(
            UIBase::CreateBase07EditField(snap, std::move(ipOpts)));
        Grid::SetColumn(manualIpField->Root(), 0);
        manualRow.Children().Append(manualIpField->Root());

        UIBase::Base02ButtonOptions connOpts{};
        connOpts.label = L"\u8FDE\u63A5"; // 连接
        connOpts.variant = UIBase::Base02Variant::Prominent;
        connOpts.minHeight = 34.0;
        connOpts.accessibleName = L"\u624B\u52A8\u8FDE\u63A5\u6307\u5B9A IP \u4E3B\u673A";
        connOpts.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (manualIpField)
            {
                manualValidator.SetDraft(manualIpField->Text());
            }
            CommitManualConnect();
        };
        manualConnectBtn = std::make_unique<UIBase::Base02Button>(
            UIBase::CreateBase02ActionButton(snap, std::move(connOpts)));
        manualConnectBtn->Root().VerticalAlignment(VerticalAlignment::Bottom);
        manualConnectBtn->Root().Margin(UIThemeWin::ToThickness(0.0, 0.0, 0.0, 22.0));
        Grid::SetColumn(manualConnectBtn->Root(), 1);
        manualRow.Children().Append(manualConnectBtn->Root());
        discoveryBody.Children().Append(manualRow);

        manualStatusText = TextBlock();
        manualStatusText.TextWrapping(TextWrapping::Wrap);
        manualStatusText.Visibility(Visibility::Collapsed);
        discoveryBody.Children().Append(manualStatusText);

        UIBase::Base01GroupOptions discGrpOpts{};
        discGrpOpts.title = L"\u5C40\u57DF\u7F51\u53D1\u73B0\u4E0E\u624B\u52A8\u8FDE\u63A5"; // 局域网发现与手动连接
        discGrpOpts.subtitle = L"\u53D1\u73B0\u540C\u5C40\u57DF\u7F51\u5185\u7684 MiDisplay \u4E3B\u673A\uFF0C\u6216\u901A\u8FC7 IPv4/IPv6 \u76F4\u8FDE";
        discGrpOpts.trailingAction = scanBtn->Root();
        manualGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, discoveryBody, std::move(discGrpOpts)));

        discoveryHost = Border();
        discoveryHost.Child(manualGroup->Root());
        root.Children().Append(discoveryHost);

        firewallHost = Border();
        root.Children().Append(firewallHost);

        sharedDisplayHost = Border();
        root.Children().Append(sharedDisplayHost);
    }

    void UpdateManualStatusText()
    {
        if (!manualStatusText) return;
        auto const& snap = themeRuntime.Snapshot();
        double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
            ? snap.environment.fontScale : 1.0;
        UIThemeWin::ApplyFontSpec(manualStatusText, snap.tokens.typeCaption, scale);
        manualStatusText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        manualStatusText.Text(winrt::hstring(manualFeedback));
        manualStatusText.Visibility(manualFeedback.empty() ? Visibility::Collapsed : Visibility::Visible);
    }

    void StopTrustExpiryTimer()
    {
        try
        {
            if (trustExpiryTimer)
            {
                trustExpiryTimer.Stop();
                if (trustExpiryTimerToken.value)
                {
                    trustExpiryTimer.Tick(trustExpiryTimerToken);
                    trustExpiryTimerToken = {};
                }
                trustExpiryTimer = nullptr;
            }
        }
        catch (...) {}
    }

    void ArmTrustExpiryTimer(int64_t nowMs)
    {
        StopTrustExpiryTimer();
        if (!pendingTrust.hasRequest || !pendingTrust.CanApprove(nowMs))
        {
            return;
        }
        int64_t const remainingMs = (std::max)(int64_t{ 0 }, pendingTrust.expiresAtMs - nowMs);
        try
        {
            auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
            if (!dq) return;
            trustExpiryTimer = dq.CreateTimer();
            trustExpiryTimer.IsRepeating(false);
            trustExpiryTimer.Interval(std::chrono::milliseconds(remainingMs + 50));
            trustExpiryTimerToken = trustExpiryTimer.Tick(
                [this, alive = aliveFlag](auto const&, auto const&) {
                    if (!alive || !*alive) return;
                    StopTrustExpiryTimer();
                    RebuildSections(true);
                });
            trustExpiryTimer.Start();
        }
        catch (...) {}
    }

    void SyncPendingTrustTracker()
    {
        if (!state.hasPendingTrust)
        {
            StopTrustExpiryTimer();
            pendingTrust = {};
            trackedPendingHostId.clear();
            return;
        }
        int64_t const nowMs = SteadyNowMs();
        std::wstring const incomingId = P4::Detail::Utf8BufferToWide(state.pendingTrustHostId);
        int64_t const externalReceivedAtMs = callbacks.getPendingTrustReceivedAtMs
            ? callbacks.getPendingTrustReceivedAtMs()
            : 0;
        int64_t const effectiveReceivedAtMs = externalReceivedAtMs > 0 ? externalReceivedAtMs : nowMs;
        bool const changed = !pendingTrust.hasRequest
            || incomingId != trackedPendingHostId
            || (externalReceivedAtMs > 0 && pendingTrust.receivedAtMs != externalReceivedAtMs);
        if (changed)
        {
            trackedPendingHostId = incomingId;
            pendingTrust = P4::PendingTrustRequestModel::FromSnapshot(state, effectiveReceivedAtMs);
            ArmTrustExpiryTimer(nowMs);
        }
        else if (pendingTrust.IsExpired(nowMs))
        {
            StopTrustExpiryTimer();
        }
    }

    void SyncFirewallAndRelayTransientFlags()
    {
        if (wasFirewallBusy && !state.kvmFirewallBusy)
        {
            firewallActionFailed = !state.kvmFirewallAllowed;
        }
        else if (state.kvmFirewallAllowed)
        {
            firewallActionFailed = false;
        }
        wasFirewallBusy = state.kvmFirewallBusy;

        std::wstring const relayMsg = UITransition::Text(state.relayStatusMessage);
        if (RelayMessageIndicatesFailure(relayMsg))
        {
            isPullingBack = false;
            pullBackFailed = true;
        }
        else if (isPullingBack && !state.canRelayPullBackToLocal)
        {
            isPullingBack = false;
            pullBackFailed = false;
        }
        else if (relayMsg.empty() || !state.canRelayPullBackToLocal)
        {
            pullBackFailed = false;
        }
    }

    void RebuildSections(bool force)
    {
        SyncPendingTrustTracker();
        SyncFirewallAndRelayTransientFlags();

        auto const& snap = themeRuntime.Snapshot();
        auto const dir = P4::ProjectPeerDirectory(state);
        auto const relay = P4::ProjectSharedDisplayRelay(state, isPullingBack, pullBackFailed);
        auto const fwState = P4::ProjectFirewallAccessState(state, firewallActionFailed);
        int64_t const nowMs = SteadyNowMs();

        // Update scan button busy state
        if (scanBtn)
        {
            scanBtn->SetBusy(dir.isScanning);
            scanBtn->SetLabel(dir.isScanning
                ? L"\u626B\u63CF\u4E2D\u2026"
                : L"\u626B\u63CF\u5C40\u57DF\u7F51\u8BBE\u5907");
        }

        // Check if active peer disappeared while unpair confirmation was open
        if (confirmKind == ActiveConfirmKind::UnpairActive && dir.ActivePeer() == nullptr)
        {
            confirmKind = ActiveConfirmKind::None;
            confirmSlotIndex = -1;
        }
        SyncConfirmSafePoint();

        // Build per-section signatures
        std::wstring const seqStr = std::to_wstring(snap.sequence);
        std::wstring const trustSig = seqStr
            + L"|" + (pendingTrust.hasRequest ? L"1" : L"0")
            + L"|" + pendingTrust.hostId + L"|" + pendingTrust.hostName + L"|" + pendingTrust.os + L"|" + pendingTrust.ip
            + L"|" + (pendingTrust.CanApprove(nowMs) ? L"1" : L"0");

        std::wstring activeSig = seqStr
            + L"|" + std::to_wstring(static_cast<int>(confirmKind))
            + L"|" + dir.errorMessage;
        if (auto const* ap = dir.ActivePeer())
        {
            activeSig += L"|1|" + ap->hostId + L"|" + ap->hostName + L"|" + ap->os
                + L"|" + std::to_wstring(static_cast<int>(ap->state))
                + L"|" + ap->activeIp + L"|" + ap->localTransportLabel + L"|" + ap->remoteTransportLabel
                + L"|" + (ap->rttMs.has_value() ? std::to_wstring(*ap->rttMs) : L"n")
                + L"|" + (ap->mousePollingRateHz.has_value() ? std::to_wstring(*ap->mousePollingRateHz) : L"n")
                + L"|" + (ap->isHighLatencyWarning ? L"1" : L"0")
                + L"|" + (ap->activeAgentSession.has_value() ? ap->activeAgentSession->sessionId : L"");
        }
        else
        {
            activeSig += L"|0";
        }

        auto const historyPeers = dir.TrustedHistoryPeers();
        std::wstring historySig = seqStr
            + L"|" + std::to_wstring(static_cast<int>(confirmKind))
            + L"|" + std::to_wstring(confirmSlotIndex)
            + L"|" + switchNoticeText;
        for (auto const& hp : historyPeers)
        {
            historySig += L"#" + hp.hostId + L":" + hp.hostName + L":" + hp.os + L":" + hp.activeIp
                + L":" + std::to_wstring(hp.trustedSlotIndex);
        }

        auto const discoveredPeers = dir.DiscoveredPeers();
        std::wstring discSig = seqStr + L"|" + (dir.isScanning ? L"1" : L"0");
        for (auto const& dp : discoveredPeers)
        {
            discSig += L"#" + dp.hostId + L":" + dp.hostName + L":" + dp.os + L":" + dp.activeIp
                + L":" + std::to_wstring(dp.discoveredIndex)
                + L":" + (dp.rttMs.has_value() ? std::to_wstring(*dp.rttMs) : L"n");
        }

        std::wstring const fwSig = seqStr + L"|" + std::to_wstring(static_cast<int>(fwState));

        std::wstring relaySig = seqStr
            + L"|" + std::to_wstring(static_cast<int>(relay.ownership))
            + L"|" + (relay.canRelayPullBackToLocal ? L"1" : L"0")
            + L"|" + relay.monitorName + L"|" + relay.statusMessage;
        for (auto const& d : relay.displays)
        {
            relaySig += L"#" + d.stableKey + L":" + d.name + L":" + std::to_wstring(static_cast<int>(d.yieldState));
        }

        bool const anyChanged = force
            || trustSig != lastTrustSig
            || activeSig != lastActiveSig
            || historySig != lastHistorySig
            || discSig != lastDiscoveredSig
            || fwSig != lastFirewallSig
            || relaySig != lastRelaySig;

        if (!anyChanged) return;

        lastTrustSig = trustSig;
        lastActiveSig = activeSig;
        lastHistorySig = historySig;
        lastDiscoveredSig = discSig;
        lastFirewallSig = fwSig;
        lastRelaySig = relaySig;

        // Detach old dynamic subtrees before clearing owned handles
        trustBannerHost.Child(nullptr);
        activePeerHost.Child(nullptr);
        trustedHistoryHost.Child(nullptr);
        discoveredListHost.Children().Clear();
        firewallHost.Child(nullptr);
        sharedDisplayHost.Child(nullptr);

        groups.clear();
        buttons.clear();
        rows.clear();
        readouts.clear();
        notices.clear();
        extraTexts.clear();

        double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
            ? snap.environment.fontScale : 1.0;

        // =====================================================================
        // 1. Top Inbound Connection Request Banner (N02 / Peer-02)
        // =====================================================================
        if (pendingTrust.hasRequest)
        {
            bool const canApprove = pendingTrust.CanApprove(nowMs);
            StackPanel trustBody;
            trustBody.Orientation(Orientation::Vertical);
            trustBody.Spacing(10.0);

            std::wstring const requesterTitle = pendingTrust.hostName.empty()
                ? pendingTrust.hostId
                : pendingTrust.hostName;
            std::wstring detail = FormatOsLabel(pendingTrust.os);
            if (!pendingTrust.ip.empty())
            {
                detail += L" \u00B7 " + pendingTrust.ip;
            }
            if (!canApprove)
            {
                detail += L" \u00B7 \u8BF7\u6C42\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u8BA9\u5BF9\u7AEF\u91CD\u65B0\u53D1\u8D77\u8FDE\u63A5"; // 请求已过期，请让对端重新发起连接
            }

            UIBase::Base10NoticeOptions trustNotice{};
            trustNotice.kind = canApprove
                ? UIBase::Base10NoticeKind::Restricted
                : UIBase::Base10NoticeKind::Offline;
            trustNotice.title = L"\u6536\u5230\u6765\u81EA " + requesterTitle + L" \u7684\u534F\u540C\u8FDE\u63A5\u8BF7\u6C42";
            trustNotice.reason = detail + L"\u3002\u79BB\u5F00\u9875\u9762\u6216\u5173\u95ED\u7A97\u53E3\u4E0D\u4F1A\u4EE3\u4E3A\u540C\u610F\u3002";
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(trustNotice)));
            trustBody.Children().Append(notices.back().Root());

            StackPanel actionRow;
            actionRow.Orientation(Orientation::Horizontal);
            actionRow.Spacing(8.0);

            UIBase::Base02ButtonOptions approveOpts{};
            approveOpts.label = L"\u5141\u8BB8\u8FDE\u63A5"; // 允许连接
            approveOpts.variant = UIBase::Base02Variant::Prominent;
            approveOpts.enabled = canApprove;
            approveOpts.minHeight = 32.0;
            approveOpts.accessibleName = L"\u5141\u8BB8\u8BE5\u4E3B\u673A\u534F\u540C\u8FDE\u63A5";
            approveOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (pendingTrust.RequestApprove(SteadyNowMs()) == P4::TrustDecisionAction::Approve)
                {
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::PeerRespondTrust, 1);
                    }
                }
                else
                {
                    RebuildSections(true);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(approveOpts)));
            actionRow.Children().Append(buttons.back().Root());

            UIBase::Base02ButtonOptions rejectOpts{};
            rejectOpts.label = L"\u62D2\u7EDD"; // 拒绝
            rejectOpts.variant = UIBase::Base02Variant::Destructive;
            rejectOpts.minHeight = 32.0;
            rejectOpts.accessibleName = L"\u62D2\u7EDD\u8BE5\u4E3B\u673A\u8FDE\u63A5\u8BF7\u6C42";
            rejectOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (pendingTrust.RequestReject() == P4::TrustDecisionAction::Reject && callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::PeerRespondTrust, 0);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(rejectOpts)));
            actionRow.Children().Append(buttons.back().Root());

            trustBody.Children().Append(actionRow);

            UIBase::Base01GroupOptions trustGrpOpts{};
            trustGrpOpts.title = L"\u5F85\u5BA1\u6279\u5165\u7AD9\u8FDE\u63A5\u8BF7\u6C42"; // 待审批入站连接请求
            groups.push_back(UIBase::CreateBase01Group(snap, trustBody, std::move(trustGrpOpts)));
            trustBannerHost.Child(groups.back().Root());
            trustBannerHost.Visibility(Visibility::Visible);
        }
        else
        {
            trustBannerHost.Visibility(Visibility::Collapsed);
        }

        // =====================================================================
        // 2. Active Peer Connection Card (N03 / Peer-02 / D14)
        // =====================================================================
        {
            StackPanel activeBody;
            activeBody.Orientation(Orientation::Vertical);
            activeBody.Spacing(10.0);

            if (!dir.errorMessage.empty())
            {
                UIBase::Base10NoticeOptions errNotice{};
                errNotice.kind = UIBase::Base10NoticeKind::Recoverable;
                errNotice.title = L"\u8FDE\u63A5\u5F02\u5E38"; // 连接异常
                errNotice.reason = dir.errorMessage;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(errNotice)));
                activeBody.Children().Append(notices.back().Root());
            }

            if (auto const* activePeer = dir.ActivePeer())
            {
                Grid topGrid;
                AddCol(topGrid, GridUnitType::Star, 1.0);
                AddCol(topGrid, GridUnitType::Star, 1.0);
                topGrid.ColumnSpacing(12.0);

                std::wstring const peerTitle = activePeer->hostName.empty()
                    ? activePeer->hostId
                    : activePeer->hostName;
                std::wstring metaLine = FormatOsLabel(activePeer->os);
                if (!activePeer->activeIp.empty())
                {
                    metaLine += L" \u00B7 " + activePeer->activeIp;
                }
                std::wstring const transportPair = P4::Detail::FormatTransportPairLabel(
                    state.peerLocalTransport, state.peerRemoteTransport, activePeer->isLinkLocal);
                if (!transportPair.empty())
                {
                    metaLine += L" \u00B7 " + transportPair;
                }

                UIBase::Base09ReadoutOptions statusReadout{};
                statusReadout.label = peerTitle.empty() ? L"\u5BF9\u7AEF\u4E3B\u673A" : peerTitle;
                statusReadout.value = PeerStateLabel(activePeer->state);
                statusReadout.reason = metaLine;
                statusReadout.tone = PeerStateTone(activePeer->state);
                readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(statusReadout)));
                Grid::SetColumn(readouts.back().Root(), 0);
                topGrid.Children().Append(readouts.back().Root());

                UIBase::Base09ReadoutOptions linkReadout{};
                linkReadout.label = L"\u94FE\u8DEF\u5EF6\u8FDF"; // 链路延迟
                if (activePeer->rttMs.has_value())
                {
                    linkReadout.value = std::to_wstring(*activePeer->rttMs);
                    linkReadout.unit = L"ms";
                    linkReadout.tone = activePeer->isHighLatencyWarning
                        ? UITheme::SemanticTone::Warning
                        : UITheme::SemanticTone::Positive;
                }
                else
                {
                    linkReadout.credibility = UIBase::Base09Credibility::Unknown;
                }
                if (activePeer->mousePollingRateHz.has_value())
                {
                    // Retain subtle mouse polling rate readout per P4b spec
                    linkReadout.reason = L"\u9F20\u6807\u56DE\u62A5\u7387 "
                        + std::to_wstring(*activePeer->mousePollingRateHz) + L" Hz";
                }
                readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(linkReadout)));
                Grid::SetColumn(readouts.back().Root(), 1);
                topGrid.Children().Append(readouts.back().Root());

                activeBody.Children().Append(topGrid);

                if (activePeer->isHighLatencyWarning)
                {
                    UIBase::Base10NoticeOptions latNotice{};
                    latNotice.kind = UIBase::Base10NoticeKind::Offline;
                    latNotice.title = L"\u5F53\u524D\u94FE\u8DEF\u5EF6\u8FDF\u504F\u9AD8\u6216\u5B58\u5728\u6709\u7EBF/\u65E0\u7EBF\u6DF7\u8FDE";
                    latNotice.reason = L"\u5EFA\u8BAE\u53CC\u7AEF\u4F7F\u7528\u6709\u7EBF\u4EE5\u592A\u7F51\u6216 5GHz/6GHz \u540C\u9891\u6BB5\u4EE5\u83B7\u5F97\u66F4\u7A33\u5B9A\u7684\u8DE8\u5C4F\u952E\u9F20\u4E0E\u4F20\u8F93\u4F53\u9A8C\u3002";
                    notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(latNotice)));
                    activeBody.Children().Append(notices.back().Root());
                }

                // D14: Render activeAgentSession slot ONLY when present and non-empty
                if (activePeer->activeAgentSession.has_value() && !activePeer->activeAgentSession->IsEmpty())
                {
                    auto const& ag = *activePeer->activeAgentSession;
                    UIBase::Base09ReadoutOptions agReadout{};
                    agReadout.label = L"\u6D3B\u52A8\u4EE3\u7406\u4F1A\u8BDD";
                    agReadout.value = ag.agentLabel.empty() ? ag.sessionId : ag.agentLabel;
                    agReadout.reason = ag.stateLabel;
                    agReadout.tone = UITheme::SemanticTone::Positive;
                    readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(agReadout)));
                    activeBody.Children().Append(readouts.back().Root());
                }

                // PeerUnpair explicit warning & confirmation (strictly never disguised as temp pause)
                if (confirmKind == ActiveConfirmKind::UnpairActive)
                {
                    StackPanel confirmBox;
                    confirmBox.Orientation(Orientation::Vertical);
                    confirmBox.Spacing(8.0);

                    UIBase::Base10NoticeOptions warnOpts{};
                    warnOpts.kind = UIBase::Base10NoticeKind::Recoverable;
                    warnOpts.title = confirmPrompt.title;
                    warnOpts.reason = confirmPrompt.message;
                    notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(warnOpts)));
                    confirmBox.Children().Append(notices.back().Root());

                    StackPanel btnRow;
                    btnRow.Orientation(Orientation::Horizontal);
                    btnRow.Spacing(8.0);

                    UIBase::Base02ButtonOptions okOpts{};
                    okOpts.label = confirmPrompt.confirmButtonLabel;
                    okOpts.variant = UIBase::Base02Variant::Destructive;
                    okOpts.minHeight = 32.0;
                    okOpts.accessibleName = confirmPrompt.confirmButtonLabel;
                    okOpts.onClick = [this, alive = aliveFlag] {
                        if (!alive || !*alive) return;
                        confirmKind = ActiveConfirmKind::None;
                        confirmSlotIndex = -1;
                        if (callbacks.postCommand)
                        {
                            callbacks.postCommand(TP::Command::PeerUnpair, 0);
                        }
                        RebuildSections(true);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(okOpts)));
                    btnRow.Children().Append(buttons.back().Root());

                    UIBase::Base02ButtonOptions cancelOpts{};
                    cancelOpts.label = confirmPrompt.cancelButtonLabel;
                    cancelOpts.variant = UIBase::Base02Variant::Outlined;
                    cancelOpts.minHeight = 32.0;
                    cancelOpts.accessibleName = L"\u53D6\u6D88\u89E3\u7ED1";
                    cancelOpts.onClick = [this, alive = aliveFlag] {
                        if (!alive || !*alive) return;
                        confirmKind = ActiveConfirmKind::None;
                        confirmSlotIndex = -1;
                        RebuildSections(true);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(cancelOpts)));
                    btnRow.Children().Append(buttons.back().Root());

                    confirmBox.Children().Append(btnRow);
                    activeBody.Children().Append(confirmBox);
                }
                else
                {
                    std::wstring const capturedName = peerTitle;
                    UIBase::Base02ButtonOptions unpairBtn{};
                    unpairBtn.label = L"\u89E3\u7ED1\u5E76\u65AD\u5F00"; // 解绑并断开
                    unpairBtn.variant = UIBase::Base02Variant::Destructive;
                    unpairBtn.minHeight = 32.0;
                    unpairBtn.accessibleName = L"\u89E3\u7ED1\u5E76\u65AD\u5F00\u5F53\u524D\u5BF9\u7AEF\u4E3B\u673A";
                    unpairBtn.onClick = [this, alive = aliveFlag, capturedName] {
                        if (!alive || !*alive) return;
                        confirmKind = ActiveConfirmKind::UnpairActive;
                        confirmSlotIndex = -1;
                        confirmPrompt = P4::BuildUnpairWarningPrompt(capturedName);
                        RebuildSections(true);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(unpairBtn)));
                    activeBody.Children().Append(buttons.back().Root());
                }
            }
            else
            {
                UIBase::Base10NoticeOptions emptyPeer{};
                emptyPeer.kind = UIBase::Base10NoticeKind::Empty;
                emptyPeer.title = L"\u5F53\u524D\u4E3A\u5355\u673A\u6A21\u5F0F"; // 当前为单机模式
                emptyPeer.reason = L"\u672A\u8FDE\u63A5\u534F\u540C\u4E3B\u673A\u3002\u53EF\u5728\u4E0B\u65B9\u4ECE\u5386\u53F2\u4FE1\u4EFB\u5217\u8868\u5207\u6362\u3001\u626B\u63CF\u5C40\u57DF\u7F51\u6216\u624B\u52A8\u8F93\u5165 IP \u5EFA\u7ACB\u8FDE\u63A5\u3002";
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(emptyPeer)));
                activeBody.Children().Append(notices.back().Root());
            }

            std::wstring localSub = dir.localHostName.empty()
                ? std::wstring(L"\u7BA1\u7406\u5F53\u524D\u6D3B\u52A8\u5BF9\u7AEF\u8FDE\u63A5\u4E0E\u94FE\u8DEF\u8D28\u91CF")
                : (L"\u672C\u673A\uFF1A" + dir.localHostName);
            UIBase::Base01GroupOptions activeGrpOpts{};
            activeGrpOpts.title = L"\u5F53\u524D\u6D3B\u52A8\u8FDE\u63A5"; // 当前活动连接
            activeGrpOpts.subtitle = localSub;
            groups.push_back(UIBase::CreateBase01Group(snap, activeBody, std::move(activeGrpOpts)));
            activePeerHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 3. Historical Trusted Host Slots (N04 / Peer-02)
        // =====================================================================
        {
            StackPanel historyBody;
            historyBody.Orientation(Orientation::Vertical);
            historyBody.Spacing(8.0);

            if (!switchNoticeText.empty())
            {
                UIBase::Base10NoticeOptions swNotice{};
                swNotice.kind = UIBase::Base10NoticeKind::Offline;
                swNotice.title = L"\u5DF2\u53D1\u8D77\u4FE1\u4EFB\u4E3B\u673A\u5207\u6362"; // 已发起信任主机切换
                swNotice.reason = switchNoticeText;
                swNotice.actionLabel = L"\u77E5\u9053\u4E86";
                swNotice.onAction = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    switchNoticeText.clear();
                    RebuildSections(true);
                };
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(swNotice)));
                historyBody.Children().Append(notices.back().Root());
            }

            if (confirmKind == ActiveConfirmKind::RemoveTrustedSlot && confirmSlotIndex >= 0)
            {
                StackPanel removeConfirmBox;
                removeConfirmBox.Orientation(Orientation::Vertical);
                removeConfirmBox.Spacing(8.0);

                UIBase::Base10NoticeOptions rmNotice{};
                rmNotice.kind = UIBase::Base10NoticeKind::Recoverable;
                rmNotice.title = confirmPrompt.title;
                rmNotice.reason = confirmPrompt.message;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(rmNotice)));
                removeConfirmBox.Children().Append(notices.back().Root());

                StackPanel rmBtnRow;
                rmBtnRow.Orientation(Orientation::Horizontal);
                rmBtnRow.Spacing(8.0);

                int const slotToRemove = confirmSlotIndex;
                UIBase::Base02ButtonOptions rmOk{};
                rmOk.label = confirmPrompt.confirmButtonLabel;
                rmOk.variant = UIBase::Base02Variant::Destructive;
                rmOk.minHeight = 30.0;
                rmOk.onClick = [this, alive = aliveFlag, slotToRemove] {
                    if (!alive || !*alive) return;
                    confirmKind = ActiveConfirmKind::None;
                    confirmSlotIndex = -1;
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::PeerRemoveTrustedSlot, slotToRemove);
                    }
                    RebuildSections(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(rmOk)));
                rmBtnRow.Children().Append(buttons.back().Root());

                UIBase::Base02ButtonOptions rmCancel{};
                rmCancel.label = confirmPrompt.cancelButtonLabel;
                rmCancel.variant = UIBase::Base02Variant::Outlined;
                rmCancel.minHeight = 30.0;
                rmCancel.onClick = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    confirmKind = ActiveConfirmKind::None;
                    confirmSlotIndex = -1;
                    RebuildSections(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(rmCancel)));
                rmBtnRow.Children().Append(buttons.back().Root());

                removeConfirmBox.Children().Append(rmBtnRow);
                historyBody.Children().Append(removeConfirmBox);
            }

            for (size_t i = 0; i < historyPeers.size(); ++i)
            {
                auto const& peer = historyPeers[i];
                std::wstring const displayName = peer.hostName.empty() ? peer.hostId : peer.hostName;
                std::wstring summary = FormatOsLabel(peer.os);
                if (!peer.activeIp.empty()) summary += L" \u00B7 " + peer.activeIp;

                StackPanel trailing;
                trailing.Orientation(Orientation::Horizontal);
                trailing.Spacing(6.0);

                int const slotIdx = peer.trustedSlotIndex;
                UIBase::Base02ButtonOptions swBtn{};
                swBtn.label = L"\u5207\u6362\u8FDE\u63A5"; // 切换连接
                swBtn.variant = UIBase::Base02Variant::Standard;
                swBtn.minHeight = 30.0;
                swBtn.accessibleName = L"\u5207\u6362\u8FDE\u63A5\u81F3 " + displayName;
                swBtn.onClick = [this, alive = aliveFlag, slotIdx, displayName] {
                    if (!alive || !*alive) return;
                    confirmKind = ActiveConfirmKind::None;
                    confirmSlotIndex = -1;
                    switchNoticeText = P4::BuildSwitchTrustedSlotNotice(displayName);
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::PeerSwitchTrustedSlot, slotIdx);
                    }
                    RebuildSections(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(swBtn)));
                trailing.Children().Append(buttons.back().Root());

                std::wstring const capturedId = peer.hostId;
                UIBase::Base02ButtonOptions rmBtn{};
                rmBtn.label = L"\u79FB\u9664\u4FE1\u4EFB"; // 移除信任
                rmBtn.variant = UIBase::Base02Variant::Outlined;
                rmBtn.minHeight = 30.0;
                rmBtn.accessibleName = L"\u79FB\u9664\u4FE1\u4EFB\u8BBE\u5907 " + displayName;
                rmBtn.onClick = [this, alive = aliveFlag, slotIdx, displayName, capturedId] {
                    if (!alive || !*alive) return;
                    confirmKind = ActiveConfirmKind::RemoveTrustedSlot;
                    confirmSlotIndex = slotIdx;
                    confirmPrompt = P4::BuildRemoveTrustedSlotPrompt(displayName, capturedId);
                    RebuildSections(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(rmBtn)));
                trailing.Children().Append(buttons.back().Root());

                UIBase::Base03RowOptions rowOpts{};
                rowOpts.title = displayName;
                rowOpts.summary = summary;
                rowOpts.iconGlyph = L"\uE703";
                rowOpts.mode = UIBase::Base03Mode::ReadOnly;
                rowOpts.showSeparator = (i + 1 < historyPeers.size());
                rowOpts.trailingControl = trailing;
                rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
                historyBody.Children().Append(rows.back().Root());
            }

            UIBase::Base01GroupOptions histGrpOpts{};
            histGrpOpts.title = L"\u5386\u53F2\u4FE1\u4EFB\u4E3B\u673A"; // 历史信任主机
            histGrpOpts.subtitle = L"\u5DF2\u81EA\u52A8\u8FC7\u6EE4\u5F53\u524D\u6D3B\u52A8\u5BF9\u7AEF\uFF1B\u5207\u6362\u5C06\u4E2D\u6B62\u65E7\u4E3B\u673A\u5728\u9014\u4F20\u8F93\u4E0E\u952E\u9F20\u72B6\u6001";
            histGrpOpts.isEmpty = historyPeers.empty() && switchNoticeText.empty()
                && confirmKind != ActiveConfirmKind::RemoveTrustedSlot;
            histGrpOpts.emptyText = L"\u6682\u65E0\u5176\u4ED6\u5386\u53F2\u4FE1\u4EFB\u4E3B\u673A\u69FD\u4F4D\u3002";
            groups.push_back(UIBase::CreateBase01Group(snap, historyBody, std::move(histGrpOpts)));
            trustedHistoryHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 4. Discovered LAN Hosts List (inside persistent Discovery card)
        // =====================================================================
        if (discoveredPeers.empty())
        {
            TextBlock hint;
            hint.Text(dir.isScanning
                ? L"\u6B63\u5728\u626B\u63CF\u5C40\u57DF\u7F51\u5185\u53EF\u7528\u4E3B\u673A\u2026"
                : L"\u6682\u672A\u53D1\u73B0\u5176\u4ED6\u5C40\u57DF\u7F51\u4E3B\u673A\uFF0C\u53EF\u70B9\u51FB\u626B\u63CF\u6216\u5728\u4E0B\u65B9\u624B\u52A8\u8F93\u5165 IP\u3002");
            hint.TextWrapping(TextWrapping::Wrap);
            UIThemeWin::ApplyFontSpec(hint, snap.tokens.typeCaption, scale);
            hint.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
            extraTexts.push_back(hint);
            discoveredListHost.Children().Append(hint);
        }
        else
        {
            for (size_t i = 0; i < discoveredPeers.size(); ++i)
            {
                auto const& dp = discoveredPeers[i];
                std::wstring const title = dp.hostName.empty() ? dp.activeIp : dp.hostName;
                std::wstring sub = FormatOsLabel(dp.os);
                if (!dp.activeIp.empty()) sub += L" \u00B7 " + dp.activeIp;
                if (dp.isWired) sub += L" \u00B7 \u6709\u7EBF";
                if (dp.rttMs.has_value()) sub += L" \u00B7 " + std::to_wstring(*dp.rttMs) + L" ms";

                int const discIdx = dp.discoveredIndex;
                UIBase::Base02ButtonOptions connectDiscBtn{};
                connectDiscBtn.label = L"\u8FDE\u63A5";
                connectDiscBtn.variant = UIBase::Base02Variant::Standard;
                connectDiscBtn.minHeight = 30.0;
                connectDiscBtn.accessibleName = L"\u8FDE\u63A5\u53D1\u73B0\u7684\u4E3B\u673A " + title;
                connectDiscBtn.onClick = [this, alive = aliveFlag, discIdx] {
                    if (!alive || !*alive) return;
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::PeerConnectDiscovered, discIdx);
                    }
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(connectDiscBtn)));

                UIBase::Base03RowOptions rowOpts{};
                rowOpts.title = title;
                rowOpts.summary = sub;
                rowOpts.iconGlyph = L"\uE774";
                rowOpts.mode = UIBase::Base03Mode::ReadOnly;
                rowOpts.showSeparator = (i + 1 < discoveredPeers.size());
                rowOpts.trailingControl = buttons.back().Root();
                rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
                discoveredListHost.Children().Append(rows.back().Root());
            }
        }

        // =====================================================================
        // 5. Windows Firewall Collaborative Port Access (N08 / Peer-01)
        // =====================================================================
        {
            StackPanel fwBody;
            fwBody.Orientation(Orientation::Vertical);
            fwBody.Spacing(10.0);

            std::wstring fwVal;
            std::wstring fwReason = L"\u534F\u540C\u7AEF\u53E3\uFF1A" + P4::DescribeFirewallPorts();
            UITheme::SemanticTone fwTone = UITheme::SemanticTone::Neutral;
            bool btnEnabled = true;
            bool btnBusy = false;
            std::wstring btnLabel = L"\u653E\u884C\u9632\u706B\u5899\u7AEF\u53E3"; // 放行防火墙端口

            switch (fwState)
            {
            case P4::FirewallAccessState::Allowed:
                fwVal = L"\u5DF2\u653E\u884C"; // 已放行
                fwTone = UITheme::SemanticTone::Positive;
                btnLabel = L"\u91CD\u65B0\u6821\u9A8C\u89C4\u5219"; // 重新校验规则
                break;
            case P4::FirewallAccessState::Busy:
                fwVal = L"\u5904\u7406\u4E2D"; // 处理中
                fwTone = UITheme::SemanticTone::Warning;
                btnEnabled = false;
                btnBusy = true;
                btnLabel = L"\u6B63\u5728\u914D\u7F6E\u2026";
                break;
            case P4::FirewallAccessState::Failed:
                fwVal = L"\u653E\u884C\u5931\u8D25"; // 放行失败
                fwReason += L" \u00B7 \u8BF7\u786E\u8BA4 UAC \u6388\u6743\u540E\u91CD\u8BD5";
                fwTone = UITheme::SemanticTone::Error;
                btnLabel = L"\u91CD\u8BD5\u653E\u884C"; // 重试放行
                break;
            case P4::FirewallAccessState::NotAllowed:
            default:
                fwVal = L"\u672A\u6388\u6743"; // 未授权
                fwTone = UITheme::SemanticTone::Warning;
                break;
            }

            UIBase::Base09ReadoutOptions fwReadout{};
            fwReadout.label = L"Windows Defender \u9632\u706B\u5899";
            fwReadout.value = fwVal;
            fwReadout.reason = fwReason;
            fwReadout.tone = fwTone;
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(fwReadout)));

            UIBase::Base02ButtonOptions fwBtn{};
            fwBtn.label = btnLabel;
            fwBtn.variant = (fwState == P4::FirewallAccessState::Allowed)
                ? UIBase::Base02Variant::Outlined
                : UIBase::Base02Variant::Prominent;
            fwBtn.enabled = btnEnabled;
            fwBtn.busy = btnBusy;
            fwBtn.minHeight = 32.0;
            fwBtn.accessibleName = L"\u653E\u884C Windows \u9632\u706B\u5899\u534F\u540C\u7AEF\u53E3";
            fwBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                firewallActionFailed = false;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::AllowFirewallRules, 0);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(fwBtn)));

            UIBase::Base03RowOptions fwRow{};
            fwRow.title = L"\u5C40\u57DF\u7F51\u534F\u540C\u7AEF\u53E3\u653E\u884C"; // 局域网协同端口放行
            fwRow.summary = L"\u901A\u8FC7\u6258\u76D8\u539F\u751F COM \u63A5\u53E3\u6DFB\u52A0\u5165\u7AD9\u89C4\u5219\uFF0C\u4E0D\u8C03\u7528\u5916\u90E8\u811A\u672C";
            fwRow.iconGlyph = L"\uE83D";
            fwRow.mode = UIBase::Base03Mode::ReadOnly;
            fwRow.trailingControl = buttons.back().Root();
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(fwRow)));

            fwBody.Children().Append(readouts.back().Root());
            fwBody.Children().Append(rows.back().Root());

            UIBase::Base01GroupOptions fwGrpOpts{};
            fwGrpOpts.title = L"Windows \u9632\u706B\u5899\u6743\u9650"; // Windows 防火墙权限
            groups.push_back(UIBase::CreateBase01Group(snap, fwBody, std::move(fwGrpOpts)));
            firewallHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 6. Shared Display Ownership, Relay Pull-Back (N06/N07/Peer-03) + L09
        // =====================================================================
        {
            StackPanel relayBody;
            relayBody.Orientation(Orientation::Vertical);
            relayBody.Spacing(10.0);

            if (!relay.statusMessage.empty())
            {
                UIBase::Base10NoticeOptions statusNote{};
                statusNote.kind = (relay.ownership == P4::SharedDisplayOwnership::Failed)
                    ? UIBase::Base10NoticeKind::Recoverable
                    : UIBase::Base10NoticeKind::Offline;
                statusNote.title = relay.monitorName.empty()
                    ? std::wstring(L"\u5171\u4EAB\u663E\u793A\u5668\u4E2D\u7EE7\u72B6\u6001")
                    : relay.monitorName;
                statusNote.reason = relay.statusMessage;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(statusNote)));
                relayBody.Children().Append(notices.back().Root());
            }

            if (relay.canRelayPullBackToLocal)
            {
                UIBase::Base10NoticeOptions pullNote{};
                pullNote.kind = UIBase::Base10NoticeKind::Recoverable;
                pullNote.title = relay.monitorName.empty()
                    ? std::wstring(L"\u5171\u4EAB\u663E\u793A\u5668\u5F53\u524D\u7531\u5BF9\u7AEF\u5360\u7528")
                    : (relay.monitorName + L" \u5F53\u524D\u7531\u5BF9\u7AEF\u5360\u7528");
                pullNote.reason = L"\u53EF\u901A\u8FC7\u5BF9\u7AEF DDC \u4E2D\u7EE7\u4E00\u952E\u5207\u56DE\u672C\u673A\u8F93\u5165\u6E90\u3002";
                pullNote.actionLabel = isPullingBack ? L"\u5207\u56DE\u4E2D\u2026" : L"\u5207\u56DE\u672C\u673A";
                pullNote.onAction = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    isPullingBack = true;
                    pullBackFailed = false;
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::PeerDdcRelayBack, -1);
                    }
                    RebuildSections(true);
                };
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(pullNote)));
                relayBody.Children().Append(notices.back().Root());
            }
            else if (!relay.oneWayFallbackHint.empty())
            {
                UIBase::Base10NoticeOptions fallbackNote{};
                fallbackNote.kind = UIBase::Base10NoticeKind::Offline;
                fallbackNote.title = L"\u65E0\u8FDC\u7AEF\u4E2D\u7EE7\uFF08\u5355\u5411\u7269\u7406\u5207\u56DE\uFF09";
                fallbackNote.reason = relay.oneWayFallbackHint;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(fallbackNote)));
                relayBody.Children().Append(notices.back().Root());
            }

            if (relay.displays.empty())
            {
                TextBlock noDisp;
                noDisp.Text(L"\u5F53\u524D\u65E0\u5916\u63A5\u5171\u4EAB\u663E\u793A\u5668\u3002");
                UIThemeWin::ApplyFontSpec(noDisp, snap.tokens.typeCaption, scale);
                noDisp.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                extraTexts.push_back(noDisp);
                relayBody.Children().Append(noDisp);
            }
            else
            {
                for (size_t i = 0; i < relay.displays.size(); ++i)
                {
                    auto const& item = relay.displays[i];
                    UIBase::Base09ReadoutOptions itemReadout{};
                    itemReadout.label = L"\u5F52\u5C5E";
                    itemReadout.value = YieldStateLabel(item.yieldState);
                    itemReadout.tone = YieldStateTone(item.yieldState);
                    readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(itemReadout)));

                    UIBase::Base03RowOptions rowOpts{};
                    rowOpts.title = item.name.empty() ? L"\u5916\u63A5\u663E\u793A\u5668" : item.name;
                    rowOpts.summary = item.explanation;
                    rowOpts.iconGlyph = L"\uE7F4";
                    rowOpts.mode = UIBase::Base03Mode::ReadOnly;
                    rowOpts.showSeparator = (i + 1 < relay.displays.size());
                    rowOpts.trailingControl = readouts.back().Root();
                    rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
                    relayBody.Children().Append(rows.back().Root());
                }
            }

            // L09: Jump to Layout & Calibration preserving Peer return source
            UIBase::Base02ButtonOptions layoutBtn{};
            layoutBtn.label = L"\u524D\u5F80\u6392\u5217\u4E0E\u6821\u51C6"; // 前往排列与校准
            layoutBtn.leadingGlyph = L"\uE7FB";
            layoutBtn.variant = UIBase::Base02Variant::Outlined;
            layoutBtn.minHeight = 32.0;
            layoutBtn.accessibleName = L"\u4ECE\u8BBE\u5907\u4E0E\u8FDE\u63A5\u524D\u5F80\u6392\u5217\u4E0E\u6821\u51C6";
            layoutBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openLayoutFromPeer)
                {
                    callbacks.openLayoutFromPeer();
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(layoutBtn)));
            relayBody.Children().Append(buttons.back().Root());

            UIBase::Base01GroupOptions relayGrpOpts{};
            relayGrpOpts.title = L"\u5171\u4EAB\u663E\u793A\u5668\u5F52\u5C5E\u4E0E\u63A5\u529B\u5207\u56DE";
            relayGrpOpts.subtitle = L"\u533A\u5206\u5F02\u673A\u5360\u7528\u81EA\u52A8\u907F\u8BA9\u3001\u624B\u52A8\u8F6F\u65AD\u5F00\u4E0E\u4EAE\u5EA6\u5F52\u96F6";
            groups.push_back(UIBase::CreateBase01Group(snap, relayBody, std::move(relayGrpOpts)));
            sharedDisplayHost.Child(groups.back().Root());
        }
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (manualGroup) manualGroup->ApplySnapshot(snap);
        if (manualIpField) manualIpField->ApplySnapshot(snap);
        if (manualConnectBtn) manualConnectBtn->ApplySnapshot(snap);
        if (scanBtn) scanBtn->ApplySnapshot(snap);
        UpdateManualStatusText();
        RebuildSections(true);
    }
};

UIP4PeerPage::UIP4PeerPage(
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

UIP4PeerPage::~UIP4PeerPage()
{
    if (m_alive) *m_alive = false;
    if (m_impl)
    {
        m_impl->confirmKind = ActiveConfirmKind::None;
        m_impl->confirmSlotIndex = -1;
        m_impl->SyncConfirmSafePoint();
        m_impl->StopTrustExpiryTimer();
        (void)m_impl->pendingTrust.OnWindowOrPageDismissed();
    }
}

void UIP4PeerPage::Present(bool force)
{
    if (!m_impl) return;
    m_impl->RebuildSections(force);
}

void UIP4PeerPage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}

bool UIP4PeerPage::HasActiveConfirmation() const
{
    return m_impl && m_impl->confirmKind != ActiveConfirmKind::None;
}

void UIP4PeerPage::CancelActiveConfirmation()
{
    if (!m_impl) return;
    // Leaving page or cancelling NEVER approves pending trust requests!
    (void)m_impl->pendingTrust.OnWindowOrPageDismissed();
    if (m_impl->confirmKind != ActiveConfirmKind::None)
    {
        m_impl->confirmKind = ActiveConfirmKind::None;
        m_impl->confirmSlotIndex = -1;
        m_impl->SyncConfirmSafePoint();
        m_impl->RebuildSections(true);
    }
}
