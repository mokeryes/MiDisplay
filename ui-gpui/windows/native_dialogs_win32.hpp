#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")

namespace MiDisplay::Win32Dialogs
{

enum class PromptKind : uint8_t
{
    Text = 0,
    SecretToken = 1,
    Confirm = 2,
};

struct PromptRequest
{
    PromptKind kind{ PromptKind::Text };
    std::wstring title;
    std::wstring message;
    std::wstring initialValue;
    size_t maxChars{ 128u };
};

struct PromptResult
{
    bool confirmed{ false };
    std::string utf8Value;
};

struct DualFieldRequest
{
    std::wstring title;
    std::wstring label1;
    std::wstring initial1;
    std::wstring label2;
    bool maskField2{ true };
    size_t maxChars1{ 64u };
    size_t maxChars2{ 64u };
};

struct DualFieldResult
{
    bool confirmed{ false };
    std::string utf8Value1;
    std::string utf8Value2;
};

struct HotkeyCaptureResult
{
    bool confirmed{ false };
    uint32_t win32ModMask{ 0u }; // MOD_ALT=1, MOD_CONTROL=2, MOD_SHIFT=4, MOD_WIN=8
    uint32_t vk{ 0u };
    std::string spec;            // "<win32ModMask>:<vk>"
};

inline std::wstring Utf8ToWide(std::string_view utf8)
{
    if (utf8.empty())
    {
        return {};
    }
    int const needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

inline std::string WideToUtf8Win32(std::wstring_view wide)
{
    if (wide.empty())
    {
        return {};
    }
    int const needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

namespace detail
{

constexpr int kCtrlLabel = 1001;
constexpr int kCtrlEdit = 1002;
constexpr int kCtrlLabel2 = 1003;
constexpr int kCtrlEdit2 = 1004;
constexpr int kCtrlHotkeyDisplay = 1005;

struct DialogContext
{
    const PromptRequest* request{ nullptr };
    std::wstring output;
    bool confirmed{ false };
};

struct DualDialogContext
{
    const DualFieldRequest* request{ nullptr };
    std::wstring output1;
    std::wstring output2;
    bool confirmed{ false };
};

struct HotkeyDialogContext
{
    HWND dlg{ nullptr };
    uint32_t modMask{ 0u };
    uint32_t vk{ 0u };
    bool allowF13ToF24{ true };
    bool captured{ false };
};

inline void AlignDword(std::vector<uint8_t>& buf)
{
    while ((buf.size() & 3u) != 0u)
    {
        buf.push_back(0u);
    }
}

template <typename T>
inline void AppendPod(std::vector<uint8_t>& buf, const T& v)
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), bytes, bytes + sizeof(T));
}

inline void AppendWideStr(std::vector<uint8_t>& buf, std::wstring_view text)
{
    for (wchar_t ch : text)
    {
        uint16_t const u = static_cast<uint16_t>(ch);
        AppendPod(buf, u);
    }
    uint16_t const nul = 0u;
    AppendPod(buf, nul);
}

inline void AppendDialogItem(
    std::vector<uint8_t>& buf,
    DWORD style,
    short x,
    short y,
    short cx,
    short cy,
    WORD id,
    WORD atomClass,
    std::wstring_view title)
{
    AlignDword(buf);
    DLGITEMTEMPLATE item{};
    item.style = style;
    item.dwExtendedStyle = 0;
    item.x = x;
    item.y = y;
    item.cx = cx;
    item.cy = cy;
    item.id = id;
    AppendPod(buf, item);
    uint16_t const marker = 0xFFFFu;
    AppendPod(buf, marker);
    AppendPod(buf, atomClass);
    AppendWideStr(buf, title);
    uint16_t const extraCount = 0u;
    AppendPod(buf, extraCount);
}

inline std::wstring ReadDlgEditText(HWND dlg, int ctrlId)
{
    HWND edit = GetDlgItem(dlg, ctrlId);
    int const len = edit ? GetWindowTextLengthW(edit) : 0;
    if (len <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(len) + 1u, L'\0');
    int const copied = GetWindowTextW(edit, out.data(), len + 1);
    out.resize(static_cast<size_t>((std::max)(0, copied)));
    return out;
}

inline INT_PTR CALLBACK PromptDialogProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_INITDIALOG:
    {
        auto* ctx = reinterpret_cast<DialogContext*>(lParam);
        SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
        if (ctx && ctx->request)
        {
            SetDlgItemTextW(dlg, kCtrlLabel, ctx->request->message.c_str());
            SetDlgItemTextW(dlg, kCtrlEdit, ctx->request->initialValue.c_str());
            HWND edit = GetDlgItem(dlg, kCtrlEdit);
            if (edit)
            {
                SendMessageW(edit, EM_SETLIMITTEXT, static_cast<WPARAM>(ctx->request->maxChars), 0);
                SendMessageW(edit, EM_SETSEL, 0, -1);
                SetFocus(edit);
                return FALSE;
            }
        }
        return TRUE;
    }
    case WM_COMMAND:
    {
        auto* ctx = reinterpret_cast<DialogContext*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
        const WORD cmd = LOWORD(wParam);
        if (cmd == IDOK)
        {
            if (ctx)
            {
                ctx->output = ReadDlgEditText(dlg, kCtrlEdit);
                ctx->confirmed = true;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (cmd == IDCANCEL)
        {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    default:
        break;
    }
    return FALSE;
}

inline INT_PTR CALLBACK DualDialogProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_INITDIALOG:
    {
        auto* ctx = reinterpret_cast<DualDialogContext*>(lParam);
        SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
        if (ctx && ctx->request)
        {
            SetDlgItemTextW(dlg, kCtrlLabel, ctx->request->label1.c_str());
            SetDlgItemTextW(dlg, kCtrlEdit, ctx->request->initial1.c_str());
            SetDlgItemTextW(dlg, kCtrlLabel2, ctx->request->label2.c_str());
            if (HWND e1 = GetDlgItem(dlg, kCtrlEdit))
            {
                SendMessageW(e1, EM_SETLIMITTEXT, static_cast<WPARAM>(ctx->request->maxChars1), 0);
                SendMessageW(e1, EM_SETSEL, 0, -1);
                SetFocus(e1);
            }
            if (HWND e2 = GetDlgItem(dlg, kCtrlEdit2))
            {
                SendMessageW(e2, EM_SETLIMITTEXT, static_cast<WPARAM>(ctx->request->maxChars2), 0);
            }
            return FALSE;
        }
        return TRUE;
    }
    case WM_COMMAND:
    {
        auto* ctx = reinterpret_cast<DualDialogContext*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
        const WORD cmd = LOWORD(wParam);
        if (cmd == IDOK)
        {
            if (ctx)
            {
                ctx->output1 = ReadDlgEditText(dlg, kCtrlEdit);
                ctx->output2 = ReadDlgEditText(dlg, kCtrlEdit2);
                ctx->confirmed = true;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (cmd == IDCANCEL)
        {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    default:
        break;
    }
    return FALSE;
}

inline bool IsModifierOrIgnoredVk(uint32_t vk) noexcept
{
    switch (vk)
    {
    case 0:
    case VK_SHIFT:
    case VK_CONTROL:
    case VK_MENU:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
    case VK_NUMLOCK:
    case VK_SCROLL:
    case VK_APPS:
    case VK_PROCESSKEY:
    case VK_PACKET:
        return true;
    default:
        return vk >= 0xFFu;
    }
}

inline thread_local HotkeyDialogContext* g_activeHotkeyCtx = nullptr;
inline thread_local HHOOK g_activeHotkeyHook = nullptr;

inline LRESULT CALLBACK HotkeyKeyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && g_activeHotkeyCtx && g_activeHotkeyCtx->dlg)
    {
        bool const isKeyUp = (static_cast<uint64_t>(lParam) & 0x80000000ULL) != 0ULL;
        if (!isKeyUp)
        {
            uint32_t const vk = static_cast<uint32_t>(wParam);
            if (vk == VK_ESCAPE)
            {
                PostMessageW(g_activeHotkeyCtx->dlg, WM_COMMAND, IDCANCEL, 0);
                return 1;
            }
            if (!IsModifierOrIgnoredVk(vk))
            {
                uint32_t mods = 0u;
                if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
                if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
                if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;

                bool const isFunctionKey = g_activeHotkeyCtx->allowF13ToF24
                    ? (vk >= VK_F1 && vk <= VK_F24)
                    : (vk >= VK_F1 && vk <= VK_F12);
                bool const hasPrimaryMod = (mods & (MOD_CONTROL | MOD_ALT | MOD_WIN)) != 0u;
                if (!hasPrimaryMod && !isFunctionKey)
                {
                    SetDlgItemTextW(
                        g_activeHotkeyCtx->dlg,
                        kCtrlHotkeyDisplay,
                        g_activeHotkeyCtx->allowF13ToF24
                            ? L"请至少按住 Ctrl / Alt / Win 组合键，或使用 F1–F24"
                            : L"请至少按住 Ctrl / Alt / Win 组合键，或使用 F1–F12");
                    return 1;
                }
                g_activeHotkeyCtx->modMask = mods;
                g_activeHotkeyCtx->vk = vk;
                g_activeHotkeyCtx->captured = true;
                PostMessageW(g_activeHotkeyCtx->dlg, WM_COMMAND, IDOK, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(g_activeHotkeyHook, code, wParam, lParam);
}

inline INT_PTR CALLBACK HotkeyDialogProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_INITDIALOG:
    {
        auto* ctx = reinterpret_cast<HotkeyDialogContext*>(lParam);
        SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
        if (ctx)
        {
            ctx->dlg = dlg;
            g_activeHotkeyCtx = ctx;
            g_activeHotkeyHook = SetWindowsHookExW(
                WH_KEYBOARD,
                &HotkeyKeyboardHookProc,
                nullptr,
                GetCurrentThreadId());
        }
        SetFocus(dlg);
        return FALSE;
    }
    case WM_DESTROY:
        if (g_activeHotkeyHook)
        {
            UnhookWindowsHookEx(g_activeHotkeyHook);
            g_activeHotkeyHook = nullptr;
        }
        g_activeHotkeyCtx = nullptr;
        return FALSE;
    case WM_COMMAND:
    {
        WORD const cmd = LOWORD(wParam);
        if (cmd == IDOK || cmd == IDCANCEL)
        {
            EndDialog(dlg, cmd);
            return TRUE;
        }
        break;
    }
    default:
        break;
    }
    return FALSE;
}

} // namespace detail

// Lightweight native Win32 modal prompt (text input, masked secret token, confirmation).
// IMPORTANT: Always invoke asynchronously from the host window loop, never synchronously inside
// GPUI's MDProbeEvent callback stack or while holding a SendMessage call.
inline PromptResult ShowNativePrompt(HWND owner, const PromptRequest& req)
{
    PromptResult result{};
    if (req.kind == PromptKind::Confirm)
    {
        const std::wstring title = req.title.empty() ? L"MiDisplay" : req.title;
        int const choice = MessageBoxW(
            owner,
            req.message.c_str(),
            title.c_str(),
            MB_OKCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND);
        result.confirmed = (choice == IDOK);
        return result;
    }

    std::vector<uint8_t> mem;
    mem.reserve(512u);

    DLGTEMPLATE tmpl{};
    tmpl.style = DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    tmpl.dwExtendedStyle = 0;
    tmpl.cdit = 4;
    tmpl.cx = 220;
    tmpl.cy = 78;
    detail::AppendPod(mem, tmpl);

    uint16_t const zero = 0u;
    detail::AppendPod(mem, zero);
    detail::AppendPod(mem, zero);
    detail::AppendWideStr(mem, req.title.empty() ? L"MiDisplay" : req.title);

    uint16_t const fontSize = 9u;
    detail::AppendPod(mem, fontSize);
    detail::AppendWideStr(mem, L"Segoe UI");

    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | SS_LEFT, 10, 8, 200, 14, detail::kCtrlLabel, 0x0082u, L"");
    DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL;
    if (req.kind == PromptKind::SecretToken) editStyle |= ES_PASSWORD;
    detail::AppendDialogItem(mem, editStyle, 10, 26, 200, 16, detail::kCtrlEdit, 0x0081u, L"");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 104, 52, 50, 16, IDOK, 0x0080u, L"确定");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 160, 52, 50, 16, IDCANCEL, 0x0080u, L"取消");

    detail::DialogContext ctx{ &req, {}, false };
    INT_PTR const ret = DialogBoxIndirectParamW(
        GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(mem.data()),
        owner,
        &detail::PromptDialogProc,
        reinterpret_cast<LPARAM>(&ctx));

    if (ret == IDOK && ctx.confirmed)
    {
        result.confirmed = true;
        result.utf8Value = WideToUtf8Win32(ctx.output);
    }

    if (req.kind == PromptKind::SecretToken && !ctx.output.empty())
    {
        SecureZeroMemory(ctx.output.data(), ctx.output.size() * sizeof(wchar_t));
    }
    return result;
}

// Dual-field modal prompt (e.g., BLE manual pair: Device ID + masked Secret Token).
inline DualFieldResult ShowDualFieldPrompt(HWND owner, const DualFieldRequest& req)
{
    DualFieldResult result{};
    std::vector<uint8_t> mem;
    mem.reserve(768u);

    DLGTEMPLATE tmpl{};
    tmpl.style = DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    tmpl.dwExtendedStyle = 0;
    tmpl.cdit = 6;
    tmpl.cx = 230;
    tmpl.cy = 114;
    detail::AppendPod(mem, tmpl);

    uint16_t const zero = 0u;
    detail::AppendPod(mem, zero);
    detail::AppendPod(mem, zero);
    detail::AppendWideStr(mem, req.title.empty() ? L"MiDisplay" : req.title);

    uint16_t const fontSize = 9u;
    detail::AppendPod(mem, fontSize);
    detail::AppendWideStr(mem, L"Segoe UI");

    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | SS_LEFT, 10, 8, 210, 12, detail::kCtrlLabel, 0x0082u, L"");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 10, 22, 210, 16, detail::kCtrlEdit, 0x0081u, L"");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | SS_LEFT, 10, 46, 210, 12, detail::kCtrlLabel2, 0x0082u, L"");
    DWORD style2 = WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL;
    if (req.maskField2) style2 |= ES_PASSWORD;
    detail::AppendDialogItem(mem, style2, 10, 60, 210, 16, detail::kCtrlEdit2, 0x0081u, L"");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 114, 88, 50, 16, IDOK, 0x0080u, L"确定");
    detail::AppendDialogItem(mem, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 170, 88, 50, 16, IDCANCEL, 0x0080u, L"取消");

    detail::DualDialogContext ctx{ &req, {}, {}, false };
    INT_PTR const ret = DialogBoxIndirectParamW(
        GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(mem.data()),
        owner,
        &detail::DualDialogProc,
        reinterpret_cast<LPARAM>(&ctx));

    if (ret == IDOK && ctx.confirmed)
    {
        result.confirmed = true;
        result.utf8Value1 = WideToUtf8Win32(ctx.output1);
        result.utf8Value2 = WideToUtf8Win32(ctx.output2);
    }

    if (req.maskField2 && !ctx.output2.empty())
    {
        SecureZeroMemory(ctx.output2.data(), ctx.output2.size() * sizeof(wchar_t));
    }
    return result;
}

