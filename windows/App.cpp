#include "pch.h"
#include "App.h"
#include "ClipboardAndFileSync.h"
#include "Log.h"
#include "TrayIcon.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Xaml;
using namespace TrayProtocol;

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
        m_transition = std::make_unique<UITransition::Store>(reinterpret_cast<uintptr_t>(m_endpoint));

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

LRESULT App::Request(UINT message, LPARAM value)
{
    DWORD_PTR result{};
    if (!SendMessageTimeoutW(m_tray, message, reinterpret_cast<WPARAM>(m_endpoint), value,
        SMTO_ABORTIFHUNG, 1000, &result)) return 0;
    return static_cast<LRESULT>(result);
}

void App::PostCommand(Command cmd, int value)
{
    if (m_transition && cmd == Command::Refresh)
    {
        DispatchUI({UITransition::Kind::Refresh});
        return;
    }
    PostMessageW(m_tray, UINT(cmd), reinterpret_cast<WPARAM>(m_endpoint), value);
}

void App::DispatchUI(UITransition::Action action)
{
    // Never retry an action after handing it off. A device write has no P1 sink.
    auto present = [this](UITransition::Action const& request) {
        using namespace UITransition;
        if (request.kind == Kind::Refresh)
            return PostMessageW(m_tray, UINT(Command::Refresh), reinterpret_cast<WPARAM>(m_endpoint), 0) != FALSE;
        if (request.kind != Kind::Open) return false;
        return m_presenters.Present(request.route, m_policy, [this](UITransition::Pane pane) {
            switch (pane)
            {
            case UITransition::Pane::Synergy: Show(View::SettingsSynergy); break;
            case UITransition::Pane::Audio: Show(View::SettingsAudio); break;
            default: Show(View::Settings, pane); break;
            }
            return true;
        });
    };
    if (m_transition) m_transition->Dispatch(m_transition->Issue(std::move(action)), present);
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
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->HideMenu();
    if (m_panel && m_panel->IsVisible()) m_panel->HidePanel();
    if (m_settings) m_settings->Hide();
    if (m_hud) m_hud->HideImmediately();
    if (m_transferCapsule) m_transferCapsule->HideImmediately();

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
        if (m_transition) DispatchUI({UITransition::Kind::Open, {UITransition::Page::Audio}});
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
        size_t n = std::min(ip.size(), std::size(payload.ip) - 1);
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
    EnsurePanel();
    EnsureContextMenu();
}

LRESULT CALLBACK App::MessageProc(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    auto self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, message, w, l);
    if (message == WM_NCDESTROY)
    {
        self->m_transition.reset();
        self->m_policy = {};
        if (self->m_endpoint == hwnd) self->m_endpoint = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, message, w, l);
    }
    if (message == WM_COPYDATA)
    {
        auto data = reinterpret_cast<COPYDATASTRUCT const*>(l);
        if (reinterpret_cast<HWND>(w) != self->m_tray || !data || data->dwData != SnapshotId ||
            data->cbData != sizeof(Snapshot) || !data->lpData) return FALSE;
        memcpy(&self->m_state, data->lpData, sizeof(Snapshot));
        if (!self->m_updateQueued) self->m_updateQueued = PostMessageW(hwnd, StateChanged, 0, 0) != FALSE;
        return TRUE;
    }
    try
    {
        if (message == Present)
        {
            self->Show(static_cast<View>(w));
            return 0;
        }
        if (message == StateChanged)
        {
            self->m_updateQueued = false;
            if (self->m_transition)
                self->m_transition->Receive(UITransition::Project(self->m_state),
                    reinterpret_cast<uintptr_t>(hwnd), ++self->m_delivery);
            self->PrewarmResidentViews();
            if (self->m_panel) self->m_panel->ApplyState();
            if (self->m_contextMenu) self->m_contextMenu->ApplyState();
            if (self->m_settings) self->m_settings->ApplySnapshot(self->m_state);
            self->SyncTransferCapsule();

            // 首次来连信任请求自动置顶 SettingsWindow -> Pane::Synergy，避免用户停在托盘漏看确认横幅
            bool becamePendingTrust = (!self->m_wasPendingTrust && self->m_state.hasPendingTrust);
            self->m_wasPendingTrust = self->m_state.hasPendingTrust;
            if (becamePendingTrust)
            {
                if (self->m_transition) self->DispatchUI({UITransition::Kind::Open, {UITransition::Page::Peer}});
                else self->Show(View::SettingsSynergy);
            }
            return 0;
        }
    }
    catch (hresult_error const& error) { Log::Line(L"WinUI window error: " + std::wstring(error.message())); }
    return DefWindowProcW(hwnd, message, w, l);
}

void App::SyncTransferCapsule()
{
    std::vector<TransferHud::CapsuleModel> items;
    int const count = std::clamp(m_state.transferCount, 0, MaxTransferSlots);
    items.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i)
    {
        auto const& slot = m_state.transfers[i];
        if (!slot.capsuleVisible) continue;
        if (slot.phase != 1 && slot.phase != 2 && slot.phase != 3 && slot.phase != 5) continue;

        TransferHud::CapsuleModel model{};
        model.visible = true;
        model.slotId = slot.slotId;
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

    // 兼容旧单槽投影兜底（transferCount == 0 但顶层镜像仍有可见任务时）
    if (items.empty()
        && m_state.transferCapsuleVisible
        && (m_state.transferPhase == 1 || m_state.transferPhase == 2 || m_state.transferPhase == 3 || m_state.transferPhase == 5))
    {
        TransferHud::CapsuleModel model{};
        model.visible = true;
        model.slotId = 0;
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
            Show(View::Panel);
        };
    }

    m_transferCapsule->UpdateStack(items);
}

void App::ShowHud()
{
    if (!m_hud)
    {
        m_hud = std::make_unique<VolumeHud>();
    }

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
        int const count = std::min(m_state.physicalDisplayCount, TrayProtocol::MaxMonitors);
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
        m_hud->Show(37, 100, false);
        Log::Line(L"volume HUD preview created");
        break;
    }
}
