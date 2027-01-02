// Production thin GPUI Win32 host (`MiDisplayUI.exe`) — Phase 2 IPC architecture.
//
// Zero WM_COPYDATA, zero TerminateProcess parent-watch, zero HKCU GpuiPreferences reads/writes.
// Connects to the headless MiDisplay engine (`midisplayd.exe` / `MiDisplay.exe`) over the
// local Named Pipe JSON-RPC 2.0 channel via `midisplay_gpui`'s Rust `ipc_adapter` (`md_ipc_*`).
// Preserves thin Win32 native dialogs (`native_dialogs_win32.hpp`), per-monitor DPI window
// styling, popup clipping, and clean `NIM_DELETE` tray teardown.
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
#include "native_dialogs_win32.hpp"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <limits>
#include <optional>
#include <shellapi.h>
#include <string>
#include <string_view>
#include <vector>

#ifndef IDI_APPICON
#define IDI_APPICON 1
#endif

namespace
{
constexpr UINT Configure = WM_APP + 201;
constexpr UINT SubmitJson = WM_APP + 231;
constexpr UINT OpenRenamePrompt = WM_APP + 232;
constexpr UINT TrayEvent = WM_APP + 215;

constexpr UINT_PTR kPanelSubclassId = 0x4D440001u;
constexpr UINT_PTR kCenterSubclassId = 0x4D440002u;

constexpr size_t kMaxPendingCommandQueue = 64u;
constexpr size_t kMaxUplinkCommandBytes = 24u * 1024u;
constexpr size_t kDisplayNameMaxCodePoints = 16u;
constexpr uint32_t kTopologyHandleFlag = 0x80000000u;

struct LaunchOptions
{
    bool ipcMode{ true };
    bool previewMode{ false };
    bool showTrayIcon{ false };
    bool noAutostart{ false };
    std::wstring configDir;
    std::wstring endpoint;
    std::wstring initialSurface;
};

struct PendingRenamePrompt
{
    uint32_t screenKey{ 0u }; // Full unsigned handle, including kTopologyHandleFlag when detached.
    std::string currentName;
};

struct ModalDialogGuard
{
    ModalDialogGuard() noexcept;
    ~ModalDialogGuard() noexcept;
    ModalDialogGuard(const ModalDialogGuard&) = delete;
    ModalDialogGuard& operator=(const ModalDialogGuard&) = delete;
};

struct TrayIconGuard
{
    NOTIFYICONDATAW* icon{ nullptr };
    bool installed{ false };

