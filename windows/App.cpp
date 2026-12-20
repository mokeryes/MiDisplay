#include "pch.h"
#include "App.h"
#include "UIThemeWinAdapter.h"
#include "ClipboardAndFileSync.h"
#include "Log.h"
#include "TrayIcon.h"

#include <algorithm>
#include <chrono>
#include <cstring>

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Xaml;
using namespace TrayProtocol;

namespace
{
    constexpr UINT kMsgThemePhasePending = WM_APP + 114;

    int64_t SteadyNowMs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::wstring BuildMonitorStableId(TrayProtocol::MonitorTabItem const& tab)
    {
        if (tab.backend == TrayProtocol::DisplayBackend::Smart)
        {
            auto const* end = std::find(std::begin(tab.id), std::end(tab.id), '\0');
            if (end != std::begin(tab.id) && end < std::end(tab.id) - 1)
            {
                std::wstring id = L"smart:";
                for (auto const* p = tab.id; p != end; ++p)
                {
                    id.push_back(static_cast<unsigned char>(*p));
                }
                return id;
            }
            return {};
        }
        auto const key = UITransition::Text(tab.stableKey);
        if (!key.empty() && key.size() < std::size(tab.stableKey) - 1)
        {
            return L"external:" + key;
        }
        return {};
    }

    std::wstring BuildBuiltinStableId(TrayProtocol::Snapshot const& snap)
    {
        if (!snap.hasBuiltinDisplay) return {};
        int const pCount = (std::max)(0, (std::min)(snap.physicalDisplayCount, TrayProtocol::MaxMonitors));
        for (int i = 0; i < pCount; ++i)
        {
            auto const& slot = snap.physicalDisplays[i];
            if (!slot.isBuiltin) continue;
            auto const key = UITransition::Text(slot.stableKey);
            if (!key.empty() && key.size() < std::size(slot.stableKey) - 1)
            {
                return L"builtin:" + key;
            }
            break;
        }
        return {};
    }
}

App::App(HWND tray) : m_tray(tray)
{
    UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& args) {
        // 这段代码运行在 XAML 的异常处理路径上，任何一次失败的 ABI 调用都会
        // 直接带走整个进程，所以整体包一层 try/catch，只记录最必要的信息。
        try
        {
            wchar_t code[16]{};
            swprintf_s(code, L"%08X", static_cast<uint32_t>(static_cast<int32_t>(args.Exception())));
            Log::Line(std::wstring(L"UnhandledException hr=0x") + code);

            BSTR description = nullptr;
            BSTR restricted = nullptr;
            BSTR capability = nullptr;
            IRestrictedErrorInfo* raw = nullptr;
            HRESULT inner = S_OK;
            if (SUCCEEDED(GetRestrictedErrorInfo(&raw)) && raw != nullptr &&
                SUCCEEDED(raw->GetErrorDetails(&description, &inner, &restricted, &capability)) &&
                description != nullptr)
            {
                Log::Line(std::wstring(L"UnhandledException detail=") + description);
            }
            SysFreeString(description);
            SysFreeString(restricted);
            SysFreeString(capability);
            if (raw != nullptr)
            {
                raw->Release();
            }

            // 尽量让当前界面继续运行。托盘与设备控制由另一进程维护。
            args.Handled(true);
        }
        catch (...)
        {
            Log::Line(L"UnhandledException handler threw");
        }
    });
}

winrt::Microsoft::UI::Xaml::Markup::IXamlType App::GetXamlType(winrt::Windows::UI::Xaml::Interop::TypeName const& type)
{
    return m_metadataProvider.GetXamlType(type);
}

winrt::Microsoft::UI::Xaml::Markup::IXamlType App::GetXamlType(winrt::hstring const& name)
{
    return m_metadataProvider.GetXamlType(name);
}

winrt::com_array<winrt::Microsoft::UI::Xaml::Markup::XmlnsDefinition> App::GetXmlnsDefinitions()
{
    return m_metadataProvider.GetXmlnsDefinitions();
}

bool App::IsP3ShellActive() const noexcept
{
    return m_policy.enabled
        && m_policy.Permits(UITransition::Page::Home, kP3InstalledBatchesMask);
}

