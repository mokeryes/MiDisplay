#include "pch.h"

#include <knownfolders.h>

#include "AppLogger.h"
#include "Config.h"
#include "Util.h"

#include <mutex>
#include <random>

namespace
{
    constexpr wchar_t kRegistryPath[] = L"Software\\Wuhan\\MiDisplay";
    constexpr wchar_t kLegacyRegistryPath[] = L"Software\\Wuhan\\MonitorSwitch";
    constexpr wchar_t kLegacyDeviceAddressValue[] = L"DeviceAddress";
    constexpr wchar_t kLegacyAdbAddressValue[] = L"AdbAddress";
    constexpr wchar_t kMonitorsValue[] = L"Monitors";
    constexpr wchar_t kSelectedMonitorIdValue[] = L"SelectedMonitorId";
    constexpr wchar_t kCaptureVolumeKeysValue[] = L"CaptureVolumeKeys";
    constexpr wchar_t kShowMonitorVolumeOsdValue[] = L"ShowMonitorVolumeOsd";
    constexpr wchar_t kSyncInputSwitchValue[] = L"SyncInputSwitch";
    constexpr wchar_t kHotkeysJsonValue[] = L"HotkeysJson";
    constexpr wchar_t kShowPictureControlsValue[] = L"ShowPictureControlsInPanel";
    constexpr wchar_t kShowDisplayCardValue[] = L"ShowDisplayCardInPanel";
    constexpr wchar_t kDebugLoggingValue[] = L"DebugLogging";
    constexpr wchar_t kOffHostAutoDisconnectValue[] = L"OffHostAutoDisconnectEnabled";
    constexpr wchar_t kHostIdValue[] = L"HostId";
    constexpr wchar_t kExternalDisplaysJsonValue[] = L"ExternalDisplaysJson";
    constexpr wchar_t kPeerLinkJsonValue[] = L"PeerLinkJson";
    constexpr wchar_t kClipboardSyncEnabledValue[] = L"ClipboardSyncEnabled";
    constexpr wchar_t kDefaultPasteDirectoryValue[] = L"DefaultPasteDirectory";
    constexpr wchar_t kSoftKvmJsonValue[] = L"SoftKvmJson";
    constexpr wchar_t kFirstRunSystemAuthPromptedValue[] = L"FirstRunSystemAuthPrompted";
    constexpr wchar_t kPortHostOverridesJsonValue[] = L"PortHostOverridesJson";
    constexpr wchar_t kDisplayAliasesJsonValue[] = L"DisplayAliasesJson";

    std::optional<std::wstring> ReadRegistryStringFrom(wchar_t const* subKey, wchar_t const* valueName)
    {
        DWORD size = 0;
        DWORD type = 0;
        LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_SZ, &type, nullptr, &size);
        if (status != ERROR_SUCCESS || size < sizeof(wchar_t))
        {
            return std::nullopt;
        }
        std::wstring buffer(size / sizeof(wchar_t), L'\0');
        status = RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_SZ, &type, buffer.data(), &size);
        if (status != ERROR_SUCCESS)
        {
            return std::nullopt;
        }
        buffer.resize(size / sizeof(wchar_t));
        while (!buffer.empty() && buffer.back() == L'\0')
        {
            buffer.pop_back();
        }
        if (buffer.empty())
        {
            return std::nullopt;
        }
        return buffer;
    }

    std::optional<DWORD> ReadRegistryDwordFrom(wchar_t const* subKey, wchar_t const* valueName)
    {
        DWORD value = 0;
        DWORD size = sizeof(value);
        LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_DWORD, nullptr, &value, &size);
        if (status != ERROR_SUCCESS)
        {
            return std::nullopt;
        }
        return value;
    }

    bool WriteRegistryString(wchar_t const* valueName, std::optional<std::wstring> const& value)
    {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        {
            return false;
        }
        LSTATUS status = ERROR_SUCCESS;
        if (value && !value->empty())
        {
            status = RegSetValueExW(
                key,
                valueName,
                0,
                REG_SZ,
                reinterpret_cast<BYTE const*>(value->c_str()),
                static_cast<DWORD>((value->size() + 1) * sizeof(wchar_t)));
        }
        else
        {
            status = RegDeleteValueW(key, valueName);
            if (status == ERROR_FILE_NOT_FOUND)
            {
                status = ERROR_SUCCESS;
            }
        }
        RegCloseKey(key);
        return status == ERROR_SUCCESS;
    }

    bool WriteRegistryDword(wchar_t const* valueName, DWORD value)
    {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
        auto status = RegSetValueExW(key, valueName, 0, REG_DWORD,
            reinterpret_cast<BYTE const*>(&value), sizeof(value));
        RegCloseKey(key);
        return status == ERROR_SUCCESS;
    }

    // 首次升级至 MiDisplay 时，若 HKCU\Software\Wuhan\MiDisplay 尚未配置，
    // 自动从旧版 HKCU\Software\Wuhan\MonitorSwitch 无损迁入所有显示器与偏好设置。
    void EnsureLegacyRegistryMigrated()
    {
        static std::once_flag migratedOnce;
        std::call_once(migratedOnce, [] {
            bool hasNewData =
                ReadRegistryStringFrom(kRegistryPath, kMonitorsValue).has_value() ||
                ReadRegistryStringFrom(kRegistryPath, kLegacyDeviceAddressValue).has_value() ||
                ReadRegistryStringFrom(kRegistryPath, kLegacyAdbAddressValue).has_value() ||
                ReadRegistryStringFrom(kRegistryPath, kSelectedMonitorIdValue).has_value() ||
                ReadRegistryDwordFrom(kRegistryPath, kCaptureVolumeKeysValue).has_value();
            if (hasNewData)
            {
                return;
            }

            for (wchar_t const* keyName : {
                kMonitorsValue, kSelectedMonitorIdValue, kLegacyDeviceAddressValue, kLegacyAdbAddressValue
            })
            {
                if (auto legacyValue = ReadRegistryStringFrom(kLegacyRegistryPath, keyName))
                {
                    WriteRegistryString(keyName, legacyValue);
                }
            }
            if (auto legacyCapture = ReadRegistryDwordFrom(kLegacyRegistryPath, kCaptureVolumeKeysValue))
            {
                HKEY key = nullptr;
                if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS)
                {
                    DWORD val = *legacyCapture;
                    RegSetValueExW(key, kCaptureVolumeKeysValue, 0, REG_DWORD,
                        reinterpret_cast<BYTE const*>(&val), sizeof(val));
                    RegCloseKey(key);
                }
            }
        });
    }

    std::optional<std::wstring> ReadRegistryString(wchar_t const* valueName)
    {
        EnsureLegacyRegistryMigrated();
        return ReadRegistryStringFrom(kRegistryPath, valueName);
    }
}

