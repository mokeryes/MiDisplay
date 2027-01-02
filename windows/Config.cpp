#include "pch.h"

#include <knownfolders.h>

#include "AppLogger.h"
#include "Config.h"
#include "LegacyRegistryExporter.h"
#include "Util.h"
#include "midisplay_core.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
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
    constexpr wchar_t kGpuiPreferencesValue[] = L"GpuiPreferences";

    std::mutex g_configDirMutex;
    std::wstring g_configDirOverride;
    std::atomic<MdControlHost*> g_controlHost{ nullptr };

    struct ScopedSliceGuard
    {
        MdByteSlice slice{};
        ~ScopedSliceGuard()
        {
            if (slice.ptr != nullptr || slice.cap != 0u)
            {
                md_core_free_slice(slice);
                slice = {};
            }
        }
        std::string_view View() const noexcept
        {
            if (slice.ptr == nullptr || slice.len == 0u) return {};
            return std::string_view(reinterpret_cast<char const*>(slice.ptr), slice.len);
        }
    };

    std::optional<PeerProtocol::Json::Value> ControlGetConfigJson(char const* key)
    {
        MdControlHost* const host = g_controlHost.load(std::memory_order_acquire);
        if (!host) return std::nullopt;
        ScopedSliceGuard guard;
        if (md_control_config_get_json(host, key, &guard.slice) != MD_OK) return std::nullopt;
        return PeerProtocol::Json::Parse(guard.View());
    }

    bool ControlSetConfigEntry(std::string const& key, PeerProtocol::Json::Value value, bool flushNow = true)
    {
        MdControlHost* const host = g_controlHost.load(std::memory_order_acquire);
        if (!host) return false;
        PeerProtocol::Json::Object entries;
        entries[key] = std::move(value);
        std::string const encoded = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(entries)));
        ScopedSliceGuard guard;
        MdStatus const st = md_control_config_set_json(
            host,
            reinterpret_cast<uint8_t const*>(encoded.data()),
            encoded.size(),
            0u,
            &guard.slice);
        if (st != MD_OK) return false;
        if (flushNow) (void)md_control_config_flush(host);
        return true;
    }

    std::optional<PeerProtocol::Json::Value> ControlGetStateJson()
    {
        MdControlHost* const host = g_controlHost.load(std::memory_order_acquire);
        if (!host) return std::nullopt;
        ScopedSliceGuard guard;
        if (md_control_state_get_json(host, &guard.slice) != MD_OK) return std::nullopt;
        return PeerProtocol::Json::Parse(guard.View());
    }

    std::optional<std::wstring> ControlGetPathFieldW(char const* field)
    {
        MdControlHost* const host = g_controlHost.load(std::memory_order_acquire);
        if (!host) return std::nullopt;
        ScopedSliceGuard guard;
        if (md_control_get_paths_json(host, &guard.slice) != MD_OK) return std::nullopt;
        auto parsed = PeerProtocol::Json::Parse(guard.View());
        if (!parsed || !parsed->IsObject()) return std::nullopt;
        if (auto const* v = parsed->Get(field); v && v->IsString() && !v->AsString().empty())
        {
            return Util::Utf8ToWide(v->AsString());
        }
        return std::nullopt;
    }

    std::optional<std::wstring> EffectiveConfigDirOverride()
    {
        {
            std::lock_guard<std::mutex> lock(g_configDirMutex);
            if (!g_configDirOverride.empty())
            {
                return g_configDirOverride;
            }
        }
        std::wstring envDir = Util::Trim(Util::EnvironmentPath(L"MIDISPLAY_CONFIG_DIR"));
        if (!envDir.empty())
        {
            return envDir;
        }
        return std::nullopt;
    }

    // Lightweight Phase 1 Step A reader for [[displays.smart_monitors]] and displays.selected_id
    // in config.toml so config.toml seeding works cleanly prior to Step B md_control_* wiring.
    struct TomlSeededDisplays
    {
        bool fileExists{ false };
        std::optional<std::string> selectedId;
        std::vector<Config::MonitorProfile> monitors;
    };

    std::string StripTomlCommentAndTrim(std::string_view line)
    {
        bool inQuotes = false;
        bool escaped = false;
        size_t end = line.size();
        for (size_t i = 0; i < line.size(); ++i)
        {
            char const ch = line[i];
            if (escaped) { escaped = false; continue; }
            if (ch == '\\' && inQuotes) { escaped = true; continue; }
            if (ch == '"') { inQuotes = !inQuotes; continue; }
            if (ch == '#' && !inQuotes) { end = i; break; }
        }
        return Config::LegacyExportDetail::TrimUtf8(line.substr(0, end));
    }

    std::optional<std::string> ParseTomlBasicString(std::string_view raw)
    {
        std::string const trimmed = Config::LegacyExportDetail::TrimUtf8(raw);
        if (trimmed.size() < 2u || trimmed.front() != '"' || trimmed.back() != '"')
        {
            return std::nullopt;
        }
        std::string out;
        out.reserve(trimmed.size() - 2u);
        for (size_t i = 1u; i + 1u < trimmed.size(); ++i)
        {
            if (trimmed[i] == '\\' && i + 2u < trimmed.size())
            {
                char const next = trimmed[++i];
                switch (next)
                {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: out.push_back(next); break;
                }
            }
            else
            {
                out.push_back(trimmed[i]);
            }
        }
        return out;
    }

    TomlSeededDisplays ReadSmartMonitorsFromConfigToml(std::wstring const& pathW)
    {
        TomlSeededDisplays out{};
        if (pathW.empty()) return out;
        std::error_code ec;
        std::filesystem::path const p(pathW);
        if (!std::filesystem::is_regular_file(p, ec)) return out;
        out.fileExists = true;

        std::ifstream ifs(p, std::ios::binary);
        if (!ifs) return out;

        enum class Section { Other, Displays, SmartMonitor, SmartAdb, SmartBle };
        Section sec = Section::Other;
        std::string line;
        while (std::getline(ifs, line))
        {
            std::string const cleaned = StripTomlCommentAndTrim(line);
            if (cleaned.empty()) continue;

            if (cleaned == "[displays]")
            {
                sec = Section::Displays;
                continue;
            }
            if (cleaned == "[[displays.smart_monitors]]")
            {
                out.monitors.emplace_back();
                sec = Section::SmartMonitor;
                continue;
            }
            if (cleaned == "[displays.smart_monitors.adb]")
            {
                if (!out.monitors.empty()) sec = Section::SmartAdb;
                continue;
            }
            if (cleaned == "[displays.smart_monitors.ble]")
            {
                if (!out.monitors.empty()) sec = Section::SmartBle;
                continue;
            }
            if (cleaned.front() == '[')
            {
                sec = Section::Other;
                continue;
            }

            size_t const eq = cleaned.find('=');
            if (eq == std::string::npos) continue;
            std::string const key = Config::LegacyExportDetail::TrimUtf8(std::string_view(cleaned).substr(0, eq));
            std::string const val = Config::LegacyExportDetail::TrimUtf8(std::string_view(cleaned).substr(eq + 1u));

            if (sec == Section::Displays && key == "selected_id")
            {
                if (auto s = ParseTomlBasicString(val); s && !s->empty()) out.selectedId = *s;
            }
            else if (sec == Section::SmartMonitor && !out.monitors.empty())
            {
                auto& m = out.monitors.back();
                if (key == "id") { if (auto s = ParseTomlBasicString(val)) m.id = *s; }
                else if (key == "name") { if (auto s = ParseTomlBasicString(val)) m.name = Util::Utf8ToWide(*s); }
                else if (key == "linked_display_id") { if (auto s = ParseTomlBasicString(val)) m.linkedDisplayKey = Util::Utf8ToWide(*s); }
                else if (key == "manual_display_override") { m.manualDisplayOverride = (val == "true"); }
            }
            else if (sec == Section::SmartAdb && !out.monitors.empty())
            {
                auto& m = out.monitors.back();
                if (key == "enabled") m.adbEnabled = (val == "true");
                else if (key == "address") { if (auto s = ParseTomlBasicString(val)) m.adbAddress = Util::Utf8ToWide(*s); }
            }
            else if (sec == Section::SmartBle && !out.monitors.empty())
            {
                auto& m = out.monitors.back();
                if (key == "enabled") m.bleEnabled = (val == "true");
                else if (key == "device_id") { if (auto s = ParseTomlBasicString(val)) m.bleDeviceId = *s; }
                else if (key == "peripheral_id") { if (auto s = ParseTomlBasicString(val)) m.bleAddress = *s; }
            }
        }
        return out;
    }

    std::optional<std::wstring> ReadRegistryStringFrom(wchar_t const* subKey, wchar_t const* valueName)
    {
        // Hermetic --config-dir isolation: never leak real HKCU Registry values into isolated runs.
        if (EffectiveConfigDirOverride().has_value())
        {
            return std::nullopt;
        }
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
        // Hermetic --config-dir isolation: never leak real HKCU Registry values into isolated runs.
        if (EffectiveConfigDirOverride().has_value())
        {
            return std::nullopt;
        }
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
        // Hermetic --config-dir isolation: never mutate the user's real HKCU Registry.
        if (EffectiveConfigDirOverride().has_value())
        {
            return true;
        }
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
        // Hermetic --config-dir isolation: never mutate the user's real HKCU Registry.
        if (EffectiveConfigDirOverride().has_value())
        {
            return true;
        }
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
        // Hermetic --config-dir isolation: never inspect or mutate real HKCU Registry.
        if (EffectiveConfigDirOverride().has_value())
        {
            return;
        }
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
                WriteRegistryDword(kCaptureVolumeKeysValue, *legacyCapture);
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

    if (MdControlHost* const host = g_controlHost.load(std::memory_order_acquire))
    {
        if (auto st = ControlGetStateJson(); st && st->IsObject())
        {
            if (auto const* hid = st->Get("host_id"); hid && hid->IsString())
            {
                if (auto norm = BleProtocol::NormalizeDeviceId(hid->AsString()))
                {
                    cached = *norm;
                    return cached;
                }
            }
        }
        // Generate deterministic-format 8-hex host_id and persist to state.json (never mutating legacy Registry)
        std::random_device rd;
        uint32_t word = rd();
        static constexpr char kUpperHex[] = "0123456789ABCDEF";
        std::string generated;
        generated.reserve(8);
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            generated.push_back(kUpperHex[(word >> shift) & 0xF]);
        }
        PeerProtocol::Json::Object patch;
        patch["host_id"] = PeerProtocol::Json::Value(generated);
        std::string const patchJson = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(patch)));
        (void)md_control_state_merge_json(host, reinterpret_cast<uint8_t const*>(patchJson.data()), patchJson.size());
        cached = std::move(generated);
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
    if (MdControlHost* const host = g_controlHost.load(std::memory_order_acquire))
    {
        std::vector<MonitorProfile> profiles;
        auto const stateVal = ControlGetStateJson();
        PeerProtocol::Json::Object const* lastPortsObj = nullptr;
        if (stateVal && stateVal->IsObject())
        {
            if (auto const* lp = stateVal->Get("last_known_local_ports")) lastPortsObj = lp->AsObject();
        }
        if (auto arrVal = ControlGetConfigJson("displays.smart_monitors"); arrVal && arrVal->IsArray())
        {
            for (auto const& item : *arrVal->AsArray())
            {
                auto const* obj = item.AsObject();
                if (!obj) continue;
                MonitorProfile p{};
                if (auto const* v = item.Get("id")) p.id = v->AsString();
                if (p.id.empty()) continue;
                if (auto const* v = item.Get("name"); v && !v->AsString().empty()) p.name = Util::Utf8ToWide(v->AsString());
                if (auto const* v = item.Get("linked_display_id")) p.linkedDisplayKey = Util::Utf8ToWide(v->AsString());
                if (auto const* v = item.Get("manual_display_override")) p.manualDisplayOverride = v->AsBool(false);
                if (auto const* adb = item.Get("adb"); adb && adb->IsObject())
                {
                    if (auto const* v = adb->Get("enabled")) p.adbEnabled = v->AsBool(false);
                    if (auto const* v = adb->Get("address")) p.adbAddress = Util::Utf8ToWide(v->AsString());
                }
                if (auto const* ble = item.Get("ble"); ble && ble->IsObject())
                {
                    if (auto const* v = ble->Get("enabled")) p.bleEnabled = v->AsBool(false);
                    if (auto const* v = ble->Get("device_id")) p.bleDeviceId = v->AsString();
                    if (auto const* v = ble->Get("peripheral_id")) p.bleAddress = v->AsString();
                }
                // Hydrate BLE token from DPAPI + user-SID DACL secrets.json (never stored in config.toml)
                ScopedSliceGuard tokSlice;
                if (md_control_secrets_get_ble_token(host, p.id.c_str(), &tokSlice.slice) == MD_OK
                    && !tokSlice.View().empty())
                {
                    p.bleToken.assign(tokSlice.View().data(), tokSlice.View().size());
                }
                if (lastPortsObj != nullptr)
                {
                    if (auto it = lastPortsObj->find(p.id); it != lastPortsObj->end() && it->second.IsInt())
                    {
                        int const port = static_cast<int>(it->second.AsInt64(-1));
                        if (BleProtocol::IsValidSourceId(port)) p.lastKnownLocalPort = port;
                    }
                }
                profiles.push_back(std::move(p));
            }
        }
        return profiles;
    }

    auto const tomlMonitors = ReadSmartMonitorsFromConfigToml(ConfigTomlPath());
    if (IsIsolatedConfigDir())
    {
        return tomlMonitors.monitors;
    }
    if (tomlMonitors.fileExists && !tomlMonitors.monitors.empty())
    {
        return tomlMonitors.monitors;
    }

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
    if (MdControlHost* const host = g_controlHost.load(std::memory_order_acquire))
    {
        std::vector<std::string> previousIds;
        if (auto prevArr = ControlGetConfigValue("displays.smart_monitors"); prevArr && prevArr->IsArray())
        {
            for (auto const& prevItem : prevArr->AsArray())
            {
                if (!prevItem.IsObject()) continue;
                if (auto const* idVal = prevItem.Get("id"); idVal && idVal->IsString() && !idVal->AsString().empty())
                {
                    previousIds.push_back(idVal->AsString());
                }
            }
        }

        PeerProtocol::Json::Array arr;
        PeerProtocol::Json::Object lastPorts;
        std::vector<std::string> currentIds;
        currentIds.reserve(monitors.size());
        for (auto const& item : monitors)
        {
            auto const data = item.ToData();
            if (!data.id.empty()) currentIds.push_back(data.id);
            PeerProtocol::Json::Object mo;
            mo["id"] = PeerProtocol::Json::Value(data.id);
            mo["name"] = PeerProtocol::Json::Value(data.name);
            mo["linked_display_id"] = PeerProtocol::Json::Value(data.linkedDisplayKey);
            mo["manual_display_override"] = PeerProtocol::Json::Value(data.manualDisplayOverride);

            PeerProtocol::Json::Object adbObj;
            adbObj["enabled"] = PeerProtocol::Json::Value(data.adbEnabled);
            adbObj["address"] = PeerProtocol::Json::Value(data.adbAddress);
            mo["adb"] = PeerProtocol::Json::Value(std::move(adbObj));

            PeerProtocol::Json::Object bleObj;
            bleObj["enabled"] = PeerProtocol::Json::Value(data.bleEnabled);
            bleObj["device_id"] = PeerProtocol::Json::Value(data.bleDeviceId);
            bleObj["peripheral_id"] = PeerProtocol::Json::Value(data.bleAddress);
            mo["ble"] = PeerProtocol::Json::Value(std::move(bleObj));
            arr.push_back(PeerProtocol::Json::Value(std::move(mo)));

            // Persist BLE token strictly into DPAPI-encrypted secrets.json (never config.toml).
            // Always invoke set_ble_token (passing nullptr when empty) so unbind/clear deletes stale tokens.
            if (!data.id.empty())
            {
                (void)md_control_secrets_set_ble_token(
                    host,
                    data.id.c_str(),
                    data.bleToken.empty() ? nullptr : data.bleToken.c_str());
            }
            if (data.lastKnownLocalPort.has_value() && BleProtocol::IsValidSourceId(*data.lastKnownLocalPort))
            {
                lastPorts[data.id] = PeerProtocol::Json::Value(*data.lastKnownLocalPort);
            }
        }
        // Also prune orphaned BLE tokens for any monitor IDs removed from the profile list.
        for (auto const& prevId : previousIds)
        {
            if (std::find(currentIds.begin(), currentIds.end(), prevId) == currentIds.end())
            {
                (void)md_control_secrets_set_ble_token(host, prevId.c_str(), nullptr);
            }
        }
        bool const ok = ControlSetConfigEntry("displays.smart_monitors", PeerProtocol::Json::Value(std::move(arr)), true);
        if (!lastPorts.empty())
        {
            PeerProtocol::Json::Object patch;
            patch["last_known_local_ports"] = PeerProtocol::Json::Value(std::move(lastPorts));
            std::string const patchJson = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(patch)));
            (void)md_control_state_merge_json(host, reinterpret_cast<uint8_t const*>(patchJson.data()), patchJson.size());
        }
        return ok;
    }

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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        if (auto v = ControlGetConfigJson("displays.selected_id"); v && v->IsString() && !v->AsString().empty())
        {
            return v->AsString();
        }
        return std::nullopt;
    }

    auto const tomlMonitors = ReadSmartMonitorsFromConfigToml(ConfigTomlPath());
    if (IsIsolatedConfigDir())
    {
        return tomlMonitors.selectedId;
    }
    if (tomlMonitors.fileExists && tomlMonitors.selectedId.has_value())
    {
        return tomlMonitors.selectedId;
    }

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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("displays.selected_id", PeerProtocol::Json::Value(id ? *id : std::string{}), true);
    }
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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr || IsIsolatedConfigDir())
    {
        return false;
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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr || IsIsolatedConfigDir())
    {
        return std::nullopt;
    }
    return ReadRegistryString(kLegacyDeviceAddressValue);
}