void App::OnLaunched(LaunchActivatedEventArgs const&)
{
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MiDisplayUiMessages";
    wc.lpfnWndProc = &App::MessageProc;
    if (!RegisterClassW(&wc)) throw_last_error();
    m_endpoint = CreateWindowExW(0, wc.lpszClassName, nullptr, 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!m_endpoint) throw_last_error();
    m_overlayThemeSent = false;
    m_lastOverlayThemeSequence = 0;
    SetWindowLongPtrW(m_endpoint, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    Resources().MergedDictionaries().Append(Controls::XamlControlsResources());

    // 握手成功后 UI 进程常驻隐藏待命，不再设自毁定时器（彻底消除 1s Retire 销毁/冷启延迟）
    auto const reply = Request(Ready, UITransition::StartupPolicy().enabled ? UITransition::Hello : 0);
    if (!reply)
    {
        TerminateProcess(GetCurrentProcess(), ERROR_CANCELLED);
        return;
    }
    m_policy = UITransition::Decode(reply);
    if (m_policy.enabled)
    {
        m_transition = std::make_unique<UITransition::Store>(reinterpret_cast<uintptr_t>(m_endpoint));
        if (IsP3ShellActive())
        {
            RegisterP3Presenters();
            EnsureP3ThemeRuntime();
        }
    }

    // 后台低优先级预热常驻隐藏的主面板与右键浮层，保证首次点击托盘即 0ms 瞬时弹出
    DispatcherQueue::GetForCurrentThread().TryEnqueue(DispatcherQueuePriority::Low, [this] {
        try
        {
            PrewarmResidentViews();
        }
        catch (hresult_error const& error)
        {
            Log::Line(L"WinUI prewarm error: " + std::wstring(error.message()));
        }
    });
}

void App::RegisterP3Presenters()
{
    // Register Batch 0 (Home, Theme), Batch 1 (Display) and Batch 2 (Layout).
    // Batches 3..7 remain unregistered so m_presenters.Present(...) falls back cleanly to legacy SettingsWindow!
    auto syncNavForPresenter = [this](UITransition::Route const& route, UITransition::Summary const& summary) {
        if (m_isHistoryStep)
        {
            auto const effectiveRoute = m_pendingHistoryRawRoute.value_or(route);
            auto const existingSource = m_p3NavState.Source();
            if (!existingSource.has_value())
            {
                // Avoid synthesizing a bogus returnSource_ when stepping Back/Forward.
                m_p3NavState.Close();
            }
            m_p3NavState.OpenExplicit(effectiveRoute, summary, existingSource);
            return;
        }
        if (m_p3NavState.CurrentRoute() != route || !m_p3NavState.IsOpen())
        {
            m_p3NavState.OpenExplicit(route, summary, m_p3NavState.Source());
        }
    };

    m_presenters.Register(0, [this, syncNavForPresenter](UITransition::Route const& route) {
        if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
        if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
        EnsureP3ControlCenter();
        auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
        auto const revision = m_transition ? m_transition->Revision() : 0u;
        syncNavForPresenter(route, summary);
        m_p3ControlCenter->PresentRoute(m_p3NavState.CurrentRoute(), summary, revision);
        return true;
    });

    m_presenters.Register(1, [this, syncNavForPresenter](UITransition::Route const& route) {
        if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
        if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
        EnsureP3ControlCenter();
        auto summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
        if (!route.object.empty() && route.object != summary.selected && summary.Target(route.object))
        {
            SelectScreenById(route.object);
            summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
        }
        auto const revision = m_transition ? m_transition->Revision() : 0u;
        syncNavForPresenter(route, summary);
        m_p3ControlCenter->PresentRoute(m_p3NavState.CurrentRoute(), summary, revision);
        return true;
    });

    // Batch 2: Page::Layout (排列与校准). A stale / missing route.object is already normalized by
    // UITransition::Store and ControlCenterNavState (notice + list fallback), never guessed here.
    m_presenters.Register(2, [this, syncNavForPresenter](UITransition::Route const& route) {
        if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
        if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
        EnsureP3ControlCenter();
        auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
        auto const revision = m_transition ? m_transition->Revision() : 0u;
        syncNavForPresenter(route, summary);
        m_p3ControlCenter->PresentRoute(m_p3NavState.CurrentRoute(), summary, revision);
        return true;
    });

    // P4b Batches 3..5: Peer (3), Kvm (4), Clip & Files (5); P4c Batches 6..7: Audio/IO (6), System Settings (7).
    auto registerControlCenterBatch = [this, alive = m_alive, syncNavForPresenter](unsigned batch) {
        m_presenters.Register(batch, [this, alive, syncNavForPresenter](UITransition::Route const& route) {
            if (!alive || !*alive) return false;
            if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
            if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
            EnsureP3ControlCenter();
            auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
            auto const revision = m_transition ? m_transition->Revision() : 0u;
            syncNavForPresenter(route, summary);
            m_p3ControlCenter->PresentRoute(m_p3NavState.CurrentRoute(), summary, revision);
            return true;
        });
    };
    registerControlCenterBatch(3);
    registerControlCenterBatch(4);
    registerControlCenterBatch(5);
    registerControlCenterBatch(6);
    registerControlCenterBatch(7);
}

void App::EnsureP3ThemeRuntime()
{
    if (!m_p3ThemeRuntime)
    {
        m_p3ThemeRuntime = std::make_unique<UIP3ThemeRuntime>(m_policy);
        m_themeObserverToken = m_p3ThemeRuntime->AddObserver([this, alive = m_alive] {
            if (!alive || !*alive) return;
            BroadcastThemeChanged();
        });
        m_p3ThemeRuntime->SetOnSafePointReached([this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (!m_p3ThemeRuntime) return;
            if (auto const prep = m_p3ThemeRuntime->CompleteDeferredPrepareIfReady())
            {
                SendThemeAck(
                    prep->sessionId,
                    prep->sequence,
                    TrayProtocol::ThemeAckPhasePrepare,
                    prep->ok,
                    prep->waitingSafePoint,
                    prep->errorCategory);
            }
        });
    }
}

void App::EnsureP3QuickPanel()
{
    if (m_p3QuickPanel) return;
    EnsureP3ThemeRuntime();

    UIP3QuickPanel::Callbacks cbs{};
    cbs.dispatchUI = [this](UITransition::Action action) { DispatchUI(std::move(action)); };
    cbs.previewBrightness = [this](std::wstring const& id, int value) { PreviewBrightnessForId(id, value); };
    cbs.postCommand = [this](Command cmd, int value) { PostCommand(cmd, value); };
    cbs.openControlCenter = [this] { OpenP3ControlCenterNormal(); };
    cbs.openControlCenterRoute = [this](UITransition::Route const& route, bool fromQuickPanel) {
        OpenP3ControlCenterRoute(route, fromQuickPanel);
    };
    cbs.requestExit = [this] { RequestExit(); };
    cbs.trayRectProvider = [this](RECT& rect) { return TrayIcon::GetIconRect(m_tray, rect); };
    cbs.getTransferHostGeneration = [this]() { return m_transferActionGuard.HostGeneration(); };
    cbs.performTransferAction = [this](
        UIP4LinkKvmTransfer::TransferActionKind action,
        uint32_t slotId,
        std::wstring const& peerHostId,
        uint64_t hostGeneration)
    {
        return PerformGuardedTransferAction(action, slotId, peerHostId, hostGeneration);
    };
    cbs.getKvmEmergencyReclaimed = [this]() { return m_kvmEmergencyReclaimed; };
    cbs.sendAudioCommand = [this, alive = m_alive](TrayProtocol::AudioMixerCommandPayload const& payload) {
        if (!alive || !*alive) return false;
        return SendAudioMixerCommand(payload);
    };
    cbs.isAudioBatchEnabled = [this, alive = m_alive]() {
        if (!alive || !*alive) return false;
        return m_policy.Permits(UITransition::Page::Audio, kP3InstalledBatchesMask);
    };

    m_p3QuickPanel = std::make_unique<UIP3QuickPanel>(
        m_state,
        *m_p3ThemeRuntime,
        m_p3QuickSession,
        m_p3BrightnessFlow,
        std::move(cbs));
    auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
    auto const revision = m_transition ? m_transition->Revision() : 0u;
    m_p3QuickPanel->ApplyState(summary, revision, false);
    Log::Line(L"P3 quick panel created");
}

void App::EnsureP3ContextMenu()
{
    if (m_p3ContextMenu) return;
    EnsureP3ThemeRuntime();

    UIP3ContextMenu::Callbacks cbs{};
    cbs.dispatchUI = [this](UITransition::Action action) { DispatchUI(std::move(action)); };
    cbs.postCommand = [this](Command cmd, int value) { PostCommand(cmd, value); };
    cbs.openControlCenter = [this] { OpenP3ControlCenterNormal(); };
    cbs.openRoute = [this](UITransition::Route const& route) { OpenP3ControlCenterRoute(route, false); };
    cbs.requestExit = [this] { RequestExit(); };
    cbs.trayRectProvider = [this](RECT& rect) { return TrayIcon::GetIconRect(m_tray, rect); };
    cbs.getKvmEmergencyReclaimed = [this]() { return m_kvmEmergencyReclaimed; };

    m_p3ContextMenu = std::make_unique<UIP3ContextMenu>(
        m_state,
        *m_p3ThemeRuntime,
        std::move(cbs));
    Log::Line(L"P3 context menu created");
}

void App::EnsureP3ControlCenter()
{
    if (m_p3ControlCenter) return;
    EnsureP3ThemeRuntime();

    UIP3ControlCenterWindow::Callbacks cbs{};
    cbs.dispatchUI = [this](UITransition::Action action) { DispatchUI(std::move(action)); };
    cbs.previewBrightness = [this](std::wstring const& id, int value) { PreviewBrightnessForId(id, value); };
    cbs.postCommand = [this](Command cmd, int value) { PostCommand(cmd, value); };
    cbs.syncCommand = [this, alive = m_alive](Command cmd, int value) {
        if (!alive || !*alive) return;
        Request(UINT(cmd), value);
    };
    cbs.returnToQuickPanel = [this] { Show(View::Panel); };
    cbs.notifyDeviceChanged = [this] { Request(UINT(Command::DeviceChanged)); };
    cbs.switchDdcInputByTarget = [this](std::wstring const& id, uint8_t opcode, uint16_t code, uint64_t requestId) {
        return SendSwitchDdcInputByTargetId(id, opcode, code, requestId);
    };
    cbs.applyLayout = [this](PeerApplyLayoutPayload const& payload) {
        return SendCopyData(PeerApplyLayoutId, &payload, sizeof(payload));
    };
    cbs.openLayoutFromPeer = [this] { OpenP3LayoutFromPeer(); };
    cbs.connectPeerIp = [this](std::string const& ip, uint16_t ctrlPort) {
        return SendPeerConnectIp(ip, ctrlPort);
    };
    cbs.transferBridge.getHostGeneration = [this]() {
        return m_transferActionGuard.HostGeneration();
    };
    cbs.transferBridge.performTransferAction = [this](
        UIP4LinkKvmTransfer::TransferActionKind action,
        uint32_t slotId,
        std::wstring const& peerHostId,
        uint64_t hostGeneration)
    {
        return PerformGuardedTransferAction(action, slotId, peerHostId, hostGeneration);
    };
    cbs.getKvmEmergencyReclaimed = [this]() { return m_kvmEmergencyReclaimed; };
    cbs.getPendingTrustReceivedAtMs = [this]() { return m_pendingTrustReceivedAtMs; };
    cbs.sendAudioCommand = [this, alive = m_alive](TrayProtocol::AudioMixerCommandPayload const& payload) {
        if (!alive || !*alive) return false;
        return SendAudioMixerCommand(payload);
    };
    cbs.setCaptureVolumeKeys = [this, alive = m_alive](bool enabled) {
        if (!alive || !*alive) return false;
        return Request(UINT(Command::SetCapture), enabled ? 1 : 0) != 0;
    };
    cbs.onExitForUpgrade = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        RequestExit();
    };
    cbs.isPageMigrated = [this](UITransition::Page p) {
        return m_policy.Permits(p, kP3InstalledBatchesMask);
    };
    cbs.canGoBack = [this] {
        return m_transition && m_transition->CanGoBack();
    };
    cbs.canGoForward = [this] {
        return m_transition && m_transition->CanGoForward();
    };
    cbs.requestThemeApply = [this, alive = m_alive](std::string const& themeId, UITheme::AppearanceMode mode) {
        if (!alive || !*alive) return false;
        return SendThemeRequest(TrayProtocol::ThemeActionApply, themeId, mode);
    };
    cbs.requestThemeRestoreDefault = [this, alive = m_alive]() {
        if (!alive || !*alive) return false;
        return SendThemeRequest(TrayProtocol::ThemeActionRestoreDefault, "liquid-glass", UITheme::AppearanceMode::System);
    };
    cbs.requestThemeCancelPending = [this, alive = m_alive]() {
        if (!alive || !*alive) return false;
        return SendThemeRequest(TrayProtocol::ThemeActionCancelPending, "", UITheme::AppearanceMode::System);
    };

    m_p3ControlCenter = std::make_unique<UIP3ControlCenterWindow>(
        m_state,
        *m_p3ThemeRuntime,
        m_p3NavState,
        m_p3BrightnessFlow,
        std::move(cbs));
    auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
    auto const revision = m_transition ? m_transition->Revision() : 0u;
    m_p3ControlCenter->ApplyState(summary, revision, false);
    Log::Line(L"P3 control center created");
}