std::wstring Config::MonitorProfile::DisplayName() const
{
    auto trimmed = Util::Trim(name);
    return trimmed.empty() ? std::wstring(L"Redmi G Pro 27U") : trimmed;
}

std::optional<std::wstring> Config::MonitorProfile::NormalizedAdbAddress() const
{
    return Config::Normalize(adbAddress);
}

bool Config::MonitorProfile::HasValidBle() const noexcept
{
    return bleEnabled && BleProtocol::IsValidToken(bleToken);
}

bool Config::MonitorProfile::HasValidAdb() const
{
    return adbEnabled && NormalizedAdbAddress().has_value();
}

bool Config::MonitorProfile::HasAnyTransport() const
{
    return HasValidBle() || HasValidAdb();
}

bool Config::MonitorProfile::HasDualTransport() const
{
    return HasValidBle() && HasValidAdb();
}

BleProtocol::MonitorProfileData Config::MonitorProfile::ToData() const
{
    BleProtocol::MonitorProfileData data;
    data.id = id.empty() ? Config::GenerateId() : id;
    data.name = Util::WideToUtf8(DisplayName());
    data.bleEnabled = bleEnabled;
    data.bleDeviceId = BleProtocol::NormalizeDeviceId(bleDeviceId).value_or("");
    data.bleToken = bleToken;
    data.bleAddress = BleProtocol::NormalizeBluetoothAddress(bleAddress);
    data.adbEnabled = adbEnabled;
    data.linkedDisplayKey = Util::WideToUtf8(Util::Trim(linkedDisplayKey));
    data.manualDisplayOverride = manualDisplayOverride;
    if (lastKnownLocalPort.has_value() && BleProtocol::IsValidSourceId(*lastKnownLocalPort))
    {
        data.lastKnownLocalPort = *lastKnownLocalPort;
    }
    auto trimmedAdb = Util::Trim(adbAddress);
    if (auto norm = Config::Normalize(trimmedAdb))
    {
        data.adbAddress = Util::WideToUtf8(*norm);
    }
    else
    {
        data.adbAddress = Util::WideToUtf8(trimmedAdb);
    }
    return data;
}

Config::MonitorProfile Config::MonitorProfile::FromData(BleProtocol::MonitorProfileData const& data)
{
    MonitorProfile profile;
    profile.id = data.id;
    profile.name = Util::Utf8ToWide(data.DisplayName());
    profile.bleEnabled = data.bleEnabled;
    profile.bleDeviceId = data.bleDeviceId;
    profile.bleToken = data.bleToken;
    profile.bleAddress = data.bleAddress;
    profile.adbEnabled = data.adbEnabled;
    profile.adbAddress = Util::Utf8ToWide(data.adbAddress);
    profile.linkedDisplayKey = Util::Utf8ToWide(data.linkedDisplayKey);
    profile.manualDisplayOverride = data.manualDisplayOverride;
    if (data.lastKnownLocalPort.has_value() && BleProtocol::IsValidSourceId(*data.lastKnownLocalPort))
    {
        profile.lastKnownLocalPort = *data.lastKnownLocalPort;
    }
    return profile;
}

