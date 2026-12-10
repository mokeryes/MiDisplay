#include "pch.h"

#include "Device.h"
#include "Adb.h"
#include "Config.h"
#include "Util.h"

#include <regex>

namespace
{
    constexpr wchar_t kCacheDir[] = L"/data/data/mitv.service/cache";
    constexpr wchar_t kMtkJarName[] = L"MtkDirectTool.jar";
    constexpr wchar_t kVolJarName[] = L"VolDirectTool.jar";
    constexpr wchar_t kMtkJarPath[] = L"/data/data/mitv.service/cache/MtkDirectTool.jar";
    constexpr wchar_t kVolJarPath[] = L"/data/data/mitv.service/cache/VolDirectTool.jar";
    constexpr wchar_t kBacklightKey[] = L"g_disp__disp_back_light";
    constexpr wchar_t kProcessPath[] = L"/system/bin/app_process";

    // 先 push 到 /sdcard，再借 TvService 系统权限复制进 mitv.service 私有目录
    bool DeployJarFile(std::wstring const& address, std::wstring const& jarName, std::wstring const& remotePath)
    {
        auto local = Util::FindAsset(jarName);
        if (local.empty())
        {
            return false;
        }
        std::wstring staged = std::wstring(L"/sdcard/") + jarName;
        if (!Adb::Push(address, local, staged))
        {
            return false;
        }
        Adb::TvServiceRun(address, { L"cp", staged, remotePath });
        return true;
    }

    std::optional<std::pair<int, int>> ParseVolume(std::wstring const& output)
    {
        // "[V] volume is 18 in range [0..100]"
        static const std::wregex pattern(L"volume is (\\d+) in range \\[0\\.\\.(\\d+)\\]");
        std::wsmatch match;
        if (!std::regex_search(output, match, pattern))
        {
            return std::nullopt;
        }
        return std::make_pair(std::stoi(match[1].str()), std::stoi(match[2].str()));
    }
}

bool Mtk::DeployJar(std::wstring const& address)
{
    return DeployJarFile(address, kMtkJarName, kMtkJarPath);
}

bool Mtk::SetBacklight(std::wstring const& address, int value)
{
    auto result = Adb::TvServiceRun(address, {
        std::wstring(L"CLASSPATH=") + kMtkJarPath,
        kProcessPath,
        kCacheDir,
        L"MtkDirectTool",
        L"set",
        kBacklightKey,
        std::to_wstring(value),
        L"3",
    });
    return result.has_value();
}

std::optional<int> Mtk::ReadBacklight(std::wstring const& address)
{
    Adb::Shell(address, L"logcat -c");
    Adb::TvServiceRun(address, {
        std::wstring(L"CLASSPATH=") + kMtkJarPath,
        kProcessPath,
        kCacheDir,
        L"MtkDirectTool",
        L"get",
        kBacklightKey,
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto log = Adb::Shell(address, L"logcat -d | grep 'GET g_disp__disp_back_light' | tail -1");
    if (!log)
    {
        return std::nullopt;
    }
    auto marker = log->find(L"= ");
    if (marker == std::wstring::npos)
    {
        return std::nullopt;
    }
    return Util::ParseInt(log->substr(marker + 2));
}

void Mtk::RefreshPQ(std::wstring const& address)
{
    Adb::Shell(address, L"am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7");
}

bool Mtk::DeployJar()
{
    auto address = Config::DeviceAddress();
    return address ? DeployJar(*address) : false;
}

bool Mtk::SetBacklight(int value)
{
    auto address = Config::DeviceAddress();
    return address ? SetBacklight(*address, value) : false;
}

std::optional<int> Mtk::ReadBacklight()
{
    auto address = Config::DeviceAddress();
    return address ? ReadBacklight(*address) : std::nullopt;
}

void Mtk::RefreshPQ()
{
    if (auto address = Config::DeviceAddress()) RefreshPQ(*address);
}

bool VolDirect::DeployJar(std::wstring const& address)
{
    return DeployJarFile(address, kVolJarName, kVolJarPath);
}

bool VolDirect::Set(std::wstring const& address, int value, bool showOsd)
{
    auto result = Adb::TvServiceRun(address, {
        std::wstring(L"CLASSPATH=") + kVolJarPath,
        kProcessPath,
        kCacheDir,
        L"VolDirectTool",
        L"set",
        L"3",
        std::to_wstring(value),
        showOsd ? L"1" : L"0",
    });
    return result.has_value();
}

bool VolDirect::ToggleMute(std::wstring const& address, bool showOsd)
{
    auto result = Adb::TvServiceRun(address, {
        std::wstring(L"CLASSPATH=") + kVolJarPath,
        kProcessPath,
        kCacheDir,
        L"VolDirectTool",
        L"mute",
        showOsd ? L"1" : L"0",
    });
    if (result && result->find(L"Parcel") != std::wstring::npos)
    {
        return true;
    }
    auto fallback = Adb::Exec(address, { L"shell", L"input keyevent KEYCODE_VOLUME_MUTE" });
    return fallback && fallback->exitCode == 0;
}

bool VolDirect::DeployJar()
{
    auto address = Config::DeviceAddress();
    return address ? DeployJar(*address) : false;
}

bool VolDirect::Set(int value, bool showOsd)
{
    auto address = Config::DeviceAddress();
    return address ? Set(*address, value, showOsd) : false;
}

bool VolDirect::ToggleMute(bool showOsd)
{
    auto address = Config::DeviceAddress();
    return address ? ToggleMute(*address, showOsd) : false;
}

std::optional<std::pair<int, int>> QueryVolume(std::wstring const& address)
{
    auto output = Adb::Shell(address, L"cmd media_session volume --stream 3 --get");
    if (!output)
    {
        return std::nullopt;
    }
    return ParseVolume(*output);
}

std::optional<std::pair<int, int>> QueryVolume()
{
    auto address = Config::DeviceAddress();
    return address ? QueryVolume(*address) : std::nullopt;
}