UITransition::Summary App::ProjectCurrentSummary() const
{
    auto summary = UITransition::Project(m_state);
    if (m_p3PreferBuiltinSelected && !m_p3BuiltinId.empty() && summary.Target(m_p3BuiltinId))
    {
        summary.selected = m_p3BuiltinId;
    }
    return summary;
}

std::optional<int> App::FindMonitorIndexForId(std::wstring const& id) const
{
    if (id.empty() || id.starts_with(L"builtin:")) return std::nullopt;
    int const count = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    std::optional<int> found;
    for (int i = 0; i < count; ++i)
    {
        if (BuildMonitorStableId(m_state.monitors[i]) == id)
        {
            if (found.has_value()) return std::nullopt; // Ambiguous identity: refuse to guess.
            found = i;
        }
    }
    return found;
}

bool App::MatchesCurrentTargetId(std::wstring const& id) const
{
    if (id.empty()) return false;
    if (id.starts_with(L"builtin:"))
    {
        std::wstring const liveBuiltin = BuildBuiltinStableId(m_state);
        return !liveBuiltin.empty() && liveBuiltin == id && m_state.hasBuiltinDisplay;
    }
    int const count = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    if (m_state.selectedMonitor < 0 || m_state.selectedMonitor >= count) return false;
    return BuildMonitorStableId(m_state.monitors[m_state.selectedMonitor]) == id;
}

bool App::SelectScreenById(std::wstring const& id)
{
    if (id.empty()) return false;
    if (id.starts_with(L"builtin:"))
    {
        std::wstring const liveBuiltin = BuildBuiltinStableId(m_state);
        if (liveBuiltin.empty() || liveBuiltin != id) return false;
        m_p3PreferBuiltinSelected = true;
        m_p3BuiltinId = liveBuiltin;
        if (m_transition && m_endpoint)
        {
            auto const summary = ProjectCurrentSummary();
            m_transition->Receive(summary, reinterpret_cast<uintptr_t>(m_endpoint), ++m_delivery);
            bool const interrupted = m_p3BrightnessFlow.HandleSummaryUpdate(summary, m_transition->Revision());
            if (interrupted && m_p3ThemeRuntime) m_p3ThemeRuntime->EndInteraction();
            if (m_p3QuickPanel) m_p3QuickPanel->ApplyState(summary, m_transition->Revision(), interrupted);
            if (m_p3ControlCenter) m_p3ControlCenter->ApplyState(summary, m_transition->Revision(), interrupted);
        }
        return true;
    }

    auto const idx = FindMonitorIndexForId(id);
    if (!idx.has_value()) return false;
    bool const wasBuiltin = m_p3PreferBuiltinSelected;
    m_p3PreferBuiltinSelected = false;
    m_p3BuiltinId.clear();

    bool const posted = PostMessageW(
        m_tray, UINT(Command::SelectMonitor), reinterpret_cast<WPARAM>(m_endpoint), *idx) != FALSE;

    // Switching back from builtin to the already-selected external monitor may not emit a new snapshot.
    if (wasBuiltin && *idx == m_state.selectedMonitor && m_transition && m_endpoint)
    {
        auto const summary = ProjectCurrentSummary();
        m_transition->Receive(summary, reinterpret_cast<uintptr_t>(m_endpoint), ++m_delivery);
        bool const interrupted = m_p3BrightnessFlow.HandleSummaryUpdate(summary, m_transition->Revision());
        if (interrupted && m_p3ThemeRuntime) m_p3ThemeRuntime->EndInteraction();
        if (m_p3QuickPanel) m_p3QuickPanel->ApplyState(summary, m_transition->Revision(), interrupted);
        if (m_p3ControlCenter) m_p3ControlCenter->ApplyState(summary, m_transition->Revision(), interrupted);
    }
    return posted;
}

bool App::SendBrightnessByTargetId(std::wstring const& id, int value, bool isPreview)
{
    if (id.empty()) return false;
    TrayProtocol::SetBrightnessByTargetPayload payload{};
    if (id.size() >= std::size(payload.targetId)) return false;
    std::memcpy(payload.targetId, id.data(), id.size() * sizeof(wchar_t));
    payload.targetId[id.size()] = L'\0';
    payload.value = value;
    payload.isPreview = isPreview;
    return SendCopyData(TrayProtocol::SetBrightnessByTargetId, &payload, sizeof(payload));
}

bool App::SendSwitchDdcInputByTargetId(std::wstring const& id, uint8_t vcpOpcode, uint16_t code, uint64_t requestId)
{
    if (id.empty()) return false;
    TrayProtocol::SwitchDdcInputByTargetPayload payload{};
    if (id.size() >= std::size(payload.targetId)) return false;
    std::memcpy(payload.targetId, id.data(), id.size() * sizeof(wchar_t));
    payload.targetId[id.size()] = L'\0';
    payload.vcpOpcode = vcpOpcode;
    payload.code = code;
    payload.requestId = requestId;
    payload.isTrial = 1; // G01：UI 侧仅 SafePortLearningController 试切走 SwitchDdcInputByTargetId
    return SendCopyData(TrayProtocol::SwitchDdcInputByTargetId, &payload, sizeof(payload));
}

bool App::SendPeerConnectIp(std::string const& ip, uint16_t ctrlPort)
{
    if (ip.empty()) return false;
    TrayProtocol::PeerConnectIpPayload payload{};
    size_t const n = (std::min)(ip.size(), std::size(payload.ip) - 1);
    std::memcpy(payload.ip, ip.data(), n);
    payload.ip[n] = '\0';
    payload.ctrlPort = ctrlPort > 0u ? ctrlPort : UIP4LinkKvmTransfer::kDefaultPeerControlPort;
    return SendCopyData(TrayProtocol::PeerConnectIpId, &payload, sizeof(payload));
}

bool App::SendAudioMixerCommand(TrayProtocol::AudioMixerCommandPayload const& payload)
{
    return SendCopyData(TrayProtocol::AudioMixerCommandId, &payload, sizeof(payload));
}

bool App::SendThemeRequest(uint8_t action, std::string_view themeId, UITheme::AppearanceMode appearance)
{
    if (!m_tray || !IsWindow(m_tray) || !m_endpoint || !m_p3ThemeRuntime) return false;
    uint8_t const appCode = TrayProtocol::EncodeThemeAppearanceCode(UITheme::ToString(appearance));
    auto payload = TrayProtocol::MakeThemeRequestPayload(
        m_p3ThemeRuntime->HostSessionId(),
        action,
        themeId,
        appCode,
        0u);
    COPYDATASTRUCT cds{};
    cds.dwData = TrayProtocol::ThemeRequestId;
    cds.cbData = static_cast<DWORD>(sizeof(payload));
    cds.lpData = &payload;
    DWORD_PTR result{};
    return SendMessageTimeoutW(
        m_tray,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(m_endpoint),
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG,
        150,
        &result) != FALSE && result != 0;
}

bool App::SendThemeAck(
    uint64_t sessionId,
    uint64_t sequence,
    uint8_t ackPhase,
    bool ok,
    bool waitingSafePoint,
    std::string_view errorCategory)
{
    if (!m_tray || !IsWindow(m_tray) || !m_endpoint) return false;
    auto payload = TrayProtocol::MakeThemeAckPayload(
        sessionId,
        sequence,
        ackPhase,
        ok,
        waitingSafePoint,
        errorCategory,
        0u);
    COPYDATASTRUCT cds{};
    cds.dwData = TrayProtocol::ThemeAckId;
    cds.cbData = static_cast<DWORD>(sizeof(payload));
    cds.lpData = &payload;
    DWORD_PTR result{};
    return SendMessageTimeoutW(
        m_tray,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(m_endpoint),
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG,
        150,
        &result) != FALSE && result != 0;
}