std::string Config::GenerateId()
{
    std::random_device rd;
    std::array<uint8_t, 16> bytes{};
    for (size_t i = 0; i < bytes.size(); i += 4)
    {
        uint32_t word = rd();
        bytes[i] = static_cast<uint8_t>(word & 0xFF);
        bytes[i + 1] = static_cast<uint8_t>((word >> 8) & 0xFF);
        bytes[i + 2] = static_cast<uint8_t>((word >> 16) & 0xFF);
        bytes[i + 3] = static_cast<uint8_t>((word >> 24) & 0xFF);
    }
    // RFC 4122 v4 UUID
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
        out.push_back(kHex[bytes[i] >> 4]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

std::string Config::HostId()
{
    static std::mutex mutex;
    static std::string cached;
    std::lock_guard<std::mutex> lock(mutex);
    if (!cached.empty())
    {
        return cached;
    }

    if (auto stored = ReadRegistryString(kHostIdValue))
    {
        auto utf8 = Util::WideToUtf8(*stored);
        if (auto norm = BleProtocol::NormalizeDeviceId(utf8))
        {
            cached = *norm;
            return cached;
        }
    }

    std::random_device rd;
    uint32_t word = rd();
    static constexpr char kUpperHex[] = "0123456789ABCDEF";
    std::string generated;
    generated.reserve(8);
    for (int shift = 28; shift >= 0; shift -= 4)
    {
        generated.push_back(kUpperHex[(word >> shift) & 0xF]);
    }
    WriteRegistryString(kHostIdValue, Util::Utf8ToWide(generated));
    cached = std::move(generated);
    return cached;
}

std::vector<Config::MonitorProfile> Config::LoadMonitors()
{
    if (auto rawJson = ReadRegistryString(kMonitorsValue))
    {
        auto utf8Json = Util::WideToUtf8(*rawJson);
        if (auto parsed = BleProtocol::DeserializeMonitorProfilesJson(utf8Json))
        {
            std::vector<MonitorProfile> profiles;
            profiles.reserve(parsed->size());
            for (auto const& item : *parsed)
            {
                profiles.push_back(MonitorProfile::FromData(item));
            }
            return profiles;
        }
    }

    // 尚未保存多显示器列表时，检查旧版单一 DeviceAddress / AdbAddress 并自动无损迁移
    auto legacyDevice = ReadRegistryString(kLegacyDeviceAddressValue);
    auto legacyAdb = ReadRegistryString(kLegacyAdbAddressValue);
    std::optional<std::string> legacyDeviceUtf8 = legacyDevice ? std::optional<std::string>(Util::WideToUtf8(*legacyDevice)) : std::nullopt;
    std::optional<std::string> legacyAdbUtf8 = legacyAdb ? std::optional<std::string>(Util::WideToUtf8(*legacyAdb)) : std::nullopt;

    auto migratedData = BleProtocol::MigrateLegacySingleMonitor(
        legacyDeviceUtf8 ? std::optional<std::string_view>(*legacyDeviceUtf8) : std::nullopt,
        legacyAdbUtf8 ? std::optional<std::string_view>(*legacyAdbUtf8) : std::nullopt,
        GenerateId());

    if (migratedData.empty())
    {
        return {};
    }

    std::vector<MonitorProfile> migrated;
    migrated.reserve(migratedData.size());
    for (auto const& item : migratedData)
    {
        migrated.push_back(MonitorProfile::FromData(item));
    }

    // 持久化迁移结果，同时原样保留旧版 DeviceAddress 兼容外部脚本与降级场景
    auto encoded = BleProtocol::SerializeMonitorProfilesJson(migratedData);
    WriteRegistryString(kMonitorsValue, Util::Utf8ToWide(encoded));
    if (!ReadRegistryString(kSelectedMonitorIdValue))
    {
        WriteRegistryString(kSelectedMonitorIdValue, Util::Utf8ToWide(migrated.front().id));
    }
    return migrated;
}

bool Config::SaveMonitors(std::vector<MonitorProfile> const& monitors)
{
    std::vector<BleProtocol::MonitorProfileData> dataList;
    dataList.reserve(monitors.size());
    for (auto const& item : monitors)
    {
        dataList.push_back(item.ToData());
    }

    auto encoded = BleProtocol::SerializeMonitorProfilesJson(dataList);
    if (!WriteRegistryString(kMonitorsValue, Util::Utf8ToWide(encoded)))
    {
        return false;
    }

    // 同步维护旧版 DeviceAddress（优先当前选中显示器的有效 ADB 地址）
    auto selectedId = SelectedMonitorId();
    std::optional<std::wstring> primaryAdb;
    for (auto const& item : monitors)
    {
        if (selectedId && item.id == *selectedId)
        {
            if (auto norm = item.NormalizedAdbAddress())
            {
                primaryAdb = norm;
                break;
            }
        }
    }
    if (!primaryAdb)
    {
        for (auto const& item : monitors)
        {
            if (auto norm = item.NormalizedAdbAddress())
            {
                primaryAdb = norm;
                break;
            }
        }
    }
    if (primaryAdb)
    {
        WriteRegistryString(kLegacyDeviceAddressValue, primaryAdb);
    }
    else if (monitors.empty())
    {
        WriteRegistryString(kLegacyDeviceAddressValue, std::nullopt);
    }
    return true;
}

std::optional<std::string> Config::SelectedMonitorId()
{
    auto raw = ReadRegistryString(kSelectedMonitorIdValue);
    if (!raw)
    {
        return std::nullopt;
    }
    auto utf8 = Util::WideToUtf8(Util::Trim(*raw));
    if (utf8.empty())
    {
        return std::nullopt;
    }
    return utf8;
}

bool Config::SetSelectedMonitorId(std::optional<std::string> const& id)
{
    if (id && !id->empty())
    {
        return WriteRegistryString(kSelectedMonitorIdValue, Util::Utf8ToWide(*id));
    }
    return WriteRegistryString(kSelectedMonitorIdValue, std::nullopt);
}

std::optional<Config::MonitorProfile> Config::SelectedMonitor()
{
    auto monitors = LoadMonitors();
    if (monitors.empty())
    {
        return std::nullopt;
    }
    if (auto selectedId = SelectedMonitorId())
    {
        for (auto const& item : monitors)
        {
            if (item.id == *selectedId)
            {
                return item;
            }
        }
    }
    return monitors.front();
}

bool Config::HasConfiguredMonitor()
{
    auto monitors = LoadMonitors();
    for (auto const& item : monitors)
    {
        if (item.HasAnyTransport())
        {
            return true;
        }
    }
    return ReadRegistryString(kLegacyDeviceAddressValue).has_value() ||
           ReadRegistryString(kLegacyAdbAddressValue).has_value();
}

bool Config::UpdateMonitorBleIdentity(
    std::string const& monitorId,
    std::optional<std::string> const& deviceId,
    std::optional<std::string> const& bleAddress)
{
    auto monitors = LoadMonitors();
    bool changed = false;
    for (auto& item : monitors)
    {
        if (item.id != monitorId) continue;
        if (deviceId)
        {
            if (auto normId = BleProtocol::NormalizeDeviceId(*deviceId))
            {
                if (item.bleDeviceId != *normId)
                {
                    item.bleDeviceId = *normId;
                    changed = true;
                }
            }
        }
        if (bleAddress)
        {
            auto normAddr = BleProtocol::NormalizeBluetoothAddress(*bleAddress);
            if (!normAddr.empty() && item.bleAddress != normAddr)
            {
                item.bleAddress = normAddr;
                changed = true;
            }
        }
        break;
    }
    return changed ? SaveMonitors(monitors) : true;
}

std::optional<std::wstring> Config::DeviceAddress()
{
    if (auto selected = SelectedMonitor())
    {
        if (selected->adbEnabled)
        {
            if (auto norm = selected->NormalizedAdbAddress())
            {
                return norm;
            }
            auto trimmed = Util::Trim(selected->adbAddress);
            if (!trimmed.empty())
            {
                return trimmed;
            }
        }
    }
    return ReadRegistryString(kLegacyDeviceAddressValue);
}

bool Config::SetDeviceAddress(std::optional<std::wstring> const& address)
{
    if (!WriteRegistryString(kLegacyDeviceAddressValue, address))
    {
        return false;
    }
    auto monitors = LoadMonitors();
    if (!address || address->empty())
    {
        return true;
    }
    if (monitors.empty())
    {
        MonitorProfile profile;
        profile.id = GenerateId();
        profile.adbEnabled = true;
        profile.adbAddress = *address;
        SetSelectedMonitorId(profile.id);
        return SaveMonitors({ profile });
    }
    auto selectedId = SelectedMonitorId();
    bool updated = false;
    for (auto& item : monitors)
    {
        if (selectedId && item.id == *selectedId)
        {
            item.adbEnabled = true;
            item.adbAddress = *address;
            updated = true;
            break;
        }
    }
    if (!updated)
    {
        monitors.front().adbEnabled = true;
        monitors.front().adbAddress = *address;
    }
    return SaveMonitors(monitors);
}

std::optional<std::wstring> Config::Normalize(std::wstring const& raw)
{
    auto utf8 = Util::WideToUtf8(raw);
    auto normalized = BleProtocol::NormalizeAdbAddress(utf8);
    if (!normalized)
    {
        return std::nullopt;
    }
    return Util::Utf8ToWide(*normalized);
}

std::optional<bool> Config::CaptureVolumeKeys()
{
    EnsureLegacyRegistryMigrated();
    DWORD value = 0, size = sizeof(value);
    auto status = RegGetValueW(HKEY_CURRENT_USER, kRegistryPath, kCaptureVolumeKeysValue,
        RRF_RT_REG_DWORD, nullptr, &value, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return false;
    if (status != ERROR_SUCCESS) return std::nullopt;
    return value != 0;
}

bool Config::SetCaptureVolumeKeys(bool enabled)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    DWORD value = enabled ? 1 : 0;
    auto status = RegSetValueExW(key, kCaptureVolumeKeysValue, 0, REG_DWORD,
        reinterpret_cast<BYTE const*>(&value), sizeof(value));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

std::optional<bool> Config::ShowMonitorVolumeOsd()
{
    EnsureLegacyRegistryMigrated();
    DWORD value = 0, size = sizeof(value);
    auto status = RegGetValueW(HKEY_CURRENT_USER, kRegistryPath, kShowMonitorVolumeOsdValue,
        RRF_RT_REG_DWORD, nullptr, &value, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return false;
    if (status != ERROR_SUCCESS) return std::nullopt;
    return value != 0;
}

bool Config::SetShowMonitorVolumeOsd(bool show)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    DWORD value = show ? 1 : 0;
    auto status = RegSetValueExW(key, kShowMonitorVolumeOsdValue, 0, REG_DWORD,
        reinterpret_cast<BYTE const*>(&value), sizeof(value));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool Config::SyncInputSwitch()
{
    EnsureLegacyRegistryMigrated();
    DWORD value = 0, size = sizeof(value);
    auto status = RegGetValueW(HKEY_CURRENT_USER, kRegistryPath, kSyncInputSwitchValue,
        RRF_RT_REG_DWORD, nullptr, &value, &size);
    return status == ERROR_SUCCESS && value != 0; // 缺省 / 读取失败均为 false
}

bool Config::SetSyncInputSwitch(bool enabled)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    DWORD value = enabled ? 1 : 0;
    auto status = RegSetValueExW(key, kSyncInputSwitchValue, 0, REG_DWORD,
        reinterpret_cast<BYTE const*>(&value), sizeof(value));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool Config::HasCaptureVolumeKeysPreference()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kCaptureVolumeKeysValue).has_value();
}

bool Config::EffectiveCaptureVolumeKeys()
{
    EnsureLegacyRegistryMigrated();
    if (auto stored = ReadRegistryDwordFrom(kRegistryPath, kCaptureVolumeKeysValue))
    {
        return *stored != 0;
    }
    return true; // 全新安装默认接管音量键
}

Hotkeys::HotkeyConfig Config::LoadHotkeys()
{
    if (auto raw = ReadRegistryString(kHotkeysJsonValue))
    {
        if (auto parsed = Hotkeys::DeserializeHotkeyConfigJson(Util::WideToUtf8(*raw)))
        {
            return *parsed;
        }
    }
    return Hotkeys::HotkeyConfig{};
}

bool Config::SaveHotkeys(Hotkeys::HotkeyConfig const& config)
{
    return WriteRegistryString(kHotkeysJsonValue, Util::Utf8ToWide(Hotkeys::SerializeHotkeyConfigJson(config)));
}

Hotkeys::ControlTargetMode Config::VolumeTargetMode()
{
    return LoadHotkeys().volumeTarget.mode;
}

bool Config::SetVolumeTargetMode(Hotkeys::ControlTargetMode mode)
{
    auto config = LoadHotkeys();
    config.volumeTarget.mode = mode;
    return SaveHotkeys(config);
}

std::string Config::VolumeFixedMonitorId()
{
    return LoadHotkeys().volumeTarget.fixedMonitorId;
}

bool Config::SetVolumeFixedMonitorId(std::string const& monitorId)
{
    auto config = LoadHotkeys();
    config.volumeTarget.fixedMonitorId = monitorId;
    return SaveHotkeys(config);
}

bool Config::ShowPictureControlsInPanel()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kShowPictureControlsValue).value_or(1) != 0;
}

