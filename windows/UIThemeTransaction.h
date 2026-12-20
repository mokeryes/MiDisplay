#pragma once

// Pure C++20 header-only cross-process theme transaction coordinator & zero-WinRT codec
// for MiDisplay (Windows TrayHost + cross-platform macOS clang++ test host).
//
// STRICT INVARIANTS:
// - ZERO <windows.h>, ZERO WinRT, ZERO WinUI headers (preserves TrayHost < 15 MiB budget).
// - TrayHost is the sole committer and persister of MiDisplay.UI.ThemeRecord.
// - Unknown future recordVersion (> 1) and corrupted records are NEVER overwritten.
// - Startup recovery ladder performs ZERO writes to ThemeRecord.

#include "UIThemeEngine.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace UIThemeTransaction
{
    inline constexpr wchar_t kThemeRecordRegPath[] = L"Software\\Wuhan\\MiDisplay";
    inline constexpr wchar_t kThemeRecordRegValueName[] = L"MiDisplay.UI.ThemeRecord";
    inline constexpr wchar_t kPendingVerifyRegValueName[] = L"MiDisplay.UI.ThemePendingVerify";

    inline constexpr size_t kMaxRecordUtf16Units = 4096u;
    inline constexpr size_t kMaxRecordUtf8Bytes = 4096u;
    inline constexpr size_t kMaxThemeIdBytes = 64u;
    inline constexpr size_t kMaxVersionBytes = 32u;

    // =========================================================================
    // 1. Lightweight Zero-Win32 UTF-8 <-> std::wstring Helpers & Limits
    // =========================================================================

    inline std::optional<size_t> CountUtf16CodeUnits(std::string_view utf8) noexcept
    {
        size_t units = 0;
        size_t i = 0;
        while (i < utf8.size())
        {
            unsigned char c0 = static_cast<unsigned char>(utf8[i]);
            uint32_t cp = 0;
            size_t len = 0;
            if (c0 <= 0x7Fu)
            {
                cp = c0;
                len = 1;
            }
            else if ((c0 & 0xE0u) == 0xC0u)
            {
                len = 2;
                cp = c0 & 0x1Fu;
            }
            else if ((c0 & 0xF0u) == 0xE0u)
            {
                len = 3;
                cp = c0 & 0x0Fu;
            }
            else if ((c0 & 0xF8u) == 0xF0u)
            {
                len = 4;
                cp = c0 & 0x07u;
            }
            else
            {
                return std::nullopt;
            }

            if (i + len > utf8.size()) return std::nullopt;
            for (size_t k = 1; k < len; ++k)
            {
                unsigned char ck = static_cast<unsigned char>(utf8[i + k]);
                if ((ck & 0xC0u) != 0x80u) return std::nullopt;
                cp = (cp << 6) | (ck & 0x3Fu);
            }
            // Reject overlong encodings, UTF-16 surrogates, and out-of-range code points.
            if ((len == 2 && cp < 0x80u) ||
                (len == 3 && cp < 0x800u) ||
                (len == 4 && cp < 0x10000u) ||
                (cp >= 0xD800u && cp <= 0xDFFFu) ||
                cp > 0x10FFFFu)
            {
                return std::nullopt;
            }
            units += (cp > 0xFFFFu) ? 2u : 1u;
            i += len;
        }
        return units;
    }

    inline std::optional<std::wstring> Utf8ToWide(std::string_view utf8, size_t maxUtf16Units = kMaxRecordUtf16Units)
    {
        auto units = CountUtf16CodeUnits(utf8);
        if (!units || *units > maxUtf16Units) return std::nullopt;

        std::wstring out;
        out.reserve(*units);
        size_t i = 0;
        while (i < utf8.size())
        {
            unsigned char c0 = static_cast<unsigned char>(utf8[i]);
            uint32_t cp = 0;
            size_t len = 0;
            if (c0 <= 0x7Fu) { cp = c0; len = 1; }
            else if ((c0 & 0xE0u) == 0xC0u) { cp = c0 & 0x1Fu; len = 2; }
            else if ((c0 & 0xF0u) == 0xE0u) { cp = c0 & 0x0Fu; len = 3; }
            else { cp = c0 & 0x07u; len = 4; }
            for (size_t k = 1; k < len; ++k)
            {
                cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3Fu);
            }
            i += len;

            if constexpr (sizeof(wchar_t) == 2)
            {
                if (cp <= 0xFFFFu)
                {
                    out.push_back(static_cast<wchar_t>(cp));
                }
                else
                {
                    uint32_t v = cp - 0x10000u;
                    out.push_back(static_cast<wchar_t>(0xD800u | (v >> 10)));
                    out.push_back(static_cast<wchar_t>(0xDC00u | (v & 0x3FFu)));
                }
            }
            else
            {
                out.push_back(static_cast<wchar_t>(cp));
            }
        }
        return out;
    }

    inline std::optional<std::string> WideToUtf8(std::wstring_view wide, size_t maxUtf16Units = kMaxRecordUtf16Units)
    {
        if (wide.size() > maxUtf16Units) return std::nullopt;

        std::string out;
        out.reserve(wide.size());
        size_t utf16Units = 0;
        for (size_t i = 0; i < wide.size(); ++i)
        {
            uint32_t cp = 0;
            if constexpr (sizeof(wchar_t) == 2)
            {
                uint16_t u = static_cast<uint16_t>(wide[i]);
                if (u >= 0xD800u && u <= 0xDBFFu)
                {
                    if (i + 1 >= wide.size()) return std::nullopt;
                    uint16_t low = static_cast<uint16_t>(wide[++i]);
                    if (low < 0xDC00u || low > 0xDFFFu) return std::nullopt;
                    cp = 0x10000u + ((static_cast<uint32_t>(u - 0xD800u) << 10) | static_cast<uint32_t>(low - 0xDC00u));
                    utf16Units += 2u;
                }
                else if (u >= 0xDC00u && u <= 0xDFFFu)
                {
                    return std::nullopt;
                }
                else
                {
                    cp = u;
                    utf16Units += 1u;
                }
            }
            else
            {
                cp = static_cast<uint32_t>(wide[i]);
                if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) return std::nullopt;
                utf16Units += (cp > 0xFFFFu) ? 2u : 1u;
            }
            if (utf16Units > maxUtf16Units) return std::nullopt;

            if (cp <= 0x7Fu)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FFu)
            {
                out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else
            {
                out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }
        return out;
    }

    namespace detail
    {
        inline void AppendJsonEscapedString(std::string& out, std::string_view text)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            out.push_back('"');
            for (unsigned char ch : text)
            {
                switch (ch)
                {
                case '"':  out.append("\\\""); break;
                case '\\': out.append("\\\\"); break;
                case '\b': out.append("\\b"); break;
                case '\f': out.append("\\f"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                case '\t': out.append("\\t"); break;
                default:
                    if (ch < 0x20u)
                    {
                        out.append("\\u00");
                        out.push_back(kHex[(ch >> 4) & 0x0Fu]);
                        out.push_back(kHex[ch & 0x0Fu]);
                    }
                    else
                    {
                        out.push_back(static_cast<char>(ch));
                    }
                    break;
                }
            }
            out.push_back('"');
        }
    } // namespace detail

    // =========================================================================
    // 2. Zero-WinRT ThemeRecordCodec (100% format-equivalent to UIThemeRecord.h)
    // =========================================================================

    enum class RecordDecodeStatus : uint8_t
    {
        Missing = 0,
        Valid = 1,
        FutureVersion = 2,
        Corrupted = 3
    };

    struct ThemeSelectionRecord
    {
        std::string themeId{"liquid-glass"};
        std::string version{"1.0.0"};
        std::string appearance{"system"};

        bool operator==(ThemeSelectionRecord const&) const = default;
    };

    struct ThemeRecordData
    {
        int recordVersion{1};
        ThemeSelectionRecord active{};
        std::optional<ThemeSelectionRecord> previous{};

        bool operator==(ThemeRecordData const&) const = default;
    };

    struct RecordDecodeResult
    {
        RecordDecodeStatus status{RecordDecodeStatus::Missing};
        std::optional<ThemeRecordData> record{};
        int detectedRecordVersion{0};
        std::string errorPath{};
        std::string errorCategory{};
    };

    struct ThemeRecordCodec
    {
        static bool IsValidAppearance(std::string_view appearance) noexcept
        {
            return appearance == "system" || appearance == "light" || appearance == "dark";
        }

        static bool IsValidSelection(ThemeSelectionRecord const& s) noexcept
        {
            return !s.themeId.empty()
                && s.themeId.size() <= kMaxThemeIdBytes
                && !s.version.empty()
                && s.version.size() <= kMaxVersionBytes
                && IsValidAppearance(s.appearance);
        }

        // Only Missing or Valid existing records may be overwritten.
        // FutureVersion and Corrupted external records are strictly preserved!
        static constexpr bool CanOverwriteExisting(RecordDecodeStatus existingStatus) noexcept
        {
            return existingStatus == RecordDecodeStatus::Missing
                || existingStatus == RecordDecodeStatus::Valid;
        }

        static RecordDecodeResult DecodeOptionalRecord(std::optional<std::string_view> maybeUtf8Json)
        {
            if (!maybeUtf8Json.has_value())
            {
                return RecordDecodeResult{RecordDecodeStatus::Missing, std::nullopt, 0, {}, {}};
            }
            return DecodeRecord(*maybeUtf8Json);
        }

        static RecordDecodeResult DecodeRecordWide(std::wstring_view wideJson)
        {
            if (wideJson.size() > kMaxRecordUtf16Units)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "size_limit"
                };
            }
            auto utf8 = WideToUtf8(wideJson, kMaxRecordUtf16Units);
            if (!utf8)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "invalid_encoding"
                };
            }
            return DecodeRecord(*utf8);
        }

        static RecordDecodeResult DecodeRecord(std::string_view utf8Json)
        {
            if (utf8Json.size() > kMaxRecordUtf8Bytes)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "size_limit"
                };
            }
            auto utf16Units = CountUtf16CodeUnits(utf8Json);
            if (!utf16Units)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "invalid_encoding"
                };
            }
            if (*utf16Units > kMaxRecordUtf16Units)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "size_limit"
                };
            }

            auto parsed = UITheme::StrictJsonParser::Parse(utf8Json);
            if (!parsed.ok || !parsed.value.IsObject())
            {
                std::string path = parsed.error ? parsed.error->path : "$";
                std::string cat = parsed.error ? parsed.error->category : "invalid_type";
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, std::move(path), std::move(cat)
                };
            }

            auto const& root = parsed.value.AsObject();
            auto itVer = root.find("recordVersion");
            if (itVer == root.end() || !itVer->second.IsNumber() || !itVer->second.AsNumber().isIntegerToken)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "recordVersion", "invalid_record_version"
                };
            }

            int64_t ver64 = itVer->second.AsNumber().intValue;
            if (ver64 <= 0 || ver64 > 1000000)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 0, "recordVersion", "invalid_record_version"
                };
            }
            if (ver64 > 1)
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::FutureVersion,
                    std::nullopt,
                    static_cast<int>(ver64),
                    "recordVersion",
                    "future_record_version"
                };
            }

            for (auto const& [k, _] : root)
            {
                if (k != "recordVersion" && k != "active" && k != "previous")
                {
                    return RecordDecodeResult{
                        RecordDecodeStatus::Corrupted, std::nullopt, 1, k, "unknown_field"
                    };
                }
            }

            auto decodeSelection = [](UITheme::JsonValue const& v, std::string const& basePath,
                                      ThemeSelectionRecord& out, std::string& errPath,
                                      std::string& errCat) -> bool {
                if (!v.IsObject())
                {
                    errPath = basePath;
                    errCat = "invalid_type";
                    return false;
                }
                auto const& obj = v.AsObject();
                for (auto const& [k, _] : obj)
                {
                    if (k != "themeId" && k != "version" && k != "appearance")
                    {
                        errPath = basePath + "." + k;
                        errCat = "unknown_field";
                        return false;
                    }
                }
                auto itId = obj.find("themeId");
                auto itV = obj.find("version");
                auto itApp = obj.find("appearance");
                if (itId == obj.end() || !itId->second.IsString())
                {
                    errPath = basePath + ".themeId";
                    errCat = "invalid_field";
                    return false;
                }
                if (itV == obj.end() || !itV->second.IsString())
                {
                    errPath = basePath + ".version";
                    errCat = "invalid_field";
                    return false;
                }
                if (itApp == obj.end() || !itApp->second.IsString())
                {
                    errPath = basePath + ".appearance";
                    errCat = "invalid_field";
                    return false;
                }
                out.themeId = itId->second.AsString();
                out.version = itV->second.AsString();
                out.appearance = itApp->second.AsString();
                if (!IsValidSelection(out))
                {
                    errPath = basePath;
                    errCat = "invalid_selection";
                    return false;
                }
                return true;
            };

            auto itActive = root.find("active");
            if (itActive == root.end())
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 1, "active", "missing_field"
                };
            }

            ThemeRecordData data{};
            data.recordVersion = 1;
            std::string errPath;
            std::string errCat;
            if (!decodeSelection(itActive->second, "active", data.active, errPath, errCat))
            {
                return RecordDecodeResult{
                    RecordDecodeStatus::Corrupted, std::nullopt, 1, std::move(errPath), std::move(errCat)
                };
            }

            if (auto itPrev = root.find("previous"); itPrev != root.end())
            {
                if (!itPrev->second.IsNull())
                {
                    ThemeSelectionRecord prev{};
                    if (!decodeSelection(itPrev->second, "previous", prev, errPath, errCat))
                    {
                        return RecordDecodeResult{
                            RecordDecodeStatus::Corrupted, std::nullopt, 1, std::move(errPath), std::move(errCat)
                        };
                    }
                    data.previous = std::move(prev);
                }
            }

            return RecordDecodeResult{RecordDecodeStatus::Valid, std::move(data), 1, {}, {}};
        }

        static std::optional<std::string> EncodeRecord(ThemeRecordData const& record)
        {
            if (record.recordVersion != 1) return std::nullopt;
            if (!IsValidSelection(record.active)) return std::nullopt;
            if (record.previous && !IsValidSelection(*record.previous)) return std::nullopt;

            auto appendSelection = [](std::string& out, ThemeSelectionRecord const& s) {
                out.append("{\"themeId\":");
                detail::AppendJsonEscapedString(out, s.themeId);
                out.append(",\"version\":");
                detail::AppendJsonEscapedString(out, s.version);
                out.append(",\"appearance\":");
                detail::AppendJsonEscapedString(out, s.appearance);
                out.push_back('}');
            };

            std::string json;
            json.reserve(192);
            json.append("{\"recordVersion\":1,\"active\":");
            appendSelection(json, record.active);
            if (record.previous)
            {
                json.append(",\"previous\":");
                appendSelection(json, *record.previous);
            }
            json.push_back('}');

            // Self-verify round-trip integrity & size limit before returning.
            auto roundTrip = DecodeRecord(json);
            if (roundTrip.status != RecordDecodeStatus::Valid || roundTrip.record != record)
            {
                return std::nullopt;
            }
            return json;
        }
    };

    // =========================================================================
    // 3. First-Paint Crash Loop Guard: PendingVerifyCodec
    //    Independent registry value MiDisplay.UI.ThemePendingVerify (never touches ThemeRecord).
    // =========================================================================

    struct PendingVerifyMarker
    {
        std::string themeId;
        std::string version;

        bool operator==(PendingVerifyMarker const&) const = default;
    };

    struct PendingVerifyCodec
    {
        static bool IsValid(PendingVerifyMarker const& marker) noexcept
        {
            return !marker.themeId.empty()
                && marker.themeId.size() <= kMaxThemeIdBytes
                && !marker.version.empty()
                && marker.version.size() <= kMaxVersionBytes;
        }

        static std::optional<std::string> EncodePendingVerify(PendingVerifyMarker const& marker)
        {
            if (!IsValid(marker)) return std::nullopt;
            std::string json;
            json.reserve(96);
            json.append("{\"themeId\":");
            detail::AppendJsonEscapedString(json, marker.themeId);
            json.append(",\"version\":");
            detail::AppendJsonEscapedString(json, marker.version);
            json.push_back('}');

            auto check = DecodePendingVerify(json);
            if (!check || *check != marker) return std::nullopt;
            return json;
        }

        static std::optional<PendingVerifyMarker> DecodePendingVerify(std::string_view utf8Json)
        {
            if (utf8Json.empty() || utf8Json.size() > 512u) return std::nullopt;
            auto parsed = UITheme::StrictJsonParser::Parse(utf8Json);
            if (!parsed.ok || !parsed.value.IsObject()) return std::nullopt;

            auto const& obj = parsed.value.AsObject();
            for (auto const& [k, _] : obj)
            {
                if (k != "themeId" && k != "version") return std::nullopt;
            }
            auto itId = obj.find("themeId");
            auto itVer = obj.find("version");
            if (itId == obj.end() || !itId->second.IsString()) return std::nullopt;
            if (itVer == obj.end() || !itVer->second.IsString()) return std::nullopt;

            PendingVerifyMarker marker{itId->second.AsString(), itVer->second.AsString()};
            if (!IsValid(marker)) return std::nullopt;
            return marker;
        }

        static std::optional<PendingVerifyMarker> DecodePendingVerifyWide(std::wstring_view wideJson)
        {
            auto utf8 = WideToUtf8(wideJson, 512u);
            if (!utf8) return std::nullopt;
            return DecodePendingVerify(*utf8);
        }
    };

    // =========================================================================
    // 4. TrayHost Authoritative Commit Coordinator (THEME.md §6.2, §7, §9)
    // =========================================================================

    struct OverlayColors
    {
        uint32_t surface{0};
        uint32_t border{0};
        uint32_t ink{0};
        uint32_t accent{0};
        bool valid{false};

        constexpr bool operator==(OverlayColors const&) const noexcept = default;
    };

    inline OverlayColors ComputeOverlayColors(UITheme::ThemeSnapshot const& snap) noexcept
    {
        bool const dark = (snap.effectiveMode == UITheme::ResolvedMode::Dark);
        auto const surfaceTok = snap.tokens.Color("color.surface");
        auto const inkTok = snap.tokens.Color("color.ink");
        auto const darkTone = (dark ? surfaceTok : inkTok).WithAlpha(0xFF);
        auto const lightTone = (dark ? inkTok : surfaceTok).WithAlpha(0xFF);
        return OverlayColors{
            darkTone.ToArgb32(),
            snap.tokens.Color("color.line").WithAlpha(0xFF).ToArgb32(),
            lightTone.ToArgb32(),
            snap.tokens.Color("color.positive").WithAlpha(0xFF).ToArgb32(),
            true
        };
    }

    enum class TransactionPhase : uint8_t
    {
        Idle = 0,
        Preparing = 1,
        Committing = 2,
        RollingBack = 3
    };

    enum class DirectiveKind : uint8_t
    {
        None = 0,
        SendSyncToUi,
        SendPrepareToUi,
        SendCommitToUi,
        SendRollbackToUi,
        SendConfirmedToUi,
        PersistRecord,
        WritePendingVerify,
        ClearPendingVerify,
        ApplyHostOverlays
    };

    struct HostDirective
    {
        DirectiveKind kind{DirectiveKind::None};
        uint64_t sessionId{0};
        uint64_t sequence{0};
        ThemeSelectionRecord selection{};
        std::optional<ThemeRecordData> recordToPersist{};
        std::optional<PendingVerifyMarker> pendingVerify{};
        OverlayColors overlayColors{};
        std::string errorMessage{};
        std::string errorCategory{};
        bool persisted{false};
        bool liveSwitchingAllowed{true};
        bool isRestoreFallback{false};
        bool waitingHostSafePoint{false};

        bool operator==(HostDirective const&) const = default;
    };

    struct HostTimeouts
    {
        uint64_t prepareTimeoutMs{3000};
        uint64_t commitTimeoutMs{3000};
    };

    struct HostInitResult
    {
        bool shouldClearPendingVerify{false};
        bool usedFallback{false};
        std::string fallbackLevel{"none"};
        std::optional<std::string> skippedCrashThemeId{};
        std::optional<std::string> startupFallbackNotice{};
        OverlayColors overlayColors{};
        std::vector<HostDirective> directives{};
    };

    class HostThemeCoordinator
    {
    public:
        using Catalog = std::map<std::string, UITheme::ThemeDefinition, std::less<>>;
        using PersistCallback = std::function<bool(ThemeRecordData const&)>;

        static Catalog DefaultCatalog()
        {
            Catalog c;
            c.emplace("liquid-glass", UITheme::BuiltinLiquidGlassDefinition());
            c.emplace("hybrid-neumorphism", UITheme::BuiltinHybridNeumorphismDefinition());
            return c;
        }

        explicit HostThemeCoordinator(HostTimeouts timeouts = {}) noexcept
            : timeouts_(timeouts)
        {}

        // Startup recovery ladder: strictly ZERO writes to ThemeRecord!
        HostInitResult Initialize(
            Catalog catalog,
            UITheme::Environment env,
            RecordDecodeStatus existingRecordStatus,
            std::optional<ThemeRecordData> existingRecord = std::nullopt,
            std::optional<PendingVerifyMarker> pendingVerifyMarker = std::nullopt)
        {
            catalog_ = std::move(catalog);
            env_ = env;
            existingRecordStatus_ = existingRecordStatus;

            phase_ = TransactionPhase::Idle;
            inFlight_.reset();
            queuedLatest_.reset();
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = 0;
            lastDiagnostic_.reset();
            startupSkippedCrashTheme_.reset();
            startupFallbackNotice_.reset();
            previous_.reset();
            activeMatchesPersisted_ = true;

            HostInitResult result{};

            auto tryResolve = [&](ThemeSelectionRecord const& rec, uint64_t seq)
                -> std::optional<std::pair<ThemeSelectionRecord, UITheme::ThemeSnapshot>> {
                auto it = catalog_.find(rec.themeId);
                if (it == catalog_.end()) return std::nullopt;
                auto appOpt = UITheme::AppearanceModeFromString(rec.appearance);
                if (!appOpt) return std::nullopt;
                UITheme::ThemeSnapshot snap = UITheme::Resolve(it->second, *appOpt, env_, seq);
                ThemeSelectionRecord resolvedRec{snap.themeId, snap.version.ToString(), rec.appearance};
                return std::make_pair(std::move(resolvedRec), std::move(snap));
            };

            auto activateBuiltinOrMinimal = [&](std::string const& appearanceStr,
                                                std::string const& stage,
                                                std::string const& category,
                                                std::string const& fieldPath,
                                                std::string const& failedThemeId,
                                                std::string const& failedVer,
                                                std::string const& notice,
                                                bool markFallback) {
                uint64_t seq = ++nextSequence_;
                std::string safeApp = ThemeRecordCodec::IsValidAppearance(appearanceStr) ? appearanceStr : "system";
                if (auto lg = tryResolve(ThemeSelectionRecord{"liquid-glass", "1.0.0", safeApp}, seq))
                {
                    active_ = std::move(lg->first);
                    activeSnapshot_ = std::move(lg->second);
                    result.fallbackLevel = markFallback ? "liquid_glass" : "none";
                }
                else
                {
                    activeSnapshot_ = UITheme::MinimalMonochromeSnapshot(env_, seq);
                    active_ = ThemeSelectionRecord{
                        activeSnapshot_.themeId,
                        activeSnapshot_.version.ToString(),
                        "system"
                    };
                    result.fallbackLevel = "minimal_monochrome";
                    markFallback = true;
                }

                if (markFallback)
                {
                    result.usedFallback = true;
                    startupFallbackNotice_ = notice.empty()
                        ? std::string("已回退到默认主题，你可以重新选择或恢复默认。")
                        : notice;
                    result.startupFallbackNotice = startupFallbackNotice_;
                    lastDiagnostic_ = UITheme::DiagnosticEvent{
                        stage,
                        failedThemeId,
                        1,
                        failedVer,
                        "windows",
                        fieldPath,
                        category,
                        seq,
                        result.fallbackLevel
                    };
                }
            };

            if (existingRecordStatus == RecordDecodeStatus::Valid && existingRecord.has_value())
            {
                auto const& rec = *existingRecord;
                previous_ = rec.previous;

                bool const crashLoopMatched = pendingVerifyMarker.has_value()
                    && pendingVerifyMarker->themeId == rec.active.themeId
                    && pendingVerifyMarker->version == rec.active.version;

                if (pendingVerifyMarker.has_value())
                {
                    result.shouldClearPendingVerify = true;
                    result.directives.push_back(HostDirective{
                        DirectiveKind::ClearPendingVerify, appSessionId_, nextSequence_, {}, {}, {}, {}, {}, {}, false, liveSwitchingAllowed_
                    });
                }

                if (crashLoopMatched)
                {
                    startupSkippedCrashTheme_ = rec.active.themeId;
                    result.skippedCrashThemeId = startupSkippedCrashTheme_;

                    // Skip crashed active candidate -> try previous -> liquid-glass -> minimal monochrome.
                    bool recoveredPrevious = false;
                    if (rec.previous.has_value() &&
                        !(rec.previous->themeId == pendingVerifyMarker->themeId &&
                          rec.previous->version == pendingVerifyMarker->version))
                    {
                        uint64_t seq = ++nextSequence_;
                        if (auto prevRes = tryResolve(*rec.previous, seq))
                        {
                            active_ = std::move(prevRes->first);
                            activeSnapshot_ = std::move(prevRes->second);
                            result.usedFallback = true;
                            result.fallbackLevel = "previous";
                            startupFallbackNotice_ = "检测到上次主题首次绘制异常中断，已自动切回上一可用主题，原偏好记录已保留。";
                            result.startupFallbackNotice = startupFallbackNotice_;
                            lastDiagnostic_ = UITheme::DiagnosticEvent{
                                "startup",
                                rec.active.themeId,
                                1,
                                rec.active.version,
                                "windows",
                                "pendingVerify",
                                "pending_verify_crash_loop",
                                seq,
                                "previous"
                            };
                            recoveredPrevious = true;
                        }
                    }

                    if (!recoveredPrevious)
                    {
                        activateBuiltinOrMinimal(
                            rec.active.appearance,
                            "startup",
                            "pending_verify_crash_loop",
                            "pendingVerify",
                            rec.active.themeId,
                            rec.active.version,
                            "检测到上次主题首次绘制异常中断，已自动回退到内置默认主题，原偏好记录已保留。",
                            true);
                    }
                }
                else
                {
                    uint64_t seq = ++nextSequence_;
                    if (auto activeRes = tryResolve(rec.active, seq))
                    {
                        active_ = std::move(activeRes->first);
                        activeSnapshot_ = std::move(activeRes->second);
                        result.usedFallback = false;
                        result.fallbackLevel = "none";
                    }
                    else
                    {
                        // active unavailable -> try previous -> liquid-glass -> minimal monochrome.
                        bool recoveredPrevious = false;
                        if (rec.previous.has_value())
                        {
                            if (auto prevRes = tryResolve(*rec.previous, seq))
                            {
                                active_ = std::move(prevRes->first);
                                activeSnapshot_ = std::move(prevRes->second);
                                result.usedFallback = true;
                                result.fallbackLevel = "previous";
                                startupFallbackNotice_ = "上次使用的主题当前不可用，已回退到上一可用主题。";
                                result.startupFallbackNotice = startupFallbackNotice_;
                                lastDiagnostic_ = UITheme::DiagnosticEvent{
                                    "startup",
                                    rec.active.themeId,
                                    1,
                                    rec.active.version,
                                    "windows",
                                    "active.themeId",
                                    "theme_unavailable",
                                    seq,
                                    "previous"
                                };
                                recoveredPrevious = true;
                            }
                        }
                        if (!recoveredPrevious)
                        {
                            // Reuse monotonic sequence (bump cleanly via activateBuiltinOrMinimal).
                            activateBuiltinOrMinimal(
                                rec.active.appearance,
                                "startup",
                                "theme_unavailable",
                                "active.themeId",
                                rec.active.themeId,
                                rec.active.version,
                                "上次使用的主题当前不可用，已使用内置默认主题启动。",
                                true);
                        }
                    }
                }
            }
            else if (existingRecordStatus == RecordDecodeStatus::Missing)
            {
                if (pendingVerifyMarker.has_value())
                {
                    result.shouldClearPendingVerify = true;
                    result.directives.push_back(HostDirective{
                        DirectiveKind::ClearPendingVerify, appSessionId_, nextSequence_, {}, {}, {}, {}, {}, {}, false, liveSwitchingAllowed_
                    });
                }
                activateBuiltinOrMinimal("system", "startup", "none", "", "", "", "", false);
            }
            else
            {
                // FutureVersion or Corrupted: strictly preserve external value (ZERO PersistRecord!).
                if (pendingVerifyMarker.has_value())
                {
                    result.shouldClearPendingVerify = true;
                    result.directives.push_back(HostDirective{
                        DirectiveKind::ClearPendingVerify, appSessionId_, nextSequence_, {}, {}, {}, {}, {}, {}, false, liveSwitchingAllowed_
                    });
                }
                bool const isFuture = (existingRecordStatus == RecordDecodeStatus::FutureVersion);
                activateBuiltinOrMinimal(
                    "system",
                    "startup",
                    isFuture ? "future_record_version" : "corrupted_record",
                    "recordVersion",
                    "",
                    "",
                    isFuture
                        ? "检测到更高版本的主题偏好记录，已保留原记录并以默认主题启动。"
                        : "主题偏好记录不可解析，已保留原记录并以默认主题启动。",
                    true);
            }

            activeMatchesPersisted_ = !result.usedFallback;
            overlayColors_ = ComputeOverlayColors(activeSnapshot_);
            lastCommitted_ = active_;
            lastCommittedSnapshot_ = activeSnapshot_;
            result.overlayColors = overlayColors_;

            HostDirective overlayDir{};
            overlayDir.kind = DirectiveKind::ApplyHostOverlays;
            overlayDir.sessionId = appSessionId_;
            overlayDir.sequence = activeSnapshot_.sequence;
            overlayDir.selection = active_;
            overlayDir.overlayColors = overlayColors_;
            overlayDir.liveSwitchingAllowed = liveSwitchingAllowed_;
            overlayDir.isRestoreFallback = activeSnapshot_.isMinimalFallback;
            result.directives.push_back(std::move(overlayDir));

            return result;
        }

        // Update system environment (system dark/light, highContrast, reduceTransparency, reduceMotion).
        // Never rewrites user themeId/appearance or persists preferences.
        std::vector<HostDirective> UpdateEnvironment(UITheme::Environment env)
        {
            if (env == env_) return {};
            env_ = env;

            uint64_t seq = ++nextSequence_;
            if (activeSnapshot_.isMinimalFallback)
            {
                activeSnapshot_ = UITheme::MinimalMonochromeSnapshot(env_, seq);
            }
            else if (auto it = catalog_.find(active_.themeId); it != catalog_.end())
            {
                auto app = UITheme::AppearanceModeFromString(active_.appearance).value_or(UITheme::AppearanceMode::System);
                activeSnapshot_ = UITheme::Resolve(it->second, app, env_, seq);
            }
            else
            {
                activeSnapshot_ = UITheme::MinimalMonochromeSnapshot(env_, seq);
            }

            if (lastCommittedSnapshot_.isMinimalFallback)
            {
                lastCommittedSnapshot_ = UITheme::MinimalMonochromeSnapshot(env_, seq);
            }
            else if (auto it = catalog_.find(lastCommitted_.themeId); it != catalog_.end())
            {
                auto app = UITheme::AppearanceModeFromString(lastCommitted_.appearance).value_or(UITheme::AppearanceMode::System);
                lastCommittedSnapshot_ = UITheme::Resolve(it->second, app, env_, seq);
            }

            if (inFlight_)
            {
                if (auto it = catalog_.find(inFlight_->selection.themeId); it != catalog_.end())
                {
                    auto app = UITheme::AppearanceModeFromString(inFlight_->selection.appearance).value_or(UITheme::AppearanceMode::System);
                    inFlight_->candidateSnapshot = UITheme::Resolve(it->second, app, env_, inFlight_->sequence);
                    inFlight_->overlayColors = ComputeOverlayColors(inFlight_->candidateSnapshot);
                }
            }

            overlayColors_ = ComputeOverlayColors(activeSnapshot_);
            std::vector<HostDirective> out;
            out.push_back(MakeOverlayDirective(activeSnapshot_.sequence));
            return out;
        }

        // UI process connected / reconnected with a fresh session ID.
        std::vector<HostDirective> OnUiConnected(uint64_t newSessionId)
        {
            std::vector<HostDirective> out;
            bool const hadUnconfirmedCommit = (phase_ == TransactionPhase::Committing);

            uiConnected_ = true;
            appSessionId_ = newSessionId;
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = 0;
            inFlight_.reset();
            queuedLatest_.reset();
            phase_ = TransactionPhase::Idle;

            if (hadUnconfirmedCommit)
            {
                uint64_t rbSeq = ++nextSequence_;
                active_ = lastCommitted_;
                activeSnapshot_ = lastCommittedSnapshot_;
                activeSnapshot_.sequence = rbSeq;
                overlayColors_ = ComputeOverlayColors(activeSnapshot_);
                out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, rbSeq));
            }

            out.push_back(MakeOverlayDirective(activeSnapshot_.sequence));
            out.push_back(MakeSyncDirective(activeSnapshot_.sequence, true));
            return out;
        }

        // UI process disconnected / crashed: NEVER restarts TrayHost!
        std::vector<HostDirective> OnUiDisconnected()
        {
            std::vector<HostDirective> out;
            uiConnected_ = false;
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = 0;

            if (phase_ == TransactionPhase::Preparing)
            {
                inFlight_.reset();
                queuedLatest_.reset();
                phase_ = TransactionPhase::Idle;
                return out;
            }

            if (phase_ == TransactionPhase::Committing)
            {
                uint64_t rbSeq = ++nextSequence_;
                std::string failedId = inFlight_ ? inFlight_->selection.themeId : "";
                std::string failedVer = inFlight_ ? inFlight_->selection.version : "";

                active_ = lastCommitted_;
                activeSnapshot_ = lastCommittedSnapshot_;
                activeSnapshot_.sequence = rbSeq;
                overlayColors_ = ComputeOverlayColors(activeSnapshot_);

                inFlight_.reset();
                queuedLatest_.reset();
                phase_ = TransactionPhase::Idle;

                lastDiagnostic_ = UITheme::DiagnosticEvent{
                    "commit",
                    failedId,
                    1,
                    failedVer,
                    "windows",
                    "ipc",
                    "ui_disconnected",
                    rbSeq,
                    "last_committed"
                };

                out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, rbSeq));
                out.push_back(MakeOverlayDirective(rbSeq));
                return out;
            }

            return out;
        }

        // Host-side real-screen calibration safe-point gate (does NOT count toward IPC timeout).
        std::vector<HostDirective> SetHostCalibrationActive(bool active, uint64_t nowMs)
        {
            std::vector<HostDirective> out;
            hostCalibrationActive_ = active;

            if (active)
            {
                if (phase_ == TransactionPhase::Preparing)
                {
                    phaseDeadlineMs_ = 0; // Pause prepare timeout during calibration.
                }
                return out;
            }

            // Calibration finished: resume pending transition if ready.
            if (phase_ == TransactionPhase::Preparing && inFlight_.has_value())
            {
                if (inFlight_->uiPrepareConfirmed && !uiWaitingSafePoint_)
                {
                    BeginCommitPhase(nowMs, out);
                }
                else if (!inFlight_->uiPrepareConfirmed && !uiWaitingSafePoint_)
                {
                    phaseDeadlineMs_ = nowMs + timeouts_.prepareTimeoutMs;
                }
            }
            return out;
        }

        // Submit a theme/appearance switch or restore-default request.
        std::vector<HostDirective> SubmitRequest(
            std::string themeId,
            std::string appearance,
            bool isRestoreDefault,
            uint64_t nowMs,
            PersistCallback headlessPersistFn = nullptr)
        {
            std::vector<HostDirective> out;

            if (isRestoreDefault)
            {
                themeId = "liquid-glass";
                appearance = "system";
            }

            // Legacy protocol gate: disallow live theme switching unless handshake permitted it.
            if (uiConnected_ && !liveSwitchingAllowed_)
            {
                lastDiagnostic_ = UITheme::DiagnosticEvent{
                    "request",
                    themeId,
                    1,
                    "",
                    "windows",
                    "protocol",
                    "live_switching_disabled",
                    activeSnapshot_.sequence,
                    "keep_active"
                };
                out.push_back(MakeRollbackDirective(
                    activeSnapshot_.sequence,
                    "live_switching_disabled",
                    "当前协议会话未开启实时主题切换"));
                return out;
            }

            // Committing in progress -> coalesce into latest queued request for automatic dispatch after finish.
            if (phase_ == TransactionPhase::Committing)
            {
                queuedLatest_ = QueuedRequest{std::move(themeId), std::move(appearance), isRestoreDefault};
                return out;
            }

            // Exact duplicate of currently active non-fallback theme+appearance that already matches persisted state.
            bool const matchesActive = !activeSnapshot_.isMinimalFallback
                && active_.themeId == themeId
                && active_.appearance == appearance;
            if (matchesActive && activeMatchesPersisted_)
            {
                if (phase_ == TransactionPhase::Preparing)
                {
                    // Cancel obsolete in-flight prepare back to currently active theme.
                    inFlight_.reset();
                    uiWaitingSafePoint_ = false;
                    phaseDeadlineMs_ = 0;
                    phase_ = TransactionPhase::Idle;
                    uint64_t syncSeq = ++nextSequence_;
                    if (uiConnected_)
                    {
                        out.push_back(MakeSyncDirective(syncSeq, true));
                    }
                }
                return out;
            }

            // Validate candidate pack & appearance before touching state or sending Prepare.
            auto appOpt = UITheme::AppearanceModeFromString(appearance);
            if (!appOpt)
            {
                lastDiagnostic_ = UITheme::DiagnosticEvent{
                    "validate",
                    themeId,
                    1,
                    "",
                    "windows",
                    "appearance",
                    "invalid_appearance",
                    activeSnapshot_.sequence,
                    "keep_active"
                };
                if (uiConnected_)
                {
                    out.push_back(MakeRollbackDirective(
                        activeSnapshot_.sequence,
                        "invalid_appearance",
                        "无效的外观模式"));
                }
                return out;
            }

            auto it = catalog_.find(themeId);
            if (it == catalog_.end())
            {
                lastDiagnostic_ = UITheme::DiagnosticEvent{
                    "validate",
                    themeId,
                    1,
                    "",
                    "windows",
                    "id",
                    "theme_not_found",
                    activeSnapshot_.sequence,
                    "keep_active"
                };
                if (uiConnected_)
                {
                    out.push_back(MakeRollbackDirective(
                        activeSnapshot_.sequence,
                        "theme_not_found",
                        "所选主题不可用，已保持当前主题"));
                }
                return out;
            }

            uint64_t seq = ++nextSequence_;
            UITheme::ThemeSnapshot candSnap = UITheme::Resolve(it->second, *appOpt, env_, seq);
            ThemeSelectionRecord targetRec{candSnap.themeId, candSnap.version.ToString(), appearance};
            OverlayColors candOverlay = ComputeOverlayColors(candSnap);

            // Headless host path (UI not connected): NEVER launch UI; validate, persist, and update host overlays directly.
            if (!uiConnected_)
            {
                ThemeRecordData newRecord{1, targetRec, lastCommitted_};
                bool const canWrite = ThemeRecordCodec::CanOverwriteExisting(existingRecordStatus_);
                bool saved = canWrite && (headlessPersistFn ? headlessPersistFn(newRecord) : true);
                if (!saved)
                {
                    uint64_t rbSeq = ++nextSequence_;
                    active_ = lastCommitted_;
                    activeSnapshot_ = lastCommittedSnapshot_;
                    activeSnapshot_.sequence = rbSeq;
                    overlayColors_ = ComputeOverlayColors(activeSnapshot_);
                    lastDiagnostic_ = UITheme::DiagnosticEvent{
                        "persist",
                        targetRec.themeId,
                        1,
                        targetRec.version,
                        "windows",
                        "persistence",
                        canWrite ? "persistence_failed" : "protected_record",
                        rbSeq,
                        "last_committed"
                    };
                    out.push_back(MakeOverlayDirective(rbSeq));
                    return out;
                }

                existingRecordStatus_ = RecordDecodeStatus::Valid;
                activeMatchesPersisted_ = true;
                startupFallbackNotice_.reset();
                startupSkippedCrashTheme_.reset();
                previous_ = lastCommitted_;
                active_ = targetRec;
                lastCommitted_ = targetRec;
                activeSnapshot_ = candSnap;
                lastCommittedSnapshot_ = candSnap;
                overlayColors_ = candOverlay;

                HostDirective persistDir{};
                persistDir.kind = DirectiveKind::PersistRecord;
                persistDir.sessionId = 0;
                persistDir.sequence = seq;
                persistDir.selection = targetRec;
                persistDir.recordToPersist = std::move(newRecord);
                persistDir.overlayColors = overlayColors_;
                persistDir.persisted = true;
                persistDir.liveSwitchingAllowed = liveSwitchingAllowed_;
                out.push_back(std::move(persistDir));
                out.push_back(MakeOverlayDirective(seq));
                return out;
            }

            // Connected UI path: enter Preparing (latest request supersedes any previous Preparing candidate).
            inFlight_ = InFlightTransaction{
                seq,
                targetRec,
                std::move(candSnap),
                candOverlay,
                false
            };
            phase_ = TransactionPhase::Preparing;
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = hostCalibrationActive_ ? 0 : (nowMs + timeouts_.prepareTimeoutMs);

            HostDirective prepDir{};
            prepDir.kind = DirectiveKind::SendPrepareToUi;
            prepDir.sessionId = appSessionId_;
            prepDir.sequence = seq;
            prepDir.selection = inFlight_->selection;
            prepDir.overlayColors = inFlight_->overlayColors;
            prepDir.liveSwitchingAllowed = liveSwitchingAllowed_;
            prepDir.waitingHostSafePoint = hostCalibrationActive_;
            out.push_back(std::move(prepDir));
            return out;
        }

        // UI PrepareAck handler.
        std::vector<HostDirective> OnUiPrepareAck(
            uint64_t sessionId,
            uint64_t seq,
            bool ok,
            bool waitingSafePoint,
            std::string errorCategory,
            uint64_t nowMs)
        {
            std::vector<HostDirective> out;
            if (!uiConnected_ || phase_ != TransactionPhase::Preparing || !inFlight_.has_value())
            {
                return out;
            }
            if (sessionId != appSessionId_ || seq != inFlight_->sequence)
            {
                return out; // Silently drop stale ACK from old session or superseded sequence.
            }

            if (waitingSafePoint)
            {
                uiWaitingSafePoint_ = true;
                phaseDeadlineMs_ = 0; // Safe-point waiting does NOT count toward IPC prepare timeout.
                return out;
            }

            uiWaitingSafePoint_ = false;

            if (!ok)
            {
                std::string failedId = inFlight_->selection.themeId;
                std::string failedVer = inFlight_->selection.version;
                std::string cat = errorCategory.empty() ? "prepare_failed" : std::move(errorCategory);

                inFlight_.reset();
                phase_ = TransactionPhase::Idle;
                phaseDeadlineMs_ = 0;

                lastDiagnostic_ = UITheme::DiagnosticEvent{
                    "prepare",
                    failedId,
                    1,
                    failedVer,
                    "windows",
                    "prepare",
                    cat,
                    seq,
                    "keep_active"
                };

                out.push_back(MakeRollbackDirective(seq, cat, "主题准备失败，已保持当前主题"));
                DrainQueued(nowMs, out);
                return out;
            }

            inFlight_->uiPrepareConfirmed = true;
            if (hostCalibrationActive_)
            {
                phaseDeadlineMs_ = 0; // Wait for host-side calibration safe point before Commit.
                return out;
            }

            BeginCommitPhase(nowMs, out);
            return out;
        }

        // UI CommitAck handler (performs authoritative persistence protected by CanOverwriteExisting).
        std::vector<HostDirective> OnUiCommitAck(
            uint64_t sessionId,
            uint64_t seq,
            bool ok,
            uint64_t nowMs,
            PersistCallback persistFn)
        {
            std::vector<HostDirective> out;
            if (!uiConnected_ || phase_ != TransactionPhase::Committing || !inFlight_.has_value())
            {
                return out;
            }
            if (sessionId != appSessionId_ || seq != inFlight_->sequence)
            {
                return out; // Silently drop stale ACK.
            }

            std::string targetId = inFlight_->selection.themeId;
            std::string targetVer = inFlight_->selection.version;

            if (!ok)
            {
                uint64_t rbSeq = RollbackToLastCommitted("commit", targetId, targetVer, "ui_commit_failed");
                out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, rbSeq));
                out.push_back(MakeOverlayDirective(rbSeq));
                out.push_back(MakeRollbackDirective(rbSeq, "ui_commit_failed", "主题应用失败，已恢复原主题"));
                DrainQueued(nowMs, out);
                return out;
            }

            ThemeRecordData newRecord{1, inFlight_->selection, lastCommitted_};
            bool const canOverwrite = ThemeRecordCodec::CanOverwriteExisting(existingRecordStatus_);
            bool saved = false;
            if (canOverwrite)
            {
                saved = persistFn ? persistFn(newRecord) : true;
            }

            if (!saved)
            {
                std::string cat = canOverwrite ? "persistence_failed" : "protected_record";
                uint64_t rbSeq = RollbackToLastCommitted("persist", targetId, targetVer, cat);
                out.push_back(MakeOverlayDirective(rbSeq));
                out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, rbSeq));
                out.push_back(MakeRollbackDirective(rbSeq, cat, "主题设置未保存"));
                DrainQueued(nowMs, out);
                return out;
            }

            // Confirmed & persisted!
            existingRecordStatus_ = RecordDecodeStatus::Valid;
            activeMatchesPersisted_ = true;
            startupFallbackNotice_.reset();
            startupSkippedCrashTheme_.reset();
            previous_ = lastCommitted_;
            active_ = inFlight_->selection;
            lastCommitted_ = inFlight_->selection;
            activeSnapshot_ = std::move(inFlight_->candidateSnapshot);
            lastCommittedSnapshot_ = activeSnapshot_;
            overlayColors_ = inFlight_->overlayColors;
            inFlight_.reset();
            phase_ = TransactionPhase::Idle;
            phaseDeadlineMs_ = 0;

            out.push_back(MakeOverlayDirective(seq));
            out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, seq));

            HostDirective confirmed{};
            confirmed.kind = DirectiveKind::SendConfirmedToUi;
            confirmed.sessionId = appSessionId_;
            confirmed.sequence = seq;
            confirmed.selection = active_;
            confirmed.overlayColors = overlayColors_;
            confirmed.persisted = true;
            confirmed.liveSwitchingAllowed = liveSwitchingAllowed_;
            out.push_back(std::move(confirmed));

            DrainQueued(nowMs, out);
            return out;
        }

        // Cancel a pending request during Preparing (including safe-point waiting), zero persistence writes.
        std::vector<HostDirective> OnCancelPending(uint64_t sessionId)
        {
            std::vector<HostDirective> out;
            if (!uiConnected_ || sessionId != appSessionId_ || phase_ != TransactionPhase::Preparing)
            {
                return out;
            }

            inFlight_.reset();
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = 0;
            phase_ = TransactionPhase::Idle;

            uint64_t syncSeq = ++nextSequence_;
            out.push_back(MakeSyncDirective(syncSeq, true));
            return out;
        }

        // Bounded timeout tick for Preparing and Committing phases.
        std::vector<HostDirective> OnTimerTick(uint64_t nowMs)
        {
            std::vector<HostDirective> out;
            if (phase_ == TransactionPhase::Preparing)
            {
                if (uiWaitingSafePoint_ || hostCalibrationActive_ || phaseDeadlineMs_ == 0)
                {
                    return out;
                }
                if (nowMs < phaseDeadlineMs_)
                {
                    return out;
                }
                std::string targetId = inFlight_ ? inFlight_->selection.themeId : "";
                std::string targetVer = inFlight_ ? inFlight_->selection.version : "";
                uint64_t rbSeq = RollbackToLastCommitted("prepare", targetId, targetVer, "timeout");
                out.push_back(MakeOverlayDirective(rbSeq));
                if (uiConnected_)
                {
                    out.push_back(MakeRollbackDirective(rbSeq, "timeout", "主题准备超时，已保持原主题"));
                }
                DrainQueued(nowMs, out);
                return out;
            }

            if (phase_ == TransactionPhase::Committing)
            {
                if (phaseDeadlineMs_ == 0 || nowMs < phaseDeadlineMs_)
                {
                    return out;
                }
                std::string targetId = inFlight_ ? inFlight_->selection.themeId : "";
                std::string targetVer = inFlight_ ? inFlight_->selection.version : "";
                uint64_t rbSeq = RollbackToLastCommitted("commit", targetId, targetVer, "timeout");
                out.push_back(MakeSimpleDirective(DirectiveKind::ClearPendingVerify, rbSeq));
                out.push_back(MakeOverlayDirective(rbSeq));
                if (uiConnected_)
                {
                    out.push_back(MakeRollbackDirective(rbSeq, "timeout", "主题确认超时，已恢复原主题"));
                }
                DrainQueued(nowMs, out);
                return out;
            }

            return out;
        }

        void SetLiveSwitchingAllowed(bool allowed) noexcept { liveSwitchingAllowed_ = allowed; }
        bool IsLiveSwitchingAllowed() const noexcept { return liveSwitchingAllowed_; }

        uint64_t AppSessionId() const noexcept { return appSessionId_; }
        uint64_t CurrentSequence() const noexcept { return nextSequence_; }
        TransactionPhase Phase() const noexcept { return phase_; }
        ThemeSelectionRecord const& Active() const noexcept { return active_; }
        ThemeSelectionRecord const& LastCommitted() const noexcept { return lastCommitted_; }
        std::optional<ThemeSelectionRecord> const& Previous() const noexcept { return previous_; }
        UITheme::ThemeSnapshot const& ActiveSnapshot() const noexcept { return activeSnapshot_; }
        OverlayColors const& CurrentOverlayColors() const noexcept { return overlayColors_; }
        UITheme::Environment const& CurrentEnvironment() const noexcept { return env_; }
        RecordDecodeStatus ExistingRecordStatus() const noexcept { return existingRecordStatus_; }
        bool ActiveMatchesPersisted() const noexcept { return activeMatchesPersisted_; }
        bool IsUiConnected() const noexcept { return uiConnected_; }
        bool IsUiWaitingSafePoint() const noexcept { return uiWaitingSafePoint_; }
        bool IsHostCalibrationActive() const noexcept { return hostCalibrationActive_; }
        bool HasInFlight() const noexcept { return inFlight_.has_value(); }
        bool HasQueuedRequest() const noexcept { return queuedLatest_.has_value(); }
        std::optional<UITheme::DiagnosticEvent> const& LastDiagnosticEvent() const noexcept { return lastDiagnostic_; }
        std::optional<std::string> const& StartupSkippedCrashTheme() const noexcept { return startupSkippedCrashTheme_; }
        std::optional<std::string> const& StartupFallbackNotice() const noexcept { return startupFallbackNotice_; }

    private:
        struct InFlightTransaction
        {
            uint64_t sequence{0};
            ThemeSelectionRecord selection{};
            UITheme::ThemeSnapshot candidateSnapshot{};
            OverlayColors overlayColors{};
            bool uiPrepareConfirmed{false};
        };

        struct QueuedRequest
        {
            std::string themeId;
            std::string appearance;
            bool isRestoreDefault{false};
        };

        void BeginCommitPhase(uint64_t nowMs, std::vector<HostDirective>& out)
        {
            phase_ = TransactionPhase::Committing;
            phaseDeadlineMs_ = nowMs + timeouts_.commitTimeoutMs;

            HostDirective writePv{};
            writePv.kind = DirectiveKind::WritePendingVerify;
            writePv.sessionId = appSessionId_;
            writePv.sequence = inFlight_->sequence;
            writePv.selection = inFlight_->selection;
            writePv.pendingVerify = PendingVerifyMarker{inFlight_->selection.themeId, inFlight_->selection.version};
            writePv.liveSwitchingAllowed = liveSwitchingAllowed_;
            out.push_back(std::move(writePv));

            HostDirective commitDir{};
            commitDir.kind = DirectiveKind::SendCommitToUi;
            commitDir.sessionId = appSessionId_;
            commitDir.sequence = inFlight_->sequence;
            commitDir.selection = inFlight_->selection;
            commitDir.overlayColors = inFlight_->overlayColors;
            commitDir.liveSwitchingAllowed = liveSwitchingAllowed_;
            out.push_back(std::move(commitDir));
        }

        uint64_t RollbackToLastCommitted(
            std::string const& stage,
            std::string const& failedThemeId,
            std::string const& failedVersion,
            std::string const& errorCategory)
        {
            phase_ = TransactionPhase::RollingBack;
            uint64_t rbSeq = ++nextSequence_;

            active_ = lastCommitted_;
            activeSnapshot_ = lastCommittedSnapshot_;
            activeSnapshot_.sequence = rbSeq;
            overlayColors_ = ComputeOverlayColors(activeSnapshot_);

            inFlight_.reset();
            uiWaitingSafePoint_ = false;
            phaseDeadlineMs_ = 0;
            phase_ = TransactionPhase::Idle;

            lastDiagnostic_ = UITheme::DiagnosticEvent{
                stage,
                failedThemeId,
                1,
                failedVersion,
                "windows",
                stage,
                errorCategory,
                rbSeq,
                activeSnapshot_.isMinimalFallback ? "minimal_monochrome" : "last_committed"
            };
            return rbSeq;
        }

        void DrainQueued(uint64_t nowMs, std::vector<HostDirective>& out)
        {
            if (!queuedLatest_.has_value()) return;
            QueuedRequest next = std::move(*queuedLatest_);
            queuedLatest_.reset();
            auto extra = SubmitRequest(std::move(next.themeId), std::move(next.appearance), next.isRestoreDefault, nowMs);
            for (auto& d : extra)
            {
                out.push_back(std::move(d));
            }
        }

        HostDirective MakeSimpleDirective(DirectiveKind kind, uint64_t seq) const
        {
            HostDirective d{};
            d.kind = kind;
            d.sessionId = appSessionId_;
            d.sequence = seq;
            d.selection = active_;
            d.overlayColors = overlayColors_;
            d.liveSwitchingAllowed = liveSwitchingAllowed_;
            return d;
        }

        HostDirective MakeOverlayDirective(uint64_t seq) const
        {
            HostDirective d{};
            d.kind = DirectiveKind::ApplyHostOverlays;
            d.sessionId = appSessionId_;
            d.sequence = seq;
            d.selection = active_;
            d.overlayColors = overlayColors_;
            d.liveSwitchingAllowed = liveSwitchingAllowed_;
            d.isRestoreFallback = activeSnapshot_.isMinimalFallback;
            return d;
        }

        HostDirective MakeSyncDirective(uint64_t seq, bool persisted) const
        {
            HostDirective d{};
            d.kind = DirectiveKind::SendSyncToUi;
            d.sessionId = appSessionId_;
            d.sequence = seq;
            d.selection = active_;
            d.overlayColors = overlayColors_;
            d.persisted = persisted;
            d.liveSwitchingAllowed = liveSwitchingAllowed_;
            d.isRestoreFallback = activeSnapshot_.isMinimalFallback;
            d.waitingHostSafePoint = hostCalibrationActive_;
            return d;
        }

        HostDirective MakeRollbackDirective(
            uint64_t seq,
            std::string errorCategory,
            std::string errorMessage) const
        {
            HostDirective d{};
            d.kind = DirectiveKind::SendRollbackToUi;
            d.sessionId = appSessionId_;
            d.sequence = seq;
            d.selection = active_;
            d.overlayColors = overlayColors_;
            d.errorCategory = std::move(errorCategory);
            d.errorMessage = std::move(errorMessage);
            d.persisted = false;
            d.liveSwitchingAllowed = liveSwitchingAllowed_;
            d.isRestoreFallback = activeSnapshot_.isMinimalFallback;
            return d;
        }

        HostTimeouts timeouts_{};
        uint64_t appSessionId_{0};
        uint64_t nextSequence_{0};

        ThemeSelectionRecord active_{};
        ThemeSelectionRecord lastCommitted_{};
        std::optional<ThemeSelectionRecord> previous_{};
        UITheme::ThemeSnapshot activeSnapshot_{};
        UITheme::ThemeSnapshot lastCommittedSnapshot_{};
        OverlayColors overlayColors_{};

        Catalog catalog_{};
        UITheme::Environment env_{};
        RecordDecodeStatus existingRecordStatus_{RecordDecodeStatus::Missing};

        bool hostCalibrationActive_{false};
        bool uiConnected_{false};
        bool uiWaitingSafePoint_{false};
        bool liveSwitchingAllowed_{true};
        bool activeMatchesPersisted_{true};

        TransactionPhase phase_{TransactionPhase::Idle};
        std::optional<InFlightTransaction> inFlight_{};
        std::optional<QueuedRequest> queuedLatest_{};
        uint64_t phaseDeadlineMs_{0};

        std::optional<UITheme::DiagnosticEvent> lastDiagnostic_{};
        std::optional<std::string> startupSkippedCrashTheme_{};
        std::optional<std::string> startupFallbackNotice_{};
    };
} // namespace UIThemeTransaction