void App::ProcessPendingThemePhases()
{
    if (!IsP3ShellActive())
    {
        m_pendingThemePhases.clear();
        return;
    }
    EnsureP3ThemeRuntime();
    if (!m_p3ThemeRuntime)
    {
        m_pendingThemePhases.clear();
        return;
    }

    while (!m_pendingThemePhases.empty())
    {
        auto const payload = m_pendingThemePhases.front();
        m_pendingThemePhases.pop_front();

        switch (payload.phase)
        {
        case TrayProtocol::ThemePhaseSync:
            m_p3ThemeRuntime->HandleHostSync(payload);
            break;
        case TrayProtocol::ThemePhasePrepare:
        {
            auto const res = m_p3ThemeRuntime->HandleHostPrepare(payload);
            SendThemeAck(
                res.sessionId,
                res.sequence,
                TrayProtocol::ThemeAckPhasePrepare,
                res.ok,
                res.waitingSafePoint,
                res.errorCategory);
            break;
        }
        case TrayProtocol::ThemePhaseCommit:
        {
            bool const ok = m_p3ThemeRuntime->HandleHostCommit(payload);
            SendThemeAck(
                payload.sessionId,
                payload.sequence,
                TrayProtocol::ThemeAckPhaseCommit,
                ok,
                false,
                ok ? "" : "ui_commit_failed");
            break;
        }
        case TrayProtocol::ThemePhaseRollback:
            m_p3ThemeRuntime->HandleHostRollback(payload);
            break;
        case TrayProtocol::ThemePhaseConfirmed:
            m_p3ThemeRuntime->HandleHostConfirmed(payload);
            break;
        default:
            break;
        }
    }
}

void App::BroadcastThemeChanged()
{
    if (m_p3ControlCenter) m_p3ControlCenter->RefreshThemeFromRuntime();
    if (m_p3QuickPanel) m_p3QuickPanel->RefreshThemeFromRuntime();
    if (m_p3ContextMenu) m_p3ContextMenu->RefreshThemeFromRuntime();
    if (m_hud) m_hud->SetThemePalette(ResolveHudThemePalette());
    if (m_transferCapsule) m_transferCapsule->SetThemePalette(BuildTransferCapsulePalette());
}

bool App::PerformGuardedTransferAction(
    UIP4LinkKvmTransfer::TransferActionKind action,
    uint32_t slotId,
    std::wstring const& peerHostId,
    uint64_t hostGeneration)
{
    auto const tasks = UIP4LinkKvmTransfer::ProjectTransferTasks(m_state, m_transferActionGuard.HostGeneration());
    auto const check = m_transferActionGuard.Validate(action, slotId, peerHostId, hostGeneration, tasks);
    if (check != UIP4LinkKvmTransfer::TransferActionCheck::Allowed)
    {
        return false;
    }

    switch (action)
    {
    case UIP4LinkKvmTransfer::TransferActionKind::Pause:
        PostCommand(Command::PauseFileTransfer, static_cast<int>(slotId));
        return true;
    case UIP4LinkKvmTransfer::TransferActionKind::Resume:
        PostCommand(Command::ResumeFileTransfer, static_cast<int>(slotId));
        return true;
    case UIP4LinkKvmTransfer::TransferActionKind::Cancel:
        PostCommand(Command::CancelFileTransfer, static_cast<int>(slotId));
        return true;
    case UIP4LinkKvmTransfer::TransferActionKind::Dismiss:
        PostCommand(Command::DismissTransferCapsule, static_cast<int>(slotId));
        return true;
    case UIP4LinkKvmTransfer::TransferActionKind::RevealResult:
        for (auto const& task : tasks)
        {
            if (task.slotId == slotId && task.CanRevealResult())
            {
                ClipboardAndFileSync::OpenFolderAndSelectPath(task.firstPath, task.destDir);
                return true;
            }
        }
        return false;
    }
    return false;
}

std::optional<TransferHud::ThemePalette> App::BuildTransferCapsulePalette() const
{
    if (!IsP3ShellActive() || !m_p3ThemeRuntime)
    {
        return std::nullopt;
    }
    auto const& snap = m_p3ThemeRuntime->Snapshot();
    TransferHud::ThemePalette p{};
    p.highContrast = snap.environment.highContrast;
    p.opaque = UIThemeWin::ShouldFallbackToSolid(snap) || UIThemeWin::IsHybridNeumorphism(snap)
        || snap.isMinimalFallback || snap.tokens.materialFloating == UITheme::MaterialKind::Solid;
    p.positiveTextArgb = snap.tokens.Color("color.positiveText").WithAlpha(0xFF).ToArgb32();
    p.warningTextArgb = snap.tokens.Color("color.warningText").WithAlpha(0xFF).ToArgb32();
    p.errorTextArgb = snap.tokens.Color("color.errorText").WithAlpha(0xFF).ToArgb32();
    p.isDark = (snap.effectiveMode == UITheme::ResolvedMode::Dark);
    p.surfaceArgb = snap.tokens.Color("color.surface").WithAlpha(0xFF).ToArgb32();
    p.inkArgb = snap.tokens.Color("color.ink").WithAlpha(0xFF).ToArgb32();
    p.secondaryArgb = snap.tokens.Color("color.secondary").WithAlpha(0xFF).ToArgb32();
    p.hairlineArgb = snap.tokens.Color("color.line").WithAlpha(0xFF).ToArgb32();
    p.jadeArgb = snap.tokens.Color("color.positive").WithAlpha(0xFF).ToArgb32();
    p.emberArgb = snap.tokens.Color("color.error").WithAlpha(0xFF).ToArgb32();
    p.amberArgb = snap.tokens.Color("color.warning").WithAlpha(0xFF).ToArgb32();
    return p;
}

std::optional<UiPalette> App::ResolveHudThemePalette()
{
    if (!IsP3ShellActive())
    {
        return std::nullopt;
    }
    EnsureP3ThemeRuntime();
    if (!m_p3ThemeRuntime || m_p3ThemeRuntime->Snapshot().environment.highContrast)
    {
        return std::nullopt;
    }
    return m_p3ThemeRuntime->Palette();
}

void App::SyncOverlayThemeTokens()
{
    if (m_transferCapsule)
    {
        m_transferCapsule->SetThemePalette(BuildTransferCapsulePalette());
    }
    if (m_hud)
    {
        m_hud->SetThemePalette(ResolveHudThemePalette());
    }

    // Forward ONLY 4 pure-visual ARGB tokens (accent / surface / ink / line) to the tray-hosted real-screen
    // calibration overlay and cursor portal overlay. Disabled under high contrast.
    if (!IsP3ShellActive() || !m_p3ThemeRuntime)
    {
        if (m_overlayThemeSent && m_tray && IsWindow(m_tray) && m_endpoint)
        {
            TrayProtocol::OverlayThemeTokensPayload clearPayload{};
            clearPayload.active = false;
            SendCopyData(TrayProtocol::SetOverlayThemeTokensId, &clearPayload, sizeof(clearPayload));
        }
        m_overlayThemeSent = false;
        m_lastOverlayThemeSequence = 0;
        return;
    }
    // Once TrayHost has synced authoritative theme state (and no env preview override is active),
    // TrayHost itself owns host-side overlay tokens directly from HostThemeCoordinator.
    if (m_p3ThemeRuntime->IsHostSynced() && !m_p3ThemeRuntime->IsPreviewOverrideActive())
    {
        return;
    }
    if (!m_tray || !IsWindow(m_tray))
    {
        m_overlayThemeSent = false;
        m_lastOverlayThemeSequence = 0;
        return;
    }
    static HWND s_lastOverlayTray = nullptr;
    if (s_lastOverlayTray != m_tray)
    {
        m_overlayThemeSent = false;
        m_lastOverlayThemeSequence = 0;
    }
    auto const& snap = m_p3ThemeRuntime->Snapshot();
    if (m_overlayThemeSent && snap.sequence == m_lastOverlayThemeSequence) return;

    bool const dark = (snap.effectiveMode == UITheme::ResolvedMode::Dark);
    bool const useTokens = !snap.environment.highContrast;
    auto const surfaceTok = snap.tokens.Color("color.surface");
    auto const inkTok = snap.tokens.Color("color.ink");
    auto const lineTok = snap.tokens.Color("color.line");
    auto const positiveTok = snap.tokens.Color("color.positive");
    auto const darkTone = dark ? surfaceTok : inkTok;
    auto const lightTone = dark ? inkTok : surfaceTok;

    TrayProtocol::OverlayThemeTokensPayload payload{};
    payload.active = useTokens;
    payload.accentArgb = positiveTok.WithAlpha(0xFF).ToArgb32();
    payload.surfaceArgb = darkTone.WithAlpha(0xFF).ToArgb32();
    payload.inkArgb = lightTone.WithAlpha(0xFF).ToArgb32();
    payload.lineArgb = lineTok.WithAlpha(0xFF).ToArgb32();
    if (SendCopyData(TrayProtocol::SetOverlayThemeTokensId, &payload, sizeof(payload)))
    {
        m_overlayThemeSent = true;
        m_lastOverlayThemeSequence = snap.sequence;
        s_lastOverlayTray = m_tray;
    }
}

