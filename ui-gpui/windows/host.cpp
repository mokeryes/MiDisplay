// Production GPUI Win32 host (`MiDisplayUI.exe`) + G2 smoke harness compatibility.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include "../probe.h"
#include "bridge_preferences.hpp"
#include "display_names.hpp"
#include "ipc_protocol.hpp"
#include "native_dialogs_win32.hpp"
#include "snapshot.hpp"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <memory>
#include <optional>
#include <psapi.h>
#include <set>
#include <shellapi.h>
#include <string>
#include <string_view>
#include <vector>

#ifndef IDI_APPICON
#define IDI_APPICON 1
#endif

using namespace TrayProtocol;
namespace
{
constexpr UINT Publish = WM_APP + 200, Configure = Publish + 1, Group = Publish + 2;
constexpr UINT Finish = Publish + 3, Edges = Publish + 4;
constexpr UINT SubmitJson = WM_APP + 231;
constexpr UINT OpenRenamePrompt = WM_APP + 232;
constexpr UINT TrayEvent = WM_APP + 215, TrayState = WM_APP + 216, Dismiss = WM_APP + 217;

constexpr wchar_t kPrefsRegSubkey[] = L"Software\\Wuhan\\MiDisplay";
constexpr wchar_t kPrefsRegValue[] = L"GpuiPreferences";

struct PendingRenamePrompt
{
    uint32_t screenKey{ 0u }; // Full unsigned handle, including the topology flag.
    std::string currentName;
    uint64_t session{};
    uint32_t generation{};
};

std::deque<std::string> pendingJsonCommands;
std::optional<PendingRenamePrompt> pendingRenamePrompt;
std::optional<RECT> lastHudTargetRect;
uint64_t lastSnapshotSession{ 0u };
uint32_t lastSnapshotGeneration{ 0u };

constexpr UINT_PTR kPanelSubclassId = 0x4D440001u;
constexpr UINT_PTR kCenterSubclassId = 0x4D440002u;

HWND endpoint{}, peer{}, foreground{};
HWND panel{}, centerWin{};
DWORD peerPid{};
int modalDialogDepth{};
bool child{}, liveMode{}, failed{}, complete{}, preview{};

struct ModalDialogGuard
{
    ModalDialogGuard() noexcept { ++modalDialogDepth; }
    ~ModalDialogGuard() noexcept { --modalDialogDepth; }
    ModalDialogGuard(const ModalDialogGuard&) = delete;
    ModalDialogGuard& operator=(const ModalDialogGuard&) = delete;
};
unsigned light{}, expected{}, stage{};
std::set<HMONITOR> screens;
NOTIFYICONDATAW tray{};

bool EnvEquals(wchar_t const* name, wchar_t expectedChar)
{
    wchar_t value[8]{};
    return GetEnvironmentVariableW(name, value, 8) == 1 && value[0] == expectedChar;
}

bool KeepHudPreviewVisible()
{
    return EnvEquals(L"MIDISPLAY_PREVIEW_HUD", L'1') || EnvEquals(L"MONITORSWITCH_PREVIEW_HUD", L'1');
}

bool KeepPanelVisibleOnDeactivate()
{
    return EnvEquals(L"MIDISPLAY_NO_AUTO_HIDE", L'1') || EnvEquals(L"MONITORSWITCH_NO_AUTO_HIDE", L'1');
}

void CALLBACK OnTrayExit(PTP_CALLBACK_INSTANCE, void*, PTP_WAIT, TP_WAIT_RESULT)
{
    TerminateProcess(GetCurrentProcess(), 0);
}

void CloseTrayWatch(PTP_WAIT wait)
{
    if (!wait) return;
    SetThreadpoolWait(wait, nullptr, nullptr);
    WaitForThreadpoolWaitCallbacks(wait, TRUE);
    CloseThreadpoolWait(wait);
}

bool ExtractUintField(std::string_view json, std::string_view keyPattern, uint64_t& out) noexcept
{
    size_t const pos = json.find(keyPattern);
    if (pos == std::string_view::npos) return false;
    size_t i = pos + keyPattern.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t')) ++i;
    if (i >= json.size() || json[i] < '0' || json[i] > '9') return false;
    uint64_t val = 0;
    while (i < json.size() && json[i] >= '0' && json[i] <= '9')
    {
        val = val * 10u + static_cast<uint64_t>(json[i] - '0');
        ++i;
    }
    out = val;
    return true;
}

void TrackSnapshotMeta(const char* data, size_t len) noexcept
{
    if (!data || len == 0) return;
    std::string_view full(data, len);
    std::string_view head(data, (std::min)(len, size_t(256u)));
    uint64_t sess = 0u;
    uint64_t gen = 0u;
    if (ExtractUintField(head, "\"session\":", sess) && sess > 0u)
    {
        lastSnapshotSession = sess;
    }
    if (ExtractUintField(head, "\"generation\":", gen) && gen > 0u && gen <= 0xFFFFFFFFu)
    {
        lastSnapshotGeneration = static_cast<uint32_t>(gen);
    }
    if (auto rect = MiDisplay::GpuiIpc::ExtractLevelTargetRectFromSnapshotJson(full))
    {
        lastHudTargetRect = RECT{ (*rect)[0], (*rect)[1], (*rect)[2], (*rect)[3] };
    }
    else
    {
        lastHudTargetRect.reset();
    }
}

bool matches(HWND hwnd, DWORD pid)
{
    DWORD owner{};
    return pid && GetWindowThreadProcessId(hwnd, &owner) && owner == pid;
}

bool SendJsonToTray(HWND senderHwnd, const std::string& payload)
{
    if (!matches(peer, peerPid) || payload.empty() ||
        payload.size() > MiDisplay::GpuiIpc::kMaxGpuiIdentifyJsonBytes)
    {
        return false;
    }
    COPYDATASTRUCT packet{
        GpuiCommandJsonId,
        static_cast<DWORD>(payload.size()),
        const_cast<char*>(payload.data())
    };
    DWORD_PTR ok{};
    return SendMessageTimeoutW(
        peer,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(senderHwnd),
        reinterpret_cast<LPARAM>(&packet),
        SMTO_ABORTIFHUNG,
        1200,
        &ok) && ok != 0;
}

MiDisplay::Win32Dialogs::PromptResult PromptDisplayName(HWND owner, std::string_view initial = {})
{
    using namespace MiDisplay::Win32Dialogs;
    PromptRequest request{};
    request.title = L"重命名显示器";
    request.message = L"请输入新的显示器名称（最多 16 个字符）";
    request.initialValue = Utf8ToWide(initial);
    // Win32 limits UTF-16 units. Leave room for a full extra scalar to
    // report an overlong paste instead of silently saving a truncated name.
    request.maxChars = 2u * (MiDisplay::GpuiIpc::kDisplayNameMaxCodePoints + 1u);
    for (;;)
    {
        auto result = ShowNativePrompt(owner, request);
        if (!result.confirmed) return {};
        if (auto name = MiDisplay::GpuiIpc::NormalizeDisplayName(result.utf8Value))
        {
            return { true, *name };
        }
        request.initialValue = Utf8ToWide(result.utf8Value);
        request.message = L"请输入 1–16 个字符，不能包含 < > && \" '";
    }
}

std::string MakeCancelledCommandJson(const MiDisplay::GpuiIpc::CommandJson& orig)
{
    MiDisplay::GpuiIpc::CommandJson c = orig;
    c.op = "pref.cancelled";
    c.value = 0u;
    c.text.clear();
    c.text2.clear();
    auto built = MiDisplay::GpuiIpc::BuildCommandJson(c);
    return built.value_or(std::string{});
}

struct HotkeySuspendGuard
{
    HWND trayWindow{};
    HWND senderWindow{};
    bool active{ false };

