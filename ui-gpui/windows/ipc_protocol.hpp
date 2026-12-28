#pragma once

#include "../../windows/DisplayIdentify.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

inline constexpr uint32_t kProtocolVersion = 1u;
inline constexpr uintptr_t kGpuiSnapshotJsonId = 0x47505501u;
inline constexpr uintptr_t kGpuiCommandJsonId = 0x47505502u;
inline constexpr size_t kMaxGpuiSnapshotJsonBytes = 131072u; // 128 KiB
inline constexpr size_t kMaxGpuiCommandJsonBytes = 4096u;    // 4 KiB
inline constexpr size_t kMaxGpuiIdentifyJsonBytes = 20u * 1024u; // 32 escaped display names
inline constexpr size_t kMaxPendingCommandQueue = 64u;
inline constexpr size_t kMaxGpuiDisplays = 16u;
inline constexpr size_t kMaxCommandOpBytes = 128u;
inline constexpr size_t kMaxLayoutCommitMoves = 32u;

inline void AppendUtf8CodePoint(std::string& out, uint32_t cp)
{
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
    {
        cp = 0xFFFDu;
    }
    if (cp <= 0x7Fu)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Pure C++20 wchar_t -> UTF-8 conversion (handles UTF-16 on Windows and UTF-32 on macOS/Linux).
inline std::string WideToUtf8(const wchar_t* src, size_t maxLen)
{
    std::string out;
    if (!src || maxLen == 0)
    {
        return out;
    }
    size_t len = 0;
    while (len < maxLen && src[len] != L'\0')
    {
        ++len;
    }
    out.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        if constexpr (sizeof(wchar_t) == 2)
        {
            uint32_t const w1 = static_cast<uint16_t>(src[i]);
            if (w1 >= 0xD800u && w1 <= 0xDBFFu)
            {
                if (i + 1 < len)
                {
                    uint32_t const w2 = static_cast<uint16_t>(src[i + 1]);
                    if (w2 >= 0xDC00u && w2 <= 0xDFFFu)
                    {
                        uint32_t const cp = 0x10000u + (((w1 - 0xD800u) << 10) | (w2 - 0xDC00u));
                        AppendUtf8CodePoint(out, cp);
                        ++i;
                        continue;
                    }
                }
                AppendUtf8CodePoint(out, 0xFFFDu);
            }
            else if (w1 >= 0xDC00u && w1 <= 0xDFFFu)
            {
                AppendUtf8CodePoint(out, 0xFFFDu);
            }
            else
            {
                AppendUtf8CodePoint(out, w1);
            }
        }
        else
        {
            AppendUtf8CodePoint(out, static_cast<uint32_t>(src[i]));
        }
    }
    return out;
}

template <size_t N>
inline std::string WideToUtf8(const wchar_t (&arr)[N])
{
    return WideToUtf8(arr, N);
}

template <size_t N>
inline std::string BoundedAsciiString(const char (&arr)[N])
{
    size_t len = 0;
    while (len < N && arr[len] != '\0')
    {
        ++len;
    }
    return std::string(arr, len);
}

// RFC 8259 compliant UTF-8 JSON writer with automatic comma placement and control-char escaping.
class JsonWriter
{
public:
    void Reserve(size_t bytes) { out_.reserve(bytes); }
    size_t Size() const noexcept { return out_.size(); }
    const std::string& Str() const noexcept { return out_; }
    std::string Take() noexcept { return std::move(out_); }

    void BeginObject()
    {
        BeforeValue();
        out_.push_back('{');
        stack_.push_back({ true, false, false });
    }

    void EndObject()
    {
        out_.push_back('}');
        if (!stack_.empty())
        {
            stack_.pop_back();
        }
    }

    void BeginArray()
    {
        BeforeValue();
        out_.push_back('[');
        stack_.push_back({ false, false, false });
    }

    void EndArray()
    {
        out_.push_back(']');
        if (!stack_.empty())
        {
            stack_.pop_back();
        }
    }