bool Config::SetDeviceAddress(std::optional<std::wstring> const& address)
{
    if (g_controlHost.load(std::memory_order_acquire) == nullptr)
    {
        if (!WriteRegistryString(kLegacyDeviceAddressValue, address))
        {
            return false;
        }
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
    if (auto v = ControlGetConfigJson("audio.capture_volume_keys"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    if (auto stored = ReadRegistryDwordFrom(kRegistryPath, kCaptureVolumeKeysValue))
    {
        return *stored != 0;
    }
    return false;
}

bool Config::SetCaptureVolumeKeys(bool enabled)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("audio.capture_volume_keys", PeerProtocol::Json::Value(enabled), true);
    }
    return WriteRegistryDword(kCaptureVolumeKeysValue, enabled ? 1 : 0);
}

std::optional<bool> Config::ShowMonitorVolumeOsd()
{
    if (auto v = ControlGetConfigJson("ui.show_monitor_volume_osd"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    if (auto stored = ReadRegistryDwordFrom(kRegistryPath, kShowMonitorVolumeOsdValue))
    {
        return *stored != 0;
    }
    return false;
}

bool Config::SetShowMonitorVolumeOsd(bool show)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("ui.show_monitor_volume_osd", PeerProtocol::Json::Value(show), true);
    }
    return WriteRegistryDword(kShowMonitorVolumeOsdValue, show ? 1 : 0);
}

bool Config::SyncInputSwitch()
{
    if (auto v = ControlGetConfigJson("displays.sync_input_switch"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kSyncInputSwitchValue).value_or(0) != 0;
}

bool Config::SetSyncInputSwitch(bool enabled)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("displays.sync_input_switch", PeerProtocol::Json::Value(enabled), true);
    }
    return WriteRegistryDword(kSyncInputSwitchValue, enabled ? 1 : 0);
}

