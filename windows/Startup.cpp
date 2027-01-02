#include "Startup.h"

#include <windows.h>
#include <string>
#include <string_view>

namespace
{
    constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    constexpr wchar_t kValueName[] = L"MiDisplay";
    constexpr wchar_t kLegacyValueName[] = L"MonitorSwitch";
    constexpr wchar_t kLoginFlag[] = L" --login";

    std::wstring_view TrimWide(std::wstring_view sv) noexcept
    {
        while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n'))
        {
            sv.remove_prefix(1u);
        }
        while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n'))
        {
            sv.remove_suffix(1u);
        }
        return sv;
    }

    bool EqualsAsciiIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0u; i < a.size(); ++i)
        {
            wchar_t const ca = (a[i] >= L'A' && a[i] <= L'Z') ? static_cast<wchar_t>(a[i] - L'A' + L'a') : a[i];
            wchar_t const cb = (b[i] >= L'A' && b[i] <= L'Z') ? static_cast<wchar_t>(b[i] - L'A' + L'a') : b[i];
            if (ca != cb) return false;
        }
        return true;
    }

    std::wstring NormalizeDir(std::wstring_view path)
    {
        size_t const slash = path.find_last_of(L"\\/");
        if (slash == std::wstring_view::npos) return {};
        std::wstring dir(path.substr(0u, slash));
        for (wchar_t& ch : dir)
        {
            if (ch == L'/') ch = L'\\';
        }
        while (dir.size() > 3u && dir.back() == L'\\')
        {
            dir.pop_back();
        }
        return dir;
    }

    std::wstring_view ExtractBasename(std::wstring_view path) noexcept
    {
        size_t const slash = path.find_last_of(L"\\/");
        return (slash == std::wstring_view::npos) ? path : path.substr(slash + 1u);
    }

    std::wstring_view ExtractCommandExecutable(std::wstring_view command) noexcept
    {
        command = TrimWide(command);
        if (command.empty()) return {};
        if (command.front() == L'"')
        {
            size_t const close = command.find(L'"', 1u);
            if (close == std::wstring_view::npos || close <= 1u) return {};
            return command.substr(1u, close - 1u);
        }
        size_t const exePos = command.find(L".exe");
        if (exePos == std::wstring_view::npos)
        {
            size_t const exeUpper = command.find(L".EXE");
            if (exeUpper != std::wstring_view::npos)
            {
                return command.substr(0u, exeUpper + 4u);
            }
        }
        else
        {
            return command.substr(0u, exePos + 4u);
        }
        size_t const sp = command.find_first_of(L" \t");
        return (sp == std::wstring_view::npos) ? command : command.substr(0u, sp);
    }
}

std::wstring Startup::BuildRunCommand(std::wstring_view exePath)
{
    if (exePath.empty()) return {};
    std::wstring command;
    command.reserve(exePath.size() + 2u + std::wstring_view(kLoginFlag).size());
    command.push_back(L'"');
    command.append(exePath.data(), exePath.size());
    command.push_back(L'"');
    command.append(kLoginFlag);
    return command;
}

bool Startup::ShouldMigrateRunCommand(std::wstring_view existingCommand, std::wstring_view currentExePath)
{
    std::wstring_view const trimmed = TrimWide(existingCommand);
    if (trimmed.empty() || currentExePath.empty()) return false;

    std::wstring const canonical = BuildRunCommand(currentExePath);
    if (EqualsAsciiIgnoreCase(trimmed, canonical))
    {
        return false;
    }

    std::wstring_view const existingExe = ExtractCommandExecutable(trimmed);
    if (existingExe.empty()) return false;

    std::wstring const existingDir = NormalizeDir(existingExe);
    std::wstring const currentDir = NormalizeDir(currentExePath);
    if (existingDir.empty() || currentDir.empty() || !EqualsAsciiIgnoreCase(existingDir, currentDir))
    {
        // Owned by a different directory (e.g., a portable copy) -> never touch.
        return false;
    }

    std::wstring_view const existingBase = ExtractBasename(existingExe);
    std::wstring_view const currentBase = ExtractBasename(currentExePath);
    return EqualsAsciiIgnoreCase(existingBase, L"MiDisplay.exe")
        || EqualsAsciiIgnoreCase(existingBase, L"midisplayd.exe")
        || EqualsAsciiIgnoreCase(existingBase, currentBase);
}

std::optional<bool> Startup::IsEnabled()
{
    wchar_t command[MAX_PATH + 1]{};
    DWORD size = sizeof(command);
    auto status = RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ,
        nullptr, command, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return false;
    if (status != ERROR_SUCCESS) return std::nullopt;
    return command[0] != L'\0';
}

bool Startup::SetEnabled(bool enabled)
{
    std::wstring command;
    if (enabled)
    {
        wchar_t path[MAX_PATH]{};
        DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) return false;
        command = BuildRunCommand(std::wstring_view(path, length));
        // Windows documents a maximum command-line length of 260 for Run values.
        if (command.empty() || command.size() >= MAX_PATH) return false;
    }

    HKEY key = nullptr;
    auto status = enabled
        ? RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
        : RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key);
    if (!enabled && (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND)) return true;
    if (status != ERROR_SUCCESS) return false;

    if (enabled)
    {
        status = RegSetValueExW(key, kValueName, 0, REG_SZ,
            reinterpret_cast<BYTE const*>(command.c_str()),
            static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
        if (status == ERROR_SUCCESS)
        {
            RegDeleteValueW(key, kLegacyValueName);
        }
    }
    else
    {
        status = RegDeleteValueW(key, kValueName);
        if (status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
        RegDeleteValueW(key, kLegacyValueName);
    }
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool Startup::MigrateLegacyRunEntryIfNeeded()
{
    wchar_t existingBuf[MAX_PATH + 1]{};
    DWORD size = sizeof(existingBuf);
    auto status = RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ,
        nullptr, existingBuf, &size);
    if (status != ERROR_SUCCESS || existingBuf[0] == L'\0')
    {
        return false;
    }

    wchar_t selfPath[MAX_PATH]{};
    DWORD const selfLen = GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    if (selfLen == 0 || selfLen >= MAX_PATH)
    {
        return false;
    }
    std::wstring_view const selfView(selfPath, selfLen);
    if (!ShouldMigrateRunCommand(existingBuf, selfView))
    {
        return false;
    }

    return SetEnabled(true);
}