    void Key(std::string_view key)
    {
        if (!stack_.empty())
        {
            auto& top = stack_.back();
            if (top.needComma)
            {
                out_.push_back(',');
            }
            top.needComma = true;
            top.expectValue = true;
        }
        WriteEscapedString(key);
        out_.push_back(':');
    }

    void String(std::string_view value)
    {
        BeforeValue();
        WriteEscapedString(value);
    }

    void Bool(bool value)
    {
        BeforeValue();
        out_.append(value ? "true" : "false");
    }

    void Null()
    {
        BeforeValue();
        out_.append("null");
    }

    void Int(int64_t value)
    {
        BeforeValue();
        out_.append(std::to_string(value));
    }

    void Uint(uint64_t value)
    {
        BeforeValue();
        out_.append(std::to_string(value));
    }

    void FixedPermille(uint32_t permille0To1000)
    {
        BeforeValue();
        uint32_t const clamped = (std::min)(permille0To1000, 1000u);
        char buf[16];
        int const n = std::snprintf(
            buf,
            sizeof(buf),
            "%u.%03u",
            static_cast<unsigned>(clamped / 1000u),
            static_cast<unsigned>(clamped % 1000u));
        if (n > 0)
        {
            out_.append(buf, static_cast<size_t>(n));
        }
        else
        {
            out_.append("0.000");
        }
    }

    void KeyString(std::string_view key, std::string_view value)
    {
        Key(key);
        String(value);
    }

    void KeyBool(std::string_view key, bool value)
    {
        Key(key);
        Bool(value);
    }

    void KeyInt(std::string_view key, int64_t value)
    {
        Key(key);
        Int(value);
    }

    void KeyUint(std::string_view key, uint64_t value)
    {
        Key(key);
        Uint(value);
    }

    void KeyFixedPermille(std::string_view key, uint32_t permille0To1000)
    {
        Key(key);
        FixedPermille(permille0To1000);
    }

    void KeyNull(std::string_view key)
    {
        Key(key);
        Null();
    }

private:
    struct Frame
    {
        bool isObject{ false };
        bool needComma{ false };
        bool expectValue{ false };
    };

    void BeforeValue()
    {
        if (stack_.empty())
        {
            return;
        }
        auto& top = stack_.back();
        if (top.isObject)
        {
            top.expectValue = false;
        }
        else
        {
            if (top.needComma)
            {
                out_.push_back(',');
            }
            top.needComma = true;
        }
    }

    void WriteEscapedString(std::string_view text)
    {
        static constexpr char kHex[] = "0123456789abcdef";
        out_.push_back('"');
        size_t i = 0;
        const size_t n = text.size();
        while (i < n)
        {
            unsigned char const b0 = static_cast<unsigned char>(text[i]);
            if (b0 < 0x80u)
            {
                ++i;
                switch (b0)
                {
                case '"': out_.append("\\\""); break;
                case '\\': out_.append("\\\\"); break;
                case '\b': out_.append("\\b"); break;
                case '\f': out_.append("\\f"); break;
                case '\n': out_.append("\\n"); break;
                case '\r': out_.append("\\r"); break;
                case '\t': out_.append("\\t"); break;
                default:
                    if (b0 < 0x20u)
                    {
                        out_.append("\\u00");
                        out_.push_back(kHex[(b0 >> 4) & 0x0Fu]);
                        out_.push_back(kHex[b0 & 0x0Fu]);
                    }
                    else
                    {
                        out_.push_back(static_cast<char>(b0));
                    }
                    break;
                }
                continue;
            }
            // Validate UTF-8 multibyte sequence; replace malformed bytes with U+FFFD.
            if ((b0 & 0xE0u) == 0xC0u && i + 1 < n)
            {
                unsigned char const b1 = static_cast<unsigned char>(text[i + 1]);
                uint32_t const cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
                if ((b1 & 0xC0u) == 0x80u && cp >= 0x80u)
                {
                    out_.push_back(static_cast<char>(b0));
                    out_.push_back(static_cast<char>(b1));
                    i += 2;
                    continue;
                }
            }
            else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n)
            {
                unsigned char const b1 = static_cast<unsigned char>(text[i + 1]);
                unsigned char const b2 = static_cast<unsigned char>(text[i + 2]);
                uint32_t const cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
                if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u &&
                    cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu))
                {
                    out_.push_back(static_cast<char>(b0));
                    out_.push_back(static_cast<char>(b1));
                    out_.push_back(static_cast<char>(b2));
                    i += 3;
                    continue;
                }
            }
            else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n)
            {
                unsigned char const b1 = static_cast<unsigned char>(text[i + 1]);
                unsigned char const b2 = static_cast<unsigned char>(text[i + 2]);
                unsigned char const b3 = static_cast<unsigned char>(text[i + 3]);
                uint32_t const cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                    ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
                if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u &&
                    cp >= 0x10000u && cp <= 0x10FFFFu)
                {
                    out_.push_back(static_cast<char>(b0));
                    out_.push_back(static_cast<char>(b1));
                    out_.push_back(static_cast<char>(b2));
                    out_.push_back(static_cast<char>(b3));
                    i += 4;
                    continue;
                }
            }
            out_.append("\xEF\xBF\xBD");
            ++i;
        }
        out_.push_back('"');
    }

    std::string out_;
    std::vector<Frame> stack_;
};