bool Config::HasCaptureVolumeKeysPreference()
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return true;
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kCaptureVolumeKeysValue).has_value();
}

bool Config::EffectiveCaptureVolumeKeys()
{
    if (auto v = ControlGetConfigJson("audio.capture_volume_keys"); v && v->IsBool())
    {
        return v->AsBool();
    }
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
    if (auto v = ControlGetConfigJson("ui.panel.show_picture_controls"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kShowPictureControlsValue).value_or(1) != 0;
}

bool Config::SetShowPictureControlsInPanel(bool show)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("ui.panel.show_picture_controls", PeerProtocol::Json::Value(show), true);
    }
    return WriteRegistryDword(kShowPictureControlsValue, show ? 1 : 0);
}

bool Config::ShowDisplayCardInPanel()
{
    if (auto v = ControlGetConfigJson("ui.panel.show_display_card"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kShowDisplayCardValue).value_or(1) != 0;
}

bool Config::SetShowDisplayCardInPanel(bool show)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("ui.panel.show_display_card", PeerProtocol::Json::Value(show), true);
    }
    return WriteRegistryDword(kShowDisplayCardValue, show ? 1 : 0);
}

bool Config::DebugLoggingEnabled()
{
    bool enabled = false;
    if (auto v = ControlGetConfigJson("daemon.debug_logging"); v && v->IsBool())
    {
        enabled = v->AsBool();
    }
    else
    {
        EnsureLegacyRegistryMigrated();
        enabled = ReadRegistryDwordFrom(kRegistryPath, kDebugLoggingValue).value_or(0) != 0;
    }
    MiDisplay::AppLogger::Shared().SetDebugEnabled(enabled);
    return enabled;
}