bool Config::SetShowPictureControlsInPanel(bool show)
{
    return WriteRegistryDword(kShowPictureControlsValue, show ? 1 : 0);
}

bool Config::ShowDisplayCardInPanel()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kShowDisplayCardValue).value_or(1) != 0;
}

bool Config::SetShowDisplayCardInPanel(bool show)
{
    return WriteRegistryDword(kShowDisplayCardValue, show ? 1 : 0);
}

bool Config::DebugLoggingEnabled()
{
    EnsureLegacyRegistryMigrated();
    bool enabled = ReadRegistryDwordFrom(kRegistryPath, kDebugLoggingValue).value_or(0) != 0;
    MiDisplay::AppLogger::Shared().SetDebugEnabled(enabled);
    return enabled;
}

bool Config::SetDebugLoggingEnabled(bool enabled)
{
    bool ok = WriteRegistryDword(kDebugLoggingValue, enabled ? 1 : 0);
    MiDisplay::AppLogger::Shared().SetDebugEnabled(enabled);
    return ok;
}

bool Config::OffHostAutoDisconnectEnabled()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kOffHostAutoDisconnectValue).value_or(1) != 0;
}

bool Config::SetOffHostAutoDisconnectEnabled(bool enabled)
{
    return WriteRegistryDword(kOffHostAutoDisconnectValue, enabled ? 1 : 0);
}