    HotkeySuspendGuard(HWND targetTray, HWND sender) noexcept
        : trayWindow(targetTray), senderWindow(sender)
    {
        if (matches(trayWindow, peerPid) && senderWindow)
        {
            DWORD_PTR ignored{};
            SendMessageTimeoutW(
                trayWindow,
                static_cast<UINT>(Command::SetHotkeysSuspended),
                reinterpret_cast<WPARAM>(senderWindow),
                static_cast<LPARAM>(1),
                SMTO_ABORTIFHUNG,
                500,
                &ignored);
            active = true;
        }
    }

    ~HotkeySuspendGuard() noexcept
    {
        if (active && matches(trayWindow, peerPid) && senderWindow)
        {
            DWORD_PTR ignored{};
            SendMessageTimeoutW(
                trayWindow,
                static_cast<UINT>(Command::SetHotkeysSuspended),
                reinterpret_cast<WPARAM>(senderWindow),
                static_cast<LPARAM>(0),
                SMTO_ABORTIFHUNG,
                500,
                &ignored);
        }
    }

    HotkeySuspendGuard(const HotkeySuspendGuard&) = delete;
    HotkeySuspendGuard& operator=(const HotkeySuspendGuard&) = delete;
};

// Intercepts interactive UI ops on the Win32 UI thread (never inside MDProbeEvent!)
// and enriches the CommandJson with user input before forwarding to MiDisplay.exe.
std::string ProcessInteractiveCommand(HWND ownerHwnd, const std::string& rawJson)
{
    auto parsed = MiDisplay::GpuiIpc::ParseCommandJson(rawJson);
    if (!parsed)
    {
        return rawJson;
    }
    const std::string& op = parsed->op;
    HWND const dialogOwner = (centerWin && IsWindowVisible(centerWin)) ? centerWin : ownerHwnd;

    // 1. Confirmation dialogs for destructive or disruptive ops ("swap"/"rebuild" already confirmed in GPUI live::confirm)
    if (op == "forget" || op == "learn" ||
        op == "portRemove" || op == "portReset" || op == "unbind" || op == "restart" ||
        op == "peer.forget" || op == "pref.clear" || op == "pref.install")
    {
        ModalDialogGuard modalGuard;
        MiDisplay::Win32Dialogs::PromptRequest req{};
        req.kind = MiDisplay::Win32Dialogs::PromptKind::Confirm;
        if (op == "forget")
        {
            req.title = L"删除离线配置";
            req.message = L"确定删除此离线显示器的保存配置吗？";
        }
        else if (op == "learn")
        {
            req.title = L"试切输入端口";
            req.message = L"即将向显示器发送切源指令。请确认可以使用显示器按键切回当前画面。";
        }
        else if (op == "portRemove")
        {
            req.title = L"移除输入端口";
            req.message = L"确定移除此自定义输入端口吗？";
        }
        else if (op == "portReset")
        {
            req.title = L"还原默认端口";
            req.message = L"确定将输入端口列表还原为默认值吗？";
        }
        else if (op == "unbind")
        {
            req.title = L"解绑显示器";
            req.message = L"确定解除此显示器与当前设备的绑定关系吗？";
        }
        else if (op == "restart")
        {
            req.title = L"重启 ADB 服务";
            req.message = L"确定重启 ADB 服务吗？重启期间无线控制会短暂中断。";
        }
        else if (op == "peer.forget")
        {
            req.title = L"移除已信任设备";
            req.message = L"确定从信任列表中移除该设备吗？";
        }
        else if (op == "pref.clear")
        {
            req.title = L"清空诊断日志";
            req.message = L"确定清空本地保存的所有诊断日志吗？";
        }
        else
        {
            req.title = L"下载并安装更新";
            req.message = L"即将下载、校验并静默覆盖升级 MiDisplay，安装期间应用将自动重启。是否继续？";
        }
        auto res = MiDisplay::Win32Dialogs::ShowNativePrompt(dialogOwner, req);
        return res.confirmed ? rawJson : MakeCancelledCommandJson(*parsed);
    }

    // 2. Single-field text prompts (layout.topo.portLabel ONLY prompts when value == 0 && text.empty(); presets 1..7 pass through)
    if (op == "address" || op == "inches" || op == "portAdd" || op == "portEdit" ||
        op == "peer.manual" || op == "profileName" ||
        (op == "layout.topo.portLabel" && parsed->value == 0u))
    {
        if (!parsed->text.empty())
        {
            return rawJson;
        }
        ModalDialogGuard modalGuard;
        MiDisplay::Win32Dialogs::PromptRequest req{};
        req.kind = MiDisplay::Win32Dialogs::PromptKind::Text;
        if (op == "address")
        {
            req.title = L"输入无线 ADB 地址";
            req.message = L"请输入显示器 IP 或 IP:端口（如 192.168.1.50:5555）：";
            req.maxChars = 64u;
        }
        else if (op == "inches")
        {
            req.title = L"设置屏幕对角线尺寸";
            req.message = L"请输入对角线英寸（5.0–200.0，留空恢复自动检测）：";
            req.maxChars = 16u;
        }
        else if (op == "portAdd")
        {
            req.title = L"添加自定义输入端口";
            req.message = L"请输入名称与端口码（例如：USB-C=0x1B 或 0x11）：";
            req.maxChars = 64u;
        }
        else if (op == "portEdit")
        {
            req.title = L"编辑端口名称";
            req.message = L"请输入新的输入端口显示名称：";
            req.maxChars = 48u;
        }
        else if (op == "peer.manual")
        {
            req.title = L"手动连接协同设备";
            req.message = L"请输入对端电脑的局域网 IP 地址：";
            req.maxChars = 64u;
        }
        else if (op == "layout.topo.portLabel")
        {
            req.title = L"编辑接口标签";
            req.message = L"请输入接口显示名称（如 DP 1、HDMI 2、USB-C）：";
            req.maxChars = 32u;
        }
        auto res = op == "profileName" ? PromptDisplayName(dialogOwner)
                                       : MiDisplay::Win32Dialogs::ShowNativePrompt(dialogOwner, req);
        if (!res.confirmed)
        {
            return MakeCancelledCommandJson(*parsed);
        }
        auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
        return updated.value_or(MakeCancelledCommandJson(*parsed));
    }

    // 3. BLE pairing token prompt (manual value == 0: dual-field; discovered device value != 0: SecretToken)
    if (op == "pair" && parsed->text2.empty())
    {
        ModalDialogGuard modalGuard;
        if (parsed->value == 0u)
        {
            MiDisplay::Win32Dialogs::DualFieldRequest req{};
            req.title = L"手动蓝牙配对";
            req.label1 = L"设备短 ID（8 位十六进制，可留空自动识别）：";
            req.label2 = L"配对密钥 Token：";
            req.maskField2 = true;
            auto res = MiDisplay::Win32Dialogs::ShowDualFieldPrompt(dialogOwner, req);
            if (!res.confirmed)
            {
                if (!res.utf8Value2.empty())
                {
                    SecureZeroMemory(res.utf8Value2.data(), res.utf8Value2.size());
                }
                return MakeCancelledCommandJson(*parsed);
            }
            auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, res.utf8Value1, res.utf8Value2);
            if (!res.utf8Value2.empty())
            {
                SecureZeroMemory(res.utf8Value2.data(), res.utf8Value2.size());
            }
            return updated.value_or(MakeCancelledCommandJson(*parsed));
        }

        MiDisplay::Win32Dialogs::PromptRequest req{};
        req.kind = MiDisplay::Win32Dialogs::PromptKind::SecretToken;
        req.title = L"蓝牙配对密钥";
        req.message = L"请输入该蓝牙设备的配对密钥 Token：";
        req.maxChars = 64u;
        auto res = MiDisplay::Win32Dialogs::ShowNativePrompt(dialogOwner, req);
        if (!res.confirmed)
        {
            if (!res.utf8Value.empty())
            {
                SecureZeroMemory(res.utf8Value.data(), res.utf8Value.size());
            }
            return MakeCancelledCommandJson(*parsed);
        }
        auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, parsed->text, res.utf8Value);
        if (!res.utf8Value.empty())
        {
            SecureZeroMemory(res.utf8Value.data(), res.utf8Value.size());
        }
        return updated.value_or(MakeCancelledCommandJson(*parsed));
    }

    // 4. Folder picker for default receive directory
    if (op == "peer.choose" && parsed->text.empty())
    {
        ModalDialogGuard modalGuard;
        auto res = MiDisplay::Win32Dialogs::ShowFolderPickerDialog(dialogOwner, L"选择默认接收目录");
        if (!res.confirmed || res.utf8Value.empty())
        {
            return MakeCancelledCommandJson(*parsed);
        }
        auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
        return updated.value_or(MakeCancelledCommandJson(*parsed));
    }

    // 5. Save file dialog for exporting diagnostic logs
    if (op == "pref.export" && parsed->text.empty())
    {
        ModalDialogGuard modalGuard;
        auto res = MiDisplay::Win32Dialogs::ShowSaveLogFileDialog(dialogOwner);
        if (!res.confirmed || res.utf8Value.empty())
        {
            return MakeCancelledCommandJson(*parsed);
        }
        auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
        return updated.value_or(MakeCancelledCommandJson(*parsed));
    }

    // 6. Hotkey capture dialogs (Soft KVM toggle F1-F12 + S05 brightness up/down F1-F24)
    if ((op == "peer.record" || op == "pref.recordBrightnessUp" || op == "pref.recordBrightnessDown") &&
        parsed->text.empty())
    {
        ModalDialogGuard modalGuard;
        HotkeySuspendGuard suspendGuard(peer, ownerHwnd);
        std::wstring_view title = L"录制快捷键";
        bool const allowF13ToF24 = (op != "peer.record");
        if (op == "peer.record") title = L"录制跨屏快捷键";
        else if (op == "pref.recordBrightnessUp") title = L"录制增加亮度快捷键";
        else if (op == "pref.recordBrightnessDown") title = L"录制降低亮度快捷键";

        auto res = MiDisplay::Win32Dialogs::ShowHotkeyCaptureDialog(dialogOwner, title, allowF13ToF24);
        if (!res.confirmed || res.spec.empty())
        {
            return MakeCancelledCommandJson(*parsed);
        }
        auto updated = MiDisplay::GpuiIpc::AppendTextFieldsToCommandJson(rawJson, res.spec);
        return updated.value_or(MakeCancelledCommandJson(*parsed));
    }

    return rawJson;
}