bool Config::SetDebugLoggingEnabled(bool enabled)
{
    bool ok = false;
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        ok = ControlSetConfigEntry("daemon.debug_logging", PeerProtocol::Json::Value(enabled), true);
    }
    else
    {
        ok = WriteRegistryDword(kDebugLoggingValue, enabled ? 1 : 0);
    }
    MiDisplay::AppLogger::Shared().SetDebugEnabled(enabled);
    return ok;
}

bool Config::OffHostAutoDisconnectEnabled()
{
    if (auto v = ControlGetConfigJson("displays.off_host_auto_disconnect"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kOffHostAutoDisconnectValue).value_or(1) != 0;
}

bool Config::SetOffHostAutoDisconnectEnabled(bool enabled)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("displays.off_host_auto_disconnect", PeerProtocol::Json::Value(enabled), true);
    }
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
    if (auto v = ControlGetConfigJson("clipboard.enabled"); v && v->IsBool())
    {
        return v->AsBool();
    }
    EnsureLegacyRegistryMigrated();
    return ReadRegistryDwordFrom(kRegistryPath, kClipboardSyncEnabledValue).value_or(1) != 0;
}

bool Config::SetClipboardSyncEnabled(bool enabled)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("clipboard.enabled", PeerProtocol::Json::Value(enabled), true);
    }
    return WriteRegistryDword(kClipboardSyncEnabledValue, enabled ? 1 : 0);
}