std::vector<DdcProtocol::ExternalDisplayPref> Config::LoadExternalDisplayPrefs()
{
    if (auto raw = ReadRegistryString(kExternalDisplaysJsonValue))
    {
        if (auto parsed = DdcProtocol::DeserializeExternalDisplayPrefsJson(Util::WideToUtf8(*raw)))
        {
            return *parsed;
        }
    }
    return {};
}

bool Config::SaveExternalDisplayPrefs(std::vector<DdcProtocol::ExternalDisplayPref> const& prefs)
{
    auto encoded = DdcProtocol::SerializeExternalDisplayPrefsJson(prefs);
    return WriteRegistryString(kExternalDisplaysJsonValue, Util::Utf8ToWide(encoded));
}

DdcProtocol::ExternalDisplayPref Config::LoadExternalDisplayPref(
    std::wstring const& displayKey,
    std::wstring const& edidHardwareId)
{
    std::string keyUtf8 = Util::WideToUtf8(Util::Trim(displayKey));
    std::string edidUtf8 = Util::WideToUtf8(Util::Trim(edidHardwareId));
    auto all = LoadExternalDisplayPrefs();
    for (auto const& item : all)
    {
        if (!keyUtf8.empty() && item.displayKey == keyUtf8)
        {
            auto copy = item;
            if (copy.edidHardwareId.empty() && !edidUtf8.empty())
            {
                copy.edidHardwareId = edidUtf8;
            }
            return copy;
        }
    }
    DdcProtocol::ExternalDisplayPref fresh;
    fresh.displayKey = keyUtf8;
    fresh.edidHardwareId = edidUtf8;
    return fresh;
}

