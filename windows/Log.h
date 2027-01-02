#pragma once

#include <windows.h>

#include <mutex>
#include <string>

#include "AppLogger.h"
#include "Util.h"

// 诊断日志桥接：
// 1. 同步转发到 MiDisplay::AppLogger（%LOCALAPPDATA%\MiDisplay\Logs\midisplay.log，10MB 轮转 + Token 脱敏）；
// 2. 保留 %LOCALAPPDATA%\MiDisplay\app.log（超过 512 KB 自动截断重写），CI InstallerSmoke.ps1 依赖该文件。
namespace Log
{
    inline constexpr ULONGLONG kMaxLegacyLogBytes = 512ull * 1024ull;

    inline std::wstring Directory()
    {
        wchar_t overrideBuf[MAX_PATH * 2]{};
        DWORD overrideLen = GetEnvironmentVariableW(
            L"MIDISPLAY_CONFIG_DIR", overrideBuf, static_cast<DWORD>(std::size(overrideBuf)));
        if (overrideLen > 0 && overrideLen < std::size(overrideBuf))
        {
            std::wstring directory(overrideBuf, overrideLen);
            CreateDirectoryW(directory.c_str(), nullptr);
            return directory;
        }
        wchar_t buffer[MAX_PATH * 2]{};
        DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(std::size(buffer)));
        std::wstring directory = length > 0 ? std::wstring(buffer, length) : std::wstring(L".");
        directory += L"\\MiDisplay";
        CreateDirectoryW(directory.c_str(), nullptr);
        return directory;
    }

    inline std::wstring Path()
    {
        return Directory() + L"\\app.log";
    }

    inline void Clear()
    {
        DeleteFileW(Path().c_str());
    }

    inline void Line(std::wstring const& text)
    {
        static std::mutex mutex;
        std::lock_guard<std::mutex> lock(mutex);

        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t stamp[64]{};
        swprintf_s(stamp, L"[%02d:%02d:%02d.%03d] ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);

        // 滚动脱敏主日志（自动享受 2MB x 5 轮转与蓝牙 Token 脱敏）
        MiDisplay::AppLogger::Shared().Info(Util::WideToUtf8(text));

        std::wstring line = std::wstring(stamp) + text + L"\r\n";
        std::wstring path = Path();
        // 兼容 app.log：超过 512 KB 时以 CREATE_ALWAYS 截断重写，防止无限增长
        DWORD disposition = OPEN_ALWAYS;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info))
        {
            ULONGLONG size = (static_cast<ULONGLONG>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            if (size > kMaxLegacyLogBytes) disposition = CREATE_ALWAYS;
        }
        HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            DWORD written = 0;
            WriteFile(file, line.c_str(), static_cast<DWORD>(line.size() * sizeof(wchar_t)), &written, nullptr);
            CloseHandle(file);
        }
    }
}
