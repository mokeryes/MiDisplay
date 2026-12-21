#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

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

struct DialogContext
{
    const PromptRequest* request{ nullptr };
    std::wstring output;
    bool confirmed{ false };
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
                HWND edit = GetDlgItem(dlg, kCtrlEdit);
                int const len = edit ? GetWindowTextLengthW(edit) : 0;
                if (len > 0)
                {
                    ctx->output.resize(static_cast<size_t>(len) + 1u);
                    int const copied = GetWindowTextW(edit, ctx->output.data(), len + 1);
                    ctx->output.resize(static_cast<size_t>((std::max)(0, copied)));
                }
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

} // namespace detail

// Lightweight native Win32 modal prompt skeleton (text input, masked secret token, confirmation).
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
    tmpl.cdit = 4; // label + edit + OK + Cancel
    tmpl.x = 0;
    tmpl.y = 0;
    tmpl.cx = 220;
    tmpl.cy = 78;
    detail::AppendPod(mem, tmpl);

    uint16_t const noMenu = 0u;
    uint16_t const defaultClass = 0u;
    detail::AppendPod(mem, noMenu);
    detail::AppendPod(mem, defaultClass);
    detail::AppendWideStr(mem, req.title.empty() ? L"MiDisplay" : req.title);

    uint16_t const fontSize = 9u;
    detail::AppendPod(mem, fontSize);
    detail::AppendWideStr(mem, L"Segoe UI");

    // Static label (atom 0x0082)
    detail::AppendDialogItem(
        mem,
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        10, 8, 200, 14,
        detail::kCtrlLabel,
        0x0082u,
        L"");

    // Edit box (atom 0x0081)
    DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL;
    if (req.kind == PromptKind::SecretToken)
    {
        editStyle |= ES_PASSWORD;
    }
    detail::AppendDialogItem(
        mem,
        editStyle,
        10, 26, 200, 16,
        detail::kCtrlEdit,
        0x0081u,
        L"");

    // OK button (atom 0x0080)
    detail::AppendDialogItem(
        mem,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        104, 52, 50, 16,
        IDOK,
        0x0080u,
        L"确定");

    // Cancel button (atom 0x0080)
    detail::AppendDialogItem(
        mem,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        160, 52, 50, 16,
        IDCANCEL,
        0x0080u,
        L"取消");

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

} // namespace MiDisplay::Win32Dialogs

#endif // _WIN32