bool Config::UpsertExternalDisplayPref(DdcProtocol::ExternalDisplayPref const& pref)
{
    if (pref.displayKey.empty()) return false;
    auto all = LoadExternalDisplayPrefs();
    bool found = false;
    for (auto& item : all)
    {
        if (item.displayKey == pref.displayKey)
        {
            item = pref;
            found = true;
            break;
        }
    }
    if (!found)
    {
        all.push_back(pref);
    }
    return SaveExternalDisplayPrefs(all);
}

PeerProtocol::PeerLinkConfig Config::LoadPeerLinkConfig()
{
    if (auto raw = ReadRegistryString(kPeerLinkJsonValue))
    {
        if (auto parsed = PeerProtocol::ParsePeerLinkConfig(Util::WideToUtf8(*raw)))
        {
            return *parsed;
        }
    }
    return PeerProtocol::PeerLinkConfig{};
}

bool Config::SavePeerLinkConfig(PeerProtocol::PeerLinkConfig const& config)
{
    auto encoded = PeerProtocol::SerializePeerLinkConfig(config);
    return WriteRegistryString(kPeerLinkJsonValue, Util::Utf8ToWide(encoded));
}

bool Config::SavePeerSharedLayout(PeerProtocol::SharedPeerLayout const& layout)
{
    auto cfg = LoadPeerLinkConfig();
    cfg.sharedLayout = layout;
    return SavePeerLinkConfig(cfg);
}

bool Config::SavePeerUnifiedLayout(PeerProtocol::UnifiedWorkspaceLayout const& layout)
{
    auto cfg = LoadPeerLinkConfig();
    cfg.unifiedLayout = layout;
    PeerProtocol::RecordRememberedDisplayOrigins(
        cfg.rememberedDisplayOrigins,
        layout,
        cfg.physicalTopology.has_value() ? &(*cfg.physicalTopology) : nullptr);
    return SavePeerLinkConfig(cfg);
}

bool Config::SavePeerAuthoritativeLayout(
    PeerProtocol::UnifiedWorkspaceLayout const& layout,
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const* canonicalOrigins,
    PeerProtocol::PhysicalTopologyConfig const* topology)
{
    auto cfg = LoadPeerLinkConfig();
    cfg.unifiedLayout = layout;
    cfg.unifiedLayout.canonicalOrigins.reset();
    if (canonicalOrigins != nullptr)
    {
        cfg.rememberedDisplayOrigins = *canonicalOrigins;
    }
    else
    {
        PeerProtocol::PhysicalTopologyConfig const* effectiveTopology = topology;
        if (effectiveTopology == nullptr && cfg.physicalTopology.has_value())
        {
            effectiveTopology = &(*cfg.physicalTopology);
        }
        PeerProtocol::RecordAuthoritativeDisplayConstants(cfg.rememberedDisplayOrigins, layout, effectiveTopology, 0);
    }
    return SavePeerLinkConfig(cfg);
}

bool Config::SavePeerRuntimeLayout(
    PeerProtocol::UnifiedWorkspaceLayout const& layout,
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> const* canonicalOrigins,
    PeerProtocol::PhysicalTopologyConfig const* topology)
{
    auto cfg = LoadPeerLinkConfig();
    cfg.unifiedLayout = layout;
    cfg.unifiedLayout.canonicalOrigins.reset();
    if (canonicalOrigins != nullptr)
    {
        cfg.rememberedDisplayOrigins = *canonicalOrigins;
    }
    else
    {
        PeerProtocol::PhysicalTopologyConfig const* effectiveTopology = topology;
        if (effectiveTopology == nullptr && cfg.physicalTopology.has_value())
        {
            effectiveTopology = &(*cfg.physicalTopology);
        }
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(cfg.rememberedDisplayOrigins, layout, effectiveTopology);
    }
    return SavePeerLinkConfig(cfg);
}