void App::UpdateKvmEmergencyReclaimFromSnapshot()
{
    if (!m_state.peerControlConnected || !m_state.kvmEnabled || m_state.kvmCrossingActive)
    {
        m_kvmEmergencyReclaimed = false;
    }
    else if (m_prevKvmCrossingActive
        && !m_state.kvmCrossingActive
        && m_state.peerControlConnected
        && m_state.kvmEnabled
        && m_state.kvmState == 1)
    {
        m_kvmEmergencyReclaimed = true;
    }
    m_prevKvmCrossingActive = m_state.kvmCrossingActive;
}

void App::UpdatePendingTrustArrivalFromSnapshot()
{
    if (!m_state.hasPendingTrust)
    {
        m_trackedPendingTrust = false;
        m_trackedPendingTrustHostId.clear();
        m_pendingTrustReceivedAtMs = 0;
        return;
    }
    auto const* end = std::find(
        std::begin(m_state.pendingTrustHostId),
        std::end(m_state.pendingTrustHostId),
        '\0');
    std::string incomingHostId(std::cbegin(m_state.pendingTrustHostId), end);
    if (!m_trackedPendingTrust || incomingHostId != m_trackedPendingTrustHostId)
    {
        m_trackedPendingTrust = true;
        m_trackedPendingTrustHostId = std::move(incomingHostId);
        m_pendingTrustReceivedAtMs = SteadyNowMs();
    }
}