// Native Win32 modal hotkey capture dialog: captures key + modifiers, Esc cancels, returns "<win32ModMask>:<vk>".
inline HotkeyCaptureResult ShowHotkeyCaptureDialog(
    HWND owner,
    std::wstring_view title,
    bool allowF13ToF24 = true)
{
    HotkeyCaptureResult result{};
    std::vector<uint8_t> mem;
    mem.reserve(512u);

    DLGTEMPLATE tmpl{};
    tmpl.style = DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    tmpl.dwExtendedStyle = 0;
    tmpl.cdit = 2;
    tmpl.cx = 220;
    tmpl.cy = 68;
    detail::AppendPod(mem, tmpl);

    uint16_t const zero = 0u;
    detail::AppendPod(mem, zero);
    detail::AppendPod(mem, zero);
    detail::AppendWideStr(mem, title.empty() ? L"录制快捷键" : title);

    uint16_t const fontSize = 9u;
    detail::AppendPod(mem, fontSize);
    detail::AppendWideStr(mem, L"Segoe UI");

    detail::AppendDialogItem(
        mem,
        WS_CHILD | WS_VISIBLE | SS_CENTER,
        10, 14, 200, 22,
        detail::kCtrlHotkeyDisplay,
        0x0082u,
        L"请按下组合快捷键（如 Ctrl + Alt + K）\n按 Esc 取消");
    detail::AppendDialogItem(
        mem,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        85, 44, 50, 16,
        IDCANCEL,
        0x0080u,
        L"取消");

    detail::HotkeyDialogContext ctx{};
    ctx.allowF13ToF24 = allowF13ToF24;
    INT_PTR const ret = DialogBoxIndirectParamW(
        GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(mem.data()),
        owner,
        &detail::HotkeyDialogProc,
        reinterpret_cast<LPARAM>(&ctx));

    if (ret == IDOK && ctx.captured)
    {
        result.confirmed = true;
        result.win32ModMask = ctx.modMask;
        result.vk = ctx.vk;
        result.spec = std::to_string(ctx.modMask) + ":" + std::to_string(ctx.vk);
    }
    return result;
}

