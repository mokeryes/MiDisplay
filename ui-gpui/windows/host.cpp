// Isolated, read-only G2 harness. No TrayHost, global hotkeys or device services.
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include "../probe.h"
#include "snapshot.hpp"
#ifdef MIDISPLAY_GPUI_G3
#include "ipc_protocol.hpp"
#include "native_dialogs_win32.hpp"
#include <deque>
#include <optional>
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <psapi.h>
#include <set>
#include <shellapi.h>
#include <string>
#include <vector>

using namespace TrayProtocol;
namespace
{
constexpr UINT Publish = WM_APP + 200, Configure = Publish + 1, Group = Publish + 2;
constexpr UINT Finish = Publish + 3, Edges = Publish + 4;
#ifdef MIDISPLAY_GPUI_G3
std::deque<std::string> pendingJsonCommands;
struct PendingRenamePrompt
{
    uint32_t screenKey{ 0u };
    std::string currentName;
};
std::optional<PendingRenamePrompt> pendingRenamePrompt;
constexpr UINT SubmitJson = WM_APP + 231;
constexpr UINT OpenRenamePrompt = WM_APP + 232;
#endif
HWND endpoint{}, peer{}, foreground{};
DWORD peerPid{};
bool child{}, failed{}, complete{}, preview{};
constexpr UINT TrayEvent = WM_APP + 215, TrayState = WM_APP + 216, Dismiss = WM_APP + 217;
HWND panel{};
NOTIFYICONDATAW tray{};
void updateTray(unsigned status)
{
    constexpr const wchar_t *states[] = {L"在线", L"传输中", L"已暂停", L"跨屏控制", L"已锁定"};
    if (status >= 5)
        return;
    auto text = std::wstring(L"MiDisplay G2 · ") + states[status];
    lstrcpynW(tray.szTip, text.c_str(), 128);
    tray.hIcon = LoadIconW(nullptr, status == 2 ? IDI_WARNING : IDI_APPLICATION);
    Shell_NotifyIconW(NIM_MODIFY, &tray);
}
void menu()
{
    HMENU list = CreatePopupMenu();
    AppendMenuW(list, MF_STRING, 1, L"快捷面板");
    AppendMenuW(list, MF_STRING, 2, L"控制中心");
    AppendMenuW(list, MF_STRING, 3, L"外观与主题");
    AppendMenuW(list, MF_STRING, 4, L"退出 MiDisplay G2");
    POINT at{};
    GetCursorPos(&at);
    SetForegroundWindow(endpoint);
    auto cmd = TrackPopupMenu(list, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, endpoint, nullptr);
    DestroyMenu(list);
    if (cmd == 4)
        PostMessageW(peer, Finish, 0, 0);
    if (cmd >= 1 && cmd <= 3)
    {
        AllowSetForegroundWindow(peerPid);
        if (cmd == 3)
            PostMessageW(peer, WM_APP + 218, 8, 0);
        PostMessageW(peer, Present, static_cast<WPARAM>(cmd == 1 ? View::Panel : View::Settings), 0);
    }
}
unsigned light{}, expected{}, stage{};
std::set<HMONITOR> screens;
// Count resident, non-shareable pages as an early indicator. The production
// TrayMemory PerfMon gate still applies to the real TrayHost separately.
std::optional<size_t> privateBytes(HANDLE process)
{
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    for (size_t n = 8192; n <= 1048576; n *= 2)
    {
        std::vector<ULONG_PTR> storage(n + 1);
        auto ws = reinterpret_cast<PSAPI_WORKING_SET_INFORMATION *>(storage.data());
        if (!QueryWorkingSet(process, ws, static_cast<DWORD>(storage.size() * sizeof(ULONG_PTR))))
        {
            if (GetLastError() == ERROR_BAD_LENGTH)
                continue;
            return {};
        }
        size_t pages = 0;
        for (size_t i = 0; i < ws->NumberOfEntries; ++i)
            if (!ws->WorkingSetInfo[i].Shared)
                ++pages;
        return pages * info.dwPageSize;
    }
    return {};
}
bool matches(HWND hwnd, DWORD pid)
{
    DWORD owner{};
    return pid && GetWindowThreadProcessId(hwnd, &owner) && owner == pid;
}
void fail()
{
    failed = true;
    if (child)
        md_request(6, 0);
    else
        PostQuitMessage(1);
}
void issue(unsigned code, unsigned arg = 0)
{
    if (!md_request(code, arg))
        fail();
}
// The Windows backdrop can show through the transparent GPUI corners.
// Clip to the client area, excluding any non-client frame and corner hit targets.
bool clipPopup(HWND win, unsigned role)
{
    RECT frame{}, client{};
    POINT origin{};
    const auto dpi = GetDpiForWindow(win);
    if (!dpi || !GetWindowRect(win, &frame) || !GetClientRect(win, &client) || !ClientToScreen(win, &origin))
        return false;
    // The HUD client fits the capsule. Use its actual height at the current DPI.
    const int diameter = role == 3 ? client.bottom : 2 * md_panel_radius(client.right, dpi);
    OffsetRect(&client, origin.x - frame.left, origin.y - frame.top);
    // CreateRoundRectRgn excludes the bottom and right edges.
    HRGN region = CreateRoundRectRgn(client.left, client.top, client.right + 1, client.bottom + 1, diameter, diameter);
    if (!region)
        return false;
    if (SetWindowRgn(win, region, TRUE))
        return true; // Windows now owns the region.
    DeleteObject(region);
    return false;
}

void configure(HWND win, unsigned role)
{
    if (!matches(win, GetCurrentProcessId()))
        return fail();
    UINT flags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE;
    RECT rect{};
    GetWindowRect(win, &rect);
    int x = 0, y = 0, width = rect.right - rect.left, height = rect.bottom - rect.top;
    MONITORINFO info{};
    info.cbSize = sizeof info;
    auto monitor = MonitorFromWindow(win, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &info))
        return fail();
    if (role == 1)
    {
        panel = win;
        if (!clipPopup(win, role))
            std::fprintf(stderr, "Could not clip the shortcut panel\n");
        // Anchor to the work area adjacent to the primary taskbar.
        x = info.rcWork.right - width;
        y = info.rcWork.bottom - height;
        if (info.rcWork.top > info.rcMonitor.top)
            y = info.rcWork.top;
        if (info.rcWork.left > info.rcMonitor.left)
            x = info.rcWork.left;
        flags &= ~SWP_NOMOVE;
    }
    if (role == 3 || role == 4)
    {
        if (role == 3 || !preview)
        {
            auto style = GetWindowLongPtrW(win, GWL_EXSTYLE);
            SetWindowLongPtrW(win, GWL_EXSTYLE, style | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED);
            if (!SetLayeredWindowAttributes(win, 0, 255, LWA_ALPHA))
                return fail();
            if (role == 3 && !clipPopup(win, role))
                std::fprintf(stderr, "Could not clip the HUD\n");
        }
        if (role == 4)
        {
            screens.insert(monitor);
            x = info.rcMonitor.left;
            y = info.rcMonitor.top;
            width = info.rcMonitor.right - x;
            height = info.rcMonitor.bottom - y;
            flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
        }
    }
    if (!SetWindowPos(win, role == 2 ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, width, height, flags))
        return fail();
    if (preview)
    {
        if (role == 2 && IsWindowVisible(panel))
            issue(7);
        if (role < 3 || role == 4)
            SetForegroundWindow(win);
        if (role == 3 || role == 16)
            SetTimer(endpoint, role, role == 3 ? 1550 : 4800, nullptr);
    }
    GetClientRect(win, &rect);
    auto dpi = GetDpiForWindow(win);
    std::printf("role=%u dpi=%u client=%ldx%ld\n", role, dpi, rect.right, rect.bottom);
    // Exact dimensions belong to the dual-screen smoke test. A smaller work
    // area or fractional DPI must never terminate an interactive session.
    if (!preview && role == 1)
    {
        if (!dpi)
            return fail();
        const float scale = dpi / 96.f;
        const auto work = info.rcWork;
        const float workWidth = (work.right - work.left) / scale;
        const float workHeight = (work.bottom - work.top) / scale;
        const float zoom = md_layout_scale(workWidth, workHeight);
        if (std::abs(rect.right - std::min(workWidth, 388.f * zoom) * scale) > 1.f ||
            std::abs(rect.bottom - std::min(workHeight, 620.f * zoom) * scale) > 1.f)
            fail();
    }
}
LRESULT CALLBACK receive(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    auto sender = reinterpret_cast<HWND>(w);
    if (!child)
    {
        if (preview && msg == TrayEvent && peer)
        {
            if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU)
            {
                PostMessageW(peer, Dismiss, 0, 0);
                menu();
            }
            if (l == WM_LBUTTONUP || l == NIN_KEYSELECT)
            {
                static DWORD last{};
                DWORD now = GetTickCount();
                if (!last || now - last > GetDoubleClickTime())
                {
                    AllowSetForegroundWindow(peerPid);
                    PostMessageW(peer, Present, static_cast<WPARAM>(View::TogglePanel), 0);
                }
                last = now;
            }
            return 0;
        }
        if (preview && msg == TrayState)
        {
            updateTray(static_cast<unsigned>(w));
            return 0;
        }
        if (msg == Ready && !peer && matches(sender, peerPid))
        {
            peer = sender;
            return PostMessageW(hwnd, Publish, 0, 0);
        }
        if (msg == Publish && matches(peer, peerPid))
        {
            auto data = std::make_unique<Snapshot>();
            data->backlight = preview ? 72 : 63;
            COPYDATASTRUCT packet{SnapshotId, sizeof(Snapshot), data.get()};
            DWORD_PTR ok{};
            if (!SendMessageTimeoutW(peer, WM_COPYDATA, reinterpret_cast<WPARAM>(hwnd),
                                     reinterpret_cast<LPARAM>(&packet), SMTO_ABORTIFHUNG, 150, &ok) ||
                !ok)
                fail();
            else
                PostMessageW(peer, Present, static_cast<WPARAM>(View::Panel), 1);
            return 0;
        }
        if (msg == Retire && sender == peer && matches(peer, peerPid))
        {
            // Keep the same UI alive after dismissal, then test an explicit exit.
            SetTimer(hwnd, Finish, 1500, nullptr);
            return 1;
        }
        if (msg == WM_TIMER && w == Finish && matches(peer, peerPid))
        {
            KillTimer(hwnd, Finish);
            auto process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, peerPid);
            if (!process)
                return fail(), 0;
            auto host = privateBytes(GetCurrentProcess()), ui = privateBytes(process);
            CloseHandle(process);
            if (!host || !ui)
                return fail(), 0;
            auto total = *host + *ui;
            std::printf("hidden private KiB: simulator=%zu gpui=%zu total=%zu below15MiB=%d\n", *host / 1024,
                        *ui / 1024, total / 1024, total < 15 * 1024 * 1024);
            complete = true;
            PostMessageW(peer, Finish, 0, 0);
            return 1;
        }
    }
    else
    {
#ifdef MIDISPLAY_GPUI_G3
        if (msg == SubmitJson)
        {
            if (pendingJsonCommands.empty())
                return 0;
            std::string payload = std::move(pendingJsonCommands.front());
            pendingJsonCommands.pop_front();
            if (matches(peer, peerPid) && !payload.empty() &&
                payload.size() <= MiDisplay::GpuiIpc::kMaxGpuiCommandJsonBytes)
            {
                COPYDATASTRUCT packet{
                    GpuiCommandJsonId,
                    static_cast<DWORD>(payload.size()),
                    payload.data()
                };
                DWORD_PTR ok{};
                SendMessageTimeoutW(
                    peer,
                    WM_COPYDATA,
                    reinterpret_cast<WPARAM>(hwnd),
                    reinterpret_cast<LPARAM>(&packet),
                    SMTO_ABORTIFHUNG,
                    1200,
                    &ok);
            }
            if (!pendingJsonCommands.empty())
            {
                PostMessageW(hwnd, SubmitJson, 0, 0);
            }
            return 0;
        }
        if (msg == OpenRenamePrompt)
        {
            if (!pendingRenamePrompt.has_value())
                return 0;
            auto reqInfo = std::move(*pendingRenamePrompt);
            pendingRenamePrompt.reset();
            MiDisplay::Win32Dialogs::PromptRequest promptReq{};
            promptReq.kind = MiDisplay::Win32Dialogs::PromptKind::Text;
            promptReq.title = L"重命名显示器";
            promptReq.message = L"请输入新的显示器名称：";
            promptReq.initialValue = MiDisplay::Win32Dialogs::Utf8ToWide(reqInfo.currentName);
            promptReq.maxChars = 64u;
            auto res = MiDisplay::Win32Dialogs::ShowNativePrompt(nullptr, promptReq);
            if (res.confirmed && !res.utf8Value.empty())
            {
                const size_t clamped = (std::min)(res.utf8Value.size(), size_t(64u));
                md_name(
                    reqInfo.screenKey,
                    reinterpret_cast<const uint8_t*>(res.utf8Value.data()),
                    clamped);
            }
            return 0;
        }
#endif
        if (preview && msg == Dismiss)
        {
            issue(7);
            return 0;
        }
        if (preview && msg == WM_APP + 218)
        {
            issue(12, static_cast<unsigned>(w));
            return 0;
        }
        if (preview && msg == WM_TIMER && (w == 3 || w == 16))
        {
            KillTimer(hwnd, w);
            issue(w == 3 ? 8 : 17);
            return 0;
        }
        if (preview && msg == WM_ACTIVATEAPP && !w && IsWindowVisible(panel))
            issue(7);
        if (msg == WM_COPYDATA)
        {
            auto data = reinterpret_cast<const COPYDATASTRUCT *>(l);
            if (!data || sender != peer || !matches(sender, peerPid))
                return FALSE;
#ifdef MIDISPLAY_GPUI_G3
            if (data->dwData != GpuiSnapshotJsonId ||
                data->lpData == nullptr ||
                data->cbData == 0 ||
                data->cbData > kMaxGpuiSnapshotJsonBytes)
            {
                return FALSE;
            }
            return md_live_snapshot(
                static_cast<const uint8_t *>(data->lpData),
                static_cast<uintptr_t>(data->cbData)) ? TRUE : FALSE;
#else
            auto value = brightness(data->dwData, data->lpData, data->cbData);
            if (!value)
                return FALSE;
            light = *value;
            return PostMessageW(hwnd, StateChanged, 0, 0);
#endif
        }
        if (msg == StateChanged)
        {
            issue(11, light);
            return 0;
        }
        if (msg == Present)
        {
            switch (static_cast<View>(w))
            {
            case View::TogglePanel:
                issue(IsWindowVisible(panel) ? 7 : 1);
                break;
            case View::Panel:
                issue(1);
                break;
            case View::SettingsAudio: issue(12,7);issue(2);break;
            case View::SettingsSynergy: issue(12,3);issue(2);break;
            case View::ContextMenu: issue(1);break;
            case View::Settings:
                issue(2);
                break;
            case View::Hud:
                issue(3);
                break;
            default:
                return FALSE;
            }
            return TRUE;
        }
        if (msg == Configure)
        {
            configure(reinterpret_cast<HWND>(l), static_cast<unsigned>(w));
            return 0;
        }
        if (msg == Group)
        {
            if (preview)
                return 0;
            if (w != ++stage || light != 63 || !l)
                return fail(), 0;
            if (w == 1)
                PostMessageW(hwnd, Present, static_cast<WPARAM>(View::Settings), 2);
            if (w == 2)
                PostMessageW(hwnd, Present, static_cast<WPARAM>(View::Hud), 3);
            if (w == 3)
                issue(4);
            if (w == 4)
            {
                if (screens.size() != expected || expected < 2 || foreground != GetForegroundWindow())
                    fail();
                else
                    SetTimer(hwnd, Edges, 1200, nullptr);
            }
            return 0;
        }
        if (msg == WM_TIMER && w == Edges)
        {
            KillTimer(hwnd, Edges);
            issue(5);
            return 0;
        }
        if (msg == Finish)
        {
            complete = true;
            issue(6);
            return 0;
        }
        if (msg == WM_POWERBROADCAST && w == PBT_APMSUSPEND)
            issue(5);
    }
    if (msg == WM_TIMER && w == 1)
    {
        if (child && !matches(peer, peerPid))
            fail();
        if (!child && peer && !complete && !matches(peer, peerPid))
            fail();
        return 0;
    }
    if (msg == WM_TIMER && w == 2)
    {
        fail();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}
