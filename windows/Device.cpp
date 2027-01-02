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
    constexpr wchar_t kHpdJarName[] = L"HpdDirectTool.jar";
    constexpr wchar_t kHpdJarPath[] = L"/data/data/mitv.service/cache/HpdDirectTool.jar";
    constexpr wchar_t kBacklightKey[] = L"g_disp__disp_back_light";
    constexpr wchar_t kLocalDimmingKey[] = L"g_video__vid_local_dimming";
    constexpr wchar_t kPictureModeKey[] = L"g_video__picture_mode";
    constexpr wchar_t kProcessPath[] = L"/system/bin/app_process";

    // 先 push 到 /sdcard，再借 TvService 系统权限复制进 mitv.service 私有目录
    // 优先从 <exeDir>\tools\<jarName> 解析内置 JAR（§1.2.2），并安全回退至 <exeDir>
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

bool Mtk::DeployHpdJar(std::wstring const& address)
{
    return DeployJarFile(address, kHpdJarName, kHpdJarPath);
}

namespace
{
    // MtkDirectTool set <key> <value> 3（第三个参数 update 固定传 3）
    bool SetRegister(std::wstring const& address, wchar_t const* key, int value)
    {
        auto result = Adb::TvServiceRun(address, {
            std::wstring(L"CLASSPATH=") + kMtkJarPath,
            kProcessPath,
            kCacheDir,
            L"MtkDirectTool",
            L"set",
            key,
            std::to_wstring(value),
            L"3",
        });
        return result.has_value();
    }

    // settings get global <key>：仅接受 [minValue, maxValue] 内的整数（"null" / 空串 / 越界均视为无效）
    std::optional<int> GetGlobalInt(std::wstring const& address, wchar_t const* key, int minValue, int maxValue)
    {
        auto raw = Adb::Shell(address, std::wstring(L"settings get global ") + key);
        if (!raw)
        {
            return std::nullopt;
        }
        auto value = Util::ParseInt(*raw);
        if (!value || *value < minValue || *value > maxValue)
        {
            return std::nullopt;
        }
        return value;
    }
}

bool Mtk::SetBacklight(std::wstring const& address, int value)
{
    if (!SetRegister(address, kBacklightKey, value))
    {
        return false;
    }
    RefreshPQ(address);
    if (value >= 1)
    {
        // 合并为一条 shell 减少 adb 子进程开销；value == 0 软熄屏态不写 Settings 防锁死
        auto text = std::to_wstring(value);
        Adb::Shell(address,
            L"settings put global picture_backlight " + text +
            L"; settings put global xiaomi_picture_backlight " + text);
    }
    return true;
}

std::optional<int> Mtk::ReadRegister(std::wstring const& address, std::wstring const& key)
{
    // key 会拼进 logcat grep，仅允许寄存器名字符，杜绝 shell 注入
    if (key.empty() || !std::all_of(key.begin(), key.end(), [](wchar_t ch) {
            return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') || ch == L'_';
        }))
    {
        return std::nullopt;
    }

    Adb::Shell(address, L"logcat -c");
    Adb::TvServiceRun(address, {
        std::wstring(L"CLASSPATH=") + kMtkJarPath,
        kProcessPath,
        kCacheDir,
        L"MtkDirectTool",
        L"get",
        key,
    });

    for (int waitMs : { 350, 650 })
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        auto log = Adb::Shell(address, L"logcat -d | grep 'GET " + key + L"' | tail -1");
        if (!log)
        {
            continue;
        }
        auto marker = log->find(L"= ");
        if (marker == std::wstring::npos)
        {
            continue;
        }
        if (auto value = Util::ParseInt(log->substr(marker + 2)))
        {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<int> Mtk::ReadBacklight(std::wstring const& address)
{
    // 常态轮询优先读 Settings.Global（无 logcat -c / sleep 污染），仅在均无效时才回退寄存器
    if (auto value = GetGlobalInt(address, L"picture_backlight", 1, 100))
    {
        return value;
    }
    if (auto value = GetGlobalInt(address, L"xiaomi_picture_backlight", 1, 100))
    {
        return value;
    }
    return ReadRegister(address, kBacklightKey);
}

bool Mtk::SetLocalDimming(std::wstring const& address, int value)
{
    return SetRegister(address, kLocalDimmingKey, value);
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

bool Mtk::DeployHpdJar()
{
    auto address = Config::DeviceAddress();
    return address ? DeployHpdJar(*address) : false;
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

std::optional<DevicePicture::PictureModeState> DevicePicture::ReadPictureMode(
    std::wstring const& address, bool allowMtkFallback)
{
    if (auto raw = GetGlobalInt(address, L"picture_mode", 0, 999))
    {
        return PictureModeState(*raw);
    }
    if (allowMtkFallback)
    {
        if (auto reg = Mtk::ReadRegister(address, kPictureModeKey); reg && *reg >= 0 && *reg <= 999)
        {
            return PictureModeState(*reg);
        }
    }
    return std::nullopt;
}

int DevicePicture::SetPictureMode(std::wstring const& address, PictureMode mode, bool isHdr)
{
    int target = BleProtocol::TargetPictureModeRaw(mode, isHdr);
    if (target < 0)
    {
        return -1;
    }
    Adb::Shell(address, L"settings put global picture_mode " + std::to_wstring(target));
    return target;
}

std::optional<DevicePicture::LocalDimmingLevel> DevicePicture::ReadLocalDimming(
    std::wstring const& address, bool preferMtk)
{
    if (preferMtk)
    {
        if (auto reg = Mtk::ReadRegister(address, kLocalDimmingKey))
        {
            if (auto level = BleProtocol::ParseLocalDimming(*reg))
            {
                return level;
            }
        }
    }
    wchar_t const* const keys[] = { L"picture_local_dimming", L"tv_picture_video_local_dimming" };
    for (auto const* key : keys)
    {
        if (auto value = GetGlobalInt(address, key, 0, 3))
        {
            return BleProtocol::ParseLocalDimming(*value);
        }
    }
    return std::nullopt;
}

bool DevicePicture::SetLocalDimming(std::wstring const& address, int level)
{
    if (!BleProtocol::ParseLocalDimming(level))
    {
        return false;
    }
    bool ok = Mtk::SetLocalDimming(address, level);
    auto text = std::to_wstring(level);
    Adb::Shell(address,
        L"settings put global picture_local_dimming " + text +
        L"; settings put global tv_picture_video_local_dimming " + text);
    Mtk::RefreshPQ(address);
    return ok;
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