// Native COM IFileOpenDialog folder picker (FOS_PICKFOLDERS).
inline PromptResult ShowFolderPickerDialog(HWND owner, std::wstring_view title = L"选择默认接收目录")
{
    PromptResult result{};
    HRESULT const hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool const shouldUninit = SUCCEEDED(hrInit);

    IFileOpenDialog* dialog = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_FileOpenDialog,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(hr) && dialog)
    {
        DWORD options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options)))
        {
            dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        if (!title.empty())
        {
            std::wstring t(title);
            dialog->SetTitle(t.c_str());
        }
        if (SUCCEEDED(dialog->Show(owner)))
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item)) && item)
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                {
                    result.confirmed = true;
                    result.utf8Value = WideToUtf8Win32(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dialog->Release();
    }

    if (shouldUninit)
    {
        CoUninitialize();
    }
    return result;
}

// Native Win32 GetSaveFileNameW dialog for exporting diagnostic logs (.log / .txt).
inline PromptResult ShowSaveLogFileDialog(HWND owner, std::wstring_view defaultName = L"MiDisplay-diagnostics.log")
{
    PromptResult result{};
    wchar_t fileBuf[MAX_PATH * 2]{};
    if (!defaultName.empty())
    {
        wcsncpy_s(fileBuf, defaultName.data(), _TRUNCATE);
    }

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"日志文件 (*.log)\0*.log\0文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.lpstrDefExt = L"log";
    ofn.lpstrTitle = L"导出诊断日志";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetSaveFileNameW(&ofn) != FALSE && fileBuf[0] != L'\0')
    {
        result.confirmed = true;
        result.utf8Value = WideToUtf8Win32(fileBuf);
    }
    return result;
}

} // namespace MiDisplay::Win32Dialogs

#endif // _WIN32