void App::OpenP3LayoutFromPeer()
{
    // L09: Peer / Synergy context -> Layout, preserving the source for Return-to-Source.
    auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
    std::wstring peerHostId;
    for (char const ch : m_state.peerHostId)
    {
        if (ch == '\0') break;
        peerHostId.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    auto const resolved = m_p3NavState.OpenLayoutFromPeer(summary, std::move(peerHostId));
    DispatchUI({ UITransition::Kind::Open, resolved });
}

void App::PreviewBrightnessForId(std::wstring const& id, int value)
{
    if (!MatchesCurrentTargetId(id)) return;
    int const minVal = UITransition::MinimumBrightness(id);
    int const clamped = (std::max)(minVal, (std::min)(100, value));

    ULONGLONG const now = GetTickCount64();
    if (id == m_p3LastPreviewId && clamped == m_p3LastPreviewValue) return;
    if (id == m_p3LastPreviewId && (now - m_p3LastPreviewTick) < 60ULL) return;

    m_p3LastPreviewTick = now;
    m_p3LastPreviewId = id;
    m_p3LastPreviewValue = clamped;

    SendBrightnessByTargetId(id, clamped, true);
}

void App::OpenLegacySettingsPane(UITransition::Pane pane)
{
    if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
    if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
    if (m_panel && m_panel->IsVisible()) m_panel->HidePanel();
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->HideMenu();

    EnsureSettings();
    m_settings->ApplySnapshot(m_state);
    switch (pane)
    {
    case UITransition::Pane::Synergy:  m_settings->ShowOnSynergyPane(); break;
    case UITransition::Pane::Audio:    m_settings->ShowOnAudioPane(); break;
    case UITransition::Pane::Monitors: m_settings->ShowOnMonitorsPane(); break;
    case UITransition::Pane::General:  m_settings->ShowOnGeneralPane(); break;
    }
}

void App::OpenP3ControlCenterNormal()
{
    auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
    if (m_pendingTrustRouteOnOpen && m_state.hasPendingTrust)
    {
        m_pendingTrustRouteOnOpen = false;
        auto const resolved = m_p3NavState.OpenExplicit({ UITransition::Page::Peer }, summary);
        DispatchUI({ UITransition::Kind::Open, resolved });
        return;
    }
    m_pendingTrustRouteOnOpen = false;
    auto const route = m_p3NavState.OpenNormal(summary);
    DispatchUI({ UITransition::Kind::Open, route });
}

void App::OpenP3ControlCenterRoute(UITransition::Route const& route, bool fromQuickPanel)
{
    if (!m_policy.Permits(route.page, kP3InstalledBatchesMask))
    {
        DispatchUI({ UITransition::Kind::Open, route });
        return;
    }
    auto const summary = m_transition ? m_transition->State() : ProjectCurrentSummary();
    std::optional<UIP3Shell::ReturnSource> src;
    if (fromQuickPanel)
    {
        src = UIP3Shell::ReturnSource{ UITransition::Route{ UITransition::Page::Home }, L"quick-panel" };
    }
    auto const resolved = m_p3NavState.OpenExplicit(route, summary, std::move(src));
    DispatchUI({ UITransition::Kind::Open, resolved });
}

LRESULT App::Request(UINT message, LPARAM value)
{
    DWORD_PTR result{};
    if (!SendMessageTimeoutW(m_tray, message, reinterpret_cast<WPARAM>(m_endpoint), value,
        SMTO_ABORTIFHUNG, 1000, &result)) return 0;
    return static_cast<LRESULT>(result);
}

void App::PostCommand(Command cmd, int value)
{
    if (cmd == Command::ReclaimKvmCursor)
    {
        m_kvmEmergencyReclaimed = true;
    }
    else if (cmd == Command::ToggleKvmCrossing)
    {
        m_kvmEmergencyReclaimed = false;
    }
    if (m_transition && cmd == Command::Refresh)
    {
        DispatchUI({ UITransition::Kind::Refresh });
        return;
    }
    PostMessageW(m_tray, UINT(cmd), reinterpret_cast<WPARAM>(m_endpoint), value);
}

void App::DispatchUI(UITransition::Action action)
{
    if (!m_transition) return;

    // Inspect raw route before Store::Dispatch normalizes/strips missing route.object (P1-2).
    if (IsP3ShellActive())
    {
        auto const& summary = m_transition->State();
        if (action.kind == UITransition::Kind::Open
            && (action.route.page == UITransition::Page::Display || action.route.page == UITransition::Page::Layout)
            && !action.route.object.empty()
            && !summary.Target(action.route.object)
            && m_policy.Permits(action.route.page, kP3InstalledBatchesMask))
        {
            m_p3NavState.OpenExplicit(action.route, summary, m_p3NavState.Source());
        }
    }

    struct HistoryStepGuard
    {
        bool& flag;
        std::optional<UITransition::Route>& pendingRaw;
        bool prevFlag;
        std::optional<UITransition::Route> prevRaw;
        ~HistoryStepGuard()
        {
            flag = prevFlag;
            pendingRaw = std::move(prevRaw);
        }
    };

    bool const isHistory = (action.kind == UITransition::Kind::Back || action.kind == UITransition::Kind::Forward);
    std::optional<UITransition::Route> rawHistoryRoute;
    if (action.kind == UITransition::Kind::Back) rawHistoryRoute = m_transition->PeekBackRaw();
    else if (action.kind == UITransition::Kind::Forward) rawHistoryRoute = m_transition->PeekForwardRaw();

    HistoryStepGuard guard{ m_isHistoryStep, m_pendingHistoryRawRoute, m_isHistoryStep, m_pendingHistoryRawRoute };
    m_isHistoryStep = isHistory;
    m_pendingHistoryRawRoute = std::move(rawHistoryRoute);

    // Never retry an action after handing it off (D04).
    auto present = [this](UITransition::Action const& request) -> bool {
        using namespace UITransition;
        if (request.kind == Kind::Refresh)
        {
            return PostMessageW(m_tray, UINT(Command::Refresh), reinterpret_cast<WPARAM>(m_endpoint), 0) != FALSE;
        }
        if (request.kind == Kind::SelectScreen)
        {
            return SelectScreenById(request.route.object);
        }
        if (request.kind == Kind::Brightness)
        {
            if (!MatchesCurrentTargetId(request.route.object)) return false;
            int const minVal = UITransition::MinimumBrightness(request.route.object);
            int const clamped = (std::max)(minVal, (std::min)(100, request.value));
            m_p3LastPreviewTick = GetTickCount64();
            m_p3LastPreviewId = request.route.object;
            m_p3LastPreviewValue = clamped;
            return SendBrightnessByTargetId(request.route.object, clamped, false);
        }
        if (request.kind != Kind::Open) return false;
        return m_presenters.Present(request.route, m_policy, [this](UITransition::Pane pane) {
            OpenLegacySettingsPane(pane);
            return true;
        });
    };
    m_transition->Dispatch(m_transition->Issue(std::move(action)), present);
    if (m_p3ControlCenter)
    {
        m_p3ControlCenter->RefreshToolbar();
    }
}

bool App::SendCopyData(ULONG_PTR dataId, void const* payload, size_t size)
{
    if (!m_tray || !m_endpoint || !payload || size == 0) return false;
    COPYDATASTRUCT cds{};
    cds.dwData = dataId;
    cds.cbData = static_cast<DWORD>(size);
    cds.lpData = const_cast<void*>(payload);
    DWORD_PTR result{};
    return SendMessageTimeoutW(
        m_tray,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(m_endpoint),
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG,
        1000,
        &result) != FALSE && result != 0;
}

void App::RequestExit()
{
    Log::Line(L"UI requested application exit");
    // 1. 0ms 立即收起全部可见窗口，给用户即时视觉反馈
    if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
    if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
    if (m_p3ControlCenter && m_p3ControlCenter->IsVisible()) m_p3ControlCenter->Hide();
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->HideMenu();
    if (m_panel && m_panel->IsVisible()) m_panel->HidePanel();
    if (m_settings) m_settings->Hide();
    if (m_hud) m_hud->HideImmediately();
    if (m_transferCapsule) m_transferCapsule->HideImmediately();

    if (m_overlayThemeSent && m_tray && IsWindow(m_tray) && m_endpoint)
    {
        TrayProtocol::OverlayThemeTokensPayload clearPayload{};
        clearPayload.active = false;
        SendCopyData(TrayProtocol::SetOverlayThemeTokensId, &clearPayload, sizeof(clearPayload));
    }
    m_overlayThemeSent = false;
    m_lastOverlayThemeSequence = 0;

    // 2. 双重投递退出指令：既投递异步队列消息（不受 SMTO_ABORTIFHUNG 丢包影响，且 WM_CLOSE 不依赖 endpoint 匹配），
    //    又尽力执行一次短超时同步通知，确保托盘宿主 100% 收到退出信号。
    if (m_tray && IsWindow(m_tray))
    {
        PostMessageW(m_tray, UINT(Command::Exit), reinterpret_cast<WPARAM>(m_endpoint), 0);
        PostMessageW(m_tray, WM_CLOSE, 0, 0);
        DWORD_PTR result{};
        SendMessageTimeoutW(m_tray, UINT(Command::Exit), reinterpret_cast<WPARAM>(m_endpoint), 0,
            SMTO_NORMAL, 400, &result);
    }

    // 3. 兜底自毁保护：正常情况下托盘收到退出后会立即终止 --ui，若托盘异常失联则 1.5s 后自行干净结束进程
    std::thread([] {
        Sleep(1500);
        TerminateProcess(GetCurrentProcess(), 0);
    }).detach();
}

void App::EnsurePanel()
{
    if (m_panel)
    {
        return;
    }
    m_panel = std::make_unique<MainWindow>(m_state, [this](Command cmd, int value) {
        PostCommand(cmd, value);
    });
    m_panel->SetTrayRectProvider([this](RECT& rect) { return TrayIcon::GetIconRect(m_tray, rect); });
    m_panel->OnOpenSettings = [this] { Show(View::Settings); };
    m_panel->OnOpenAudioSettings = [this] {
        if (m_transition) DispatchUI({ UITransition::Kind::Open, { UITransition::Page::Audio } });
        else Show(View::SettingsAudio);
    };
    m_panel->OnExit = [this] { RequestExit(); };
    Log::Line(L"panel created");
}

void App::EnsureContextMenu()
{
    if (m_contextMenu)
    {
        return;
    }
    m_contextMenu = std::make_unique<ContextMenuWindow>(m_state, [this](Command cmd, int value) {
        PostCommand(cmd, value);
    });
    m_contextMenu->SetTrayRectProvider([this](RECT& rect) { return TrayIcon::GetIconRect(m_tray, rect); });
    m_contextMenu->OnOpenSettings = [this] { Show(View::Settings); };
    m_contextMenu->OnExit = [this] { RequestExit(); };
    Log::Line(L"context menu created");
}

void App::EnsureSettings()
{
    if (m_settings)
    {
        return;
    }
    m_settings = std::make_unique<SettingsWindow>();
    m_settings->OnCaptureChanged = [this](bool enabled) {
        return Request(UINT(Command::SetCapture), enabled ? 1 : 0) != 0;
    };
    m_settings->OnSaved = [this] { Request(UINT(Command::DeviceChanged)); };
    m_settings->OnCommand = [this](Command cmd, int value) {
        PostCommand(cmd, value);
    };
    m_settings->OnSyncCommand = [this](Command cmd, int value) {
        return Request(UINT(cmd), value) != 0;
    };
    m_settings->OnConnectPeerIp = [this](std::string const& ip) {
        PeerConnectIpPayload payload{};
        size_t const n = (std::min)(ip.size(), std::size(payload.ip) - 1);
        std::memcpy(payload.ip, ip.data(), n);
        payload.ip[n] = '\0';
        payload.ctrlPort = 49528;
        SendCopyData(PeerConnectIpId, &payload, sizeof(payload));
    };
    m_settings->OnApplyUnifiedLayout = [this](PeerApplyLayoutPayload const& payload) {
        SendCopyData(PeerApplyLayoutId, &payload, sizeof(payload));
    };
    m_settings->OnExitForUpgrade = [this] { RequestExit(); };
}

void App::PrewarmResidentViews()
{
    if (m_prewarmed)
    {
        return;
    }
    m_prewarmed = true;
    if (IsP3ShellActive())
    {
        EnsureP3ThemeRuntime();
        EnsureP3QuickPanel();
        EnsureP3ContextMenu();
        return;
    }
    EnsurePanel();
    EnsureContextMenu();
}

LRESULT CALLBACK App::MessageProc(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    auto self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, message, w, l);
    if (message == WM_NCDESTROY)
    {
        if (self->m_alive) *self->m_alive = false;
        if (self->m_overlayThemeSent && self->m_tray && IsWindow(self->m_tray) && self->m_endpoint)
        {
            TrayProtocol::OverlayThemeTokensPayload clearPayload{};
            clearPayload.active = false;
            self->SendCopyData(TrayProtocol::SetOverlayThemeTokensId, &clearPayload, sizeof(clearPayload));
        }
        self->m_overlayThemeSent = false;
        self->m_lastOverlayThemeSequence = 0;
        if (self->m_p3ThemeRuntime)
        {
            self->m_p3ThemeRuntime->RemoveObserver(self->m_themeObserverToken);
            self->m_themeObserverToken = 0;
            self->m_p3ThemeRuntime->SetOnSafePointReached(nullptr);
            self->m_p3ThemeRuntime->ClearObservers();
        }
        self->m_pendingThemePhases.clear();
        if (self->m_p3QuickPanel) self->m_p3QuickPanel->HidePanel();
        if (self->m_p3ContextMenu) self->m_p3ContextMenu->HideMenu();
        if (self->m_p3ControlCenter) self->m_p3ControlCenter->Hide();
        if (self->m_transferCapsule)
        {
            self->m_transferCapsule->HideImmediately();
            self->m_transferCapsule.reset();
        }
        self->m_p3QuickPanel.reset();
        self->m_p3ContextMenu.reset();
        self->m_p3ControlCenter.reset();
        self->m_p3ThemeRuntime.reset();
        self->m_transition.reset();
        self->m_policy = {};
        if (self->m_endpoint == hwnd) self->m_endpoint = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, message, w, l);
    }
    if (message == WM_COPYDATA)
    {
        auto data = reinterpret_cast<COPYDATASTRUCT const*>(l);
        if (reinterpret_cast<HWND>(w) != self->m_tray || !data || !data->lpData) return FALSE;
        if (data->dwData == SnapshotId && data->cbData == sizeof(Snapshot))
        {
            std::memcpy(&self->m_state, data->lpData, sizeof(Snapshot));
            if (!self->m_updateQueued) self->m_updateQueued = PostMessageW(hwnd, StateChanged, 0, 0) != FALSE;
            return TRUE;
        }
        if (data->dwData == ThemePhaseId && data->cbData == sizeof(ThemePhasePayload))
        {
            ThemePhasePayload payload{};
            std::memcpy(&payload, data->lpData, sizeof(payload));
            if (payload.protocolVersion != ThemeProtocolVersion) return FALSE;
            self->m_pendingThemePhases.push_back(payload);
            PostMessageW(hwnd, kMsgThemePhasePending, 0, 0);
            return TRUE;
        }
        return FALSE;
    }
    try
    {
        if (message == kMsgThemePhasePending)
        {
            self->ProcessPendingThemePhases();
            return 0;
        }
        if (message == Present)
        {
            self->Show(static_cast<View>(w));
            return 0;
        }
        if (message == StateChanged)
        {
            self->m_updateQueued = false;
            if (self->m_p3PreferBuiltinSelected)
            {
                std::wstring const liveBuiltin = BuildBuiltinStableId(self->m_state);
                if (liveBuiltin.empty() || liveBuiltin != self->m_p3BuiltinId)
                {
                    self->m_p3PreferBuiltinSelected = false;
                    self->m_p3BuiltinId.clear();
                }
            }
            self->m_transferActionGuard.OnActivePeerChanged(
                UIP4LinkKvmTransfer::Detail::Utf8BufferToWide(self->m_state.peerHostId));
            self->UpdateKvmEmergencyReclaimFromSnapshot();
            self->UpdatePendingTrustArrivalFromSnapshot();
            UITransition::Summary summary{};
            uint64_t revision = 0;
            bool dragInterrupted = false;
            if (self->m_transition)
            {
                summary = self->ProjectCurrentSummary();
                self->m_transition->Receive(summary, reinterpret_cast<uintptr_t>(hwnd), ++self->m_delivery);
                revision = self->m_transition->Revision();
                if (self->IsP3ShellActive())
                {
                    dragInterrupted = self->m_p3BrightnessFlow.HandleSummaryUpdate(summary, revision);
                    if (dragInterrupted && self->m_p3ThemeRuntime)
                    {
                        self->m_p3ThemeRuntime->EndInteraction();
                    }
                }
            }
            self->PrewarmResidentViews();
            self->SyncOverlayThemeTokens();
            if (self->m_p3QuickPanel) self->m_p3QuickPanel->ApplyState(summary, revision, dragInterrupted);
            if (self->m_p3ContextMenu) self->m_p3ContextMenu->ApplyState();
            if (self->m_p3ControlCenter) self->m_p3ControlCenter->ApplyState(summary, revision, dragInterrupted);
            if (self->m_panel) self->m_panel->ApplyState();
            if (self->m_contextMenu) self->m_contextMenu->ApplyState();
            if (self->m_settings) self->m_settings->ApplySnapshot(self->m_state);
            self->SyncTransferCapsule();

            // N02: Inbound trust request handling.
            // New UI (IsP3ShellActive): never steal background focus and never auto-approve;
            // if Control Center is already visible, switch it to Page::Peer in-place without stealing focus,
            // otherwise mark m_pendingTrustRouteOnOpen so opening Control Center lands directly on Page::Peer.
            bool becamePendingTrust = (!self->m_wasPendingTrust && self->m_state.hasPendingTrust);
            self->m_wasPendingTrust = self->m_state.hasPendingTrust;
            if (!self->m_state.hasPendingTrust)
            {
                self->m_pendingTrustRouteOnOpen = false;
            }
            if (becamePendingTrust)
            {
                if (self->IsP3ShellActive())
                {
                    if (self->m_p3ControlCenter && self->m_p3ControlCenter->IsVisible())
                    {
                        self->m_p3NavState.OpenExplicit({ UITransition::Page::Peer }, summary);
                        self->m_p3ControlCenter->PresentRoute(
                            self->m_p3NavState.CurrentRoute(), summary, revision, /*stealFocus=*/false);
                    }
                    else
                    {
                        self->m_pendingTrustRouteOnOpen = true;
                    }
                }
                else if (self->m_transition)
                {
                    self->DispatchUI({ UITransition::Kind::Open, { UITransition::Page::Peer } });
                }
                else
                {
                    self->Show(View::SettingsSynergy);
                }
            }
            return 0;
        }
    }
    catch (hresult_error const& error) { Log::Line(L"WinUI window error: " + std::wstring(error.message())); }
    return DefWindowProcW(hwnd, message, w, l);
}