inline void SecureWipeString(std::string& s) noexcept
{
    if (s.empty())
    {
        return;
    }
#ifdef _WIN32
    SecureZeroMemory(s.data(), s.size());
#else
    volatile char* p = s.data();
    for (size_t i = 0; i < s.size(); ++i)
    {
        p[i] = '\0';
    }
#endif
}

struct LayoutMoveEntry
{
    uint32_t id = 0;
    int32_t x = 0;
    int32_t y = 0;
    bool operator==(const LayoutMoveEntry&) const = default;
};

struct CommandJson
{
    uint32_t version{ 0 };
    uint64_t session{ 0 };
    uint32_t generation{ 0 };
    uint32_t key{ 0 };
    uint64_t request{ 0 };
    std::string op;
    uint32_t value{ 0 };
    std::string text;
    std::string text2;
    std::vector<DisplayIdentify::Request> identify;
    std::vector<LayoutMoveEntry> moves;

    CommandJson() = default;
    CommandJson(
        uint32_t versionIn,
        uint64_t sessionIn,
        uint32_t generationIn,
        uint32_t keyIn,
        uint64_t requestIn,
        std::string opIn,
        uint32_t valueIn,
        std::string textIn = {},
        std::string text2In = {})
        : version(versionIn)
        , session(sessionIn)
        , generation(generationIn)
        , key(keyIn)
        , request(requestIn)
        , op(std::move(opIn))
        , value(valueIn)
        , text(std::move(textIn))
        , text2(std::move(text2In))
    {
    }
    CommandJson(const CommandJson&) = default;
    CommandJson& operator=(const CommandJson&) = default;
    CommandJson(CommandJson&&) = default;
    CommandJson& operator=(CommandJson&&) = default;
    ~CommandJson() noexcept
    {
        SecureWipeString(text2);
    }
};