std::wstring Config::DefaultPasteDirectory()
{
    if (auto v = ControlGetConfigJson("clipboard.default_paste_directory"); v && v->IsString())
    {
        auto trimmed = Util::Trim(Util::Utf8ToWide(v->AsString()));
        if (!trimmed.empty())
        {
            return trimmed;
        }
    }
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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("clipboard.default_paste_directory",
            PeerProtocol::Json::Value(Util::WideToUtf8(trimmed)), true);
    }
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
    std::unordered_map<std::string, std::unordered_map<uint32_t, int>> result;
    auto parseOverridesObj = [&](PeerProtocol::Json::Object const& rootObj) {
        for (auto const& [displayKey, portsVal] : rootObj)
        {
            if (displayKey.empty()) continue;
            auto const* portsObj = portsVal.AsObject();
            if (!portsObj) continue;
            std::unordered_map<uint32_t, int> portMap;
            for (auto const& [portKey, hostVal] : *portsObj)
            {
                if (portKey.empty()) continue;
                uint64_t codeAcc = 0;
                bool validCode = true;
                for (char ch : portKey)
                {
                    if (ch < '0' || ch > '9') { validCode = false; break; }
                    codeAcc = codeAcc * 10u + static_cast<uint64_t>(ch - '0');
                    if (codeAcc > 0xFFFFFFFFu) { validCode = false; break; }
                }
                if (!validCode || codeAcc == 0u) continue;
                int host = -2;
                if (hostVal.IsNumber())
                {
                    host = static_cast<int>(hostVal.AsInt64(-2));
                }
                else if (hostVal.IsString())
                {
                    auto const s = hostVal.AsString();
                    if (s == "mac") host = 1;
                    else if (s == "win") host = 0;
                    else if (s == "auto") host = -1;
                }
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
    };

    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        if (auto v = ControlGetConfigJson("displays.port_host_overrides"); v && v->IsObject())
        {
            parseOverridesObj(*v->AsObject());
        }
        return result;
    }

    EnsureLegacyRegistryMigrated();
    auto raw = ReadRegistryString(kPortHostOverridesJsonValue);
    if (!raw || raw->empty()) return result;

    auto parsed = PeerProtocol::Json::Parse(Util::WideToUtf8(*raw));
    if (!parsed || !parsed->IsObject()) return result;
    parseOverridesObj(*parsed->AsObject());
    return result;
}