HICON LoadAppIcon(int width, int height)
{
    HINSTANCE const hInst = GetModuleHandleW(nullptr);
    if (!hInst)
        return nullptr;
    return static_cast<HICON>(LoadImageW(
        hInst,
        MAKEINTRESOURCEW(IDI_APPICON),
        IMAGE_ICON,
        width,
        height,
        LR_DEFAULTCOLOR | LR_SHARED));
}

HICON LoadTrayAppIcon()
{
    if (HICON const icon = LoadAppIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON)))
        return icon;
    return LoadIconW(nullptr, IDI_APPLICATION);
}

void ApplyWindowAppIcon(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
        return;
    if (HICON const bigIcon = LoadAppIcon(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON)))
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (HICON const smallIcon = LoadAppIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON)))
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

void updateTray(unsigned status)
{
    constexpr const wchar_t *states[] = {L"在线", L"传输中", L"已暂停", L"跨屏控制", L"已锁定"};
    if (status >= 5)
        return;
    auto text = std::wstring(L"MiDisplay · ") + states[status];
    lstrcpynW(tray.szTip, text.c_str(), 128);
    tray.hIcon = (status == 2) ? LoadIconW(nullptr, IDI_WARNING) : LoadTrayAppIcon();
    Shell_NotifyIconW(NIM_MODIFY, &tray);
}