namespace detail
{

inline bool IsJsonWhitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline void SkipWs(std::string_view s, size_t& pos) noexcept
{
    while (pos < s.size() && IsJsonWhitespace(s[pos]))
    {
        ++pos;
    }
}

inline int HexDigit(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

inline bool ParseHex4(std::string_view s, size_t& pos, uint16_t& out) noexcept
{
    if (pos + 4 > s.size()) return false;
    uint16_t v = 0;
    for (int i = 0; i < 4; ++i)
    {
        int const d = HexDigit(s[pos++]);
        if (d < 0) return false;
        v = static_cast<uint16_t>((v << 4) | static_cast<uint16_t>(d));
    }
    out = v;
    return true;
}

inline std::optional<std::string> ParseJsonString(std::string_view s, size_t& pos)
{
    if (pos >= s.size() || s[pos] != '"')
    {
        return std::nullopt;
    }
    ++pos;
    std::string out;
    while (pos < s.size())
    {
        unsigned char const ch = static_cast<unsigned char>(s[pos++]);
        if (ch == '"')
        {
            return out;
        }
        if (ch < 0x20u)
        {
            return std::nullopt;
        }
        if (ch != '\\')
        {
            out.push_back(static_cast<char>(ch));
            continue;
        }
        if (pos >= s.size())
        {
            return std::nullopt;
        }
        char const esc = s[pos++];
        switch (esc)
        {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u':
        {
            uint16_t u1 = 0;
            if (!ParseHex4(s, pos, u1))
            {
                return std::nullopt;
            }
            if (u1 >= 0xD800u && u1 <= 0xDBFFu)
            {
                if (pos + 2 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u')
                {
                    return std::nullopt;
                }
                pos += 2;
                uint16_t u2 = 0;
                if (!ParseHex4(s, pos, u2) || u2 < 0xDC00u || u2 > 0xDFFFu)
                {
                    return std::nullopt;
                }
                uint32_t const cp = 0x10000u + ((static_cast<uint32_t>(u1 - 0xD800u) << 10) |
                                                static_cast<uint32_t>(u2 - 0xDC00u));
                AppendUtf8CodePoint(out, cp);
            }
            else if (u1 >= 0xDC00u && u1 <= 0xDFFFu)
            {
                return std::nullopt;
            }
            else
            {
                AppendUtf8CodePoint(out, u1);
            }
            break;
        }
        default:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

template <typename UInt>
inline std::optional<UInt> ParseJsonUnsigned(std::string_view s, size_t& pos) noexcept
{
    if (pos >= s.size())
    {
        return std::nullopt;
    }
    char const first = s[pos];
    if (first < '0' || first > '9')
    {
        return std::nullopt;
    }
    if (first == '0')
    {
        ++pos;
        if (pos < s.size())
        {
            char const next = s[pos];
            if ((next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E')
            {
                return std::nullopt;
            }
        }
        return static_cast<UInt>(0);
    }
    UInt value = 0;
    constexpr UInt kMax = (std::numeric_limits<UInt>::max)();
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
    {
        UInt const digit = static_cast<UInt>(s[pos] - '0');
        if (value > (kMax - digit) / static_cast<UInt>(10))
        {
            return std::nullopt;
        }
        value = static_cast<UInt>(value * static_cast<UInt>(10) + digit);
        ++pos;
    }
    if (pos < s.size() && (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E'))
    {
        return std::nullopt;
    }
    return value;
}

template <typename Int>
inline std::optional<Int> ParseJsonSigned(std::string_view s, size_t& pos) noexcept
{
    static_assert(std::is_signed_v<Int> && std::is_integral_v<Int>);
    if (pos >= s.size())
    {
        return std::nullopt;
    }
    bool negative = false;
    if (s[pos] == '-')
    {
        negative = true;
        ++pos;
        if (pos >= s.size())
        {
            return std::nullopt;
        }
    }
    char const first = s[pos];
    if (first < '0' || first > '9')
    {
        return std::nullopt;
    }
    if (first == '0')
    {
        ++pos;
        if (pos < s.size())
        {
            char const next = s[pos];
            if ((next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E')
            {
                return std::nullopt;
            }
        }
        return static_cast<Int>(0);
    }
    using UInt = std::make_unsigned_t<Int>;
    constexpr UInt kPosMax = static_cast<UInt>((std::numeric_limits<Int>::max)());
    constexpr UInt kNegMaxMag = kPosMax + static_cast<UInt>(1);
    UInt const limit = negative ? kNegMaxMag : kPosMax;
    UInt value = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
    {
        UInt const digit = static_cast<UInt>(s[pos] - '0');
        if (value > (limit - digit) / static_cast<UInt>(10))
        {
            return std::nullopt;
        }
        value = static_cast<UInt>(value * static_cast<UInt>(10) + digit);
        ++pos;
    }
    if (pos < s.size() && (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E'))
    {
        return std::nullopt;
    }
    if (!negative)
    {
        return static_cast<Int>(value);
    }
    if (value == kNegMaxMag)
    {
        return (std::numeric_limits<Int>::min)();
    }
    return static_cast<Int>(-static_cast<Int>(value));
}

inline bool ParseLayoutMovesList(std::string_view src, size_t& pos, std::vector<LayoutMoveEntry>& list)
{
    auto take = [&](char token) {
        SkipWs(src, pos);
        if (pos >= src.size() || src[pos] != token) return false;
        ++pos;
        SkipWs(src, pos);
        return true;
    };
    if (!take('[')) return false;
    if (take(']')) return true;
    do
    {
        if (list.size() >= kMaxLayoutCommitMoves || !take('{')) return false;
        LayoutMoveEntry entry{};
        uint32_t fields = 0u;
        constexpr uint32_t kBitId = 1u << 0;
        constexpr uint32_t kBitX = 1u << 1;
        constexpr uint32_t kBitY = 1u << 2;
        constexpr uint32_t kAllMoveFields = kBitId | kBitX | kBitY;
        do
        {
            auto key = ParseJsonString(src, pos);
            if (!key || !take(':')) return false;
            if (*key == "id" && !(fields & kBitId))
            {
                auto v = ParseJsonUnsigned<uint32_t>(src, pos);
                if (!v) return false;
                entry.id = *v;
                fields |= kBitId;
            }
            else if (*key == "x" && !(fields & kBitX))
            {
                auto v = ParseJsonSigned<int32_t>(src, pos);
                if (!v) return false;
                entry.x = *v;
                fields |= kBitX;
            }
            else if (*key == "y" && !(fields & kBitY))
            {
                auto v = ParseJsonSigned<int32_t>(src, pos);
                if (!v) return false;
                entry.y = *v;
                fields |= kBitY;
            }
            else
            {
                return false;
            }
        } while (take(','));
        if (!take('}') || fields != kAllMoveFields) return false;
        list.push_back(entry);
    } while (take(','));
    return take(']');
}

inline bool ParseIdentifyList(std::string_view src, size_t& pos, std::vector<DisplayIdentify::Request>& list)
{
    auto take = [&](char token) {
        SkipWs(src, pos);
        if (pos >= src.size() || src[pos] != token) return false;
        ++pos;
        SkipWs(src, pos);
        return true;
    };
    if (!take('[')) return false;
    if (take(']')) return true; // No topology yet; the host can still identify local displays.
    do
    {
        if (list.size() >= DisplayIdentify::kMaxTargets || !take('{')) return false;
        DisplayIdentify::Request entry{};
        uint32_t fields = 0u;
        do
        {
            auto key = ParseJsonString(src, pos);
            if (!key || !take(':')) return false;
            if (*key == "name" && !(fields & 8u))
            {
                auto name = ParseJsonString(src, pos);
                if (!name || !DisplayIdentify::ValidText(*name, 256u)) return false;
                entry.name = std::move(*name);
                fields |= 8u;
                continue;
            }
            auto value = ParseJsonUnsigned<uint32_t>(src, pos);
            if (!value) return false;
            if (*key == "monitor" && !(fields & 1u)) { entry.monitor = *value; fields |= 1u; }
            else if (*key == "screen" && !(fields & 2u)) { entry.screen = *value; fields |= 2u; }
            else if (*key == "number" && !(fields & 4u)) { entry.number = *value; fields |= 4u; }
            else return false;
        } while (take(','));
        if (!take('}') || fields != 15u || (!entry.monitor && !entry.screen)
            || !entry.number || entry.number > DisplayIdentify::kMaxTargets) return false;
        for (auto const& existing : list)
        {
            if (entry.number == existing.number || (entry.monitor && entry.monitor == existing.monitor)
                || (entry.screen && entry.screen == existing.screen)) return false;
        }
        list.push_back(std::move(entry));
    } while (take(','));
    return take(']');
}

} // namespace detail

// Ordinary commands remain limited to 4 KiB. Only an explicit identify batch can be larger.
inline std::optional<CommandJson> ParseCommandJson(std::string_view raw)
{
    if (raw.empty() || raw.size() > kMaxGpuiIdentifyJsonBytes)
    {
        return std::nullopt;
    }
    size_t pos = 0;
    detail::SkipWs(raw, pos);
    if (pos >= raw.size() || raw[pos] != '{')
    {
        return std::nullopt;
    }
    ++pos;
    detail::SkipWs(raw, pos);
    if (pos >= raw.size() || raw[pos] == '}')
    {
        return std::nullopt; // Missing required fields.
    }

    CommandJson cmd{};
    uint32_t seenMask = 0u;
    constexpr uint32_t kBitVersion = 1u << 0;
    constexpr uint32_t kBitSession = 1u << 1;
    constexpr uint32_t kBitGeneration = 1u << 2;
    constexpr uint32_t kBitKey = 1u << 3;
    constexpr uint32_t kBitRequest = 1u << 4;
    constexpr uint32_t kBitOp = 1u << 5;
    constexpr uint32_t kBitValue = 1u << 6;
    constexpr uint32_t kBitText = 1u << 7;
    constexpr uint32_t kBitText2 = 1u << 8;
    constexpr uint32_t kBitIdentify = 1u << 9;
    constexpr uint32_t kBitMoves = 1u << 10;
    constexpr uint32_t kAllRequired =
        kBitVersion | kBitSession | kBitGeneration | kBitKey | kBitRequest | kBitOp | kBitValue;

    while (true)
    {
        auto keyOpt = detail::ParseJsonString(raw, pos);
        if (!keyOpt)
        {
            return std::nullopt;
        }
        detail::SkipWs(raw, pos);
        if (pos >= raw.size() || raw[pos] != ':')
        {
            return std::nullopt;
        }
        ++pos;
        detail::SkipWs(raw, pos);

        const std::string& field = *keyOpt;
        if (field == "version")
        {
            if (seenMask & kBitVersion) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint32_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.version = *v;
            seenMask |= kBitVersion;
        }
        else if (field == "session")
        {
            if (seenMask & kBitSession) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint64_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.session = *v;
            seenMask |= kBitSession;
        }
        else if (field == "generation")
        {
            if (seenMask & kBitGeneration) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint32_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.generation = *v;
            seenMask |= kBitGeneration;
        }
        else if (field == "key")
        {
            if (seenMask & kBitKey) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint32_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.key = *v;
            seenMask |= kBitKey;
        }
        else if (field == "request")
        {
            if (seenMask & kBitRequest) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint64_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.request = *v;
            seenMask |= kBitRequest;
        }
        else if (field == "op")
        {
            if (seenMask & kBitOp) return std::nullopt;
            auto v = detail::ParseJsonString(raw, pos);
            if (!v || v->empty() || v->size() > kMaxCommandOpBytes) return std::nullopt;
            cmd.op = std::move(*v);
            seenMask |= kBitOp;
        }
        else if (field == "value")
        {
            if (seenMask & kBitValue) return std::nullopt;
            auto v = detail::ParseJsonUnsigned<uint32_t>(raw, pos);
            if (!v) return std::nullopt;
            cmd.value = *v;
            seenMask |= kBitValue;
        }
        else if (field == "text")
        {
            if (seenMask & kBitText) return std::nullopt;
            auto v = detail::ParseJsonString(raw, pos);
            if (!v || v->size() > kMaxGpuiCommandJsonBytes) return std::nullopt;
            cmd.text = std::move(*v);
            seenMask |= kBitText;
        }
        else if (field == "text2")
        {
            if (seenMask & kBitText2) return std::nullopt;
            auto v = detail::ParseJsonString(raw, pos);
            if (!v || v->size() > kMaxGpuiCommandJsonBytes) return std::nullopt;
            cmd.text2 = std::move(*v);
            seenMask |= kBitText2;
        }
        else if (field == "identify")
        {
            if ((seenMask & kBitIdentify) || !detail::ParseIdentifyList(raw, pos, cmd.identify))
                return std::nullopt;
            seenMask |= kBitIdentify;
        }
        else if (field == "moves")
        {
            if ((seenMask & kBitMoves) || !detail::ParseLayoutMovesList(raw, pos, cmd.moves))
                return std::nullopt;
            seenMask |= kBitMoves;
        }
        else
        {
            return std::nullopt;
        }

        detail::SkipWs(raw, pos);
        if (pos >= raw.size())
        {
            return std::nullopt;
        }
        if (raw[pos] == ',')
        {
            ++pos;
            detail::SkipWs(raw, pos);
            continue;
        }
        if (raw[pos] == '}')
        {
            ++pos;
            break;
        }
        return std::nullopt;
    }

    detail::SkipWs(raw, pos);
    if (pos != raw.size() || (seenMask & kAllRequired) != kAllRequired)
    {
        return std::nullopt;
    }
    if (cmd.identify.empty() && raw.size() > kMaxGpuiCommandJsonBytes) return std::nullopt;
    if ((seenMask & kBitIdentify) && (cmd.op != "layout.identify" || (seenMask & (kBitText | kBitText2 | kBitMoves))))
        return std::nullopt;
    if ((seenMask & kBitMoves) && (cmd.op != "layout.commit" || (seenMask & (kBitText | kBitText2 | kBitIdentify))))
        return std::nullopt;
    if (cmd.text.size() > kMaxGpuiCommandJsonBytes - cmd.text2.size())
    {
        return std::nullopt;
    }
    return cmd;
}

inline std::optional<std::string> BuildCommandJson(const CommandJson& cmd)
{
    if (cmd.op.empty() || cmd.op.size() > kMaxCommandOpBytes)
    {
        return std::nullopt;
    }
    if (cmd.text.size() > kMaxGpuiCommandJsonBytes ||
        cmd.text2.size() > kMaxGpuiCommandJsonBytes ||
        cmd.text.size() > kMaxGpuiCommandJsonBytes - cmd.text2.size())
    {
        return std::nullopt;
    }
    if (!cmd.moves.empty())
    {
        if (cmd.moves.size() > kMaxLayoutCommitMoves ||
            cmd.op != "layout.commit" ||
            !cmd.identify.empty() ||
            !cmd.text.empty() ||
            !cmd.text2.empty())
        {
            return std::nullopt;
        }
    }
    JsonWriter w;
    w.Reserve(256u + cmd.op.size() + cmd.text.size() + cmd.text2.size() + cmd.moves.size() * 48u);
    w.BeginObject();
    w.KeyUint("version", cmd.version);
    w.KeyUint("session", cmd.session);
    w.KeyUint("generation", cmd.generation);
    w.KeyUint("key", cmd.key);
    w.KeyUint("request", cmd.request);
    w.KeyString("op", cmd.op);
    w.KeyUint("value", cmd.value);
    if (!cmd.text.empty())
    {
        w.KeyString("text", cmd.text);
    }
    if (!cmd.text2.empty())
    {
        w.KeyString("text2", cmd.text2);
    }
    if (!cmd.identify.empty())
    {
        w.Key("identify");
        w.BeginArray();
        for (auto const& entry : cmd.identify)
        {
            w.BeginObject();
            w.KeyUint("monitor", entry.monitor);
            w.KeyUint("screen", entry.screen);
            w.KeyUint("number", entry.number);
            w.KeyString("name", entry.name);
            w.EndObject();
        }
        w.EndArray();
    }
    if (!cmd.moves.empty())
    {
        w.Key("moves");
        w.BeginArray();
        for (auto const& entry : cmd.moves)
        {
            w.BeginObject();
            w.KeyUint("id", entry.id);
            w.KeyInt("x", entry.x);
            w.KeyInt("y", entry.y);
            w.EndObject();
        }
        w.EndArray();
    }
    w.EndObject();
    std::string json = w.Take();
    if (cmd.identify.empty() ? (json.size() > kMaxGpuiCommandJsonBytes || (!cmd.moves.empty() && !ParseCommandJson(json)))
                             : !ParseCommandJson(json))
    {
        return std::nullopt;
    }
    return json;
}

inline std::optional<std::string> AppendTextFieldsToCommandJson(
    std::string_view rawCommandJson,
    std::string_view text,
    std::string_view text2 = {})
{
    auto parsed = ParseCommandJson(rawCommandJson);
    if (!parsed)
    {
        return std::nullopt;
    }
    parsed->text.assign(text);
    parsed->text2.assign(text2);
    return BuildCommandJson(*parsed);
}

enum class EnvelopeStatus : uint8_t
{
    Ok = 0,
    Denied = 1,
    Stale = 2,
};

struct EnvelopeCheck
{
    EnvelopeStatus status{ EnvelopeStatus::Denied };
    const char* resultText{ "denied" };
};

inline EnvelopeCheck ValidateCommandEnvelope(
    const CommandJson& cmd,
    uint64_t expectedSession,
    uint32_t currentGeneration,
    uint64_t lastRequestId) noexcept
{
    constexpr uint64_t kMaxSessionId = (std::numeric_limits<uint32_t>::max)();
    if (cmd.version != kProtocolVersion)
    {
        return { EnvelopeStatus::Denied, "denied" };
    }
    if (expectedSession == 0u || expectedSession > kMaxSessionId ||
        cmd.session > kMaxSessionId || cmd.session != expectedSession)
    {
        return { EnvelopeStatus::Denied, "denied" };
    }
    if (cmd.request == 0u || cmd.request <= lastRequestId)
    {
        return { EnvelopeStatus::Denied, "denied" };
    }
    if (currentGeneration == 0u || cmd.generation != currentGeneration)
    {
        return { EnvelopeStatus::Stale, "stale" };
    }
    return { EnvelopeStatus::Ok, "ok" };
}

// Monotonically allocates non-zero stable uint32_t IDs across snapshots for Screen/Track/Tile/Choice keys.
class StableIdTable
{
public:
    uint32_t Intern(std::string_view stableKey)
    {
        if (stableKey.empty())
        {
            return 0u;
        }
        std::string keyStr(stableKey);
        auto it = keyToId_.find(keyStr);
        if (it != keyToId_.end())
        {
            return it->second;
        }
        if (nextId_ == 0u)
        {
            return 0u; // Exhausted 32-bit space (practically impossible).
        }
        uint32_t const id = nextId_++;
        keyToId_.emplace(keyStr, id);
        idToKey_.emplace(id, std::move(keyStr));
        return id;
    }

    uint32_t FindId(std::string_view stableKey) const
    {
        auto it = keyToId_.find(std::string(stableKey));
        return it == keyToId_.end() ? 0u : it->second;
    }

    std::optional<std::string_view> FindKey(uint32_t id) const
    {
        if (id == 0u)
        {
            return std::nullopt;
        }
        auto it = idToKey_.find(id);
        if (it == idToKey_.end())
        {
            return std::nullopt;
        }
        return std::string_view(it->second);
    }

    size_t Size() const noexcept { return keyToId_.size(); }

    void Clear()
    {
        keyToId_.clear();
        idToKey_.clear();
        nextId_ = 1u;
    }

private:
    uint32_t nextId_{ 1u };
    std::unordered_map<std::string, uint32_t> keyToId_;
    std::unordered_map<uint32_t, std::string> idToKey_;
};

} // namespace MiDisplay::GpuiIpc