bool Config::SavePortHostOverrides(
    std::unordered_map<std::string, std::unordered_map<uint32_t, int>> const& overrides)
{
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        PeerProtocol::Json::Object root;
        for (auto const& [displayKey, portMap] : overrides)
        {
            if (displayKey.empty() || portMap.empty()) continue;
            PeerProtocol::Json::Object portsObj;
            for (auto const& [portCode, host] : portMap)
            {
                if (portCode == 0u || (host != -1 && host != 0 && host != 1)) continue;
                portsObj[std::to_string(portCode)] = PeerProtocol::Json::Value(
                    host == 1 ? "mac" : (host == 0 ? "win" : "auto"));
            }
            if (!portsObj.empty())
            {
                root[displayKey] = PeerProtocol::Json::Value(std::move(portsObj));
            }
        }
        return ControlSetConfigEntry("displays.port_host_overrides", PeerProtocol::Json::Value(std::move(root)), true);
    }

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
    std::unordered_map<std::string, std::string> result;
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        if (auto v = ControlGetConfigJson("displays.aliases"); v && v->IsObject())
        {
            for (auto const& [displayKey, nameVal] : *v->AsObject())
            {
                if (!displayKey.empty() && nameVal.IsString() && !nameVal.AsString().empty())
                {
                    result.emplace(displayKey, nameVal.AsString());
                }
            }
        }
        return result;
    }

    EnsureLegacyRegistryMigrated();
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
    if (g_controlHost.load(std::memory_order_acquire) != nullptr)
    {
        return ControlSetConfigEntry("displays.aliases", PeerProtocol::Json::Value(std::move(root)), true);
    }
    if (root.empty())
    {
        return WriteRegistryString(kDisplayAliasesJsonValue, std::nullopt);
    }
    std::string const encoded = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(root)));
    return WriteRegistryString(kDisplayAliasesJsonValue, Util::Utf8ToWide(encoded));
}