std::string Config::LocalComputerNameUtf8()
{
    wchar_t buf[128]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &len) && len > 0)
    {
        return Util::WideToUtf8(std::wstring(buf, len));
    }
    len = static_cast<DWORD>(std::size(buf));
    if (GetComputerNameW(buf, &len) && len > 0)
    {
        return Util::WideToUtf8(std::wstring(buf, len));
    }
    return "Windows-PC";
}

bool Config::ClipboardSyncEnabled()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kClipboardSyncEnabledValue).value_or(1) != 0;
}

bool Config::SetClipboardSyncEnabled(bool enabled)
{
    return WriteRegistryDword(kClipboardSyncEnabledValue, enabled ? 1 : 0);
}

std::wstring Config::DefaultPasteDirectory()
{
    EnsureLegacyRegistryMigrated();
    if (auto stored = ReadRegistryString(kDefaultPasteDirectoryValue))
    {
        auto trimmed = Util::Trim(*stored);
        if (!trimmed.empty())
        {
            return trimmed;
        }
    }
    // 默认回退到 %USERPROFILE%\Downloads\MiDisplay
    PWSTR rawDownloads = nullptr;
    std::wstring downloads;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &rawDownloads)) && rawDownloads)
    {
        downloads = rawDownloads;
        CoTaskMemFree(rawDownloads);
    }
    if (downloads.empty())
    {
        std::wstring profile = Util::EnvironmentPath(L"USERPROFILE");
        if (!profile.empty()) downloads = Util::JoinPath(profile, L"Downloads");
    }
    if (downloads.empty()) downloads = L".";
    return Util::JoinPath(downloads, L"MiDisplay");
}

bool Config::SetDefaultPasteDirectory(std::wstring const& directory)
{
    auto trimmed = Util::Trim(directory);
    if (trimmed.empty())
    {
        return WriteRegistryString(kDefaultPasteDirectoryValue, std::nullopt);
    }
    return WriteRegistryString(kDefaultPasteDirectoryValue, trimmed);
}

namespace
{
    std::wstring CrossMouseSpeedKey(std::string const& localId, std::string const& peerId)
    {
        // Registry value names are case-insensitive. Encode both IDs to avoid
        // collisions and keep these settings independent of the layout JSON.
        auto hex = [](std::string const& id) {
            return PeerProtocol::BytesToHex(reinterpret_cast<uint8_t const*>(id.data()), id.size());
        };
        return L"CrossMouseSpeed." + Util::Utf8ToWide(hex(localId) + "." + hex(peerId));
    }
}

PeerProtocol::CrossMouseSpeed Config::LoadCrossMouseSpeed(std::string const& localId, std::string const& peerId)
{
    if (localId.empty() || peerId.empty()) return {};
    auto raw = ReadRegistryString(CrossMouseSpeedKey(localId, peerId).c_str());
    if (!raw) return {};
    auto obj = PeerProtocol::Json::Parse(Util::WideToUtf8(*raw));
    if (!obj || !obj->IsObject()) return {};
    auto speed = PeerProtocol::ParseCrossMouseSpeed(*obj);
    return speed && speed->ShouldReplace({}, localId, peerId) ? *speed : PeerProtocol::CrossMouseSpeed{};
}

bool Config::SaveCrossMouseSpeed(std::string const& localId, std::string const& peerId, PeerProtocol::CrossMouseSpeed const& speed)
{
    if (!speed.ShouldReplace({}, localId, peerId)) return false;
    PeerProtocol::Json::Object obj;
    PeerProtocol::AddCrossMouseSpeed(obj, speed);
    return WriteRegistryString(CrossMouseSpeedKey(localId, peerId).c_str(),
        Util::Utf8ToWide(PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)))));
}

SoftKvm::SoftKvmConfig Config::LoadSoftKvmConfig()
{
    EnsureLegacyRegistryMigrated();
    SoftKvm::SoftKvmConfig cfg{};
    if (auto raw = ReadRegistryString(kSoftKvmJsonValue))
    {
        if (auto parsed = SoftKvm::ParseSoftKvmConfigJson(Util::WideToUtf8(*raw)))
        {
            cfg = *parsed;
        }
    }
    // 校验并归一化自定义 Toggle 快捷键（历史 Hold-to-Cross 老配置或非法组合自动迁移为默认 Ctrl + Alt + K）
    SoftKvm::NormalizeToggleHotkey(cfg);
    // 默认常驻共享池：迁移旧注册表中保存的 enabled=false，避免移除开关后被永久锁死在关闭态
    cfg.enabled = true;
    cfg.swapCmdCtrl = true;
    // Symmetric KVM v2: 旧 role / controllerHostId / roleUpdatedAtMs 字段仅向后兼容忽略，不再作为运行时主从判定依据
    cfg.controllerHostId.clear();
    cfg.roleUpdatedAtMs = 0;
    return cfg;
}