    ~TrayIconGuard() noexcept
    {
        if (installed && icon)
        {
            Shell_NotifyIconW(NIM_DELETE, icon);
            installed = false;
        }
    }
};

LaunchOptions g_opts{};
HWND g_endpoint{};
HWND g_panel{};
HWND g_center{};
int g_modalDialogDepth{};
uint32_t g_openWindowRoles{ 0u };
uint32_t g_activePage{ 0u };
bool g_failed{ false };
NOTIFYICONDATAW g_tray{};
std::deque<std::string> g_pendingJsonCommands;
std::optional<PendingRenamePrompt> g_pendingRenamePrompt;

ModalDialogGuard::ModalDialogGuard() noexcept { ++g_modalDialogDepth; }
ModalDialogGuard::~ModalDialogGuard() noexcept { --g_modalDialogDepth; }

void SecureZeroString(std::string& s) noexcept
{
    if (!s.empty())
    {
        SecureZeroMemory(s.data(), s.size());
    }
    s.clear();
}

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

bool OwnedByCurrentProcess(HWND hwnd) noexcept
{
    DWORD owner{};
    return hwnd && GetWindowThreadProcessId(hwnd, &owner) && owner == GetCurrentProcessId();
}

void ReportUiStateNow()
{
    if (!g_opts.ipcMode)
        return;
    uint32_t const page = (g_openWindowRoles & (1u << 2)) != 0 ? g_activePage : (std::numeric_limits<uint32_t>::max)();
    md_ipc_report_ui_state(g_openWindowRoles, page);
}

void SetWindowRoleOpen(uint32_t role, bool open)
{
    if (role >= 32u)
        return;
    uint32_t const next = open ? (g_openWindowRoles | (1u << role)) : (g_openWindowRoles & ~(1u << role));
    if (next != g_openWindowRoles)
    {
        g_openWindowRoles = next;
        ReportUiStateNow();
    }
}

void fail()
{
    g_failed = true;
    md_request(6, 0);
}

void issue(uint32_t code, uint32_t arg = 0)
{
    if (code == 12u)
    {
        g_activePage = arg;
    }
    if (!md_request(code, arg))
    {
        fail();
    }
}

// ============================================================================
// Self-contained RFC 8259 JSON & Display Name Helpers (zero WM_COPYDATA headers)
// ============================================================================

std::string JsonEscape(std::string_view input)
{
    std::string out;
    out.reserve(input.size() + 8u);
    for (unsigned char ch : input)
    {
        switch (ch)
        {
        case '"': out.append("\\\""); break;
        case '\\': out.append("\\\\"); break;
        case '\b': out.append("\\b"); break;
        case '\f': out.append("\\f"); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
            if (ch < 0x20u)
            {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out.append(buf);
            }
            else
            {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    return out;
}

bool ExtractUintField(std::string_view json, std::string_view keyPattern, uint64_t& out) noexcept
{
    size_t const pos = json.find(keyPattern);
    if (pos == std::string_view::npos)
        return false;
    size_t i = pos + keyPattern.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t'))
        ++i;
    if (i >= json.size() || json[i] < '0' || json[i] > '9')
        return false;
    uint64_t val = 0;
    while (i < json.size() && json[i] >= '0' && json[i] <= '9')
    {
        val = val * 10u + static_cast<uint64_t>(json[i] - '0');
        ++i;
    }
    out = val;
    return true;
}

std::optional<std::string> ExtractStringField(std::string_view json, std::string_view keyPattern)
{
    size_t const pos = json.find(keyPattern);
    if (pos == std::string_view::npos)
        return std::nullopt;
    size_t i = pos + keyPattern.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t'))
        ++i;
    if (i >= json.size() || json[i] != '"')
        return std::nullopt;
    ++i;
    std::string out;
    while (i < json.size())
    {
        char const c = json[i++];
        if (c == '"')
            return out;
        if (c == '\\' && i < json.size())
        {
            char const esc = json[i++];
            switch (esc)
            {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            default: out.push_back(esc); break;
            }
        }
        else
        {
            out.push_back(c);
        }
    }
    return std::nullopt;
}

std::string AppendTextFieldsToCommandJson(
    std::string_view rawJson,
    std::string_view text,
    std::string_view text2 = {})
{
    size_t const closeBrace = rawJson.rfind('}');
    if (closeBrace == std::string_view::npos)
    {
        return std::string(rawJson);
    }
    std::string out(rawJson.substr(0, closeBrace));
    if (!text.empty())
    {
        out.append(",\"text\":\"");
        out.append(JsonEscape(text));
        out.push_back('"');
    }
    if (!text2.empty())
    {
        out.append(",\"text2\":\"");
        out.append(JsonEscape(text2));
        out.push_back('"');
    }
    out.push_back('}');
    return out;
}

std::string MakeCancelledCommandJson(std::string_view rawJson)
{
    uint64_t session = 0u, generation = 0u, key = 0u, request = 0u;
    ExtractUintField(rawJson, "\"session\":", session);
    ExtractUintField(rawJson, "\"generation\":", generation);
    ExtractUintField(rawJson, "\"key\":", key);
    ExtractUintField(rawJson, "\"request\":", request);
    char buf[256]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "{\"version\":1,\"session\":%llu,\"generation\":%llu,\"key\":%llu,\"request\":%llu,\"op\":\"pref.cancelled\",\"value\":0}",
        static_cast<unsigned long long>(session),
        static_cast<unsigned long long>(generation),
        static_cast<unsigned long long>(key),
        static_cast<unsigned long long>(request));
    return std::string(buf);
}

std::string BuildRenameCommandJson(uint32_t screenKey, std::string_view utf8Name)
{
    std::string out = "{\"op\":\"profileName\",\"key\":";
    out.append(std::to_string(screenKey));
    out.append(",\"request\":0,\"text\":\"");
    out.append(JsonEscape(utf8Name));
    out.append("\"}");
    return out;
}

std::optional<std::string> NormalizeDisplayName(std::string_view raw)
{
    size_t start = 0u;
    size_t end = raw.size();
    while (start < end && (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r' || raw[start] == '\n'))
        ++start;
    while (end > start && (raw[end - 1u] == ' ' || raw[end - 1u] == '\t' || raw[end - 1u] == '\r' || raw[end - 1u] == '\n'))
        --end;
    std::string_view const trimmed = raw.substr(start, end - start);
    if (trimmed.empty())
        return std::nullopt;

    size_t codePoints = 0u;
    size_t i = 0u;
    while (i < trimmed.size())
    {
        unsigned char const b0 = static_cast<unsigned char>(trimmed[i]);
        if (b0 < 0x20u || b0 == 0x7Fu || b0 == '<' || b0 == '>' || b0 == '&' || b0 == '"' || b0 == '\'')
            return std::nullopt;
        size_t len = 1u;
        if (b0 < 0x80u)
            len = 1u;
        else if ((b0 & 0xE0u) == 0xC0u && i + 1u < trimmed.size())
            len = 2u;
        else if ((b0 & 0xF0u) == 0xE0u && i + 2u < trimmed.size())
            len = 3u;
        else if ((b0 & 0xF8u) == 0xF0u && i + 3u < trimmed.size())
            len = 4u;
        else
            return std::nullopt;
        i += len;
        ++codePoints;
        if (codePoints > kDisplayNameMaxCodePoints)
            return std::nullopt;
    }
    return std::string(trimmed);
}

// ============================================================================
// Native Win32 Interactive Dialogs (Thin UI Shell)
// ============================================================================

MiDisplay::Win32Dialogs::PromptResult PromptDisplayName(HWND owner, std::string_view initial = {})
{
    using namespace MiDisplay::Win32Dialogs;
    PromptRequest request{};
    request.title = L"重命名显示器";
    request.message = L"请输入新的显示器名称（最多 16 个字符）";
    request.initialValue = Utf8ToWide(initial);
    request.maxChars = 2u * (kDisplayNameMaxCodePoints + 1u);
    for (;;)
    {
        auto result = ShowNativePrompt(owner, request);
        if (!result.confirmed)
            return {};
        if (auto name = NormalizeDisplayName(result.utf8Value))
            return { true, *name };
        request.initialValue = Utf8ToWide(result.utf8Value);
        request.message = L"请输入 1–16 个字符，不能包含 < > && \" '";
    }
}

// Intercepts interactive UI ops on the Win32 UI thread (never inside MDProbeEvent!)
// and enriches the command JSON with user input before forwarding via md_ipc_submit_command.
std::string ProcessInteractiveCommand(HWND ownerHwnd, const std::string& rawJson)
{
    auto opOpt = ExtractStringField(rawJson, "\"op\":");
    if (!opOpt)
        return rawJson;
    const std::string& op = *opOpt;
    uint64_t val64 = 0u;
    ExtractUintField(rawJson, "\"value\":", val64);
    uint32_t const value = static_cast<uint32_t>(val64);
    auto existingText = ExtractStringField(rawJson, "\"text\":");
    auto existingText2 = ExtractStringField(rawJson, "\"text2\":");
    HWND const dialogOwner = (g_center && IsWindowVisible(g_center)) ? g_center : ownerHwnd;

    // 1. Confirmation dialogs for destructive/disruptive ops
    if (op == "forget" || op == "learn" || op == "portRemove" || op == "portReset" ||
        op == "unbind" || op == "restart" || op == "peer.forget" || op == "pref.clear" ||
        op == "pref.install")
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
        return res.confirmed ? rawJson : MakeCancelledCommandJson(rawJson);
    }

    // 2. Single-field text prompts
    if (op == "address" || op == "inches" || op == "portAdd" || op == "portEdit" ||
        op == "peer.manual" || op == "profileName" ||
        (op == "layout.topo.portLabel" && value == 0u))
    {
        if (existingText && !existingText->empty())
            return rawJson;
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
        auto res = (op == "profileName") ? PromptDisplayName(dialogOwner)
                                         : MiDisplay::Win32Dialogs::ShowNativePrompt(dialogOwner, req);
        if (!res.confirmed)
            return MakeCancelledCommandJson(rawJson);
        return AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
    }

    // 3. BLE pairing token prompt (securely zeroes sensitive token buffers after use)
    if (op == "pair" && (!existingText2 || existingText2->empty()))
    {
        ModalDialogGuard modalGuard;
        if (value == 0u)
        {
            MiDisplay::Win32Dialogs::DualFieldRequest req{};
            req.title = L"手动蓝牙配对";
            req.label1 = L"设备短 ID（8 位十六进制，可留空自动识别）：";
            req.label2 = L"配对密钥 Token：";
            req.maskField2 = true;
            auto res = MiDisplay::Win32Dialogs::ShowDualFieldPrompt(dialogOwner, req);
            if (!res.confirmed)
            {
                SecureZeroString(res.utf8Value2);
                return MakeCancelledCommandJson(rawJson);
            }
            std::string updated = AppendTextFieldsToCommandJson(rawJson, res.utf8Value1, res.utf8Value2);
            SecureZeroString(res.utf8Value2);
            return updated;
        }

        MiDisplay::Win32Dialogs::PromptRequest req{};
        req.kind = MiDisplay::Win32Dialogs::PromptKind::SecretToken;
        req.title = L"蓝牙配对密钥";
        req.message = L"请输入该蓝牙设备的配对密钥 Token：";
        req.maxChars = 64u;
        auto res = MiDisplay::Win32Dialogs::ShowNativePrompt(dialogOwner, req);
        if (!res.confirmed)
        {
            SecureZeroString(res.utf8Value);
            return MakeCancelledCommandJson(rawJson);
        }
        std::string updated = AppendTextFieldsToCommandJson(
            rawJson,
            existingText ? std::string_view(*existingText) : std::string_view{},
            res.utf8Value);
        SecureZeroString(res.utf8Value);
        return updated;
    }

    // 4. Folder picker for default receive directory
    if (op == "peer.choose" && (!existingText || existingText->empty()))
    {
        ModalDialogGuard modalGuard;
        auto res = MiDisplay::Win32Dialogs::ShowFolderPickerDialog(dialogOwner, L"选择默认接收目录");
        if (!res.confirmed || res.utf8Value.empty())
            return MakeCancelledCommandJson(rawJson);
        return AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
    }

    // 5. Save file dialog for exporting diagnostic logs
    if (op == "pref.export" && (!existingText || existingText->empty()))
    {
        ModalDialogGuard modalGuard;
        auto res = MiDisplay::Win32Dialogs::ShowSaveLogFileDialog(dialogOwner);
        if (!res.confirmed || res.utf8Value.empty())
            return MakeCancelledCommandJson(rawJson);
        return AppendTextFieldsToCommandJson(rawJson, res.utf8Value);
    }

    // 6. Hotkey capture dialogs
    if ((op == "peer.record" || op == "pref.recordBrightnessUp" || op == "pref.recordBrightnessDown") &&
        (!existingText || existingText->empty()))
    {
        ModalDialogGuard modalGuard;
        std::wstring_view title = L"录制快捷键";
        bool const allowF13ToF24 = (op != "peer.record");
        if (op == "peer.record")
            title = L"录制跨屏快捷键";
        else if (op == "pref.recordBrightnessUp")
            title = L"录制增加亮度快捷键";
        else if (op == "pref.recordBrightnessDown")
            title = L"录制降低亮度快捷键";

        auto res = MiDisplay::Win32Dialogs::ShowHotkeyCaptureDialog(dialogOwner, title, allowF13ToF24);
        if (!res.confirmed || res.spec.empty())
            return MakeCancelledCommandJson(rawJson);
        return AppendTextFieldsToCommandJson(rawJson, res.spec);
    }

    return rawJson;
}

// ============================================================================
// Sibling Headless Engine Auto-Start (when launched standalone and pipe unavailable)
// ============================================================================

void TryAutoStartSiblingEngine(const std::wstring& configDir)
{
    wchar_t selfPath[32768]{};
    DWORD const n = GetModuleFileNameW(nullptr, selfPath, 32768);
    if (n == 0 || n >= 32768)
        return;
    std::wstring dir(selfPath, n);
    size_t const slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return;
    dir.resize(slash + 1u);

    // Check Phase 3 canonical name first (`midisplayd.exe`), then Phase 2 name (`MiDisplay.exe`).
    std::wstring engineExe = dir + L"midisplayd.exe";
    if (GetFileAttributesW(engineExe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        engineExe = dir + L"MiDisplay.exe";
        if (GetFileAttributesW(engineExe.c_str()) == INVALID_FILE_ATTRIBUTES)
            return;
    }

    std::wstring cmdLine = L"\"" + engineExe + L"\" --daemon";
    if (!configDir.empty())
    {
        cmdLine += L" --config-dir \"" + configDir + L"\"";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    DWORD flags = CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS;
    BOOL ok = CreateProcessW(
        engineExe.c_str(),
        mutableCmd.data(),
        nullptr,
        nullptr,
        FALSE,
        flags,
        nullptr,
        dir.c_str(),
        &si,
        &pi);
    if (!ok)
    {
        // Retry without CREATE_BREAKAWAY_FROM_JOB if nested inside a non-breakaway Job Object.
        mutableCmd = cmdLine;
        ok = CreateProcessW(
            engineExe.c_str(),
            mutableCmd.data(),
            nullptr,
            nullptr,
            FALSE,
            DETACHED_PROCESS,
            nullptr,
            dir.c_str(),
            &si,
            &pi);
    }
    if (ok)
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// ============================================================================
// Win32 Window Styling, DPI Clipping & Optional Standalone Tray Icon
// ============================================================================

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
    if (HICON const smallIcon = LoadAppIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYICON)))
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

void ShowOptionalTrayMenu()
{
    HMENU list = CreatePopupMenu();
    AppendMenuW(list, MF_STRING, 1, L"快捷面板");
    AppendMenuW(list, MF_STRING, 2, L"控制中心");
    AppendMenuW(list, MF_STRING, 3, L"外观与主题");
    AppendMenuW(list, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(list, MF_STRING, 4, L"关闭界面（保持后台引擎运行）");
    if (g_opts.ipcMode)
        AppendMenuW(list, MF_STRING, 5, L"完全退出 MiDisplay 服务");
    POINT at{};
    GetCursorPos(&at);
    SetForegroundWindow(g_endpoint);
    auto cmd = TrackPopupMenu(list, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, g_endpoint, nullptr);
    DestroyMenu(list);
    if (cmd == 1)
    {
        issue(1);
    }
    else if (cmd == 2)
    {
        issue(2);
    }
    else if (cmd == 3)
    {
        issue(12, 8);
        issue(2);
    }
    else if (cmd == 4)
    {
        issue(6);
    }
    else if (cmd == 5)
    {
        md_ipc_request_daemon_stop();
        issue(6);
    }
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
            if (SUCCEEDED(s_getDpiForMonitor(monitor, 0, &dpiX, &dpiY)) && dpiX >= 48u)
                return dpiX;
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
    if (role == 3u)
    {
        diameter = client.bottom;
    }
    else if (role == 16u)
    {
        int const r = static_cast<int>(std::ceil(21.0f * md_ui_scale() * dpi / 96.0f));
        diameter = 2 * r;
    }
    else
    {
        diameter = 2 * md_panel_radius(static_cast<uint32_t>(client.right), static_cast<uint32_t>(dpi));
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
    if (msg == WM_ACTIVATE)
    {
        WORD const activeState = LOWORD(wParam);
        if (subclassId == kCenterSubclassId && activeState != WA_INACTIVE)
        {
            if (g_panel && IsWindow(g_panel) && IsWindowVisible(g_panel))
                issue(7);
        }
        else if (subclassId == kPanelSubclassId && activeState == WA_INACTIVE)
        {
            if (g_modalDialogDepth == 0 && !KeepPanelVisibleOnDeactivate() &&
                g_panel == hwnd && IsWindowVisible(hwnd))
            {
                issue(7);
            }
        }
    }
    else if (msg == WM_NCDESTROY)
    {
        if (subclassId == kPanelSubclassId && g_panel == hwnd)
        {
            g_panel = nullptr;
            SetWindowRoleOpen(1, false);
        }
        else if (subclassId == kCenterSubclassId && g_center == hwnd)
        {
            g_center = nullptr;
            SetWindowRoleOpen(2, false);
        }
        RemoveWindowSubclass(hwnd, WindowActivateSubclassProc, subclassId);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void configure(HWND win, unsigned role)
{
    if (!OwnedByCurrentProcess(win) || !IsWindow(win))
        return;

    UINT flags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE;
    RECT rect{};
    GetWindowRect(win, &rect);
    int x = 0, y = 0, width = rect.right - rect.left, height = rect.bottom - rect.top;
    MONITORINFO info{};
    info.cbSize = sizeof info;
    auto monitor = MonitorFromWindow(win, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &info))
        return;

    if (role == 1u)
    {
        g_panel = win;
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
    else if (role == 2u)
    {
        g_center = win;
        SetWindowSubclass(win, WindowActivateSubclassProc, kCenterSubclassId, 0);
        SetWindowTextW(win, L"MiDisplay");
        ApplyWindowAppIcon(win);
    }
    else if (role == 3u)
    {
        SetWindowTextW(win, L"MiDisplay HUD");
        auto const frame = GetWindowLongPtrW(win, GWL_STYLE);
        SetWindowLongPtrW(win, GWL_STYLE, (frame & ~(WS_CAPTION | WS_THICKFRAME)) | WS_POPUP);
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        SetWindowLongPtrW(win, GWL_EXSTYLE, (style & ~WS_EX_LAYERED) | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
        flags |= SWP_FRAMECHANGED;

        HMONITOR targetMonitor = nullptr;
        POINT cursor{};
        if (GetCursorPos(&cursor))
            targetMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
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
    else if (role == 4u)
    {
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
        if ((style & WS_EX_LAYERED) != 0)
        {
            SetWindowLongPtrW(win, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
            flags |= SWP_FRAMECHANGED;
        }
        x = info.rcMonitor.left;
        y = info.rcMonitor.top;
        width = info.rcMonitor.right - x;
        height = info.rcMonitor.bottom - y;
        flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    }
    else if (role == 16u)
    {
        SetWindowTextW(win, L"MiDisplay Notice");
        auto const frame = GetWindowLongPtrW(win, GWL_STYLE);
        SetWindowLongPtrW(win, GWL_STYLE, (frame & ~(WS_CAPTION | WS_THICKFRAME)) | WS_POPUP);
        auto const style = GetWindowLongPtrW(win, GWL_EXSTYLE);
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

    if (!SetWindowPos(win, role == 2u ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, width, height, flags))
        return;

    if (role == 1u || role == 3u || role == 16u)
    {
        if (!clipPopup(win, role))
            std::fprintf(stderr, "Could not clip popup role=%u\n", role);
    }

    SetWindowRoleOpen(role, true);

    if (role == 2u && g_panel && IsWindow(g_panel) && IsWindowVisible(g_panel))
        issue(7);
    if (role < 3u || role == 4u)
        SetForegroundWindow(win);
    if (role == 3u && !KeepHudPreviewVisible())
        SetTimer(g_endpoint, 3u, 1550, nullptr);
    if (role == 16u)
        SetTimer(g_endpoint, 16u, 4800, nullptr);
}

void OpenInitialSurface(std::wstring_view surface)
{
    if (surface.empty())
        return;
    if (surface == L"panel")
    {
        issue(1);
    }
    else if (surface == L"synergy")
    {
        issue(12, 3);
        issue(2);
    }
    else if (surface == L"audio")
    {
        issue(12, 7);
        issue(2);
    }
    else if (surface == L"preferences")
    {
        issue(12, 10);
        issue(2);
    }
    else
    {
        issue(2);
    }
}

LRESULT CALLBACK EndpointWndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == TrayEvent)
    {
        if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU)
        {
            issue(7);
            ShowOptionalTrayMenu();
        }
        else if (l == WM_LBUTTONUP || l == NIN_KEYSELECT)
        {
            issue((g_panel && IsWindow(g_panel) && IsWindowVisible(g_panel)) ? 7u : 1u);
        }
        return 0;
    }

    if (msg == SubmitJson)
    {
        if (g_pendingJsonCommands.empty())
            return 0;
        std::string rawPayload = std::move(g_pendingJsonCommands.front());
        g_pendingJsonCommands.pop_front();
        std::string finalPayload = ProcessInteractiveCommand(hwnd, rawPayload);
        if (g_opts.ipcMode && !finalPayload.empty())
        {
            md_ipc_submit_command(
                reinterpret_cast<const uint8_t*>(finalPayload.data()),
                static_cast<uintptr_t>(finalPayload.size()));
        }
        SecureZeroString(rawPayload);
        SecureZeroString(finalPayload);
        if (!g_pendingJsonCommands.empty())
        {
            PostMessageW(hwnd, SubmitJson, 0, 0);
        }
        return 0;
    }

    if (msg == OpenRenamePrompt)
    {
        if (!g_pendingRenamePrompt.has_value())
            return 0;
        auto reqInfo = std::move(*g_pendingRenamePrompt);
        g_pendingRenamePrompt.reset();
        HWND const dialogOwner = (g_center && IsWindowVisible(g_center)) ? g_center : hwnd;
        ModalDialogGuard modalGuard;
        auto res = PromptDisplayName(dialogOwner, reqInfo.currentName);
        if (res.confirmed)
        {
            if (g_opts.ipcMode)
            {
                std::string json = BuildRenameCommandJson(reqInfo.screenKey, res.utf8Value);
                bool const submitted = md_ipc_submit_command(
                    reinterpret_cast<const uint8_t*>(json.data()),
                    static_cast<uintptr_t>(json.size()));
                if (!submitted)
                {
                    MessageBoxW(
                        dialogOwner,
                        L"未能提交重命名请求。请检查后台服务连接后重试。",
                        L"重命名显示器",
                        MB_OK | MB_ICONWARNING);
                }
            }
            else if (reqInfo.screenKey < 5u)
            {
                md_name(
                    reqInfo.screenKey,
                    reinterpret_cast<const uint8_t*>(res.utf8Value.data()),
                    static_cast<uintptr_t>(res.utf8Value.size()));
            }
        }
        return 0;
    }

    if (msg == Configure)
    {
        configure(reinterpret_cast<HWND>(l), static_cast<unsigned>(w));
        return 0;
    }

    if (msg == WM_TIMER && (w == 3u || w == 16u))
    {
        KillTimer(hwnd, w);
        issue(w == 3u ? 8u : 17u);
        return 0;
    }

    if (msg == WM_ACTIVATEAPP && !w && g_modalDialogDepth == 0 &&
        g_panel && IsWindow(g_panel) && IsWindowVisible(g_panel) && !KeepPanelVisibleOnDeactivate())
    {
        issue(7);
        return 0;
    }

    if (msg == WM_POWERBROADCAST && w == PBT_APMSUSPEND)
    {
        issue(5);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, w, l);
}

void events(uint32_t code, uintptr_t raw, uint32_t value)
{
    if (code == 120u && raw && value > 0u && value <= kMaxUplinkCommandBytes)
    {
        if (g_pendingJsonCommands.size() >= kMaxPendingCommandQueue)
            g_pendingJsonCommands.pop_front();
        g_pendingJsonCommands.emplace_back(reinterpret_cast<const char*>(raw), value);
        PostMessageW(g_endpoint, SubmitJson, 0, 0);
        return;
    }

    if (code == 109u && raw)
    {
        if (value == 0u || value == kTopologyHandleFlag)
            return;
        g_pendingRenamePrompt = PendingRenamePrompt{
            value,
            std::string(reinterpret_cast<const char*>(raw))
        };
        PostMessageW(g_endpoint, OpenRenamePrompt, 0, 0);
        return;
    }

    if (code == 100u)
    {
        if (g_opts.ipcMode)
        {
            std::string const configDirUtf8 = MiDisplay::Win32Dialogs::WideToUtf8Win32(g_opts.configDir);
            std::string const endpointUtf8 = MiDisplay::Win32Dialogs::WideToUtf8Win32(g_opts.endpoint);
            md_ipc_start_with_endpoint(
                configDirUtf8.empty() ? nullptr : configDirUtf8.c_str(),
                endpointUtf8.empty() ? nullptr : endpointUtf8.c_str());

            if (!g_opts.noAutostart)
            {
                for (int attempt = 0; attempt < 10 && !md_ipc_is_connected(); ++attempt)
                    Sleep(15);
                if (!md_ipc_is_connected())
                    TryAutoStartSiblingEngine(g_opts.configDir);
            }
        }
        OpenInitialSurface(g_opts.initialSurface);
        return;
    }

    if ((code >= 1u && code <= 4u) || code == 16u)
    {
        PostMessageW(g_endpoint, Configure, code, static_cast<LPARAM>(raw));
        return;
    }

    if (code == 106u)
    {
        if (g_opts.ipcMode)
            md_ipc_save_prefs(value);
        return;
    }

    if (code == 102u)
    {
        if (value == 5u || value == 7u)
        {
            g_panel = nullptr;
            SetWindowRoleOpen(1, false);
        }
        if (value == 5u)
        {
            g_center = nullptr;
            g_openWindowRoles = 0u;
            ReportUiStateNow();
        }
        else if (value == 8u)
        {
            SetWindowRoleOpen(3, false);
        }
        else if (value == 9u)
        {
            SetWindowRoleOpen(4, false);
        }
        else if (value == 17u)
        {
            SetWindowRoleOpen(16, false);
        }
        return;
    }

    if (code == 101u)
    {
        if (g_opts.ipcMode)
            md_ipc_stop();
        return;
    }

    if (code == 104u)
    {
        fail();
    }
}

bool ParseCommandLine(int argc, wchar_t** argv, LaunchOptions& out)
{
    if (argc <= 1)
    {
        out.ipcMode = true;
        out.initialSurface = L"center";
        return true;
    }

    out.ipcMode = false;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring_view arg(argv[i]);
        if (arg == L"--ipc")
        {
            out.ipcMode = true;
        }
        else if (arg == L"--preview")
        {
            out.previewMode = true;
            out.ipcMode = false;
            out.showTrayIcon = true;
            if (out.initialSurface.empty())
                out.initialSurface = L"center";
        }
        else if (arg == L"--tray")
        {
            out.showTrayIcon = true;
        }
        else if (arg == L"--no-autostart")
        {
            out.noAutostart = true;
        }
        else if (arg == L"--config-dir" && i + 1 < argc)
        {
            out.configDir = argv[++i];
        }
        else if (arg == L"--endpoint" && i + 1 < argc)
        {
            out.endpoint = argv[++i];
        }
        else if (arg == L"--surface" && i + 1 < argc)
        {
            out.initialSurface = argv[++i];
        }
        else
        {
            return false;
        }
    }

    if (!out.ipcMode && !out.previewMode)
    {
        // Default to IPC mode if only --config-dir / --surface was passed.
        out.ipcMode = true;
    }
    return true;
}

int RunHost(int argc, wchar_t** argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (!ParseCommandLine(argc, argv, g_opts))
        return 2;

    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = EndpointWndProc;
    wc.hIcon = LoadAppIcon(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    wc.lpszClassName = L"MiDisplayGpuiEndpoint";
    if (!RegisterClassW(&wc))
        return 3;

    g_endpoint = CreateWindowW(
        wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_endpoint)
        return 4;

    TrayIconGuard trayGuard{};
    if (g_opts.showTrayIcon)
    {
        g_tray.cbSize = sizeof g_tray;
        g_tray.hWnd = g_endpoint;
        g_tray.uID = 1u;
        g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_tray.uCallbackMessage = TrayEvent;
        g_tray.hIcon = LoadTrayAppIcon();
        lstrcpynW(g_tray.szTip, L"MiDisplay", 128);
        if (Shell_NotifyIconW(NIM_ADD, &g_tray))
        {
            trayGuard.icon = &g_tray;
            trayGuard.installed = true;
        }
    }

    md_run(events);

    if (g_opts.ipcMode)
        md_ipc_stop();

    DestroyWindow(g_endpoint);
    g_endpoint = nullptr;
    return g_failed ? 1 : 0;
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
