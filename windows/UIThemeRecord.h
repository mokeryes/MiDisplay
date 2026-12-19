#pragma once
#include <windows.h>
#include <optional>
#include <string>
#include <string_view>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>

namespace UITransition
{
    struct ThemeSelection
    {
        std::wstring themeId, version, appearance;
        bool operator==(ThemeSelection const&) const = default;
    };
    struct ThemeRecord
    {
        ThemeSelection active;
        std::optional<ThemeSelection> previous;
        bool operator==(ThemeRecord const&) const = default;
    };

    // Only the tray owns this value. Unknown or malformed records are never overwritten.
    class ThemePreferences
    {
        using Json = winrt::Windows::Data::Json::JsonObject;
        using Value = winrt::Windows::Data::Json::JsonValue;
        static constexpr auto Path = L"Software\\Wuhan\\MiDisplay";
        static constexpr auto Key = L"MiDisplay.UI.ThemeRecord";

        static Json Selection(ThemeSelection const& s)
        {
            Json obj;
            obj.SetNamedValue(L"themeId", Value::CreateStringValue(s.themeId));
            obj.SetNamedValue(L"version", Value::CreateStringValue(s.version));
            obj.SetNamedValue(L"appearance", Value::CreateStringValue(s.appearance));
            return obj;
        }
        static ThemeSelection Selection(Json const& obj)
        {
            return {std::wstring(obj.GetNamedString(L"themeId")), std::wstring(obj.GetNamedString(L"version")),
                    std::wstring(obj.GetNamedString(L"appearance"))};
        }
        static bool Valid(ThemeSelection const& s)
        {
            return !s.themeId.empty() && !s.version.empty() &&
                (s.appearance == L"system" || s.appearance == L"light" || s.appearance == L"dark");
        }
    public:
        static std::optional<ThemeRecord> Decode(std::wstring_view text) noexcept
        {
            if (text.size() > 4096) return {};
            try
            {
                auto json = Json::Parse(text);
                if (json.GetNamedNumber(L"recordVersion") != 1.0) return {};
                ThemeRecord record{Selection(json.GetNamedObject(L"active")), {}};
                if (json.HasKey(L"previous"))
                {
                    auto prev = json.GetNamedValue(L"previous");
                    if (prev.ValueType() != winrt::Windows::Data::Json::JsonValueType::Null)
                    {
                        if (prev.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) return {};
                        record.previous = Selection(json.GetNamedObject(L"previous"));
                    }
                }
                if (!Valid(record.active) || (record.previous && !Valid(*record.previous))) return {};
                return record;
            }
            catch (...) { return {}; }
        }

        static std::optional<ThemeRecord> Read(HKEY root = HKEY_CURRENT_USER) noexcept
        {
            wchar_t text[4097]{};
            DWORD bytes = sizeof(text);
            if (RegGetValueW(root, Path, Key, RRF_RT_REG_SZ, nullptr, text, &bytes) != ERROR_SUCCESS ||
                bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t)) return {};
            return Decode({text, bytes / sizeof(wchar_t) - 1});
        }

        static bool SaveConfirmed(ThemeRecord const& record, HKEY root = HKEY_CURRENT_USER) noexcept
        {
            DWORD size{};
            auto status = RegGetValueW(root, Path, Key, RRF_RT_REG_SZ, nullptr, nullptr, &size);
            if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND && !Read(root)) return false;
            try
            {
                Json obj;
                obj.SetNamedValue(L"recordVersion", Value::CreateNumberValue(1));
                obj.SetNamedValue(L"active", Selection(record.active));
                if (record.previous) obj.SetNamedValue(L"previous", Selection(*record.previous));
                auto text = obj.Stringify();
                if (Decode(text) != record) return false;
                return RegSetKeyValueW(root, Path, Key, REG_SZ, text.c_str(),
                    static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS && Read(root) == record;
            }
            catch (...) { return false; }
        }
    };
}