void events(uint32_t code, uintptr_t raw, uint32_t value)
{
#ifdef MIDISPLAY_GPUI_G3
    if (code == 120 && raw && value > 0 && value <= MiDisplay::GpuiIpc::kMaxGpuiCommandJsonBytes)
    {
        if (pendingJsonCommands.size() >= MiDisplay::GpuiIpc::kMaxPendingCommandQueue)
        {
            pendingJsonCommands.pop_front();
        }
        pendingJsonCommands.emplace_back(reinterpret_cast<const char *>(raw), value);
        PostMessageW(endpoint, SubmitJson, 0, 0);
        return;
    }
    if (code == 109 && raw)
    {
        pendingRenamePrompt = PendingRenamePrompt{
            value,
            std::string(reinterpret_cast<const char *>(raw))
        };
        PostMessageW(endpoint, OpenRenamePrompt, 0, 0);
        return;
    }
    if (code == 101 && matches(peer, peerPid))
        PostMessageW(peer, UINT(Command::Exit), reinterpret_cast<WPARAM>(endpoint), 0);
#endif
    if (code == 100)
    {
        expected = value;
        if (preview)
        {
            DWORD data{}, size = sizeof data;
            if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\MiDisplayG2", L"Preferences", RRF_RT_REG_DWORD, nullptr,
                             &data, &size) == ERROR_SUCCESS)
                issue(13, data);
        }
        foreground = GetForegroundWindow();
        DWORD_PTR ok{};
        if (!SendMessageTimeoutW(peer, Ready, reinterpret_cast<WPARAM>(endpoint), 0, SMTO_ABORTIFHUNG, 3000, &ok) ||
            !ok)
            fail();
    }
    else if ((code >= 1 && code <= 4) || code == 16)
        PostMessageW(endpoint, Configure, code, static_cast<LPARAM>(raw));
    else if (code == 105)
        PostMessageW(endpoint, Group, value, static_cast<LPARAM>(raw));
    else if (code == 106 && preview)
    {
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\MiDisplayG2", L"Preferences", REG_DWORD, &value, sizeof value);
    }
    else if (code == 107 && preview)
        PostMessageW(peer, TrayState, value, 0);
    else if (code == 102 && value == 5 && !preview)
        PostMessageW(peer, Retire, reinterpret_cast<WPARAM>(endpoint), 0);
    else if (code == 104)
        fail();
}
} // namespace
int wmain(int argc, wchar_t **argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#ifdef MIDISPLAY_GPUI_G3
    if(argc!=4||wcscmp(argv[1],L"--g3"))return 2;
    child=true;preview=true;
#else
    preview = (argc == 2 && !wcscmp(argv[1], L"--preview")) || (argc == 5 && !wcscmp(argv[4], L"--preview"));
    child = (argc == 4 || (argc == 5 && preview)) && !wcscmp(argv[1], L"--ui");
    if (!child && (argc != 2 || (!preview && wcscmp(argv[1], L"--smoke"))))
        return 2;
    #endif
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = receive;
    wc.lpszClassName = L"MiDisplayG2Probe";
    if (!RegisterClassW(&wc))
        return 3;
    endpoint = CreateWindowW(wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!endpoint || !SetTimer(endpoint, 1, 500, nullptr) || (!preview && !SetTimer(endpoint, 2, 30000, nullptr)))
        return 4;
    if (child)
    {
        peerPid = wcstoul(argv[2], nullptr, 10);
        peer = reinterpret_cast<HWND>(wcstoull(argv[3], nullptr, 10));
        if (!matches(peer, peerPid))
            return 5;
        md_run(events);
        return failed || (!preview && !complete);
    }
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, 32768))
        return 6;
    std::wstring args = L"\"" + std::wstring(exe) + L"\" --ui " + std::to_wstring(GetCurrentProcessId()) + L" " +
                        std::to_wstring(reinterpret_cast<uintptr_t>(endpoint));
    if (preview)
    {
        args += L" --preview";
        tray.cbSize = sizeof tray;
        tray.hWnd = endpoint;
        tray.uID = 1;
        tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        tray.uCallbackMessage = TrayEvent;
        tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        if (!Shell_NotifyIconW(NIM_ADD, &tray))
            return 9;
        updateTray(1);
    }
    // Reconnect with a new PID and a fresh Ready/Snapshot after the first UI exits.
    for (int cycle = 0; cycle < (preview ? 1 : 2); ++cycle)
    {
        complete = false;
        peer = nullptr;
        std::wstring command = args;
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
            return 7;
        peerPid = pi.dwProcessId;
        std::printf("UI PID %lu\n", peerPid);
        CloseHandle(pi.hThread);
        MSG msg{};
        while (!failed && MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, 32000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1)
        {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&msg);
        }
        DWORD result{};
        if (!GetExitCodeProcess(pi.hProcess, &result) || result != 0)
            failed = true;
        CloseHandle(pi.hProcess);
        if (preview)
            Shell_NotifyIconW(NIM_DELETE, &tray);
        if (failed || (!preview && !complete))
            return 8;
        std::printf("UI session %d passed\n", cycle + 1);
    }
    return 0;
}