void menu()
{
    HMENU list = CreatePopupMenu();
    AppendMenuW(list, MF_STRING, 1, L"快捷面板");
    AppendMenuW(list, MF_STRING, 2, L"控制中心");
    AppendMenuW(list, MF_STRING, 3, L"外观与主题");
    AppendMenuW(list, MF_STRING, 4, L"退出 MiDisplay");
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

UINT GetMonitorDpi(HMONITOR monitor, HWND fallbackWin) noexcept
{
    if (monitor)
    {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static GetDpiForMonitorFn const s_getDpiForMonitor = []() -> GetDpiForMonitorFn {
            HMODULE shcore = GetModuleHandleW(L"Shcore.dll");
            if (!shcore)
                shcore = LoadLibraryW(L"Shcore.dll");
            if (!shcore)
                return nullptr;
            return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
        }();
        if (s_getDpiForMonitor)
        {
            UINT dpiX = 0u, dpiY = 0u;
            // MDT_EFFECTIVE_DPI = 0
            if (SUCCEEDED(s_getDpiForMonitor(monitor, 0, &dpiX, &dpiY)) && dpiX >= 48u)
            {
                return dpiX;
            }
        }
    }
    if (fallbackWin)
    {
        if (UINT const winDpi = GetDpiForWindow(fallbackWin); winDpi >= 48u)
            return winDpi;
    }
    return 96u;
}

bool clipPopup(HWND win, unsigned role)
{
    RECT frame{}, client{};
    POINT origin{};
    const auto dpi = GetDpiForWindow(win);
    if (!dpi || !GetWindowRect(win, &frame) || !GetClientRect(win, &client) || !ClientToScreen(win, &origin))
        return false;
    int diameter = 0;
    if (role == 3)
    {
        diameter = client.bottom;
    }
    else if (role == 16)
    {
        int const r = static_cast<int>(std::ceil(21.0f * md_ui_scale() * dpi / 96.0f));
        diameter = 2 * r;
    }
    else
    {
        diameter = 2 * md_panel_radius(client.right, dpi);
    }
    OffsetRect(&client, origin.x - frame.left, origin.y - frame.top);
    HRGN region = CreateRoundRectRgn(client.left, client.top, client.right + 1, client.bottom + 1, diameter, diameter);
    if (!region)
        return false;
    if (SetWindowRgn(win, region, TRUE))
        return true;
    DeleteObject(region);
    return false;
}

LRESULT CALLBACK WindowActivateSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR subclassId,
    DWORD_PTR)
{
    if (msg == WM_ACTIVATE && preview)
    {
        WORD const activeState = LOWORD(wParam);
        if (subclassId == kCenterSubclassId && activeState != WA_INACTIVE)
        {
            if (panel && IsWindow(panel) && IsWindowVisible(panel))
            {
                issue(7);
            }
        }
        else if (subclassId == kPanelSubclassId && activeState == WA_INACTIVE)
        {
            if (modalDialogDepth == 0 && !KeepPanelVisibleOnDeactivate() &&
                panel == hwnd && IsWindowVisible(hwnd))
            {
                issue(7);
            }
        }
    }
    else if (msg == WM_NCDESTROY)
    {
        if (subclassId == kPanelSubclassId && panel == hwnd)
        {
            panel = nullptr;
        }
        else if (subclassId == kCenterSubclassId && centerWin == hwnd)
        {
            centerWin = nullptr;
        }
        RemoveWindowSubclass(hwnd, WindowActivateSubclassProc, subclassId);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void configure(HWND win, unsigned role)
{
    if (!matches(win, GetCurrentProcessId()))
        return fail();
    if (!IsWindow(win))
    {
        if (preview) return;
        return fail();
    }
    UINT flags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE;
    RECT rect{};
    GetWindowRect(win, &rect);
    int x = 0, y = 0, width = rect.right - rect.left, height = rect.bottom - rect.top;
    MONITORINFO info{};
    info.cbSize = sizeof info;
    auto monitor = MonitorFromWindow(win, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &info))
        return fail();

    // Deterministic window titles (contract with TrayMemory.ps1 & accessibility)
    if (role == 1)
    {
        panel = win;
        SetWindowSubclass(win, WindowActivateSubclassProc, kPanelSubclassId, 0);
        SetWindowTextW(win, L"MiDisplay Panel");
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        if ((style & WS_EX_LAYERED) != 0)
        {
            SetWindowLongPtrW(win, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
            flags |= SWP_FRAMECHANGED;
        }
        x = info.rcWork.right - width;
        y = info.rcWork.bottom - height;
        if (info.rcWork.top > info.rcMonitor.top)
            y = info.rcWork.top;
        if (info.rcWork.left > info.rcMonitor.left)
            x = info.rcWork.left;
        flags &= ~SWP_NOMOVE;
    }
    else if (role == 2)
    {
        centerWin = win;
        SetWindowSubclass(win, WindowActivateSubclassProc, kCenterSubclassId, 0);
        SetWindowTextW(win, L"MiDisplay");
        ApplyWindowAppIcon(win);
    }
    else if (role == 3)
    {
        SetWindowTextW(win, L"MiDisplay HUD");
        // GPUI creates an overlapped window. Its invisible caption frame
        // otherwise takes space from the sides and bottom of the capsule.
        auto const frame = GetWindowLongPtrW(win, GWL_STYLE);
        SetWindowLongPtrW(win, GWL_STYLE, (frame & ~(WS_CAPTION | WS_THICKFRAME)) | WS_POPUP);
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        SetWindowLongPtrW(win, GWL_EXSTYLE, (style & ~WS_EX_LAYERED) | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
        flags |= SWP_FRAMECHANGED;

        HMONITOR targetMonitor = nullptr;
        if (lastHudTargetRect.has_value())
        {
            RECT target = *lastHudTargetRect;
            targetMonitor = MonitorFromRect(&target, MONITOR_DEFAULTTONEAREST);
        }
        else
        {
            POINT cursor{};
            if (GetCursorPos(&cursor))
                targetMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        }
        if (!targetMonitor)
            targetMonitor = monitor;
        MONITORINFO targetInfo{};
        targetInfo.cbSize = sizeof targetInfo;
        if (!GetMonitorInfoW(targetMonitor, &targetInfo))
            targetInfo = info;

        UINT const targetDpi = GetMonitorDpi(targetMonitor, win);
        float const pixelsPerUnit = md_ui_scale() * targetDpi / 96.f;
        width = static_cast<int>(std::lround(356.f * pixelsPerUnit));
        height = static_cast<int>(std::lround(68.f * pixelsPerUnit));
        int const bottomInset = MulDiv(74, static_cast<int>(targetDpi), 96);
        x = targetInfo.rcWork.left + ((targetInfo.rcWork.right - targetInfo.rcWork.left) - width) / 2;
        y = targetInfo.rcWork.bottom - bottomInset - height;
        flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    }
    else if (role == 4)
    {
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        if (!preview)
        {
            SetWindowLongPtrW(win, GWL_EXSTYLE, (style & ~WS_EX_LAYERED) | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
            flags |= SWP_FRAMECHANGED;
        }
        else if ((style & WS_EX_LAYERED) != 0)
        {
            SetWindowLongPtrW(win, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
            flags |= SWP_FRAMECHANGED;
        }
        screens.insert(monitor);
        x = info.rcMonitor.left;
        y = info.rcMonitor.top;
        width = info.rcMonitor.right - x;
        height = info.rcMonitor.bottom - y;
        flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    }
    else if (role == 16)
    {
        SetWindowTextW(win, L"MiDisplay Notice");
        // Keep the entire DPI-scaled notice available to the rounded card.
        auto const frame = GetWindowLongPtrW(win, GWL_STYLE);
        SetWindowLongPtrW(win, GWL_STYLE, (frame & ~(WS_CAPTION | WS_THICKFRAME)) | WS_POPUP);
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        // Keep notice clickable so the user can open settings or dismiss.
        SetWindowLongPtrW(win, GWL_EXSTYLE, (style & ~WS_EX_LAYERED) | WS_EX_NOACTIVATE);
        flags |= SWP_FRAMECHANGED;

        HMONITOR primaryMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO primaryInfo{};
        primaryInfo.cbSize = sizeof primaryInfo;
        if (!primaryMon || !GetMonitorInfoW(primaryMon, &primaryInfo))
        {
            primaryMon = monitor;
            primaryInfo = info;
        }
        UINT const targetDpi = GetMonitorDpi(primaryMon, win);
        int const margin = MulDiv(20, static_cast<int>(targetDpi), 96);
        float const pixelsPerUnit = md_ui_scale() * targetDpi / 96.f;
        width = static_cast<int>(std::lround(347.f * pixelsPerUnit));
        height = static_cast<int>(std::lround(77.f * pixelsPerUnit));
        x = primaryInfo.rcWork.right - width - margin;
        y = primaryInfo.rcWork.top + margin;
        flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    }

    if (!SetWindowPos(win, role == 2 ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, width, height, flags))
        return fail();

    // Always clip AFTER SetWindowPos so cross-DPI reuse computes HRGN from the new monitor's client rect.
    if (role == 1)
    {
        if (!clipPopup(win, 1))
            std::fprintf(stderr, "Could not clip the shortcut panel\n");
    }
    else if (role == 3)
    {
        if (!clipPopup(win, 3))
            std::fprintf(stderr, "Could not clip the HUD\n");
    }
    else if (role == 16)
    {
        if (!clipPopup(win, 16))
            std::fprintf(stderr, "Could not clip the notice\n");
    }

    if (preview)
    {
        if (role == 2 && panel && IsWindow(panel) && IsWindowVisible(panel))
            issue(7);
        if (role < 3 || role == 4)
            SetForegroundWindow(win);
        if (role == 3 && !KeepHudPreviewVisible())
            SetTimer(endpoint, role, 1550, nullptr);
        if (role == 16)
            SetTimer(endpoint, role, 4800, nullptr);
    }

    GetClientRect(win, &rect);
    auto dpi = GetDpiForWindow(win);
    if (!preview && role == 1)
    {
        if (!dpi)
            return fail();
        const float scale = dpi / 96.f;
        const auto work = info.rcWork;
        const float workWidth = (work.right - work.left) / scale;
        const float workHeight = (work.bottom - work.top) / scale;
        const float zoom = md_layout_scale(workWidth, workHeight);
        if (std::abs(rect.right - std::min(workWidth, 348.f * zoom) * scale) > 1.f ||
            std::abs(rect.bottom - std::min(workHeight, 556.f * zoom) * scale) > 1.f)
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
        if (liveMode && msg == SubmitJson)
        {
            if (pendingJsonCommands.empty())
                return 0;
            std::string rawPayload = std::move(pendingJsonCommands.front());
            pendingJsonCommands.pop_front();
            std::string finalPayload = ProcessInteractiveCommand(hwnd, rawPayload);
            SendJsonToTray(hwnd, finalPayload);
            if (!finalPayload.empty())
            {
                // Wipe transient buffer in case it carried a BLE secret token.
                SecureZeroMemory(finalPayload.data(), finalPayload.size());
            }
            if (!pendingJsonCommands.empty())
            {
                PostMessageW(hwnd, SubmitJson, 0, 0);
            }
            return 0;
        }
        if (liveMode && msg == OpenRenamePrompt)
        {
            if (!pendingRenamePrompt.has_value())
                return 0;
            auto reqInfo = std::move(*pendingRenamePrompt);
            pendingRenamePrompt.reset();
            HWND const dialogOwner = (centerWin && IsWindowVisible(centerWin)) ? centerWin : hwnd;
            // The modal loop can receive new snapshots. Bind the rename to
            // the device generation the user actually started editing.
            ModalDialogGuard modalGuard;
            auto res = PromptDisplayName(dialogOwner, reqInfo.currentName);
            if (res.confirmed)
            {
                bool saved = false;
                if (reqInfo.session != 0u && reqInfo.generation != 0u)
                {
                    MiDisplay::GpuiIpc::CommandJson cmd{};
                    cmd.version = MiDisplay::GpuiIpc::kProtocolVersion;
                    cmd.session = reqInfo.session;
                    cmd.generation = reqInfo.generation;
                    cmd.key = reqInfo.screenKey;
                    cmd.request = 0u; // Native prompt does not advance the GPUI sequence.
                    cmd.op = "profileName";
                    cmd.value = 0u;
                    cmd.text = res.utf8Value;
                    if (auto json = MiDisplay::GpuiIpc::BuildCommandJson(cmd))
                    {
                        saved = SendJsonToTray(hwnd, *json);
                    }
                }
                // Live names come exclusively from the next tray snapshot.
                if (!saved)
                {
                    MessageBoxW(dialogOwner, L"未能确认保存。请检查名称是否重复、显示器是否仍连接，然后重试。",
                        L"重命名显示器", MB_OK | MB_ICONWARNING);
                }
            }
            return 0;
        }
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
        if (preview && msg == WM_ACTIVATEAPP && !w && modalDialogDepth == 0 &&
            panel && IsWindow(panel) && IsWindowVisible(panel) && !KeepPanelVisibleOnDeactivate())
            issue(7);
        if (msg == WM_COPYDATA)
        {
            auto data = reinterpret_cast<const COPYDATASTRUCT *>(l);
            if (!data || sender != peer || !matches(sender, peerPid))
                return FALSE;
            if (liveMode)
            {
                if (data->dwData != GpuiSnapshotJsonId ||
                    data->lpData == nullptr ||
                    data->cbData == 0 ||
                    data->cbData > kMaxGpuiSnapshotJsonBytes)
                {
                    return FALSE;
                }
                TrackSnapshotMeta(static_cast<const char *>(data->lpData), static_cast<size_t>(data->cbData));
                return md_live_snapshot(
                    static_cast<const uint8_t *>(data->lpData),
                    static_cast<uintptr_t>(data->cbData)) ? TRUE : FALSE;
            }
            auto value = brightness(data->dwData, data->lpData, data->cbData);
            if (!value)
                return FALSE;
            light = *value;
            return PostMessageW(hwnd, StateChanged, 0, 0);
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
                issue((panel && IsWindow(panel) && IsWindowVisible(panel)) ? 7 : 1);
                break;
            case View::Panel:
            case View::ContextMenu:
                issue(1);
                break;
            case View::Settings:
                issue(2);
                break;
            case View::SettingsSynergy:
                issue(12, 3);
                issue(2);
                break;
            case View::SettingsAudio:
                issue(12, 7);
                issue(2);
                break;
            case View::Hud:
            case View::PreviewHud:
                issue(3);
                break;
            case View::Notice:
                issue(16);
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
    if (liveMode)
    {
        if (code == 120 && raw && value > 0 && value <= MiDisplay::GpuiIpc::kMaxGpuiIdentifyJsonBytes)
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
            if (value == 0u || value == MiDisplay::GpuiIpc::kTopologyRenameFlag) return;
            pendingRenamePrompt = PendingRenamePrompt{
                value,
                std::string(reinterpret_cast<const char *>(raw)),
                lastSnapshotSession,
                lastSnapshotGeneration
            };
            PostMessageW(endpoint, OpenRenamePrompt, 0, 0);
            return;
        }
        if (code == 101 && matches(peer, peerPid))
        {
            PostMessageW(peer, UINT(Command::Exit), reinterpret_cast<WPARAM>(endpoint), 0);
            return;
        }
    }

    if (code == 100)
    {
        expected = value;
        if (preview)
        {
            DWORD data{}, size = sizeof data;
            if (RegGetValueW(HKEY_CURRENT_USER, kPrefsRegSubkey, kPrefsRegValue, RRF_RT_REG_DWORD, nullptr,
                             &data, &size) == ERROR_SUCCESS)
            {
                issue(13, data);
            }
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
        RegSetKeyValueW(HKEY_CURRENT_USER, kPrefsRegSubkey, kPrefsRegValue, REG_DWORD, &value, sizeof value);
    }
    else if (code == 107 && preview && !liveMode)
        PostMessageW(peer, TrayState, value, 0);
    else if (code == 102)
    {
        if (value == 5 || value == 7)
            panel = nullptr;
        if (value == 5)
            centerWin = nullptr;
        if (value == 5 && !preview)
            PostMessageW(peer, Retire, reinterpret_cast<WPARAM>(endpoint), 0);
    }
    else if (code == 104)
        fail();
}

int RunHost(int argc, wchar_t **argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc == 4 && (wcscmp(argv[1], L"--gpui") == 0 || wcscmp(argv[1], L"--g3") == 0))
    {
        child = true;
        liveMode = true;
        preview = true;
    }
    else
    {
        preview = (argc == 2 && !wcscmp(argv[1], L"--preview")) || (argc == 5 && !wcscmp(argv[4], L"--preview"));
        child = (argc == 4 || (argc == 5 && preview)) && !wcscmp(argv[1], L"--ui");
        if (!child && (argc != 2 || (!preview && wcscmp(argv[1], L"--smoke"))))
            return 2;
    }

    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = receive;
    wc.hIcon = LoadAppIcon(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    wc.lpszClassName = L"MiDisplayGpuiEndpoint";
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

        // Watch parent MiDisplay.exe process independently of GPUI's event loop so an unexpected
        // tray crash/kill exits MiDisplayUI.exe cleanly with exit code 0 within milliseconds.
        HANDLE parentProc = nullptr;
        std::unique_ptr<TP_WAIT, decltype(&CloseTrayWatch)> trayWatch{ nullptr, CloseTrayWatch };
        if (liveMode)
        {
            parentProc = OpenProcess(SYNCHRONIZE, FALSE, peerPid);
            if (!parentProc)
                return 5;
            trayWatch.reset(CreateThreadpoolWait(OnTrayExit, nullptr, nullptr));
            if (!trayWatch)
            {
                CloseHandle(parentProc);
                return 5;
            }
            SetThreadpoolWait(trayWatch.get(), parentProc, nullptr);
        }

        md_run(events);

        trayWatch.reset();
        if (parentProc)
            CloseHandle(parentProc);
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
        tray.hIcon = LoadTrayAppIcon();
        if (!Shell_NotifyIconW(NIM_ADD, &tray))
            return 9;
        updateTray(1);
    }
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
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return 2;
    int const rc = RunHost(argc, argv);
    LocalFree(argv);
    return rc;
}