void App::SyncTransferCapsule()
{
    bool const useGuardedP4bFiles = IsP3ShellActive()
        && m_policy.Permits(UITransition::Page::Files, kP3InstalledBatchesMask);
    std::wstring const currentPeerHostId = m_transferActionGuard.CurrentPeerHostId();
    uint64_t const currentHostGen = m_transferActionGuard.HostGeneration();

    std::vector<TransferHud::CapsuleModel> items;
    int const count = std::clamp(m_state.transferCount, 0, MaxTransferSlots);
    items.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i)
    {
        auto const& slot = m_state.transfers[i];
        if (!slot.capsuleVisible) continue;
        if (slot.phase != 1 && slot.phase != 2 && slot.phase != 3 && slot.phase != 5) continue;
        if (useGuardedP4bFiles && slot.slotId == 0u) continue;

        TransferHud::CapsuleModel model{};
        model.visible = true;
        model.slotId = slot.slotId;
        model.peerHostId = currentPeerHostId;
        model.hostGeneration = currentHostGen;
        model.direction = static_cast<TransferHud::Direction>(slot.direction);
        model.phase = static_cast<TransferHud::Phase>(slot.phase);
        model.manifestFinal = slot.manifestFinal;
        model.isDropFallback = slot.isDropFallback;
        model.fallbackDefaultNotice = slot.isDropFallback;
        model.filesDone = slot.filesDone;
        model.totalFiles = slot.totalFiles;
        model.bytesDone = slot.bytesDone;
        model.totalBytes = slot.totalBytes;
        model.percent = slot.percent;
        model.ewmaBytesPerSec = slot.bytesPerSec;
        model.etaSeconds = slot.etaSeconds;
        model.headline = slot.headline;
        model.errorMessage = slot.error;
        model.firstPath = slot.firstPath;
        model.destDir = slot.destDir;
        items.push_back(std::move(model));
    }

    // 兼容旧单槽投影兜底（仅在旧 UI / Batch 5 未启用时允许 slotId == 0 兜底）
    if (!useGuardedP4bFiles
        && items.empty()
        && m_state.transferCapsuleVisible
        && (m_state.transferPhase == 1 || m_state.transferPhase == 2 || m_state.transferPhase == 3 || m_state.transferPhase == 5))
    {
        TransferHud::CapsuleModel model{};
        model.visible = true;
        model.slotId = 0;
        model.peerHostId = currentPeerHostId;
        model.hostGeneration = currentHostGen;
        model.direction = static_cast<TransferHud::Direction>(m_state.transferDirection);
        model.phase = static_cast<TransferHud::Phase>(m_state.transferPhase);
        model.manifestFinal = m_state.transferManifestFinal;
        model.filesDone = m_state.transferFilesDone;
        model.totalFiles = m_state.transferTotalFiles;
        model.bytesDone = m_state.transferBytesDone;
        model.totalBytes = m_state.transferTotalBytes;
        model.percent = m_state.transferPercent;
        model.ewmaBytesPerSec = m_state.transferBytesPerSec;
        model.etaSeconds = m_state.transferEtaSeconds;
        model.headline = m_state.transferHeadline;
        model.errorMessage = m_state.transferError;
        model.firstPath = m_state.transferFirstPath;
        model.destDir = m_state.transferDestDir;
        items.push_back(std::move(model));
    }

    if (items.empty())
    {
        if (m_transferCapsule && m_transferCapsule->IsVisible())
        {
            m_transferCapsule->HideImmediately();
        }
        return;
    }

    if (!m_transferCapsule)
    {
        m_transferCapsule = std::make_unique<TransferHud::TransferCapsuleHud>();
        auto isP4bFilesGuarded = [this]() {
            return IsP3ShellActive() && m_policy.Permits(UITransition::Page::Files, kP3InstalledBatchesMask);
        };
        m_transferCapsule->OnPauseGuarded = [this, isP4bFilesGuarded](TransferHud::TransferCapsuleHud::ActionTarget const& target) {
            if (isP4bFilesGuarded())
            {
                PerformGuardedTransferAction(
                    UIP4LinkKvmTransfer::TransferActionKind::Pause,
                    target.slotId, target.peerHostId, target.hostGeneration);
                return;
            }
            PostCommand(Command::PauseFileTransfer, static_cast<int>(target.slotId));
        };
        m_transferCapsule->OnResumeGuarded = [this, isP4bFilesGuarded](TransferHud::TransferCapsuleHud::ActionTarget const& target) {
            if (isP4bFilesGuarded())
            {
                PerformGuardedTransferAction(
                    UIP4LinkKvmTransfer::TransferActionKind::Resume,
                    target.slotId, target.peerHostId, target.hostGeneration);
                return;
            }
            PostCommand(Command::ResumeFileTransfer, static_cast<int>(target.slotId));
        };
        m_transferCapsule->OnCancelGuarded = [this, isP4bFilesGuarded](TransferHud::TransferCapsuleHud::ActionTarget const& target) {
            if (isP4bFilesGuarded())
            {
                PerformGuardedTransferAction(
                    UIP4LinkKvmTransfer::TransferActionKind::Cancel,
                    target.slotId, target.peerHostId, target.hostGeneration);
                return;
            }
            PostCommand(Command::CancelFileTransfer, static_cast<int>(target.slotId));
        };
        m_transferCapsule->OnDismissGuarded = [this, isP4bFilesGuarded](TransferHud::TransferCapsuleHud::ActionTarget const& target) {
            if (isP4bFilesGuarded())
            {
                PerformGuardedTransferAction(
                    UIP4LinkKvmTransfer::TransferActionKind::Dismiss,
                    target.slotId, target.peerHostId, target.hostGeneration);
                return;
            }
            PostCommand(Command::DismissTransferCapsule, static_cast<int>(target.slotId));
        };
        m_transferCapsule->OnOpenFolderGuarded = [this, isP4bFilesGuarded](
            TransferHud::TransferCapsuleHud::ActionTarget const& target,
            std::wstring const& firstPath,
            std::wstring const& destDir)
        {
            if (isP4bFilesGuarded())
            {
                PerformGuardedTransferAction(
                    UIP4LinkKvmTransfer::TransferActionKind::RevealResult,
                    target.slotId, target.peerHostId, target.hostGeneration);
                return;
            }
            ClipboardAndFileSync::OpenFolderAndSelectPath(firstPath, destDir);
        };
        m_transferCapsule->OnPause = [this](uint32_t slotId) {
            PostCommand(Command::PauseFileTransfer, static_cast<int>(slotId));
        };
        m_transferCapsule->OnResume = [this](uint32_t slotId) {
            PostCommand(Command::ResumeFileTransfer, static_cast<int>(slotId));
        };
        m_transferCapsule->OnCancel = [this](uint32_t slotId) {
            PostCommand(Command::CancelFileTransfer, static_cast<int>(slotId));
        };
        m_transferCapsule->OnDismiss = [this](uint32_t slotId) {
            PostCommand(Command::DismissTransferCapsule, static_cast<int>(slotId));
        };
        m_transferCapsule->OnOpenFolder = [](uint32_t /*slotId*/, std::wstring const& firstPath, std::wstring const& destDir) {
            ClipboardAndFileSync::OpenFolderAndSelectPath(firstPath, destDir);
        };
        m_transferCapsule->OnOpenMainWindow = [this] {
            if (IsP3ShellActive())
            {
                OpenP3ControlCenterRoute({ UITransition::Page::Files }, false);
            }
            else
            {
                Show(View::Panel);
            }
        };
    }

    m_transferCapsule->SetThemePalette(BuildTransferCapsulePalette());
    m_transferCapsule->UpdateStack(items);
}