bool Config::SaveSoftKvmConfig(SoftKvm::SoftKvmConfig const& config)
{
    SoftKvm::SoftKvmConfig normalized = config;
    SoftKvm::NormalizeToggleHotkey(normalized);
    normalized.enabled = true;
    normalized.swapCmdCtrl = true;
    normalized.controllerHostId.clear();
    normalized.roleUpdatedAtMs = 0;
    auto encoded = SoftKvm::SerializeSoftKvmConfigJson(normalized);
    return WriteRegistryString(kSoftKvmJsonValue, Util::Utf8ToWide(encoded));
}

bool Config::FirstRunSystemAuthPrompted()
{
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kFirstRunSystemAuthPromptedValue).value_or(0) != 0;
}

bool Config::SetFirstRunSystemAuthPrompted(bool prompted)
{
    return WriteRegistryDword(kFirstRunSystemAuthPromptedValue, prompted ? 1 : 0);
}

std::unordered_map<std::string, std::unordered_map<uint32_t, int>> Config::LoadPortHostOverrides()
{
    EnsureLegacyRegistryMigrated();
    std::unordered_map<std::string, std::unordered_map<uint32_t, int>> result;
    auto raw = ReadRegistryString(kPortHostOverridesJsonValue);
    if (!raw || raw->empty()) return result;

    auto parsed = PeerProtocol::Json::Parse(Util::WideToUtf8(*raw));
    if (!parsed) return result;
    auto const* rootObj = parsed->AsObject();
    if (!rootObj) return result;

    for (auto const& [displayKey, portsVal] : *rootObj)
    {
        if (displayKey.empty()) continue;
        auto const* portsObj = portsVal.AsObject();
        if (!portsObj) continue;
        std::unordered_map<uint32_t, int> portMap;
        for (auto const& [portKey, hostVal] : *portsObj)
        {
            if (portKey.empty() || !hostVal.IsNumber()) continue;
            uint64_t codeAcc = 0;
            bool validCode = true;
            for (char ch : portKey)
            {
                if (ch < '0' || ch > '9') { validCode = false; break; }
                codeAcc = codeAcc * 10u + static_cast<uint64_t>(ch - '0');
                if (codeAcc > 0xFFFFFFFFu) { validCode = false; break; }
            }
            if (!validCode || codeAcc == 0u) continue;
            int const host = static_cast<int>(hostVal.AsInt64(-2));
            if (host == -1 || host == 0 || host == 1)
            {
                portMap[static_cast<uint32_t>(codeAcc)] = host;
            }
        }
        if (!portMap.empty())
        {
            result.emplace(displayKey, std::move(portMap));
        }
    }
    return result;
}

bool Config::SavePortHostOverrides(
    std::unordered_map<std::string, std::unordered_map<uint32_t, int>> const& overrides)
{
    PeerProtocol::Json::Object root;
    for (auto const& [displayKey, portMap] : overrides)
    {
        if (displayKey.empty() || portMap.empty()) continue;
        PeerProtocol::Json::Object portsObj;
        for (auto const& [portCode, host] : portMap)
        {
            if (portCode == 0u || (host != -1 && host != 0 && host != 1)) continue;
            portsObj[std::to_string(portCode)] = PeerProtocol::Json::Value(host);
        }
        if (!portsObj.empty())
        {
            root[displayKey] = PeerProtocol::Json::Value(std::move(portsObj));
        }
    }
    if (root.empty())
    {
        return WriteRegistryString(kPortHostOverridesJsonValue, std::nullopt);
    }
    std::string const encoded = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(root)));
    return WriteRegistryString(kPortHostOverridesJsonValue, Util::Utf8ToWide(encoded));
}

std::unordered_map<std::string, std::string> Config::LoadDisplayAliases()
{
    EnsureLegacyRegistryMigrated();
    std::unordered_map<std::string, std::string> result;
    auto raw = ReadRegistryString(kDisplayAliasesJsonValue);
    if (!raw || raw->empty()) return result;

    auto parsed = PeerProtocol::Json::Parse(Util::WideToUtf8(*raw));
    if (!parsed) return result;
    auto const* rootObj = parsed->AsObject();
    if (!rootObj) return result;

    for (auto const& [displayKey, nameVal] : *rootObj)
    {
        if (displayKey.empty() || !nameVal.IsString()) continue;
        std::string alias = nameVal.AsString();
        if (!alias.empty())
        {
            result.emplace(displayKey, std::move(alias));
        }
    }
    return result;
}

bool Config::SaveDisplayAliases(std::unordered_map<std::string, std::string> const& aliases)
{
    PeerProtocol::Json::Object root;
    for (auto const& [displayKey, alias] : aliases)
    {
        if (displayKey.empty() || alias.empty()) continue;
        root[displayKey] = PeerProtocol::Json::Value(alias);
    }
    if (root.empty())
    {
        return WriteRegistryString(kDisplayAliasesJsonValue, std::nullopt);
    }
    std::string const encoded = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(root)));
    return WriteRegistryString(kDisplayAliasesJsonValue, Util::Utf8ToWide(encoded));
}