void Config::SetConfigDirOverride(std::wstring const& directory)
{
    std::lock_guard<std::mutex> lock(g_configDirMutex);
    g_configDirOverride = Util::Trim(directory);
}

std::optional<std::wstring> Config::ConfigDirOverride()
{
    return EffectiveConfigDirOverride();
}

bool Config::IsIsolatedConfigDir()
{
    return EffectiveConfigDirOverride().has_value();
}

std::wstring Config::ConfigTomlPath()
{
    if (auto p = ControlGetPathFieldW("config_file")) return *p;
    if (auto overrideDir = EffectiveConfigDirOverride())
    {
        return Util::JoinPath(*overrideDir, L"config.toml");
    }
    std::wstring appData = Util::EnvironmentPath(L"APPDATA");
    if (appData.empty()) appData = L".";
    return Util::JoinPath(Util::JoinPath(appData, L"MiDisplay"), L"config.toml");
}

std::wstring Config::StateJsonPath()
{
    if (auto p = ControlGetPathFieldW("state_file")) return *p;
    if (auto overrideDir = EffectiveConfigDirOverride())
    {
        return Util::JoinPath(*overrideDir, L"state.json");
    }
    std::wstring localAppData = Util::EnvironmentPath(L"LOCALAPPDATA");
    if (localAppData.empty()) localAppData = L".";
    return Util::JoinPath(Util::JoinPath(localAppData, L"MiDisplay"), L"state.json");
}