void App::ShowHud()
{
    if (!m_hud)
    {
        m_hud = std::make_unique<VolumeHud>();
    }
    // P4a Layout-03 / P4c P2-02: unified HUD theme palette (suppressed under High Contrast).
    m_hud->SetThemePalette(ResolveHudThemePalette());

    RECT const* targetRect = m_state.hudHasTargetRect ? &m_state.hudTargetRect : nullptr;
    wchar_t const* headline = (m_state.hudHeadline[0] != L'\0')
        ? m_state.hudHeadline
        : m_state.selectedName;

    switch (m_state.hudMode)
    {
    case HudMode::Volume:
        m_hud->ShowVolume(m_state.hudValue, m_state.hudMax, m_state.hudMuted, headline, targetRect);
        break;
    case HudMode::Brightness:
        m_hud->ShowBrightness(m_state.hudValue, headline, targetRect);
        break;
    case HudMode::HoldToScreenOff:
        if (m_state.hudRemainingSec <= 0 || m_state.isScreenOff)
        {
            m_hud->HideImmediately();
        }
        else
        {
            m_hud->ShowHoldToScreenOff(
                m_state.hudRemainingSec,
                static_cast<double>(m_state.hudProgressPermille) / 1000.0,
                headline,
                targetRect);
        }
        break;
    case HudMode::InputSwitch:
        m_hud->ShowInputSwitch(m_state.hudHeadline, m_state.hudSubtitle, targetRect);
        break;
    case HudMode::DisplayIdentify:
        m_hud->ShowDisplayIdentify(
            m_state.hudScreenIndex,
            m_state.hudHeadline,
            m_state.hudSubtitle,
            m_state.hudBadge,
            m_state.hudIsPortrait,
            targetRect);
        break;
    case HudMode::DisplayIdentifyAll:
    {
        int const count = (std::min)(m_state.physicalDisplayCount, TrayProtocol::MaxMonitors);
        for (int i = 0; i < count; ++i)
        {
            auto const& slot = m_state.physicalDisplays[i];
            wchar_t const* slotBadge = slot.isBuiltin
                ? L"内置屏"
                : (slot.boundMonitorName[0] != L'\0'
                    ? slot.boundMonitorName
                    : (slot.isPrimary ? L"主屏幕" : L"外接屏"));
            m_hud->ShowDisplayIdentify(
                i + 1,
                slot.title[0] != L'\0' ? slot.title : L"显示器",
                slot.subtitle,
                slotBadge,
                slot.isPortrait,
                &slot.bounds);
        }
        break;
    }
    }
}

void App::Show(View view, std::optional<UITransition::Pane> pane)
{
    if (IsP3ShellActive())
    {
        switch (view)
        {
        case View::Panel:
        case View::TogglePanel:
            if (m_p3ContextMenu && m_p3ContextMenu->IsVisible())
            {
                m_p3ContextMenu->HideMenu();
            }
            EnsureP3QuickPanel();
            if (view == View::Panel) m_p3QuickPanel->ShowPanel();
            else m_p3QuickPanel->TogglePanel();
            return;

        case View::ContextMenu:
            if (m_p3QuickPanel && m_p3QuickPanel->IsVisible())
            {
                m_p3QuickPanel->HidePanel();
            }
            EnsureP3ContextMenu();
            m_p3ContextMenu->ToggleMenu();
            return;

        case View::Settings:
        case View::SettingsSynergy:
        case View::SettingsAudio:
            if (m_p3QuickPanel && m_p3QuickPanel->IsVisible()) m_p3QuickPanel->HidePanel();
            if (m_p3ContextMenu && m_p3ContextMenu->IsVisible()) m_p3ContextMenu->HideMenu();
            if (view == View::SettingsSynergy)
            {
                OpenP3ControlCenterRoute({ UITransition::Page::Peer }, false);
            }
            else if (view == View::SettingsAudio)
            {
                OpenP3ControlCenterRoute({ UITransition::Page::Audio }, false);
            }
            else if (pane.has_value())
            {
                OpenP3ControlCenterRoute({ UIP3Shell::DefaultPageForLegacyPane(*pane) }, false);
            }
            else
            {
                OpenP3ControlCenterNormal();
            }
            return;

        case View::Hud:
        case View::PreviewHud:
            break;
        }
    }

    switch (view)
    {
    case View::Panel:
    case View::TogglePanel:
        if (m_contextMenu && m_contextMenu->IsVisible())
        {
            m_contextMenu->HideMenu();
        }
        EnsurePanel();
        if (view == View::Panel) m_panel->ShowPanel();
        else m_panel->TogglePanel();
        break;

    case View::ContextMenu:
        if (m_panel && m_panel->IsVisible())
        {
            m_panel->HidePanel();
        }
        EnsureContextMenu();
        m_contextMenu->ToggleMenu();
        break;

    case View::Settings:
    case View::SettingsSynergy:
    case View::SettingsAudio:
        if (m_panel && m_panel->IsVisible()) m_panel->HidePanel();
        if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->HideMenu();
        EnsureSettings();
        m_settings->ApplySnapshot(m_state);
        if (view == View::SettingsSynergy)
        {
            m_settings->ShowOnSynergyPane();
        }
        else if (view == View::SettingsAudio)
        {
            m_settings->ShowOnAudioPane();
        }
        else if (pane == UITransition::Pane::Monitors) m_settings->ShowOnMonitorsPane();
        else if (pane == UITransition::Pane::General) m_settings->ShowOnGeneralPane();
        else
        {
            m_settings->Show();
        }
        break;

    case View::Hud:
        ShowHud();
        break;

    case View::PreviewHud:
        if (!m_hud) m_hud = std::make_unique<VolumeHud>();
        m_hud->SetThemePalette(ResolveHudThemePalette());
        m_hud->Show(37, 100, false);
        Log::Line(L"volume HUD preview created");
        break;
    }
}
