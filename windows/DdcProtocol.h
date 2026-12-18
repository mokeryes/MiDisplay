#pragma once

// 纯 C++20 DDC/CI MCCS 协议、Capabilities 解析、EDID 厂商端口预设、
// 50ms 写合并状态机、静音回退状态机与外接屏配置 JSON 序列化。
// 零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC v143) 直接编译和单测。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace DdcProtocol
{
    // MCCS VCP 功能码常量
    inline constexpr uint8_t kVcpBrightness = 0x10;
    inline constexpr uint8_t kVcpContrast = 0x12;
    inline constexpr uint8_t kVcpInputSource = 0x60;
    inline constexpr uint8_t kVcpSpeakerVolume = 0x62;
    inline constexpr uint8_t kVcpAudioMute = 0x8D;
    inline constexpr uint8_t kVcpLgInputSource = 0xF4;

    // MCCS 2.2 VCP 0x8D Audio Mute 语义值
    inline constexpr uint32_t kVcpMuteOn = 1;
    inline constexpr uint32_t kVcpMuteOff = 2;

    // 同一物理显示器相邻两次 VCP 写入之间的最小节拍间隔（毫秒），防止压垮 DDC/I2C 总线
    inline constexpr uint64_t kDefaultMinWriteSpacingMs = 50;

    namespace Detail
    {
        inline char ToAsciiUpper(char ch) noexcept
        {
            return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
        }

        inline wchar_t ToWideAsciiUpper(wchar_t ch) noexcept
        {
            return (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
        }

        inline bool IsAsciiSpace(char ch) noexcept
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        }

        inline int HexDigitValue(char ch) noexcept
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            return -1;
        }

        inline std::optional<uint8_t> ParseHexByteToken(std::string_view token) noexcept
        {
            if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
            {
                token.remove_prefix(2);
            }
            if (token.empty() || token.size() > 2) return std::nullopt;

            uint32_t value = 0;
            for (char ch : token)
            {
                int digit = HexDigitValue(ch);
                if (digit < 0) return std::nullopt;
                value = (value << 4) | static_cast<uint32_t>(digit);
            }
            return static_cast<uint8_t>(value & 0xFFu);
        }

        inline std::optional<uint16_t> ParseHexWordToken(std::string_view token) noexcept
        {
            if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
            {
                token.remove_prefix(2);
            }
            if (token.empty() || token.size() > 4) return std::nullopt;

            uint32_t value = 0;
            for (char ch : token)
            {
                int digit = HexDigitValue(ch);
                if (digit < 0) return std::nullopt;
                value = (value << 4) | static_cast<uint32_t>(digit);
            }
            if (value > 0xFFFFu) return std::nullopt;
            return static_cast<uint16_t>(value);
        }

        inline std::string_view TrimAscii(std::string_view text) noexcept
        {
            size_t begin = 0;
            size_t end = text.size();
            while (begin < end && IsAsciiSpace(text[begin])) ++begin;
            while (end > begin && IsAsciiSpace(text[end - 1])) --end;
            return text.substr(begin, end - begin);
        }

        // 与 macOS DdcCustomInputPort.parseCode 100% 一致：
        // - "0x"/"0X" 前缀 -> 十六进制（1..4 位，0..65535）
        // - 不带前缀但包含 A-F/a-f -> 十六进制（1..4 位，兼容 "0f" / "1B" / "0F01"）
        // - 纯十进制数字 -> 十进制（如 "27" -> 27 == 0x1B）
        inline std::optional<uint16_t> ParseFlexibleU16Token(std::string_view raw) noexcept
        {
            std::string_view token = TrimAscii(raw);
            if (token.empty()) return std::nullopt;

            if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
            {
                return ParseHexWordToken(token);
            }

            bool hasHexLetter = false;
            for (char ch : token)
            {
                if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f'))
                {
                    hasHexLetter = true;
                }
                else if (ch < '0' || ch > '9')
                {
                    return std::nullopt;
                }
            }

            if (hasHexLetter)
            {
                return ParseHexWordToken(token);
            }

            uint32_t decValue = 0;
            for (char ch : token)
            {
                decValue = decValue * 10u + static_cast<uint32_t>(ch - '0');
                if (decValue > 0xFFFFu) return std::nullopt;
            }
            return static_cast<uint16_t>(decValue);
        }

        inline std::wstring Utf8ToWideAsciiFallback(std::string_view utf8)
        {
            std::wstring out;
            out.reserve(utf8.size());
            size_t i = 0;
            size_t const n = utf8.size();
            while (i < n)
            {
                uint8_t c = static_cast<uint8_t>(utf8[i]);
                if (c < 0x80u)
                {
                    out.push_back(static_cast<wchar_t>(c));
                    ++i;
                    continue;
                }
                uint32_t cp = 0xFFFDu;
                size_t len = 1;
                if ((c & 0xE0u) == 0xC0u && i + 1 < n)
                {
                    uint8_t c1 = static_cast<uint8_t>(utf8[i + 1]);
                    if ((c1 & 0xC0u) == 0x80u)
                    {
                        cp = ((c & 0x1Fu) << 6) | (c1 & 0x3Fu);
                        len = 2;
                    }
                }
                else if ((c & 0xF0u) == 0xE0u && i + 2 < n)
                {
                    uint8_t c1 = static_cast<uint8_t>(utf8[i + 1]);
                    uint8_t c2 = static_cast<uint8_t>(utf8[i + 2]);
                    if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u)
                    {
                        cp = ((c & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
                        len = 3;
                    }
                }
                else if ((c & 0xF8u) == 0xF0u && i + 3 < n)
                {
                    uint8_t c1 = static_cast<uint8_t>(utf8[i + 1]);
                    uint8_t c2 = static_cast<uint8_t>(utf8[i + 2]);
                    uint8_t c3 = static_cast<uint8_t>(utf8[i + 3]);
                    if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u)
                    {
                        cp = ((c & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
                        len = 4;
                    }
                }
                if constexpr (sizeof(wchar_t) == 2)
                {
                    if (cp <= 0xFFFFu)
                    {
                        out.push_back(static_cast<wchar_t>(cp));
                    }
                    else
                    {
                        uint32_t v = cp - 0x10000u;
                        out.push_back(static_cast<wchar_t>(0xD800u + (v >> 10)));
                        out.push_back(static_cast<wchar_t>(0xDC00u + (v & 0x3FFu)));
                    }
                }
                else
                {
                    out.push_back(static_cast<wchar_t>(cp));
                }
                i += len;
            }
            return out;
        }

        inline std::string FormatHexByte(uint16_t code)
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out = "0x";
            if (code > 0xFFu)
            {
                out.push_back(kHex[(code >> 12) & 0x0Fu]);
                out.push_back(kHex[(code >> 8) & 0x0Fu]);
            }
            out.push_back(kHex[(code >> 4) & 0x0Fu]);
            out.push_back(kHex[code & 0x0Fu]);
            return out;
        }

        inline std::wstring FormatHexByteWide(uint16_t code)
        {
            static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
            std::wstring out = L"0x";
            if (code > 0xFFu)
            {
                out.push_back(kHex[(code >> 12) & 0x0Fu]);
                out.push_back(kHex[(code >> 8) & 0x0Fu]);
            }
            out.push_back(kHex[(code >> 4) & 0x0Fu]);
            out.push_back(kHex[code & 0x0Fu]);
            return out;
        }

        inline std::string FormatHexWord(uint16_t code)
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out = "0x";
            out.push_back(kHex[(code >> 12) & 0x0Fu]);
            out.push_back(kHex[(code >> 8) & 0x0Fu]);
            out.push_back(kHex[(code >> 4) & 0x0Fu]);
            out.push_back(kHex[code & 0x0Fu]);
            return out;
        }

        inline std::wstring FormatHexWordWide(uint16_t code)
        {
            static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
            std::wstring out = L"0x";
            out.push_back(kHex[(code >> 12) & 0x0Fu]);
            out.push_back(kHex[(code >> 8) & 0x0Fu]);
            out.push_back(kHex[(code >> 4) & 0x0Fu]);
            out.push_back(kHex[code & 0x0Fu]);
            return out;
        }

        inline std::string EscapeJson(std::string_view input)
        {
            std::string out;
            out.reserve(input.size() + 8);
            for (unsigned char c : input)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20u)
                    {
                        static constexpr char kHex[] = "0123456789abcdef";
                        out += "\\u00";
                        out.push_back(kHex[(c >> 4) & 0x0Fu]);
                        out.push_back(kHex[c & 0x0Fu]);
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
                }
            }
            return out;
        }

        struct JsonCursor
        {
            std::string_view text;
            size_t pos{ 0 };

            void SkipWs() noexcept
            {
                while (pos < text.size() && IsAsciiSpace(text[pos])) ++pos;
            }

            bool Consume(char expected) noexcept
            {
                SkipWs();
                if (pos < text.size() && text[pos] == expected)
                {
                    ++pos;
                    return true;
                }
                return false;
            }

            std::optional<std::string> ParseString()
            {
                SkipWs();
                if (pos >= text.size() || text[pos] != '"') return std::nullopt;
                ++pos;
                std::string out;
                while (pos < text.size())
                {
                    char ch = text[pos++];
                    if (ch == '"') return out;
                    if (ch != '\\')
                    {
                        out.push_back(ch);
                        continue;
                    }
                    if (pos >= text.size()) return std::nullopt;
                    char esc = text[pos++];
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
                        if (pos + 4 > text.size()) return std::nullopt;
                        uint32_t cp = 0;
                        for (int k = 0; k < 4; ++k)
                        {
                            int d = HexDigitValue(text[pos++]);
                            if (d < 0) return std::nullopt;
                            cp = (cp << 4) | static_cast<uint32_t>(d);
                        }
                        if (cp < 0x80u)
                        {
                            out.push_back(static_cast<char>(cp));
                        }
                        else if (cp < 0x800u)
                        {
                            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        }
                        else
                        {
                            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        }
                        break;
                    }
                    default:
                        return std::nullopt;
                    }
                }
                return std::nullopt;
            }

            std::optional<int64_t> ParseInt() noexcept
            {
                SkipWs();
                if (pos >= text.size()) return std::nullopt;
                bool neg = false;
                if (text[pos] == '-')
                {
                    neg = true;
                    ++pos;
                }
                if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return std::nullopt;
                int64_t val = 0;
                while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
                {
                    val = val * 10 + (text[pos] - '0');
                    ++pos;
                }
                return neg ? -val : val;
            }

            std::optional<bool> ParseBool() noexcept
            {
                SkipWs();
                if (text.substr(pos, 4) == "true")
                {
                    pos += 4;
                    return true;
                }
                if (text.substr(pos, 5) == "false")
                {
                    pos += 5;
                    return false;
                }
                return std::nullopt;
            }

            bool SkipNull() noexcept
            {
                SkipWs();
                if (text.substr(pos, 4) == "null")
                {
                    pos += 4;
                    return true;
                }
                return false;
            }

            bool SkipValue()
            {
                SkipWs();
                if (pos >= text.size()) return false;
                char c = text[pos];
                if (c == '"') return ParseString().has_value();
                if (c == 't' || c == 'f') return ParseBool().has_value();
                if (c == 'n') return SkipNull();
                if (c == '-' || (c >= '0' && c <= '9'))
                {
                    if (!ParseInt().has_value()) return false;
                    if (pos < text.size() && text[pos] == '.')
                    {
                        ++pos;
                        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
                    }
                    return true;
                }
                if (c == '[')
                {
                    ++pos;
                    if (Consume(']')) return true;
                    while (true)
                    {
                        if (!SkipValue()) return false;
                        if (Consume(']')) return true;
                        if (!Consume(',')) return false;
                    }
                }
                if (c == '{')
                {
                    ++pos;
                    if (Consume('}')) return true;
                    while (true)
                    {
                        if (!ParseString().has_value()) return false;
                        if (!Consume(':')) return false;
                        if (!SkipValue()) return false;
                        if (Consume('}')) return true;
                        if (!Consume(',')) return false;
                    }
                }
                return false;
            }
        };
    } // namespace Detail

    // MARK: - 1. MCCS VCP 值归一化 (0..100 <-> 0..maxValue)

    // 将显示器返回的原始 VCP 值（如 max=100/255/60）等比例归一化为 0..100 百分比；保护 maxValue == 0。
    inline int NormalizeVcpToPercent(uint32_t rawValue, uint32_t maxValue) noexcept
    {
        if (maxValue == 0) return 0;
        uint32_t clamped = std::min(rawValue, maxValue);
        double scaled = (static_cast<double>(clamped) * 100.0) / static_cast<double>(maxValue);
        return std::clamp(static_cast<int>(std::lround(scaled)), 0, 100);
    }

    // 将 0..100 百分比等比例反归一化为显示器 VCP 目标值 (0..maxValue)；保护 maxValue == 0。
    inline uint32_t DenormalizePercentToVcp(int percent, uint32_t maxValue) noexcept
    {
        if (maxValue == 0) return 0;
        int clamped = std::clamp(percent, 0, 100);
        double scaled = (static_cast<double>(clamped) * static_cast<double>(maxValue)) / 100.0;
        long rounded = std::lround(scaled);
        if (rounded < 0) return 0;
        uint32_t result = static_cast<uint32_t>(rounded);
        return std::min(result, maxValue);
    }

    // MARK: - 2. Blind-Write 本地缓存状态（兼容只写固件 / GetVCP 失败）

    struct VcpFeatureCache
    {
        bool supported{ false };
        bool readSupported{ false };
        bool writeOnlyBlindFallback{ false };
        uint32_t maxValue{ 100 };
        int cachedPercent{ 50 };
        bool hasValue{ false };
        int consecutiveWriteFailures{ 0 };

        void RecordReadSuccess(uint32_t currentVal, uint32_t maxVal) noexcept
        {
            uint32_t safeMax = maxVal > 0 ? maxVal : 100u;
            supported = true;
            readSupported = true;
            writeOnlyBlindFallback = false;
            maxValue = safeMax;
            cachedPercent = NormalizeVcpToPercent(currentVal, safeMax);
            hasValue = true;
            consecutiveWriteFailures = 0;
        }

        // 读接口失败/超时：不立即彻底封死，保留 writeOnlyBlindFallback 通道供盲写验证
        void RecordReadFailure(bool declaredInCapabilities = false, std::optional<int> seedPercent = std::nullopt) noexcept
        {
            readSupported = false;
            if (seedPercent.has_value())
            {
                cachedPercent = std::clamp(*seedPercent, 0, 100);
                hasValue = true;
            }
            if (declaredInCapabilities)
            {
                supported = true;
                writeOnlyBlindFallback = true;
                if (maxValue == 0) maxValue = 100;
                if (!hasValue)
                {
                    cachedPercent = 50;
                    hasValue = true;
                }
            }
        }

        // SetVCPFeature 成功：即使 GetVCP 曾失败（只写固件），也自动激活盲写本地缓存模式
        void RecordWriteSuccess(int targetPercent) noexcept
        {
            supported = true;
            if (!readSupported)
            {
                writeOnlyBlindFallback = true;
            }
            if (maxValue == 0) maxValue = 100;
            cachedPercent = std::clamp(targetPercent, 0, 100);
            hasValue = true;
            consecutiveWriteFailures = 0;
        }

        void RecordWriteFailure() noexcept
        {
            ++consecutiveWriteFailures;
        }

        bool operator==(VcpFeatureCache const&) const = default;
    };

    // MARK: - 3. 音频静音状态机（0x8D 硬件静音 + 软件 Volume=0 缓存回退）

    struct AudioMuteState
    {
        bool supportsVcpMute{ false };
        bool muted{ false };
        int volumePercent{ 50 };
        int restoreVolumePercent{ 50 };

        bool operator==(AudioMuteState const&) const = default;
    };

    struct MuteWriteCommand
    {
        uint8_t vcpCode{ kVcpAudioMute };
        uint32_t rawValue{ kVcpMuteOff };
        bool resultingMuted{ false };
        int resultingVolumePercent{ 50 };
    };

    inline MuteWriteCommand ComputeToggleMute(AudioMuteState& state, uint32_t volumeMaxValue) noexcept
    {
        uint32_t safeMax = volumeMaxValue > 0 ? volumeMaxValue : 100u;
        MuteWriteCommand cmd{};

        if (state.supportsVcpMute)
        {
            state.muted = !state.muted;
            cmd.vcpCode = kVcpAudioMute;
            cmd.rawValue = state.muted ? kVcpMuteOn : kVcpMuteOff;
            cmd.resultingMuted = state.muted;
            cmd.resultingVolumePercent = state.volumePercent;
            return cmd;
        }

        // 不支持 VCP 0x8D 时走软件音量归零缓存回退
        if (!state.muted && state.volumePercent > 0)
        {
            state.restoreVolumePercent = std::clamp(state.volumePercent, 1, 100);
            state.muted = true;
            state.volumePercent = 0;
            cmd.vcpCode = kVcpSpeakerVolume;
            cmd.rawValue = 0;
            cmd.resultingMuted = true;
            cmd.resultingVolumePercent = 0;
            return cmd;
        }

        int restored = std::clamp(state.restoreVolumePercent > 0 ? state.restoreVolumePercent : 20, 1, 100);
        state.muted = false;
        state.volumePercent = restored;
        cmd.vcpCode = kVcpSpeakerVolume;
        cmd.rawValue = std::max<uint32_t>(1u, DenormalizePercentToVcp(restored, safeMax));
        cmd.resultingMuted = false;
        cmd.resultingVolumePercent = restored;
        return cmd;
    }

    inline void ApplyVolumePercentToMuteState(AudioMuteState& state, int targetPercent) noexcept
    {
        int clamped = std::clamp(targetPercent, 0, 100);
        state.volumePercent = clamped;
        if (clamped > 0)
        {
            state.muted = false;
            state.restoreVolumePercent = clamped;
        }
        else if (!state.supportsVcpMute)
        {
            state.muted = true;
        }
    }

    // MARK: - 4. MCCS Capabilities 字符串解析（vcp(...) 与 60(...)）

    struct ParsedCapabilities
    {
        std::vector<uint8_t> supportedVcpCodes;
        std::vector<uint8_t> inputSourceCodes;     // 来自 vcp(... 60(0F 11 12) ...)（<= 0xFF 兼容列表）
        std::vector<uint8_t> muteValues;           // 来自 vcp(... 8D(01 02) ...)
        std::vector<uint16_t> inputSourceCodes16;  // 来自 vcp(... 60(...) ...)（完整 16-bit 列表）

        bool SupportsVcp(uint8_t code) const noexcept
        {
            return std::find(supportedVcpCodes.begin(), supportedVcpCodes.end(), code) != supportedVcpCodes.end();
        }

        bool SupportsContrast() const noexcept
        {
            return SupportsVcp(kVcpContrast);
        }
    };

    inline ParsedCapabilities ParseCapabilities(std::string_view caps)
    {
        ParsedCapabilities result;
        if (caps.empty()) return result;

        // 定位顶层或嵌套中的 `vcp(`（大小写不敏感，且前面不可紧跟字母数字）
        size_t const n = caps.size();
        size_t vcpBodyStart = std::string_view::npos;
        for (size_t i = 0; i + 4 <= n; ++i)
        {
            if (Detail::ToAsciiUpper(caps[i]) == 'V'
                && Detail::ToAsciiUpper(caps[i + 1]) == 'C'
                && Detail::ToAsciiUpper(caps[i + 2]) == 'P'
                && caps[i + 3] == '(')
            {
                if (i == 0 || !((caps[i - 1] >= 'A' && caps[i - 1] <= 'Z')
                    || (caps[i - 1] >= 'a' && caps[i - 1] <= 'z')
                    || (caps[i - 1] >= '0' && caps[i - 1] <= '9')))
                {
                    vcpBodyStart = i + 4;
                    break;
                }
            }
        }
        if (vcpBodyStart == std::string_view::npos) return result;

        std::unordered_set<uint8_t> seenVcp;
        std::unordered_set<uint8_t> seenInputs8;
        std::unordered_set<uint16_t> seenInputs16;
        std::unordered_set<uint8_t> seenMute;

        size_t pos = vcpBodyStart;
        auto skipSpaces = [&]() {
            while (pos < n && Detail::IsAsciiSpace(caps[pos])) ++pos;
        };

        auto parseSubList = [&](std::vector<uint8_t>& out, std::unordered_set<uint8_t>& seen) {
            // 调用前 caps[pos] == '('
            ++pos;
            int depth = 1;
            while (pos < n && depth > 0)
            {
                skipSpaces();
                if (pos >= n) break;
                char c = caps[pos];
                if (c == '(')
                {
                    ++depth;
                    ++pos;
                    continue;
                }
                if (c == ')')
                {
                    --depth;
                    ++pos;
                    continue;
                }
                size_t tokStart = pos;
                while (pos < n && !Detail::IsAsciiSpace(caps[pos]) && caps[pos] != '(' && caps[pos] != ')')
                {
                    ++pos;
                }
                if (depth == 1)
                {
                    if (auto byteVal = Detail::ParseHexByteToken(caps.substr(tokStart, pos - tokStart)))
                    {
                        if (seen.insert(*byteVal).second)
                        {
                            out.push_back(*byteVal);
                        }
                    }
                }
            }
        };

        auto parseInputSubList = [&]() {
            // 调用前 caps[pos] == '('；支持 8-bit (0F) 与 16-bit (0F01) 输入码
            ++pos;
            int depth = 1;
            while (pos < n && depth > 0)
            {
                skipSpaces();
                if (pos >= n) break;
                char c = caps[pos];
                if (c == '(')
                {
                    ++depth;
                    ++pos;
                    continue;
                }
                if (c == ')')
                {
                    --depth;
                    ++pos;
                    continue;
                }
                size_t tokStart = pos;
                while (pos < n && !Detail::IsAsciiSpace(caps[pos]) && caps[pos] != '(' && caps[pos] != ')')
                {
                    ++pos;
                }
                if (depth == 1)
                {
                    if (auto wordVal = Detail::ParseHexWordToken(caps.substr(tokStart, pos - tokStart)))
                    {
                        if (seenInputs16.insert(*wordVal).second)
                        {
                            result.inputSourceCodes16.push_back(*wordVal);
                        }
                        if (*wordVal <= 0xFFu)
                        {
                            uint8_t byteVal = static_cast<uint8_t>(*wordVal);
                            if (seenInputs8.insert(byteVal).second)
                            {
                                result.inputSourceCodes.push_back(byteVal);
                            }
                        }
                    }
                }
            }
        };

        auto skipSubList = [&]() {
            ++pos;
            int depth = 1;
            while (pos < n && depth > 0)
            {
                if (caps[pos] == '(') ++depth;
                else if (caps[pos] == ')') --depth;
                ++pos;
            }
        };

        while (pos < n)
        {
            skipSpaces();
            if (pos >= n || caps[pos] == ')') break;
            if (caps[pos] == '(')
            {
                skipSubList();
                continue;
            }

            size_t tokStart = pos;
            while (pos < n && !Detail::IsAsciiSpace(caps[pos]) && caps[pos] != '(' && caps[pos] != ')')
            {
                ++pos;
            }
            std::string_view token = caps.substr(tokStart, pos - tokStart);
            auto vcpCode = Detail::ParseHexByteToken(token);
            if (vcpCode.has_value() && seenVcp.insert(*vcpCode).second)
            {
                result.supportedVcpCodes.push_back(*vcpCode);
            }

            skipSpaces();
            if (pos < n && caps[pos] == '(')
            {
                if (vcpCode.has_value() && *vcpCode == kVcpInputSource)
                {
                    parseInputSubList();
                }
                else if (vcpCode.has_value() && *vcpCode == kVcpAudioMute)
                {
                    parseSubList(result.muteValues, seenMute);
                }
                else
                {
                    skipSubList();
                }
            }
        }

        return result;
    }

    inline std::vector<uint8_t> ParseCapabilitiesInputCodes(std::string_view caps)
    {
        return ParseCapabilities(caps).inputSourceCodes;
    }

    // MARK: - 5. 16-bit / 0xF4 专有切源二元组、EDID 厂商端口预设目录 + 用户自定义端口 + 本机端口锚定

    inline constexpr bool IsValidInputPortValue(uint16_t value) noexcept
    {
        return value != 0x0000u && value != 0x00FFu && value != 0xFFFFu;
    }

    // 16-bit / 专有 VCP 切源二元组（支持标准 0x60、LG 0xF4 专有切源、0xD0 USB-C 及 Dell/ASUS 16-bit 高位码）
    struct DdcInputPortSpec
    {
        uint8_t vcpOpcode{ kVcpInputSource };
        uint16_t value{ 0 };

        bool IsValid() const noexcept
        {
            return vcpOpcode != 0x00u && IsValidInputPortValue(value);
        }

        bool IsStandardInputSource() const noexcept
        {
            return vcpOpcode == kVcpInputSource;
        }

        uint32_t Key() const noexcept
        {
            return (static_cast<uint32_t>(vcpOpcode) << 16) | static_cast<uint32_t>(value);
        }

        std::string FormatCodeString() const
        {
            if (vcpOpcode == kVcpInputSource)
            {
                return Detail::FormatHexByte(value);
            }
            return Detail::FormatHexByte(vcpOpcode) + ":" + Detail::FormatHexByte(value);
        }

        std::wstring FormatCodeWide() const
        {
            if (vcpOpcode == kVcpInputSource)
            {
                return Detail::FormatHexByteWide(value);
            }
            return Detail::FormatHexByteWide(vcpOpcode) + L":" + Detail::FormatHexByteWide(value);
        }

        static constexpr DdcInputPortSpec Standard(uint16_t inputValue) noexcept
        {
            return DdcInputPortSpec{ kVcpInputSource, inputValue };
        }

        static constexpr DdcInputPortSpec Proprietary(uint8_t opcode, uint16_t inputValue) noexcept
        {
            return DdcInputPortSpec{ opcode, inputValue };
        }

        bool operator==(DdcInputPortSpec const&) const = default;
    };

    struct CustomInputPort
    {
        uint16_t code{ 0 };
        std::string labelUtf8;
        uint8_t vcpOpcode{ kVcpInputSource };

        DdcInputPortSpec Spec() const noexcept
        {
            return DdcInputPortSpec{ vcpOpcode, code };
        }

        static CustomInputPort FromSpec(DdcInputPortSpec spec, std::string label)
        {
            return CustomInputPort{ spec.value, std::move(label), spec.vcpOpcode };
        }

        bool operator==(CustomInputPort const&) const = default;
    };

    struct InputPortOption
    {
        uint16_t code{ 0 };
        std::wstring label;
        bool isCustom{ false };
        bool isLocalAnchored{ false };
        uint8_t vcpOpcode{ kVcpInputSource };

        DdcInputPortSpec Spec() const noexcept
        {
            return DdcInputPortSpec{ vcpOpcode, code };
        }

        bool operator==(InputPortOption const&) const = default;
    };

    // 从 7 位 EDID 硬件 ID（如 DELA1B2 / GSM5B9F / XMI27B2）提取 3 位 PnP 厂商码
    inline std::wstring ExtractEdidVendorCode(std::wstring_view edidHardwareId)
    {
        if (edidHardwareId.size() < 3) return {};
        std::wstring out;
        out.reserve(3);
        for (size_t i = 0; i < 3; ++i)
        {
            wchar_t ch = Detail::ToWideAsciiUpper(edidHardwareId[i]);
            if (ch < L'A' || ch > L'Z') return {};
            out.push_back(ch);
        }
        return out;
    }

    inline std::wstring StandardMccsInputLabel(uint16_t code, std::wstring_view vendorCode = {})
    {
        std::wstring vendor = ExtractEdidVendorCode(vendorCode);
        if (vendor == L"GSM" || vendor == L"LGD")
        {
            if (code == 0xD0u || code == 0xD1u) return L"USB-C";
        }
        if (vendor == L"BNQ")
        {
            if (code == 0x19u) return L"USB-C";
        }

        switch (code)
        {
        case 0x01u: return L"VGA 1";
        case 0x02u: return L"VGA 2";
        case 0x03u: return L"DVI 1";
        case 0x04u: return L"DVI 2";
        case 0x0Fu: return L"DP 1";
        case 0x10u: return L"DP 2";
        case 0x11u: return L"HDMI 1";
        case 0x12u: return L"HDMI 2";
        case 0x13u: return L"HDMI 3";
        case 0x14u: return L"HDMI 4";
        case 0x19u: return (vendor == L"GSM" || vendor == L"LGD") ? L"USB-C" : L"USB-C / DP";
        case 0x1Au: return L"USB-C 2";
        case 0x1Bu: return L"USB-C";
        case 0x1Cu: return L"USB-C 2";
        default:
            return L"\u8F93\u5165 " + Detail::FormatHexByteWide(code); // 输入 0xXX / 0xXXXX
        }
    }

    inline std::wstring StandardMccsInputLabel(DdcInputPortSpec spec, std::wstring_view vendorCode = {})
    {
        if (spec.vcpOpcode == kVcpInputSource)
        {
            return StandardMccsInputLabel(spec.value, vendorCode);
        }
        if (spec.vcpOpcode == kVcpLgInputSource)
        {
            switch (spec.value)
            {
            case 0x0090u: return L"HDMI 1 (LG 0xF4)";
            case 0x0091u: return L"HDMI 2 (LG 0xF4)";
            case 0x00D0u: return L"DP 1 (LG 0xF4)";
            case 0x00D1u: return L"DP 2 (LG 0xF4)";
            case 0x00C0u: return L"USB-C (LG 0xF4)";
            default: break;
            }
        }
        return L"\u8F93\u5165 " + spec.FormatCodeWide();
    }

    // 按 EDID 厂商码提供常用默认输入端口目录（Dell, LG, ASUS, AOC, BenQ, Samsung, Xiaomi/Redmi 等）
    inline std::vector<InputPortOption> VendorPresetInputPorts(std::wstring_view edidHardwareId)
    {
        std::wstring vendor = ExtractEdidVendorCode(edidHardwareId);

        auto makePorts = [&](std::initializer_list<uint16_t> codes) {
            std::vector<InputPortOption> ports;
            ports.reserve(codes.size());
            for (uint16_t c : codes)
            {
                ports.push_back(InputPortOption{ c, StandardMccsInputLabel(c, vendor), false, false, kVcpInputSource });
            }
            return ports;
        };

        if (vendor == L"DEL") // Dell
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
        }
        if (vendor == L"GSM" || vendor == L"LGD") // LG
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu, 0xD0u });
        }
        if (vendor == L"ACI" || vendor == L"AUS" || vendor == L"ANC") // ASUS
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
        }
        if (vendor == L"AOC") // AOC
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u });
        }
        if (vendor == L"BNQ") // BenQ
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
        }
        if (vendor == L"SAM") // Samsung
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
        }
        if (vendor == L"XMI") // Xiaomi / Redmi
        {
            return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
        }

        // 通用标准 MCCS 端口兜底
        return makePorts({ 0x0Fu, 0x10u, 0x11u, 0x12u, 0x1Bu });
    }

    // 从 GetVCPFeatureAndVCPFeatureReply(0x60) 锚定本机当前驱动端口（旧版 8-bit 兼容重载）
    inline bool AnchorLocalInputCode(std::optional<uint8_t>& anchored, uint32_t vcp60RawValue) noexcept
    {
        uint8_t code = static_cast<uint8_t>(vcp60RawValue & 0xFFu);
        if (code == 0x00u || code == 0xFFu)
        {
            return false;
        }
        anchored = code;
        return true;
    }

    // 从 GetVCPFeatureAndVCPFeatureReply(0x60) 锚定本机当前驱动端口（16-bit 完整重载 + Capabilities 优先对齐）
    inline bool AnchorLocalInputCode(
        std::optional<uint16_t>& anchored,
        uint32_t vcp60RawValue,
        std::vector<uint16_t> const& capabilitiesCodes16 = {}) noexcept
    {
        uint16_t raw16 = static_cast<uint16_t>(vcp60RawValue & 0xFFFFu);
        if (!IsValidInputPortValue(raw16))
        {
            return false;
        }
        uint16_t low8 = static_cast<uint16_t>(raw16 & 0xFFu);
        if (!capabilitiesCodes16.empty())
        {
            if (std::find(capabilitiesCodes16.begin(), capabilitiesCodes16.end(), raw16) != capabilitiesCodes16.end())
            {
                anchored = raw16;
                return true;
            }
            if (low8 != 0 && std::find(capabilitiesCodes16.begin(), capabilitiesCodes16.end(), low8) != capabilitiesCodes16.end())
            {
                anchored = low8;
                return true;
            }
        }
        // 部分显示器在 VCP 0x60 高字节附带非零状态/垃圾位（如 0x0F11），低字节为实际标准 MCCS 端口码
        anchored = (raw16 > 0xFFu && low8 != 0 && low8 != 0xFFu) ? low8 : raw16;
        return true;
    }

    // 合并顺序：Capabilities 60(...)（若空则回退 EDID 厂商预设） + 用户自定义端口覆写/追加 + 锚定本机端口标记（16-bit / 0xF4 完整版）
    inline std::vector<InputPortOption> BuildResolvedInputPorts16(
        std::vector<uint16_t> const& capabilitiesCodes16,
        std::wstring_view edidHardwareId,
        std::vector<CustomInputPort> const& customPorts,
        std::optional<DdcInputPortSpec> anchoredLocalSpec)
    {
        std::wstring vendor = ExtractEdidVendorCode(edidHardwareId);
        std::vector<InputPortOption> result;
        std::unordered_map<uint32_t, size_t> indexBySpecKey;

        if (!capabilitiesCodes16.empty())
        {
            for (uint16_t code : capabilitiesCodes16)
            {
                if (!IsValidInputPortValue(code)) continue;
                DdcInputPortSpec spec = DdcInputPortSpec::Standard(code);
                if (indexBySpecKey.contains(spec.Key())) continue;
                indexBySpecKey[spec.Key()] = result.size();
                result.push_back(InputPortOption{ code, StandardMccsInputLabel(spec, vendor), false, false, spec.vcpOpcode });
            }
        }
        else
        {
            result = VendorPresetInputPorts(edidHardwareId);
            for (size_t i = 0; i < result.size(); ++i)
            {
                indexBySpecKey[result[i].Spec().Key()] = i;
            }
        }

        for (auto const& custom : customPorts)
        {
            DdcInputPortSpec spec = custom.Spec();
            if (!spec.IsValid()) continue;
            std::wstring label = custom.labelUtf8.empty()
                ? StandardMccsInputLabel(spec, vendor)
                : Detail::Utf8ToWideAsciiFallback(custom.labelUtf8);
            auto it = indexBySpecKey.find(spec.Key());
            if (it != indexBySpecKey.end())
            {
                result[it->second].label = std::move(label);
                result[it->second].isCustom = true;
            }
            else
            {
                indexBySpecKey[spec.Key()] = result.size();
                result.push_back(InputPortOption{ custom.code, std::move(label), true, false, custom.vcpOpcode });
            }
        }

        if (anchoredLocalSpec.has_value() && anchoredLocalSpec->IsValid())
        {
            auto it = indexBySpecKey.find(anchoredLocalSpec->Key());
            if (it != indexBySpecKey.end())
            {
                result[it->second].isLocalAnchored = true;
            }
            else
            {
                result.push_back(InputPortOption{
                    anchoredLocalSpec->value,
                    StandardMccsInputLabel(*anchoredLocalSpec, vendor),
                    false,
                    true,
                    anchoredLocalSpec->vcpOpcode,
                });
            }
        }

        return result;
    }

    // 合并顺序（兼容现有调用方：接收 vector<uint8_t> Capabilities 与 optional<uint16_t>/optional<uint8_t> 锚定码）
    inline std::vector<InputPortOption> BuildResolvedInputPorts(
        std::vector<uint8_t> const& capabilitiesCodes,
        std::wstring_view edidHardwareId,
        std::vector<CustomInputPort> const& customPorts,
        std::optional<uint16_t> anchoredLocalInputCode)
    {
        std::vector<uint16_t> caps16;
        caps16.reserve(capabilitiesCodes.size());
        for (uint8_t c : capabilitiesCodes)
        {
            caps16.push_back(static_cast<uint16_t>(c));
        }
        std::optional<DdcInputPortSpec> anchoredSpec;
        if (anchoredLocalInputCode.has_value() && IsValidInputPortValue(*anchoredLocalInputCode))
        {
            anchoredSpec = DdcInputPortSpec::Standard(*anchoredLocalInputCode);
        }
        return BuildResolvedInputPorts16(caps16, edidHardwareId, customPorts, anchoredSpec);
    }

    // 端口学习候选列表条目（供 Mission 2 UI 端口学习向导消费）
    struct InputLearningCandidate
    {
        DdcInputPortSpec spec{};
        std::wstring label;
        bool fromCapabilities{ false };
        bool isProprietary{ false };

        bool operator==(InputLearningCandidate const&) const = default;
    };

    // 构建去重、保序的端口学习探测候选列表：
    // 1. Capabilities 60(...) 声明的端口（含 16-bit）
    // 2. 用户自定义端口（含 LG 0xF4 / 16-bit）
    // 3. EDID 厂商预设（LG 自动追加 0xF4 专有切源候选与 0xD0 USB-C；BenQ 追加 0x19 USB-C）
    // 4. 通用 MCCS 标准端口兜底
    inline std::vector<InputLearningCandidate> BuildInputLearningCandidates(
        std::wstring_view edidHardwareId,
        std::vector<uint16_t> const& capabilitiesCodes16 = {},
        std::vector<CustomInputPort> const& customPorts = {},
        std::optional<DdcInputPortSpec> anchoredLocalSpec = std::nullopt,
        bool excludeAnchoredLocal = false)
    {
        std::wstring vendor = ExtractEdidVendorCode(edidHardwareId);
        std::vector<InputLearningCandidate> out;
        std::unordered_set<uint32_t> seen;

        auto append = [&](DdcInputPortSpec spec, std::wstring label, bool fromCaps, bool proprietary) {
            if (!spec.IsValid()) return;
            if (excludeAnchoredLocal && anchoredLocalSpec.has_value() && *anchoredLocalSpec == spec)
            {
                return;
            }
            if (!seen.insert(spec.Key()).second) return;
            if (label.empty())
            {
                label = StandardMccsInputLabel(spec, vendor);
            }
            out.push_back(InputLearningCandidate{ spec, std::move(label), fromCaps, proprietary });
        };

        // 1. Capabilities 声明
        for (uint16_t code : capabilitiesCodes16)
        {
            auto spec = DdcInputPortSpec::Standard(code);
            append(spec, StandardMccsInputLabel(spec, vendor), true, code > 0xFFu);
        }

        // 2. 用户自定义端口
        for (auto const& custom : customPorts)
        {
            auto spec = custom.Spec();
            std::wstring lbl = custom.labelUtf8.empty()
                ? StandardMccsInputLabel(spec, vendor)
                : Detail::Utf8ToWideAsciiFallback(custom.labelUtf8);
            bool proprietary = (spec.vcpOpcode != kVcpInputSource) || (spec.value > 0xFFu);
            append(spec, std::move(lbl), false, proprietary);
        }

        // 3. EDID 厂商预设
        for (auto const& preset : VendorPresetInputPorts(edidHardwareId))
        {
            auto spec = preset.Spec();
            bool proprietary = (spec.vcpOpcode != kVcpInputSource) || (spec.value == 0xD0u) || (spec.value > 0xFFu);
            append(spec, preset.label, false, proprietary);
        }

        if (vendor == L"GSM" || vendor == L"LGD")
        {
            // LG 部分 UltraFine / UltraGear 固件仅响应专有 VCP 0xF4 切源
            static constexpr std::array<uint16_t, 5> kLgF4Values = {
                0x0090u, 0x0091u, 0x00D0u, 0x00D1u, 0x00C0u,
            };
            for (uint16_t v : kLgF4Values)
            {
                auto spec = DdcInputPortSpec::Proprietary(kVcpLgInputSource, v);
                append(spec, StandardMccsInputLabel(spec, vendor), false, true);
            }
        }
        else if (vendor == L"BNQ")
        {
            auto spec = DdcInputPortSpec::Standard(0x19u);
            append(spec, StandardMccsInputLabel(spec, vendor), false, false);
        }

        // 4. 通用 MCCS 端口兜底
        static constexpr std::array<uint16_t, 7> kCommonStandardCodes = {
            0x0Fu, 0x10u, 0x11u, 0x12u, 0x13u, 0x1Bu, 0x1Cu,
        };
        for (uint16_t code : kCommonStandardCodes)
        {
            auto spec = DdcInputPortSpec::Standard(code);
            append(spec, StandardMccsInputLabel(spec, vendor), false, false);
        }

        return out;
    }

    // 统一自定义端口码文本解析器（与 macOS 100% 一致）：
    // - "0x"/"0X" 前缀按十六进制解析（"0x1B" -> 27，"0x0F01" -> 0x0F01）
    // - 含 A-F/a-f 字符按十六进制解析（"0f" -> 15，"1B" -> 27）
    // - 纯数字按十进制解析（"27" -> 27 == 0x1B）
    inline std::optional<uint16_t> ParseInputCodeString(std::string_view raw) noexcept
    {
        auto parsed = Detail::ParseFlexibleU16Token(raw);
        if (!parsed || !IsValidInputPortValue(*parsed)) return std::nullopt;
        return parsed;
    }

    // 解析自定义切源二元组（支持标准单码如 "27" / "0x1B" / "0x0F01"，及 "opcode:value" 如 "0xF4:0x0090"）
    inline std::optional<DdcInputPortSpec> ParseInputPortSpecString(std::string_view raw) noexcept
    {
        std::string_view trimmed = Detail::TrimAscii(raw);
        if (trimmed.empty()) return std::nullopt;

        size_t colon = trimmed.find(':');
        if (colon == std::string_view::npos)
        {
            auto code = ParseInputCodeString(trimmed);
            if (!code) return std::nullopt;
            return DdcInputPortSpec::Standard(*code);
        }

        // 不允许多个冒号
        if (trimmed.find(':', colon + 1) != std::string_view::npos)
        {
            return std::nullopt;
        }

        auto opcodeVal = Detail::ParseFlexibleU16Token(trimmed.substr(0, colon));
        auto portVal = Detail::ParseFlexibleU16Token(trimmed.substr(colon + 1));
        if (!opcodeVal || !portVal) return std::nullopt;
        if (*opcodeVal == 0u || *opcodeVal > 0xFFu) return std::nullopt;
        if (!IsValidInputPortValue(*portVal)) return std::nullopt;

        return DdcInputPortSpec{
            static_cast<uint8_t>(*opcodeVal),
            *portVal,
        };
    }

    // 克隆/复制模式下多物理句柄广播写入策略（纯 C++20 泛型实现，便于跨平台单测）：
    // 向全部有效句柄逐一广播写入（不短路），任意一个成功即返回 true，全部失败才返回 false 供上层触发重解析重试。
    struct BroadcastWriteSummary
    {
        size_t attempted{ 0 };
        size_t succeeded{ 0 };

        bool AnySucceeded() const noexcept { return succeeded > 0; }
        bool AllFailed() const noexcept { return succeeded == 0; }
    };

    template <typename HandleRange, typename WriteFn>
    inline BroadcastWriteSummary BroadcastVcpWrite(HandleRange const& handles, WriteFn&& writeFn)
    {
        BroadcastWriteSummary summary{};
        for (auto const& handle : handles)
        {
            ++summary.attempted;
            if (writeFn(handle))
            {
                ++summary.succeeded;
            }
        }
        return summary;
    }

    // MARK: - 6. 每屏 50ms 写合并与节拍状态机 (VcpWriteCoalescer)

    struct VcpWriteJob
    {
        std::wstring displayKey;
        uint8_t vcpCode{ 0 };
        uint32_t rawValue{ 0 };
        uint64_t enqueuedAtMs{ 0 };

        bool operator==(VcpWriteJob const&) const = default;
    };

    class VcpWriteCoalescer
    {
    public:
        explicit VcpWriteCoalescer(uint64_t minSpacingMs = kDefaultMinWriteSpacingMs) noexcept
            : m_minSpacingMs(minSpacingMs)
        {
        }

        uint64_t MinSpacingMs() const noexcept { return m_minSpacingMs; }

        // 相同 (displayKey, vcpCode) 仅保留最新值（覆写合并），避免快速拖动滑块或长按快捷键洪水写入 I2C 总线
        void Enqueue(std::wstring const& displayKey, uint8_t vcpCode, uint32_t rawValue, uint64_t nowMs)
        {
            auto& bucket = m_buckets[displayKey];
            auto it = bucket.pendingValues.find(vcpCode);
            if (it != bucket.pendingValues.end())
            {
                it->second.rawValue = rawValue;
                it->second.enqueuedAtMs = nowMs;
            }
            else
            {
                bucket.pendingOrder.push_back(vcpCode);
                bucket.pendingValues.emplace(vcpCode, VcpWriteJob{ displayKey, vcpCode, rawValue, nowMs });
            }
        }

        bool HasPending(std::wstring const& displayKey) const noexcept
        {
            auto it = m_buckets.find(displayKey);
            return it != m_buckets.end() && !it->second.pendingOrder.empty();
        }

        size_t PendingCount(std::wstring const& displayKey) const noexcept
        {
            auto it = m_buckets.find(displayKey);
            return it != m_buckets.end() ? it->second.pendingOrder.size() : 0;
        }

        // 返回该显示器下一条待发任务的等待毫秒数；无待发返回 nullopt，立即可发返回 0
        std::optional<uint64_t> NextDelayMs(std::wstring const& displayKey, uint64_t nowMs) const noexcept
        {
            auto it = m_buckets.find(displayKey);
            if (it == m_buckets.end() || it->second.pendingOrder.empty())
            {
                return std::nullopt;
            }
            auto const& bucket = it->second;
            if (!bucket.hasLastWrite)
            {
                return 0;
            }
            if (nowMs >= bucket.lastWriteMs + m_minSpacingMs)
            {
                return 0;
            }
            return (bucket.lastWriteMs + m_minSpacingMs) - nowMs;
        }

        // 若距上次写入已满足 >= minSpacingMs，则弹出下一条合并后的 VCP 写任务并推进节拍时间戳
        std::optional<VcpWriteJob> TryPopReady(std::wstring const& displayKey, uint64_t nowMs)
        {
            auto it = m_buckets.find(displayKey);
            if (it == m_buckets.end() || it->second.pendingOrder.empty())
            {
                return std::nullopt;
            }
            auto& bucket = it->second;
            if (bucket.hasLastWrite && nowMs < bucket.lastWriteMs + m_minSpacingMs)
            {
                return std::nullopt;
            }

            uint8_t code = bucket.pendingOrder.front();
            bucket.pendingOrder.pop_front();
            auto valIt = bucket.pendingValues.find(code);
            if (valIt == bucket.pendingValues.end())
            {
                return std::nullopt;
            }
            VcpWriteJob job = std::move(valIt->second);
            bucket.pendingValues.erase(valIt);
            bucket.hasLastWrite = true;
            bucket.lastWriteMs = nowMs;
            return job;
        }

        void Clear(std::wstring const& displayKey)
        {
            m_buckets.erase(displayKey);
        }

        void ClearAll()
        {
            m_buckets.clear();
        }

    private:
        struct DisplayBucket
        {
            std::deque<uint8_t> pendingOrder;
            std::unordered_map<uint8_t, VcpWriteJob> pendingValues;
            bool hasLastWrite{ false };
            uint64_t lastWriteMs{ 0 };
        };

        uint64_t m_minSpacingMs{ kDefaultMinWriteSpacingMs };
        std::unordered_map<std::wstring, DisplayBucket> m_buckets;
    };

    // MARK: - 7. 探测结果与非智能外接屏持久化偏好（Config JSON 序列化）

    struct DdcProbeResult
    {
        bool dxva2Available{ false };
        bool handleResolved{ false };
        bool ddcSupported{ false }; // 至少支持 0x10 亮度读或写（或 Capabilities 声明）
        VcpFeatureCache brightness{};
        VcpFeatureCache volume{};
        bool supportsVcpMute{ false };
        bool muted{ false };
        std::optional<uint16_t> anchoredLocalInputCode;
        std::string rawCapabilities;
        std::vector<uint8_t> capabilitiesInputCodes;
        bool supportsInputSwitch{ false };
        VcpFeatureCache contrast{};
        std::vector<uint16_t> capabilitiesInputCodes16;
        std::optional<DdcInputPortSpec> anchoredLocalInputSpec;
    };

    struct ExternalDisplayPref
    {
        std::string displayKey;      // 稳定 EDID monitorDevicePath / 硬件标识（UTF-8）
        std::string edidHardwareId;  // 7 位 EDID 硬件 ID（供 Peer Link 识别）
        bool captureVolumeKeys{ false };
        bool forceSoftwareGamma{ false };
        int cachedBrightness{ 100 };
        int cachedVolume{ 50 };
        std::optional<uint16_t> anchoredLocalInputCode;
        std::vector<CustomInputPort> customInputPorts;

        bool operator==(ExternalDisplayPref const&) const = default;
    };

    inline std::string SerializeExternalDisplayPrefsJson(std::vector<ExternalDisplayPref> const& prefs)
    {
        std::string out = "[";
        for (size_t i = 0; i < prefs.size(); ++i)
        {
            if (i > 0) out.push_back(',');
            auto const& p = prefs[i];
            out += "{\"displayKey\":\"";
            out += Detail::EscapeJson(p.displayKey);
            out += "\",\"edidHardwareId\":\"";
            out += Detail::EscapeJson(p.edidHardwareId);
            out += "\",\"captureVolumeKeys\":";
            out += p.captureVolumeKeys ? "true" : "false";
            out += ",\"forceSoftwareGamma\":";
            out += p.forceSoftwareGamma ? "true" : "false";
            out += ",\"cachedBrightness\":";
            out += std::to_string(std::clamp(p.cachedBrightness, 0, 100));
            out += ",\"cachedVolume\":";
            out += std::to_string(std::clamp(p.cachedVolume, 0, 100));
            out += ",\"anchoredLocalInputCode\":";
            if (p.anchoredLocalInputCode.has_value())
            {
                out += std::to_string(static_cast<uint32_t>(*p.anchoredLocalInputCode));
            }
            else
            {
                out += "null";
            }
            out += ",\"customInputPorts\":[";
            for (size_t k = 0; k < p.customInputPorts.size(); ++k)
            {
                if (k > 0) out.push_back(',');
                auto const& cp = p.customInputPorts[k];
                out += "{\"code\":";
                out += std::to_string(static_cast<uint32_t>(cp.code));
                if (cp.vcpOpcode != kVcpInputSource)
                {
                    out += ",\"vcpOpcode\":";
                    out += std::to_string(static_cast<uint32_t>(cp.vcpOpcode));
                }
                out += ",\"label\":\"";
                out += Detail::EscapeJson(cp.labelUtf8);
                out += "\"}";
            }
            out += "]}";
        }
        out.push_back(']');
        return out;
    }

    inline std::optional<std::vector<ExternalDisplayPref>> DeserializeExternalDisplayPrefsJson(std::string_view json)
    {
        Detail::JsonCursor cur{ json, 0 };
        if (!cur.Consume('[')) return std::nullopt;

        std::vector<ExternalDisplayPref> result;
        if (cur.Consume(']')) return result;

        while (true)
        {
            if (!cur.Consume('{')) return std::nullopt;
            ExternalDisplayPref pref;
            if (!cur.Consume('}'))
            {
                while (true)
                {
                    auto key = cur.ParseString();
                    if (!key || !cur.Consume(':')) return std::nullopt;
                    if (*key == "displayKey")
                    {
                        auto val = cur.ParseString();
                        if (!val) return std::nullopt;
                        pref.displayKey = std::move(*val);
                    }
                    else if (*key == "edidHardwareId")
                    {
                        auto val = cur.ParseString();
                        if (!val) return std::nullopt;
                        pref.edidHardwareId = std::move(*val);
                    }
                    else if (*key == "captureVolumeKeys")
                    {
                        auto val = cur.ParseBool();
                        if (!val) return std::nullopt;
                        pref.captureVolumeKeys = *val;
                    }
                    else if (*key == "forceSoftwareGamma")
                    {
                        auto val = cur.ParseBool();
                        if (!val) return std::nullopt;
                        pref.forceSoftwareGamma = *val;
                    }
                    else if (*key == "cachedBrightness")
                    {
                        auto val = cur.ParseInt();
                        if (!val) return std::nullopt;
                        pref.cachedBrightness = std::clamp(static_cast<int>(*val), 0, 100);
                    }
                    else if (*key == "cachedVolume")
                    {
                        auto val = cur.ParseInt();
                        if (!val) return std::nullopt;
                        pref.cachedVolume = std::clamp(static_cast<int>(*val), 0, 100);
                    }
                    else if (*key == "anchoredLocalInputCode")
                    {
                        if (cur.SkipNull())
                        {
                            pref.anchoredLocalInputCode.reset();
                        }
                        else
                        {
                            auto val = cur.ParseInt();
                            if (!val) return std::nullopt;
                            if (*val > 0 && *val < 65535 && *val != 255)
                            {
                                pref.anchoredLocalInputCode = static_cast<uint16_t>(*val);
                            }
                        }
                    }
                    else if (*key == "customInputPorts")
                    {
                        if (!cur.Consume('[')) return std::nullopt;
                        if (!cur.Consume(']'))
                        {
                            while (true)
                            {
                                if (!cur.Consume('{')) return std::nullopt;
                                CustomInputPort port{};
                                bool hasCode = false;
                                if (!cur.Consume('}'))
                                {
                                    while (true)
                                    {
                                        auto pk = cur.ParseString();
                                        if (!pk || !cur.Consume(':')) return std::nullopt;
                                        if (*pk == "code" || *pk == "value")
                                        {
                                            auto cv = cur.ParseInt();
                                            if (!cv) return std::nullopt;
                                            if (*cv > 0 && *cv < 65535 && *cv != 255)
                                            {
                                                port.code = static_cast<uint16_t>(*cv);
                                                hasCode = true;
                                            }
                                        }
                                        else if (*pk == "vcpOpcode")
                                        {
                                            auto ov = cur.ParseInt();
                                            if (!ov) return std::nullopt;
                                            if (*ov > 0 && *ov <= 255)
                                            {
                                                port.vcpOpcode = static_cast<uint8_t>(*ov);
                                            }
                                        }
                                        else if (*pk == "label")
                                        {
                                            auto lv = cur.ParseString();
                                            if (!lv) return std::nullopt;
                                            port.labelUtf8 = std::move(*lv);
                                        }
                                        else if (!cur.SkipValue())
                                        {
                                            return std::nullopt;
                                        }
                                        if (cur.Consume('}')) break;
                                        if (!cur.Consume(',')) return std::nullopt;
                                    }
                                }
                                if (hasCode && port.Spec().IsValid())
                                {
                                    pref.customInputPorts.push_back(std::move(port));
                                }
                                if (cur.Consume(']')) break;
                                if (!cur.Consume(',')) return std::nullopt;
                            }
                        }
                    }
                    else if (!cur.SkipValue())
                    {
                        return std::nullopt;
                    }
                    if (cur.Consume('}')) break;
                    if (!cur.Consume(',')) return std::nullopt;
                }
            }
            if (!pref.displayKey.empty())
            {
                result.push_back(std::move(pref));
            }
            if (cur.Consume(']')) break;
            if (!cur.Consume(',')) return std::nullopt;
        }

        return result;
    }
} // namespace DdcProtocol