std::wstring Config::SecretsJsonPath()
{
    if (auto p = ControlGetPathFieldW("secrets_file")) return *p;
    if (auto overrideDir = EffectiveConfigDirOverride())
    {
        return Util::JoinPath(*overrideDir, L"secrets.json");
    }
    std::wstring localAppData = Util::EnvironmentPath(L"LOCALAPPDATA");
    if (localAppData.empty()) localAppData = L".";
    return Util::JoinPath(Util::JoinPath(localAppData, L"MiDisplay"), L"secrets.json");
}

std::string Config::ExportLegacyRegistryJson(bool includeSecrets)
{
    Win32ReadOnlyLegacyRegistrySource source;
    auto const snap = ReadLegacyRegistrySnapshot(source);
    return ExportLegacyRegistryJson(snap, includeSecrets);
}

bool Config::HasLegacyRegistryData()
{
    Win32ReadOnlyLegacyRegistrySource source;
    return ReadLegacyRegistrySnapshot(source).hasLegacyData;
}

std::optional<uint32_t> Config::ReadRawGpuiPreferences()
{
    if (IsIsolatedConfigDir())
    {
        return std::nullopt;
    }
    if (auto val = ReadRegistryDwordFrom(kRegistryPath, kGpuiPreferencesValue))
    {
        return static_cast<uint32_t>(*val);
    }
    return std::nullopt;
}

bool Config::MirrorGpuiPreferences(GpuiPreferencesBits const& bits)
{
    // Phase 1 short-term mirroring for MiDisplayUI.exe; skipped in isolated --config-dir mode.
    if (IsIsolatedConfigDir())
    {
        return true;
    }
    return WriteRegistryDword(kGpuiPreferencesValue, static_cast<DWORD>(EncodeGpuiPreferences(bits)));
}

void Config::AttachControlHost(MdControlHost* host) noexcept
{
    g_controlHost.store(host, std::memory_order_release);
}

MdControlHost* Config::AttachedControlHost() noexcept
{
    return g_controlHost.load(std::memory_order_acquire);
}

bool Config::MigrateLegacyRegistryViaControlHost(
    bool checkOnly,
    bool force,
    std::string* outReportJson)
{
    MdControlHost* const host = g_controlHost.load(std::memory_order_acquire);
    if (!host) return false;
    // Strictly read-only export (KEY_READ); Registry is never modified or deleted.
    std::string const legacyJson = ExportLegacyRegistryJson(/*includeSecrets=*/true);
    ScopedSliceGuard report;
    MdStatus const st = md_control_config_migrate_legacy_json(
        host,
        "windows_registry",
        reinterpret_cast<uint8_t const*>(legacyJson.data()),
        legacyJson.size(),
        checkOnly ? 1u : 0u,
        force ? 1u : 0u,
        &report.slice);
    if (outReportJson && !report.View().empty())
    {
        outReportJson->assign(report.View().data(), report.View().size());
    }
    return st == MD_OK;
}
