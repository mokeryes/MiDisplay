#include <windows.h>
#include <iostream>
#include <stdexcept>
#include <string>

#include "../Startup.h"

namespace
{
    constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

    void Require(bool condition, char const* message)
    {
        if (!condition) throw std::runtime_error(message);
    }

    // Override HKCU for this process only; tests never write a real startup entry.
    class RegistrySandbox
    {
    public:
        RegistrySandbox()
        {
            m_path = L"Software\\Wuhan\\MiDisplay.Tests\\Startup-" + std::to_wstring(GetCurrentProcessId())
                + L"-" + std::to_wstring(GetTickCount64());
            Require(RegCreateKeyExW(HKEY_CURRENT_USER, m_path.c_str(), 0, nullptr, 0,
                KEY_ALL_ACCESS, nullptr, &m_key, nullptr) == ERROR_SUCCESS, "Create registry sandbox");
            if (RegOverridePredefKey(HKEY_CURRENT_USER, m_key) != ERROR_SUCCESS)
            {
                RegCloseKey(m_key);
                RegDeleteTreeW(HKEY_CURRENT_USER, m_path.c_str());
                throw std::runtime_error("Redirect HKCU to sandbox");
            }
        }
        ~RegistrySandbox()
        {
            RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
            RegCloseKey(m_key);
            RegDeleteTreeW(HKEY_CURRENT_USER, m_path.c_str());
        }
    private:
        std::wstring m_path;
        HKEY m_key{};
    };
}

int main()
{
    try
    {
        RegistrySandbox sandbox;
        Require(Startup::IsEnabled() == false, "Disabled when Run key is absent");
        Require(Startup::SetEnabled(false), "Disabling an absent entry succeeds");
        Require(Startup::SetEnabled(true), "Enable startup");
        Require(Startup::IsEnabled() == true, "Read enabled state from Windows");

        wchar_t executable[MAX_PATH]{};
        Require(GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0, "Get executable path");
        std::wstring expected = Startup::BuildRunCommand(executable);
        Require(expected == (L"\"" + std::wstring(executable) + L"\" --login"),
            "BuildRunCommand appends --login per Spec §5.3");
        wchar_t command[MAX_PATH]{};
        DWORD size = sizeof(command);
        DWORD type{};
        Require(RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"MiDisplay", RRF_RT_REG_SZ,
            &type, command, &size) == ERROR_SUCCESS, "Read registered command");
        Require(type == REG_SZ && command == expected, "Register the full quoted executable path with --login");
        Require(Startup::SetEnabled(true), "Enabling twice succeeds");

        // Verify legacy Run entry migration helper (same directory migrates, portable copy preserved)
        Require(Startup::ShouldMigrateRunCommand(
            L"\"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\MiDisplay.exe\"",
            L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe"),
            "Should migrate same-directory legacy MiDisplay.exe");
        Require(Startup::ShouldMigrateRunCommand(
            L"\"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe\"",
            L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe"),
            "Should migrate same-directory midisplayd.exe missing --login");
        Require(!Startup::ShouldMigrateRunCommand(
            L"\"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe\" --login",
            L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe"),
            "Canonical command needs no migration");
        Require(!Startup::ShouldMigrateRunCommand(
            L"\"C:\\Portable MiDisplay\\MiDisplay.exe\"",
            L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe"),
            "Never touch portable copy in another directory");

        // End-to-end registry migration test in sandbox
        std::wstring exeStr(executable);
        size_t const slash = exeStr.find_last_of(L"\\/");
        Require(slash != std::wstring::npos, "Executable has directory separator");
        std::wstring const sameDirLegacy = L"\"" + exeStr.substr(0, slash + 1) + L"MiDisplay.exe\"";
        HKEY key{};
        Require(RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS, "Open Run key for legacy seed");
        Require(RegSetValueExW(key, L"MiDisplay", 0, REG_SZ,
            reinterpret_cast<BYTE const*>(sameDirLegacy.c_str()),
            static_cast<DWORD>((sameDirLegacy.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS,
            "Seed legacy same-directory MiDisplay.exe Run value");
        RegCloseKey(key);
        Require(Startup::MigrateLegacyRunEntryIfNeeded(), "Migrate legacy same-directory Run entry");
        size = sizeof(command);
        Require(RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"MiDisplay", RRF_RT_REG_SZ,
            &type, command, &size) == ERROR_SUCCESS && command == expected,
            "Migrated Run entry equals canonical --login command");
        Require(!Startup::MigrateLegacyRunEntryIfNeeded(), "Second migration call is idempotent no-op");

        std::wstring const portableCmd = L"\"C:\\Portable MiDisplay\\MiDisplay.exe\"";
        Require(RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS, "Open Run key for portable seed");
        Require(RegSetValueExW(key, L"MiDisplay", 0, REG_SZ,
            reinterpret_cast<BYTE const*>(portableCmd.c_str()),
            static_cast<DWORD>((portableCmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS,
            "Seed portable Run value");
        RegCloseKey(key);
        Require(!Startup::MigrateLegacyRunEntryIfNeeded(), "Must not migrate portable Run entry");
        size = sizeof(command);
        Require(RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"MiDisplay", RRF_RT_REG_SZ,
            &type, command, &size) == ERROR_SUCCESS && command == portableCmd,
            "Portable Run entry preserved verbatim");

        Require(Startup::SetEnabled(true), "Restore canonical Run entry before cleanup test");

        Require(RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS, "Open Run key");
        DWORD marker = 123;
        auto unrelatedStatus = RegSetValueExW(key, L"UnrelatedApp", 0, REG_DWORD,
            reinterpret_cast<BYTE const*>(&marker), sizeof(marker));
        RegCloseKey(key);
        Require(unrelatedStatus == ERROR_SUCCESS, "Create unrelated startup entry");
        Require(Startup::SetEnabled(false), "Disable startup");
        Require(Startup::IsEnabled() == false, "Read disabled state");
        Require(Startup::SetEnabled(false), "Disabling twice succeeds");
        size = sizeof(marker);
        Require(RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"UnrelatedApp", RRF_RT_REG_DWORD,
            nullptr, &marker, &size) == ERROR_SUCCESS && marker == 123, "Preserve unrelated startup entries");

        Require(RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS, "Open Run key again");
        auto malformedStatus = RegSetValueExW(key, L"MiDisplay", 0, REG_DWORD,
            reinterpret_cast<BYTE const*>(&marker), sizeof(marker));
        RegCloseKey(key);
        Require(malformedStatus == ERROR_SUCCESS, "Create malformed registration");
        Require(!Startup::IsEnabled().has_value(), "Report malformed registration as an error");
        Require(Startup::SetEnabled(true) && Startup::IsEnabled() == true, "Replace malformed registration");
        std::cout << "Startup registration tests passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
